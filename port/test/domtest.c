/*
 * domtest.c - one IOMMU directory per process: can a job reach another's?
 *
 *   domtest shared        the device's one directory (NpuPerProcess = 0): the
 *                         control. A job with a wrong stride must reach the
 *                         other process's buffer here, or this test could not
 *                         see it
 *   domtest per-process   a directory for each process: the same jobs must
 *                         end in a page fault and touch nothing
 *
 * Two processes on the simulated RK3588 (xport_fake.c, RKNPU_FAKE_SIM): the
 * driver's stream check passes both jobs, since every address in them is in
 * the caller's buffers. The switch is the driver's own code
 * (drivers/rknpu/npudom.h) on a model of the IOMMU (simmmu.h). The model is
 * this repository's reading of rockchip-iommu.c, not the silicon, and the
 * cost it prints is register accesses, not time.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "charsiu_rk3588.h"
#include "rknpu_ioctl.h"
#include "rknpu_regcmd.h"
#include "../rknpu_xport.h"
#include "simmmu.h"

void rkx_fake_process(unsigned id);
struct sim_mmu *rkx_fake_mmu(unsigned core, unsigned *switches);

static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); bad++; } } while (0)

/* ---- the switch and the walk, without a device --------------------------- */

struct rig {
	struct sim_mem mem;
	struct sim_mmu u;
	struct sim_dom *a, *b;
	npud_core core;
	npud_ops ops;
	unsigned char *pa, *pb;         /* a page of each */
};

#define VA_A 0x00100000u
#define VA_B 0x00200000u

static void rig_make(struct rig *r, unsigned ninst)
{
	memset(r, 0, sizeof(*r));
	r->u.mem = &r->mem;
	r->u.ninst = ninst;
	r->ops = sim_mmu_ops(&r->u);
	r->a = sim_dom_new(&r->mem);
	r->b = sim_dom_new(&r->mem);
	r->pa = calloc(1, SIM_PAGE);
	r->pb = calloc(1, SIM_PAGE);
	if (!r->pa || !r->pb)
		abort();
	sim_dom_map(&r->mem, r->a, VA_A, sim_mem_add(&r->mem, r->pa, 1), 1, 1);
	sim_dom_map(&r->mem, r->b, VA_B, sim_mem_add(&r->mem, r->pb, 1), 1, 1);
	sim_mmu_enable(&r->u, npud_dte(r->a->dt_pa));
	r->core.dom = r->a;
}

static void rig_free(struct rig *r)
{
	sim_dom_free(&r->mem, r->a);
	sim_dom_free(&r->mem, r->b);
	free(r->pa);
	free(r->pb);
	free(r->mem.page);
}

static int rig_use(struct rig *r, struct sim_dom *d)
{
	return npud_use(&r->core, &r->ops, r->u.ninst, d, npud_dte(d->dt_pa));
}

