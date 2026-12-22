/*
 * npucachetest.c - npu_cache_test.exe: are cached NPU buffers exact?
 *
 *   npu_cache_test [seconds, default 300] [seed]
 *   npu_cache_test live [seconds, default 60] [processes, 3] [cores, 3] [lanes, 2] [kinds, 2]
 *                       [tasks, 3] [shape, 0] [extras, 1]
 *   npu_cache_test matrix [seconds a run, default 5] [runs, default 3] [only this row]
 *
 * "live": that many processes at once run step 3 and nobody dies. lanes: jobs
 * outstanding on a device; kinds 1: every job on a cached device only,
 * checked against the CPU. 1 process, 1 lane and 1 kind never queue a job
 * behind another. tasks: the most in a job. shape: 0 random, 1 the largest
 * only, 2 the smallest only. extras 0: buffers are never made again, and the
 * CPU neither reads nor writes an output while a job runs.
 *
 * "matrix": "live" with one process, one row for each thing left out, and
 * how many of its runs failed. A run ends at its first failure.
 *
 * For rknpumcdm on the RK3588, where CHARSIU_MCDM_CACHED decides how a
 * device's heaps are mapped. Every job runs twice, on a device with cached
 * heaps and on one with write-combined heaps (which need no maintenance),
 * and the two whole output buffers are compared bit by bit, then the results
 * with the CPU's. Random shapes, sizes, offsets, cores and orders; two jobs
 * outstanding on a device; buffers freed and made again; the CPU reads the
 * output buffer while the NPU writes it, and sometimes writes it before.
 *
 *   1. child processes that check a few jobs and then die with jobs running
 *   2. controls that must FAIL: no invalidation (CHARSIU_MCDM_CACHED=2), and
 *      inputs never written back. If they pass, this test cannot see a
 *      stale line and says so
 *   3. the test, for `seconds`
 *
 * Exit: 0 exact, 1 a difference or a failed job, 2 the test could not run or
 * proves nothing.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "charsiu.h"
#include "charsiu_rk3588.h"
#include "rknpu_ioctl.h"
#include "rknpu_mcdm.h"
#include "../rknpu_xport.h"

#define CORES      3
#define LANES      2            /* jobs outstanding on one device */
#define TASKS      3
#define REG_WORDS  512u
#define KMAX       512u
#define NMAX       512u
#define HMAX       32u
#define IN_MARGIN  32768u       /* the feature DMA reads past the input */
#define CHILDREN   20
#define DIED       77
#define WAIT_NS    5000000000ll

struct shape {
	unsigned h, k, n;
	size_t in, wt, out;     /* offsets */
};

struct lane {
	struct charsiu_bo in[2], wt[2], out[2], reg[2];         /* [0] cached, [1] write-combined */
	unsigned char *last;    /* the output buffer as last compared */
	struct shape t[TASKS];
	unsigned tasks;
	int kept;               /* t[] may be used again */
	uint8_t *a[TASKS], *b[TASKS];
};

static unsigned cores = CORES, nlanes = LANES, kinds = 2;
static unsigned max_tasks = TASKS, shape_mode, extras = 1;
static struct charsiu_device *dev[CORES][2];
static struct lane lanes[CORES][LANES];
static int no_fini;             /* the second control */
static int quiet;               /* a control: count, do not print */
static uint64_t rs;
static unsigned long long n_jobs, n_bad, n_wrong, n_bytes, n_remade, n_big;

static uint64_t rnd64(void)
{
	rs ^= rs >> 12;
	rs ^= rs << 25;
	rs ^= rs >> 27;
	return rs * 0x2545F4914F6CDD1Dull;
}

static unsigned rnd(unsigned n)         /* 0 .. n - 1 */
{
	return (unsigned)((rnd64() >> 32) % n);
}

static void fill(void *p, size_t n)     /* n a multiple of 8 */
{
	uint64_t *w = p;
	size_t i;

	for (i = 0; i < n / 8; i++)
		w[i] = rnd64();
}

static void die(const char *what)
{
	printf("STOP: %s\n", what);
	fflush(stdout);
	exit(1);
}

static void *mem(size_t n)
{
	void *p = malloc(n);

	if (!p)
		die("out of memory");
	return p;
}

