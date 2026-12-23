/*
 * wdf.h - the KMDF calls of drivers/rknpu/rknpu_os.h, for the host test
 *         (ntifs.h beside it says how)
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TEST_WDF_H
#define TEST_WDF_H

typedef struct { int Held; } *WDFWAITLOCK, *WDFINTERRUPT;
typedef struct test_file *WDFFILEOBJECT;
typedef struct test_request {
    void *In, *Out;
    size_t InLen, OutLen;
    WDFFILEOBJECT File;
} *WDFREQUEST;
typedef HANDLE WDFKEY, WDFDEVICE, WDFQUEUE;
typedef struct { void *ParentObject; } WDF_OBJECT_ATTRIBUTES;

#define WDF_OBJECT_ATTRIBUTES_INIT(a) ((void)(a))
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define PLUGPLAY_REGKEY_DEVICE 1
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, get) \
    static inline type *get(void *h) { return (type *)h; }

NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *a, WDFWAITLOCK *l);
void WdfWaitLockAcquire(WDFWAITLOCK l, void *timeout);
void WdfWaitLockRelease(WDFWAITLOCK l);
void WdfInterruptAcquireLock(WDFINTERRUPT i);
void WdfInterruptReleaseLock(WDFINTERRUPT i);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST r, size_t min, void **p, size_t *len);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST r, size_t min, void **p, size_t *len);
static inline WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST r) { return r->File; }
void WdfRequestCompleteWithInformation(WDFREQUEST r, NTSTATUS s, ULONG_PTR info);
static inline NTSTATUS WdfRegistryAssignULong(WDFKEY k, PCUNICODE_STRING n, ULONG v)
{
    return ZwSetValueKey(k, (UNICODE_STRING *)n, 0, REG_DWORD, &v, 4);
}
NTSTATUS WdfRegistryQueryULong(WDFKEY k, PCUNICODE_STRING n, ULONG *v);
static inline HANDLE WdfRegistryWdmGetHandle(WDFKEY k) { return k; }
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE d, ULONG type, ACCESS_MASK a, void *attr, WDFKEY *k);

#endif
