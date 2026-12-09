#!/usr/bin/env python
# -*- coding: utf-8 -*-

import sys
import time
import argparse
import subprocess


def drop_cache():
    """Drop filesystem cache, requires root."""
    try:
        subprocess.run("sync && echo 3 > /proc/sys/vm/drop_caches",
                       shell=True, check=True)
    except subprocess.CalledProcessError as e:
        print(f"Drop cache failed (requires root?): {e}", file=sys.stderr)
        sys.exit(1)
    time.sleep(2)


def infer(model_dir):
    """Load one model and run a simple inference, return the load time."""
    from vllm import LLM, SamplingParams
    prompts = [
        "Hello, who are you?",
        "Where is the capital of France?",
    ]

    sampling_params = SamplingParams(temperature=0.8, top_p=0.95, max_tokens=100)

    # Load the model and time it: this is what the benchmark measures
    print(f"Loading model from {model_dir} ...")
    start = time.monotonic()
    llm = LLM(model=model_dir, trust_remote_code=True, max_model_len=4096)
    load_time = time.monotonic() - start
    print(f"Model load time: {load_time:.2f}s")

    print("Generating outputs...")
    outputs = llm.generate(prompts, sampling_params)
    for output in outputs:
        prompt = output.prompt
        generated_text = output.outputs[0].text
        print(f"Prompt: {prompt!r}, Generated text: {generated_text!r}")

    return load_time


def main():
    parser = argparse.ArgumentParser(description="model loading benchmark")
    parser.add_argument(
        "--model-dir",
        "-d",
        action="append",
        default=[],
        help="Model directory containing .safetensors files (can be repeated)",
    )
    parser.add_argument(
        "--drop-cache",
        action="store_true",
        default=False,
        help="Drop filesystem cache before each run (requires root /proc/sys/vm/drop_caches)",
    )
    args = parser.parse_args()

    model_dirs = args.model_dir or ["/data/Qwen-32B"]
    results = []

    for model_dir in model_dirs:
        if args.drop_cache:
            print("Dropping filesystem cache...")
            drop_cache()
        try:
            load_time = infer(model_dir)
        except Exception as e:
            print(f"Infer on {model_dir} failed: {e}", file=sys.stderr)
            sys.exit(1)
        results.append((model_dir, load_time))

    # Summary
    print("\n===== Summary =====")
    for model_dir, load_time in results:
        print(f"{model_dir}: load time {load_time:.2f}s")


if __name__ == "__main__":
    main()