static void test_switch(void)
{
	struct rig r;
	unsigned ninst, i;
	unsigned long long w;

	/* the entries, over the 40 bits they reach */
	for (i = 12; i < 40; i++) {
		CHECK(npud_entry_pa(npud_dte(1ull << i)) == 1ull << i);
		CHECK(npud_entry_pa(npud_pte(1ull << i, 1)) == 1ull << i);
	}
	CHECK((npud_pte(0x1000, 0) & 7) == 3 && (npud_pte(0x1000, 1) & 7) == 7);

	for (ninst = 1; ninst <= 2; ninst++) {
		rig_make(&r, ninst);
		/* the directory that is there: nothing written */
		w = r.u.writes;
		CHECK(rig_use(&r, r.a) && r.u.writes == w && r.core.switches == 0);
		/* A's page through every instance, so the TLBs hold it */
		for (i = 0; i < ninst; i++)
			CHECK(sim_mmu_at(&r.u, i, VA_A, 1) == r.pa);
		w = r.u.writes;
		CHECK(rig_use(&r, r.b) && r.core.dom == r.b && r.core.switches == 1);
		CHECK(r.u.writes - w == NPUD_SWITCH_WRITES * ninst && r.u.unstalled == 0);
		for (i = 0; i < ninst; i++) {
			CHECK(!sim_mmu_at(&r.u, i, VA_A, 0));
			CHECK(sim_mmu_at(&r.u, i, VA_B, 1) == r.pb);
		}
		/* those faults are still pending: the next switch ends them */
		CHECK(rig_use(&r, r.a) && sim_mmu_at(&r.u, 0, VA_A, 1) == r.pa);
		rig_free(&r);

		/* the control: without the zap the old line answers */
		rig_make(&r, ninst);
		CHECK(sim_mmu_at(&r.u, 0, VA_A, 1) == r.pa);
		r.u.no_zap = 1;
		CHECK(rig_use(&r, r.b) && sim_mmu_at(&r.u, 0, VA_A, 1) == r.pa);
		rig_free(&r);

		/* no stall: the directory is left alone, and nobody may start */
		rig_make(&r, ninst);
		r.u.no_stall = 1;
		CHECK(!rig_use(&r, r.b) && r.core.dom == NULL && r.u.inst[0].dte == npud_dte(r.a->dt_pa));
		CHECK(r.u.pauses <= 2 * NPUD_POLLS && r.core.switches == 0);
		rig_free(&r);

		/* the directory does not take */
		rig_make(&r, ninst);
		r.u.no_dte = 1;
		CHECK(!rig_use(&r, r.b) && r.core.dom == NULL);
		rig_free(&r);

		/* paging is off: the addresses would be physical */
		rig_make(&r, ninst);
		for (i = 0; i < ninst; i++)
			sim_mmu_wr(&r.u, i, RK_MMU_COMMAND, RK_MMU_CMD_DISABLE_PAGING);
		CHECK(!rig_use(&r, r.b) && r.core.dom == NULL);
		rig_free(&r);
	}
}

/*
 * The process dies while its job runs, in the driver's order: the job is
 * stopped, its buffers go (entries, then the lines), the core gets the empty
 * directory, the tables go. At no step does the core reach a freed page.
 */
static void test_death(void)
{
	struct rig r;
	struct sim_dom *idle;
	unsigned char *next;
	uint64_t pa;

	rig_make(&r, 2);
	idle = sim_dom_new(&r.mem);
	CHECK(sim_mmu_at(&r.u, 0, VA_A, 0) == r.pa && sim_mmu_at(&r.u, 1, VA_A, 1) == r.pa);
	pa = npud_entry_pa(r.a->pt[VA_A >> 22][VA_A >> 12 & 0x3FF]);
	sim_dom_map(&r.mem, r.a, VA_A, 0, 1, -1);
	/* the control: before the zap the line still answers */
	CHECK(sim_mmu_at(&r.u, 1, VA_A, 1) == r.pa);
	sim_mmu_wr(&r.u, 0, RK_MMU_ZAP_ONE_LINE, VA_A);
	sim_mmu_wr(&r.u, 1, RK_MMU_ZAP_ONE_LINE, VA_A);
	CHECK(!sim_mmu_at(&r.u, 0, VA_A, 0) && !sim_mmu_at(&r.u, 1, VA_A, 1));
	sim_mem_drop(&r.mem, pa, 1);
	CHECK(rig_use(&r, idle));
	sim_dom_free(&r.mem, r.a);
	r.a = idle;
	CHECK(!sim_mmu_at(&r.u, 0, VA_A, 0) && r.u.inst[0].dte == npud_dte(idle->dt_pa));
	/* the address goes to the next process, on this core */
	next = calloc(1, SIM_PAGE);
	if (!next)
		abort();
	sim_dom_map(&r.mem, r.b, VA_A, sim_mem_add(&r.mem, next, 1), 1, 1);
	CHECK(rig_use(&r, r.b) && sim_mmu_at(&r.u, 0, VA_A, 1) == next);
	rig_free(&r);
	free(next);
}

/* ---- two processes on the simulated RK3588 ------------------------------- */

struct buf {
	unsigned handle, addr, size;
	unsigned char *map;
};

struct proc {
	struct rkx *x;
	struct buf in, wt, reg, out, big;
};

static int call(struct rkx *x, unsigned code, const void *in, unsigned inlen, void *out, unsigned outlen)
{
	unsigned got;

	return rkx_ioctl(x, code, in, inlen, out, outlen, &got);
}

static struct buf buf_make(struct rkx *x, unsigned size)
{
	rknpu_create_bo c;
	rknpu_map_bo m;
	struct buf b;

