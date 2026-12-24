/*
 * requant.h - QLinearMatMul's last step for rknpu_ep: int32 sums to 8-bit codes
 *
 * As ONNX Runtime's CPU provider does it (v1.32.0, QLinearMatMul calling
 * MlasRequantizeOutput in core/mlas/lib/quantize.cpp), in float32:
 *
 *   scale = (a_scale * b_scale) / y_scale
 *   f     = float(sum) * scale
 *   f     = min(max(f, lowest - zero), highest - zero)
 *   y     = round to nearest, ties to even (f) + zero
 *
 * Every step is one IEEE operation in the default rounding mode, so the codes
 * are the CPU provider's as long as this file is not built with -ffast-math.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef REQUANT_H
#define REQUANT_H

#include <cmath>
#include <cstddef>
#include <cstdint>

struct Requant {
	bool on = false;                // false: the node gives its int32 sums
	bool y_unsigned = false;
	float scale = 0;
	int32_t zero = 0;               // y's zero point, as the model has it
};

inline bool requant_set(Requant &q, float a_scale, float b_scale, float y_scale, int32_t zero, bool y_unsigned)
{
	volatile float ab = a_scale * b_scale;   // float32, never a wider product

	q.scale = ab / y_scale;
	q.zero = zero;
	q.y_unsigned = y_unsigned;
	q.on = std::isfinite(q.scale);
	return q.on;
}

inline void requant_run(const Requant &q, const int32_t *sum, size_t count, void *out)
{
	const float lo = static_cast<float>((q.y_unsigned ? 0 : -128) - q.zero);
	const float hi = static_cast<float>((q.y_unsigned ? 255 : 127) - q.zero);
	uint8_t *y = static_cast<uint8_t *>(out);

	for (size_t i = 0; i < count; i++) {
		float f = static_cast<float>(sum[i]) * q.scale;

		f = f < lo ? lo : f;
		f = f > hi ? hi : f;
		y[i] = static_cast<uint8_t>(static_cast<int32_t>(std::nearbyintf(f)) + q.zero);
	}
}

#endif
