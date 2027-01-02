/*
 * npu_gemm.h - an exact int8 matrix product on the RK3588 NPU, for rknpu_ep
 *
 *   C[m][n] = sum over k of A[m][k] * Q[n][k],   int8 x int8 -> int32
 *
 * and the terms ONNX's zero points add to it, in the same pass.
 *
 * Q is fixed and packed once. The register streams, the weight packer and the
 * device layer are charsiu's (external/charsiu, port/device_rknpu.c); the NPU
 * returns its raw int32 accumulator, so the result is the CPU's bit for bit or
 * it is wrong.
 *
 * RK3588 only. The RK3576 has another register program (charsiu_emit_job with
 * acc_out) and no simulator to test one against; docs/dev/onnx.md says more.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef NPU_GEMM_H
#define NPU_GEMM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gemm_dev;
struct gemm_mat;

/* 1 if this process can use an RK3588 NPU now; else 0 and why in what. The
 * driver's answer is kept for the life of the process. */
int gemm_probe(char *what, size_t len);

/* NULL if the NPU would not open. One caller at a time. */
struct gemm_dev *gemm_open(unsigned cores);
void gemm_close(struct gemm_dev *d);

/* pack Q (n rows of k); NULL if it does not fit or the NPU is off */
struct gemm_mat *gemm_pack(struct gemm_dev *d, const int8_t *q, unsigned n, unsigned k);
void gemm_unpack(struct gemm_dev *d, struct gemm_mat *t);

/* the caller's threads: run() calls fn(arg, i) for every i below n and returns
 * when all are done */
struct gemm_par {
	void (*run)(void *ctx, void (*fn)(void *arg, size_t i), void *arg, size_t n);
	void *ctx;
};

/* what else goes into each cell: + col[n] - zb[n] * (the sum of A's row m).
 * Either may be NULL. All of it wraps, as int32 does. */
struct gemm_zero {
	const uint32_t *col;
	const int32_t *zb;
};

/*
 * A is m rows of k codes, each less 128 if flip is 0x80 (uint8), as it is if
 * flip is 0 (int8). z and par may be NULL.
 *
 * 0 with every cell of c written, or -1: a job failed, c is not to be used,
 * and the device stays off from then on. One caller at a time.
 */
int gemm_run(struct gemm_dev *d, const struct gemm_mat *t, const uint8_t *a, uint8_t flip, unsigned m,
	     const struct gemm_zero *z, int32_t *c, const struct gemm_par *par);

/* turn the device off (a result was wrong); gemm_run then returns -1 */
void gemm_kill(struct gemm_dev *d);

/*
 * The CPU's loops: with SDOT where the CPU has it, else with other NEON
 * instructions, else plain C. gemm_cpu_kind() says which; gemm_cpu_only, for
 * tests, makes it a slower one. All give the same numbers.
 */
enum { GEMM_CPU_PLAIN = 1, GEMM_CPU_NEON, GEMM_CPU_DOT };
extern int gemm_cpu_only;
int gemm_cpu_kind(void);

/* the same on the CPU: the reference and the fallback */
void gemm_cpu(const int8_t *q, unsigned n, unsigned k, const uint8_t *a, uint8_t flip, size_t m,
	      const struct gemm_zero *z, int32_t *c, const struct gemm_par *par);

/*
 * Where gemm_run's time went since the library was loaded, in nanoseconds:
 * packing with the NPU idle or in its first round; starting the first round;
 * waiting for a round, making its output readable and starting the next;
 * summing a round's output (and packing beside it). Not while gemm_run runs.
 */
enum { GEMM_PACK, GEMM_SUBMIT, GEMM_WAIT, GEMM_SUM, GEMM_STAGES };
void gemm_times(uint64_t ns[GEMM_STAGES]);

#ifdef __cplusplus
}
#endif
#endif