/* a size between lo and hi, small ones as likely as large ones */
static size_t rnd_size(size_t lo, size_t hi)
{
	size_t s = lo;

	while (s < hi && rnd(4))
		s += s / 2;
	s += rnd((unsigned)(s / 2));
	return ((s < hi ? s : hi) + 4095) & ~(size_t)4095;      /* the driver's rounding, so the end is the end */
}

static void lane_free(struct lane *l, unsigned core)
{
	unsigned i;

	for (i = 0; i < 2; i++) {
		if (l->in[i].handle) charsiu_bo_free(dev[core][i], &l->in[i]);
		if (l->wt[i].handle) charsiu_bo_free(dev[core][i], &l->wt[i]);
		if (l->out[i].handle) charsiu_bo_free(dev[core][i], &l->out[i]);
		if (l->reg[i].handle) charsiu_bo_free(dev[core][i], &l->reg[i]);
		memset(&l->in[i], 0, sizeof(l->in[i]));
		memset(&l->wt[i], 0, sizeof(l->wt[i]));
		memset(&l->out[i], 0, sizeof(l->out[i]));
		memset(&l->reg[i], 0, sizeof(l->reg[i]));
	}
	free(l->last);
	l->last = NULL;
	l->kept = 0;
}

static void lane_make(struct lane *l, unsigned core)
{
	size_t in = rnd_size(40960, 262144) + IN_MARGIN, wt = rnd_size(65536, 1048576);
	/* over 512 KiB a job's end does not invalidate it, PREP_BO does */
	size_t out = rnd(4) ? rnd_size(8192, 524288) : rnd_size(528384, 1572864), j;
	unsigned i;

	for (i = 0; i < kinds; i++) {
		if (charsiu_bo_alloc(dev[core][i], in, &l->in[i]) || charsiu_bo_alloc(dev[core][i], wt, &l->wt[i]) ||
		    charsiu_bo_alloc(dev[core][i], out, &l->out[i]) ||
		    charsiu_bo_alloc(dev[core][i], TASKS * 5120u + 4096u, &l->reg[i]))
			die("a buffer would not allocate");
		/* a new buffer reads as zeros: nothing of its last owner in a cache */
		for (j = 0; j + 8 <= l->out[i].size; j += 8)
			if (*(uint64_t *)((char *)l->out[i].map + j)) {
				printf("  core %u: a new %s buffer is not zero at %zu\n", core,
				       i ? "write-combined" : "cached", j);
				n_bad++;
				break;
			}
	}
	if (kinds == 2 && l->out[0].size != l->out[1].size)
		die("two buffers of one size differ in size");
	l->last = mem(l->out[0].size);
	memset(l->last, 0, l->out[0].size);
	l->kept = 0;
	n_remade++;
	n_big += l->out[0].size > 524288;
}

static void mm_of(struct rk3588_mm *mm, const struct shape *t)
{
	memset(mm, 0, sizeof(*mm));
	mm->w = 1;
	mm->h = t->h;
	mm->k = t->k;
	mm->n = t->n;
	mm->input_zp = mm->weight_zp = mm->output_zp = 0x80;
	mm->input_scale = mm->weight_scale = mm->output_scale = 1.0f;
	mm->out_i32 = 1;
	mm->in_slack = 1;
}

/* the tasks one after another in every buffer, with random gaps, the last
 * output up to the very end of its buffer every other time */
static void lane_shape(struct lane *l)
{
	size_t in = 0, wt = 0, out = 0, end = l->out[0].size;
	unsigned want = 1 + rnd(max_tasks), i;

	l->tasks = 0;
	for (i = 0; i < want; i++) {
		struct shape *t = &l->t[l->tasks];
		struct rk3588_mm mm;
		size_t ib, wb, ob;

		t->h = 4u << rnd(4);
		t->k = 32 * (1 + rnd(KMAX / 32));
		t->n = 32 * (1 + rnd(NMAX / 32));
		if (shape_mode) {
			t->h = shape_mode == 1 ? HMAX : 4;
			t->k = shape_mode == 1 ? KMAX : 32;
			t->n = shape_mode == 1 ? NMAX : 32;
		}
		in += 256 * (size_t)rnd(16);
		wt += 1024 * (size_t)rnd(8);
		for (;;) {
			mm_of(&mm, t);
			ib = rk3588_input_bytes(&mm);
			wb = rk3588_weight_bytes(&mm);
			ob = rk3588_output_bytes(&mm);
			if (in + ib + IN_MARGIN <= l->in[0].size && wt + wb <= l->wt[0].size && out + ob <= end)
				break;
			if (t->n > 32) t->n = t->n / 64 * 32;
			else if (t->h > 4) t->h /= 2;
			else if (t->k > 32) t->k = t->k / 64 * 32;
			else break;
		}
		if (in + ib + IN_MARGIN > l->in[0].size || wt + wb > l->wt[0].size || out + ob > end)
			break;
		out += 256 * (size_t)rnd((unsigned)((end - out - ob) / 256 / (want - i) + 1));
		if (i + 1 == want && rnd(2))
			out = (end - ob) & ~(size_t)255;
		t->in = in;
		t->wt = wt;
		t->out = out;
		in = (in + ib + 255) & ~(size_t)255;
		wt = (wt + wb + 1023) & ~(size_t)1023;
		out = (out + ob + 255) & ~(size_t)255;
		l->tasks++;
	}
	if (!l->tasks)
		die("no shape fits a buffer");
}

