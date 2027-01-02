/*
 * conv_layer.h - one int8 convolution layer as ONNX defines it, for rknpu_ep:
 * on the NPU (npu_conv.c's program on npu_gemm.c's device) or on the CPU, with
 * the zero points, the bias and the requantisation to 8 bits done on the CPU.
 *
 * With V the sum over the kernel's window of a' * w' (int8 codes), a cell is
 *
 *   I = V + add[n] - zb[n] * (the sum of a' over the window)         int32, it wraps
 *   Y = clamp(round(float(I) * scale[n]) + zero)                     8 bits
 *
 * rounded half to even: the arithmetic of ONNX Runtime's CPU provider.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CONV_LAYER_H
#define CONV_LAYER_H

#include "npu_conv.h"
#include "npu_gemm.h"

#ifdef __cplusplus
extern "C" {
#endif

struct conv_mat;

struct conv_cells {
	const uint32_t *add;            /* one a kernel */
	const int32_t *zb;              /* one a kernel; NULL: all 0 */
	const float *scale;             /* one a kernel; NULL: int32 cells, as they are */
	int32_t zero;                   /* the output's zero point, in its own type */
	int is_signed;                  /* the output is int8, not uint8 */
};

/*
 * w: the kernels, n x c x kh x kw codes. NULL if they do not fit or the NPU is
 * off. Of these three and gemm_run, one caller at a time.
 */
struct conv_mat *conv_pack(struct gemm_dev *d, const struct conv_shape *s, const int8_t *w);
void conv_unpack(struct gemm_dev *d, struct conv_mat *t);

/*
 * Bytes the CPU packs and reads for one image on `cores` cores: an input for
 * each at work, and an int32 a cell
 */
uint64_t conv_moved(const struct conv_shape *s, unsigned cores);

/*
 * One image: a is c planes of h x w codes, each less 128 if flip is 0x80; pad
 * is the code the borders read, after that. y: n planes of cells, int32 or
 * bytes as x->scale says.
 *
 * 0, or -1: y is not to be used. After a job that failed the device stays off,
 * as gemm_run has it. Its time goes to the stages of gemm_times().
 */
int conv_run(struct gemm_dev *d, const struct conv_mat *t, const uint8_t *a, uint8_t flip, int8_t pad,
	     const struct conv_cells *x, void *y, const struct gemm_par *par);

/*
 * The same on the CPU: the reference and the fallback. q: the kernels in the
 * order n, kh, kw, c (conv_turn). -1: out of memory.
 */
int conv_layer_cpu(const struct conv_shape *s, const int8_t *q, const uint8_t *a, uint8_t flip, int8_t pad,
		   const struct conv_cells *x, void *y, const struct gemm_par *par);
void conv_turn(const struct conv_shape *s, const int8_t *w, int8_t *q);

/* count cells of one kernel; conv_requant_c is the same without NEON */
void conv_requant(const int32_t *v, size_t count, float scale, int32_t zero, int is_signed, uint8_t *y);
void conv_requant_c(const int32_t *v, size_t count, float scale, int32_t zero, int is_signed, uint8_t *y);

#ifdef __cplusplus
}
#endif
#endif
