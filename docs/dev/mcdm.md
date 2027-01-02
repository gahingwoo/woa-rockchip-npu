# MCDM driver for the RK3588 NPU

Status: board-tested on the TaishanPi 4M (2026-12-16): burn exact on 3
cores, Task Manager NPU graphs, per-engine TDR recovery, and charsiu's
day-one exact over MCDM on 3 cores and on 1. With the `CHARSIU_MCDM_REWAIT`
fix (2026-12-17, Qwen3-0.6B-Q4_0, medians of 3) prompt was 247.6 against
176.2 tok/s with KMDF, and decode 17.8 against 19.5, both at 750 MHz. At
1 GHz (2026-12-22) the board reached 393 tok/s prompt and 20.1 decode (both int8 weights, from the Q4_0 file), with no wrong
result in the stress test. "Speed of both drivers" below measures it.

`rknpumcdm.sys` lets Windows see the TaishanPi 4M NPU as a compute-only
(MCDM) adapter. That is what Task Manager and DXCore list. It replaces
`rknpu.sys` on `ACPI\RKCP3588` on build 26100 and later. The RK3576 boards
and 23H2 keep `rknpu.sys`.

What it does:

- dxgkrnl starts the adapter: WDDM 2.6, `ComputeOnly`, physical addressing.
  It has three engines, `RK3588 NPU core 0..2`, plus a paging node.
- The INF marks it as an NPU (`DXCoreAttributes` = the NPU hardware type).
- M1: NPU jobs go through the dxgkrnl scheduler, so the Task Manager NPU
  graph moves. One job is one `D3DKMTRender` on the chosen core's node.
  charsiu's buffers are pieces of heaps, VidMm allocations that the driver
  maps into the NPU at fixed addresses. The job's result comes back
  through a monitored fence and a status record. The layout is in
  `include/rknpu_mcdm.h`.
- Everything else (GET_INFO, RESET, the M0 path) still travels in
  `D3DKMTEscape`. `CHARSIU_NPU_TRANSPORT` picks the path:

  | Value | Path |
  |---|---|
  | `auto` (default) | `rknpu.sys` if it is there, otherwise as `mcdm` |
  | `mcdm` | jobs through `D3DKMTRender`; an M0 driver keeps the escape |
  | `mcdm-escape` | M0: everything through the escape, for A/B |
  | `kmdf` | `rknpu.sys` only |

  With `CHARSIU_RKNPU_STATS=1` the transport says which path it took and,
  at exit, the average `D3DKMTRender` and wait times.

