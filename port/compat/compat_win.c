/*
 * compat_win.c - the POSIX pieces charsiu needs, on Windows
 *
 * mmap of a model file, CPU affinity, the crash note, and binary stdio:
 * everything charsiu reads and prints is bytes, as on Linux, so its output
 * redirected to a file compares byte for byte with the Linux run.
 *
 * M7: the CPU topology charsiu reads from sysfs, the hold it takes through
 * /dev/cpu_dma_latency, and faster mutexes and condition variables (see
 * stdio.h, fcntl.h and pthread.h here for what each one replaces).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00    /* Windows 10: CPU sets, process power throttling */
#endif
/* this file is where the M7 wrappers live, so it sees the real calls */
#define CHARSIU_COMPAT_NO_SYNC
#define CHARSIU_COMPAT_NO_FOPEN
#define CHARSIU_COMPAT_NO_ACCESS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <powerbase.h>
#include <psapi.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <sys/statvfs.h>
#include <sys/auxv.h>
#include "cpu_topo.h"

static long env_num(const char *name, long dflt)
{
	const char *e = getenv(name);

	return e && *e ? atol(e) : dflt;
}

/* --------------------------------------------- the generic timer, EL0 */

/*
 * charsiu 0.2's pool reads the ARM generic timer straight from user mode
 * (llama.c pool_ticks: MRS CNTVCT_EL0, and CNTFRQ_EL0 for its rate).
 * Windows on Arm normally lets user mode do that (CNTKCTL_EL1.EL0VCTEN).
 * Where a kernel did not, either MRS would be an illegal instruction at the
 * pool's first dispatch. So a handler stands by, last in the chain and
 * free unless it fires: it answers the two reads from QueryPerformance-
 * Counter and its frequency, which are the same clock's ticks, and steps
 * over the instruction. The constructor tries one read; if that needed the
 * handler, CHARSIU_POOL_FAST defaults to 0 (its spin reads the timer in a
 * loop, and an exception a read would make it slower than the old pool).
 */
#define MRS_CNTVCT 0xd53be040u          /* mrs xN, cntvct_el0 */
#define MRS_CNTFRQ 0xd53be000u          /* mrs xN, cntfrq_el0 */

static volatile LONG timer_emulated;

static LONG CALLBACK timer_emulate(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	CONTEXT *c = ep->ContextRecord;
	unsigned insn, rt;
	LARGE_INTEGER v;

	if (code != STATUS_ILLEGAL_INSTRUCTION && code != STATUS_PRIVILEGED_INSTRUCTION)
		return EXCEPTION_CONTINUE_SEARCH;
	insn = *(const volatile unsigned *)(uintptr_t)c->Pc;
	if ((insn & ~0x1fu) == MRS_CNTVCT)
		QueryPerformanceCounter(&v);
	else if ((insn & ~0x1fu) == MRS_CNTFRQ)
		QueryPerformanceFrequency(&v);
	else
		return EXCEPTION_CONTINUE_SEARCH;
	rt = insn & 0x1fu;
	if (rt < 31)
		c->X[rt] = (DWORD64)v.QuadPart;
	c->Pc += 4;
	InterlockedIncrement(&timer_emulated);
	return EXCEPTION_CONTINUE_EXECUTION;
}

/*
 * CHARSIU_COMPAT_DLL (onnx/): the code is a guest in another program, so none
 * of what follows may run at load: no exception handler that outlives the DLL,
 * no console code page, no binary stdio, no crash filter.
 */
#ifndef CHARSIU_COMPAT_DLL
__attribute__((constructor)) static void compat_timer(void)
{
	unsigned long long t;

	if (!AddVectoredExceptionHandler(0, timer_emulate))
		return;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
	(void)t;
	if (timer_emulated && !getenv("CHARSIU_POOL_FAST"))
		_putenv_s("CHARSIU_POOL_FAST", "0");
}

/*
 * SPECULATION OFF BY DEFAULT HERE. charsiu 0.2 turns it on (auto) on the
 * strength of the CM5 under Linux, where a verify pass is cheap. On the
 * TaishanPi under Windows, 2026-11-28, Llama-3.2-1B, 64 tokens: 18.43 /
 * 18.85 / 18.86 tok/s with it against 19.92 without, same text. A verify
 * pass is a batched call, and each batched call here pays the Windows
 * SUBMIT and WAIT, so the draft rarely earns its verify. CHARSIU_SPEC set
 * in the environment (or [extra] in config.ini) still wins.
 */
__attribute__((constructor)) static void compat_spec(void)
{
	if (!getenv("CHARSIU_SPEC"))
		_putenv_s("CHARSIU_SPEC", "0");
}

/* ------------------------------------------------------ binary stdio */

__attribute__((constructor)) static void compat_binary_stdio(void)
{
	_fmode = _O_BINARY;
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
	_setmode(_fileno(stderr), _O_BINARY);
	/* the console shows charsiu's UTF-8 as UTF-8 (a file gets the bytes anyway) */
	SetConsoleOutputCP(CP_UTF8);
	/* and a conversation typed into it reaches the model as UTF-8, not in
	 * the console's own code page (936 on a Chinese Windows) */
	SetConsoleCP(CP_UTF8);
}
#endif /* CHARSIU_COMPAT_DLL */

/* -------------------------------------------------------------- mmap */

/*
 * charsiu 0.4's CPU kernels (src/cpukern.c) keep their repacked weights in
 * anonymous mappings of 64 MiB and more. Here that is VirtualAlloc; the
 * pages are committed at once (MAP_NORESERVE has no meaning to Windows) and
 * take memory as they are written. munmap has to know such a region from a
 * file view, so their addresses are kept.
 */
#define ANON_MAX 256
static void *anon_at[ANON_MAX];
static SRWLOCK anon_lock = SRWLOCK_INIT;

static void *anon_map(size_t len)
{
	void *p = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	int i;

	if (!p) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	AcquireSRWLockExclusive(&anon_lock);
	for (i = 0; i < ANON_MAX && anon_at[i]; i++)
		;
	if (i < ANON_MAX)
		anon_at[i] = p;
	ReleaseSRWLockExclusive(&anon_lock);
	if (i == ANON_MAX) {            /* nowhere to remember it: not mapped */
		VirtualFree(p, 0, MEM_RELEASE);
		errno = ENOMEM;
		return MAP_FAILED;
	}
	return p;
}

