# woa-rockchip-npu：RK3588、RK3576 的 Windows NPU 驱动

[English](README.md) | 简体中文

RK3588 和 RK3576 的 NPU 在 Windows on Arm 上已经能用。这里是它的驱动，已正式发布，包含在驱动包里；还有 [charsiu](https://github.com/gahingwoo/charsiu) 的移植，用它在 NPU 上运行语言模型。支持的板子：TaishanPi 4M（RK3588），ArmSoM CM5-IO、TaishanPi 3M 和 Radxa ROCK 4D（RK3576）。

| | RK3576 | RK3588 |
|---|---|---|
| 用 charsiu 运行语言模型，INT8 和 INT4 | 支持 | 支持 |
| 任务管理器里的 NPU 图表 | 不支持 | 支持，Windows 11 24H2 及以上 |
| Copilot、DirectML、Windows ML、浏览器 WebNN | 不支持 | 不支持 |

![任务管理器的 NPU 页显示 Rockchip RK3588 NPU (MCDM) 三个核的曲线，都在工作；旁边的 Charsiu Desktop 正在回答问题](docs/imgs/tspi4m-2026-12-30-npu-mcdm.png)

*TaishanPi 4M（RK3588），Windows 11 26H2：Charsiu Desktop 用 Llama 3.2 1B 回答问题，任务管理器显示三个 NPU 核的负载。2026-12-30 用 charsiu 的开发版拍摄。*

在 RK3588 上，它是一个 **MCDM** 驱动（Microsoft Compute Driver Model，微软为 NPU 这类计算设备定义的驱动模型）：Windows 把 NPU 列为单独的计算设备，任务管理器能看到三个核各自的负载、内存和温度，某个任务卡住时只复位那个核，不用重启电脑。RK3576 最高只能装 Windows 11 23H2，用的是 KMDF 驱动。[MCDM 驱动的原理](docs/dev/mcdm.md)（英文）。

## 使用

Rockchip Tools 会装好驱动和 charsiu。编译或测试用的文件在本仓库的[发布页](https://github.com/gahingwoo/woa-rockchip-npu/releases/latest)。

1. 打开 [Rockchip Tools](https://github.com/gahingwoo/rockchip-tools/releases/latest)，在“更新”页点**全部更新**，然后重启。
2. 打开命令提示符，运行 `charsiu pull` 查看模型列表，再运行 `charsiu pull <名字>` 下载一个。
3. 运行 `charsiu`，开始对话。

更多说明：

- [NPU 和 AI 程序](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.zh-CN.md)：哪些板子能用、怎么打开、有多快
- [用 charsiu 使用 NPU](docs/zh-CN/use.md)：安装、命令、问题

## 结果

| 板子 | 模型 | 回答速度 |
|---|---|---|
| TaishanPi 4M（RK3588），NPU 1 GHz，2026-12-31 | Qwen3 0.6B，Q4 文件，按 8 位权重运行 | 每秒 27.9 个 token |
| 同上 | Qwen3 0.6B，Q4，4 位权重：更快，但没那么准 | 每秒 34.5 个 token |
| 同上 | Llama 3.2 1B，Q4，4 位权重 | 每秒 25.9 个 token |
| TaishanPi 3M（RK3576），2026-12-31 | Qwen3 0.6B，Q8 | 每秒 22.7 个 token |
| 同上 | Llama 3.2 1B，Q4 | 每秒 18.2 个 token |
| TaishanPi 4M，NPU 1 GHz，2026-12-22 | Qwen3 0.6B，Q4 文件，按 8 位权重运行 | 每秒 20.1 个 token |
| TaishanPi 3M，2026-11-26 | Llama 3.2 1B，Q8 | 每秒 16.1 个 token |

都带风扇。2026-12-31 的数字是 5 次运行的中位数，按下回车后 7 到 9 秒出第一个字。怎么测的见[性能](docs/dev/performance.zh-CN.md)。

JLCLab (LCKFB) TaishanPi 3M，Windows 11 23H2，2026-11-26，风扇开启：Llama-3.2-1B-Instruct Q8_0 默认设置下解码 **16.12 tok/s**（每个 token 62.0 ms），是同一块板子在 Linux 下 18.15 tok/s 的 89%。基准测试的每一组输出文字都相同。更多数据见[性能](docs/dev/performance.zh-CN.md)。

## 开发

[开发文档](docs/dev/README.md)（英文）。想修点什么？看[参与进来](CONTRIBUTING.zh-CN.md)：在 Linux 上就能测试，在自己的 fork 里编译。

## 许可证

GPL-2.0-only（[LICENSE](LICENSE)），与 charsiu 以及所参照的 Linux 驱动相同。包中的其他代码见 [THIRD_PARTY.md](THIRD_PARTY.md)。
