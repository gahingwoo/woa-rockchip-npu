/*
 * npu_conv.c - see npu_conv.h
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "npu_conv.h"

#define BANKS    12u                    /* of the NPU's buffer, 32 KiB each */
#define BANK     32768u
#define ATOM     16u                    /* bytes of a pixel's channels that lie together */
/*
 * Input rows of a task. The registers hold more, but a matrix product of more
 * than 128 rows came out wrong on the board (NPU3588_MMAX, charsiu_npu3588.h),
 * and no convolution with more has run there.
 */
#define ROWS     128u
#define UP(v, a) (((v) + (a) - 1) / (a) * (a))
#define DIV(v, a) (((v) + (a) - 1) / (a))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static unsigned out_len(unsigned in, unsigned k, unsigned s, unsigned a, unsigned b)
{
	return in + a + b < k ? 0 : (in + a + b - k) / s + 1;
}

static unsigned ow_of(const struct conv_shape *s) { return out_len(s->w, s->kw, s->sx, s->pl, s->pr); }
static unsigned oh_of(const struct conv_shape *s) { return out_len(s->h, s->kh, s->sy, s->pt, s->pb); }
static unsigned cp_of(const struct conv_shape *s) { return UP(s->c, 32u); }

struct conv_tune conv_tune;

/*
 * The top border is the NPU's only up to half the kernel. On an RK3588 a 3x3
 * kernel with stride 2 and a top border of 2 (86 x 29 x 12, output 11 wide)
 * gave wrong sums now and then, always in the second output row, columns 0 to
 * 4: with the first row's 11 those are 16 pixels. Why is not known;
 * convtest --sweep asks. Until then a larger border is rows of the input,
 * which the CPU packs.
 */
static unsigned top_rows(const struct conv_shape *s)
{
	return s->pt > (s->kh - 1) / 2 && !conv_tune.top_on_npu ? s->pt : 0;
}

/* the shape the NPU is told, with those rows in its input */
static struct conv_shape on_npu(const struct conv_shape *s)
{
	struct conv_shape v = *s;
	unsigned t = top_rows(s);

	v.h += t;
	v.pt -= t;
	return v;
}

int conv_ok(const struct conv_shape *s, unsigned *oh, unsigned *ow)
{
	if (!s->c || !s->h || !s->w || !s->n || !s->kh || !s->kw || !s->sy || !s->sx)
		return 0;
	/* the widths of the fields (registers.xml) */
	if (s->h > 2047 - 15 || s->w > 2047 || s->c > 16384 || s->n > 8192 || s->kh > 31 || s->kw > 31 || s->sy > 7 ||
	    s->sx > 7 || s->pt > 15 || s->pl > 15 || s->pb > 15 || s->pr > 15)
		return 0;
	/* a window that sees nothing but the border is nobody's model */
	if (s->pt >= s->kh || s->pb >= s->kh || s->pl >= s->kw || s->pr >= s->kw)
		return 0;
	*oh = oh_of(s);
	*ow = ow_of(s);
	if (!*oh || !*ow || *oh > 2047 || *ow > 2047 || DIV(s->w * 2 * DIV(cp_of(s), ATOM), 8) > 0x3fff)
		return 0;
	if ((uint64_t)s->c * s->kh * s->kw > 65536)     /* the sum stays inside int32 */
		return 0;
	/* one row of output and one group of kernels fit, or nothing does */
	return conv_plan(s, 32, NULL, 0) != 0;
}

/* the input rows that output rows [y0, y1) read */
static void rows_of(const struct conv_shape *s, unsigned y0, unsigned y1, unsigned *i0, unsigned *i1, unsigned *pt)
{
	int a = (int)(y0 * s->sy) - (int)s->pt, b = (int)((y1 - 1) * s->sy + s->kh) - (int)s->pt;

	*pt = a < 0 ? (unsigned)-a : 0;
	*i0 = a < 0 ? 0 : (unsigned)a;
	*i1 = MIN((unsigned)b, s->h);
}

/* the input's banks and one of slack, as charsiu's int32 program has them */
static unsigned in_banks(const struct conv_shape *s, unsigned rows)
{
	return DIV(s->w * rows * cp_of(s), BANK) + 1;
}

