/*
 * dispmprt.h - as much of dxgkrnl's interface as drivers/rknpumcdm's
 *              command.c, escape.c and trio.c use, for the host test
 *              (port/test/triotest.c)
 *
 * Only the names and fields those files touch, by Microsoft's public
 * documentation of the DDI; nothing here has the real layout.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TEST_DISPMPRT_H
#define TEST_DISPMPRT_H

typedef unsigned int UINT, UINT32;
typedef unsigned long long UINT64;
typedef short WORD;
typedef ULONG D3DKMT_HANDLE;
typedef PVOID DXGKARG_RELEASE_HANDLE;
typedef const HANDLE IN_CONST_HANDLE;
typedef struct { ULONG LowPart; LONG HighPart; } LUID;
typedef BOOLEAN KSYNCHRONIZE_ROUTINE(PVOID);
typedef KSYNCHRONIZE_ROUTINE *PKSYNCHRONIZE_ROUTINE;

#define APIENTRY
#define IN
#define DXGKDDI_WDDMv2_6                    0x2600
#define DXGKDDI_INTERFACE_VERSION_WDDM2_6   0xA006

enum { DXGK_HANDLE_ALLOCATION = 1 };
enum { DXGK_ENGINE_TYPE_OTHER, DXGK_ENGINE_TYPE_3D, DXGK_ENGINE_TYPE_COPY = 6 };
typedef int DXGK_ENGINE_TYPE;
enum { DXGK_OPERATION_MAP_APERTURE_SEGMENT = 3, DXGK_OPERATION_UNMAP_APERTURE_SEGMENT = 4 };
enum { DXGK_INTERRUPT_DMA_COMPLETED = 1, DXGK_INTERRUPT_DMA_PREEMPTED, DXGK_INTERRUPT_DMA_FAULTED };
enum { D3DDDIFMT_UNKNOWN };
#define D3DDDI_ALLOCATIONPRIORITY_NORMAL    0x78000000u
#define STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER S_(0xC01E0001u)

typedef struct {
    int InterruptType;
    struct { UINT SubmissionFenceId, NodeOrdinal, EngineOrdinal; } DmaCompleted;
    struct { UINT PreemptionFenceId, LastCompletedFenceId, NodeOrdinal, EngineOrdinal; } DmaPreempted;
    struct { UINT FaultedFenceId; NTSTATUS Status; UINT NodeOrdinal, EngineOrdinal; } DmaFaulted;
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;
typedef struct { D3DKMT_HANDLE hObject; int Type; struct { UINT Value; } Flags; } DXGKARGCB_GETHANDLEDATA;
typedef struct { DXGKARG_RELEASE_HANDLE ReleaseHandle; int Type; } DXGKARGCB_RELEASEHANDLEDATA;

typedef struct {
    HANDLE DeviceHandle;
    NTSTATUS (*DxgkCbSynchronizeExecution)(HANDLE h, PKSYNCHRONIZE_ROUTINE fn, PVOID ctx, ULONG msg, BOOLEAN *ret);
    void (*DxgkCbNotifyInterrupt)(HANDLE h, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n);
    BOOLEAN (*DxgkCbQueueDpc)(HANDLE h);
    PVOID (*DxgkCbAcquireHandleData)(const DXGKARGCB_GETHANDLEDATA *g, DXGKARG_RELEASE_HANDLE *r);
    void (*DxgkCbReleaseHandleData)(DXGKARGCB_RELEASEHANDLEDATA r);
} DXGKRNL_INTERFACE;

typedef struct { HANDLE hDevice; struct { UINT SystemDevice : 1; } Flags; } DXGKARG_CREATEDEVICE;
typedef struct {
    UINT NodeOrdinal;
    HANDLE hContext;
    struct { UINT DmaBufferSize, DmaBufferSegmentSet, DmaBufferPrivateDataSize, AllocationListSize,
                  PatchLocationListSize; } ContextInfo;
} DXGKARG_CREATECONTEXT;
typedef struct {
    PVOID pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT Alignment;
    SIZE_T Size, PitchAlignedSize;
    union { UINT Value; } HintedBank;
    union { UINT Value; struct { UINT SegmentId0 : 5; }; } PreferredSegment;
    UINT SupportedReadSegmentSet, SupportedWriteSegmentSet, EvictionSegmentSet, MaximumRenamingListLength;
    HANDLE hAllocation;
    union { UINT Value; struct { UINT CpuVisible : 1, Cached : 1; }; } Flags;
    PVOID pAllocationUsageHint;
    UINT AllocationPriority;
} DXGK_ALLOCATIONINFO;
typedef struct {
    UINT NumAllocations;
    DXGK_ALLOCATIONINFO *pAllocationInfo;
    HANDLE hResource;
    struct { UINT Resource : 1; } Flags;
} DXGKARG_CREATEALLOCATION;
typedef struct { UINT NumAllocations; const HANDLE *pAllocationList; } DXGKARG_DESTROYALLOCATION;
typedef struct { D3DKMT_HANDLE hAllocation; HANDLE hDeviceSpecificAllocation; } DXGK_OPENALLOCATIONINFO;
typedef struct { UINT NumAllocations; DXGK_OPENALLOCATIONINFO *pOpenAllocation; } DXGKARG_OPENALLOCATION;
typedef struct { UINT NumAllocations; const HANDLE *pOpenHandleList; } DXGKARG_CLOSEALLOCATION;
typedef struct {
    UINT Width, Height;
    int Format;
    struct { UINT NumSamples, NumQualityLevels; } MultisampleMethod;
    struct { UINT Numerator, Denominator; } RefreshRate;
} DXGKARG_DESCRIBEALLOCATION;
typedef struct { UINT AllocationPrivateDriverDataSize, ResourcePrivateDriverDataSize; } DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA;
typedef struct {
    PVOID pDmaBuffer;
    UINT DmaSize;
    PVOID pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    int Operation;
    struct { HANDLE hAllocation; SIZE_T NumberOfPages; PMDL pMdl; ULONG MdlOffset; } MapApertureSegment;
    struct { HANDLE hAllocation; } UnmapApertureSegment;
} DXGKARG_BUILDPAGINGBUFFER;
typedef struct { HANDLE hDeviceSpecificAllocation; } DXGK_ALLOCATIONLIST;
typedef struct { UINT AllocationIndex, SlotId; } D3DDDI_PATCHLOCATIONLIST;
typedef struct {
    const VOID *pCommand;
    UINT CommandLength;
    PVOID pDmaBuffer;
    UINT DmaSize;
    PVOID pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    const DXGK_ALLOCATIONLIST *pAllocationList;
    UINT AllocationListSize;
    D3DDDI_PATCHLOCATIONLIST *pPatchLocationListOut;
    UINT PatchLocationListOutSize;
} DXGKARG_RENDER;
typedef struct { int Unused; } DXGKARG_PATCH, DXGKARG_SETSTABLEPOWERSTATE, DXGKARG_FORMATHISTORYBUFFER;
typedef struct {
    PVOID pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize, DmaBufferPrivateDataSubmissionStartOffset, DmaBufferPrivateDataSubmissionEndOffset;
    UINT SubmissionFenceId, NodeOrdinal;
    struct { UINT Paging : 1; } Flags;
} DXGKARG_SUBMITCOMMAND, DXGKARG_CANCELCOMMAND;
typedef struct { UINT PreemptionFenceId, NodeOrdinal; } DXGKARG_PREEMPTCOMMAND;
typedef struct { UINT NodeOrdinal, LastAbortedFenceId; } DXGKARG_RESETENGINE;
typedef struct { UINT NodeOrdinal; union { UINT Value; struct { UINT Responsive : 1; }; } EngineStatus; } DXGKARG_QUERYENGINESTATUS;
typedef struct { UINT DependentNodeOrdinalMask; } DXGKARG_QUERYDEPENDENTENGINEGROUP;
typedef struct { PVOID pBuffer; SIZE_T BufferSize; } DXGKARG_COLLECTDBGINFO;
typedef struct { DXGK_ENGINE_TYPE EngineType; WCHAR FriendlyName[32]; BOOLEAN GpuMmuSupported; } DXGKARG_GETNODEMETADATA;
typedef struct { UINT64 GpuFrequency, GpuClockCounter, CpuClockCounter; } DXGKARG_CALIBRATEGPUCLOCK;
typedef struct { HANDLE hDevice; PVOID pPrivateDriverData; UINT PrivateDriverDataSize; } DXGKARG_ESCAPE;
#define DXGKNODEMETADATA_GETNODEORDINAL(n)          ((n) & 0xFFFFu)
#define DXGKNODEMETADATA_GETPHYSICALADAPTERINDEX(n) ((n) >> 16)

#endif
