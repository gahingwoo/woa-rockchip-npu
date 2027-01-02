/*
 * rknpumcdm.h - the RK3588 NPU as an MCDM (WDDM compute-only) adapter, M1
 *
 * What it is (docs/mcdm.md): a dxgkrnl adapter with ComputeOnly set, WDDM
 * 2.6, three engine nodes (one per NPU core, DXGK_ENGINE_TYPE_OTHER) and a
 * copy node that is the paging node, physical ("prototype") addressing, one
 * aperture segment. M1 (include/rknpu_mcdm.h): jobs come through
 * D3DKMTRender on the core nodes and are scheduled by dxgkrnl; buffers are
 * heaps, VidMm allocations the driver maps into the NPU IOMMU at fixed
 * addresses. The NPU itself is driven by the same core as rknpu.sys
 * (../rknpu: m3.c, iommu.c, perf.c, hw.c, built here with RKNPU_MCDM), and
 * M0's escape (escape.c, include/rknpu_escape.h) still carries the KMDF
 * driver's IOCTLs.
 *
 * The DDI shell follows maliwddm (github.com/gahingwoo/wddm-mali,
 * drivers/maliwddm: adapter.c, command.c, memory.c, wddm2x.c, wddm2plan.h;
 * same author, GPL-2.0), minus its display half, and the MCDM rules of
 * Microsoft's "MCDM kernel-mode driver implementation guidelines".
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include "../rknpu/rknpu.h"     /* ntifs.h first, then the shared core */
#include <dispmprt.h>
#include <ntstrsafe.h>

#include "rknpu_escape.h"
#include "rknpu_mcdm.h"
#include "nmpriv.h"
/* nmqueue.h's slot generations, with the kernel's interlocked operations */
#define NM_SLOT_LONG            LONG
#define NM_SLOT_CAS(p, n, o)    InterlockedCompareExchange((p), (n), (o))
#define NM_SLOT_INC(p)          InterlockedIncrement(p)
#include "nmqueue.h"
#include "nmpage.h"
#include "nmtemp.h"

#define NM_TAG                  'MPNR'

/* WDDM 2.6, the lowest an MCDM driver may report (DXGK_DRIVERCAPS
 * WDDMVersion), with the matching DDI interface. */
#define NM_WDDM_VERSION         DXGKDDI_WDDMv2_6
#define NM_DDI_INTERFACE        DXGKDDI_INTERFACE_VERSION_WDDM2_6

/*
 * Nodes. 0..2 are the NPU cores (engine type OTHER: DXGK_ENGINE_TYPE has no
 * NPU value), 3 is a copy node that is the paging node; its work is done on
 * the CPU, by a worker thread while its packet runs (PagingOnNode 1,
 * nmpage.h) or while the paging buffer is built (PagingOnNode 0).
 * maliwddm's WDDM 2.x shape 0 (wddm2x.c) is the same arrangement with one
 * engine node: the paging node must be a node of its own, a copy engine
 * (the WinMali findings it cites).
 */
#define NM_CORE_NODES           3u
#define NM_NODE_PAGING          3u
#define NM_NODES                4u

/* The one aperture segment (maliwddm memory.c, 2.x budget flags). The heaps
 * live in it; its offsets mean nothing to the NPU, which sees each heap at
 * the address the driver gave it. 2 GiB: RKNPU_BO_MAX_TOTAL_IOMMU and room. */
#define NM_SEGMENT_ID           1u
#define NM_SEGMENT_BASE         0x2000000ULL
#define NM_SEGMENT_SIZE         (2048ULL * 1024 * 1024)
#define NM_DMA_BUFFER_SIZE      (4u * 1024u)
#define NM_LIST_SIZE            256u            /* heaps a render names */
#define NM_DMA_MARKER           0x304D4E52u     /* "RNM0" */

/* A job context's stream slots: each holds one job's checked copies. */
#define NM_SLOT_BYTES           RKNPU_COPY_ARENA_BYTES
#define NM_SLOT_WAIT_MS         2000u

/* QAI 47, DXGKQAITYPE_64BITONLYCAPS (maliwddm adapter.c) */
#define NM_QAI_64BITONLYCAPS    47

