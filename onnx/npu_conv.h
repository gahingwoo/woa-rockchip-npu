/*
 * npu_conv.h - an exact int8 convolution on the RK3588 NPU
 *
 *   C[n][y][x] = sum over c, i, j of A[c][y * sy - pt + i][x * sx - pl + j] * W[n][c][i][j]
 *
 * int8 x int8 -> int32, the accumulator as it is: charsiu's int32 program for a
 * matrix product (external/charsiu, src/job_rk3588.c), which is a convolution
 * with a 1x1 kernel, with the kernel, the strides and the borders put in. Those
 * fields and the order of the weights are Mesa's (src/gallium/drivers/rocket,
 * Copyright (c) 2024 Tomeu Vizoso, MIT, read at 6195f251d09), which runs
 * convolutions on this chip with its int8 output. With the int32 output, as
 * here, every shape of convtest --board was exact on an RK3588 (2027-01-02).
 *
 * Nothing here talks to a device. One group, no depthwise kernels, no dilation.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct conv_shape {
	unsigned c, h, w;               /* the input */
	unsigned n, kh, kw;             /* the kernels: n of c x kh x kw */
	unsigned sy, sx;                /* the strides */
	unsigned pt, pl, pb, pr;        /* the borders */
};

/* rows [y0, y1) of the output, channels [n0, n0 + n) of the kernels given */
struct conv_task {
	unsigned y0, y1, n0, n;
};

#define CONV_WORDS 128u                 /* of one task's register stream, at most */

/* 1 if the NPU's fields hold this shape and it can be cut into tasks; the output's size */
int conv_ok(const struct conv_shape *s, unsigned *oh, unsigned *ow);

/*
 * The tasks for `cn` output channels (a multiple of 32), each with its input
 * and its kernels whole in the NPU's buffer. Returns how many; 0 if it cannot
 * be cut, or max is too small. t NULL: only how many there would be.
 */
unsigned conv_plan(const struct conv_shape *s, unsigned cn, struct conv_task *t, unsigned max);

/* bytes: the input and the weights with c up to a multiple of 32, cn channels of output */
size_t conv_in_bytes(const struct conv_shape *s);
size_t conv_wt_bytes(const struct conv_shape *s, unsigned cn);
size_t conv_out_bytes(const struct conv_shape *s, unsigned cn);

/* rows of the input as the NPU has it: the image's, and a top border the CPU packs (npu_conv.c, top_rows) */
unsigned conv_in_rows(const struct conv_shape *s);
/* planes of bytes, each less 128 if flip is 0x80; pad: as for conv_emit; channels [c0, c1), both multiples of 16 or the end */
void conv_pack_in(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, unsigned c0, unsigned c1,
		  uint8_t *out);
/* of that, the 16 channels from c0 on and the pixels [p0, p1) of w x conv_in_rows() */
void conv_pack_atoms(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, unsigned c0, size_t p0,
		     size_t p1, uint8_t *out);
/* kernels [n0, n0 + cn) of w, each of c x kh x kw codes; zeros past s->n */
void conv_pack_wt(const struct conv_shape *s, const int8_t *w, unsigned n0, unsigned cn, uint8_t *out);
/* channel o of cn into a plane of int32, plus `add` to each */
void conv_get_out(const struct conv_shape *s, const int32_t *raw, unsigned o, int32_t add, int32_t *c);

/*
 * One task's stream. The addresses are of the whole input, the whole weights
 * (cn channels, packed together) and the whole output. pad: the code the
 * borders read, as the NPU has it (after flip). Words written, 0 if none.
 */
size_t conv_emit(const struct conv_shape *s, const struct conv_task *t, uint32_t in, uint32_t wt, uint32_t out,
		 int8_t pad, uint64_t *words, size_t max);

/* for convtest --sweep only: all 0 is what the provider runs */
struct conv_tune {
	int grains;                     /* CONV_GRAINS_*, or a number of rows */
	int top_on_npu;                 /* leave every top border to the NPU */
};
enum { CONV_GRAINS_ROWS = 0, CONV_GRAINS_MESA = -1, CONV_GRAINS_VENDOR = -2 };
extern struct conv_tune conv_tune;

/* the same on the CPU, one kernel: the reference */
void conv_cpu(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, const int8_t *w, unsigned o,
	      int32_t *c);

#ifdef __cplusplus
}
#endif
#endif
