/*
 * calibrate_win.c - charsiu's tools/charsiu_calibrate.c on Windows
 *
 * charsiu_calibrate runs its two passes in forked children, so that each
 * starts from a clean environment and clean statics. Here a pass is this
 * program started again as
 *
 *   charsiu_calibrate --pass N MODEL TMPDIR [TEXTFILE]
 *
 * which does what the forked child does: its own output into
 * TMPDIR/passN.log, the progress line to the caller's stderr, run_pass().
 * charsiu's source is compiled unchanged: the names it calls are given other
 * meanings around the #include (fork, waitpid; system, which shows a failed
 * pass's log; rename, which on Windows does not replace a file; strrchr,
 * because a path here may have \ between its names).
 *
 * port/test/calibrate.ps1 checks on Windows on Arm that the table comes out
 * byte for byte as on Linux.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../spawn.h"

static int pass_start(int pass, const char *model, const char *tmp, const char *text, size_t tlen);
static int pass_wait(int *st);
static int show_log(const char *log);
int charsiu_compat_replace(const char *from, const char *to);
void charsiu_compat_peak_memory(const char *model, int pass);

static char *last_sep(const char *s, int c)
{
	char *a = strrchr(s, c), *b = c == '/' ? strrchr(s, '\\') : NULL;

	return !a || (b && b > a) ? b : a;
}

#define main            calibrate_main
#define fork()          pass_start(pass, model, tmp, text, tlen)
#define waitpid(p, s, o) pass_wait(s)
#define system(cmd)     show_log(log)
#define rename(a, b)    charsiu_compat_replace(a, b)
#define strrchr(s, c)   last_sep(s, c)
#include "../../external/charsiu/tools/charsiu_calibrate.c"
#undef main
#undef fork
#undef waitpid
#undef system
#undef rename
#undef strrchr

static int pass_status;

/* fork() and the child's life: the pid the source expects, or -1 */
static int pass_start(int pass, const char *model, const char *tmp, const char *text, size_t tlen)
{
	char dir[4096], self[4200], n[8], tf[4300] = "", why[256];
	const char *argv[7];
	unsigned long code = 1;

	if (port_self_dir(dir, sizeof(dir)))
		return -1;
	snprintf(self, sizeof(self), "%s/charsiu_calibrate.exe", dir);
	snprintf(n, sizeof(n), "%d", pass);
	argv[0] = self;
	argv[1] = "--pass";
	argv[2] = n;
	argv[3] = model;
	argv[4] = tmp;
	argv[5] = argv[6] = NULL;
	if (tlen != sizeof(calib_txt) || memcmp(text, calib_txt, tlen)) {
		FILE *f;

		snprintf(tf, sizeof(tf), "%s/text", tmp);
		f = fopen(tf, "wb");
		if (!f || fwrite(text, 1, tlen, f) != tlen || fclose(f))
			return -1;
		argv[5] = tf;
	}
	if (port_spawn_wait(argv, &code, why, sizeof(why))) {
		fprintf(stderr, "charsiu_calibrate: pass %d could not start (%s)\n", pass, why);
		code = 127;
	}
	if (tf[0])
		remove(tf);
	/* an exit code past a byte is an NTSTATUS: the pass crashed */
	pass_status = code > 255 ? 11 : (int)(code << 8);
	return 1;
}

static int pass_wait(int *st)
{
	*st = pass_status;
	return 1;
}

static int show_log(const char *log)
{
	FILE *f = fopen(log, "rb");
	char buf[2048];
	size_t n;

	if (!f)
		return 1;
	if (fseek(f, -(long)sizeof(buf), SEEK_END))
		rewind(f);
	n = fread(buf, 1, sizeof(buf), f);
	fwrite(buf, 1, n, stderr);
	fclose(f);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 5 && !strcmp(argv[1], "--pass")) {
		int pass = atoi(argv[2]), prog = dup(2), fd;
		char log[4200], *text = (char *)calib_txt;
		size_t tlen = sizeof(calib_txt);

		if (argc > 5) {
			FILE *f = fopen(argv[5], "rb");
			long n;

			if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) <= 0)
				return 2;
			rewind(f);
			text = malloc((size_t)n + 1);
			if (!text || fread(text, 1, (size_t)n, f) != (size_t)n)
				return 2;
			fclose(f);
			text[n] = 0;
			tlen = (size_t)n;
		} else {
			text = malloc(tlen + 1);
			if (!text)
				return 2;
			memcpy(text, calib_txt, tlen);
			text[tlen] = 0;
		}
		snprintf(log, sizeof(log), "%s/pass%d.log", argv[4], pass);
		fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			fflush(stderr);
			dup2(fd, 1);
			dup2(fd, 2);
			close(fd);
		}
		fd = run_pass(pass, argv[3], argv[4], text, tlen, prog);
		charsiu_compat_peak_memory(argv[3], pass);
		return fd;
	}
	return calibrate_main(argc, argv);
}
