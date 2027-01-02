/*
 * device_rknpu.c - charsiu's device layer on rknpu.sys
 *
 * Replaces external/charsiu src/device.c, which drives mainline Linux's
 * rocket through DRM accel ioctls. Every other charsiu file is compiled
 * unchanged and sees the same interface (include/charsiu.h, "the device").
 * What rocket does and what this does instead:
 *
 *   rocket                               here (rknpu.sys, M3 + M4 IOCTLs)
 *   ------------------------------------ -------------------------------------
 *   one fd = one scheduler entity;       one handle = one charsiu device; its
 *   its jobs run in order, on whichever  jobs run in order: a job waits for
 *   core is free                         the previous one of the same device,
 *                                        then takes whichever core is free
 *   CREATE_BO + mmap, IOVA per fd        CREATE_BO + MAP_BO; M6: the address
 *                                        is an IOVA in the driver's IOMMU
 *                                        table, shared by all handles (M4,
 *                                        bypass: physical, below 4 GiB)
 *   PREP_BO waits for the BO's fences,   PREP waits for the device's last job
 *   then invalidates the CPU cache       (a superset of the BO's fences), then
 *                                        M6 PREP_BO cleans and invalidates a
 *                                        cached buffer; a write-combined one
 *                                        has no cache to invalidate
 *   FINI_BO cleans the CPU cache         M6 FINI_BO cleans a cached buffer; a
 *                                        write-combined one drains the WC
 *                                        buffer, as M4
 *   SUBMIT: N jobs of tasks, queued      the tasks of all N jobs, in order,
 *                                        as SUBMITs of at most RKNPU_MAX_TASKS
 *                                        tasks and RKNPU_COPY_ARENA_BYTES of
 *                                        stream, each after the last finished;
 *                                        the driver copies and checks every
 *                                        stream (RKNPU_SUBMIT_COPY)
 *   GEM_CLOSE                            FREE_BO, after the device's last job
 *
 * THE SoC. charsiu 0.3 drives the RK3576, the RK3588 and the RK356x, each
 * with its own register stream, and asks charsiu_soc() which one it is on.
 * device.c reads that from the device tree (the rocket core's compatible,
 * or the machine's); here the driver says it: rknpu_info.soc, from the
 * hardware ID the firmware's SSDT gave the device (ACPI\RKCP3576 or
 * ACPI\RKCP3588). CHARSIU_SOC overrides it as on Linux. A driver older than
 * interface 2 only ever bound the RK3576. charsiu_open_rk3588() opens only
 * on an RK3588 and charsiu_open() only on an RK3576, as device.c does.
 *
 * THE RK3588'S THREE CORES. rocket gives charsiu one node for all three
 * cores and its scheduler runs each fd's jobs on whichever core is free;
 * charsiu's RK3588 backend opens one fd a core (CHARSIU_NPU3588_CORES). Here
 * the device of open order i asks core i mod core_count first, then the
 * others, so three devices land on three cores, and a fourth still finds a
 * free one. Each RK3588 core has a CBUF of its own, so the driver never
 * makes two RK3588 jobs wait for each other (the RK3576's shared-CBUF rule
 * is the RK3576's alone).
 *
 * ONE PROCESS ON THE NPU (charsiu_npu_lock): device.c's flock on
 * /run/lock/charsiu-npu.lock is a named mutex here (rkx_npu_lock).
 *
 * Running N jobs of one submit back to back on one core is what rocket does
 * too: they share one entity, and an entity's jobs never overlap. Waiting for
 * more than a BO's own fences is never wrong, only slower; M5 is where that
 * is priced.
 *
 * Environment (all optional):
 *   CHARSIU_NPU_SPIN_US   poll this long before blocking in PREP. Default 0
 *                         here (device.c: 200): each poll is an IOCTL, and the
 *                         M4 board run won 48 of 6484 polls (1%) while
 *                         spending 206 us of a CPU on each wait. A blocking
 *                         WAIT is woken by the job's interrupt (ISR, DPC,
 *                         event), so 0 is interrupt-driven completion
 *   CHARSIU_RKNPU_CRUMBS  the driver's registry breadcrumbs, for a machine
 *                         that dies in a job: "all" on every SUBMIT, "first"
 *                         on the first 16 of a device and every 4096th. None
 *                         by default: each is a registry flush, and "first"
 *                         cost the first prompt 0.7 s on a TaishanPi 3M. A
 *                         timeout or a refusal is always written
 *   CHARSIU_RKNPU_STATS   1: one line of counters per device at close, and
 *                         (M6) the cache maintenance and the process's page
 *                         faults and peak working set
 *   CHARSIU_DEV_STATS     1 (or CHARSIU_RKNPU_STATS=1): one "charsiu devstat"
 *                         line per device at close, key=value, the keys
 *                         charsiu's device.c prints on Linux under the same
 *                         switch, so one script reads both systems (see
 *                         stats_say)
 *   CHARSIU_ACCEL         the device path (default \\.\RKNPU)
 *   CHARSIU_RKNPU_FUSE    M7, default 1 on an M7 driver: FINI_BO is deferred
 *                         to the device's next SUBMIT (RKNPU_SUBMIT_CLEAN)
 *                         and the PREP_BO after a job rides on its WAIT
 *                         (RKNPU_WAIT_PREP), so a decode call is four IOCTLs
 *                         instead of ten; 0 is M6's one IOCTL each
 *   CHARSIU_RKNPU_M7SUBMIT M8, default 0: 1 asks an M8 driver for M7's SUBMIT
 *                         checks (the full clock read, the streams checked
 *                         in the write-combined arena): the control for
 *                         what M8 changed. With CHARSIU_RKNPU_STATS=1 the
 *                         close prints the driver's split of a SUBMIT
 *   CHARSIU_MCDM_QUEUE    MCDM M3, default 1 (CHARSIU_MCDM_FAST=1: 4): on
 *                         the Render path, up to this many SUBMITs of a
 *                         device go before it waits for the last one. A
 *                         device's jobs all go to its core's context,
 *                         which dxgkrnl runs in order, so a job of more
 *                         than RKNPU_MAX_TASKS tasks is queued whole and
 *                         the last WAIT covers every chunk (the transport
 *                         reports a failure among them). rknpu.sys and
 *                         the escape path stay at 1 (rkx_queue_depth)
 *   CHARSIU_RKNPU_ASYNC   M7, default 0: 1 makes each device's SUBMIT IOCTL on
 *                         a thread of its own, so a call's two SUBMITs
 *                         overlap (see async_main)
 *   CHARSIU_RKNPU_UCACHE  M7, default 1: PREP and FINI are done in this
 *                         process (DC CIVAC / DC CVAC on the buffer's own
 *                         mapping, no IOCTL at all) when the CPU lets user
 *                         mode do it, which is probed once; otherwise, and
 *                         with 0, the fused path above. On the TaishanPi 3M
 *                         the probe traps (Windows leaves SCTLR_EL1.UCI 0),
 *                         so there this is the fused path and the bench's
 *                         short-noucache arm is an A/A control
 *
 * With CHARSIU_RKNPU_STATS=1 the close also prints an M7 timing line: the
 * SUBMIT and WAIT IOCTLs' wall time against the driver's own drv_us, and the
 * interrupt-to-DPC and DPC-to-waiter times, so the operating system's share
 * of a call is a measurement and not a remainder.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L        /* setenv, on the Linux host build */
#endif
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "charsiu.h"
#include "rknpu_ioctl.h"
#include "rknpu_xport.h"

#ifndef ETIMEDOUT
#define ETIMEDOUT 138
#endif

/* How long a job may take before WAIT stops it: rocket's 500 ms is per job,
 * and a SUBMIT here can carry 64 of charsiu's tasks. */
#define DEV_WAIT_MS             2000u
/* How long to keep asking for a core another handle is using. */
#define DEV_BUSY_MS             5000u

struct charsiu_device {
	struct rkx *x;
	unsigned index;                 /* open order, for the core preference */
	unsigned ncores;                /* rknpu_info.core_count: 2 (RK3576) or 3 (RK3588) */
	pthread_mutex_t lock;

	int pending;                    /* a SUBMIT not yet waited for */
	unsigned inflight;              /* MCDM M3: SUBMITs since the last WAIT (seq is the last) */
	unsigned qmax;                  /* rkx_queue_depth: at most this many before a WAIT */
	unsigned long queued, inflight_peak;
	unsigned long long seq;
	unsigned core;
	int last_err;                   /* the last job's failure, reported once */