/* write the lane's inputs, sometimes only a part of them, and submit it */
static void lane_submit(struct lane *l, unsigned core)
{
	struct charsiu_task task[2][TASKS];
	int all = !l->kept || rnd(2), weights = all || !rnd(3), scribble = extras && !rnd(4);
	unsigned i, j, order = rnd(2);

	if (all)
		lane_shape(l);
	for (j = 0; j < l->tasks; j++) {
		fill(l->a[j], (size_t)l->t[j].h * l->t[j].k);
		if (weights)
			fill(l->b[j], (size_t)l->t[j].n * l->t[j].k);
	}
	if (scribble)
		memset(l->last, (int)rnd(256), l->out[0].size);
	for (i = 0; i < kinds; i++) {
		struct charsiu_device *d = dev[core][i];

		if (scribble) {
			if (charsiu_bo_prep(d, &l->out[i], WAIT_NS))
				die("a PREP of an idle output buffer failed");
			memcpy(l->out[i].map, l->last, l->out[i].size);
			charsiu_bo_fini(d, &l->out[i]);
		}
		if (rnd(2)) {
			charsiu_bo_prep(d, &l->in[i], WAIT_NS);
			charsiu_bo_prep(d, &l->wt[i], WAIT_NS);
		}
		charsiu_bo_prep(d, &l->reg[i], WAIT_NS);
		for (j = 0; j < l->tasks; j++) {
			struct rk3588_mm mm;
			size_t at = j * 5120u + 64 * (size_t)rnd(16), words;

			mm_of(&mm, &l->t[j]);
			mm.input_addr = (uint32_t)(l->in[i].dma_address + l->t[j].in);
			mm.weight_addr = (uint32_t)(l->wt[i].dma_address + l->t[j].wt);
			mm.output_addr = (uint32_t)(l->out[i].dma_address + l->t[j].out);
			rk3588_pack_input(&mm, l->a[j], (uint8_t *)l->in[i].map + l->t[j].in);
			if (weights)
				rk3588_pack_weights(&mm, l->b[j], (uint8_t *)l->wt[i].map + l->t[j].wt);
			words = rk3588_emit_matmul(&mm, (uint64_t *)((char *)l->reg[i].map + at), REG_WORDS);
			if (!words) {
				printf("  M %u K %u N %u\n", l->t[j].h, l->t[j].k, l->t[j].n);
				die("the emitter refused a shape");
			}
			task[i][j].regcmd = (uint32_t)(l->reg[i].dma_address + at);
			task[i][j].regcmd_count = (uint32_t)words;
		}
		if (i || !no_fini) {
			charsiu_bo_fini(d, &l->in[i]);
			if (weights)
				charsiu_bo_fini(d, &l->wt[i]);
		}
		charsiu_bo_fini(d, &l->reg[i]);
	}
	for (j = 0; j < kinds; j++) {
		uint32_t ins[2], outs[1];
		struct charsiu_joblist job;

		i = kinds == 2 ? j ^ order : 0;
		ins[0] = l->in[i].handle;
		ins[1] = l->wt[i].handle;
		outs[0] = l->out[i].handle;
		memset(&job, 0, sizeof(job));
		job.tasks = task[i];
		job.task_count = l->tasks;
		job.in_handles = ins;
		job.in_count = 2;
		job.out_handles = outs;
		job.out_count = 1;
		if (charsiu_submit_jobs(dev[core][i], &job, 1))
			die("a job was refused");
	}
	l->kept = 1;
	n_jobs++;
}

