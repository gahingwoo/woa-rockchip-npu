#!/usr/bin/env python3
"""rknpu_ep in a real ONNX Runtime, every answer against the CPU provider's.

  test_ep.py LIBRARY            the fake library (a simulated RK3588)
  test_ep.py LIBRARY --no-npu   the real one on a machine without the NPU: it
                                must load, say so and stay out of the way
  test_ep.py LIBRARY --board    the real one on a board: the groups that need
                                no simulated fault
  test_ep.py LIBRARY --bench    the time of one MatMulInteger, CPU and NPU, for
                                a better min_weights, and where the NPU's went;
                                then the same of one QLinearConv. bench_conv or
                                bench_matmul after --bench: that one only

Every result is compared bit for bit with numpy's result and with ONNX
Runtime's CPU provider where it has the types. Each group runs in a process of
its own, because the driver's answer and the counters are kept for the life of
one.

SPDX-License-Identifier: GPL-2.0-only
"""
import ctypes
import os
import subprocess
import sys
import threading
import time

import numpy as np
import onnxruntime as ort
from onnx import TensorProto, helper, numpy_helper

EP = "CharsiuExecutionProvider"
STAGES = ("pack_us", "submit_us", "wait_us", "sum_us")
STATS = ("nodes", "npu", "small", "fallback", "checked", "wrong") + STAGES + ("rows", "rows_us", "loop")
rng = np.random.default_rng(7)
failed, no_cpu = [], []


def check(name, good, detail=""):
    if not good:
        failed.append(name)
        print(f"  FAIL {name} {detail}")


def stats():
    out = (ctypes.c_uint64 * len(STATS))()
    ctypes.CDLL(LIB).CharsiuEpGetStats(out)
    return dict(zip(STATS, out))


def register():
    ort.register_execution_provider_library(EP, LIB)
    return [d for d in ort.get_ep_devices() if d.ep_name == EP]


def session(model, npu, level="BASIC", threads=0, **opts):
    so = ort.SessionOptions()
    so.intra_op_num_threads = threads           # 0: ONNX Runtime's choice
    so.log_severity_level = 3
    # basic: what a provider sees, and no CPU-only fusion on either side
    so.graph_optimization_level = getattr(ort.GraphOptimizationLevel, "ORT_ENABLE_" + level)
    if not npu:
        return ort.InferenceSession(model, so, providers=["CPUExecutionProvider"])
    so.add_provider_for_devices(DEVICES[:1], {k: str(v) for k, v in opts.items() if v is not None})
    return ort.InferenceSession(model, so)


def model(nodes, inputs, outputs, consts):
    graph = helper.make_graph(nodes, "g", inputs, outputs,
                              [numpy_helper.from_array(np.asarray(v), k) for k, v in consts.items()])
    m = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)])
    m.ir_version = 8
    return m.SerializeToString()


def onnx_type(a):
    return helper.np_dtype_to_tensor_dtype(a.dtype)


def matmul_integer(a, b, za, zb, free_dims=True, za_const=False):
    """-> (model, feeds, expected); za and zb arrays or None"""
    consts, feeds, inputs = {"B": b}, {"A": a}, []
    dims = [f"d{i}" for i in range(a.ndim - 1)] + [a.shape[-1]] if free_dims else a.shape
    inputs.append(helper.make_tensor_value_info("A", onnx_type(a), dims))
    names = ["A", "B", "", ""]
    if za is not None:
        names[2] = "za"
        if za_const:
            consts["za"] = za
        else:
            feeds["za"] = za
            inputs.append(helper.make_tensor_value_info("za", onnx_type(za), za.shape))
    if zb is not None:
        names[3] = "zb"
        consts["zb"] = zb
    while names[-1] == "":
        names.pop()
    out = helper.make_tensor_value_info("Y", TensorProto.INT32, None)
    m = model([helper.make_node("MatMulInteger", names, ["Y"])], inputs, [out], consts)
    # exact: whole numbers of at most 255 * 255 * 65536, far below 2^53. And a
    # float64 product goes to numpy's BLAS; an int64 one takes minutes when large
    wide = a.astype(np.float64) - (0 if za is None else za.astype(np.float64))
    want = wide @ (b.astype(np.float64) - (0 if zb is None else zb.astype(np.float64)))
    return m, feeds, want.astype(np.int64).astype(np.int32)


def codes(dtype, shape):
    i = np.iinfo(dtype)
    return np.asarray(rng.integers(i.min, i.max + 1, shape, dtype), dtype)


def exact(name, m, feeds, want, cpu_too=True, **opts):
    opts.setdefault("min_macs", 0)
    s_ = session(m, True, **opts)
    got = s_.run(None, feeds)[0]
    if opts.get("verify") == "rows":            # the first run is checked whole, the next one's first rows
        got = s_.run(None, feeds)[0]
    level = opts.get("level", "BASIC")
    check(name, got.dtype == want.dtype and got.shape == want.shape, f"{got.shape} {want.shape}")
    check(name + " (numpy)", np.array_equal(got, want), f"{np.sum(got != want)} cells")
    if not cpu_too:
        no_cpu.append(name)
        return got
    try:
        cpu = session(m, False, level).run(None, feeds)[0]
        check(name + " (CPU provider)", np.array_equal(got, cpu), f"{np.sum(got != cpu)} cells")
    except Exception as e:                      # 1.23's CPU provider lacks some type pairs
        if "NOT_IMPLEMENTED" not in str(e):
            raise
        no_cpu.append(name)
    return got


