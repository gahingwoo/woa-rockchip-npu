/*
 * rknpumcdm.h - the RK3588 NPU as an MCDM (WDDM compute-only) adapter, M0
 *
 * What it is (docs/mcdm.md): a dxgkrnl adapter with ComputeOnly set, WDDM
 * 2.6, three engine nodes (one per NPU core, DXGK_ENGINE_TYPE_OTHER) and a
 * copy node that is the paging node, physical ("prototype") addressing, one
 * aperture segment. Nothing is scheduled on the NPU through dxgkrnl yet:
 * every submission completes at once. The NPU itself is driven by the same
 * core as rknpu.sys (../rknpu: m3.c, iommu.c, perf.c, hw.c, built here with
 * RKNPU_MCDM), reached through one D3DKMTEscape that carries the KMDF
 * driver's IOCTLs (escape.c, include/rknpu_escape.h).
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

#define NM_TAG                  'MPNR'

/* WDDM 2.6, the lowest an MCDM driver may report (DXGK_DRIVERCAPS
 * WDDMVersion), with the matching DDI interface. */
#define NM_WDDM_VERSION         DXGKDDI_WDDMv2_6
#define NM_DDI_INTERFACE        DXGKDDI_INTERFACE_VERSION_WDDM2_6

/*
 * Nodes. 0..2 are the NPU cores (engine type OTHER: DXGK_ENGINE_TYPE has no
 * NPU value), 3 is a copy node that is the paging node and does its work
 * on the CPU when the paging buffer is built. maliwddm's WDDM 2.x shape 0
 * (wddm2x.c) is the same arrangement with one engine node: the paging node
 * must be a node of its own, a copy engine (the WinMali findings it cites).
 */
#define NM_CORE_NODES           3u
#define NM_NODE_PAGING          3u
#define NM_NODES                4u

/* The one aperture segment (maliwddm memory.c, 2.x budget flags). Nothing
 * of the NPU's lives in it at M0: its buffers are the core's own. */
#define NM_SEGMENT_ID           1u
#define NM_SEGMENT_BASE         0x2000000ULL
#define NM_SEGMENT_SIZE         (256ULL * 1024 * 1024)
#define NM_DMA_BUFFER_SIZE      (4u * 1024u)
#define NM_LIST_SIZE            64u
#define NM_DMA_MARKER           0x304D4E52u     /* "RNM0" */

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

/* An allocation: what a CreateAllocation private data asks for. */
typedef struct _NM_ALLOC_INFO {
    ULONG Magic;            /* NM_UMD_INFO_MAGIC */
    ULONG Flags;            /* 0 */
    ULONGLONG Size;
} NM_ALLOC_INFO;

typedef struct _NM_ALLOCATION {
    SIZE_T Size;
} NM_ALLOCATION;

typedef struct _NM_ADAPTER NM_ADAPTER;

/* A D3DKMT device: one "handle" of the KMDF uAPI (NPU_OWNER). */
typedef struct _NM_DEVICE {
    NM_ADAPTER *Adapter;
    BOOLEAN Admitted;       /* may use the NPU (escape.c, NmCallerAdmitted) */
    BOOLEAN System;         /* dxgkrnl's own device */
    volatile LONG Escapes;
} NM_DEVICE;

typedef struct _NM_CONTEXT {
    NM_DEVICE *Device;
    UINT Node;
} NM_CONTEXT;

struct _NM_ADAPTER {
    /* The shared core's device: everything rknpu.sys keeps (rknpu.h). */
    DEVICE_CONTEXT Npu;

    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    BOOLEAN Started;
    BOOLEAN UserAccess;     /* Device Parameters\UserAccess, as rknpu.sys reads it */
    LUID Luid;

    /* Every submission completes at once (command.c); per node, the last
     * fence told to dxgkrnl, for preemption and engine reset. */
    volatile LONG LastFence[NM_NODES];
    volatile LONG Submits[NM_NODES];
    volatile LONG Preempts;
    volatile LONG Resets;

    /* For the trace and CollectDbgInfo */
    volatile LONG Escapes;
    volatile LONG EscapesRefused;
    volatile LONG Devices;
    volatile LONG64 QaiSeen;
    volatile LONG IsrCalls;
    volatile LONG DpcCalls;
};

/* adapter.c */
VOID NmLog(_In_opt_ NM_ADAPTER *A, _In_ PCWSTR Name, _In_ ULONG Value);
NTSTATUS NmSync(_In_ NM_ADAPTER *A, _In_ PKSYNCHRONIZE_ROUTINE Routine, _In_ PVOID Context);

/* escape.c */
NTSTATUS APIENTRY NmEscape(IN_CONST_HANDLE hAdapter, const DXGKARG_ESCAPE *Esc);
BOOLEAN NmCallerAdmitted(_In_ NM_ADAPTER *A);

/* command.c */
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
