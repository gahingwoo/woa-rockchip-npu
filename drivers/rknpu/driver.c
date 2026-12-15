/*
 * driver.c - RK3576 NPU (RKNN, two cores) and RK3588 NPU (three cores):
 *            device, interrupts, M2 IOCTLs
 *
 * The RK3588 (ACPI\RKCP3588, the edk2-rk3588 fork for the TaishanPi 4M)
 * is the same driver with another NPU_SOC (below): three cores at
 * 0xFDAB0000 + 0x10000 * n, GSIV 142, 143 and 144, core 0 with two IOMMU
 * instances and cores 1 and 2 with one, each core with a CBUF of its own,
 * and mainline rocket's RK3588 PC_TASK_CON. What follows says RK3576 where
 * it was written for it; the RK3588 differences are in NPU_SOC.
 *
 * A KMDF function driver for ACPI\RKCP3576, which edk2-rk3576 publishes in
 * an SSDT (Npu.asl, OEM table ID RKNPU) only when "NPU (experimental)" is
 * enabled in setup. The firmware sets the rail, powers PD_NPU, PD_NPUTOP,
 * PD_NPU0 and PD_NPU1, sets clk_rknn_dsu0 and opens the gates (Npu.c); the
 * SSDT's _STA reports the device only while all of that holds. This driver
 * touches none of it and has no power management of its own: D0 entry and
 * exit do not change power, clocks or resets.
 *
 * What M2 does:
 *   - maps the 64 KiB register window (_CRS memory 0: both cores, each with
 *     pc, cna, core and two IOMMU instances);
 *   - connects both interrupts (_CRS interrupt 0 = GSIV 279, core 0 and its
 *     IOMMU; interrupt 1 = GSIV 280, core 1 and its IOMMU). The ISR acks
 *     what it finds, the DPC counts. No job is ever started in M2, so the
 *     counts are expected to stay 0;
 *   - creates \\.\RKNPU, administrators and SYSTEM only (interactive users
 *     too with Device Parameters\UserAccess = 1 and the IOMMU on: see
 *     NpuEvtFileCreate), one handle at a
 *     time, with GET_INFO and READ_REGS. Both only read.
 *
 * The only register writes this driver makes, all to the PC block of a
 * core: INTERRUPT_MASK = 0 and INTERRUPT_CLEAR = 0x1ffff at D0 entry (stale
 * state from firmware or a previous OS), and in the ISR, when the PC block
 * raised the interrupt, INTERRUPT_MASK = 0, OPERATION_ENABLE = 0 and
 * INTERRUPT_CLEAR = 0x1ffff, which is what rocket_job_irq_handler() and
 * rocket_job_handle_irq() write. An IOMMU interrupt is acked with its own
 * INT_CLEAR. Nothing writes GLOBAL_OPERATION_ENABLE (0xf008): from core 0's
 * window it hits NPU1 in single-core mode.
 *
 * M6 (iommu.c) programs the four IOMMU instances in the same window: their
 * page table, paging on before a job, off before a reset and at D0 exit,
 * and the fault interrupt. It also lets more than one handle open the device
 * and makes the queue parallel, so both cores can be driven at once.
 *
 * perf.c publishes the job counters as Windows performance counters
 * ("RK3576 NPU", one instance per core, and "RK3576 NPU Memory").
 *
 * M3 (m3.c) adds buffers, job submission, completion and a core reset, all
 * behind IOCTLs of their own (0x810 on). The writes above stay the only ones
 * until one of those is called; then the job registers rocket writes are
 * written too (m3.c says which). The ISR hands a job's DPU interrupt to m3.c
 * first and keeps the M2 handling for everything else.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD NpuEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE NpuEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE NpuEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY NpuEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED NpuEvtD0EntryPostInterrupts;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED NpuEvtD0ExitPreInterrupts;
EVT_WDF_INTERRUPT_ISR NpuEvtIsr;
EVT_WDF_INTERRUPT_DPC NpuEvtDpc;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL NpuEvtIoDeviceControl;
EVT_WDF_IO_IN_CALLER_CONTEXT NpuEvtIoInCallerContext;
EVT_WDF_FILE_CLEANUP NpuEvtFileCleanup;
EVT_WDF_DEVICE_FILE_CREATE NpuEvtFileCreate;
EVT_WDF_OBJECT_CONTEXT_CLEANUP NpuEvtDeviceCleanup;

/* ------------------------------------------------------------ the SoCs */

/*
 * RK3576: edk2-rk3576 Npu.asl and Npu.c; rk3576.dtsi as the NPU series adds
 * it. PMU 0x27380000, CRU 0x27200000.
 */
