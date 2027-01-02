/*
 * conv_layer.c - see conv_layer.h
 *
 * A layer's kernels are shared out between the cores in groups of 32, each core
 * with the whole image in a buffer of its own; conv_plan() cuts a core's share
 * into tasks. The NPU's output has four channels of a pixel side by side;
 * the CPU reads it a few thousand cells at a time, on the caller's threads, and
 * writes the caller's planes from it in the same pass.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "conv_layer.h"
#include "npu_dev.h"

#define TASK_BYTES (CONV_WORDS * 8u)
#define CHUNK      128u                 /* pixels of four channels in hand at once */
#define ITEM_PX    (ITEM_CELLS / 4)     /* pixels of four channels one thread takes, at most */
/*
 * A layer that moves fewer bytes than this is packed, started and read on one
 * thread, also if the caller offers more. On an RK3588 (2027-01-02) one thread was as fast as ONNX Runtime's
 * several or faster in each of the four layers measured up to 502 KB, and
 * slower in each of the six from 614 KB on.
 */
#define PAR_BYTES  560000u
#define WINDOW_BYTES (128u << 10)       /* of the CPU's input, laid out for one item */

struct conv_mat {
	struct conv_shape s;
	unsigned oh, ow;
	unsigned c0[CORES], cn[CORES];  /* a core's kernels, multiples of 32 */
	unsigned tasks[CORES];
	struct conv_task *task[CORES];
	struct charsiu_bo wt[CORES];
	struct check *check;
};

/* ---- the cells ------------------------------------------------------------ */

void conv_requant_c(const int32_t *v, size_t count, float scale, int32_t zero, int is_signed, uint8_t *y)
{
	const float lo = (float)((is_signed ? -128 : 0) - zero), hi = (float)((is_signed ? 127 : 255) - zero);

	for (size_t i = 0; i < count; i++) {
		float f = (float)v[i] * scale;
		union { float f; int32_t i; } u;

		f = f < lo ? lo : f > hi ? hi : f;
		/* at 1.5 * 2^23 a float's steps are whole: the sum rounds half to even */
		u.f = f + 12582912.0f;
		y[i] = (uint8_t)(u.i - 0x4b400000 + zero);
	}
}

void conv_requant(const int32_t *v, size_t count, float scale, int32_t zero, int is_signed, uint8_t *y)
{
	size_t i = 0;

#if defined(__aarch64__)
	const int16x8_t z = vdupq_n_s16((int16_t)zero);

	for (; i + 16 <= count; i += 16) {
		int32x4_t n[4];
		int16x8_t a, b;

		for (unsigned k = 0; k < 4; k++)
			n[k] = vcvtnq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vld1q_s32(v + i + k * 4)), scale));
		a = vqaddq_s16(vqmovn_high_s32(vqmovn_s32(n[0]), n[1]), z);
		b = vqaddq_s16(vqmovn_high_s32(vqmovn_s32(n[2]), n[3]), z);
		if (is_signed)
			vst1q_s8((int8_t *)y + i, vqmovn_high_s16(vqmovn_s16(a), b));
		else
			vst1q_u8(y + i, vqmovun_high_s16(vqmovun_s16(a), b));
	}
#endif
	conv_requant_c(v + i, count - i, scale, zero, is_signed, y + i);
}

/* what a layer's cells are made with */
struct cells {
	const struct conv_cells *x;
	const int32_t *win;             /* the sum of a' over each output pixel's window; NULL: not needed */
	unsigned n;
	size_t px;                      /* pixels of an output plane */
	void *y;
};

/*
 * Pixels [p0, p1) of channels o .. o + 3. raw: the sums of channel o at pixel
 * p0, then o + 1's, o + 2's, o + 3's, then the next pixel's.
 */
