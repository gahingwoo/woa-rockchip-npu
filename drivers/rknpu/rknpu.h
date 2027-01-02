/*
 * rknpu.h - private definitions of rknpu.sys
 *
 * Register offsets: drivers/accel/rocket/rocket_registers.h (PC block) and
 * drivers/iommu/rockchip-iommu.c in Linux; the block layout and the PMU and
 * CRU addresses: the SSDT (edk2-rk3576 Silicon/Rockchip/RK3576/AcpiTables/
 * Npu.asl) and Npu.c beside it, which read the same registers.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RKNPU_DRV_H
#define RKNPU_DRV_H

#include <ntifs.h>     /* includes ntddk.h */
#include <intrin.h>

#include "rknpu_os.h"   /* WDF in rknpu.sys, plain WDM in rknpumcdm.sys */

#include "rknpu_ioctl.h"
#include "rknpu_regcmd.h"
#include "npudom.h"
#include "npuchain.h"         /* the IOMMU registers and tables, and the switch */

#define RKNPU_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "rknpu: " fmt "\n", __VA_ARGS__)

/*
 * The window, per SoC (NPU_SOC below): RK3576 core 0 at +0x0000, core 1 at
 * +0x8000, each with IOMMU instances at +0x2000 and +0x2100; RK3588 core n
 * at +0x10000 * n, core 0's IOMMUs at +0x9000 and +0xA000, cores 1 and 2's
 * at +0xA000. pc, cna and core are at the same offsets in a core on both.
 */
#define NPU_PC_OFF              0x0000u
#define NPU_CNA_OFF             0x1000u
#define NPU_CORE_OFF            0x3000u

/* PC (rocket_registers.h) */
#define PC_VERSION              0x0000u
#define PC_VERSION_NUM          0x0004u
#define PC_OPERATION_ENABLE     0x0008u
#define PC_INTERRUPT_MASK       0x0020u
#define PC_INTERRUPT_CLEAR      0x0024u
#define PC_INTERRUPT_STATUS     0x0028u
#define PC_INTERRUPT_RAW_STATUS 0x002Cu
#define PC_TASK_CON             0x0030u
#define PC_TASK_STATUS          0x003Cu
#define PC_INTERRUPT_ALL        0x1FFFFu    /* rocket_job_handle_irq() */

/* M3: the job registers rocket_job_hw_submit() writes (rocket_registers.h) */
#define PC_BASE_ADDRESS         0x0010u
#define PC_REGISTER_AMOUNTS     0x0014u
#define PC_TASK_DMA_BASE_ADDR   0x0034u
#define PC_INT_DPU_0            0x00000100u /* PC_INTERRUPT_*_DPU_0 */
#define PC_INT_DPU_1            0x00000200u
#define PC_INT_DMA_READ_ERROR   0x00001000u
#define PC_INT_DMA_WRITE_ERROR  0x00002000u
/* Not named in Linux, which clears it with the others (0x1ffff). RK3576: raised
 * while an IOMMU of the core holds a page fault (TaishanPi 3M, 2026-12-24: raw
 * 0x300100aa beside the IOMMU's INT_STATUS 1). With it masked, as Linux has it,
 * the fault raised no interrupt at all. */
#define PC_INT_MMU              0x00010000u
#define PC_DATA_AMOUNT_MASK     0x0000FFFFu /* PC_REGISTER_AMOUNTS_PC_DATA_AMOUNT */
#define CNA_S_POINTER           (NPU_CNA_OFF + 0x0004u)     /* REG_CNA_S_POINTER */
#define CORE_S_POINTER          (NPU_CORE_OFF + 0x0004u)    /* REG_CORE_S_POINTER */
#define S_POINTER_PP_EN         (1u << 1)   /* *_S_POINTER_POINTER_PP_EN(1) */
#define S_POINTER_EXECUTER_PP_EN (1u << 2)  /* *_S_POINTER_EXECUTER_PP_EN(1) */
#define S_POINTER_PP_MODE       (1u << 3)   /* *_S_POINTER_POINTER_PP_MODE(1) */
#define S_POINTER_CORE_BIT      0x10000000u /* "extra_bit", times the core index */
/* rocket_registers.h, the RK3588 PC_TASK_CON: RESERVED_0(1) | TASK_COUNT_CLEAR(1) |
 * TASK_PP_EN(1) | TASK_NUMBER(1), as rocket_job_hw_submit() writes it */
