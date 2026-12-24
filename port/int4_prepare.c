/*
 * int4_prepare.c - no int4 on the RK3576 without the model's step table
 *
 * int4 weights with plain steps can loop or answer nonsense (Qwen2.5-1.5B
 * Q4_0 on a TaishanPi 3M, 2026-12-24). charsiu takes the steps from a table:
 * the published one beside the model, or one it makes itself with
 * charsiu_calibrate, which it starts with fork(). There is no fork on
 * Windows, so the table was never made and the model ran plain.
 *
 * This stands in front of llama_load in charsiu_run and charsiu_serve (the
 * linker's --wrap). When int4 is asked for on an RK3576 and the model has no
 * table it does, before the model is loaded, so that it is in memory once:
 *
 *   1. make the table: charsiu_calibrate, the same program and rules as on
 *      Linux, once a model and a user. By itself only on a board with more
 *      than 4 GB and enough of it free; with 4 GB when the user asks;
 *   2. else int8 weights on the NPU, if they fit;
 *   3. else the CPU.
 *
 * Each says so. Plain int4 steps are used only when asked for:
 * CHARSIU_NPU_W4_ACLIP=0 ([npu] plain_int4 = yes in config.ini). The RK3588
 * needs nothing here: charsiu runs int8 there when a model has no table.
 *
 *   CHARSIU_ACLIP_SELFCAL    0 makes no table, 1 makes one with 4 GB too
 *                            ([npu] aclip_selfcal = no, yes)
 *   CHARSIU_ACLIP_DIR        where the tables are, NAME.MD5.aclip; without it
 *                            %LOCALAPPDATA%\charsiu\aclip
 *   CHARSIU_MEM_AVAIL_MB     stands in for the free memory (charsiu's own)
 *
 * Plain C, so that port/test/int4test.sh runs it on Linux.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "charsiu.h"
#include "charsiu_llm.h"
#include "spawn.h"

#define MB (1ull << 20)

/*
 * charsiu is getting a default of its own for int4 without a table (eight-bit
 * k and v, narrower groups). When the pinned charsiu has it, set this to 1:
 * steps 2 and 3 are then left to charsiu, and only making the table, the
 * choice of plain int4 and the names below stay here.
 */
#ifndef INT4_NO_TABLE_IS_CHARSIUS
#define INT4_NO_TABLE_IS_CHARSIUS 0
#endif

/*
 * Files that answer poorly with int4 weights even with a step table, and the
 * file of charsiu's list to take instead. By name and size: the name alone is
 * another author's file too.
 */
#ifndef POOR_QWEN_SIZE                   /* int4test.sh's stand-in is smaller */
#define POOR_QWEN_SIZE 1066227232ull
#endif
static const struct {
	const char *file;
	uint64_t size;
	const char *better;
} poor[] = {
	{ "qwen2.5-1.5b-instruct-q4_0.gguf", POOR_QWEN_SIZE, "qwen2.5-1.5b-q4" },
};

int __real_llama_load(struct llama_model *m, const char *path);
int __wrap_llama_load(struct llama_model *m, const char *path);

/*
 * What a step costs, a weight (parameter). Measured with CALIBRATE_PEAK by
 * port/test/calibrate.ps1 on Windows on Arm; the int8 figure is one byte a
 * weight on the device and the coefficients and scales beside it, with the
 * host's copy given back (charsiu's memory plan, src/membudget.c).
 */
#define CAL_BYTES       1.1
#define CAL_FIXED       (600 * MB)
#define SMALL_BOARD     (4608 * MB)     /* 4 GB and what firmware leaves of it */
#define INT8_BYTES      1.2
#define INT8_FIXED      (512 * MB)

static uint64_t mem_free(void)
{
	const char *e = getenv("CHARSIU_MEM_AVAIL_MB");

	return e && *e ? strtoull(e, NULL, 10) * MB : port_mem_available();
}

/* the weights int4 is about: every 2-D tensor, a tied head once */
static uint64_t weights_of(const char *path)
{
	struct gguf g;
	uint64_t w = 0;
	int head = 0;

	if (gguf_open(&g, path) < 0)
		return 0;
	for (uint64_t i = 0; i < g.n_tensors; i++)
		if (!strcmp(g.t[i].name, "output.weight"))
			head = 1;
	for (uint64_t i = 0; i < g.n_tensors; i++)
		if (g.t[i].n_dims == 2 && !(head && !strcmp(g.t[i].name, "token_embd.weight")))
			w += g.t[i].ne[0] * g.t[i].ne[1];
	gguf_close(&g);
	return w;
}

static void slashes(char *s)
{
#ifdef _WIN32
	for (; *s; s++)
		if (*s == '\\')
			*s = '/';
#else
	(void)s;
#endif
}

