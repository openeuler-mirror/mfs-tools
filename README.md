# mfs-tools

`mfs-tools` provides the user-space companion of the MFS (Metadata File System / stacked cache filesystem) kernel module:

- **mfsd**: a minimal user-space demo that polls the MFS device, parses events and processes them.
- **maio-utils**: a user-space daemon that consumes MFS open/read/fault events and runs pluggable *strategies* (`.so` libraries) to perform predictive I/O such as prefetch, readahead and eviction in the background.

This document shows the simplest end-to-end example: load the kernel module, mount an MFS filesystem, start `maio-utils` with the prefetch strategy and read files.

## News

- **2025-11-27**: Quick-start documentation and the end-to-end usage example are published.
- **2026-10-09**: Initialize the mfs-tools repository.

## 1. Build

Build the user-space daemon and the strategy libraries first. See [maio-utils/README.md](maio-utils/README.md) for the full build instructions:

```
# prepare third-party libraries (only once)
cd maio-utils/build
bash build.sh prepare

# build maio-utils
bash build.sh build

# build the strategy libraries (strategy_prefetch.so, ...)
cd ../test
make
```

## 2. Prerequisites

- The MFS kernel module (`mfs.ko`, `CONFIG_MFS_FS`) has been built for your kernel.
- **The prefetch strategy in test example reads files in the background while the application is reading.** This requires the storage device to provide enough concurrent I/O performance. On a device with limited I/O concurrency (e.g. a single spinning HDD or a SATA SSD with a deep sequential queue already saturated by the foreground read), the prefetch streams may contend with the foreground I/O and **degrade** the overall performance instead of improving it.
- For a quick and reproducible evaluation, it is recommended to use a RAM block device (`brd`), where prefetch and foreground reads can run concurrently without device-level contention:

```
# create a ~20GB ram disk
modprobe brd rd_nr=1 rd_size=20485760

# the ram disk appears as /dev/ram0
ls /dev/ram*
```

## 3. Quick start example

The example below assumes:

- the model weight files are stored on a `brd` ram disk mounted at `/data/mfs`.

### Step 1: Load and check the kernel module

```
# check whether the mfs module is already loaded
lsmod | grep mfs

# if not, load it
modprobe mfs          # or: insmod mfs.ko

# verify
lsmod | grep mfs
```

### Step 2: Prepare the storage and mount the mfs filesystem

Prepare the storage directory, e.g. with the recommended `brd` ram disk:

```
# format and mount the ram disk (first time)
mkfs.ext4 /dev/ram0
mkdir -p /data/mfs
mount /dev/ram0 /data/mfs

# copy the model weight files into it
cp -r /path/to/Qwen3-8B /data/mfs/
```

MFS is a read-only stacked filesystem. In `local` mode the metadata tree and the data cache directory are the same directory:

```
mkdir -p /mnt/mfs

mount -t mfs -o mtree=/data/mfs,cachedir=/data/mfs,mode=local none /mnt/mfs

# verify, the files under /data/mfs are now visible under /mnt/mfs
ls /mnt/mfs
```

Mount options:

| option      | description                                                                      |
| ----------- | -------------------------------------------------------------------------------- |
| `mtree=`    | path of the metadata (source) tree                                               |
| `cachedir=` | path of the cache data directory; in `local` mode it must be the same as `mtree` |
| `mode=`     | `none` / `local` / `remote`; `maio-utils` currently requires `mode=local`        |

### Step 3: Start maio-utils with the prefetch strategy

`strategy_prefetch.so` watches the first open/read/fault event on the MFS mount, then prefetches the files under `MODEL_WEIGHT_DIR` into the page cache in the background.

```
# directory that contains the files to be prefetched
export MODEL_WEIGHT_DIR=/data/mfs/Qwen3-8B

cd maio-utils/build
./bin/maio-utils -m /mnt/mfs -s ../test/strategy_prefetch.so
```

- `-m /mnt/mfs`: the MFS mount point to monitor.
- `-s .../strategy_prefetch.so`: the strategy library to load. Other strategy libraries built in `maio-utils/test` can be used the same way (see [maio-utils/test/README.md](maio-utils/test/README.md)).

Once started, `maio-utils` opens `/dev/mfsN` (N matches the mounted filesystem, checked via `statfs`) and processes the events reported by the kernel.

### Step 4: Read files

Simply read the files under the mount point from any application, e.g.:

```
for i in `seq 1 5`; do
{
	fname=${MODELDIR}/model-0000$i-of-00005.safetensors
	dd if=$fname of=/dev/null bs=1M
}
done
```
See the [scripts/test_load_model.sh](scripts/test_load_model.sh) for the full test script.

The first read/open triggers the prefetch strategy: the remaining files under `MODEL_WEIGHT_DIR` are read into the page cache in the background, so subsequent reads are served from memory instead of the device.

To verify the effect, compare the device read rate while the application reads each file, e.g. with `iostat -x 1 <dev>`, or inspect the page-cache residency of a file with `vmtouch <file>`.

### Step 5: Stop

Exit `maio-utils` (e.g. `Ctrl+C`) **before** unmounting, because the MFS module waits for the daemon to close `/dev/mfsN` during `umount`:

```
umount /mnt/mfs
```

## 4. Test data

The following measurement demonstrates the benefit of the prefetch strategy.

Test environment:

- Kernel: 6.6.0
- CPU: Kunpeng 920
- storage: 20GB `brd` RAM disk (`modprobe brd rd_nr=1 rd_size=20971520`), MFS mounted in `local` mode on top of it
- workload: loading the **Qwen3-8B** model weight files from the MFS mount point

| scenario                    | model load time |
| --------------------------- | --------------- |
| without prefetch strategy   | \~6s            |
| with `strategy_prefetch.so` | **\~3s**        |

The prefetch strategy cut the Qwen3-8B model load time roughly in half: the weight files are read into the page cache in the background while the first files are being loaded, so the rest of the model loading is served from memory.