/* 1 if addr was an anonymous mapping, which is now released */
static int anon_unmap(void *addr)
{
	int i, hit = 0;

	AcquireSRWLockExclusive(&anon_lock);
	for (i = 0; i < ANON_MAX; i++)
		if (anon_at[i] == addr && addr) {
			anon_at[i] = NULL;
			hit = 1;
			break;
		}
	ReleaseSRWLockExclusive(&anon_lock);
	if (hit)
		VirtualFree(addr, 0, MEM_RELEASE);
	return hit;
}

/*
 * The views of files, for charsiu_compat_mem_available(): a model, its vision
 * tower, weight caches. One too many is only not counted there.
 */
#define VIEW_MAX 32
static struct { const char *at; size_t len; } views[VIEW_MAX];
static SRWLOCK view_lock = SRWLOCK_INIT;

static void view_note(void *addr, size_t len)
{
	int i;

	AcquireSRWLockExclusive(&view_lock);
	for (i = 0; i < VIEW_MAX && views[i].at != (len ? NULL : addr); i++)
		;
	if (i < VIEW_MAX) {
		views[i].at = len ? addr : NULL;
		views[i].len = len;
	}
	ReleaseSRWLockExclusive(&view_lock);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, long long off)
{
	HANDLE fh, mh;
	DWORD protect, access;
	void *p;

	(void)addr;
	if ((flags & MAP_ANONYMOUS) && len)
		return anon_map(len);
	if (fd < 0 || len == 0) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	fh = (HANDLE)_get_osfhandle(fd);
	if (fh == INVALID_HANDLE_VALUE) {
		errno = EBADF;
		return MAP_FAILED;
	}
	if (prot & PROT_WRITE) {
		protect = (flags & MAP_PRIVATE) ? PAGE_WRITECOPY : PAGE_READWRITE;
		access = (flags & MAP_PRIVATE) ? FILE_MAP_COPY : FILE_MAP_WRITE;
	} else {
		protect = PAGE_READONLY;
		access = FILE_MAP_READ;
	}
	mh = CreateFileMappingA(fh, NULL, protect, 0, 0, NULL);
	if (!mh) {
		errno = EACCES;
		return MAP_FAILED;
	}
	p = MapViewOfFile(mh, access, (DWORD)((unsigned long long)off >> 32), (DWORD)off, len);
	CloseHandle(mh);        /* the view holds the section */
	if (!p) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	view_note(p, len);
	return p;
}

int munmap(void *addr, size_t len)
{
	(void)len;
	if (anon_unmap(addr))
		return 0;
	view_note(addr, 0);
	return UnmapViewOfFile(addr) ? 0 : -1;
}

/* ------------------------------------------------- an idle-class thread */

/*
 * charsiu 0.4's background repack thread (src/cpukern.c, bg_main) asks for
 * SCHED_IDLE, so that it never takes a core from a decode. Here that is the
 * lowest thread priority; any other policy goes to winpthreads as before.
 */
#undef pthread_setschedparam
int charsiu_compat_setschedparam(pthread_t t, int policy, const struct sched_param *param)
{
	if (policy == SCHED_IDLE && pthread_equal(t, pthread_self()))
		return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE) ? 0 : EPERM;
	return pthread_setschedparam(t, policy, param);
}

/* ---------------------------------------------------------- affinity */

/*
 * ONE CORE A THREAD (CHARSIU_WIN_OWN_CORE, default 0; charsiu.ps1 turns it on
 * for an RK3588, and a TaishanPi 3M gained nothing from it). charsiu gives the thread
 * that decodes and its pool one mask, the fast cores, and leaves the rest to
 * the scheduler. Windows parks fast cores it believes are not needed and then
 * runs the four threads on two of them: 19 tokens a second instead of 35 on a
 * TaishanPi 4M, in two runs of five (2026-12-30). A thread tied to one core
 * wakes that core. So the caller gets the first core of its mask and each pool
 * thread the next (rkx_own_cpu, cpu_topo.h); a mask of every core, the
 * prompt's, stays as it is. charsiu is told the mask it asked for, because it
 * reads it back to restore it. When Windows refuses the one core, the thread
 * gets the whole mask, as before.
 */
static struct { DWORD tid; int idx; unsigned long long mask; } own[64];
static int nown, nworkers;
static SRWLOCK own_lock = SRWLOCK_INIT;

static unsigned long long proc_mask(void)
{
	DWORD_PTR proc = 0, sys = 0;

	return GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) ? (unsigned long long)proc : 0;
}

/* the entry of a thread, made if there is room; idx < 0 keeps the one it has. Lock held. */
static int own_entry(DWORD tid, int idx)
{
	int i;

	for (i = 0; i < nown && own[i].tid != tid; i++)
		;
	if (i == nown) {
		if (nown == (int)(sizeof(own) / sizeof(own[0])))
			return -1;
		nown++;
		own[i].tid = tid;
		own[i].idx = -1;
	}
	if (idx >= 0)
		own[i].idx = idx;
	return i;
}

/* off, too, when the user chose the CPUs (charsiu's own variables): then the
 * threads are where the user put them, and Windows moves them in there */
static int own_on(void)
{
	static int on = -1;

	if (on < 0)
		on = env_num("CHARSIU_WIN_OWN_CORE", 0) && !getenv("CHARSIU_CPUS") &&
		     !getenv("CHARSIU_POOL_CPUS") && !getenv("CHARSIU_AFFINITY");
	return on;
}

/* th gets mask, or its own core of it; idx: 0 the caller, 1.. the pool, -1 as before */
static int own_set(HANDLE th, unsigned long long mask, int idx)
{
	unsigned long long use = mask;
	int i;

	if (own_on()) {
		AcquireSRWLockExclusive(&own_lock);
		i = own_entry(GetThreadId(th), idx);
		if (i >= 0) {
			own[i].mask = mask;
			use = rkx_own_cpu(mask, proc_mask(), own[i].idx);
		}
		ReleaseSRWLockExclusive(&own_lock);
	}
	if (SetThreadAffinityMask(th, (DWORD_PTR)use))
		return 0;
	/* not that core: the mask that was asked for, as without all this */
	return use != mask && SetThreadAffinityMask(th, (DWORD_PTR)mask) ? 0 : -1;
}

