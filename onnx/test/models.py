#!/usr/bin/env python3
"""What part of five common int8 models rknpu_ep takes, and that it is right.

  models.py FAKE_LIBRARY CACHE_DIR

Runs each model once on ONNX Runtime's CPU provider with its profiler, and
prints per model: the multiply-adds by operator, the part in MatMulInteger
nodes the provider can take (16 M multiply-adds and more), the part of the CPU
time those nodes cost (on the machine this runs on, four threads), and how many
of them it takes by default (4 Mi weights and more). Then the models marked
"run" go through the provider on the simulated RK3588, with min_macs at 16 M and
every convolution the NPU can do, and every output must equal the CPU
provider's bit for bit.

SPDX-License-Identifier: GPL-2.0-only
"""
import collections
import ctypes
import json
import os
import sys
import urllib.request

import numpy as np
import onnxruntime as ort

EP = "CharsiuExecutionProvider"
MIN_MACS = 16 << 20
MIN_WEIGHTS = 4 << 20      # the provider's default
HF = "https://huggingface.co/{}/resolve/{}/onnx/{}"
MODELS = [
    # name, repository, revision, file, free dimensions, run on the simulator
    ("all-MiniLM-L6-v2, 128 tokens", "Xenova/all-MiniLM-L6-v2", "751bff37182d3f1213fa05d7196b954e230abad9", "model_quantized.onnx", {"seq": 128}, True),
    ("SmolLM2-135M prompt, 128 tokens", "HuggingFaceTB/SmolLM2-135M-Instruct", "12fd25f77366fa6b3b4b768ec3050bf629380bac", "model_int8.onnx", {"seq": 128}, False),
    ("SmolLM2-135M, one token", "HuggingFaceTB/SmolLM2-135M-Instruct", "12fd25f77366fa6b3b4b768ec3050bf629380bac", "model_int8.onnx", {"seq": 1}, False),
    ("SmolLM2-135M int4 prompt, 128 tokens", "HuggingFaceTB/SmolLM2-135M-Instruct", "12fd25f77366fa6b3b4b768ec3050bf629380bac", "model_q4.onnx", {"seq": 128}, False),
    ("whisper-tiny.en encoder, 30 s", "onnx-community/whisper-tiny.en", "794207fec2761281fe63a23a94b7e9f53a4efbc1", "encoder_model_int8.onnx", {}, True),
    ("whisper-tiny.en decoder, 4 tokens", "onnx-community/whisper-tiny.en", "794207fec2761281fe63a23a94b7e9f53a4efbc1", "decoder_model_int8.onnx", {"seq": 4}, False),
    ("MobileNet V2 224", "onnx-community/mobilenet_v2_1.0_224", "c5903ea5f5bb219f02c85a778af0fedf14f502d8", "model_int8.onnx", {"size": 224}, True),
    ("YOLOv10n 640", "onnx-community/yolov10n", "57657320425ee34056408a57ad9d29c4d4815bd8", "model_int8.onnx", {"size": 640}, True),
]


def fetch(repo, rev, name, cache):
    path = os.path.join(cache, repo.replace("/", "_") + "_" + name)
    if not os.path.exists(path):
        os.makedirs(cache, exist_ok=True)
        urllib.request.urlretrieve(HF.format(repo, rev, name), path + ".part")
        os.rename(path + ".part", path)
    return path


def feeds(sess, dims):
    rng = np.random.default_rng(1)
    seq, size, out = dims.get("seq", 1), dims.get("size", 224), {}
    for i in sess.get_inputs():
        if i.name.startswith("past_key_values"):
            shape = [1 if k == 0 else d if isinstance(d, int) else 0 for k, d in enumerate(i.shape)]
            out[i.name] = np.zeros(shape, np.float32)
        elif i.name == "input_ids":
            out[i.name] = rng.integers(1000, 20000, (1, seq))
        elif i.name == "attention_mask":
            out[i.name] = np.ones((1, seq), np.int64)
        elif i.name == "position_ids":
            out[i.name] = np.arange(seq)[None]
        elif i.name == "token_type_ids":
            out[i.name] = np.zeros((1, seq), np.int64)
        elif i.name == "input_features":
            out[i.name] = rng.standard_normal((1, 80, 3000)).astype(np.float32)
        elif i.name == "encoder_hidden_states":
            out[i.name] = rng.standard_normal((1, 1500, 384)).astype(np.float32)
        elif i.name in ("pixel_values", "images"):
            out[i.name] = rng.random((1, 3, size, size)).astype(np.float32)
        else:
            raise SystemExit(f"an input this script does not know: {i.name} {i.shape}")
    return out


