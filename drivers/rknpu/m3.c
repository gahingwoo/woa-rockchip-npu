/*
 * m3.c - RK3576 NPU, M3: buffers, job submission, completion, core reset
 *
 * Reached only through the IOCTLs from 0x810 on (rknpu_ioctl.h, M3 section).
 * Until one of them is called nothing here touches the hardware, allocates
 * memory or writes the registry; the M2 paths (GET_INFO, READ_REGS) are
 * unchanged apart from reporting the M3 counters.
 *
 * MEMORY. Every buffer is MmAllocateContiguousNodeMemory below 4 GiB,
 * PAGE_WRITECOMBINE: Normal non-cacheable on ARM64, so the CPU never holds a
 * line the NPU (not coherent, _CCA 0) would miss. The driver reaches such
 * memory only with aligned accesses (NpuDevCopy, NpuDevZero in rknpu.h):
 * Windows 10 faults a misaligned access to DMA memory that Windows 11
 * tolerates. The one optional user mapping (MAP_BO) uses MmWriteCombined
 * too, so no page is ever mapped with two different attributes. This is the
 * vdpu383 driver's model (woa-rk3576 drivers/video/vdpu383). Without MAP_BO a
 * test moves data with WRITE_BO and READ_BO and no NPU page is ever mapped
 * into a process.
 *
 * IOMMU. Left as the firmware leaves it: reset state, paging off (edk2-rk3576
 * Npu.c logs STATUS 0x18 for all four instances; M2 read the same under
 * Windows). The NPU address of a buffer is then its physical address. SUBMIT
 * refuses a core whose IOMMU has paging on, since every address in the
 * stream would then be translated through tables nobody set up.
 *
 * With paging off nothing stands between a stream and physical memory, so
 * SUBMIT reads every stream before it starts it (NpuCheckStreamLocked) and
 * refuses one that writes the PC block or puts an address outside the
 * caller's buffers into one of the address registers rknpu_regcmd.h lists.
 * The list is incomplete by construction (rknpu_regcmd.h says why); the
 * check catches a wrong buffer address from rknputest or charsiu, not a
 * hostile stream. A stream's buffer may not be user-mapped at SUBMIT, and
 * MAP_BO is refused while a job runs, so a checked stream cannot change.
 *
 * SUBMISSION is rocket_job_hw_submit() (drivers/accel/rocket/rocket_job.c,
 * with v17-0009's RK3576 TASK_CON), one task at a time, the next task started
 * from the ISR as rocket_job_next_locked() does. COMPLETION is
 * rocket_job_irq_handler() plus rocket_job_handle_irq(): on a DPU interrupt,
 * INTERRUPT_MASK = 0, then OPERATION_ENABLE = 0 and INTERRUPT_CLEAR = 0x1ffff
 * under the same lock that SUBMIT holds when it writes OPERATION_ENABLE.
 *
 * TIMEOUT AND RESET follow rocket_reset(): mask and clear, wait for any
 * handler still running (KeFlushQueuedDpcs is the synchronize_irq here),
 * then the core's soft reset, which is the SSDT's _DSM function 1
 * (SRST_A_RKNN0/1 for 10 us, rocket_core_reset()). The CRU is not ours, so
 * the driver never writes it.
 *
 * M4 (rknpu_ioctl.h, M4 section). SUBMIT with RKNPU_SUBMIT_COPY copies each
 * stream into the core's copy arena (contiguous, below 4 GiB, never mapped
 * into a process), checks the copy and starts the PC on it, so a stream in a
 * user-mapped buffer can be run safely: what was checked is what runs. The
 * check now also refuses any register charsiu never writes
 * (rknpu_regcmd_allow.h). With copies, the M3 rules that froze a checked
 * stream (no MAP_BO, no WRITE_BO while a job runs) only matter while an M3
 * style job runs, and FREE_BO only waits for the caller's own jobs. WAIT can
 * poll, and a finished job is kept in a short history so its WAIT still
 * answers after another handle's job took the core.
 *
 * M6 (rknpu_ioctl.h, M6 section; the IOMMU itself is iommu.c). In IOMMU
 * mode a buffer is MmAllocatePagesForMdlEx pages, anywhere in memory, mapped
 * at an IOVA, and its dma_address is that IOVA; SUBMIT turns paging on for
 * the core when it finds it off. Buffers are cached unless M6CachedBos = 0,
 * and PREP_BO / FINI_BO do the cache maintenance (cache.asm) the
 * non-coherent NPU needs. The copy arena is mapped read only for the NPU.
 * A buffer is found by its handle through a hash and by an address through
 * the IOVA chunk table, so neither SUBMIT's check nor PREP/FINI walks the
 * list of a thousand buffers. Bypass mode (M6Iommu = 0) is M4 exactly.
 *
 * LOCKING. Every wait (job completion, the _DSM call, a breadcrumb flush)
 * happens at PASSIVE_LEVEL holding at most the two wait locks. The interrupt
 * spin lock is held only around register writes and job bookkeeping, never
 * across a wait; the DPC takes nothing else. M6: WAIT waits for a job with
 * no lock held (the queue is parallel), so a WAIT on one core does not hold
 * up a SUBMIT on the other; it takes JobLock again only to collect the
 * result, or to stop a job that timed out. The IOMMU registers and tables
 * are touched under BoLock.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"
#include <acpiioct.h>

/* edk2-rk3576 Silicon/Rockchip/RK3576/AcpiTables/Npu.asl, _DSM */
static const GUID NpuDsmGuid =
    { 0x8599ea0d, 0x52b6, 0x41f1, { 0x99, 0x3a, 0xce, 0x31, 0x48, 0x72, 0x56, 0x6c } };
#define NPU_DSM_REVISION        0

#define FOURGIB                 0x100000000ull


/* ------------------------------------------------- cache maintenance (M6) */

/* The CPU's writes to [Off, Off + Len) of a cached buffer reach memory. */
static VOID
BoClean(
    _In_ const NPU_BO *Bo,
    _In_ SIZE_T Off,
    _In_ SIZE_T Len
    )
{
    if (Bo->Cached && Len)
        RknpuDcClean((PUCHAR)Bo->Kva + Off, Len);
}

/* ... and the CPU will read that range from memory, not from its caches. */
static VOID
BoCleanInvalidate(
    _In_ const NPU_BO *Bo,
    _In_ SIZE_T Off,
    _In_ SIZE_T Len
    )
{
    if (Bo->Cached && Len)
        RknpuDcCleanInvalidate((PUCHAR)Bo->Kva + Off, Len);
}

/* M8: QPC ticks to ns */
static ULONGLONG
QpcToNs64(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONGLONG Ticks
    )
{
    ULONGLONG f = (ULONGLONG)Ctx->QpcFreq.QuadPart;

    if (f == 0)
        return 0;
    return Ticks / f * 1000000000ull + Ticks % f * 1000000000ull / f;
}

/* ... saturating at about 4 s, for one SUBMIT's phases */
static ULONG
QpcToNs(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONGLONG Ticks
    )
{
    ULONGLONG ns = QpcToNs64(Ctx, Ticks);

    return ns > 0xFFFFFFFFull ? 0xFFFFFFFFu : (ULONG)ns;
}

static ULONG
QpcToUs(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ LONGLONG Ticks
    )
{
    if (Ticks <= 0 || Ctx->QpcFreq.QuadPart == 0)
        return 0;
    return (ULONG)(Ticks * 1000000 / Ctx->QpcFreq.QuadPart);
}

/* ------------------------------------------------------- breadcrumbs */

static VOID
CrumbSet(
    _In_ NPU_KEY Key,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, Name);
    (VOID)NpuKeyAssignULong(Key, &n, Value);
}

/*
 * Six DWORDs under Device Parameters, then ZwFlushKey: a hang that takes the
 * board down still leaves the last stage on disk. PASSIVE_LEVEL only.
 */
static VOID
NpuCrumb(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Stage,
    _In_ ULONGLONG Seq,
    _In_ ULONG Core,
    _In_ ULONG Value1,
    _In_ ULONG Value2
    )
{
    NTSTATUS status;
    LONG count;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Ctx->CrumbKey)
        return;
    count = InterlockedIncrement(&Ctx->CrumbCounts[Stage & 15]);
    /*
     * M4: charsiu makes about 1600 buffers for Llama-3.2-1B, and a flushed
     * crumb for each create, map and free would be thousands of registry
     * flushes on eMMC. The buffer stages leave the first 32 of each kind,
     * then every 256th; the job stages are the caller's choice
     * (RKNPU_SUBMIT_NO_CRUMBS), and a timeout or a refusal always writes.
     */
    if ((Stage == RKNPU_CRUMB_BO_CREATE || Stage == RKNPU_CRUMB_BO_MAP ||
         Stage == RKNPU_CRUMB_BO_UNMAP || Stage == RKNPU_CRUMB_BO_FREE) &&
        count > 32 && count % 256 != 0)
        return;
    CrumbSet(Ctx->CrumbKey, L"M3Stage", Stage);
    CrumbSet(Ctx->CrumbKey, L"M3Seq", (ULONG)Seq);
    CrumbSet(Ctx->CrumbKey, L"M3Core", Core);
    CrumbSet(Ctx->CrumbKey, L"M3Value1", Value1);
    CrumbSet(Ctx->CrumbKey, L"M3Value2", Value2);
    CrumbSet(Ctx->CrumbKey, L"M3Count", (ULONG)count);
    status = ZwFlushKey(NpuKeyWdmHandle(Ctx->CrumbKey));
    if (!NT_SUCCESS(status))
        RKNPU_LOG("breadcrumbs: ZwFlushKey 0x%08x", status);
}

/* ------------------------------------------------------------- setup */

NTSTATUS
NpuM3DeviceInit(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    NTSTATUS status;
    ULONG n;

    InitializeListHead(&Ctx->Bos);
    for (n = 0; n < RKNPU_BO_HASH; n++)
        InitializeListHead(&Ctx->BoHash[n]);
    KeQueryPerformanceCounter(&Ctx->QpcFreq);
    for (n = 0; n < NpuCores(Ctx); n++)
        KeInitializeEvent(&Ctx->Core[n].Done, NotificationEvent, FALSE);

    status = NpuLockCreate(Ctx, &Ctx->JobLock);
    if (!NT_SUCCESS(status))
        return status;
    status = NpuLockCreate(Ctx, &Ctx->BoLock);
    if (!NT_SUCCESS(status))
        return status;

    /* Opened here, once, so no two callers race to open it. Writing it
     * starts with the first M3 call; failing to open it is not fatal. */
    /* M6 defaults: the driver's IOMMU, cached buffers */
    Ctx->Mmu.On = TRUE;
    Ctx->CachedBos = TRUE;
    /* M7: the waiter of a finished job gets a priority boost, as an I/O
     * completion would (EVENT_INCREMENT); M7WakeBoost = 0 is M6's none */
    Ctx->WakeBoost = EVENT_INCREMENT;
    status = NpuKeyOpenDevice(Ctx, KEY_READ | KEY_WRITE, &Ctx->CrumbKey);
    if (!NT_SUCCESS(status)) {
        RKNPU_LOG("breadcrumbs: cannot open Device Parameters: 0x%08x", status);
        Ctx->CrumbKey = NULL;
    } else {
        UNICODE_STRING name;
        ULONG v = 0;

        /* M4: the back-out for a register the list missed (rknpu_regcmd.h) */
        RtlInitUnicodeString(&name, L"M4AllowUnlisted");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)) && v == 1) {
            Ctx->AllowUnlisted = TRUE;
            RKNPU_LOG("M4AllowUnlisted = 1: registers charsiu never writes are let through (logged)");
        }
        /* M6: M6Iommu = 0 is M4's bypass mode, and then uncached by default */
        RtlInitUnicodeString(&name, L"M6Iommu");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)) && v == 0) {
            Ctx->Mmu.On = FALSE;
            Ctx->CachedBos = FALSE;
        }
        /* one IOMMU directory for each process (npudom.h); not tested on a board */
        RtlInitUnicodeString(&name, L"NpuPerProcess");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)) && v == 1)
            Ctx->Mmu.PerProcess = TRUE;
        RtlInitUnicodeString(&name, L"M6CachedBos");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)))
            Ctx->CachedBos = v ? TRUE : FALSE;
        RtlInitUnicodeString(&name, L"M7WakeBoost");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)))
            Ctx->WakeBoost = v > 8 ? 8 : (KPRIORITY)v;
        RtlInitUnicodeString(&name, L"NpuMmuCheck");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)))
            Ctx->MmuCheck = v;
        RtlInitUnicodeString(&name, L"NpuTaskGapUs");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)))
            Ctx->TaskGapUs = v > 50 ? 50 : v;
        /* off unless asked for (NpuJobSpin) */
        RtlInitUnicodeString(&name, L"WaitSpinUs");
        if (NT_SUCCESS(NpuKeyQueryULong(Ctx->CrumbKey, &name, &v)))
            Ctx->WaitSpinUs = v > RKNPU_WAIT_SPIN_MAX_US ? RKNPU_WAIT_SPIN_MAX_US : v;
    }
    if (Ctx->Mmu.On && !NT_SUCCESS(NpuMmuInit(Ctx))) {
        RKNPU_LOG("IOMMU mode: no memory for the page directory; running in bypass mode");
        Ctx->Mmu.On = FALSE;
    }
    Ctx->BoMaxTotal = Ctx->Mmu.On ? Ctx->Soc->BoMaxTotalIommu : RKNPU_BO_MAX_TOTAL;
    /*
     * One buffer. Bypass mode needs it physically contiguous below 4 GiB,
     * which is what the 64 MiB keeps findable. IOMMU mode maps pages from
     * anywhere (MmAllocatePagesForMdlEx) through the NPU's own tables, so
     * the only limits are the device total and the 32-bit IOVA window
     * (NPU_IOVA_CHUNKS, 4 GiB less 1 MiB and the top chunk), which every
     * BoMaxTotalIommu (1.5 GiB RK3576, 3 GiB RK3588) is well inside. A
     * request the window cannot place contiguously fails in
     * NpuMmuMapLocked with STATUS_INSUFFICIENT_RESOURCES.
     */
    Ctx->BoMaxSize = Ctx->Mmu.On ? Ctx->BoMaxTotal : RKNPU_BO_MAX_SIZE;
    RKNPU_LOG("memory: %s, %s buffers, at most %Iu MiB, %Iu MiB in one", Ctx->Mmu.On ? "IOMMU" : "bypass (M4)",
              Ctx->CachedBos ? "cached" : "write-combined", Ctx->BoMaxTotal >> 20, Ctx->BoMaxSize >> 20);
    return STATUS_SUCCESS;
}