static void four(const struct cells *u, unsigned o, const int32_t *raw, size_t p0, size_t p1)
{
	const struct conv_cells *x = u->x;
	unsigned have = MIN(u->n - o, 4u), l, j;

	for (size_t p = p0; p < p1; p += CHUNK, raw += 4 * CHUNK) {
		unsigned w = (unsigned)MIN(p1 - p, CHUNK);
		int32_t v[4][CHUNK];

		j = 0;
#if defined(__aarch64__)
		for (; j + 4 <= w; j += 4) {
			int32x4x4_t q = vld4q_s32(raw + (size_t)j * 4);

			for (l = 0; l < 4; l++)
				vst1q_s32(v[l] + j, q.val[l]);
		}
#endif
		for (; j < w; j++)
			for (l = 0; l < 4; l++)
				v[l][j] = raw[j * 4 + l];
		for (l = 0; l < have; l++) {
			uint32_t add = x->add[o + l], zb = x->zb ? (uint32_t)x->zb[o + l] : 0;
			size_t at = u->px * (o + l) + p;

			if (zb)
				for (j = 0; j < w; j++)
					v[l][j] = (int32_t)((uint32_t)v[l][j] + add - zb * (uint32_t)u->win[p + j]);
			else
				for (j = 0; j < w; j++)
					v[l][j] = (int32_t)((uint32_t)v[l][j] + add);
			if (x->scale)
				conv_requant(v[l], w, x->scale[o + l], x->zero, x->is_signed, (uint8_t *)u->y + at);
			else
				memcpy((int32_t *)u->y + at, v[l], w * sizeof(int32_t));
		}
	}
}

/* for weights with a zero point: what each output pixel's window adds up to */
static int32_t *windows(const struct conv_shape *s, unsigned oh, unsigned ow, const uint8_t *a, uint8_t flip, int8_t pad)
{
	size_t hp = s->h + s->pt + s->pb, wp = s->w + s->pl + s->pr;
	int32_t *sum = malloc(hp * wp * sizeof(*sum)), *win = malloc((size_t)oh * ow * sizeof(*win));

	if (!sum || !win) {
		free(sum);
		free(win);
		return NULL;
	}
	/* the channels first, with the borders around them */
	for (size_t i = 0; i < hp * wp; i++)
		sum[i] = pad * (int32_t)s->c;
	for (unsigned y = 0; y < s->h; y++)
		memset(sum + (y + s->pt) * wp + s->pl, 0, s->w * sizeof(*sum));
	for (unsigned c = 0; c < s->c; c++)
		for (unsigned y = 0; y < s->h; y++) {
			int32_t *d = sum + (y + s->pt) * wp + s->pl;

			for (unsigned x = 0; x < s->w; x++)
				d[x] += (int8_t)(a[x] ^ flip);
			a += s->w;
		}
	for (unsigned y = 0; y < oh; y++)
		for (unsigned x = 0; x < ow; x++) {
			int32_t v = 0;

			for (unsigned i = 0; i < s->kh; i++)
				for (unsigned j = 0; j < s->kw; j++)
					v += sum[((size_t)y * s->sy + i) * wp + (size_t)x * s->sx + j];
			win[(size_t)y * ow + x] = v;
		}
	free(sum);
	return win;
}

/* ---- the first rows of each task -------------------------------------------- */

#define DIGITS 4u                       /* bytes of a 32 bit number */

/*
 * For a core, the kernels times their factors, added up modulo 2^32, are one
 * kernel of 32 bit weights, and that as int8 digits is four kernels: the whole
 * check is a product with four kernels a core, however many the layer has.
 */
struct check {
	unsigned cores, k, nrow;        /* cores: those with kernels */
	unsigned core[CORES];           /* their numbers here */
	unsigned *row;                  /* the output rows, each once */
	uint8_t *has;                   /* for each of them, a bit a core that has it */
	uint32_t *factor;               /* one a channel; 0 past the last kernel */
	int8_t *digit;                  /* DIGITS kernels a core: kh, kw, c */
	size_t strips, windows, cs;     /* of the next three, a row's share */
	uint8_t *strip, *window;        /* the input rows of an output row, and its windows */
	int32_t *c;
	uint32_t *want, *sum;           /* nrow x ow x cores: by the CPU, and from the NPU's output */
};