def options():
    so = ort.SessionOptions()
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
    so.log_severity_level = 3
    so.intra_op_num_threads = 4
    return so


def macs(op, args):
    shape = [next(iter(t.values())) for t in args.get("input_type_shape", [])]
    out = [next(iter(t.values())) for t in args.get("output_type_shape", [])]
    if not shape or not out:
        return 0
    if op in ("MatMul", "MatMulInteger", "MatMulNBits", "Gemm"):
        return int(np.prod(out[0], dtype=np.int64)) * shape[0][-1]
    if op in ("Conv", "ConvInteger", "QLinearConv"):
        w = shape[3] if op == "QLinearConv" else shape[1]
        return int(np.prod(out[0], dtype=np.int64)) * int(np.prod(w[1:], dtype=np.int64))
    return 0


def profile(path, dims, cache):
    so = options()
    so.enable_profiling = True
    so.profile_file_prefix = os.path.join(cache, "profile")
    s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
    f = feeds(s, dims)
    s.run(None, f)                              # warm
    s.run(None, f)
    trace = s.end_profiling()
    events = [e for e in json.load(open(trace)) if e.get("cat") == "Node" and e["name"].endswith("_kernel_time")]
    os.remove(trace)
    events = events[len(events) // 2:]          # the second run
    by, ms, taken = collections.Counter(), collections.Counter(), [0, 0, 0, 0]
    for e in events:
        a = e["args"]
        op, n = a["op_name"], macs(a["op_name"], a)
        by[op] += n
        ms[op] += e["dur"] / 1000
        # constant weights are packed when the session is made and no longer an
        # input here; a product of two inputs still shows its second matrix
        shapes = [next(iter(t.values())) for t in a.get("input_type_shape", [])]
        if op == "MatMulInteger" and not (len(shapes) > 1 and len(shapes[1]) > 2) and n >= MIN_MACS:
            weights = shapes[0][-1] * next(iter(a["output_type_shape"][0].values()))[-1]
            taken = [taken[0] + 1, taken[1] + n, taken[2] + e["dur"] / 1000, taken[3] + (weights >= MIN_WEIGHTS)]
    return by, ms, taken


def main():
    lib, cache = os.path.abspath(sys.argv[1]), sys.argv[2]
    lines, bad = [], 0
    print("| model | multiply-adds | can take: nodes, multiply-adds, CPU time | takes by default | where the rest is |\n|---|---|---|---|---|")
    for name, repo, rev, file, dims, run in MODELS:
        path = fetch(repo, rev, file, cache)
        by, ms, taken = profile(path, dims, cache)
        total, time = sum(by.values()), sum(ms.values())
        rest = ", ".join(f"{op} {100 * n / total:.0f}%" for op, n in by.most_common(4) if n)
        slow = ", ".join(f"{op} {100 * t / time:.0f}%" for op, t in ms.most_common(4))
        print(f"| {name} | {total / 1e6:.0f} M | {taken[0]}, {100 * taken[1] / total:.0f}%, {100 * taken[2] / time:.0f}% | {taken[3]} "
              f"| by multiply-adds: {rest}; by CPU time ({time:.0f} ms): {slow} |", flush=True)
        if run:
            lines.append((name, path, dims))
    os.environ |= {"RKNPU_FAKE_SOC": "3588"}
    ort.register_execution_provider_library(EP, lib)
    dev = [d for d in ort.get_ep_devices() if d.ep_name == EP][:1]
    for name, path, dims in lines:
        cpu = ort.InferenceSession(path, options(), providers=["CPUExecutionProvider"])
        so = options()
        so.add_provider_for_devices(dev, {"verify": "always", "min_macs": str(MIN_MACS), "min_conv_macs": "0"})
        npu = ort.InferenceSession(path, so)
        f = feeds(cpu, dims)
        same = all(np.array_equal(x, y) for x, y in zip(cpu.run(None, f), npu.run(None, f)))
        out = (ctypes.c_uint64 * 13)()
        ctypes.CDLL(lib).CharsiuEpGetStats(out)
        good = same and out[1] and not out[3] and not out[5]
        bad += not good
        print(f"\n{'PASS' if good else 'FAIL'} {name} through the provider: equal {same}; so far nodes {out[0]}, "
              f"NPU runs {out[1]}, small {out[2]}, fallback {out[3]}, wrong {out[5]}", flush=True)
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