VOID
NpuM3D0Entry(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    ULONG n;

    for (n = 0; n < NpuCores(Ctx); n++) {
        Ctx->Core[n].Version = NpuRd(Ctx, NpuCoreBase(Ctx, n) + PC_VERSION);
        /* whoever had it last did not end with NpuM3D0Exit, or could not */
        if (Ctx->Mmu.On && (NpuRd(Ctx, NpuMmuBase(Ctx, n, 0) + RK_MMU_STATUS) & RK_MMU_STATUS_PAGING))
            Ctx->Core[n].Unclean = TRUE;
    }
}

/* -------------------------------------------------------------- jobs */

static BOOLEAN
JobActive(
    _In_ const CORE_JOB *J
    )
{
    return J->InFlight || J->CompletePending;
}

/*
 * A job of Owner's whose streams are in Owner's buffers (M3, no
 * RKNPU_SUBMIT_COPY): while one runs, nothing may make those streams
 * writable. Only Owner can write or map its own buffers (every buffer call
 * looks the handle up with its owner), so another handle's WRITE_BO or
 * MAP_BO cannot touch them and is not held up. M3 and M4 asked "any job of
 * any handle", which refused the second handle's WRITE_BO with
 * ERROR_BUSY the moment two handles ran at once (M6 board run, rknputest
 * m6, 2026-11-24).
 */
static BOOLEAN
OwnerUncopiedJobActive(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner
    )
{
    ULONG n;

    for (n = 0; n < NpuCores(Ctx); n++)
        if (JobActive(&Ctx->Core[n].Job) && !Ctx->Core[n].Job.Copied && Ctx->Core[n].Job.Owner == Owner)
            return TRUE;
    return FALSE;
}

/* A job of this handle runs: its buffers may be in use by the NPU. */
static BOOLEAN
OwnerJobActive(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner
    )
{
    ULONG n;

    for (n = 0; n < NpuCores(Ctx); n++)
        if (JobActive(&Ctx->Core[n].Job) && Ctx->Core[n].Job.Owner == Owner)
            return TRUE;
    return FALSE;
}

/*
 * rocket_job_hw_submit() for the job's next task. Called with the core's
 * interrupt lock held: from SUBMIT under NpuIntLock, or from the
 * ISR, which runs under it.
 */
static VOID
NpuHwSubmit(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_JOB *j = &Ctx->Core[N].Job;
    const rknpu_task *t = &j->Tasks[j->NextTask];
    ULONG base = NpuCoreBase(Ctx, N);
    ULONG sp = S_POINTER_PP_EN | S_POINTER_EXECUTER_PP_EN | S_POINTER_PP_MODE | (S_POINTER_CORE_BIT * N);

    j->NextTask++;
    if (Ctx->TaskGapUs)
        KeStallExecutionProcessor(Ctx->TaskGapUs);
    NpuWr(Ctx, base + PC_BASE_ADDRESS, 0x1);
    NpuWr(Ctx, base + CNA_S_POINTER, sp);
    NpuWr(Ctx, base + CORE_S_POINTER, sp);
    NpuWr(Ctx, base + PC_BASE_ADDRESS, t->regcmd);
    NpuWr(Ctx, base + PC_REGISTER_AMOUNTS, ((t->regcmd_count + 1) / 2 - 1) & PC_DATA_AMOUNT_MASK);
    NpuWr(Ctx, base + PC_INTERRUPT_MASK, Ctx->Soc->JobInts);
    NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, Ctx->Soc->JobInts);
    /* RK3576: v17-0009's layout; RK3588: rocket's (NPU_SOC.TaskCon) */
    NpuWr(Ctx, base + PC_TASK_CON, Ctx->Soc->TaskCon);
    NpuWr(Ctx, base + PC_TASK_DMA_BASE_ADDR, 0);
    NpuWr(Ctx, base + PC_OPERATION_ENABLE, 1);
}

/*
 * From NpuEvtIsr, at DIRQL with the interrupt lock held. TRUE if this was a
 * job's DPU interrupt (claimed and acked). rocket_job_irq_handler() keys on
 * the RAW status; so does this, but only while a job is in flight, so the M2
 * path still sees anything else.
 */
BOOLEAN
NpuM3Isr(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_JOB *j = &Ctx->Core[N].Job;
    ULONG base = NpuCoreBase(Ctx, N);
    ULONG raw, ts;

    if (!j->InFlight)
        return FALSE;
    raw = NpuRd(Ctx, base + PC_INTERRUPT_RAW_STATUS);
    if (!(raw & (PC_INT_DPU_0 | PC_INT_DPU_1)))
        return FALSE;
    ts = NpuRd(Ctx, base + PC_TASK_STATUS);

    NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);            /* rocket_job_irq_handler() */
    NpuWr(Ctx, base + PC_OPERATION_ENABLE, 0);          /* rocket_job_handle_irq() */
    NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);

    j->IsrCount++;
    j->TasksDone++;
    j->RawStatus = raw;
    j->TaskStatus = ts;
    if (raw & (PC_INT_DMA_READ_ERROR | PC_INT_DMA_WRITE_ERROR)) {
        j->Result = RKNPU_JOB_DMA_ERROR;
        Ctx->Core[N].Unclean = TRUE;
    } else if (j->NextTask < j->TaskCount) {
        NpuHwSubmit(Ctx, N);                            /* rocket_job_next_locked() */
        return TRUE;
    } else {
        j->Result = RKNPU_JOB_DONE;
    }
    j->T1 = KeQueryPerformanceCounter(NULL);
    j->InFlight = FALSE;
    j->CompletePending = TRUE;
    NpuPerfJobEndLocked(Ctx, N);
    return TRUE;
}

/* From NpuEvtDpc, at DISPATCH_LEVEL. */
VOID
NpuM3Dpc(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    BOOLEAN done;

    NpuIntLock(core);
    done = core->Job.CompletePending;
    core->Job.CompletePending = FALSE;
    /* M7: irq_dpc_us; written while the job is still this core's */
    if (done) {
        core->Job.T2 = KeQueryPerformanceCounter(NULL);
        NpuPerfJobDoneLocked(Ctx, N);
    }
    NpuIntUnlock(core);
    if (done) {
        InterlockedIncrement(&core->JobsCompleted);
        KeSetEvent(&core->Done, Ctx->WakeBoost, FALSE);
    }
}

/*
 * M6: an IOMMU on core N raised a page fault or bus error while its job ran
 * (iommu.c, NpuMmuIsr). Stop the job as the completion path does and finish
 * it with RKNPU_JOB_MMU_FAULT; its WAIT resets the core. DIRQL, the core's
 * interrupt lock held (the ISR holds it).
 */
VOID
NpuM3JobFaultLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG Iova,
    _In_ ULONG Status
    )
{
    CORE_JOB *j = &Ctx->Core[N].Job;
    ULONG base = NpuCoreBase(Ctx, N);

    if (!j->InFlight)
        return;
    j->RawStatus = NpuRd(Ctx, base + PC_INTERRUPT_RAW_STATUS);
    j->TaskStatus = NpuRd(Ctx, base + PC_TASK_STATUS);
    NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);
    NpuWr(Ctx, base + PC_OPERATION_ENABLE, 0);
    NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
    j->FaultAddr = Iova;
    j->FaultStatus = Status;
    j->Result = RKNPU_JOB_MMU_FAULT;
    Ctx->Core[N].Unclean = TRUE;
    j->T1 = KeQueryPerformanceCounter(NULL);
    j->InFlight = FALSE;
    j->CompletePending = TRUE;
    NpuPerfJobEndLocked(Ctx, N);
}

/*
 * TRUE once the core's job has ended, FALSE after Ms. JobLock held, so no
 * other job takes the core. Done alone does not say it: the DPC sets it after
 * it has let the job go, and when it is held up there, the next job may be
 * running before the last one's Done comes. A WAIT would then report that job
 * as done, and a closing handle free its buffers under it.
 */
static BOOLEAN
NpuJobWait(
    _Inout_ CORE_STATE *Core,
    _In_ ULONG Ms
    )
{
    LONGLONG end = (LONGLONG)KeQueryInterruptTime() + (LONGLONG)Ms * 10000, left;
    LARGE_INTEGER due;

    for (;;) {
        /* first, then the look: a Done for this job can only come after it */
        KeResetEvent(&Core->Done);
        KeMemoryBarrier();
        if (!JobActive(&Core->Job))
            return TRUE;
        left = end - (LONGLONG)KeQueryInterruptTime();
        if (left <= 0)
            return FALSE;
        due.QuadPart = -left;
        (VOID)KeWaitForSingleObject(&Core->Done, Executive, KernelMode, FALSE, &due);
    }
}

/*
 * Device Parameters\WaitSpinUs (0, the default: none of this): before a WAIT
 * sleeps for core N's job Seq, look for its end for at most Us microseconds.
 * TRUE: the job looks over, and the caller's look under JobLock decides.
 *
 * Why: a WAIT that sleeps is woken by the DPC's KeSetEvent, and comes to run
 * about 9 us after it (TaishanPi 3M, docs/dev/performance.md); its core may
 * have gone idle meanwhile. A WAIT that is still looking when the DPC has run
 * goes on at once. Expected: 5 to 15 us less on the critical path of a round
 * of jobs; not confirmed on a board.
 *
 * "Over" is what JobActive says, so not before the DPC has run: an end seen
 * between the interrupt and its DPC would leave that DPC's Done for the next
 * job (NpuJobWait says what that costs).
 *
 * No lock is held, and the interrupt, the DPC and another handle's SUBMIT
 * write these fields meanwhile. A stale or torn read is harmless: it only
 * ends the spin early or late. TRUE sends the caller back to its look under
 * JobLock, which sleeps as before if the job is still there; FALSE is the
 * sleep the caller would have gone to anyway. PASSIVE_LEVEL, so the thread
 * can be preempted; the time is the performance counter's, not a count.
 */
static BOOLEAN
NpuJobSpin(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONGLONG Seq,
    _In_ ULONG Us
    )
{
    const volatile CORE_JOB *j = &Ctx->Core[N].Job;
    LONGLONG t0 = KeQueryPerformanceCounter(NULL).QuadPart;
    LONGLONG ticks = Ctx->QpcFreq.QuadPart * Us / 1000000;

    for (;;) {
        KeMemoryBarrier();
        if (j->Seq != Seq || !(j->InFlight || j->CompletePending))
            return TRUE;
        if (KeQueryPerformanceCounter(NULL).QuadPart - t0 >= ticks)
            return FALSE;
        YieldProcessor();
    }
}

/*
 * Stop a job the interrupt has not finished: what rocket_reset() writes
 * before it waits. TRUE if the job was still in flight (it timed out); FALSE
 * if it finished after all, in which case its DPC has run when this returns.
 * PASSIVE_LEVEL.
 */
static BOOLEAN
NpuJobStop(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    CORE_JOB *j = &core->Job;
    ULONG base = NpuCoreBase(Ctx, N), iova, st;
    BOOLEAN stopped = FALSE, fault;

    NpuIntLock(core);
    if (j->InFlight) {
        j->RawStatus = NpuRd(Ctx, base + PC_INTERRUPT_RAW_STATUS);
        j->TaskStatus = NpuRd(Ctx, base + PC_TASK_STATUS);
        fault = NpuMmuFaultPending(Ctx, N, &iova, &st);
        NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);
        NpuWr(Ctx, base + PC_OPERATION_ENABLE, 0);
        NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
        j->InFlight = FALSE;
        j->CompletePending = FALSE;
        j->Result = fault ? RKNPU_JOB_MMU_FAULT : RKNPU_JOB_TIMEOUT;
        if (fault) {
            j->FaultAddr = iova;
            j->FaultStatus = st;
        }
        core->Unclean = TRUE;
        j->T1 = KeQueryPerformanceCounter(NULL);
        NpuPerfJobEndLocked(Ctx, N);
        stopped = TRUE;
    }
    NpuIntUnlock(core);
    /* a handler that already ran has its DPC queued; let it finish */
    KeFlushQueuedDpcs();
    return stopped;
}

/* _DSM (Npu.asl): Arg0 the UUID, Arg1 revision 0, Arg2 the function, Arg3
 * Package () { Arg }; the integer it returns. PASSIVE_LEVEL. */
NTSTATUS
NpuDsmCall(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Function,
    _In_ ULONG Arg,
    _Out_ ULONG *Ret
    )
{
    ULONG inbuf[64];
    ULONG outbuf[16];
    PACPI_EVAL_INPUT_BUFFER_COMPLEX in = (PACPI_EVAL_INPUT_BUFFER_COMPLEX)inbuf;
    PACPI_EVAL_OUTPUT_BUFFER out = (PACPI_EVAL_OUTPUT_BUFFER)outbuf;
    PACPI_METHOD_ARGUMENT a, inner;
    ULONG_PTR got = 0;
    NTSTATUS status;

    *Ret = 0xFFFFFFFF;
    RtlZeroMemory(inbuf, sizeof(inbuf));
    RtlZeroMemory(outbuf, sizeof(outbuf));
    in->Signature = ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE;
    RtlCopyMemory(in->MethodName, "_DSM", 4);
    in->ArgumentCount = 4;
    a = in->Argument;
    ACPI_METHOD_SET_ARGUMENT_BUFFER(a, &NpuDsmGuid, (USHORT)sizeof(GUID));
    a = ACPI_METHOD_NEXT_ARGUMENT(a);
    ACPI_METHOD_SET_ARGUMENT_INTEGER(a, NPU_DSM_REVISION);
    a = ACPI_METHOD_NEXT_ARGUMENT(a);
    ACPI_METHOD_SET_ARGUMENT_INTEGER(a, Function);
    a = ACPI_METHOD_NEXT_ARGUMENT(a);
    a->Type = ACPI_METHOD_ARGUMENT_PACKAGE_EX;
    a->DataLength = (USHORT)ACPI_METHOD_ARGUMENT_LENGTH(sizeof(ULONG));
    inner = (PACPI_METHOD_ARGUMENT)a->Data;
    ACPI_METHOD_SET_ARGUMENT_INTEGER(inner, Arg);
    a = ACPI_METHOD_NEXT_ARGUMENT(a);
    in->Size = (ULONG)((PUCHAR)a - (PUCHAR)in->Argument);

    /* rknpu.sys: the device's own I/O target, 2 s timeout (driver.c) */
    status = NpuOsEvalAcpi(Ctx, inbuf, (ULONG)((PUCHAR)a - (PUCHAR)inbuf), outbuf, sizeof(outbuf), &got);
    if (!NT_SUCCESS(status))
        return status;
    if (got < sizeof(ACPI_EVAL_OUTPUT_BUFFER) ||
        out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || out->Count < 1 ||
        out->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER)
        return STATUS_ACPI_INVALID_DATA;
    *Ret = out->Argument[0].Argument;
    return STATUS_SUCCESS;
}