static void check_free(struct check *k)
{
	if (!k)
		return;
	free(k->row);
	free(k->has);
	free(k->factor);
	free(k->digit);
	free(k->strip);
	free(k->window);
	free(k->c);
	free(k->want);
	free(k->sum);
	free(k);
}

static struct check *check_new(const struct conv_mat *t, unsigned all, const int8_t *w)
{
	const struct conv_shape *s = &t->s;
	struct check *k = calloc(1, sizeof(*k));
	size_t one = (size_t)s->c * s->kh * s->kw, px = (size_t)s->kh * s->kw;
	unsigned most = 0, cores = 0, i, j, y, channels = UP(s->n, 32u);
	uint32_t *sum = malloc(one * sizeof(*sum)), x = 0x9e3779b9;

	if (!k || !sum)
		goto fail;
	for (i = 0; i < all; i++) {
		most += t->tasks[i] * CONV_CHECK_ROWS;
		if (t->cn[i])
			k->core[i] = cores++;
	}
	k->cores = cores;
	k->k = (unsigned)one;
	k->strips = (size_t)s->kh * ((size_t)s->w + s->pl + s->pr) * s->c;
	k->windows = t->ow * one;
	k->cs = (size_t)t->ow * cores * DIGITS;
	k->row = malloc(most * sizeof(*k->row));
	k->has = calloc(most, 1);
	k->factor = calloc(channels, sizeof(*k->factor));
	k->digit = calloc(one, (size_t)cores * DIGITS);
	k->strip = malloc(most * k->strips);
	k->window = malloc(most * k->windows);
	k->c = malloc(most * k->cs * sizeof(*k->c));
	k->want = malloc((size_t)most * t->ow * cores * sizeof(*k->want));
	k->sum = malloc((size_t)most * t->ow * cores * sizeof(*k->sum));
	if (!k->row || !k->has || !k->factor || !k->digit || !k->strip || !k->window || !k->c || !k->want || !k->sum)
		goto fail;
	for (i = 0; i < all; i++)
		for (j = 0; t->cn[i] && j < t->tasks[i]; j++)
			for (y = t->task[i][j].y0; y < t->task[i][j].y1 && y < t->task[i][j].y0 + CONV_CHECK_ROWS; y++) {
				unsigned at = 0;

				while (at < k->nrow && k->row[at] != y)
					at++;
				if (at == k->nrow)
					k->row[k->nrow++] = y;
				k->has[at] |= (uint8_t)(1u << i);
			}
	for (i = 0; i < s->n; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		k->factor[i] = x | 1;
	}
	for (i = 0; i < all; i++) {
		unsigned end = MIN(t->c0[i] + t->cn[i], s->n);

		if (!t->cn[i])
			continue;
		memset(sum, 0, one * sizeof(*sum));
		for (unsigned o = t->c0[i]; o < end; o++)
			for (size_t e = 0; e < one; e++)
				sum[e] += k->factor[o] * (uint32_t)(int32_t)w[o * one + e];
		for (size_t e = 0; e < one; e++) {
			size_t at = e % px * s->c + e / px;     /* c, kh, kw to kh, kw, c */
			uint32_t v = sum[e];

			for (j = 0; j < DIGITS; j++) {
				int8_t digit = (int8_t)(v & 0xff);

				k->digit[((size_t)k->core[i] * DIGITS + j) * one + at] = digit;
				v = (v - (uint32_t)(int32_t)digit) >> 8;
			}
		}
	}
	free(sum);
	return k;
fail:
	free(sum);
	check_free(k);
	return NULL;
}

