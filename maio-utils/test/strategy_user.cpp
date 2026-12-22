// strategy_user
// A strategy to demonstrate user-managed page cache policy
//
#include "strategy_user.h"
#include "maio.h"
#include <iostream>
#include <map>
#include <cstring>
#include <string>
#include <time.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/sysinfo.h>
#include <mutex>
#include <list>
#include <unordered_map>

using namespace std;

#define DEBUG 1
#define pr_err(fmt, ...) fprintf(stderr, fmt, ##__VA_ARGS__)
#ifdef DEBUG
#define pr_dbg(fmt, ...) fprintf(stderr, fmt, ##__VA_ARGS__)
#else
#define pr_dbg(fmt, ...) ((void)0)
#endif

struct file_info {
	uint64_t ino;
	uint64_t pino;
	uint64_t size;
	mode_t type;
	string path;
};

struct model_info {
	uint64_t modelsize;
	uint64_t timestamp;
};

static uint64_t models_memlimit; // evict page cache watermark
static uint64_t models_memresv = 256*1024*1024; // reserved memory for ensure system operation
static string models_dir; // directory for storing model files
static map<string, struct file_info> files; // all file informations

static pthread_rwlock_t active_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static unordered_map<uint64_t, struct model_info> active_models;
static int load_model(uint64_t pino, bool isload);

static uint64_t get_freememsize()
{
	struct sysinfo info;
	if (sysinfo(&info) < 0) {
		pr_err("failed to get free memory size(%d)\n", errno);
		return 0;
	}
	return (info.freeram * info.mem_unit);
}

static int drop_pagecache()
{
	int fd;

	sync();
	fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (fd < 0) {
		pr_err("failed to drop pagecache, open(%d)\n", errno);
		return -1;
	}

	if (write(fd, "1", 1) != 1) {
		pr_err("failed to drop pagecache, write(%d)\n", errno);
		close(fd);
		return -1;
	}

	close(fd);
	return 0;
}

static uint64_t model_size(uint64_t pino)
{
	uint64_t total = 0;

	for (auto it = files.begin(); it != files.end(); ++it) {
		if (it->second.pino == pino)
			total += it->second.size;
	}
	return total;
}

static int cache_active_model(uint64_t pino)
{
	int ret = 1;
	uint64_t modelsize, freememsize;
	uint64_t secs = time(NULL);

	pthread_rwlock_rdlock(&active_rwlock);
	auto it = active_models.find(pino);
	if (it != active_models.end()) {
		pr_dbg("cache_active_model: update pino %ld stamp %ld -> %ld\n", pino, it->second.timestamp, secs);
		it->second.timestamp = secs;
		ret = 0;
	}
	pthread_rwlock_unlock(&active_rwlock);
	if (!ret)
		return ret;

	modelsize = model_size(pino);
	freememsize = get_freememsize();
	if ((modelsize + models_memresv) > freememsize) {
		pr_dbg("cache_active_model: free memsize(%ld) is low, to drop pagecache.\n", freememsize);
		drop_pagecache();
		freememsize = get_freememsize();
		if ((modelsize + models_memresv) > freememsize) {
			pr_dbg("cache_active_model: free memsize(%ld) is still low, skip caching model(pino: %ld size: %ld)\n",
					freememsize, pino, modelsize);
			return -1;
		}
	}

	pthread_rwlock_wrlock(&active_rwlock);
	active_models[pino].modelsize = modelsize;
	active_models[pino].timestamp = secs;
	pthread_rwlock_unlock(&active_rwlock);
	pr_dbg("cache_active_model: add pino %ld size %ld stamp %ld\n", pino, modelsize, secs);
	return ret;
}

static int evict_old_model(uint64_t pino, uint64_t modelsize)
{
	int ret = 0;
	uint64_t total = modelsize;
	uint64_t ino = 0, secs = 0;

	pthread_rwlock_wrlock(&active_rwlock);
	for (auto it = active_models.begin(); it != active_models.end(); ++it) {
		if (secs == 0 || it->second.timestamp < secs) {
			ino = it->first;
			secs = it->second.timestamp;
		}
		if (pino == it->first) {
			total = 0; // this model has been in active list
			break;
		}
		total += it->second.modelsize;
	}
	if ((total > models_memlimit) && (ino > 0)) {
		ret = 1;
		active_models.erase(ino);
	}
	pthread_rwlock_unlock(&active_rwlock);
	if (ret) {
		load_model(ino, false);
		pr_dbg("evict_old_model: pino %ld stamp %ld total %ld\n", ino, secs, total);
	}

	return ret;
}