#define RK3588_TASK_CON_ONE     ((1u << 14) | (1u << 13) | (1u << 12) | 1u)
#define RK3588_TASK_NUMBER_MASK 0xFFFu      /* TASK_NUMBER: a chain's tasks (npuchain.h) */
/* v17-0009, rocket_job.c: the RK3576 PC_TASK_CON layout */
#define RK3576_TASK_NUMBER(n)   ((n) & 0xFFFFu)
#define RK3576_TASK_PP_EN       (1u << 16)
#define RK3576_TASK_COUNT_CLEAR (1u << 17)
#define RK3576_TASK_LAST_LAYER_CLEAR (1u << 18)

/* M6: the NPU address space, in 64 KiB chunks (iommu.c) */
#define NPU_IOVA_CHUNK_SHIFT    16u
#define NPU_IOVA_CHUNKS         65536u      /* 4 GiB */
#define NPU_IOVA_FIRST_CHUNK    16u         /* nothing below 1 MiB: no buffer at IOVA 0 */
#define NPU_PT_ENTRIES          1024u

/* PMU and CRU, one page each, read only (see rknpu_clock_info); clock.c
 * maps the CRU once more to write CLKSEL_CON73 and 74. */
#define CRU_CLKSEL(n)           (0x300u + (n) * 4u)
#define CRU_GATE(n)             (0x800u + (n) * 4u)
#define CRU_MODE_CON00          0x280u
#define OSC_HZ                  24000000u
#define NPU_PLL_MUXES           5

/*
 * What differs between the SoCs this driver runs on. The firmware's SSDT
 * gives the window and the interrupts; this gives the layout inside the
 * window and the PMU and CRU bits its _STA tests (edk2-rk3576 Npu.asl, the
 * edk2-rk3588 fork's Npu.asl for the TaishanPi 4M).
 */
typedef struct _NPU_SOC {
    ULONG           Soc;            /* RKNPU_SOC_* */
    PCWSTR          HardwareId;     /* L"ACPI\\RKCP3576" */
    ULONG           Cores;
    ULONG           CoreStride;
    ULONG           RegsLen;        /* the window the driver maps */
    ULONG           MmuCount[RKNPU_NUM_CORES];
    ULONG           MmuOff[RKNPU_NUM_CORES][RKNPU_MMUS_PER_CORE];
    ULONG           TaskCon;        /* PC_TASK_CON for one task */
    ULONG           JobInts;        /* PC_INTERRUPT_MASK while a job runs */
    ULONGLONG       PmuPa;
    ULONG           PmuStatusOff;   /* bit set: PD_NPU off */
    ULONG           PmuStatusBit;
    ULONG           PmuRepairOff;   /* all bits set: the NPU's subdomains on */
    ULONG           PmuRepairMask;
    ULONGLONG       CruPa;
    ULONG           Clksel;         /* CLKSEL_CON number of the dsu0 clock */
    ULONG           MuxShift, MuxMask;
    ULONG           GateFirst;      /* CLKGATE_CON(GateFirst + i), i < 5 */
    ULONG           GateMask[5];    /* bits that must read 0 (ungated) */
    ULONG           PllCon0[NPU_PLL_MUXES];   /* per mux value: the PLL's CON0, 0 if not a PLL we read */
    ULONG           PllModeShift[NPU_PLL_MUXES];
    SIZE_T          BoMaxTotalIommu;
    const rknpu_rc_rules *Rules;
} NPU_SOC;

extern const NPU_SOC NpuSocRk3576;
extern const NPU_SOC NpuSocRk3588;

#define RKNPU_POOL_TAG          'UPNR'

/*
 * One buffer. M3/M4 (bypass): contiguous, below 4 GiB, Dma = physical. M6
 * (IOMMU): pages from MmAllocatePagesForMdlEx, anywhere, Dma = the IOVA the
 * driver mapped them at. Cached or write-combined (Cached), the same in
 * every mapping of it.
 */
typedef struct _NPU_BO {
    LIST_ENTRY      Link;
    LIST_ENTRY      HashLink;       /* M6: Ctx->BoHash[Handle % RKNPU_BO_HASH] */
    ULONG           Handle;
    ULONG           Dma;            /* the NPU's address of byte 0 */
    PVOID           Kva;
    PHYSICAL_ADDRESS Pa;            /* bypass mode only */
    SIZE_T          Size;
    PMDL            Mdl;            /* bypass: built on the first MAP_BO; IOMMU: the pages */
    BOOLEAN         PagesMdl;       /* M6: Mdl came from MmAllocatePagesForMdlEx */
    BOOLEAN         Cached;         /* M6: RKNPU_BO_CACHED */
    BOOLEAN         IovaMapped;     /* M6: in the page table (iommu.c) */
    PVOID           UserVa;         /* the caller's mapping, or NULL */
    PEPROCESS       Process;        /* referenced while UserVa is set */
    LIST_ENTRY      MapLink;        /* on m3.c's list of user mappings while UserVa is set */
    NPU_OWNER       Owner;
    struct _NPU_DOM *Dom;           /* whose directory has it: the owner's, which outlives it */
} NPU_BO, *PNPU_BO;

