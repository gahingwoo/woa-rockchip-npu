/*
 * spawn_win.c - spawn.h on Windows
 *
 * The child goes into a job object that ends with this process, so stopping
 * charsiu (Ctrl+C, the desktop app's Stop, a kill) stops a calibration and
 * the passes it started. It shares this process's console, or has none: no
 * window appears either way.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "../spawn.h"

/* one argument, quoted so that the CRT's argv parser reads it back: 0, or -1 */
static int put_arg(char *cmd, size_t n, size_t *at, const char *a)
{
	size_t o = *at, bs = 0;

	if (o && o < n)
		cmd[o++] = ' ';
	if (o < n)
		cmd[o++] = '"';
	for (; *a; a++) {
		if (*a == '"') {
			for (bs++; bs; bs--)            /* 2n + 1 before a quote */
				if (o < n)
					cmd[o++] = '\\';
		}
		bs = *a == '\\' ? bs + 1 : 0;
		if (o < n)
			cmd[o++] = *a;
	}
	for (; bs; bs--)
		if (o < n)
			cmd[o++] = '\\';
	if (o + 1 >= n)
		return -1;
	cmd[o++] = '"';
	cmd[o] = 0;
	*at = o;
	return 0;
}

static void say_error(char *why, size_t n, DWORD err)
{
	size_t l;

	if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, err,
			    MAKELANGID(LANG_ENGLISH, SUBLANG_DEFAULT), why, (DWORD)n, NULL))
		snprintf(why, n, "Windows error %lu", (unsigned long)err);
	for (l = strlen(why); l && (why[l - 1] == '\n' || why[l - 1] == '\r' || why[l - 1] == '.'); l--)
		why[l - 1] = 0;
}

static HANDLE child_job(void)
{
	static HANDLE job;
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;

	if (job)
		return job;
	job = CreateJobObjectA(NULL, NULL);
	if (!job)
		return NULL;
	memset(&li, 0, sizeof(li));
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
	return job;
}

int port_spawn_wait(const char *const *argv, unsigned long *code, char *why, size_t whyn)
{
	char cmd[16384];
	size_t at = 0;
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	HANDLE job = child_job(), h[3];
	DWORD flags = CREATE_SUSPENDED, ec = 1;
	int i;

	for (i = 0; argv[i]; i++)
		if (put_arg(cmd, sizeof(cmd), &at, argv[i])) {
			snprintf(why, whyn, "the command line is too long");
			return -1;
		}
	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	h[0] = GetStdHandle(STD_INPUT_HANDLE);
	h[1] = GetStdHandle(STD_OUTPUT_HANDLE);
	h[2] = GetStdHandle(STD_ERROR_HANDLE);
	for (i = 0; i < 3; i++)
		if (h[i] && h[i] != INVALID_HANDLE_VALUE)
			SetHandleInformation(h[i], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = h[0];
	si.hStdOutput = h[1];
	si.hStdError = h[2];
	if (!GetConsoleCP())            /* no console to share: make none */
		flags |= CREATE_NO_WINDOW;
	if (!CreateProcessA(argv[0], cmd, NULL, NULL, TRUE, flags, NULL, NULL, &si, &pi)) {
		say_error(why, whyn, GetLastError());
		return -1;
	}
	if (!job || !AssignProcessToJobObject(job, pi.hProcess)) {
		say_error(why, whyn, GetLastError());
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return -1;
	}
	ResumeThread(pi.hThread);
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &ec);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	*code = ec;
	return 0;
}

int port_self_dir(char *out, size_t n)
{
	DWORD l = GetModuleFileNameA(NULL, out, (DWORD)n);
	char *p, *cut = NULL;

	if (!l || l >= n)
		return -1;
	for (p = out; *p; p++)
		if (*p == '\\' || *p == '/') {
			*p = '/';
			cut = p;
		}
	if (!cut)
		return -1;
	*cut = 0;
	return 0;
}

unsigned long long port_mem_available(void)
{
	MEMORYSTATUSEX ms;

	ms.dwLength = sizeof(ms);
	if (!GlobalMemoryStatusEx(&ms))
		return 0;
	/* ullAvailPhys counts the file cache, which gives way; ullAvailPageFile
	 * is what this process may still commit */
	return ms.ullAvailPhys < ms.ullAvailPageFile ? ms.ullAvailPhys : ms.ullAvailPageFile;
}

unsigned long long port_mem_total(void)
{
	MEMORYSTATUSEX ms;

	ms.dwLength = sizeof(ms);
	return GlobalMemoryStatusEx(&ms) ? ms.ullTotalPhys : 0;
}
