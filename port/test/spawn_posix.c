/*
 * spawn_posix.c - spawn.h on Linux, for port/test/int4test.sh
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "charsiu_llm.h"
#include "../spawn.h"

int port_spawn_wait(const char *const *argv, unsigned long *code, char *why, size_t whyn)
{
	int st;
	pid_t pid;

	if (access(argv[0], X_OK)) {
		snprintf(why, whyn, "%s", strerror(errno));
		return -1;
	}
	pid = fork();
	if (!pid) {
		execv(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		return -1;
	*code = WIFEXITED(st) ? (unsigned long)WEXITSTATUS(st) : 128;
	return 0;
}

int port_self_dir(char *out, size_t n)
{
	ssize_t l = readlink("/proc/self/exe", out, n - 1);
	char *s;

	if (l <= 0)
		return -1;
	out[l] = 0;
	s = strrchr(out, '/');
	*s = 0;
	return 0;
}

unsigned long long port_mem_available(void)
{
	return charsiu_mem_available();
}

/* INT4TEST_TOTAL_MB stands in for the machine */
unsigned long long port_mem_total(void)
{
	const char *e = getenv("INT4TEST_TOTAL_MB");

	return e ? strtoull(e, NULL, 10) << 20 : 8ull << 30;
}