/* where the tables and charsiu's note of a model's md5 go for this user */
static void user_dirs(void)
{
#ifdef _WIN32
	const char *la = getenv("LOCALAPPDATA");
	char d[1024];

	if (!la || !*la)
		return;
	snprintf(d, sizeof(d), "%s/charsiu", la);
	slashes(d);
	mkdir(d, 0755);
	if (!getenv("CHARSIU_ACLIP_DIR")) {
		snprintf(d + strlen(d), sizeof(d) - strlen(d), "/aclip");
		setenv("CHARSIU_ACLIP_DIR", d, 1);
	}
	if (!getenv("XDG_CACHE_HOME") && !getenv("HOME")) {
		snprintf(d, sizeof(d), "%s/charsiu/cache", la);
		slashes(d);
		mkdir(d, 0755);
		setenv("XDG_CACHE_HOME", d, 1);
	}
#endif
	{
		const char *a = getenv("CHARSIU_ACLIP_DIR");
		char s[1024];

		if (!a || !*a)
			return;
		snprintf(s, sizeof(s), "%s", a);
		slashes(s);
		setenv("CHARSIU_ACLIP_DIR", s, 1);
		mkdir(s, 0755);
	}
}

/* 0 when the table was made */
static int calibrate(const char *path, const char *out)
{
	char dir[1024], exe[1100], why[256];
	const char *argv[5], *e = getenv("CHARSIU_CALIBRATE");
	unsigned long code = 1;

	if (e && *e) {
		snprintf(exe, sizeof(exe), "%s", e);
	} else {
		if (port_self_dir(dir, sizeof(dir)))
			snprintf(dir, sizeof(dir), ".");
#ifdef _WIN32
		snprintf(exe, sizeof(exe), "%s/charsiu_calibrate.exe", dir);
#else
		snprintf(exe, sizeof(exe), "%s/charsiu_calibrate", dir);
#endif
	}
	argv[0] = exe;
	argv[1] = path;
	argv[2] = "-o";
	argv[3] = out;
	argv[4] = NULL;
	fflush(stderr);
	if (port_spawn_wait(argv, &code, why, sizeof(why))) {
		fprintf(stderr, "charsiu: the int4 calibration could not start (%s); put this "
			"model's step table at %s\n", why, out);
		return -1;
	}
	if (code) {
		fprintf(stderr, "charsiu: the int4 calibration did not finish (status %lu)\n", code);
		return -1;
	}
	return 0;
}

/* what this file set for one model must not reach the next: /model starts the
 * program again with the environment it had */
static void undo(void)
{
	const char *was = getenv("CHARSIU_PORT_INT4");

	if (!was)
		return;
	if (!strcmp(was, "cpu")) {
		setenv("CHARSIU_NPU", "1", 1);
		setenv("CHARSIU_NPU_QUANT", "1", 1);
	}
	if (!strcmp(was, "table"))
		unsetenv("CHARSIU_NPU_W4_ACLIP");
	if (!strcmp(was, "int8"))
		unsetenv("CHARSIU_MEM_AVAIL_MB");
	setenv("CHARSIU_NPU_W4V", "1", 1);
	unsetenv("CHARSIU_PORT_INT4");
}

/* the published table, NAME.gguf.aclip: 1 it is this file's, 0 there is none,
 * -1 there is one for some other file */
static int beside(const char *path, const char *md5, uint64_t size)
{
	char t[1100];
	struct stat sb;

	snprintf(t, sizeof(t), "%s.aclip", path);
	if (stat(t, &sb))
		return 0;
	return charsiu_aclip_sealed_for(t, md5, size) ? -1 : 1;
}