const NPU_SOC NpuSocRk3576 = {
    RKNPU_SOC_RK3576, L"ACPI\\RKCP3576", 2, 0x8000u, RKNPU_REGS_WINDOW,
    { 2, 2, 0 }, { { 0x2000u, 0x2100u }, { 0x2000u, 0x2100u }, { 0, 0 } },
    RK3576_TASK_LAST_LAYER_CLEAR | RK3576_TASK_COUNT_CLEAR | RK3576_TASK_PP_EN | RK3576_TASK_NUMBER(1),
    0x27380000ull, 0x230u, 0x1u, 0x570u, 0x01C00000u,
    0x27200000ull, 86, 7, 0x3u, 28, { 0x200u, 0x1u, 0x0u, 0x130u, 0x1021u },
    { 0x1C0u, 0, 0, 0, 0 }, { 2, 0, 0, 0, 0 },
    RKNPU_BO_MAX_TOTAL_IOMMU, &rknpu_rc_rules_rk3576,
};

/*
 * RK3588: rk3588-base.dtsi (rknn_core_0..2, rknn_mmu_0..2, GIC SPI 110..112),
 * pm-domains.c rk3588_pm_domains (PD_NPU: PWR_STATUS 0x180 bit 1; NPUTOP,
 * NPU1, NPU2: REPAIR_STATUS 0x290 bits 2..4), clk-rk3588.c "npu" (gates
 * CLKGATE_CON27 bits 0, 2 aclk/hclk_npu1; CON28 bits 0, 2 aclk/hclk_npu2;
 * CON29 bits 0, 1, 4 hclk_npu_root, clk_npu_dsu0, pclk_npu_root; CON30
 * bits 6, 8 aclk/hclk_npu0; clk_npu_dsu0 = CLKSEL_CON73 mux [9:7] gpll
 * cpll aupll npll spll, div [6:2]; the PLLs at PLL_CON 112, 104, 96, 120 and
 * MODE_CON0 shifts 2, 8, 6, 0). PMU 0xFD8D8000, CRU 0xFD7C0000. IOVA: one
 * table for every core as on the RK3576, but up to 3 GiB of buffers, since
 * rocket gives each of charsiu's three fds an address space of its own and
 * charsiu splits a model's weights across them.
 */
const NPU_SOC NpuSocRk3588 = {
    RKNPU_SOC_RK3588, L"ACPI\\RKCP3588", 3, 0x10000u, RKNPU_REGS_WINDOW_RK3588,
    { 2, 1, 1 }, { { 0x9000u, 0xA000u }, { 0xA000u, 0 }, { 0xA000u, 0 } },
    RK3588_TASK_CON_ONE,
    0xFD8D8000ull, 0x180u, 0x2u, 0x290u, 0x1Cu,
    0xFD7C0000ull, 73, 7, 0x7u, 27, { 0x5u, 0x5u, 0x13u, 0x140u, 0x0u },
    { 0x1C0u, 0x1A0u, 0x180u, 0x1E0u, 0 }, { 2, 8, 6, 0, 0 },
    (SIZE_T)3072u << 20, &rknpu_rc_rules_rk3588,
};

/* ------------------------------------------------- PMU and CRU (read only) */

static ULONG
PmuRd(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Off
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Pmu + Off));
}

static ULONG
CruRd(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Off
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Cru + Off));
}

/*
 * The SSDT's _STA test. RK3576: PD_NPU on (STATUS0 bit 0 clear), NPUTOP,
 * NPU0 and NPU1 on (REPAIR0 bits 22..24), the NPU clocks ungated. RK3588:
 * PD_NPU on (PWR_STATUS bit 1 clear), NPUTOP, NPU1 and NPU2 on (REPAIR
 * bits 2..4), the NPU clocks ungated.
 */
static BOOLEAN
NpuDomainsOn(
    _In_ const NPU_SOC *Soc,
    _In_ const rknpu_clock_info *C
    )
{
    ULONG i;

    if ((C->pmu_status & Soc->PmuStatusBit) != 0 ||
        (C->pmu_repair & Soc->PmuRepairMask) != Soc->PmuRepairMask)
        return FALSE;
    for (i = 0; i < 5; i++)
        if (C->cru_gate[i] & Soc->GateMask[i])
            return FALSE;
    return TRUE;
}

/* A PLL as edk2-rk3576 Npu.c NpuGpllRate() computes the GPLL (the RK3588
 * PLLs have the same CON0..2 fields). 0 for a mux value with no PLL. */