/* the kernels' banks and Mesa's extra one */
static unsigned wt_banks(const struct conv_shape *s, unsigned n)
{
	return (unsigned)DIV((uint64_t)s->kw * s->kh * cp_of(s) * n, BANK) + 1;
}

static int fits(const struct conv_shape *s, unsigned rows, unsigned n)
{
	unsigned wb = wt_banks(s, n);

	return rows <= ROWS && wb + 1 < BANKS && in_banks(s, rows) <= BANKS - wb;
}

/* the most input rows any cut of `y` output rows reads */
static unsigned most_rows(const struct conv_shape *s, unsigned y)
{
	return MIN((y - 1) * s->sy + s->kh, s->h);
}

/* with t NULL: how many there would be */
unsigned conv_plan(const struct conv_shape *shape, unsigned cn, struct conv_task *t, unsigned max)
{
	const struct conv_shape v = on_npu(shape), *s = &v;
	unsigned oh = oh_of(s), best = 0, bn = 0, by = 0, n, count = 0;

	/* the fewest tasks: for each width in channels, the tallest cut beside it */
	for (n = 32; n <= cn; n += 32) {
		unsigned y = oh, k;

		while (y && !fits(s, most_rows(s, y), n))
			y--;
		if (!y)
			break;
		k = DIV(cn, n) * DIV(oh, y);
		if (!best || k < best) {
			best = k;
			bn = n;
			by = y;
		}
	}
	if (!t)
		return best;
	if (!best || best > max)
		return 0;
	for (unsigned y = 0; y < oh; y += by)
		for (n = 0; n < cn; n += bn) {
			t[count].y0 = y;
			t[count].y1 = MIN(y + by, oh);
			t[count].n0 = n;
			t[count].n = MIN(bn, cn - n);
			count++;
		}
	return count;
}

unsigned conv_in_rows(const struct conv_shape *s)
{
	return s->h + top_rows(s);
}

size_t conv_in_bytes(const struct conv_shape *s)
{
	return (size_t)s->w * conv_in_rows(s) * cp_of(s);
}

size_t conv_wt_bytes(const struct conv_shape *s, unsigned cn)
{
	return (size_t)s->kw * s->kh * cp_of(s) * cn;
}

size_t conv_out_bytes(const struct conv_shape *s, unsigned cn)
{
	return (size_t)ow_of(s) * oh_of(s) * cn * 4;
}

#if defined(__aarch64__)
/* 16 bytes of each of 16 planes: pixel by pixel */
static void turn16(uint8x16_t v[16])
{
	uint8x16_t t[16];

	/* four times: row i and row i + 8, one byte of each after the other */
	for (unsigned k = 0; k < 4; k++) {
		for (unsigned i = 0; i < 8; i++) {
			t[i * 2] = vzip1q_u8(v[i], v[i + 8]);
			t[i * 2 + 1] = vzip2q_u8(v[i], v[i + 8]);
		}
		memcpy(v, t, sizeof(t));
	}
}
#endif

void conv_pack_atoms(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, unsigned c0, size_t p0,
		     size_t p1, uint8_t *out)
{
	size_t px = (size_t)s->w * s->h, top = (size_t)s->w * top_rows(s), j;
	unsigned have = c0 >= s->c ? 0 : MIN(s->c - c0, ATOM);
	uint8_t *d = out + (px + top) * c0;

	if (!have) {
		memset(d + p0 * ATOM, 0, (p1 - p0) * ATOM);
		return;
	}
	if (p0 < top) {
		size_t end = MIN(top, p1);

		memset(d + p0 * ATOM, (uint8_t)pad, (end - p0) * ATOM);
		p0 = end;
	}
	/* from here on, pixels of the image itself */
	d += top * ATOM;
	j = p0 - top;
	p1 -= MIN(top, p1);
	a += px * c0;
#if defined(__aarch64__)
	for (; j + 16 <= p1; j += 16) {
		uint8x16_t v[16];

		for (unsigned i = 0; i < ATOM; i++)
			v[i] = i < have ? veorq_u8(vld1q_u8(a + px * i + j), vdupq_n_u8(flip)) : vdupq_n_u8(0);
		turn16(v);
		for (unsigned i = 0; i < 16; i++)
			vst1q_u8(d + (j + i) * ATOM, v[i]);
	}
#endif
	for (; j < p1; j++)
		for (unsigned i = 0; i < ATOM; i++)
			d[j * ATOM + i] = i < have ? a[px * i + j] ^ flip : 0;
}

