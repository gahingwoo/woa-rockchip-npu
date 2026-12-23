# woa-rockchip-npu

[English](README.md)

在 Windows on Arm 上使用 Rockchip 芯片的 NPU：一个 KMDF 驱动（`rknpu.sys`），加上 [charsiu](https://github.com/gahingwoo/charsiu) 大模型运行时的移植，让在 Linux 上能用 NPU 跑的模型，在 Windows 上也能跑。目前支持 RK3576。RK3588 的支持仍在开发中，已在 TaishanPi 4M 上板测（Windows 26100 起用 MCDM）。

第一次接触这些板子？请从 [edk2-rk3576](https://github.com/gahingwoo/edk2-rk3576/blob/main/README.zh-CN.md) 开始：先装好固件和 Windows。

## 状态

| 功能 | 状态 |
|---|---|
| 驱动、两个 NPU 核心、驱动管理的 IOMMU | 板测通过（JLCLab (LCKFB) TaishanPi 3M） |
| Radxa ROCK 4D | 板测通过：驱动能绑定（edk2-rk3576 0.5.0 或更新）；没在上面测过速度 |
| charsiu 在 NPU 上运行，`charsiu_run` | 板测通过（TaishanPi 3M） |
| 性能计数器（`RK3576 NPU`） | 板测通过（TaishanPi 3M） |
| SUBMIT 分阶段计时（`rknputest submit-stats`） | 仅 CI |
| `charsiu` 命令、`charsiu serve`、安装脚本 | 仅 CI |
| ArmSoM CM5-IO | 在 Windows 10 上板测通过（见 [woa-rockchip](https://github.com/gahingwoo/woa-rockchip/blob/main/README.zh-CN.md) 的状态表） |
| RK3588（JLCLab (LCKFB) TaishanPi 4M）：`rknpu.sys`、三个核心、charsiu 的 RK3588 后端 | 板测通过：驱动和 `rknputest info`（[RK3588](docs/rk3588.md)，英文） |
| RK3588 MCDM 驱动（`rknpumcdm.sys`，Windows 26100 及以后） | 板测通过：作业经 dxgkrnl、任务管理器 NPU 曲线、charsiu 输出一致（[MCDM](docs/mcdm.md)，英文） |
| RK3588 NPU 跑 1 GHz | 板测通过：压力测试没有错误结果，读提示词 393 tok/s，生成 20.1 tok/s；固件要比 v1.1-tspi4m.1 新，驱动要比 0.8.1 正式版新，否则是 750 MHz |

驱动和 charsiu 随 [woa-rockchip](https://github.com/gahingwoo/woa-rockchip/releases/latest) 0.8.0 及以后的版本发布（驱动包和工具包），本仓库没有单独的正式版。板测之后请更新这张表（以及 README.md 里的那张）。

## 结果

JLCLab (LCKFB) TaishanPi 3M，Windows 11 23H2，2026-11-26，风扇开启：Llama-3.2-1B-Instruct Q8_0 默认设置下解码 **16.12 tok/s**（每个 token 62.0 ms），是同一块板子在 Linux 下 18.15 tok/s 的 89%。基准测试的每一组输出文字都相同。更多数据见[性能](docs/dev/performance.md)（英文）。

![设备管理器的"Neural processors"下 Rockchip RK3576 NPU 工作正常；NPU Chat 控制台在 NPU 上运行 Llama-3.2-1B；监视小组件](docs/imgs/tspi3m-2026-11-24-npu-chat.webp)

*TaishanPi 3M，2026-11-24："Neural processors"下的 NPU、在 NPU 上用 Llama-3.2-1B 对话，以及显示 CPU、GPU、NPU 负载的 rk-monitor。*

## 文档

- [使用](docs/zh-CN/use.md)：打开 NPU、安装驱动、跑模型
- [RK3588](docs/rk3588.md)（英文）：TaishanPi 4M 的安装和初步检查
- [MCDM](docs/mcdm.md)（英文）：把 RK3588 的 NPU 作为 Windows 计算设备（26100 及以后）
- [Windows 上的 charsiu](docs/zh-CN/charsiu.md)：命令、安装脚本、谁能用 NPU
- 想修点什么？看[参与进来](CONTRIBUTING.zh-CN.md)：在 Linux 上就能测试，在自己的 fork 里编译
- 开发文档（英文）：[架构和设置](docs/dev/architecture.md)、[测试](docs/dev/testing.md)、[性能](docs/dev/performance.md)、[性能计数器](docs/dev/perfcounters.md)、[tools/m0](tools/m0/README.md)

## 许可证

GPL-2.0-only（[LICENSE](LICENSE)），与 charsiu 以及所参照的 Linux 驱动相同。包中的其他代码见 [THIRD_PARTY.md](THIRD_PARTY.md)。