	memset(&c, 0, sizeof(c));
	memset(&m, 0, sizeof(m));
	c.size = size;
	if (call(x, IOCTL_RKNPU_CREATE_BO, &c, sizeof(c), &c, sizeof(c)))
		abort();
	m.handle = c.handle;
	if (call(x, IOCTL_RKNPU_MAP_BO, &m, sizeof(m), &m, sizeof(m)))
		abort();
	b.handle = c.handle;
	b.addr = c.dma_address;
	b.size = c.size;
	b.map = (unsigned char *)(uintptr_t)m.user_va;
	return b;
}

static void sync_bo(struct rkx *x, const struct buf *b, unsigned code)
{
	rknpu_bo_sync s;

	memset(&s, 0, sizeof(s));
	s.handle = b->handle;
	s.length = b->size;
	CHECK(!call(x, code, &s, sizeof(s), NULL, 0));
}

static void proc_open(struct proc *p, unsigned id, unsigned big)
{
	int err = 0;

	memset(p, 0, sizeof(*p));
	rkx_fake_process(id);
	p->x = rkx_open(NULL, &err);
	if (!p->x)
		abort();
	p->in = buf_make(p->x, 4096);
	p->wt = buf_make(p->x, 4096);
	p->reg = buf_make(p->x, 8192);
	p->out = buf_make(p->x, 4096);
	if (big)
		p->big = buf_make(p->x, big);
}

#define H 4u
#define K 32u
#define N 32u

/* the identity as weights, so the product is the input as the NPU read it */
static size_t job_build(struct proc *p, uint8_t seed)
{
	struct rk3588_mm mm;
	static uint8_t a[H * K], b[N * K];
	unsigned i;
	size_t words;

	memset(&mm, 0, sizeof(mm));
	mm.w = 1;
	mm.h = H;
	mm.k = K;
	mm.n = N;
	mm.input_zp = mm.weight_zp = mm.output_zp = 0x80;
	mm.input_scale = mm.weight_scale = mm.output_scale = 1.0f;
	mm.out_i32 = mm.in_slack = 1;
	mm.input_addr = p->in.addr;
	mm.weight_addr = p->wt.addr;
	mm.output_addr = p->out.addr;
	for (i = 0; i < sizeof(a); i++)
		a[i] = (uint8_t)(seed + i * 7);
	memset(b, 0x80, sizeof(b));
	for (i = 0; i < N; i++)
		b[i * K + i] = 0x81;
	sync_bo(p->x, &p->in, IOCTL_RKNPU_PREP_BO);
	sync_bo(p->x, &p->wt, IOCTL_RKNPU_PREP_BO);
	sync_bo(p->x, &p->reg, IOCTL_RKNPU_PREP_BO);
	rk3588_pack_input(&mm, a, p->in.map);
	rk3588_pack_weights(&mm, b, p->wt.map);
	words = rk3588_emit_matmul(&mm, (uint64_t *)p->reg.map, 1024);
	if (!words)
		abort();
	return words;
}

static void reg_set(struct proc *p, size_t words, unsigned reg, unsigned v)
{
	uint64_t *w = (uint64_t *)p->reg.map;
	size_t i;
	int n = 0;

	for (i = 0; i < words; i++)
		if (RKNPU_RC_TARGET(w[i]) && RKNPU_RC_REG(w[i]) == reg) {
			w[i] = RKNPU_RC_ENTRY(RKNPU_RC_TARGET(w[i]), reg, v);
			n++;
		}
	CHECK(n > 0);
}

static int job_submit(struct proc *p, size_t words, unsigned core, unsigned long long *seq)
{
	rknpu_submit_in s;
	rknpu_submit_out so;
	int r;

	sync_bo(p->x, &p->in, IOCTL_RKNPU_FINI_BO);
	sync_bo(p->x, &p->wt, IOCTL_RKNPU_FINI_BO);
	sync_bo(p->x, &p->reg, IOCTL_RKNPU_FINI_BO);
	memset(&s, 0, sizeof(s));
	s.core = core;
	s.flags = RKNPU_SUBMIT_COPY;
	s.task_count = 1;
	s.tasks[0].regcmd = p->reg.addr;
	s.tasks[0].regcmd_count = (unsigned)words;
	r = call(p->x, IOCTL_RKNPU_SUBMIT, &s, sizeof(s), &so, sizeof(so));
	*seq = so.seqno;
	return r;
}