#define RKNPU_BO_HASH           256u

/* M4: a core's copy arena: the streams that run (m3.c NpuArenaEnsure). */
typedef struct _NPU_ARENA {
    PUCHAR          Kva;
    PHYSICAL_ADDRESS Pa;
    ULONG           Dma;            /* M6: its NPU address (= Pa in bypass mode) */
    PMDL            Mdl;            /* M6, IOMMU mode: its pages */
} NPU_ARENA;

/*
 * A page directory, its page tables allocated as needed, all write-combined
 * so the IOMMU (not coherent) sees every write after a barrier. Dom0 is the
 * device's: everybody's with NpuPerProcess 0 (the default). With 1 every
 * process that uses the NPU has one of its own (npudom.h), with its buffers
 * and its copy arenas in it and nothing of another process; Dom0 is then
 * empty and what an idle core is given when a process is gone. Handles,
 * D3DKMT devices and heaps hold references. BoLock.
 */
typedef struct _NPU_DOM {
    LIST_ENTRY      Link;           /* Mmu.Doms; not Dom0 */
    LONG            Refs;
    PEPROCESS       Process;        /* referenced, so its address names no other */
    PULONG          Dt;             /* 1024 directory entries */
    PHYSICAL_ADDRESS DtPa;
    PULONG          Pt[NPU_PT_ENTRIES];
    PHYSICAL_ADDRESS PtPa[NPU_PT_ENTRIES];
    NPU_ARENA       Arena[RKNPU_NUM_CORES];     /* JobLock */
} NPU_DOM, *PNPU_DOM;

/*
 * M6: the driver's NPU address space (iommu.c): one for the device, whoever's
 * directory an address is in. BoLock protects all of it.
 */
typedef struct _NPU_MMU {
    BOOLEAN         On;             /* IOMMU mode (Device Parameters\M6Iommu, default 1) */
    BOOLEAN         PerProcess;     /* Device Parameters\NpuPerProcess = 1, default 0 */
    NPU_DOM         Dom0;
    LIST_ENTRY      Doms;
    ULONG           DomCount;       /* on Doms */
    ULONG           PtPages;        /* all directories and tables */
    RTL_BITMAP      Chunks;         /* NPU_IOVA_CHUNKS bits, one per 64 KiB */
    PULONG          ChunkBits;
    PNPU_BO        *ChunkOwner;     /* NPU_IOVA_CHUNKS entries: the buffer, or NULL */
    ULONG           ChunksUsed;
    ULONG           Hint;
    PULONG          Empty;          /* a directory that maps nothing (NpuMmuParkLocked) */
    PHYSICAL_ADDRESS EmptyPa;
} NPU_MMU;

/*
 * The job on a core (M3). Written at PASSIVE_LEVEL under the interrupt lock
 * before the first task starts; afterwards only the ISR moves it, until the
 * DPC or a recovery takes it back. No wait ever happens under that lock.
 */
typedef struct _CORE_JOB {
    BOOLEAN         InFlight;       /* the hardware owns the job */
    BOOLEAN         CompletePending;/* the ISR finished it; the DPC has not run */
    BOOLEAN         NoCrumbs;       /* RKNPU_SUBMIT_NO_CRUMBS */
    BOOLEAN         Copied;         /* M4: RKNPU_SUBMIT_COPY, the streams are in the arena */
    BOOLEAN         FaultReset;     /* M6: the core was reset after this job's IOMMU fault */
    ULONG           CbufKey;        /* M6: rknpu_rc_cbuf_key() of its streams (the shared CBUF) */
    ULONG           Result;         /* RKNPU_JOB_* once finished */
    ULONGLONG       Seq;            /* 0: never used */
    NPU_OWNER       Owner;
    ULONG           TaskCount;
    ULONG           NextTask;
    ULONG           Chain;          /* rknpumcdm: linked in chains of this many (npuchain.h); 0 or 1: not */
    ULONG           InChain;        /* tasks the last start started */
    ULONG           TasksDone;
    ULONG           IsrCount;
    ULONG           RawStatus;
    ULONG           TaskStatus;
    ULONG           FaultAddr;      /* M6: RKNPU_JOB_MMU_FAULT */
    ULONG           FaultStatus;
    LARGE_INTEGER   T0;             /* QPC at the first OPERATION_ENABLE */
    LARGE_INTEGER   T1;             /* QPC at the last interrupt */
    LARGE_INTEGER   T2;             /* M7: QPC when the DPC set Done */
    rknpu_task      Tasks[RKNPU_MAX_TASKS];
} CORE_JOB;