static ULONG
NpuPllHz(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Mux
    )
{
    ULONG con0, con1, m, p, s, at;
    SHORT k;
    LONGLONG rate;

    if (Mux >= NPU_PLL_MUXES || Ctx->Soc->PllCon0[Mux] == 0)
        return 0;
    at = Ctx->Soc->PllCon0[Mux];
    if (((CruRd(Ctx, CRU_MODE_CON00) >> Ctx->Soc->PllModeShift[Mux]) & 0x3) != 1)
        return OSC_HZ;
    con0 = CruRd(Ctx, at);
    con1 = CruRd(Ctx, at + 4);
    k = (SHORT)(CruRd(Ctx, at + 8) & 0xFFFF);
    if (con0 & 0x8000)
        return OSC_HZ;
    m = con0 & 0x3FF;
    p = con1 & 0x3F;
    s = (con1 >> 6) & 0x7;
    if (m == 0 || p == 0)
        return OSC_HZ;
    rate = (LONGLONG)OSC_HZ * m;
    if (k != 0)
        rate += ((LONGLONG)OSC_HZ * k) / 65536;
    return (ULONG)(rate / ((LONGLONG)p << s));
}

/* TRUE if the clocks block was filled. */
static BOOLEAN
NpuReadClocks(
    _In_ PDEVICE_CONTEXT Ctx,
    _Out_ rknpu_clock_info *C
    )
{
    const NPU_SOC *soc = Ctx->Soc;
    ULONG i;

    RtlZeroMemory(C, sizeof(*C));
    if (!Ctx->Pmu || !Ctx->Cru)
        return FALSE;

    C->pmu_status = PmuRd(Ctx, soc->PmuStatusOff);
    C->pmu_repair = PmuRd(Ctx, soc->PmuRepairOff);
    C->cru_clksel = CruRd(Ctx, CRU_CLKSEL(soc->Clksel));
    C->cru_gate_first = soc->GateFirst;
    for (i = 0; i < 5; i++)
        C->cru_gate[i] = CruRd(Ctx, CRU_GATE(soc->GateFirst + i));
    /* the dsu0 clock: mux at MuxShift, div [6:2] */
    C->dsu0_mux = (C->cru_clksel >> soc->MuxShift) & soc->MuxMask;
    C->pll_hz = NpuPllHz(Ctx, C->dsu0_mux);
    if (C->pll_hz)
        C->dsu0_hz = C->pll_hz / (((C->cru_clksel >> 2) & 0x1F) + 1);
    return TRUE;
}

/*
 * FALSE only when the PMU and CRU were read and say the NPU is not powered
 * or not clocked: then no NPU register may be read. Without the PMU and CRU
 * the driver relies on _STA, which reported the device only when it was.
 */
BOOLEAN
NpuSafeToRead(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    rknpu_clock_info c;

    if (!NpuReadClocks(Ctx, &c))
        return TRUE;
    return NpuDomainsOn(Ctx->Soc, &c);
}

/*
 * M8: the same answer from only the registers NpuDomainsOn looks at (six
 * reads, where NpuReadClocks also reads the GPLL for the clock report). The
 * PMU and CRU are on a slow bus and SUBMIT asks every time.
 */
BOOLEAN
NpuSafeToReadFast(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    const NPU_SOC *soc = Ctx->Soc;
    rknpu_clock_info c;
    ULONG i;

    if (!Ctx->Pmu || !Ctx->Cru)
        return TRUE;
    RtlZeroMemory(&c, sizeof(c));
    c.pmu_status = PmuRd(Ctx, soc->PmuStatusOff);
    if (c.pmu_status & soc->PmuStatusBit)
        return FALSE;
    c.pmu_repair = PmuRd(Ctx, soc->PmuRepairOff);
    for (i = 0; i < 5; i++)
        if (soc->GateMask[i])
            c.cru_gate[i] = CruRd(Ctx, CRU_GATE(soc->GateFirst + i));
    return NpuDomainsOn(soc, &c);
}

/* -------------------------------------------------------- interrupts */