void conv_pack_in(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, unsigned c0, unsigned c1, uint8_t *out)
{
	for (unsigned u = c0; u < c1; u += ATOM)
		conv_pack_atoms(s, a, flip, pad, u, 0, (size_t)s->w * conv_in_rows(s), out);
}

/* rkt_fill_weights, loop for loop: 32 kernels, 32 channels, the kernel's rows, its columns */
void conv_pack_wt(const struct conv_shape *s, const int8_t *w, unsigned n0, unsigned cn, uint8_t *out)
{
	size_t one = (size_t)s->c * s->kh * s->kw;

	for (unsigned o1 = n0; o1 < n0 + cn; o1 += 32)
		for (unsigned i1 = 0; i1 < s->c; i1 += 32)
			for (unsigned y = 0; y < s->kh; y++)
				for (unsigned x = 0; x < s->kw; x++)
					for (unsigned o = o1; o < o1 + 32; o++)
						for (unsigned i = i1; i < i1 + 32; i++)
							*out++ = o < s->n && i < s->c
								? (uint8_t)w[one * o + ((size_t)i * s->kh + y) * s->kw + x] : 0;
}

void conv_get_out(const struct conv_shape *s, const int32_t *raw, unsigned o, int32_t add, int32_t *c)
{
	size_t px = (size_t)ow_of(s) * oh_of(s);
	const int32_t *p = raw + px * (o / 4 * 4) + o % 4;

	for (size_t j = 0; j < px; j++)
		c[j] = (int32_t)((uint32_t)p[j * 4] + (uint32_t)add);
}

void conv_cpu(const struct conv_shape *s, const uint8_t *a, uint8_t flip, int8_t pad, const int8_t *w, unsigned o,
	      int32_t *c)
{
	unsigned oh = oh_of(s), ow = ow_of(s);
	const int8_t *k = w + (size_t)o * s->c * s->kh * s->kw;

	memset(c, 0, (size_t)oh * ow * 4);
	for (unsigned i = 0; i < s->c; i++)
		for (unsigned ky = 0; ky < s->kh; ky++)
			for (unsigned kx = 0; kx < s->kw; kx++) {
				int32_t q = k[((size_t)i * s->kh + ky) * s->kw + kx];

				for (unsigned y = 0; y < oh; y++) {
					long iy = (long)(y * s->sy + ky) - (long)s->pt;
					const uint8_t *row = a + ((size_t)i * s->h + (size_t)(iy < 0 ? 0 : iy)) * s->w;

					for (unsigned x = 0; x < ow; x++) {
						long ix = (long)(x * s->sx + kx) - (long)s->pl;
						int in = iy >= 0 && iy < (long)s->h && ix >= 0 && ix < (long)s->w;

						c[(size_t)y * ow + x] += q * (in ? (int8_t)(row[ix] ^ flip) : pad);
					}
				}
			}
}

/* ---- the register stream -------------------------------------------------- */

struct em {
	uint64_t *out;
	size_t max, n;
};

static void raw(struct em *e, unsigned target, unsigned reg, uint32_t v)
{
	if (e->n < e->max)
		e->out[e->n] = (uint64_t)target << 48 | (uint64_t)v << 16 | reg;
	e->n++;
}

static void emit(struct em *e, unsigned reg, uint32_t v)
{
	static const uint16_t target[6] = { 0x0101, 0x0201, 0, 0x0801, 0x1001, 0x2001 };

	raw(e, target[reg >> 12], reg, v);
}

/* CNA_CONV_CON2's rows of input before the convolution starts */
static uint32_t grains(const struct conv_shape *s, unsigned ow, unsigned ih)
{
	uint32_t v = (16 / ow + 1) * s->sy + s->kh;

	switch (conv_tune.grains) {
	case CONV_GRAINS_ROWS:          /* charsiu's for the int32 output */
		return ih + 1;
	case CONV_GRAINS_MESA:          /* "seems to pass the most tests" */
		return 50 + s->sy + 1;
	case CONV_GRAINS_VENDOR:        /* the RK356x compiler's, as charsiu notes it, and no more than there are */
		return MIN(v, ih);
	default:
		return (uint32_t)conv_tune.grains;
	}
}

