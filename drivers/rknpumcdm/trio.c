/*
 * trio.c - rknpumcdm: up to three small jobs, one a core, in one escape
 *          (IOCTL_RKNPU_MCDM_TRIO, include/rknpu_mcdm.h)
 *
 * dxgkrnl does not schedule these jobs and does not know that they run. What
 * it does for a D3DKMTRender job is done here:
 *
 *   checks    The same as DxgkDdiRender's: rknpu_mcdm_job_check, the streams
 *             copied and the copies checked, every range inside a heap of the
 *             device the job belongs to. That device must be the calling
 *             process's.
 *
 *   dxgkrnl's jobs   A trio job starts only on a core that has nothing: no
 *             job of dxgkrnl's running or queued, no reset to come. Otherwise
 *             the answer is STATUS_DEVICE_BUSY and the caller renders. A
 *             dxgkrnl job that comes while a trio job runs waits in the core's
 *             queue and the interrupt starts it. A preemption is answered at
 *             once, since none of dxgkrnl's jobs is on the core.
 *
 *   memory    VidMm may take a heap back at any time (memory pressure, the
 *             process's end), once the jobs it knows are done. It gets the
 *             pages when the unmap operation has run (NmHeapUnmap). That
 *             begins with NmTrioHold: no trio job starts from then on, and
 *             one that runs, on any core, is waited for, or stopped after
 *             NM_TRIO_DRAIN_US with its core reset. Only then do the pages
 *             leave the IOMMU, the TLBs are zapped, and the heap's kernel
 *             view goes. NmTrioRelease lets jobs start again; one that names
 *             the heap now fails the address check. On any core, because the
 *             stream check sees the addresses in a stream and not how far its
 *             strides reach.
 *
 *             So: a trio job is started with BoLock held from the check of
 *             its addresses to OPERATION_ENABLE, and a page leaves the IOMMU
 *             with BoLock held and no trio job on any core.
 *
 *   the end   The interrupt writes the job's status (NmWriteStatus, with the
 *             invalidation of its outputs). A failed job's core is reset
 *             before anything else runs on it, by the thread below or by
 *             whoever waits for it in NmTrioHold.
 *
 *   a hang    There is no TDR for these. The thread stops a job that has run
 *             for RKNPU_MCDM_TRIO_MAX_MS. It sleeps when no trio job starts.
 *             An engine or adapter reset of dxgkrnl's stops a trio job on the
 *             core too.
 *
 *   sleep     NpuMcdmPowerDown and NmStopDevice stop the cores under JobLock;
 *             NmTrioCutOff then writes the status of what was cut off. Every
 *             start is under JobLock, after a look at InterruptsConnected.
 *
 *   exit      dxgkrnl ends the process's escapes, then its heaps (above),
 *             then its devices: NmTrioClose.
 *
 * Locks: JobLock, BoLock, the core's interrupt lock, in that order.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpumcdm.h"

#define NM_TRIO_DRAIN_US        250000u     /* well under TdrDelay: the paging node waits meanwhile */
#define NM_TRIO_LOOK_MS         100u        /* how often the thread looks while jobs start */

/* May a trio job start on core N now? The interrupt lock held. */
static BOOLEAN
NmTrioIdleLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    const NM_NODE *q = &A->Node[N];
    const CORE_STATE *core = &A->Npu.Core[N];

    return !q->Trio.Active && q->Trio.Owed == 0 && !q->S.Running && q->S.Count == 0 && !q->S.Resetting &&
           !q->S.NeedReset && q->EscapeSubmitting == 0 && core->Hold == 0 && !core->Unclean &&
           !core->Job.InFlight && !core->Job.CompletePending;
}

/*
 * Core N's trio job has ended (the interrupt), or was stopped, or cut off by
 * a sleep. Its status, then the core is free. Reset: if it left the core
 * unclean, the core's queue starts nothing until NmTrioSettle. The interrupt
 * lock held, any IRQL.
 */
