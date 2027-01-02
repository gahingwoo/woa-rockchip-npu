/*
 * xport_fake.c - rknpu.sys in memory, for running charsiu on a Linux host
 *
 * The transport of device_rknpu.c, with the driver's rules and none of its
 * hardware: buffers are page-aligned heap memory at made-up 32-bit
 * "physical" addresses, MAP_BO hands back the heap pointer, and SUBMIT does
 * what m3.c does with RKNPU_SUBMIT_COPY up to the point where it would start
 * the core: the task and arena limits, the copy, and rknpu_rc_check_stream()
 * from include/rknpu_regcmd.h, the same function the driver calls. Nothing
 * computes, so the NPU's outputs stay as charsiu left them and the text is
 * garbage; what this checks is the plumbing and the streams.
 *
 * A job stays "on its core" until the next IOCTL from any handle, so a second
 * device that submits at once meets STATUS_DEVICE_BUSY as it can on the
 * board. WAIT with RKNPU_WAIT_POLL says RUNNING once per job.
 *
 * Environment:
 *   RKNPU_FAKE_BASE      the first buffer's address (default 0x40100000)
 *   RKNPU_FAKE_TOTAL_MB  the driver's total (default RKNPU_BO_MAX_TOTAL)
 *   RKNPU_FAKE_SCAN      a file: every (block, register) whose value fell
 *                        inside a buffer, with counts. Two runs at two bases
 *                        separate address registers from coincidences.
 *   RKNPU_FAKE_SCRIBBLE  1: zero each task's output, from the DPU destination
 *                        to the end of its buffer, so that charsiu's "did the
 *                        hardware write it" checks pass and what follows runs
 *   RKNPU_FAKE_REGS      a file: every (block, register) any stream wrote
 *   RKNPU_FAKE_REPORT    1: the totals at exit, on stderr
 *   RKNPU_FAKE_SOC       3588: answer as the RK3588 (three cores, its stream
 *                        rules, a CBUF a core); default the RK3576
 *   RKNPU_FAKE_M4        1: answer as the M4 driver (bypass, write-combined,
 *                        no PREP_BO / FINI_BO); default the M7 driver in
 *                        IOMMU mode with cached buffers
 *   RKNPU_FAKE_M6        1: answer as the M6 driver (no RKNPU_SUBMIT_CLEAN,
 *                        RKNPU_WAIT_PREP or RKNPU_WAIT_LEAN)
 *   RKNPU_FAKE_QUEUE     N > 1: rkx_queue_depth says N, and a SUBMIT behind the
 *                        same handle's running job is taken, in order (the
 *                        earlier one ends first), as rknpumcdm's Render path
 *                        queues a context's jobs (MCDM M3); default 1
 *   RKNPU_FAKE_BO64      1: one buffer at most RKNPU_BO_MAX_SIZE in IOMMU mode
 *                        too, as drivers before rknpu-bigbuf; otherwise the
 *                        device total there, and 64 MiB in bypass (M4) mode
 *
 * Built with RKNPU_FAKE_SIM (npu_cache_test-fake, with charsiu's
 * npu3588_sim.c) the jobs are computed, and a cached buffer has a memory of
 * its own behind the mapping: FINI_BO copies the mapping there, PREP_BO
 * copies it back, and the NPU sees only the memory. A maintenance step that
 * is missing gives a wrong result, as on the board.
 *   CHARSIU_MCDM_CACHED  as on rknpumcdm: 0 write-combined, 2 PREP_BO does
 *                        nothing; read when a device is opened
 *   RKNPU_FAKE_STALE     N: every Nth PREP_BO misses the buffer's last line
 *   RKNPU_FAKE_WRONG     N: the Nth SUBMIT's first output word has a bit wrong
 *   RKNPU_FAKE_WRONG_TASK, _ROW  with RKNPU_FAKE_WRONG: not the first word, but
 *                        that of this task and output row, both from 0
 *   RKNPU_FAKE_FAIL      N: the Nth SUBMIT and every one after it fails (-EIO)
 *   RKNPU_FAKE_CUT       1: a WAIT of under 10 ms cuts the job off (a job is
 *                        over at its SUBMIT here, so only the answer says so);
 *                        2: and the next SUBMIT's first output word has a bit
 *                        wrong
 *   RKNPU_FAKE_PER_PROCESS  1: as NpuPerProcess = 1, an IOMMU directory for
 *                        each process; a test says which process opens next
 *                        (rkx_fake_process)
 * Every byte such a job reads or writes goes through a model of the core's
 * IOMMU (simmmu.h), whose directory the driver's own code switches
 * (drivers/rknpu/npudom.h). The job walks the strides its stream names: the
 * input's line and surface, the output's surface. An address with no page
 * there is a page fault, which stops the job as RKNPU_JOB_MMU_FAULT.
 *
 * M6: a cached buffer counts the PREP_BO and FINI_BO it gets, and SUBMIT
 * refuses (-EIO, logged) a job whose stream buffer was written through its
 * mapping and never FINIed, which is the bug a cached buffer turns into
 * stale data on the board. "Written" is approximated: a buffer is dirty from
 * MAP_BO and from every PREP_BO until its next FINI_BO.
 *
 * M6, the shared CBUF: a SUBMIT while the other core's job is still running
 * counts as an overlap; if the two jobs' CBUF keys (rknpu_regcmd.h) collide
 * it is counted as a CBUF wait and the other job is finished first, as the
 * driver does. charsiu gives its two devices two windows, so a real run is
 * expected to overlap with no CBUF waits.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rknpu_ioctl.h"
#include "rknpu_regcmd.h"
#include "../rknpu_xport.h"
#ifdef RKNPU_FAKE_SIM
#include "charsiu_npu3588.h"
#include "simmmu.h"
#include "../../onnx/test/conv_sim.h"
#endif

#ifdef _WIN32
#include <malloc.h>
static int posix_memalign(void **p, size_t align, size_t size)
{
	*p = _aligned_malloc(size, align);
	return *p ? 0 : ENOMEM;
}
#define free_aligned(p) _aligned_free(p)
#else
#define free_aligned(p) free(p)
#endif

struct fbo {
	unsigned handle, addr, size;
	void *mem;
	void *dram;             /* RKNPU_FAKE_SIM: what the NPU sees; else mem */
	const struct rkx *owner;
	int mapped;
	int dirty;              /* M6: CPU access since the last FINI_BO */
#ifdef RKNPU_FAKE_SIM
	uint64_t pa;            /* of dram, as the IOMMU's tables say it */
