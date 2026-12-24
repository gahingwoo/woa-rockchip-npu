/*
 * npucuttest.c - npu_cut_test.exe: does an RK3588 core come back after a real
 * job was cut off in the middle?
 *
 *   npu_cut_test --driver kmdf|mcdm [--times 5] [--rows 128]
 *
 * THIS CAN HANG THE BOARD. Somebody should be able to switch it off and on.
 *
 * The long job is 64 of charsiu's int8 matmul tasks (job_rk3588.c, K 1024).
 * Its WAIT gives up after 1 to 3 ms, so the driver stops the core while it
 * reads and writes memory, and resets it. Then, on the same core, three jobs
 * that must equal the CPU's result. Each core in turn, first with the other
 * two idle, then with them at work on jobs that are checked too. It stops at
 * the first thing that is wrong. rknputest cut is the same for the RK3576.
 *
 * mcdm: dxgkrnl only gives up on a job after 2 s and a job has at most 64
 * tasks, so no real job lives that long. The long job therefore goes to
 * rknpumcdm.sys by escape, whose WAIT stops and resets it with the same code
 * (m3.c NpuResetCore); the other cores' jobs go through dxgkrnl. What this
 * does not test is dxgkrnl's own way to that code (npumcdmtest hang).
 *
 * Exit: 0 every job after a cut one exact, 1 not, 2 it proves nothing.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

#include "charsiu_rk3588.h"
#include "rknpu_ioctl.h"
#include "../rknpu_xport.h"

#define CORES       3u
#define K           1024u
#define BLOCKS      4u          /* tasks of the checked job, each its own weights */
#define REG_BYTES   4096u
#define IN_MARGIN   32768u      /* the feature DMA reads past the input */
#define PATTERN     0x5a
#define AFTER       3u          /* checked jobs after a cut */

struct bo {
	rknpu_create_bo c;
	unsigned char *map;
};

/* one handle, for one core */
struct unit {
	struct rkx *x;
	unsigned core;
	struct bo in, wt, out, cut, reg;        /* cut: what the long job writes */
	rknpu_submit_in good, longjob;
	unsigned long long jobs;
	int bad;
};

static unsigned rows = 128, chans;      /* M, and N of one task */
static size_t out_task;                 /* one task's output */
static uint8_t *A, *B;
static int32_t *want;                   /* rows x (BLOCKS * chans) */
static volatile int stop;
static uint64_t rs = 0x9E3779B97F4A7C15ull;

static uint64_t rnd64(void)
{
	rs ^= rs >> 12;
	rs ^= rs << 25;
	rs ^= rs >> 27;
	return rs * 0x2545F4914F6CDD1Dull;
}

static void *mem(size_t n)
{
	void *p = malloc(n);

	if (!p) {
		printf("out of memory\n");
		exit(2);
	}
	return p;
}

static struct rk3588_mm mm_of(void)
{
	struct rk3588_mm mm;

	memset(&mm, 0, sizeof(mm));
	mm.w = 1;
	mm.h = rows;
	mm.k = K;
	mm.n = chans;
	mm.input_zp = mm.weight_zp = mm.output_zp = 0x80;
	mm.input_scale = mm.weight_scale = mm.output_scale = 1.0f;
	mm.out_i32 = 1;
	mm.in_slack = 1;
	return mm;
}

static int sync_bo(struct unit *u, const struct bo *b, unsigned code)
{
	rknpu_bo_sync s;
	unsigned got;

	rkx_wmb();
	if (!(b->c.flags & RKNPU_BO_CACHED))
		return 0;
	memset(&s, 0, sizeof(s));
	s.handle = b->c.handle;
	return rkx_ioctl(u->x, code, &s, sizeof(s), NULL, 0, &got);
}

static int make(struct unit *u, struct bo *b, size_t size)
{
	rknpu_map_bo m;
	unsigned got;
	int r;

	memset(&b->c, 0, sizeof(b->c));
	b->c.size = (unsigned)size;
	r = rkx_ioctl(u->x, IOCTL_RKNPU_CREATE_BO, &b->c, sizeof(b->c), &b->c, sizeof(b->c), &got);
	if (r)
		return r;
	memset(&m, 0, sizeof(m));
	m.handle = b->c.handle;
	r = rkx_ioctl(u->x, IOCTL_RKNPU_MAP_BO, &m, sizeof(m), &m, sizeof(m), &got);
	b->map = (unsigned char *)(uintptr_t)m.user_va;
	return r ? r : b->map ? 0 : -EIO;
}

