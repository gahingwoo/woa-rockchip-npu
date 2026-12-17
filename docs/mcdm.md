# MCDM driver for the RK3588 NPU (M3)

Status: M0, M1 and M2 passed on the TaishanPi 4M on 2026-12-16 (burn exact
on 3 cores, Task Manager NPU graphs, per-engine TDR recovery). M3, first
board run (2026-12-16): day-one passes over MCDM on 3 cores and on 1, and
the text matches KMDF. Prompt is 10% faster than KMDF, but decode is 38%
slower (12.06 against 19.45 tok/s). The decode fixes below are built by CI
and **not board-tested**.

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

From one CI run of this repository's `mcdm-m3` branch (or `main` for M2):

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
C:\mcdm\npumcdmtest.exe hang --core 1
C:\mcdm\npumcdmtest.exe hang --core 0 --burn 30
```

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

Switches of charsiu's MCDM transport. All are off by default.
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
| `CHARSIU_MCDM_REWAIT` | 1 | | 0: a second WAIT for a finished job says UNKNOWN, as in the 2026-12-17 run (control only) |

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

You need both artifacts of one `mcdm-m3` CI run unpacked into `C:\mcdm`,
as in "Install". You also need the KMDF package in `C:\rknpu`, the model
`C:\npu\Qwen3-0.6B-Q4_0.gguf`, and an administrator PowerShell. Close Task
Manager before you switch drivers. The live KMDF to MCDM switch
bugchecked once (0x7E in rknpu.sys); this build carries the fix
(rknpu-bigbuf 964b510).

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

## M3b: where the decode time went (2026-12-17 run)

| Arm | Prompt tok/s | Decode tok/s |
|---|---|---|
| kmdf | 189.6 | 16.65 |
| mcdm | 184.4 | 8.53 |
| mcdm-lean | 181.3 | 8.65 |
| mcdm-hybrid (16) | 132.2 | 12.67 |
| mcdm-escape | 115.0 | 14.50 |
| mcdm-m0 | 128.8 | 14.17 |

- Decode. charsiu's flag wait POLLs a job until it is done, then WAITs
  for it again. rknpu.sys answers the second WAIT from the job it keeps.
  The Render path had already let the job's slot go, so it said
  `RKNPU_JOB_UNKNOWN`, and `device_rknpu.c` printed `WAIT result 3`:
  22567 lines a run, one per job. The stage times show the cost. After
  core 0's job is seen, core 1's is seen 210 us later and core 2's 95 us
  after that, though both had finished long before. That is about 45 of
  the 58 ms a token between mcdm and kmdf. The rest is dxgkrnl's real
  cost a job: Render 38 to 49 us, signal 8 to 12 us, Render to
  SubmitCommand 15 to 20 us, against 27 to 36 us for a KMDF SUBMIT. The
  status itself is written in the ISR and seen on the spin (7504 of 7570
  jobs), so the fence is not the cost. The bench's "overhead a job" is
  submit to seen less the NPU time, so it also counts the time charsiu
  was not looking.
- The fix: the transport answers a second WAIT from the job's status
  record while its slot is unused (`CHARSIU_MCDM_REWAIT`, default 1).
  The jobs still go through dxgkrnl. The per-device `NPU ms` count was
  short for the same reason and is right again.
- Prompt with escape. With `ESCAPE_TASKS=16` hybrid sent every job by
  escape (`render: 0 jobs`): this model's prompt jobs have 5 to 16
  tasks and its decode jobs 2 to 4. Escaped SUBMITs wrote registry
  breadcrumbs, a ZwFlushKey each, on every device's first 16 jobs, which
  are prompt jobs (book phase 50 us a SUBMIT on device 0, KMDF 7.5).
  The Render path writes none. They also copy their streams out of
  write-combined heap memory (copy phase 7 to 16 us, KMDF 1.4 to 3), and
  each POLL is a kernel round trip. Escaped jobs in the heaps now skip
  the breadcrumbs (`CHARSIU_RKNPU_CRUMBS=all` keeps them), and hybrid
  is `ESCAPE_TASKS=4`.
- Engines 0.0% on mcdm rep 1: the first sampled run of the session. The
  first `Get-Counter` loads PDH for seconds and its wildcard found only
  earlier processes' instances. The bench now loads the counters first
  and reads only the running process's instances.

Board test (CI run of `mcdm-m3b`, both artifacts in `C:\mcdm`):

```
cd C:\mcdm
.\npu-driver.ps1 -Use kmdf
.\mcdm-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Expect kmdf -Out C:\mcdm\m3b2
.\npu-driver.ps1 -Use mcdm
.\mcdm-bench.ps1 -Model C:\npu\Qwen3-0.6B-Q4_0.gguf -Expect mcdm -Out C:\mcdm\m3b2
```

PASS for M3b: mcdm-m3 still prints `WAITs said UNKNOWN` and runs at about
8.5 tok/s, while mcdm shows none and decodes well above it. The new
`rknpumcdm render:` line says how many WAITs came again and how they were
answered.

## One process at a time, and GpuMmu

In physical mode dxgkrnl lets one process at a time have a device on the
adapter. On the board a second process got
`STATUS_GRAPHICS_NOT_EXCLUSIVE_MODE_OWNER` (0xC01E0000) from
D3DKMTCreateDevice; the driver itself never refuses one. charsiu now says
the NPU is in use by another process and waits for it, as its NPU lock does
on Linux; `CHARSIU_NPU_WAIT=0` gives up at once. A tool that only reads
counters (`npumcdmtest stats`) also needs a device, so run it in the same
window after charsiu, not beside it.

GpuMmu (a page table per process on the RK IOMMU) would lift that limit.
It is not planned for now: charsiu runs one process, and rknpu.sys never
shared a core between processes either. Do it only if several NPU
processes become a requirement. The plan:

1. Caps: `GpuMmuSupported`, `DXGK_GPUMMUCAPS` with 2 levels (a
   1024-entry directory and 1024 x 4 KiB tables, the RK IOMMU v2 format),
   `MaxAllocationListSlotId` 0, and `DXGK_VIDMMCAPS` with virtual
   addressing.
2. DDIs: CreateProcess and DestroyProcess (a root table per process),
   GetRootPageTableSize, SetRootPageTable (store the DTE per context),
   UpdatePageTable through the paging node (BuildPagingBuffer
   `UPDATE_PAGE_TABLE`, `FLUSH_TLB`), and SubmitCommandVirtual.
3. Job start: write the context's DTE and zap the TLB, which `iommu.c`
   already does for every job.
4. Transport: CreateContextVirtual, MapGpuVirtualAddress per heap, and
   SubmitCommand with no allocation list.
5. Tests: host tests for the page table writer against the v2 format; on
   the board, burn and day-one, then two processes.

Estimate: 1.5k to 2.5k lines and 3 to 5 weeks. maliwddm's GpuMmu, the
only reference, never ran on a board.

## Back out to rknpu.sys

```
pnputil /enum-drivers /class ComputeAccelerator
pnputil /delete-driver oemMM.inf /uninstall /force
shutdown /r /t 0
```

`oemMM.inf` is the one whose original name is `rknpumcdm.inf`. The device goes
back to `rknpu.inf`, which is still in the store. If it comes back without a
driver, run `pnputil /add-driver C:\rknpu\rknpu\rknpu.inf /install`, or
`rknpu-reinstall.ps1` as in [use.md](use.md).

If Windows does not reach the desktop, boot into WinRE (Troubleshoot, then
Command Prompt). Load the offline SYSTEM hive and disable the service, then
back out as above:

```
reg load HKLM\OFF C:\Windows\System32\config\SYSTEM
reg add HKLM\OFF\ControlSet001\Services\rknpumcdm /v Start /t REG_DWORD /d 4 /f
reg unload HKLM\OFF
```

## Why the M0 SUBMIT took 2.4 ms

The M0 board run showed SUBMIT at 2.43 ms, 2.06 ms of it in the `book`
phase. That phase is the job record, a barrier, and the SUBMIT
breadcrumb: six registry values under `Device Parameters`, then
`ZwFlushKey`. The flush writes the SYSTEM hive to the eMMC. It is the only
I/O in the phase. charsiu writes breadcrumbs for a device's first 16
SUBMITs (`CHARSIU_RKNPU_CRUMBS`). `rk3588_gemm_test` opens one device and
submits about 20 jobs in all, so most of its SUBMITs pay for the flush.
A long run such as a Llama decode leaves the breadcrumbs off after 16, and
there SUBMIT is about 0.1 ms. `rknpu.sys` runs the same code, so it pays
the same on this test. To check, run `rk3588_gemm_test` over `mcdm-escape`
with `set CHARSIU_RKNPU_CRUMBS=off`: `book` should drop to a few
microseconds.

The Render path writes no breadcrumbs. A refused stream, a fault or a
timeout is still logged.

## Known open points

- First M1 board run (CI 49712754730): every job was rendered but reached
  SubmitCommand without its record, so nothing ran and `burn` failed. The
  render now advances the private-data cursor past the record
  (`drivers/rknpumcdm/nmpriv.h`). `npumcdmtest` prints what dxgkrnl
  handed over (`last submission's private data`) and the empty renders.
