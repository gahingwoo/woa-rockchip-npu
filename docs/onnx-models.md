# Which ONNX models use the NPU

[简体中文](zh-CN/onnx-models.md)

Short answer, 2026-12-24: the ONNX Runtime plugin `rknpu_ep.dll` gives the NPU
one operator, the int8 matrix product `MatMulInteger`, on the RK3588 only.
Every other operator runs on the CPU. Any model still runs and gives the
CPU's answer; the question is only how much of it the NPU takes.

## What runs where

| Model, int8 | On the NPU | Why |
|---|---|---|
| Text embedding (all-MiniLM-L6-v2), BERT and relatives | 95% of the arithmetic | made of matrix products |
| Whisper encoder | 57% | attention's float products and the convolutions stay on the CPU |
| Whisper decoder | 93% | |
| Small language models (SmolLM2) | 74% of a long prompt, nothing of single tokens | use `charsiu` for chat |
| MobileNet, ResNet, YOLO, face detection, PP-OCR, Silero | nothing | they are convolutions, and the plugin has none yet |

These are shares of the multiply-adds with `min_macs` set to 16777216. With
the default options the plugin takes only products whose weights have 4 Mi
values or more, which none of the models above has: they run on the CPU
entirely, because the RK3588's CPU was faster for small weights. Models with
1024-wide layers or wider (BERT large, Whisper medium) are the ones that gain.

What the model must look like:

- quantised **dynamically** to int8 (`MatMulInteger` nodes). A statically
  quantised model (QDQ or `QLinearConv`/`QLinearMatMul`) runs on the CPU.
- constant weights, int8 or uint8, one zero point or one a column.
- any shapes; the plugin cuts large products into jobs.
- int4 (`MatMulNBits`) and float models run on the CPU.

The RK3576 is not supported yet: the plugin loads and the CPU runs the model.

## From a model to a run

On any PC with Python:

```
pip install onnx onnxruntime optimum[exporters]
optimum-cli export onnx --model sentence-transformers/all-MiniLM-L6-v2 minilm
python -c "from onnxruntime.quantization import quantize_dynamic, QuantType; quantize_dynamic('minilm/model.onnx', 'minilm/model_int8.onnx', weight_type=QuantType.QInt8)"
```

Many Hugging Face repositories already carry the result as
`onnx/model_quantized.onnx` or `onnx/model_int8.onnx`; then skip this step.

On the board (TaishanPi 4M, NPU driver installed, ARM64 Python, the plugin in
`C:\rknpu`):

```python
import numpy as np, onnxruntime as ort

name = "CharsiuExecutionProvider"
ort.register_execution_provider_library(name, r"C:\rknpu\rknpu_ep.dll")
so = ort.SessionOptions()
so.add_provider_for_devices(
    [d for d in ort.get_ep_devices() if d.ep_name == name][:1],
    {"min_macs": "16777216"})
s = ort.InferenceSession("model_int8.onnx", so)
ids = np.ones((1, 128), np.int64)
print(s.run(None, {"input_ids": ids, "attention_mask": ids, "token_type_ids": ids})[0].shape)
```

Leave `min_macs` out to get the default (large weights only). Details,
options and measurements: [dev/onnx.md](dev/onnx.md).