/*
 * rknpumcdm: dxgkrnl's queue starts jobs from the ISR, without JobLock. A
 * WAIT that collects or stops an escaped job, a RESET and a closing handle
 * hold the core first, so that the job they look at stays the core's job
 * and none starts while the core is reset, with its IOMMU off. The release
 * starts what waited. JobLock held. rknpu.sys: JobLock alone does this.
 */
#ifdef RKNPU_MCDM
static VOID
NpuCoreHold(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];

    NpuIntLock(core);
    core->Hold++;
    NpuIntUnlock(core);
}

static VOID
NpuCoreRelease(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];

    NpuIntLock(core);
    core->Hold--;
    NpuIntUnlock(core);
    NpuMcdmCoreKick(Ctx, N);
}
#else
#define NpuCoreHold(ctx, n)     ((VOID)0)
#define NpuCoreRelease(ctx, n)  ((VOID)0)
#endif

/*
 * The core soft reset, then the PC interrupt state the D0 entry leaves. Its
 * IOMMUs translate until the core is reset (iommu.c says why), then go off.
 * The core's job must already be stopped and none may start (rknpumcdm: the
 * core held, or its queue resetting). PASSIVE_LEVEL.
 */
static NTSTATUS
NpuResetCore(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONGLONG Seq,
    _Out_ ULONG *DsmRet,
    _Out_ ULONG *VersionAfter
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    ULONG base = NpuCoreBase(Ctx, N);
    NTSTATUS status;
    BOOLEAN ok;

    *VersionAfter = 0;
    /* No job starts, and the next SUBMIT turns paging on again. */
    if (Ctx->Mmu.On && NpuSafeToRead(Ctx)) {
        NpuLockAcquire(Ctx->BoLock);
#ifdef RKNPU_MCDM
        core->MmuBlocked = TRUE;
#endif
        InterlockedExchange(&core->MmuReady, 0);
        NpuLockRelease(Ctx->BoLock);
    }
    status = NpuDsmCall(Ctx, NPU_DSM_FN_RESET_CORE, N, DsmRet);
    ok = NT_SUCCESS(status) && *DsmRet == 0;
    InterlockedIncrement(&core->Resets);
    if (NpuSafeToRead(Ctx)) {
        NpuIntLock(core);
        NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);
        NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
        NpuIntUnlock(core);
        *VersionAfter = NpuRd(Ctx, base + PC_VERSION);
        if (Ctx->Mmu.On) {
            NpuLockAcquire(Ctx->BoLock);
            NpuMmuAfterResetLocked(Ctx, N, ok);
            NpuLockRelease(Ctx->BoLock);
        }
    }
#ifdef RKNPU_MCDM
    /* A job rendered before the reset starts with no SUBMIT and no render in
     * between, so paging comes back here. If it does not, MmuReady stays 0
     * and NpuMcdmJobStartLocked starts nothing. */
    if (Ctx->Mmu.On) {
        NpuLockAcquire(Ctx->BoLock);
        core->MmuBlocked = FALSE;
        if (NpuSafeToRead(Ctx))
            (VOID)NpuMmuEnsureLocked(Ctx, N);
        NpuLockRelease(Ctx->BoLock);
    }
#endif
    RKNPU_LOG("core %u reset: _DSM 0x%08x returned %u, version after 0x%08x (D0 entry 0x%08x)",
              N, status, *DsmRet, *VersionAfter, core->Version);
    NpuCrumb(Ctx, RKNPU_CRUMB_RESET, Seq, N, (ULONG)status, *VersionAfter);
    if (NT_SUCCESS(status) && *DsmRet != 0)
        status = STATUS_INVALID_PARAMETER;
    /* In IOMMU mode the core runs nothing until a reset has worked (SUBMIT
     * and the next render try again); in bypass mode it is tried once. */
    if (ok || !Ctx->Mmu.On)
        core->Unclean = FALSE;
    return status;
}

/* Wait for a job, stopping and resetting it on timeout. JobLock held. */
static VOID
NpuJobFinish(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG TimeoutMs,
    _In_ BOOLEAN Crumbs,
    _In_ BOOLEAN Lean,
    _Out_opt_ rknpu_wait_out *O
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    CORE_JOB *j = &core->Job;
    LARGE_INTEGER t0, t1;
    NTSTATUS rs = STATUS_SUCCESS;
    ULONG ret = 0, ver = 0, i;
    BOOLEAN timedOut = FALSE;

    t0 = KeQueryPerformanceCounter(NULL);
    if (JobActive(j) && !NpuJobWait(core, TimeoutMs))   /* 0: just look (M6 WAIT has waited) */
        timedOut = NpuJobStop(Ctx, N);
    t1 = KeQueryPerformanceCounter(NULL);

    /* M6: an IOMMU fault stopped it (NpuM3JobFaultLocked); reset the core once */
    if (!timedOut && j->Result == RKNPU_JOB_MMU_FAULT && !j->FaultReset) {
        j->FaultReset = TRUE;
        RKNPU_LOG("core %u job %llu stopped by an IOMMU fault at 0x%08x (status 0x%08x)",
                  N, j->Seq, j->FaultAddr, j->FaultStatus);
        NpuCrumb(Ctx, RKNPU_CRUMB_MMU_FAULT, j->Seq, N, j->FaultAddr, j->FaultStatus);
        rs = NpuResetCore(Ctx, N, j->Seq, &ret, &ver);
    }

    if (timedOut) {
        InterlockedIncrement(&core->JobsTimedOut);
        j->FaultReset = TRUE;       /* below, whatever the job's result is */
        if (j->Result == RKNPU_JOB_MMU_FAULT)
            RKNPU_LOG("core %u job %llu held by an IOMMU fault at 0x%08x (status 0x%08x), with no interrupt",
                      N, j->Seq, j->FaultAddr, j->FaultStatus);
        RKNPU_LOG("core %u job %llu timed out after %u ms: raw 0x%08x task_status 0x%08x, %u of %u tasks",
                  N, j->Seq, TimeoutMs, j->RawStatus, j->TaskStatus, j->TasksDone, j->TaskCount);
        NpuCrumb(Ctx, RKNPU_CRUMB_TIMEOUT, j->Seq, N, j->RawStatus, j->TaskStatus);
        rs = NpuResetCore(Ctx, N, j->Seq, &ret, &ver);
    } else if (Crumbs) {
        NpuCrumb(Ctx, RKNPU_CRUMB_IRQ_SEEN, j->Seq, N, j->IsrCount, j->TasksDone);
    }

    if (O) {
        RtlZeroMemory(O, sizeof(*O));
        O->seqno = j->Seq;
        O->result = j->Result;
        O->core = N;
        O->raw_status = j->RawStatus;
        O->task_status = j->TaskStatus;
        O->tasks_done = j->TasksDone;
        O->task_count = j->TaskCount;
        O->isr_count = j->IsrCount;
        O->hw_us = QpcToUs(Ctx, j->T1.QuadPart - j->T0.QuadPart);
        O->wait_us = QpcToUs(Ctx, t1.QuadPart - t0.QuadPart);
        O->reset_status = (ULONG)rs;
        O->fault_addr = j->FaultAddr;
        O->fault_status = j->FaultStatus;
        if (j->T2.QuadPart > j->T1.QuadPart && j->T1.QuadPart)
            O->irq_dpc_us = QpcToUs(Ctx, j->T2.QuadPart - j->T1.QuadPart);
        /* M7, RKNPU_WAIT_LEAN: three register reads a WAIT that only a
         * failure needs */
        if (Lean && !timedOut && !ver && j->Result == RKNPU_JOB_DONE) {
            /* version_after and mmu_status stay 0 */
        } else if (NpuSafeToRead(Ctx)) {
            O->version_after = (timedOut || ver) ? ver : NpuRd(Ctx, NpuCoreBase(Ctx, N) + PC_VERSION);
            for (i = 0; i < NpuMmuCount(Ctx, N); i++)
                O->mmu_status[i] = NpuRd(Ctx, NpuMmuBase(Ctx, N, i) + RK_MMU_STATUS);
        }
    }
    if (Crumbs || timedOut)
        NpuCrumb(Ctx, RKNPU_CRUMB_STATUS, j->Seq, N, j->RawStatus, j->TaskStatus);
}

/*
 * A job that has run for longer than any WAIT may last, and whose owner has
 * not waited for it: a program that hangs, or means to. Nothing else would
 * ever stop it, and SUBMIT would answer busy to every program until that one
 * ends. Its WAIT, should it still come, says it timed out. JobLock held.
 */
static VOID
NpuJobExpire(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    const CORE_JOB *j = &Ctx->Core[N].Job;

    if (j->InFlight && !(j->Seq >> 63) &&       /* not dxgkrnl's: those have the TDR */
        KeQueryPerformanceCounter(NULL).QuadPart - j->T0.QuadPart >= Ctx->QpcFreq.QuadPart / 1000 * RKNPU_WAIT_MAX_MS)
        NpuJobFinish(Ctx, N, 0, FALSE, FALSE, NULL);
}

/* ----------------------------------------------------------- buffers */

static PNPU_BO
BoFindLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Handle,
    _In_ NPU_OWNER Owner
    )
{
    PLIST_ENTRY head = &Ctx->BoHash[Handle % RKNPU_BO_HASH], e;

    for (e = head->Flink; e != head; e = e->Flink) {
        PNPU_BO bo = CONTAINING_RECORD(e, NPU_BO, HashLink);
        if (bo->Handle == Handle && bo->Owner == Owner)
            return bo;
    }
    return NULL;
}

/* The buffer of Owner's that holds [Addr, Addr + Len), or NULL. BoLock held. */
static PNPU_BO
BoFindRangeLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner,
    _In_ ULONG Addr,
    _In_ ULONG Len
    )
{
    PLIST_ENTRY e;

    /* M6: the chunk table names the one buffer that can hold Addr */
    if (Ctx->Mmu.On) {
        PNPU_BO bo = NpuMmuOwnerLocked(Ctx, Addr);

        if (bo && bo->Owner == Owner && Addr >= bo->Dma && (ULONGLONG)Addr + Len <= (ULONGLONG)bo->Dma + bo->Size)
            return bo;
        return NULL;
    }
    for (e = Ctx->Bos.Flink; e != &Ctx->Bos; e = e->Flink) {
        PNPU_BO bo = CONTAINING_RECORD(e, NPU_BO, Link);
        ULONGLONG lo = bo->Dma, hi = lo + bo->Size;

        if (bo->Owner == Owner && Addr >= lo && (ULONGLONG)Addr + Len <= hi)
            return bo;
    }
    return NULL;
}

/* rknpu_rc_check_stream()'s in_bo: one of Owner's buffers, the last hit first
 * (a stream's five addresses are in three or four buffers). BoLock held. */
typedef struct _BO_LOOKUP {
    PDEVICE_CONTEXT Ctx;
    NPU_OWNER   Owner;
    PNPU_BO         Last;
} BO_LOOKUP;

static int
BoLookupInBo(
    _In_ void *C,
    _In_ unsigned int Addr
    )
{
    BO_LOOKUP *l = (BO_LOOKUP *)C;
    PNPU_BO bo = l->Last;

    if (bo && Addr >= bo->Dma && (ULONGLONG)Addr < (ULONGLONG)bo->Dma + bo->Size)
        return 1;
    bo = BoFindRangeLocked(l->Ctx, l->Owner, Addr, 1);
    if (bo)
        l->Last = bo;
    return bo != NULL;
}

/*
 * rknpu_rc_check_stream() over the Count entries at Ent, with the log line
 * and the breadcrumb if it refuses. StreamAddr and Core are for those.
 * BoLock held, PASSIVE_LEVEL.
 */
static NTSTATUS
NpuCheckEntriesLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ BO_LOOKUP *L,
    _In_ const ULONGLONG *Ent,
    _In_ ULONG Count,
    _In_ ULONG StreamAddr,
    _In_ ULONG Core
    )
{
    unsigned int bad = 0, unlisted = 0;
    int why;

    why = rknpu_rc_check_stream_rules(Ctx->Soc->Rules, (const unsigned long long *)Ent, Count,
                                      Ctx->AllowUnlisted ? RKNPU_RC_ALLOW_UNLISTED : 0,
                                      BoLookupInBo, L, &bad, &unlisted);
    if (unlisted && InterlockedIncrement(&Ctx->UnlistedLogged) <= 16)
        RKNPU_LOG("SUBMIT: stream 0x%08x has %u entries off the list, let through (M4AllowUnlisted)",
                  StreamAddr, unlisted);
    if (why == RKNPU_RC_OK)
        return STATUS_SUCCESS;
    RKNPU_LOG("SUBMIT: stream 0x%08x entry %u (0x%016llx) refused: %s", StreamAddr, bad, Ent[bad],
              rknpu_rc_why(why));
    NpuCrumb(Ctx, RKNPU_CRUMB_REFUSED, Ctx->NextSeq + 1, Core, bad,
             RKNPU_RC_TARGET(Ent[bad]) << 16 | RKNPU_RC_REG(Ent[bad]));
    return STATUS_ACCESS_VIOLATION;
}

/*
 * M3: the stream rules over every entry the PC will fetch, in place (it
 * fetches pairs, so an odd count reads one entry more). The stream's buffer
 * must not be mapped into a process: the caller could otherwise rewrite it
 * after this check. BoLock held, PASSIVE_LEVEL.
 */
static NTSTATUS
NpuCheckStreamLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner,
    _In_ const rknpu_task *T,
    _In_ ULONG Core,
    _Out_ ULONG *Key
    )
{
    ULONG fetched = ((T->regcmd_count + 1) / 2) * 2;
    PNPU_BO bo = BoFindRangeLocked(Ctx, Owner, T->regcmd, fetched * 8);
    BO_LOOKUP l;

    *Key = RKNPU_RC_CBUF_ANY;
    if (!bo)
        return STATUS_INVALID_PARAMETER;
    if (bo->UserVa)
        return STATUS_INVALID_DEVICE_STATE;
    *Key = rknpu_rc_cbuf_key((const unsigned long long *)((PUCHAR)bo->Kva + (T->regcmd - bo->Dma)), fetched);
    l.Ctx = Ctx;
    l.Owner = Owner;
    l.Last = NULL;
    /* mapped nowhere but the kernel, so it cannot change under the check */
    return NpuCheckEntriesLocked(Ctx, &l,
                                 (const ULONGLONG *)((PUCHAR)bo->Kva + (T->regcmd - bo->Dma)),
                                 fetched, T->regcmd, Core);
}