#endif
};

#ifdef RKNPU_FAKE_SIM
/* a process that opened the device, as the driver's NPU_DOM */
struct fproc {
	unsigned id, refs;
	struct sim_dom *dom;
};
#endif

struct rkx {
	int open;
	int cached;             /* 1; RKNPU_FAKE_SIM: CHARSIU_MCDM_CACHED */
#ifdef RKNPU_FAKE_SIM
	struct fproc *proc;
#endif
};

struct fjob {
	unsigned long long seq;
	const struct rkx *owner;
	int active, polled, age;
	unsigned tasks;
	unsigned key;           /* M6: rknpu_rc_cbuf_key() over its streams */
	unsigned result, fault, done;   /* RKNPU_JOB_*, the address, tasks finished */
};

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static struct fbo *bos;
static unsigned nbo, capbo, next_handle;
static unsigned long long next_addr, total, total_peak, total_max, nbo_peak, bo_max_seen, bo_max;
static unsigned long long seqno;
static struct fjob core_job[RKNPU_NUM_CORES];
static struct fjob hist[RKNPU_JOB_HISTORY];
static unsigned hist_at;
static unsigned char arena[RKNPU_COPY_ARENA_BYTES];

/* statistics */
static unsigned long long n_submit, n_tasks, n_entries, max_tasks, max_entries, max_arena;
static unsigned long long n_busy, n_refused, n_wait, n_poll;
static unsigned long long n_prep, n_fini, n_unfini, n_overlap, n_cbuf_wait;
static unsigned long long n_clean, n_wprep;     /* M7: FINIs a SUBMIT did, PREPs a WAIT did */
static unsigned long long n_ufini, n_uprep;     /* M7: the same done by the caller (UCACHE) */
static int m4, m6, m7;          /* m7: answer as the M7 driver (no M8) */
static unsigned fake_queue = 1;  /* RKNPU_FAKE_QUEUE */
static unsigned long long n_queued;
static unsigned long long fail_at, wrong_at, n_asked;     /* RKNPU_FAKE_FAIL, _WRONG */
static unsigned wrong_task, wrong_row;
static int fake_cut;
static unsigned soc = 0x3576u, ncores = 2;      /* RKNPU_FAKE_SOC */
static const rknpu_rc_rules *rules = &rknpu_rc_rules_rk3576;
static unsigned dst_reg = RKNPU_RC_DPU_DST_ADDR;

static void bo_fini(struct fbo *b)
{
	b->dirty = 0;
	if (b->dram != b->mem)
		memcpy(b->dram, b->mem, b->size);
}

static void bo_prep(struct fbo *b)
{
	static unsigned long long n;
	static int stale = -1;
	unsigned keep = 0;

	b->dirty = 1;
	if (b->dram == b->mem || b->owner->cached == 2)
		return;
	if (stale < 0)
		stale = getenv("RKNPU_FAKE_STALE") ? atoi(getenv("RKNPU_FAKE_STALE")) : 0;
	if (stale > 0 && ++n % (unsigned)stale == 0)
		keep = 64;
	memcpy(b->mem, b->dram, b->size - keep);
}

#ifdef RKNPU_FAKE_SIM
static struct sim_mem phys;
static struct sim_mmu mmu[RKNPU_NUM_CORES];
static npud_core walk[RKNPU_NUM_CORES];
static int mmu_ready[RKNPU_NUM_CORES];
static struct fproc dom0 = { 0, 1, NULL }, *procs[64];
static unsigned open_as = 1;
static int per_process;
static unsigned long long n_faults;

static void mmu_enable(unsigned c, const struct fproc *p)
{
	/* core 0 has two instances, 1 and 2 one (NPU_SOC.MmuCount) */
	mmu[c].mem = &phys;
	mmu[c].ninst = c ? 1 : 2;
	sim_mmu_enable(&mmu[c], npud_dte(p->dom->dt_pa));
	walk[c].dom = p;
	mmu_ready[c] = 1;
}

/* NpuMmuEnsureLocked and NpuMmuUse */
static int mmu_use(unsigned c, const struct fproc *p)
{
	npud_ops o = sim_mmu_ops(&mmu[c]);

	if (!mmu_ready[c])
		mmu_enable(c, &dom0);
	mmu_ready[c] = npud_use(&walk[c], &o, mmu[c].ninst, p, npud_dte(p->dom->dt_pa));
	return mmu_ready[c];
}

static struct fproc *proc_get(void)
{
	unsigned i, room = 64;

	if (!dom0.dom) {
		dom0.dom = sim_dom_new(&phys);
		per_process = getenv("RKNPU_FAKE_PER_PROCESS") && atoi(getenv("RKNPU_FAKE_PER_PROCESS"));
	}
	if (!per_process)
		return &dom0;
	for (i = 0; i < 64; i++) {
		if (procs[i] && procs[i]->id == open_as) {
			procs[i]->refs++;
			return procs[i];
		}
		if (!procs[i])
			room = i;
	}
	if (room == 64)
		return NULL;
	procs[room] = calloc(1, sizeof(*procs[room]));
	if (!procs[room])
		return NULL;
	procs[room]->id = open_as;
	procs[room]->refs = 1;
	procs[room]->dom = sim_dom_new(&phys);
	return procs[room];
}

/* NpuDomPut */
static void proc_put(struct fproc *p)
{
	unsigned i;

	if (p == &dom0 || --p->refs)
		return;
	for (i = 0; i < ncores; i++)
		if (walk[i].dom == p && (!mmu_ready[i] || !mmu_use(i, &dom0))) {
			walk[i].dom = NULL;
			mmu_ready[i] = 0;
		}
	for (i = 0; i < 64; i++)
		if (procs[i] == p)
			procs[i] = NULL;
	sim_dom_free(&phys, p->dom);
	free(p);
}

static void bo_map(struct fbo *b)
{
	b->pa = sim_mem_add(&phys, b->dram, b->size / SIM_PAGE);
	sim_dom_map(&phys, b->owner->proc->dom, b->addr, b->pa, b->size / SIM_PAGE, 1);
}

