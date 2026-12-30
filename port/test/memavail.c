/*
 * memavail.c - does compat_win.c's MemAvailable count what it may count?
 *
 *   memavail.exe BIGFILE        (512 MB of it is used)
 *
 * charsiu_compat_mem_available() is ullAvailPhys and the pages of mapped files
 * that are in this process's working set. This checks, on Windows:
 *
 *   1. a mapping counts by the pages that are resident, not by its size;
 *   2. no page counts twice: when Windows takes the pages out of the working
 *      set they go to the standby list, which is in ullAvailPhys, and the sum
 *      stays;
 *   3. private memory is not available, whatever is mapped beside it;
 *   4. nor is a shared section that is not a file: it has nowhere to go but
 *      the page file.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <psapi.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define MB (1024ull * 1024)
#define SIZE (512 * MB)

unsigned long long charsiu_compat_mem_available(void);
FILE *charsiu_compat_fopen(const char *path, const char *mode);
int charsiu_compat_replace(const char *from, const char *to);

static int bad;
static volatile unsigned sink;

static double phys(void)
{
	MEMORYSTATUSEX ms;

	ms.dwLength = sizeof(ms);
	GlobalMemoryStatusEx(&ms);
	return ms.ullAvailPhys / (double)MB;
}

/* what is added to ullAvailPhys, the least of a few reads: other programs move it */
static double added(void)
{
	double v = 1e9;

	for (int i = 0; i < 5; i++) {
		double a = phys(), s = charsiu_compat_mem_available() / (double)MB, b = phys();
		double d = s - (a < b ? a : b);

		if (d < v)
			v = d;
		Sleep(20);
	}
	return v;
}

static void check(const char *what, double got, double want, double slack)
{
	int ok = got >= want - slack && got <= want + slack;

	printf("%s  %s: %.0f MB, %.0f expected\n", ok ? "ok  " : "FAIL", what, got, want);
	bad += !ok;
}

static void touch(const unsigned char *p, unsigned long long n)
{
	for (unsigned long long i = 0; i < n; i += 4096)
		sink += p[i];
}

int main(int argc, char **argv)
{
	unsigned char *p, *q;
	double base, sum0, sum1, a0, us;
	LARGE_INTEGER f, t0, t1;
	HANDLE h;
	int fd;

	if (argc < 2 || (fd = open(argv[1], O_RDONLY)) < 0) {
		fprintf(stderr, "usage: memavail FILE (512 MB or more)\n");
		return 2;
	}
	base = added();
	p = mmap(NULL, SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED)
		return 2;
	check("512 MB mapped, not read", added() - base, 0, 16);
	touch(p, SIZE / 2);
	check("256 MB of it read", added() - base, 256, 24);
	touch(p, SIZE);
	check("all of it read", added() - base, 512, 32);

	/* out of the working set, onto the standby list */
	sum0 = charsiu_compat_mem_available() / (double)MB;
	a0 = phys();
	SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
	Sleep(500);
	sum1 = charsiu_compat_mem_available() / (double)MB;
	check("trimmed: nothing is added any more", added(), 0, 32);
	check("trimmed: ullAvailPhys took the pages", phys() - a0, 512, 160);
	check("trimmed: the sum moved by", sum1 - sum0, 0, 160);

	touch(p, SIZE);
	a0 = added();
	sum0 = charsiu_compat_mem_available() / (double)MB;
	q = VirtualAlloc(NULL, 300 * MB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!q)
		return 2;
	check("300 MB private, not used yet: added stays", added(), a0, 32);
	memset(q, 1, 300 * MB);
	sum1 = charsiu_compat_mem_available() / (double)MB;
	check("300 MB private: the sum fell by", sum0 - sum1, 300, 160);
	check("300 MB private: added stays", added(), a0, 32);
	VirtualFree(q, 0, MEM_RELEASE);

	h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)(300 * MB), NULL);
	q = h ? MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0) : NULL;
	if (!q)
		return 2;
	a0 = added();
	memset(q, 1, 300 * MB);
	check("a 300 MB section that is no file: added stays", added(), a0, 32);
	UnmapViewOfFile(q);

	/* a look at /proc/meminfo gives the file's pages back (compat_win.c) */
	touch(p, SIZE);
	{
		FILE *mi = charsiu_compat_fopen("/proc/meminfo", "r");

		if (!mi)
			return 2;
		fclose(mi);
	}
	check("/proc/meminfo read: the file is out of the working set", added(), base, 32);
	touch(p, SIZE);

	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	for (int i = 0; i < 20; i++)
		sink += (unsigned)charsiu_compat_mem_available();
	QueryPerformanceCounter(&t1);
	us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart / 20;
	printf("one read takes %.0f us with 512 MB mapped (charsiu reads it before each tensor)\n", us);
	munmap(p, SIZE);
	check("unmapped", added(), base, 16);
	/* a cache that is written again takes the old file's place */
	{
		FILE *o = fopen("replace.old", "wb"), *n = fopen("replace.new", "wb");
		int size = 0;

		if (!o || !n)
			return 2;
		fputs("old", o);
		fputs("newer", n);
		fclose(o);
		fclose(n);
		check("a file takes another's place", charsiu_compat_replace("replace.new", "replace.old"), 0, 0);
		o = fopen("replace.old", "rb");
		while (o && fgetc(o) != EOF)
			size++;
		if (o)
			fclose(o);
		remove("replace.old");
		check("and it is the new one", size, 5, 0);
	}
	printf(bad ? "memavail: %d checks failed\n" : "memavail: all passed\n", bad);
	return bad ? 1 : 0;
}
