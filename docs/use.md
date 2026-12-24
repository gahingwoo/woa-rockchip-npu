# Use the NPU with charsiu

English | [简体中文](zh-CN/use.md)

`charsiu` runs language models on the NPU. Which boards, how to turn the NPU
on and how fast it is: [NPU and AI programs](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/npu.md).

## Install

From the [latest woa-rockchip release](https://github.com/gahingwoo/woa-rockchip/releases/latest):

1. the [driver package](https://github.com/gahingwoo/woa-rockchip/blob/main/docs/update.md):
   `install.cmd /online <board>`;
2. `rockchip-tools-arm64-<version>.zip`: unpack it and run its `install.cmd`;
3. restart.

## Commands

| Command | What it does |
|---|---|
| `charsiu pull` | lists the models; `charsiu pull <name>` downloads one, with its step table (`.aclip`) when it has one |
| `charsiu` | starts a conversation; Ctrl+C ends it |
| `charsiu "question"` | one answer |
| `charsiu list`, `charsiu rm <name>` | the models you have, delete one |
| `charsiu doctor` | what works and what is missing |
| `charsiu bench` | tokens a second on this board |
| `charsiu serve` | an OpenAI-compatible server on `http://127.0.0.1:11434`, for chat programs |

On the RK3588 a model with its step table runs with 4-bit weights, which is faster; without the table, or with `weights = int8` under `[npu]` in `config.ini`, with 8-bit weights. charsiu says which in one line.

`charsiu --help` lists the rest. Models are in `%LOCALAPPDATA%\charsiu\models`.
Beside each one charsiu keeps a second file that makes the next start fast:
Llama 3.2 1B takes 2.6 GB in all.

Models come from Hugging Face. Where it cannot be reached, as in mainland
China, `charsiu pull` takes the same file from ModelScope and says so. To
always use ModelScope, put `source = modelscope` under `[pull]` in
`%LOCALAPPDATA%\charsiu\config.ini`.

`charsiu serve --host 0.0.0.0` lets other computers on your network use it.
There is no password.

## Who may use the NPU

The tools package lets every user of this Windows use it. On a RK3576 board
several users' models share one memory area on the NPU, so one could read or
change another's data. If that matters, let only administrators use it: set
`UserAccess` to 0 ([how](dev/charsiu.md#who-may-use-the-npu)).

On the TaishanPi 4M with Windows 11 24H2 or later one program at a time has
the NPU; a second `charsiu` waits.

## Problems

| What you see | Do this |
|---|---|
| charsiu says there is no device | Firmware setup: set *NPU (experimental)* to Enabled |
| no driver | Install the driver package and restart |
| no model source can be reached | Check the network. A model file you already have works too: `charsiu run <file.gguf>` |
| no access | Restart once after installing the tools |
| About 3 tokens a second | The CPU is doing the work: `charsiu doctor` says why |
| Fast at first, then slower | Heat: fit a fan |

Installing by hand and testing a build: [developer documentation](dev/README.md).