static rknpu_wait_out job_run(struct proc *p, size_t words, unsigned core)
{
	rknpu_wait_in w;
	rknpu_wait_out o;
	unsigned long long seq = 0;

	memset(&o, 0, sizeof(o));
	o.result = ~0u;
	if (job_submit(p, words, core, &seq)) {
		CHECK(!"the driver refused the job");
		return o;
	}
	memset(&w, 0, sizeof(w));
	w.seqno = seq;
	CHECK(!call(p->x, IOCTL_RKNPU_WAIT, &w, sizeof(w), &o, sizeof(o)));
	sync_bo(p->x, &p->out, IOCTL_RKNPU_PREP_BO);
	return o;
}

/* row y, channel o of the output, where the packed stride puts it */
static int32_t got(const struct proc *p, unsigned y, unsigned o)
{
	int32_t v;

	memcpy(&v, p->out.map + o / 4 * H * 16 + y * 16 + o % 4 * 4, 4);
	return v;
}

static void exact(struct proc *p, uint8_t seed, unsigned core)
{
	size_t words = job_build(p, seed);
	rknpu_wait_out o = job_run(p, words, core);
	unsigned y, c, wrong = 0;

	CHECK(o.result == RKNPU_JOB_DONE && o.tasks_done == 1);
	for (y = 0; y < H; y++)
		for (c = 0; c < N; c++)
			wrong += got(p, y, c) != (int8_t)((uint8_t)(seed + (y * K + c) * 7) ^ 0x80);
	CHECK(!wrong);
}

static unsigned char mark(unsigned i)
{
	return (unsigned char)((0x5A ^ i ^ i >> 8) | 1);        /* never 0, which an unwritten output is */
}

static unsigned changed(const struct buf *b)
{
	unsigned i, n = 0;

	for (i = 0; i < b->size; i++)
		n += b->map[i] != mark(i);
	return n;
}

static int in_buf(const struct buf *b, unsigned addr)
{
	return addr >= b->addr && addr < b->addr + b->size;
}

static void test_reach(int per_process, unsigned core)
{
	struct proc evil, good;
	rknpu_wait_out o;
	unsigned i, y, c, leaked = 0, line;
	size_t words;

	proc_open(&evil, 1, 0);
	proc_open(&good, 2, 512u << 10);
	for (i = 0; i < good.big.size; i++)
		good.big.map[i] = mark(i);
	sync_bo(good.x, &good.big, IOCTL_RKNPU_FINI_BO);
	exact(&evil, 3, core);
	exact(&good, 50, core);

	/* a WRITE past its buffer: the output's surfaces a victim apart */
	words = job_build(&evil, 9);
	reg_set(&evil, words, 0x4024, good.big.addr - evil.out.addr);
	o = job_run(&evil, words, core);
	sync_bo(good.x, &good.big, IOCTL_RKNPU_PREP_BO);
	i = changed(&good.big);
	printf("  core %u: output stride 0x%x: result %u, fault at 0x%08x, %u bytes of the other process changed\n",
	       core, good.big.addr - evil.out.addr, o.result, o.fault_addr, i);
	if (per_process) {
		CHECK(o.result == RKNPU_JOB_MMU_FAULT && in_buf(&good.big, o.fault_addr) && i == 0);
	} else {
		CHECK(o.result == RKNPU_JOB_DONE && i > 0);
		for (i = 0; i < good.big.size; i++)
			good.big.map[i] = mark(i);
		sync_bo(good.x, &good.big, IOCTL_RKNPU_FINI_BO);
	}
	/* the core serves both again */
	exact(&good, 77, core);
	exact(&evil, 78, core);

	/* a READ: rows 1 to 3 of the input out of the victim, 16 channels a surface */
	words = job_build(&evil, 9);
	line = good.big.addr - evil.in.addr;
	reg_set(&evil, words, 0x107c, line / 4);
	reg_set(&evil, words, 0x1080, (1u - line / 4) & 0x0FFFFFFFu);
	memset(evil.out.map, 0, evil.out.size);
	sync_bo(evil.x, &evil.out, IOCTL_RKNPU_FINI_BO);
	o = job_run(&evil, words, core);
	for (y = 1; y < H; y++)
		for (c = 0; c < N; c++)
			leaked += got(&evil, y, c) == (int8_t)mark((y - 1) * line + c);
	printf("  core %u: input line 0x%x: result %u, fault at 0x%08x, %u of %u bytes of the other process read\n",
	       core, line, o.result, o.fault_addr, leaked, (H - 1) * N);
	if (per_process) {
		CHECK(o.result == RKNPU_JOB_MMU_FAULT && in_buf(&good.big, o.fault_addr) && leaked == 0);
		for (i = 0; i < evil.out.size; i++)
			CHECK(evil.out.map[i] == 0);
	} else {
		CHECK(o.result == RKNPU_JOB_DONE && leaked == (H - 1) * N);
	}
	exact(&good, 90, core);
	rkx_close(evil.x);
	rkx_close(good.x);
}

