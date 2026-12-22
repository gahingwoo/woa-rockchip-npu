/*
 * clock.c - the RK3588 NPU at 1 GHz while it works, slower when it is idle
 *           or hot (rknpu_clk.h has the levels)
 *
 * Only where the firmware offers it: _DSM function 2 answers 1000000000
 * after it put the rail at 850 mV. Without that answer (an older firmware,
 * "NPU Clock" at 750 MHz, the RK3576) nothing here writes a register and the
 * NPU runs as the firmware left it. The driver never touches the regulator:
 * its I2C bus belongs to Windows' own controller driver.
 *
 * A job start (NpuClkBusy, any IRQL, no lock) leaves the idle level; a DPC
 * every 250 ms while the NPU is in use reads the temperature, sets the level
 * again and, 500 ms after the last job, goes to idle and stops its timer. A
 * job that starts while the DPC goes idle is seen by its second look; the
 * worst case is a few microseconds at a lower clock, never a wrong one.
 *
 * Device Parameters\NpuClock = 0 turns it off (750 MHz).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"
#include "rknpu_clk.h"
#include "../rknpumcdm/nmtemp.h"

#define NPU_CLK_TICK_MS         250
#define NPU_CLK_IDLE_100NS      (500ull * 10000ull)
#define NPU_CLK_OFFER_HZ        1000000000u

#define NPU_GRF_PA              0xFD5A2000ull
/* Where the vendor kernel counts the ring (npu_opp_table, rockchip,pvtm-offset).
 * Not 0x24, which TF-A reads: that is NPU_GRF_NPUTOP_CON, and read 0 on the board. */
#define NPU_GRF_PVTPLL_COUNT    0x50u
#define NPU_GRF_GATE_CON        29u         /* PCLK_NPU_GRF: CLKGATE_CON29 bit 13 */
#define NPU_GRF_GATE_BIT        0x2000u

static VOID
ClkWr(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Con,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Clk.Cru + CRU_CLKSEL(Con)), Value);
}

static VOID
ClkApply(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Level
    )
{
    if (Level == RKNPU_CLK_FAST) {
        ClkWr(Ctx, 74, RKNPU_CLK_CON74_PVTPLL);
        return;
    }
    ClkWr(Ctx, 73, RKNPU_CLK_CON73_DIV(Level == RKNPU_CLK_IDLE ? rknpu_clk_idle_div(Ctx->Clk.Div) : Ctx->Clk.Div));
    ClkWr(Ctx, 74, RKNPU_CLK_CON74_DSU0);
}

static BOOLEAN
ClkJobRunning(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    ULONG n;

    for (n = 0; n < NpuCores(Ctx); n++)
        if (*(volatile BOOLEAN *)&Ctx->Core[n].Job.InFlight)
            return TRUE;
    return FALSE;
}

/* The ring's measured rate; 0 when it cannot be read. */
ULONG
NpuClkRingHz(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    PUCHAR grf = Ctx->Clk.Grf;

    if (!grf || !Ctx->Cru ||
        (READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Cru + CRU_GATE(NPU_GRF_GATE_CON))) & NPU_GRF_GATE_BIT))
        return 0;
    return rknpu_clk_ring_hz(READ_REGISTER_ULONG((volatile ULONG *)(grf + NPU_GRF_PVTPLL_COUNT)));
}

/* Millidegrees of the TSADC's NPU channel. FALSE: no reading. */
static BOOLEAN
ClkTemp(
    _In_ PDEVICE_CONTEXT Ctx,
    _Out_ long *Mc
    )
{
    *Mc = 0;
    return Ctx->Clk.Tsadc &&
           nm_tsadc_to_millic(READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Clk.Tsadc +
                                                                      NM_TSADC_DATA(NM_TSADC_NPU_CHANNEL))), Mc);
}

static VOID
ClkArm(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    LARGE_INTEGER due;

    due.QuadPart = -10000ll * NPU_CLK_TICK_MS;
    if (!Ctx->Clk.Stopping)
        KeSetTimer(&Ctx->Clk.Timer, due, &Ctx->Clk.Dpc);
}

static KDEFERRED_ROUTINE ClkDpc;