/* NpuMmuUnmapLocked: the entries, then the line zapped on every core that pages */
static void bo_unmap(struct fbo *b)
{
	unsigned c, i, p;

	sim_dom_map(&phys, b->owner->proc->dom, b->addr, 0, b->size / SIM_PAGE, -1);
	for (c = 0; c < ncores; c++)
		for (i = 0; mmu_ready[c] && i < mmu[c].ninst; i++)
			for (p = 0; p < b->size / SIM_PAGE; p++)
				sim_mmu_wr(&mmu[c], i, RK_MMU_ZAP_ONE_LINE, b->addr + p * SIM_PAGE);
	sim_mem_drop(&phys, b->pa, b->size / SIM_PAGE);
}
#endif

static void bo_drop(struct fbo *b)
{
#ifdef RKNPU_FAKE_SIM
	bo_unmap(b);
#endif
	if (b->dram != b->mem)
		free(b->dram);
	free_aligned(b->mem);
}

/* the scan: (target << 16 | reg) -> count, for values inside a buffer */
#define SCAN_SLOTS 4096
struct slot { unsigned key; unsigned long long n; };
static struct slot scan[SCAN_SLOTS], regs[SCAN_SLOTS];
static const char *scan_path, *regs_path;
static int scribble;
static int inited;

static void report(void);

static void init(void)
{
	const char *e;

	if (inited)
		return;
	inited = 1;
	e = getenv("RKNPU_FAKE_BASE");
	next_addr = e ? strtoull(e, NULL, 0) : 0x40100000ull;
	e = getenv("RKNPU_FAKE_TOTAL_MB");
	total_max = e ? strtoull(e, NULL, 0) << 20 : RKNPU_BO_MAX_TOTAL;
	scan_path = getenv("RKNPU_FAKE_SCAN");
	scribble = getenv("RKNPU_FAKE_SCRIBBLE") != NULL;
	regs_path = getenv("RKNPU_FAKE_REGS");
	m4 = getenv("RKNPU_FAKE_M4") != NULL;
	m6 = m4 || getenv("RKNPU_FAKE_M6") != NULL;
	m7 = m6 || getenv("RKNPU_FAKE_M7") != NULL;
	e = getenv("RKNPU_FAKE_QUEUE");
	fake_queue = e && atoi(e) > 1 ? (unsigned)atoi(e) : 1;
	e = getenv("RKNPU_FAKE_FAIL");
	fail_at = e ? strtoull(e, NULL, 0) : 0;
	e = getenv("RKNPU_FAKE_WRONG");
	wrong_at = e ? strtoull(e, NULL, 0) : 0;
	e = getenv("RKNPU_FAKE_WRONG_TASK");
	wrong_task = e ? (unsigned)atoi(e) : 0;
	e = getenv("RKNPU_FAKE_WRONG_ROW");
	wrong_row = e ? (unsigned)atoi(e) : 0;
	e = getenv("RKNPU_FAKE_CUT");
	fake_cut = e ? atoi(e) : 0;
	e = getenv("RKNPU_FAKE_SOC");
	if (e && !strcmp(e, "3588")) {
		soc = RKNPU_SOC_RK3588;
		ncores = 3;
		rules = &rknpu_rc_rules_rk3588;
		dst_reg = 0x4020u;      /* DPU_DST_BASE_ADDR on the RK3588 (r88gen) */
		if (!getenv("RKNPU_FAKE_TOTAL_MB"))
			total_max = 3072ull << 20;
	}
	bo_max = m4 || getenv("RKNPU_FAKE_BO64") ? RKNPU_BO_MAX_SIZE : total_max;
	atexit(report);
}

static struct fbo *find(const struct rkx *x, unsigned handle)
{
	unsigned i;

	for (i = 0; i < nbo; i++)
		if (bos[i].handle == handle && bos[i].owner == x)
			return &bos[i];
	return NULL;
}

static struct fbo *find_range(const struct rkx *x, unsigned addr, unsigned len)
{
	unsigned i;

	for (i = 0; i < nbo; i++)
		if (bos[i].owner == x && addr >= bos[i].addr &&
		    (unsigned long long)addr + len <= (unsigned long long)bos[i].addr + bos[i].size)
			return &bos[i];
	return NULL;
}

static int any_range(unsigned addr)
{
	unsigned i;

	for (i = 0; i < nbo; i++)
		if (addr >= bos[i].addr && addr < bos[i].addr + bos[i].size)
			return 1;
	return 0;
}

static int in_bo(void *ctx, unsigned int addr)
{
	return find_range((const struct rkx *)ctx, addr, 1) != NULL;
}

static void count_in(struct slot *t, unsigned key)
{
	unsigned h = (key * 2654435761u) % SCAN_SLOTS, i;

	for (i = 0; i < SCAN_SLOTS; i++, h = (h + 1) % SCAN_SLOTS) {
		if (t[h].n && t[h].key != key)
			continue;
		t[h].key = key;
		t[h].n++;
		return;
	}
}

static void scan_count(unsigned key)
{
	count_in(scan, key);
}

/* the hardware "finishes" every job one IOCTL after it started */
static void tick(void)
{
	unsigned c;

	for (c = 0; c < ncores; c++)
		if (core_job[c].active && ++core_job[c].age >= 2)
			core_job[c].active = 0;
}

static void retire(unsigned c)
{
	if (!core_job[c].seq)
		return;
	hist[hist_at++ % RKNPU_JOB_HISTORY] = core_job[c];
}

static unsigned long long fake_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

/* M8: this host's copy and check time, as the driver's phases would say it */
static unsigned long long f_copy_ns, f_check_ns;

#ifdef RKNPU_FAKE_SIM
/*
 * One task through the core's IOMMU. charsiu's simulator computes on what
 * this hands it and takes only the packed input, so a stride that is not the
 * packed one is walked here, atom by atom, as the DMA would, and the
 * simulator gets the bytes that were there with the packed stride in its
 * copy of the stream. Its output goes surface by surface to where the stream
 * says. *fault: the address that has no page.
 */
struct sim_run {
	struct sim_mmu *u;
	uint32_t in_addr, line, surf;   /* the input's: bytes */
	uint32_t w, h;
	int packed;
	void *buf[8];
	unsigned nbuf;
	uint32_t out_addr;
	unsigned char *out;
	size_t out_len;
	int faulted;
};

static unsigned sim_reg(const uint64_t *w, unsigned n, unsigned reg)
{
	unsigned i, v = 0;

	for (i = 0; i < n; i++)
		if (RKNPU_RC_TARGET(w[i]) && RKNPU_RC_REG(w[i]) == reg)
			v = RKNPU_RC_VALUE(w[i]);
	return v;
}