	/* counters, for CHARSIU_RKNPU_STATS and the failure messages */
	unsigned long submits, chunks, tasks, waits, polls, poll_won, busy;
	unsigned long timeouts, dma_errors, refused;
	unsigned long bos, bo_bytes, bo_peak, bo_bytes_peak;
	/* what allocating them cost: CREATE_BO and MAP_BO's wall time (staging) */
	unsigned long allocs;
	unsigned long long create_us, map_us;
	unsigned long long hw_us, wait_us;

	/* M6 */
	int cached;                     /* the driver's buffers are cached: PREP/FINI do work */
	unsigned mem_mode;              /* RKNPU_MEM_*, from GET_INFO */
	size_t bo_max;                  /* one buffer, bytes: GET_INFO's bo_max_kib */
	unsigned long preps, finis;
	unsigned long long sync_us;

	/* M7 */
	int m7;                         /* the driver has RKNPU_SUBMIT_CLEAN and RKNPU_WAIT_PREP */
	int m8;                         /* the driver splits SUBMIT's time (rknpu_submit_m8_out) */
	int m7path;                     /* CHARSIU_RKNPU_M7SUBMIT: ask for M7's SUBMIT checks */
	unsigned long long sub_phase_ns[RKNPU_SUBMIT_PHASES];
	int fuse;                       /* and they are used (CHARSIU_RKNPU_FUSE) */
	int ucache;                     /* PREP / FINI done here (CHARSIU_RKNPU_UCACHE) */
	unsigned defer[RKNPU_M7_MAX_CLEAN];     /* FINI_BOs for the next SUBMIT; lock */
	unsigned ndefer;
	unsigned long deferred, defer_full, cleaned_by_submit, prepped_by_wait, uc_ops;
	unsigned long long uc_us;
	/* the IOCTLs' wall time and what the driver says of it */
	unsigned long sub_n, wait_n, wait_slept, wait_timed;
	unsigned long long sub_wall_us, sub_drv_us, wait_wall_us, irq_dpc_us, dpc_wake_us, late_us;
	/* CHARSIU_RKNPU_ASYNC: the SUBMIT thread and its one request */
	int async, a_stop, a_r, a_err;
	int a_state;                    /* 0 none, 1 posted, 2 done (atomic) */
	pthread_t a_th;
	pthread_mutex_t a_mx;
	pthread_cond_t a_cv;
	rknpu_submit_m7_in a_req;
	unsigned long async_n;

	/* CHARSIU_DEV_STATS: what charsiu asked of this layer (stats_say) */
	int stats;
	unsigned long long st_jobs, st_waits, st_wait_us, st_prep_bytes;
	unsigned long long st_polls, st_poll_busy, st_poll_us;
	unsigned long long st_finis, st_fini_us, st_fini_bytes, st_alloc_bytes;
};

/* charsiu calls PREP and FINI from its pool as well as from the decode thread */
#define ST_ADD(dev, field, v) \
	__atomic_add_fetch(&(dev)->field, (unsigned long long)(v), __ATOMIC_RELAXED)

/* M7, CHARSIU_RKNPU_ASYNC (below, with the submission) */
static void async_start(struct charsiu_device *dev);
static void async_stop(struct charsiu_device *dev);
static int async_join(struct charsiu_device *dev);

static void user_dc_defaults(void);
static unsigned dev_count;              /* opened so far, under no lock: open is single-threaded */
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;

static long env_long(const char *name, long dflt)
{
	const char *e = getenv(name);

	return (e && *e) ? atol(e) : dflt;
}

/* ---------------------------------------------------- the crash note */

/*
 * device.c installs a signal handler that names the last stage. The same
 * note here; how it is printed is the port's business (compat_win.c on
 * Windows, nothing on the host test).
 */
const char *volatile charsiu_note_what = "nothing yet";
volatile unsigned long charsiu_note_a, charsiu_note_b;

void charsiu_note(const char *what, unsigned long a, unsigned long b)
{
	charsiu_note_what = what;
	charsiu_note_a = a;
	charsiu_note_b = b;
}

void charsiu_port_crash_handler_install(void);   /* compat_win.c, or the test's stub */

void charsiu_note_install(void)
{
	static int done;

	if (done || getenv("CHARSIU_NO_CRASH_NOTE"))
		return;
	done = 1;
	charsiu_port_crash_handler_install();
}

/* ----------------------------------------------------------- waiting */

unsigned long charsiu_spin_tries, charsiu_spin_won, charsiu_spin_lost;
unsigned long charsiu_spin_won_us, charsiu_spin_lost_us;

void charsiu_spin_report(void)
{
	if (!charsiu_spin_tries)
		return;
	fprintf(stderr,
		"charsiu spin: %lu polls, %lu won without blocking (%.0f%%, "
		"mean %.0f us), %lu fell back (mean %.0f us of polling before "
		"they did)\n",
		charsiu_spin_tries, charsiu_spin_won,
		100.0 * charsiu_spin_won / charsiu_spin_tries,
		charsiu_spin_won ? (double)charsiu_spin_won_us / charsiu_spin_won : 0.0,
		charsiu_spin_lost,
		charsiu_spin_lost ? (double)charsiu_spin_lost_us / charsiu_spin_lost : 0.0);
}

/* One WAIT. prep: M7, a buffer handle to PREP_BO in the same IOCTL, or 0. */
static int wait_once(struct charsiu_device *dev, unsigned ms, unsigned flags,
		     unsigned prep, rknpu_wait_out *o)
{
	rknpu_wait_m7_in in;
	unsigned long long t0 = rkx_now_us();
	unsigned got = 0;
	int r;

	memset(&in, 0, sizeof(in));
	in.base.seqno = dev->seq;
	in.base.timeout_ms = ms;
	in.base.flags = flags;
	if (dev->m7 && !(flags & RKNPU_WAIT_POLL))
		in.base.flags |= RKNPU_WAIT_LEAN;
	if (prep) {
		in.base.flags |= RKNPU_WAIT_PREP;
		in.prep_handle = prep;
	}
	r = rkx_ioctl(dev->x, IOCTL_RKNPU_WAIT, &in,
		      prep ? (unsigned)sizeof(in) : (unsigned)sizeof(in.base),
		      o, sizeof(*o), &got);
	if (!r && got < sizeof(*o))
		r = -EIO;
	if (!r && !(flags & RKNPU_WAIT_POLL)) {
		dev->wait_n++;
		dev->wait_wall_us += rkx_now_us() - t0;
		if (dev->m7) {
			dev->wait_timed++;
			dev->irq_dpc_us += o->irq_dpc_us;
			if (o->m7_flags & RKNPU_WAIT_OUT_SLEPT) {
				dev->wait_slept++;
				dev->dpc_wake_us += o->dpc_wake_us;
			} else {
				dev->late_us += o->dpc_wake_us;
			}
		}
	}
	return r;
}

/*
 * The device's last SUBMIT, finished. Lock held. 0, or the job's failure:
 * -ETIMEDOUT (the driver stopped it and reset the core), -EIO (a DMA error,
 * or the driver did not know the job).
 */
