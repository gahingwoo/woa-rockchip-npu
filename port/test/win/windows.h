/*
 * windows.h - as much of Windows as xport_d3dkmt.c and d3dkmt_min.h use, for
 *             the host test that runs them over the driver's own code
 *             (triokmt.c)
 *
 * One thread. A lock that is taken twice, or given back untaken, ends the
 * test: with one thread either is a mistake in the transport.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TEST_WINDOWS_H
#define TEST_WINDOWS_H

#include <stddef.h>
#include <stdint.h>

typedef unsigned int UINT, UINT32, ULONG, DWORD;
typedef int LONG, INT, BOOL, HRESULT;
typedef unsigned long long UINT64, ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef void *HANDLE, *HMODULE, *PVOID;
typedef const char *LPCSTR;
typedef void (*FARPROC)(void);
typedef struct { ULONG LowPart; LONG HighPart; } LUID;
typedef union { long long QuadPart; } LARGE_INTEGER;
typedef struct { ULONG Data1; unsigned short Data2, Data3; unsigned char Data4[8]; } GUID;
typedef const GUID *REFIID;
typedef struct { int Held; } SRWLOCK;
typedef struct { int Done; } INIT_ONCE, *PINIT_ONCE;

#define APIENTRY
#define CALLBACK
#define WINAPI
#define STDMETHODCALLTYPE
#define TRUE 1
#define FALSE 0
#define FAILED(h) ((h) < 0)
#define SUCCEEDED(h) ((h) >= 0)
#define SRWLOCK_INIT { 0 }
#define INIT_ONCE_STATIC_INIT { 0 }
#define WAIT_TIMEOUT 258u

void AcquireSRWLockExclusive(SRWLOCK *l);
void ReleaseSRWLockExclusive(SRWLOCK *l);
void AcquireSRWLockShared(SRWLOCK *l);
void ReleaseSRWLockShared(SRWLOCK *l);
static inline void InitializeSRWLock(SRWLOCK *l) { l->Held = 0; }
BOOL InitOnceExecuteOnce(INIT_ONCE *o, BOOL (*fn)(PINIT_ONCE, PVOID, PVOID *), PVOID p, PVOID *ctx);

BOOL QueryPerformanceFrequency(LARGE_INTEGER *f);
BOOL QueryPerformanceCounter(LARGE_INTEGER *c);
void Sleep(DWORD ms);
BOOL SwitchToThread(void);
void YieldProcessor(void);

HANDLE CreateEventW(void *sa, BOOL manual, BOOL state, const void *name);
BOOL CloseHandle(HANDLE h);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);

HMODULE LoadLibraryA(LPCSTR name);
FARPROC GetProcAddress(HMODULE m, LPCSTR name);

#define InterlockedIncrement(p) __sync_add_and_fetch((p), 1)
#define InterlockedExchangeAdd(p, v) __sync_fetch_and_add((p), (v))
#define InterlockedExchange(p, v) __sync_lock_test_and_set((p), (v))
#define MemoryBarrier() __sync_synchronize()

#endif
