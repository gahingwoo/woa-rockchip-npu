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

#include "drvsim.h"

/* a handle of \\.\RKNPU, or a D3DKMT device */
#ifndef RKNPU_MCDM
struct test_file { FILE_CONTEXT F; PEPROCESS P; };
#define CTX_OF(o) GetFileContext(o)
#else
struct test_file { struct { BOOLEAN Admin, Closed; PNPU_DOM Dom; } F; PEPROCESS P; };
#define CTX_OF(o) (&((struct test_file *)(o))->F)
VOID NpuMcdmCoreKick(PDEVICE_CONTEXT c, ULONG n) { (void)c, (void)n; }
VOID NpuMcdmProcessExit(VOID) {}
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

#ifdef RKNPU_MCDM
/* a dxgkrnl job, started as command.c's queue starts one */
static int dxg_start(struct test_file *f, ULONG core)
{
    static unsigned long long seq;
    rknpu_task t = { 0x100000, 2 };
    int r;

    NpuIntLock(&ctx->Core[core]);
    r = NpuMcdmJobStartLocked(ctx, core, &t, 1, (NPU_OWNER)f, RKNPU_RC_CBUF_ANY, 0, ++seq, now);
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
        { "disabled and enabled in a job", c_disabled_in_a_job },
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
