# woa-rockchip-npu

[简体中文](README.zh-CN.md)

Rockchip NPUs under Windows on Arm: a KMDF driver (`rknpu.sys`) and a
port of the [charsiu](https://github.com/gahingwoo/charsiu) LLM runtime,
so models that run on the NPU under Linux run on it under Windows. The
RK3576 is supported. RK3588 support is work in progress, board-tested on the
TaishanPi 4M (MCDM from Windows 26100).

New to these boards? Start at
[edk2-rk3576](https://github.com/gahingwoo/edk2-rk3576#from-a-new-board-to-windows-or-linux):
the firmware and Windows come first.

## Status

| Feature | Status |
|---|---|
| Driver, both NPU cores, driver-managed IOMMU | board-tested (JLCLab (LCKFB) TaishanPi 3M) |
| Radxa ROCK 4D | board-tested: the driver binds (edk2-rk3576 0.5.0 or later); no speed measured there |
| charsiu on the NPU, `charsiu_run` | board-tested (TaishanPi 3M) |
| Performance counters (`RK3576 NPU`) | board-tested (TaishanPi 3M) |
| SUBMIT phase timing (`rknputest submit-stats`) | CI only |
| `charsiu` commands, `charsiu serve`, installer | CI only |
| ArmSoM CM5-IO | board-tested on Windows 10 (in [woa-rockchip](https://github.com/gahingwoo/woa-rockchip#rk3576-boards)'s table) |
| RK3588 (JLCLab (LCKFB) TaishanPi 4M): `rknpu.sys`, three cores, charsiu's RK3588 backend | board-tested: driver and `rknputest info` ([RK3588](docs/rk3588.md)) |
| RK3588 MCDM driver (`rknpumcdm.sys`, Windows 26100 and later) | board-tested: jobs through dxgkrnl, Task Manager NPU graphs, charsiu exact ([MCDM](docs/mcdm.md)) |
| RK3588 NPU at 1 GHz | board-tested: no wrong result in the stress test, 393 tok/s prompt and 20.1 tok/s decode; needs firmware newer than v1.1-tspi4m.1 and a driver newer than release 0.8.1, otherwise 750 MHz |

The driver and charsiu ship in
[woa-rockchip](https://github.com/gahingwoo/woa-rockchip/releases/latest)
0.8.0 and later (driver package and tools); this repository has no release of its
own. After a board test, update this table (and the one in README.zh-CN.md).

## Result

Llama-3.2-1B-Instruct Q8_0 on the TaishanPi 3M, Windows 11 23H2, 2026-11-26,
fan on: **16.12 tok/s** decode (62.0 ms a token) with the defaults, 89% of
Linux's 18.15 tok/s on the same board. Every arm of the benchmark printed
the same text. More numbers: [performance](docs/dev/performance.md).

![Device Manager with Neural processors, Rockchip RK3576 NPU working properly; an NPU Chat console running Llama-3.2-1B on the NPU; a monitor widget](docs/imgs/tspi3m-2026-11-24-npu-chat.webp)

*TaishanPi 3M, 2026-11-24: the NPU under "Neural processors", a chat with
Llama-3.2-1B on the NPU, and rk-monitor showing CPU, GPU and NPU load.*

## Docs

- [Use](docs/use.md): turn the NPU on, install the driver, run a model
- [RK3588](docs/rk3588.md): the TaishanPi 4M, install and the first checks
- [MCDM](docs/mcdm.md): the RK3588 NPU as a Windows compute adapter (26100 and later)
- [charsiu on Windows](docs/charsiu.md): the commands, the installer, who
  may use the NPU
- Want to fix something? [CONTRIBUTING](CONTRIBUTING.md): test it on Linux
  without an NPU, build it in your fork
- Developers: [architecture and settings](docs/dev/architecture.md),
  [testing](docs/dev/testing.md), [performance](docs/dev/performance.md),
  [performance counters](docs/dev/perfcounters.md),
  [tools/m0](tools/m0/README.md) (the Linux measurement kit)

Layout: `drivers/rknpu` (the driver), `include/` (IOCTL interface, register
streams, allow list), `port/` (charsiu's device layer and compat shims),
`win/` (the `charsiu` front door and installer), `external/charsiu`
(submodule), `tools/` (rknputest, m3gen, the board scripts).

## License

GPL-2.0-only ([LICENSE](LICENSE)), the same as charsiu and the Linux driver
this follows. Other code in the packages: [THIRD_PARTY.md](THIRD_PARTY.md).