VOID
NmTrioEndLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N,
    _In_ BOOLEAN Reset
    )
{
    NM_NODE *q = &A->Node[N];
    CORE_STATE *core = &A->Npu.Core[N];
    CORE_JOB *j = &core->Job;

    NmWriteStatus(A, N, &q->Trio.Job, j);
    if (j->CompletePending) {
        j->CompletePending = FALSE;     /* ours: the DPC's work for an escaped SUBMIT does not apply */
        j->T2 = KeQueryPerformanceCounter(NULL);
        NpuPerfJobDoneLocked(&A->Npu, N);
        InterlockedIncrement(&core->JobsCompleted);
    }
    q->Trio.Active = 0;
    if (j->Result == RKNPU_JOB_DONE) {
        InterlockedIncrement(&q->Trio.Completed);
        return;
    }
    InterlockedIncrement(&q->Trio.Failed);
    if (!core->Unclean)
        return;
    q->S.NeedReset = 1;
    if (Reset) {
        q->S.Resetting = 1;
        InterlockedExchange(&q->Trio.Owed, 1);
    }
}

/* Stop core N's trio job where it is. The interrupt lock held. */
static BOOLEAN
NmTrioStopLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_TRIO *t = &A->Node[N].Trio;

    if (!t->Active)
        return FALSE;
    (VOID)NpuMcdmJobStopLocked(&A->Npu, N);     /* FALSE: a sleep has stopped it */
    InterlockedIncrement(&t->Stopped);
    NmTrioEndLocked(A, N, TRUE);
    return TRUE;
}

/* The core reset a failed trio job left, once; the core's queue then goes on.
 * PASSIVE_LEVEL, no lock held. */
static VOID
NmTrioSettle(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_TRIO *t = &A->Node[N].Trio;

    if (InterlockedCompareExchange(&t->Owed, 2, 1) != 1)
        return;
    if (A->Started)
        (VOID)NmNodeReset(A, N);
    NmNodeResetDone(A, N);
    InterlockedExchange(&t->Owed, 0);
}

static VOID
NmTrioStop(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &A->Npu.Core[N];
    BOOLEAN was;

    NpuIntLock(core);
    was = NmTrioStopLocked(A, N);
    NpuIntUnlock(core);
    if (was)
        KeSetEvent(&A->Node[N].Trio.Done, IO_NO_INCREMENT, FALSE);
    NmTrioSettle(A, N);
}

/*
 * dxgkrnl resets core N (command.c NmSyncAbort, which holds the interrupt
 * lock): a trio job there is stopped, and the reset that follows is its reset
 * too. TRUE: NmTrioAbortDone comes after that reset.
 */
BOOLEAN
NmTrioAbortLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    (VOID)NmTrioStopLocked(A, N);
    return InterlockedCompareExchange(&A->Node[N].Trio.Owed, 2, 1) == 1;
}

VOID
NmTrioAbortDone(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    InterlockedExchange(&A->Node[N].Trio.Owed, 0);
    KeSetEvent(&A->Node[N].Trio.Done, IO_NO_INCREMENT, FALSE);
}

/*
 * Until core N has no trio job, or with Dev not that one of Dev's; at most Us.
 * TRUE if so. The DPC sets Done for the threads counted in Waiters; the 5 ms
 * are for one whose event another waiter has cleared. PASSIVE_LEVEL, no lock
 * held.
 */
static BOOLEAN
NmTrioWaitEnd(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N,
    _In_opt_ const NM_DEVICE *Dev,
    _In_ ULONGLONG Seq,
    _In_ ULONG Us
    )
{
    NM_TRIO *t = &A->Node[N].Trio;
    CORE_STATE *core = &A->Npu.Core[N];
    LONGLONG end = (LONGLONG)KeQueryInterruptTime() + (LONGLONG)Us * 10, left;
    LARGE_INTEGER due;
    BOOLEAN ended;

    InterlockedIncrement(&t->Waiters);
    for (;;) {
        KeResetEvent(&t->Done);
        KeMemoryBarrier();
        NpuIntLock(core);
        ended = !t->Active || (Dev != NULL && (t->Dev != Dev || (Seq != 0 && t->Job.Seq != Seq)));
        NpuIntUnlock(core);
        if (ended)
            break;
        left = end - (LONGLONG)KeQueryInterruptTime();
        if (left <= 0)
            break;
        due.QuadPart = left < 50000 ? -left : -50000;
        (VOID)KeWaitForSingleObject(&t->Done, Executive, KernelMode, FALSE, &due);
    }
    InterlockedDecrement(&t->Waiters);
    return ended;
}

/* ------------------------------------------- memory that Windows moves */

/*
 * From here to NmTrioRelease no trio job starts, and when this returns none is
 * on any core and none has left its core unreset. PASSIVE_LEVEL, no lock but
 * PageLock held.
 */