/* put lines of the cached output into this CPU's caches while the NPU writes */
static void lane_peek(struct lane *l)
{
	static volatile unsigned sink;
	unsigned i, lines = (unsigned)(l->out[0].size / 64), n = rnd(2000);

	if (!extras)
		return;
	for (i = 0; i < n; i++)
		sink += *(volatile unsigned *)((char *)l->out[0].map + 64 * (size_t)rnd(lines));
}

/* how many of task j's results in the output buffer at `base` are not the CPU's */
static unsigned task_wrong(const struct lane *l, unsigned j, const unsigned char *base)
{
	static int32_t *got;
	const struct shape *t = &l->t[j];
	struct rk3588_mm mm;
	unsigned y, o, k, wrong = 0;
	int32_t want;

	if (!got)
		got = mem(HMAX * NMAX * sizeof(*got));
	mm_of(&mm, t);
	rk3588_unpack_output_i32(&mm, (const int32_t *)(base + t->out), got);
	for (y = 0; y < t->h; y++)
		for (o = 0; o < t->n; o++) {
			const uint8_t *a = l->a[j] + (size_t)y * t->k, *b = l->b[j] + (size_t)o * t->k;

			for (k = 0, want = 0; k < t->k; k++)
				want += ((int)a[k] - 0x80) * ((int)b[k] - 0x80);
			wrong += got[(size_t)y * t->n + o] != want;
		}
	return wrong;
}

static void lane_check(struct lane *l, unsigned core)
{
	unsigned i, first = kinds == 2 ? rnd(2) : 0;
	const unsigned char *c = l->out[0].map, *u = l->out[kinds - 1].map;
	size_t size = l->out[0].size, at;

	for (i = 0; i < kinds; i++)
		if (charsiu_bo_prep(dev[core][i ^ first], &l->out[i ^ first], WAIT_NS)) {
			unsigned j;

			printf("  FAILED after %llu jobs: core %u, %u tasks:", n_jobs, core, l->tasks);
			for (j = 0; j < l->tasks; j++)
				printf(" M %u K %u N %u;", l->t[j].h, l->t[j].k, l->t[j].n);
			printf("\n");
			die((i ^ first) ? "a job failed or timed out on the write-combined device" :
			    "a job failed or timed out on the cached device");
		}
	n_bytes += size;
	if (memcmp(c, u, size)) {
		size_t lo = size, hi = 0, bad = 0, stale = 0;

		for (at = 0; at < size; at++)
			if (c[at] != u[at]) {
				lo = at < lo ? at : lo;
				hi = at;
				bad++;
				stale += c[at] == l->last[at];
			}
		if (!quiet && n_bad < 20)
			printf("  DIFFERENT: job %llu, core %u, output of %zu bytes: %zu bytes from %zu to %zu, "
			       "%zu of them as before the job (stale)\n", n_jobs, core, size, bad, lo, hi, stale);
		for (i = 0; !quiet && n_bad < 20 && i < l->tasks; i++)
			printf("     task %u, output at %zu, M %u K %u N %u: cached %u wrong, write-combined %u wrong\n",
			       i, l->t[i].out, l->t[i].h, l->t[i].k, l->t[i].n, task_wrong(l, i, c),
			       task_wrong(l, i, u));
		n_bad++;
	} else {
		for (i = 0; i < l->tasks; i++) {
			unsigned wrong = task_wrong(l, i, c);

			if (wrong) {
				if (!quiet && n_wrong < 20)
					printf("  WRONG%s: job %llu, core %u, M %u K %u N %u: %u of %u results are not "
					       "the CPU's\n", kinds == 2 ? " on both devices" : "", n_jobs, core,
					       l->t[i].h, l->t[i].k, l->t[i].n, wrong, l->t[i].h * l->t[i].n);
				n_wrong++;
			}
		}
	}
	memcpy(l->last, u, size);
	/* and into the caches, all of it, for the next job to make stale */
	lane_peek(l);
}

static int env_open(const char *cached)
{
	unsigned c;

	setenv("CHARSIU_MCDM_CACHED", cached, 1);
	for (c = 0; c < cores; c++) {
		dev[c][!strcmp(cached, "0")] = charsiu_open_rk3588(NULL);
		if (!dev[c][!strcmp(cached, "0")])
			return -1;
	}
	return 0;
}