/* a thread's own mask, as Linux's calls return it (not the process's) */
static int thread_mask(HANDLE th, cpu_set_t *set)
{
	GROUP_AFFINITY ga;
	DWORD tid = GetThreadId(th);
	int i;

	AcquireSRWLockShared(&own_lock);
	for (i = 0; i < nown && own[i].tid != tid; i++)
		;
	set->bits = i < nown ? own[i].mask : 0;
	ReleaseSRWLockShared(&own_lock);
	if (set->bits)
		return 0;
	memset(&ga, 0, sizeof(ga));
	if (!GetThreadGroupAffinity(th, &ga) || !ga.Mask)
		return -1;
	set->bits = (unsigned long long)ga.Mask;
	return 0;
}

int sched_setaffinity(int pid, size_t size, const cpu_set_t *set)
{
	(void)size;
	if (pid != 0 || !set->bits) {
		errno = EINVAL;
		return -1;
	}
	return own_set(GetCurrentThread(), set->bits, 0);
}

int sched_getaffinity(int pid, size_t size, cpu_set_t *set)
{
	(void)size;
	if (pid != 0 || thread_mask(GetCurrentThread(), set)) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

int sched_getcpu(void)
{
	return (int)GetCurrentProcessorNumber();
}

int pthread_setaffinity_np(pthread_t t, size_t size, const cpu_set_t *set)
{
	(void)size;
	if (!set->bits)
		return EINVAL;
	return own_set(pthread_gethandle(t), set->bits, -1) ? EINVAL : 0;
}

int pthread_getaffinity_np(pthread_t t, size_t size, cpu_set_t *set)
{
	(void)size;
	return thread_mask(pthread_gethandle(t), set) ? EINVAL : 0;
}

/*
 * A Linux thread starts with its creator's CPU mask; a Windows thread starts
 * with the process's. charsiu pins the calling thread and then makes its
 * pool, and on the RK3588 it counts on the workers staying where the caller
 * is (llama.c pool_start, keep_fast), so the mask is handed on here. The
 * threads made under a narrowed mask are the pool, counted for their cores.
 */
int charsiu_compat_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
	cpu_set_t me;
	unsigned long long proc = proc_mask();
	int idx, r = pthread_create(t, a, fn, arg);

	if (r || !env_num("CHARSIU_WIN_SYSFS", 1))
		return r;
	if (!sched_getaffinity(0, sizeof(me), &me) && proc && me.bits != proc) {
		AcquireSRWLockExclusive(&own_lock);
		idx = ++nworkers;
		ReleaseSRWLockExclusive(&own_lock);
		(void)own_set(pthread_gethandle(*t), me.bits, idx);
	}
	return 0;
}

/* ---------------------------------------------- sys/auxv.h: SDOT or not */

#ifndef PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE
#define PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE 43
#endif

unsigned long getauxval(unsigned long type)
{
	if (type != AT_HWCAP)
		return 0;
	return IsProcessorFeaturePresent(PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE) ? HWCAP_ASIMDDP : 0;
}

/* -------------------------------------------------------- crash note */

/* device_rknpu.c: the last stage charsiu_note() recorded */
extern const char *volatile charsiu_note_what;
extern volatile unsigned long charsiu_note_a, charsiu_note_b;

static LONG WINAPI note_crash(EXCEPTION_POINTERS *ep)
{
	char buf[320];
	int n;
	DWORD w = 0;

	n = snprintf(buf, sizeof(buf), "\ncharsiu: died in %s (%lu, %lu) exception 0x%08lx at %p\n",
		     charsiu_note_what ? charsiu_note_what : "?", charsiu_note_a, charsiu_note_b,
		     (unsigned long)ep->ExceptionRecord->ExceptionCode,
		     ep->ExceptionRecord->ExceptionAddress);
	if (n > 0)
		WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, (DWORD)n, &w, NULL);
	return EXCEPTION_CONTINUE_SEARCH;       /* Windows Error Reporting still gets it */
}

#ifndef CHARSIU_COMPAT_DLL
void charsiu_port_crash_handler_install(void)
{
	SetUnhandledExceptionFilter(note_crash);
}
#endif

/* ----------------------------------------------------------- sysconf */