VOID
NmTrioHold(
    _In_ NM_ADAPTER *A
    )
{
    LARGE_INTEGER pause;
    ULONG n;

    /* BoLock: a job whose addresses were good before this has started by now */
    NpuLockAcquire(A->Npu.BoLock);
    A->TrioHold++;
    NpuLockRelease(A->Npu.BoLock);
    if (!A->TrioUsed)
        return;
    InterlockedIncrement(&A->TrioHolds);
    pause.QuadPart = -1000;     /* 100 us */
    for (n = 0; n < NM_CORE_NODES; n++) {
        NM_TRIO *t = &A->Node[n].Trio;

        if (t->Active)
            InterlockedIncrement(&A->TrioHeldJobs);
        if (!NmTrioWaitEnd(A, n, NULL, 0, NM_TRIO_DRAIN_US))
            NmTrioStop(A, n);
        /* what a failed job still has on the bus ends with the core's reset */
        while (t->Owed != 0) {
            NmTrioSettle(A, n);
            if (t->Owed != 0)   /* somebody else is at it */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &pause);
        }
    }
}

VOID
NmTrioRelease(
    _In_ NM_ADAPTER *A
    )
{
    NpuLockAcquire(A->Npu.BoLock);
    A->TrioHold--;
    NpuLockRelease(A->Npu.BoLock);
}

/* ---------------------------------------------------------- the thread */

static BOOLEAN
NmTrioOverdue(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &A->Npu.Core[N];
    BOOLEAN late;

    NpuIntLock(core);
    late = A->Node[N].Trio.Active && core->Job.InFlight &&
           NmQpcToUs(A, KeQueryPerformanceCounter(NULL).QuadPart - core->Job.T0.QuadPart) >
               RKNPU_MCDM_TRIO_MAX_MS * 1000u;
    NpuIntUnlock(core);
    return late;
}

static KSTART_ROUTINE NmTrioWorker;

/* Asleep until a job starts; then a look every NM_TRIO_LOOK_MS, and at once
 * when a job fails (NmTrioDpc), until a whole interval had no job in it. */
static VOID
NmTrioWorker(
    _In_ PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;
    LARGE_INTEGER due;
    BOOLEAN busy;
    LONG last;
    ULONG n;

    due.QuadPart = -(LONGLONG)NM_TRIO_LOOK_MS * 10000;
    for (;;) {
        (VOID)KeWaitForSingleObject(&a->TrioWake, Executive, KernelMode, FALSE, NULL);
        do {
            last = a->TrioStarts;
            if (!a->TrioStop)
                (VOID)KeWaitForSingleObject(&a->TrioWake, Executive, KernelMode, FALSE, &due);
            busy = FALSE;
            for (n = 0; n < NM_CORE_NODES && !a->TrioStop; n++) {
                if (NmTrioOverdue(a, n))
                    NmTrioStop(a, n);
                NmTrioSettle(a, n);
                busy = busy || a->Node[n].Trio.Active;
            }
        } while (!a->TrioStop && (busy || a->TrioStarts != last));
        if (a->TrioStop)
            break;
        /* NmTrioSubmit counts the start first, then looks at TrioAwake */
        InterlockedExchange(&a->TrioAwake, 0);
        if (a->TrioStarts != last && InterlockedExchange(&a->TrioAwake, 1) == 0)
            KeSetEvent(&a->TrioWake, IO_NO_INCREMENT, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* JobLock held, PASSIVE_LEVEL. */
static NTSTATUS
NmTrioWorkerEnsure(
    _In_ NM_ADAPTER *A
    )
{
    HANDLE h;
    PVOID thread = NULL;
    NTSTATUS status;

    if (A->TrioThread != NULL)
        return STATUS_SUCCESS;
    A->TrioStop = 0;
    A->TrioAwake = 0;
    KeInitializeEvent(&A->TrioWake, SynchronizationEvent, FALSE);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, NmTrioWorker, A);
    if (!NT_SUCCESS(status))
        return status;
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &thread, NULL);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&A->TrioStop, 1);
        KeSetEvent(&A->TrioWake, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(h, FALSE, NULL);
        ZwClose(h);
        return status;
    }
    ZwClose(h);
    A->TrioThread = (PKTHREAD)thread;
    return STATUS_SUCCESS;
}