static VOID
ClkDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID Context,
    _In_opt_ PVOID Arg1,
    _In_opt_ PVOID Arg2
    )
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    LONG64 last;
    ULONG hz;
    long mc;
    int hot, valid;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    if (!ctx || ctx->Clk.Stopping || !ctx->Clk.On)
        return;

    valid = ClkTemp(ctx, &mc);          /* before mc is an argument */
    hot = rknpu_clk_hot(ctx->Clk.Hot != 0, valid, mc);
    if (InterlockedExchange(&ctx->Clk.Hot, hot) != hot && hot)
        InterlockedIncrement(&ctx->Clk.HotCount);

    last = InterlockedCompareExchange64(&ctx->Clk.LastUse, 0, 0);
    if (!ClkJobRunning(ctx) && KeQueryInterruptTime() - (ULONGLONG)last > NPU_CLK_IDLE_100NS) {
        InterlockedExchange(&ctx->Clk.Idle, 1);
        ClkApply(ctx, RKNPU_CLK_IDLE);
        /* a job that came in meanwhile has moved LastUse, or found Idle set
         * and wrote its level before or after ours: set it again */
        if (InterlockedCompareExchange64(&ctx->Clk.LastUse, 0, 0) == last && !ClkJobRunning(ctx))
            return;                 /* idle: the next job starts the timer again */
        InterlockedExchange(&ctx->Clk.Idle, 0);
    }
    ClkApply(ctx, hot ? RKNPU_CLK_MID : RKNPU_CLK_FAST);
    hz = hot ? ctx->Clk.MidHz : NpuClkRingHz(ctx);
    if (hz)
        InterlockedExchange(&ctx->Clk.BusyHz, (LONG)hz);
    ClkArm(ctx);
}

/* A job is about to start. Any IRQL up to the ISR's, any lock held. */
VOID
NpuClkBusy(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    if (!Ctx->Clk.On)
        return;
    InterlockedExchange64(&Ctx->Clk.LastUse, (LONG64)KeQueryInterruptTime());
    if (InterlockedExchange(&Ctx->Clk.Idle, 0)) {
        ClkApply(Ctx, Ctx->Clk.Hot ? RKNPU_CLK_MID : RKNPU_CLK_FAST);
        KeInsertQueueDpc(&Ctx->Clk.Dpc, NULL, NULL);
    }
}

/* With the device's other registers (release hardware, or the MCDM stop):
 * a clock query reads the ring until then. */
VOID
NpuClkUnmap(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    PUCHAR p;

    if ((p = Ctx->Clk.Tsadc) != NULL) {
        Ctx->Clk.Tsadc = NULL;
        MmUnmapIoSpace(p, PAGE_SIZE);
    }
    if ((p = Ctx->Clk.Grf) != NULL) {
        Ctx->Clk.Grf = NULL;
        MmUnmapIoSpace(p, PAGE_SIZE);
    }
    if ((p = Ctx->Clk.Cru) != NULL) {
        Ctx->Clk.Cru = NULL;
        MmUnmapIoSpace(p, PAGE_SIZE);
    }
}

/*
 * After the device is in D0 with its registers mapped and _DSM usable.
 * PASSIVE_LEVEL. Not fatal: without the offer the clock is the firmware's.
 */
