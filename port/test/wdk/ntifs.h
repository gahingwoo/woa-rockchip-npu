/*
 * ntifs.h - as much of the kernel's interface as drivers/rknpu's m3.c,
 *           iommu.c and hw.c use, for the host test (port/test/drvtest.c)
 *
 * The test compiles the driver's own files against this. One thread runs
 * everything: what the hardware and the other processors do meanwhile happens
 * inside the calls that wait, or where a test asks for it (drvtest.c).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TEST_NTIFS_H
#define TEST_NTIFS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef void VOID, *PVOID, *HANDLE;
typedef char CHAR;
typedef unsigned char UCHAR, *PUCHAR, BOOLEAN, KIRQL;
typedef short SHORT;
typedef unsigned short USHORT;
typedef wchar_t WCHAR, *PWSTR;
typedef const wchar_t *PCWSTR;
typedef int LONG, NTSTATUS, KPRIORITY;
typedef unsigned int ULONG, *PULONG, ACCESS_MASK;
typedef long long LONGLONG, LONG64;
typedef unsigned long long ULONGLONG, ULONG64;
typedef uintptr_t ULONG_PTR, PFN_NUMBER, *PPFN_NUMBER;
typedef size_t SIZE_T;
typedef union { long long QuadPart; struct { ULONG LowPart; LONG HighPart; }; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { ULONG Data1; USHORT Data2, Data3; UCHAR Data4[8]; } GUID;
typedef struct _LIST_ENTRY { struct _LIST_ENTRY *Flink, *Blink; } LIST_ENTRY, *PLIST_ENTRY;
typedef struct { USHORT Length, MaximumLength; PCWSTR Buffer; } UNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;
typedef struct { int Signalled, Manual; } KEVENT;
typedef struct { int Held; } KSPIN_LOCK, *PKSPIN_LOCK, FAST_MUTEX;
typedef struct { int Unused; } KTIMER, KDPC, *PKDPC, KAPC_STATE;
typedef void KDEFERRED_ROUTINE(PKDPC, PVOID, PVOID, PVOID);
typedef struct test_process { int Refs; } *PEPROCESS;
typedef struct { ULONG Bits; PULONG Buffer; } RTL_BITMAP;
typedef struct { ULONG Pages, MdlFlags; PVOID Va; PFN_NUMBER Pfn[]; } MDL, *PMDL;
typedef enum { MmCached, MmWriteCombined } MEMORY_CACHING_TYPE;
typedef void *PDEVICE_OBJECT;

#define TRUE    1
#define FALSE   0
#define NTAPI
#define UNALIGNED
#define __forceinline inline
#define __try if (1)
#define __except(x) else
#define EXCEPTION_EXECUTE_HANDLER 1
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define CONTAINING_RECORD(p, t, f) ((t *)((char *)(p) - offsetof(t, f)))
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define C_ASSERT(e) typedef char c_assert_[(e) ? 1 : -1]

#define _In_
#define _In_opt_
#define _In_z_
#define _Out_
#define _Out_opt_
#define _Inout_
#define _In_reads_(n)
#define _In_reads_bytes_(n)
#define _Inout_updates_(n)
#define _Out_writes_(n)
#define _Out_writes_bytes_(n)
#define _Out_writes_bytes_all_(n)
#define _Inout_updates_bytes_(n)
#define _Function_class_(f)

#define PAGE_SIZE               4096u
#define PAGE_SHIFT              12
#define PASSIVE_LEVEL           0
#define HIGH_LEVEL              15
#define KEY_READ                1
#define KEY_WRITE               2
#define REG_DWORD               4
#define PAGE_READWRITE          4
#define PAGE_WRITECOMBINE       0x400
#define MM_ANY_NODE_OK          0x80000000u
#define MM_ALLOCATE_FULLY_REQUIRED 4
#define NormalPagePriority      16
#define MdlMappingNoExecute     0x40000000
#define POOL_FLAG_NON_PAGED     0x40
#define DPFLTR_IHVDRIVER_ID     77
#define DPFLTR_ERROR_LEVEL      0
#define IO_NO_INCREMENT         0
#define EVENT_INCREMENT         1
#define NT_SUCCESS(s)           ((NTSTATUS)(s) >= 0)
#define S_(x)                   ((NTSTATUS)(x))
#define STATUS_SUCCESS                  S_(0)
#define STATUS_TIMEOUT                  S_(0x102)
#define STATUS_DATATYPE_MISALIGNMENT    S_(0x80000002u)
#define STATUS_DEVICE_BUSY              S_(0x80000011u)
#define STATUS_UNSUCCESSFUL             S_(0xC0000001u)
#define STATUS_ACCESS_VIOLATION         S_(0xC0000005u)
#define STATUS_INVALID_HANDLE           S_(0xC0000008u)
#define STATUS_INVALID_PARAMETER        S_(0xC000000Du)
#define STATUS_NO_MEMORY                S_(0xC0000017u)
#define STATUS_NOT_SUPPORTED            S_(0xC00000BBu)
#define STATUS_INVALID_USER_BUFFER      S_(0xC00000E8u)
#define STATUS_DEVICE_DATA_ERROR        S_(0xC000009Cu)
#define STATUS_INVALID_DEVICE_REQUEST   S_(0xC0000010u)
#define STATUS_ACCESS_DENIED            S_(0xC0000022u)
#define STATUS_BUFFER_TOO_SMALL         S_(0xC0000023u)
#define STATUS_OBJECT_TYPE_MISMATCH     S_(0xC0000024u)
#define STATUS_QUOTA_EXCEEDED           S_(0xC0000044u)
#define STATUS_INSUFFICIENT_RESOURCES   S_(0xC000009Au)
#define STATUS_DEVICE_NOT_READY         S_(0xC00000A3u)
#define STATUS_IO_TIMEOUT               S_(0xC00000B5u)
#define STATUS_FILE_CLOSED              S_(0xC0000128u)
#define STATUS_ACPI_INVALID_DATA        S_(0xC014000Fu)
#define STATUS_DEVICE_CONFIGURATION_ERROR S_(0xC0000182u)
#define STATUS_INVALID_DEVICE_STATE     S_(0xC0000184u)
#define STATUS_INVALID_BUFFER_SIZE      S_(0xC0000206u)
#define STATUS_DEVICE_HARDWARE_ERROR    S_(0xC0000483u)

#define RtlCopyMemory   memcpy
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define InterlockedIncrement(p) __sync_add_and_fetch((p), 1)
#define InterlockedDecrement(p) __sync_sub_and_fetch((p), 1)
#define InterlockedExchange(p, v) __sync_lock_test_and_set((p), (v))
#define InterlockedIncrement64 InterlockedIncrement
#define InterlockedAdd(p, v) __sync_add_and_fetch((p), (v))
#define InterlockedAdd64 InterlockedAdd
#define InterlockedCompareExchange(p, n, o) __sync_val_compare_and_swap((p), (o), (n))
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#define ROUND_TO_PAGES(n) (((n) + PAGE_SIZE - 1) & ~(SIZE_T)(PAGE_SIZE - 1))
#define PAGE_ALIGN(p) ((PVOID)((ULONG_PTR)(p) & ~(ULONG_PTR)(PAGE_SIZE - 1)))
#define ADDRESS_AND_SIZE_TO_SPAN_PAGES(a, n) ((((ULONG_PTR)(a) & (PAGE_SIZE - 1)) + (n) + PAGE_SIZE - 1) >> PAGE_SHIFT)
#define MDL_PAGES_LOCKED 2u
#define THREAD_ALL_ACCESS 0x1FFFFF
#define KeMemoryBarrier() __sync_synchronize()
/* cl drops the comma before an empty __VA_ARGS__, which RKNPU_LOG counts on */
#define DbgPrintEx(id, level, fmt, ...) test_log(fmt __VA_OPT__(,) __VA_ARGS__)