/* The transport is read from the environment at every open. */
static struct rkx *open_as(const char *how)
{
	int err = 0;
	struct rkx *x;

#ifdef _WIN32
	(void)_putenv_s("CHARSIU_NPU_TRANSPORT", how);
#endif
	x = rkx_open(NULL, &err);
	if (!x)
		printf("the NPU does not open (%d), driver %s\n", err, how);
	return x;
}

static int unit_open(struct unit *u, unsigned core, const char *how)
{
	struct rk3588_mm mm = mm_of();
	size_t in = rk3588_input_bytes(&mm), wt = rk3588_weight_bytes(&mm);
	unsigned i;

	u->core = core;
	u->x = open_as(how);
	if (!u->x)
		return -1;
	if (make(u, &u->in, in + IN_MARGIN) || make(u, &u->wt, wt * BLOCKS) || make(u, &u->out, out_task * BLOCKS) ||
	    make(u, &u->cut, out_task * BLOCKS) || make(u, &u->reg, 2 * BLOCKS * REG_BYTES)) {
		printf("core %u: a buffer was refused\n", core);
		return -1;
	}
	rk3588_pack_input(&mm, A, u->in.map);
	for (i = 0; i < BLOCKS; i++)
		rk3588_pack_weights(&mm, B + (size_t)i * chans * K, u->wt.map + i * wt);
	u->good.core = u->longjob.core = core;
	/* The long job leaves its trace in the registry: if the board hangs, it is there. */
	u->good.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
	u->longjob.flags = RKNPU_SUBMIT_COPY;
	u->good.task_count = BLOCKS;
	u->longjob.task_count = RKNPU_MAX_TASKS;
	for (i = 0; i < 2 * BLOCKS; i++) {
		const struct bo *o = i < BLOCKS ? &u->out : &u->cut;
		rknpu_task task;
		size_t words;

		mm.input_addr = u->in.c.dma_address;
		mm.weight_addr = (uint32_t)(u->wt.c.dma_address + i % BLOCKS * wt);
		mm.output_addr = (uint32_t)(o->c.dma_address + i % BLOCKS * out_task);
		words = rk3588_emit_matmul(&mm, (uint64_t *)(void *)(u->reg.map + i * REG_BYTES), REG_BYTES / 8);
		if (!words) {
			printf("the emitter refuses M %u K %u N %u\n", rows, K, chans);
			return -1;
		}
		task.regcmd = u->reg.c.dma_address + i * REG_BYTES;
		task.regcmd_count = (unsigned)words;
		if (i < BLOCKS) {
			u->good.tasks[i] = task;
		} else {
			unsigned t;

			for (t = i - BLOCKS; t < RKNPU_MAX_TASKS; t += BLOCKS)
				u->longjob.tasks[t] = task;
		}
	}
	memset(u->out.map, PATTERN, u->out.c.size);
	if (sync_bo(u, &u->in, IOCTL_RKNPU_FINI_BO) || sync_bo(u, &u->wt, IOCTL_RKNPU_FINI_BO) ||
	    sync_bo(u, &u->out, IOCTL_RKNPU_FINI_BO) || sync_bo(u, &u->cut, IOCTL_RKNPU_FINI_BO) ||
	    sync_bo(u, &u->reg, IOCTL_RKNPU_FINI_BO)) {
		printf("core %u: FINI_BO failed\n", core);
		return -1;
	}
	return 0;
}

/* SUBMIT and WAIT. 0 with the job's end in *o, or an errno. */
static int run(struct unit *u, const rknpu_submit_in *job, unsigned ms, rknpu_wait_out *o)
{
	unsigned long long t0 = rkx_now_us();
	rknpu_submit_out so;
	rknpu_wait_in w;
	unsigned got;
	int r;

	memset(o, 0, sizeof(*o));
	while ((r = rkx_ioctl(u->x, IOCTL_RKNPU_SUBMIT, job, sizeof(*job), &so, sizeof(so), &got)) == -EBUSY &&
	       rkx_now_us() - t0 < 2000000)
		rkx_pause(1000);
	if (r) {
		printf("  core %u: SUBMIT failed (%d)\n", u->core, r);
		return r;
	}
	memset(&w, 0, sizeof(w));
	w.seqno = so.seqno;
	w.timeout_ms = ms;
	r = rkx_ioctl(u->x, IOCTL_RKNPU_WAIT, &w, sizeof(w), o, sizeof(*o), &got);
	if (r)
		printf("  core %u: WAIT failed (%d)\n", u->core, r);
	return r;
}

