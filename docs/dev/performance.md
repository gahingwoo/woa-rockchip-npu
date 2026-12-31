# Performance

English | [简体中文](performance.zh-CN.md)

What a user gets, then decode speed against Linux, where the time goes, and
the switches.

## A question at the prompt, 2026-12-31

`charsiu run MODEL "question"` with the default settings and a fan. One start
that is not counted, then 5; the middle one is in the table. "First word" is
from Enter to the first word, with the model's prepared weights already on
disk. The first start of a model takes 0.5 to 2 minutes.

TaishanPi 4M (RK3588), Windows 11 26H2 (26300.10251), firmware v1.1-woa.2, NPU
driver 8.12.15.369, NPU at 988 MHz (the 1 GHz setting), 49 to 56 C, a question
of about 150 tokens, 128 tokens of answer:

| Model | Weights | tok/s | the 5 runs | question, tok/s | first word |
|---|---|---|---|---|---|
| Qwen3 0.6B, Q4_0 file | 8-bit, the default | **27.9** | 28.2 27.8 27.9 28.1 26.9 | 474 | 6.7 s |
| Qwen3 0.6B, Q4_0 file | 4-bit, `weights = int4` | 34.5 | 34.7 34.9 34.2 34.5 33.2 | 451 | 7.4 s |
| Llama 3.2 1B, Q4_0 file | 4-bit, the default | **25.9** | 25.8 25.9 27.2 25.1 27.1 | 300 | 8.1 s |
| Qwen3 0.6B, version before (c42e2f3) | 8-bit, one NPU core | 17.8 | 17.5 17.8 17.5 17.8 17.8 | 296 | 24.7 s |
| Llama 3.2 1B, version before (c42e2f3) | 8-bit, one NPU core | 10.3 | 10.2 10.3 10.3 10.3 10.4 | 175 | 25.3 s |

TaishanPi 3M (RK3576, 4 GB), Windows 11 23H2 (22631.6199), firmware
0.7.4-rc1, NPU driver 1.10.58.447, 47 to 51 C, a short question, 64 tokens of
answer:

| Model | Weights | tok/s | the 5 runs | first word | version before (c42e2f3) |
|---|---|---|---|---|---|
| Qwen3 0.6B, Q8_0 file | 4-bit, some layers 8-bit, the default | **22.7** | 22.5 22.7 23.2 21.3 23.1 | 8.1 s | 25.7 tok/s, 26.8 s |
| Qwen3 0.6B, Q8_0 file | 4-bit, `accurate = no` | 24.9 | 25.5 24.9 22.7 24.9 25.3 | 7.0 s | |
| Llama 3.2 1B, Q4_0 file | 4-bit, the default | **18.2** | 18.2 17.8 18.8 17.7 18.7 | 8.6 s | 16.3 tok/s, 29.6 s |
| Gemma 3 1B, Q4_0 file | 4-bit, some layers 8-bit, the default | **16.9** | 16.5 16.4 16.9 17.0 17.3 | 8.3 s | 14.0 tok/s, 27.6 s |
| SmolLM2 1.7B, Q4_0 file | 4-bit, some layers 8-bit, the default | **11.0** | 11.0 10.9 10.8 11.2 11.1 | 12.3 s | 11.7 tok/s, 33.2 s |

The TaishanPi 3M rows are charsiu e3447da, except `accurate = no`, which is
2cd52d8 like the TaishanPi 4M rows; nothing between the two changes those.

With a browser open: SmolLM2 1.7B on the TaishanPi 3M, Edge freshly opened with
ordinary web pages, 3 runs of each version in turn, tokens a second and first
word. It needs 1.5 GB for the NPU, and Windows pages the browser out for it.

| Edge | Before (c42e2f3) | Now |
|---|---|---|
| 6 windows, 0.8 GB | 11.8 12.1 12.6, about 38 s | 10.4 10.1 10.6, 16 to 33 s |
| 14 windows, 2.6 GB | 10.2 11.6 12.0, 39 to 72 s | 6.2 9.3 9.7, 16 to 18 s |

