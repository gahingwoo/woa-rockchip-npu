# The NPU for ONNX Runtime programs

Status 2027-01-02: `rknpu_ep.dll`, a plugin for ONNX
Runtime, gives int8 matrix products and int8 convolutions of Windows programs
that load it to the RK3588 NPU. Matrix products gave exact results on a
TaishanPi 4M. Convolutions have run there too ([below](#convolutions)): the NPU
won in 4 of the 10 shapes measured. Three shapes came out wrong now and then
until a register got a larger value ([below](#convolutions)). The RK3576 is not supported yet.

## Which programs, on which board

| Program | RK3588, Windows 26100 and later | RK3576, Windows 11 23H2 or Windows 10 |
|---|---|---|
| your own ARM64 program or Python script that loads the plugin | yes, for int8 models (below) | not yet: it loads, offers no device, and the CPU runs the model |
| an app that only asks Windows ML for its certified providers | no | no |
| a web page (WebNN in Edge or Chrome) | no | no |
| a DirectML program | no | no |
| an x64 program | no | no |
| `charsiu` | yes, as before ([charsiu.md](charsiu.md)); it does not use the plugin | yes |

## Try it

You need a TaishanPi 4M with one of this repository's NPU drivers
([rk3588.md](rk3588.md), [mcdm.md](mcdm.md)), ARM64 Python 3.12, and the
`rknpu-ep-arm64` artifact of an ONNX run, unpacked into
`C:\rknpu`. Under `rknpu.sys` ordinary users also need `UserAccess = 1`
([who may use the NPU](charsiu.md#who-may-use-the-npu)).

```
pip install numpy onnx onnxruntime
python C:\rknpu\test\test_ep.py C:\rknpu\rknpu_ep.dll --board
python C:\rknpu\test\test_ep.py C:\rknpu\rknpu_ep.dll --bench
```

The first must end in `PASS: 7 groups`. The second prints CPU and NPU times of
matrix products and of convolutions by size, which set `min_weights` and
`min_conv_macs`; `--bench bench_conv` prints the convolutions only. In your
own program:

```python
import onnxruntime as ort

name = "CharsiuExecutionProvider"
ort.register_execution_provider_library(name, r"C:\rknpu\rknpu_ep.dll")
so = ort.SessionOptions()
so.add_provider_for_devices([d for d in ort.get_ep_devices() if d.ep_name == name][:1], {})
session = ort.InferenceSession("model_quantized.onnx", so)
```

If the list is empty (no NPU, or another program has it), make the session
without the provider. The model must be an int8 one: as
[`quantize_dynamic`](https://onnxruntime.ai/docs/performance/model-optimizations/quantization.html)
writes it and many Hugging Face repositories carry it, named
`model_quantized.onnx` or `model_int8.onnx`; or, for convolutions, also as
`quantize_static` writes it, in either of its two formats.

| Option | Default | Meaning |
|---|---|---|
| `cores` | 3 | NPU cores, 1 to 3; the first session decides for the process |
| `min_weights` | 4194304 | weights with fewer values (K x N) than this stay on the CPU |
| `min_macs` | not set | instead: products with fewer multiply-adds (rows x K x N) than this stay on the CPU. 0 takes everything |
| `min_conv_macs` | not set | convolutions with fewer multiply-adds an image than this stay on the CPU. 0 takes everything. Not set: [the rule below](#convolutions) |
| `conv_threads` | `one` | the CPU's part of a convolution: on the thread that runs the node, or on `all` of ONNX Runtime's |
| `verify` | `rows` | compare with the CPU: `off`; each node's `first` NPU run; `rows`, that and a convolution's [first rows](#convolutions) in every run; or `always`, every run whole |

## What it does

| Operator | Taken when |
|---|---|
| `MatMulInteger` | the weights are constant; K up to 65536; one zero point for A, one or one a column for B |
| `ConvInteger` | as below; the input's zero point may change from run to run |
| `QLinearConv` | as below; scales and zero points constant |
| `DequantizeLinear`, `Conv`, `QuantizeLinear` | as `QLinearConv`, if nothing else reads what is between them, input and output have the same type, int8 inputs have int8 weights, and the bias is an int32 one in units of input scale x weight scale. ONNX Runtime's CPU provider makes a `QLinearConv` of such a group, and the plugin gives that result |

A convolution is taken if it has one group, two dimensions, constant int8 or
uint8 weights with one scale and zero point or one a kernel, no dilation,
kernels up to 31 x 31, strides up to 7, borders up to 15 and narrower than the
kernel, at most 65536 weights a kernel, and an input of at most 2047 x 2047
whose size is known when the model is loaded (the number of images may be open). Uneven borders, `auto_pad` and a bias are fine.
Depthwise convolutions, transposed ones, one-dimensional ones, 16-bit and 4-bit
types, and a `Relu` between `Conv` and `QuantizeLinear` are not taken.

Everything else stays with ONNX Runtime's CPU provider. The NPU returns its raw
int32 sums, so the answer is the CPU's bit for bit. The CPU adds the zero
points and the bias and rounds a `QLinearConv` to 8 bits as ONNX Runtime does:
in floats, half to even. If a job fails, or a check finds one wrong sum, the
plugin turns the NPU off and the CPU computes that node and every later one:
the program gets the right answer, slower.

Limits:

- One program at a time: MCDM allows one process, and the plugin holds
  charsiu's NPU lock until the program ends. A second program gets the CPU.
- With `min_macs`, a node the plugin has taken but finds too small in a run
  uses the plugin's own CPU loop, not ONNX Runtime's. So does every node
  after the NPU was turned off.
- The library is GPL-2.0. You may load it into any program you run; shipping
  it together with a closed one is a licence question.

## The ways in

| Way | What it needs from us | Windows | Verdict |
|---|---|---|---|
| Plugin provider, loaded by path | a DLL; either of our drivers | any that runs ONNX Runtime 1.23 or later; ours has run on the CI's Windows 11 ARM64 only | **this one** |
| Provider built into ONNX Runtime | our code in Microsoft's tree, or our own build of ONNX Runtime | same | no: every program would need our build. The [RKNPU provider](https://onnxruntime.ai/docs/execution-providers/community-maintained/RKNPU-ExecutionProvider.html) there is for older chips on Linux and Android |
| Windows ML, own provider by path | the same DLL | wherever Windows ML runs, also Windows 10 1809 and 23H2 | works by the documentation, not tried |
| Windows ML, listed in the catalogue | Microsoft's certification | 24H2 (26100) and later | not now |
| DirectML | a D3D12 user-mode driver on MCDM | 1903 and later | no |
| WebNN | a provider the browser knows by name | 24H2 and later | no |

Facts, with sources:

- **Plugins.** ONNX Runtime loads a DLL that exports `CreateEpFactories` and
  `ReleaseEpFactory`
  ([development](https://onnxruntime.ai/docs/execution-providers/plugin-ep-libraries/development.html),
  [usage](https://onnxruntime.ai/docs/execution-providers/plugin-ep-libraries/usage.html)).
  Ours is built against the 1.23 interface; CI runs it in 1.23.2 and 1.32.0.
- **How an NPU is found.** ONNX Runtime calls a device an NPU only if DXCore
  does ([device_discovery.cc](https://github.com/microsoft/onnxruntime/blob/v1.32.0/onnxruntime/core/platform/windows/device_discovery.cc)),
  which takes the MCDM driver. Under `rknpu.sys` the plugin goes with the CPU
  device, and ONNX Runtime's selection policies still pick it (tested). With
  the NPU device, the policies that prefer an NPU pick it; `DEFAULT` means
  "prefer the CPU" and does not
  ([provider_policy_context.cc](https://github.com/microsoft/onnxruntime/blob/v1.32.0/onnxruntime/core/session/provider_policy_context.cc)).
- **Windows ML** is ONNX Runtime
  ([versions](https://learn.microsoft.com/en-us/windows/ai/new-windows-ml/onnx-versions):
  2.6.93 carries 1.30.1) and lets a program
  [bring its own provider](https://learn.microsoft.com/en-us/windows/ai/new-windows-ml/bring-your-own-eps)
  by path. The [catalogue](https://learn.microsoft.com/en-us/windows/ai/new-windows-ml/supported-execution-providers)
  needs 24H2 and lists AMD, Intel, NVIDIA, Qualcomm and Microsoft. No page we
  found says how a vendor applies.
- **A package of one's own.** A provider package declares the extension
  `com.microsoft.windowsmlruntime.executionprovider`
  ([Intel's manifest](https://github.com/onnxruntime/onnxruntime-ep-openvino/blob/main/packaging/winml/msix/AppxManifestTemplate.xml)).
  windows-sunxi ships a self-signed one and says Windows ML finds it. The name
  is not in Microsoft's documentation, and the calls apps are told to make
  register [certified providers only](https://learn.microsoft.com/en-us/windows/ai/new-windows-ml/register-execution-providers).
- **DirectML** is in [sustained engineering](https://learn.microsoft.com/en-us/windows/ai/directml/dml):
  no new features. It needs a Direct3D 12 device; a
  [Core device](https://learn.microsoft.com/en-us/windows/win32/direct3d12/core-feature-levels)
  must run compute shaders (Shader Model 6), which this fixed-function NPU
  cannot. An NPU without shaders can offer DirectX
  [meta-commands](https://learn.microsoft.com/en-us/windows/win32/dxcore/dxcore-adapter-attribute-guids)
  only. It would still need a D3D12 user-mode driver and, by our reading,
  meta-command layouts we found no public document for, and more than our
  driver's physical addressing.
- **WebNN.** Chromium uses Windows ML on 24H2 and later and
  [requires an NPU's provider to be on its own list](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/services/webnn/ort/environment.cc)
  (`kKnownEPs`). Ours is not.
- **x64.** An x64 process [loads x64 and Arm64EC libraries, not
  Arm64 ones](https://learn.microsoft.com/en-us/windows/arm/arm64ec). An
  Arm64EC build of the plugin would serve them. Not made.
- **Signing.** A plugin DLL loaded by path needs no signature; a package does.
  Our drivers are test-signed, so the board runs in test mode.
- **RK3576.** Its Cortex-A72 cannot run 24H2, so the catalogue and WebNN are
  out for good. MCDM itself exists [from Windows 10
  1903](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/mcdm);
  `rknpumcdm.sys` is limited to 26100 because what it buys (Task Manager's NPU
  page, the catalogue) is not in 23H2. A plugin does not need MCDM.

[windows-sunxi](https://github.com/BigfootACA/windows-sunxi) (e75c696,
GPL-2.0-or-later, so usable here) has gone further on another NPU: a plugin
with convolutions, and a D3D12 driver that offers one convolution
meta-command and no shaders. Its DirectML path is reached by its own code, not
by DirectML; its own status page says so. When a job fails its plugin fails
the run; ours falls back. We took the idea, none of the code.

## What the NPU can do, and what that is worth

| Operation | charsiu on Windows today | In the plugin |
|---|---|---|
| int8 x int8 to int32, constant weights | RK3588: exact on the board (charsiu's tests), 128 rows a job, any K and N by cutting. RK3576: exact at one row on Linux; several rows need its own unpacking | RK3588 |
| int4 weights | RK3588: int8 activations; RK3576: fp16 activations. One scale for hundreds of columns | no: ONNX's [`MatMulNBits`](https://github.com/microsoft/onnxruntime/blob/v1.32.0/docs/ContribOperators.md#com.microsoft.MatMulNBits) has one scale for every 32 columns or so, which the NPU would return as many small sums. Converting is possible and not exact |
| fp16 x fp16, both inputs change (attention) | both chips, inside charsiu; not exact | no |
| int8 convolution, one group | no. The plugin's own program (`onnx/npu_conv.c`) was exact on the RK3588 | RK3588 |
| depthwise convolution, pooling | no. The hardware does them: Mesa runs MobileNet on both chips under Linux | no |
| activation, softmax, normalisation | no, the CPU | no |

Measured in CI with `onnx/test/models.py`: one run on ONNX Runtime's CPU
provider, four threads of an ARM server. "On the NPU" is with `min_macs` at
16 M; **by default the plugin takes none of these nodes**, because their
weights are below 4 Mi and the RK3588's CPU was faster. "CPU time" is
that machine's, so read it as an order of size, not as the RK3588's.

| Model (int8, dynamic) | Multiply-adds | Of them on the NPU | CPU time of those nodes | What is missing |
|---|---|---|---|---|
| Text embedding, all-MiniLM-L6-v2, 128 tokens | 1434 M | 95% (36 nodes) | 23% of 12 ms | attention's float product, 5% |
| Language model, SmolLM2-135M, 128-token prompt | 17213 M | 74% (150 nodes) | 19% of 134 ms | the output layer, a float product, 21% |
| the same, one token | 134 M | none: each product is too small | 0 | `charsiu` does this |
| the same with int4 weights | 17213 M | none | 0 | `MatMulNBits`, 79% |
| Whisper tiny.en encoder, 30 s | 18469 M | 57% (24 nodes) | 10% of 169 ms | attention's float products, 37% (60% of the time); convolution, 5% |
| Whisper tiny.en decoder, 4 tokens | 1901 M | 93% (8 nodes) | 16% of 18 ms | the output layer, float |
| MobileNet V2, 224 | 301 M | no product; 35 of 52 convolutions | not measured | depthwise convolution |
| YOLOv10n, 640 | 3379 M | no product; 69 of 83 convolutions | not measured | depthwise convolution |

With `min_conv_macs` at 0, that is. By default the plugin takes no convolution
of MobileNet V2 and 15 of YOLOv10n's. all-MiniLM, the Whisper encoder, MobileNet
V2 and YOLOv10n also ran through the plugin on the simulated NPU, every output
bit for bit the CPU provider's.

**So the gain for language models is small.** Even an infinitely fast NPU would make
all-MiniLM about 1.3 times and the Whisper encoder about 1.1 times as fast on
that server, because the rest of the model still runs on the CPU. The server's
CPU has faster int8 instructions than the RK3588's, so the share on the board
should be larger (a guess).

## Speed

### Matrix products

First version on a TaishanPi 4M, `rknpumcdm.sys`, ONNX
Runtime 1.32.0, `--bench`: milliseconds of one `MatMulInteger`, CPU provider
and NPU.

| Weights, K x N | 1 row | 8 rows | 32 rows | 128 rows | 512 rows |
|---|---|---|---|---|---|
| 1024 x 1024 = 1 Mi | 0.05, 0.26 | 0.08, 0.24 | 0.20, 0.36 | 0.70, 0.97 | 2.9, 4.2 |
| 2048 x 2048 = 4 Mi | 0.87, 0.73 | 4.0, 0.99 | 6.1, 2.6 | 12.2, 12.1 | 52, 54 |
| 1024 x 8192 = 8 Mi | 3.7, 1.1 | 4.2, 1.8 | 8.2, 5.1 | 25, 32 | 98, 182 |

- **The weights decide.** Up to 1 Mi the CPU won at every row count; from 4 Mi
  on the NPU won at 1 to 32 rows. Hence `min_weights`; nothing between was
  measured. A guess at the reason: 4 MB no longer fit the CPU's 3 MB L3 cache.
- **Many rows were lost on the CPU's side.** charsiu gets about 240 thousand
  million multiply-adds a second from the same NPU with the same 128 rows a
  job, reading the output included; at that rate 512 x 1024 x 8192 is 18 ms,
  not 182. The plugin packed, started, waited and read one round of 128 rows
  after the other on one thread, and read the int32 output in an order that
  comes back to each line of the caller's matrix four times, 128 lines apart.

This version reads the output in blocks that write each line once, uses ONNX
Runtime's threads for that and for packing, and starts the next 128 rows before
it reads the last ones. `--bench` prints where the time goes: pack, submit,
wait, sum. **Not measured on a board yet.** On the CI's ARM server, whose
memory is much faster, the old output loop was slow only by comparison
(3.5 ms against 2.4 for 512 x 1024 x 8192 on one thread, packing included), so
CI does not show what the board gains.

### Convolutions

`--bench bench_conv` on an RK3588 under Windows, 2027-01-02: milliseconds of one
`QLinearConv`, rounding included. "CPU" is ONNX Runtime 1.32.0's CPU provider
with its default threads; the NPU has three cores. "A byte" is multiply-adds for
each byte the CPU packs or reads: one input a core at work, in multiples of 32
channels, and 4 bytes an output cell.

| Input | Kernels | Multiply-adds | A byte | CPU | NPU | CPU / NPU | NPU, one CPU thread |
|---|---|---|---|---|---|---|---|
| 64 x 40 x 40 | 64 of 3 x 3 | 59.0 M | 96 | 0.509 | 0.249 | 2.04 | 0.295 |
| 64 x 80 x 80 | 64 of 3 x 3 | 235.9 M | 96 | 1.307 | 0.650 | 2.01 | 1.139 |
| 256 x 14 x 14 | 320 of 3 x 3 | 144.5 M | 360 | 0.648 | 0.402 | 1.61 | 0.334 |
| 128 x 28 x 28 | 256 of 3 x 3, stride 2 | 57.8 M | 115 | 0.351 | 0.354 | 0.99 | 0.281 |
| 64 x 20 x 20 | 64 of 3 x 3 | 14.7 M | 96 | 0.146 | 0.169 | 0.87 | 0.161 |
| 256 x 40 x 40 | 256 of 1 x 1 | 104.9 M | 37 | 0.617 | 0.773 | 0.80 | 1.177 |
| 128 x 40 x 40 | 128 of 1 x 1 | 26.2 M | 18 | 0.281 | 0.422 | 0.67 | 0.552 |
| 64 x 28 x 28 | 64 of 3 x 3 | 28.9 M | 96 | 0.207 | 0.335 | 0.62 | 0.199 |
| 3 x 224 x 224 | 64 of 7 x 7, stride 2 | 118.0 M | 18 | 1.255 | 2.043 | 0.61 | 2.461 |
| 3 x 320 x 320 | 32 of 3 x 3, stride 2 | 22.1 M | 3 | 0.985 | 2.227 | 0.44 | 2.579 |

Later the same day, the NPU's side on one CPU thread, with and without the check
of every run (below). "CPU" is from a run before that, with the default
threads: in this one the CPU provider's times were not steady.

| Input | Kernels | CPU | NPU | NPU, every run checked | CPU / NPU, checked |
|---|---|---|---|---|---|
| 64 x 40 x 40 | 64 of 3 x 3 | 0.430 | 0.293 | 0.304 | 1.41 |
| 64 x 80 x 80 | 64 of 3 x 3 | 1.285 | 0.929 | not measured | |
| 128 x 28 x 28 | 256 of 3 x 3, stride 2 | 0.354 | 0.298 | 0.301 | 1.18 |
| 256 x 14 x 14 | 320 of 3 x 3 | 0.717 | 0.330 | 0.343 | 2.09 |

**The default rule** is fitted to these: a convolution goes to the NPU if an
image takes at least 57.5 M multiply-adds, and at least 64 for each such byte.
That takes these four and none of the other six. 64 x 28 x 28 is open: the NPU
took 0.206 ms, checked, and the CPU 0.207 in one run and about 0.28 in another.
`min_conv_macs` replaces both conditions.

**Threads.** The CPU's part of a convolution runs on the thread that runs the
node. Sharing it out was faster for the largest layers on a quiet board (64 x 80
x 80: 0.65 ms against 1.14), and slower in a later bench (3.7 against 0.93),
where other threads wanted the same CPUs: each step waits for its slowest
thread. That bench kept idle sessions open, whose threads may have been those
others. `conv_threads` = `all` shares it out from 560 KB on.

**Wrong now and then.** A register, `FEATURE_GRAINS`, decides whether a
convolution is always right. Measured on one RK3588 with `convtest --sweep`,
6909 shapes four times each, and three shapes that had failed:

| Value | Result |
|---|---|
| task's rows + 1, charsiu's | 86 x 29 x 12, kernels of 3 x 3, stride 2, a top border of 2: wrong in 100 of 100 runs on three cores, 25 of 100 on one |
| 50 + stride + 1, Mesa's | 32 x 300 x 4, kernels of 3 x 3, borders of 1: wrong in 200 of 200 runs |
| the larger of the two | 32 x 300 x 8, kernels of 5 x 3, stride 2, a top border of 2: wrong in 1 of 4 runs; the other 6908 shapes right |
| 200 | all 6909 shapes right |
| 1023, the largest | all 6909 shapes right |

The plugin writes 1023. One wrong run in 27636 was found with the value before
it. `convtest --soak` then ran the three shapes and random ones 500000 times with
1023, on one core and on three: none wrong.

**The check in every run.** In every shape logged as wrong the
first wrong row was the first or second of the image. So by
default (`verify` = `rows`) the CPU works out the first two output rows of each
task too, in every run, and compares sums over the channels, modulo 2^32, before
the rounding. If they differ, the CPU computes the node and the NPU is off from
then on. Nothing is left out of a run to save time: both rows, of every task,
every run.

While the NPU works the CPU does its part, so the check adds little: 0.01 ms in
the three layers above. On its own, as `convtest --cpu` times it, it takes 32 us
on a fast CPU for 64 x 40 x 40 and 136 for 64 x 80 x 80, and 140 and 600 on a
little one: Windows may run a program's thread on either. `--bench bench_conv`
keeps to the fast CPUs, leaves one of them free, and marks what was not steady.

It does not see an error that is only in other rows: on the simulated NPU a
wrong sum in row 0 or 1 of a later task is caught and the answer is right, and
one in row 2 gets through. `always` checks every row, and costs the CPU's time
each time. Matrix products have no such check: `rows` is `first` for them.

## Recommendation

**RK3588.** Keep the plugin as the one way in, and let one board run of this
version decide how far to go:

1. `--bench`. If 128 and 512 rows of 4 Mi weights now take less than half the
   CPU's time, set `min_weights` from it and go on. If not, stop here: few
   rows of large weights alone are not a use.
2. A model with weights that large: text embedding with a 1024-wide encoder
   (BERT large and its relatives, 1024 x 4096) or Whisper medium. The small
   models in the table above stay faster on the CPU, whatever the plugin does.
3. Only then fp16 `MatMul` (attention; not exact, so off by default).
   Convolutions one at a time gain little, because each one's input and output
   pass through the CPU; several in a row on the NPU would have to come first.
4. An Arm64EC build; a Windows ML package.

**RK3576.** The same plugin with `rknpu.sys`, no MCDM: Windows ML and ONNX
Runtime both run on 23H2 and Windows 10. It needs the RK3576's int8 program
(`charsiu_emit_job`, `acc_out`) behind `onnx/npu_gemm.h`, and a simulator or a
board to test it, because a wrong layout gives wrong numbers without an error.

Do not promise: DirectML, WebNN, "Windows ML support" without saying that the
program must load the plugin, Copilot+ features, int4 language models through
ONNX Runtime (use `charsiu`), or any speed before a board run.

## Building and testing

`make -C onnx headers win LLVM_MINGW=...` builds the DLL; `make -C onnx headers
host check` and `onnx/test/test_ep.py` run it on Linux. The tests compare
every answer with numpy and with the CPU provider, where that has the types,
then make a job fail and a result wrong on purpose. `convtest` (`.exe` in the
artifact's `test`) tries the convolution program alone; it takes `--board` and
`--bench` too. `CharsiuEpGetStats` counts what ran where.