/* DXGKQAITYPE_UMDRIVERPRIVATE: who we are, for npumcdmtest (no UMD reads it). */
#define NM_UMD_INFO_MAGIC       0x4E4D4B52u     /* "RKMN" */
typedef struct _NM_UMD_INFO {
    ULONG Magic;
    ULONG EscapeVersion;    /* RKNPU_ESCAPE_VERSION */
    ULONG Soc;              /* RKNPU_SOC_* */
    ULONG Cores;
    ULONG WddmVersion;
    ULONG Nodes;
    ULONG Reserved[2];
} NM_UMD_INFO;

typedef struct _NM_ADAPTER NM_ADAPTER;

/* A D3DKMT device: one "handle" of the KMDF uAPI (NPU_OWNER). */
typedef struct _NM_DEVICE {
    NM_ADAPTER *Adapter;
    BOOLEAN Admitted;       /* may use the NPU (escape.c, NmCallerAdmitted) */
    BOOLEAN Admin;          /* made by an administrator, SYSTEM or the kernel */
    BOOLEAN System;         /* dxgkrnl's own device */
    volatile LONG Escapes;
    PNPU_DOM Dom;           /* its process's NPU directory (npudom.h) */
    LIST_ENTRY Link;        /* NM_ADAPTER.Devs, with Id (trio.c; JobLock) */
    ULONG Id;               /* its name in MCDM_TRIO, not 0 */
    PEPROCESS Process;      /* who made it: compared, never followed */
} NM_DEVICE;

/*
 * An allocation (rknpu_mcdm_alloc). A heap has an NPU address from its
 * creation (Iova, Size reserved) and, while VidMm has it in the aperture,
 * its pages in the NPU IOMMU and a kernel mapping (Bo.Kva) for the stream
 * copy and the status write. Bo is the core's view of it: m3.c's address
 * check finds it through the IOMMU chunk table while it is mapped, and
 * takes it as the opening device's (Bo.Owner). It is never on the core's
 * buffer list, so CREATE_BO handles and handle cleanup never see it.
 */
typedef struct _NM_ALLOCATION {
    SIZE_T Size;
    ULONG Flags;            /* RKNPU_MCDM_ALLOC_* */
    ULONG Iova;             /* heaps: reserved at creation, 0 otherwise */
    NM_DEVICE *Device;      /* the device that opened it first, until it closes it */
    ULONG Opens;            /* how often that device has it open (BoLock) */
    PMDL Mdl;               /* while mapped: VidMm's pages (a partial MDL), mapped at Bo.Kva */
    ULONG MappedPages;
    /* Bo.Dom: the creating process's directory, a reference of the heap's own:
     * it may be unmapped after its device is gone */
    NPU_BO Bo;
} NM_ALLOCATION;

/*
 * A context: a device's queue on one node. On a core node it owns
 * NM_SLOTS slots of NM_SLOT_BYTES, write-combined and mapped read-only for
 * the NPU, where DxgkDdiRender puts each job's checked stream copies; a
 * slot is busy from that render to the job's completion (or its
 * cancellation), and Shadow is where the copies are checked (m3.c).
 */
typedef struct _NM_CONTEXT {
    NM_DEVICE *Device;
    UINT Node;
    PMDL RingMdl;
    PUCHAR Ring;
    ULONG RingDma;
    PUCHAR Shadow;
    volatile LONG SlotBusy[NM_SLOTS];  /* 0 free, else the generation it was taken with */
    volatile LONG SlotGen;
    ULONG NextSlot;
} NM_CONTEXT;

/* NM_DMA_PRIV, the job record from Render to SubmitCommand: nmpriv.h */

/* A paging operation as BuildPagingBuffer recorded it (nmpage.h's ring). */
typedef struct _NM_PAGE_OP {
    ULONG Op;               /* DXGK_OPERATION_MAP/UNMAP_APERTURE_SEGMENT */
    ULONG Pages;            /* MAP: frames in Mdl */
    NM_ALLOCATION *Al;
    PMDL Mdl;               /* MAP: VidMm's frames, copied at build time (NmHeapMapPrepare) */
} NM_PAGE_OP;