/*
 * The performance counters' running totals for one core (perf.c). Written
 * only under the core's interrupt lock (ISR, DPC, SUBMIT's start of the job,
 * the stop paths), so the writers never race each other; Seq is odd while a
 * writer is inside, and the counter callback reads a consistent copy
 * without taking the lock. Times are QPC ticks, converted only when read.
 */
typedef struct _CORE_PERF {
    volatile LONG   Seq;
    LONGLONG        RunStart;       /* QPC of the running job's first OPERATION_ENABLE; 0: idle */
    LONGLONG        SubmitQpc;      /* QPC when that job's SUBMIT came in */
    ULONGLONG       BusyTicks;      /* sum of T1 - T0 over the jobs that ended */
    ULONGLONG       JobsEnded;      /* done, DMA error, IOMMU fault, timeout, stopped */
    ULONGLONG       TasksDone;
    ULONGLONG       JobsDone;       /* finished through the DPC (what a WAIT sees as completed) */
    ULONGLONG       LatencyTicks;   /* sum of SUBMIT in to DPC, over JobsDone */
    volatile LONG64 LastBusy100ns;  /* reader only: keeps % busy monotonic */
} CORE_PERF;

typedef struct _CORE_STATE {
#ifndef RKNPU_MCDM
    WDFINTERRUPT    Interrupt;
#else
    KSPIN_LOCK      IntLock;        /* rknpu_os.h, NpuIntLock */
    KIRQL           IntIrql;
    LONG            Hold;           /* an escape waits on or resets the core: dxgkrnl's queue
                                     * starts nothing (interrupt lock; m3.c NpuCoreHold) */
    BOOLEAN         MmuBlocked;     /* a reset is under way: NpuMmuEnsureLocked leaves the
                                     * IOMMU to it (BoLock) */
#endif
    ULONG           Gsiv;
    volatile LONG   IsrCount;
    volatile LONG   IsrUnclaimed;
    volatile LONG   DpcCount;
    volatile LONG   MmuReady;       /* paging is on, as the driver left it (iommu.c) */
    BOOLEAN         MmuParked;      /* the core's reset failed: its IOMMUs have Mmu.Empty and stay so
                                     * until a reset works (BoLock) */
    npud_core       Walk;           /* the directory the IOMMUs have (npudom.h): KMDF JobLock and
                                     * BoLock, rknpumcdm the interrupt lock */
    BOOLEAN         MmuMasked;      /* rknpumcdm: a fault with no job masked the IOMMU's interrupt (interrupt lock) */
    ULONG           LastPcStatus;
    ULONG           LastMmuIntStatus[RKNPU_MMUS_PER_CORE];
    ULONG           LastMmuFault[RKNPU_MMUS_PER_CORE];

    /* M3 */
    CORE_JOB        Job;
    KEVENT          Done;           /* set by the DPC when Job finishes; may be late (m3.c NpuJobWait) */
    BOOLEAN         Unclean;        /* a job was stopped or failed here and no reset came since: written
                                     * under the interrupt lock, cleared by NpuResetCore */
    ULONG           Version;        /* PC VERSION at D0 entry, to check a reset against */
    volatile LONG   JobsSubmitted;
    volatile LONG   JobsCompleted;
    volatile LONG   JobsTimedOut;
    volatile LONG   Resets;

    /* M4: the copy arenas are in NPU_DOM */
    PUCHAR          ArenaShadow;    /* M8: a cached, driver-only copy where the streams are checked */

    /* M8: where SUBMIT's time goes (QPC ticks, JobLock) */
    ULONGLONG       SubmitCount;
    ULONGLONG       SubmitTicks[RKNPU_SUBMIT_PHASES];

    /* M6 */
    volatile LONG   MmuFaults;
    volatile LONG   MmuEnables;
    volatile LONG   CbufWaits;      /* SUBMITs that waited for the other core's same-window job */

    /* performance counters (perf.c) */
    CORE_PERF       Perf;
} CORE_STATE;

/* M4: a finished job, kept so a WAIT that comes after another handle's job
 * took the core still gets its answer. */
typedef struct _JOB_RECORD {
    ULONGLONG       Seq;            /* 0: empty */
    NPU_OWNER       Owner;
    ULONG           Core;
    ULONG           Result;
    ULONG           RawStatus;
    ULONG           TaskStatus;
    ULONG           TasksDone;
    ULONG           TaskCount;
    ULONG           IsrCount;
    ULONG           HwUs;
    ULONG           FaultAddr;      /* M6 */
    ULONG           FaultStatus;
} JOB_RECORD;