/* M4: the core's copy arena in the caller's directory, allocated on first use.
 * With NpuPerProcess 1 each process has its own, so no job reads the streams
 * of another process either. JobLock held, PASSIVE_LEVEL. */
static NTSTATUS
NpuArenaEnsure(
    _In_ PDEVICE_CONTEXT Ctx,
    _Inout_ PNPU_DOM Dom,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    NPU_ARENA *ar = &Dom->Arena[N];
    PHYSICAL_ADDRESS low, high, skip;
    NTSTATUS status;

    /* M8: the cached copy the streams are checked in; without it SUBMIT
     * checks in the arena, as M7 did */
    if (!core->ArenaShadow)
        core->ArenaShadow = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, RKNPU_COPY_ARENA_BYTES, RKNPU_POOL_TAG);
    if (ar->Kva)
        return STATUS_SUCCESS;
    low.QuadPart = 0;
    skip.QuadPart = 0;
    if (Ctx->Mmu.On) {
        /* M6: any pages, write-combined, mapped READ ONLY for the NPU */
        high.QuadPart = 0xFFFFFFFFFFll;
        ar->Mdl = MmAllocatePagesForMdlEx(low, high, skip, RKNPU_COPY_ARENA_BYTES, MmWriteCombined,
                                                 MM_ALLOCATE_FULLY_REQUIRED);
        if (!ar->Mdl)
            return STATUS_INSUFFICIENT_RESOURCES;
        ar->Kva = (PUCHAR)MmMapLockedPagesSpecifyCache(ar->Mdl, KernelMode, MmWriteCombined, NULL,
                                                           FALSE, NormalPagePriority | MdlMappingNoExecute);
        status = ar->Kva ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(status)) {
            NpuLockAcquire(Ctx->BoLock);
            status = NpuMmuMapLocked(Ctx, Dom, ar->Mdl, RKNPU_COPY_ARENA_BYTES, FALSE, NULL, &ar->Dma);
            NpuLockRelease(Ctx->BoLock);
        }
        if (!NT_SUCCESS(status)) {
            if (ar->Kva)
                MmUnmapLockedPages(ar->Kva, ar->Mdl);
            ar->Kva = NULL;
            MmFreePagesFromMdl(ar->Mdl);
            ExFreePoolWithTag(ar->Mdl, 0);
            ar->Mdl = NULL;
            RKNPU_LOG("SUBMIT: core %u's copy arena: 0x%08x", N, status);
            return status;
        }
        ar->Pa.QuadPart = 0;
    } else {
        high.QuadPart = 0xFFFFFFFF;
        ar->Kva = (PUCHAR)MmAllocateContiguousNodeMemory(RKNPU_COPY_ARENA_BYTES, low, high, skip,
                                                             PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
        if (!ar->Kva) {
            RKNPU_LOG("SUBMIT: no contiguous %u bytes below 4 GiB for core %u's copy arena",
                      RKNPU_COPY_ARENA_BYTES, N);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ar->Pa = MmGetPhysicalAddress(ar->Kva);
        if ((ULONGLONG)ar->Pa.QuadPart + RKNPU_COPY_ARENA_BYTES > FOURGIB) {
            MmFreeContiguousMemory(ar->Kva);
            ar->Kva = NULL;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ar->Dma = (ULONG)ar->Pa.QuadPart;
    }
    NpuDevZero(ar->Kva, RKNPU_COPY_ARENA_BYTES);   /* write-combined (rknpu.h) */
    RKNPU_LOG("core %u copy arena: %u bytes at NPU address 0x%08x", N, RKNPU_COPY_ARENA_BYTES, ar->Dma);
    NpuCrumb(Ctx, RKNPU_CRUMB_ARENA, 0, N, RKNPU_COPY_ARENA_BYTES, ar->Dma);
    return STATUS_SUCCESS;
}

/* Undo NpuArenaEnsure. No job may be running from it. */
VOID
NpuArenaFree(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ ULONG N
    )
{
    NPU_ARENA *ar = &Dom->Arena[N];

    if (!ar->Kva)
        return;
    if (ar->Mdl) {
        NpuLockAcquire(Ctx->BoLock);
        NpuMmuUnmapLocked(Ctx, Dom, ar->Dma, RKNPU_COPY_ARENA_BYTES);
        NpuLockRelease(Ctx->BoLock);
        MmUnmapLockedPages(ar->Kva, ar->Mdl);
        MmFreePagesFromMdl(ar->Mdl);
        ExFreePoolWithTag(ar->Mdl, 0);
        ar->Mdl = NULL;
    } else {
        MmFreeContiguousMemory(ar->Kva);
    }
    ar->Kva = NULL;
    ar->Dma = 0;
}

/*
 * M4: copy each task's stream (its fetched length) from the caller's buffer
 * into the core's arena, check the copy, and point the task at it. The
 * caller may keep writing its buffer; the NPU runs the copy. In->tasks is
 * rewritten in place. The core has no job (SUBMIT checked), so nothing is
 * reading the arena. JobLock and BoLock held, PASSIVE_LEVEL.
 */
static NTSTATUS
NpuCopyStreamsLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner,
    _In_ ULONG N,
    _Inout_ rknpu_submit_in *In,
    _Out_ ULONG *Key,
    _In_ BOOLEAN InArena,
    _Inout_ ULONGLONG *CopyTicks,
    _Inout_ ULONGLONG *CheckTicks
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    const NPU_ARENA *ar = &NpuOwnerDom(Owner)->Arena[N];
    /*
     * M8: check a cached copy only the driver can see, then write it to the
     * arena in one go. The arena is write-combined (Normal non-cacheable),
     * so checking it in place read every entry from DRAM, and the CBUF key
     * read them all again. Either way what runs is what was checked: nothing
     * outside the driver can write the shadow or the arena.
     */
    PUCHAR work = (!InArena && core->ArenaShadow) ? core->ArenaShadow : ar->Kva;
    BO_LOOKUP l;
    ULONG i, at = 0;
    LARGE_INTEGER t0, t1, t2;
    NTSTATUS status;

    l.Ctx = Ctx;
    l.Owner = Owner;
    l.Last = NULL;
    *Key = RKNPU_RC_CBUF_ANY;
    for (i = 0; i < In->task_count; i++) {
        rknpu_task *t = &In->tasks[i];
        ULONG fetched = ((t->regcmd_count + 1) / 2) * 2, bytes = fetched * 8;
        PNPU_BO bo = BoFindRangeLocked(Ctx, Owner, t->regcmd, bytes);

        if (!bo)
            return STATUS_INVALID_PARAMETER;
        if (bytes > RKNPU_COPY_ARENA_BYTES - at)
            return STATUS_INVALID_BUFFER_SIZE;
        t0 = KeQueryPerformanceCounter(NULL);
        /* at stays a multiple of 16 (fetched is even), as the PC wants */
        if (work == ar->Kva || !bo->Cached)
            NpuDevCopy(work + at, (PUCHAR)bo->Kva + (t->regcmd - bo->Dma), bytes, work != ar->Kva);
        else
            RtlCopyMemory(work + at, (PUCHAR)bo->Kva + (t->regcmd - bo->Dma), bytes);
        t1 = KeQueryPerformanceCounter(NULL);
        status = NpuCheckEntriesLocked(Ctx, &l, (const ULONGLONG *)(work + at), fetched,
                                       t->regcmd, N);
        if (!NT_SUCCESS(status))
            return status;
        /* the copy, which is what runs */
        *Key = rknpu_rc_cbuf_merge(*Key, rknpu_rc_cbuf_key((const unsigned long long *)(work + at), fetched),
                                   i == 0);
        t2 = KeQueryPerformanceCounter(NULL);
        *CopyTicks += (ULONGLONG)(t1.QuadPart - t0.QuadPart);
        *CheckTicks += (ULONGLONG)(t2.QuadPart - t1.QuadPart);
        t->regcmd = ar->Dma + at;
        at += bytes;
    }
    if (work != ar->Kva) {
        t0 = KeQueryPerformanceCounter(NULL);
        NpuDevCopy(ar->Kva, work, at, FALSE);
        t1 = KeQueryPerformanceCounter(NULL);
        *CopyTicks += (ULONGLONG)(t1.QuadPart - t0.QuadPart);
    }
    return STATUS_SUCCESS;
}

/*
 * User mappings end with the process that made them, or before. A duplicated
 * handle can keep a buffer alive past that process, so the driver cannot wait
 * for the buffer to go: every mapped buffer is on NpuMaps, and the process
 * notification unmaps what a process leaves behind, while its address space
 * is still there. The lock covers the list and the buffers' UserVa and
 * Process. It is taken after BoLock, never before it, and is the driver's,
 * not the device's: the notification knows no device.
 */
static FAST_MUTEX NpuMapLock;
static LIST_ENTRY NpuMaps;

/* NpuMapLock held; the caller drops the process reference afterwards. */
static PEPROCESS
BoUnmapLocked(
    _Inout_ PNPU_BO Bo
    )
{
    PEPROCESS p = Bo->Process;
    PVOID va = Bo->UserVa;
    KAPC_STATE apc;

    if (!va || !p)
        return NULL;
    RemoveEntryList(&Bo->MapLink);
    Bo->UserVa = NULL;
    Bo->Process = NULL;
    if (p == PsGetCurrentProcess()) {
        MmUnmapLockedPages(va, Bo->Mdl);
    } else {
        /* its notification has not run yet, and cannot while this holds the
         * lock: the address space stands */
        KeStackAttachProcess(p, &apc);
        MmUnmapLockedPages(va, Bo->Mdl);
        KeUnstackDetachProcess(&apc);
    }
    return p;
}

/* The buffer has no user mapping any more. PASSIVE_LEVEL, any process. */
static VOID
BoUnmap(
    _Inout_ PNPU_BO Bo
    )
{
    PEPROCESS p;

    ExAcquireFastMutex(&NpuMapLock);
    p = BoUnmapLocked(Bo);
    ExReleaseFastMutex(&NpuMapLock);
    if (p)
        ObDereferenceObject(p);
}

static VOID
NpuProcessNotify(
    _In_ HANDLE ParentId,
    _In_ HANDLE ProcessId,
    _In_ BOOLEAN Create
    )
{
    PLIST_ENTRY e, next;
    PEPROCESS p;

    UNREFERENCED_PARAMETER(ParentId);
    UNREFERENCED_PARAMETER(ProcessId);
    if (Create)
        return;
    /* the process's last thread is here, in its context */
    ExAcquireFastMutex(&NpuMapLock);
    for (e = NpuMaps.Flink; e != &NpuMaps; e = next) {
        PNPU_BO bo = CONTAINING_RECORD(e, NPU_BO, MapLink);

        next = e->Flink;
        if (bo->Process != PsGetCurrentProcess())
            continue;
        p = BoUnmapLocked(bo);
        if (p)
            ObDereferenceObject(p);
    }
    ExReleaseFastMutex(&NpuMapLock);
}

NTSTATUS
NpuMapNotifyStart(
    VOID
    )
{
    ExInitializeFastMutex(&NpuMapLock);
    InitializeListHead(&NpuMaps);
    return PsSetCreateProcessNotifyRoutine(NpuProcessNotify, FALSE);
}

VOID
NpuMapNotifyStop(
    VOID
    )
{
    (VOID)PsSetCreateProcessNotifyRoutine(NpuProcessNotify, TRUE);
}

/*
 * Take a buffer out of every lookup: the list, the handle hash, the counts
 * and (M6) the NPU address space, so nothing can reach it any more. No job
 * of its owner may be running. BoLock held.
 */
static VOID
BoReleaseLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_BO Bo
    )
{
    RemoveEntryList(&Bo->Link);
    RemoveEntryList(&Bo->HashLink);
    InitializeListHead(&Bo->HashLink);
    Ctx->BoCount--;
    Ctx->BoBytes -= Bo->Size;
    if (Bo->IovaMapped) {
        NpuMmuUnmapLocked(Ctx, Bo->Dom, Bo->Dma, Bo->Size);
        Bo->IovaMapped = FALSE;
    }
}

/* Released already (or never entered). PASSIVE_LEVEL. */
static VOID
BoDestroy(
    _In_ PNPU_BO Bo
    )
{
    BoUnmap(Bo);
    if (Bo->PagesMdl) {
        /* M6: MmAllocatePagesForMdlEx pages, mapped once into the kernel */
        if (Bo->Kva)
            MmUnmapLockedPages(Bo->Kva, Bo->Mdl);
        MmFreePagesFromMdl(Bo->Mdl);
        ExFreePoolWithTag(Bo->Mdl, 0);
    } else {
        if (Bo->Mdl)
            IoFreeMdl(Bo->Mdl);
        if (Bo->Kva)
            MmFreeContiguousMemory(Bo->Kva);
    }
    ExFreePoolWithTag(Bo, RKNPU_POOL_TAG);
}

static VOID
NpuBoUnreserve(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ SIZE_T Size
    )
{
    NpuLockAcquire(Ctx->BoLock);
    Ctx->BoBytes -= Size;
    NpuLockRelease(Ctx->BoLock);
}