static int dev_wait_prep(struct charsiu_device *dev, unsigned ms, unsigned prep, int *prepped)
{
	static long spin_us = -1;
	rknpu_wait_out o;
	int r;

	if (prepped)
		*prepped = 0;
	if (!dev->pending)
		return 0;
	if (spin_us < 0)
		spin_us = env_long("CHARSIU_NPU_SPIN_US", 0);

	dev->waits++;
	if (spin_us > 0) {
		unsigned long long t0 = rkx_now_us(), el;

		charsiu_spin_tries++;
		for (;;) {
			dev->polls++;
			r = wait_once(dev, 0, RKNPU_WAIT_POLL, 0, &o);
			if (r || o.result != RKNPU_JOB_RUNNING) {
				el = rkx_now_us() - t0;
				charsiu_spin_won++;
				charsiu_spin_won_us += (unsigned long)el;
				dev->poll_won++;
				goto done;
			}
			el = rkx_now_us() - t0;
			if (el > (unsigned long long)spin_us) {
				charsiu_spin_lost++;
				charsiu_spin_lost_us += (unsigned long)el;
				break;
			}
		}
	}
	r = wait_once(dev, ms, 0, prep, &o);
	if (!r && prep && (o.m7_flags & RKNPU_WAIT_OUT_PREPPED)) {
		dev->prepped_by_wait++;
		if (prepped)
			*prepped = 1;
	}
done:
	dev->pending = 0;
	dev->inflight = 0;
	if (r) {
		fprintf(stderr, "charsiu: rknpu WAIT failed (%d) for job %llu on core %u\n",
			r, dev->seq, dev->core);
		return dev->last_err = r;
	}
	dev->hw_us += o.hw_us;
	dev->wait_us += o.wait_us;
	switch (o.result) {
	case RKNPU_JOB_DONE:
		return 0;
	case RKNPU_JOB_TIMEOUT:
		dev->timeouts++;
		fprintf(stderr, "charsiu: rknpu job %llu on core %u TIMED OUT after %u ms: "
			"%u of %u tasks, raw 0x%08x, task_status 0x%08x, reset 0x%08x, "
			"IOMMU 0x%08x, stream at 0x%08x\n",
			o.seqno, o.core, ms, o.tasks_done, o.task_count, o.raw_status,
			o.task_status, o.reset_status, o.fault_status, o.fault_addr);
		return dev->last_err = -ETIMEDOUT;
	case RKNPU_JOB_MMU_FAULT:
		dev->dma_errors++;
		fprintf(stderr, "charsiu: rknpu job %llu on core %u IOMMU FAULT at NPU address 0x%08x "
			"(status 0x%08x): %u of %u tasks; the core was reset\n", o.seqno, o.core,
			o.fault_addr, o.fault_status, o.tasks_done, o.task_count);
		return dev->last_err = -EIO;
	case RKNPU_JOB_DMA_ERROR:
		dev->dma_errors++;
		fprintf(stderr, "charsiu: rknpu job %llu on core %u DMA ERROR: raw 0x%08x, "
			"%u of %u tasks\n", o.seqno, o.core, o.raw_status, o.tasks_done,
			o.task_count);
		return dev->last_err = -EIO;
	default:
		fprintf(stderr, "charsiu: rknpu job %llu: WAIT result %u\n", o.seqno, o.result);
		return dev->last_err = -EIO;
	}
}

static int dev_wait(struct charsiu_device *dev, unsigned ms)
{
	return dev_wait_prep(dev, ms, 0, NULL);
}

/* ------------------------------------------------------- open, close */

/*
 * charsiu 0.2 does two things from user mode with DC CVAC and DC CIVAC that
 * it reaches without asking this layer: CHARSIU_NPU_EARLY_DONE (a decode
 * call ends when its output words are seen in memory) and
 * CHARSIU_NPU_USER_CLEAN (the packed input slices cleaned by VA instead of
 * a FINI_BO). Both default on, because Linux sets SCTLR_EL1.UCI. Windows
 * leaves it 0 on the TaishanPi 3M, where either instruction would be an
 * illegal instruction exception in the middle of a decode. So where the
 * probe says they trap, both are off before npudev reads them (it reads
 * each once, at its first decode call, after the devices are open), and a
 * user's =1 is overridden with one line saying so. Where they work, the
 * defaults stand. charsiu 0.3's RK3588 decode attention does the same
 * (CHARSIU_NPU3588_DATTN_DCC, DC CVAC on the mirror's new positions), so it
 * goes on the same list: off where it traps, FINI_BO instead.
 */
static void user_dc_defaults(void)
{
	static const char *const nm[] = { "CHARSIU_NPU_EARLY_DONE", "CHARSIU_NPU_USER_CLEAN",
					  "CHARSIU_NPU3588_DATTN_DCC" };
	static int done;
	unsigned i;

	if (done)
		return;
	done = 1;
	if (rkx_dc_usable())
		return;
	for (i = 0; i < sizeof(nm) / sizeof(nm[0]); i++) {
		const char *e = getenv(nm[i]);

		if (e && *e && strcmp(e, "0"))
			fprintf(stderr, "charsiu (Windows): %s=%s needs user-mode DC CIVAC, "
				"which traps here (SCTLR_EL1.UCI 0); off\n", nm[i], e);
		setenv(nm[i], "0", 1);
	}
}

/* ------------------------------------------------------------ the SoC */

static int soc_known;
static enum charsiu_soc soc_cached;
static char soc_what[96];

/*
 * charsiu's CHARSIU_NPU3588_CHAIN=1, its default on the RK3588 from v0.4.5 on,
 * links a job's tasks itself, and the drivers refuse a stream that does. 2 only
 * asks for it (charsiu_joblist.chained) and leaves the links to the driver:
 * that, for jobs of as many tasks as it starts at once, where the driver does
 * it (rkx_chain), else 0. Before the backend reads them, in charsiu_soc.
 */
static void chain_defaults(unsigned chain)
{
	char n[16];

	if (getenv("CHARSIU_NPU3588_CHAIN"))
		return;
	setenv("CHARSIU_NPU3588_CHAIN", chain > 1 ? "2" : "0", 1);
	if (chain > 1 && !getenv("CHARSIU_NPU3588_CHAIN_MAX")) {
		snprintf(n, sizeof(n), "%u", chain);
		setenv("CHARSIU_NPU3588_CHAIN_MAX", n, 1);
	}
}

/* What the driver says, once a process: rknpu_info.soc. */
static enum charsiu_soc soc_from_driver(char *what, size_t n)
{
	rknpu_info info;
	unsigned got = 0;
	struct rkx *x;
	int err = 0;

	if (soc_known) {
		if (what)
			snprintf(what, n, "%s", soc_what);
		return soc_cached;
	}
	soc_known = 1;
	soc_cached = CHARSIU_SOC_UNKNOWN;
	x = rkx_open(getenv("CHARSIU_ACCEL"), &err);
	chain_defaults(x ? rkx_chain(x) : 0);
	if (!x) {
		snprintf(soc_what, sizeof(soc_what), "no rknpu.sys device (\\\\.\\RKNPU, %d)", err);
	} else {
		memset(&info, 0, sizeof(info));
		if (rkx_ioctl(x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got) || got < 16) {
			snprintf(soc_what, sizeof(soc_what), "rknpu.sys does not answer GET_INFO");
		} else if (info.interface_version < 2) {
			/* an interface 1 driver bound ACPI\RKCP3576 only */
			soc_cached = CHARSIU_SOC_RK3576;
			snprintf(soc_what, sizeof(soc_what), "rknpu.sys interface %u (RK3576 only)",
				 info.interface_version);
		} else {
			soc_cached = info.soc == RKNPU_SOC_RK3588 ? CHARSIU_SOC_RK3588 :
				     info.soc == RKNPU_SOC_RK3576 ? CHARSIU_SOC_RK3576 : CHARSIU_SOC_OTHER;
			snprintf(soc_what, sizeof(soc_what), "rknpu.sys, soc 0x%x, %u cores", info.soc,
				 info.core_count);
		}
		rkx_close(x);
	}
	if (what)
		snprintf(what, n, "%s", soc_what);
	return soc_cached;
}

/* device.c's reads a device tree under root; here there is none to read, so
 * the driver answers whatever the root (charsiu doctor's fake roots are a
 * Linux test). */
enum charsiu_soc charsiu_soc_detect(const char *root, char *what, size_t n)
{
	(void)root;
	return soc_from_driver(what, n);
}

enum charsiu_soc charsiu_soc(char *what, size_t n)
{
	const char *e = getenv("CHARSIU_SOC");

	/* before any backend reads its switches: the RK3588 backend reads
	 * CHARSIU_NPU3588_DATTN_DCC when it is made, before its first open */
	user_dc_defaults();

	if (e && *e) {
		if (!strcmp(e, "rk3588"))
			(void)soc_from_driver(NULL, 0);         /* chain_defaults */
		if (what)
			snprintf(what, n, "CHARSIU_SOC=%s", e);
		return !strcmp(e, "rk3576") ? CHARSIU_SOC_RK3576
		     : !strcmp(e, "rk3588") ? CHARSIU_SOC_RK3588
		     : !strcmp(e, "rk356x") ? CHARSIU_SOC_RK356X : CHARSIU_SOC_OTHER;
	}
	return soc_from_driver(what, n);
}