/* clock.c: 1 GHz while working, where the firmware offers it (RK3588) */
typedef struct _NPU_CLK {
    BOOLEAN         On;             /* the driver sets the clock */
    volatile BOOLEAN Stopping;
    PUCHAR          Cru;            /* writable */
    PUCHAR          Grf;            /* the NPU GRF: the ring, the read margin */
    PUCHAR          Tsadc;          /* NULL: no temperature */
    ULONG           Div;            /* clk_npu_dsu0's divider as the firmware left it */
    ULONG           MidHz;          /* and the rate that gives */
    ULONG           OfferHz;        /* _DSM function 2 */
    volatile LONG   Idle;           /* the idle level is set and the timer off */
    volatile LONG   Hot;
    volatile LONG   HotCount;       /* times it went above 85 C */
    volatile LONG   BusyHz;         /* last rate measured with the NPU in use */
    volatile LONG64 LastUse;        /* KeQueryInterruptTime at the last job start */
    BOOLEAN         NoIdle;         /* Device Parameters\NpuClockIdle = 0 */
    BOOLEAN         RmSaved;
    ULONG           Rm[3];          /* NPU GRF + 0, 4, 8 as the firmware left them */
    KTIMER          Timer;
    KDPC            Dpc;
} NPU_CLK;

typedef struct _DEVICE_CONTEXT {
#ifndef RKNPU_MCDM
    WDFDEVICE       Device;
#else
    PDEVICE_OBJECT  Pdo;            /* rknpumcdm: Device Parameters, and the adapter for _DSM */
    PVOID           Adapter;        /* rknpumcdm: its adapter (NpuOsEvalAcpi) */
#endif
    const NPU_SOC  *Soc;            /* from the hardware ID, at device add */
    PUCHAR          Regs;
    SIZE_T          RegsLen;
    PHYSICAL_ADDRESS RegsPa;
    PUCHAR          Pmu;            /* NULL if it could not be mapped */
    PUCHAR          Cru;
    BOOLEAN         InterruptsConnected;
    CORE_STATE      Core[RKNPU_NUM_CORES];
#ifndef RKNPU_MCDM
    WDFQUEUE        Queue;
#endif

    /* M3. Lock order: JobLock, then BoLock, then an interrupt lock. */
    NPU_LOCK        JobLock;        /* SUBMIT, WAIT, RESET, cleanup */
    NPU_LOCK        BoLock;         /* the buffer list */
    LIST_ENTRY      Bos;
    ULONG           NextHandle;
    ULONG           BoCount;
    SIZE_T          BoBytes;
    ULONGLONG       NextSeq;
    LONG            CrumbCounts[16];
    NPU_KEY         CrumbKey;       /* Device Parameters; NULL if it would not open */
    LARGE_INTEGER   QpcFreq;

    /* M4 */
    JOB_RECORD      History[RKNPU_JOB_HISTORY];     /* JobLock */
    ULONG           HistoryAt;
    BOOLEAN         AllowUnlisted;  /* Device Parameters\M4AllowUnlisted, read at start */
    BOOLEAN         UserAccess;     /* Device Parameters\UserAccess = 1 and the IOMMU asked for:
                                     * interactive users may open \\.\RKNPU (driver.c) */
    volatile LONG   UnlistedLogged;

    /* M6 */
    NPU_MMU         Mmu;
    BOOLEAN         CachedBos;      /* Device Parameters\M6CachedBos */
    SIZE_T          BoMaxTotal;     /* RKNPU_BO_MAX_TOTAL, or _IOMMU */
    SIZE_T          BoMaxSize;      /* one buffer: RKNPU_BO_MAX_SIZE, or BoMaxTotal (IOMMU) */
    LIST_ENTRY      BoHash[RKNPU_BO_HASH];

#ifdef RKNPU_MCDM
    /* the SoC's register list by register (rknpu_regcmd.h); BOOLEAN: it is made */
    BOOLEAN         RcFastOn;
    rknpu_rc_fast   RcFast;
    /* NpuMcdmCopyStreamsLocked's time so far, QPC ticks: the copy from the caller's
     * buffers, the check, the write to where the NPU reads (BoLock) */
    LONGLONG        StreamTicks[3];
#endif

    /* M7 */
    ULONG           MmuCheck;       /* Device Parameters\NpuMmuCheck, a test: 1 reads the IOMMU for every job */
    /* chains (npuchain.h): started, the tasks in them, jobs that asked and have
     * another tail, interrupts before a chain's end and the last PC_TASK_STATUS then */
    volatile LONG   Chains, ChainTasks, ChainNot, ChainEarly, ChainStatus;
    /* jobs stopped inside a chain (timeout, reset), PC_TASK_STATUS and RAW_STATUS at the last */
    volatile LONG   ChainStops, ChainStopTask, ChainStopRaw;
    ULONG           TaskGapUs;      /* Device Parameters\NpuTaskGapUs, a test: wait before a task starts */
    KPRIORITY       WakeBoost;      /* Device Parameters\M7WakeBoost: KeSetEvent's increment */

    NPU_CLK         Clk;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

#ifndef RKNPU_MCDM
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

typedef struct _INTERRUPT_CONTEXT {
    ULONG           CoreIndex;
} INTERRUPT_CONTEXT, *PINTERRUPT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(INTERRUPT_CONTEXT, GetInterruptContext)

typedef struct _FILE_CONTEXT {
    BOOLEAN         Admin;          /* who opened the handle (driver.c NpuEvtFileCreate) */
    BOOLEAN         Closed;         /* NpuM3FileCleanup ran (JobLock and BoLock) */
    PNPU_DOM        Dom;            /* from create to close; NULL if the create was refused */
} FILE_CONTEXT, *PFILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILE_CONTEXT, GetFileContext)
#endif