static inline void InitializeListHead(LIST_ENTRY *h) { h->Flink = h->Blink = h; }
static inline BOOLEAN IsListEmpty(const LIST_ENTRY *h) { return h->Flink == h; }
static inline void RemoveEntryList(LIST_ENTRY *e) { e->Flink->Blink = e->Blink; e->Blink->Flink = e->Flink; }
static inline PLIST_ENTRY RemoveHeadList(LIST_ENTRY *h) { PLIST_ENTRY e = h->Flink; RemoveEntryList(e); return e; }
static inline void InsertTailList(LIST_ENTRY *h, LIST_ENTRY *e)
{
    e->Flink = h;
    e->Blink = h->Blink;
    h->Blink->Flink = e;
    h->Blink = e;
}
static inline void RtlInitUnicodeString(UNICODE_STRING *u, PCWSTR s) { u->Buffer = s; u->Length = 0; }

void test_log(const char *fmt, ...);

/* the registers (drvtest.c) */
ULONG READ_REGISTER_ULONG(const volatile ULONG *p);
void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v);

/* time, events and locks */
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *f);
ULONG64 KeQueryInterruptTime(void);
void KeStallExecutionProcessor(ULONG us);
KIRQL KeGetCurrentIrql(void);
enum { NotificationEvent, SynchronizationEvent };
enum { Executive };
enum { KernelMode, UserMode };
void KeInitializeEvent(KEVENT *e, int type, BOOLEAN state);
LONG KeSetEvent(KEVENT *e, KPRIORITY inc, BOOLEAN wait);
LONG KeResetEvent(KEVENT *e);
void KeClearEvent(KEVENT *e);
NTSTATUS KeWaitForSingleObject(void *o, int why, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout);
void KeFlushQueuedDpcs(void);
static inline void KeEnterCriticalRegion(void) {}
static inline void KeLeaveCriticalRegion(void) {}
static inline void KeRaiseIrql(KIRQL n, KIRQL *o) { (void)n; *o = 0; }
static inline void KeLowerIrql(KIRQL n) { (void)n; }
void KeAcquireSpinLockAtDpcLevel(KSPIN_LOCK *l);
void KeReleaseSpinLockFromDpcLevel(KSPIN_LOCK *l);
static inline void ExInitializeFastMutex(FAST_MUTEX *m) { m->Held = 0; }
void ExAcquireFastMutex(FAST_MUTEX *m);
void ExReleaseFastMutex(FAST_MUTEX *m);