/*
 * A core node's queue, its fences and what dxgkrnl is told: nmqueue.h,
 * plain C so the host test runs it. Under the core's interrupt lock
 * (NpuIntLock), inside NmSync or the ISR.
 */
typedef nmq_job NM_QJOB;
typedef nmq_note NM_NOTE;
#define NM_NOTES_MAX            NMQ_NOTES_MAX

/* A core's job that an escape started (trio.c). The interrupt lock, unless said. */
typedef struct _NM_TRIO {
    LONG Active;            /* Job is on the core, or a sleep cut it off */
    volatile LONG Owed;     /* it failed: 1 the core wants its reset, 2 somebody is at it */
    NM_DEVICE *Dev;
    NM_QJOB Job;
    KEVENT Done;
    volatile LONG Waiters;  /* threads that want Done */
    volatile LONG Started, Completed, Failed, Stopped, Busy;
    /* the accounting packet (the interrupt lock; nmq_node.Acct says it lasts) */
    LONGLONG Ran, Told, Dropped;        /* QPC ticks: the jobs, the packets, and what no packet will say */
    LONGLONG AcctStart, AcctDue;        /* QPC */
    PEPROCESS AcctProcess;              /* compared, never followed */
    NM_DEVICE *AcctDev;
    LONGLONG AcctMax, AcctLate;
    ULONG AcctPackets, AcctEmpty, AcctCut;
    PEX_TIMER AcctTimer;                /* made at the first packet (JobLock) */
    struct _NM_ADAPTER *A;
    ULONG N;
} NM_TRIO;

typedef struct _NM_NODE {
    nmq_node S;
    NM_TRIO Trio;
    LONG EscapeSubmitting;  /* escaped SUBMITs in progress on this core (escape.c) */
    volatile LONG Renders, Refused, Resets;
    volatile LONG EmptyRenders;     /* renders with no command (no job) */
    volatile LONG ResetFails;       /* core resets whose _DSM failed */
    volatile LONG LastResetStatus;  /* NTSTATUS of the last core reset */
    volatile LONG LastResetUs;      /* and how long it took */
    LONGLONG ProgressQpc;           /* the running job's start or last finished task (core's lock) */
    ULONG ProgressTasks;
    volatile LONG StatusAsks, Unresponsive;     /* QueryEngineStatus, and its answers of 0 */
} NM_NODE;

struct _NM_ADAPTER {
    /* The shared core's device: everything rknpu.sys keeps (rknpu.h). */
    DEVICE_CONTEXT Npu;

    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    BOOLEAN Started;
    BOOLEAN PoweredDown;    /* left D0 without a stop (NmSetPowerState) */
    BOOLEAN UserAccess;     /* Device Parameters\UserAccess, as rknpu.sys reads it */
    LUID Luid;

    /* A/B switches for dxgkrnl's running-time accounting, read once from
     * Device Parameters when the adapter is added (adapter.c NmReadKnobs);
     * the defaults are the behaviour before they existed. */
    ULONG CoreEngineType[NM_CORE_NODES];    /* CoreEngineType, CoreNEngineType: DXGK_ENGINE_TYPE */
    ULONG NodePerfData;     /* NodePerfData: 1 answers QAI 24 to 27, 0 STATUS_NOT_SUPPORTED */
    ULONG NpuHz;            /* the NPU clock the firmware left (dsu0), 0 if not known */
    volatile LONG PerfAsks[4];      /* QAI 24 to 27: how often dxgkrnl asked */
    volatile LONG PerfStatus[4];    /* and the last answer */
    /* M2, engine resets and faults (command.c, docs/mcdm.md) */
    ULONG FaultReport;      /* FaultReport: 0 a failed job completes with its error (M1), 1 DMA_FAULTED */
    ULONG ResetStrict;      /* ResetEngineStrict: 1 fails ResetEngine when the _DSM reset fails */
    nmq_ops QOps;           /* the queue's way back into the driver (command.c NmQueueInit) */
    volatile LONG AdapterResets, AdapterRestarts, Cancels, PagingPreempts;
    /* The NPU temperature (adapter.c, nmtemp.h): the TSADC page, read only */
    ULONG NpuTemp;          /* NpuTemp: 1 (default) read the TSADC, 0 never */
    PUCHAR TsadcVa;         /* mapped once the CRU says the TSADC runs */
    ULONG TsadcState;       /* RKNPU_MCDM_TEMP_* */
    volatile LONG TempReads, TempLastCode, TempLastMilliC;