BOOLEAN
NpuEvtIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG MessageID
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfInterruptGetDevice(Interrupt));
    ULONG n = GetInterruptContext(Interrupt)->CoreIndex;
    CORE_STATE *core = &ctx->Core[n];
    ULONG base = NpuCoreBase(ctx, n);
    BOOLEAN ours = FALSE;
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);

    /* A job's DPU interrupt (M3): acked, and the next task started, there.
     * The PC block is then left alone: the next task may already be running. */
    if (NpuM3Isr(ctx, n))
        ours = TRUE;

    /* The PC block outside a job. The mask is 0 then, so this is not
     * expected to fire; if it does, do what rocket does on completion. */
    st = ours ? 0 : NpuRd(ctx, base + PC_INTERRUPT_STATUS);
    if (st) {
        NpuWr(ctx, base + PC_INTERRUPT_MASK, 0);
        NpuWr(ctx, base + PC_OPERATION_ENABLE, 0);
        NpuWr(ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
        core->LastPcStatus = st;
        ours = TRUE;
    }

    /* The core's IOMMU instances share the line (M6: a fault stops the job). */
    if (NpuMmuIsr(ctx, n))
        ours = TRUE;

    if (!ours) {
        InterlockedIncrement(&core->IsrUnclaimed);
        return FALSE;
    }
    InterlockedIncrement(&core->IsrCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
NpuEvtDpc(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFOBJECT AssociatedObject
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfInterruptGetDevice(Interrupt));
    ULONG n = GetInterruptContext(Interrupt)->CoreIndex;

    UNREFERENCED_PARAMETER(AssociatedObject);

    InterlockedIncrement(&ctx->Core[n].DpcCount);
    NpuM3Dpc(ctx, n);       /* completes a finished job */
}

/* ---------------------------------------------------------- hardware */

NTSTATUS
NpuEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PHYSICAL_ADDRESS pa;
    ULONG i, nmem = 0, nint = 0;

    for (i = 0; i < WdfCmResourceListGetCount(ResourcesTranslated); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        if (d->Type == CmResourceTypeMemory) {
            if (nmem == 0) {
                ctx->RegsPa = d->u.Memory.Start;
                ctx->RegsLen = d->u.Memory.Length;
            }
            nmem++;
        }
    }
    /* The raw list keeps the GSIV in the vector field; for GET_INFO only. */
    for (i = 0; i < WdfCmResourceListGetCount(ResourcesRaw); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesRaw, i);

        if (d->Type == CmResourceTypeInterrupt) {
            if (nint < RKNPU_NUM_CORES)
                ctx->Core[nint].Gsiv = d->u.Interrupt.Vector;
            nint++;
        }
    }
    if (nmem == 0 || ctx->RegsLen < ctx->Soc->RegsLen || nint < NpuCores(ctx)) {
        RKNPU_LOG("resources: %u memory (first 0x%llx+0x%llx), %u interrupts; need 0x%x bytes and %u",
                  nmem, ctx->RegsPa.QuadPart, (ULONGLONG)ctx->RegsLen, nint, ctx->Soc->RegsLen,
                  NpuCores(ctx));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->Regs = (PUCHAR)MmMapIoSpaceEx(ctx->RegsPa, ctx->Soc->RegsLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->Regs)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* Not in _CRS, and not fatal: GET_INFO then reports no clocks. */
    pa.QuadPart = (LONGLONG)ctx->Soc->PmuPa;
    ctx->Pmu = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)ctx->Soc->CruPa;
    ctx->Cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);

    RKNPU_LOG("RK%x: registers at 0x%llx+0x%llx, GSIV %u/%u/%u, PMU %s, CRU %s",
              ctx->Soc->Soc, ctx->RegsPa.QuadPart, (ULONGLONG)ctx->RegsLen, ctx->Core[0].Gsiv,
              ctx->Core[1].Gsiv, ctx->Core[2].Gsiv,
              ctx->Pmu ? "mapped" : "not mapped", ctx->Cru ? "mapped" : "not mapped");
    return STATUS_SUCCESS;
}

