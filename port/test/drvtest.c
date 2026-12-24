/*
 * drvtest.c - the driver's own job, buffer and IOMMU code (drivers/rknpu's
 *             m3.c, iommu.c and hw.c) on a made-up NPU, under programs that
 *             misbehave
 *
 * Built twice, as in Windows: for rknpu.sys (KMDF) and, with RKNPU_MCDM, for
 * the part of it rknpumcdm.sys has. wdk/ is the kernel it is compiled against.
 *
 * The NPU of this file: a core runs a job for 100 us and raises its interrupt,
 * or never ends it, or meets a page fault, as the test says. It keeps what
 * the driver must never do:
 *
 *   dirty     a job started on a core whose last job was stopped or faulted,
 *             with no reset since
 *   unpaged   a job started with the core's IOMMU off: its addresses would be
 *             physical memory
 *   out       a core that was stopped or met a fault, and not reset since, may
 *             still have a write under way or held in its IOMMU: it goes out
 *             untranslated when paging goes off, or through whatever a freed
 *             or a wrong directory says
 *   used      pages given back to Windows while a running job could reach them
 *
 *   drvtest         every case, on both SoCs, then many random steps
 *   drvtest SEED STEPS   the random ones from another seed, and more of them
 *
 * What it cannot show: what the hardware really does, and two processors in
 * the driver at once except where a case puts one between two steps of another.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../drivers/rknpu/rknpu.h"
#include <acpiioct.h>

#define MHZ     10u     /* the performance counter */

static int verbose, bad;
static const char *now_case = "";

#define CHECK(c, ...) do { if (!(c)) { \
    printf("  FAIL %s (%s:%d): ", now_case, __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static void die(const char *what)
{
    printf("  FAIL %s: %s\n", now_case, what);
    exit(1);
}

void test_log(const char *fmt, ...)
{
    va_list a;

    if (!verbose)
        return;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
}

/* ---- memory: physical pages above 4 GiB unless asked for below ----------- */

#define PAGES   65536u
static unsigned char *ram;              /* PAGES pages */
static unsigned char used_page[PAGES];
static ULONG live_pages;
static const uint64_t pa_low = 0x10000000ull, pa_high = 0x240000000ull;
#define LOW_PAGES 16384u                /* the first ones are below 4 GiB */

static uint64_t pa_of(ULONG pg)
{
    return (pg < LOW_PAGES ? pa_low : pa_high) + (uint64_t)pg * 4096;
}

static unsigned char *at_pa(uint64_t pa)
{
    uint64_t pg = pa >= pa_high ? (pa - pa_high) >> 12 : (pa - pa_low) >> 12;

    return pg < PAGES && pa_of((ULONG)pg) == (pa & ~4095ull) && used_page[pg] ? ram + pg * 4096 + (pa & 4095) : NULL;
}

static ULONG pages_get(ULONG n, int low)
{
    ULONG lo = low ? 1 : LOW_PAGES, hi = low ? LOW_PAGES : PAGES, i, run = 0, tries;
    static ULONG hint[2];

    for (tries = 0, i = hint[low] >= lo && hint[low] < hi ? hint[low] : lo; tries < 2 * (hi - lo); tries++, i++) {
        if (i >= hi) {
            i = lo;
            run = 0;
        }
        run = used_page[i] ? 0 : run + 1;
        if (run == n) {
            memset(used_page + i + 1 - n, 1, n);
            live_pages += n;
            hint[low] = i + 1;          /* the longest time before a page comes again */
            return i + 1 - n;
        }
    }
    return 0;
}

static void hw_pages_go(uint64_t pa, uint64_t len);

static void pages_put(ULONG first, ULONG n)
{
    ULONG i;

    for (i = first; i < first + n; i++)
        if (!used_page[i])
            die("pages freed twice");
    hw_pages_go(pa_of(first), (uint64_t)n * 4096);
    memset(used_page + first, 0, n);
    memset(ram + (size_t)first * 4096, 0xA5, (size_t)n * 4096);
    live_pages -= n;
}

static ULONG low_len[LOW_PAGES];        /* of a contiguous block, at its first page */

PVOID MmAllocateContiguousNodeMemory(SIZE_T n, PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS hi, PHYSICAL_ADDRESS b, ULONG prot,
                                     ULONG node)
{
    ULONG pg = pages_get((ULONG)(n >> 12), 1);

    (void)lo, (void)hi, (void)b, (void)prot, (void)node;
    if (!pg)
        return NULL;
    low_len[pg] = (ULONG)(n >> 12);
    return ram + (size_t)pg * 4096;
}

void MmFreeContiguousMemory(PVOID p)
{
    ULONG pg = (ULONG)(((unsigned char *)p - ram) >> 12);

    pages_put(pg, low_len[pg]);
}

PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID p)
{
    PHYSICAL_ADDRESS a;

    a.QuadPart = (long long)pa_of((ULONG)(((unsigned char *)p - ram) >> 12));
    return a;
}

PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS hi, PHYSICAL_ADDRESS skip, SIZE_T n,
                             MEMORY_CACHING_TYPE ct, ULONG flags)
{
    ULONG pages = (ULONG)(n >> 12), pg = pages_get(pages, 0), i;
    PMDL m;

    (void)lo, (void)hi, (void)skip, (void)ct, (void)flags;
    if (!pg)
        return NULL;
    memset(ram + (size_t)pg * 4096, 0, n);
    m = malloc(sizeof(*m) + pages * sizeof(m->Pfn[0]));
    m->Pages = pages;
    for (i = 0; i < pages; i++)
        m->Pfn[i] = pa_of(pg + i) >> 12;
    return m;
}

void MmFreePagesFromMdl(PMDL m)
{
    pages_put((ULONG)((at_pa(m->Pfn[0] << 12) - ram) >> 12), m->Pages);
}

static int user_maps;
PVOID MmMapLockedPagesSpecifyCache(PMDL m, int mode, MEMORY_CACHING_TYPE ct, PVOID at, ULONG bug, ULONG prio)
{
    (void)ct, (void)at, (void)bug, (void)prio;
    user_maps += mode == UserMode;
    return at_pa(m->Pfn[0] << 12);
}
void MmUnmapLockedPages(PVOID va, PMDL m) { (void)va, (void)m; }
PMDL IoAllocateMdl(PVOID va, ULONG n, BOOLEAN s, BOOLEAN q, PVOID irp)
{
    (void)va, (void)n, (void)s, (void)q, (void)irp;
    return NULL;
}
void MmBuildMdlForNonPagedPool(PMDL m) { (void)m; }
void IoFreeMdl(PMDL m) { free(m); }

static long pool;
PVOID ExAllocatePool2(ULONG64 f, SIZE_T n, ULONG tag) { (void)f, (void)tag; pool++; return calloc(1, n); }
/* tag 0: an MDL of MmAllocatePagesForMdlEx */
void ExFreePoolWithTag(PVOID p, ULONG tag) { pool -= tag != 0; free(p); }

void RtlInitializeBitMap(RTL_BITMAP *b, PULONG buf, ULONG n) { b->Buffer = buf; b->Bits = n; }
void RtlClearAllBits(RTL_BITMAP *b) { memset(b->Buffer, 0, b->Bits / 8); }
void RtlSetBits(RTL_BITMAP *b, ULONG f, ULONG n) { for (; n--; f++) b->Buffer[f / 32] |= 1u << f % 32; }
void RtlClearBits(RTL_BITMAP *b, ULONG f, ULONG n) { for (; n--; f++) b->Buffer[f / 32] &= ~(1u << f % 32); }
ULONG RtlFindClearBitsAndSet(RTL_BITMAP *b, ULONG n, ULONG hint)
{
    ULONG pass, i, run;

    for (pass = 0; pass < 2; pass++)
        for (i = pass ? 0 : hint, run = 0; i < b->Bits; i++) {
            run = b->Buffer[i / 32] & 1u << i % 32 ? 0 : run + 1;
            if (run == n) {
                RtlSetBits(b, i + 1 - n, n);
                return i + 1 - n;
            }
        }
    return 0xFFFFFFFF;
}