size_t conv_emit(const struct conv_shape *shape, const struct conv_task *t, uint32_t in, uint32_t wt, uint32_t out,
		 int8_t pad, uint64_t *words, size_t max)
{
	const struct conv_shape v = on_npu(shape), *s = &v;
	struct em e = { words, max, 0 };
	unsigned ow = ow_of(s), oh = oh_of(s), cp = cp_of(s), th = t->y1 - t->y0, i0, i1, pt, ih, db, r;
	uint32_t kernel = s->kw * s->kh * cp, con0;

	rows_of(s, t->y0, t->y1, &i0, &i1, &pt);
	ih = i1 - i0;
	if (!fits(s, ih, t->n) || t->n % 32 || t->n0 % 32)
		return 0;
	db = in_banks(s, ih);
	con0 = (BANKS - db) << 4 | db;
	in += i0 * s->w * ATOM;
	wt += kernel * t->n0;
	/* a surface of the output holds four channels of every pixel */
	out += (uint32_t)((uint64_t)t->n0 / 4 * ow * oh * 16) + t->y0 * ow * 16;

	emit(&e, 0x4004, 0xe);                          /* DPU_S_POINTER */
	emit(&e, 0x5004, 0xe);                          /* DPU_RDMA_S_POINTER */
	emit(&e, 0x100c, 0);                            /* CNA_CONV_CON1: int8, not depthwise */
	emit(&e, 0x1010, grains(s, ow, ih) << 4);      /* CNA_CONV_CON2 FEATURE_GRAINS */
	emit(&e, 0x1014, s->sy << 3 | s->sx);           /* CNA_CONV_CON3 strides */
	emit(&e, 0x1020, s->w << 16 | ih);              /* CNA_DATA_SIZE0 */
	emit(&e, 0x1024, (cp - 1) << 16 | cp);          /* CNA_DATA_SIZE1 */
	emit(&e, 0x1028, ow);                           /* CNA_DATA_SIZE2 */
	emit(&e, 0x102c, ow * th);                      /* CNA_DATA_SIZE3 */
	emit(&e, 0x1030, kernel * t->n);                /* CNA_WEIGHT_SIZE0 */
	emit(&e, 0x1034, kernel);                       /* CNA_WEIGHT_SIZE1 */
	emit(&e, 0x1038, s->kw << 24 | s->kh << 16 | t->n); /* CNA_WEIGHT_SIZE2 */
	emit(&e, 0x1040, con0);                         /* CNA_CBUF_CON0 */
	emit(&e, 0x1044, DIV(s->w * 2 * (cp / ATOM), 8)); /* CNA_CBUF_CON1 */
	emit(&e, 0x104c, 1 << 3 | 1 << 1 | 1);          /* CNA_CVT_CON0: signed, no conversion */
	for (r = 0x1050; r <= 0x105c; r += 4)
		emit(&e, r, 1 << 16);
	emit(&e, 0x1060, 0);
	emit(&e, 0x1064, 0);
	emit(&e, 0x1068, s->pl << 4 | pt);              /* CNA_PAD_CON0 */
	emit(&e, 0x1070, in);                           /* CNA_FEATURE_DATA_ADDR */
	emit(&e, 0x1074, 0);
	emit(&e, 0x1078, 15 << 16 | 15);                /* CNA_DMA_CON0 */
	emit(&e, 0x107c, s->w * 4);                     /* CNA_DMA_CON1 */
	/* CNA_DMA_CON2: with CON1 one surface of the WHOLE input, negative below four rows */
	emit(&e, 0x1080, (uint32_t)((int32_t)s->w * ((int32_t)s->h - 4)) & 0x0fffffff);
	emit(&e, 0x1084, s->w << 16 | ih);              /* CNA_FC_DATA_SIZE0 */
	emit(&e, 0x1088, cp);                           /* CNA_FC_DATA_SIZE1 */
	emit(&e, 0x1100, 0);
	emit(&e, 0x1104, 0);
	emit(&e, 0x1110, wt);                           /* CNA_DCOMP_ADDR0 */
	for (r = 0x1140; r <= 0x117c; r += 4)
		emit(&e, r, 0);
	emit(&e, 0x1180, 0);
	/* CNA_PAD_CON1: the code in both bytes of a half, as Mesa writes the ones it knows */
	emit(&e, 0x1184, (uint32_t)(int32_t)(int16_t)((uint16_t)(uint8_t)pad << 8 | (uint8_t)pad));

	emit(&e, 0x3010, 0);                            /* CORE_MISC_CFG */
	emit(&e, 0x3014, (th - 1) << 16 | (ow - 1));    /* CORE_DATAOUT_SIZE_0 */
	emit(&e, 0x3018, t->n - 1);                     /* CORE_DATAOUT_SIZE_1 */
	emit(&e, 0x301c, 0);
	emit(&e, 0x3030, 0);

	emit(&e, 0x400c, 15 << 5 | 2 << 1);             /* DPU_FEATURE_MODE_CFG */
	emit(&e, 0x4010, 4u << 29);                     /* DPU_DATA_FORMAT: int32 out */
	emit(&e, 0x4014, 0);
	emit(&e, 0x4020, out);                          /* DPU_DST_BASE_ADDR */
	emit(&e, 0x4024, ow * oh << 4);                 /* DPU_DST_SURF_STRIDE, of the whole output */
	emit(&e, 0x4030, ow - 1);
	emit(&e, 0x4034, th - 1);
	emit(&e, 0x4038, 0);
	emit(&e, 0x403c, (t->n - 1) << 16 | (t->n - 1));
	emit(&e, 0x4040, 0x53);                         /* DPU_BS_CFG, bypassed */
	emit(&e, 0x4044, 0);
	emit(&e, 0x4048, 0);
	emit(&e, 0x404c, 0);
	emit(&e, 0x4050, 7 << 8 | 7 << 5 | 7 << 2 | 1 << 1); /* DPU_BS_OW_CFG */
	emit(&e, 0x4054, 0);
	emit(&e, 0x4058, t->n - 1);                     /* DPU_WDMA_SIZE_0 */
	emit(&e, 0x405c, (th - 1) << 16 | (ow - 1));    /* DPU_WDMA_SIZE_1 */
	emit(&e, 0x4060, 0x53);                         /* DPU_BN_CFG, bypassed */
	emit(&e, 0x4064, 0);
	emit(&e, 0x4068, 0);
	emit(&e, 0x406c, 0);
	emit(&e, 0x4070, 0x383);                        /* DPU_EW_CFG, bypassed */
	emit(&e, 0x4074, 0);
	emit(&e, 0x4078, 1);
	emit(&e, 0x407c, 0);
	emit(&e, 0x4080, 0);                            /* DPU_OUT_CVT: as it is */
	emit(&e, 0x4084, 1);
	emit(&e, 0x4088, 0);
	for (r = 0x4090; r <= 0x40ac; r += 4)
		emit(&e, r, 0);
	emit(&e, 0x40c0, ow * oh * 8 << 4);             /* DPU_SURFACE_ADD, of the whole output */
	emit(&e, 0x40c4, 0);
	for (r = 0x4100; r <= 0x412c; r += 4)
		emit(&e, r, 0);

	emit(&e, 0x500c, ow - 1);                       /* DPU_RDMA: reads nothing */
	emit(&e, 0x5010, th - 1);
	emit(&e, 0x5014, t->n - 1);
	emit(&e, 0x5018, 0);
	emit(&e, 0x501c, 0);
	emit(&e, 0x5020, 0);
	emit(&e, 0x5028, 0);
	emit(&e, 0x502c, 0);
	emit(&e, 0x5034, 1);
	emit(&e, 0x5038, 0);
	emit(&e, 0x5040, 0);
	emit(&e, 0x5044, 15 << 11 | 1 << 4);
	emit(&e, 0x5048, 0);
	emit(&e, 0x504c, 0);
	emit(&e, 0x5064, 0);
	emit(&e, 0x5068, 0x01010101);
	emit(&e, 0x506c, 0);

	/* charsiu's tail: one task, and every unit on */
	raw(&e, 0, 0, 0);
	emit(&e, 0x0014, 0);
	raw(&e, 0x0041, 0, 0);
	raw(&e, 0x81, 0x0008, 14 << 1 | 1);
	return e.n > max ? 0 : e.n;
}
