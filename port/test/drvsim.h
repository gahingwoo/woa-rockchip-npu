/*
 * drvsim.h - a made-up RK3576/RK3588 NPU and the kernel around it, for the
 *            tests that run the driver's own files: drvtest.c (rknpu.sys, and
 *            what rknpumcdm.sys shares with it) and triotest.c (rknpumcdm.sys's
 *            own jobs)
 *
 * One file of a test includes it. drvtest.c says what the NPU here does and
 * what it counts. With SIM_TRIO (triotest.c) the jobs also compute, through
 * caches that the NPU does not snoop, and the driver's threads run.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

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

#ifndef SIM_TRIO
#define PAGES   65536u
#else
#ifdef SIM_PAGES
#define PAGES   SIM_PAGES
#else
#define PAGES   24576u
#endif
static void cache_pages_go(ULONG first, ULONG n);
#endif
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
#ifdef SIM_TRIO
    cache_pages_go(first, n);
#endif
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
    m = calloc(1, sizeof(*m) + pages * sizeof(m->Pfn[0]));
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
#ifdef SIM_TRIO
/*
 * The CPU's caches over `ram`: what a cached mapping shows, and the lines as
 * they last were in memory. A line that differs from the second is dirty.
 * Nothing moves between the two by itself but in cache_noise().
 */
static unsigned char *cache, *clean;
#define LINE 64u
static void line_clean(size_t at)
{
    if (memcmp(cache + at, clean + at, LINE)) {
        memcpy(ram + at, cache + at, LINE);
        memcpy(clean + at, cache + at, LINE);
    }
}
static void line_inval(size_t at)
{
    line_clean(at);
    memcpy(cache + at, ram + at, LINE);
    memcpy(clean + at, ram + at, LINE);
}
/* pages go back to Windows: a dirty line left behind would land on what they hold next */
static unsigned long n_left;
static void cache_pages_go(ULONG first, ULONG n)
{
    size_t at = (size_t)first * 4096, len = (size_t)n * 4096;

    n_left += memcmp(cache + at, clean + at, len) != 0;
    memcpy(cache + at, ram + at, len);
    memcpy(clean + at, ram + at, len);
}
#endif
PVOID MmMapLockedPagesSpecifyCache(PMDL m, int mode, MEMORY_CACHING_TYPE ct, PVOID at, ULONG bug, ULONG prio)
{
    (void)ct, (void)at, (void)bug, (void)prio;
    user_maps += mode == UserMode;
#ifdef SIM_TRIO
    if (ct == MmCached)
        return cache + (at_pa(m->Pfn[0] << 12) - ram);
#endif
    return at_pa(m->Pfn[0] << 12);
}
void MmUnmapLockedPages(PVOID va, PMDL m) { (void)va, (void)m; }
PMDL IoAllocateMdl(PVOID va, ULONG n, BOOLEAN s, BOOLEAN q, PVOID irp)
{
    (void)va, (void)n, (void)s, (void)q, (void)irp;
#ifdef SIM_TRIO
    {
        PMDL m = calloc(1, sizeof(*m) + (n >> 12) * sizeof(m->Pfn[0]));

        m->Pages = n >> 12;
        return m;
    }
#else
    return NULL;
#endif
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
#ifdef SIM_TRIO
    uint64_t in, out;           /* what its stream says: 0 none */
    ULONG words;                /* the entries the PC fetches */
    long long on;               /* when it started */
    ULONG left;                 /* tasks of the chain not done, this one too */
    ULONG status;               /* PC_TASK_STATUS */
#endif
    int running, mode, dirty;
    long long ends;             /* when it does it */
    struct { ULONG dte, status, mask, raw, fault, gate; } mmu[2];
} hw[3];
static long long now;           /* us * MHZ */
static int powered = 1, connected, dsm_fails;
static ULONG per_process;           /* the registry value */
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

#ifdef SIM_TRIO
static void hw_read_stream(int n);      /* OPERATION_ENABLE */
static void hw_compute(int n);          /* and the task's end */
static int trio_unreset(int n);
static long long hw_busy[3];            /* how long the cores ran */
/* chains (npuchain.h): every task's end raises the interrupt too; what
 * PC_TASK_STATUS says then; starts of more than one task */
static int chain_tells;
static unsigned long n_chains, n_badlink;
static int hw_next_stream(int n);       /* the link in the stream: 0, or there is none */
#endif