/* cells of the output buffer that are not the CPU's */
static size_t wrong_cells(struct unit *u, int32_t *t)
{
	struct rk3588_mm mm = mm_of();
	size_t wrong = 0;
	unsigned i, y, n;

	for (i = 0; i < BLOCKS; i++) {
		rk3588_unpack_output_i32(&mm, (const int32_t *)(void *)(u->out.map + i * out_task), t);
		for (y = 0; y < rows; y++)
			for (n = 0; n < chans; n++)
				wrong += t[(size_t)y * chans + n] != want[(size_t)y * BLOCKS * chans + i * chans + n];
	}
	return wrong;
}

/* One job that must be exact. A pattern first, so an old result is not one. */
static int exact(struct unit *u, int32_t *t)
{
	rknpu_wait_out o;
	size_t wrong;

	if (sync_bo(u, &u->out, IOCTL_RKNPU_PREP_BO))
		return -1;
	memset(u->out.map, PATTERN, u->out.c.size);
	if (sync_bo(u, &u->out, IOCTL_RKNPU_FINI_BO) || run(u, &u->good, 2000, &o))
		return -1;
	if (o.result != RKNPU_JOB_DONE) {
		printf("  core %u: a job did not finish: result %u, %u of %u tasks, raw 0x%08x, IOMMU 0x%08x 0x%08x, "
		       "fault 0x%08x at 0x%08x, reset 0x%08x\n", u->core, o.result, o.tasks_done, o.task_count,
		       o.raw_status, o.mmu_status[0], o.mmu_status[1], o.fault_status, o.fault_addr, o.reset_status);
		return -1;
	}
	if (sync_bo(u, &u->out, IOCTL_RKNPU_PREP_BO))
		return -1;
	wrong = wrong_cells(u, t);
	u->jobs++;
	if (wrong)
		printf("  core %u: %zu of %zu cells wrong\n", u->core, wrong, (size_t)rows * chans * BLOCKS);
	return wrong ? -1 : 0;
}

static void *busy_thread(void *p)
{
	struct unit *u = p;
	int32_t *t = mem((size_t)rows * chans * sizeof(*t));

	while (!stop && !u->bad)
		u->bad = exact(u, t) != 0;
	free(t);
	return NULL;
}