long sysconf(int name)
{
	SYSTEM_INFO si;

	switch (name) {
	case _SC_NPROCESSORS_CONF:
	case _SC_NPROCESSORS_ONLN:
		return (long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	case _SC_PAGESIZE:
		GetSystemInfo(&si);
		return (long)si.dwPageSize;
	default:
		errno = EINVAL;
		return -1;
	}
}

/* ============================================================== M7 */

/* ------------------------------------------- the CPUs, as sysfs says them */

/*
 * Per logical processor: a "clock" in kHz that charsiu only compares, to
 * find the fast cluster (it prints scaling_cur_freq, never this). The
 * order is decided by, first to differ between processors:
 *
 *   1. the scheduler's EfficiencyClass, if the firmware set one (MADT GICC;
 *      edk2-rk3576 leaves it 0 on every core today);
 *   2. the core type from MIDR_EL1 (the registry's "CP 4000"): a big Arm
 *      core over a little one. An A72 at 1608 MHz is faster than an A53 at
 *      2016, so this outranks the clock;
 *   3. Windows' own maximum clock (CallNtPowerInformation, else ~MHz).
 *
 * cpu_topo.h turns the rank into cpu_capacity and answers the paths.
 */
#define CPU_MAX RK_CPU_MAX

typedef struct {
	ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
} rk_ppi;                               /* PROCESSOR_POWER_INFORMATION */

static struct {
	int done;
	struct rk_cpus t;
	ULONG max_idle;                 /* the deepest idle state Windows has, 0 = one state */
	unsigned midr[CPU_MAX];
} cpus;

static int midr_rank(unsigned midr)
{
	static const unsigned short big[] = { 0xD07, 0xD08, 0xD09, 0xD0A, 0xD0B, 0xD0C, 0xD0D,
					      0xD0E, 0xD40, 0xD41, 0xD44, 0xD47, 0xD48, 0xD4B,
					      0xD4D, 0xD4E, 0xD81, 0xD82, 0xD87 };
	unsigned part = (midr >> 4) & 0xFFF, i;

	if (((midr >> 24) & 0xFF) != 0x41)      /* not an Arm Ltd core: no opinion */
		return 0;
	for (i = 0; i < sizeof(big) / sizeof(big[0]); i++)
		if (part == big[i])
			return 1;
	return 0;
}

static void cpus_read(void)
{
	rk_ppi ppi[CPU_MAX];
	BYTE eff[CPU_MAX];
	int i, n, effdiff = 0;
	ULONG len = 0;

	if (cpus.done)
		return;
	cpus.done = 1;
	n = (int)GetActiveProcessorCount(0);
	if (n > CPU_MAX)
		n = CPU_MAX;
	cpus.t.n = n;
	memset(ppi, 0, sizeof(ppi));
	memset(eff, 0, sizeof(eff));
	(void)CallNtPowerInformation(ProcessorInformation, NULL, 0, ppi, (ULONG)(n * sizeof(ppi[0])));

	GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
	if (len) {
		BYTE *buf = malloc(len);

		if (buf && GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len, &len,
						      GetCurrentProcess(), 0)) {
			ULONG at = 0;

			while (at < len) {
				PSYSTEM_CPU_SET_INFORMATION c = (PSYSTEM_CPU_SET_INFORMATION)(buf + at);

				if (c->Type == CpuSetInformation && c->CpuSet.Group == 0 &&
				    c->CpuSet.LogicalProcessorIndex < CPU_MAX)
					eff[c->CpuSet.LogicalProcessorIndex] = c->CpuSet.EfficiencyClass;
				at += c->Size;
			}
		}
		free(buf);
	}
	for (i = 0; i < n; i++) {
		char key[96];
		HKEY h;
		DWORD mhz = 0, sz = sizeof(mhz);
		ULONGLONG midr = 0;
		DWORD qsz = sizeof(midr);

		snprintf(key, sizeof(key), "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\%d", i);
		if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_READ, &h) == ERROR_SUCCESS) {
			RegQueryValueExA(h, "~MHz", NULL, NULL, (BYTE *)&mhz, &sz);
			RegQueryValueExA(h, "CP 4000", NULL, NULL, (BYTE *)&midr, &qsz);
			RegCloseKey(h);
		}
		cpus.midr[i] = (unsigned)midr;
		cpus.t.khz[i] = (long)(ppi[i].MaxMhz ? ppi[i].MaxMhz : mhz ? mhz : 1000) * 1000;
		cpus.t.cur_khz[i] = (long)(ppi[i].CurrentMhz ? ppi[i].CurrentMhz : mhz) * 1000;
		if (ppi[i].MaxIdleState > cpus.max_idle)
			cpus.max_idle = ppi[i].MaxIdleState;
		if (i && eff[i] != eff[0])
			effdiff = 1;
	}
	for (i = 0; i < n; i++)
		cpus.t.rank[i] = effdiff ? (int)eff[i] : midr_rank(cpus.midr[i]);
	rk_cpus_settle(&cpus.t);
}

/* a FILE* reading `text`, through a pipe: the CRT has no fmemopen */
static FILE *text_file(const char *text)
{
	int fd[2];
	size_t len = strlen(text);
	FILE *f;

	if (_pipe(fd, 4096, _O_BINARY))
		return NULL;
	if (_write(fd[1], text, (unsigned)len) != (int)len) {
		_close(fd[0]);
		_close(fd[1]);
		return NULL;
	}
	_close(fd[1]);
	f = _fdopen(fd[0], "rb");
	if (!f)
		_close(fd[0]);
	return f;
}

/* rk_cpu_file(), or "no such CPU file" with CHARSIU_WIN_SYSFS=0 */
static int cpu_file(const char *path, char *buf, size_t n)
{
	if (strncmp(path, RK_CPU_ROOT, sizeof(RK_CPU_ROOT) - 1))
		return -1;
	if (!env_num("CHARSIU_WIN_SYSFS", 1))
		return 0;
	cpus_read();
	return rk_cpu_file(&cpus.t, path, buf, n);
}

/* ------------------------------------------------------- /proc/meminfo */

/*
 * What a program can still use without paging, as Linux's MemAvailable means
 * it. ullAvailPhys counts free pages and the standby list, which is the file
 * cache, but not the pages of a mapped file while they are in some process's
 * working set, and charsiu reads the whole model through a mapping: 1 GB of
 * clean pages that Windows takes back when it needs them would look used.
 *
 * So the pages of our own file views that are in our working set are added.
 * Only those: a page Windows took out of it is on the standby list and in
 * ullAvailPhys already, and private memory, the NPU's buffers and shared
 * sections that are no file do not give way. Every 16th page is asked about.
 * test/memavail.c checks all of it on Windows.
 */
#define VIEW_STEP 16

static unsigned long long views_resident(void)
{
	PSAPI_WORKING_SET_EX_INFORMATION w[512];
	unsigned long long pages = 0;
	int i;

	AcquireSRWLockShared(&view_lock);
	for (i = 0; i < VIEW_MAX; i++) {
		size_t at = 0;

		while (views[i].at && at < views[i].len) {
			int n = 0, k;

			for (; n < 512 && at < views[i].len; n++, at += VIEW_STEP * 4096)
				w[n].VirtualAddress = (void *)(views[i].at + at);
			if (!K32QueryWorkingSetEx(GetCurrentProcess(), w, (DWORD)(n * sizeof(w[0]))))
				break;
			for (k = 0; k < n; k++)
				pages += w[k].VirtualAttributes.Valid && w[k].VirtualAttributes.Shared;
		}
	}
	ReleaseSRWLockShared(&view_lock);
	return pages * VIEW_STEP * 4096;
}

static unsigned long long mem_available(unsigned long long mapped)
{
	MEMORYSTATUSEX ms;

	ms.dwLength = sizeof(ms);
	if (!GlobalMemoryStatusEx(&ms))
		return 0;
	return ms.ullAvailPhys + mapped < ms.ullTotalPhys ? ms.ullAvailPhys + mapped : ms.ullTotalPhys;
}

unsigned long long charsiu_compat_mem_available(void)
{
	return mem_available(views_resident());
}