const char *charsiu_soc_name(enum charsiu_soc soc)
{
	switch (soc) {
	case CHARSIU_SOC_RK3576: return "rk3576";
	case CHARSIU_SOC_RK3588: return "rk3588";
	case CHARSIU_SOC_RK356X: return "rk356x";
	case CHARSIU_SOC_OTHER:  return "not an rk3576, rk3588 or rk356x";
	default:                 return "unknown";
	}
}

/* ONE PROCESS ON THE NPU: device.c's flock, as a named mutex (rkx_npu_lock). */
int charsiu_npu_lock(void)
{
	static int state = -2;
	const char *e = getenv("CHARSIU_NPU_LOCK");

	if (state != -2)
		return state;
	if (e && !strcmp(e, "0"))
		return state = 0;
	return state = rkx_npu_lock();
}

/* device.c names the holder's pid from the lock file; a mutex has no file */
int charsiu_npu_lock_holder(const char *file)
{
	(void)file;
	return 0;
}

size_t charsiu_bo_bytes_live, charsiu_bo_bytes_peak;

void charsiu_bo_count(long long delta)
{
	size_t now = __atomic_add_fetch(&charsiu_bo_bytes_live, (size_t)delta, __ATOMIC_RELAXED);

	if (delta > 0 && now > __atomic_load_n(&charsiu_bo_bytes_peak, __ATOMIC_RELAXED))
		__atomic_store_n(&charsiu_bo_bytes_peak, now, __ATOMIC_RELAXED);
}

static struct charsiu_device *open_dev(const char *path);

/* device.c's guard: the stream a caller builds is one SoC's; say it once. */
static struct charsiu_device *open_on(const char *path, enum charsiu_soc want)
{
	char what[160];
	enum charsiu_soc soc;
	static int said;

	charsiu_note_install();
	soc = charsiu_soc(what, sizeof(what));
	if (soc != want) {
		if (!said++)
			fprintf(stderr, "charsiu: this NPU is %s (%s), and this register stream is the "
				"%s's, so the NPU is not opened and charsiu runs on the CPU "
				"(CHARSIU_SOC=%s overrides)\n", charsiu_soc_name(soc), what,
				charsiu_soc_name(want), charsiu_soc_name(want));
		return NULL;
	}
	charsiu_npu_lock();
	return open_dev(path);
}

struct charsiu_device *charsiu_open(const char *path)
{
	return open_on(path, CHARSIU_SOC_RK3576);
}

struct charsiu_device *charsiu_open_rk3588(const char *path)
{
	return open_on(path, CHARSIU_SOC_RK3588);
}

struct charsiu_device *charsiu_open_rk356x(const char *path)
{
	return open_on(path, CHARSIU_SOC_RK356X);
}

static struct charsiu_device *open_dev(const char *path)
{
	struct charsiu_device *dev;
	struct rkx *x;
	rknpu_info info;
	unsigned got = 0;
	int err = 0;

	/*
	 * device.c's path is a Linux node (/dev/accel/accelN); nothing that
	 * names one means anything here. CHARSIU_ACCEL still picks the device.
	 */
	if (path && path[0] == '/')
		path = NULL;
	if (!path)
		path = getenv("CHARSIU_ACCEL");
	x = rkx_open(path, &err);
	if (!x)
		return NULL;

	/* An M3 driver would refuse the copy flag at the first SUBMIT; say so now. */
	memset(&info, 0, sizeof(info));
	if (rkx_ioctl(x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got) ||
	    got < sizeof(info) || info.interface_version != RKNPU_INTERFACE_VERSION ||
	    info.m3_version < RKNPU_M3_VERSION || info.m4_version < RKNPU_M4_VERSION) {
		fprintf(stderr, "charsiu: rknpu.sys answers but is not an M4 driver "
			"(interface %u, m3 %u, m4 %u); staying on the CPU\n",
			info.interface_version, info.m3_version, info.m4_version);
		rkx_close(x);
		return NULL;
	}
	if (!(info.flags & RKNPU_INFO_INTERRUPTS_CONNECTED)) {
		fprintf(stderr, "charsiu: rknpu.sys has no interrupts connected; staying on the CPU\n");
		rkx_close(x);
		return NULL;
	}

	user_dc_defaults();
	chain_defaults(rkx_chain(x));
	/*
	 * charsiu lets its eight bit device use the main device's files, to save
	 * rocket's IOMMU switch between two files. rknpu.sys has one page table a
	 * process, so there is no switch to save here; sharing would only put the
	 * two devices' jobs into one order. Read after this open (npudev.c).
	 */
	if (!getenv("CHARSIU_NPU_ALT_SHARE"))
		setenv("CHARSIU_NPU_ALT_SHARE", "0", 1);
	dev = calloc(1, sizeof(*dev));
	if (!dev) {
		rkx_close(x);
		return NULL;
	}
	dev->x = x;
	/* interface 2: the SoC's cores (the check above refused interface 1) */
	dev->ncores = info.core_count >= 1 && info.core_count <= RKNPU_NUM_CORES ? info.core_count : 2;
	/* M6: an M4 driver leaves these 0, which is M4's model */
	dev->mem_mode = info.m6_version ? info.mem_mode : RKNPU_MEM_BYPASS;
	dev->cached = info.m6_version && info.bo_cached;
	/* M4 on: 64 MiB in bypass mode and from drivers before rknpu-bigbuf,
	 * the device total in IOMMU mode from then on (rknpu_ioctl.h) */
	dev->bo_max = info.bo_max_kib ? (size_t)info.bo_max_kib << 10 : RKNPU_BO_MAX_SIZE;
	/* M7: an M6 driver leaves m7_version 0 and refuses the new flags */
	dev->m7 = info.m6_version && info.m7_version >= RKNPU_M7_VERSION;
	/* M8: an M7 driver leaves m8_version 0 and would refuse the flag */
	dev->m8 = dev->m7 && info.m8_version >= RKNPU_M8_VERSION;
	dev->m7path = dev->m8 && env_long("CHARSIU_RKNPU_M7SUBMIT", 0) != 0;
	dev->fuse = dev->m7 && dev->cached && env_long("CHARSIU_RKNPU_FUSE", 1) != 0;
	dev->ucache = dev->cached && env_long("CHARSIU_RKNPU_UCACHE", 1) != 0 && rkx_dc_usable();
	/* MCDM M3: the Render path may queue a device's jobs (CHARSIU_MCDM_QUEUE).
	 * KMDF has a depth of 1; on MCDM a job carries its own maintenance */
	dev->qmax = rkx_queue_depth(x);
	if (dev->qmax < 1)
		dev->qmax = 1;
	dev->stats = env_long("CHARSIU_DEV_STATS", 0) || env_long("CHARSIU_RKNPU_STATS", 0);
	pthread_mutex_init(&dev->lock, NULL);
	pthread_mutex_lock(&open_lock);
	dev->index = dev_count++;
	pthread_mutex_unlock(&open_lock);
	if (env_long("CHARSIU_RKNPU_ASYNC", 0))
		async_start(dev);
	if (dev->index == 0 && env_long("CHARSIU_RKNPU_STATS", 0))
		fprintf(stderr, "charsiu rknpu: %s driver; cache maintenance %s\n",
			dev->m7 ? "M7" : info.m6_version ? "M6" : "M4",
			!dev->cached ? "not needed (write-combined)" :
			dev->ucache ? "in this process (DC by VA, CHARSIU_RKNPU_UCACHE)" :
			dev->fuse ? "fused into SUBMIT and WAIT (CHARSIU_RKNPU_FUSE)" :
			"one IOCTL a buffer (M6)");
	if (dev->index == 0 && dev->async && env_long("CHARSIU_RKNPU_STATS", 0))
		fprintf(stderr, "charsiu rknpu: SUBMITs from a thread per device (CHARSIU_RKNPU_ASYNC)\n");
	/*
	 * device.c burns the first buffer so that no stream sits at IOVA 0.
	 * Physical addresses here are never 0 (DRAM starts at 0x40000000), and
	 * the M6 driver hands out IOVAs from 1 MiB up, so there is nothing to
	 * burn.
	 */
	return dev;
}