- Second M1 board run (82e3fe4): `burn 30` exact in every round, 8644 jobs
  a core through dxgkrnl, but 2 jobs on core 2 never ended and dxgkrnl
  reset the engine. The one ISR looks at all three cores; a core whose
  task finished between its RAW_STATUS and STATUS reads was taken for an
  interrupt outside a job and stopped (`hw.c`, rknpumcdm only). Fixed.
  "Submissions without a job" counts paging-node submissions too: one per
  heap map or unmap (133 + 127 = 260 in that run).
- Same run: Task Manager's NPU engine graphs stayed at 0% while burn ran
  about 284 jobs/s a core. Not explained yet. `burn` now ends with
  dxgkrnl's own running time per node (D3DKMTQueryStatistics, adapter and
  this process). If it is above 0, dxgkrnl counts the time and the gap is
  in what Task Manager draws; at 0, dxgkrnl does not count our packets.
  The first readout said "not reported" for every node: the query's buffer
  was not 8-byte aligned. It now prints each query's status, the adapter
  query (segments, nodes) and the PDH `GPU Engine` counters Task Manager
  reads. `npumcdmtest stats` prints the same totals at any time.
- Third run (6c8f446, 26H2): 52059 jobs a core, Task Manager flat, PDH
  0 ms on the cores and 6.9 ms on the paging node, NODE and NODE2
  `0xC00000BB`, PROCESS_NODE `0xC000000D`. dxgkrnl answers NODE (2.4 and
  up) by asking the driver for `DXGKQAITYPE_NODEPERFDATA`, which
  rknpumcdm did not answer: `0xC00000BB` is the driver's own answer
  (`QAI_24` in the registry trace). The PDH and PROCESS_NODE readings
  were taken when this process had no device on the adapter: charsiu
  closes its device after every round. `burn` now keeps a device with a
  context on each core and samples once a second. Two switches in
  Device Parameters, read when the device starts:

  | Value | Default | Meaning |
  |---|---|---|
  | `NodePerfData` | 1 | 1: answer QAI 24 to 27 (NPU clock, no sensors); 0: refuse them |
  | `CoreEngineType` | 0 | engine type of the core nodes: 0 OTHER, 1 3D, 6 COPY, ... |
  | `Core0EngineType` .. `Core2EngineType` | `CoreEngineType` | the same for one core |

  `npumcdmtest` prints them and how often dxgkrnl asked QAI 24 to 27.