static NTSTATUS
NpuBoCreate(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_create_bo *io, req;
    PHYSICAL_ADDRESS low, high, skip;
    PNPU_BO bo;
    SIZE_T size;
    NTSTATUS status;
    MEMORY_CACHING_TYPE ct;

    status = NpuReqIn(Request, sizeof(*io), (PVOID *)&io, NULL);
    if (!NT_SUCCESS(status))
        return status;
    req = *io;
    status = NpuReqOut(Request, sizeof(*io), (PVOID *)&io, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (req.flags != 0 || req.size == 0 || req.size > Ctx->BoMaxSize)
        return STATUS_INVALID_PARAMETER;
    size = ((SIZE_T)req.size + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);

    /* reserved now, so two callers cannot both pass the check */
    NpuLockAcquire(Ctx->BoLock);
    if (Ctx->BoBytes + size > Ctx->BoMaxTotal) {
        NpuLockRelease(Ctx->BoLock);
        return STATUS_QUOTA_EXCEEDED;
    }
    Ctx->BoBytes += size;
    NpuLockRelease(Ctx->BoLock);

    bo = (PNPU_BO)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*bo), RKNPU_POOL_TAG);
    if (!bo) {
        NpuBoUnreserve(Ctx, size);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InitializeListHead(&bo->HashLink);
    bo->Size = size;
    bo->Cached = Ctx->CachedBos;
    ct = bo->Cached ? MmCached : MmWriteCombined;
    low.QuadPart = 0;
    skip.QuadPart = 0;
    if (Ctx->Mmu.On) {
        /* M6: any pages below 2^40 (the v2 entries' reach), zeroed by Mm */
        high.QuadPart = 0xFFFFFFFFFFll;
        bo->Mdl = MmAllocatePagesForMdlEx(low, high, skip, size, ct, MM_ALLOCATE_FULLY_REQUIRED);
        if (!bo->Mdl) {
            ExFreePoolWithTag(bo, RKNPU_POOL_TAG);
            NpuBoUnreserve(Ctx, size);
            RKNPU_LOG("CREATE_BO: no %Iu bytes of pages", size);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        bo->PagesMdl = TRUE;
        bo->Kva = MmMapLockedPagesSpecifyCache(bo->Mdl, KernelMode, ct, NULL, FALSE,
                                               NormalPagePriority | MdlMappingNoExecute);
        if (!bo->Kva) {
            BoDestroy(bo);
            NpuBoUnreserve(Ctx, size);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        high.QuadPart = 0xFFFFFFFF;
        bo->Kva = MmAllocateContiguousNodeMemory(size, low, high, skip,
                                                 PAGE_READWRITE | (bo->Cached ? 0 : PAGE_WRITECOMBINE),
                                                 MM_ANY_NODE_OK);
        if (!bo->Kva) {
            ExFreePoolWithTag(bo, RKNPU_POOL_TAG);
            NpuBoUnreserve(Ctx, size);
            RKNPU_LOG("CREATE_BO: no contiguous %Iu bytes below 4 GiB", size);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (bo->Cached)
            RtlZeroMemory(bo->Kva, size);
        else
            NpuDevZero(bo->Kva, size);
        bo->Pa = MmGetPhysicalAddress(bo->Kva);
        if (bo->Pa.QuadPart == 0 || (ULONGLONG)bo->Pa.QuadPart + size > FOURGIB) {
            /* cannot happen with high = 4 GiB - 1; a stream address is 32 bits */
            RKNPU_LOG("CREATE_BO: got PA 0x%llx + 0x%Ix, not usable", bo->Pa.QuadPart, size);
            BoDestroy(bo);
            NpuBoUnreserve(Ctx, size);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        bo->Dma = (ULONG)bo->Pa.QuadPart;
    }
    /* the zeros, and nothing dirty, in memory before the NPU or another
     * mapping sees the pages (a dirty line evicted later would land on
     * what the NPU wrote) */
    BoCleanInvalidate(bo, 0, size);
    bo->Owner = NpuReqOwner(Request);

    NpuLockAcquire(Ctx->BoLock);
    /* another thread's request can outlive the last handle: a buffer entered
     * after the cleanup would never go, and a later handle at the same
     * address would own it */
    if (NpuOwnerIsClosed(bo->Owner)) {
        Ctx->BoBytes -= size;
        NpuLockRelease(Ctx->BoLock);
        BoDestroy(bo);
        return STATUS_FILE_CLOSED;
    }
    if (Ctx->Mmu.On) {
        bo->Dom = NpuOwnerDom(bo->Owner);
        status = NpuMmuMapLocked(Ctx, bo->Dom, bo->Mdl, size, TRUE, bo, &bo->Dma);
        if (!NT_SUCCESS(status)) {
            Ctx->BoBytes -= size;
            NpuLockRelease(Ctx->BoLock);
            RKNPU_LOG("CREATE_BO: no NPU address space for %Iu bytes (0x%08x)", size, status);
            BoDestroy(bo);
            return status;
        }
        bo->IovaMapped = TRUE;
    }
    do {
        bo->Handle = ++Ctx->NextHandle;
    } while (bo->Handle == 0);
    InsertTailList(&Ctx->Bos, &bo->Link);
    InsertTailList(&Ctx->BoHash[bo->Handle % RKNPU_BO_HASH], &bo->HashLink);
    Ctx->BoCount++;
    NpuLockRelease(Ctx->BoLock);

    NpuCrumb(Ctx, RKNPU_CRUMB_BO_CREATE, 0, 0, (ULONG)size, bo->Dma);
    io->size = (unsigned int)size;
    io->flags = bo->Cached ? RKNPU_BO_CACHED : 0;
    io->handle = bo->Handle;
    io->dma_address = bo->Dma;
    *Info = sizeof(*io);
    return STATUS_SUCCESS;
}

/* Caller context: the mapping goes into the calling process. */
static NTSTATUS
NpuBoMap(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_map_bo *io;
    ULONG handle;
    PNPU_BO bo;
    PVOID va = NULL;
    NTSTATUS status;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*io), (PVOID *)&io, NULL);
    if (!NT_SUCCESS(status))
        return status;
    handle = io->handle;
    status = NpuReqOut(Request, sizeof(*io), (PVOID *)&io, NULL);
    if (!NT_SUCCESS(status))
        return status;

    NpuLockAcquire(Ctx->BoLock);
    bo = BoFindLocked(Ctx, handle, NpuReqOwner(Request));
    if (!bo) {
        status = STATUS_INVALID_HANDLE;
    } else if (bo->UserVa) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else if (OwnerUncopiedJobActive(Ctx, bo->Owner)) {
        /* an M3 job's stream could be rewritten after SUBMIT checked it */
        status = STATUS_DEVICE_BUSY;
    } else {
        if (!bo->Mdl) {
            bo->Mdl = IoAllocateMdl(bo->Kva, (ULONG)bo->Size, FALSE, FALSE, NULL);
            if (bo->Mdl)
                MmBuildMdlForNonPagedPool(bo->Mdl);
        }
        if (bo->Mdl) {
            /* the same attributes as the kernel's mapping of the pages */
            __try {
                va = MmMapLockedPagesSpecifyCache(bo->Mdl, UserMode, bo->Cached ? MmCached : MmWriteCombined,
                                                  NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                va = NULL;
            }
        }
        if (va) {
            ObReferenceObject(PsGetCurrentProcess());
            ExAcquireFastMutex(&NpuMapLock);
            bo->UserVa = va;
            bo->Process = PsGetCurrentProcess();
            InsertTailList(&NpuMaps, &bo->MapLink);
            ExReleaseFastMutex(&NpuMapLock);
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    NpuLockRelease(Ctx->BoLock);
    if (!NT_SUCCESS(status))
        return status;

    NpuCrumb(Ctx, RKNPU_CRUMB_BO_MAP, 0, 0, handle, bo->Dma);
    io->handle = handle;
    io->reserved = 0;
    io->user_va = (unsigned long long)(ULONG_PTR)va;
    *Info = sizeof(*io);
    return STATUS_SUCCESS;
}

/* Caller context. */
static NTSTATUS
NpuBoUnmap(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request
    )
{
    rknpu_bo_handle *in;
    PNPU_BO bo;
    NTSTATUS status;

    status = NpuReqIn(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status))
        return status;
    NpuLockAcquire(Ctx->BoLock);
    bo = BoFindLocked(Ctx, in->handle, NpuReqOwner(Request));
    if (!bo)
        status = STATUS_INVALID_HANDLE;
    else if (!bo->UserVa)
        status = STATUS_INVALID_DEVICE_STATE;
    else if (bo->Process != PsGetCurrentProcess())
        status = STATUS_ACCESS_DENIED;      /* mapped by another process */
    else
        BoUnmap(bo);
    NpuLockRelease(Ctx->BoLock);
    if (NT_SUCCESS(status))
        NpuCrumb(Ctx, RKNPU_CRUMB_BO_UNMAP, 0, 0, in->handle, 0);
    return status;
}

/* Caller context (it may unmap). Refused while a job of this handle runs: the
 * NPU may be reading it. Another handle's job can only reach its own buffers
 * through the registers SUBMIT checks (M4; M3 refused while any job ran). */
static NTSTATUS
NpuBoFree(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request
    )
{
    rknpu_bo_handle *in;
    PNPU_BO bo;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG handle;

    status = NpuReqIn(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status))
        return status;
    handle = in->handle;

    NpuLockAcquire(Ctx->JobLock);
    NpuLockAcquire(Ctx->BoLock);
    bo = BoFindLocked(Ctx, handle, NpuReqOwner(Request));
    if (!bo) {
        status = STATUS_INVALID_HANDLE;
    } else if (OwnerJobActive(Ctx, bo->Owner)) {
        status = STATUS_DEVICE_BUSY;
        bo = NULL;
    } else {
        BoReleaseLocked(Ctx, bo);
    }
    NpuLockRelease(Ctx->BoLock);
    NpuLockRelease(Ctx->JobLock);
    if (!bo)
        return status;
    BoDestroy(bo);
    NpuCrumb(Ctx, RKNPU_CRUMB_BO_FREE, 0, 0, handle, 0);
    return STATUS_SUCCESS;
}

/* WRITE_BO and READ_BO. The data buffer is the request's direct-I/O buffer. */
static NTSTATUS
NpuBoCopy(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _In_ BOOLEAN Write,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_bo_io *in, req;
    PVOID data;
    size_t dataLen = 0;
    PNPU_BO bo;
    NTSTATUS status;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status))
        return status;
    req = *in;
    if (req.length == 0 || req.length > RKNPU_BO_IO_MAX)
        return STATUS_INVALID_PARAMETER;
    status = NpuReqOut(Request, req.length, &data, &dataLen);
    if (!NT_SUCCESS(status))
        return status;

    NpuLockAcquire(Ctx->BoLock);
    bo = BoFindLocked(Ctx, req.handle, NpuReqOwner(Request));
    if (!bo) {
        status = STATUS_INVALID_HANDLE;
    } else if ((ULONGLONG)req.offset + req.length > bo->Size) {
        status = STATUS_INVALID_PARAMETER;
    } else if (Write && OwnerUncopiedJobActive(Ctx, bo->Owner)) {
        status = STATUS_DEVICE_BUSY;
    } else {
        /* M6: a cached buffer is made right for the other side here */
        if (Write) {
            if (bo->Cached)
                RtlCopyMemory((PUCHAR)bo->Kva + req.offset, data, req.length);
            else
                NpuDevCopy((PUCHAR)bo->Kva + req.offset, data, req.length, FALSE);
            BoClean(bo, req.offset, req.length);
        } else {
            BoCleanInvalidate(bo, req.offset, req.length);
            /* offset and length are the caller's: any alignment */
            if (bo->Cached)
                RtlCopyMemory(data, (PUCHAR)bo->Kva + req.offset, req.length);
            else
                NpuDevCopy(data, (PUCHAR)bo->Kva + req.offset, req.length, TRUE);
        }
        *Info = Write ? 0 : req.length;
    }
    NpuLockRelease(Ctx->BoLock);
    return status;
}

/*
 * M6: PREP_BO (Prep) and FINI_BO, rocket's DRM_ROCKET_PREP_BO and
 * DRM_ROCKET_FINI_BO without the fence wait (the caller has waited). FINI
 * cleans the range so the NPU reads what the CPU wrote; PREP cleans and
 * invalidates it so the CPU reads what the NPU wrote. A write-combined
 * buffer needs neither. Holding BoLock keeps the buffer from being freed
 * under the maintenance; at the 14 GB/s charsiu measures for it, a typical
 * activation buffer takes a few microseconds.
 */
static NTSTATUS
NpuBoSync(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _In_ BOOLEAN Prep
    )
{
    rknpu_bo_sync *in, req;
    PNPU_BO bo;
    SIZE_T len;
    NTSTATUS status;

    status = NpuReqIn(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status))
        return status;
    req = *in;
    if (req.flags != 0)
        return STATUS_INVALID_PARAMETER;

    NpuLockAcquire(Ctx->BoLock);
    bo = BoFindLocked(Ctx, req.handle, NpuReqOwner(Request));
    if (!bo) {
        status = STATUS_INVALID_HANDLE;
    } else if (req.offset > bo->Size || (ULONGLONG)req.offset + req.length > bo->Size) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        len = req.length ? req.length : bo->Size - req.offset;
        if (Prep)
            BoCleanInvalidate(bo, req.offset, len);
        else
            BoClean(bo, req.offset, len);
    }
    NpuLockRelease(Ctx->BoLock);
    return status;
}

/* ------------------------------------------------------ submit, wait */

/*
 * M4: the core's last job is finished and about to be replaced; keep what
 * its WAIT would have said. JobLock held.
 */
static VOID
NpuRecordLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    const CORE_JOB *j = &Ctx->Core[N].Job;
    JOB_RECORD *r;

    if (j->Seq == 0 || j->Owner == NULL)
        return;
    r = &Ctx->History[Ctx->HistoryAt++ % RKNPU_JOB_HISTORY];
    r->Seq = j->Seq;
    r->Owner = j->Owner;
    r->Core = N;
    r->Result = j->Result;
    r->RawStatus = j->RawStatus;
    r->TaskStatus = j->TaskStatus;
    r->TasksDone = j->TasksDone;
    r->TaskCount = j->TaskCount;
    r->IsrCount = j->IsrCount;
    r->HwUs = QpcToUs(Ctx, j->T1.QuadPart - j->T0.QuadPart);
    r->FaultAddr = j->FaultAddr;
    r->FaultStatus = j->FaultStatus;
}

/* M8: the time since the last stamp goes to phase P (NpuSubmit's locals) */
#define SUBMIT_STAMP(P)                                         \
    do {                                                        \
        LONGLONG now_ = KeQueryPerformanceCounter(NULL).QuadPart; \
        ph[(P)] += (ULONGLONG)(now_ - last);                    \
        last = now_;                                            \
    } while (0)