    /* The paging node on the node (command.c, nmpage.h). PagingOnNode is
     * the switch; PageAsync says the worker runs, so packets wait for it. */
    ULONG PagingOnNode;
    ULONG PatchList;        /* PatchList: 1 a patch location per allocation (M1), 0 none (M3 A/B) */
    BOOLEAN PageAsync;
    nmp_node PageQ;                 /* dxgkrnl's interrupt lock */
    KSPIN_LOCK PageRingLock;        /* PageRing, PageOps */
    nmp_ring PageRing;
    NM_PAGE_OP PageOps[NMP_RING];
    NPU_LOCK PageLock;              /* runs operations; taken before BoLock */
    KEVENT PageWake;
    PKTHREAD PageThread;
    volatile LONG PageStop;
    /* NpuPerProcess: resets the core of a failed job (nmqueue.h ResetFirst) */
    KEVENT ResetWake;
    PKTHREAD ResetThread;
    volatile LONG ResetStop;
    PVOID PagePrivEnd;              /* where BuildPagingBuffer's last record ended */
    volatile LONG PageOpsNode, PageOpsSync, PageRingFull, PageUnexact, PageMaxUs, PageMapFails;
    volatile LONG64 PageWorkQpcNode, PageWorkQpcSync, PageBusyQpc;

    /* With PagingOnNode 0 the paging node completes at once: its last
     * fence, for preemption and engine reset. The core nodes keep theirs
     * in Node[]. */
    volatile LONG LastFence[NM_NODES];
    volatile LONG Submits[NM_NODES];
    volatile LONG Preempts;
    volatile LONG Resets;
    NM_NODE Node[NM_CORE_NODES];
    /* Device Parameters\NpuTrio and NpuChain, default 1: 0, and the driver does
     * not offer MCDM_TRIO, or chains (RKNPU_MCDM_JOB_CHAIN), to anybody */
    BOOLEAN TrioOn, ChainOn;
    /* MCDM_TRIO (trio.c) */
    LIST_ENTRY Devs;            /* every NM_DEVICE (JobLock) */
    ULONG NextDevId;            /* JobLock */
    LONG TrioHold;              /* heaps are on the move: no trio job starts (BoLock) */
    BOOLEAN TrioOff;            /* the adapter stops: none starts (JobLock) */
    BOOLEAN TrioUsed;           /* one has started since the driver was loaded (BoLock) */
    volatile LONG TrioStarts, TrioAwake, TrioStop;
    KEVENT TrioWake;
    PKTHREAD TrioThread;        /* made at the first trio job (JobLock) */
    volatile LONG TrioRefused, TrioHolds, TrioHeldJobs, TrioHeldBusy;
    volatile LONG64 DxgSeq;     /* the core's job sequence for dxgkrnl jobs */
    volatile LONG Heaps, HeapKib, Maps, Unmaps, OtherSubmits;
    /* the last core-node submission's private data, as dxgkrnl gave it */
    volatile LONG LastPrivSize, LastPrivStart, LastPrivEnd, LastPrivMagic;

    /* For the trace and CollectDbgInfo */
    volatile LONG Escapes;
    volatile LONG EscapesRefused;
    volatile LONG Devices;
    volatile LONG64 QaiSeen;
    volatile LONG IsrCalls;
    volatile LONG DpcCalls;
};

/* adapter.c */
ULONG NmNpuTempDeciC(_In_ NM_ADAPTER *A);
ULONG NmNpuHzNow(_In_ NM_ADAPTER *A);
VOID NmLog(_In_opt_ NM_ADAPTER *A, _In_ PCWSTR Name, _In_ ULONG Value);
NTSTATUS NmSync(_In_ NM_ADAPTER *A, _In_ PKSYNCHRONIZE_ROUTINE Routine, _In_ PVOID Context);

