/*
 * pagebw.c - what the CPU reads from DRAM, from 4 KB and from 2 MB pages
 *
 *   pagebw [SECONDS]      1 and 4 threads on the big cores (CPUs 4 to 7)
 *
 * If 2 MB pages read much faster, the page tables or scattered memory hold
 * the reader back; if both are slow, the memory or the bus in front of it.
 * 2 MB pages need "Lock pages in memory", which SYSTEM has.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <arm_neon.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define TOTAL (256u << 20)

struct rd {
	const uint8_t *p;
	size_t n;
	int cpu;
	double secs, gbs;
	uint32_t sink;
};

static double now(void)
{
	LARGE_INTEGER c, f;

	QueryPerformanceCounter(&c);
	QueryPerformanceFrequency(&f);
	return (double)c.QuadPart / (double)f.QuadPart;
}

static DWORD WINAPI reader(void *v)
{
	struct rd *r = v;
	uint64_t passes = 0;
	uint32x4_t a = vdupq_n_u32(0), b = a, c = a, d = a;
	double t0, t;

	SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << r->cpu);
	t0 = now();
	do {
		for (size_t i = 0; i + 64 <= r->n; i += 64) {
			a = vaddq_u32(a, vld1q_u32((const uint32_t *)(r->p + i)));
			b = vaddq_u32(b, vld1q_u32((const uint32_t *)(r->p + i + 16)));
			c = vaddq_u32(c, vld1q_u32((const uint32_t *)(r->p + i + 32)));
			d = vaddq_u32(d, vld1q_u32((const uint32_t *)(r->p + i + 48)));
		}
		passes++;
		t = now();
	} while (t - t0 < r->secs);
	r->sink = vaddvq_u32(vaddq_u32(vaddq_u32(a, b), vaddq_u32(c, d)));
	r->gbs = (double)passes * (double)r->n / (t - t0) / 1e9;
	return 0;
}

static void run(const char *what, const uint8_t *p, int nt, double secs)
{
	struct rd r[4];
	HANDLE h[4];
	double sum = 0;
	uint32_t sink = 0;

	for (int i = 0; i < nt; i++) {
		size_t part = TOTAL / (size_t)nt;

		r[i] = (struct rd){ p + (size_t)i * part, part, 4 + i, secs, 0, 0 };
		h[i] = CreateThread(NULL, 0, reader, &r[i], 0, NULL);
		if (!h[i])
			exit(1);
	}
	WaitForMultipleObjects((DWORD)nt, h, TRUE, INFINITE);
	for (int i = 0; i < nt; i++) {
		sum += r[i].gbs;
		sink += r[i].sink;
		CloseHandle(h[i]);
	}
	printf("%s, %d thread%s: %.2f GB/s (sink %08x)\n", what, nt, nt == 1 ? "" : "s", sum, sink);
}

static int lock_privilege(void)
{
	HANDLE t;
	TOKEN_PRIVILEGES tp = { .PrivilegeCount = 1 };
	int ok;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t))
		return 0;
	tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	ok = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid) &&
	     AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
	CloseHandle(t);
	return ok;
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 2.0;
	uint8_t *s = VirtualAlloc(NULL, TOTAL, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	uint8_t *l = NULL;

	if (!s)
		return 1;
	memset(s, 0x5a, TOTAL);
	if (lock_privilege())
		l = VirtualAlloc(NULL, TOTAL, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
	if (l)
		memset(l, 0x5a, TOTAL);
	else
		printf("no 2 MB pages: error %lu\n", GetLastError());
	for (int k = 0; k < 3; k++)
		for (int nt = 1; nt <= 4; nt += 3) {
			run("4 KB pages", s, nt, secs);
			if (l)
				run("2 MB pages", l, nt, secs);
		}
	return 0;
}