static NTSTATUS
NpuSubmitBuf(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER fo,
    _In_ rknpu_submit_in *pin,
    _In_ size_t inLen,
    _Out_ rknpu_submit_out *out,
    _In_ size_t outLen,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_submit_in in;     /* METHOD_BUFFERED: in and out share one buffer */
    CORE_STATE *core;
    CORE_JOB *j;
    ULONG n, i, base, key = RKNPU_RC_CBUF_ANY, k;
    ULONGLONG seq;
    BOOLEAN copy;
    NTSTATUS status;
    CORE_STATE *other;
    /* M7: the buffers to FINI_BO first, and the driver's own time */
    ULONG clean[RKNPU_M7_MAX_CLEAN], nclean = 0;
    LARGE_INTEGER tIn = KeQueryPerformanceCounter(NULL), tOut;
    /* M8: the phases (rknpu_ioctl.h, RKNPU_SP_*), in QPC ticks */
    ULONGLONG ph[RKNPU_SUBMIT_PHASES];
    LONGLONG last = tIn.QuadPart;
    BOOLEAN m7path;

    *Info = 0;
    RtlCopyMemory(&in, pin, sizeof(in));
    if (in.flags & RKNPU_SUBMIT_CLEAN) {
        const rknpu_submit_m7_in *m7 = (const rknpu_submit_m7_in *)pin;

        if (inLen < sizeof(*m7) || m7->clean_count > RKNPU_M7_MAX_CLEAN)
            return STATUS_INVALID_PARAMETER;
        nclean = m7->clean_count;
        RtlCopyMemory(clean, m7->clean, nclean * sizeof(clean[0]));
    }
    if (in.core >= NpuCores(Ctx) || in.task_count == 0 || in.task_count > RKNPU_MAX_TASKS ||
        (in.flags & ~(RKNPU_SUBMIT_NO_CRUMBS | RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_CLEAN | RKNPU_SUBMIT_M7_PATH)))
        return STATUS_INVALID_PARAMETER;
    if (!rknpu_submit_copy_ok(in.flags, NpuOwnerIsAdmin(fo)))
        return STATUS_ACCESS_DENIED;
    m7path = (in.flags & RKNPU_SUBMIT_M7_PATH) ? TRUE : FALSE;
    RtlZeroMemory(ph, sizeof(ph));
    copy = (in.flags & RKNPU_SUBMIT_COPY) ? TRUE : FALSE;
    for (i = 0; i < in.task_count; i++)
        if ((in.tasks[i].regcmd & 0xF) || in.tasks[i].regcmd_count == 0 ||
            in.tasks[i].regcmd_count > RKNPU_MAX_REGCMD)
            return STATUS_INVALID_PARAMETER;

    n = in.core;
    core = &Ctx->Core[n];
    j = &core->Job;
    base = NpuCoreBase(Ctx, n);

    NpuLockAcquire(Ctx->JobLock);
    SUBMIT_STAMP(RKNPU_SP_ENTRY);
    if (NpuOwnerIsClosed(fo)) {
        status = STATUS_FILE_CLOSED;
        goto out_job;
    }
    if (!Ctx->InterruptsConnected || !(m7path ? NpuSafeToRead(Ctx) : NpuSafeToReadFast(Ctx))) {
        status = STATUS_DEVICE_NOT_READY;
        goto out_job;
    }
    SUBMIT_STAMP(RKNPU_SP_SAFE);
    NpuJobExpire(Ctx, n);
    if (JobActive(j) || NpuRd(Ctx, base + PC_OPERATION_ENABLE) != 0) {
        status = STATUS_DEVICE_BUSY;
        goto out_job;
    }
    /* The last job failed or was cut off, and its WAIT, which resets the
     * core, has not come: its program was killed, or does not care, or the
     * device was off meanwhile. No other job starts on what it left, so the
     * reset has to work. */
    if (core->Unclean) {
        ULONG ret = 0, ver = 0;

        status = NpuResetCore(Ctx, n, j->Seq, &ret, &ver);
        if (core->Unclean) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out_job;
        }
        j->FaultReset = TRUE;
    }
    /* bypass mode: paging must be off, or every address would be translated
     * through tables nobody set up (M6 turns it on in the BoLock section) */
    for (i = 0; !Ctx->Mmu.On && i < NpuMmuCount(Ctx, n); i++) {
        if (NpuRd(Ctx, NpuMmuBase(Ctx, n, i) + RK_MMU_STATUS) & RK_MMU_STATUS_PAGING) {
            RKNPU_LOG("SUBMIT: core %u IOMMU %u has paging on; bypass mode runs with it off", n, i);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out_job;
        }
    }
    SUBMIT_STAMP(RKNPU_SP_IDLE);

    if (copy) {
        status = NpuArenaEnsure(Ctx, NpuOwnerDom(fo), n);
        if (!NT_SUCCESS(status))
            goto out_job;
    }

    NpuLockAcquire(Ctx->BoLock);
    SUBMIT_STAMP(RKNPU_SP_ARENA);
    /* M6: paging on with the driver's table; after a reset this turns it on again */
    if (Ctx->Mmu.On) {
        status = NpuMmuEnsureLocked(Ctx, n);
        /* the caller's directory; the core has no job (npudom.h) */
        if (NT_SUCCESS(status) && !NpuMmuUse(Ctx, n, NpuOwnerDom(fo)))
            status = STATUS_IO_TIMEOUT;
        if (!NT_SUCCESS(status)) {
            RKNPU_LOG("SUBMIT: core %u IOMMU could not be turned on: 0x%08x", n, status);
            NpuCrumb(Ctx, RKNPU_CRUMB_IOMMU, 0, n, (ULONG)status,
                     NpuRd(Ctx, NpuMmuBase(Ctx, n, 0) + RK_MMU_STATUS) << 16 |
                     (NpuMmuCount(Ctx, n) > 1 ? NpuRd(Ctx, NpuMmuBase(Ctx, n, 1) + RK_MMU_STATUS) & 0xFFFF : 0));
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out_bo;
        }
    }
    SUBMIT_STAMP(RKNPU_SP_MMU);
    /*
     * M7: FINI_BO of what the caller deferred to this SUBMIT (the device's
     * inputs, and outputs it has finished reading), before the core can
     * read any of it. All or nothing: a handle that is not the caller's
     * fails the SUBMIT and the core is not started.
     */
    for (i = 0; i < nclean; i++) {
        PNPU_BO cb = BoFindLocked(Ctx, clean[i], fo);

        if (!cb) {
            status = STATUS_INVALID_HANDLE;
            goto out_bo;
        }
        BoClean(cb, 0, cb->Size);
    }
    SUBMIT_STAMP(RKNPU_SP_CLEAN);
    /* Every stream inside one of the caller's buffers, and within the rules:
     * M4 checks the copies it will run, M3 the streams in place. */
    if (copy) {
        status = NpuCopyStreamsLocked(Ctx, fo, n, &in, &key, m7path,
                                      &ph[RKNPU_SP_COPY], &ph[RKNPU_SP_CHECK]);
        if (!NT_SUCCESS(status))
            goto out_bo;
        /* the copy and check stamps are in ph already; restart the clock */
        last = KeQueryPerformanceCounter(NULL).QuadPart;
    } else {
        for (i = 0; i < in.task_count; i++) {
            status = NpuCheckStreamLocked(Ctx, fo, &in.tasks[i], n, &k);
            if (!NT_SUCCESS(status))
                goto out_bo;
            key = rknpu_rc_cbuf_merge(key, k, i == 0);
        }
        SUBMIT_STAMP(RKNPU_SP_CHECK);
    }

    /*
     * M6: the shared CBUF (rknpu_regcmd.h). A job whose CBUF window the other
     * core's running job also uses would corrupt both, silently, so it waits
     * for that job here (charsiu's two devices use two windows and never
     * wait). Neither lock the other job needs to finish is held: the ISR and
     * the DPC take none, and nothing can start a job on either core while
     * this holds JobLock. The streams are already in this core's arena or,
     * without the copy flag, frozen (their handle is the one waiting here).
     */
    other = Ctx->Soc->Rules->shared_cbuf ? &Ctx->Core[n ^ 1] : NULL;     /* RK3588: a CBUF a core */
    if (other && JobActive(&other->Job) && rknpu_rc_cbuf_collide(key, other->Job.CbufKey)) {
        NpuLockRelease(Ctx->BoLock);
        InterlockedIncrement(&core->CbufWaits);
        if (!NpuJobWait(other, RKNPU_WAIT_MAX_MS))
            NpuJobExpire(Ctx, n ^ 1);
        NpuLockAcquire(Ctx->BoLock);
        if (JobActive(&other->Job)) {
            RKNPU_LOG("SUBMIT: core %u waited %u ms for core %u's job on the same CBUF window 0x%08x",
                      n, RKNPU_WAIT_MAX_MS, n ^ 1, key);
            status = STATUS_DEVICE_BUSY;
            goto out_bo;
        }
    }
    SUBMIT_STAMP(RKNPU_SP_CBUF);

    NpuRecordLocked(Ctx, n);
    seq = ++Ctx->NextSeq;
    RtlZeroMemory(j, sizeof(*j));
    j->Seq = seq;
    j->Owner = fo;
    j->TaskCount = in.task_count;
    j->NoCrumbs = (in.flags & RKNPU_SUBMIT_NO_CRUMBS) ? TRUE : FALSE;
    j->Copied = copy;
    j->CbufKey = key;
    RtlCopyMemory(j->Tasks, in.tasks, in.task_count * sizeof(rknpu_task));
    KeClearEvent(&core->Done);
    InterlockedIncrement(&core->JobsSubmitted);

    /* On disk before the hardware starts: if this hangs the board, it says so. */
    if (!(in.flags & RKNPU_SUBMIT_NO_CRUMBS))
        NpuCrumb(Ctx, RKNPU_CRUMB_SUBMIT, seq, n, in.tasks[0].regcmd, in.tasks[0].regcmd_count);

    /* Everything the CPU wrote to the buffers (write-combined) is in memory
     * before OPERATION_ENABLE: rocket's writel() has the same barrier. */
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif
    SUBMIT_STAMP(RKNPU_SP_BOOK);

    NpuClkBusy(Ctx);
    NpuIntLock(core);
    j->InFlight = TRUE;
    j->T0 = KeQueryPerformanceCounter(NULL);
    NpuPerfJobStartLocked(Ctx, n, tIn.QuadPart);
    NpuHwSubmit(Ctx, n);
    NpuIntUnlock(core);

    tOut = KeQueryPerformanceCounter(NULL);
    ph[RKNPU_SP_START] += (ULONGLONG)(tOut.QuadPart - last);
    ph[RKNPU_SP_TOTAL] = (ULONGLONG)(tOut.QuadPart - tIn.QuadPart);
    /* M8: the sums for SUBMIT_STATS (JobLock held) */
    core->SubmitCount++;
    for (i = 0; i < RKNPU_SUBMIT_PHASES; i++)
        core->SubmitTicks[i] += ph[i];
    /* METHOD_BUFFERED: the output overwrites the input, which is copied */
    if (outLen >= sizeof(rknpu_submit_m8_out)) {
        rknpu_submit_m8_out *o8 = (rknpu_submit_m8_out *)out;

        RtlZeroMemory(o8, sizeof(*o8));
        for (i = 0; i < RKNPU_SUBMIT_PHASES; i++)
            o8->phase_ns[i] = QpcToNs(Ctx, ph[i]);
        *Info = sizeof(*o8);
    } else {
        RtlZeroMemory(out, sizeof(*out));
        *Info = sizeof(*out);
    }
    out->seqno = seq;
    out->core = n;
    out->drv_us = QpcToUs(Ctx, tOut.QuadPart - tIn.QuadPart);
    status = STATUS_SUCCESS;
out_bo:
    NpuLockRelease(Ctx->BoLock);
out_job:
    NpuLockRelease(Ctx->JobLock);
    return status;
}

/*
 * M8: SUBMIT_STATS, the per-core sums of NpuSubmit's phases (rknpu_ioctl.h),
 * and with RKNPU_STATS_RESET zeroed after the read, so a benchmark can take
 * its own window. Reads and writes nothing but the counters.
 */
static NTSTATUS
NpuSubmitStats(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_submit_stats_in *pin;
    rknpu_submit_stats *o;
    ULONG flags = 0, n, p;
    NTSTATUS status;

    *Info = 0;
    if (NT_SUCCESS(NpuReqIn(Request, sizeof(*pin), (PVOID *)&pin, NULL)))
        flags = pin->flags;
    if (flags & ~RKNPU_STATS_RESET)
        return STATUS_INVALID_PARAMETER;
    status = NpuReqOut(Request, sizeof(*o), (PVOID *)&o, NULL);
    if (!NT_SUCCESS(status))
        return status;
    RtlZeroMemory(o, sizeof(*o));
    o->version = RKNPU_M8_VERSION;
    o->phases = RKNPU_SUBMIT_PHASES;
    NpuLockAcquire(Ctx->JobLock);
    for (n = 0; n < NpuCores(Ctx); n++) {
        CORE_STATE *core = &Ctx->Core[n];

        o->core[n].submits = core->SubmitCount;
        for (p = 0; p < RKNPU_SUBMIT_PHASES; p++)
            o->core[n].phase_ns[p] = QpcToNs64(Ctx, core->SubmitTicks[p]);
        if (flags & RKNPU_STATS_RESET) {
            core->SubmitCount = 0;
            RtlZeroMemory(core->SubmitTicks, sizeof(core->SubmitTicks));
        }
    }
    NpuLockRelease(Ctx->JobLock);
    *Info = sizeof(*o);
    return STATUS_SUCCESS;
}

