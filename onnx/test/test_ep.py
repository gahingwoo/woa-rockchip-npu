#!/usr/bin/env python3
"""rknpu_ep in a real ONNX Runtime, every answer against the CPU provider's.

  test_ep.py LIBRARY            the fake library (a simulated RK3588)
  test_ep.py LIBRARY --no-npu   the real one on a machine without the NPU: it
                                must load, say so and stay out of the way
  test_ep.py LIBRARY --board    the real one on a board: the groups that need
                                no simulated fault
  test_ep.py LIBRARY --bench    the time of one MatMulInteger, CPU and NPU, for
                                a better min_weights, and where the NPU's went

Every result is compared bit for bit with numpy's product and with ONNX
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
STATS = ("nodes", "npu", "small", "fallback", "checked", "wrong") + STAGES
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


def session(model, npu, level="BASIC", **opts):
    so = ort.SessionOptions()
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


def exact(name, m, feeds, want, **opts):
    opts.setdefault("min_macs", 0)
    got = session(m, True, **opts).run(None, feeds)[0]
    check(name, got.dtype == want.dtype and got.shape == want.shape, f"{got.shape} {want.shape}")
    check(name + " (numpy)", np.array_equal(got, want), f"{np.sum(got != want)} cells")
    try:
        cpu = session(m, False).run(None, feeds)[0]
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


def qlinear_matmul(a, b, za, zb, zy, scales):
    """-> (model, feeds, expected): float32 step for step as the CPU provider"""
    sa, sb, sy = (np.float32(v) for v in scales)
    consts = {"B": b, "sa": sa, "za": za, "sb": sb, "zb": zb, "sy": sy, "zy": zy}
    dims = [f"d{i}" for i in range(a.ndim - 1)] + [a.shape[-1]]
    inputs = [helper.make_tensor_value_info("A", onnx_type(a), dims)]
    out = helper.make_tensor_value_info("Y", onnx_type(zy), None)
    m = model([helper.make_node("QLinearMatMul", ["A", "sa", "za", "B", "sb", "zb", "sy", "zy"], ["Y"])],
              inputs, [out], consts)
    sums = ((a.astype(np.float64) - float(za)) @ (b.astype(np.float64) - float(zb))).astype(np.int64)
    i, z = np.iinfo(zy.dtype), int(zy)
    f = sums.astype(np.int32).astype(np.float32) * np.float32(np.float32(sa * sb) / sy)
    f = np.clip(f, np.float32(i.min - z), np.float32(i.max - z))
    return m, {"A": a}, (np.rint(f).astype(np.int32) + z).astype(zy.dtype)


def group_qlinear():
    n = 0
    for ta in (np.uint8, np.int8):
        for tb in (np.uint8, np.int8):
            for shape, cols in (((1, 7, 384), 384), ((130, 1025), 40), ((1, 3, 5, 33), 7), ((9, 2100), 100)):
                a, b = codes(ta, shape), codes(tb, (shape[-1], cols))
                # the second set saturates; the third has many sums on a tie
                for scales in ((0.02, 0.005, 0.9), (0.5, 0.25, 0.01), (1.0, 0.5, 1.0), (0.011, 0.0073, 0.37)):
                    ty = (np.uint8, np.int8)[n % 2]
                    za, zb, zy = codes(ta, (n % 2,) * (n % 2)), codes(tb, ()), codes(ty, (n % 3 == 0,) * (n % 3 == 0))
                    exact(f"{ta.__name__} {shape} x {tb.__name__} {cols} -> {ty.__name__}, scales {scales}",
                          *qlinear_matmul(a, b, za, zb, zy, scales), cores=1 + n % 3, verify="off")
                    n += 1
    s = stats()
    check("every node on the NPU", s["nodes"] == n and s["npu"] == n and not s["fallback"], s)
    a, b = codes(np.uint8, (4, 64)), codes(np.int8, (64, 96))
    args = qlinear_matmul(a, b, codes(np.uint8, ()), codes(np.int8, ()), codes(np.uint8, ()), (0.02, 0.005, 0.9))
    exact("below min_weights", *args, min_weights=64 * 96 + 1)
    check("left to the CPU provider", stats()["nodes"] == n, stats())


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


def group_bench():
    """OrtSession.run's time, medians of 20; the stages are means of all runs"""
    rows_ = (1, 8, 32, 128, 512)
    wins = {}
    print("  rows x K x N: CPU provider ms, NPU ms (of it pack, submit, wait, sum), CPU / NPU")
    for k, n in ((384, 384), (576, 1536), (1024, 1024), (768, 3072), (1536, 2048), (1024, 4096), (2048, 2048),
                 (1024, 8192)):
        b = codes(np.int8, (k, n))
        for rows in rows_:
            m, feeds, want = matmul_integer(codes(np.uint8, (rows, k)), b, None, None)
            ms = []
            for npu in (False, True):
                s_ = session(m, npu, **({"min_macs": 0, "verify": "off"} if npu else {}))
                before, t = stats(), []
                for _ in range(21):
                    t0 = time.perf_counter()
                    got = s_.run(None, feeds)[0]
                    t.append((time.perf_counter() - t0) * 1e3)
                check(f"{rows} x {k} x {n}, {'NPU' if npu else 'CPU'}", np.array_equal(got, want))
                ms.append(sorted(t[1:])[10])
            after = stats()
            part = ", ".join(f"{(after[x] - before[x]) / 21e3:.3f}" for x in STAGES)
            wins[k * n, rows] = ms[1] < ms[0]
            print(f"  {rows} x {k} x {n} = {rows * k * n / 1e6:.1f} M: {ms[0]:.3f}, {ms[1]:.3f} ({part}), "
                  f"{ms[0] / ms[1]:.2f}", flush=True)
    sizes = sorted({w for w, _ in wins}, reverse=True)
    for rows in rows_:
        won = [w for i, w in enumerate(sizes) if all(wins[x, rows] for x in sizes[:i + 1])]
        print(f"  {rows} rows: " + (f"the NPU wins from {won[-1] / 1048576:.2f} Mi weights on" if won else
                                    "the CPU wins with the largest weights"))
    check("on the NPU", not stats()["fallback"], stats())