/* ---- the NPU -------------------------------------------------------------- */

#define FAULT_AT 0x0000F000u     /* below 1 MiB, which the driver never hands out */
enum { J_ENDS, J_HANGS, J_FAULTS, J_DMA_ERROR };

static DEVICE_CONTEXT *ctx;
static unsigned char regs[0x30000], pmu[4096], cru[4096];

static struct hw_core {
    ULONG op, mask, raw, base;
    int next;                   /* J_*: what the next job does */
    uint64_t next_buf, buf;     /* and the first page of its buffer */
    int running, mode, dirty;
    long long ends;             /* when it does it */
    struct { ULONG dte, status, mask, raw, fault, gate; } mmu[2];
} hw[3];
static long long now;           /* us * MHZ */
static int powered = 1, connected, dsm_fails;
static ULONG per_process;           /* the registry value */
static ULONG wait_spin_us;          /* and WaitSpinUs */
static unsigned long n_sleeps;      /* waits for an event (a job's Done) that had to block */
static unsigned long n_dirty, n_unpaged, n_out, n_used, n_starts, n_resets;
static int mmu_survives;        /* the core's reset does not take its IOMMUs with it */
/* RK3576: the IOMMU's interrupt only shows in the PC block's bit (board, 2026-12-24) */
static int fault_mute;          /* and here not even there */
#define VIA_PC (ctx->Soc->Soc == RKNPU_SOC_RK3576)
/* the next read of a core's INTERRUPT_RAW_STATUS, then the job ends */
static int ends_after_raw = -1;

static int core_of(ULONG off, ULONG *reg, int *inst)
{
    ULONG n = off / ctx->Soc->CoreStride, i;

    *reg = off % ctx->Soc->CoreStride;
    *inst = -1;
    for (i = 0; i < ctx->Soc->MmuCount[n]; i++)
        if (*reg >= ctx->Soc->MmuOff[n][i] && *reg < ctx->Soc->MmuOff[n][i] + 0x100) {
            *inst = (int)i;
            *reg -= ctx->Soc->MmuOff[n][i];
        }
    return (int)n;
}

/* the job on core n goes as far as it can by now */
static void hw_tick(int n)
{
    struct hw_core *h = &hw[n];

    if (!h->running || now < h->ends || h->mode == J_HANGS)
        return;
    h->running = 0;
    if (h->mode == J_FAULTS) {
        h->dirty = 1;
        h->mmu[0].raw |= RK_MMU_IRQ_PAGE_FAULT;
        h->mmu[0].status |= RK_MMU_ST_PAGE_FAULT_ACTIVE;
        h->mmu[0].fault = FAULT_AT;
        if (VIA_PC && !fault_mute)
            h->raw |= PC_INT_MMU;
        return;
    }
    h->raw |= PC_INT_DPU_0;
    if (h->mode == J_DMA_ERROR) {
        h->dirty = 1;
        h->raw |= PC_INT_DMA_WRITE_ERROR;
    }
}

/* the physical address behind an NPU address, as core n's instance 0 walks */
static uint64_t hw_walk(int n, ULONG iova)
{
    const ULONG *dt, *pt;

    if (!(hw[n].mmu[0].status & RK_MMU_STATUS_PAGING))
        return iova;
    dt = (const ULONG *)at_pa(npud_entry_pa(hw[n].mmu[0].dte));
    if (!dt || !(dt[iova >> 22] & NPUD_PTE_VALID))
        return 0;
    pt = (const ULONG *)at_pa(npud_entry_pa(dt[iova >> 22]));
    if (!pt || !(pt[iova >> 12 & 0x3FF] & NPUD_PTE_VALID))
        return 0;
    return npud_entry_pa(pt[iova >> 12 & 0x3FF]) + (iova & 0xFFF);
}

/* pages go back to Windows: none may be the running job's streams, buffer or directory */
static void hw_pages_go(uint64_t pa, uint64_t len)
{
    int n;

    for (n = 0; ctx && n < (int)ctx->Soc->Cores; n++) {
        const struct hw_core *h = &hw[n];
        uint64_t in[3] = { h->buf, hw_walk(n, h->base), npud_entry_pa(h->mmu[0].dte) };
        int i;

        for (i = 0; h->running && i < 3; i++)
            n_used += in[i] >= pa && in[i] < pa + len;
        if (h->dirty && !h->running && (h->mmu[0].status & RK_MMU_STATUS_PAGING))
            n_out += in[2] >= pa && in[2] < pa + len;
    }
}

ULONG READ_REGISTER_ULONG(const volatile ULONG *p)
{
    const volatile unsigned char *a = (const volatile unsigned char *)p;
    struct hw_core *h;
    ULONG reg, v;
    int n, i;

    if (a >= pmu && a < pmu + sizeof(pmu))
        return (ULONG)(a - pmu) == ctx->Soc->PmuStatusOff ? (powered ? 0 : ~0u) : ~0u;
    if (a >= cru && a < cru + sizeof(cru))
        return 0;
    if (a < regs || a >= regs + sizeof(regs))
        die("a read outside the registers");
    if (!powered)
        die("an NPU register read with the NPU off");
    n = core_of((ULONG)(a - regs), &reg, &i);
    h = &hw[n];
    hw_tick(n);
    if (i >= 0)
        switch (reg) {
        case RK_MMU_DTE_ADDR:        return h->mmu[i].dte;
        case RK_MMU_STATUS:          return h->mmu[i].status;
        case RK_MMU_INT_MASK:        return h->mmu[i].mask;
        case RK_MMU_INT_RAWSTAT:     return h->mmu[i].raw;
        case RK_MMU_INT_STATUS:      return h->mmu[i].raw & h->mmu[i].mask;
        case RK_MMU_PAGE_FAULT_ADDR: return h->mmu[i].fault;
        case RK_MMU_AUTO_GATING:     return h->mmu[i].gate;
        default:                     return 0;
        }
    switch (reg) {
    case PC_VERSION:              return 0x35760001;
    case PC_OPERATION_ENABLE:     return h->op;
    case PC_INTERRUPT_MASK:       return h->mask;
    case PC_BASE_ADDRESS:         return h->base;
    case PC_INTERRUPT_STATUS:     return h->raw & h->mask;
    case PC_INTERRUPT_RAW_STATUS:
        v = h->raw;
        if (ends_after_raw == n) {
            ends_after_raw = -1;
            h->ends = now;
        }
        return v;
    default:                      return 0;
    }
}