M2: a job that hangs is recovered per engine. dxgkrnl asks for a
preemption, gets none within TdrDelay (2 s) and calls ResetEngine on that
core's node only. The driver stops the core, writes the job's status
(`RKNPU_JOB_TIMEOUT`), hands the queued jobs back to dxgkrnl, resets the
core through the `_DSM`, turns its IOMMU paging back on and returns the
aborted job's fence. The process that owned the job gets a device in error
(charsiu's next round opens a new one); the other cores keep running.
Preemption is answered at the job boundary. A job that faults ends with
its error, as at M1, unless `FaultReport` is 1. One process at a time.

| Device Parameters value | Default | Meaning |
|---|---|---|
| `FaultReport` | 0 | 1: a faulting job is reported as `DXGK_INTERRUPT_DMA_FAULTED` and dxgkrnl resets the engine |
| `ResetEngineStrict` | 0 | 1: ResetEngine fails when the `_DSM` reset fails, so dxgkrnl resets the whole adapter |
| `PagingOnNode` | 1 | 0: map and unmap heaps while VidMm builds the paging buffer, and complete the paging node at once (before this switch) |
| `PatchList` | 1 | 0: a render lists no patch locations, so dxgkrnl patches nothing before SubmitCommand (M3 A/B for the per-job cost) |
| `NodePerfData` | 1 | 1: answer QAI 24 to 27 (NPU clock, no sensors), which Task Manager's engine graphs need; 0: refuse them |
| `CoreEngineType` | 0 | engine type of the core nodes: 0 OTHER, 1 3D, 6 COPY, ...; `Core0EngineType` .. `Core2EngineType` set one core |
| `NpuTemp` | 1 | 0: do not read the NPU temperature |
| `NpuTrio` | 1 | 0: no MCDM_TRIO for any program on this PC (below): every job is rendered |
| `NpuChain` | 1 | 0: no chained tasks for any program on this PC (below) |

All are read when the device starts.

The paging node (node 3, Task Manager's "Copy") does real work: mapping a
heap means its kernel view, a cache clean, its IOMMU entries and the TLB
zap. With `PagingOnNode` 1 that work runs on a worker thread while the
node's packet runs, and the packet completes when it is done, so the Copy
graph shows how long VidMm's paging takes. Operations with no DMA buffer
to hand over still run at once.

The NPU temperature is the TSADC's channel 6, which the firmware leaves
sampling; the driver only reads it (`NpuTemp` 0 turns that off) and only
if the CRU says the TSADC is clocked and out of reset. It goes to dxgkrnl
as the adapter's temperature, which Task Manager shows on the NPU page.
`npumcdmtest` and `npumcdmtest stats` print it both as dxgkrnl reports it
and as the driver read it.

## What you need

From one CI run of this repository's `main`:

- `rknpumcdm-arm64`: the driver, `signer.cer`, this file.
- `charsiu-m7-arm64`: `npumcdmtest.exe`, `rk3588_gemm_test.exe`, `day-one.ps1`.

The board: Windows 11 IoT 26H2 (26300) with test signing on. `rknpu.sys` is
bound to `ACPI\RKCP3588\0` today.

## Install (replaces rknpu.sys)

Unpack both artifacts into `C:\mcdm`. Then, as administrator:

```
pnputil /enum-drivers /class ComputeAccelerator
certutil -addstore -f Root C:\mcdm\signer.cer
certutil -addstore -f TrustedPublisher C:\mcdm\signer.cer
pnputil /add-driver C:\mcdm\rknpumcdm\rknpumcdm.inf /install
shutdown /r /t 0
```

Note the `oemNN.inf` of `rknpu.inf` from the first command, and leave it in
the driver store: it is the way back. The MCDM INF ranks higher
(`FeatureScore`), so the device moves to it.

If Device Manager still shows "Rockchip RK3588 NPU", move it by hand: Update
driver, then Browse, then Let me pick, then "Rockchip RK3588 NPU (MCDM)".

## Test

1. Is the driver bound and started? A Code 43 means dxgkrnl refused it.

   ```
   pnputil /enum-devices /instanceid "ACPI\RKCP3588\0" /drivers
   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP3588\0\Device Parameters\rknpumcdm"
   ```

   Expect `Started 0x1`, `AdapterLuidLow/High`, and `QAI_1` (DRIVERCAPS),
   `QAI_11` (QUERYSEGMENT4), `QAI_10` and `QAI_15` all `0x0`. There should be
   no `Fail_*` value. `ResInterrupts` should be 3.

2. How Windows sees it, as administrator: `C:\mcdm\npumcdmtest.exe`.

   It looks for the adapter three ways, in the order charsiu uses:
   `D3DKMTEnumAdapters3` with compute-only adapters, then DXCore's NPU
   adapters opened by LUID, then `D3DKMTEnumAdapters2`. The last one never
   lists a compute-only adapter (on 26300 it shows only the Basic Display
   and Basic Render adapters).

   Expect:
   - the adapter type `ComputeOnly`, probably with `Prototype` (physical mode);
   - `RKNPU_ESCAPE_PING: rknpumcdm`;
   - `GET_INFO` with SoC 3588 and 3 cores;
   - a DXCore line `"Rockchip RK3588 NPU (MCDM)": HW:NPU`;
   - `RESULT: ... (found by ...), escape round trip OK` (exit 0).

   The DXCore line says which hardware type Windows gave the adapter.

3. Task Manager, Performance tab. Write down the label exactly: "NPU 0",
   "GPU 1", or nothing. Also note the engine names. The graph is flat while
   nothing runs.

4. charsiu over the escape (the M0 check, still there for A/B):

   ```
   set CHARSIU_NPU_TRANSPORT=mcdm-escape
   C:\mcdm\rk3588_gemm_test.exe
   ```

   Expect the control PASS and `18 of 18 shapes pass`. The graph stays flat:
   escaped jobs do not pass through dxgkrnl.

5. M1, the Render path. `npumcdmtest.exe` should now also print
   `MCDM_INFO: M1, Render path on`. Then, as administrator, with Task
   Manager open on the NPU 0 page:

   ```
   C:\mcdm\npumcdmtest.exe burn 30
   ```

   Expect every round's bench line, `core 0/1/2 +N jobs` after each round,
   and `RESULT: burn PASS`. Write down whether each engine graph
   (`RK3588 NPU core 0/1/2`) moves while it runs. Then:

   ```
   set CHARSIU_NPU_TRANSPORT=mcdm
   set CHARSIU_RKNPU_STATS=1
   C:\mcdm\rk3588_gemm_test.exe
   ```

   Expect `jobs go through D3DKMTRender (M1)`, `18 of 18 shapes pass`, and a
   last `rknpumcdm render:` line with the Render and wait times. Then the
   same with `CHARSIU_NPU_TRANSPORT=mcdm-escape` for the escape times.
   Then `day-one.ps1 -Cores 3` (it uses `auto`, so the Render path): the
   logits fnv64 must be `9363d6e93c06e3ac` on the CPU and on the NPU.
   `npumcdmtest.exe` afterwards shows the per-core counts.

If step 1 shows Code 43, collect the `rknpumcdm` registry key: the first
`QAI_*` with a non-zero value is the refusal. Also collect
`Get-WinEvent -LogName System -MaxEvents 50 | ? ProviderName -match 'Dxg|Display'`.

## NPU memory in Task Manager

charsiu's buffers have been VidMm allocations since M1: on the Render path
(`CHARSIU_NPU_TRANSPORT=mcdm` or `auto`) every buffer is a piece of a heap
that `D3DKMTCreateAllocation2` makes in the adapter's one aperture segment
(2 GiB, which Task Manager shows as shared memory), made resident with
`D3DKMTMakeResident` and mapped with `D3DKMTLock2`. The driver maps a
heap's pages into the NPU IOMMU at a fixed address when VidMm maps the heap
(`maps` in `MCDM_INFO` counts that); `heaps` is how many are alive now.
`CHARSIU_NPU_TRANSPORT=mcdm-escape` is the old path, buffers the driver
allocates itself, which VidMm does not see.

`burn`'s GEMM fits in one 16 MiB heap, held only while a round runs (each
round opens and closes its device), so Task Manager's "0.0 GB" was right
for it: it rounds to 0.1 GB. To see the number move:

```
C:\mcdm\npumcdmtest.exe burn 30 --hold 512
```

PASS: Task Manager's NPU 0 shared memory reads about 0.5 GB during the
burn, and the burn's last lines show `adapter shared usage` and
`this process's shared usage` near `the driver's live heaps` (512 MiB plus
the bench's). During `day-one.ps1` the shared memory should be near the
model's buffers; `npumcdmtest stats` in a second window prints the same
lines at any moment. If the PDH lines stay at 0 while the heaps are large,
VidMm does not count the aperture segment for Task Manager, and M3 moves
the heaps to a memory segment.

## Test M2: a hang recovers per engine

As administrator, with Task Manager open on the NPU 0 page:

```
$env:CHARSIU_MCDM_TRIO = '0'
C:\mcdm\npumcdmtest.exe hang --core 1
C:\mcdm\npumcdmtest.exe hang --core 0 --burn 30
```

`CHARSIU_MCDM_TRIO=0` because dxgkrnl, whose recovery this is, does not know an
MCDM_TRIO job: without it the driver stops the job itself.

Each run submits one job that never ends (a stream of two zero entries)
on the given core, waits up to 30 s, prints what recovered it, the System
log's Display and DxgKrnl events, then runs `burn` (10 s by default).

PASS looks like:

- `the job's status is back, result 1 (stopped by the reset)` after about
  2 to 4 s;
- on the hung core `engine resets +1, aborted +1`, on the other two cores
  `engine resets +0`, and `ResetFromTimeout +0`;
- a Display event 4101 ("Display driver rknpumcdm stopped responding and
  has successfully recovered") or none, but no bugcheck;
- `RESULT: hang recovered by one engine reset on that core only`, then
  `RESULT: burn PASS`, and the engine graphs move again.

Temperature: Task Manager's NPU 0 page should show a temperature close to
the ACPI zone `\_SB.TZ06`, and `npumcdmtest stats` a line `temperature:
dxgkrnl's ADAPTERPERFDATA ... Task Manager shows it`.

Note `_DSM failed` and the last reset status: the `_DSM` reset runs here
for the first time through dxgkrnl. Do not run `hang` more than 4 times a
minute: Windows bugchecks (0x117) after 5 TDRs in 60 s. `npumcdmtest` and
`npumcdmtest stats` print the same counters at any time.

If the core stays hung (`NO status` after 30 s), restart Windows and send
the output.

## Test: the Copy engine moves with paging

As administrator, with Task Manager open on the NPU 0 page and the Copy
graph shown:

```
C:\mcdm\npumcdmtest.exe burn 30 --hold 1024
```

PASS: Copy rises while the 1 GiB is mapped at the start and unmapped at
the end, and blips once a round (each round maps and unmaps its 16 MiB
heap). The burn's last lines print `paging node 3 (Copy)`: dxgkrnl's
running time and the driver's paging work on the node should be close
(`running time / work on the node` near 1), and the burn still passes. To
compare, set `PagingOnNode` to 0, restart the device, run it again: Copy
stays at 0 and almost all the work is listed as synchronous.

## Test M3: charsiu over MCDM against KMDF

Switches of charsiu's MCDM transport.
`CHARSIU_MCDM_FAST=1` turns on the first three, and each switch still
overrides it.

| Variable | Default | FAST | Meaning |
|---|---|---|---|
| `CHARSIU_MCDM_QUEUE` | 1 | 4 | SUBMITs a device may have out before it waits. A job of more than 64 tasks goes out whole; a failure among the queued jobs is still reported |
| `CHARSIU_MCDM_SIGNAL` | `always` | `lazy` | `lazy`: the fence signal is sent only when a WAIT has to sleep |
| `CHARSIU_MCDM_SPIN_US` | 200 | `auto` | how long a WAIT spins before it sleeps; `auto` is about the recent job time (200 to 3000 us) |
| `CHARSIU_MCDM_ALIST` | `all` | | `status`: a Render lists only the status ring's heap |
| `CHARSIU_MCDM_ESCAPE_TASKS` | 0 | | N: jobs of at most N tasks go by escape (the KMDF driver's SUBMIT and WAIT, in the same heaps), larger ones by Render. dxgkrnl does not see escaped jobs: Task Manager does not count them, and there is no per-engine TDR |
| `CHARSIU_NPU_WAIT` | 1 | | 0: when another process has the NPU, give up at once instead of waiting |
| `CHARSIU_MCDM_CACHED` | 1 on RK3588 | | 0: write-combined heaps, as before. 1: cached heaps. The driver writes a job's inputs back to memory before it starts and invalidates its outputs when it ends. `npu_cache_test.exe` tests it. Off when `ESCAPE_TASKS` or `ALIST=status` is set, unless this is set to 1; then those two are ignored. If Windows gives the two mappings caches that do not agree, charsiu says so and uses write-combined heaps |
| `CHARSIU_MCDM_TRIO` | 1 | | 0: every job is rendered. 1: the small jobs of a round (at most 16 tasks, one a core) go in one escape and start at once, past dxgkrnl. N > 1: at most N tasks. See "MCDM_TRIO" below |
| `CHARSIU_MCDM_TRIO_ACCT` | 1 | | 0: Task Manager is not told of MCDM_TRIO jobs. Only with `CHARSIU_MCDM_TRIO` |
| `CHARSIU_MCDM_CHAIN` | 1 | | 0: one start a task. 1: up to 4 of a job's tasks from one start; N > 1: up to N. See "Chained tasks" below |
| `CHARSIU_MCDM_REWAIT` | 1 | | 0: a second WAIT for a finished job says UNKNOWN, the behaviour before the fix (control only) |

With `CHARSIU_RKNPU_STATS=1` the transport ends with `rknpumcdm stages`
lines, in microseconds per job: the Render call, the driver's render work,
Render to SubmitCommand (dxgkrnl's scheduler), the queued time, the NPU
time, the rest, and the same split by job size (1, 2-4, 5-16 and 17-64
tasks). Escaped jobs get a line of their own. One buffer may be up to
256 MiB (one heap).

First board run (64 tokens, medians of 3; Qwen3-0.6B-Q4_0, 3 cores):

| Arm | Prompt tok/s | Decode tok/s | Overhead a job |
|---|---|---|---|
| kmdf | 226.45 | 19.45 | |
| mcdm | 248.71 | 11.57 | 209 us |
| mcdm-fast | 250.74 | 12.06 | 179 us |

Decode is about 113 rounds a token, and each round pays the Render path's
overhead. The escape switch keeps decode's small jobs off that path.

You need both artifacts of one CI run unpacked into `C:\mcdm`, as in
"Install", the KMDF package in `C:\rknpu`, the model
`C:\npu\Qwen3-0.6B-Q4_0.gguf`, and an administrator PowerShell. Close Task
Manager before you switch drivers.

```
cd C:\mcdm
.\npu-driver.ps1 -Use kmdf
.\mcdm-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Expect kmdf -Out C:\mcdm\m3b
.\npu-driver.ps1 -Use mcdm
.\day-one.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Cores 3
.\mcdm-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Expect mcdm -Out C:\mcdm\m3b
```

Open Task Manager on the NPU 0 page during the MCDM bench. If
`npu-driver.ps1` prints `RESTART NEEDED`, restart, then run
`npu-driver.ps1 -Use show`. The bench runs only the arms of the bound
driver, and `-Expect` makes it refuse (exit 3) when the other driver is
bound. The arms are kmdf, mcdm, mcdm-m3 (`REWAIT=0`, the control),
mcdm-fast, mcdm-lean (FAST plus `ALIST=status`), mcdm-async (lean plus
`CHARSIU_RKNPU_ASYNC=1`), mcdm-hybrid (lean plus `ESCAPE_TASKS=4`),
mcdm-escape (every job by escape) and mcdm-m0 (the M0 escape transport).

PASS:

- day-one says `steps 1 to 3 PASS` over MCDM.
- Every bench arm shows `PASS fnv64 9363d6e93c06e3ac` with 0 refused, and
  the bench shows `text: 1 distinct`.
- `engines: 3 core engine(s) busy ... PASS` (Render arms only).
- `one-process rule: PASS`: a second charsiu says the NPU is in use, and a
  third waits, then runs exact on the NPU.
- `M3 speed: PASS`: an exact MCDM arm is within 5% of `kmdf` for prompt
  and decode. For the escape arms, also note how far the Task Manager
  graph drops during decode.

Send back `C:\mcdm\m3b`. If no Render arm is within 5%, the next thing
to try is `PatchList` 0 (the table above): restart the device and run
`-Arms mcdm-lean,mcdm-async`.

## MCDM_TRIO: small jobs past dxgkrnl

On by default where the driver offers it. `CHARSIU_MCDM_TRIO=0` turns it off
for one program, the registry value `NpuTrio` = 0 for every program. By
default it is also off with `CHARSIU_MCDM_QUEUE` above 1 or
`CHARSIU_MCDM_ESCAPE_TASKS`. An older driver does not offer it, and an older
charsiu does not ask. First board run (TaishanPi 4M, 2027-01-02, Qwen3-0.6B-Q4_0 in
int8, 5 runs): decode 26.94 tok/s without, 30.82 with it, the same logits.

On the Render path a small job pays for the D3DKMTRender call, dxgkrnl's
scheduler and the fence signal, on each core. So charsiu's transport keeps the SUBMITs of a round until every core has one
(`port/mcdm_trio.h`) and sends them in one escape. The driver
(`drivers/rknpumcdm/trio.c`) makes the same checks and the same cache
maintenance as for a Render and starts the jobs at once. Each job's end is
its status record in memory, as before. A job that cannot start so, because
the core has other work or a heap is away, is rendered.

dxgkrnl does not know these jobs, so:

- Task Manager's NPU graph does not show them by itself. Its numbers come
  from dxgkrnl's scheduler, which counts only its own packets, and no
  documented interface takes the running time of other work. So about every
  100 ms each core that did such jobs gets an accounting packet: a render
  that runs nothing and lasts as long as the jobs ran and no packet has said
  yet. The graph follows the real load about 100 ms late. Jobs start and end
  beside the packet. It ends at once for a rendered job, a preemption, a
  reset, a sleep and the end of the process; what is left goes into the next
  one. It lasts 150 ms at most. At most a second of work is kept to be told.
  `npumcdmtest stats` shows the time the jobs ran and the time the packets
  told. `CHARSIU_MCDM_TRIO_ACCT=0` turns them off.
- The driver keeps them out of memory that Windows takes back. Before a heap
  leaves the NPU's IOMMU no such job can start, and one that runs, on any
  core, is waited for, or after 250 ms stopped and its core reset.
- There is no TDR for them. The driver stops a job that has run for a second
  and resets that core; charsiu sees a timeout.
- A preemption of dxgkrnl's is answered at once, and its jobs wait until the
  core is free. Its engine and adapter resets stop these jobs too.
- Sleep, a device stop and the end of the process stop them as well.

`CHARSIU_RKNPU_STATS=1` prints four `rknpumcdm trio` lines: the jobs, the
rounds (late ones, ones in parts, slow escapes), where an escape's time goes,
and the jobs' times. `npumcdmtest stats` prints the driver's counts. The
test, with this build's driver and programs:

```
C:\mcdm\npu_cache_test.exe 120
C:\mcdm\npumcdmtest.exe hang --core 1
.\npu-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Arms now,render,trio -Out C:\mcdm\trio
```

`npu_cache_test` must say `PASS`. `hang` must say `stopped by the driver, and
only that core was reset`, then `burn PASS`. `npu-bench` sets the variable
itself for the `trio` arm. Without it nothing uses any of this.

`make -C port check` runs the driver's own files on a made-up NPU
(`triotest`), and the transport over them (`trioxtest`,
`npu_cache_test-trio`).

## Chained tasks

RK3588 only, on by default where the driver offers it. `CHARSIU_MCDM_CHAIN=0`
turns it off for one program, `NpuChain` = 0 for every program. First board run (TaishanPi 4M, 2027-01-02, 4
runs, with `CHARSIU_MCDM_TRIO`): Qwen3-0.6B-Q8_0 decode 41.72 tok/s without,
44.59 with it; Llama-3.2-1B-Q4_0 31.93 and 31.96; the same logits. A failure
inside a chain has not been seen on a board. The driver links a job's tasks
and starts up to 4 of them at once, with one interrupt at their end (`drivers/rknpu/npuchain.h`);
a longer job is several chains. It works for rendered jobs and for
MCDM_TRIO.

- The driver writes the links itself, into its own copy of the streams, after
  the check. No process can write that copy. A stream that links itself is
  refused, as before. A job with a stream whose tail is not the usual one
  runs task by task.
- On Linux chains of 2 and 4 were seen to end with one interrupt and
  `PC_TASK_STATUS` 0xf000. The driver takes only that for the end. Any other
  value is counted and the job goes on, until it ends or times out.
- A fault or a timeout anywhere in a chain fails the whole job, and the core
  is reset. `PC_TASK_STATUS` at a stop inside a chain is in `npumcdmtest
  stats` and in the registry (`ChainStopTaskStatus`): nobody has seen it yet.
- charsiu's own `CHARSIU_NPU3588_CHAIN` follows, unless it is set: 2 and
  `CHARSIU_NPU3588_CHAIN_MAX` 4 with such a driver, else 0. 2 asks for chains:
  they are made, or the submit is an error. 1 is for Linux: the driver refuses
  those streams.

```
.\npu-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Arms now,render,trio,chain -Out C:\mcdm\chain
```

Every row must say `True`, and `npumcdmtest stats` must show chains started,
no job not linked and no interrupt before the end.

## Test: cached heaps

On the MCDM driver, charsiu closed, about 6 minutes:

```
C:\mcdm\npu_cache_test.exe
```

It runs the same random jobs on cached and on write-combined heaps and
compares the outputs bit by bit. Expect `PASS` (exit 0). In step 2 most jobs
differ on purpose. `FAIL` (1) means a wrong result: set
`CHARSIU_MCDM_CACHED=0` and send the output. `VOID` or `NOT RUN` (2) proves
nothing. A number gives other seconds, a second one repeats a seed.

`npu_cache_test.exe live 60 3` runs only the comparison, in 3 processes at
once for 60 s, and no process dies. Further numbers: cores (3), jobs
outstanding on a device (2), and 1 for cached heaps only, checked against
the CPU (2).

`npu_cache_test.exe matrix` narrows a failure down: ten rows, each with one
thing left out, three runs of 5 s each, and how many runs of each failed.

`npu_cut_test.exe --driver mcdm` (or `kmdf`, for `rknpu.sys`) stops real jobs
in the middle and checks the jobs after them. It can hang the board, so have
somebody at the power switch. Not run on a board yet.

## NPU clock

RK3588 only, both drivers. If the firmware offers 1 GHz (setup, "NPU
Clock"), the driver runs the NPU at 1 GHz while it works, at 187.5 MHz
500 ms after the last job, and at 750 MHz above 85 C until it is below
80 C. With an older firmware, or "750 MHz" in setup, the clock is left
alone: 750 MHz.

To hold 750 MHz without going into setup, set `NpuClock` to 0 and restart
the device or Windows:

```
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP3588\0\Device Parameters" /v NpuClock /t REG_DWORD /d 0 /f
```

`npu-bench.ps1` prints the clock it measured. The 1 GHz ring follows the
voltage and the chip; the driver slows it until it is at most 1000 MHz, so
it reads a little below that. At 1 GHz the driver also sets the read margin
of the NPU's memories as Rockchip's kernel does at this voltage.

Test values in the same key, read when the driver starts (restart after a
change, delete the value to go back):

| Value | Default | Meaning |
|---|---|---|
| `NpuRingMHz` | 1000 | the ring's highest clock; 0: leave the ring as the firmware set it |
| `NpuReadMargin` | 2 | 0 to 7; 8: leave it as it is |
| `NpuClockIdle` | 1 | 0: stay at the full clock between jobs |
| `NpuMmuCheck` | 0 | 1: read the IOMMU registers before every job, as older builds did (`rknpumcdm` only) |
| `NpuTaskGapUs` | 0 | wait this many microseconds (50 at most) before each task starts, at any clock |

`NpuRingNow` in that key is what came out: MHz in the low 16 bits, then 8
bits ring length, 4 bits read margin, 4 bits the margin before.

## Speed of both drivers

`npu-bench.ps1` prints one table for both drivers. Same files and prompt as
the M3 test, administrator PowerShell, Task Manager and charsiu closed:

```
cd C:\mcdm
.\npu-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Both -Out C:\mcdm\bench
```

It ends on the MCDM driver. If it stops because Windows wants a restart,
restart, switch with `npu-driver.ps1`, then run it without `-Both` once on
each driver with the same `-Out`. Every row must say `True` (the logits are
exact). Send back `C:\mcdm\bench`.

If the CPU clock is stuck low, it says `STOP`, prints what it has and exits
3. Restart Windows and run it again.

The arm `before` turns off what this build adds on Windows, for both
drivers:

| Variable | Default | 0 means |
|---|---|---|
| `CHARSIU_NPU3588_CPU_SDOT`, `CHARSIU_CPU_SDOT` | 1 | the CPU's share of a decode call without the SDOT instructions |
| `CHARSIU_WIN_SYSFS` | 1 | charsiu does not see which cores are fast and pins nothing |
| `CHARSIU_WIN_OWN_CORE` | 1 through `charsiu` on an RK3588, else 0 | the threads share the fast cores, and Windows may run all four on two of them |
| `CHARSIU_WIN_GIVE_BACK` | 1 | the pages of the model file stay in the working set and count as used memory |
| `CHARSIU_MEM_SHARE` | 60 (percent of the memory) through `charsiu` on an RK3576, else 0 | a model that does not fit in what is free now goes to the CPU, in part or whole |
| `CHARSIU_MCDM_CACHED` | 1 | MCDM only: write-combined heaps (the arm `uncached` turns off only this) |

## One process at a time, and GpuMmu

In physical mode dxgkrnl lets one process at a time have a device on the
adapter. On the board a second process got
`STATUS_GRAPHICS_NOT_EXCLUSIVE_MODE_OWNER` (0xC01E0000) from
D3DKMTCreateDevice; the driver itself never refuses one. charsiu now says
the NPU is in use by another process and waits for it, as its NPU lock does
on Linux; `CHARSIU_NPU_WAIT=0` gives up at once. A tool that only reads
counters (`npumcdmtest stats`) also needs a device, so run it in the same
window after charsiu, not beside it. Core resets beside running jobs are
`npumcdmtest burn 60 --resets 1`, from the same process.

GpuMmu (a page table per process on the RK IOMMU) would lift that limit.
It is not planned: charsiu runs one process, and rknpu.sys never shared a
core between processes either.

## Back out to rknpu.sys

```
pnputil /enum-drivers /class ComputeAccelerator
pnputil /delete-driver oemMM.inf /uninstall /force
shutdown /r /t 0
```

`oemMM.inf` is the one whose original name is `rknpumcdm.inf`. The device goes
back to `rknpu.inf`, which is still in the store. If it comes back without a
driver, run `pnputil /add-driver C:\rknpu\rknpu\rknpu.inf /install`, or
`rknpu-reinstall.ps1` as in [manual-install.md](manual-install.md).

If Windows does not reach the desktop, boot into WinRE (Troubleshoot, then
Command Prompt). Load the offline SYSTEM hive and disable the service, then
back out as above:

```
reg load HKLM\OFF C:\Windows\System32\config\SYSTEM
reg add HKLM\OFF\ControlSet001\Services\rknpumcdm /v Start /t REG_DWORD /d 4 /f
reg unload HKLM\OFF
```

## Registry breadcrumbs

With `CHARSIU_RKNPU_CRUMBS=first` charsiu writes a breadcrumb for a device's
first 16 SUBMITs over the escape, with `all` for every one: six registry values
under `Device Parameters`, then `ZwFlushKey`, which writes the SYSTEM hive to
the eMMC and costs about 2 ms a SUBMIT. Set it to find the job a machine dies
in. By default there are none. A refused stream, a fault or a timeout is always
logged.

## Known open points

- `FaultReport` 1 has no test: the stream check refuses a bad address, so
  a fault needs a stream that reads past the end of a heap.
- The "RK3576 NPU" performance counters register, but their manifest names
  `rknpu.sys`.

How it is built: `drivers/rknpumcdm` holds the DDI shell and, from M1,
the job queues (`command.c`). It follows
maliwddm's (wddm-mali). The NPU core is `rknpu.sys`'s own `hw.c`, `m3.c`,
`iommu.c` and `perf.c`, built a second time with `RKNPU_MCDM`
(`drivers/rknpu/rknpu_os.h`). M1 adds pieces to those files that only the
`RKNPU_MCDM` build compiles, so `rknpu.sys` is unchanged. The escape
layout is in `include/rknpu_escape.h`, the Render path's in
`include/rknpu_mcdm.h`, and the transport's heaps in `port/mcdm_heap.h`.
`make -C port check` tests the parts that need no Windows.