SIM = {"RKNPU_FAKE_SOC": "3588", "RKNPU_FAKE_REPORT": "1"}
GROUPS = {
    "exact": SIM,
    "left_alone": SIM,
    "qlinear": SIM,
    "network": SIM,
    "policy": SIM,
    "job_fails": SIM | {"RKNPU_FAKE_FAIL": "8"},
    "wrong_result": SIM | {"RKNPU_FAKE_WRONG": "7"},
    "wrong_unchecked": SIM | {"RKNPU_FAKE_WRONG": "1"},
    "no_npu": {"RKNPU_FAKE_ABSENT": "1"},
    "no_npu:rk3576": {"RKNPU_FAKE_SOC": "3576"},
}

if __name__ == "__main__":
    LIB = os.path.abspath(sys.argv[1])
    if len(sys.argv) > 3:                       # a group, in its own process
        DEVICES = register()
        globals()["group_" + sys.argv[3].split(":")[0]]()
        print(f"  {stats()}" + (f", {len(no_cpu)} cases the CPU provider cannot run" if no_cpu else ""))
        sys.stdout.flush()
        sys.exit(1 if failed else 0)
    if "--no-npu" in sys.argv:
        names = ["no_npu"]
    elif "--board" in sys.argv:
        names = ["exact", "qlinear", "left_alone", "network", "policy"]
    elif "--bench" in sys.argv:
        names = ["bench"]
    else:
        names = list(GROUPS)
    print(f"onnxruntime {ort.__version__}, {LIB}")
    bad = []
    for g in names:
        print(f"{g}:", flush=True)
        r = subprocess.run([sys.executable, __file__, LIB, "--group", g], env=os.environ | GROUPS.get(g, {}), timeout=1200)
        print(f"  {'PASS' if r.returncode == 0 else 'FAIL'} ({r.returncode})", flush=True)
        if r.returncode:
            bad.append(g)
    print("FAIL: " + ", ".join(bad) if bad else f"PASS: {len(names)} groups")
    sys.exit(bool(bad))