/* the job on core n goes as far as it can by now */
static void hw_tick(int n)
{
    struct hw_core *h = &hw[n];

    if (!h->running || now < h->ends || h->mode == J_HANGS)
        return;
#ifdef SIM_TRIO
    if (h->mode == J_ENDS && h->left > 1) {
        hw_compute(n);
        if (!hw_next_stream(n)) {       /* it waits for a task that does not come */
            n_badlink++;
            h->mode = J_HANGS;
            return;
        }
        h->left--;
        if (chain_tells) {
            h->raw |= PC_INT_DPU_0 << (h->left & 1);
            h->status = 0xF000 + h->left;
        }
        h->mode = h->next;
        h->next = J_ENDS;
        hw_read_stream(n);
        h->ends += 100 * MHZ;
        return;
    }
    h->status = h->mode == J_ENDS ? 0xF000 : 0;
    n_badlink += h->mode == J_ENDS && hw_next_stream(n);    /* the last one of a start must not go on */
#endif
    h->running = 0;
#ifdef SIM_TRIO
    hw_busy[n] += h->ends - h->on;
#endif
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
#ifdef SIM_TRIO
    hw_compute(n);
#endif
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
#ifdef SIM_TRIO
        uint64_t in[5] = { h->buf, hw_walk(n, h->base), npud_entry_pa(h->mmu[0].dte), h->in, h->out };
#else
        uint64_t in[3] = { h->buf, hw_walk(n, h->base), npud_entry_pa(h->mmu[0].dte) };
#endif
        int i;

        for (i = 0; h->running && i < (int)ARRAYSIZE(in); i++)
            n_used += in[i] >= pa && in[i] < pa + len;
#ifdef SIM_TRIO
        /* a trio job's core that has had no reset: its last write may be to come */
        for (i = 3; h->dirty && !h->running && trio_unreset(n) && i < 5; i++)
            n_out += in[i] >= pa && in[i] < pa + len;
#endif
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
#ifdef SIM_TRIO
    case PC_TASK_STATUS:          return h->status;
#endif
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
#ifdef SIM_TRIO
    case PC_REGISTER_AMOUNTS: h->words = ((v & 0xFFFF) + 1) * 2; break;
    case PC_TASK_CON:
        if ((v & ~0xFFFu) != 0x7000u || !(v & 0xFFFu))
            die("PC_TASK_CON");
        h->left = v & 0xFFF;
        n_chains += h->left > 1;
        break;
#endif
    case PC_INTERRUPT_MASK:  h->mask = v; break;
    case PC_INTERRUPT_CLEAR: h->raw &= ~v; break;
    case PC_OPERATION_ENABLE:
        h->op = v & 1;
        if (!h->op) {
            if (h->running)
                h->dirty = 1;           /* cut off in the middle */
#ifdef SIM_TRIO
            if (h->running)
                hw_busy[n] += now - h->on;
#endif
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
#ifdef SIM_TRIO
        h->on = now;
        hw_read_stream(n);
#endif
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
#ifdef SIM_TRIO
static struct { KEVENT *e; long long end; } thread_wait;        /* what the thread that yields waits for */
#endif

static int line_up(int n)
{
    ULONG i, m = 0;

    hw_tick(n);
    for (i = 0; i < ctx->Soc->MmuCount[n]; i++)
        m |= hw[n].mmu[i].raw & hw[n].mmu[i].mask;
    return (hw[n].raw & hw[n].mask) || (m && !VIA_PC && !fault_mute);
}

#ifdef SIM_TRIO
/* the adapter's one interrupt routine, and its DPC (triotest.c) */
static void sim_isr(void);
static void sim_dpc(void);
/* the driver's threads that have something to do run; how many did */
static int threads_run(void);
static long long threads_next(long long t);     /* t, or an earlier timeout of theirs */
static int in_thread(void);
static void thread_yield(void);                 /* in one: the others run */
static void isr(int n) { dpc_owed[n] |= 0; sim_isr(); }
#else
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
#endif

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
#ifdef SIM_TRIO
            sim_dpc();
#else
            NpuM3Dpc(ctx, (ULONG)n);
#endif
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
#ifdef SIM_TRIO
        if (threads_run())
            continue;
        next = threads_next(next);
#endif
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
#ifdef SIM_TRIO
    while (!e->Signalled && in_thread()) {
        if (timeout && now >= end)
            return STATUS_TIMEOUT;
        thread_wait.e = e;
        thread_wait.end = timeout ? end : 0;
        thread_yield();
    }
#endif
    while (!e->Signalled) {
        long long next = timeout ? end : now + 1000000ll * MHZ;
        ULONG n;

        spins = 0;
#ifdef SIM_TRIO
        if (threads_run())
            continue;
#endif
        if (!e->Manual && !timeout
#ifdef SIM_TRIO
            && threads_next(0x7FFFFFFFFFFFFFFFll) == 0x7FFFFFFFFFFFFFFFll
#endif
            )
            die("a lock taken twice by the same thread");
        deliver();
        if (e->Signalled)
            break;
        if (timeout && now >= end)
            return STATUS_TIMEOUT;
        for (n = 0; n < ctx->Soc->Cores; n++)
            if (hw[n].running && hw[n].mode != J_HANGS && hw[n].ends > now && hw[n].ends < next)
                next = hw[n].ends;
#ifdef SIM_TRIO
        next = threads_next(next);
#endif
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

#ifdef SIM_TRIO
static void each_line(PVOID p, SIZE_T n, void (*fn)(size_t))
{
    size_t a, end;

    if ((unsigned char *)p < cache || (unsigned char *)p >= cache + (size_t)PAGES * 4096)
        return;                 /* not a cached mapping: no line of it */
    a = (size_t)((unsigned char *)p - cache) & ~(size_t)(LINE - 1);
    end = (size_t)((unsigned char *)p - cache) + n;
    for (; a < end; a += LINE)
        fn(a);
}
VOID RknpuDcClean(PVOID p, SIZE_T n) { each_line(p, n, line_clean); }
static void (*on_inval)(void);  /* another processor, at the next one */
VOID RknpuDcCleanInvalidate(PVOID p, SIZE_T n)
{
    void (*fn)(void) = on_inval;

    on_inval = NULL;
    if (fn)
        fn();
    each_line(p, n, line_inval);
}
#else
VOID RknpuDcClean(PVOID p, SIZE_T n) { (void)p, (void)n; }
VOID RknpuDcCleanInvalidate(PVOID p, SIZE_T n) { (void)p, (void)n; }
#endif
VOID NpuPerfJobStartLocked(PDEVICE_CONTEXT c, ULONG n, LONGLONG q) { (void)c, (void)n, (void)q; }
VOID NpuPerfJobEndLocked(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
VOID NpuPerfJobDoneLocked(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
VOID NpuClkStart(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkStop(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkBusy(PDEVICE_CONTEXT c) { (void)c; }
VOID NpuClkInfo(PDEVICE_CONTEXT c, rknpu_clock_info *i) { (void)c, (void)i; }
ULONG NpuClkRingHz(PDEVICE_CONTEXT c) { (void)c; return 0; }