/* the devices are dealt the cores in the order they are opened */
static int group_open(const char *cached)
{
	unsigned c, i, t;

	if (env_open(cached) || (kinds == 2 && env_open("0")))
		return -1;
	for (c = 0; c < cores; c++)
		for (i = 0; i < nlanes; i++) {
			for (t = 0; t < TASKS; t++) {
				lanes[c][i].a[t] = mem(HMAX * KMAX);
				lanes[c][i].b[t] = mem(NMAX * KMAX);
			}
			lane_make(&lanes[c][i], c);
		}
	return 0;
}

static void group_close(void)
{
	unsigned c, i, t;

	for (c = 0; c < cores; c++) {
		for (i = 0; i < nlanes; i++) {
			lane_free(&lanes[c][i], c);
			for (t = 0; t < TASKS; t++) {
				free(lanes[c][i].a[t]);
				free(lanes[c][i].b[t]);
			}
		}
		charsiu_close(dev[c][0]);
		if (kinds == 2)
			charsiu_close(dev[c][1]);
	}
}

static void round_run(void)
{
	unsigned set, i, j, order[CORES * LANES], n = 0;

	do
		set = rnd(1u << (cores * nlanes));
	while (!set);
	for (i = 0; i < cores * nlanes; i++)
		if (set >> i & 1)
			order[n++] = i;
	for (i = n; i > 1; i--) {
		unsigned t = order[j = rnd(i)];

		order[j] = order[i - 1];
		order[i - 1] = t;
	}
	for (i = 0; i < n; i++) {
		struct lane *l = &lanes[order[i] / nlanes][order[i] % nlanes];

		/* its device may still run the other lane's job */
		if (extras && !rnd(24)) {
			lane_free(l, order[i] / nlanes);
			lane_make(l, order[i] / nlanes);
		}
		lane_submit(l, order[i] / nlanes);
	}
	for (i = 0; i < n; i++)
		lane_peek(&lanes[order[i] / nlanes][order[i] % nlanes]);
	for (i = n; i > 1; i--) {
		unsigned t = order[j = rnd(i)];

		order[j] = order[i - 1];
		order[i - 1] = t;
	}
	for (i = 0; i < n; i++)
		lane_check(&lanes[order[i] / nlanes][order[i] % nlanes], order[i] / nlanes);
}

/* what a device's heaps are with CHARSIU_MCDM_CACHED=v (NULL: unset) */
static int bo_cached(const char *v)
{
	rknpu_info info;
	struct rkx *x;
	unsigned got = 0;
	int err = 0, r;

	if (v)
		setenv("CHARSIU_MCDM_CACHED", v, 1);
	else
		unsetenv("CHARSIU_MCDM_CACHED");
	x = rkx_open(NULL, &err);
	if (!x)
		return -1;
	memset(&info, 0, sizeof(info));
	r = rkx_ioctl(x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got) ? -1 : (int)info.bo_cached;
	rkx_close(x);
	return r;
}

/* a child: a few checked jobs, then gone with jobs running */
static int child(void)
{
	unsigned i;

	if (group_open("1"))
		return 2;
	for (i = 0; i < 4; i++)
		round_run();
	if (n_bad || n_wrong)
		return 1;
	for (i = 0; i < CORES * LANES; i++)
		lane_submit(&lanes[i % CORES][i / CORES], i % CORES);
	fflush(stdout);
#ifdef _WIN32
	TerminateProcess(GetCurrentProcess(), DIED);
#else
	_exit(DIED);
#endif
	return 2;
}

static int spawn(const char *exe, unsigned long long seed)
{
	char s[32];

	snprintf(s, sizeof(s), "%llu", seed);
	fflush(stdout);
#ifdef _WIN32
	{
		char path[MAX_PATH * 3], quoted[MAX_PATH * 3 + 2];

		(void)exe;
		if (!GetModuleFileNameA(NULL, path, sizeof(path)))
			return -1;
		snprintf(quoted, sizeof(quoted), "\"%s\"", path);
		return (int)_spawnl(_P_WAIT, path, quoted, "--child", s, (char *)NULL);
	}
#else
	{
		int st = 0;
		pid_t p = fork();

		if (p == 0) {
			execl(exe, exe, "--child", s, (char *)NULL);
			_exit(2);
		}
		if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st))
			return -1;
		return WEXITSTATUS(st);
	}