/* escape.c */
NTSTATUS APIENTRY NmEscape(IN_CONST_HANDLE hAdapter, const DXGKARG_ESCAPE *Esc);
BOOLEAN NmCallerAdmitted(_In_ NM_ADAPTER *A, _Out_ BOOLEAN *Admin);

/* trio.c */
VOID NmTrioInit(_In_ NM_ADAPTER *A);
VOID NmTrioOpen(_In_ NM_ADAPTER *A, _Inout_ NM_DEVICE *Dev);
VOID NmTrioClose(_In_ NM_ADAPTER *A, _Inout_ NM_DEVICE *Dev);
NTSTATUS NmTrioSubmit(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _In_reads_bytes_(Len) const rknpu_mcdm_trio_in *In,
                      _In_ ULONG Len, _Out_ rknpu_mcdm_trio_out *Out);
NTSTATUS NmTrioWait(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _In_ const rknpu_mcdm_trio_wait_in *In,
                    _Out_ rknpu_mcdm_trio_wait_out *Out);
VOID NmTrioInfo(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _Out_ rknpu_mcdm_trio_info *Info);
VOID NmTrioEndLocked(_In_ NM_ADAPTER *A, _In_ ULONG N, _In_ BOOLEAN Reset);
BOOLEAN NmTrioAbortLocked(_In_ NM_ADAPTER *A, _In_ ULONG N);
VOID NmTrioAbortDone(_In_ NM_ADAPTER *A, _In_ ULONG N);
VOID NmTrioDpc(_In_ NM_ADAPTER *A);
VOID NmTrioHold(_In_ NM_ADAPTER *A);
VOID NmTrioRelease(_In_ NM_ADAPTER *A);
VOID NmTrioCutOff(_In_ NM_ADAPTER *A);
VOID NmTrioStopping(_In_ NM_ADAPTER *A);
VOID NmTrioStarting(_In_ NM_ADAPTER *A);
VOID NmTrioFree(_In_ NM_ADAPTER *A);
NTSTATUS NmAcctRender(_In_ NM_ADAPTER *A, _In_ ULONG N);
NTSTATUS NmAcctSubmit(_In_ NM_ADAPTER *A, _In_ ULONG N, _In_ ULONG Fence, _In_opt_ NM_DEVICE *Dev);
VOID NmAcctEndLocked(_In_ NM_ADAPTER *A, _In_ ULONG N, _In_ BOOLEAN Cut, _Inout_updates_(NM_NOTES_MAX) NM_NOTE *Notes,
                     _Inout_ unsigned int *Count);
VOID NmAcctEnd(_In_ NM_ADAPTER *A, _In_ ULONG N, _In_opt_ const NM_DEVICE *Dev);

/* command.c */
ULONG NmQpcToUs(_In_ NM_ADAPTER *A, _In_ LONGLONG Ticks);
VOID NmWriteStatus(_In_ NM_ADAPTER *A, _In_ ULONG N, _In_ const NM_QJOB *Qj, _In_ const CORE_JOB *J);
PNPU_BO NmRangeBoLocked(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _In_ ULONG Addr, _In_ ULONG Size);
NTSTATUS NmNodeReset(_In_ NM_ADAPTER *A, _In_ ULONG N);
VOID NmNodeResetDone(_In_ NM_ADAPTER *A, _In_ ULONG N);
VOID NmNodeResetIfOwed(_In_ NM_ADAPTER *A, _In_ ULONG N);
VOID NmQueueInit(_In_ NM_ADAPTER *A);
NTSTATUS NmPageInit(_In_ NM_ADAPTER *A);
VOID NmPageStart(_In_ NM_ADAPTER *A);
VOID NmPageStop(_In_ NM_ADAPTER *A);
ULONG NmNodeIsrLocked(_In_ NM_ADAPTER *A, _In_ ULONG N, _Out_writes_(NM_NOTES_MAX) NM_NOTE *Notes);
VOID NmNotify(_In_ NM_ADAPTER *A, _In_reads_(Count) const NM_NOTE *Notes, _In_ ULONG Count);
VOID NmNodeKick(_In_ NM_ADAPTER *A, _In_ ULONG N);
NTSTATUS NmResetStart(_In_ NM_ADAPTER *A);
VOID NmResetStop(_In_ NM_ADAPTER *A);
VOID NmResetWakeIfOwed(_In_ NM_ADAPTER *A);
VOID NmMcdmInfo(_In_ NM_ADAPTER *A, _Out_ rknpu_mcdm_info *Info);
NTSTATUS NmAllocInfo(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _In_ const rknpu_mcdm_alloc_in *In,
                     _Out_ rknpu_mcdm_alloc_out *Out);