/* what row r must add up to, by the CPU */
static void check_want(const struct conv_mat *t, unsigned r, const uint8_t *a, uint8_t flip, int8_t pad)
{
	const struct conv_shape *s = &t->s;
	struct check *k = t->check;
	size_t line = ((size_t)s->w + s->pl + s->pr) * s->c, run = (size_t)s->kw * s->c;
	uint8_t *strip = k->strip + r * k->strips, *window = k->window + r * k->windows;
	int32_t *c = k->c + r * k->cs;
	uint32_t *want = k->want + (size_t)r * t->ow * k->cores;
	unsigned n = k->cores * DIGITS;
	long y0 = (long)k->row[r] * s->sy - s->pt;

	memset(strip, (uint8_t)pad, s->kh * line);
	for (unsigned j = 0; j < s->kh; j++)
		for (unsigned i = 0; y0 + j >= 0 && y0 + j < (long)s->h && i < s->c; i++) {
			const uint8_t *p = a + ((size_t)i * s->h + (size_t)(y0 + j)) * s->w;
			uint8_t *q = strip + j * line + (size_t)s->pl * s->c + i;

			for (unsigned x = 0; x < s->w; x++)
				q[(size_t)x * s->c] = p[x] ^ flip;
		}
	for (unsigned x = 0; x < t->ow; x++)
		for (unsigned j = 0; j < s->kh; j++)
			memcpy(window + (size_t)x * k->k + j * run, strip + j * line + (size_t)x * s->sx * s->c, run);
	gemm_cpu(k->digit, n, k->k, window, 0, t->ow, NULL, c, NULL);
	for (size_t i = 0; i < (size_t)t->ow * k->cores; i++, c += DIGITS)
		want[i] = (uint32_t)c[0] + ((uint32_t)c[1] << 8) + ((uint32_t)c[2] << 16) + ((uint32_t)c[3] << 24);
}

/*
 * What of core i's output pixels [p0, p1) and channels [o0, o1) of its own is
 * in those rows, added to their sums. By the thread that reads them anyway, so
 * they are fetched from memory once. 1 if anything was.
 */
static int check_sum(const struct conv_mat *t, unsigned i, const int32_t *raw, unsigned o0, unsigned o1, size_t p0,
		     size_t p1)
{
	enum { PART = 64 };
	struct check *k = t->check;
	size_t px = (size_t)t->oh * t->ow;
	int any = 0;

	for (unsigned r = 0; r < k->nrow; r++) {
		size_t first = (size_t)k->row[r] * t->ow, from = first > p0 ? first : p0, to = MIN(first + t->ow, p1);
		uint32_t *sum = k->sum + (size_t)r * t->ow * k->cores + k->core[i];

		if (!(k->has[r] >> i & 1))
			continue;
		for (; from < to; from += PART) {
			unsigned w = (unsigned)MIN(to - from, PART);
			uint32_t v[PART][4] = { { 0 } };

			any = 1;
			for (unsigned o = o0; o < o1; o += 4) {
				const uint32_t *f = k->factor + t->c0[i] + o;
				const int32_t *p = raw + px * o + from * 4;

				for (unsigned x = 0; x < w; x++) {
#if defined(__aarch64__)
					vst1q_u32(v[x], vmlaq_u32(vld1q_u32(v[x]), vld1q_u32(f),
								  vreinterpretq_u32_s32(vld1q_s32(p + (size_t)x * 4))));
#else
					for (unsigned l = 0; l < 4; l++)
						v[x][l] += f[l] * (uint32_t)p[(size_t)x * 4 + l];
#endif
				}
			}
			for (unsigned x = 0; x < w; x++)
				__atomic_fetch_add(&sum[(from - first + x) * k->cores], v[x][0] + v[x][1] + v[x][2] + v[x][3],
						   __ATOMIC_RELAXED);
		}
	}
	return any;
}