static void sim_reg_set(uint64_t *w, unsigned n, unsigned reg, unsigned v)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (RKNPU_RC_TARGET(w[i]) && RKNPU_RC_REG(w[i]) == reg)
			w[i] = RKNPU_RC_ENTRY(RKNPU_RC_TARGET(w[i]), reg, v);
}

static void *sim_at(void *ctx, uint32_t addr, size_t len, int write)
{
	struct sim_run *r = ctx;
	unsigned char *p = r->nbuf < 8 ? calloc(1, len) : NULL;
	size_t at, row = (size_t)r->w * 16;
	unsigned y = 0;
	uint32_t from = addr;

	if (!p)
		return NULL;
	r->buf[r->nbuf++] = p;
	if (write) {
		r->out_addr = addr;
		r->out = p;
		r->out_len = len;
		return p;
	}
	if (addr != r->in_addr || r->packed) {
		if (!sim_mmu_copy(r->u, addr == r->in_addr ? 0 : r->u->ninst - 1, addr, p, len, 0))
			return p;
		r->faulted = 1;
		return NULL;
	}
	for (at = 0; at < len; at += row) {
		if (sim_mmu_copy(r->u, 0, from + y * r->line, p + at, row, 0)) {
			r->faulted = 1;
			return NULL;
		}
		if (++y == r->h) {
			y = 0;
			from += r->surf;
		}
	}
	return p;
}

/*
 * A convolution (onnx/npu_conv.c) that charsiu's simulator does not know: a
 * kernel, strides or borders, or an int32 output of some of the image's rows.
 * The last has an output surface larger than its rows, and says so in both
 * registers; a stream that says it in one is domtest's, and not a convolution.
 */
static int is_conv(const uint64_t *w, unsigned n)
{
	unsigned size = sim_reg(w, n, 0x1020), surf = sim_reg(w, n, 0x4024) >> 4;

	return sim_reg(w, n, 0x1038) >> 16 != 0x0101 || sim_reg(w, n, 0x1014) != (1 << 3 | 1) ||
	       (sim_reg(w, n, 0x1068) & 0xffff) ||
	       (sim_reg(w, n, 0x4010) == 4u << 29 && surf != (size >> 16) * (size & 0xffff) &&
		sim_reg(w, n, 0x40c0) >> 4 == surf * 8);
}

/* as sim_task() */
static int sim_conv(struct sim_mmu *u, const uint64_t *words, unsigned n, const char **why)
{
	struct conv_sim c;
	unsigned char *in, *wt, *out;
	unsigned g, y;
	int ret = -1;

	if (!conv_sim_read(words, n, &c, why))
		return -1;
	in = calloc(1, c.in_len);
	wt = malloc(c.wt_len);
	out = malloc(c.out_len);
	if (!in || !wt || !out) {
		*why = "out of memory";
		goto out;
	}
	ret = 1;
	for (g = 0; g < c.c / 16; g++)
		if (sim_mmu_copy(u, 0, c.in + (uint32_t)(g * c.surf), in + g * c.surf, c.line * c.ih, 0))
			goto out;
	if (sim_mmu_copy(u, u->ninst - 1, c.wt, wt, c.wt_len, 0))
		goto out;
	if (!conv_sim_run(&c, in, wt, out)) {
		*why = "out of memory";
		ret = -1;
		goto out;
	}
	for (g = 0; g < c.nk / 4; g++)
		for (y = 0; y < c.oh; y++) {
			size_t at = g * c.dsurf + y * c.drow;

			if (sim_mmu_copy(u, u->ninst - 1, c.out + (uint32_t)at, out + at, c.drow, 1))
				goto out;
		}
	ret = 0;
out:
	free(in);
	free(wt);
	free(out);
	return ret;
}

/* 0 done; 1 a page fault; -1 not a program the simulator knows (*why) */
static int sim_task(struct sim_mmu *u, const uint64_t *stream, unsigned n, const char **why)
{
	uint64_t *words;
	struct sim_run r;
	size_t surf, step, at;
	uint32_t con1, con2;
	int ret;

	if (is_conv(stream, n))
		return sim_conv(u, stream, n, why);
	words = malloc(n * sizeof(*words));
	if (!words)
		return -1;
	memcpy(words, stream, n * sizeof(*words));
	memset(&r, 0, sizeof(r));
	r.u = u;
	r.in_addr = sim_reg(words, n, 0x1070);
	r.w = sim_reg(words, n, 0x1020) >> 16;
	r.h = sim_reg(words, n, 0x1020) & 0xffff;
	con1 = sim_reg(words, n, 0x107c);
	con2 = sim_reg(words, n, 0x1080);
	r.line = con1 * 4;
	r.surf = (uint32_t)((int32_t)(con2 << 4) >> 4) * 16 + con1 * 16;
	r.packed = r.line == r.w * 16 && r.surf == r.w * r.h * 16;
	if (!r.packed && r.w && r.h) {
		sim_reg_set(words, n, 0x107c, r.w * 4);
		sim_reg_set(words, n, 0x1080, (r.w * r.h - r.w * 4) & 0x0fffffffu);
	}
	ret = rk3588_sim_task(words, n, sim_at, &r, why);
	/* the output, one surface of w x h atoms after another */
	surf = (size_t)r.w * r.h * 16;
	step = (size_t)(sim_reg(words, n, 0x4024) >> 4) * 16;
	for (at = 0; !ret && step && at < r.out_len; at += step)
		if (sim_mmu_copy(u, u->ninst - 1, r.out_addr + (uint32_t)at, r.out + at, surf, 1)) {
			r.faulted = 1;
			ret = -1;
		}
	while (r.nbuf)
		free(r.buf[--r.nbuf]);
	free(words);
	return r.faulted ? 1 : ret;
}

/* for port/test/domtest.c: rkx_open()s from here on are process id's */
void rkx_fake_process(unsigned id)
{
	pthread_mutex_lock(&lk);
	open_as = id;
	pthread_mutex_unlock(&lk);
}

/* a core's IOMMU, and how often it went to another directory */
struct sim_mmu *rkx_fake_mmu(unsigned core, unsigned *switches)
{
	*switches = walk[core].switches;
	return &mmu[core];
}
#endif