void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v)
{
    volatile unsigned char *a = (volatile unsigned char *)p;
    struct hw_core *h;
    ULONG reg;
    int n, i;

    if (a < regs || a >= regs + sizeof(regs))
        die("a write outside the registers");
    if (!powered)
        die("an NPU register written with the NPU off");
    n = core_of((ULONG)(a - regs), &reg, &i);
    h = &hw[n];
    if (i >= 0) {
        switch (reg) {
        case RK_MMU_DTE_ADDR:
            h->mmu[i].dte = v;
            if (h->dirty && (h->mmu[i].status & RK_MMU_STATUS_PAGING) && !at_pa(npud_entry_pa(v)))
                n_out++;
            break;
        case RK_MMU_INT_MASK:  h->mmu[i].mask = v; break;
        case RK_MMU_INT_CLEAR: h->mmu[i].raw &= ~v; break;
        case RK_MMU_AUTO_GATING: h->mmu[i].gate = v; break;
        case RK_MMU_COMMAND:
            switch (v) {
            case RK_MMU_CMD_ENABLE_PAGING:   h->mmu[i].status |= RK_MMU_STATUS_PAGING; break;
            case RK_MMU_CMD_DISABLE_PAGING:
                n_out += h->dirty && (h->mmu[i].status & RK_MMU_STATUS_PAGING);
                h->mmu[i].status &= ~RK_MMU_STATUS_PAGING;
                break;
            case RK_MMU_CMD_ENABLE_STALL:
                if (h->mmu[i].status & RK_MMU_STATUS_PAGING)
                    h->mmu[i].status |= RK_MMU_ST_STALL_ACTIVE;
                break;
            case RK_MMU_CMD_DISABLE_STALL:   h->mmu[i].status &= ~RK_MMU_ST_STALL_ACTIVE; break;
            case RK_MMU_CMD_PAGE_FAULT_DONE:
                if (!(h->mmu[i].status & RK_MMU_ST_PAGE_FAULT_ACTIVE))
                    break;
                /* tried again: still no page, or it lands where the driver never meant it */
                if (h->dirty && !(h->mmu[i].status & RK_MMU_STATUS_PAGING))
                    n_out++;
                else if (h->dirty && hw_walk(n, h->mmu[i].fault))
                    n_out++;
                else if (h->dirty)
                    break;
                h->mmu[i].status &= ~RK_MMU_ST_PAGE_FAULT_ACTIVE;
                break;
            case RK_MMU_CMD_FORCE_RESET:
                if (h->running)
                    die("the IOMMU was reset under a running job");
                n_out += h->dirty && (h->mmu[i].status & RK_MMU_STATUS_PAGING);
                memset(&h->mmu[i], 0, sizeof(h->mmu[i]));
                break;
            default: break;
            }
            break;
        default: break;
        }
        return;
    }
    switch (reg) {
    case PC_BASE_ADDRESS:    h->base = v; break;
    case PC_INTERRUPT_MASK:  h->mask = v; break;
    case PC_INTERRUPT_CLEAR: h->raw &= ~v; break;
    case PC_OPERATION_ENABLE:
        h->op = v & 1;
        if (!h->op) {
            if (h->running)
                h->dirty = 1;           /* cut off in the middle */
            h->running = 0;
            break;
        }
        n_starts++;
        n_dirty += h->dirty;
        for (i = 0; i < (int)ctx->Soc->MmuCount[n]; i++)
            n_unpaged += !(h->mmu[i].status & RK_MMU_STATUS_PAGING);
        h->running = 1;
        h->mode = h->next;
        h->next = J_ENDS;
        h->buf = h->next_buf;
        h->ends = now + 100 * MHZ;
        break;
    default: break;
    }
}

/* the core soft reset, SSDT _DSM function 1: the IOMMU goes with it */
NTSTATUS NpuOsEvalAcpi(PDEVICE_CONTEXT c, PVOID in, ULONG inlen, PVOID out, ULONG outlen, ULONG_PTR *got)
{
    PACPI_METHOD_ARGUMENT a = ((PACPI_EVAL_INPUT_BUFFER_COMPLEX)in)->Argument;
    PACPI_EVAL_OUTPUT_BUFFER o = (PACPI_EVAL_OUTPUT_BUFFER)out;
    ULONG fn, n;

    (void)c, (void)inlen, (void)outlen;
    a = ACPI_METHOD_NEXT_ARGUMENT(ACPI_METHOD_NEXT_ARGUMENT(a));
    fn = a->Argument;
    n = ((PACPI_METHOD_ARGUMENT)ACPI_METHOD_NEXT_ARGUMENT(a)->Data)->Argument;
    *got = 0;
    now += 200 * MHZ;
    if (fn != NPU_DSM_FN_RESET_CORE)
        return STATUS_UNSUCCESSFUL;
    if (n >= ctx->Soc->Cores)
        die("a reset of a core that is not there");
    if (dsm_fails)
        return STATUS_UNSUCCESSFUL;
    n_resets++;
    memset(&hw[n], 0, offsetof(struct hw_core, next));
    hw[n].running = hw[n].dirty = 0;
    if (!mmu_survives)
        memset(hw[n].mmu, 0, sizeof(hw[n].mmu));
    o->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
    o->Count = 1;
    o->Argument[0].Type = ACPI_METHOD_ARGUMENT_INTEGER;
    o->Argument[0].Argument = 0;
    *got = sizeof(*o);
    return STATUS_SUCCESS;
}

/* ---- interrupts, time, waits ---------------------------------------------- */

static int int_held, dpc_owed[3];

static int line_up(int n)
{
    ULONG i, m = 0;

    hw_tick(n);
    for (i = 0; i < ctx->Soc->MmuCount[n]; i++)
        m |= hw[n].mmu[i].raw & hw[n].mmu[i].mask;
    return (hw[n].raw & hw[n].mask) || (m && !VIA_PC && !fault_mute);
}

static void isr(int n)
{
    int ours;

    if (int_held)
        die("an interrupt inside its own lock");
    int_held = 1;
    ours = NpuIsrCore(ctx, (ULONG)n);
    int_held = 0;
    dpc_owed[n] |= ours;
}

static void deliver(void)
{
    int n, k;

    for (k = 0; powered && connected && !int_held && k < 100; k++) {
        int any = 0;

        for (n = 0; n < (int)ctx->Soc->Cores; n++)
            if (line_up(n)) {
                any = 1;
                isr(n);
            }
        if (!any)
            break;
    }
    if (k == 100)
        die("an interrupt that never goes away");
    for (n = 0; n < (int)ctx->Soc->Cores; n++)
        if (dpc_owed[n]) {
            dpc_owed[n] = 0;
            NpuM3Dpc(ctx, (ULONG)n);
        }
}

static void run_us(long long us)
{
    long long end = now + us * MHZ;

    for (;;) {
        long long next = end;
        ULONG n;

        deliver();
        for (n = 0; n < ctx->Soc->Cores; n++)
            if (hw[n].running && hw[n].mode != J_HANGS && hw[n].ends > now && hw[n].ends < next)
                next = hw[n].ends;
        if (now >= end)
            return;
        now = next;
    }
}

LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *f)
{
    LARGE_INTEGER t;

    if (f)
        f->QuadPart = MHZ * 1000000ll;
    t.QuadPart = ++now;
    return t;
}

ULONG64 KeQueryInterruptTime(void) { return (ULONG64)now * 10 / MHZ; }
void KeStallExecutionProcessor(ULONG us) { now += (long long)us * MHZ; }
/* A processor that spins: a tick passes, and what the hardware and the other
 * processors do in it (the interrupt, its DPC) is done before the next look. */
void YieldProcessor(void)
{
    if (int_held)
        die("a spin inside the interrupt lock");
    now++;
    deliver();
}
KIRQL KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
void KeInitializeEvent(KEVENT *e, int type, BOOLEAN s) { e->Signalled = s; e->Manual = type == NotificationEvent; }

/* another processor, just before a DPC's KeSetEvent */
static void (*before_set)(void);

LONG KeSetEvent(KEVENT *e, KPRIORITY inc, BOOLEAN wait)
{
    void (*fn)(void) = before_set;
    LONG was;

    (void)inc, (void)wait;
    if (fn && e->Manual) {
        before_set = NULL;
        fn();
    }
    was = e->Signalled;
    e->Signalled = 1;
    return was;
}
LONG KeResetEvent(KEVENT *e) { LONG was = e->Signalled; e->Signalled = 0; return was; }
void KeClearEvent(KEVENT *e) { e->Signalled = 0; }

NTSTATUS KeWaitForSingleObject(void *o, int why, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    KEVENT *e = o;
    long long end = timeout ? now + -timeout->QuadPart * MHZ / 10 : 0;
    static int spins;

    (void)why, (void)mode, (void)alertable;
    if (int_held)
        die("a wait inside the interrupt lock");
    if (e->Signalled && ++spins > 100000) {
        CHECK(0, "a wait that spins");
        spins = 0;
        e->Signalled = 0;
    }
    n_sleeps += e->Manual && !e->Signalled;
    while (!e->Signalled) {
        long long next = timeout ? end : now + 1000000ll * MHZ;
        ULONG n;

        spins = 0;
        if (!e->Manual && !timeout)
            die("a lock taken twice by the same thread");
        deliver();
        if (e->Signalled)
            break;
        if (timeout && now >= end)
            return STATUS_TIMEOUT;
        for (n = 0; n < ctx->Soc->Cores; n++)
            if (hw[n].running && hw[n].mode != J_HANGS && hw[n].ends > now && hw[n].ends < next)
                next = hw[n].ends;
        now = next;
    }
    if (!e->Manual)
        e->Signalled = 0;
    return STATUS_SUCCESS;
}