/* 1 if they agree, where a core has the row */
static int check_same(const struct conv_mat *t, unsigned cores)
{
	const struct check *k = t->check;
	uint32_t bad = 0;

	for (unsigned r = 0; r < k->nrow; r++)
		for (unsigned i = 0; i < cores; i++)
			for (size_t x = 0; t->cn[i] && (k->has[r] >> i & 1) && x < t->ow; x++) {
				size_t at = ((size_t)r * t->ow + x) * k->cores + k->core[i];

				bad |= k->want[at] ^ k->sum[at];
			}
	return !bad;
}

/* ---- on the NPU ------------------------------------------------------------ */

struct conv_mat *conv_pack(struct gemm_dev *d, const struct conv_shape *s, const int8_t *w)
{
	struct conv_mat *t;
	unsigned groups, i;

	if (d->dead)
		return NULL;
	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->s = *s;
	if (!conv_ok(s, &t->oh, &t->ow))
		goto fail;
	groups = (s->n + 31) / 32;
	for (i = 0; i < d->cores; i++) {
		unsigned a = groups * i / d->cores, b = groups * (i + 1) / d->cores;

		t->c0[i] = a * 32;
		t->cn[i] = (b - a) * 32;
		if (!t->cn[i])
			continue;
		t->tasks[i] = conv_plan(s, t->cn[i], NULL, 0);
		t->task[i] = malloc(t->tasks[i] * sizeof(*t->task[i]));
		if (!t->task[i] || conv_plan(s, t->cn[i], t->task[i], t->tasks[i]) != t->tasks[i])
			goto fail;
		if (gemm_bo_need(d->core[i].dev, &t->wt[i], conv_wt_bytes(s, t->cn[i]) + MARGIN) ||
		    charsiu_bo_prep(d->core[i].dev, &t->wt[i], WAIT_NS))
			goto fail;
		memset(t->wt[i].map, 0, t->wt[i].size);
		conv_pack_wt(s, w, t->c0[i], t->cn[i], t->wt[i].map);
		if (charsiu_bo_fini(d->core[i].dev, &t->wt[i]))
			goto fail;
	}
	t->check = check_new(t, d->cores, w);
	if (!t->check)
		goto fail;
	return t;
fail:
	conv_unpack(d, t);
	return NULL;
}

void conv_unpack(struct gemm_dev *d, struct conv_mat *t)
{
	if (!t)
		return;
	for (unsigned i = 0; i < d->cores; i++) {
		gemm_bo_drop(d->core[i].dev, &t->wt[i]);
		free(t->task[i]);
	}
	check_free(t->check);
	free(t);
}

uint64_t conv_moved(const struct conv_shape *s, unsigned cores)
{
	return (uint64_t)conv_in_bytes(s) * MIN((s->n + 31) / 32, cores) + conv_out_bytes(s, s->n);
}

double conv_check_us(const struct conv_mat *t, const uint8_t *a)
{
	uint64_t t0 = gemm_now();

	for (unsigned r = 0; r < t->check->nrow; r++)
		check_want(t, r, a, 0x80, 0);
	return (double)(gemm_now() - t0) / 1e3;
}

/* an image under way */
struct run {
	struct gemm_dev *d;
	const struct conv_mat *t;
	const uint8_t *a;
	uint8_t flip;
	int8_t pad;
	struct cells u;
	size_t apx, astep, aparts;      /* the input: pixels, pixels an item, items sixteen channels */
	size_t step, parts;             /* the output: the same of four channels */
	unsigned fours;                 /* and groups of four an item */
	int check;
	uint64_t check_ns;              /* atomic: all threads' */
	int bad;                        /* atomic: a job or a buffer failed */
};

static void fail(struct run *r)
{
	__atomic_store_n(&r->bad, 1, __ATOMIC_RELAXED);
}

/* the item is core i's: *it is then its number there */
static int whose(const struct run *r, size_t *it, size_t (*items)(const struct run *, unsigned))
{
	for (unsigned i = 0; i < r->d->cores; i++) {
		size_t n = items(r, i);

		if (*it < n)
			return (int)i;
		*it -= n;
	}
	return -1;
}