/*
 * The pages of a model file leave the working set once its tensors are on
 * their way to the NPU: 600 MB for Qwen3-0.6B Q8_0 that Windows counted as in
 * use, on a board with 4 GB, for a file that is read once. They go to the
 * standby list, so a page that is wanted again comes back without the disk.
 * VirtualUnlock on pages nobody locked does exactly that, and "fails".
 * CHARSIU_WIN_GIVE_BACK=0 leaves them where they are.
 */
static void views_give_back(void)
{
	int i;

	if (!env_num("CHARSIU_WIN_GIVE_BACK", 1))
		return;
	AcquireSRWLockShared(&view_lock);
	for (i = 0; i < VIEW_MAX; i++)
		if (views[i].at)
			VirtualUnlock((void *)views[i].at, views[i].len);
	ReleaseSRWLockShared(&view_lock);
}

/*
 * The same for /proc/meminfo, which charsiu reads before every tensor it hands
 * to the NPU, 197 times for Qwen3-0.6B. The walk over the mapped files is 7 ms
 * on a TaishanPi 3M: 1.5 s in front of the first answer. So it is kept for a
 * quarter of a second; what Windows has free is read every time.
 */
static unsigned long long mem_available_recent(void)
{
	static volatile LONG64 walked, resident;
	LONG64 now = (LONG64)GetTickCount64() + 1, last = walked;

	if (!last || now - last > 250) {
		views_give_back();
		InterlockedExchange64(&resident, (LONG64)views_resident());
		InterlockedExchange64(&walked, now);
	}
	return mem_available((unsigned long long)resident);
}

/*
 * charsiu decides from this file what fits (src/membudget.c): whether its own
 * copy of the weights is given back once they are in NPU memory, how many
 * layers go to the NPU, when to stop. Without the file it keeps everything,
 * and Qwen2.5-1.5B Q4_0 used up a TaishanPi 3M's 4 GB (2026-12-25).
 * CHARSIU_MEM_BUDGET=0 turns the plan off, as on Linux.
 */
/*
 * WHAT WINDOWS MAKES ROOM FOR. Free pages and the standby list are not all a
 * program gets: Windows pages idle programs out for it, and Linux with no swap
 * does not. charsiu.ps1 lets the plan count on CHARSIU_WIN_PAGEABLE_MB of that
 * on an RK3576 (0 without it), as long as the page file has room for twice as
 * much. SmolLM2-1.7B needs 1444 MB on a TaishanPi 3M: with 1213 MB free it ran
 * whole on the NPU at 12 tokens a second when nothing asked, and at 3 on the
 * CPU when the plan believed that it did not fit.
 */
static unsigned long long pageable(const MEMORYSTATUSEX *ms)
{
	long mb = env_num("CHARSIU_WIN_PAGEABLE_MB", 0);
	unsigned long long want = mb > 0 ? (unsigned long long)mb << 20 : 0;

	return ms->ullAvailPageFile / 2 < want ? ms->ullAvailPageFile / 2 : want;
}

static int meminfo_file(const char *path, char *buf, size_t n)
{
	MEMORYSTATUSEX ms;
	unsigned long long avail;

	if (strcmp(path, "/proc/meminfo"))
		return 0;
	ms.dwLength = sizeof(ms);
	if (!GlobalMemoryStatusEx(&ms))
		return 0;
	avail = mem_available_recent() + pageable(&ms);
	if (avail > ms.ullTotalPhys)
		avail = ms.ullTotalPhys;
	snprintf(buf, n, "MemTotal:       %llu kB\nMemAvailable:   %llu kB\n",
		 (unsigned long long)ms.ullTotalPhys >> 10, avail >> 10);
	return 1;
}

FILE *charsiu_compat_fopen(const char *path, const char *mode)
{
	char buf[128];
	int r = cpu_file(path, buf, sizeof(buf));

	if (r < 0 && meminfo_file(path, buf, sizeof(buf)))
		return text_file(buf);
	if (r < 0)
		return fopen(path, mode);
	if (!r || !buf[0]) {
		errno = r ? EISDIR : ENOENT;
		return NULL;
	}
	return text_file(buf);
}

/* unistd.h: charsiu 0.3 asks whether cpuN is there before it reads it */
int charsiu_compat_access(const char *path, int mode)
{
	char buf[64];
	int r = cpu_file(path, buf, sizeof(buf));

	if (r < 0)
		return (access)(path, mode);
	if (!r) {
		errno = ENOENT;
		return -1;
	}
	return 0;
}

/* ------------------------------------------------ /dev/cpu_dma_latency */

/*
 * What charsiu's hold becomes here, for as long as the process lives:
 *
 *   - power throttling off for this process (SetProcessInformation,
 *     PROCESS_POWER_THROTTLING_EXECUTION_SPEED with the state 0): Windows
 *     does not run its threads as EcoQoS, which on a heterogeneous machine
 *     means the little cores at their lowest clock;
 *   - the system timer at 1 ms (timeBeginPeriod), which bounds how long a
 *     CPU stays in one idle stretch and how late a sleeping thread wakes.
 *
 * What it cannot become is Linux's PM QoS bound: Windows has no per-process
 * idle-state latency limit. On this firmware it does not need one, because
 * without the "CPU Idle States" setup option there is no _LPI and Windows
 * idles in WFI only, which is what the 100 us bound leaves Linux; the line
 * below says how many idle states Windows reports, and m7-bench's
 * short-idle arm (the processor idle-disable power setting) is the control.
 *
 * CHARSIU_RKNPU_QOS=0 skips both (the open still succeeds, so charsiu's
 * message is the same); CHARSIU_NPU_IDLE=1 keeps charsiu from asking.
 */
typedef UINT (WINAPI *time_period_fn)(UINT);

static void qos_hold(void)
{
	static int held;
	PROCESS_POWER_THROTTLING_STATE ps;
	int thr, tim = 0;
	HMODULE wm;

	if (held++)
		return;
	if (!env_num("CHARSIU_RKNPU_QOS", 1)) {
		fprintf(stderr, "charsiu (Windows): CHARSIU_RKNPU_QOS=0, the CPU hold does nothing here\n");
		return;
	}
	memset(&ps, 0, sizeof(ps));
	ps.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	ps.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
	ps.StateMask = 0;
	thr = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof(ps)) != 0;
	wm = LoadLibraryA("winmm.dll");
	if (wm) {
		time_period_fn tbp = (time_period_fn)(void (*)(void))GetProcAddress(wm, "timeBeginPeriod");

		tim = tbp && tbp(1) == 0;      /* TIMERR_NOERROR; ended by the process's exit */
	}
	cpus_read();
	fprintf(stderr, "charsiu (Windows): the CPU hold is power throttling %s and a %s timer; "
		"Windows reports %lu idle state%s past the first%s\n",
		thr ? "off" : "unchanged (refused)", tim ? "1 ms" : "default",
		(unsigned long)cpus.max_idle, cpus.max_idle == 1 ? "" : "s",
		cpus.max_idle ? " (the firmware's _LPI: m7-bench's short-idle arm is the control)"
			      : " (WFI only, which is what Linux's 100 us bound allows)");
}