static int do_submit(struct rkx *x, const rknpu_submit_in *in, unsigned inlen, rknpu_submit_out *out)
{
	unsigned long long t0 = fake_ns(), tc = 0, tk = 0, ta, tb;
	unsigned i, at = 0, key = RKNPU_RC_CBUF_ANY, other = in->core ^ 1u;
	struct fjob *j;
	unsigned allowed = RKNPU_SUBMIT_NO_CRUMBS | RKNPU_SUBMIT_COPY | (m6 ? 0 : RKNPU_SUBMIT_CLEAN) |
			   (m7 ? 0 : RKNPU_SUBMIT_M7_PATH);
#ifdef RKNPU_FAKE_SIM
	unsigned faulted = 0, fault = 0, done = 0;
#endif

	if (in->core >= ncores || !in->task_count || in->task_count > RKNPU_MAX_TASKS ||
	    (in->flags & ~allowed))
		return -EINVAL;
	if ((in->flags & RKNPU_SUBMIT_CLEAN) &&
	    (inlen < sizeof(rknpu_submit_m7_in) ||
	     ((const rknpu_submit_m7_in *)in)->clean_count > RKNPU_M7_MAX_CLEAN))
		return -EINVAL;
	if (!(in->flags & RKNPU_SUBMIT_COPY))
		return -EINVAL;    /* charsiu always copies; the M3 path is rknputest's */
	for (i = 0; i < in->task_count; i++)
		if ((in->tasks[i].regcmd & 0xF) || !in->tasks[i].regcmd_count ||
		    in->tasks[i].regcmd_count > RKNPU_MAX_REGCMD)
			return -EINVAL;
	n_asked++;
	if (fail_at && n_asked >= fail_at)
		return -EIO;
	j = &core_job[in->core];
	if (j->active && fake_queue > 1 && j->owner == x) {
		n_queued++;             /* M3: behind its own job, which ends first */
		j->active = 0;
	} else if (j->active) {
		n_busy++;
		return -EBUSY;
	}
	/* M7: the deferred FINI_BOs, all of them before any stream is read */
	if (in->flags & RKNPU_SUBMIT_CLEAN) {
		const rknpu_submit_m7_in *m = (const rknpu_submit_m7_in *)in;

		for (i = 0; i < m->clean_count; i++)
			if (!find(x, m->clean[i]))
				return -EINVAL;     /* STATUS_INVALID_HANDLE */
		for (i = 0; i < m->clean_count; i++) {
			bo_fini(find(x, m->clean[i]));
			n_clean++;
		}
	}
#ifdef RKNPU_FAKE_SIM
	if (!mmu_use(in->core, x->proc))
		return -EIO;
#endif
	/* the copy and the check, as NpuCopyStreamsLocked */
	for (i = 0; i < in->task_count; i++) {
		unsigned fetched = (in->tasks[i].regcmd_count + 1) / 2 * 2, bad = 0, k;
		struct fbo *b = find_range(x, in->tasks[i].regcmd, fetched * 8);
		const uint64_t *src;
		uint64_t *dst;
		int why;

		if (!b)
			return -EINVAL;
		if (x->cached && !m4 && b->dirty) {
			n_unfini++;
			fprintf(stderr, "rknpu-fake: stream 0x%08x is in a cached buffer written "
				"since its last FINI_BO\n", in->tasks[i].regcmd);
			return -EIO;
		}
		if (at + fetched * 8 > sizeof(arena))
			return -E2BIG;
		src = (const uint64_t *)((unsigned char *)b->dram + (in->tasks[i].regcmd - b->addr));
		dst = (uint64_t *)(arena + at);
		ta = fake_ns();
		memcpy(dst, src, fetched * 8);
		tb = fake_ns();
		why = rknpu_rc_check_stream_rules(rules, (const unsigned long long *)dst, fetched, 0, in_bo, x,
						  &bad, NULL);
		key = rknpu_rc_cbuf_merge(key, rknpu_rc_cbuf_key((const unsigned long long *)dst, fetched), i == 0);
		tc += tb - ta;
		tk += fake_ns() - tb;
		if (why) {
			n_refused++;
			fprintf(stderr, "rknpu-fake: SUBMIT refused, stream 0x%08x entry %u "
				"(0x%016llx): %s\n", in->tasks[i].regcmd, bad,
				(unsigned long long)dst[bad], rknpu_rc_why(why));
			return -EACCES;
		}
#ifdef RKNPU_FAKE_SIM
		{
			const char *no = "";
			struct sim_mmu *u = &mmu[in->core];
			int r = faulted ? 0 : sim_task(u, dst, fetched, &no);

			if (r > 0) {
				unsigned f = 0;

				while (f + 1 < u->ninst && !(u->inst[f].status & RK_MMU_ST_PAGE_FAULT_ACTIVE))
					f++;
				faulted = 1;
				fault = u->inst[f].fault_addr;
				n_faults++;
			} else if (!r && !faulted) {
				done++;
			}
			if (r < 0) {
				n_refused++;
				fprintf(stderr, "rknpu-fake: not computed: %s\n", no);
				return -EACCES;
			}
			for (k = 0; wrong_at && n_asked == wrong_at && i == wrong_task && k < fetched; k++)
				if (dst[k] && RKNPU_RC_REG(dst[k]) == dst_reg) {
					/* a row of the output: its width in atoms of 16 bytes */
					unsigned row = ((sim_reg(dst, fetched, 0x3014) & 0xffff) + 1) * 16;
					unsigned at = RKNPU_RC_VALUE(dst[k]) + wrong_row * row;
					struct fbo *o = find_range(x, at, 4);

					if (o)
						((unsigned char *)o->dram)[at - o->addr + 1] ^= 1;
				}
		}
#endif
		if (regs_path)
			for (k = 0; k < fetched; k++)
				if (dst[k])
					count_in(regs, RKNPU_RC_TARGET(dst[k]) << 16 | RKNPU_RC_REG(dst[k]));
		if (scan_path)
			for (k = 0; k < fetched; k++) {
				unsigned v = RKNPU_RC_VALUE(dst[k]);

				if (dst[k] && v && any_range(v))
					scan_count(RKNPU_RC_TARGET(dst[k]) << 16 | RKNPU_RC_REG(dst[k]));
			}
		/* RKNPU_FAKE_SCRIBBLE: "write" the output, zeros from the DPU's
		 * destination to the end of its buffer, so charsiu's checks
		 * that the hardware wrote its output pass and the paths behind
		 * them run too. The numbers stay garbage. */
		if (scribble)
			for (k = 0; k < fetched; k++)
				if (dst[k] && RKNPU_RC_REG(dst[k]) == dst_reg) {
					struct fbo *o = find_range(x, RKNPU_RC_VALUE(dst[k]), 1);

					if (o)
						memset((unsigned char *)o->mem + (RKNPU_RC_VALUE(dst[k]) - o->addr), 0,
						       o->addr + o->size - RKNPU_RC_VALUE(dst[k]));
				}
		at += fetched * 8;
		n_entries += in->tasks[i].regcmd_count;
		if (in->tasks[i].regcmd_count > max_entries)
			max_entries = in->tasks[i].regcmd_count;
	}
	if (rules->shared_cbuf && core_job[other].active) {
		n_overlap++;
		if (rknpu_rc_cbuf_collide(key, core_job[other].key)) {
			n_cbuf_wait++;
			core_job[other].active = 0;     /* the driver waits for it */
		}
	}
	retire(in->core);
	memset(j, 0, sizeof(*j));
	j->seq = ++seqno;
	j->owner = x;
	j->active = 1;
	j->tasks = in->task_count;
	j->key = key;
	j->result = RKNPU_JOB_DONE;
	j->done = in->task_count;
#ifdef RKNPU_FAKE_SIM
	if (faulted) {
		j->result = RKNPU_JOB_MMU_FAULT;
		j->fault = fault;
		j->done = done;
		mmu_ready[in->core] = 0;        /* the core reset before the next job */
	}
#endif
	n_submit++;
	n_tasks += in->task_count;
	if (in->task_count > max_tasks)
		max_tasks = in->task_count;
	if (at > max_arena)
		max_arena = at;
	memset(out, 0, sizeof(*out));
	out->seqno = j->seq;
	out->core = in->core;
	out->drv_us = (unsigned)((fake_ns() - t0) / 1000);
	f_copy_ns = tc;
	f_check_ns = tk;
	return 0;
}