static __forceinline ULONG NpuRd(PDEVICE_CONTEXT c, ULONG off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Regs + off));
}

static __forceinline VOID NpuWr(PDEVICE_CONTEXT c, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Regs + off), v);
}

/*
 * Memory the NPU reads or writes and the CPU maps uncached: the copy arena,
 * the IOMMU tables, and buffers made with M6CachedBos = 0 or in bypass mode.
 * Windows 10 (19041) raises STATUS_DATATYPE_MISALIGNMENT for a misaligned
 * access to non-coherent DMA memory where Windows 11 lets it through, and
 * RtlCopyMemory and RtlZeroMemory are free to make one: memcpy covers a
 * head and a tail with overlapping, unaligned LDP/STP, and memset clears
 * with DC ZVA, which faults on Device memory at any alignment. So the
 * driver touches such memory only through these two. The device side gets
 * naturally aligned 8-byte accesses and single bytes at the ends; volatile
 * keeps the compiler from merging them into pairs or vectors, or from
 * turning the loop back into a memset or memcpy call. The other side may be
 * misaligned only when it is ordinary cached memory (pool, an IOCTL buffer),
 * where any access is fine. A cached buffer still uses RtlCopyMemory.
 */
static __forceinline VOID
NpuDevZero(
    _Out_writes_bytes_all_(Len) PVOID Dst,
    _In_ SIZE_T Len
    )
{
    volatile UCHAR *d = (volatile UCHAR *)Dst;

    for (; Len && ((ULONG_PTR)d & 7); Len--)
        *d++ = 0;
    for (; Len >= 8; Len -= 8, d += 8)
        *(volatile ULONG64 *)d = 0;
    for (; Len; Len--)
        *d++ = 0;
}

/* DevIsSrc: which side is device memory, so which one the loop aligns. */
static __forceinline VOID
NpuDevCopy(
    _Out_writes_bytes_all_(Len) PVOID Dst,
    _In_reads_bytes_(Len) const VOID *Src,
    _In_ SIZE_T Len,
    _In_ BOOLEAN DevIsSrc
    )
{
    volatile UCHAR *d = (volatile UCHAR *)Dst;
    const volatile UCHAR *s = (const volatile UCHAR *)Src;

    for (; Len && ((ULONG_PTR)(DevIsSrc ? (const volatile void *)s : (const volatile void *)d) & 7); Len--)
        *d++ = *s++;
    for (; Len >= 8; Len -= 8, d += 8, s += 8)
        *(volatile ULONG64 UNALIGNED *)d = *(const volatile ULONG64 UNALIGNED *)s;
    for (; Len; Len--)
        *d++ = *s++;
}

static __forceinline ULONG NpuCoreBase(PDEVICE_CONTEXT c, ULONG core)
{
    return core * c->Soc->CoreStride;
}

static __forceinline ULONG NpuCores(PDEVICE_CONTEXT c)
{
    return c->Soc->Cores;
}

static __forceinline ULONG NpuMmuCount(PDEVICE_CONTEXT c, ULONG core)
{
    return c->Soc->MmuCount[core];
}

/* IOMMU instance i of core n, as an offset into the window */
static __forceinline ULONG NpuMmuBase(PDEVICE_CONTEXT c, ULONG core, ULONG i)
{
    return NpuCoreBase(c, core) + c->Soc->MmuOff[core][i];
}

/* hw.c: the SoC tables, the PMU and CRU, the per-core interrupt work and
 * the M2 IOCTLs, shared by rknpu.sys and rknpumcdm.sys */