The first of the last three also wrote the model's prepared weights: 455 s to
the first word. That happens once, better with the browser closed.

Why some models keep 8-bit layers, or 8-bit weights: they answer better.
30 short questions with one right answer ("What is the capital of Japan?"),
asked once each on the TaishanPi 4M and marked by a script:

| Model | 4-bit | 8-bit |
|---|---|---|
| Qwen3 0.6B, Q4_0 file | 16 of 30 | 22 of 30 |
| Llama 3.2 1B, Q4_0 file | 30 of 30 | 27 of 30 |

A model this small also gets easy questions wrong. For the RK3576 the choice
follows charsiu's own chat check.

## Against Linux

JLCLab (LCKFB) TaishanPi 3M, Windows 11 23H2, NPU at 594 MHz,
Llama-3.2-1B-Instruct Q8_0 run as charsiu w4a16, `tools/m7/m7-bench.ps1`. One
run per arm per bench.

| Run | tok/s | ms a token | of Linux |
|---|---|---|---|
| Linux, charsiu on rocket, CPU pinned at maximum | 18.15 | 55.1 | |
| Windows, M7 defaults, 2026-11-26, fan on | **16.12** | 62.0 | 89% |
| Windows, M7 defaults, 2026-11-25, fan off (thermally throttled) | 12.91 | 77.5 | 71% |
| Windows, M7 defaults, 2026-11-24, CPU 2208 / 2016 MHz (rknpu 8.54.38.606) | 15.05 | | 83% |
| Windows, M7 defaults, 2026-11-24, CPU 1608 MHz (rknpu 5.13.22.1) | 14.23 | | 78% |
| Windows, M6 driver and port, 2026-11-24 | 12.12 | 82.5 | 67% |

The 2026-11-25 and 2026-11-26 runs used the M7 driver (`m7-defaults`,
23790ab), before the M8 SUBMIT changes. Keep a fan on the SoC: without it the
same bench lost 3.2 tok/s.

## Each switch, 2026-11-26

Each arm against the defaults of the same run (`short-npu2`, 62.0 ms a
token). Positive is slower. All arms printed the same text.

| arm | what it changes | ms a token |
|---|---|---|
| `short-noucache` | `CHARSIU_RKNPU_UCACHE=0` | +0.1 |
| `short-nofuse` | `CHARSIU_RKNPU_UCACHE=0 CHARSIU_RKNPU_FUSE=0` | +1.4 |
| `short-nopin` | `CHARSIU_WIN_SYSFS=0`, decode thread not pinned | +15.5 |
| `short-pthread` | `CHARSIU_WIN_SYNC=pthread` | -0.8 |
| `short-spin` | `CHARSIU_WIN_SPIN_US=50` | +4.6 |
| `short-noqos` | `CHARSIU_NPU_IDLE=1`, no CPU hold | +9.8 |
| `short-async` | `CHARSIU_RKNPU_ASYNC=1` | +14.1 |
| `short-idle` | processor idle disabled for the arm | +7.0 |
| `short-npu1` | `CHARSIU_NPU_ONEDEV=1`, one core | +41.2 |
| `short-m6` | every M7 change off, no weight cache | 218.9 ms (4.57 tok/s) |

A single arm moves 3 to 6 ms a token for no reason. `short-noucache` is an
A/A run on this board: the user-mode cache maintenance probe traps
(`SCTLR_EL1.UCI` is 0), so both arms do the maintenance in the driver.

The 2026-11-24 runs (1608 MHz / 2208 MHz CPU) that set the current defaults,
against the defaults of that time:

| arm | run 1 | run 3 | decision |
|---|---|---|---|
| `CHARSIU_WIN_SPIN_US=0` | -6.3 | -3.5 | spin 0 became the default (no slower, spends no CPU) |
| `CHARSIU_RKNPU_UCACHE=1` | -5.9 | -3.2 | A/A (probe trapped); default 1 anyway, user mode where a kernel allows it |
| `CHARSIU_RKNPU_ASYNC=1` | +9.4 | +14.4 | stays off |
| one core | +23.5 | +35.0 | both cores stay |
| `CHARSIU_RKNPU_FUSE=0` | -3.7 | +4.6 | noise; stays on |
| no CPU hold | -6.1 | +5.7 | noise; stays on |
| processor idle disabled | -4.2 | -1.8 | a power-scheme change, not taken |
| decode thread not pinned | +5.3 | | pinning stays |