static int do_wait1(struct rkx *x, const rknpu_wait_in *in, rknpu_wait_out *o);

static int do_wait(struct rkx *x, const rknpu_wait_in *in, unsigned inlen, rknpu_wait_out *o)
{
	unsigned allowed = RKNPU_WAIT_POLL | (m6 ? 0 : RKNPU_WAIT_PREP | RKNPU_WAIT_LEAN);
	unsigned prep = 0;
	struct fbo *b;
	int r;

	if (in->flags & ~allowed)
		return -EINVAL;
	if (in->flags & RKNPU_WAIT_PREP) {
		if (inlen < sizeof(rknpu_wait_m7_in) || (in->flags & RKNPU_WAIT_POLL))
			return -EINVAL;
		prep = ((const rknpu_wait_m7_in *)in)->prep_handle;
	}
	r = do_wait1(x, in, o);
	if (r || !(in->flags & RKNPU_WAIT_PREP) || o->result == RKNPU_JOB_RUNNING)
		return r;
	b = find(x, prep);
	if (!b)
		return -EINVAL;
	bo_prep(b);             /* the CPU may write it from here */
	n_prep++;
	n_wprep++;
	o->m7_flags |= RKNPU_WAIT_OUT_PREPPED;
	return 0;
}

static int do_wait1(struct rkx *x, const rknpu_wait_in *in, rknpu_wait_out *o)
{
	unsigned c, h;

	memset(o, 0, sizeof(*o));
	o->seqno = in->seqno;
	n_wait++;
	for (c = 0; c < ncores; c++) {
		struct fjob *j = &core_job[c];

		if (j->seq != in->seqno || j->owner != x)
			continue;
		if (j->active && (in->flags & RKNPU_WAIT_POLL) && !j->polled) {
			j->polled = 1;
			n_poll++;
			o->result = RKNPU_JOB_RUNNING;
			return 0;
		}
		j->active = 0;
		o->result = j->result;
		o->core = c;
		o->task_count = j->tasks;
		o->tasks_done = j->done;
		o->fault_addr = j->fault;
		if (fake_cut && in->timeout_ms && in->timeout_ms < 10) {
			o->result = RKNPU_JOB_TIMEOUT;
			o->tasks_done = j->done / 2;
			if (fake_cut == 2)
				wrong_at = n_asked + 1;
		}
		return 0;
	}
	for (h = 0; h < RKNPU_JOB_HISTORY; h++)
		if (hist[h].seq == in->seqno && hist[h].owner == x) {
			o->result = hist[h].result;
			o->task_count = hist[h].tasks;
			o->tasks_done = hist[h].done;
			o->fault_addr = hist[h].fault;
			return 0;
		}
	o->result = RKNPU_JOB_UNKNOWN;
	return 0;
}

struct rkx *rkx_open(const char *path, int *err)
{
	struct rkx *x;

	(void)path;
	pthread_mutex_lock(&lk);
	init();
	pthread_mutex_unlock(&lk);
	if (getenv("RKNPU_FAKE_ABSENT")) {
		*err = -ENOENT;
		return NULL;
	}
	x = calloc(1, sizeof(*x));
	if (!x) {
		*err = -ENOMEM;
		return NULL;
	}
	x->open = 1;
	x->cached = 1;
#ifdef RKNPU_FAKE_SIM
	if (getenv("CHARSIU_MCDM_CACHED"))
		x->cached = atoi(getenv("CHARSIU_MCDM_CACHED"));
	pthread_mutex_lock(&lk);
	x->proc = proc_get();
	pthread_mutex_unlock(&lk);
	if (!x->proc) {
		free(x);
		*err = -ENOMEM;
		return NULL;
	}
#endif
	return x;
}

void rkx_close(struct rkx *x)
{
	unsigned i, c;

	pthread_mutex_lock(&lk);
	for (c = 0; c < ncores; c++)
		if (core_job[c].owner == x) {
			core_job[c].active = 0;
			core_job[c].owner = NULL;
		}
	for (i = 0; i < nbo;) {
		if (bos[i].owner == x) {
			total -= bos[i].size;
			bo_drop(&bos[i]);
			bos[i] = bos[--nbo];
		} else {
			i++;
		}
	}
#ifdef RKNPU_FAKE_SIM
	proc_put(x->proc);
#endif
	pthread_mutex_unlock(&lk);
	free(x);
}