NTSTATUS
NpuEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->Cru) {
        MmUnmapIoSpace(ctx->Cru, PAGE_SIZE);
        ctx->Cru = NULL;
    }
    if (ctx->Pmu) {
        MmUnmapIoSpace(ctx->Pmu, PAGE_SIZE);
        ctx->Pmu = NULL;
    }
    if (ctx->Regs) {
        MmUnmapIoSpace(ctx->Regs, ctx->Soc->RegsLen);
        ctx->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

/*
 * The first board run's answer, on disk: what `rknputest info` checks, under
 * Device Parameters as DWORDs, written at every D0 entry (PASSIVE_LEVEL) so
 * `reg query` reads it with no tool at all:
 *   ProbeSoc 0x3576 / 0x3588, ProbeCores, ProbeDomainsOn, ProbePmuStatus,
 *   ProbePmuRepair, ProbeDsu0Hz, ProbeDsu0Mux,
 *   ProbeCore<n>Version, ProbeCore<n>VersionNum, ProbeCore<n>Gsiv,
 *   ProbeCore<n>Mmu0, ProbeCore<n>Mmu1 (MMU STATUS; 0 for an instance the
 *   core does not have).
 * Reads only; no flush (D0 entry is not a hang suspect).
 */
static VOID
NpuProbeSet(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignULong(Ctx->CrumbKey, &n, Value);
}

static VOID
NpuProbeReport(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ const rknpu_clock_info *C,
    _In_ BOOLEAN ClocksValid
    )
{
    static const PCWSTR nm[RKNPU_NUM_CORES][5] = {
        { L"ProbeCore0Version", L"ProbeCore0VersionNum", L"ProbeCore0Gsiv", L"ProbeCore0Mmu0", L"ProbeCore0Mmu1" },
        { L"ProbeCore1Version", L"ProbeCore1VersionNum", L"ProbeCore1Gsiv", L"ProbeCore1Mmu0", L"ProbeCore1Mmu1" },
        { L"ProbeCore2Version", L"ProbeCore2VersionNum", L"ProbeCore2Gsiv", L"ProbeCore2Mmu0", L"ProbeCore2Mmu1" },
    };
    ULONG n;

    if (!Ctx->CrumbKey)
        return;
    NpuProbeSet(Ctx, L"ProbeSoc", Ctx->Soc->Soc);
    NpuProbeSet(Ctx, L"ProbeCores", NpuCores(Ctx));
    NpuProbeSet(Ctx, L"ProbeDomainsOn", ClocksValid ? (NpuDomainsOn(Ctx->Soc, C) ? 1 : 0) : 0xFFFFFFFFu);
    NpuProbeSet(Ctx, L"ProbePmuStatus", C->pmu_status);
    NpuProbeSet(Ctx, L"ProbePmuRepair", C->pmu_repair);
    NpuProbeSet(Ctx, L"ProbeDsu0Hz", C->dsu0_hz);
    NpuProbeSet(Ctx, L"ProbeDsu0Mux", C->dsu0_mux);
    for (n = 0; n < NpuCores(Ctx); n++) {
        ULONG base = NpuCoreBase(Ctx, n);

        NpuProbeSet(Ctx, nm[n][0], NpuRd(Ctx, base + PC_VERSION));
        NpuProbeSet(Ctx, nm[n][1], NpuRd(Ctx, base + PC_VERSION_NUM));
        NpuProbeSet(Ctx, nm[n][2], Ctx->Core[n].Gsiv);
        NpuProbeSet(Ctx, nm[n][3], NpuRd(Ctx, NpuMmuBase(Ctx, n, 0) + RK_MMU_STATUS));
        NpuProbeSet(Ctx, nm[n][4], NpuMmuCount(Ctx, n) > 1 ? NpuRd(Ctx, NpuMmuBase(Ctx, n, 1) + RK_MMU_STATUS) : 0);
    }
}

/* No power change: the firmware powered the NPU and nothing here moves it. */
NTSTATUS
NpuEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    rknpu_clock_info c;
    BOOLEAN clocks;
    ULONG n;

    UNREFERENCED_PARAMETER(PreviousState);

    clocks = NpuReadClocks(ctx, &c);
    if (clocks) {
        RKNPU_LOG("D0 entry: PMU status 0x%08x repair 0x%08x CLKSEL%u 0x%08x, mux %u pll %u Hz, dsu0 %u Hz",
                  c.pmu_status, c.pmu_repair, ctx->Soc->Clksel, c.cru_clksel, c.dsu0_mux, c.pll_hz, c.dsu0_hz);
        if (!NpuDomainsOn(ctx->Soc, &c)) {
            /* _STA said on when the device was enumerated; something has
             * changed since. Reading the NPU now could be an SError. */
            RKNPU_LOG("D0 entry: the NPU is not powered or not clocked; failing the start");
            return STATUS_DEVICE_NOT_READY;
        }
    }

    for (n = 0; n < NpuCores(ctx); n++) {
        ULONG base = NpuCoreBase(ctx, n);

        RKNPU_LOG("core %u version=0x%08x version_num=0x%08x mmu status=0x%08x/0x%08x",
                  n, NpuRd(ctx, base + PC_VERSION), NpuRd(ctx, base + PC_VERSION_NUM),
                  NpuRd(ctx, NpuMmuBase(ctx, n, 0) + RK_MMU_STATUS),
                  NpuMmuCount(ctx, n) > 1 ? NpuRd(ctx, NpuMmuBase(ctx, n, 1) + RK_MMU_STATUS) : 0);
        /* stale interrupt state, before the interrupts are connected */
        NpuWr(ctx, base + PC_INTERRUPT_MASK, 0);
        NpuWr(ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
    }
    NpuM3D0Entry(ctx);      /* records each core's version, to check a reset against */
    NpuProbeReport(ctx, &c, clocks);
    return STATUS_SUCCESS;
}

NTSTATUS
NpuEvtD0EntryPostInterrupts(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    UNREFERENCED_PARAMETER(PreviousState);
    GetContext(Device)->InterruptsConnected = TRUE;
    return STATUS_SUCCESS;
}

/* No power change. A job still running (M3) is stopped; otherwise no register access. */
NTSTATUS
NpuEvtD0ExitPreInterrupts(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    UNREFERENCED_PARAMETER(TargetState);
    GetContext(Device)->InterruptsConnected = FALSE;
    NpuM3D0Exit(GetContext(Device));
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- dispatch */

static VOID
NpuFillCore(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ BOOLEAN ReadHw,
    _Out_ rknpu_core_info *O
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    ULONG base = NpuCoreBase(Ctx, N);
    ULONG i;

    O->mmu_count = NpuMmuCount(Ctx, N);
    if (ReadHw) {
        O->pc_version          = NpuRd(Ctx, base + PC_VERSION);
        O->pc_version_num      = NpuRd(Ctx, base + PC_VERSION_NUM);
        O->pc_operation_enable = NpuRd(Ctx, base + PC_OPERATION_ENABLE);
        O->pc_interrupt_mask   = NpuRd(Ctx, base + PC_INTERRUPT_MASK);
        O->pc_interrupt_status = NpuRd(Ctx, base + PC_INTERRUPT_STATUS);
        O->pc_interrupt_raw    = NpuRd(Ctx, base + PC_INTERRUPT_RAW_STATUS);
        O->pc_task_con         = NpuRd(Ctx, base + PC_TASK_CON);
        O->pc_task_status      = NpuRd(Ctx, base + PC_TASK_STATUS);
        for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
            ULONG m = NpuMmuBase(Ctx, N, i);

            O->mmu_status[i]      = NpuRd(Ctx, m + RK_MMU_STATUS);
            O->mmu_dte_addr[i]    = NpuRd(Ctx, m + RK_MMU_DTE_ADDR);
            O->mmu_int_rawstat[i] = NpuRd(Ctx, m + RK_MMU_INT_RAWSTAT);
            O->mmu_int_mask[i]    = NpuRd(Ctx, m + RK_MMU_INT_MASK);
        }
    }
    O->gsiv           = core->Gsiv;
    O->isr_count      = (ULONG)core->IsrCount;
    O->isr_unclaimed  = (ULONG)core->IsrUnclaimed;
    O->dpc_count      = (ULONG)core->DpcCount;
    O->last_pc_status = core->LastPcStatus;
    for (i = 0; i < RKNPU_MMUS_PER_CORE; i++) {
        O->last_mmu_int_status[i] = core->LastMmuIntStatus[i];
        O->last_mmu_fault_addr[i] = core->LastMmuFault[i];
    }
    O->jobs_submitted = (ULONG)core->JobsSubmitted;
    O->jobs_completed = (ULONG)core->JobsCompleted;
    O->jobs_timed_out = (ULONG)core->JobsTimedOut;
    O->resets         = (ULONG)core->Resets;
    O->mmu_faults     = (ULONG)core->MmuFaults;
    O->mmu_enables    = (ULONG)core->MmuEnables;
    O->cbuf_waits     = (ULONG)core->CbufWaits;
}

VOID
NpuEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;
    ULONG i;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_RKNPU_GET_INFO: {
        rknpu_info *o;
        BOOLEAN on;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*o), (PVOID *)&o, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(o, sizeof(*o));
        o->interface_version = RKNPU_INTERFACE_VERSION;
        o->struct_size = sizeof(*o);
        o->core_count = NpuCores(ctx);
        o->soc = ctx->Soc->Soc;
        o->regs_pa = (ULONGLONG)ctx->RegsPa.QuadPart;
        o->regs_len = (ULONG)ctx->RegsLen;
        if (ctx->InterruptsConnected)
            o->flags |= RKNPU_INFO_INTERRUPTS_CONNECTED;
        if (NpuReadClocks(ctx, &o->clocks)) {
            o->flags |= RKNPU_INFO_CLOCKS_VALID;
            on = NpuDomainsOn(ctx->Soc, &o->clocks);
        } else {
            on = TRUE;      /* _STA's word for it */
        }
        if (on)
            o->flags |= RKNPU_INFO_DOMAINS_ON;
        for (i = 0; i < NpuCores(ctx); i++)
            NpuFillCore(ctx, i, on, &o->core[i]);
        o->m3_version = RKNPU_M3_VERSION;
        o->bo_count = ctx->BoCount;
        o->bo_kib = (ULONG)(ctx->BoBytes / 1024);
        o->m4_version = RKNPU_M4_VERSION;
        o->copy_arena_bytes = RKNPU_COPY_ARENA_BYTES;
        o->bo_max_kib = RKNPU_BO_MAX_SIZE / 1024;
        o->bo_max_total_kib = (ULONG)(ctx->BoMaxTotal / 1024);
        o->m6_version = RKNPU_M6_VERSION;
        o->mem_mode = ctx->Mmu.On ? RKNPU_MEM_IOMMU : RKNPU_MEM_BYPASS;
        o->bo_cached = ctx->CachedBos ? 1 : 0;
        o->iova_kib = ctx->Mmu.ChunksUsed << (NPU_IOVA_CHUNK_SHIFT - 10);
        o->pt_pages = ctx->Mmu.PtPages;
        o->m7_version = RKNPU_M7_VERSION;
        o->m8_version = RKNPU_M8_VERSION;
        info = sizeof(*o);
        break;
    }
    case IOCTL_RKNPU_READ_REGS: {
        rknpu_read_regs_in *in;
        ULONG *o, off, n;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        off = in->offset;           /* METHOD_BUFFERED: in and out share the buffer */
        n = in->count;
        /* only the blocks the device tree describes (rknpu_ioctl.h) */
        if (!rknpu_read_range_ok_soc(ctx->Soc->Soc, off, n)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!NpuSafeToRead(ctx)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (size_t)n * 4, (PVOID *)&o, NULL);
        if (!NT_SUCCESS(status))
            break;
        for (i = 0; i < n; i++)
            o[i] = NpuRd(ctx, off + i * 4);
        info = (ULONG_PTR)n * 4;
        break;
    }
    default:
        /* M3 (m3.c); anything it does not know, reserved codes included,
         * is STATUS_INVALID_DEVICE_REQUEST */
        NpuM3DeviceControl(ctx, Request, IoControlCode, &status, &info);
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}

