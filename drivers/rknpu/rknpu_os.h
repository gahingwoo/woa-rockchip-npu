/*
 * rknpu_os.h - what the NPU core (m3.c, iommu.c, perf.c, hw.c) asks of the
 * driver framework around it
 *
 * The core is built twice from the same files:
 *
 *   rknpu.sys      (drivers/rknpu, KMDF): every name below is the WDF call
 *                  the core made before this header existed, so the KMDF
 *                  driver compiles to what it was.
 *   rknpumcdm.sys  (drivers/rknpumcdm, RKNPU_MCDM defined): a WDDM compute
 *                  miniport, which may not use WDF objects of its own. The
 *                  same names are plain WDM there: a KEVENT wait lock that
 *                  behaves as WDFWAITLOCK, the IOCTL buffers of an escape
 *                  (rknpumcdm/escape.c), a device registry key handle, and an
 *                  interrupt lock of our own (below).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RKNPU_OS_H
#define RKNPU_OS_H

#ifndef RKNPU_MCDM

/* ------------------------------------------------------------------ KMDF */

#include <wdf.h>

typedef WDFWAITLOCK     NPU_LOCK;
typedef WDFFILEOBJECT   NPU_OWNER;      /* who owns a buffer or a job: the handle */
typedef WDFREQUEST      NPU_REQUEST;
typedef WDFKEY          NPU_KEY;

#define NpuLockAcquire(l)               WdfWaitLockAcquire((l), NULL)
#define NpuLockRelease(l)               WdfWaitLockRelease(l)
#define NpuReqIn(r, min, p, len)        WdfRequestRetrieveInputBuffer((r), (min), (p), (len))
#define NpuReqOut(r, min, p, len)       WdfRequestRetrieveOutputBuffer((r), (min), (p), (len))
#define NpuReqOwner(r)                  WdfRequestGetFileObject(r)
#define NpuKeyAssignULong(k, n, v)      WdfRegistryAssignULong((k), (n), (v))
#define NpuKeyQueryULong(k, n, v)       WdfRegistryQueryULong((k), (n), (v))
#define NpuKeyWdmHandle(k)              WdfRegistryWdmGetHandle(k)

/* The core's interrupt lock: the core's WDFINTERRUPT spin lock, which the
 * ISR runs under. */
#define NpuIntLock(core)                WdfInterruptAcquireLock((core)->Interrupt)
#define NpuIntUnlock(core)              WdfInterruptReleaseLock((core)->Interrupt)

/* A wait lock that goes when the device does. */
static __forceinline NTSTATUS
NpuWdfLockCreate(
    _In_ WDFDEVICE Device,
    _Out_ WDFWAITLOCK *Lock
    )
{
    WDF_OBJECT_ATTRIBUTES attr;

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Device;
    return WdfWaitLockCreate(&attr, Lock);
}
#define NpuLockCreate(ctx, l)           NpuWdfLockCreate((ctx)->Device, (l))

/* Device Parameters, read and write */
#define NpuKeyOpenDevice(ctx, access, k) \
    WdfDeviceOpenRegistryKey((ctx)->Device, PLUGPLAY_REGKEY_DEVICE, (access), WDF_NO_OBJECT_ATTRIBUTES, (k))

#else /* RKNPU_MCDM */

/* ------------------------------------------------------------------ MCDM */

/*
 * WDFWAITLOCK as KMDF implements it: a synchronization event waited on
 * inside a critical region. Not a fast mutex: the core waits for a job and
 * evaluates _DSM while it holds JobLock, and a synchronous IRP completes
 * through an APC that APC_LEVEL would hold off.
 */
typedef struct _NPU_WAITLOCK {
    KEVENT          Event;
} NPU_WAITLOCK, *NPU_LOCK;

/* The D3DKMT device (DxgkDdiCreateDevice's handle) an escape came on. */
typedef PVOID           NPU_OWNER;

/* One escaped IOCTL (rknpumcdm/escape.c). METHOD_BUFFERED: In and Out are
 * the same kernel buffer, as the I/O manager's system buffer is; the
 * direct methods get separate ones. */
typedef struct _NPU_REQ {
    PVOID           In;
    SIZE_T          InLen;
    PVOID           Out;
    SIZE_T          OutLen;
    NPU_OWNER       Owner;
} NPU_REQ, *NPU_REQUEST;

typedef HANDLE          NPU_KEY;

static __forceinline VOID
NpuLockAcquire(
    _In_ NPU_LOCK Lock
    )
{
    KeEnterCriticalRegion();
    (VOID)KeWaitForSingleObject(&Lock->Event, Executive, KernelMode, FALSE, NULL);
}

static __forceinline VOID
NpuLockRelease(
    _In_ NPU_LOCK Lock
    )
{
    KeSetEvent(&Lock->Event, IO_NO_INCREMENT, FALSE);
    KeLeaveCriticalRegion();
}