#endif
}

/* step 3: 0, or 1 if anything was not exact */
static int run_for(unsigned seconds)
{
	unsigned long long t0, next;

	if (group_open("1"))
		die("a device did not open");
	t0 = rkx_now_us();
	next = t0 + 30000000ull;
	do {
		round_run();
		if (rkx_now_us() >= next) {
			printf("   %llu s: %llu jobs, %llu different, %llu wrong\n", (rkx_now_us() - t0) / 1000000ull,
			       n_jobs, n_bad, n_wrong);
			fflush(stdout);
			next += 30000000ull;
		}
	} while (rkx_now_us() - t0 < seconds * 1000000ull);
	group_close();
	printf("   %llu jobs on each device, %.1f GiB compared, buffers made %llu times (%llu with an output "
	       "over 512 KiB)\n", n_jobs, (double)n_bytes / 1073741824.0, n_remade, n_big);
	return n_bad || n_wrong;
}

#define LIVE_ARGS  8

/* "live": processes at once, none of which dies */
static int live(int argc, char **argv)
{
	unsigned v[LIVE_ARGS] = { 60, 3, CORES, LANES, 2, TASKS, 0, 1 }, i, bad = 0;
	const unsigned lo[LIVE_ARGS] = { 1, 1, 1, 1, 1, 1, 0, 0 };
	const unsigned hi[LIVE_ARGS] = { 86400, 8, CORES, LANES, 2, TASKS, 2, 1 };
	int child_run = argc > 1 && !strcmp(argv[1], "--live");

	for (i = 0; i < LIVE_ARGS; i++) {
		if (argc > (int)i + 2)
			v[i] = (unsigned)strtoul(argv[i + 2], NULL, 0);
		if (v[i] < lo[i] || v[i] > hi[i]) {
			printf("NOT RUN: live [seconds] [processes 1..8] [cores 1..3] [lanes 1..2] [kinds 1..2] "
			       "[tasks 1..3] [shape 0..2] [extras 0..1]\n");
			return 2;
		}
	}
	if (child_run || v[1] == 1) {
		rs = rkx_now_us() * 0x9E3779B97F4A7C15ull | 1;
		cores = v[2];
		nlanes = v[3];
		kinds = v[4];
		max_tasks = v[5];
		shape_mode = v[6];
		extras = v[7];
		bad = (unsigned)run_for(v[0]);
		if (child_run)
			return (int)bad;
	} else {
		char n[LIVE_ARGS][16];
#ifdef _WIN32
		char path[MAX_PATH * 3], quoted[MAX_PATH * 3 + 2];
		intptr_t p[8];
#else
		pid_t p[8];
#endif

		for (i = 0; i < LIVE_ARGS; i++)
			snprintf(n[i], sizeof(n[i]), "%u", v[i]);
		fflush(stdout);
#ifdef _WIN32
		if (!GetModuleFileNameA(NULL, path, sizeof(path)))
			return 2;
		snprintf(quoted, sizeof(quoted), "\"%s\"", path);
		for (i = 0; i < v[1]; i++)
			p[i] = _spawnl(_P_NOWAIT, path, quoted, "--live", n[0], n[1], n[2], n[3], n[4], n[5], n[6],
				       n[7], (char *)NULL);
		for (i = 0; i < v[1]; i++) {
			int st = -1;

			if (p[i] == -1 || _cwait(&st, p[i], 0) == -1 || st)
				bad++;
		}
#else
		for (i = 0; i < v[1]; i++) {
			p[i] = fork();
			if (p[i] == 0) {
				execl(argv[0], argv[0], "--live", n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7],
				      (char *)NULL);
				_exit(2);
			}
		}
		for (i = 0; i < v[1]; i++) {
			int st = 0;

			if (p[i] < 0 || waitpid(p[i], &st, 0) != p[i] || !WIFEXITED(st) || WEXITSTATUS(st))
				bad++;
		}
#endif
	}
	printf("%s: live, %u s, %u processes (%u failed), %u cores, %u lanes, %u kinds\n", bad ? "FAIL" : "PASS",
	       v[0], v[1], bad, v[2], v[3], v[4]);
	return bad ? 1 : 0;
}