VOID
NpuClkStart(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"NpuClock");
    PHYSICAL_ADDRESS pa;
    rknpu_clock_info c;
    NTSTATUS status;
    ULONG v = 1, offer = 0;
    long mc = 0;
    BOOLEAN temp;

    if (Ctx->Soc->Soc != RKNPU_SOC_RK3588 || Ctx->Clk.On || !Ctx->Cru)
        return;
    Ctx->Clk.OfferHz = 0;
    Ctx->Clk.BusyHz = 0;
    Ctx->Clk.HotCount = 0;
    if (Ctx->CrumbKey && NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)) && v == 0) {
        RKNPU_LOG("clock: NpuClock = 0, left as the firmware set it");
        return;
    }
    /* an older firmware answers with an empty buffer, which is an error here */
    status = NpuDsmCall(Ctx, NPU_DSM_FN_MAX_CLOCK, 0, &offer);
    if (!NT_SUCCESS(status) || offer != NPU_CLK_OFFER_HZ) {
        RKNPU_LOG("clock: the firmware offers no 1 GHz (0x%08x, %u), left as it is", status, offer);
        return;
    }
    if (!NpuReadClocks(Ctx, &c) || c.dsu0_mux >= NPU_PLL_MUXES || c.dsu0_hz == 0)
        return;                         /* not the state Npu.c leaves */

    NpuClkUnmap(Ctx);                   /* from an earlier D0 */
    pa.QuadPart = (LONGLONG)Ctx->Soc->CruPa;
    Ctx->Clk.Cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)NPU_GRF_PA;
    Ctx->Clk.Grf = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    /* The firmware checked the ring before it made the offer, and it may count
     * only with the NPU on it: a 0 here is for the log, not a refusal. */
    if (!Ctx->Clk.Cru || !Ctx->Clk.Grf) {
        RKNPU_LOG("clock: no mapping for the 1 GHz ring, left at %u Hz", c.dsu0_hz);
        NpuClkUnmap(Ctx);
        return;
    }
    /* the TSADC, only if it is clocked, out of reset and sampling (nmtemp.h) */
    if (((CruRdAt(Ctx, NM_CRU_CLKGATE_CON12) | CruRdAt(Ctx, NM_CRU_SOFTRST_CON12)) & NM_CRU_TSADC_BITS) == 0) {
        pa.QuadPart = NM_TSADC_PA;
        Ctx->Clk.Tsadc = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (Ctx->Clk.Tsadc &&
            !(READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Clk.Tsadc + NM_TSADC_AUTO_CON)) & 1u)) {
            MmUnmapIoSpace(Ctx->Clk.Tsadc, PAGE_SIZE);
            Ctx->Clk.Tsadc = NULL;
        }
    }
    temp = ClkTemp(Ctx, &mc);

    Ctx->Clk.Div = rknpu_clk_div(c.cru_clksel);
    Ctx->Clk.MidHz = c.dsu0_hz;
    Ctx->Clk.OfferHz = offer;
    Ctx->Clk.Hot = rknpu_clk_hot(0, temp, mc);
    Ctx->Clk.LastUse = 0;
    Ctx->Clk.Stopping = FALSE;
    KeInitializeTimer(&Ctx->Clk.Timer);
    KeInitializeDpc(&Ctx->Clk.Dpc, ClkDpc, Ctx);
    Ctx->Clk.Idle = 1;
    ClkApply(Ctx, RKNPU_CLK_IDLE);
    KeMemoryBarrier();
    Ctx->Clk.On = TRUE;
    RKNPU_LOG("clock: ring %u Hz while working, %u Hz above 85 C, %u Hz idle; %s %d mC",
              NpuClkRingHz(Ctx), c.dsu0_hz, c.dsu0_hz * Ctx->Clk.Div / rknpu_clk_idle_div(Ctx->Clk.Div),
              temp ? "now" : "NO TEMPERATURE, so never above the firmware's clock:", (int)mc);
}

/*
 * No job runs or can start. The clock goes back to what the firmware left,
 * so the next driver (this one, the other one, an older one) finds it so.
 * PASSIVE_LEVEL, registers still mapped.
 */
VOID
NpuClkStop(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    if (!Ctx->Clk.On)
        return;
    Ctx->Clk.On = FALSE;
    Ctx->Clk.Stopping = TRUE;
    KeMemoryBarrier();
    KeCancelTimer(&Ctx->Clk.Timer);
    KeFlushQueuedDpcs();
    /* a DPC that was past its check may have set the timer once more */
    KeCancelTimer(&Ctx->Clk.Timer);
    KeFlushQueuedDpcs();
    ClkApply(Ctx, RKNPU_CLK_MID);
}

/* GET_INFO's clock fields, after NpuReadClocks filled the rest. */
VOID
NpuClkInfo(
    _In_ PDEVICE_CONTEXT Ctx,
    _Inout_ rknpu_clock_info *C
    )
{
    C->max_hz = Ctx->Clk.On ? Ctx->Clk.OfferHz : C->dsu0_hz;
    C->busy_hz = Ctx->Clk.On ? (ULONG)Ctx->Clk.BusyHz : C->dsu0_hz;
    C->hot_count = Ctx->Clk.On ? (ULONG)Ctx->Clk.HotCount : 0;
}
