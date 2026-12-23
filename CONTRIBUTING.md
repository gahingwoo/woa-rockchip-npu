# How to help

English | [简体中文](CONTRIBUTING.zh-CN.md)

The driver's interface, the jobs and the language model's port are all tested
on Linux against a made-up NPU. You need neither a board nor Windows to fix a
bug here.

A bug, a question, a model that works or does not: open an
[issue](https://github.com/gahingwoo/woa-rockchip-npu/issues/new). A page that
was wrong: the pencil on GitHub is enough.

## Get it and test it

On Linux (or WSL), with git, gcc, make and python3:

```sh
git clone https://github.com/gahingwoo/woa-rockchip-npu
cd woa-rockchip-npu
git submodule update --init     # charsiu, the program that runs the models
tools/checks/run.sh             # driver interface, jobs: 2 seconds
make -C port host check         # charsiu on the made-up NPU: 20 seconds
```

## Build it, without a Windows computer

Fork the repository, open **Actions** in your fork and enable it, and push
your branch: **CI** builds and test-signs everything in about 10 minutes. The
run has `rknpu-m7-arm64` (driver and test tool), `rknpumcdm-arm64` (the RK3588
driver for Windows 26100 and later) and `charsiu-m7-arm64`.

## Try it on a board

The steps are in [manual install](docs/dev/manual-install.md) (RK3576) and
[RK3588](docs/dev/rk3588.md); then:

```
rknputest.exe info
rknputest.exe m6          (RK3576; the RK3588 page has its own test)
```

Both end with `OK` or `PASS`, and `m6` compares every result with the CPU.
Put a fan on the chip before long runs.

**It went wrong:** Device Manager, Neural processors, Driver, **Roll Back
Driver** or **Disable**. Windows does not need the NPU to start. If it
stops at a blue screen all the same, turn "NPU (experimental)" off in the
firmware setup, start Windows and install the older driver.

## Send a pull request

`git commit -s`, push, open it against `main`. One topic each; a draft with a
question is fine. Say whether it ran on a board, and which; "not tested on a
board" is a fine answer. Name the source of code or register values from
elsewhere (Linux, a manual).

The checks run by themselves: the quick ones in a minute, the builds in about
10. When GitHub is busy they wait longer. Your first pull request waits for a
maintainer to start them; your own fork never waits for us.

`-s` adds a Signed-off-by line: you wrote this or may pass it on
([DCO](https://developercertificate.org/)). Forgot it?
`git rebase --signoff origin/main`. You stay the author of your commits.

## Where things are

| You want to change | Look in |
| --- | --- |
| Running a job, interrupts, clock | `drivers/rknpu/m3.c`, `hw.c`, `clock.c` |
| What a program may ask the driver | `include/rknpu_ioctl.h`, `drivers/rknpu/driver.c` |
| The NPU load counters | `drivers/rknpu/perf.c` |
| The RK3588 driver Task Manager shows | `drivers/rknpumcdm` |
| How charsiu reaches the driver | `port/device_rknpu.c` |
| The `charsiu` command and its installer | `win/charsiu.ps1`, `win/charsiu-install.ps1` |
| The test tool | `tools/rknputest` |

How the parts fit together: [architecture](docs/dev/architecture.md). The
model code itself lives in [charsiu](https://github.com/gahingwoo/charsiu).