int charsiu_compat_open(const char *path, int flags, ...)
{
	int mode = 0;

	if (flags & _O_CREAT) {
		va_list ap;

		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	if (path && !strcmp(path, "/dev/cpu_dma_latency")) {
		int fd = _open("NUL", _O_RDWR | _O_BINARY | _O_NOINHERIT);

		if (fd >= 0)
			qos_hold();
		return fd;
	}
	return _open(path, flags, mode);
}

/* ------------------------------------- mutexes and condition variables */

/*
 * mode 1: SRW locks and condition variables, with a spin (pthread.h);
 * mode 2: winpthreads. Chosen once, before any object is used, so every
 * object lives in one world.
 */
static volatile LONG sync_mode;
static long spin_us = -1;
static LONGLONG qpc_per_us;

static int sync_srw(void)
{
	LONG m = sync_mode;

	if (!m) {
		const char *e = getenv("CHARSIU_WIN_SYNC");
		LARGE_INTEGER f;

		m = e && !strcmp(e, "pthread") ? 2 : 1;
		spin_us = env_num("CHARSIU_WIN_SPIN_US", 0);   /* board-measured, docs/dev/performance.md */
		QueryPerformanceFrequency(&f);
		qpc_per_us = f.QuadPart / 1000000 ? f.QuadPart / 1000000 : 1;
		InterlockedCompareExchange(&sync_mode, m, 0);
		m = sync_mode;
	}
	return m == 1;
}

typedef struct {
	SRWLOCK lock;
} cmx;

typedef struct {
	CONDITION_VARIABLE cv;
	volatile LONG seq;              /* bumped by every signal, under the mutex */
} ccv;

/* the object behind a pthread_mutex_t / pthread_cond_t, made on first use
 * (0 and winpthreads' static initialisers, all negative, mean "not yet") */
static void *obj_get(intptr_t *slot, size_t size)
{
	intptr_t v = *slot;
	void *o;

	if (v > 0)
		return (void *)v;
	o = calloc(1, size);
	if (!o)
		abort();
	if (size == sizeof(cmx))
		InitializeSRWLock(&((cmx *)o)->lock);
	else
		InitializeConditionVariable(&((ccv *)o)->cv);
	if ((intptr_t)InterlockedCompareExchangePointer((PVOID *)slot, o, (PVOID)v) != v)
		free(o);                /* another thread made it first */
	return (void *)*slot;
}

#define MX(m) ((cmx *)obj_get((intptr_t *)(m), sizeof(cmx)))
#define CV(c) ((ccv *)obj_get((intptr_t *)(c), sizeof(ccv)))

int charsiu_mx_init(pthread_mutex_t *m, const pthread_mutexattr_t *a)
{
	if (!sync_srw())
		return pthread_mutex_init(m, a);
	*m = 0;
	(void)MX(m);
	return 0;
}

int charsiu_mx_destroy(pthread_mutex_t *m)
{
	if (!sync_srw())
		return pthread_mutex_destroy(m);
	if (*m > 0)
		free((void *)*m);
	*m = 0;
	return 0;
}

int charsiu_mx_lock(pthread_mutex_t *m)
{
	if (!sync_srw())
		return pthread_mutex_lock(m);
	AcquireSRWLockExclusive(&MX(m)->lock);
	return 0;
}

int charsiu_mx_trylock(pthread_mutex_t *m)
{
	if (!sync_srw())
		return pthread_mutex_trylock(m);
	return TryAcquireSRWLockExclusive(&MX(m)->lock) ? 0 : EBUSY;
}

int charsiu_mx_unlock(pthread_mutex_t *m)
{
	if (!sync_srw())
		return pthread_mutex_unlock(m);
	ReleaseSRWLockExclusive(&MX(m)->lock);
	return 0;
}

int charsiu_cv_init(pthread_cond_t *c, const pthread_condattr_t *a)
{
	if (!sync_srw())
		return pthread_cond_init(c, a);
	*c = 0;
	(void)CV(c);
	return 0;
}

int charsiu_cv_destroy(pthread_cond_t *c)
{
	if (!sync_srw())
		return pthread_cond_destroy(c);
	if (*c > 0)
		free((void *)*c);
	*c = 0;
	return 0;
}

/*
 * The spin. With the mutex held the waiter reads the signal count, lets the
 * mutex go and watches the count for up to CHARSIU_WIN_SPIN_US; a signal in
 * that window is a wake-up without a trip through the scheduler. Otherwise
 * it takes the mutex back and, if the count has still not moved, sleeps.
 * No signal can be lost between that check and the sleep, because a signal
 * needs the mutex to move the count (every caller in charsiu holds it) and
 * SleepConditionVariableSRW lets the mutex go only once the waiter is
 * queued. Returning after a signal that was meant for another waiter is a
 * spurious wake-up, which every pthread_cond_wait caller already allows.
 */
int charsiu_cv_wait(pthread_cond_t *c, pthread_mutex_t *m)
{
	ccv *v;
	cmx *x;
	LONG s;

	if (!sync_srw())
		return pthread_cond_wait(c, m);
	v = CV(c);
	x = MX(m);
	s = v->seq;
	if (spin_us > 0) {
		LARGE_INTEGER t0, t;
		LONGLONG limit = spin_us * qpc_per_us;
		unsigned k = 0;

		ReleaseSRWLockExclusive(&x->lock);
		QueryPerformanceCounter(&t0);
		for (;;) {
			if (v->seq != s)
				break;
			__asm__ __volatile__("yield" ::: "memory");
			if ((++k & 63) == 0) {
				QueryPerformanceCounter(&t);
				if (t.QuadPart - t0.QuadPart > limit)
					break;
			}
		}
		AcquireSRWLockExclusive(&x->lock);
		if (v->seq != s)
			return 0;
	}
	SleepConditionVariableSRW(&v->cv, &x->lock, INFINITE, 0);
	return 0;
}

int charsiu_cv_signal(pthread_cond_t *c)
{
	ccv *v;

	if (!sync_srw())
		return pthread_cond_signal(c);
	v = CV(c);
	InterlockedIncrement(&v->seq);
	WakeConditionVariable(&v->cv);
	return 0;
}

int charsiu_cv_broadcast(pthread_cond_t *c)
{
	ccv *v;

	if (!sync_srw())
		return pthread_cond_broadcast(c);
	v = CV(c);
	InterlockedIncrement(&v->seq);
	WakeAllConditionVariable(&v->cv);
	return 0;
}

/* ------------------------------------------------------------- futex */

/*
 * charsiu 0.2's fast pool (llama.c, CHARSIU_POOL_FAST) parks its workers
 * with futex(FUTEX_WAIT_PRIVATE) on the dispatch generation and wakes them
 * with FUTEX_WAKE_PRIVATE; the caller parks on the fan-in count the same
 * way. WaitOnAddress is that call: it returns at once if the word no longer
 * holds the value, and a wake of the address releases it. Spurious returns
 * are allowed by both, and the pool re-reads the word after each. Only the
 * futex number and these two operations; anything else is ENOSYS.
 */
#include <sys/syscall.h>
#include <linux/futex.h>

long syscall(long number, ...)
{
	va_list ap;
	unsigned *addr;
	int op;
	unsigned val;

	if (number != SYS_futex) {
		errno = ENOSYS;
		return -1;
	}
	va_start(ap, number);
	addr = va_arg(ap, unsigned *);
	op = va_arg(ap, int);
	val = va_arg(ap, unsigned);
	va_end(ap);
	switch (op & ~FUTEX_PRIVATE_FLAG) {
	case FUTEX_WAIT:
		if (!WaitOnAddress((volatile VOID *)addr, &val, sizeof(val), INFINITE)) {
			errno = EAGAIN;
			return -1;
		}
		return 0;
	case FUTEX_WAKE:
		if (val == 1)
			WakeByAddressSingle((PVOID)addr);
		else if (val)
			WakeByAddressAll((PVOID)addr);
		return 0;
	default:
		errno = ENOSYS;
		return -1;
	}
}

/* ---------------------------------------------------- charsiu 0.3 pieces */

/* signal.h: sigaction through signal(); a SA_SIGINFO handler gets NULLs */
static void (*sig_info_fn[32])(int, siginfo_t *, void *);
static struct sigaction sig_cur[32];

static void sig_info_tramp(int sig)
{
	if (sig >= 0 && sig < 32 && sig_info_fn[sig])
		sig_info_fn[sig](sig, NULL, NULL);
}

int charsiu_compat_sigaction(int sig, const struct sigaction *sa, struct sigaction *old)
{
	if (sig < 0 || sig >= 32) {
		errno = EINVAL;
		return -1;
	}
	if (old)
		*old = sig_cur[sig];
	if (!sa)
		return 0;
	sig_cur[sig] = *sa;
	/* the CRT knows SIGINT, SIGILL, SIGFPE, SIGSEGV, SIGTERM, SIGBREAK, SIGABRT */
	if (sig != SIGINT && sig != SIGILL && sig != SIGFPE && sig != SIGSEGV && sig != SIGTERM &&
	    sig != SIGBREAK && sig != SIGABRT)
		return 0;
	if (sa->sa_flags & SA_SIGINFO) {
		sig_info_fn[sig] = sa->sa_sigaction;
		signal(sig, sig_info_tramp);
	} else {
		signal(sig, sa->sa_handler);
	}
	return 0;
}

/* sys/statvfs.h */
int statvfs(const char *path, struct statvfs *st)
{
	ULARGE_INTEGER avail, total, freeb;

	if (!GetDiskFreeSpaceExA(path, &avail, &total, &freeb)) {
		errno = ENOENT;
		return -1;
	}
	st->f_bsize = st->f_frsize = 1;
	st->f_blocks = total.QuadPart;
	st->f_bfree = freeb.QuadPart;
	st->f_bavail = avail.QuadPart;
	return 0;
}

/* unistd.h: pread with an explicit offset, so two threads never race on the
 * file position (ReadFile with an OVERLAPPED offset on a synchronous handle) */
long long charsiu_compat_pread(int fd, void *buf, size_t n, long long off)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	OVERLAPPED ov;
	DWORD got = 0;

	if (h == INVALID_HANDLE_VALUE) {
		errno = EBADF;
		return -1;
	}
	if (n > 0x40000000u)
		n = 0x40000000u;
	memset(&ov, 0, sizeof(ov));
	ov.Offset = (DWORD)off;
	ov.OffsetHigh = (DWORD)((unsigned long long)off >> 32);
	if (!ReadFile(h, buf, (DWORD)n, &got, &ov)) {
		if (GetLastError() == ERROR_HANDLE_EOF)
			return 0;
		errno = EIO;
		return -1;
	}
	return (long long)got;
}