/* the driver's own counts, no job running */
struct counts {
	unsigned on[CORES], faults[CORES], done[CORES], preempted[CORES], dropped[CORES], resets[CORES], deep[CORES];
};

static void count_now(struct counts *c)
{
	rknpu_info info;
	rknpu_mcdm_info mi;
	unsigned got = 0, i;
	int err = 0;
	struct rkx *x = rkx_open(NULL, &err);

	memset(c, 0, sizeof(*c));
	if (!x)
		return;
	memset(&info, 0, sizeof(info));
	memset(&mi, 0, sizeof(mi));
	if (!rkx_ioctl(x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got))
		for (i = 0; i < CORES; i++) {
			c->on[i] = info.core[i].mmu_enables;
			c->faults[i] = info.core[i].mmu_faults;
			c->done[i] = info.core[i].jobs_completed;
		}
	/* rknpumcdm only: 0 from rknpu.sys */
	if (!rkx_ioctl(x, IOCTL_RKNPU_MCDM_INFO, NULL, 0, &mi, sizeof(mi), &got))
		for (i = 0; i < CORES; i++) {
			c->preempted[i] = mi.preempted[i];
			c->dropped[i] = mi.dropped[i];
			c->resets[i] = mi.engine_resets[i];
			c->deep[i] = mi.queue_max[i];
		}
	rkx_close(x);
}

static void count_print(const struct counts *a, const struct counts *b)
{
	unsigned i;

	for (i = 0; i < CORES; i++)
		printf("   core %u: %u jobs, IOMMU turned on %u times, %u faults, %u preempted, %u dropped, %u resets, "
		       "queue at most %u\n", i, b->done[i] - a->done[i], b->on[i] - a->on[i],
		       b->faults[i] - a->faults[i], b->preempted[i] - a->preempted[i], b->dropped[i] - a->dropped[i],
		       b->resets[i] - a->resets[i], b->deep[i]);
}

/* one thing left out at a time; every run is a process of its own */
static int matrix(int argc, char **argv)
{
	static const struct {
		const char *what, *a[6];        /* cores lanes kinds tasks shape extras */
	} row[] = {
		{ "everything",                                 { "3", "2", "2", "3", "0", "1" } },
		{ "one task a job",                             { "3", "2", "2", "1", "0", "1" } },
		{ "no job queued behind another",               { "3", "1", "1", "3", "0", "1" } },
		{ "not queued, one task",                       { "3", "1", "1", "1", "0", "1" } },
		{ "one core",                                   { "1", "2", "2", "3", "0", "1" } },
		{ "one core, not queued",                       { "1", "1", "1", "3", "0", "1" } },
		{ "one core, not queued, one task",             { "1", "1", "1", "1", "0", "1" } },
		{ "largest shape only (M 32 K 512 N 512)",      { "3", "2", "2", "3", "1", "1" } },
		{ "smallest shape only (M 4 K 32 N 32)",        { "3", "2", "2", "3", "2", "1" } },
		{ "no buffer made again or touched by the CPU", { "3", "2", "2", "3", "0", "0" } },
	};
	const unsigned rows = sizeof(row) / sizeof(row[0]);
	unsigned seconds = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 5;
	unsigned runs = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 3;
	unsigned only = argc > 4 ? (unsigned)strtoul(argv[4], NULL, 0) : 0, i, j, bad[16] = { 0 }, all = 0;
	char s[16];

	if (!seconds || !runs)
		return 2;
	snprintf(s, sizeof(s), "%u", seconds);
	for (j = 0; j < runs; j++)              /* rows interleaved, so a drift does not favour one */
		for (i = 0; i < rows; i++) {
			const char *const *a = row[i].a;
			struct counts c0, c1;
			int r;
#ifdef _WIN32
			char path[MAX_PATH * 3], quoted[MAX_PATH * 3 + 2];
#else
			int st = 0;
			pid_t p;
#endif

			if (only && only != i + 1)
				continue;
			printf("%u.%u %s\n", i + 1, j + 1, row[i].what);
			fflush(stdout);
			count_now(&c0);
#ifdef _WIN32
			(void)argv;
			if (!GetModuleFileNameA(NULL, path, sizeof(path)))
				return 2;
			snprintf(quoted, sizeof(quoted), "\"%s\"", path);
			r = (int)_spawnl(_P_WAIT, path, quoted, "--live", s, "1", a[0], a[1], a[2], a[3], a[4], a[5],
					 (char *)NULL);
#else
			p = fork();
			if (p == 0) {
				execl(argv[0], argv[0], "--live", s, "1", a[0], a[1], a[2], a[3], a[4], a[5],
				      (char *)NULL);
				_exit(2);
			}
			r = p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st);
#endif
			bad[i] += r != 0;
			count_now(&c1);
			count_print(&c0, &c1);
		}
	printf("failed runs of %u, %u s each:\n", runs, seconds);
	for (i = 0; i < rows; i++) {
		if (!only || only == i + 1)
			printf("  %2u  %u  %s\n", i + 1, bad[i], row[i].what);
		all += bad[i];
	}
	printf("%s: matrix\n", all ? "FAIL" : "PASS");
	return all ? 1 : 0;
}

