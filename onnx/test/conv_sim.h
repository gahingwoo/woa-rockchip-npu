/*
 * conv_sim.h - what npu_conv.c's register stream means, for tests without an
 * RK3588: sizes, strides and addresses from the registers alone
 *
 * It says that the program is what npu_conv.c means by it, not that the chip
 * agrees: that was convtest --board's question.
 *
 * Copyright (c) 2026-2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CONV_SIM_H
#define CONV_SIM_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct conv_sim {
	unsigned iw, ih, c, kw, kh, nk, sx, sy, pl, pt, ow, oh;
	size_t line, surf, dsurf, drow;         /* bytes: the input's rows and surfaces, the output's */
	int8_t pad;
	uint32_t in, wt, out;                   /* addresses, and the bytes from there on */
	size_t in_len, wt_len, out_len;
};

static inline uint32_t conv_sim_reg(const uint64_t *w, size_t n, unsigned r, int *missing)
{
	while (n--)
		if ((w[n] & 0xffff) == r && w[n] >> 48)
			return (uint32_t)(w[n] >> 16);
	*missing = 1;
	return 0;
}

/* 1, or 0 and why this is no program of npu_conv.c's */
static inline int conv_sim_read(const uint64_t *w, size_t n, struct conv_sim *s, const char **why)
{
#define R(r) conv_sim_reg(w, n, r, &missing)
	int missing = 0;
	uint32_t s0 = R(0x1020), s1 = R(0x1024), ws = R(0x1038), st = R(0x1014), pc = R(0x1068), con0 = R(0x1040);
	uint32_t d0 = R(0x3014);
	int32_t con2 = (int32_t)(R(0x1080) << 4) >> 4;
	size_t one;

	memset(s, 0, sizeof(*s));
	s->in = R(0x1070); s->wt = R(0x1110); s->out = R(0x4020);
	s->iw = s0 >> 16; s->ih = s0 & 0xffff; s->c = s1 & 0xffff;
	s->kw = ws >> 24; s->kh = ws >> 16 & 31; s->nk = ws & 0x3fff;
	s->sx = st & 7; s->sy = st >> 3 & 7; s->pl = pc >> 4 & 15; s->pt = pc & 15;
	s->ow = (d0 & 0xffff) + 1; s->oh = (d0 >> 16) + 1;
	s->line = (size_t)R(0x107c) * 4;
	s->surf = (size_t)(con2 + (int32_t)R(0x107c)) * 16;
	s->dsurf = (size_t)(R(0x4024) >> 4) * 16;
	s->drow = (size_t)s->ow * 16;
	s->pad = (int8_t)R(0x1184);
	one = (size_t)s->kw * s->kh * s->c;
	*why = NULL;
	if (!s->c || !s->nk || (s1 >> 16) + 1 != s->c || s->c % 32 || s->nk % 32)
		*why = "channels or kernels are not in groups of 32";
	else if (R(0x1034) != one || R(0x1030) != one * s->nk)
		*why = "the sizes of the weights do not agree";
	else if (R(0x1028) != s->ow || R(0x102c) != s->ow * s->oh || R(0x4030) != s->ow - 1 || R(0x4034) != s->oh - 1 ||
		 R(0x405c) != d0 || R(0x500c) != s->ow - 1 || R(0x5010) != s->oh - 1)
		*why = "the sizes of the output do not agree";
	else if (R(0x3018) != s->nk - 1 || R(0x403c) != ((s->nk - 1) << 16 | (s->nk - 1)) || R(0x4058) != s->nk - 1)
		*why = "the channels of the output do not agree";
	else if ((con0 & 15) + (con0 >> 4 & 15) != 12 ||
		 (size_t)s->iw * s->ih * s->c + 32768 > (size_t)(con0 & 15) * 32768 ||
		 one * s->nk > (size_t)((con0 >> 4 & 15) - 1) * 32768)
		*why = "the NPU's buffer does not hold it";
	else if (s->line != (size_t)s->iw * 16 || (size_t)(R(0x40c0) >> 4) * 2 != s->dsurf)
		*why = "a stride is wrong";
	else if ((s->oh - 1) * s->sy + s->kh > s->ih + s->pt + 15 || (s->ow - 1) * s->sx + s->kw > s->iw + s->pl + 15)
		*why = "the output is larger than the input gives";
	if (missing)
		*why = "a register is not written";
	s->in_len = s->surf * (s->c / 16 - 1) + s->line * s->ih;
	s->wt_len = one * s->nk;
	s->out_len = s->dsurf * (s->nk / 4 - 1) + s->drow * s->oh;
	return !*why;
#undef R
}

/* in, wt and out: what lies at the three addresses. 0: out of memory */
static inline int conv_sim_run(const struct conv_sim *s, const uint8_t *in, const uint8_t *wt, uint8_t *out)
{
	/* the image with the borders it may read, 32 channels of a pixel together as the weights have them */
	size_t hp = (size_t)s->ih + s->pt + 15, wp = (size_t)s->iw + s->pl + 15;
	int8_t *img = malloc(hp * wp * s->c);

	if (!img)
		return 0;
	memset(img, s->pad, hp * wp * s->c);
	for (unsigned g = 0; g < s->c / 16; g++)
		for (unsigned y = 0; y < s->ih; y++)
			for (unsigned x = 0; x < s->iw; x++)
				memcpy(img + ((g / 2 * hp + s->pt + y) * wp + s->pl + x) * 32 + g % 2 * 16,
				       in + s->surf * g + s->line * y + (size_t)x * 16, 16);
	for (unsigned o = 0; o < s->nk; o++)
		for (unsigned y = 0; y < s->oh; y++)
			for (unsigned x = 0; x < s->ow; x++) {
				int32_t v = 0;

				for (unsigned g = 0; g < s->c / 32; g++)
					for (unsigned a = 0; a < s->kh; a++)
						for (unsigned b = 0; b < s->kw; b++) {
							const int8_t *p = img + ((g * hp + y * s->sy + a) * wp + x * s->sx + b) * 32;
							const int8_t *q = (const int8_t *)wt +
								((((size_t)(o / 32) * (s->c / 32) + g) * s->kh + a) * s->kw + b) * 1024 + o % 32 * 32;

							for (unsigned i = 0; i < 32; i++)
								v += p[i] * q[i];
						}
				memcpy(out + s->dsurf * (o / 4) + s->drow * y + (size_t)x * 16 + o % 4 * 4, &v, 4);
			}
	free(img);
	return 1;
}

#endif