static void prepare(const char *path)
{
	const char *w4 = getenv("CHARSIU_NPU_W4V"), *w4b = getenv("CHARSIU_NPU_W4");
	const char *grp = getenv("CHARSIU_NPU_W4_GROUP"), *ac = getenv("CHARSIU_NPU_W4_ACLIP");
	const char *base = strrchr(path, '/');
	char md5[33], out[1024];
	struct stat sb;
	uint64_t w, avail, need;
	const char *sc = getenv("CHARSIU_ACLIP_SELFCAL"), *better = NULL;
	int near;

	base = base ? base + 1 : path;
	if (!charsiu_env_flag("CHARSIU_NPU", 0) || charsiu_soc(NULL, 0) != CHARSIU_SOC_RK3576)
		return;
	if (!((w4 && *w4 && *w4 != '0') || (w4b && *w4b && *w4b != '0')))
		return;
	if (getenv("CHARSIU_W4_FILE"))
		return;
	if (ac) {
		if (!*ac || !strcmp(ac, "0"))
			fprintf(stderr, "charsiu: plain int4 steps, as asked for (CHARSIU_NPU_W4_ACLIP=0 or "
				"[npu] plain_int4); a model can loop or answer nonsense with them\n");
		return;
	}
	if (stat(path, &sb) || !(w = weights_of(path)) || charsiu_model_md5(path, md5))
		return;                 /* not a model: llama_load says why */
	near = beside(path, md5, (uint64_t)sb.st_size);
	if (near > 0)
		return;
	if (charsiu_aclip_cache_path(path, md5, out, sizeof(out)))
		out[0] = 0;
	if (out[0] && !charsiu_aclip_sealed_for(out, md5, (uint64_t)sb.st_size))
		goto have;

	for (size_t i = 0; i < sizeof(poor) / sizeof(poor[0]); i++)
		if (!strcasecmp(base, poor[i].file) && (uint64_t)sb.st_size == poor[i].size)
			better = poor[i].better;
	avail = mem_free();
	need = (uint64_t)((double)w * CAL_BYTES) + CAL_FIXED;
	if (better) {
		fprintf(stderr, "charsiu: %s answers poorly with int4 weights, with a step table "
			"too. The same model from charsiu's list does not: charsiu pull %s\n",
			base, better);
	} else if (!out[0]) {
		fprintf(stderr, "charsiu: no folder for an int4 step table (CHARSIU_ACLIP_DIR)\n");
	} else if (!charsiu_env_flag("CHARSIU_ACLIP_SELFCAL", 1)) {
		fprintf(stderr, "charsiu: %s has no int4 step table, and making one is off "
			"(CHARSIU_ACLIP_SELFCAL=0 or [npu] aclip_selfcal)\n", base);
	} else if (grp && *grp && strcmp(grp, "1024")) {
		fprintf(stderr, "charsiu: %s has no int4 step table, and one is made only for "
			"[npu] kslice = 1024\n", base);
	} else if (!(sc && *sc) && port_mem_total() && port_mem_total() < SMALL_BOARD) {
		fprintf(stderr, "charsiu: %s has no int4 step table. charsiu can make one, in "
			"about %.0f minutes and %llu MB of memory: [npu] aclip_selfcal = yes\n", base,
			(double)w * 330e-9 / 60.0 + 0.5, (unsigned long long)(need / MB));
	} else if (avail && avail < need) {
		fprintf(stderr, "charsiu: %s has no int4 step table, and making one takes about "
			"%llu MB of memory; %llu MB are free\n", base,
			(unsigned long long)(need / MB), (unsigned long long)(avail / MB));
	} else {
		/* an RK3576: 513 s for 1.7 G weights (TaishanPi 3M, Linux) */
		fprintf(stderr, "charsiu: %s has no int4 step table; making one now, once. That takes "
			"about %.0f minutes here. Stop charsiu to cancel it; [npu] aclip_selfcal = no "
			"runs without\n", base, (double)w * 330e-9 / 60.0 + 0.5);
		if (!calibrate(path, out) &&
		    !charsiu_aclip_sealed_for(out, md5, (uint64_t)sb.st_size))
			goto have;
	}

	if (INT4_NO_TABLE_IS_CHARSIUS) {
		/* and charsiu's own fork is not tried after ours */
		setenv("CHARSIU_ACLIP_SELFCAL", "0", 1);
		return;
	}
	avail = mem_free();
	need = (uint64_t)((double)w * INT8_BYTES) + INT8_FIXED;
	setenv("CHARSIU_NPU_W4V", "0", 1);
	unsetenv("CHARSIU_NPU_W4");
	if (!avail || avail >= need) {
		char mb[32];

		fprintf(stderr, "charsiu: no int4 step table: int8 weights on the NPU for this model\n");
		if (avail && !getenv("CHARSIU_MEM_AVAIL_MB")) {
			/* charsiu's memory plan reads /proc/meminfo; tell it, so
			 * that it gives the host's copy of the weights back */
			snprintf(mb, sizeof(mb), "%llu", (unsigned long long)(avail / MB));
			setenv("CHARSIU_MEM_AVAIL_MB", mb, 1);
		}
		setenv("CHARSIU_PORT_INT4", "int8", 1);
	} else {
		fprintf(stderr, "charsiu: no int4 step table, and int8 weights take about %llu MB; "
			"%llu MB are free: this model runs on the CPU\n",
			(unsigned long long)(need / MB), (unsigned long long)(avail / MB));
		setenv("CHARSIU_NPU", "0", 1);
		/* with this left on, the CPU imitates the NPU, slowly */
		unsetenv("CHARSIU_NPU_QUANT");
		setenv("CHARSIU_PORT_INT4", "cpu", 1);
	}
	return;
have:
	/* charsiu finds the table there itself, unless another file's lies
	 * beside the model */
	if (near < 0) {
		setenv("CHARSIU_NPU_W4_ACLIP", out, 1);
		setenv("CHARSIU_PORT_INT4", "table", 1);
	}
}

int __wrap_llama_load(struct llama_model *m, const char *path)
{
	char p[1024];

	if (snprintf(p, sizeof(p), "%s", path) >= (int)sizeof(p))
		return __real_llama_load(m, path);
	slashes(p);
	undo();
	user_dirs();
	prepare(p);
	return __real_llama_load(m, p);
}