/* stdio.h: getline */
long long charsiu_compat_getline(char **line, size_t *cap, FILE *f)
{
	size_t n = 0;
	int c;

	if (!line || !cap) {
		errno = EINVAL;
		return -1;
	}
	if (!*line || !*cap) {
		*cap = 128;
		*line = (char *)malloc(*cap);
		if (!*line)
			return -1;
	}
	while ((c = fgetc(f)) != EOF) {
		if (n + 2 > *cap) {
			char *p = (char *)realloc(*line, *cap * 2);

			if (!p)
				return -1;
			*line = p;
			*cap *= 2;
		}
		(*line)[n++] = (char)c;
		if (c == '\n')
			break;
	}
	if (!n)
		return -1;
	(*line)[n] = '\0';
	return (long long)n;
}

/* ------------------------------------------------- sockets (sys/socket.h) */

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT    0x40000000      /* as compat/sys/socket.h */
#endif

static int sock_errno(void)
{
	switch (WSAGetLastError()) {
	case WSAEWOULDBLOCK:    return EAGAIN;
	case WSAEINTR:          return EINTR;
	case WSAEADDRINUSE:     return EADDRINUSE;
	case WSAECONNRESET:     return ECONNRESET;
	case WSAETIMEDOUT:      return ETIMEDOUT;
	case WSAEINVAL:         return EINVAL;
	case WSAEACCES:         return EACCES;
	default:                return EIO;
	}
}