def group_exact():
    n = 0
    for ta in (np.uint8, np.int8):
        for tb in (np.uint8, np.int8):
            for shape, cols in (((1, 1, 32), 32), ((1, 7, 384), 384), ((2, 65, 384), 1536),
                                ((130, 1025), 40), ((1, 3, 5, 33), 7), ((300, 64), 1), ((390, 1030), 70),
                                ((9, 2100), 100)):
                a, b = codes(ta, shape), codes(tb, (shape[-1], cols))
                for za, zb in ((None, None), (codes(ta, ()), codes(tb, ())),
                               (codes(ta, (1,)), codes(tb, (cols,))), (None, codes(tb, (1,)))):
                    zs = f"{None if za is None else za.shape} {None if zb is None else zb.shape}"
                    exact(f"{ta.__name__} {shape} x {tb.__name__} {cols}, zero points {zs}",
                          *matmul_integer(a, b, za, zb, free_dims=n % 2 == 0, za_const=n % 3 == 0),
                          cores=1 + n % 3, verify="off")
                    n += 1
    for fill in (0, 255):
        a, b = np.full((5, 2048), fill, np.uint8), np.full((2048, 40), fill, np.uint8)
        exact(f"all {fill}", *matmul_integer(a, b, np.asarray(255 - fill, np.uint8), None), verify="off")
        n += 1
    s = stats()
    check("every node on the NPU", s["nodes"] == n and s["npu"] == n and not s["fallback"], s)
    # no rows at all
    got = exact("no rows", *matmul_integer(np.zeros((1, 0, 64), np.uint8), codes(np.int8, (64, 32)), None, None))
    check("no rows, shape", got.shape == (1, 0, 32))


def group_left_alone():
    a, b = codes(np.uint8, (6, 64)), codes(np.int8, (64, 96))
    # one zero point a row
    m, feeds, want = matmul_integer(a, b, None, None)
    out = [helper.make_tensor_value_info("Y", TensorProto.INT32, None)]
    ain = helper.make_tensor_value_info("A", TensorProto.UINT8, [6, 64])
    bin_ = helper.make_tensor_value_info("B", TensorProto.INT8, [64, 96])
    exact("B is not constant", model([helper.make_node("MatMulInteger", ["A", "B"], ["Y"])], [ain, bin_], out, {}),
          {"A": a, "B": b}, want)
    f = codes(np.int8, (64, 96)).astype(np.float32)
    x = rng.standard_normal((6, 64)).astype(np.float32)
    fm = model([helper.make_node("MatMul", ["A", "B"], ["Y"])],
               [helper.make_tensor_value_info("A", TensorProto.FLOAT, [6, 64])],
               [helper.make_tensor_value_info("Y", TensorProto.FLOAT, None)], {"B": f})
    got, cpu = session(fm, True, min_macs=0).run(None, {"A": x})[0], session(fm, False).run(None, {"A": x})[0]
    check("float MatMul", np.array_equal(got, cpu))
    exact("below min_macs", m, feeds, want, min_macs=10**12)
    exact("below min_weights", m, feeds, want, min_weights=64 * 96 + 1)
    exact("the default", m, feeds, want, min_macs=None)
    check("nothing taken", stats()["nodes"] == 0, stats())
    # taken for its unknown rows, then too small in the run
    exact("too small in the run", m, feeds, want, min_macs=100 * 64 * 96)
    s = stats()
    check("computed on the CPU", s["nodes"] == 1 and s["small"] == 1 and not s["npu"], s)
    exact("the default, large weights", *matmul_integer(codes(np.uint8, (3, 2048)), codes(np.int8, (2048, 2048)),
                                                        None, None), min_macs=None)
    check("4 M weights are taken by default", stats()["npu"] == 1, stats())
    for bad in ({"cores": 4}, {"min_macs": "x"}, {"min_weights": "x"}, {"verify": "maybe"}):
        # 1.23's Python package says the error, then makes a session without the provider
        before = stats()["nodes"]
        try:
            session(m, True, **({"min_macs": 0} | bad))
            check(f"{bad} is refused", stats()["nodes"] == before)
        except Exception as e:
            check(f"{bad} is refused", "charsiu:" in str(e), e)


def mlp():
    """two dynamically quantised layers, as quantize_dynamic writes them"""
    nodes, consts, x = [], {}, "X"
    for i, (k, n) in enumerate(((384, 768), (768, 384))):
        w = codes(np.int8, (k, n))
        consts |= {f"W{i}": w, f"s{i}": np.float32(0.0007), f"z{i}": np.int8(0)}
        nodes += [helper.make_node("DynamicQuantizeLinear", [x], [f"q{i}", f"qs{i}", f"qz{i}"]),
                  helper.make_node("MatMulInteger", [f"q{i}", f"W{i}", f"qz{i}", f"z{i}"], [f"m{i}"]),
                  helper.make_node("Cast", [f"m{i}"], [f"c{i}"], to=TensorProto.FLOAT),
                  helper.make_node("Mul", [f"qs{i}", f"s{i}"], [f"ss{i}"]),
                  helper.make_node("Mul", [f"c{i}", f"ss{i}"], [f"y{i}"])]
        x = f"y{i}"
        if i == 0:
            nodes.append(helper.make_node("Relu", [x], ["r0"]))
            x = "r0"
    return model(nodes, [helper.make_tensor_value_info("X", TensorProto.FLOAT, ["b", "s", 384])],
                 [helper.make_tensor_value_info(x, TensorProto.FLOAT, None)], consts)