/* WdfRequestRetrieve*Buffer: STATUS_BUFFER_TOO_SMALL for an empty buffer
 * or one shorter than Min. */
static __forceinline NTSTATUS
NpuReqIn(
    _In_ NPU_REQUEST Req,
    _In_ SIZE_T Min,
    _Out_ PVOID *Buf,
    _Out_opt_ SIZE_T *Len
    )
{
    *Buf = NULL;
    if (!Req->In || Req->InLen == 0 || Req->InLen < Min)
        return STATUS_BUFFER_TOO_SMALL;
    *Buf = Req->In;
    if (Len)
        *Len = Req->InLen;
    return STATUS_SUCCESS;
}

static __forceinline NTSTATUS
NpuReqOut(
    _In_ NPU_REQUEST Req,
    _In_ SIZE_T Min,
    _Out_ PVOID *Buf,
    _Out_opt_ SIZE_T *Len
    )
{
    *Buf = NULL;
    if (!Req->Out || Req->OutLen == 0 || Req->OutLen < Min)
        return STATUS_BUFFER_TOO_SMALL;
    *Buf = Req->Out;
    if (Len)
        *Len = Req->OutLen;
    return STATUS_SUCCESS;
}

#define NpuReqOwner(r)                  ((r)->Owner)

static __forceinline NTSTATUS
NpuKeyAssignULong(
    _In_ NPU_KEY Key,
    _In_ PCUNICODE_STRING Name,
    _In_ ULONG Value
    )
{
    return ZwSetValueKey(Key, (PUNICODE_STRING)Name, 0, REG_DWORD, &Value, sizeof(Value));
}

static __forceinline NTSTATUS
NpuKeyQueryULong(
    _In_ NPU_KEY Key,
    _In_ PCUNICODE_STRING Name,
    _Out_ ULONG *Value
    )
{
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; ULONG Pad; } v;
    ULONG len = 0;
    NTSTATUS status;

    status = ZwQueryValueKey(Key, (PUNICODE_STRING)Name, KeyValuePartialInformation, &v, sizeof(v), &len);
    if (!NT_SUCCESS(status))
        return status;
    if (v.Info.Type != REG_DWORD || v.Info.DataLength != sizeof(ULONG))
        return STATUS_OBJECT_TYPE_MISMATCH;
    *Value = *(ULONG UNALIGNED *)v.Info.Data;
    return STATUS_SUCCESS;
}

#define NpuKeyWdmHandle(k)              (k)

/*
 * The core's interrupt lock. dxgkrnl owns the interrupt object, and its
 * spin lock is reachable only through DxgkCbSynchronizeExecution's
 * callback, which does not fit the core's acquire and release. So each
 * core has a spin lock of its own that every holder takes at HIGH_LEVEL,
 * the ISR included (rknpumcdm/adapter.c): no holder can then be
 * interrupted by the ISR on its own processor, which is what an interrupt
 * spin lock guarantees. The sections under it are a handful of register
 * writes. Order: dxgkrnl's interrupt lock (in the ISR), then this one;
 * nothing takes dxgkrnl's while holding this.
 */
static __forceinline VOID
NpuMcdmIntLock(
    _Inout_ PKSPIN_LOCK Lock,
    _Out_ KIRQL *Irql
    )
{
    KIRQL old;

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeAcquireSpinLockAtDpcLevel(Lock);
    *Irql = old;                /* only the holder writes it */
}

static __forceinline VOID
NpuMcdmIntUnlock(
    _Inout_ PKSPIN_LOCK Lock,
    _In_ const KIRQL *Irql
    )
{
    KIRQL old = *Irql;

    KeReleaseSpinLockFromDpcLevel(Lock);
    KeLowerIrql(old);
}

#define NpuIntLock(core)                NpuMcdmIntLock(&(core)->IntLock, &(core)->IntIrql)
#define NpuIntUnlock(core)              NpuMcdmIntUnlock(&(core)->IntLock, &(core)->IntIrql)

/* rknpumcdm/adapter.c */
NTSTATUS NpuMcdmLockCreate(_Out_ NPU_LOCK *Lock);
VOID NpuMcdmLockDelete(_Inout_ NPU_LOCK *Lock);
#define NpuLockCreate(ctx, l)           NpuMcdmLockCreate(l)

struct _DEVICE_CONTEXT;
NTSTATUS NpuMcdmKeyOpenDevice(_In_ struct _DEVICE_CONTEXT *Ctx, _In_ ACCESS_MASK Access, _Out_ NPU_KEY *Key);
#define NpuKeyOpenDevice(ctx, access, k) NpuMcdmKeyOpenDevice((ctx), (access), (k))

#endif /* RKNPU_MCDM */

#endif /* RKNPU_OS_H */