BOOLEAN NpuSafeToRead(_In_ PDEVICE_CONTEXT Ctx);
BOOLEAN NpuSafeToReadFast(_In_ PDEVICE_CONTEXT Ctx);
BOOLEAN NpuReadClocks(_In_ PDEVICE_CONTEXT Ctx, _Out_ rknpu_clock_info *C);
BOOLEAN NpuDomainsOn(_In_ const NPU_SOC *Soc, _In_ const rknpu_clock_info *C);
NTSTATUS NpuHwD0Entry(_In_ PDEVICE_CONTEXT Ctx, _Out_ rknpu_clock_info *C, _Out_ BOOLEAN *ClocksValid);
BOOLEAN NpuIsrCore(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
BOOLEAN NpuM2DeviceControl(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_REQUEST Request, _In_ ULONG IoControlCode,
                           _Out_ NTSTATUS *Status, _Out_ ULONG_PTR *Info);

/* driver.c (KMDF) or rknpumcdm/adapter.c: IOCTL_ACPI_EVAL_METHOD on the
 * device's own ACPI node; *Got is the bytes returned. */
NTSTATUS NpuOsEvalAcpi(_In_ PDEVICE_CONTEXT Ctx, _In_reads_bytes_(InLen) PVOID In, _In_ ULONG InLen,
                       _Out_writes_bytes_(OutLen) PVOID Out, _In_ ULONG OutLen, _Out_ ULONG_PTR *Got);

/* m3.c */
/* driver.c or rknpumcdm/escape.c: opened by an administrator, SYSTEM or the kernel */
BOOLEAN NpuOwnerIsAdmin(_In_opt_ NPU_OWNER Owner);
/* its cleanup has run: nothing more is entered for it (JobLock or BoLock held) */
BOOLEAN NpuOwnerIsClosed(_In_opt_ NPU_OWNER Owner);
VOID NpuOwnerClose(_In_ NPU_OWNER Owner);
/* its directory (&Mmu.Dom0 with NpuPerProcess 0) */
PNPU_DOM NpuOwnerDom(_In_ NPU_OWNER Owner);
NTSTATUS NpuMapNotifyStart(VOID);       /* DriverEntry; the driver does not load without it */
VOID NpuMapNotifyStop(VOID);            /* unload */
NTSTATUS NpuM3DeviceInit(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuM3D0Entry(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuM3D0Exit(_In_ PDEVICE_CONTEXT Ctx);
BOOLEAN NpuM3Isr(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
VOID NpuM3Dpc(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
#ifndef RKNPU_MCDM
BOOLEAN NpuM3InCallerContext(_In_ PDEVICE_CONTEXT Ctx, _In_ WDFREQUEST Request, _In_ ULONG IoControlCode);
#endif
/* MAP_BO, UNMAP_BO, FREE_BO: in the caller's process. FALSE for any other code. */
BOOLEAN NpuM3CallerIoctl(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_REQUEST Request, _In_ ULONG IoControlCode,
                         _Out_ NTSTATUS *Status, _Out_ ULONG_PTR *Info);
BOOLEAN NpuM3DeviceControl(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_REQUEST Request, _In_ ULONG IoControlCode,
                           _Out_ NTSTATUS *Status, _Out_ ULONG_PTR *Info);
VOID NpuM3FileCleanup(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_OWNER FileObject);
VOID NpuM3FreeAll(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuM3JobFaultLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _In_ ULONG Iova, _In_ ULONG Status);

/* perf.c: the "RK3576 NPU" and "RK3576 NPU Memory" counter sets. Register
 * failing is logged and otherwise ignored. The *Locked calls hold the
 * core's interrupt lock. */
VOID NpuPerfRegister(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuPerfUnregister(VOID);
VOID NpuPerfJobStartLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _In_ LONGLONG SubmitQpc);
VOID NpuPerfJobEndLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
VOID NpuPerfJobDoneLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);

/* iommu.c (M6). BoLock held for everything but Init, Free and the ISR part. */
NTSTATUS NpuMmuInit(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuMmuFree(_In_ PDEVICE_CONTEXT Ctx);
/* A process's directory, made if needed, with a reference; NULL without memory.
 * No lock held, PASSIVE_LEVEL. */
PNPU_DOM NpuDomGet(_In_ PDEVICE_CONTEXT Ctx, _In_ PEPROCESS Process);
VOID NpuDomPut(_In_ PDEVICE_CONTEXT Ctx, _In_opt_ PNPU_DOM Dom);
/* Before a job of Dom's process on core N, which has none: FALSE, do not start it. */
BOOLEAN NpuMmuUse(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _In_ PNPU_DOM Dom);
VOID NpuArenaFree(_In_ PDEVICE_CONTEXT Ctx, _In_ PNPU_DOM Dom, _In_ ULONG N);    /* m3.c */
NTSTATUS NpuMmuMapLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ PNPU_DOM Dom, _In_ PMDL Mdl, _In_ SIZE_T Size, _In_ BOOLEAN Writable,
                         _In_opt_ PNPU_BO Bo, _Out_ ULONG *Iova);
VOID NpuMmuUnmapLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ PNPU_DOM Dom, _In_ ULONG Iova, _In_ SIZE_T Size);
PNPU_BO NpuMmuOwnerLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG Iova);
NTSTATUS NpuMmuEnsureLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
#ifdef RKNPU_MCDM
VOID NpuMmuUnmaskLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
#endif
/* Paging off. Only for a core with nothing on the bus: NpuMmuAfterResetLocked otherwise. */
VOID NpuMmuDisableLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
/* After the core's reset, with the IOMMUs still translating: they forget what they
 * held, paging off. Reset FALSE (it did not work): they get the empty directory. */
VOID NpuMmuAfterResetLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _In_ BOOLEAN Reset);
VOID NpuMmuParkLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
BOOLEAN NpuMmuIsr(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
/* A fault an IOMMU of core N holds now, that nobody has been told of. Reads only. */
BOOLEAN NpuMmuFaultPending(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _Out_ ULONG *Iova, _Out_ ULONG *Status);

#ifdef RKNPU_MCDM
/* rknpumcdm M1 (include/rknpu_mcdm.h): heaps at fixed NPU addresses
 * (iommu.c) and jobs dxgkrnl schedules (m3.c). Not in rknpu.sys. */
NTSTATUS NpuMmuReserveLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ SIZE_T Size, _Out_ ULONG *Iova);
NTSTATUS NpuMmuMapAtLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG Iova, _In_ SIZE_T ReservedSize,
                           _In_reads_(Pages) const PFN_NUMBER *Pfn, _In_ ULONG Pages, _In_ BOOLEAN Writable,
                           _In_ PNPU_BO Bo);
