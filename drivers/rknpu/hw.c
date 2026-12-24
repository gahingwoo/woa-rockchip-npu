/*
 * hw.c - the NPU as both drivers see it: which SoC, the PMU and CRU reads
 *        that say whether its registers may be read, the start-of-day
 *        register state, the per-core interrupt work and the M2 IOCTLs
 *
 * Moved out of driver.c unchanged so that rknpu.sys (KMDF) and rknpumcdm.sys
 * (the WDDM compute miniport) run the same code; driver.c keeps what is
 * KMDF's (device add, the WDF interrupt objects, the queue, the file
 * objects).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"
#include "rknpu_clk.h"

/* ------------------------------------------------------------ the SoCs */

/*
 * RK3576: edk2-rk3576 Npu.asl and Npu.c; rk3576.dtsi as the NPU series adds
 * it. PMU 0x27380000, CRU 0x27200000.
 */
const NPU_SOC NpuSocRk3576 = {
    RKNPU_SOC_RK3576, L"ACPI\\RKCP3576", 2, 0x8000u, RKNPU_REGS_WINDOW,
    { 2, 2, 0 }, { { 0x2000u, 0x2100u }, { 0x2000u, 0x2100u }, { 0, 0 } },
    RK3576_TASK_LAST_LAYER_CLEAR | RK3576_TASK_COUNT_CLEAR | RK3576_TASK_PP_EN | RK3576_TASK_NUMBER(1),
    PC_INT_DPU_0 | PC_INT_DPU_1 | PC_INT_MMU,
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
    PC_INT_DPU_0 | PC_INT_DPU_1,      /* PC_INT_MMU: not seen there, not tried */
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

ULONG
CruRdAt(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Off
    )
{
    return CruRd(Ctx, Off);
}

/*
 * The SSDT's _STA test. RK3576: PD_NPU on (STATUS0 bit 0 clear), NPUTOP,
 * NPU0 and NPU1 on (REPAIR0 bits 22..24), the NPU clocks ungated. RK3588:
 * PD_NPU on (PWR_STATUS bit 1 clear), NPUTOP, NPU1 and NPU2 on (REPAIR
 * bits 2..4), the NPU clocks ungated.
 */
BOOLEAN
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
BOOLEAN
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
    /* RK3588: CLKSEL_CON74 bit 0 takes the NPU off clk_npu_dsu0 and onto its
     * PVTPLL (clock.c), whose own counter says how fast it is */
    if (soc->Soc == RKNPU_SOC_RK3588 && (CruRd(Ctx, CRU_CLKSEL(74)) & RKNPU_CLK_CON74_BIT)) {
        C->dsu0_mux = RKNPU_DSU0_MUX_PVTPLL;
        C->pll_hz = NpuClkRingHz(Ctx);
        C->dsu0_hz = C->pll_hz;
    }
    NpuClkInfo(Ctx, C);
    return TRUE;
}

/*
 * FALSE when the registers are not mapped, or when the PMU and CRU were
 * read and say the NPU is not powered or not clocked: then no NPU register
 * may be read. Without the PMU and CRU the driver relies on _STA, which
 * reported the device only when it was.
 *
 * Not mapped: after EvtReleaseHardware (rknpumcdm: its stop) the window,
 * the PMU and the CRU are all unmapped, and device cleanup still frees the
 * copy arenas and any buffers, each through NpuMmuUnmapLocked and its
 * ZapLines. With the PMU gone this used to answer TRUE and ZapLines read
 * MMU STATUS through a NULL window: 0x7E in rknpu.sys on every remove,
 * restart or driver switch after a job had run (M6 on). Nothing needs
 * zapping then; the next start turns paging on, which zaps the whole TLB.
 */