## Staging and the weight cache

`charsiu_run --cache` keeps the quantised weights beside the model.
2026-11-26: 97.9 s staging without it, 102.8 s writing it, 20.6 s the first
read, 12.8 to 14.2 s after. 2026-11-24 (run 1): 77.2 s without, 20.5 s first
read, 4 to 5 s after.

charsiu 0.2 (branch charsiu-perf), TaishanPi 3M, 2026-11-28:

| start | old (6e38a09) | charsiu-perf |
|---|---|---|
| cache in memory | 7 to 13 s | 1.5 to 2.4 s |
| first after a reboot | 16.3 s | 13.6 s |
| decode | 18.3 to 18.9 tok/s | 18.5 to 20.1 tok/s (both noisy) |

What changed: the cache is mapped, not copied into private memory
(`CHARSIU_WCACHE_MAP`); each record is read in sequentially just before it
is used, and skipped when it is already in memory; int4 slices are packed
straight from the packed codes (`CHARSIU_NPU_PACK_DIRECT`) and copied into
the buffers on the pool (`CHARSIU_NPU_COPY_POOL`); speculative decoding is
off by default on Windows (`CHARSIU_SPEC=auto` turns it on; it was slower
here). `=0` turns each switch off. A cold start is now mostly the eMMC
(about 60 MB/s) and the driver's CREATE_BO (about 2.3 s).
`tools/charsiu-perf/cp-bench.ps1` reruns the comparison.

## Where the time goes

The NPU is busy about 34 ms a token per core on both Windows and Linux. The
gap is the time it sits idle between jobs. The M6 attribution, ranked:

1. CPU work slower, about 12 ms: decode thread not pinned to the A72s, a slow
   pool barrier, CPU at 1608 against Linux's 2208 MHz.
2. SUBMIT IOCTL, twice a call, serial, about 9 ms.
3. PREP_BO and FINI_BO as one IOCTL each, 380 a token, about 6 ms.
4. Interrupt to waiter, 1 to 2 ms.

What M7 changed, each behind a switch ([settings](architecture.md#settings)):
PREP and FINI fused into WAIT and SUBMIT (4 IOCTLs a decode call instead of
10), a lean WAIT and a wake boost, the decode thread pinned from Windows'
core data, SRW locks for charsiu's pool, the CPU hold, user-mode cache
maintenance where allowed, and the weight cache. Overlapping a call's two
SUBMITs exists and is off: it was slower in every run, and it moves a SUBMIT
failure where charsiu's decode path does not check it.

SUBMIT on the M7 driver: about 110 us, about 100 of it inside `NpuSubmit`.
The interrupt reaches the DPC in 3 to 4 us; the DPC wakes the waiter in
about 9 us.

## SUBMIT phases (M8, CI only)

The driver splits each SUBMIT into the `RKNPU_SP_*` phases in
`rknpu_ioctl.h`. `rknputest submit-stats [--reset]` and `rknputest info`
print the per-core sums; `CHARSIU_RKNPU_STATS=1` makes charsiu print its
own; `m7-bench.ps1` puts them in `decode.txt`. M8 checks streams in a cached
shadow instead of the write-combined arena (M7 read every entry from DRAM
twice) and reads only the six registers the power and clock check depends
on. `CHARSIU_RKNPU_M7SUBMIT=1` (arm `short-m7submit`) asks an M8 driver for
M7's way, as the before and after. Not on a board yet.

## Firmware settings that move the numbers

edk2-rk3576: "CPU Maximum Frequency" (1608 MHz by default), "CPU Idle
States" (off by default). The MADT gives every core EfficiencyClass 0, so
Windows' scheduler does not tell the clusters apart; the port's pinning
works around it for charsiu.