int rkx_ioctl(struct rkx *x, unsigned int code, const void *in, unsigned int inlen,
	      void *out, unsigned int outlen, unsigned int *got)
{
	int r = 0;

	*got = 0;
	pthread_mutex_lock(&lk);
	tick();
	switch (code) {
	case IOCTL_RKNPU_GET_INFO: {
		rknpu_info *i = out;

		if (outlen < sizeof(*i)) { r = -EINVAL; break; }
		memset(i, 0, sizeof(*i));
		i->interface_version = RKNPU_INTERFACE_VERSION;
		i->struct_size = sizeof(*i);
		i->flags = RKNPU_INFO_INTERRUPTS_CONNECTED | RKNPU_INFO_DOMAINS_ON;
		i->core_count = ncores;
		i->soc = soc;
		if (soc == RKNPU_SOC_RK3588) {
			i->clocks.dsu0_hz = 187500000;          /* idle now, 1 GHz ring while it worked */
			i->clocks.busy_hz = 1004000000;
			i->clocks.max_hz = 1000000000;
		}
		i->m3_version = RKNPU_M3_VERSION;
		i->m4_version = RKNPU_M4_VERSION;
		i->copy_arena_bytes = RKNPU_COPY_ARENA_BYTES;
		i->bo_max_kib = (unsigned)(bo_max >> 10);
		i->bo_max_total_kib = (unsigned)((m4 ? RKNPU_BO_MAX_TOTAL :
					soc == RKNPU_SOC_RK3588 ? 3072ull << 20 : RKNPU_BO_MAX_TOTAL_IOMMU) >> 10);
		if (!m4) {
			i->m6_version = RKNPU_M6_VERSION;
			i->mem_mode = RKNPU_MEM_IOMMU;
			i->bo_cached = x->cached != 0;
		}
		if (!m6)
			i->m7_version = RKNPU_M7_VERSION;
		if (!m7)
			i->m8_version = RKNPU_M8_VERSION;
		*got = sizeof(*i);
		break;
	}
	case IOCTL_RKNPU_CREATE_BO: {
		rknpu_create_bo req;
		unsigned size;
		void *mem;

		if (inlen < sizeof(req) || outlen < sizeof(req)) { r = -EINVAL; break; }
		memcpy(&req, in, sizeof(req));
		if (req.flags || !req.size || req.size > bo_max) { r = -EINVAL; break; }
		size = (req.size + 4095u) & ~4095u;
		if (total + size > total_max) { r = -ENOSPC; break; }
		/* a guard page between buffers, so an off-by-one is outside both */
		if (next_addr + size + 4096 > 0x100000000ull) { r = -ENOMEM; break; }
		if (posix_memalign(&mem, 4096, size)) { r = -ENOMEM; break; }
		memset(mem, 0, size);
		if (nbo == capbo) {
			struct fbo *nb = realloc(bos, (capbo ? capbo * 2 : 256) * sizeof(*bos));

			if (!nb) { free_aligned(mem); r = -ENOMEM; break; }
			bos = nb;
			capbo = capbo ? capbo * 2 : 256;
		}
		bos[nbo].handle = ++next_handle;
		bos[nbo].addr = (unsigned)next_addr;
		bos[nbo].size = size;
		bos[nbo].mem = bos[nbo].dram = mem;
#ifdef RKNPU_FAKE_SIM
		if (x->cached) {
			bos[nbo].dram = calloc(1, size);
			if (!bos[nbo].dram) { free_aligned(mem); r = -ENOMEM; break; }
		}
#endif
		bos[nbo].owner = x;
		bos[nbo].mapped = 0;
#ifdef RKNPU_FAKE_SIM
		bo_map(&bos[nbo]);
#endif
		next_addr += size + 4096;
		total += size;
		if (total > total_peak)
			total_peak = total;
		if (++nbo > nbo_peak)
			nbo_peak = nbo;
		if (size > bo_max_seen)
			bo_max_seen = size;
		req.size = size;
		req.flags = m4 || !x->cached ? 0 : RKNPU_BO_CACHED;
		req.handle = bos[nbo - 1].handle;
		req.dma_address = bos[nbo - 1].addr;
		memcpy(out, &req, sizeof(req));
		*got = sizeof(req);
		break;
	}
	case IOCTL_RKNPU_MAP_BO: {
		rknpu_map_bo m;
		struct fbo *b;

		if (inlen < sizeof(m) || outlen < sizeof(m)) { r = -EINVAL; break; }
		memcpy(&m, in, sizeof(m));
		b = find(x, m.handle);
		if (!b) { r = -EINVAL; break; }
		if (b->mapped) { r = -EIO; break; }
		b->mapped = 1;
		b->dirty = !m4;
		m.user_va = (unsigned long long)(uintptr_t)b->mem;
		memcpy(out, &m, sizeof(m));
		*got = sizeof(m);
		break;
	}
	case IOCTL_RKNPU_FREE_BO: {
		rknpu_bo_handle h;
		struct fbo *b;
		unsigned c;

		if (inlen < sizeof(h)) { r = -EINVAL; break; }
		memcpy(&h, in, sizeof(h));
		b = find(x, h.handle);
		if (!b) { r = -EINVAL; break; }
		for (c = 0; c < ncores; c++)
			if (core_job[c].active && core_job[c].owner == x)
				r = -EBUSY;
		if (r)
			break;
		total -= b->size;
		bo_drop(b);
		*b = bos[--nbo];
		break;
	}
	case IOCTL_RKNPU_PREP_BO:
	case IOCTL_RKNPU_FINI_BO: {
		rknpu_bo_sync bs;
		struct fbo *b;

		if (m4 || inlen < sizeof(bs)) { r = -EINVAL; break; }
		memcpy(&bs, in, sizeof(bs));
		b = find(x, bs.handle);
		if (!b || bs.flags || (unsigned long long)bs.offset + bs.length > b->size) { r = -EINVAL; break; }
		if (code == IOCTL_RKNPU_PREP_BO) {
			n_prep++;
			bo_prep(b);
		} else {
			n_fini++;
			bo_fini(b);
		}
		break;
	}
	case IOCTL_RKNPU_SUBMIT:
		if (inlen < sizeof(rknpu_submit_in) || outlen < sizeof(rknpu_submit_out)) {
			r = -EINVAL;
			break;
		}
		r = do_submit(x, in, inlen, out);
		if (!r)
			*got = sizeof(rknpu_submit_out);
		/* M8: the phase split, when the caller asks for it */
		if (!r && !m7 && outlen >= sizeof(rknpu_submit_m8_out)) {
			rknpu_submit_m8_out *o8 = out;

			memset(o8->phase_ns, 0, sizeof(o8->phase_ns));
			o8->phase_ns[RKNPU_SP_COPY] = (unsigned)f_copy_ns;
			o8->phase_ns[RKNPU_SP_CHECK] = (unsigned)f_check_ns;
			o8->phase_ns[RKNPU_SP_TOTAL] = o8->base.drv_us * 1000u;
			*got = sizeof(*o8);
		}
		break;
	case IOCTL_RKNPU_WAIT:
		if (inlen < sizeof(rknpu_wait_in) || outlen < sizeof(rknpu_wait_out)) {
			r = -EINVAL;
			break;
		}
		r = do_wait(x, in, inlen, out);
		if (!r)
			*got = sizeof(rknpu_wait_out);
		break;
	default:
		r = -EINVAL;
	}
	pthread_mutex_unlock(&lk);
	return r;
}