/* spin locks at DISPATCH_LEVEL, threads (triotest.c) */
static inline void KeInitializeSpinLock(KSPIN_LOCK *l) { l->Held = 0; }
static inline void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *o) { l->Held++; *o = 0; }
static inline void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL o) { l->Held--; (void)o; }
typedef struct test_timer *PEX_TIMER;
typedef void EXT_CALLBACK(PEX_TIMER t, PVOID ctx);
#define EX_TIMER_HIGH_RESOLUTION 4u
PEX_TIMER ExAllocateTimer(EXT_CALLBACK *fn, PVOID ctx, ULONG attr);
BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID par);
BOOLEAN ExCancelTimer(PEX_TIMER t, PVOID par);
BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN cancel, BOOLEAN wait, PVOID par);
typedef struct test_thread *PKTHREAD;
typedef void KSTART_ROUTINE(PVOID);
extern PVOID test_thread_type;
#define PsThreadType (&test_thread_type)
NTSTATUS PsCreateSystemThread(HANDLE *h, ACCESS_MASK a, PVOID oa, HANDLE p, PVOID id, KSTART_ROUTINE *fn, PVOID ctx);
void PsTerminateSystemThread(NTSTATUS st);
NTSTATUS ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK a, PVOID type, int mode, PVOID *o, PVOID info);
NTSTATUS ZwWaitForSingleObject(HANDLE h, BOOLEAN alertable, LARGE_INTEGER *timeout);
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *t);
static inline NTSTATUS ZwClose(HANDLE h) { (void)h; return STATUS_SUCCESS; }