/* a core's streams, then its input */
static size_t pack_items(const struct run *r, unsigned i)
{
	return r->t->cn[i] ? 1 + UP(r->t->s.c, 32u) / 16 * r->aparts : 0;
}

static void pack_item(void *v, size_t it)
{
	struct run *r = v;
	const struct conv_mat *t = r->t;
	int i = whose(r, &it, pack_items);
	struct slot *sl;

	if (i < 0)
		return;
	sl = &r->d->core[i].slot[0];
	if (!it) {
		memset(sl->reg.map, 0, (size_t)t->tasks[i] * TASK_BYTES);
		sl->ntask = t->tasks[i];
		for (unsigned k = 0; k < sl->ntask; k++) {
			size_t at = (size_t)k * TASK_BYTES, words;

			words = conv_emit(&t->s, &t->task[i][k], (uint32_t)sl->ib->dma_address,
					  (uint32_t)t->wt[i].dma_address, (uint32_t)sl->ob->dma_address, r->pad,
					  (uint64_t *)((uint8_t *)sl->reg.map + at), CONV_WORDS);
			if (!words)
				fail(r);
			sl->task[k].regcmd = (uint32_t)(sl->reg.dma_address + at);
			sl->task[k].regcmd_count = (uint32_t)words;
		}
	} else {
		size_t p = (it - 1) % r->aparts * r->astep;

		conv_pack_atoms(&t->s, r->a, r->flip, (unsigned)((it - 1) / r->aparts) * 16, p,
				MIN(p + r->astep, r->apx), sl->ib->map);
	}
	gemm_drain();
}

static void start_core(void *v, size_t i)
{
	struct run *r = v;

	if (r->t->cn[i] && gemm_start(&r->d->core[i], &r->d->core[i].slot[0], r->t->wt[i].handle))
		fail(r);
}

static void wait_core(void *v, size_t i)
{
	struct run *r = v;
	struct core *co = &r->d->core[i];

	if (co->busy && charsiu_bo_prep(co->dev, co->slot[0].ob, WAIT_NS))
		fail(r);
	co->busy = 0;
}

/* beside the NPU: the rows to check, and then a wait for each core */
static void beside_item(void *v, size_t it)
{
	struct run *r = v;
	unsigned rows = r->check ? r->t->check->nrow : 0;

	if (it < rows) {
		uint64_t t0 = gemm_now();

		check_want(r->t, (unsigned)it, r->a, r->flip, r->pad);
		__atomic_fetch_add(&r->check_ns, gemm_now() - t0, __ATOMIC_RELAXED);
	} else {
		wait_core(v, it - rows);
	}
}

/* a core's output: some groups of four channels, a part of their pixels */
static size_t read_items(const struct run *r, unsigned i)
{
	unsigned n = r->t->c0[i] >= r->t->s.n ? 0 : MIN(r->t->cn[i], r->t->s.n - r->t->c0[i]);

	return UP(UP(n, 4u) / 4, r->fours) / r->fours * r->parts;
}

static void read_item(void *v, size_t it)
{
	struct run *r = v;
	const struct conv_mat *t = r->t;
	int i = whose(r, &it, read_items);
	const int32_t *raw;
	size_t p;
	unsigned o, end;

	if (i < 0)
		return;
	raw = r->d->core[i].slot[0].ob->map;
	p = it % r->parts * r->step;
	o = (unsigned)(it / r->parts) * r->fours * 4;
	end = MIN(o + r->fours * 4, MIN(t->cn[i], t->s.n - t->c0[i]));
	if (r->check) {
		uint64_t t0 = gemm_now();

		if (check_sum(t, (unsigned)i, raw, o, end, p, MIN(p + r->step, r->u.px)))
			__atomic_fetch_add(&r->check_ns, gemm_now() - t0, __ATOMIC_RELAXED);
	}
	for (; o < end; o += 4)
		four(&r->u, t->c0[i] + o, raw + r->u.px * o + p * 4, p, MIN(p + r->step, r->u.px));
}