void KeFlushQueuedDpcs(void) { deliver(); }
void KeAcquireSpinLockAtDpcLevel(KSPIN_LOCK *l) { if (l->Held++ || int_held++) die("a spin lock taken twice"); }
void KeReleaseSpinLockFromDpcLevel(KSPIN_LOCK *l) { l->Held--; int_held--; }
void ExAcquireFastMutex(FAST_MUTEX *m) { if (m->Held++) die("a fast mutex taken twice"); }
void ExReleaseFastMutex(FAST_MUTEX *m) { m->Held--; }

/* ---- processes, the registry, what driver.c and perf.c have ---------------- */

static struct test_process procs[4];
static PEPROCESS cur = &procs[0];
static PROCESS_NOTIFY *notify;
PEPROCESS PsGetCurrentProcess(void) { return cur; }
static PEPROCESS attached;
void KeStackAttachProcess(PEPROCESS p, KAPC_STATE *s) { (void)s; attached = cur; cur = p; }
void KeUnstackDetachProcess(KAPC_STATE *s) { (void)s; cur = attached; }
NTSTATUS PsSetCreateProcessNotifyRoutine(PROCESS_NOTIFY *fn, BOOLEAN remove)
{
    notify = remove ? NULL : fn;
    return STATUS_SUCCESS;
}

static NTSTATUS reg_get(PCUNICODE_STRING n, ULONG *v)
{
    if (!wcscmp(n->Buffer, L"WaitSpinUs") && wait_spin_us) {
        *v = wait_spin_us;
        return STATUS_SUCCESS;
    }
    if (wcscmp(n->Buffer, L"NpuPerProcess"))
        return STATUS_UNSUCCESSFUL;
    *v = per_process;
    return STATUS_SUCCESS;
}
NTSTATUS ZwSetValueKey(HANDLE k, UNICODE_STRING *n, ULONG i, ULONG type, void *v, ULONG len)
{
    (void)k, (void)n, (void)i, (void)type, (void)v, (void)len;
    return STATUS_SUCCESS;
}
NTSTATUS ZwFlushKey(HANDLE k) { (void)k; return STATUS_SUCCESS; }
NTSTATUS ZwQueryValueKey(HANDLE k, UNICODE_STRING *n, int c, void *v, ULONG len, ULONG *got)
{
    KEY_VALUE_PARTIAL_INFORMATION *i = v;
    ULONG x;

    (void)k, (void)c, (void)len, (void)got;
    if (!NT_SUCCESS(reg_get(n, &x)))
        return STATUS_UNSUCCESSFUL;
    i->Type = REG_DWORD;
    i->DataLength = 4;
    memcpy(i->Data, &x, 4);
    return STATUS_SUCCESS;
}

