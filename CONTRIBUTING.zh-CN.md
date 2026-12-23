# 参与进来

[English](CONTRIBUTING.md) | 简体中文

驱动接口、任务和大模型程序的移植，都能在 Linux 上用模拟的 NPU 测试。在这里修问题，不需要板子，也不需要 Windows。

发现问题、有疑问、某个模型能跑或不能跑：开一个 [issue](https://github.com/gahingwoo/woa-rockchip-npu/issues/new)，中文也可以。哪一页写错了，直接点 GitHub 上的铅笔图标。

## 下载和测试

在 Linux（或 WSL）上，需要 git、gcc、make 和 python3：

```sh
git clone https://github.com/gahingwoo/woa-rockchip-npu
cd woa-rockchip-npu
git submodule update --init     # charsiu，运行模型的程序
tools/checks/run.sh             # 驱动接口和任务：2 秒
make -C port host check         # charsiu 跑在模拟的 NPU 上：20 秒
```

## 编译，不需要 Windows 电脑

Fork 本仓库，在你的 fork 里打开 **Actions** 并启用，然后推送分支：**CI** 约 10 分钟编译并测试签名全部内容。那次运行里有 `rknpu-m7-arm64`（驱动和测试工具）、`rknpumcdm-arm64`（RK3588 在 Windows 26100 及以后用的驱动）和 `charsiu-m7-arm64`。

## 在板子上试

步骤在[手动安装](docs/dev/manual-install.zh-CN.md)（RK3576）和 [RK3588](docs/dev/rk3588.md)（英文）里，装好后运行：

```
rknputest.exe info
rknputest.exe m6          （RK3576；RK3588 的测试在它自己那一页）
```

两个都以 `OK` 或 `PASS` 结束，`m6` 会把每个结果和 CPU 算的比较。长时间运行前请给芯片装风扇。

**出了问题：**设备管理器，神经处理器，驱动程序，**回退驱动程序**或**禁用设备**。Windows 启动用不到 NPU。如果还是蓝屏，在固件设置里关掉 “NPU (experimental)”，进 Windows 装回旧驱动。

## 提交 PR

`git commit -s`，推送，向 `main` 开 PR。一个 PR 只做一件事；带着问题的草稿也可以。写明有没有在板子上跑过、哪块板；“没有上板测试”也完全可以。代码或寄存器数值来自别处（Linux、手册）的，写上出处。

检查会自动运行：快速测试一分钟，编译约 10 分钟，GitHub 繁忙时要多等一会儿。第一次提 PR 要等维护者点一下才开始检查；在自己的 fork 里不用等我们。

`-s` 会加一行 Signed-off-by，意思是代码是你写的，或者你有权提交（[DCO](https://developercertificate.org/)）。忘了加？`git rebase --signoff origin/main`。提交的作者始终是你。

## 代码在哪里

| 想改什么 | 看哪里 |
| --- | --- |
| 运行任务、中断、频率 | `drivers/rknpu/m3.c`、`hw.c`、`clock.c` |
| 程序能向驱动要求什么 | `include/rknpu_ioctl.h`、`drivers/rknpu/driver.c` |
| NPU 负载的性能计数器 | `drivers/rknpu/perf.c` |
| 任务管理器里显示的 RK3588 驱动 | `drivers/rknpumcdm` |
| charsiu 怎样用到驱动 | `port/device_rknpu.c` |
| `charsiu` 命令和安装程序 | `win/charsiu.ps1`、`win/charsiu-install.ps1` |
| 测试工具 | `tools/rknputest` |

各部分怎样配合：[architecture](docs/dev/architecture.md)（英文）。模型本身的代码在 [charsiu](https://github.com/gahingwoo/charsiu)。