static size_t count(const struct run *r, size_t (*items)(const struct run *, unsigned))
{
	size_t n = 0;

	for (unsigned i = 0; i < r->d->cores; i++)
		n += items(r, i);
	return n;
}

int conv_run(struct gemm_dev *d, const struct conv_mat *t, const uint8_t *a, uint8_t flip, int8_t pad,
	     const struct conv_cells *x, void *y, struct conv_check *check, const struct gemm_par *par)
{
	const struct conv_shape *s = &t->s;
	uint64_t now = gemm_now();
	int32_t *win = NULL;
	struct run r;

	if (d->dead)
		return -1;
	if (x->zb) {
		win = windows(s, t->oh, t->ow, a, flip, pad);
		if (!win)
			return -1;
	}
	if (conv_moved(s, d->cores) < PAR_BYTES)
		par = NULL;
	memset(&r, 0, sizeof(r));
	r.d = d;
	r.t = t;
	r.a = a;
	r.flip = flip;
	r.pad = pad;
	r.u.x = x;
	r.u.win = win;
	r.u.n = s->n;
	r.u.px = (size_t)t->oh * t->ow;
	r.u.y = y;
	r.apx = (size_t)s->h * s->w;
	r.astep = ITEM_PX;
	r.aparts = UP(r.apx, r.astep) / r.astep;
	r.step = ITEM_PX;
	r.parts = UP(r.u.px, r.step) / r.step;
	r.fours = (unsigned)(ITEM_PX / MIN(r.u.px, ITEM_PX));
	for (unsigned i = 0; i < d->cores; i++) {
		struct slot *sl = &d->core[i].slot[0];

		if (!t->cn[i])
			continue;
		sl->ib = gemm_bo_class(d->core[i].dev, sl->in, conv_in_bytes(s) + MARGIN);
		sl->ob = gemm_bo_class(d->core[i].dev, sl->out, conv_out_bytes(s, t->cn[i]) + MARGIN);
		if (!sl->ib || !sl->ob || gemm_task_need(d->core[i].dev, sl, t->tasks[i], TASK_BYTES)) {
			free(win);
			return -1;      /* no room: the NPU itself is well */
		}
	}
	gemm_spread(par, pack_item, &r, count(&r, pack_items));
	gemm_lap(GEMM_PACK, &now);
	if (!r.bad)
		gemm_spread(par, start_core, &r, d->cores);
	gemm_lap(GEMM_SUBMIT, &now);
	/* every job that started is waited for, also after a failure */
	r.check = check && !r.bad;
	gemm_spread(par, beside_item, &r, (r.check ? t->check->nrow : 0) + (size_t)d->cores);
	gemm_lap(GEMM_WAIT, &now);
	if (check)
		check->wrong = 0;
	if (r.bad) {
		d->dead = 1;
	} else {
		if (check)
			memset(t->check->sum, 0, (size_t)t->check->nrow * t->ow * t->check->cores * sizeof(*t->check->sum));
		gemm_spread(par, read_item, &r, count(&r, read_items));
		if (check) {
			check->wrong = !check_same(t, d->cores);
			check->rows += t->check->nrow;
			check->ns += r.check_ns;
		}
		gemm_lap(GEMM_SUM, &now);
	}
	free(win);
	return r.bad || (check && check->wrong) ? -1 : 0;
}

/* ---- on the CPU ------------------------------------------------------------ */

/* as a matrix product: each output pixel's window is a row, each kernel a column */
struct cpu_run {
	const struct conv_shape *s;
	const int8_t *q;
	const uint8_t *a;
	uint8_t flip;
	int8_t pad;
	struct cells u;
	uint8_t *img;                   /* the image with its borders, h x w x c, int8 codes */
	size_t line;                    /* bytes of its rows */
	unsigned k, ow, rows;
	int bad;                        /* atomic: out of memory */
};

