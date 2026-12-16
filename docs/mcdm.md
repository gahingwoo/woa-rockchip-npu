# MCDM driver for the RK3588 NPU (M0)

Status: M0. Built by CI, **not board-tested**.

`rknpumcdm.sys` lets Windows see the TaishanPi 4M NPU as a compute-only
(MCDM) adapter. That is what Task Manager and DXCore list. It replaces
`rknpu.sys` on `ACPI\RKCP3588` on build 26100 and later. The RK3576 boards
and 23H2 keep `rknpu.sys`.

What M0 does:

- dxgkrnl starts the adapter: WDDM 2.6, `ComputeOnly`, physical addressing.
  It has three engines, `RK3588 NPU core 0..2`, plus a paging node.
- The INF marks it as an NPU (`DXCoreAttributes` = the NPU hardware type).
- charsiu runs unchanged. Every `rknpu.sys` IOCTL travels in one
  `D3DKMTEscape`. charsiu picks the transport with
  `CHARSIU_NPU_TRANSPORT=kmdf|mcdm|auto`, default `auto`.
- Jobs do not go through dxgkrnl yet, so the Task Manager graph stays at 0%.
  That comes in M1.

## What you need

From one CI run of this repository's `mcdm` branch:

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
   "GPU 1", or nothing. Also note the engine names and whether the graph is
   flat. It should be flat at M0.

4. charsiu over the escape (the functional check):

   ```
   set CHARSIU_NPU_TRANSPORT=mcdm
   C:\mcdm\rk3588_gemm_test.exe
   ```

   Expect the control PASS and `18 of 18 shapes pass`. Then run `day-one.ps1`
   as in [rk3588.md](rk3588.md), with `-Cores 3`. It uses `auto`, which finds
   the MCDM adapter. Run `npumcdmtest.exe` again afterwards: each of the three
   cores should show interrupts and completed jobs.

If step 1 shows Code 43, collect the `rknpumcdm` registry key: the first
`QAI_*` with a non-zero value is the refusal. Also collect
`Get-WinEvent -LogName System -MaxEvents 50 | ? ProviderName -match 'Dxg|Display'`.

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

## Known open points

- Microsoft's guidelines say MCDM needs virtual addressing. They also allow a
  "prototype" adapter with neither GpuMmu nor IoMmu. If 26300 refuses physical
  mode, step 1 shows it, and GpuMmu moves into M0.
- dxgkrnl owns the interrupts. The driver checks all three cores on every
  interrupt. If only one line is connected, jobs on cores 1 and 2 time out.
  Step 4's interrupt counts will show it.
- The `_DSM` core reset goes through `DxgkCbEvalAcpiMethod`. Nothing calls it
  unless a job times out.
- The "RK3576 NPU" performance counters register, but their manifest names
  `rknpu.sys`.

How it is built: `drivers/rknpumcdm` holds the DDI shell. It follows
maliwddm's (wddm-mali). The NPU core is `rknpu.sys`'s own `hw.c`, `m3.c`,
`iommu.c` and `perf.c`, built a second time with `RKNPU_MCDM`
(`drivers/rknpu/rknpu_os.h`). The escape layout is in
`include/rknpu_escape.h`.
