/*
 * trioxtest.c - CHARSIU_MCDM_TRIO from charsiu's calls to the driver's
 *               registers, on the host: device_rknpu.c and xport_d3dkmt.c as
 *               Windows has them, over command.c, escape.c, trio.c and m3.c
 *               (triokmt.c, triosim.c)
 *
 * Three devices, one a core, as charsiu's RK3588 backend has them. A task
 * copies 256 bytes with a change. The heaps are cached and the NPU does not
 * snoop, so maintenance that is missed is a wrong result.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "charsiu.h"
#include "charsiu_rk3588.h"
#include "rknpu_regcmd.h"
#include "../rknpu_xport.h"
#include "rknpu_mcdm.h"
#include "triosim.h"

#define WORK    256u
#define WAIT_NS 2000000000ll
#define HANGS   1
#define FAULTS  2

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int task(const unsigned long long *w, unsigned n, void *(*at)(unsigned, size_t), int core)
{
	unsigned char *in = NULL, *out = NULL;
	unsigned i;

	(void)core;
	for (i = 0; i < n; i++) {
		if (RKNPU_RC_REG(w[i]) == 0x1070u)
			in = at(RKNPU_RC_VALUE(w[i]), WORK);
		if (RKNPU_RC_REG(w[i]) == 0x4020u)
			out = at(RKNPU_RC_VALUE(w[i]), WORK);
	}
	if (!in || !out)
		return -1;
	for (i = 0; i < WORK; i++)
		out[i] = (unsigned char)(in[i] * 5 + i + 3);
	return 0;
}

static struct core {
	struct charsiu_device *d;
	struct charsiu_bo in, out, reg;
	unsigned char sent[WORK];
} c[3];

static void bo(struct charsiu_device *d, size_t n, struct charsiu_bo *b)
{
	if (charsiu_bo_alloc(d, n, b)) {
		printf("no buffer\n");
		exit(1);
	}
}

static void open_all(void)
{
	unsigned i;

	for (i = 0; i < 3; i++) {
		c[i].d = charsiu_open_rk3588(NULL);
		if (!c[i].d) {
			printf("no device\n");
			exit(1);
		}
		bo(c[i].d, 4096, &c[i].in);
		bo(c[i].d, 8192, &c[i].out);
		bo(c[i].d, 4096, &c[i].reg);
	}
}

static unsigned char stir;
static int ask_chained;
/* a job of n tasks on core i; out_at: where the last task writes, or 0 */
static int submit(unsigned i, unsigned n, unsigned out_at)
{
	struct charsiu_task t[64];
	struct charsiu_joblist j = { .tasks = t, .task_count = n, .in_handles = &c[i].in.handle, .in_count = 1,
				     .out_handles = &c[i].out.handle, .out_count = 1 };
	unsigned k;

	for (k = 0; k < WORK; k++)
		((unsigned char *)c[i].in.map)[k] = c[i].sent[k] = stir += 11;
	memset(c[i].out.map, 0xEE, WORK);
	for (k = 0; k < n; k++) {
		unsigned long long *w = (unsigned long long *)c[i].reg.map + k * 8;

		w[0] = RKNPU_RC_ENTRY(RKNPU_RC_CNA, 0x1070u, (unsigned)c[i].in.dma_address);
		w[1] = RKNPU_RC_ENTRY(RKNPU_RC_DPU, 0x4020u, out_at && k == n - 1 ? out_at : (unsigned)c[i].out.dma_address);
		w[2] = w[3] = w[7] = 0;
		w[4] = RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, 0x14u, 0);
		w[5] = RKNPU_RC_TAIL_0041;
		w[6] = RKNPU_RC_ENTRY(RKNPU_RC_PC_BCAST, 0x8u, 0x1D);
		t[k].regcmd = (unsigned)c[i].reg.dma_address + k * 64;
		t[k].regcmd_count = 7;
	}
	charsiu_bo_fini(c[i].d, &c[i].in);
	charsiu_bo_fini(c[i].d, &c[i].out);
	charsiu_bo_fini(c[i].d, &c[i].reg);
	j.chained = ask_chained;
	return charsiu_submit_jobs(c[i].d, &j, 1);
}