static SOCKET sock_of(int fd)
{
	return (SOCKET)_get_osfhandle(fd);
}

/* a Winsock socket as a CRT descriptor, or -1 (the socket is closed) */
static int sock_wrap(SOCKET s)
{
	int fd;

	if (s == INVALID_SOCKET) {
		errno = sock_errno();
		return -1;
	}
	fd = _open_osfhandle((intptr_t)s, _O_RDWR | _O_BINARY);
	if (fd < 0) {
		closesocket(s);
		errno = EMFILE;
	}
	return fd;
}

int charsiu_compat_socket(int af, int type, int proto)
{
	static int started;
	WSADATA wd;

	if (!started) {
		if (WSAStartup(MAKEWORD(2, 2), &wd)) {
			errno = EIO;
			return -1;
		}
		started = 1;
	}
	/* no WSA_FLAG_OVERLAPPED: the CRT's ReadFile and WriteFile then work on it */
	return sock_wrap(WSASocketW(af, type, proto, NULL, 0, 0));
}

int charsiu_compat_bind(int fd, const struct sockaddr *a, int len)
{
	if ((bind)(sock_of(fd), a, len)) {
		errno = sock_errno();
		return -1;
	}
	return 0;
}

int charsiu_compat_listen(int fd, int backlog)
{
	if ((listen)(sock_of(fd), backlog)) {
		errno = sock_errno();
		return -1;
	}
	return 0;
}

int charsiu_compat_accept(int fd, struct sockaddr *a, socklen_t *len)
{
	int l = len ? (int)*len : 0;
	SOCKET s = (accept)(sock_of(fd), a, len ? &l : NULL);

	if (len)
		*len = (socklen_t)l;
	return sock_wrap(s);
}

/* SO_RCVTIMEO and SO_SNDTIMEO: a struct timeval on Linux, milliseconds here */
int charsiu_compat_setsockopt(int fd, int level, int opt, const void *v, socklen_t len)
{
	if (level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO) && len >= (socklen_t)sizeof(struct timeval)) {
		const struct timeval *tv = (const struct timeval *)v;
		DWORD ms = (DWORD)(tv->tv_sec * 1000 + tv->tv_usec / 1000);

		v = &ms;
		len = sizeof(ms);
		if ((setsockopt)(sock_of(fd), level, opt, (const char *)v, len)) {
			errno = sock_errno();
			return -1;
		}
		return 0;
	}
	if ((setsockopt)(sock_of(fd), level, opt, (const char *)v, (int)len)) {
		errno = sock_errno();
		return -1;
	}
	return 0;
}

int charsiu_compat_getsockopt(int fd, int level, int opt, void *v, socklen_t *len)
{
	int l = (int)*len;

	if ((getsockopt)(sock_of(fd), level, opt, (char *)v, &l)) {
		errno = sock_errno();
		return -1;
	}
	*len = (socklen_t)l;
	return 0;
}

long long charsiu_compat_recv(int fd, void *buf, size_t n, int flags)
{
	SOCKET s = sock_of(fd);
	u_long on = 1, off = 0;
	int r, nb = (flags & MSG_DONTWAIT) != 0;

	if (nb)
		ioctlsocket(s, FIONBIO, &on);
	r = (recv)(s, (char *)buf, (int)(n > 0x7fffffff ? 0x7fffffff : n), flags & ~MSG_DONTWAIT);
	if (r < 0)
		errno = sock_errno();
	if (nb)
		ioctlsocket(s, FIONBIO, &off);
	return r;
}

long long charsiu_compat_send(int fd, const void *buf, size_t n, int flags)
{
	int r = (send)(sock_of(fd), (const char *)buf, (int)(n > 0x7fffffff ? 0x7fffffff : n), flags);

	if (r < 0)
		errno = sock_errno();
	return r;
}

int charsiu_compat_shutdown(int fd, int how)
{
	if ((shutdown)(sock_of(fd), how)) {
		errno = sock_errno();
		return -1;
	}
	return 0;
}

/* ------------------------- charsiu_calibrate: flock, dprintf, rename, peak */

#include <sys/file.h>

/* the lock goes with the descriptor, as on Linux */
int flock(int fd, int op)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	OVERLAPPED o;

	memset(&o, 0, sizeof(o));
	if (h == INVALID_HANDLE_VALUE) {
		errno = EBADF;
		return -1;
	}
	if (op & LOCK_UN)
		return UnlockFileEx(h, 0, 1, 0, &o) ? 0 : -1;
	if (LockFileEx(h, (op & LOCK_EX ? LOCKFILE_EXCLUSIVE_LOCK : 0) |
			  (op & LOCK_NB ? LOCKFILE_FAIL_IMMEDIATELY : 0), 0, 1, 0, &o))
		return 0;
	errno = EWOULDBLOCK;
	return -1;
}

int dprintf(int fd, const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return n;
	if (n > (int)sizeof(buf) - 1)
		n = (int)sizeof(buf) - 1;
	return _write(fd, buf, (unsigned)n);
}

/* rename(2): the target may exist */
int charsiu_compat_replace(const char *from, const char *to)
{
	if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING))
		return 0;
	errno = EACCES;
	return -1;
}

/* CALIBRATE_PEAK=FILE: what a pass of the calibrator held at most,
 * a line a pass; int4_prepare.c's numbers come from it */
void charsiu_compat_peak_memory(const char *model, int pass)
{
	const char *out = getenv("CALIBRATE_PEAK");
	PROCESS_MEMORY_COUNTERS pc;
	FILE *f;

	if (!out || !*out || !K32GetProcessMemoryInfo(GetCurrentProcess(), &pc, sizeof(pc)))
		return;
	f = fopen(out, "ab");
	if (!f)
		return;
	fprintf(f, "pass %d: commit %llu MB, working set %llu MB at most (%s)\n", pass,
		(unsigned long long)pc.PeakPagefileUsage >> 20,
		(unsigned long long)pc.PeakWorkingSetSize >> 20, model);
	fclose(f);
}