/*
 * MAP_BO, UNMAP_BO and FREE_BO need the caller's address space (a mapping is
 * made and undone in the process that holds it); m3.c completes those here.
 * Everything else goes to the queue as in M2.
 */
VOID
NpuEvtIoInCallerContext(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS status;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type == WdfRequestTypeDeviceControl &&
        NpuM3InCallerContext(GetContext(Device), Request, params.Parameters.DeviceIoControl.IoControlCode))
        return;
    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status))
        WdfRequestComplete(Request, status);
}

/* The handle closes, in its process: its jobs end and its buffers go (m3.c). */
VOID
NpuEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject
    )
{
    NpuM3FileCleanup(GetContext(WdfFileObjectGetDevice(FileObject)), FileObject);
}

VOID
NpuEvtDeviceCleanup(
    _In_ WDFOBJECT Object
    )
{
    NpuPerfUnregister();    /* first: no counter callback reads the context after this */
    NpuM3FreeAll(GetContext((WDFDEVICE)Object));
    NpuMmuFree(GetContext((WDFDEVICE)Object));     /* M6: the page tables, last */
}

/* ------------------------------------------------------------- setup */

static NTSTATUS
NpuCreateInterrupt(
    _In_ WDFDEVICE Device,
    _In_ ULONG CoreIndex,
    _Out_ WDFINTERRUPT *Interrupt
    )
{
    WDF_INTERRUPT_CONFIG icfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NTSTATUS status;

    WDF_INTERRUPT_CONFIG_INIT(&icfg, NpuEvtIsr, NpuEvtDpc);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, INTERRUPT_CONTEXT);
    status = WdfInterruptCreate(Device, &icfg, &attr, Interrupt);
    if (NT_SUCCESS(status))
        GetInterruptContext(*Interrupt)->CoreIndex = CoreIndex;
    return status;
}