/*
 * CHARSIU_DEV_STATS: THE LINE charsiu's device.c PRINTS ON LINUX, with the
 * same keys, so the two systems' runs of one model and prompt can be laid
 * side by side by a script. The first group is what charsiu asked for and
 * must be the same number on both systems when the runtime took the same
 * path; the times and the second group are this system's.
 *
 *   submits jobs tasks submit_us    SUBMITs made to the driver (a job list of
 *                                   more than RKNPU_MAX_TASKS tasks is
 *                                   several), the job lists and tasks charsiu
 *                                   handed in, the SUBMIT calls' wall time
 *   waits wait_us                   charsiu_bo_prep calls and their wall time
 *   prep_calls prep_bytes           calls made to wait or to prepare (WAITs,
 *                                   polls, PREP_BOs) and the bytes of the
 *                                   buffers prepared: whole buffers here too
 *   polls poll_busy poll_us         charsiu_bo_poll calls
 *   finis fini_us fini_bytes        charsiu_bo_fini calls; most are deferred
 *                                   to the next SUBMIT and cost nothing here
 *   allocs alloc_bytes alloc_us     buffers made (CREATE_BO and MAP_BO)
 *
 * and this layer's own: the blocking WAITs, the polls, the PREP_BO and
 * FINI_BO calls of their own with their time, the FINI_BOs deferred, the
 * PREP_BOs a WAIT did, the maintenance done in this process.
 */
static void stats_say(const struct charsiu_device *dev)
{
#ifdef _WIN32
	static const char os[] = "windows";
#else
	static const char os[] = "host";        /* the desk test, on the in-memory driver */
#endif

	fprintf(stderr,
		"charsiu devstat os=%s driver=%s dev=%u "
		"submits=%lu jobs=%llu tasks=%lu submit_us=%llu "
		"waits=%llu wait_us=%llu prep_calls=%lu prep_bytes=%llu "
		"polls=%llu poll_busy=%llu poll_us=%llu "
		"finis=%llu fini_us=%llu fini_bytes=%llu "
		"allocs=%lu alloc_bytes=%llu alloc_us=%llu "
		"wait_ioctls=%lu poll_ioctls=%lu sync_ioctls=%lu sync_us=%llu "
		"deferred=%lu prepped_by_wait=%lu user_sync=%lu\n",
		os, rkx_name(dev->x), dev->index,
		dev->chunks, dev->st_jobs, dev->tasks, dev->sub_wall_us,
		dev->st_waits, dev->st_wait_us, dev->wait_n + dev->polls + dev->preps, dev->st_prep_bytes,
		dev->st_polls, dev->st_poll_busy, dev->st_poll_us,
		dev->st_finis, dev->st_fini_us, dev->st_fini_bytes,
		dev->allocs, dev->st_alloc_bytes, dev->create_us + dev->map_us,
		dev->wait_n, dev->polls, dev->preps + dev->finis, dev->sync_us,
		dev->deferred, dev->prepped_by_wait, dev->uc_ops);
}

void charsiu_close(struct charsiu_device *dev)
{
	if (!dev)
		return;
	pthread_mutex_lock(&dev->lock);
	(void)async_join(dev);
	(void)dev_wait(dev, DEV_WAIT_MS);
	pthread_mutex_unlock(&dev->lock);
	async_stop(dev);
	if (env_long("CHARSIU_RKNPU_STATS", 0))
		fprintf(stderr, "charsiu rknpu dev %u: %lu submits as %lu chunks of %lu tasks, "
			"%lu waits (%lu polls, %lu won), %lu busy retries, %lu timeouts, "
			"%lu dma errors, %lu refused; %lu BOs now, peak %lu BOs / %.1f MiB; "
			"NPU %.1f ms, waited %.1f ms; %s, %s, %lu preps + %lu finis in %.1f ms; %s\n",
			dev->index, dev->submits, dev->chunks, dev->tasks, dev->waits,
			dev->polls, dev->poll_won, dev->busy, dev->timeouts, dev->dma_errors,
			dev->refused, dev->bos, dev->bo_peak, dev->bo_bytes_peak / 1048576.0,
			dev->hw_us / 1e3, dev->wait_us / 1e3,
			dev->mem_mode == RKNPU_MEM_IOMMU ? "iommu" : "bypass",
			dev->cached ? "cached" : "write-combined", dev->preps, dev->finis,
			dev->sync_us / 1e3, rkx_mem_report());
	if (env_long("CHARSIU_RKNPU_STATS", 0))
		fprintf(stderr, "charsiu rknpu dev %u timing: %lu SUBMITs %.1f us avg (driver %.1f), "
			"%lu WAITs %.1f us avg, irq to dpc %.1f us, dpc to waiter %.1f us over %lu "
			"that slept, %lu came after the dpc by %.1f us avg; %lu FINIs deferred "
			"(%lu by SUBMIT, %lu list full), %lu PREPs by WAIT, %lu done here in %.1f ms; "
			"%lu asynchronous SUBMITs\n",
			dev->index, dev->sub_n, dev->sub_n ? (double)dev->sub_wall_us / dev->sub_n : 0.0,
			dev->sub_n ? (double)dev->sub_drv_us / dev->sub_n : 0.0,
			dev->wait_n, dev->wait_n ? (double)dev->wait_wall_us / dev->wait_n : 0.0,
			dev->wait_timed ? (double)dev->irq_dpc_us / dev->wait_timed : 0.0,
			dev->wait_slept ? (double)dev->dpc_wake_us / dev->wait_slept : 0.0,
			dev->wait_slept, dev->wait_timed - dev->wait_slept,
			dev->wait_timed > dev->wait_slept ?
				(double)dev->late_us / (dev->wait_timed - dev->wait_slept) : 0.0,
			dev->deferred, dev->cleaned_by_submit, dev->defer_full, dev->prepped_by_wait,
			dev->uc_ops, dev->uc_us / 1e3, dev->async_n);
	if (dev->index == 0 && env_long("CHARSIU_RKNPU_STATS", 0)) {
		rknpu_info info;
		unsigned got = 0;

		memset(&info, 0, sizeof(info));
		if (!rkx_ioctl(dev->x, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got) &&
		    got >= sizeof(info) && info.clocks.dsu0_hz)
			/* a driver before clock.c never changes it: the clock now is the clock then */
			fprintf(stderr, "charsiu rknpu clock: NPU at %u MHz while working, at most %u MHz, "
				"%u drops for heat\n",
				(info.clocks.busy_hz ? info.clocks.busy_hz : info.clocks.dsu0_hz) / 1000000u,
				(info.clocks.max_hz ? info.clocks.max_hz : info.clocks.dsu0_hz) / 1000000u,
				info.clocks.hot_count);
	}
	if (env_long("CHARSIU_RKNPU_STATS", 0) && dev->qmax > 1)
		fprintf(stderr, "charsiu rknpu dev %u queue: up to %u SUBMITs before a WAIT (CHARSIU_MCDM_QUEUE), "
			"%lu went behind one still running, %lu at most at once\n", dev->index, dev->qmax,
			dev->queued, dev->inflight_peak);
	if (env_long("CHARSIU_RKNPU_STATS", 0))
		fprintf(stderr, "charsiu rknpu dev %u buffers: %lu allocated, CREATE_BO %.1f ms "
			"(%.0f us each), MAP_BO %.1f ms (%.0f us each)\n", dev->index, dev->allocs,
			dev->create_us / 1e3, dev->allocs ? (double)dev->create_us / dev->allocs : 0.0,
			dev->map_us / 1e3, dev->allocs ? (double)dev->map_us / dev->allocs : 0.0);
	if (env_long("CHARSIU_RKNPU_STATS", 0) && dev->m8 && dev->sub_n) {
		static const char *const nm[RKNPU_SUBMIT_PHASES] = {
			"entry", "safe", "idle", "arena", "mmu", "clean", "copy", "check",
			"cbuf", "book", "start", "total" };
		char buf[512];
		int at = 0;

		for (unsigned p = 0; p < RKNPU_SUBMIT_PHASES && at < (int)sizeof(buf); p++)
			at += snprintf(buf + at, sizeof(buf) - at, "%s%s %.2f", p ? ", " : "", nm[p],
				       dev->sub_phase_ns[p] / 1e3 / dev->sub_n);
		fprintf(stderr, "charsiu rknpu dev %u submit phases: us a SUBMIT, %s%s\n", dev->index, buf,
			dev->m7path ? " (CHARSIU_RKNPU_M7SUBMIT: M7's checks)" : "");
	}
	if (dev->stats)
		stats_say(dev);
	/* closing the handle frees every buffer it still holds (NpuM3FileCleanup) */
	rkx_close(dev->x);
	pthread_mutex_destroy(&dev->lock);
	free(dev);
}

