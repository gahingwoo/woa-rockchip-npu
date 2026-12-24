# 哪些 ONNX 模型能用上 NPU

[English](../onnx-models.md)

一句话（2026-12-24）：ONNX Runtime 插件 `rknpu_ep.dll` 只把一个算子交给 NPU，
即 int8 矩阵乘 `MatMulInteger`，而且只支持 RK3588。其余算子都在 CPU 上算。
任何模型都能跑，结果与 CPU 一致；区别只在 NPU 接走多少。

## 什么在哪里算

| 模型（int8） | NPU 承担 | 原因 |
|---|---|---|
| 文本向量（all-MiniLM-L6-v2）、BERT 一类 | 95% 的运算量 | 主体是矩阵乘 |
| Whisper 编码器 | 57% | 注意力的浮点乘法和卷积留在 CPU |
| Whisper 解码器 | 93% | |
| 小语言模型（SmolLM2） | 长提示 74%，逐字生成为 0 | 聊天请用 `charsiu` |
| MobileNet、ResNet、YOLO、人脸检测、PP-OCR、Silero | 0 | 它们是卷积，插件还没有卷积 |

以上是把 `min_macs` 设为 16777216 时乘加次数的占比。默认设置下插件只接权重
不少于 4 Mi 个数的乘法，上表的模型都没有这么大的权重，所以整个在 CPU 上跑
（小权重时 RK3588 的 CPU 更快）。层宽 1024 及以上的模型（BERT large、
Whisper medium）才有收益。

模型要满足：

- **动态**量化成 int8（含 `MatMulInteger` 节点）。静态量化的模型（QDQ 或
  `QLinearConv`/`QLinearMatMul`）在 CPU 上跑。
- 权重是常量，int8 或 uint8，零点一个或每列一个。
- 形状不限，大的乘法插件会自己切开。
- int4（`MatMulNBits`）和浮点模型在 CPU 上跑。

RK3576 暂不支持：插件能加载，模型由 CPU 运行。

## 从模型到运行

在任意装了 Python 的电脑上：

```
pip install onnx onnxruntime optimum[exporters]
optimum-cli export onnx --model sentence-transformers/all-MiniLM-L6-v2 minilm
python -c "from onnxruntime.quantization import quantize_dynamic, QuantType; quantize_dynamic('minilm/model.onnx', 'minilm/model_int8.onnx', weight_type=QuantType.QInt8)"
```

很多 Hugging Face 仓库已经带有 `onnx/model_quantized.onnx` 或
`onnx/model_int8.onnx`，有的话跳过这一步。

在板子上（泰山派 4M，已装 NPU 驱动，ARM64 Python，插件放在 `C:\rknpu`）：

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

不写 `min_macs` 就是默认值（只接大权重）。选项和实测见
[dev/onnx.md](../dev/onnx.md)。