static NTSTATUS
NpuWaitBuf(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER fo,
    _In_ rknpu_wait_in *pin,
    _In_ size_t inLen,
    _Out_ rknpu_wait_out *out,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_wait_in in;
    ULONG n, ms, prepHandle = 0;
    LARGE_INTEGER woke;
    BOOLEAN slept = FALSE, spun = FALSE, spunEnd = FALSE;
    *Info = 0;
    woke.QuadPart = 0;
    in = *pin;
    if (in.flags & ~(RKNPU_WAIT_POLL | RKNPU_WAIT_PREP | RKNPU_WAIT_LEAN))
        return STATUS_INVALID_PARAMETER;
    /* M7: the handle to PREP follows the M6 struct */
    if (in.flags & RKNPU_WAIT_PREP) {
        if (inLen < sizeof(rknpu_wait_m7_in) || (in.flags & RKNPU_WAIT_POLL))
            return STATUS_INVALID_PARAMETER;
        prepHandle = ((const rknpu_wait_m7_in *)pin)->prep_handle;
    }
    ms = in.timeout_ms ? in.timeout_ms : RKNPU_WAIT_DEFAULT_MS;
    if (ms > RKNPU_WAIT_MAX_MS)
        ms = RKNPU_WAIT_MAX_MS;

    /*
     * M6: wait with no lock held, so the other core's SUBMIT and WAIT go on
     * meanwhile. The job stays the core's job until it finishes (SUBMIT
     * refuses a busy core), so while it is found active, Done belongs to it.
     * If another handle's job took the core between the completion and the
     * wait, the loop finds the sequence number gone and stops. Then JobLock
     * collects the result as before, and a job still running after the
     * whole timeout is stopped there (a zero-length wait).
     */
    if (!(in.flags & RKNPU_WAIT_POLL) && in.seqno != 0) {
        LARGE_INTEGER t0 = KeQueryPerformanceCounter(NULL), now, to;
        LONGLONG left;

        for (;;) {
            BOOLEAN active = FALSE;

            NpuLockAcquire(Ctx->JobLock);
            for (n = 0; n < NpuCores(Ctx); n++)
                if (Ctx->Core[n].Job.Seq == in.seqno && Ctx->Core[n].Job.Owner == fo)
                    break;
            if (n < NpuCores(Ctx)) {
                /* as in NpuJobWait: the last job's Done may come late */
                KeResetEvent(&Ctx->Core[n].Done);
                KeMemoryBarrier();
                active = JobActive(&Ctx->Core[n].Job);
            }
            NpuLockRelease(Ctx->JobLock);
            if (!active) {
                if (!woke.QuadPart)
                    woke = KeQueryPerformanceCounter(NULL);
                break;
            }
            now = KeQueryPerformanceCounter(NULL);
            left = (LONGLONG)ms * 1000 - (LONGLONG)QpcToUs(Ctx, now.QuadPart - t0.QuadPart);
            if (left <= 0)
                break;
            /* WaitSpinUs: once a WAIT, look before the sleep; the job found
             * over goes back to the look above, which decides (NpuJobSpin) */
            if (Ctx->WaitSpinUs && !spun) {
                spun = TRUE;
                if (NpuJobSpin(Ctx, n, in.seqno, left < (LONGLONG)Ctx->WaitSpinUs ? (ULONG)left : Ctx->WaitSpinUs)) {
                    spunEnd = TRUE;
                    continue;
                }
            }
            spunEnd = FALSE;        /* it sleeps after all */
            to.QuadPart = -10 * left;
            if (KeWaitForSingleObject(&Ctx->Core[n].Done, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT)
                break;
            /* M7: dpc_wake_us, the first time this thread runs after Done */
            woke = KeQueryPerformanceCounter(NULL);
            slept = TRUE;
        }
        now = KeQueryPerformanceCounter(NULL);
        left = (LONGLONG)ms * 1000 - (LONGLONG)QpcToUs(Ctx, now.QuadPart - t0.QuadPart);
        ms = left > 0 ? (ULONG)((left + 999) / 1000) : 0;
    }

    NpuLockAcquire(Ctx->JobLock);
    for (n = 0; n < NpuCores(Ctx); n++) {
        NpuCoreHold(Ctx, n);        /* the core found stays held to the end */
        if (in.seqno != 0 && Ctx->Core[n].Job.Seq == in.seqno && Ctx->Core[n].Job.Owner == fo)
            break;
        NpuCoreRelease(Ctx, n);
    }
    if (n == NpuCores(Ctx)) {
        ULONG h;

        RtlZeroMemory(out, sizeof(*out));
        out->seqno = in.seqno;
        out->result = RKNPU_JOB_UNKNOWN;
        /* M4: finished, and its core has run another handle's job since */
        for (h = 0; in.seqno != 0 && h < RKNPU_JOB_HISTORY; h++) {
            const JOB_RECORD *r = &Ctx->History[h];

            if (r->Seq == in.seqno && r->Owner == fo) {
                out->result = r->Result;
                out->core = r->Core;
                out->raw_status = r->RawStatus;
                out->task_status = r->TaskStatus;
                out->tasks_done = r->TasksDone;
                out->task_count = r->TaskCount;
                out->isr_count = r->IsrCount;
                out->hw_us = r->HwUs;
                out->fault_addr = r->FaultAddr;
                out->fault_status = r->FaultStatus;
                break;
            }
        }
    } else if ((in.flags & RKNPU_WAIT_POLL) && JobActive(&Ctx->Core[n].Job)) {
        /* M4: still running; stop nothing */
        RtlZeroMemory(out, sizeof(*out));
        out->seqno = in.seqno;
        out->core = n;
        out->result = RKNPU_JOB_RUNNING;
        out->task_count = Ctx->Core[n].Job.TaskCount;
        out->tasks_done = Ctx->Core[n].Job.TasksDone;
    } else {
        const CORE_JOB *j = &Ctx->Core[n].Job;

        /* crumbs follow the submit's choice; a timeout always leaves them */
        NpuJobFinish(Ctx, n, ms, !j->NoCrumbs, (in.flags & RKNPU_WAIT_LEAN) ? TRUE : FALSE, out);
        if (woke.QuadPart && j->T2.QuadPart && woke.QuadPart > j->T2.QuadPart) {
            out->dpc_wake_us = QpcToUs(Ctx, woke.QuadPart - j->T2.QuadPart);
            if (slept)
                out->m7_flags |= RKNPU_WAIT_OUT_SLEPT;
        }
        /* the spin saw the end, and the job did end (not stopped at the timeout) */
        if (spunEnd && !slept && out->result != RKNPU_JOB_TIMEOUT) {
            out->m7_flags |= RKNPU_WAIT_OUT_SPUN;
            InterlockedIncrement(&Ctx->Core[n].WaitsSpun);
        }
    }
    if (n < NpuCores(Ctx))
        NpuCoreRelease(Ctx, n);
    NpuLockRelease(Ctx->JobLock);

    /*
     * M7, RKNPU_WAIT_PREP: PREP_BO (NpuBoSync) on the caller's buffer, now
     * that the job is no longer running. A job found only in the history
     * finished too, so its output is just as ready. A handle that is not
     * the caller's fails the WAIT after the job's result is written.
     */
    if ((in.flags & RKNPU_WAIT_PREP) && out->result != RKNPU_JOB_RUNNING) {
        PNPU_BO bo;

        NpuLockAcquire(Ctx->BoLock);
        bo = BoFindLocked(Ctx, prepHandle, fo);
        if (bo)
            BoCleanInvalidate(bo, 0, bo->Size);
        NpuLockRelease(Ctx->BoLock);
        if (!bo)
            return STATUS_INVALID_HANDLE;
        out->m7_flags |= RKNPU_WAIT_OUT_PREPPED;
    }
    *Info = sizeof(*out);
    return STATUS_SUCCESS;
}

static NTSTATUS
NpuSubmit(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_submit_in *pin;
    rknpu_submit_out *out;
    size_t inLen = 0, outLen = 0;
    NTSTATUS status;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*pin), (PVOID *)&pin, &inLen);
    if (!NT_SUCCESS(status))
        return status;
    status = NpuReqOut(Request, sizeof(*out), (PVOID *)&out, &outLen);
    if (!NT_SUCCESS(status))
        return status;
    return NpuSubmitBuf(Ctx, NpuReqOwner(Request), pin, inLen, out, outLen, Info);
}

static NTSTATUS
NpuWait(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_wait_in *pin;
    rknpu_wait_out *out;
    size_t inLen = 0;
    NTSTATUS status;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*pin), (PVOID *)&pin, &inLen);
    if (!NT_SUCCESS(status))
        return status;
    status = NpuReqOut(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status))
        return status;
    return NpuWaitBuf(Ctx, NpuReqOwner(Request), pin, inLen, out, Info);
}

/*
 * ROUND: the jobs of one round (one a core) in one request, and with
 * RKNPU_ROUND_WAIT their WAITs too. Each job goes through SUBMIT's own code
 * and checks, in order; the first one refused ends the list, and the jobs
 * before it run and are waited for as if it had not been there. The results
 * are kept here and copied out last: METHOD_BUFFERED, the output lies over
 * the input. Nothing calls this unless a program asks for it.
 */
static NTSTATUS
NpuRound(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_round_in *pin;
    rknpu_round_out *out;
    rknpu_round_job *job;
    rknpu_round_res res[RKNPU_ROUND_MAX];
    NPU_OWNER fo = NpuReqOwner(Request);
    size_t inLen = 0;
    ULONG i, n, flags, sent = 0;
    ULONG_PTR info;
    NTSTATUS status;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*pin), (PVOID *)&pin, &inLen);
    if (!NT_SUCCESS(status))
        return status;
    n = pin->count;
    flags = pin->flags;
    if (n == 0 || n > RKNPU_ROUND_MAX || (flags & ~RKNPU_ROUND_WAIT) ||
        inLen < sizeof(*pin) + (size_t)n * sizeof(*job))
        return STATUS_INVALID_PARAMETER;
    status = NpuReqOut(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status))
        return status;
    RtlZeroMemory(res, sizeof(res));
    job = (rknpu_round_job *)(pin + 1);
    for (i = 0; i < n; i++) {
        res[i].submit_status = (unsigned int)NpuSubmitBuf(Ctx, fo, &job[i].submit.base, sizeof(job[i].submit),
                                                          &res[i].submit, sizeof(res[i].submit), &info);
        if (!NT_SUCCESS((NTSTATUS)res[i].submit_status))
            break;
        sent++;
    }
    for (i = 0; i < sent && (flags & RKNPU_ROUND_WAIT); i++) {
        rknpu_wait_m7_in w = job[i].wait;

        w.base.seqno = res[i].submit.seqno;
        res[i].wait_status = (unsigned int)NpuWaitBuf(Ctx, fo, &w.base, sizeof(w), &res[i].wait, &info);
    }
    out->count = sent;
    out->reserved = 0;
    RtlCopyMemory(out->res, res, sizeof(res));
    *Info = sizeof(*out);
    return STATUS_SUCCESS;
}