def group_network():
    m = mlp()
    x = rng.standard_normal((2, 40, 384)).astype(np.float32)
    want = session(m, False).run(None, {"X": x})[0]
    npu = session(m, True, min_macs=0)
    check("the network", np.array_equal(npu.run(None, {"X": x})[0], want))
    s = stats()
    check("both layers on the NPU, each checked once", (s["nodes"], s["npu"], s["checked"], s["wrong"]) == (2, 2, 2, 0), s)

    # ONNX Runtime's default: its own fusions come after the provider's choice
    y = session(m, True, "ALL", min_macs=0).run(None, {"X": x})[0]
    check("every optimisation on", np.allclose(y, want, rtol=1e-5, atol=1e-5) and stats()["nodes"] == 4, stats())

    # one session from four threads, a second session beside it
    other = session(m, True, min_macs=0)
    answers = []

    def work(s_):
        for _ in range(5):
            answers.append(np.array_equal(s_.run(None, {"X": x})[0], want))
    threads = [threading.Thread(target=work, args=(s_,)) for s_ in (npu, npu, other, other)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    check("threads", len(answers) == 20 and all(answers))
    del npu
    check("the second session alone", np.array_equal(other.run(None, {"X": x})[0], want))
    del other
    check("opened again", np.array_equal(session(m, True, min_macs=0).run(None, {"X": x})[0], want))
    check("no fallback", stats()["fallback"] == 0, stats())


# ---- convolutions

def conv_sums(x, w, zx, zw, strides, pads, bias=None):
    """ONNX's ConvInteger: int32 that wraps. zw: one value or one a kernel"""
    a = x.astype(np.float64) - float(np.ravel(zx)[0])
    k = w.astype(np.float64) - np.reshape(np.asarray(zw, np.float64), (-1, 1, 1, 1))
    a = np.pad(a, ((0, 0), (0, 0), (pads[0], pads[2]), (pads[1], pads[3])))
    win = np.lib.stride_tricks.sliding_window_view(a, w.shape[2:], axis=(2, 3))[:, :, ::strides[0], ::strides[1]]
    n, c, oh, ow = win.shape[:4]
    # a matrix product of whole numbers below 2^53
    flat = np.ascontiguousarray(win.transpose(0, 2, 3, 1, 4, 5)).reshape(n * oh * ow, -1)
    y = (flat @ k.reshape(len(w), -1).T).reshape(n, oh, ow, len(w)).transpose(0, 3, 1, 2).astype(np.int64)
    return (y + (0 if bias is None else bias.reshape(-1, 1, 1))).astype(np.int32)


def requantised(sums, sx, sw, sy, zy):
    """ONNX Runtime's: floats, half to even, then the zero point, then the type's ends"""
    scale = np.float32(sx) * np.asarray(sw, np.float32) / np.float32(sy)
    y = np.rint(sums.astype(np.float32) * np.reshape(scale, (-1, 1, 1)))
    i = np.iinfo(zy.dtype)
    return np.clip(y.astype(np.float64) + int(zy), i.min, i.max).astype(zy.dtype)


def conv_integer(x, w, zx, zw, attrs, pads, za_const=True):
    consts, feeds = {"W": w}, {"X": x}
    inputs = [helper.make_tensor_value_info("X", onnx_type(x), ["images", *x.shape[1:]])]
    names = ["X", "W", "", ""]
    if zx is not None:
        names[2] = "zx"
        if za_const:
            consts["zx"] = zx
        else:
            feeds["zx"] = zx
            inputs.append(helper.make_tensor_value_info("zx", onnx_type(zx), zx.shape))
    if zw is not None:
        names[3] = "zw"
        consts["zw"] = zw
    while names[-1] == "":
        names.pop()
    m = model([helper.make_node("ConvInteger", names, ["Y"], **attrs)], inputs,
              [helper.make_tensor_value_info("Y", TensorProto.INT32, None)], consts)
    return m, feeds, conv_sums(x, w, 0 if zx is None else zx, 0 if zw is None else zw, attrs.get("strides", (1, 1)), pads)


def sensible(sums, sx, sw, y_type):
    """an output scale and zero point that use the type's range, and go a little over its ends"""
    top = np.abs(sums * (np.float64(sx) * np.reshape(sw, (-1, 1, 1)))).max()
    return np.float32(max(top, 1e-6) / 100), y_type(rng.integers(np.iinfo(y_type).min // 2 + 40, 90))


def qlinear_conv(x, w, zx, zw, sx, sw, y_type, attrs, pads, bias=None, qdq=False):
    sums = conv_sums(x, w, zx, zw, attrs.get("strides", (1, 1)), pads, bias)
    sy, zy = sensible(sums, sx, sw, y_type)
    want = requantised(sums, sx, sw, sy, zy)
    consts = {"W": w, "sx": np.float32(sx), "zx": zx, "sw": sw, "zw": zw, "sy": sy, "zy": zy}
    if bias is not None:
        consts["B"] = bias
    if qdq:
        nodes = [helper.make_node("DequantizeLinear", ["X", "sx", "zx"], ["xf"]),
                 helper.make_node("DequantizeLinear", ["W", "sw", "zw"], ["wf"], axis=0)]
        if bias is not None:
            consts["sb"] = np.float32(sx) * np.asarray(sw, np.float32)
            nodes.append(helper.make_node("DequantizeLinear", ["B", "sb"], ["bf"], axis=0))
        nodes += [helper.make_node("Conv", ["xf", "wf"] + ["bf"] * (bias is not None), ["yf"], **attrs),
                  helper.make_node("QuantizeLinear", ["yf", "sy", "zy"], ["Y"])]
    else:
        nodes = [helper.make_node("QLinearConv", ["X", "sx", "zx", "W", "sw", "zw", "sy", "zy"] +
                                  ["B"] * (bias is not None), ["Y"], **attrs)]
    m = model(nodes, [helper.make_tensor_value_info("X", onnx_type(x), x.shape)],
              [helper.make_tensor_value_info("Y", onnx_type(zy), None)], consts)
    return m, {"X": x}, want


def some_conv(i):
    """a random shape the NPU takes -> images, c, h, w, n, attributes, pads (top, left, bottom, right)"""
    kh, kw = ((1, 1), (3, 3), (5, 5), (1, 7), (3, 2), (7, 7), (2, 4))[i % 7]
    c, n = int(rng.integers(1, 100)), int(rng.integers(1, 140))
    h, w = int(rng.integers(kh, 40)), int(rng.integers(kw, 40))
    attrs, pads = {}, (0, 0, 0, 0)
    strides = [int(v) for v in rng.integers(1, 4, 2)]
    if i % 5:
        attrs["strides"] = strides
    if i % 4:
        pads = tuple(int(rng.integers(0, k)) for k in (kh, kw, kh, kw))
        attrs["pads"] = pads
    elif i % 8 == 4:
        attrs["auto_pad"] = "SAME_LOWER" if i % 16 == 4 else "SAME_UPPER"
        total = [max((-(-size // s) - 1) * s + k - size, 0)
                 for size, s, k in zip((h, w), attrs.get("strides", (1, 1)), (kh, kw))]
        small, large = [t // 2 for t in total], [t - t // 2 for t in total]
        pads = tuple(large + small if attrs["auto_pad"] == "SAME_LOWER" else small + large)
    if i % 3:
        attrs["kernel_shape"] = (kh, kw)
    return 1 + 2 * (i % 9 == 0), c, h, w, n, attrs, pads, (kh, kw)


def group_conv():
    runs = nodes = 0
    for i in range(108):
        images, c, h, w, n, attrs, pads, kernel = some_conv(i)
        ta, tb = ((np.uint8, np.int8), (np.uint8, np.uint8), (np.int8, np.int8), (np.int8, np.uint8))[i // 3 % 4]
        x, k = codes(ta, (images, c, h, w)), codes(tb, (n, c, *kernel))
        name = f"{ta.__name__} {x.shape} x {tb.__name__} {k.shape} {attrs}"
        each = i % 2 == 1                       # a scale, or a zero point, for each kernel
        bias = None if i % 4 == 0 else rng.integers(-200000, 200000, n, np.int32)
        opts = {"min_conv_macs": 0, "cores": 1 + i % 3, "verify": ("off", "rows")[i % 2]}
        zx = codes(ta, ())
        if i % 3 == 0:
            zx, zw = ((None, None), (zx, codes(tb, ())), (codes(ta, (1,)), codes(tb, (1,))), (None, codes(tb, (n,))))[i // 12 % 4]
            # the CPU provider takes one zero point for all the kernels
            exact("ConvInteger " + name, *conv_integer(x, k, zx, zw, attrs, pads, za_const=i % 2 == 0),
                  cpu_too=zw is None or zw.size == 1, **opts)
        else:
            qdq = i % 3 == 2 and not (ta == np.int8 and tb == np.uint8)
            y_type = ta if qdq or i % 5 else {np.uint8: np.int8, np.int8: np.uint8}[ta]
            sw = (rng.uniform(0.001, 0.02, n) if each else np.asarray(0.004)).astype(np.float32)
            zw = np.zeros(n, tb) if tb == np.int8 else np.full(n, rng.integers(100, 150), tb)
            m, feeds, want = qlinear_conv(x, k, zx, zw if each else zw[0], 0.02, sw, y_type, attrs, pads, bias, qdq)
            # the CPU provider makes a QLinearConv of a QDQ group only with its own optimisations
            exact(("QDQ " if qdq else "QLinearConv ") + name, m, feeds, want,
                  level="EXTENDED" if qdq else "BASIC", **opts)
        nodes += 1
        runs += images * (1 + i % 2)
    s = stats()
    check("every convolution on the NPU", s["nodes"] == nodes and s["npu"] == runs and not s["fallback"], s)
    check("first rows checked, none wrong", s["rows"] > 100 and not s["wrong"], s)

    # the ends of the types, and halves: 0.5 a step, so that half of all cells lie between two codes
    x, k = codes(np.uint8, (1, 8, 20, 20)), rng.integers(-3, 4, (40, 8, 3, 3), np.int8)
    sums = conv_sums(x, k, 128, 0, (1, 1), (0, 0, 0, 0))
    for sy, zy in ((2.0, np.uint8(128)), (2.0, np.int8(-3)), (64.0, np.uint8(0)), (1e-6, np.uint8(7)), (1e6, np.int8(7))):
        consts = {"W": k, "sx": np.float32(1), "zx": np.uint8(128), "sw": np.float32(1), "zw": np.int8(0),
                  "sy": np.float32(sy), "zy": zy}
        m = model([helper.make_node("QLinearConv", ["X", "sx", "zx", "W", "sw", "zw", "sy", "zy"], ["Y"])],
                  [helper.make_tensor_value_info("X", TensorProto.UINT8, x.shape)],
                  [helper.make_tensor_value_info("Y", onnx_type(zy), None)], consts)
        exact(f"rounding, scale {sy}, zero point {zy}", m, {"X": x}, requantised(sums, 1, 1, sy, zy), min_conv_macs=0)
    for fill in (0, 255):
        x, k = np.full((1, 64, 9, 9), fill, np.uint8), np.full((32, 64, 5, 5), fill, np.uint8)
        exact(f"all {fill}", *conv_integer(x, k, np.uint8(255 - fill), np.uint8(255 - fill), {"pads": (2,) * 4}, (2,) * 4),
              min_conv_macs=0)
    # the shapes of --bench, two that are long one way, and a 1x1 kernel over an image cut by rows
    for c, h, w, n, size, stride, pad in CONVS + ((32, 300, 4, 32, 3, 1, 1), (32, 3, 700, 32, 3, 1, 1),
                                                  (256, 40, 40, 64, 1, 1, 0)):
        x, k = codes(np.uint8, (1, c, h, w)), codes(np.int8, (n, c, size, size))
        exact(f"{c} x {h} x {w}, {n} kernels", *qlinear_conv(
            x, k, np.uint8(120), np.zeros(n, np.int8), 0.02, rng.uniform(0.001, 0.02, n).astype(np.float32), np.uint8,
            {"strides": (stride,) * 2, "pads": (pad,) * 4}, (pad,) * 4, rng.integers(-9999, 9999, n, np.int32)),
            min_conv_macs=0, verify="rows", conv_threads="all" if h > w or size == 1 or h == 80 else "one")
    check("no fallback", not stats()["fallback"], stats())


# c, h, w, kernels, their size, stride, border: what convtest --bench measured first
CONVS = ((64, 40, 40, 64, 3, 1, 1), (64, 80, 80, 64, 3, 1, 1), (128, 28, 28, 256, 3, 2, 1),
         (256, 14, 14, 320, 3, 1, 1), (3, 224, 224, 64, 7, 2, 3))
MEASURED = CONVS + ((64, 20, 20, 64, 3, 1, 1), (64, 28, 28, 64, 3, 1, 1), (128, 40, 40, 128, 1, 1, 0),
                    (256, 40, 40, 256, 1, 1, 0), (3, 320, 320, 32, 3, 2, 1))
WON = CONVS[:4]


def bench_conv_model(c, h, w, n, size, stride, pad):
    x, k = codes(np.uint8, (1, c, h, w)), codes(np.int8, (n, c, size, size))
    return qlinear_conv(x, k, np.uint8(120), np.zeros(n, np.int8), 0.02, rng.uniform(0.001, 0.02, n).astype(np.float32),
                        np.uint8, {"strides": (stride,) * 2, "pads": (pad,) * 4}, (pad,) * 4,
                        rng.integers(-9999, 9999, n, np.int32))


def group_conv_left_alone():
    x = codes(np.uint8, (1, 8, 12, 12))
    k = codes(np.uint8, (16, 8, 3, 3))          # 1.23's CPU provider has ConvInteger for uint8 alone
    zero = np.uint8(9), np.uint8(0)
    m, feeds, want = conv_integer(x, k, *zero, {}, (0,) * 4)
    small = qlinear_conv(x, k, *zero, 0.02, np.float32(0.01), np.uint8, {}, (0,) * 4)
    exact("ConvInteger, the default", m, feeds, want)
    exact("QLinearConv, the default", *small)
    exact("below min_conv_macs", m, feeds, want, min_conv_macs=16 * 100 * 72 + 1)
    check("small ones are left", stats()["nodes"] == 0, stats())

    def odd(name, k_, node, shape=x.shape, feeds_=None, consts=None):
        m_ = model([helper.make_node("ConvInteger", ["X", "W", "zx"], ["Y"], **node)],
                   [helper.make_tensor_value_info("X", TensorProto.UINT8, shape)] +
                   ([] if consts is None else [helper.make_tensor_value_info("W", TensorProto.UINT8, k_.shape)]),
                   [helper.make_tensor_value_info("Y", TensorProto.INT32, None)],
                   {"W": k_, "zx": zero[0]} if consts is None else consts)
        feeds_ = {"X": x if feeds_ is None else feeds_} | ({} if consts is None else {"W": k_})
        got, cpu = (session(m_, npu, **({"min_conv_macs": 0} if npu else {})).run(None, feeds_)[0] for npu in (True, False))
        check(name, np.array_equal(got, cpu))
    odd("two groups", k[:, :4], {"group": 2})
    odd("depthwise", k[:8, :1], {"group": 8})
    odd("dilated", k, {"dilations": (2, 2)})
    odd("stride 8", k, {"strides": (8, 8)})
    odd("one dimension", k[:, :, 0], {}, (1, 8, 12), x[:, :, 0])
    odd("a border as wide as the kernel", k, {"pads": (3, 0, 0, 0)})
    odd("height and width not known", k, {}, (1, 8, "h", "w"))
    odd("the kernels are an input", k, {}, consts={"zx": zero[0]})
    fm = model([helper.make_node("Conv", ["X", "W"], ["Y"])],
               [helper.make_tensor_value_info("X", TensorProto.FLOAT, x.shape)],
               [helper.make_tensor_value_info("Y", TensorProto.FLOAT, None)], {"W": k.astype(np.float32)})
    got, cpu = (session(fm, npu, **({"min_conv_macs": 0} if npu else {})).run(None, {"X": x.astype(np.float32)})[0]
                for npu in (True, False))
    check("float Conv", np.array_equal(got, cpu))
    # many cells for little arithmetic: 88 M, but the CPU would mostly carry bytes
    big = bench_conv_model(3, 640, 640, 32, 3, 2, 1)
    exact("3 x 640 x 640, the default", *big)
    check("nothing taken", stats()["nodes"] == 0, stats())
    # the default is where the NPU won on a board, and not where it lost: docs/dev/onnx.md
    for verify in ("off", None):
        for shape in MEASURED:
            before = stats()["nodes"]
            exact(f"{shape}, verify {verify}", *bench_conv_model(*shape), verify=verify)
            check(f"{shape}, verify {verify}: {'taken' if shape in WON else 'left'} by default",
                  stats()["nodes"] - before == (shape in WON), stats())
    for bad in ({"min_conv_macs": "x"}, {"conv_threads": 2}):
        before = stats()["nodes"]
        try:
            session(m, True, **({"min_conv_macs": 0} | bad))
            check(f"{bad} is refused", stats()["nodes"] == before)
        except Exception as e:
            check(f"{bad} is refused", "charsiu:" in str(e), e)


def convnet(qdq):
    """convolutions among other operators, with a branch and an Add, a MatMul at the end: as
    quantize_static writes them (qdq), or quantize_dynamic"""
    nodes, consts, shape = [], {"sx": np.float32(0.02), "zx": np.uint8(118)}, {}

    def conv(x, y, c, n, size, stride=1, relu=False):
        pads = (size // 2,) * 4
        k = codes(np.int8 if qdq else np.uint8, (n, c, size, size))
        attrs = {"pads": pads, "strides": (stride,) * 2, "kernel_shape": (size, size)}
        if qdq:
            sw = rng.uniform(0.0005, 0.001, n).astype(np.float32)
            consts.update({f"W{y}": k, f"sw{y}": sw, f"zw{y}": np.zeros(n, np.int8), f"sb{y}": np.float32(0.02) * sw,
                           f"B{y}": rng.integers(-3000, 3000, n, np.int32), f"zb{y}": np.zeros(n, np.int32)})
            nodes.extend([helper.make_node("DequantizeLinear", [f"W{y}", f"sw{y}", f"zw{y}"], [f"wf{y}"], axis=0),
                          helper.make_node("DequantizeLinear", [f"B{y}", f"sb{y}", f"zb{y}"], [f"bf{y}"], axis=0),
                          helper.make_node("Conv", [x, f"wf{y}", f"bf{y}"], [f"c{y}"], **attrs)])
            quantise(f"c{y}", y)
        else:
            consts.update({f"W{y}": k, f"zw{y}": np.uint8(125), f"sw{y}": np.float32(0.0007)})
            nodes.extend([helper.make_node("DynamicQuantizeLinear", [x], [f"q{y}", f"qs{y}", f"qz{y}"]),
                          helper.make_node("ConvInteger", [f"q{y}", f"W{y}", f"qz{y}", f"zw{y}"], [f"i{y}"], **attrs),
                          helper.make_node("Cast", [f"i{y}"], [f"if{y}"], to=TensorProto.FLOAT),
                          helper.make_node("Mul", [f"qs{y}", f"sw{y}"], [f"s{y}"]),
                          helper.make_node("Mul", [f"if{y}", f"s{y}"], [f"m{y}"]),
                          helper.make_node("Relu", [f"m{y}"], [y])])

    def quantise(x, y):
        nodes.extend([helper.make_node("QuantizeLinear", [x, "sx", "zx"], [f"{y}q"]),
                      helper.make_node("DequantizeLinear", [f"{y}q", "sx", "zx"], [y])])
    if qdq:
        quantise("X", "x0")
    else:
        nodes.append(helper.make_node("Identity", ["X"], ["x0"]))
    conv("x0", "a", 3, 24, 5, 2)
    conv("a", "b", 24, 48, 3)
    conv("a", "c", 24, 48, 1)                   # beside b, from the same tensor
    nodes.append(helper.make_node("Add", ["b", "c"], ["add"]))
    if qdq:
        quantise("add", "d")
    else:
        nodes.append(helper.make_node("Identity", ["add"], ["d"]))
    nodes.append(helper.make_node("MaxPool", ["d"], ["p"], kernel_shape=(2, 2), strides=(2, 2)))
    if qdq:
        quantise("p", "e")
    else:
        nodes.append(helper.make_node("Identity", ["p"], ["e"]))
    conv("e", "f", 48, 70, 3, 2)
    consts["L"] = rng.standard_normal((70, 10)).astype(np.float32)
    nodes += [helper.make_node("GlobalAveragePool", ["f"], ["g"]), helper.make_node("Flatten", ["g"], ["h"]),
              helper.make_node("MatMul", ["h", "L"], ["Y"])]
    return model(nodes, [helper.make_tensor_value_info("X", TensorProto.FLOAT, ["images", 3, 36, 44])],
                 [helper.make_tensor_value_info("Y", TensorProto.FLOAT, None)], consts)


def group_conv_network():
    taken = 0
    for qdq in (False, True):
        m = convnet(qdq)
        x = rng.standard_normal((2, 3, 36, 44)).astype(np.float32)
        what = "QDQ" if qdq else "ConvInteger"
        # the CPU provider rounds a QDQ group as QLinearConv only where its own fusion ran
        level = "EXTENDED" if qdq else "BASIC"
        want = session(m, False, level).run(None, {"X": x})[0]
        npu = session(m, True, level, min_conv_macs=0)
        taken += 4
        check(f"{what}: four convolutions are taken", stats()["nodes"] == taken, stats())
        check(f"{what}: the network", np.array_equal(npu.run(None, {"X": x})[0], want))
        cpu = session(m, False, "ALL").run(None, {"X": x})[0]
        y = session(m, True, "ALL", min_conv_macs=0).run(None, {"X": x})[0]
        taken += 4
        check(f"{what}: every optimisation on", np.allclose(y, cpu, rtol=1e-5, atol=1e-5) and stats()["nodes"] == taken, stats())

        other = session(m, True, level, min_conv_macs=0, verify="off")
        taken += 4
        answers = []

        def work(s_):
            for _ in range(5):
                answers.append(np.array_equal(s_.run(None, {"X": x})[0], want))
        threads = [threading.Thread(target=work, args=(s_,)) for s_ in (npu, npu, other, other)]
        [t.start() for t in threads]
        [t.join() for t in threads]
        check(f"{what}: threads", len(answers) == 20 and all(answers), answers)
        del npu
        check(f"{what}: the second session alone", np.array_equal(other.run(None, {"X": x})[0], want))
        del other
    s = stats()
    check("no fallback", not s["fallback"] and not s["wrong"] and s["checked"] == 16, s)


def group_conv_job_fails():
    m = convnet(True)
    x = rng.standard_normal((2, 3, 36, 44)).astype(np.float32)
    want = session(m, False, "EXTENDED").run(None, {"X": x})[0]
    s_ = session(m, True, "EXTENDED", min_conv_macs=0)
    for i in range(3):
        check(f"run {i} after a failed job", np.array_equal(s_.run(None, {"X": x})[0], want))
    s = stats()
    check("the CPU took over", s["nodes"] == 4 and s["fallback"] >= 16 and s["npu"] >= 1, s)


def group_conv_wrong_result():
    m = convnet(True)
    x = rng.standard_normal((1, 3, 36, 44)).astype(np.float32)
    want = session(m, False, "EXTENDED").run(None, {"X": x})[0]
    s_ = session(m, True, "EXTENDED", min_conv_macs=0, verify="always")
    for i in range(3):
        check(f"run {i}, a wrong bit from the NPU", np.array_equal(s_.run(None, {"X": x})[0], want))
    s = stats()
    check("it was caught", s["wrong"] == 1 and s["fallback"] >= 1, s)


def rare_error(row, seen):
    """one sum wrong in the 150th of 200 runs, in the second of three tasks that share the image by rows: the first
    rows of each task are checked on every run, and nothing else is"""
    x, k = codes(np.uint8, (1, 32, 300, 4)), codes(np.int8, (32, 32, 3, 3))
    m, feeds, want = conv_integer(x, k, np.uint8(9), None, {"pads": (1,) * 4}, (1,) * 4)
    s_ = session(m, True, min_conv_macs=0, cores=1)
    bad = [(i, np.argwhere(y != want)) for i, y in ((i, s_.run(None, feeds)[0]) for i in range(1, 201))
           if not np.array_equal(y, want)]
    s = stats()
    if seen:
        check(f"row {row} of a later task: every answer is right", not bad, bad)
        check("it was caught, and the CPU went on", (s["npu"], s["wrong"], s["fallback"]) == (149, 1, 50), s)
    else:
        check(f"row {row} of a later task: one wrong sum in one answer", len(bad) == 1 and bad[0][0] == 150 and
              len(bad[0][1]) == 1 and bad[0][1][0][2] > 2, bad)
        check("and nobody saw it", (s["npu"], s["wrong"]) == (200, 0), s)


def group_conv_row0():
    rare_error(0, True)


def group_conv_row1():
    rare_error(1, True)


def group_conv_row2():
    """the control, and the check's limit"""
    rare_error(2, False)


def group_conv_wrong_unchecked():
    """the control: one wrong bit in one sum, seen when nobody checks"""
    x, k = codes(np.uint8, (1, 8, 12, 12)), codes(np.int8, (16, 8, 3, 3))
    m, feeds, want = conv_integer(x, k, np.uint8(9), None, {}, (0,) * 4)
    got = session(m, True, min_conv_macs=0, verify="off").run(None, feeds)[0]
    check("the test can see a wrong result", np.sum(got != want) == 1, f"{np.sum(got != want)} cells")


def group_policy():
    """a program that asks for "an NPU if there is one", not for this provider

    DEFAULT is "prefer the CPU" (ONNX Runtime's provider_policy_context.cc,
    1.23.2 and 1.32.0). It takes the first provider of the CPU device, which is
    ours under rknpu.sys, where there is no NPU device to go with. Under
    rknpumcdm.sys there is one, and DEFAULT leaves it alone."""
    m = mlp()
    x = rng.standard_normal((1, 8, 384)).astype(np.float32)
    want = session(m, False).run(None, {"X": x})[0]
    on_npu = DEVICES[0].device.type == ort.OrtHardwareDeviceType.NPU
    print(f"  the provider's device: {DEVICES[0].device.type}")
    for policy in ("PREFER_NPU", "MAX_EFFICIENCY", "DEFAULT"):
        runs = 0 if policy == "DEFAULT" and on_npu else 2
        so = ort.SessionOptions()
        so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        so.add_session_config_entry(f"ep.{EP.lower()}.min_macs", "0")
        so.set_provider_selection_policy(getattr(ort.OrtExecutionProviderDevicePolicy, policy))
        before = stats()["npu"]
        check(policy, np.array_equal(ort.InferenceSession(m, so).run(None, {"X": x})[0], want))
        check(f"{policy}: {runs} products on the NPU", stats()["npu"] == before + runs, stats())


def group_job_fails():
    m = mlp()
    x = rng.standard_normal((1, 300, 384)).astype(np.float32)
    want = session(m, False).run(None, {"X": x})[0]
    s_ = session(m, True, min_macs=0)
    for i in range(3):
        check(f"run {i} after a failed job", np.array_equal(s_.run(None, {"X": x})[0], want))
    s = stats()
    check("the CPU took over", s["fallback"] >= 5 and s["npu"] <= 1, s)


def group_wrong_result():
    m = mlp()
    x = rng.standard_normal((1, 16, 384)).astype(np.float32)
    want = session(m, False).run(None, {"X": x})[0]
    s_ = session(m, True, min_macs=0, verify="always")
    for i in range(3):
        check(f"run {i}, a wrong bit from the NPU", np.array_equal(s_.run(None, {"X": x})[0], want))
    s = stats()
    check("it was caught", s["wrong"] == 1 and s["fallback"] >= 1, s)


def group_wrong_unchecked():
    """the control: the same wrong bit must reach the output when nobody checks"""
    a, b = codes(np.uint8, (16, 64)), codes(np.int8, (64, 96))
    m, feeds, want = matmul_integer(a, b, None, None)
    got = session(m, True, min_macs=0, verify="off").run(None, feeds)[0]
    check("the test can see a wrong result", np.sum(got != want) == 1, f"{np.sum(got != want)} cells")


def group_no_npu():
    check("no device is offered", not DEVICES, DEVICES)
    m = mlp()
    x = rng.standard_normal((1, 4, 384)).astype(np.float32)
    check("the program still runs", session(m, False).run(None, {"X": x})[0].shape == (1, 4, 384))


def group_bench_matmul():
    """OrtSession.run's time, medians of 20; the stages are means of all runs"""
    rows_ = (1, 8, 32, 128, 512)
    wins = {}
    print("  rows x K x N: CPU provider ms, NPU ms (of it pack, submit, wait, sum), CPU / NPU, NPU ms on one CPU thread")
    for k, n in ((384, 384), (576, 1536), (1024, 1024), (768, 3072), (1536, 2048), (1024, 4096), (2048, 2048),
                 (1024, 8192)):
        b = codes(np.int8, (k, n))
        for rows in rows_:
            m, feeds, want = matmul_integer(codes(np.uint8, (rows, k)), b, None, None)
            ms = []
            for npu, threads in ((False, 0), (True, 0), (True, 1)):
                s_ = session(m, npu, threads=threads, **({"min_macs": 0, "verify": "off"} if npu else {}))
                before, t = stats(), []
                for _ in range(21):
                    t0 = time.perf_counter()
                    got = s_.run(None, feeds)[0]
                    t.append((time.perf_counter() - t0) * 1e3)
                check(f"{rows} x {k} x {n}, {'NPU' if npu else 'CPU'}", np.array_equal(got, want))
                ms.append(sorted(t[1:])[10])
                if npu and not threads:
                    after = stats()
                    part = ", ".join(f"{(after[x] - before[x]) / 21e3:.3f}" for x in STAGES)
                del s_                          # and its threads, which would spin beside the next one's
            wins[k * n, rows] = ms[1] < ms[0]
            print(f"  {rows} x {k} x {n} = {rows * k * n / 1e6:.1f} M: {ms[0]:.3f}, {ms[1]:.3f} ({part}), "
                  f"{ms[0] / ms[1]:.2f}, {ms[2]:.3f}", flush=True)
    sizes = sorted({w for w, _ in wins}, reverse=True)
    for rows in rows_:
        won = [w for i, w in enumerate(sizes) if all(wins[x, rows] for x in sizes[:i + 1])]
        print(f"  {rows} rows: " + (f"the NPU wins from {won[-1] / 1048576:.2f} Mi weights on" if won else
                                    "the CPU wins with the largest weights"))
    check("on the NPU", not stats()["fallback"], stats())


def fast_cpus():
    """the CPUs that are fast in a loop, all but one, and this process kept to them"""
    windows = sys.platform == "win32"
    if windows:
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        for f, args in ((k.SetThreadAffinityMask, (ctypes.c_void_p, ctypes.c_size_t)),
                        (k.SetProcessAffinityMask, (ctypes.c_void_p, ctypes.c_size_t))):
            f.argtypes, f.restype = args, ctypes.c_size_t
        every = list(range(os.cpu_count()))
    else:
        every = sorted(os.sched_getaffinity(0))

    def on(cpus, process=False):
        if not windows:
            os.sched_setaffinity(0, cpus)
            return True
        mask = sum(1 << c for c in cpus)
        # the pseudo handles of this thread (-2) and this process (-1)
        return bool(k.SetProcessAffinityMask(-1, mask) if process else k.SetThreadAffinityMask(-2, mask))

    def loop():
        t0 = time.perf_counter()
        for _ in range(200000):
            pass
        return time.perf_counter() - t0
    took = {c: min(loop() for _ in range(6)) for c in every if on([c])}
    fast = [c for c in took if took[c] < 1.4 * min(took.values())] or every
    fast = fast[:-1] if len(fast) > 2 else fast  # one is left for the rest of the system
    on(every)
    return fast, on(fast, True)


def group_bench_conv():
    """OrtSession.run's time of one QLinearConv. The arms take turns, so that a change of the clock meets them all,
    and each turn has a session of its own: the threads of an idle one spin for a while and would take the CPUs of
    the arm that is measured"""
    fast, kept = fast_cpus()
    print(f"  CPUs {fast}{'' if kept else ' (could not be kept to them)'}, one fast CPU left free; the plugin's loop: "
          f"{('', 'plain C', 'NEON', 'SDOT')[stats()['loop']]}")
    arms = (("CPU provider", False, {}),
            ("NPU", True, {"verify": "off"}),
            ("NPU, checked", True, {}),         # the default
            ("NPU, checked, conv_threads all", True, {"conv_threads": "all"}))
    turns, runs = 10, 20 if "--long" in sys.argv else 2
    print(f"  milliseconds of a run: the least, the median of {turns * runs}, and the medians of the steadiest and the "
          "worst turn; then CPU / NPU by the least and by the median")
    for c, h, w, n, size, stride, pad in MEASURED:
        m, feeds, want = bench_conv_model(c, h, w, n, size, stride, pad)
        t, spent = [[] for _ in arms], [dict.fromkeys(STATS, 0) for _ in arms]
        for turn in range(turns):
            for i, (_, npu, opts) in enumerate(arms):
                s_ = session(m, npu, threads=len(fast), **({"min_conv_macs": 0} | opts if npu else {}))
                for _ in range(3):              # the first is checked whole; then its data is near
                    s_.run(None, feeds)
                before, block = stats(), []
                for _ in range(runs):
                    t0 = time.perf_counter()
                    got = s_.run(None, feeds)[0]
                    block.append((time.perf_counter() - t0) * 1e3)
                after = stats()
                del s_
                check(f"{c} x {h} x {w}, {n} kernels, {arms[i][0]}", np.array_equal(got, want))
                t[i].append(block)
                for x in STATS:
                    spent[i][x] += (after[x] - before[x]) / (turns * runs)
        least = [min(map(min, b)) for b in t]
        mid = [float(np.median(b)) for b in t]
        print(f"  {c} x {h} x {w}, {n} of {size} x {size}, stride {stride} = {want.size * c * size * size / 1e6:.1f} M")
        for i, (name, npu, _) in enumerate(arms):
            by = sorted(float(np.median(b)) for b in t[i])
            line = f"    {name:<31} {least[i]:.3f} {mid[i]:.3f}  ({by[0]:.3f} to {by[-1]:.3f})"
            if npu:
                line += f"  {least[0] / least[i]:.2f} {mid[0] / mid[i]:.2f}  pack, submit, wait, read: "
                line += ", ".join(f"{spent[i][x] / 1e3:.3f}" for x in STAGES)
            if spent[i]["rows"]:
                line += f"; the check {spent[i]['rows_us'] / 1e3:.3f} for {spent[i]['rows']:.0f} rows"
            print(line + ("  UNSTEADY" if by[-1] > 1.3 * by[0] else ""), flush=True)
    check("on the NPU", not stats()["fallback"] and not stats()["wrong"], stats())


SIM = {"RKNPU_FAKE_SOC": "3588", "RKNPU_FAKE_REPORT": "1"}
GROUPS = {
    "exact": SIM,
    "left_alone": SIM,
    "network": SIM,
    "conv": SIM,
    "conv_left_alone": SIM,
    "conv_network": SIM,
    "conv_network:uncached": SIM | {"CHARSIU_MCDM_CACHED": "0"},
    "policy": SIM,
    "job_fails": SIM | {"RKNPU_FAKE_FAIL": "8"},
    "wrong_result": SIM | {"RKNPU_FAKE_WRONG": "7"},
    "wrong_unchecked": SIM | {"RKNPU_FAKE_WRONG": "1"},
    "conv_job_fails": SIM | {"RKNPU_FAKE_FAIL": "8"},
    "conv_wrong_result": SIM | {"RKNPU_FAKE_WRONG": "7"},
    **{f"conv_row{i}": SIM | {"RKNPU_FAKE_WRONG": "150", "RKNPU_FAKE_WRONG_TASK": "1", "RKNPU_FAKE_WRONG_ROW": str(i)}
       for i in range(3)},
    "conv_wrong_unchecked": SIM | {"RKNPU_FAKE_WRONG": "1"},
    "no_npu": {"RKNPU_FAKE_ABSENT": "1"},
    "no_npu:rk3576": {"RKNPU_FAKE_SOC": "3576"},
}

if __name__ == "__main__":
    LIB = os.path.abspath(sys.argv[1])
    if "--group" in sys.argv:                     # a group, in its own process
        DEVICES = register()
        globals()["group_" + sys.argv[3].split(":")[0]]()
        print(f"  {stats()}" + (f", {len(no_cpu)} cases the CPU provider cannot run" if no_cpu else ""))
        sys.stdout.flush()
        sys.exit(1 if failed else 0)
    if "--no-npu" in sys.argv:
        names = ["no_npu"]
    elif "--board" in sys.argv:
        names = ["exact", "left_alone", "network", "conv", "conv_left_alone", "conv_network", "policy"]
    elif "--bench" in sys.argv:          # --long: 200 runs of a convolution instead of 20
        names = [n for n in ("bench_matmul", "bench_conv") if n in sys.argv] or ["bench_matmul", "bench_conv"]
    else:
        names = list(GROUPS)
    print(f"onnxruntime {ort.__version__}, {LIB}")
    bad = []
    for g in names:
        print(f"{g}:", flush=True)
        r = subprocess.run([sys.executable, __file__, LIB, "--group", g] + ["--long"] * ("--long" in sys.argv), env=os.environ | GROUPS.get(g, {}), timeout=1200)
        print(f"  {'PASS' if r.returncode == 0 else 'FAIL'} ({r.returncode})", flush=True)
        if r.returncode:
            bad.append(g)
    print("FAIL: " + ", ".join(bad) if bad else f"PASS: {len(names)} groups")
    sys.exit(bool(bad))