/* From the adapter's DPC. */
VOID
NmTrioDpc(
    _In_ NM_ADAPTER *A
    )
{
    ULONG n;

    for (n = 0; n < NM_CORE_NODES; n++) {
        NM_TRIO *t = &A->Node[n].Trio;

        if (t->Waiters != 0 && !t->Active)
            KeSetEvent(&t->Done, IO_NO_INCREMENT, FALSE);
        if (t->Owed == 1)
            KeSetEvent(&A->TrioWake, IO_NO_INCREMENT, FALSE);
    }
}

/* ------------------------------------------- devices, start, stop, sleep */

/* From NmAddDevice. */
VOID
NmTrioInit(
    _In_ NM_ADAPTER *A
    )
{
    ULONG n;

    InitializeListHead(&A->Devs);
    KeInitializeEvent(&A->TrioWake, SynchronizationEvent, FALSE);
    for (n = 0; n < NM_CORE_NODES; n++)
        KeInitializeEvent(&A->Node[n].Trio.Done, NotificationEvent, FALSE);
}

/* From NmCreateDevice, in the process that makes the device. */
VOID
NmTrioOpen(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_DEVICE *Dev
    )
{
    Dev->Process = PsGetCurrentProcess();
    NpuLockAcquire(A->Npu.JobLock);
    do {
        Dev->Id = ++A->NextDevId;
    } while (Dev->Id == 0);
    InsertTailList(&A->Devs, &Dev->Link);
    NpuLockRelease(A->Npu.JobLock);
}

/* From NmDestroyDevice: its heaps have gone, so its jobs have ended; whatever
 * happens, none is left when the device is. */
VOID
NmTrioClose(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_DEVICE *Dev
    )
{
    ULONG n;

    NpuLockAcquire(A->Npu.JobLock);
    RemoveEntryList(&Dev->Link);
    NpuLockRelease(A->Npu.JobLock);
    for (n = 0; n < NM_CORE_NODES && A->TrioUsed; n++)
        if (!NmTrioWaitEnd(A, n, Dev, 0, NM_TRIO_DRAIN_US))
            NmTrioStop(A, n);
}

/* The cores were stopped (NpuM3D0Exit), and a failed one reset if that worked:
 * a trio job that was running gets its status. Nothing starts. */
VOID
NmTrioCutOff(
    _In_ NM_ADAPTER *A
    )
{
    ULONG n;

    for (n = 0; n < NM_CORE_NODES; n++) {
        NM_TRIO *t = &A->Node[n].Trio;
        CORE_STATE *core = &A->Npu.Core[n];
        BOOLEAN was;

        NpuIntLock(core);
        was = t->Active && !core->Job.InFlight;
        if (was) {
            InterlockedIncrement(&t->Stopped);
            NmTrioEndLocked(A, n, FALSE);
        }
        NpuIntUnlock(core);
        if (was)
            KeSetEvent(&t->Done, IO_NO_INCREMENT, FALSE);
    }
}

/* NmStopDevice, first: no trio job starts any more, and the thread ends. */
VOID
NmTrioStopping(
    _In_ NM_ADAPTER *A
    )
{
    PKTHREAD thread;

    NpuLockAcquire(A->Npu.JobLock);
    A->TrioOff = TRUE;
    thread = A->TrioThread;
    A->TrioThread = NULL;
    NpuLockRelease(A->Npu.JobLock);
    if (thread == NULL)
        return;
    InterlockedExchange(&A->TrioStop, 1);
    KeSetEvent(&A->TrioWake, IO_NO_INCREMENT, FALSE);
    (VOID)KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(thread);
}

/* NmStartDevice. */
VOID
NmTrioStarting(
    _In_ NM_ADAPTER *A
    )
{
    NpuLockAcquire(A->Npu.JobLock);
    A->TrioOff = FALSE;
    NpuLockRelease(A->Npu.JobLock);
}

/* ---------------------------------------------------------- the escapes */

/* A device of the calling process, by its name. JobLock held, and the device
 * stands for as long as it is. */
static NM_DEVICE *
NmTrioDevLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG Id
    )
{
    PLIST_ENTRY e;

    for (e = A->Devs.Flink; e != &A->Devs; e = e->Flink) {
        NM_DEVICE *d = CONTAINING_RECORD(e, NM_DEVICE, Link);

        if (d->Id == Id)
            return d->Process == PsGetCurrentProcess() && d->Admitted && !d->System ? d : NULL;
    }
    return NULL;
}

