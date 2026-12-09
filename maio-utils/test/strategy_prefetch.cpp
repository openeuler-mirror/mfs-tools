#include "strategy_prefetch.h"
#include "maio.h"
#include <iostream>
#include <map>
#include <vector>
#include <atomic>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <string>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

using namespace std;

struct prefetch_mgr {
    map<string, uint64_t> files;
    unsigned int conc; /* number of files prefetched concurrently */
    bool is_done;
};

struct prefetch_mgr g_prefetch;

#define DEFAULT_CONC 4

/* work list shared by worker threads, entries are pulled by an atomic index */
static vector<pair<string, uint64_t>> g_filelist;
static atomic<unsigned long> g_next_file;
static atomic<int> g_running;

int get_files(const char *parent)
{
    DIR *dir;
    struct dirent *entry;
    string filepath;
    struct stat buf;

    if ((dir = opendir(parent)) == NULL) {
        cout<<"opening directory failed"<<endl;
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        filepath = string(parent) + "/" + string(entry->d_name);
        if (stat(filepath.c_str(), &buf) == -1) {
            cout<<"stat path:"<<filepath<<" failed"<<endl;
            continue;
        }
        if (S_ISDIR(buf.st_mode))
            continue;
        cout<<"Find file:"<<filepath<<" size:"<<buf.st_size<<endl;
        g_prefetch.files.insert(pair<string, uint64_t>(filepath, buf.st_size));
    }

    map<string, uint64_t>::iterator it;
    for (it = g_prefetch.files.begin(); it != g_prefetch.files.end(); ++it) {
        cout<<"path:"<<it->first<<" size:"<<it->second<<endl;
        g_filelist.push_back(make_pair(it->first, it->second));
    }
    return 0;
}

int prefetch_init(void)
{
    char *parent = getenv("MODEL_WEIGHT_DIR");
    if (!parent) {
        cout<<"please set the env MODEL_WEIGHT_DIR"<<endl;
        return -1;
    }

    g_prefetch.is_done = false;

    if (get_files(parent) != 0) {
        cout<<"get all files failed"<<endl;
        return -1;
    }

    /* number of files prefetched concurrently:
     * 0 = unlimited (one worker per file), 1 = serial (default) */
    char *conc = getenv("MAIO_PREFETCH_CONCURRENCY");
    g_prefetch.conc = conc ? (unsigned int)atoi(conc) : DEFAULT_CONC;
    if (g_prefetch.conc == 0 || g_prefetch.conc > g_filelist.size())
        g_prefetch.conc = g_filelist.size();

    cout<<"prefetch mode:fault"
        <<" concurrency:"<<g_prefetch.conc<<endl;

    return 0;
}

void prefetch_exit(void)
{
}

/* prefetch one file by mmap + 4k page touch (major fault on every page) */
static void fault_one(const string &path, uint64_t size)
{
    if (size == 0)
        return;

    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        cout<<"open file:"<<path<<" failed"<<endl;
        return;
    }

    cout<<"FAULT path:"<<path<<" fd:"<<fd<<" len:"<<size<<endl;
    void *addr = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        cout<<"mmap path:"<<path<<" failed, errno:"<<errno<<endl;
        close(fd);
        return;
    }

    uint64_t idx;
    char tmp, total, *buffer = (char *)addr;
    total = 'B';
    for (idx = 0; idx < size; idx += 4096) {
        tmp = buffer[idx];
        total += tmp;
    }
    cout<<"Fault calculate total:"<<total<<endl;
    munmap(addr, size);
    close(fd);
}

/* worker threads pull files from g_filelist via an atomic index,
 * so at most g_prefetch.conc prefetch streams run at the same time */
static void *prefetch_worker(void *arg)
{
    ((void)arg);

    for (;;) {
        unsigned long idx = g_next_file.fetch_add(1);
        if (idx >= g_filelist.size())
            break;

        fault_one(g_filelist[idx].first, g_filelist[idx].second);
    }

    if (g_running.fetch_sub(1) == 1)
        cout<<"PREFETCH all files done"<<endl;
    return NULL;
}

int prefetch_load(struct maio **io)
{
    pthread_t t0;
    unsigned int i;
    int ret;
    ((void)io);

    if (g_prefetch.is_done)
        return 0;
    else
        g_prefetch.is_done = true;

    if (g_filelist.empty()) {
        cout<<"no files to prefetch"<<endl;
        g_prefetch.is_done = false;
        return 0;
    }

    g_next_file.store(0);
    g_running.store((int)g_prefetch.conc);
    for (i = 0; i < g_prefetch.conc; i++) {
        ret = pthread_create(&t0, NULL, prefetch_worker, NULL);
        if (ret != 0) {
            cout<<"prefetch worker create failed, ret:"<<ret<<endl;
            if (g_running.fetch_sub(1) == 1 && g_next_file.load() == 0) {
                cout<<"no worker started, reset prefetch state"<<endl;
                g_prefetch.is_done = false;
            }
            break;
        }
        pthread_detach(t0);
    }
    return 0;
}

int prefetch_evict(struct maio **io)
{
    ((void)io);
    return 0;
}

const struct maio_operation prefetch_strategy = {
        .max_io = 1,
        .init	= prefetch_init,
        .exit	= prefetch_exit,
        .load	= prefetch_load,
        .evict	= prefetch_evict,
};

struct maio_operation *register_strategy()
{
    return (struct maio_operation *)&prefetch_strategy;
}