const char *rkx_name(struct rkx *x)
{
	(void)x;
	return "fake";
}

void rkx_note_outs(struct rkx *x, const unsigned int *handles, unsigned int n)
{
	(void)x;
	(void)handles;
	(void)n;
}

unsigned int rkx_queue_depth(struct rkx *x)
{
	(void)x;
	pthread_mutex_lock(&lk);
	init();
	pthread_mutex_unlock(&lk);
	return fake_queue;
}

/* M3: WAIT IOCTLs so far, and SUBMITs taken behind the same handle's job */
void rkx_fake_queue_counts(unsigned long long *waits, unsigned long long *queued)
{
	*waits = n_wait;
	*queued = n_queued;
}

void rkx_pause(unsigned int us)
{
	struct timespec ts = { 0, (long)us * 1000 };

	if (us)
		nanosleep(&ts, NULL);
	else
		sched_yield();
}

void rkx_relax(void)
{
	sched_yield();
}

unsigned long long rkx_now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000;
}

void rkx_wmb(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

const char *rkx_mem_report(void)
{
	return "no memory counters on the host";
}

void charsiu_port_crash_handler_install(void)
{
}

/* M7: the host has no NPU to be coherent with; RKNPU_FAKE_UCACHE=1 says
 * user mode may do the maintenance, which is then a fence */
int rkx_dc_usable(void)
{
	return getenv("RKNPU_FAKE_UCACHE") != NULL;
}

/* the buffer whose mapping p is, marked as its FINI_BO (clean) or PREP_BO
 * (dirty from here) would mark it */
static void fake_dc(const void *p, size_t n, int dirty)
{
	unsigned i;

	(void)n;
	pthread_mutex_lock(&lk);
	for (i = 0; i < nbo; i++)
		if (bos[i].mem == p) {
			if (dirty) {
				bo_prep(&bos[i]);
				n_uprep++;
			} else {
				bo_fini(&bos[i]);
				n_ufini++;
			}
			break;
		}
	pthread_mutex_unlock(&lk);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void rkx_dc_clean(const void *p, size_t n)
{
	fake_dc(p, n, 0);
}

void rkx_dc_clean_inval(const void *p, size_t n)
{
	fake_dc(p, n, 1);
}

/* for port/test/devtest.c (M7) */
void rkx_fake_m7_counts(unsigned long long *cleans, unsigned long long *wait_preps,
			unsigned long long *ufinis, unsigned long long *upreps)
{
	pthread_mutex_lock(&lk);
	*cleans = n_clean;
	*wait_preps = n_wprep;
	*ufinis = n_ufini;
	*upreps = n_uprep;
	pthread_mutex_unlock(&lk);
}

/* for port/test/devtest.c (M6) */
void rkx_fake_cbuf_counts(unsigned long long *overlaps, unsigned long long *waits)
{
	pthread_mutex_lock(&lk);
	*overlaps = n_overlap;
	*waits = n_cbuf_wait;
	pthread_mutex_unlock(&lk);
}

void rkx_fake_sync_counts(unsigned long long *preps, unsigned long long *finis,
			  unsigned long long *unfinished)
{
	pthread_mutex_lock(&lk);
	*preps = n_prep;
	*finis = n_fini;
	*unfinished = n_unfini;
	pthread_mutex_unlock(&lk);
}

/* for port/test/devtest.c */
void rkx_fake_counts(unsigned long long *submits, unsigned long long *busy,
		     unsigned long long *refused, unsigned long long *maxt)
{
	pthread_mutex_lock(&lk);
	*submits = n_submit;
	*busy = n_busy;
	*refused = n_refused;
	*maxt = max_tasks;
	pthread_mutex_unlock(&lk);
}

static int scan_cmp(const void *a, const void *b)
{
	unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;

	return x < y ? -1 : x > y;
}

/* "0xTTTT 0xRRRR count" per (block, register), sorted */
static void dump(const struct slot *t, const char *path)
{
	static unsigned keys[SCAN_SLOTS];
	unsigned i, n = 0;
	FILE *f = fopen(path, "w");

	if (!f)
		return;
	for (i = 0; i < SCAN_SLOTS; i++)
		if (t[i].n)
			keys[n++] = t[i].key;
	qsort(keys, n, sizeof(keys[0]), scan_cmp);
	for (i = 0; i < n; i++) {
		unsigned h = (keys[i] * 2654435761u) % SCAN_SLOTS;

		while (t[h].key != keys[i] || !t[h].n)
			h = (h + 1) % SCAN_SLOTS;
		fprintf(f, "0x%04x 0x%04x %llu\n", keys[i] >> 16, keys[i] & 0xFFFF, t[h].n);
	}
	fclose(f);
}

static void report(void)
{
	if (scan_path)
		dump(scan, scan_path);
	if (regs_path)
		dump(regs, regs_path);
	if (getenv("RKNPU_FAKE_REPORT"))
		fprintf(stderr, "rknpu-fake: %llu SUBMITs, %llu tasks (max %llu a SUBMIT), "
			"%llu entries (max %llu a stream), arena peak %llu bytes, %llu busy, "
			"%llu refused, %llu waits (%llu polled RUNNING); buffers peak %llu "
			"(%.1f MiB), largest %.1f MiB; %llu PREP_BO, %llu FINI_BO, %llu jobs "
			"from unflushed streams; %llu SUBMITs overlapped the other core's job, "
			"%llu of them on the same CBUF window (waited); M7: %llu FINIs by SUBMIT, "
			"%llu PREPs by WAIT\n",
			n_submit, n_tasks, max_tasks, n_entries, max_entries, max_arena, n_busy,
			n_refused, n_wait, n_poll, nbo_peak, total_peak / 1048576.0,
			bo_max_seen / 1048576.0, n_prep, n_fini, n_unfini, n_overlap, n_cbuf_wait,
			n_clean, n_wprep);
}

/* charsiu_npu_lock: one process here, nothing to wait for */
int rkx_npu_lock(void)
{
	return 0;
}
