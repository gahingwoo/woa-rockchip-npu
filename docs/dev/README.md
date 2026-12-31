# Developer documentation

For people who change the driver or charsiu's port. User pages:
[use](../use.md) and woa-rockchip's
[NPU and AI programs](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.md).

| Page | What it covers |
|---|---|
| [Architecture](architecture.md) | the RK3576 driver, IOCTLs, every setting |
| [RK3588](rk3588.md) | the TaishanPi 4M: install a build, first checks, differences |
| [MCDM](mcdm.md) | the RK3588 NPU as a Windows compute adapter: design, tests, clock, back out |
| [ONNX Runtime](onnx.md) | the RK3588 NPU for programs that use ONNX Runtime: int8 models, for programs that load the plugin |
| [Manual install](manual-install.md) | a CI build on an RK3576 board, step by step |
| [charsiu](charsiu.md) | the installer script, files, who may open the NPU, board test |
| [Testing](testing.md) | what CI checks, how a board run is done |
| [Performance](performance.md) ([中文](performance.zh-CN.md)) | measurements and what moved them |
| [Performance counters](perfcounters.md) | the "RK3576 NPU" counters |
| [tools/m0](../../tools/m0/README.md) | the Linux measurement kit |

Until 2026-12-24 mcdm.md and rk3588.md were one folder up; source comments
still name them there.

Layout: `drivers/rknpu` (the driver), `include/` (IOCTL interface, register
streams, allow list), `port/` (charsiu's device layer and compat shims),
`onnx/` (the ONNX Runtime plugin), `win/` (the `charsiu` front door and
installer), `external/charsiu`
(submodule), `tools/` (rknputest, m3gen, the board scripts).

## Status

| Feature | Status |
|---|---|
| Driver, both NPU cores, driver-managed IOMMU | board-tested (JLCLab (LCKFB) TaishanPi 3M) |
| Radxa ROCK 4D | board-tested: the driver binds (edk2-rk3576 0.5.0 or later); no speed measured there |
| charsiu on the NPU, `charsiu_run` | board-tested (TaishanPi 3M) |
| A core after a real job was cut off in the middle (`rknputest cut`) | RK3576: board-tested (TaishanPi 3M), one run, 20 cuts, every job after one exact; a rare fault is not excluded. RK3588 (`npu_cut_test.exe`): CI only |
| Performance counters (`RK3576 NPU`) | board-tested (TaishanPi 3M) |
| SUBMIT phase timing (`rknputest submit-stats`) | CI only |
| `charsiu` commands, `charsiu serve` (woa-rockchip's tools package) | shipped since 0.8.0; no board run of every command recorded |
| `win/charsiu-install.ps1` | CI only |
| ArmSoM CM5-IO | board-tested on Windows 10 (in [woa-rockchip](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/dev/status.md)'s table) |
| RK3588 (JLCLab (LCKFB) TaishanPi 4M): `rknpu.sys`, three cores, charsiu's RK3588 backend | board-tested: driver and `rknputest info` ([RK3588](rk3588.md)) |
| RK3588 MCDM driver (`rknpumcdm.sys`, Windows 26100 and later) | board-tested: jobs through dxgkrnl, Task Manager NPU graphs, charsiu exact ([MCDM](mcdm.md)) |
| RK3588 NPU at 1 GHz | board-tested: no wrong result in the stress test, 393 tok/s prompt and 20.1 tok/s decode (a Q4 file run with 8-bit weights); needs firmware newer than v1.1-tspi4m.1 and a driver newer than release 0.8.1, otherwise 750 MHz |
| ONNX Runtime plugin, RK3588 ([ONNX](onnx.md)) | first version exact on the TaishanPi 4M; the current one CI only |
| One IOMMU directory per process (`NpuPerProcess = 1`, off by default) | CI only |

"board-tested" names the board. After a board test change this table and
woa-rockchip's [status.toml](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/dev/status.toml).
