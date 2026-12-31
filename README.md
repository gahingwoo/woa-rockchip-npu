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

![Device Manager with Neural processors, Rockchip RK3576 NPU working properly; an NPU Chat console running Llama-3.2-1B on the NPU; a monitor widget](docs/imgs/tspi3m-2026-11-24-npu-chat.webp)

*TaishanPi 3M, 2026-11-24: the NPU under "Neural processors", a chat with
Llama-3.2-1B on the NPU, and rk-monitor showing CPU, GPU and NPU load.*

On the RK3588 the driver is an **MCDM** driver (Microsoft Compute Driver Model),
the kind Windows expects for an NPU: Windows lists the NPU as a compute device
of its own, Task Manager shows the load of each of its three cores, its memory and
its temperature, and a job that hangs resets its core and not the PC. On the RK3576, whose
newest Windows is 23H2, it is a KMDF driver. [How the MCDM driver works](docs/dev/mcdm.md).

## Use it

- [NPU and AI programs](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.md):
  which boards, turn it on, how fast
- [Use the NPU with charsiu](docs/use.md): install, commands, problems

The driver and charsiu come in the packages of
[woa-rockchip](https://github.com/gahingwoo/woa-rockchip/releases/latest);
this repository has no release of its own.

## Result

| Board | Model | Answer |
|---|---|---|
| TaishanPi 4M (RK3588), NPU at 1 GHz, 2026-12-31 | Qwen3 0.6B, Q4 file run with 8-bit weights | 27.9 tokens a second |
| the same | Qwen3 0.6B, Q4, 4-bit weights: faster, less accurate | 34.5 tokens a second |
| the same | Llama 3.2 1B, Q4, 4-bit weights | 25.9 tokens a second |
| TaishanPi 3M (RK3576), 2026-12-31 | Qwen3 0.6B, Q8 | 22.8 tokens a second |
| the same | Llama 3.2 1B, Q4 | 18.6 tokens a second |
| TaishanPi 4M, NPU at 1 GHz, 2026-12-22 | Qwen3 0.6B, Q4 file run with 8-bit weights | 20.1 tokens a second |
| TaishanPi 3M, 2026-11-26 | Llama 3.2 1B, Q8 | 16.1 tokens a second |

All with a fan. The rows of 2026-12-31 are the middle of 5 runs; the first word
came 7 to 8 seconds after Enter. How they were measured:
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