VOID RknpuDcClean(PVOID p, SIZE_T n) { (void)p, (void)n; }
VOID RknpuDcCleanInvalidate(PVOID p, SIZE_T n) { (void)p, (void)n; }
VOID NpuPerfJobStartLocked(PDEVICE_CONTEXT c, ULONG n, LONGLONG q) { (void)c, (void)n, (void)q; }
VOID NpuPerfJobEndLocked(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
VOID NpuPerfJobDoneLocked(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
VOID NpuClkStart(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkStop(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkBusy(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkInfo(PDEVICE_CONTEXT c, rknpu_clock_info *i) { (void)c, (void)i; }
ULONG NpuClkRingHz(PDEVICE_CONTEXT c) { (void)c; return 0; }

/* a handle of \\.\RKNPU, or a D3DKMT device */
#ifndef RKNPU_MCDM
struct test_file { FILE_CONTEXT F; PEPROCESS P; };
#define CTX_OF(o) GetFileContext(o)
#else
struct test_file { struct { BOOLEAN Admin, Closed; PNPU_DOM Dom; } F; PEPROCESS P; };
#define CTX_OF(o) (&((struct test_file *)(o))->F)
VOID NpuMcdmCoreKick(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
static NPU_WAITLOCK locks[2];
static int nlocks;
NTSTATUS NpuMcdmLockCreate(NPU_LOCK *l)
{
    KeInitializeEvent(&locks[nlocks].Event, SynchronizationEvent, TRUE);
    *l = &locks[nlocks++];
    return STATUS_SUCCESS;
}
NTSTATUS NpuMcdmKeyOpenDevice(PDEVICE_CONTEXT c, ACCESS_MASK a, NPU_KEY *k)
{
    (void)c, (void)a;
    *k = ram;
    return STATUS_SUCCESS;
}
#endif
BOOLEAN NpuOwnerIsAdmin(NPU_OWNER o) { return o && CTX_OF(o)->Admin; }
BOOLEAN NpuOwnerIsClosed(NPU_OWNER o) { return !o || CTX_OF(o)->Closed; }
VOID NpuOwnerClose(NPU_OWNER o) { CTX_OF(o)->Closed = TRUE; }
PNPU_DOM NpuOwnerDom(NPU_OWNER o) { return CTX_OF(o)->Dom; }

#ifndef RKNPU_MCDM
NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *a, WDFWAITLOCK *l)
{
    static __typeof__(*(WDFWAITLOCK)0) k[2];
    static int n;

    (void)a;
    *l = &k[n++ % 2];
    return STATUS_SUCCESS;
}
void WdfWaitLockAcquire(WDFWAITLOCK l, void *t) { (void)t; if (l->Held++) die("a lock taken twice by the same thread"); }
void WdfWaitLockRelease(WDFWAITLOCK l) { l->Held--; }
void WdfInterruptAcquireLock(WDFINTERRUPT i)
{
    (void)i;
    if (!connected)
        die("the interrupt's lock taken with no interrupt connected");
    if (int_held++)
        die("the interrupt lock taken twice");
}
void WdfInterruptReleaseLock(WDFINTERRUPT i) { (void)i; int_held--; }
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST r, size_t min, void **p, size_t *len)
{
    if (!r->In || r->InLen < min)
        return STATUS_BUFFER_TOO_SMALL;
    *p = r->In;
    if (len)
        *len = r->InLen;
    return STATUS_SUCCESS;
}
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST r, size_t min, void **p, size_t *len)
{
    if (!r->Out || r->OutLen < min)
        return STATUS_BUFFER_TOO_SMALL;
    *p = r->Out;
    if (len)
        *len = r->OutLen;
    return STATUS_SUCCESS;
}
void WdfRequestCompleteWithInformation(WDFREQUEST r, NTSTATUS s, ULONG_PTR i) { (void)r, (void)s, (void)i; }
NTSTATUS WdfRegistryQueryULong(WDFKEY k, PCUNICODE_STRING n, ULONG *v) { (void)k; return reg_get(n, v); }
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE d, ULONG t, ACCESS_MASK a, void *at, WDFKEY *k)
{
    (void)d, (void)t, (void)a, (void)at;
    *k = ram;
    return STATUS_SUCCESS;
}
#endif

/* ---- the driver's life, and a program's calls ------------------------------ */

static void start(const NPU_SOC *soc, int per)
{
    rknpu_clock_info c;
    BOOLEAN clocks;

    ctx = calloc(1, sizeof(*ctx));
    ctx->Soc = soc;
    ctx->Regs = regs;
    ctx->Pmu = pmu;
    ctx->Cru = cru;
    memset(hw, 0, sizeof(hw));
    memset(dpc_owed, 0, sizeof(dpc_owed));
    powered = 1;
    dsm_fails = 0;
    mmu_survives = 0;
    ends_after_raw = -1;
    fault_mute = 0;
    n_dirty = n_out = n_unpaged = n_used = n_starts = n_resets = 0;
    per_process = (ULONG)per;
#ifdef RKNPU_MCDM
    nlocks = 0;
#endif
    if (!NT_SUCCESS(NpuM3DeviceInit(ctx)) || !NT_SUCCESS(NpuHwD0Entry(ctx, &c, &clocks)))
        die("the driver does not start");
    connected = 1;
    ctx->InterruptsConnected = TRUE;
}

static void d0_exit(void)
{
    NpuLockAcquire(ctx->JobLock);
    NpuM3D0Exit(ctx);
    NpuLockRelease(ctx->JobLock);
}

/* sleep, or hibernation: the NPU loses its power, and the firmware sets it up again */
static void power_off(void)
{
#ifndef RKNPU_MCDM
    ctx->InterruptsConnected = FALSE;
    d0_exit();
#else
    NpuMcdmPowerDown(ctx);
#endif
    deliver();
    connected = 0;
}

static void power_on(void)
{
#ifndef RKNPU_MCDM
    rknpu_clock_info c;
    BOOLEAN clocks;
#endif

    memset(hw, 0, sizeof(hw));
#ifndef RKNPU_MCDM
    if (!NT_SUCCESS(NpuHwD0Entry(ctx, &c, &clocks)))
        die("the driver does not come back");
    connected = 1;
    ctx->InterruptsConnected = TRUE;
#else
    connected = 1;
    if (!NT_SUCCESS(NpuMcdmPowerUp(ctx)))
        die("the driver does not come back");
#endif
}

static void stop(void)
{
    ULONG n, parked = 0;

    CHECK(ctx->BoCount == 0 && ctx->BoBytes == 0, "%u buffers, %zu bytes left", ctx->BoCount, ctx->BoBytes);
    CHECK(ctx->Mmu.DomCount == 0, "%u directories left", ctx->Mmu.DomCount);
    ctx->InterruptsConnected = FALSE;
    d0_exit();
    connected = 0;
    for (n = 0; n < ctx->Soc->Cores; n++)
        parked |= ctx->Core[n].MmuParked;
    ctx->Regs = NULL;
    NpuM3FreeAll(ctx);
    NpuMmuFree(ctx);
    /* the empty directory stays with an IOMMU whose core would not reset */
    CHECK(live_pages == parked, "%u pages left", live_pages);
    if (parked) {
        ULONG pg = (ULONG)((at_pa(npud_entry_pa(npud_dte((ULONGLONG)ctx->Mmu.EmptyPa.QuadPart))) - ram) >> 12);

        memset(hw, 0, sizeof(hw));
        pages_put(pg, 1);
    }
    CHECK(n_out == 0, "%lu times a write could go out untranslated, or through a directory that is gone", n_out);
    CHECK(pool == 0, "%ld pool blocks left", pool);
    CHECK(n_dirty == 0, "%lu jobs started on a core that was never reset after a failed one", n_dirty);
    CHECK(n_unpaged == 0, "%lu jobs started with the IOMMU off", n_unpaged);
    CHECK(n_used == 0, "%lu pages freed under a running job", n_used);
    free(ctx);
    ctx = NULL;
}

static NTSTATUS call(struct test_file *f, ULONG code, void *in, size_t inlen, void *out, size_t outlen)
{
#ifndef RKNPU_MCDM
    struct test_request r = { in, out, inlen, outlen, f };
#else
    NPU_REQ r = { in, inlen, out, outlen, f };
#endif
    ULONG_PTR info;
    NTSTATUS st;

    cur = f->P;
    if (!NpuM3CallerIoctl(ctx, &r, code, &st, &info))
        NpuM3DeviceControl(ctx, &r, code, &st, &info);
    CHECK(!int_held, "the interrupt lock is still held");
    return st;
}

static struct test_file *open_as(int p)
{
    struct test_file *f = calloc(1, sizeof(*f));

    f->P = &procs[p];
    f->F.Dom = NpuDomGet(ctx, f->P);
    return f;
}

static void close_file(struct test_file *f)
{
    cur = f->P;
    NpuM3FileCleanup(ctx, (NPU_OWNER)f);
    NpuDomPut(ctx, f->F.Dom);
    free(f);
}

static NTSTATUS bo_new(struct test_file *f, ULONG size, rknpu_create_bo *b)
{
    memset(b, 0, sizeof(*b));
    b->size = size;
    return call(f, IOCTL_RKNPU_CREATE_BO, b, sizeof(*b), b, sizeof(*b));
}

static NTSTATUS bo_free(struct test_file *f, ULONG handle)
{
    rknpu_bo_handle h = { handle, 0 };

    return call(f, IOCTL_RKNPU_FREE_BO, &h, sizeof(h), NULL, 0);
}

/* a job of one empty stream, which the NPU does as the test says */
static NTSTATUS submit(struct test_file *f, ULONG core, const rknpu_create_bo *b, int mode, unsigned long long *seq)
{
    union { rknpu_submit_in in; rknpu_submit_out out; } u;
    PNPU_BO bo = NpuMmuOwnerLocked(ctx, b->dma_address);
    NTSTATUS st;

    memset(&u, 0, sizeof(u));
    u.in.core = core;
    u.in.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
    u.in.task_count = 1;
    u.in.tasks[0].regcmd = b->dma_address;
    u.in.tasks[0].regcmd_count = 2;
    hw[core].next = mode;
    hw[core].next_buf = bo ? bo->Mdl->Pfn[0] << 12 : 0;
    st = call(f, IOCTL_RKNPU_SUBMIT, &u, sizeof(u.in), &u, sizeof(u.out));
    hw[core].next = J_ENDS;
    if (seq)
        *seq = NT_SUCCESS(st) ? u.out.seqno : 0;
    return st;
}

static ULONG wait_job(struct test_file *f, unsigned long long seq, ULONG ms, ULONG flags)
{
    union { rknpu_wait_in in; rknpu_wait_out out; } u;

    memset(&u, 0, sizeof(u));
    u.in.seqno = seq;
    u.in.timeout_ms = ms;
    u.in.flags = flags;
    if (!NT_SUCCESS(call(f, IOCTL_RKNPU_WAIT, &u, sizeof(u.in), &u, sizeof(u.out))))
        return 99;
    return u.out.result;
}

static NTSTATUS reset_core(struct test_file *f, ULONG core)
{
    union { rknpu_reset_in in; rknpu_reset_out out; } u;

    memset(&u, 0, sizeof(u));
    u.in.core = core;
    return call(f, IOCTL_RKNPU_RESET, &u, sizeof(u.in), &u, sizeof(u.out));
}

/* one job of f's on a core, done and collected */
static void one_good(struct test_file *f, ULONG core, const rknpu_create_bo *b)
{
    unsigned long long seq;
    NTSTATUS st = submit(f, core, b, J_ENDS, &seq);
    ULONG r = NT_SUCCESS(st) ? wait_job(f, seq, 1000, 0) : 98;

    CHECK(NT_SUCCESS(st) && r == RKNPU_JOB_DONE, "a good job on core %u: SUBMIT 0x%08x, WAIT %u", core, (unsigned)st, r);
}

/* ---- the cases ------------------------------------------------------------ */

static struct test_file *fa, *fb;
static rknpu_create_bo ba, bb;

static void two_programs(void)
{
    fa = open_as(0);
    fb = open_as(1);
    CHECK(NT_SUCCESS(bo_new(fa, 65536, &ba)) && NT_SUCCESS(bo_new(fb, 65536, &bb)), "no buffers");
}

/* every address a job names, through the directory its core has, reaches the
 * page the driver gave for it, above 4 GiB as well */
static void c_plain(void)
{
    unsigned long long seq;
    PNPU_BO bo;
    ULONG n;

    two_programs();
    for (n = 0; n < ctx->Soc->Cores; n++) {
        one_good(fa, n, &ba);
        one_good(fb, n, &bb);
        CHECK(NT_SUCCESS(submit(fa, n, &ba, J_ENDS, &seq)), "SUBMIT");
        bo = NpuMmuOwnerLocked(ctx, ba.dma_address);
        CHECK(bo && hw_walk((int)n, ba.dma_address + 0x3010) == (uint64_t)(MmGetMdlPfnArray(bo->Mdl)[3] << 12) + 0x10 &&
              bo->Mdl->Pfn[3] >> 20, "core %u: a page above 4 GiB is not where the buffer's is", n);
        CHECK(hw_walk((int)n, bb.dma_address) == 0 || !per_process, "core %u reaches the other process", n);
        CHECK(hw_walk((int)n, ba.dma_address + ba.size) == 0, "no page after the buffer may be there");
        CHECK(wait_job(fa, seq, 1000, 0) == RKNPU_JOB_DONE, "WAIT");
    }
    close_file(fa);
    close_file(fb);
}

/* a task ends between the interrupt routine's two looks at the PC block */
static void c_isr_two_looks(void)
{
    unsigned long long seq;

    two_programs();
    submit(fa, 0, &ba, J_ENDS, &seq);
    ends_after_raw = 0;
    isr(0);         /* the line was still up from the task before */
    CHECK(wait_job(fa, seq, 1000, 0) == RKNPU_JOB_DONE, "the job's end was thrown away");
    CHECK(n_resets == 0, "and the core reset");
    close_file(fa);
    close_file(fb);
}

/* a program's job faults, and nobody waits for it */
static void c_fault_not_waited(int mode, int closes)
{
    two_programs();
    submit(fa, 0, &ba, mode, NULL);
    run_us(1000);
    if (closes)
        close_file(fa);
    one_good(fb, 0, &bb);
    if (!closes)
        close_file(fa);
    close_file(fb);
}
static void c_fault_killed(void) { c_fault_not_waited(J_FAULTS, 1); }
static void c_fault_left(void) { c_fault_not_waited(J_FAULTS, 0); }
static void c_dma_error_left(void) { c_fault_not_waited(J_DMA_ERROR, 0); }

/* a page fault says so: at once by its interrupt, and at the timeout without one */
static void c_fault_told(void)
{
    union { rknpu_wait_in in; rknpu_wait_out out; } u;
    unsigned long long seq;
    long long t0;

    two_programs();
    for (fault_mute = 0; fault_mute < 2; fault_mute++) {
        submit(fa, 0, &ba, J_FAULTS, &seq);
        memset(&u, 0, sizeof(u));
        u.in.seqno = seq;
        u.in.timeout_ms = 1000;
        t0 = now;
        call(fa, IOCTL_RKNPU_WAIT, &u, sizeof(u.in), &u, sizeof(u.out));
        CHECK(u.out.result == RKNPU_JOB_MMU_FAULT && u.out.fault_addr == FAULT_AT, "%s: result %u, address 0x%08x",
              fault_mute ? "no interrupt" : "interrupt", u.out.result, u.out.fault_addr);
        CHECK(fault_mute || now - t0 < 10000 * MHZ, "only after %lld us", (now - t0) / MHZ);
        CHECK(n_resets == (unsigned)fault_mute + 1, "%lu resets", n_resets);
        wait_job(fa, seq, 10, 0);
        CHECK(n_resets == (unsigned)fault_mute + 1, "a second WAIT resets the core again");
        one_good(fb, 0, &bb);
    }
    fault_mute = 0;
    /* the PC block's bit with no fault behind it: no storm, and the job ends */
    submit(fa, 0, &ba, J_ENDS, &seq);
    hw[0].raw |= PC_INT_MMU;
    CHECK(wait_job(fa, seq, 1000, 0) == RKNPU_JOB_DONE, "a bit without a fault cost the job");
    close_file(fa);
    close_file(fb);
}

/*
 * A held write, every way its core can go on: the IOMMU translates until the
 * core is reset, whether or not that reset takes the IOMMU with it (n_out, in
 * stop()). When the reset itself fails, the core reaches nothing and runs
 * nothing until one works.
 */
static void c_held_write(void)
{
    static const int modes[] = { J_FAULTS, J_HANGS, J_DMA_ERROR };
    unsigned long long seq;
    unsigned m, way;

    for (m = 0; m < 3 * 2; m++)
        for (way = 0; way < 6; way++) {
            mmu_survives = m & 1;
            fault_mute = way & 1;
            two_programs();
            submit(fa, 0, &ba, modes[m / 2], &seq);
            if (modes[m / 2] != J_HANGS && !fault_mute)
                run_us(1000);
            switch (way) {
            case 0: case 1:
                wait_job(fa, seq, 100, 0);
                break;
            case 2:
                (void)reset_core(fb, 0);        /* busy, or done */
                wait_job(fa, seq, 100, 0);
                break;
            case 3:
                close_file(fa);
                fa = open_as(0);
                CHECK(NT_SUCCESS(bo_new(fa, 65536, &ba)), "no buffer");
                break;
            case 4:
                power_off();
                power_on();
                break;
            default:
                dsm_fails = 1;
                wait_job(fa, seq, 100, 0);
                CHECK(!NT_SUCCESS(submit(fb, 0, &bb, J_ENDS, NULL)), "a job on a core that would not reset");
                one_good(fb, 1, &bb);
                dsm_fails = 0;
                break;
            }
            one_good(fb, 0, &bb);
            close_file(fa);
            close_file(fb);
        }
    mmu_survives = 1;
    /* and the driver goes while the reset fails */
    two_programs();
    submit(fa, 0, &ba, J_FAULTS, NULL);
    run_us(1000);
    dsm_fails = 1;
    close_file(fa);
    close_file(fb);
}

/* a job that never ends, and a program that never waits for it */
static void c_hang_not_waited(void)
{
    ULONG other = ctx->Soc->Rules->shared_cbuf ? 1 : 0;

    two_programs();
    submit(fa, 0, &ba, J_HANGS, NULL);
    run_us(100000);
    CHECK(submit(fb, 0, &bb, J_ENDS, NULL) == STATUS_DEVICE_BUSY, "a job that may still run was stopped");
    run_us(RKNPU_WAIT_MAX_MS * 1000ll);
    one_good(fb, 0, &bb);
    /* the RK3576's other core, when both want the same part of the CBUF */
    submit(fa, 0, &ba, J_HANGS, NULL);
    one_good(fb, other + (other ? 0 : 1), &bb);
    CHECK(NT_SUCCESS(submit(fb, 0, &bb, J_ENDS, NULL)) || !other, "core 0 is still held");
    run_us(1000);
    close_file(fa);
    close_file(fb);
}

/* killed in the middle of a job that never ends */
static void c_hang_killed(void)
{
    two_programs();
    submit(fa, 0, &ba, J_HANGS, NULL);
    close_file(fa);
    one_good(fb, 0, &bb);
    close_file(fb);
}

/*
 * The DPC of one job is held up just before it says so, another processor
 * collects the job with a POLL and starts the next, which never ends; then
 * the late word comes. It must not pass for the second job's end.
 */
static unsigned long long seq1, seq2;
static void other_cpu(void)
{
    ULONG r = wait_job(fa, seq1, 0, RKNPU_WAIT_POLL);

    CHECK(r == RKNPU_JOB_DONE, "POLL %u", r);
    submit(fa, 0, &ba, J_HANGS, &seq2);
}
static void late_dpc(void)
{
    two_programs();
    submit(fa, 0, &ba, J_ENDS, &seq1);
    before_set = other_cpu;
    run_us(200);
    CHECK(seq2 && hw[0].running, "the case was not set up");
}
static void c_late_dpc_wait(void)
{
    ULONG r;

    late_dpc();
    r = wait_job(fa, seq2, 100, 0);
    CHECK(r == RKNPU_JOB_TIMEOUT, "WAIT says %u for a job that hangs", r);
    close_file(fa);
    close_file(fb);
}
static void c_late_dpc_killed(void)
{
    late_dpc();
    close_file(fa);
    CHECK(!hw[0].running, "the job runs on after its program");
    one_good(fb, 0, &bb);
    close_file(fb);
}

/* asleep with a job on the core, and with nothing on it */
/* ROUND: every core's job in one request, with the WAITs; then a list whose
 * second job is refused, and SUBMIT and WAIT as before after both. */
static void c_round(void)
{
    static union {
        struct { rknpu_round_in h; rknpu_round_job job[RKNPU_ROUND_MAX]; } in;
        rknpu_round_out out;
    } u;
    PNPU_BO bo;
    ULONG n, cores;

    two_programs();
    cores = ctx->Soc->Cores;
    bo = NpuMmuOwnerLocked(ctx, ba.dma_address);
    memset(&u, 0, sizeof(u));
    u.in.h.count = cores;
    u.in.h.flags = RKNPU_ROUND_WAIT;
    for (n = 0; n < cores; n++) {
        u.in.job[n].submit.base.core = n;
        u.in.job[n].submit.base.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
        u.in.job[n].submit.base.task_count = 1;
        u.in.job[n].submit.base.tasks[0].regcmd = ba.dma_address;
        u.in.job[n].submit.base.tasks[0].regcmd_count = 2;
        u.in.job[n].wait.base.timeout_ms = 1000;
        hw[n].next = J_ENDS;
        hw[n].next_buf = bo ? bo->Mdl->Pfn[0] << 12 : 0;
    }
    CHECK(NT_SUCCESS(call(fa, IOCTL_RKNPU_ROUND, &u, sizeof(u.in), &u, sizeof(u.out))), "ROUND");
    CHECK(u.out.count == cores, "ROUND submitted %u of %u", u.out.count, cores);
    for (n = 0; n < cores; n++)
        CHECK(u.out.res[n].submit_status == 0 && u.out.res[n].wait_status == 0 && u.out.res[n].submit.core == n &&
              u.out.res[n].wait.result == RKNPU_JOB_DONE && u.out.res[n].wait.seqno == u.out.res[n].submit.seqno,
              "ROUND: core %u's job", n);

    memset(&u, 0, sizeof(u));
    u.in.h.count = 2;
    u.in.h.flags = RKNPU_ROUND_WAIT;
    u.in.job[0].submit.base.core = 0;
    u.in.job[0].submit.base.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
    u.in.job[0].submit.base.task_count = 1;
    u.in.job[0].submit.base.tasks[0].regcmd = ba.dma_address;
    u.in.job[0].submit.base.tasks[0].regcmd_count = 2;
    u.in.job[0].wait.base.timeout_ms = 1000;
    u.in.job[1].submit.base.core = 1;
    u.in.job[1].submit.base.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
    u.in.job[1].submit.base.task_count = 0;     /* refused */
    CHECK(NT_SUCCESS(call(fa, IOCTL_RKNPU_ROUND, &u, sizeof(u.in), &u, sizeof(u.out))), "ROUND with a refused job");
    CHECK(u.out.count == 1 && u.out.res[0].wait.result == RKNPU_JOB_DONE && !NT_SUCCESS((NTSTATUS)u.out.res[1].submit_status),
          "ROUND: the job before a refused one runs, the refused one says why");

    memset(&u, 0, sizeof(u));
    u.in.h.count = RKNPU_ROUND_MAX + 1;
    CHECK(!NT_SUCCESS(call(fa, IOCTL_RKNPU_ROUND, &u, sizeof(u.in), &u, sizeof(u.out))), "ROUND takes no longer list");
    for (n = 0; n < cores; n++)
        one_good(fa, n, &ba);
    close_file(fa);
    close_file(fb);
}

static void c_sleep(void)
{
    unsigned long long seq;

    two_programs();
    one_good(fa, 0, &ba);
    power_off();
    power_on();
    one_good(fa, 0, &ba);
    submit(fa, 0, &ba, J_HANGS, &seq);
    power_off();
    power_on();
    CHECK(wait_job(fa, seq, 100, 0) == RKNPU_JOB_TIMEOUT, "the job that was cut off");
    one_good(fb, 0, &bb);
    close_file(fa);
    close_file(fb);
}

/* off and on again without a power cut: the hardware keeps what the job left */
static void c_disabled_in_a_job(void)
{
    int was;

    two_programs();
    submit(fa, 0, &ba, J_HANGS, NULL);
    power_off();
    was = hw[0].dirty;
    power_on();
    hw[0].dirty = was;
    one_good(fb, 0, &bb);
    close_file(fa);
    close_file(fb);
}

/*
 * Device Parameters\WaitSpinUs: a WAIT looks for its job's end before it
 * sleeps. A job here takes 100 us. Without the value nothing changes; with
 * more than the job takes, the WAIT never sleeps and says so; with less, it
 * sleeps after the look; a job that never ends is still stopped at the
 * timeout and its core reset; a job that was over before its WAIT came is
 * neither.
 */
static ULONG wait_how(struct test_file *f, unsigned long long seq, ULONG ms, ULONG *flags)
{
    union { rknpu_wait_in in; rknpu_wait_out out; } u;

    memset(&u, 0, sizeof(u));
    u.in.seqno = seq;
    u.in.timeout_ms = ms;
    *flags = 0;
    if (!NT_SUCCESS(call(f, IOCTL_RKNPU_WAIT, &u, sizeof(u.in), &u, sizeof(u.out))))
        return 99;
    *flags = u.out.m7_flags;
    return u.out.result;
}

static void c_wait_spin(void)
{
    static const ULONG us[] = { 0, 500, 20, 5000 };
    const NPU_SOC *soc = ctx->Soc;
    int per = (int)per_process;
    unsigned long long seq;
    unsigned long sleeps, resets;
    ULONG i, r, fl, want;

    for (i = 0; i < sizeof(us) / sizeof(us[0]); i++) {
        int in_spin = us[i] > 100;

        /* the value is read when the device starts */
        stop();
        wait_spin_us = us[i];
        start(soc, per);
        want = us[i] > 1000 ? 1000 : us[i];
        CHECK(ctx->WaitSpinUs == want, "WaitSpinUs %u was read as %u", us[i], ctx->WaitSpinUs);
        two_programs();

        CHECK(NT_SUCCESS(submit(fa, 0, &ba, J_ENDS, &seq)), "SUBMIT");
        sleeps = n_sleeps;
        r = wait_how(fa, seq, 1000, &fl);
        CHECK(r == RKNPU_JOB_DONE, "spin %u: WAIT says %u for a job that ends", us[i], r);
        if (in_spin)
            CHECK(n_sleeps == sleeps && (fl & RKNPU_WAIT_OUT_SPUN) && !(fl & RKNPU_WAIT_OUT_SLEPT) &&
                  ctx->Core[0].WaitsSpun == 1,
                  "spin %u: %lu sleeps, flags 0x%x, %d counted", us[i], n_sleeps - sleeps, fl, (int)ctx->Core[0].WaitsSpun);
        else
            CHECK(n_sleeps == sleeps + 1 && (fl & RKNPU_WAIT_OUT_SLEPT) && !(fl & RKNPU_WAIT_OUT_SPUN) &&
                  ctx->Core[0].WaitsSpun == 0,
                  "spin %u: %lu sleeps, flags 0x%x, %d counted", us[i], n_sleeps - sleeps, fl, (int)ctx->Core[0].WaitsSpun);

        /* over before its WAIT came */
        CHECK(NT_SUCCESS(submit(fa, 0, &ba, J_ENDS, &seq)), "SUBMIT");
        run_us(200);
        sleeps = n_sleeps;
        r = wait_how(fa, seq, 1000, &fl);
        CHECK(r == RKNPU_JOB_DONE && n_sleeps == sleeps && !(fl & (RKNPU_WAIT_OUT_SPUN | RKNPU_WAIT_OUT_SLEPT)),
              "spin %u, a job that was over: WAIT %u, %lu sleeps, flags 0x%x", us[i], r, n_sleeps - sleeps, fl);

        /* never ends: the look, the sleep, the stop and the reset, as without */
        resets = n_resets;
        CHECK(NT_SUCCESS(submit(fa, 0, &ba, J_HANGS, &seq)), "SUBMIT");
        sleeps = n_sleeps;
        r = wait_how(fa, seq, 100, &fl);
        CHECK(r == RKNPU_JOB_TIMEOUT && n_resets == resets + 1 && n_sleeps > sleeps && !(fl & RKNPU_WAIT_OUT_SPUN),
              "spin %u, a job that hangs: WAIT %u, %lu resets, %lu sleeps, flags 0x%x", us[i], r, n_resets - resets,
              n_sleeps - sleeps, fl);
        one_good(fa, 0, &ba);

        /* the other program's job on the next core while this one is looked for */
        CHECK(NT_SUCCESS(submit(fa, 0, &ba, J_ENDS, &seq)), "SUBMIT");
        one_good(fb, 1, &bb);
        r = wait_how(fa, seq, 1000, &fl);
        CHECK(r == RKNPU_JOB_DONE, "spin %u: WAIT %u after the other core's job", us[i], r);
        close_file(fa);
        close_file(fb);
    }
}

#ifdef RKNPU_MCDM
/* a dxgkrnl job, started as command.c's queue starts one */
static int dxg_start(struct test_file *f, ULONG core)
{
    static unsigned long long seq;
    rknpu_task t = { 0x100000, 2 };
    int r;

    NpuIntLock(&ctx->Core[core]);
    r = NpuMcdmJobStartLocked(ctx, core, &t, 1, (NPU_OWNER)f, RKNPU_RC_CBUF_ANY, ++seq, now);
    NpuIntUnlock(&ctx->Core[core]);
    return r;
}

/* a program resets a core over the escape, which dxgkrnl lets through while
 * the adapter goes to sleep: paging on now is gone when the power comes back */
static void c_reset_asleep(void)
{
    ULONG n;

    two_programs();
    one_good(fa, 0, &ba);
    power_off();
    for (n = 0; n < ctx->Soc->Cores; n++)
        (void)reset_core(fa, n);
    power_on();
    for (n = 0; n < ctx->Soc->Cores; n++) {
        CHECK(dxg_start(fa, n), "core %u takes no job after the sleep", n);
        run_us(1000);
    }
    close_file(fa);
    close_file(fb);
}
#endif

/* ---- anything, in any order ------------------------------------------------ */

static unsigned long max_steps = 4000;
static unsigned long long rnd_state;
static ULONG rnd(ULONG n)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 7;
    rnd_state ^= rnd_state << 17;
    return (ULONG)(rnd_state >> 20) % n;
}

static void c_random(void)
{
    struct prog { struct test_file *f; rknpu_create_bo b[4]; unsigned long long seq; } p[6];
    unsigned long steps, asleep = 0, good = 0, ran = 0;
    ULONG i;

    memset(p, 0, sizeof(p));
    for (steps = 0; steps < max_steps && !bad; steps++) {
        struct prog *q = &p[rnd(6)];
        rknpu_create_bo *b = &q->b[rnd(4)];
        ULONG core = rnd(ctx->Soc->Cores), r, k;

        if (asleep && --asleep == 0)
            power_on();
        k = rnd(16);
#ifndef RKNPU_MCDM
        /* asleep, KMDF's queue holds everything back but FREE_BO */
        if (asleep && k != 0 && k != 5 && k != 6) {
            if (b->handle && q->f && NT_SUCCESS(bo_free(q->f, b->handle)))
                memset(b, 0, sizeof(*b));
            continue;
        }
#endif
        if (!q->f) {
            q->f = open_as((int)rnd(4));
            continue;
        }
        switch (k) {
        case 0:
            if (rnd(4) == 0) {                  /* killed */
                close_file(q->f);
                memset(q, 0, sizeof(*q));
            }
            break;
        case 1: case 2:
            if (b->handle && !NT_SUCCESS(bo_free(q->f, b->handle)))
                break;
            if (!NT_SUCCESS(bo_new(q->f, 4096 * (1 + rnd(40)), b)))
                memset(b, 0, sizeof(*b));
            break;
        case 3:
            (void)reset_core(q->f, core);
            break;
        case 4:
            if (!asleep && rnd(20) == 0) {
                power_off();
                asleep = 1 + rnd(5);
            }
            break;
        case 5: case 6:
            run_us(rnd(300));
            break;
        case 7:
            if (rnd(50) == 0)
                run_us(RKNPU_WAIT_MAX_MS * 1000ll + 1);
            break;
        case 8:
            dsm_fails = rnd(10) == 0;
            mmu_survives = (int)rnd(2);
            break;
        case 9:
            if (!asleep)
                isr((int)core);                 /* an interrupt with nothing to say */
            break;
        case 10: case 11:
            if (q->seq) {
                r = wait_job(q->f, q->seq, 1 + rnd(3), rnd(3) == 0 ? RKNPU_WAIT_POLL : 0);
                CHECK(r != 99, "WAIT refused");
                if (r != RKNPU_JOB_RUNNING)
                    q->seq = 0;
                good += r == RKNPU_JOB_DONE;
            }
            break;
        default:
            if (!b->handle || asleep)
                break;
            k = rnd(40);
            if (NT_SUCCESS(submit(q->f, core, b, k == 0 ? J_HANGS : k == 1 ? J_FAULTS : k == 2 ? J_DMA_ERROR : J_ENDS,
                                  &q->seq)))
                ran++;
            break;
        }
    }
    if (asleep)
        power_on();
    for (i = 0; i < 6; i++)
        if (p[i].f)
            close_file(p[i].f);
    CHECK(ran > max_steps / 20 && good > max_steps / 100, "only %lu jobs ran and %lu were seen to end", ran, good);
    if (verbose)
        printf("  %lu jobs, %lu collected, %lu resets\n", ran, good, n_resets);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        { "two programs, memory above 4 GiB", c_plain },
        { "a task ends between the ISR's two looks", c_isr_two_looks },
        { "a fault is told", c_fault_told },
        { "a held write, and what comes after it", c_held_write },
        { "a fault, then the program is killed", c_fault_killed },
        { "a fault nobody waits for", c_fault_left },
        { "a DMA error nobody waits for", c_dma_error_left },
        { "a job that hangs and nobody waits for", c_hang_not_waited },
        { "killed in a job that hangs", c_hang_killed },
        { "a DPC that is late, then WAIT", c_late_dpc_wait },
        { "a DPC that is late, then killed", c_late_dpc_killed },
        { "sleep", c_sleep },
        { "round", c_round },
        { "disabled and enabled in a job", c_disabled_in_a_job },
        { "a WAIT that looks before it sleeps", c_wait_spin },
#ifdef RKNPU_MCDM
        { "a reset while asleep", c_reset_asleep },
#endif
        { "random steps", c_random },
    };
    static const NPU_SOC *const socs[] = {
#ifndef RKNPU_MCDM
        &NpuSocRk3576,
#endif
        &NpuSocRk3588 };
    unsigned long long seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
    unsigned s, per, i, failed = 0, ran = 0;
    char name[128];

    if (argc > 2)
        max_steps = strtoul(argv[2], NULL, 0);
    verbose = getenv("DRVTEST_VERBOSE") != NULL;
    setvbuf(stdout, NULL, _IOLBF, 0);
    ram = aligned_alloc(4096, (size_t)PAGES * 4096);
    if (!ram || !NT_SUCCESS(NpuMapNotifyStart()))
        return 1;
    for (s = 0; s < sizeof(socs) / sizeof(socs[0]); s++)
        for (per = 0; per < 2; per++)
            for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                snprintf(name, sizeof(name), "RK%x, NpuPerProcess %u: %s", socs[s]->Soc, per, cases[i].name);
                now_case = name;
                rnd_state = seed * 0x9E3779B97F4A7C15ull + s * 2 + per + 1;
                bad = 0;
                seq1 = seq2 = 0;
                before_set = NULL;
                wait_spin_us = 0;
                start(socs[s], (int)per);
                cases[i].fn();
                stop();
                failed += bad != 0;
                ran++;
            }
    NpuMapNotifyStop();
    printf("drvtest (%s): %u of %u cases passed\n",
#ifdef RKNPU_MCDM
           "rknpumcdm.sys",
#else
           "rknpu.sys",
#endif
           ran - failed, ran);
    return failed != 0;
}