/* A range in one of Dev's heaps, in the kernel's view of it, or NULL. BoLock held. */
static PUCHAR
NmTrioKvaLocked(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ ULONG Addr,
    _In_ ULONG Size
    )
{
    PNPU_BO bo = NmRangeBoLocked(A, Dev, Addr, Size);

    /* a CREATE_BO buffer has a handle; a heap has none, and NmHeapUnmap */
    return bo != NULL && bo->Handle == 0 ? (PUCHAR)bo->Kva + (Addr - bo->Dma) : NULL;
}

/*
 * One job: DxgkDdiRender's checks and maintenance, then the start that
 * SubmitCommand would make. STATUS_SUCCESS: it runs. Ph: the phases' ticks. JobLock and BoLock held,
 * PASSIVE_LEVEL.
 */
static NTSTATUS
NmTrioOneLocked(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_reads_bytes_(Len) const UCHAR *Cmd,
    _In_ ULONG Len,
    _Inout_updates_(RKNPU_MCDM_TRIO_PHASES) LONGLONG *Ph
    )
{
    LONGLONG t0 = KeQueryPerformanceCounter(NULL).QuadPart;
    rknpu_mcdm_job job;
    rknpu_mcdm_sync_list sync;
    const NPU_ARENA *ar;
    CORE_STATE *core;
    NM_QJOB qj;
    NM_NODE *q;
    ULONG n, i, key = RKNPU_RC_CBUF_ANY;
    NTSTATUS status;
    BOOLEAN idle;

    /* the command is the driver's copy: it cannot change any more */
    RtlZeroMemory(&job, sizeof(job));
    RtlCopyMemory(&job, Cmd, Len < sizeof(job) ? Len : sizeof(job));
    if (rknpu_mcdm_job_check(&job, Len, job.core, NM_CORE_NODES, RKNPU_COPY_ARENA_BYTES) != RKNPU_MCDM_JOB_OK)
        return STATUS_INVALID_PARAMETER;
    sync.cleans = sync.invals = 0;
    if (job.flags & RKNPU_MCDM_JOB_SYNC) {
        ULONG at = rknpu_mcdm_job_bytes(job.task_count), have = Len - at;

        if (have > sizeof(sync))
            have = (ULONG)sizeof(sync);
        RtlZeroMemory(&sync, sizeof(sync));
        RtlCopyMemory(&sync, Cmd + at, have);
        if (!rknpu_mcdm_sync_ok(&sync, have))
            return STATUS_INVALID_PARAMETER;
    }
    n = job.core;
    q = &A->Node[n];
    core = &A->Npu.Core[n];

    /* the core's arena may be written: with JobLock held, a job that reads
     * from it (this kind, or an escaped SUBMIT) is not started by others */
    NpuIntLock(core);
    idle = NmTrioIdleLocked(A, n);
    NpuIntUnlock(core);
    if (!idle)
        goto busy;
    ar = &NpuOwnerDom((NPU_OWNER)Dev)->Arena[n];
    status = NpuMmuEnsureLocked(&A->Npu, n);
    if (NT_SUCCESS(status))
        status = NpuMcdmCopyStreamsLocked(&A->Npu, (NPU_OWNER)Dev, n, job.tasks, job.task_count, ar->Kva, ar->Dma,
                                          RKNPU_COPY_ARENA_BYTES, core->ArenaShadow, &key);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&qj, FIELD_OFFSET(NM_QJOB, Tasks));
    qj.Seq = job.seq;
    qj.StatusKva = NmTrioKvaLocked(A, Dev, job.status_addr, sizeof(rknpu_mcdm_status));
    if (qj.StatusKva == NULL)
        return STATUS_INVALID_PARAMETER;
    /* look at every range before the first one is cleaned */
    for (i = 0; i < sync.cleans + sync.invals; i++) {
        PUCHAR kva = NmTrioKvaLocked(A, Dev, sync.r[i].npu_address, sync.r[i].size);

        if (kva == NULL)
            return STATUS_INVALID_PARAMETER;
        if (i >= sync.cleans) {
            qj.InvalKva[i - sync.cleans] = kva;
            qj.InvalSize[i - sync.cleans] = sync.r[i].size;
        }
    }
    qj.Invals = sync.invals;
    qj.RenderQpc = KeQueryPerformanceCounter(NULL).QuadPart;    /* for the phases; 0 again below */
    for (i = 0; i < sync.cleans; i++)
        RknpuDcClean(NmTrioKvaLocked(A, Dev, sync.r[i].npu_address, sync.r[i].size), sync.r[i].size);

    qj.SubmitQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    qj.RenderUs = NmQpcToUs(A, qj.SubmitQpc - t0);
    Ph[RKNPU_TP_CLEAN] += qj.SubmitQpc - qj.RenderQpc;
    qj.RenderQpc = 0;
    NpuIntLock(core);
    idle = NmTrioIdleLocked(A, n);      /* dxgkrnl may have put a job on it meanwhile */
    if (idle) {
        qj.StartQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        q->Trio.Dev = Dev;
        RtlCopyMemory(&q->Trio.Job, &qj, FIELD_OFFSET(NM_QJOB, Tasks));   /* the tasks go to the core's job */
        if (NpuMcdmJobStartLocked(&A->Npu, n, job.tasks, job.task_count, (NPU_OWNER)Dev, key,
                                  (ULONGLONG)InterlockedIncrement64(&A->DxgSeq), qj.SubmitQpc)) {
            q->Trio.Active = 1;
            InterlockedIncrement(&q->Trio.Started);
        } else {
            /* the core's IOMMU is off: a reset turns it on (NmNodeResetIfOwed) */
            q->S.NeedReset = 1;
            idle = FALSE;
        }
    }
    NpuIntUnlock(core);
    Ph[RKNPU_TP_START] += KeQueryPerformanceCounter(NULL).QuadPart - qj.SubmitQpc;
    if (idle)
        return STATUS_SUCCESS;
    /* a dxgkrnl job that came while the core was held up is started by its
     * own submission or by the running job's end; nothing waits on this */
