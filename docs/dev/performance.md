# Performance

Decode speed against Linux, where the time goes, and the switches. JLCLab (LCKFB) TaishanPi
3M, Windows 11 23H2, NPU at 594 MHz, Llama-3.2-1B-Instruct Q8_0 run as
charsiu w4a16, `tools/m7/m7-bench.ps1`. One run per arm per bench.

## Results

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

## Interrupt placement and the wait

Two switches, both off by default:

- `tools/npu-irq.ps1 -Cpu big` puts the NPU's interrupts (and so their DPCs)
  on one fast core, for either driver, and shows where they land. On Linux
  this gave 13 to 20 % decode on the RK3588 and cost about 1 % on the RK3576.
  On Windows it gave nothing (TaishanPi 4M, rknpumcdm, 2026-12-24, the
  policy written by hand): the interrupts moved from cpu0 and cpu1 to cpu7
  and decode stayed where it was, int4 29.62 and 31.16 tok/s against 28.35,
  int8 21.52 and 21.66 against 21.66. The waiter there reads the job's
  status from shared memory, so nothing waits for the DPC. Not run with
  rknpu.sys.
- `Device Parameters\WaitSpinUs` (rknpu.sys): a WAIT looks for its job's end
  for that long before it sleeps. A sleeping WAIT runs about 9 us after the
  DPC; expect 5 to 15 us less a round. `rknpu_wait_out.m7_flags` says
  `RKNPU_WAIT_OUT_SPUN` when the look was enough. Not run on a board.

## RK3588: Windows against Linux, one job at a time (2026-12-24)

TaishanPi 4M, rknpumcdm 0.33.34.435, Windows 26100.9711, NPU at 985 MHz as
the driver measures it, Qwen3-0.6B-Q8_0 with its step table, 127-token
prompt, 128 tokens, `-t 4 --spec 0` (the Linux protocol of r572). Medians of
3; the Linux column is the same board, interrupts where Linux puts them.

| | Windows | Linux | |
|---|---|---|---|
| int4 decode, tok/s | 30.22 (28.98 to 30.43) | 34.1 to 34.4 | 88 % |
| int8 decode, tok/s | 20.94 (20.74 to 21.65) | 27.5 to 27.8 | 76 % |
| the prompt, ms | 290 to 328 | 221 to 228 | |

A decode token is 112 rounds, a round is one job on each core. In a round
(int8 / int4, us): three `D3DKMTRender` calls one after the other 93 / 86,
of them 18 / 15 a call inside the driver; the CPU's share of the rows 178 /
58; then the wait 101 / 105. The last job of a round starts 36 to 42 us
after its render returned (dxgkrnl's scheduler; the first two 13 to 19 us,
before the pool takes the fast cores for the CPU's share) and its end is
seen 3 to 13 us after the interrupt. The NPU's own time for a decode job is
121, 160 and 148 us on cores 0, 1 and 2 with int8 and 78, 93 and 88 us with
int4. One run each, same text in every arm:

| changed | int4 | int8 |
|---|---|---|
| nothing | 30.41 | 21.80 |
| the CPU computes every row of a decode call (`CHARSIU_NPU3588_CPU_FRAC=1`) | 39.67 | 26.66 |
| the CPU computes none (`=0`) | 25.11 | 15.17 |
| a WAIT sleeps at once (`CHARSIU_MCDM_SPIN_US=0`) | 17.31 | 19.33 |
| a WAIT never sleeps (`=3000`) | 28.33 | 20.56 |
| `CHARSIU_MCDM_FAST=1` | 30.42 | 21.49 |
| three threads, no pinning, processor idle off | 30.12, 30.33, 30.90 | 21.88, 21.65, 21.87 |

So on this model the three renders of a round cost more than the NPU saves
in decode, and the sleeping wait (dxgkrnl's fence) costs 120 to 250 us a
job, which the 200 us look at the status already avoids. The same job with
no CPU work beside it (`rk3588_gemm_bench`, M = 1, three cores, median of
200, Linux r479 in brackets): K1024 N1024 122 us (65 to 67), K1024 N6144
398 (271 to 272), K3072 N1024 249 (147); the NPU's own time in them 44,
325 and 157 us. The second and third are longer than Linux's whole round,
which the submit path does not explain: whether the NPU really runs at
1 GHz here is the next thing to measure (the same bench with `NpuClock` 0).
`tools/m3/npu-bench.ps1 -Weights int4` runs the int4 arm; without it the
benches measure int8, as before.
`tools/m3/npu-split.ps1` is the script that took these numbers (about 8
minutes; it puts back the two settings it changes).

## Firmware settings that move the numbers

edk2-rk3576: "CPU Maximum Frequency" (1608 MHz by default), "CPU Idle
States" (off by default). The MADT gives every core EfficiencyClass 0, so
Windows' scheduler does not tell the clusters apart; the port's pinning
works around it for charsiu.

## RK3576: open questions (2026-12-24)

Read from the sources, nothing here ran on a board.

- The NPU clock is 594 MHz (GPLL / 2) at 800 mV on Windows and on mainline
  Linux alike: the firmware sets it, `rknpu.sys` writes no clock register on
  the RK3576 and only reads the mux and divider back (`rknputest info`). The
  vendor OPP table allows 800 MHz at 800 mV, 900 at 850 and 950 at 875 on
  its PVTPLL. 786 MHz computed wrong at 750 mV and right at 800 mV once. A
  firmware option for 786 MHz at 800 mV is the candidate; measure it on
  Linux first.
- The CPU share that helped the RK3588 is refuted here: `CHARSIU_NPU_CPU_FRAC`
  0, 0.10, 0.20, 0.30 gave 12.33, 7.20, 3.98, 2.76 tok/s on Linux. It stays 0.
- A decode call is 4 IOCTLs (two SUBMITs, two WAITs). What an IOCTL costs
  outside the driver has not been measured on the RK3576; a list SUBMIT and
  a list WAIT would halve the count. Run the default arm with
  `CHARSIU_RKNPU_STATS=1` and `WaitSpinUs` 0 and 200 before writing it.
- The numbers at the top of this page are from the M7 driver. The M8 SUBMIT
  and `WaitSpinUs` have not run a decode on a TaishanPi 3M.