BOOLEAN
NpuSafeToRead(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    rknpu_clock_info c;

    if (!Ctx->Regs)
        return FALSE;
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

    if (!Ctx->Regs)
        return FALSE;           /* unmapped: NpuSafeToRead */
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

/*
 * One core's interrupt, with the core's interrupt lock held (KMDF: the
 * WDFINTERRUPT's; rknpumcdm: NpuIntLock). TRUE if it was this core's;
 * the caller then queues its DPC.
 */
BOOLEAN
NpuIsrCore(
    _In_ PDEVICE_CONTEXT ctx,
    _In_ ULONG n
    )
{
    CORE_STATE *core = &ctx->Core[n];
    ULONG base = NpuCoreBase(ctx, n);
    BOOLEAN ours = FALSE, mmu = FALSE;
    ULONG st;

    /* A job's DPU interrupt (M3): acked, and the next task started, there.
     * The PC block is then left alone: the next task may already be running. */
    if (NpuM3Isr(ctx, n))
        ours = TRUE;

    /*
     * The PC block outside a job. The mask is 0 then, so this is not
     * expected to fire; if it does, do what rocket does on completion.
     *
     * Not with a job in flight. This routine also runs when that job has
     * nothing to say yet: rknpumcdm has one ISR for all three lines and looks
     * at every core, and in rknpu.sys the IOMMUs share the line, which can
     * also still be up from the task before. The task can then finish between
     * NpuM3Isr's RAW_STATUS read (nothing yet) and a STATUS read here (the
     * DPU bits, unmasked by the job): taken for an interrupt outside a job,
     * the core was stopped and its completion cleared, and the job timed out
     * (rknpumcdm M1 board run, 2 of 8644 jobs on core 2). The interrupt is
     * the job's: the line stays up and the next pass takes it.
     */
    st = (ours || core->Job.InFlight) ? 0 : NpuRd(ctx, base + PC_INTERRUPT_STATUS);
    if (st) {
        NpuWr(ctx, base + PC_INTERRUPT_MASK, 0);
        NpuWr(ctx, base + PC_OPERATION_ENABLE, 0);
        NpuWr(ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
        core->LastPcStatus = st;
        ours = TRUE;
    }

    /* The core's IOMMU instances share the line (M6: a fault stops the job).
     * On the RK3576 through the PC block's bit, looked at before them: a fault
     * that comes in between is then not taken for a bit without one. */
    if (!ours && core->Job.InFlight && (ctx->Soc->JobInts & PC_INT_MMU))
        mmu = (NpuRd(ctx, base + PC_INTERRUPT_STATUS) & PC_INT_MMU) != 0;
    if (NpuMmuIsr(ctx, n)) {
        ours = TRUE;
    } else if (mmu) {
        /* the bit without a fault: off for this job, or the line stays up and
         * this routine never ends. A fault is then found at the timeout. */
        NpuWr(ctx, base + PC_INTERRUPT_MASK, ctx->Soc->JobInts & ~PC_INT_MMU);
        NpuWr(ctx, base + PC_INTERRUPT_CLEAR, PC_INT_MMU);
        core->LastPcStatus = PC_INT_MMU;
        ours = TRUE;
    }

    if (!ours) {
        InterlockedIncrement(&core->IsrUnclaimed);
        return FALSE;
    }
    InterlockedIncrement(&core->IsrCount);
    return TRUE;
}

/* --------------------------------------------------------- D0 entry */

/*
 * No power change: the firmware powered the NPU and nothing here moves it.
 * Fails only when the PMU and CRU say the NPU is off or gated.
 */
NTSTATUS
NpuHwD0Entry(
    _In_ PDEVICE_CONTEXT ctx,
    _Out_ rknpu_clock_info *c,
    _Out_ BOOLEAN *ClocksValid
    )
{
    BOOLEAN clocks;
    ULONG n;

    clocks = NpuReadClocks(ctx, c);
    *ClocksValid = clocks;
    if (clocks) {
        RKNPU_LOG("D0 entry: PMU status 0x%08x repair 0x%08x CLKSEL%u 0x%08x, mux %u pll %u Hz, dsu0 %u Hz",
                  c->pmu_status, c->pmu_repair, ctx->Soc->Clksel, c->cru_clksel, c->dsu0_mux, c->pll_hz, c->dsu0_hz);
        if (!NpuDomainsOn(ctx->Soc, c)) {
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

/* GET_INFO and READ_REGS (M2, read only). FALSE for any other code. */
BOOLEAN
NpuM2DeviceControl(
    _In_ PDEVICE_CONTEXT ctx,
    _In_ NPU_REQUEST Request,
    _In_ ULONG IoControlCode,
    _Out_ NTSTATUS *Status,
    _Out_ ULONG_PTR *Info
    )
{
    ULONG i;

    *Status = STATUS_SUCCESS;
    *Info = 0;
    switch (IoControlCode) {
    case IOCTL_RKNPU_GET_INFO: {
        rknpu_info *o;
        BOOLEAN on;

        *Status = NpuReqOut(Request, sizeof(*o), (PVOID *)&o, NULL);
        if (!NT_SUCCESS(*Status))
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
        o->bo_max_kib = (ULONG)(ctx->BoMaxSize / 1024);
        o->bo_max_total_kib = (ULONG)(ctx->BoMaxTotal / 1024);
        o->m6_version = RKNPU_M6_VERSION;
        o->mem_mode = ctx->Mmu.On ? RKNPU_MEM_IOMMU : RKNPU_MEM_BYPASS;
        o->bo_cached = ctx->CachedBos ? 1 : 0;
        o->iova_kib = ctx->Mmu.ChunksUsed << (NPU_IOVA_CHUNK_SHIFT - 10);
        o->pt_pages = ctx->Mmu.PtPages;
        o->m7_version = RKNPU_M7_VERSION;
        o->m8_version = RKNPU_M8_VERSION;
        if (ctx->Mmu.PerProcess && ctx->Mmu.On)
            o->flags |= RKNPU_INFO_PER_PROCESS;
        o->directories = ctx->Mmu.DomCount;
        for (i = 0; i < NpuCores(ctx); i++)
            o->mmu_switches += ctx->Core[i].Walk.switches;
        *Info = sizeof(*o);
        break;
    }
    case IOCTL_RKNPU_READ_REGS: {
        rknpu_read_regs_in *in;
        ULONG *o, off, n;

        *Status = NpuReqIn(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(*Status))
            break;
        off = in->offset;           /* METHOD_BUFFERED: in and out share the buffer */
        n = in->count;
        /* only the blocks the device tree describes (rknpu_ioctl.h) */
        if (!rknpu_read_range_ok_soc(ctx->Soc->Soc, off, n)) {
            *Status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!NpuSafeToRead(ctx)) {
            *Status = STATUS_DEVICE_NOT_READY;
            break;
        }
        *Status = NpuReqOut(Request, (size_t)n * 4, (PVOID *)&o, NULL);
        if (!NT_SUCCESS(*Status))
            break;
        for (i = 0; i < n; i++)
            o[i] = NpuRd(ctx, off + i * 4);
        *Info = (ULONG_PTR)n * 4;
        break;
    }
    default:
        return FALSE;
    }
    return TRUE;
}
