/*
 * npu_gemm.h - an exact int8 matrix product on the RK3588 NPU, for rknpu_ep
 *
 *   C[m][n] = sum over k of A[m][k] * Q[n][k],   int8 x int8 -> int32
 *
 * Q is fixed and packed once. The register streams, the weight packer and the
 * device layer are charsiu's (external/charsiu, port/device_rknpu.c); the NPU
 * returns its raw int32 accumulator, so the result is the CPU's bit for bit or
 * it is wrong.
 *
 * RK3588 only. The RK3576 has another register program (charsiu_emit_job with
 * acc_out) and no simulator to test one against; docs/onnx.md says more.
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

/*
 * 0 with every cell of c written, or -1: a job failed, c is not to be used,
 * and the device stays off from then on. One caller at a time.
 */
int gemm_run(struct gemm_dev *d, const struct gemm_mat *t, const int8_t *a, unsigned m, int32_t *c);

/* turn the device off (a result was wrong); gemm_run then returns -1 */
void gemm_kill(struct gemm_dev *d);

/* the same product on the CPU: the reference and the fallback */
void gemm_cpu(const int8_t *q, unsigned n, unsigned k, const int8_t *a, size_t m, int32_t *c);

#ifdef __cplusplus
}
#endif
#endif