int main(int argc, char **argv)
{
	static struct unit cut[CORES], busy[CORES];
	unsigned times = 5, i, c, n, at_work, cuts = 0, ended = 0, long_us = 0, total, y, k, got;
	unsigned long long beside = 0;
	const char *drv = "", *how;
	struct rk3588_mm mm;
	rknpu_info info;
	rknpu_wait_out o;
	struct rkx *x;
	int32_t *t;
	int rc = 0, r;

	setvbuf(stdout, NULL, _IONBF, 0);       /* a board that hangs has said what it was doing */
	for (i = 1; i + 1 < (unsigned)argc; i += 2) {
		if (!strcmp(argv[i], "--driver"))
			drv = argv[i + 1];
		else if (!strcmp(argv[i], "--times"))
			times = (unsigned)atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--rows"))
			rows = (unsigned)atoi(argv[i + 1]);
		else
			break;
	}
	if (i != (unsigned)argc || (strcmp(drv, "kmdf") && strcmp(drv, "mcdm")) || !times || times > 1000 ||
	    rows < 4 || rows > 128 || rows % 4) {
		printf("npu_cut_test --driver kmdf|mcdm [--times 1..1000] [--rows 4..128, a multiple of 4]\n"
		       "This can hang the board: have somebody at the power switch.\n");
		return 2;
	}
	how = strcmp(drv, "mcdm") ? "kmdf" : "mcdm-escape";
#ifdef _WIN32
	(void)timeBeginPeriod(1);               /* or a 1 ms timeout is up to 16 */
#endif
	x = open_as(how);
	if (!x)
		return 2;
	memset(&info, 0, sizeof(info));
	r = rkx_ioctl(x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got);
	rkx_close(x);
	if (r || info.soc != RKNPU_SOC_RK3588 || info.core_count != CORES || info.mem_mode != RKNPU_MEM_IOMMU) {
		printf("an RK3588 in IOMMU mode only (RK3576: rknputest cut)\n");
		return 2;
	}

	chans = 256;
	mm = mm_of();
	n = rk3588_max_tile_n(&mm);
	chans = n < chans ? n : chans;
	if (!chans) {
		printf("no task of M %u K %u fits\n", rows, K);
		return 2;
	}
	mm = mm_of();
	out_task = (rk3588_output_bytes(&mm) + 4095) & ~(size_t)4095;
	A = mem((size_t)rows * K);
	B = mem((size_t)BLOCKS * chans * K);
	want = mem((size_t)rows * BLOCKS * chans * sizeof(*want));
	t = mem((size_t)rows * chans * sizeof(*t));
	for (i = 0; i < rows * K; i++)
		A[i] = (uint8_t)(rnd64() >> 32);
	for (i = 0; i < BLOCKS * chans * K; i++)
		B[i] = (uint8_t)(rnd64() >> 32);
	for (y = 0; y < rows; y++)
		for (n = 0; n < BLOCKS * chans; n++) {
			const uint8_t *a = A + (size_t)y * K, *b = B + (size_t)n * K;
			int32_t s = 0;

			for (k = 0; k < K; k++)
				s += ((int)a[k] - 0x80) * ((int)b[k] - 0x80);
			want[(size_t)y * BLOCKS * chans + n] = s;
		}

	for (c = 0; c < CORES; c++)
		if (unit_open(&cut[c], c, how) || unit_open(&busy[c], c, drv))
			return 2;
	/* nothing cut yet: everything has to work, and how long is the long job? */
	for (c = 0; c < CORES; c++) {
		if (exact(&cut[c], t) || exact(&busy[c], t) || run(&cut[c], &cut[c].longjob, 2000, &o) ||
		    o.result != RKNPU_JOB_DONE || exact(&cut[c], t)) {
			printf("core %u does not work before anything was cut off\nRKNPU CUT: NOT RUN\n", c);
			return 2;
		}
		long_us = !c || o.hw_us < long_us ? o.hw_us : long_us;
	}
	printf("driver %s, 64 tasks of M %u K %u N %u: %u us\n", drv, rows, K, chans, long_us);

	total = 2 * times * CORES;
	for (i = 0; i < total && !rc; i++) {
		pthread_t th[CORES];
		unsigned ms = 1 + i / CORES % 3;

		c = i % CORES;
		at_work = i >= times * CORES;
		if (ms * 1000 + 500 > long_us)
			ms = 1;
		printf("cut %u of %u: core %u after %u ms, the other two %s\n", i + 1, total, c, ms,
		       at_work ? "at work" : "idle");
		stop = 0;
		for (n = 0; n < CORES && at_work; n++)
			if (n != c && pthread_create(&th[n], NULL, busy_thread, &busy[n])) {
				printf("no thread\nRKNPU CUT: NOT RUN\n");
				exit(2);
			}
		if (at_work)
			rkx_pause(20000);
		rc = run(&cut[c], &cut[c].longjob, ms, &o) != 0;
		if (!rc) {
			printf("  result %u, %u of %u tasks, raw 0x%08x, tasks 0x%08x, IOMMU after 0x%08x 0x%08x, "
			       "reset 0x%08x\n", o.result, o.tasks_done, o.task_count, o.raw_status, o.task_status,
			       o.mmu_status[0], o.mmu_status[1], o.reset_status);
			if (o.result == RKNPU_JOB_TIMEOUT)
				cuts++;
			else if (o.result == RKNPU_JOB_DONE)
				ended++;
			else
				rc = 1;
			if (o.reset_status)
				rc = 1;
		}
		/* the last checked result is in a buffer the long job does not know */
		if (!rc && (sync_bo(&cut[c], &cut[c].out, IOCTL_RKNPU_PREP_BO) || wrong_cells(&cut[c], t))) {
			printf("  core %u: a finished result changed when the job was cut off\n", c);
			rc = 1;
		}
		for (n = 0; n < AFTER && !rc; n++)
			rc = exact(&cut[c], t) != 0;
		stop = 1;
		for (n = 0; n < CORES && at_work; n++)
			if (n != c) {
				(void)pthread_join(th[n], NULL);
				if (busy[n].bad) {
					printf("  core %u, at work beside it, went wrong\n", n);
					rc = 1;
				}
			}
	}
	for (c = 0; c < CORES; c++)
		beside += busy[c].jobs - 1;     /* less the one before the first cut */
	printf("CUT: %u jobs cut off, %u ended before the timeout, %llu jobs beside them checked\n", cuts, ended,
	       beside);
	printf("%s\n", rc ? "RKNPU CUT: FAILED" : cuts ? "RKNPU CUT: PASS (every job after a cut one exact)" :
	       "RKNPU CUT: NOTHING WAS CUT OFF");
	for (c = 0; c < CORES; c++) {
		rkx_close(cut[c].x);
		rkx_close(busy[c].x);
	}
	free(A);
	free(B);
	free(want);
	free(t);
#ifdef _WIN32
	(void)timeEndPeriod(1);
#endif
	return rc ? 1 : cuts ? 0 : 2;
}