NTSTATUS NmRangeSync(_In_ NM_ADAPTER *A, _In_ NM_DEVICE *Dev, _In_ const rknpu_mcdm_sync_in *In,
                     _Out_ rknpu_mcdm_sync_out *Out);
NTSTATUS APIENTRY NmCreateDevice(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEDEVICE *Arg);
NTSTATUS APIENTRY NmDestroyDevice(IN_CONST_HANDLE hDevice);
NTSTATUS APIENTRY NmCreateContext(IN_CONST_HANDLE hDevice, DXGKARG_CREATECONTEXT *Arg);
NTSTATUS APIENTRY NmDestroyContext(IN_CONST_HANDLE hContext);
NTSTATUS APIENTRY NmCreateAllocation(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEALLOCATION *Arg);
NTSTATUS APIENTRY NmDestroyAllocation(IN_CONST_HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *Arg);
NTSTATUS APIENTRY NmDescribeAllocation(IN_CONST_HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *Arg);
NTSTATUS APIENTRY NmGetStandardAllocationDriverData(IN_CONST_HANDLE hAdapter,
                                                    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *Arg);
NTSTATUS APIENTRY NmOpenAllocation(IN_CONST_HANDLE hDevice, const DXGKARG_OPENALLOCATION *Arg);
NTSTATUS APIENTRY NmCloseAllocation(IN_CONST_HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *Arg);
NTSTATUS APIENTRY NmBuildPagingBuffer(IN_CONST_HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *Arg);
NTSTATUS APIENTRY NmRender(IN_CONST_HANDLE hContext, DXGKARG_RENDER *Arg);
NTSTATUS APIENTRY NmPatch(IN_CONST_HANDLE hAdapter, const DXGKARG_PATCH *Arg);
NTSTATUS APIENTRY NmSubmitCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *Arg);
NTSTATUS APIENTRY NmPreemptCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *Arg);
NTSTATUS APIENTRY NmCancelCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_CANCELCOMMAND *Arg);
NTSTATUS APIENTRY NmResetFromTimeout(IN_CONST_HANDLE hAdapter);
NTSTATUS APIENTRY NmRestartFromTimeout(IN_CONST_HANDLE hAdapter);
NTSTATUS APIENTRY NmCollectDbgInfo(IN_CONST_HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *Arg);
NTSTATUS APIENTRY NmGetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinal, DXGKARG_GETNODEMETADATA *Arg);
NTSTATUS APIENTRY NmResetEngine(IN_CONST_HANDLE hAdapter, DXGKARG_RESETENGINE *Arg);
NTSTATUS APIENTRY NmQueryEngineStatus(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *Arg);
NTSTATUS APIENTRY NmQueryDependentEngineGroup(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYDEPENDENTENGINEGROUP *Arg);
NTSTATUS APIENTRY NmCalibrateGpuClock(IN_CONST_HANDLE hAdapter, IN UINT32 NodeOrdinal, IN UINT32 EngineOrdinal,
                                      DXGKARG_CALIBRATEGPUCLOCK *Arg);
VOID APIENTRY NmSetStablePowerState(IN_CONST_HANDLE hAdapter, const DXGKARG_SETSTABLEPOWERSTATE *Arg);
NTSTATUS APIENTRY NmFormatHistoryBuffer(IN_CONST_HANDLE hContext, DXGKARG_FORMATHISTORYBUFFER *Arg);