/* ----------------------------------------------------------- buffers */

int charsiu_bo_alloc(struct charsiu_device *dev, size_t size, struct charsiu_bo *bo)
{
	rknpu_create_bo cb;
	rknpu_map_bo mb;
	rknpu_bo_handle fh;
	unsigned got = 0;
	unsigned long long t0, t1;
	int r;

	if (!dev || !bo || !size)
		return -EINVAL;
	if (size > dev->bo_max || size > 0xFFFFFFFFu) {
		fprintf(stderr, "charsiu: a %.1f MiB buffer is over rknpu.sys's %zu MiB limit\n",
			size / 1048576.0, dev->bo_max >> 20);
		return -E2BIG;
	}
	memset(&cb, 0, sizeof(cb));
	cb.size = (unsigned)size;
	pthread_mutex_lock(&dev->lock);
	t0 = rkx_now_us();
	r = rkx_ioctl(dev->x, IOCTL_RKNPU_CREATE_BO, &cb, sizeof(cb), &cb, sizeof(cb), &got);
	t1 = rkx_now_us();
	dev->create_us += t1 - t0;
	if (r)
		goto out;
	memset(&mb, 0, sizeof(mb));
	mb.handle = cb.handle;
	r = rkx_ioctl(dev->x, IOCTL_RKNPU_MAP_BO, &mb, sizeof(mb), &mb, sizeof(mb), &got);
	dev->map_us += rkx_now_us() - t1;
	dev->allocs++;
	if (r || !mb.user_va) {
		memset(&fh, 0, sizeof(fh));
		fh.handle = cb.handle;
		(void)rkx_ioctl(dev->x, IOCTL_RKNPU_FREE_BO, &fh, sizeof(fh), NULL, 0, &got);
		r = r ? r : -ENOMEM;
		goto out;
	}
	bo->handle = cb.handle;
	bo->dma_address = cb.dma_address;
	bo->size = size;
	bo->map = (void *)(uintptr_t)mb.user_va;
	dev->bos++;
	dev->bo_bytes += cb.size;
	dev->st_alloc_bytes += cb.size;
	charsiu_bo_count((long long)size);
	if (dev->bos > dev->bo_peak)
		dev->bo_peak = dev->bos;
	if (dev->bo_bytes > dev->bo_bytes_peak)
		dev->bo_bytes_peak = dev->bo_bytes;
out:
	pthread_mutex_unlock(&dev->lock);
	if (r)
		fprintf(stderr, "charsiu: rknpu buffer of %zu bytes failed (%d) with %lu buffers, "
			"%.1f MiB held%s\n", size, r, dev->bos, dev->bo_bytes / 1048576.0,
			r == -ENOMEM ? (dev->mem_mode == RKNPU_MEM_IOMMU ?
					": no memory or no NPU address space" :
					": no contiguous memory below 4 GiB") :
			r == -ENOSPC ? ": the driver's total is reached" : "");
	return r;
}

void charsiu_bo_free(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	rknpu_bo_handle fh;
	unsigned got = 0, size;

	if (!bo || !bo->map)
		return;
	bo->map = NULL;
	if (!dev || !bo->handle)
		return;
	size = (unsigned)((bo->size + 4095) & ~(size_t)4095);
	pthread_mutex_lock(&dev->lock);
	/* M7: a deferred FINI_BO of a buffer about to go would fail the SUBMIT */
	for (unsigned i = 0; i < dev->ndefer; i++)
		if (dev->defer[i] == bo->handle) {
			dev->defer[i] = dev->defer[--dev->ndefer];
			break;
		}
	/* the device's last job may still be reading it */
	(void)async_join(dev);
	(void)dev_wait(dev, DEV_WAIT_MS);
	memset(&fh, 0, sizeof(fh));
	fh.handle = bo->handle;
	if (!rkx_ioctl(dev->x, IOCTL_RKNPU_FREE_BO, &fh, sizeof(fh), NULL, 0, &got)) {
		dev->bos--;
		dev->bo_bytes -= size;
		charsiu_bo_count(-(long long)bo->size);
	}
	pthread_mutex_unlock(&dev->lock);
	bo->handle = 0;
}

/* M6: PREP_BO or FINI_BO on the whole buffer. No lock: the driver looks the
 * buffer up under its own, and it takes no job state. */
static int bo_sync(struct charsiu_device *dev, unsigned code, const struct charsiu_bo *bo)
{
	rknpu_bo_sync bs;
	unsigned long long t0 = rkx_now_us();
	unsigned got = 0;
	int r;

	memset(&bs, 0, sizeof(bs));
	bs.handle = bo->handle;
	r = rkx_ioctl(dev->x, code, &bs, sizeof(bs), NULL, 0, &got);
	if (code == IOCTL_RKNPU_PREP_BO)
		dev->preps++;
	else
		dev->finis++;
	dev->sync_us += rkx_now_us() - t0;
	if (r)
		fprintf(stderr, "charsiu: rknpu %s of buffer %u failed (%d)\n",
			code == IOCTL_RKNPU_PREP_BO ? "PREP_BO" : "FINI_BO", bo->handle, r);
	return r;
}

/* M7, CHARSIU_RKNPU_UCACHE: the maintenance by VA in this process */
static void uc_sync(struct charsiu_device *dev, const struct charsiu_bo *bo, int prep)
{
	unsigned long long t0 = rkx_now_us();

	if (prep)
		rkx_dc_clean_inval(bo->map, bo->size);
	else
		rkx_dc_clean(bo->map, bo->size);
	dev->uc_ops++;
	dev->uc_us += rkx_now_us() - t0;
}

static int bo_prep(struct charsiu_device *dev, struct charsiu_bo *bo, int64_t timeout_ns)
{
	long long ms = timeout_ns / 1000000;
	int r, prepped = 0;
	int want = dev && dev->cached && bo && bo->handle;

	if (!dev)
		return -EINVAL;
	/* a WAIT that times out stops the job, so never hand it a short one */
	if (ms < (long long)DEV_WAIT_MS)
		ms = DEV_WAIT_MS;
	if (ms > RKNPU_WAIT_MAX_MS)
		ms = RKNPU_WAIT_MAX_MS;
	pthread_mutex_lock(&dev->lock);
	r = async_join(dev);
	if (r) {
		pthread_mutex_unlock(&dev->lock);
		return r;
	}
	/* M7: the job's WAIT does this buffer's PREP_BO in the same IOCTL */
	r = dev_wait_prep(dev, (unsigned)ms, want && dev->fuse && !dev->ucache ? bo->handle : 0,
			  &prepped);
	pthread_mutex_unlock(&dev->lock);
	if (r || !want || prepped)
		return r;
	/* M6: what the NPU wrote, not what the CPU's caches still hold */
	if (dev->ucache && bo->map) {
		uc_sync(dev, bo, 1);
		return 0;
	}
	return bo_sync(dev, IOCTL_RKNPU_PREP_BO, bo);
}

int charsiu_bo_prep(struct charsiu_device *dev, struct charsiu_bo *bo, int64_t timeout_ns)
{
	unsigned long long t0;
	int r;

	if (!dev || !dev->stats)
		return bo_prep(dev, bo, timeout_ns);
	t0 = rkx_now_us();
	r = bo_prep(dev, bo, timeout_ns);
	ST_ADD(dev, st_wait_us, rkx_now_us() - t0);
	ST_ADD(dev, st_waits, 1);
	if (dev->cached && bo && bo->handle)
		ST_ADD(dev, st_prep_bytes, bo->size);
	return r;
}

/*
 * charsiu 0.2: rocket's PREP_BO with a deadline already past. 0 once the
 * device's last job has finished, with the buffer then prepared exactly as
 * charsiu_bo_prep would leave it; -EBUSY while the job runs. One POLL WAIT
 * (no sleep) when it is still running, so a caller that polls two devices
 * in turn never blocks on either.
 */