VOID NpuMmuClearLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ PNPU_DOM Dom, _In_ ULONG Iova, _In_ SIZE_T ReservedSize,
                       _In_ ULONG Pages);
VOID NpuMmuReleaseLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ PNPU_DOM Dom, _In_ ULONG Iova, _In_ SIZE_T ReservedSize,
                         _In_ ULONG MappedPages);
NTSTATUS NpuMcdmCopyStreamsLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_OWNER Owner, _In_ ULONG N,
                                  _Inout_updates_(Count) rknpu_task *Tasks, _In_ ULONG Count,
                                  _Out_writes_bytes_(DstBytes) PUCHAR Dst, _In_ ULONG DstDma, _In_ ULONG DstBytes,
                                  _Out_writes_bytes_(DstBytes) PUCHAR Shadow, _Out_ ULONG *Key, _Inout_ ULONG *Chain);
NTSTATUS NpuMcdmArenaEnsure(_In_ PDEVICE_CONTEXT Ctx, _In_ NPU_OWNER Owner, _In_ ULONG N);
BOOLEAN NpuMcdmJobStartLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N, _In_reads_(Count) const rknpu_task *Tasks,
                           _In_ ULONG Count, _In_ NPU_OWNER Owner, _In_ ULONG CbufKey, _In_ ULONG Chain,
                           _In_ ULONGLONG Seq, _In_ LONGLONG SubmitQpc);
BOOLEAN NpuMcdmJobStopLocked(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
NTSTATUS NpuMcdmResetCore(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);
VOID NpuMcdmProcessExit(VOID);          /* rknpumcdm/trio.c: in the process that ends */
VOID NpuMcdmPowerDown(_In_ PDEVICE_CONTEXT Ctx);
NTSTATUS NpuMcdmPowerUp(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuMcdmCoreKick(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG N);   /* rknpumcdm/command.c */
#endif

/* clock.c */
#define NPU_DSM_FN_RESET_CORE   1
#define NPU_DSM_FN_MAX_CLOCK    2
NTSTATUS NpuDsmCall(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG Function, _In_ ULONG Arg, _Out_ ULONG *Ret);  /* m3.c */
ULONG CruRdAt(_In_ PDEVICE_CONTEXT Ctx, _In_ ULONG Off);        /* hw.c */
VOID NpuClkStart(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuClkStop(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuClkUnmap(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuClkBusy(_In_ PDEVICE_CONTEXT Ctx);
ULONG NpuClkRingHz(_In_ PDEVICE_CONTEXT Ctx);
VOID NpuClkInfo(_In_ PDEVICE_CONTEXT Ctx, _Inout_ rknpu_clock_info *C);

/* cache.asm (M6): data cache maintenance by VA to the point of coherency, then DSB SY */
VOID RknpuDcClean(_In_ PVOID Va, _In_ SIZE_T Length);
VOID RknpuDcCleanInvalidate(_In_ PVOID Va, _In_ SIZE_T Length);

#endif