/*
 * WHO MAY OPEN \\.\RKNPU. The device's security descriptor (this SDDL, and
 * the same string as the device's Security value in rknpu.inf, which PnP
 * applies to the whole stack whatever the setup class) lets SYSTEM,
 * administrators and interactive users ask; this callback decides.
 *
 * SYSTEM and administrators: always. An interactive user who is neither:
 * only with Device Parameters\UserAccess = 1 (set by charsiu-install.ps1,
 * read when the device is added, so it takes a restart) AND the IOMMU on.
 * In IOMMU mode every address a stream can program is one of five
 * registers, each checked against the caller's own buffers (m3.c), and the
 * NPU reaches only mapped buffers; in bypass mode (M6Iommu = 0, or
 * M4AllowUnlisted = 1, or an IOMMU that could not be set up at start) a
 * stream's unchecked sizes reach physical memory, so it stays SYSTEM and
 * administrators only. On Linux the accel node is the video group's.
 */
static BOOLEAN
NpuCallerIsAdmin(
    _In_ WDFREQUEST Request
    )
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PIO_SECURITY_CONTEXT sc = sp->Parameters.Create.SecurityContext;

    if (!sc || !sc->AccessState)
        return FALSE;
    /* LocalSystem's token carries BUILTIN\Administrators, so SYSTEM passes */
    return SeTokenIsAdmin(SeQuerySubjectContextToken(&sc->AccessState->SubjectSecurityContext));
}