static int bo_poll(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	rknpu_wait_out o;
	int r;

	if (!dev)
		return -EINVAL;
	pthread_mutex_lock(&dev->lock);
	r = async_join(dev);
	if (!r && dev->pending) {
		dev->polls++;
		r = wait_once(dev, 0, RKNPU_WAIT_POLL, 0, &o);
		if (!r && o.result == RKNPU_JOB_RUNNING) {
			pthread_mutex_unlock(&dev->lock);
			return -EBUSY;
		}
	}
	pthread_mutex_unlock(&dev->lock);
	if (r)
		return r;
	/* finished: the WAIT returns at once, and does the PREP where it can */
	return bo_prep(dev, bo, (int64_t)DEV_WAIT_MS * 1000000);
}

int charsiu_bo_poll(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	unsigned long long t0;
	int r;

	if (!dev || !dev->stats)
		return bo_poll(dev, bo);
	t0 = rkx_now_us();
	r = bo_poll(dev, bo);
	ST_ADD(dev, st_poll_us, rkx_now_us() - t0);
	ST_ADD(dev, st_polls, 1);
	if (r == -EBUSY)
		ST_ADD(dev, st_poll_busy, 1);
	else if (!r && dev->cached && bo && bo->handle)
		ST_ADD(dev, st_prep_bytes, bo->size);
	return r;
}

static int bo_fini(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	unsigned i;

	rkx_wmb();
	if (!dev || !dev->cached || !bo || !bo->handle)
		return 0;
	if (dev->ucache && bo->map) {
		uc_sync(dev, bo, 0);
		return 0;
	}
	/*
	 * M7: nothing but this device's next SUBMIT can make the NPU read this
	 * buffer (the driver's address check takes this handle's buffers
	 * only), so its clean can wait for that SUBMIT and ride on it.
	 */
	if (dev->fuse) {
		pthread_mutex_lock(&dev->lock);
		for (i = 0; i < dev->ndefer; i++)
			if (dev->defer[i] == bo->handle)
				break;
		if (i < dev->ndefer || dev->ndefer < RKNPU_M7_MAX_CLEAN) {
			if (i == dev->ndefer)
				dev->defer[dev->ndefer++] = bo->handle;
			dev->deferred++;
			pthread_mutex_unlock(&dev->lock);
			return 0;
		}
		dev->defer_full++;
		pthread_mutex_unlock(&dev->lock);
	}
	/* M6: what the CPU wrote reaches memory before the NPU reads it */
	return bo_sync(dev, IOCTL_RKNPU_FINI_BO, bo);
}

int charsiu_bo_fini(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	unsigned long long t0;
	int r;

	if (!dev || !dev->stats)
		return bo_fini(dev, bo);
	t0 = rkx_now_us();
	r = bo_fini(dev, bo);
	ST_ADD(dev, st_fini_us, rkx_now_us() - t0);
	ST_ADD(dev, st_finis, 1);
	if (dev->cached && bo && bo->handle)
		ST_ADD(dev, st_fini_bytes, bo->size);
	return r;
}


/* -------------------------------------------------------- submission */

static unsigned crumb_flags(struct charsiu_device *dev)
{
	static int mode = -1;   /* 0 first, 1 all, 2 none */
	const char *e;

	if (mode < 0) {
		e = getenv("CHARSIU_RKNPU_CRUMBS");
		mode = !e ? 2 : !strcmp(e, "all") ? 1 : !strcmp(e, "first") ? 0 : 2;
	}
	if (mode == 1)
		return 0;
	if (mode == 0 && (dev->chunks < 16 || dev->chunks % 4096 == 0))
		return 0;
	return RKNPU_SUBMIT_NO_CRUMBS;
}

/*
 * One SUBMIT of in->task_count tasks, on whichever core is free, the
 * device's preferred one first. Lock held, nothing pending.
 */
static int submit_chunk(struct charsiu_device *dev, rknpu_submit_m7_in *m7)
{
	rknpu_submit_in *in = &m7->base;
	unsigned long long t0 = 0, ts;
	unsigned try = 0, got = 0, inlen = sizeof(*in), i;
	rknpu_submit_m8_out o8;         /* M8: the phases; an older driver fills only .base */
	rknpu_submit_out *const outp = &o8.base;
	int r;

	/* M7: m7->clean_count FINI_BOs ride on this SUBMIT (take_defer) */
	in->flags = RKNPU_SUBMIT_COPY | crumb_flags(dev) | (dev->m7path ? RKNPU_SUBMIT_M7_PATH : 0);
	if (m7->clean_count) {
		in->flags |= RKNPU_SUBMIT_CLEAN;
		inlen = sizeof(*m7);
	}
	for (;;) {
		in->core = (dev->index + try) % dev->ncores;
		memset(&o8, 0, sizeof(o8));
		ts = rkx_now_us();
		r = rkx_ioctl(dev->x, IOCTL_RKNPU_SUBMIT, m7, inlen, &o8,
			      dev->m8 ? (unsigned)sizeof(o8) : (unsigned)sizeof(o8.base), &got);
		if (!r) {
			dev->sub_n++;
			dev->sub_wall_us += rkx_now_us() - ts;
			dev->sub_drv_us += outp->drv_us;
			if (got >= sizeof(o8))
				for (i = 0; i < RKNPU_SUBMIT_PHASES; i++)
					dev->sub_phase_ns[i] += o8.phase_ns[i];
		}
		if (r != -EBUSY)
			break;
		/* M3: with this device's jobs queued, the next one must go behind
		 * them on the same core, so a busy answer means wait for them */
		if (dev->pending && dev->qmax > 1) {
			r = dev_wait(dev, DEV_WAIT_MS);
			if (r)
				break;
			continue;
		}
		/* another handle's job on that core; try the other cores, then wait */
		dev->busy++;
		if (++try % dev->ncores)
			continue;
		if (!t0)
			t0 = rkx_now_us();
		else if (rkx_now_us() - t0 > DEV_BUSY_MS * 1000ull)
			break;
		rkx_pause(try < 64 ? 0 : 50);
	}
	if (m7->clean_count) {
		if (!r) {
			dev->cleaned_by_submit += m7->clean_count;
		} else {
			/* do not lose them with the failure: one IOCTL each */
			struct charsiu_bo b;

			memset(&b, 0, sizeof(b));
			for (i = 0; i < m7->clean_count; i++) {
				b.handle = m7->clean[i];
				(void)bo_sync(dev, IOCTL_RKNPU_FINI_BO, &b);
			}
		}
		m7->clean_count = 0;
		in->flags &= ~RKNPU_SUBMIT_CLEAN;
	}
	if (r) {
		if (r == -EACCES)
			dev->refused++;
		fprintf(stderr, "charsiu: rknpu SUBMIT of %u tasks (first stream 0x%08x, %u entries) "
			"failed: %d%s\n", in->task_count, in->tasks[0].regcmd, in->tasks[0].regcmd_count, r,
			r == -EACCES ? ", a stream wrote the PC block, a register charsiu never "
				       "writes, or an address outside this device's buffers (the "
				       "driver's debug log and its M3Value breadcrumbs name the entry)" :
			r == -EBUSY ? ", every core stayed busy" : "");
		return r;
	}
	if (dev->pending)
		dev->queued++;
	dev->pending = 1;
	if (++dev->inflight > dev->inflight_peak)
		dev->inflight_peak = dev->inflight;
	dev->seq = outp->seqno;
	dev->core = outp->core;
	dev->chunks++;
	dev->tasks += in->task_count;
	return 0;
}

/* M7: the FINI_BOs deferred so far go with the SUBMIT being built. Lock held. */
static void take_defer(struct charsiu_device *dev, rknpu_submit_m7_in *m7)
{
	m7->clean_count = dev->ndefer;
	memcpy(m7->clean, dev->defer, dev->ndefer * sizeof(m7->clean[0]));
	dev->ndefer = 0;
}

/* ------------------------------------------------- M7: asynchronous SUBMIT */

/*
 * CHARSIU_RKNPU_ASYNC=1. charsiu issues a call's two SUBMITs one after the
 * other from the decode thread, so the second core starts one SUBMIT IOCTL
 * (about 95 us on the M6 board run) after the first, every call, 65 calls a
 * token. With this each device has a thread that makes its SUBMIT IOCTL:
 * charsiu_submit_jobs hands it the request and returns, and the two IOCTLs
 * overlap (the driver serialises only its own short section of them).
 *
 * Every other call on the device (PREP, free, the next SUBMIT, close) first
 * joins the request, so the device's order is unchanged. A SUBMIT that fails
 * on the thread cannot fail charsiu_submit_jobs any more; it fails the next
 * call that joins it (charsiu_bo_prep, whose result charsiu's decode path
 * does not check, so the text is wrong) and EVERY later SUBMIT, which puts
 * charsiu on the CPU. Hence a switch: no failure has been seen on the board
 * since M6, and the bench compares the text.
 *
 * The thread spins for CHARSIU_RKNPU_ASYNC_SPIN_US (default 2000) after each
 * request before it sleeps, because waking a sleeping thread costs about
 * what the overlap saves; during a decode the next request comes within a
 * millisecond, so the thread keeps one CPU busy while the NPU is decoding.
 */