static NTSTATUS
NpuReset(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _Out_ ULONG_PTR *Info
    )
{
    rknpu_reset_in *pin;
    rknpu_reset_out *out;
    ULONG n, i, ret = 0, ver = 0;
    NTSTATUS status, rs;

    *Info = 0;
    status = NpuReqIn(Request, sizeof(*pin), (PVOID *)&pin, NULL);
    if (!NT_SUCCESS(status))
        return status;
    n = pin->core;
    status = NpuReqOut(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (n >= NpuCores(Ctx))
        return STATUS_INVALID_PARAMETER;

    NpuLockAcquire(Ctx->JobLock);
    NpuCoreHold(Ctx, n);
    if (!Ctx->InterruptsConnected || !NpuSafeToRead(Ctx)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (JobActive(&Ctx->Core[n].Job)) {
        status = STATUS_DEVICE_BUSY;
    } else {
        rs = NpuResetCore(Ctx, n, 0, &ret, &ver);
        RtlZeroMemory(out, sizeof(*out));
        out->dsm_status = (unsigned int)rs;
        out->dsm_return = ret;
        out->version_after = ver;
        for (i = 0; i < NpuMmuCount(Ctx, n); i++)
            out->mmu_status[i] = NpuRd(Ctx, NpuMmuBase(Ctx, n, i) + RK_MMU_STATUS);
        *Info = sizeof(*out);
        status = STATUS_SUCCESS;
    }
    NpuCoreRelease(Ctx, n);
    NpuLockRelease(Ctx->JobLock);
    return status;
}

/* ---------------------------------------------------------- dispatch */

BOOLEAN
NpuM3CallerIoctl(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _In_ ULONG IoControlCode,
    _Out_ NTSTATUS *Status,
    _Out_ ULONG_PTR *Info
    )
{
    *Info = 0;
    switch (IoControlCode) {
    case IOCTL_RKNPU_MAP_BO:
        *Status = NpuBoMap(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_UNMAP_BO:
        *Status = NpuBoUnmap(Ctx, Request);
        return TRUE;
    case IOCTL_RKNPU_FREE_BO:
        *Status = NpuBoFree(Ctx, Request);
        return TRUE;
    default:
        *Status = STATUS_INVALID_DEVICE_REQUEST;
        return FALSE;
    }
}

#ifndef RKNPU_MCDM
BOOLEAN
NpuM3InCallerContext(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request,
    _In_ ULONG IoControlCode
    )
{
    ULONG_PTR info = 0;
    NTSTATUS status;

    if (!NpuM3CallerIoctl(Ctx, Request, IoControlCode, &status, &info))
        return FALSE;
    WdfRequestCompleteWithInformation(Request, status, info);
    return TRUE;
}
#endif

BOOLEAN
NpuM3DeviceControl(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_REQUEST Request,
    _In_ ULONG IoControlCode,
    _Out_ NTSTATUS *Status,
    _Out_ ULONG_PTR *Info
    )
{
    *Info = 0;
    switch (IoControlCode) {
    case IOCTL_RKNPU_CREATE_BO:
        *Status = NpuBoCreate(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_WRITE_BO:
        *Status = NpuBoCopy(Ctx, Request, TRUE, Info);
        return TRUE;
    case IOCTL_RKNPU_READ_BO:
        *Status = NpuBoCopy(Ctx, Request, FALSE, Info);
        return TRUE;
    case IOCTL_RKNPU_SUBMIT:
        *Status = NpuSubmit(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_WAIT:
        *Status = NpuWait(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_ROUND:
        *Status = NpuRound(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_SUBMIT_STATS:
        *Status = NpuSubmitStats(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_RESET:
        *Status = NpuReset(Ctx, Request, Info);
        return TRUE;
    case IOCTL_RKNPU_PREP_BO:
        *Status = NpuBoSync(Ctx, Request, TRUE);
        return TRUE;
    case IOCTL_RKNPU_FINI_BO:
        *Status = NpuBoSync(Ctx, Request, FALSE);
        return TRUE;
    default:
        *Status = STATUS_INVALID_DEVICE_REQUEST;
        return FALSE;
    }
}

/* -------------------------------------------------------- teardown */

/*
 * The handle is closing, in the process that held it. A job of this handle
 * still running is waited for (rocket's timeout), stopped and reset if it
 * does not finish, and only then are the buffers it may be writing freed.
 */
VOID
NpuM3FileCleanup(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER FileObject
    )
{
    LIST_ENTRY mine;
    PLIST_ENTRY e, next;
    ULONG n;

    InitializeListHead(&mine);
    NpuLockAcquire(Ctx->JobLock);
    for (n = 0; n < NpuCores(Ctx); n++) {
        NpuCoreHold(Ctx, n);
        if (Ctx->Core[n].Job.Owner == FileObject) {
            if (JobActive(&Ctx->Core[n].Job))
                NpuJobFinish(Ctx, n, RKNPU_WAIT_DEFAULT_MS, TRUE, FALSE, NULL);
            /* it failed and nobody waited: what it left names buffers that go now */
            if (Ctx->Core[n].Unclean && Ctx->InterruptsConnected && NpuSafeToRead(Ctx)) {
                ULONG ret = 0, ver = 0;

                (VOID)NpuResetCore(Ctx, n, Ctx->Core[n].Job.Seq, &ret, &ver);
            }
            Ctx->Core[n].Job.Owner = NULL;
        }
        NpuCoreRelease(Ctx, n);
    }
    /* a later handle may get the same file object address */
    for (n = 0; n < RKNPU_JOB_HISTORY; n++)
        if (Ctx->History[n].Owner == FileObject)
            RtlZeroMemory(&Ctx->History[n], sizeof(Ctx->History[n]));

    NpuLockAcquire(Ctx->BoLock);
    NpuOwnerClose(FileObject);
    for (e = Ctx->Bos.Flink; e != &Ctx->Bos; e = next) {
        PNPU_BO bo = CONTAINING_RECORD(e, NPU_BO, Link);
        next = e->Flink;
        if (bo->Owner == FileObject) {
            BoReleaseLocked(Ctx, bo);
            InsertTailList(&mine, &bo->Link);
        }
    }
    NpuLockRelease(Ctx->BoLock);
    NpuLockRelease(Ctx->JobLock);
    while (!IsListEmpty(&mine))
        BoDestroy(CONTAINING_RECORD(RemoveHeadList(&mine), NPU_BO, Link));
}

/*
 * Leaving D0 (disable, removal): the writes rocket's completion makes, so
 * nothing keeps running into the next start, and a reset of a core that was cut
 * off or failed, before its IOMMUs go off. The buffers stay until their handle
 * closes. JobLock held, PASSIVE_LEVEL.
 */
VOID
NpuM3D0Exit(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    ULONG n;

    for (n = 0; n < NpuCores(Ctx); n++) {
        CORE_STATE *core = &Ctx->Core[n];
        BOOLEAN wake = FALSE;

        NpuIntLock(core);
        if (core->Job.InFlight) {
            ULONG base = NpuCoreBase(Ctx, n);
            NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);
            NpuWr(Ctx, base + PC_OPERATION_ENABLE, 0);
            NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
            core->Job.InFlight = FALSE;
            core->Job.Result = RKNPU_JOB_TIMEOUT;
            core->Unclean = TRUE;
            core->Job.T1 = KeQueryPerformanceCounter(NULL);
            NpuPerfJobEndLocked(Ctx, n);
            wake = TRUE;
        }
        NpuIntUnlock(core);
        if (wake)
            KeSetEvent(&core->Done, IO_NO_INCREMENT, FALSE);
    }

    for (n = 0; Ctx->Mmu.On && n < NpuCores(Ctx); n++) {
        ULONG ret = 0, ver = 0;

        if (Ctx->Core[n].Unclean && NpuSafeToRead(Ctx))
            (VOID)NpuResetCore(Ctx, n, Ctx->Core[n].Job.Seq, &ret, &ver);
    }

    /* M6: leave the IOMMUs as the firmware left them, paging off. The
     * buffers keep their IOVAs; the next SUBMIT turns paging on again. */
    if (Ctx->Mmu.On && Ctx->BoLock) {
        NpuLockAcquire(Ctx->BoLock);
        for (n = 0; n < NpuCores(Ctx); n++)
            NpuMmuDisableLocked(Ctx, n);
        NpuLockRelease(Ctx->BoLock);
    }
}

/* Device cleanup: every handle has closed, so nothing is mapped or running. */
VOID
NpuM3FreeAll(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    LIST_ENTRY mine;
    ULONG n;

    if (!Ctx->BoLock)
        return;
    InitializeListHead(&mine);
    NpuLockAcquire(Ctx->BoLock);
    while (!IsListEmpty(&Ctx->Bos)) {
        PNPU_BO bo = CONTAINING_RECORD(Ctx->Bos.Flink, NPU_BO, Link);

        BoReleaseLocked(Ctx, bo);
        InsertTailList(&mine, &bo->Link);
    }
    Ctx->BoCount = 0;
    Ctx->BoBytes = 0;
    NpuLockRelease(Ctx->BoLock);
    while (!IsListEmpty(&mine))
        BoDestroy(CONTAINING_RECORD(RemoveHeadList(&mine), NPU_BO, Link));
    /* M4: every handle has closed, so no job is running from an arena */
    for (n = 0; n < NpuCores(Ctx); n++) {
        NpuArenaFree(Ctx, &Ctx->Mmu.Dom0, n);
        if (Ctx->Core[n].ArenaShadow) {
            ExFreePoolWithTag(Ctx->Core[n].ArenaShadow, RKNPU_POOL_TAG);
            Ctx->Core[n].ArenaShadow = NULL;
        }
    }
}

#ifdef RKNPU_MCDM
/* ------------------------------------------- rknpumcdm M1: dxgkrnl jobs */

/*
 * rknpumcdm runs jobs that dxgkrnl schedules (drivers/rknpumcdm/command.c,
 * include/rknpu_mcdm.h) on the same cores, with the same job record, as the
 * escaped SUBMIT. These are the pieces of SUBMIT and WAIT it needs, apart:
 * the stream copy and check into memory of the caller's choosing (one slot
 * of the job's context instead of the core's arena), the start with the
 * interrupt lock held, the stop, and the core reset. rknpu.sys never builds
 * this block.
 */

/*
 * NpuCopyStreamsLocked, into Dst (DstDma for the NPU, DstBytes long)
 * instead of the core's arena, checked in Shadow (cached, the driver's
 * own, at least DstBytes). Tasks are rewritten to point at the copies.
 * BoLock held, PASSIVE_LEVEL.
 */
NTSTATUS
NpuMcdmCopyStreamsLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ NPU_OWNER Owner,
    _In_ ULONG N,
    _Inout_updates_(Count) rknpu_task *Tasks,
    _In_ ULONG Count,
    _Out_writes_bytes_(DstBytes) PUCHAR Dst,
    _In_ ULONG DstDma,
    _In_ ULONG DstBytes,
    _Out_writes_bytes_(DstBytes) PUCHAR Shadow,
    _Out_ ULONG *Key
    )
{
    BO_LOOKUP l;
    ULONG i, at = 0;
    NTSTATUS status;

    l.Ctx = Ctx;
    l.Owner = Owner;
    l.Last = NULL;
    *Key = RKNPU_RC_CBUF_ANY;
    for (i = 0; i < Count; i++) {
        rknpu_task *t = &Tasks[i];
        ULONG fetched = ((t->regcmd_count + 1) / 2) * 2, bytes = fetched * 8;
        PNPU_BO bo = BoFindRangeLocked(Ctx, Owner, t->regcmd, bytes);

        if (!bo || !bo->Kva)
            return STATUS_INVALID_PARAMETER;
        if (bytes > DstBytes - at)
            return STATUS_INVALID_BUFFER_SIZE;
        if (bo->Cached) {
            RtlCopyMemory(Shadow + at, (PUCHAR)bo->Kva + (t->regcmd - bo->Dma), bytes);
        } else {
            /* A heap's kernel view is asked for write-combined; should
             * Windows have made it cached, no line of an earlier read may
             * stand in for what the caller wrote since (no-op otherwise:
             * the kernel never dirties these lines). */
            RknpuDcCleanInvalidate((PUCHAR)bo->Kva + (t->regcmd - bo->Dma), bytes);
            NpuDevCopy(Shadow + at, (PUCHAR)bo->Kva + (t->regcmd - bo->Dma), bytes, TRUE);
        }
        status = NpuCheckEntriesLocked(Ctx, &l, (const ULONGLONG *)(Shadow + at), fetched, t->regcmd, N);
        if (!NT_SUCCESS(status))
            return status;
        *Key = rknpu_rc_cbuf_merge(*Key, rknpu_rc_cbuf_key((const unsigned long long *)(Shadow + at), fetched),
                                   i == 0);
        t->regcmd = DstDma + at;
        at += bytes;
    }
    NpuDevCopy(Dst, Shadow, at, FALSE);
    /*
     * Out of this CPU's write buffers, with whatever the caller wrote to its
     * write-combined heaps: the job may be started by another CPU, whose own
     * barrier does not wait for these.
     */
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif
    return STATUS_SUCCESS;
}

/*
 * Start a job of copied streams on core N: SUBMIT's bookkeeping and start,
 * minus its locks. The core's interrupt lock held (any IRQL up to the
 * ISR's); the caller has made sure the core has no job (JobActive). The
 * previous job goes into the history as SUBMIT puts it there; a WAIT
 * reading the history under JobLock at that moment can see a torn record,
 * which only an escaped job of the same core racing a dxgkrnl one could
 * meet (charsiu takes one transport for the whole process). The sequence
 * number has bit 63 set, so no escaped WAIT matches it.
 *
 * FALSE: not started, because the core's IOMMU is off or did not take the
 * owner's directory. The addresses in the streams would then be physical, or
 * another process's, and the job's sizes and strides are nobody's to check,
 * so it must never happen, whatever path led here. The job record says
 * RKNPU_JOB_MMU_FAULT and is not active.
 */
BOOLEAN
NpuMcdmJobStartLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_reads_(Count) const rknpu_task *Tasks,
    _In_ ULONG Count,
    _In_ NPU_OWNER Owner,
    _In_ ULONG CbufKey,
    _In_ ULONGLONG Seq,
    _In_ LONGLONG SubmitQpc
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    CORE_JOB *j = &core->Job;

    NpuRecordLocked(Ctx, N);
    RtlZeroMemory(j, sizeof(*j));
    j->Seq = Seq | (1ull << 63);
    j->Owner = Owner;
    j->TaskCount = Count;
    j->NoCrumbs = TRUE;
    j->Copied = TRUE;
    j->CbufKey = CbufKey;
    RtlCopyMemory(j->Tasks, Tasks, Count * sizeof(rknpu_task));
    InterlockedIncrement(&core->JobsSubmitted);
    /* the owner's directory; FALSE with paging off, or if it did not take */
    if (!NpuMmuUse(Ctx, N, NpuOwnerDom(Owner))) {
        InterlockedIncrement(&core->MmuFaults);
        j->Result = RKNPU_JOB_MMU_FAULT;
        j->FaultReset = TRUE;       /* no WAIT has it to reset for */
        j->T0 = KeQueryPerformanceCounter(NULL);
        j->T1 = j->T0;
        return FALSE;
    }
    /* the copies (write-combined) are in memory before OPERATION_ENABLE */
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif
    NpuClkBusy(Ctx);
    NpuMmuUnmaskLocked(Ctx, N);
    j->InFlight = TRUE;
    j->T0 = KeQueryPerformanceCounter(NULL);
    NpuPerfJobStartLocked(Ctx, N, SubmitQpc);
    NpuHwSubmit(Ctx, N);
    return TRUE;
}

/*
 * Stop core N's job where it is (an engine reset), as a WAIT timeout does,
 * without the DPC flush. The core's interrupt lock held. TRUE if a job was
 * running.
 */
BOOLEAN
NpuMcdmJobStopLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_JOB *j = &Ctx->Core[N].Job;
    ULONG base = NpuCoreBase(Ctx, N), iova, st;

    if (!j->InFlight)
        return FALSE;
    j->RawStatus = NpuRd(Ctx, base + PC_INTERRUPT_RAW_STATUS);
    j->TaskStatus = NpuRd(Ctx, base + PC_TASK_STATUS);
    /* where it stood: the IOMMUs' status (instance 1 above, instance 0
     * below) and the stream the PC was given */
    j->FaultStatus = NpuRd(Ctx, NpuMmuBase(Ctx, N, 0) + RK_MMU_STATUS) & 0xFFFF;
    if (NpuMmuCount(Ctx, N) > 1)
        j->FaultStatus |= NpuRd(Ctx, NpuMmuBase(Ctx, N, 1) + RK_MMU_STATUS) << 16;
    j->FaultAddr = NpuRd(Ctx, base + PC_BASE_ADDRESS);
    j->Result = RKNPU_JOB_TIMEOUT;
    if (NpuMmuFaultPending(Ctx, N, &iova, &st)) {
        j->Result = RKNPU_JOB_MMU_FAULT;
        j->FaultAddr = iova;
        j->FaultStatus = st;
    }
    NpuWr(Ctx, base + PC_INTERRUPT_MASK, 0);
    NpuWr(Ctx, base + PC_OPERATION_ENABLE, 0);
    NpuWr(Ctx, base + PC_INTERRUPT_CLEAR, PC_INTERRUPT_ALL);
    j->InFlight = FALSE;
    j->CompletePending = FALSE;
    Ctx->Core[N].Unclean = TRUE;
    j->T1 = KeQueryPerformanceCounter(NULL);
    NpuPerfJobEndLocked(Ctx, N);
    return TRUE;
}

/* The _DSM core reset of a stopped core, under JobLock. Two may be asked for
 * at once (a render's, dxgkrnl's): after the first the queue may run a job
 * again, and the second must leave it alone. PASSIVE_LEVEL. */
NTSTATUS
NpuMcdmResetCore(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG ret = 0, ver = 0;
    NTSTATUS status;

    NpuLockAcquire(Ctx->JobLock);
    NpuCoreHold(Ctx, N);
    status = STATUS_SUCCESS;
    if (!JobActive(&Ctx->Core[N].Job))
        status = NpuResetCore(Ctx, N, 0, &ret, &ver);
    NpuCoreRelease(Ctx, N);
    NpuLockRelease(Ctx->JobLock);
    return status;
}

/*
 * The adapter leaves D0 and comes back without a stop and a start (sleep,
 * hibernation, fast startup). The firmware then sets the NPU up again with
 * its IOMMUs off, and MmuReady would still say on; the ring's length and the
 * memories' read margin for 1 GHz are the firmware's too. rknpu.sys does the
 * same at D0 exit and entry. PASSIVE_LEVEL.
 */
VOID
NpuMcdmPowerDown(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    NpuLockAcquire(Ctx->JobLock);
    Ctx->InterruptsConnected = FALSE;       /* SUBMIT and render refuse */
    NpuM3D0Exit(Ctx);                       /* a running job stopped, paging off */
    NpuClkStop(Ctx);                        /* the clock as the firmware left it */
    NpuLockRelease(Ctx->JobLock);
}

NTSTATUS
NpuMcdmPowerUp(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    rknpu_clock_info c;
    BOOLEAN clocks;
    NTSTATUS status;
    ULONG n;

    NpuLockAcquire(Ctx->JobLock);
    status = NpuHwD0Entry(Ctx, &c, &clocks);
    if (NT_SUCCESS(status)) {
        NpuLockAcquire(Ctx->BoLock);
        /* a buffer dxgkrnl resubmits comes with no new render. A render or a
         * core reset that was under way may have turned paging on after
         * NpuMcdmPowerDown: MmuReady would say so, and the hardware has lost it */
        for (n = 0; Ctx->Mmu.On && n < NpuCores(Ctx); n++) {
            InterlockedExchange(&Ctx->Core[n].MmuReady, 0);
            Ctx->Core[n].Walk.dom = NULL;
            (VOID)NpuMmuEnsureLocked(Ctx, n);
        }
        NpuLockRelease(Ctx->BoLock);
        NpuClkStart(Ctx);                   /* 1 GHz again, prepared from the start */
        Ctx->InterruptsConnected = TRUE;
    }
    NpuLockRelease(Ctx->JobLock);
    return status;
}
#endif /* RKNPU_MCDM */