static int right(unsigned i)
{
	const unsigned char *o = c[i].out.map;
	unsigned k;

	for (k = 0; k < WORK; k++)
		if (o[k] != (unsigned char)(c[i].sent[k] * 5 + k + 3))
			return 0;
	return 1;
}

/* as the engine waits: poll, or sleep, then the output */
static int collect(unsigned i, int poll)
{
	int r = -EBUSY;

	while (poll && (r = charsiu_bo_poll(c[i].d, &c[i].out)) == -EBUSY)
		rkx_relax();
	return poll && r ? r : charsiu_bo_prep(c[i].d, &c[i].out, WAIT_NS);
}


static void good(unsigned cores, unsigned tasks, int poll)
{
	unsigned i;
	int r;

	for (i = 0; i < 3; i++)
		if (cores >> i & 1)
			CHECK((r = submit(i, tasks, 0)) == 0, "core %u: submit %d", i, r);
	for (i = 0; i < 3; i++)
		if (cores >> i & 1) {
			r = collect(i, poll);
			CHECK(r == 0 && right(i), "core %u: %d, %s", i, r, r ? "" : right(i) ? "right" : "wrong bytes");
		}
}

int main(void)
{
	/* on without a word, where the driver has them */
	int trio = (!getenv("CHARSIU_MCDM_TRIO") || atoi(getenv("CHARSIU_MCDM_TRIO"))) &&
		   !(getenv("TRIOSIM_NPUTRIO") && !atoi(getenv("TRIOSIM_NPUTRIO"))), evict = getenv("TRIOSIM_EVICT") != NULL;
	unsigned i, k, cores, chain = getenv("CHARSIU_MCDM_CHAIN") ? (unsigned)atoi(getenv("CHARSIU_MCDM_CHAIN")) : 1;
	unsigned long n;
	struct charsiu_bo x;
	int r;

	if (chain == 1)
		chain = 4;
	if (getenv("TRIOSIM_NPUCHAIN") && !atoi(getenv("TRIOSIM_NPUCHAIN")))
		chain = 0;
	/* and charsiu asks for chains, or does not, before its backend reads this */
	if (charsiu_soc(NULL, 0) != CHARSIU_SOC_RK3588) {
		printf("not the RK3588\n");
		return 1;
	}
	CHECK(!strcmp(getenv("CHARSIU_NPU3588_CHAIN"), chain > 1 ? "2" : "0"), "CHARSIU_NPU3588_CHAIN=%s", getenv("CHARSIU_NPU3588_CHAIN"));
	CHECK(chain < 2 || (getenv("CHARSIU_NPU3588_CHAIN_MAX") && (unsigned)atoi(getenv("CHARSIU_NPU3588_CHAIN_MAX")) == chain),
	      "CHARSIU_NPU3588_CHAIN_MAX");
	sim_task = task;
	open_all();
	for (i = 0; i < 200; i++)
		good(7, 1 + i % 4, i & 1);
	/* other rounds than three, and back; large jobs, which are rendered, among them */
	for (i = 0; i < 200; i++) {
		cores = i / 10 % 7 + 1;
		good(cores, i % 13 == 0 ? 40 : 1 + i % 16, i & 1);
	}
	/* the driver links a job's tasks where it was asked to, and only there */
	n = sim_starts();
	k = (unsigned)sim_chains();
	good(1, 6, 0);
	CHECK(sim_starts() - n == (chain ? (6 + chain - 1) / chain : 6) && (sim_chains() > k) == (chain > 1),
	      "6 tasks: %lu starts, %lu chains", sim_starts() - n, sim_chains() - k);
	/* charsiu asks for it: done, or an error, never quietly not */
	ask_chained = 1;
	r = submit(0, 2, 0);
	CHECK(r == (chain > 1 ? 0 : -EINVAL), "chained: %d", r);
	if (!r)
		CHECK(collect(0, 0) == 0 && right(0), "chained");
	ask_chained = 0;
	/* the round has gone when its last job is in, not at the first wait */
	good(7, 1, 0);
	n = sim_starts();
	for (i = 0; i < 3; i++)
		submit(i, 1, 0);
	rkx_pause(trio ? 20 : 1000);
	CHECK(sim_starts() == n + 3, "%lu of 3 cores started without a wait", sim_starts() - n);
	for (i = 0; i < 3; i++)
		CHECK(collect(i, 0) == 0 && right(i), "core %u", i);
	good(1, 1, 0);          /* learns a round of one */
	n = sim_starts();
	submit(0, 1, 0);
	rkx_pause(trio ? 20 : 1000);
	CHECK(sim_starts() == n + 1, "a round of one waits for more");
	collect(0, 0);
	/* collected in another order; a buffer that goes while its job is kept */
	good(7, 1, 0);
	for (i = 0; i < 2; i++)
		submit(i, 2, 0);
	bo(c[1].d, 4096, &x);
	charsiu_bo_free(c[1].d, &x);
	CHECK(collect(1, 0) == 0 && right(1) && collect(0, 1) == 0 && right(0), "two of three");
	/* a stream with somebody else's address: its own error, not the others' */
	good(7, 1, 0);
	for (i = 0; i < 3; i++) {
		int s[3];

		for (k = 0; k < 3; k++)
			s[k] = submit(k, 2, k == i ? (unsigned)c[(k + 1) % 3].out.dma_address : 0);
		for (k = 0; k < 3; k++) {
			r = s[k] ? s[k] : collect(k, 0);
			CHECK(k == i ? r == -EACCES : r == 0 && right(k), "bad stream on %u: core %u says %d", i, k, r);
		}
		good(7, 1, 0);
	}
	/* a job that faults, and one that never ends. (With heaps that go away
	 * before every few jobs the spoilt one may not be the one we mean.) */
	for (i = 0; i < 6 && !evict; i++) {
		if (i >= 3 && !trio)
			break;                          /* dxgkrnl's TDR is not in this test */
		sim_spoil(i % 3, i < 3 ? FAULTS : HANGS);
		for (k = 0; k < 3; k++)
			CHECK((r = submit(k, 2, 0)) == 0, "submit %d", r);
		for (k = 0; k < 3; k++) {
			r = collect(k, (int)k & 1);
			CHECK(k != i % 3 ? r == 0 && right(k) : r == (i < 3 ? -EIO : -ETIMEDOUT), "spoilt %u: core %u says %d", i, k, r);
		}
		rkx_pause(1000);
		good(7, 1, 0);
	}
	/* VidMm takes everything between a job's start and its end */
	for (i = 0; i < 10; i++) {
		for (k = 0; k < 3; k++)
			submit(k, 2, 0);
		rkx_pause(i * 20);
		sim_evict_all();
		for (k = 0; k < 3; k++)
			CHECK((r = collect(k, 0)) == 0 && right(k), "evicted: core %u says %d", k, r);
		good(7, 3, 1);
	}
	/* what Task Manager is told: with the switches as they are, nearly all of it */
	if (!evict) {
		int on = trio && !(getenv("CHARSIU_MCDM_TRIO_ACCT") && !strcmp(getenv("CHARSIU_MCDM_TRIO_ACCT"), "0")), err = 0;
		rknpu_mcdm_trio_info a, b;
		struct rkx *x0 = rkx_open(NULL, &err);
		unsigned got = 0;

		r = rkx_ioctl(x0, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &a, sizeof(a), &got);
		for (i = 0; i < 900; i++)
			good(7, 4, i & 1);              /* over a third of a second */
		r |= rkx_ioctl(x0, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &b, sizeof(b), &got);
		for (k = 0; k < 3; k++) {
			unsigned long long ran = b.ran_us[k] - a.ran_us[k], told = b.told_us[k] - a.told_us[k];
			unsigned n_p = b.acct_packets[k] - a.acct_packets[k];

			CHECK(!r && (on ? told + 250000 > ran && told <= ran + 1100000 && n_p >= 2 && n_p <= 6 : !n_p && !told),
			      "core %u: ran %llu us, told %llu in %u packets", k, ran, told, n_p);
		}
		rkx_close(x0);
	}
	/* a device that closes with a job kept, and one running */
	submit(0, 1, 0);
	submit(1, 1, 0);
	for (i = 0; i < 3; i++)
		charsiu_close(c[i].d);
	CHECK(sim_wrong() == 0, "%lu things the NPU or the driver must not do", sim_wrong());
	printf("trioxtest (CHARSIU_MCDM_TRIO %s, chains of %u%s): %s\n", trio ? "on" : "off", chain, evict ? ", heaps taken" : "", bad ? "FAIL" : "PASS");
	return bad != 0;
}