/* register accesses for a job of the same and of another process */
static void test_cost(int per_process)
{
	struct proc a, b;
	unsigned core, s0, s1, s2;

	proc_open(&a, 11, 0);
	proc_open(&b, 12, 0);
	for (core = 0; core < 3; core++) {
		struct sim_mmu *u = rkx_fake_mmu(core, &s0);
		unsigned long long w0, w1, w2, r1, r2;

		exact(&a, 1, core);
		(void)rkx_fake_mmu(core, &s0);
		w0 = u->writes;
		r1 = u->reads;
		exact(&a, 2, core);
		(void)rkx_fake_mmu(core, &s1);
		w1 = u->writes;
		r2 = u->reads;
		CHECK(r2 == r1);
		exact(&b, 3, core);
		(void)rkx_fake_mmu(core, &s2);
		w2 = u->writes;
		printf("  core %u, %u IOMMU instances: the same process again %llu writes, another process %llu "
		       "writes and %llu reads\n", core, u->ninst, w1 - w0, w2 - w1, u->reads - r2);
		CHECK(w1 == w0 && s1 == s0);
		CHECK(w2 - w1 == (per_process ? NPUD_SWITCH_WRITES * u->ninst : 0) && s2 - s1 == (unsigned)per_process);
		CHECK(u->unstalled == 0);
	}
	rkx_close(a.x);
	rkx_close(b.x);
}

/* a process goes with its job on the core; the next one on that core is exact */
static void test_exit(int per_process)
{
	struct proc p, q;
	unsigned long long seq;
	unsigned i, sw;

	proc_open(&q, 40, 0);
	for (i = 0; i < 30; i++) {
		struct sim_mmu *u = rkx_fake_mmu(i % 3, &sw);
		uint32_t dte;

		proc_open(&p, 100 + i, 0);
		CHECK(!job_submit(&p, job_build(&p, (uint8_t)i), i % 3, &seq));
		dte = u->inst[0].dte;
		rkx_close(p.x);
		if (per_process)        /* the tables are gone: the core must not have them */
			CHECK(u->inst[0].dte != dte && sim_mem_at(u->mem, npud_entry_pa(u->inst[0].dte)) &&
			      !sim_mem_at(u->mem, npud_entry_pa(dte)));
		exact(&q, (uint8_t)(i * 3), i % 3);
	}
	rkx_close(q.x);
}

int main(int argc, char **argv)
{
	int per_process = argc == 2 && !strcmp(argv[1], "per-process");
	unsigned core;

	if (!per_process && (argc != 2 || strcmp(argv[1], "shared"))) {
		fprintf(stderr, "usage: domtest shared | per-process\n");
		return 2;
	}
	setenv("RKNPU_FAKE_SOC", "3588", 1);
	setenv("RKNPU_FAKE_PER_PROCESS", per_process ? "1" : "0", 1);
	printf("domtest: %s\n", per_process ? "a directory for each process" : "one directory for all (the control)");
	test_switch();
	test_death();
	for (core = 0; core < 3; core++)
		test_reach(per_process, core);
	test_cost(per_process);
	test_exit(per_process);
	printf("domtest: %s\n", bad ? "FAILED" : per_process ?
	       "PASS: a wrong stride faults and reaches nothing of the other process" :
	       "PASS: the control shows the reach that the other mode takes away");
	return bad != 0;
}