static int evict_old_models(uint64_t pino)
{
	int ret = 0;
	uint64_t modelsize = model_size(pino);

	while (evict_old_model(pino, modelsize)) {
		ret++;
	}
	return ret;
}

static int evict_active_models(uint64_t pino)
{
	int ret = 1;

	pthread_rwlock_rdlock(&active_rwlock);
	auto it = active_models.find(pino);
	if (it != active_models.end()) {
		pr_dbg("evict_active_model: find pino %ld stamp %ld in list\n", pino, it->second.timestamp);
		ret = 0;
	}
	pthread_rwlock_unlock(&active_rwlock);
	if (!ret)
		return 0;

	return evict_old_models(pino);
}

static unordered_map<int, string> fd_map; // map fd to path
static mutex fd_mutex;

// fd_map helper function
static string fd_path_find(int iofd)
{
	string cache_path = models_dir;
	lock_guard<mutex> lock(fd_mutex);
	auto it = fd_map.find(iofd);
	if (it != fd_map.end()) {
		return it->second;
	} else {
		char *path = _get_fullpath(NULL, iofd);
		cache_path += path;
		fd_map.insert({iofd, cache_path});
		free(path);
		return cache_path;
	}
}

static unordered_map<string, void*> mem_map; // map path to map addr
static mutex mem_mutex;

static void* get_map_addr(string path)
{
	lock_guard<mutex> lock(mem_mutex);
	auto it = mem_map.find(path);
	if (it != mem_map.end()) {
		return it->second;
	} else {
		return NULL;
	}
}

static void set_map_addr(string path, void *addr)
{
	lock_guard<mutex> lock(mem_mutex);

	auto it = mem_map.find(path);
	if (it != mem_map.end()) {
		it->second = addr;
	} else {
		mem_map.insert({path, addr});
	}
}

struct thread_ctx {
	char *path;
	uint64_t off;
	uint64_t len;
};

static int read_dir(const struct file_info *pfile)
{
	DIR *dir;
	struct dirent *entry;
	string filepath;
	struct stat buf;
	struct file_info info;
	const char *parent = pfile->path.c_str();

	if ((dir = opendir(parent)) == NULL) {
		pr_err("failed to open directory %s\n", parent);
		return -1;
	}

	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;

		filepath = string(parent) + "/" + string(entry->d_name);
		if (stat(filepath.c_str(), &buf) == -1) {
			pr_err("failed to stat path:%s\n", filepath.c_str());
			continue;
		}

		if (!S_ISDIR(buf.st_mode) && !S_ISREG(buf.st_mode))
			continue;

		info.ino = buf.st_ino;
		info.pino = pfile->ino;
		info.size = buf.st_size;
		info.type = buf.st_mode;
		info.path = filepath;
		files.insert(pair<string, struct file_info>(info.path, info));
		if (S_ISDIR(buf.st_mode)) {
			if (read_dir(&info) < 0)
				return -1;
		}
	}

	return 0;
}

static void dump_files()
{
	map<string, struct file_info>::iterator it;

	if (files.empty()) {
		pr_dbg("file list is empty.\n");
		return;
	}

	for (it = files.begin(); it != files.end(); ++it) {
		pr_dbg("%s: (%lu, %lu, %lu, %u, %s)\n", it->first.c_str(), it->second.ino,
		it->second.pino, it->second.size, it->second.type, it->second.path.c_str());
	}
}

static int get_files(const char *parent)
{
	int ret;
	struct stat buf;
	struct file_info info;

	if (stat(parent, &buf) == -1) {
		pr_err("stat path:%s failed\n", parent);
		return -1;
	}

	if (!S_ISDIR(buf.st_mode)) {
		pr_err("stat path:%s is not directory\n", parent);
		return -1;
	}

	info.ino = buf.st_ino;
	info.pino = 0;
	info.size = buf.st_size;
	info.type = buf.st_mode;
	info.path = string(parent);
	files.insert(pair<string, struct file_info>(info.path, info));

	ret = read_dir(&info);
	dump_files();
	return ret;
}

static void *evict_fn(void *arg)
{
	struct thread_ctx *ctx = (struct thread_ctx *)arg;
	int fd = open(ctx->path, O_RDONLY);
	if (fd < 0) {
		pr_err("evict_fn: failed to open file:%s\n", ctx->path);
		free(ctx->path);
		free(ctx);
		return NULL;
	}

	void *addr = get_map_addr(ctx->path);
	if (addr) {
		munlock(addr, ctx->len);
		munmap(addr, ctx->len);
	}
	posix_fadvise(fd, 0, ctx->len, POSIX_FADV_DONTNEED);
	close(fd);
	pr_dbg("evict page cache: %s(%ld)\n", ctx->path, ctx->len);
	free(ctx->path);
	free(ctx);
	return NULL;
}

