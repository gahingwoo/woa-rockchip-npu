# 用 charsiu 使用 NPU

[English](../use.md) | 简体中文

`charsiu` 在 NPU 上运行语言模型。哪些板子能用、怎么打开 NPU、有多快：见 [NPU 和 AI 程序](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.zh-CN.md)。

## 安装

从 [woa-rockchip 最新正式版](https://github.com/gahingwoo/woa-rockchip/releases/latest)：

1. [驱动包](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/update.zh-CN.md)：`install.cmd /online <板子>`；
2. `rockchip-tools-arm64-<版本>.zip`：解压后运行里面的 `install.cmd`；
3. 重启。

## 命令

| 命令 | 作用 |
|---|---|
| `charsiu pull` | 列出模型；`charsiu pull <名字>` 下载一个，有步长表（`.aclip`）的一并下载 |
| `charsiu` | 开始对话，按 Ctrl+C 结束 |
| `charsiu "问题"` | 回答一次 |
| `charsiu list`、`charsiu rm <名字>` | 已有的模型，删除一个 |
| `charsiu doctor` | 哪些正常、缺什么 |
| `charsiu bench` | 这块板子每秒多少 token |
| `charsiu serve` | 在 `http://127.0.0.1:11434` 提供兼容 OpenAI 的接口，给聊天程序用 |

在 RK3588 上，charsiu 用满 NPU 的三个核；有步长表的模型用 4 位权重。步长表会自动下载（1 到 15 MB）。没有表的模型用 8 位权重，会慢一些，charsiu 会用一行说明用的是哪种。`config.ini` 的 `[npu]` 下有两个设置：

- `weights = int8`：所有模型都用 8 位权重。Qwen3 0.6B Q4_0 默认就用 8 位，因为回答更准；写 `weights = int4` 会更快；
- `answer_on = cpu`：回答由 CPU 计算，NPU 只读提示。文字完全一样。小模型可能更快，但 CPU 会一直很忙。

在 RK3576 上，没有步长表的模型用 8 位权重运行，内存放不下时用 CPU，两种都更慢，charsiu 会说明用的是哪种。`charsiu pull` 列出的模型大多自带步长表，建议优先用这些。对 Qwen3-0.6B、Llama、SmolLM2 和 Gemma 模型，可以在 `config.ini` 的 `[npu]` 下写 `accurate = yes`，让一部分层保持 8 位：回答更准确，大约慢 10%。Gemma 3 1B、Qwen3-0.6B Q8_0 和 SmolLM2 1.7B 默认就这样，写 `accurate = no` 可以关掉。其他模型可以由 charsiu 制作一份，只做一次，需要几分钟（1.7B 的模型约 9 分钟）：内存大于 4 GB 的板子会自动做；4 GB 的板子要在 `config.ini` 的 `[npu]` 下写 `aclip_selfcal = yes`。停止 charsiu 就会取消。

其余命令见 `charsiu --help`。模型在 `%LOCALAPPDATA%\charsiu\models`。每个模型旁边还有第二个文件，让下次启动更快：Llama 3.2 1B 一共占 2.6 GB。

模型从 Hugging Face 下载。中国大陆连不上 Hugging Face 时，`charsiu pull` 会自动改从魔搭（ModelScope）下载同一个文件，并提示来源。想一直用魔搭，在 `%LOCALAPPDATA%\charsiu\config.ini` 的 `[pull]` 下写 `source = modelscope`。

`charsiu serve --host 0.0.0.0` 会让局域网里的其他电脑也能用，没有密码。

## 谁能用 NPU

工具包让这个 Windows 的所有用户都能用。在 RK3576 板子上，几个用户的模型共用 NPU 的同一块内存区域，一个用户有可能读到或改掉另一个用户的数据。介意的话，可以只让管理员使用：把 `UserAccess` 设为 0（[方法](../dev/charsiu.zh-CN.md#谁能用-npu)）。

在 TaishanPi 4M 加 Windows 11 24H2 或更新版本上，同一时间只有一个程序能用 NPU，第二个 `charsiu` 会等待。

## 问题

| 现象 | 怎么做 |
|---|---|
| 提示没有设备 | 固件设置：把 *NPU (experimental)* 设为 Enabled |
| 提示没有驱动 | 安装驱动包，重启 |
| no model source can be reached（连不上任何模型来源） | 检查网络。已有的模型文件也能用：`charsiu run <文件.gguf>` |
| 提示 “this model runs on the CPU” | 空闲内存不够用 NPU：关闭其他程序后重新启动，或换 `charsiu pull` 列出的模型 |
| 提示没有权限 | 装完工具后重启一次 |
| 每秒 3 个 token 左右 | 是 CPU 在算，`charsiu doctor` 会说明原因 |
| 开始快，后来变慢 | 太热：装风扇 |

手动安装和测试构建：[开发文档](../dev/README.md)（英文）。