busy:
    InterlockedIncrement(&q->Trio.Busy);
    return STATUS_DEVICE_BUSY;
}

/* IOCTL_RKNPU_MCDM_TRIO. PASSIVE_LEVEL, in the caller's process. */
NTSTATUS
NmTrioSubmit(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_reads_bytes_(Len) const rknpu_mcdm_trio_in *In,
    _In_ ULONG Len,
    _Out_ rknpu_mcdm_trio_out *Out
    )
{
    LONGLONG t0 = KeQueryPerformanceCounter(NULL).QuadPart;
    LONGLONG ph[RKNPU_MCDM_TRIO_PHASES], st[3], sum = 0;
    NM_DEVICE *dev[RKNPU_MCDM_TRIO_JOBS];
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i;

    RtlZeroMemory(Out, sizeof(*Out));
    if (!rknpu_mcdm_trio_ok(In, Len)) {
        InterlockedIncrement(&A->TrioRefused);
        return STATUS_INVALID_PARAMETER;
    }
    if (Dev->Process != PsGetCurrentProcess())
        return STATUS_ACCESS_DENIED;
    if (!A->Npu.Mmu.On || A->Npu.Soc->Rules->shared_cbuf)
        return STATUS_NOT_SUPPORTED;
    /* a reset that a job of dxgkrnl's left on an idle core, as a render does it */
    for (i = 0; i < NM_CORE_NODES; i++)
        NmNodeResetIfOwed(A, i);

    NpuLockAcquire(A->Npu.JobLock);
    if (A->TrioOff || !A->Started || !A->Npu.InterruptsConnected || !NpuSafeToReadFast(&A->Npu))
        status = STATUS_DEVICE_NOT_READY;
    else
        status = NmTrioWorkerEnsure(A);
    if (!NT_SUCCESS(status)) {
        NpuLockRelease(A->Npu.JobLock);
        return status;
    }
    for (i = 0; i < In->count; i++) {
        const rknpu_mcdm_job *j = (const rknpu_mcdm_job *)((const UCHAR *)In + In->job[i].off);

        dev[i] = NmTrioDevLocked(A, In->job[i].device);
        if (dev[i] == NULL)
            Out->status[i] = STATUS_INVALID_HANDLE;
        else if (In->job[i].len < rknpu_mcdm_job_bytes(1) || j->core >= NM_CORE_NODES)
            Out->status[i] = STATUS_INVALID_PARAMETER;
        else        /* takes BoLock itself */
            Out->status[i] = NpuMcdmArenaEnsure(&A->Npu, (NPU_OWNER)dev[i], j->core);
    }
    /* BoLock from here to the last start: NmTrioHold counts on it */
    NpuLockAcquire(A->Npu.BoLock);
    RtlZeroMemory(ph, sizeof(ph));
    RtlCopyMemory(st, A->Npu.StreamTicks, sizeof(st));
    ph[RKNPU_TP_GUARD] = KeQueryPerformanceCounter(NULL).QuadPart - t0;
    for (i = 0; i < In->count; i++) {
        if (NT_SUCCESS(Out->status[i])) {
            if (A->TrioHold != 0) {
                InterlockedIncrement(&A->TrioHeldBusy);
                Out->status[i] = STATUS_DEVICE_BUSY;
            } else {
                Out->status[i] = NmTrioOneLocked(A, dev[i], (const UCHAR *)In + In->job[i].off, In->job[i].len, ph);
            }
        }
        if (NT_SUCCESS(Out->status[i]))
            Out->started++;
        else if (Out->status[i] != STATUS_DEVICE_BUSY)
            InterlockedIncrement(&A->TrioRefused);
    }
    if (Out->started != 0) {
        A->TrioUsed = TRUE;     /* NmTrioHold looks at it after it had BoLock */
        InterlockedIncrement(&A->TrioStarts);
    }
    for (i = 0; i < 3; i++)
        ph[RKNPU_TP_COPY + i] = A->Npu.StreamTicks[i] - st[i];
    NpuLockRelease(A->Npu.BoLock);
    if (Out->started != 0 && A->TrioAwake == 0 && InterlockedExchange(&A->TrioAwake, 1) == 0)
        KeSetEvent(&A->TrioWake, IO_NO_INCREMENT, FALSE);
    NpuLockRelease(A->Npu.JobLock);
    t0 = KeQueryPerformanceCounter(NULL).QuadPart - t0;
    Out->drv_us = NmQpcToUs(A, t0);
    for (i = 0; i < RKNPU_TP_REST; i++)
        sum += ph[i];
    ph[RKNPU_TP_REST] = t0 > sum ? t0 - sum : 0;
    for (i = 0; i <= RKNPU_TP_REST; i++)
        Out->phase_ns[i] = (unsigned int)(ph[i] * 1000000000ll / A->Npu.QpcFreq.QuadPart);
    return STATUS_SUCCESS;
}