VOID
NpuEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(FileObject);
    if (WdfRequestGetRequestorMode(Request) == UserMode && !NpuCallerIsAdmin(Request) &&
        !(ctx->UserAccess && ctx->Mmu.On)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return;
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/*
 * Which SoC: the hardware ID the firmware's SSDT gave the device. The
 * interrupt objects are made in device add, before the resources are seen,
 * so this has to be known here; anything not RKCP3588 is the RK3576.
 */
static const NPU_SOC *
NpuSocFromHardwareId(
    _In_ PWDFDEVICE_INIT DeviceInit
    )
{
    WCHAR ids[256];
    ULONG len = 0, i;

    RtlZeroMemory(ids, sizeof(ids));
    if (!NT_SUCCESS(WdfFdoInitQueryProperty(DeviceInit, DevicePropertyHardwareID,
                                            sizeof(ids) - 2 * sizeof(WCHAR), ids, &len)))
        return &NpuSocRk3576;
    /* a MULTI_SZ: any entry that contains RKCP3588 */
    for (i = 0; i + 8 <= ARRAYSIZE(ids) - 2; i++)
        if (ids[i] == L'R' && ids[i + 1] == L'K' && ids[i + 2] == L'C' && ids[i + 3] == L'P' &&
            ids[i + 4] == L'3' && ids[i + 5] == L'5' && ids[i + 6] == L'8' && ids[i + 7] == L'8')
            return &NpuSocRk3588;
    return &NpuSocRk3576;
}

/* Device Parameters values that decide the device's security, read before
 * the device object exists (m3.c reads the rest at start). */
static ULONG
NpuInitQueryULong(
    _In_ WDFKEY Key,
    _In_ PCWSTR Name,
    _In_ ULONG Default
    )
{
    UNICODE_STRING n;
    ULONG v;

    RtlInitUnicodeString(&n, Name);
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)))
        return v;
    return Default;
}

NTSTATUS
NpuEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_FILEOBJECT_CONFIG fcfg;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;
    ULONG n;
    DECLARE_CONST_UNICODE_STRING(name, RKNPU_NT_NAME);
    DECLARE_CONST_UNICODE_STRING(link, RKNPU_DOS_NAME);
    /* the same string as rknpu.inf's Security value; NpuEvtFileCreate decides
     * which interactive users get in */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)");
    BOOLEAN userAccess = FALSE;
    const NPU_SOC *soc;
    WDFKEY key;

    UNREFERENCED_PARAMETER(Driver);

    soc = NpuSocFromHardwareId(DeviceInit);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = NpuEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = NpuEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = NpuEvtD0Entry;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = NpuEvtD0EntryPostInterrupts;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = NpuEvtD0ExitPreInterrupts;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fcfg, NpuEvtFileCreate, WDF_NO_EVENT_CALLBACK, NpuEvtFileCleanup);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fcfg, WDF_NO_OBJECT_ATTRIBUTES);
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, NpuEvtIoInCallerContext);

    /* M6: not exclusive; charsiu opens one handle per core. Each handle
     * owns its buffers and jobs (m3.c), as in M4. */
    WdfDeviceInitSetExclusive(DeviceInit, FALSE);
    status = WdfDeviceInitAssignName(DeviceInit, &name);
    if (!NT_SUCCESS(status))
        return status;
    if (NT_SUCCESS(WdfFdoInitOpenRegistryKey(DeviceInit, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        userAccess = NpuInitQueryULong(key, L"UserAccess", 0) == 1 &&
                     NpuInitQueryULong(key, L"M6Iommu", 1) != 0 &&
                     NpuInitQueryULong(key, L"M4AllowUnlisted", 0) != 1;
        WdfRegistryClose(key);
    }
    status = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    attr.EvtCleanupCallback = NpuEvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = GetContext(device);
    ctx->Device = device;
    ctx->Soc = soc;
    ctx->UserAccess = userAccess;
    RKNPU_LOG("%ws: RK%x, %u cores", soc->HardwareId, soc->Soc, soc->Cores);
    if (userAccess)
        RKNPU_LOG("UserAccess = 1: interactive users may open the device in IOMMU mode");
    status = NpuM3DeviceInit(ctx);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateSymbolicLink(device, &link);
    if (!NT_SUCCESS(status))
        return status;

    /* Interrupt objects take the interrupt resources in creation order:
     * RK3576 GSIV 279 (core 0), then 280 (core 1); RK3588 142, 143, 144. */
    for (n = 0; n < NpuCores(ctx); n++) {
        status = NpuCreateInterrupt(device, n, &ctx->Core[n].Interrupt);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* M6: parallel, so a WAIT that blocks does not hold up the other core */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = NpuEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &attr, &ctx->Queue);
    if (!NT_SUCCESS(status))
        return status;

    /* Performance counters (perf.c): optional, the device starts without them */
    NpuPerfRegister(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, NpuEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