static void *async_main(void *arg)
{
	struct charsiu_device *dev = arg;
	long spin = env_long("CHARSIU_RKNPU_ASYNC_SPIN_US", 2000);

	for (;;) {
		unsigned long long t0 = rkx_now_us();
		int st;

		while ((st = __atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE)) != 1 &&
		       !__atomic_load_n(&dev->a_stop, __ATOMIC_ACQUIRE) &&
		       rkx_now_us() - t0 < (unsigned long long)spin)
			rkx_relax();
		if (st != 1) {
			pthread_mutex_lock(&dev->a_mx);
			while (__atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) != 1 &&
			       !__atomic_load_n(&dev->a_stop, __ATOMIC_ACQUIRE))
				pthread_cond_wait(&dev->a_cv, &dev->a_mx);
			pthread_mutex_unlock(&dev->a_mx);
		}
		if (__atomic_load_n(&dev->a_stop, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) != 1)
			return NULL;
		dev->a_r = submit_chunk(dev, &dev->a_req);
		pthread_mutex_lock(&dev->a_mx);
		__atomic_store_n(&dev->a_state, 2, __ATOMIC_RELEASE);
		pthread_cond_broadcast(&dev->a_cv);
		pthread_mutex_unlock(&dev->a_mx);
	}
}

/* The device's outstanding asynchronous SUBMIT, finished: its result, or 0
 * if there was none. A failure sticks (see above). Lock held. */
static int async_join(struct charsiu_device *dev)
{
	unsigned long long t0;
	int r;

	if (!dev->async)
		return 0;
	if (dev->a_err)
		return dev->a_err;
	if (__atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) == 0)
		return 0;
	t0 = rkx_now_us();
	while (__atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) != 2 && rkx_now_us() - t0 < 200)
		rkx_relax();
	if (__atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) != 2) {
		pthread_mutex_lock(&dev->a_mx);
		while (__atomic_load_n(&dev->a_state, __ATOMIC_ACQUIRE) != 2)
			pthread_cond_wait(&dev->a_cv, &dev->a_mx);
		pthread_mutex_unlock(&dev->a_mx);
	}
	r = dev->a_r;
	__atomic_store_n(&dev->a_state, 0, __ATOMIC_RELEASE);
	dev->async_n++;
	if (r) {
		dev->a_err = r;
		fprintf(stderr, "charsiu: rknpu asynchronous SUBMIT failed (%d); every later SUBMIT "
			"on device %u fails with it (CHARSIU_RKNPU_ASYNC=0 to run without)\n", r, dev->index);
	}
	return r;
}

static void async_post(struct charsiu_device *dev, const rknpu_submit_m7_in *m7)
{
	dev->a_req = *m7;
	pthread_mutex_lock(&dev->a_mx);
	__atomic_store_n(&dev->a_state, 1, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&dev->a_cv);
	pthread_mutex_unlock(&dev->a_mx);
}

static void async_start(struct charsiu_device *dev)
{
	pthread_mutex_init(&dev->a_mx, NULL);
	pthread_cond_init(&dev->a_cv, NULL);
	if (pthread_create(&dev->a_th, NULL, async_main, dev)) {
		pthread_cond_destroy(&dev->a_cv);
		pthread_mutex_destroy(&dev->a_mx);
		return;
	}
	dev->async = 1;
}

static void async_stop(struct charsiu_device *dev)
{
	if (!dev->async)
		return;
	pthread_mutex_lock(&dev->a_mx);
	__atomic_store_n(&dev->a_stop, 1, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&dev->a_cv);
	pthread_mutex_unlock(&dev->a_mx);
	pthread_join(dev->a_th, NULL);
	pthread_cond_destroy(&dev->a_cv);
	pthread_mutex_destroy(&dev->a_mx);
	dev->async = 0;
}

/* The bytes the PC fetches for a stream, as the driver's arena counts them. */
static unsigned stream_bytes(unsigned count)
{
	return (count + 1) / 2 * 2 * 8;
}

int charsiu_submit_jobs(struct charsiu_device *dev,
			const struct charsiu_joblist *jobs, unsigned job_count)
{
	rknpu_submit_m7_in m7;
	rknpu_submit_in *const inp = &m7.base;
	unsigned i, t, total = 0, bytes = 0;
	int r = 0;

	if (!dev || !jobs || !job_count)
		return -EINVAL;
	for (i = 0; i < job_count; i++) {
		/* asked to start the tasks as one: only where that is what happens */
		if (jobs[i].chained && jobs[i].task_count > 1 && rkx_chain(dev->x) < 2)
			return -EINVAL;
		total += jobs[i].task_count;
	}
	if (!total)
		return -EINVAL;

	pthread_mutex_lock(&dev->lock);
	r = async_join(dev);
	if (r)
		goto out;
	dev->submits++;
	dev->st_jobs += job_count;
	/* rocket would queue behind the entity's last job; here it runs after
	 * it, unless the transport queues it in order (M3, rkx_queue_depth) */
	if (dev->inflight >= dev->qmax) {
		r = dev_wait(dev, DEV_WAIT_MS);
		if (r)
			goto out;
	}
	memset(&m7, 0, sizeof(m7));
	take_defer(dev, &m7);
	for (i = 0; i < job_count; i++) {
		for (t = 0; t < jobs[i].task_count; t++) {
			const struct charsiu_task *k = &jobs[i].tasks[t];
			unsigned b = stream_bytes(k->regcmd_count);

			if (!k->regcmd_count || k->regcmd_count > RKNPU_MAX_REGCMD ||
			    b > RKNPU_COPY_ARENA_BYTES) {
				fprintf(stderr, "charsiu: a stream of %u entries cannot be submitted "
					"(limit %u entries, %u bytes of arena)\n", k->regcmd_count,
					RKNPU_MAX_REGCMD, RKNPU_COPY_ARENA_BYTES);
				r = -E2BIG;
				goto out;
			}
			if (inp->task_count == RKNPU_MAX_TASKS || bytes + b > RKNPU_COPY_ARENA_BYTES) {
				r = submit_chunk(dev, &m7);
				if (!r && dev->inflight >= dev->qmax)
					r = dev_wait(dev, DEV_WAIT_MS);
				if (r)
					goto out;
				memset(&m7, 0, sizeof(m7));
				bytes = 0;
			}
			inp->tasks[inp->task_count].regcmd = k->regcmd;
			inp->tasks[inp->task_count].regcmd_count = k->regcmd_count;
			inp->task_count++;
			bytes += b;
		}
	}
	/* what the last chunk's end makes readable: every chunk before it is
	 * done by then (one at a time, or in order) */
	if (dev->cached) {
		unsigned outs[64], n = 0, k;

		for (i = 0; i < job_count; i++)
			for (k = 0; k < jobs[i].out_count && n < 64; k++)
				outs[n++] = jobs[i].out_handles[k];
		rkx_note_outs(dev->x, outs, n);
	}
	if (dev->async)
		async_post(dev, &m7);
	else
		r = submit_chunk(dev, &m7);
out:
	pthread_mutex_unlock(&dev->lock);
	return r;
}

int charsiu_submit(struct charsiu_device *dev, const struct charsiu_bo *regcmd,
		   unsigned regcmd_count, const uint32_t *in_handles,
		   unsigned in_count, const uint32_t *out_handles,
		   unsigned out_count)
{
	struct charsiu_task task;
	struct charsiu_joblist job;

	if (regcmd->dma_address >> 32)
		return -ERANGE;
	task.regcmd = (uint32_t)regcmd->dma_address;
	task.regcmd_count = regcmd_count;
	job.tasks = &task;
	job.task_count = 1;
	job.in_handles = in_handles;
	job.in_count = in_count;
	job.out_handles = out_handles;
	job.out_count = out_count;
	return charsiu_submit_jobs(dev, &job, 1);
}