/* who asks */
typedef struct { PVOID ClientToken; int ImpersonationLevel; } SECURITY_SUBJECT_CONTEXT;
enum { SecurityImpersonation = 2 };
static inline int ExGetPreviousMode(void) { return UserMode; }
static inline void SeCaptureSubjectContext(SECURITY_SUBJECT_CONTEXT *s) { s->ClientToken = NULL; s->ImpersonationLevel = 0; }
#define SeLockSubjectContext(s) ((void)(s))
#define SeUnlockSubjectContext(s) ((void)(s))
#define SeReleaseSubjectContext(s) ((void)(s))
#define SeQuerySubjectContextToken(s) (s)
#define SeTokenIsAdmin(t) ((void)(t), TRUE)

/* memory */
PVOID ExAllocatePool2(ULONG64 flags, SIZE_T n, ULONG tag);
void ExFreePoolWithTag(PVOID p, ULONG tag);
PVOID MmAllocateContiguousNodeMemory(SIZE_T n, PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS hi, PHYSICAL_ADDRESS b, ULONG prot,
                                     ULONG node);
void MmFreeContiguousMemory(PVOID p);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID p);
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS hi, PHYSICAL_ADDRESS skip, SIZE_T n,
                             MEMORY_CACHING_TYPE ct, ULONG flags);
void MmFreePagesFromMdl(PMDL m);
PVOID MmMapLockedPagesSpecifyCache(PMDL m, int mode, MEMORY_CACHING_TYPE ct, PVOID at, ULONG bug, ULONG prio);
void MmUnmapLockedPages(PVOID va, PMDL m);
PMDL IoAllocateMdl(PVOID va, ULONG n, BOOLEAN second, BOOLEAN quota, PVOID irp);
void MmBuildMdlForNonPagedPool(PMDL m);
void IoFreeMdl(PMDL m);
static inline PPFN_NUMBER MmGetMdlPfnArray(PMDL m) { return m->Pfn; }
#define MmGetMdlVirtualAddress(m) ((m)->Va)
#define MmGetMdlByteOffset(m) ((ULONG)((ULONG_PTR)(m)->Va & (PAGE_SIZE - 1)))
#define MmGetMdlByteCount(m) ((m)->Pages << PAGE_SHIFT)

void RtlInitializeBitMap(RTL_BITMAP *b, PULONG buf, ULONG n);
void RtlClearAllBits(RTL_BITMAP *b);
void RtlSetBits(RTL_BITMAP *b, ULONG first, ULONG n);
void RtlClearBits(RTL_BITMAP *b, ULONG first, ULONG n);
ULONG RtlFindClearBitsAndSet(RTL_BITMAP *b, ULONG n, ULONG hint);

/* processes */
PEPROCESS PsGetCurrentProcess(void);
/* a thread has the same first word (triotest.c) */
#define ObReferenceObject(p) ((void)((PEPROCESS)(PVOID)(p))->Refs++)
#define ObDereferenceObject(p) ((void)((PEPROCESS)(PVOID)(p))->Refs--)
void KeStackAttachProcess(PEPROCESS p, KAPC_STATE *s);
void KeUnstackDetachProcess(KAPC_STATE *s);
typedef void PROCESS_NOTIFY(HANDLE parent, HANDLE id, BOOLEAN create);
NTSTATUS PsSetCreateProcessNotifyRoutine(PROCESS_NOTIFY *fn, BOOLEAN remove);

/* the registry, for the breadcrumbs: nothing is there and nothing is kept */
typedef struct { ULONG Type, DataLength; UCHAR Data[1]; } KEY_VALUE_PARTIAL_INFORMATION;
enum { KeyValuePartialInformation };
NTSTATUS ZwSetValueKey(HANDLE k, UNICODE_STRING *n, ULONG i, ULONG type, void *v, ULONG len);
NTSTATUS ZwQueryValueKey(HANDLE k, UNICODE_STRING *n, int c, void *v, ULONG len, ULONG *got);
NTSTATUS ZwFlushKey(HANDLE k);
typedef UNICODE_STRING *PUNICODE_STRING;

#endif