/* IOCTL_RKNPU_MCDM_TRIO_WAIT. PASSIVE_LEVEL. */
NTSTATUS
NmTrioWait(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ const rknpu_mcdm_trio_wait_in *In,
    _Out_ rknpu_mcdm_trio_wait_out *Out
    )
{
    ULONG ms = In->timeout_ms < RKNPU_WAIT_MAX_MS ? In->timeout_ms : RKNPU_WAIT_MAX_MS;

    RtlZeroMemory(Out, sizeof(*Out));
    if (In->core >= NM_CORE_NODES || In->seq == 0)
        return STATUS_INVALID_PARAMETER;
    Out->ended = NmTrioWaitEnd(A, In->core, Dev, In->seq, ms * 1000u) ? 1u : 0u;
    return STATUS_SUCCESS;
}

/* IOCTL_RKNPU_MCDM_TRIO_INFO */
VOID
NmTrioInfo(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _Out_ rknpu_mcdm_trio_info *Info
    )
{
    ULONG n;

    RtlZeroMemory(Info, sizeof(*Info));
    Info->version = RKNPU_MCDM_TRIO_VERSION;
    Info->device = Dev->Id;
    for (n = 0; n < NM_CORE_NODES; n++) {
        const NM_TRIO *t = &A->Node[n].Trio;

        Info->started[n] = (unsigned int)t->Started;
        Info->completed[n] = (unsigned int)t->Completed;
        Info->failed[n] = (unsigned int)t->Failed;
        Info->stopped[n] = (unsigned int)t->Stopped;
        Info->busy[n] = (unsigned int)t->Busy;
    }
    Info->refused = (unsigned int)A->TrioRefused;
    Info->holds = (unsigned int)A->TrioHolds;
    Info->held_jobs = (unsigned int)A->TrioHeldJobs;
    Info->held_busy = (unsigned int)A->TrioHeldBusy;
}