- Fourth run (7e8a055, 26H2, burn 60, `NodePerfData` 1): Task Manager's
  NPU 0 graphs move, cores 0/1/2 at 6/8/8%. NODE, NODE2, PROCESS_NODE and
  PDH agree: 7.1, 9.1 and 9.3% (892 jobs a second a core). With
  `NodePerfData` 0 the cores already read 5.5 to 7% over PDH and
  PROCESS_NODE, so dxgkrnl was counting all along. `NodePerfData` is on
  by default since. Task Manager's memory fields stay at 0.0 GB: burn's
  buffers are VidMm allocations, but one 16 MiB heap (see "NPU memory in
  Task Manager").
- M1 on the board: whether VidMm maps the heaps the way maliwddm's
  allocations are mapped (`maps` in `MCDM_INFO` counts them), whether
  `D3DKMTLock2` and the monitored fence signal work in physical mode, and
  what a Render costs. If a heap cannot be made, the transport says so once
  and stays on the escape path.
- Microsoft's guidelines say MCDM needs virtual addressing. They also allow a
  "prototype" adapter with neither GpuMmu nor IoMmu. If 26300 refuses physical
  mode, step 1 shows it, and GpuMmu moves into M0.
- dxgkrnl owns the interrupts. The driver checks all three cores on every
  interrupt. If only one line is connected, jobs on cores 1 and 2 time out.
  Step 4's interrupt counts will show it.
- M2, not yet on the board: whether dxgkrnl resets one engine (expected)
  or the adapter, whether the `_DSM` reset works through dxgkrnl, how long
  recovery takes. `FaultReport` 1 has no test: the stream check refuses a
  bad address, so a fault needs a stream that reads past the end of a
  heap. `MaxAllocationListSlotId` stays 256: in physical mode the render's
  patch locations name the slots; 0 belongs with GpuMmu (M3).
- The `_DSM` core reset goes through `DxgkCbEvalAcpiMethod`. Nothing calls it
  unless a job times out or faults; `npumcdmtest hang` is its first test.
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
