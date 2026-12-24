/*
 * conv1x1.h - ConvInteger with a 1 x 1 kernel as the matrix product it is
 *
 * Part of rknpu_ep.cpp, which includes it inside its namespace. X is NCHW and
 * W is M x C x 1 x 1; with stride 1, no padding, dilation 1 and group 1
 *
 *   Y[n, m, h, w] = sum over c of (X[n, c, h, w] - zx) * (W[m, c] - zw[m])
 *
 * so A is X as N*H*W rows of C, B is W (already M rows of C, as npu_gemm
 * wants them), and the int32 result goes back to NCHW.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

// an attribute's integers; false if it is not there
bool conv_ints(const OrtApi *api, const OrtNode *on, const char *name, std::vector<int64_t> &v)
{
	const OrtOpAttr *at = nullptr;
	size_t bytes = 0;

	v.assign(8, 0);
	if (!ok(api, api->Node_GetAttributeByName(on, name, &at)) || !at)
		return false;
	if (!ok(api, api->ReadOpAttr(at, ORT_OP_ATTR_INTS, v.data(), v.size() * sizeof(int64_t), &bytes)) &&
	    !ok(api, api->ReadOpAttr(at, ORT_OP_ATTR_INT, v.data(), sizeof(int64_t), &bytes))) {
		v.assign(1, -1);                // there, and not read: no value passes
		return true;
	}
	v.resize(bytes / sizeof(int64_t));
	return true;
}

bool conv_all(const OrtApi *api, const OrtNode *on, const char *name, int64_t want)
{
	std::vector<int64_t> v;

	if (!conv_ints(api, on, name, v))
		return true;                    // the default
	for (int64_t x : v)
		if (x != want)
			return false;
	return true;
}

// read_node for ConvInteger; in holds count inputs
bool conv_read(const OrtApi *api, const OrtNode *on, const OrtValueInfo *const *in, size_t count, Node &r)
{
	const OrtOpAttr *at = nullptr;
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	bool u;

	if (ok(api, api->Node_GetAttributeByName(on, "auto_pad", &at)) && at) {
		char s[16] = {};
		size_t len = 0;

		if (!ok(api, api->ReadOpAttr(at, ORT_OP_ATTR_STRING, s, sizeof(s) - 1, &len)) ||
		    (std::strcmp(s, "NOTSET") && std::strcmp(s, "VALID")))
			return false;
	}
	if (!conv_all(api, on, "kernel_shape", 1) || !conv_all(api, on, "strides", 1) ||
	    !conv_all(api, on, "dilations", 1) || !conv_all(api, on, "pads", 0) || !conv_all(api, on, "group", 1))
		return false;

	// W: a constant M x C x 1 x 1
	if (!constant(api, in[1]) || !shape_of(api, in[1], t, d) || !int8_type(t, r.b_unsigned) ||
	    d.size() != 4 || d[2] != 1 || d[3] != 1 || d[0] < 1 || d[1] < 1 || d[1] > 65536 || d[0] > 1 << 24)
		return false;
	r.b = in[1];
	r.n = static_cast<unsigned>(d[0]);
	r.k = static_cast<unsigned>(d[1]);

	// X: N x C x H x W
	if (!shape_of(api, in[0], t, d) || !int8_type(t, r.a_unsigned) || d.size() != 4 ||
	    (d[1] >= 0 && d[1] != static_cast<int64_t>(r.k)) || !name_of(api, in[0], r.a))
		return false;
	r.rows = 1;
	for (size_t i = 0; i < 4; i += i ? 1 : 2)
		r.rows = r.rows < 0 || d[i] < 0 || d[i] > 1 << 24 || r.rows > 1 << 24 ? -1 : r.rows * d[i];

	// X's zero point: one value, constant or not
	r.za_const = r.a_unsigned ? -128 : 0;
	if (count > 2 && in[2]) {
		if (!shape_of(api, in[2], t, d) || !int8_type(t, u) || u != r.a_unsigned ||
		    d.size() > 1 || (d.size() == 1 && d[0] != 1))
			return false;
		if (constant(api, in[2])) {
			const void *p = constant_data(api, in[2]);

			if (!p)
				return false;
			r.za_const = view(p, 0, u);
		} else if (!name_of(api, in[2], r.za)) {
			return false;
		}
	}

	// W's: constant, one or one an output channel
	r.zb.assign(r.n, r.b_unsigned ? -128 : 0);
	if (count > 3 && in[3]) {
		const void *p;
		size_t have;

		if (!constant(api, in[3]) || !shape_of(api, in[3], t, d) || !int8_type(t, u) ||
		    u != r.b_unsigned || d.size() > 1)
			return false;
		have = d.empty() ? 1 : static_cast<size_t>(d[0]);
		if (have != 1 && have != r.n)
			return false;
		p = constant_data(api, in[3]);
		if (!p)
			return false;
		for (size_t i = 0; i < r.n; i++)
			r.zb[i] = view(p, have == 1 ? 0 : i, u);
	}
	r.conv = true;
	return true;
}

// k_compute for ConvInteger
OrtStatus *conv_compute(Kernel *k, OrtKernelContext *ctx)
{
	const OrtApi *api = k->ep->api;
	const Node &r = k->node;
	const OrtValue *av = nullptr;
	OrtTensorTypeAndShapeInfo *si = nullptr;
	const void *data = nullptr;
	int64_t dims[4];
	size_t rank = 0;
	int32_t za = r.za_const;
	OrtValue *yv = nullptr;
	void *out = nullptr;

	if (OrtStatus *st = api->KernelContext_GetInput(ctx, k->a_at, &av))
		return st;
	if (!av)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: ConvInteger without X");
	if (OrtStatus *st = api->GetTensorTypeAndShape(av, &si))
		return st;
	std::unique_ptr<OrtTensorTypeAndShapeInfo, void (*)(OrtTensorTypeAndShapeInfo *)>
		owned(si, api->ReleaseTensorTypeAndShapeInfo);
	if (OrtStatus *st = api->GetDimensionsCount(si, &rank))
		return st;
	if (rank != 4)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: ConvInteger's X is not NCHW");
	if (OrtStatus *st = api->GetDimensions(si, dims, 4))
		return st;
	if (dims[1] != static_cast<int64_t>(r.k))
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: ConvInteger's X does not match W");
	const size_t batch = static_cast<size_t>(dims[0]), hw = static_cast<size_t>(dims[2] * dims[3]);
	const size_t m = batch * hw;
	dims[1] = r.n;
	if (OrtStatus *st = api->KernelContext_GetOutput(ctx, 0, dims, 4, &yv))
		return st;
	if (!m)
		return nullptr;
	if (OrtStatus *st = api->GetTensorData(av, &data))
		return st;
	if (OrtStatus *st = api->GetTensorMutableData(yv, &out))
		return st;
	if (!r.za.empty()) {
		const OrtValue *zv = nullptr;
		const void *p = nullptr;

		if (OrtStatus *st = api->KernelContext_GetInput(ctx, k->za_at, &zv))
			return st;
		if (!zv)
			return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: ConvInteger without its zero point");
		if (OrtStatus *st = api->GetTensorData(zv, &p))
			return st;
		za = view(p, 0, r.a_unsigned);
	}

	// the zero points, as in k_compute
	std::vector<uint32_t> col;
	if (za) {
		col.resize(r.n);
		for (unsigned o = 0; o < r.n; o++)
			col[o] = static_cast<uint32_t>(za) * (r.k * static_cast<uint32_t>(r.zb[o]) -
							      static_cast<uint32_t>(k->colsum[o]));
	}
	const gemm_zero zero = { za ? col.data() : nullptr, k->zb ? r.zb.data() : nullptr };
	const Threads par(api, ctx);

	// NCHW to rows of C, the product, rows of M back to NCHW
	const uint8_t *x = static_cast<const uint8_t *>(data);
	int32_t *y = static_cast<int32_t *>(out);
	std::vector<uint8_t> a(m * r.k);
	std::vector<int32_t> c(m * r.n);

	for (size_t b = 0; b < batch; b++)
		for (size_t ch = 0; ch < r.k; ch++) {
			const uint8_t *src = x + (b * r.k + ch) * hw;
			uint8_t *dst = a.data() + b * hw * r.k + ch;

			for (size_t p = 0; p < hw; p++)
				dst[p * r.k] = src[p];
		}
	product(k, a.data(), r.a_unsigned ? 0x80 : 0, m, zero, par, c.data());
	for (size_t b = 0; b < batch; b++)
		for (size_t o = 0; o < r.n; o++) {
			const int32_t *src = c.data() + b * hw * r.n + o;
			int32_t *dst = y + (b * r.n + o) * hw;

			for (size_t p = 0; p < hw; p++)
				dst[p] = src[p * r.n];
		}
	return nullptr;
}
