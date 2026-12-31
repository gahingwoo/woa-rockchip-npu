# woa-rockchip-npu: Windows NPU driver for RK3588 and RK3576

English | [简体中文](README.zh-CN.md)

The NPU of the RK3588 and the RK3576 works under Windows on Arm. This is the
driver, released and in the driver package, with a port of
[charsiu](https://github.com/gahingwoo/charsiu), which runs language models on
the NPU. Boards: TaishanPi 4M (RK3588); ArmSoM CM5-IO, TaishanPi 3M and Radxa
ROCK 4D (RK3576).

| | RK3576 | RK3588 |
|---|---|---|
| Language models with charsiu, INT8 and INT4 | yes | yes |
| NPU graph in Task Manager | no | yes, Windows 11 24H2 and later |
| Copilot, DirectML, Windows ML, WebNN in browsers | no | no |

![Task Manager's NPU page for the Rockchip RK3588 NPU (MCDM) with the graphs of its three cores, all busy; next to it Charsiu Desktop answers a question](docs/imgs/tspi4m-2026-12-30-npu-mcdm.png)

*TaishanPi 4M (RK3588), Windows 11 26H2: Llama 3.2 1B answers in Charsiu
Desktop, and Task Manager shows the load of the three NPU cores. Taken on
2026-12-30 with a development build of charsiu.*

On the RK3588 the driver is an **MCDM** driver (Microsoft Compute Driver Model),
the kind Windows expects for an NPU: Windows lists the NPU as a compute device
of its own, Task Manager shows the load of each of its three cores, its memory and
its temperature, and a job that hangs resets its core and not the PC. On the RK3576, whose
newest Windows is 23H2, it is a KMDF driver. [How the MCDM driver works](docs/dev/mcdm.md).

## Use it

Rockchip Tools installs the driver and charsiu. The files are also on the
[releases page](https://github.com/gahingwoo/woa-rockchip-npu/releases/latest),
for those who build or test.

1. Open [Rockchip Tools](https://github.com/gahingwoo/rockchip-tools/releases/latest),
   choose **Update all** on the page Updates, and restart.
2. In a Command Prompt, run `charsiu pull` for the list of models, then
   `charsiu pull <name>` to download one.
3. Run `charsiu` to start a conversation.

More:

- [NPU and AI programs](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.md):
  which boards, turn it on, how fast
- [Use the NPU with charsiu](docs/use.md): install, commands, problems

## Result

| Board | Model | Answer |
|---|---|---|
| TaishanPi 4M (RK3588), NPU at 1 GHz, 2026-12-31 | Qwen3 0.6B, Q4 file run with 8-bit weights | 27.9 tokens a second |
| the same | Qwen3 0.6B, Q4, 4-bit weights: faster, less accurate | 34.5 tokens a second |
| the same | Llama 3.2 1B, Q4, 4-bit weights | 25.9 tokens a second |
| TaishanPi 3M (RK3576), 2026-12-31 | Qwen3 0.6B, Q8 | 22.7 tokens a second |
| the same | Llama 3.2 1B, Q4 | 18.2 tokens a second |
| TaishanPi 4M, NPU at 1 GHz, 2026-12-22 | Qwen3 0.6B, Q4 file run with 8-bit weights | 20.1 tokens a second |
| TaishanPi 3M, 2026-11-26 | Llama 3.2 1B, Q8 | 16.1 tokens a second |

All with a fan. The rows of 2026-12-31 are the middle of 5 runs; the first word
came 7 to 9 seconds after Enter. How they were measured:
[performance](docs/dev/performance.md).

Llama-3.2-1B-Instruct Q8_0 on the TaishanPi 3M, Windows 11 23H2, 2026-11-26,
fan on: **16.12 tok/s** decode (62.0 ms a token) with the defaults, 89% of
Linux's 18.15 tok/s on the same board. Every arm of the benchmark printed
the same text. More numbers: [performance](docs/dev/performance.md).

## Change it

[Developer documentation](docs/dev/README.md) and [CONTRIBUTING](CONTRIBUTING.md):
test it on Linux without an NPU, build it in your fork.

## License

GPL-2.0-only ([LICENSE](LICENSE)), the same as charsiu and the Linux driver
this follows. Other code in the packages: [THIRD_PARTY.md](THIRD_PARTY.md).