static void *fault_fn(void *arg)
{
	bool is_unmap = false;
	struct thread_ctx *ctx = (struct thread_ctx *)arg;
	int fd = open(ctx->path, O_RDONLY);
	if (fd < 0) {
		pr_err("fault_fn: failed to open file:%s\n", ctx->path);
		free(ctx->path);
		free(ctx);
		return NULL;
	}

	posix_fadvise(fd, 0, ctx->len, POSIX_FADV_SEQUENTIAL);
	void *addr = mmap(NULL, ctx->len, PROT_READ, MAP_SHARED, fd, 0);
	if (mlock(addr, ctx->len)) {
		pr_err("fault_fn: failed to mlock file:%s(%ld)\n", ctx->path, ctx->len);
		is_unmap = true;
	} else {
		set_map_addr(ctx->path, addr);
	}

	uint64_t idx;
	char tmp, total, *buffer = (char *)addr;
	total = 'B';
	for (idx = 0; idx < ctx->len; idx += 4096) {
		tmp = buffer[idx];
		total += tmp;
	}
	if (is_unmap)
		munmap(addr, ctx->len);
	close(fd);
	pr_dbg("load page cache: %s(%ld) - %u\n", ctx->path, ctx->len, (unsigned char)total);
	free(ctx->path);
	free(ctx);
	return NULL;
}

static int load_model(uint64_t pino, bool isload)
{
	int ret;
	int num = 0;
	pthread_t t0;
	struct thread_ctx *ctx;

	for (auto it = files.begin(); it != files.end(); ++it) {
		if (it->second.pino != pino || !S_ISREG(it->second.type) || it->second.size <= 0)
			continue;

		num++;
		ctx = (struct thread_ctx *)malloc(sizeof(struct thread_ctx));
		if (!ctx) {
			pr_err("failed to malloc ctx\n");
			return -1;
		}
		ctx->path = strdup(it->second.path.c_str());
		ctx->off = 0;
		ctx->len = it->second.size;

		if (isload)
			ret = pthread_create(&t0, NULL, fault_fn, ctx);
		else
			ret = pthread_create(&t0, NULL, evict_fn, ctx);

		if (ret == 0)
			pthread_detach(t0);
	}

	return num;
}

int user_init(void)
{
	uint64_t total_free_mem;
	char *parent = getenv("MODEL_WEIGHT_DIR");
	if (!parent) {
		pr_err("please set the env MODEL_WEIGHT_DIR\n");
		return -1;
	}

	models_dir = parent;
	while (models_dir.size() > 1 && models_dir.back() == '/')
		models_dir.pop_back(); // remove the trailing slash

	if (get_files(models_dir.c_str()) != 0) {
		pr_err("failed to scan the files from %s\n", models_dir.c_str());
		return -1;
	}

	drop_pagecache();
	total_free_mem = get_freememsize();
	models_memlimit = total_free_mem * 3 / 4;
	cout<<"user_init: ";
	cout<<"total_free_mem "<<total_free_mem<<" bytes, ";
	cout<<"evict_watermark "<<models_memlimit<<" bytes."<<endl;
	return 0;
}

void user_exit(void)
{
}

int user_load(struct maio **io)
{
	string path;
	uint64_t pino;

	path = fd_path_find((*io)->fd);
	pr_dbg("user_load: fd %d path %s\n", (*io)->fd, path.c_str());

	auto it = files.find(path);
	if (it == files.end()) {
		pr_err("user_load: cannot find the file(%s)\n", path.c_str());
		return 0; // skip
	}
	pino = it->second.pino;
	pr_dbg("user_load: pino %ld path %s\n", pino, path.c_str());

	if (cache_active_model(pino) > 0) {
		load_model(pino, true);
	}
	return 0;
}

int user_evict(struct maio **io)
{
	string path;
	uint64_t pino;

	path = fd_path_find((*io)->fd);
	pr_dbg("user_evict: fd %d path %s\n", (*io)->fd, path.c_str());
	auto it = files.find(path);
	if (it == files.end()) {
		pr_err("user_evict: cannot find the file(%s)\n", path.c_str());
		return 0; // skip
	}

	pino = it->second.pino;
	pr_dbg("user_evict: pino %ld path %s\n", pino, path.c_str());

	evict_active_models(pino);
	return 0;
}

const struct maio_operation user_strategy = {
	.max_io	= 1,
	.init	= user_init,
	.exit	= user_exit,
	.load	= user_load,
	.evict	= user_evict,
};

struct maio_operation *register_strategy()
{
    return (struct maio_operation *)&user_strategy;
}

