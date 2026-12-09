# Model loading test

This document describes how to measure the model loading performance improvement brought by the MFS prefetch strategy (`strategy_prefetch.so`), including the raw sequential read test and the end-to-end vLLM test, together with the measurement data.

## 1. Sequential read test (`test_load_model.sh`)

[scripts/test_load_model.sh](test_load_model.sh) drops the page cache, reads the model weight files sequentially with `dd` and prints the elapsed time:

```
# edit MODELDIR in the script to your model directory first, e.g. /mnt/mfs/Qwen3-8B
sudo bash scripts/test_load_model.sh
```

Run it once without `maio-utils` (baseline), then start `maio-utils` with the prefetch strategy (see the main [README](../README.md)) and run it again — the second run should be faster because the background prefetch fills the page cache while the first files are being read.

To verify the effect, compare the device read rate while the script reads each file, e.g. with `iostat -x 1 <dev>`, or inspect the page-cache residency of a file with `vmtouch <file>`.

## 2. vLLM end-to-end test (`offline_infer.py`)

[scripts/offline_infer.py](offline_infer.py) measures the end-to-end model loading performance inside a real inference framework. It loads the model with vLLM (`LLM(model=...)`, which reads all safetensors weight files), times the loading phase, runs a short offline inference to prove the model works, and prints a per-run summary:

```
===== Summary =====
INFO 12-07 15:50:23 [default_loader.py:384] Loading weights took 10.99 seconds
INFO 12-07 15:50:23 [gpu_model_runner.py:4820] Model loading took 61.03 GiB memory and 12.842453 seconds
```

### Prerequisites

- vLLM is installed and working (`pip install vllm`, check with `python3 -c "import vllm"`), with a visible GPU for inference.
- The model weight directory is under the MFS mount point, e.g. `/mnt/mfs/Qwen-32B`, so that the reads go through MFS and trigger `maio-utils` events.
- Run the benchmark as root if you want `--drop-cache` (it writes `/proc/sys/vm/drop_caches`).

### Steps

1. **Baseline run without prefetch.** Make sure `maio-utils` is NOT running (or no prefetch strategy is loaded), then run:

   ```
   sudo python3 scripts/offline_infer.py -d /data/Qwen-32B --drop-cache
   ```

   Note the load time in the summary — this is the baseline.

2. **Start maio-utils with the prefetch strategy**:

   ```
   mount -t mfs -o mtree=/data,cachedir=/data,mode=local none /mnt/mfs
   export MODEL_WEIGHT_DIR=/data/Qwen-32B
   export MAIO_PREFETCH_CONC=4
   ./bin/maio-utils -m /mnt/mfs -s ../test/strategy_prefetch.so
   ```

3. **Run the benchmark again** with the same command. `--drop-cache` clears the page cache **before each run**, so every run starts cold: the first weight file read triggers the background prefetch of the remaining files, which is exactly the production-like scenario.

   ```
   sudo python3 scripts/offline_infer.py -d /mnt/mfs/Qwen-32B --drop-cache
   ```

4. **Compare the load times** of the two summaries, see the [measurement data](#3-measurement-data) below.

### Usage notes

- `-d/--model-dir` can be repeated to benchmark several model directories in one run; `--drop-cache` is applied before each run.
- Without `--drop-cache` the run measures warm-cache performance instead — useful to verify the prefetch actually landed in the page cache (load time should be the fastest).
- Only the `LLM(...)` construction is timed; the inference itself (`llm.generate`) is executed afterwards for correctness check and is not part of the load time.
- For a reproducible A/B comparison, keep everything else unchanged between runs (storage backend, GPU, vLLM version, `max_model_len`).

## 3. Measurement data

### brd RAM disk + Qwen3-8B (sequential read test)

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

### Samsung SSD 990 EVO Plus NVMe SSD + Qwen-32B (vLLM test)

| scenario                    | model load time |
| --------------------------- | --------------- |
| without prefetch strategy   | \~35s           |
| with `strategy_prefetch.so` | **\~11s**       |

The model loading time drops by **\~3x (67% faster)** on a real NVMe SSD: the weight files are served from the page cache during the vLLM weight loading phase.