void conv_turn(const struct conv_shape *s, const int8_t *w, int8_t *q)
{
	size_t px = (size_t)s->kh * s->kw;

	for (unsigned o = 0; o < s->n; o++)
		for (unsigned i = 0; i < s->c; i++)
			for (size_t j = 0; j < px; j++)
				q[(o * px + j) * s->c + i] = *w++;
}

static void image_row(void *v, size_t y)
{
	const struct cpu_run *r = v;
	const struct conv_shape *s = r->s;
	uint8_t *d = r->img + y * r->line;

	memset(d, (uint8_t)r->pad, r->line);
	if (y < s->pt || y >= (size_t)s->pt + s->h)
		return;
	d += (size_t)s->pl * s->c;
	for (unsigned c = 0; c < s->c; c++) {
		const uint8_t *p = r->a + ((size_t)c * s->h + (y - s->pt)) * s->w;

		for (unsigned x = 0; x < s->w; x++)
			d[(size_t)x * s->c + c] = p[x] ^ r->flip;
	}
}

static void cpu_item(void *v, size_t it)
{
	struct cpu_run *r = v;
	const struct conv_shape *s = r->s;
	size_t p0 = it * r->rows, run = (size_t)s->kw * s->c;
	unsigned m = (unsigned)MIN(r->u.px - p0, r->rows), n = s->n, o, l, i;
	uint8_t *rows = malloc((size_t)m * r->k);
	int32_t *c = malloc((size_t)m * (n + 4) * sizeof(*c)), *t;

	if (!rows || !c) {
		__atomic_store_n(&r->bad, 1, __ATOMIC_RELAXED);
		goto out;
	}
	t = c + (size_t)m * n;
	for (i = 0; i < m; i++) {
		size_t y = (p0 + i) / r->ow * s->sy, x = (p0 + i) % r->ow * s->sx;

		for (unsigned j = 0; j < s->kh; j++)
			memcpy(rows + (size_t)i * r->k + j * run, r->img + (y + j) * r->line + x * s->c, run);
	}
	gemm_cpu(r->q, n, r->k, rows, 0, m, NULL, c, NULL);
	for (o = 0; o < n; o += 4) {
		for (i = 0; i < m; i++)
			for (l = 0; l < 4; l++)
				t[i * 4 + l] = o + l < n ? c[(size_t)i * n + o + l] : 0;
		four(&r->u, o, t, p0, p0 + m);
	}
out:
	free(rows);
	free(c);
}

int conv_layer_cpu(const struct conv_shape *s, const int8_t *q, const uint8_t *a, uint8_t flip, int8_t pad,
		   const struct conv_cells *x, void *y, const struct gemm_par *par)
{
	size_t hp = (size_t)s->h + s->pt + s->pb;
	unsigned oh, ow;
	int32_t *win = NULL;
	struct cpu_run r;

	if (!conv_ok(s, &oh, &ow))
		return -1;
	memset(&r, 0, sizeof(r));
	r.s = s;
	r.q = q;
	r.a = a;
	r.flip = flip;
	r.pad = pad;
	r.ow = ow;
	r.k = s->c * s->kh * s->kw;
	r.rows = MIN(WINDOW_BYTES / r.k + 1, 128u);
	r.line = ((size_t)s->w + s->pl + s->pr) * s->c;
	r.img = malloc(hp * r.line);
	if (x->zb)
		win = windows(s, oh, ow, a, flip, pad);
	r.u.x = x;
	r.u.win = win;
	r.u.n = s->n;
	r.u.px = (size_t)oh * ow;
	r.u.y = y;
	if (!r.img || (x->zb && !win)) {
		r.bad = 1;
	} else {
		gemm_spread(par, image_row, &r, hp);
		gemm_spread(par, cpu_item, &r, UP(r.u.px, r.rows) / r.rows);
	}
	free(win);
	free(r.img);
	return r.bad ? -1 : 0;
}