/* a control: how many of these jobs came out different */
static unsigned long long control(const char *cached, int without_fini, unsigned rounds)
{
	unsigned long long bad;
	unsigned i;

	n_bad = n_wrong = n_jobs = 0;
	no_fini = without_fini;
	quiet = 1;
	if (group_open(cached))
		die("a device did not open");
	for (i = 0; i < rounds; i++)
		round_run();
	group_close();
	bad = n_bad;
	printf("   %llu of %llu jobs differ\n", bad, n_jobs);
	fflush(stdout);
	n_bad = n_wrong = n_jobs = n_bytes = n_remade = n_big = 0;
	no_fini = quiet = 0;
	return bad;
}

int main(int argc, char **argv)
{
	unsigned long long seed;
	unsigned seconds = 300, i, bad = 0;
	int on, off, def;

	if (!getenv("CHARSIU_NPU_TRANSPORT"))
		setenv("CHARSIU_NPU_TRANSPORT", "mcdm", 1);
	if (argc == 3 && !strcmp(argv[1], "--child")) {
		rs = strtoull(argv[2], NULL, 0) | 1;
		return child();
	}
	if (argc > 1 && (!strcmp(argv[1], "live") || !strcmp(argv[1], "--live")))
		return live(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "matrix"))
		return matrix(argc, argv);
	if (argc > 1)
		seconds = (unsigned)strtoul(argv[1], NULL, 0);
	seed = argc > 2 ? strtoull(argv[2], NULL, 0) : rkx_now_us() * 0x9E3779B97F4A7C15ull;
	rs = seed | 1;
	printf("npu_cache_test: seed %llu\n", seed);

	def = bo_cached(NULL);
	on = bo_cached("1");
	off = bo_cached("0");
	printf("heaps: %s by default, %s with CHARSIU_MCDM_CACHED=1, %s with 0\n",
	       def < 0 ? "no device" : def ? "cached" : "write-combined",
	       on < 0 ? "no device" : on ? "cached" : "write-combined",
	       off < 0 ? "no device" : off ? "cached" : "write-combined");
	if (on != 1 || off != 0) {
		printf("NOT RUN: this needs rknpumcdm with cached heaps (npu-driver.ps1 -Use show)\n");
		return 2;
	}

	printf("1. %u processes that die with jobs running\n", CHILDREN);
	for (i = 0; i < CHILDREN; i++) {
		int r = spawn(argv[0], rnd64());

		if (r != DIED) {
			printf("   process %u: exit %d, not %d\n", i + 1, r, DIED);
			bad++;
		}
	}
	printf("   %u of %u as expected\n", CHILDREN - bad, CHILDREN);

	printf("2. controls, which must differ\n   without invalidation:\n");
	if (!control("2", 0, 200)) {
		printf("VOID: outputs that are never invalidated came out right, so this test proves nothing\n");
		return 2;
	}
	printf("   without writing inputs back:\n");
	if (!control("1", 1, 200)) {
		printf("VOID: inputs that are never written back came out right, so this test proves nothing\n");
		return 2;
	}

	printf("3. cached against write-combined, %u s\n", seconds);
	fflush(stdout);
	(void)run_for(seconds);
	printf("%s: %llu jobs different, %llu tasks wrong on both, %u processes not as expected\n",
	       n_bad || n_wrong || bad ? "FAIL" : "PASS", n_bad, n_wrong, bad);
	return n_bad || n_wrong || bad ? 1 : 0;
}
