/*
 * rknpu_ep.cpp - an ONNX Runtime plugin execution provider for the RK3588 NPU
 *
 * It takes MatMulInteger, and the convolutions ConvInteger, QLinearConv and
 * DequantizeLinear-Conv-QuantizeLinear, each with constant weights, and leaves
 * the rest to ONNX Runtime's CPU provider. The NPU's sums are int32 and exact,
 * so every answer can be held to the CPU's bit for bit:
 *
 *   Y = sum (A - za) * (B - zb)
 *     = sum a' b' - zb' * rowsum(a') - za' * colsum(b') + K za' zb'
 *
 * with a' and b' the int8 view of A and B (a uint8 value and its zero point
 * both less 128). Only sum a' b' runs on the NPU; npu_gemm.c adds the rest
 * where it reads the NPU's output, on ONNX Runtime's own threads, and
 * conv_layer.c does the same for a convolution, rounding included. A job that
 * fails or a result that is wrong turns the NPU off and the CPU computes the
 * node, this time and from then on.
 *
 * Built against the ONNX Runtime 1.23 API, the first with plugin providers,
 * so that newer runtimes load it too. docs/dev/onnx.md is the manual.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "onnxruntime_c_api.h"
#include "conv_layer.h"
#include "npu_gemm.h"

#ifdef _WIN32
#define EP_EXPORT extern "C" __declspec(dllexport)
#else
#define EP_EXPORT extern "C" __attribute__((visibility("default")))
#endif

#ifndef EP_VERSION
#define EP_VERSION "0.1.0"
#endif

namespace {

const char kName[] = "CharsiuExecutionProvider";
const char kPrefix[] = "ep.charsiuexecutionprovider.";  // ORT's prefix for this provider's options

// for the tests and the curious: CharsiuEpGetStats()
enum { S_NODES, S_NPU, S_SMALL, S_FALLBACK, S_CHECKED, S_WRONG, S_COUNT };
std::atomic<uint64_t> g_stats[S_COUNT];
conv_check g_rows;                      // what conv_run() checked and how long it took; under g_npu.lock

struct Factory : OrtEpFactory {
	const OrtApi *api;
	const OrtLogger *log;
};

// The NPU of this process, shared by its sessions: one device, one lock.
struct Npu {
	std::mutex lock;
	gemm_dev *dev;
	unsigned users;
} g_npu;

struct Options {
	unsigned cores = 3;
	/*
	 * Which products go to the NPU. On a TaishanPi 4M (2026-12-23) the size of
	 * the weights decided, not the multiply-adds: ONNX Runtime's CPU provider
	 * won at every row count up to 1024 x 1024 weights, which stay in the
	 * CPU's caches, and lost from 1 row on at 2048 x 2048 and 1024 x 8192,
	 * which do not. Nothing between 1 M and 4 M was measured.
	 */
	uint64_t min_weights = 4u << 20;
	uint64_t min_macs = 0;
	/*
	 * Which convolutions: measured through this provider on the same board
	 * (2027-01-02; docs/dev/onnx.md has the numbers). On one CPU thread and with
	 * the check of every run the NPU won with 57.8 M multiply-adds and more, if
	 * they were 96 and more for each byte the CPU packs or reads; not with 37 a
	 * byte. At 29 M the two CPU times there are do not agree on who won.
	 */
	uint64_t min_conv_macs = 57500000;
	uint64_t conv_per_byte = 64;
	/*
	 * Pack, check and read a convolution on the calling thread alone. Shared
	 * out, each step waits for its slowest thread, and one that Windows has
	 * taken off its CPU holds up the rest.
	 */
	bool conv_one_thread = true;
	/*
	 * 0 off, 1 a node's first NPU run, 2 every run; 3 as 1, and on a
	 * convolution's every run the first rows of each task (conv_layer.h)
	 */
	int verify = 3;

	bool whole(bool checked) const
	{
		return verify == 2 || (verify && !checked);
	}
};

struct Ep : OrtEp {
	const OrtApi *api;
	const OrtLogger *log;
	Options opt;
	bool npu = false;

	// with an unknown row count (-1), one full NPU job's worth of rows
	bool worth(uint64_t n, uint64_t k, int64_t rows) const
	{
		return n * k >= opt.min_weights &&
		       (rows < 0 ? 128 : static_cast<uint64_t>(rows)) * n * k >= opt.min_macs;
	}

	// one image
	bool worth(const conv_shape &s, unsigned oh, unsigned ow) const
	{
		uint64_t macs = static_cast<uint64_t>(s.n) * oh * ow * s.c * s.kh * s.kw;

		return macs >= opt.min_conv_macs && macs >= opt.conv_per_byte * conv_moved(&s, opt.cores);
	}
};

// what GetCapability and Compile read from one MatMulInteger node
struct Node {
	std::string a, za;              // names; za empty: none, or a constant
	bool a_unsigned = false;
	int32_t za_const = 0;           // in the int8 view
	const OrtValueInfo *b = nullptr;
	bool b_unsigned = false;
	unsigned n = 0, k = 0;
	int64_t rows = -1;              // -1: not known before the run
	std::vector<int32_t> zb;        // n of them, in the int8 view
};

// what this provider computes in place of one node, or of a QDQ group
struct Fused : OrtNodeComputeInfo {
	Ep *ep;
	std::atomic<bool> checked{false};

	virtual ~Fused() = default;
	// the NPU's copy of the weights; under g_npu.lock
	virtual void drop() = 0;
};

struct Kernel : Fused {
	Node node;
	size_t a_at = 0, za_at = 0;     // the fused node's inputs
	std::vector<int8_t> q;          // n rows of k: the CPU's copy
	std::vector<int32_t> colsum;    // of q's rows
	bool zb = false;                // node.zb has a value that is not 0
	gemm_mat *mat = nullptr;        // under g_npu.lock

	void drop() override
	{
		gemm_unpack(g_npu.dev, mat);
	}
};

// what GetCapability and Compile read from one convolution
struct ConvNode {
	std::vector<const OrtNode *> nodes;     // one, or a QDQ group: the DequantizeLinears, Conv, QuantizeLinear
	conv_shape s = {};
	unsigned oh = 0, ow = 0;
	std::string x, zx;              // names; zx empty: none, or a constant
	bool x_unsigned = false;
	int32_t zx_const = 0;           // in the int8 view
	const OrtValueInfo *w = nullptr, *bias = nullptr;
	bool w_unsigned = false;
	std::vector<int32_t> zw;        // n of them, in the int8 view
	bool quantised = false;         // 8 bits out; else int32, ConvInteger's
	std::vector<float> scale;       // n of them: x's * w's / y's
	int32_t zy = 0;
	bool y_unsigned = false;
};

struct ConvKernel : Fused {
	ConvNode node;
	size_t x_at = 0, zx_at = 0;     // the fused node's inputs
	std::vector<int8_t> q;          // the CPU's copy: n, kh, kw, c
	std::vector<uint32_t> fixed;    // the bias, and the zero points' terms that x's does not change
	std::vector<uint32_t> per_zx;   // what each unit of x's zero point adds
	bool zw = false;                // node.zw has a value that is not 0
	conv_mat *mat = nullptr;        // under g_npu.lock

	void drop() override
	{
		conv_unpack(g_npu.dev, mat);
	}
};

void say(const OrtApi *api, const OrtLogger *log, OrtLoggingLevel level, const std::string &what)
{
	if (OrtStatus *st = api->Logger_LogMessage(log, level, ("charsiu: " + what).c_str(),
						   ORT_FILE, __LINE__, "rknpu_ep"))
		api->ReleaseStatus(st);
}

bool ok(const OrtApi *api, OrtStatus *st)
{
	if (!st)
		return true;
	api->ReleaseStatus(st);
	return false;
}

// ---- reading the graph ------------------------------------------------------

bool shape_of(const OrtApi *api, const OrtValueInfo *v, ONNXTensorElementDataType &type,
	      std::vector<int64_t> &dims)
{
	const OrtTypeInfo *ti = nullptr;
	const OrtTensorTypeAndShapeInfo *si = nullptr;
	size_t rank = 0;

	if (!v || !ok(api, api->GetValueInfoTypeInfo(v, &ti)) || !ti ||
	    !ok(api, api->CastTypeInfoToTensorInfo(ti, &si)) || !si ||
	    !ok(api, api->GetTensorElementType(si, &type)) ||
	    !ok(api, api->GetDimensionsCount(si, &rank)))
		return false;
	dims.resize(rank);
	return !rank || ok(api, api->GetDimensions(si, dims.data(), rank));
}

bool constant(const OrtApi *api, const OrtValueInfo *v)
{
	bool c = false;

	return v && ok(api, api->ValueInfo_IsConstantInitializer(v, &c)) && c;
}

bool int8_type(ONNXTensorElementDataType t, bool &is_unsigned)
{
	is_unsigned = t == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8;
	return is_unsigned || t == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8;
}

int8_t view(const void *p, size_t i, bool is_unsigned)
{
	return static_cast<int8_t>(static_cast<const uint8_t *>(p)[i] ^ (is_unsigned ? 0x80 : 0));
}

const void *constant_data(const OrtApi *api, const OrtValueInfo *v)
{
	const OrtValue *val = nullptr;
	const void *data = nullptr;

	if (!ok(api, api->ValueInfo_GetInitializerValue(v, &val)) || !val ||
	    !ok(api, api->GetTensorData(val, &data)))
		return nullptr;
	return data;
}

bool name_of(const OrtApi *api, const OrtValueInfo *v, std::string &out)
{
	const char *s = nullptr;

	if (!ok(api, api->GetValueInfoName(v, &s)) || !s)
		return false;
	out = s;
	return true;
}

// true if this provider computes the node; false leaves it to the CPU provider
bool read_node(const OrtApi *api, const OrtNode *on, Node &r)
{
	const char *op = nullptr, *domain = nullptr;
	const OrtValueInfo *in[4] = {};
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	size_t count = 0;
	bool u;

	if (!ok(api, api->Node_GetOperatorType(on, &op)) || !op || std::strcmp(op, "MatMulInteger") ||
	    !ok(api, api->Node_GetDomain(on, &domain)) ||
	    (domain && *domain && std::strcmp(domain, "ai.onnx")))
		return false;
	if (!ok(api, api->Node_GetNumInputs(on, &count)) || count < 2 || count > 4 ||
	    !ok(api, api->Node_GetInputs(on, in, count)))
		return false;

	// B: a constant K x N matrix
	if (!constant(api, in[1]) || !shape_of(api, in[1], t, d) || !int8_type(t, r.b_unsigned) ||
	    d.size() != 2 || d[0] < 1 || d[1] < 1 || d[0] > 65536 || d[1] > 1 << 24)
		return false;
	r.b = in[1];
	r.k = static_cast<unsigned>(d[0]);
	r.n = static_cast<unsigned>(d[1]);

	// A: [..., M, K]
	if (constant(api, in[0]) || !shape_of(api, in[0], t, d) || !int8_type(t, r.a_unsigned) || d.size() < 2 ||
	    (d.back() >= 0 && d.back() != static_cast<int64_t>(r.k)) ||
	    !name_of(api, in[0], r.a))
		return false;
	r.rows = 1;
	for (size_t i = 0; i + 1 < d.size(); i++)
		r.rows = r.rows < 0 || d[i] < 0 || d[i] > 1 << 24 || r.rows > 1 << 24 ? -1 : r.rows * d[i];

	// A's zero point: one value, constant or not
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

	// B's: constant, one or one a column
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
	return true;
}

// ---- reading a convolution ---------------------------------------------------

bool is_op(const OrtApi *api, const OrtNode *on, const char *op, bool contrib = false)
{
	const char *s = nullptr, *domain = nullptr;

	return ok(api, api->Node_GetOperatorType(on, &s)) && s && !std::strcmp(s, op) &&
	       ok(api, api->Node_GetDomain(on, &domain)) &&
	       (!domain || !*domain || !std::strcmp(domain, "ai.onnx") ||
		(contrib && !std::strcmp(domain, "com.microsoft")));
}

// the node's inputs, nullptr for those left out up to `least`
bool inputs_of(const OrtApi *api, const OrtNode *on, size_t least, std::vector<const OrtValueInfo *> &in)
{
	size_t n = 0;

	if (!ok(api, api->Node_GetNumInputs(on, &n)))
		return false;
	in.assign(n, nullptr);
	if (n && !ok(api, api->Node_GetInputs(on, in.data(), n)))
		return false;
	if (n < least)
		in.resize(least, nullptr);
	return true;
}

// an attribute, or nullptr if the node does not have it
const OrtOpAttr *attribute(const OrtApi *api, const OrtNode *on, const char *name)
{
	const OrtOpAttr *a = nullptr;

	return ok(api, api->Node_GetAttributeByName(on, name, &a)) ? a : nullptr;
}

bool ints(const OrtApi *api, const OrtNode *on, const char *name, std::vector<int64_t> &v)
{
	const OrtOpAttr *a = attribute(api, on, name);
	int64_t b[8];
	size_t got = 0;

	if (!a)
		return true;
	if (!ok(api, api->ReadOpAttr(a, ORT_OP_ATTR_INTS, b, sizeof(b), &got)))
		return false;
	got /= sizeof(int64_t);
	v.assign(b, b + got);
	return true;
}

bool integer(const OrtApi *api, const OrtNode *on, const char *name, int64_t &v)
{
	const OrtOpAttr *a = attribute(api, on, name);
	size_t got = 0;

	return !a || ok(api, api->ReadOpAttr(a, ORT_OP_ATTR_INT, &v, sizeof(v), &got));
}

bool text(const OrtApi *api, const OrtNode *on, const char *name, std::string &v)
{
	const OrtOpAttr *a = attribute(api, on, name);
	char b[32] = "";
	size_t got = 0;

	if (!a)
		return true;
	if (!ok(api, api->ReadOpAttr(a, ORT_OP_ATTR_STRING, b, sizeof(b) - 1, &got)))
		return false;
	v.assign(b, got < sizeof(b) ? got : 0);
	v.resize(std::strlen(v.c_str()));
	return true;
}

// a constant scalar or a list of n: its data, and how many
const void *constants(const OrtApi *api, const OrtValueInfo *v, size_t n, ONNXTensorElementDataType &t, size_t &have)
{
	std::vector<int64_t> d;

	if (!constant(api, v) || !shape_of(api, v, t, d) || d.size() > 1)
		return nullptr;
	have = d.empty() ? 1 : static_cast<size_t>(d[0]);
	return have == 1 || have == n ? constant_data(api, v) : nullptr;
}

// constant positive scales, one or n
bool scales(const OrtApi *api, const OrtValueInfo *v, size_t n, std::vector<float> &out)
{
	ONNXTensorElementDataType t;
	size_t have;
	const float *p = static_cast<const float *>(constants(api, v, n, t, have));

	if (!p || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
		return false;
	out.assign(p, p + have);
	for (float f : out)
		if (!std::isfinite(f) || f <= 0)
			return false;
	return true;
}

// constant zero points, one or n, in the int8 view; none is 0 in the type itself
bool zeros(const OrtApi *api, const OrtValueInfo *v, size_t n, bool is_unsigned, std::vector<int32_t> &out)
{
	ONNXTensorElementDataType t;
	size_t have;
	bool u;

	out.assign(1, is_unsigned ? -128 : 0);
	if (!v)
		return true;
	const void *p = constants(api, v, n, t, have);
	if (!p || !int8_type(t, u) || u != is_unsigned)
		return false;
	out.resize(have);
	for (size_t i = 0; i < have; i++)
		out[i] = view(p, i, u);
	return true;
}

// the kernel's strides and borders into s, which has the sizes
bool geometry(const OrtApi *api, const OrtNode *on, conv_shape &s)
{
	std::vector<int64_t> dil, k, stride = { 1, 1 }, pad = { 0, 0, 0, 0 };
	std::string same = "NOTSET";
	int64_t group = 1;

	if (!ints(api, on, "dilations", dil) || !ints(api, on, "kernel_shape", k) || !ints(api, on, "strides", stride) ||
	    !ints(api, on, "pads", pad) || !integer(api, on, "group", group) || !text(api, on, "auto_pad", same))
		return false;
	for (int64_t d : dil)
		if (d != 1)
			return false;
	if (group != 1 || stride.size() != 2 || pad.size() != 4 || (!k.empty() && (k.size() != 2 || k[0] != s.kh || k[1] != s.kw)))
		return false;
	for (int64_t v : stride)
		if (v < 1 || v > 7)
			return false;
	if (same == "SAME_UPPER" || same == "SAME_LOWER") {
		const int64_t in[2] = { s.h, s.w }, kernel[2] = { s.kh, s.kw };

		for (int i = 0; i < 2; i++) {
			int64_t all = ((in[i] + stride[i] - 1) / stride[i] - 1) * stride[i] + kernel[i] - in[i];

			all = all < 0 ? 0 : all;
			pad[i] = same == "SAME_UPPER" ? all / 2 : all - all / 2;
			pad[i + 2] = all - pad[i];
		}
	} else if (same == "VALID") {
		pad.assign(4, 0);
	} else if (same != "NOTSET" && !same.empty()) {
		return false;
	}
	for (int64_t v : pad)
		if (v < 0 || v > 15)
			return false;
	s.sy = static_cast<unsigned>(stride[0]);
	s.sx = static_cast<unsigned>(stride[1]);
	s.pt = static_cast<unsigned>(pad[0]);
	s.pl = static_cast<unsigned>(pad[1]);
	s.pb = static_cast<unsigned>(pad[2]);
	s.pr = static_cast<unsigned>(pad[3]);
	return true;
}

// the DequantizeLinear that makes v and nothing but on's input, or nullptr
const OrtNode *dequantised(const OrtApi *api, const OrtValueInfo *v, std::vector<const OrtValueInfo *> &in)
{
	const OrtNode *dq = nullptr;
	size_t uses = 0;
	int64_t block = 0;
	bool out = true;

	if (!v || !ok(api, api->ValueInfo_GetValueProducer(v, &dq, nullptr)) || !dq ||
	    !is_op(api, dq, "DequantizeLinear", true) || !integer(api, dq, "block_size", block) || block ||
	    !ok(api, api->ValueInfo_GetValueNumConsumers(v, &uses)) || uses != 1 ||
	    !ok(api, api->ValueInfo_IsGraphOutput(v, &out)) || out || !inputs_of(api, dq, 3, in) || !in[0])
		return nullptr;
	return dq;
}

// one scale and zero point a kernel: the axis is the first
bool first_axis(const OrtApi *api, const OrtNode *dq, int64_t rank)
{
	int64_t axis = 1;

	return integer(api, dq, "axis", axis) && (axis == 0 || axis == -rank);
}

/*
 * What the three forms have in common, once their inputs are sorted out. sx,
 * sw and sy are nullptr for ConvInteger.
 */
bool read_conv(const OrtApi *api, const OrtNode *on, const OrtValueInfo *x, const OrtValueInfo *zx, const OrtValueInfo *w,
	       const OrtValueInfo *zw, const OrtValueInfo *bias, const OrtValueInfo *sx, const OrtValueInfo *sw,
	       const OrtValueInfo *sy, const OrtValueInfo *zy, ConvNode &r)
{
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	std::vector<int32_t> z;
	bool u;

	// W: constant, n x c x kh x kw
	if (!constant(api, w) || !shape_of(api, w, t, d) || !int8_type(t, r.w_unsigned) || d.size() != 4)
		return false;
	for (int64_t v : d)
		if (v < 1 || v > 1 << 20)
			return false;
	r.w = w;
	r.s.n = static_cast<unsigned>(d[0]);
	r.s.c = static_cast<unsigned>(d[1]);
	r.s.kh = static_cast<unsigned>(d[2]);
	r.s.kw = static_cast<unsigned>(d[3]);

	// X: [images, c, h, w], the last three known
	if (!x || constant(api, x) || !shape_of(api, x, t, d) || !int8_type(t, r.x_unsigned) || d.size() != 4 ||
	    d[1] != static_cast<int64_t>(r.s.c) || d[2] < 1 || d[2] > 1 << 20 || d[3] < 1 || d[3] > 1 << 20 ||
	    !name_of(api, x, r.x))
		return false;
	r.s.h = static_cast<unsigned>(d[2]);
	r.s.w = static_cast<unsigned>(d[3]);
	if (!geometry(api, on, r.s) || !conv_ok(&r.s, &r.oh, &r.ow))
		return false;

	if (!zx || constant(api, zx)) {
		if (!zeros(api, zx, 1, r.x_unsigned, z))
			return false;
		r.zx_const = z[0];
	} else if (!shape_of(api, zx, t, d) || !int8_type(t, u) || u != r.x_unsigned || d.size() > 1 ||
		   (d.size() == 1 && d[0] != 1) || !name_of(api, zx, r.zx)) {
		return false;
	}
	if (!zeros(api, zw, r.s.n, r.w_unsigned, r.zw))
		return false;
	r.zw.resize(r.s.n, r.zw[0]);

	if (bias) {
		if (!constant(api, bias) || !shape_of(api, bias, t, d) || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32 ||
		    d.size() != 1 || d[0] != static_cast<int64_t>(r.s.n))
			return false;
		r.bias = bias;
	}
	r.quantised = sx != nullptr;
	if (r.quantised) {
		std::vector<float> fx, fw, fy;

		if (!scales(api, sx, 1, fx) || !scales(api, sw, r.s.n, fw) || !scales(api, sy, 1, fy) ||
		    !zeros(api, zy, 1, r.y_unsigned, z))
			return false;
		r.zy = z[0] + (r.y_unsigned ? 128 : 0);
		r.scale.resize(r.s.n);
		// in floats and in this order, as ONNX Runtime has it
		for (unsigned i = 0; i < r.s.n; i++) {
			const float product = fx[0] * fw[fw.size() == 1 ? 0 : i];

			r.scale[i] = product / fy[0];
			if (!std::isfinite(r.scale[i]))
				return false;
		}
	}
	return true;
}

// Conv with its inputs dequantised and its output quantised, each for it alone
bool read_qdq(const OrtApi *api, const OrtNode *on, ConvNode &r)
{
	std::vector<const OrtValueInfo *> in, x, w, b, q;
	const OrtNode *dx, *dw, *db = nullptr, *qn = nullptr;
	const OrtValueInfo *y = nullptr, *out = nullptr, *bias = nullptr;
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	size_t uses = 0, n = 0;
	int64_t at = 0;
	bool is_out = true;

	if (!inputs_of(api, on, 3, in) || !(dx = dequantised(api, in[0], x)) || !(dw = dequantised(api, in[1], w)) ||
	    (in[2] && !(db = dequantised(api, in[2], b))))
		return false;
	if (!ok(api, api->Node_GetNumOutputs(on, &n)) || n != 1 || !ok(api, api->Node_GetOutputs(on, &y, 1)) || !y ||
	    !shape_of(api, y, t, d) || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
	    !ok(api, api->ValueInfo_GetValueNumConsumers(y, &uses)) || uses != 1 ||
	    !ok(api, api->ValueInfo_IsGraphOutput(y, &is_out)) || is_out ||
	    !ok(api, api->ValueInfo_GetValueConsumers(y, &qn, &at, 1)) || !qn || at != 0 ||
	    !is_op(api, qn, "QuantizeLinear", true) || !inputs_of(api, qn, 3, q) ||
	    !ok(api, api->Node_GetNumOutputs(qn, &n)) || n != 1 || !ok(api, api->Node_GetOutputs(qn, &out, 1)) || !out ||
	    !shape_of(api, out, t, d) || !int8_type(t, r.y_unsigned))
		return false;

	// one scale for x and y; w's may be one a kernel, and the bias then too
	if (!shape_of(api, w[1], t, d) || (!d.empty() && d[0] != 1 && !first_axis(api, dw, 4)))
		return false;
	if (db) {
		std::vector<float> fx, fw, fb;
		std::vector<int64_t> bd;
		size_t count, have;

		/*
		 * ONNX Runtime makes the group a QLinearConv, whose bias is in units of
		 * x's scale * w's. A bias in others is not taken.
		 */
		if (!shape_of(api, b[0], t, bd) || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32 || bd.size() != 1 || bd[0] < 1)
			return false;
		count = static_cast<size_t>(bd[0]);
		if (!scales(api, x[1], 1, fx) || !scales(api, w[1], count, fw) || !scales(api, b[1], count, fb) ||
		    (fb.size() > 1 && !first_axis(api, db, 1)))
			return false;
		for (size_t i = 0; i < count; i++) {
			const float unit = fx[0] * fw[fw.size() == 1 ? 0 : i], have_unit = fb[fb.size() == 1 ? 0 : i];

			if (std::fabs(unit - have_unit) > unit * 1e-5f)
				return false;
		}
		if (b[2]) {
			const int32_t *z = static_cast<const int32_t *>(constants(api, b[2], count, t, have));

			if (!z || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32)
				return false;
			for (size_t i = 0; i < have; i++)
				if (z[i])
					return false;
		}
		bias = b[0];
	}
	if (x[2] && !constant(api, x[2]))
		return false;
	if (!read_conv(api, on, x[0], x[2], w[0], w[2], bias, x[1], w[1], q[1], q[2], r))
		return false;
	// the types ONNX Runtime's CPU provider makes a QLinearConv of
	if (r.y_unsigned != r.x_unsigned || (!r.x_unsigned && r.w_unsigned))
		return false;
	r.nodes = { dx, dw };
	if (db)
		r.nodes.push_back(db);
	r.nodes.push_back(on);
	r.nodes.push_back(qn);
	return true;
}

// as read_node(), for the three forms of a convolution
bool read_node(const OrtApi *api, const OrtNode *on, ConvNode &r)
{
	std::vector<const OrtValueInfo *> in;

	if (is_op(api, on, "Conv"))
		return read_qdq(api, on, r);
	r.nodes = { on };
	if (is_op(api, on, "ConvInteger"))
		return inputs_of(api, on, 4, in) &&
		       read_conv(api, on, in[0], in[2], in[1], in[3], nullptr, nullptr, nullptr, nullptr, nullptr, r);
	if (is_op(api, on, "QLinearConv")) {
		const OrtValueInfo *y = nullptr;
		ONNXTensorElementDataType t;
		std::vector<int64_t> d;
		size_t n = 0;

		if (!inputs_of(api, on, 9, in) || !in[1] || !in[4] || !in[6] || (in[2] && !constant(api, in[2])) ||
		    !ok(api, api->Node_GetNumOutputs(on, &n)) || n != 1 || !ok(api, api->Node_GetOutputs(on, &y, 1)) ||
		    !y || !shape_of(api, y, t, d) || !int8_type(t, r.y_unsigned))
			return false;
		return read_conv(api, on, in[0], in[2], in[3], in[5], in[8], in[1], in[4], in[6], in[7], r);
	}
	return false;
}

bool graph_nodes(const OrtApi *api, const OrtGraph *g, std::vector<const OrtNode *> &nodes)
{
	size_t n = 0;

	if (!ok(api, api->Graph_GetNumNodes(g, &n)))
		return false;
	nodes.resize(n);
	return !n || ok(api, api->Graph_GetNodes(g, nodes.data(), n));
}

// ---- the provider -----------------------------------------------------------

const char *ORT_API_CALL ep_name(const OrtEp *) noexcept
{
	return kName;
}

OrtStatus *ORT_API_CALL ep_capability(OrtEp *self, const OrtGraph *graph, OrtEpGraphSupportInfo *info) noexcept
try {
	Ep *ep = static_cast<Ep *>(self);
	const OrtApi *api = ep->api;
	std::vector<const OrtNode *> nodes;

	if (!ep->npu || !graph_nodes(api, graph, nodes))
		return nullptr;
	for (const OrtNode *on : nodes) {
		OrtNodeFusionOptions fo = {};
		std::vector<const OrtNode *> group = { on };
		Node r;
		ConvNode c;

		if (read_node(api, on, r)) {
			if (!ep->worth(r.n, r.k, r.rows))
				continue;
		} else if (read_node(api, on, c)) {
			if (!ep->worth(c.s, c.oh, c.ow))
				continue;
			group = c.nodes;
		} else {
			continue;
		}
		fo.ort_version_supported = ORT_API_VERSION;
		fo.drop_constant_initializers = true;   // Compile copies the weights
		if (OrtStatus *st = api->GetEpApi()->EpGraphSupportInfo_AddNodesToFuse(info, group.data(), group.size(), &fo))
			return st;
	}
	return nullptr;
} catch (...) {
	return static_cast<Ep *>(self)->api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
}

OrtStatus *ORT_API_CALL k_create(OrtNodeComputeInfo *self, OrtNodeComputeContext *, void **state) noexcept
{
	*state = self;
	return nullptr;
}

void ORT_API_CALL k_release(OrtNodeComputeInfo *, void *) noexcept
{
}

// npu_gemm's threads: ONNX Runtime's, those of the running kernel
struct Threads : gemm_par {
	const OrtApi *api;
	const OrtKernelContext *kernel;

	Threads(const OrtApi *a, const OrtKernelContext *k) : api(a), kernel(k)
	{
		ctx = this;
		run = [](void *self, void (*fn)(void *, size_t), void *arg, size_t n) {
			Threads *t = static_cast<Threads *>(self);

			// it fails only before the first call
			if (!ok(t->api, t->api->KernelContext_ParallelFor(t->kernel, fn, n, 0, arg)))
				for (size_t i = 0; i < n; i++)
					fn(arg, i);
		};
	}
};

// the whole operator into c, on the NPU where that works
void product(Kernel *k, const uint8_t *a, uint8_t flip, size_t m, const gemm_zero &zero, const gemm_par &par,
	     int32_t *c)
{
	Ep *ep = k->ep;
	const Node &r = k->node;
	bool done = false, wrong = false;

	if (!ep->worth(r.n, r.k, static_cast<int64_t>(m)) || m > 1u << 24) {
		g_stats[S_SMALL]++;
	} else {
		std::lock_guard<std::mutex> hold(g_npu.lock);

		if (k->mat && !gemm_run(g_npu.dev, k->mat, a, flip, static_cast<unsigned>(m), &zero, c, &par)) {
			done = true;
			if (ep->opt.whole(k->checked)) {
				std::vector<int32_t> ref(m * r.n);

				gemm_cpu(k->q.data(), r.n, r.k, a, flip, m, &zero, ref.data(), &par);
				g_stats[S_CHECKED]++;
				k->checked = true;
				if (std::memcmp(ref.data(), c, ref.size() * sizeof(int32_t))) {
					gemm_kill(g_npu.dev);
					g_stats[S_WRONG]++;
					std::memcpy(c, ref.data(), ref.size() * sizeof(int32_t));
					wrong = true;
				}
			}
		} else {
			g_stats[S_FALLBACK]++;
		}
	}
	if (done && !wrong)
		g_stats[S_NPU]++;
	if (wrong)
		say(ep->api, ep->log, ORT_LOGGING_LEVEL_ERROR,
		    "the NPU gave a wrong result; it is off and the CPU's is used");
	if (!done)
		gemm_cpu(k->q.data(), r.n, r.k, a, flip, m, &zero, c, &par);
}

OrtStatus *ORT_API_CALL k_compute(OrtNodeComputeInfo *, void *state, OrtKernelContext *ctx) noexcept
try {
	Kernel *k = static_cast<Kernel *>(static_cast<OrtNodeComputeInfo *>(state));
	const OrtApi *api = k->ep->api;
	const Node &r = k->node;
	const OrtValue *av = nullptr;
	OrtTensorTypeAndShapeInfo *si = nullptr;
	const void *data = nullptr;
	std::vector<int64_t> dims;
	size_t rank = 0, m = 1;
	int32_t za = r.za_const;
	OrtValue *yv = nullptr;
	void *out = nullptr;

	if (OrtStatus *st = api->KernelContext_GetInput(ctx, k->a_at, &av))
		return st;
	if (!av)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: MatMulInteger without A");
	if (OrtStatus *st = api->GetTensorTypeAndShape(av, &si))
		return st;
	std::unique_ptr<OrtTensorTypeAndShapeInfo, void (*)(OrtTensorTypeAndShapeInfo *)>
		owned(si, api->ReleaseTensorTypeAndShapeInfo);
	if (OrtStatus *st = api->GetDimensionsCount(si, &rank))
		return st;
	dims.resize(rank);
	if (rank < 2)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: MatMulInteger's A has fewer than 2 dimensions");
	if (OrtStatus *st = api->GetDimensions(si, dims.data(), rank))
		return st;
	if (dims.back() != static_cast<int64_t>(r.k))
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: MatMulInteger's A does not match B");
	for (size_t i = 0; i + 1 < rank; i++)
		m *= static_cast<size_t>(dims[i]);
	dims.back() = r.n;
	if (OrtStatus *st = api->KernelContext_GetOutput(ctx, 0, dims.data(), rank, &yv))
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
			return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: MatMulInteger without its zero point");
		if (OrtStatus *st = api->GetTensorData(zv, &p))
			return st;
		za = view(p, 0, r.a_unsigned);
	}

	// the zero points; unsigned, so that it wraps where the CPU's sum would
	std::vector<uint32_t> col;
	if (za) {
		col.resize(r.n);
		for (unsigned o = 0; o < r.n; o++)
			col[o] = static_cast<uint32_t>(za) * (r.k * static_cast<uint32_t>(r.zb[o]) -
							      static_cast<uint32_t>(k->colsum[o]));
	}
	const gemm_zero zero = { za ? col.data() : nullptr, k->zb ? r.zb.data() : nullptr };
	const Threads par(api, ctx);

	product(k, static_cast<const uint8_t *>(data), r.a_unsigned ? 0x80 : 0, m, zero, par,
		static_cast<int32_t *>(out));
	return nullptr;
} catch (...) {
	return static_cast<Fused *>(static_cast<OrtNodeComputeInfo *>(state))->ep->api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
}

void ORT_API_CALL ep_release_infos(OrtEp *, OrtNodeComputeInfo **infos, size_t count) noexcept
{
	for (size_t i = 0; i < count; i++) {
		Fused *k = static_cast<Fused *>(infos[i]);

		if (k) {
			std::lock_guard<std::mutex> hold(g_npu.lock);

			k->drop();
		}
		delete k;
		infos[i] = nullptr;
	}
}

// where the fused node has the input `name`; true at once if there is none
bool input_at(const OrtApi *api, const OrtNode *fused, const std::string &name, size_t &at)
{
	std::vector<const OrtValueInfo *> in;
	std::string s;

	if (name.empty())
		return true;
	if (!inputs_of(api, fused, 0, in))
		return false;
	for (at = 0; at < in.size(); at++)
		if (in[at] && name_of(api, in[at], s) && s == name)
			return true;
	return false;
}

// one fused graph: the convolution GetCapability named, alone or in its QDQ group
bool build(Ep *ep, const std::vector<const OrtNode *> &nodes, const OrtNode *fused, ConvKernel *k)
{
	const OrtApi *api = ep->api;
	const void *w, *b = nullptr;
	bool found = false;

	for (const OrtNode *on : nodes) {
		ConvNode r;

		if (read_node(api, on, r) && r.nodes.size() == nodes.size()) {
			k->node = r;
			found = true;
			break;
		}
	}
	const ConvNode &r = k->node;
	const conv_shape &s = r.s;
	if (!found || !input_at(api, fused, r.x, k->x_at) || !input_at(api, fused, r.zx, k->zx_at))
		return false;
	w = constant_data(api, r.w);
	if (r.bias)
		b = constant_data(api, r.bias);
	if (!w || (r.bias && !b))
		return false;

	const size_t one = static_cast<size_t>(s.c) * s.kh * s.kw;
	std::vector<int8_t> codes(one * s.n);

	k->fixed.assign(s.n, 0);
	k->per_zx.assign(s.n, 0);
	for (unsigned o = 0; o < s.n; o++) {
		int32_t sum = 0;

		for (size_t i = 0; i < one; i++) {
			codes[o * one + i] = view(w, o * one + i, r.w_unsigned);
			sum += codes[o * one + i];
		}
		if (b)
			k->fixed[o] = static_cast<uint32_t>(static_cast<const int32_t *>(b)[o]);
		k->per_zx[o] = static_cast<uint32_t>(one) * static_cast<uint32_t>(r.zw[o]) - static_cast<uint32_t>(sum);
		k->zw = k->zw || r.zw[o];
	}
	k->q.resize(codes.size());
	conv_turn(&s, codes.data(), k->q.data());
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		k->mat = conv_pack(g_npu.dev, &s, codes.data());
	}
	if (!k->mat)
		say(api, ep->log, ORT_LOGGING_LEVEL_WARNING,
		    "the " + std::to_string(s.n) + " kernels of a convolution did not fit the NPU's memory; "
		    "the CPU computes it");
	return true;
}

// one image into y, on the NPU where that works; false: out of memory
bool convolve(ConvKernel *k, const uint8_t *x, int8_t pad, const conv_cells &cells, const gemm_par &par, uint8_t *y)
{
	Ep *ep = k->ep;
	const ConvNode &r = k->node;
	const uint8_t flip = r.x_unsigned ? 0x80 : 0;
	const size_t px = static_cast<size_t>(r.oh) * r.ow, count = px * r.s.n;
	const gemm_par *beside = ep->opt.conv_one_thread ? nullptr : &par;
	bool wrong = false;
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		if (k->mat && ep->opt.whole(k->checked)) {
			// the sums themselves: 8 bits would hide most of what can be wrong
			std::vector<int32_t> got(count), ref(count);
			conv_cells sums = cells;

			sums.scale = nullptr;
			if (!conv_run(g_npu.dev, k->mat, x, flip, pad, &sums, got.data(), nullptr, beside)) {
				if (conv_layer_cpu(&r.s, k->q.data(), x, flip, pad, &sums, ref.data(), &par))
					return false;
				g_stats[S_CHECKED]++;
				k->checked = true;
				if (std::memcmp(ref.data(), got.data(), count * sizeof(int32_t))) {
					gemm_kill(g_npu.dev);
					g_stats[S_WRONG]++;
					say(ep->api, ep->log, ORT_LOGGING_LEVEL_ERROR,
					    "the NPU gave a wrong result; it is off and the CPU's is used");
				} else {
					g_stats[S_NPU]++;
				}
				for (unsigned o = 0; o < r.s.n; o++)
					if (cells.scale)
						conv_requant(ref.data() + px * o, px, cells.scale[o], cells.zero,
							     cells.is_signed, y + px * o);
				if (!cells.scale)
					std::memcpy(y, ref.data(), count * sizeof(int32_t));
				return true;
			}
		} else if (k->mat) {
			conv_check *rows = ep->opt.verify == 3 ? &g_rows : nullptr;

			if (rows)
				rows->wrong = 0;
			if (!conv_run(g_npu.dev, k->mat, x, flip, pad, &cells, y, rows, beside)) {
				g_stats[S_NPU]++;
				return true;
			}
			wrong = rows && rows->wrong;
			if (wrong) {
				gemm_kill(g_npu.dev);
				g_stats[S_WRONG]++;
			}
		}
		if (!wrong)
			g_stats[S_FALLBACK]++;
	}
	if (wrong)
		say(ep->api, ep->log, ORT_LOGGING_LEVEL_ERROR,
		    "the NPU gave a wrong result; it is off and the CPU's is used");
	return !conv_layer_cpu(&r.s, k->q.data(), x, flip, pad, &cells, y, &par);
}

OrtStatus *ORT_API_CALL c_compute(OrtNodeComputeInfo *, void *state, OrtKernelContext *ctx) noexcept
try {
	ConvKernel *k = static_cast<ConvKernel *>(static_cast<OrtNodeComputeInfo *>(state));
	const OrtApi *api = k->ep->api;
	const ConvNode &r = k->node;
	const conv_shape &s = r.s;
	const OrtValue *xv = nullptr;
	OrtTensorTypeAndShapeInfo *si = nullptr;
	const void *x = nullptr;
	int64_t d[4] = {};
	size_t rank = 0;
	int32_t zx = r.zx_const;
	OrtValue *yv = nullptr;
	void *y = nullptr;

	if (OrtStatus *st = api->KernelContext_GetInput(ctx, k->x_at, &xv))
		return st;
	if (!xv)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: a convolution without its input");
	if (OrtStatus *st = api->GetTensorTypeAndShape(xv, &si))
		return st;
	std::unique_ptr<OrtTensorTypeAndShapeInfo, void (*)(OrtTensorTypeAndShapeInfo *)>
		owned(si, api->ReleaseTensorTypeAndShapeInfo);
	if (OrtStatus *st = api->GetDimensionsCount(si, &rank))
		return st;
	if (rank == 4)
		if (OrtStatus *st = api->GetDimensions(si, d, rank))
			return st;
	if (rank != 4 || d[1] != s.c || d[2] != s.h || d[3] != s.w)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: a convolution's input is not of the model's shape");
	const size_t images = static_cast<size_t>(d[0]);
	d[1] = s.n;
	d[2] = r.oh;
	d[3] = r.ow;
	if (OrtStatus *st = api->KernelContext_GetOutput(ctx, 0, d, rank, &yv))
		return st;
	if (!images)
		return nullptr;
	if (OrtStatus *st = api->GetTensorData(xv, &x))
		return st;
	if (OrtStatus *st = api->GetTensorMutableData(yv, &y))
		return st;
	if (!r.zx.empty()) {
		const OrtValue *zv = nullptr;
		const void *p = nullptr;

		if (OrtStatus *st = api->KernelContext_GetInput(ctx, k->zx_at, &zv))
			return st;
		if (!zv)
			return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: a convolution without its zero point");
		if (OrtStatus *st = api->GetTensorData(zv, &p))
			return st;
		zx = view(p, 0, r.x_unsigned);
	}

	// unsigned, so that it wraps where the CPU's sum would
	std::vector<uint32_t> add(k->fixed);
	for (unsigned o = 0; o < s.n; o++)
		add[o] += static_cast<uint32_t>(zx) * k->per_zx[o];

	conv_cells cells = {};
	cells.add = add.data();
	cells.zb = k->zw ? r.zw.data() : nullptr;
	cells.scale = r.quantised ? r.scale.data() : nullptr;
	cells.zero = r.zy;
	cells.is_signed = !r.y_unsigned;

	const Threads par(api, ctx);
	const size_t in = static_cast<size_t>(s.c) * s.h * s.w;
	const size_t out = static_cast<size_t>(s.n) * r.oh * r.ow * (r.quantised ? 1 : sizeof(int32_t));

	// the borders read x's zero point
	for (size_t i = 0; i < images; i++)
		if (!convolve(k, static_cast<const uint8_t *>(x) + in * i, static_cast<int8_t>(zx), cells, par,
			      static_cast<uint8_t *>(y) + out * i))
			return api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
	return nullptr;
} catch (...) {
	return static_cast<Fused *>(static_cast<OrtNodeComputeInfo *>(state))->ep->api->CreateStatus(
		ORT_EP_FAIL, "charsiu: out of memory");
}

// one fused graph, which holds the one node GetCapability named
bool build(Ep *ep, const OrtGraph *graph, const OrtNode *fused, Kernel *k)
{
	const OrtApi *api = ep->api;
	std::vector<const OrtNode *> nodes;
	size_t count = 0;
	const void *b;
	bool have_a = false, have_za = false;

	if (!graph_nodes(api, graph, nodes) || nodes.size() != 1 || !read_node(api, nodes[0], k->node))
		return false;
	const Node &r = k->node;
	if (!ok(api, api->Node_GetNumInputs(fused, &count)))
		return false;
	std::vector<const OrtValueInfo *> in(count);
	if (count && !ok(api, api->Node_GetInputs(fused, in.data(), count)))
		return false;
	for (size_t i = 0; i < count; i++) {
		std::string name;

		if (!in[i] || !name_of(api, in[i], name))
			continue;
		if (name == r.a) {
			k->a_at = i;
			have_a = true;
		}
		if (!r.za.empty() && name == r.za) {
			k->za_at = i;
			have_za = true;
		}
	}
	b = constant_data(api, r.b);
	if (!have_a || (!r.za.empty() && !have_za) || !b)
		return false;

	for (int32_t z : r.zb)
		k->zb = k->zb || z;
	// ONNX stores B as K rows of N; the NPU and the CPU loop want N rows of K
	k->q.resize(static_cast<size_t>(r.n) * r.k);
	k->colsum.assign(r.n, 0);
	for (unsigned i = 0; i < r.k; i++)
		for (unsigned o = 0; o < r.n; o++) {
			int8_t v = view(b, static_cast<size_t>(i) * r.n + o, r.b_unsigned);

			k->q[static_cast<size_t>(o) * r.k + i] = v;
			k->colsum[o] += v;
		}
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		k->mat = gemm_pack(g_npu.dev, k->q.data(), r.n, r.k);
	}
	if (!k->mat)
		say(api, ep->log, ORT_LOGGING_LEVEL_WARNING,
		    "a matrix of " + std::to_string(r.k) + " x " + std::to_string(r.n) +
		    " did not fit the NPU's memory; the CPU computes it");
	return true;
}

OrtStatus *ORT_API_CALL ep_compile(OrtEp *self, const OrtGraph **graphs, const OrtNode **fused, size_t count,
				   OrtNodeComputeInfo **infos, OrtNode **) noexcept
{
	Ep *ep = static_cast<Ep *>(self);
	size_t i = 0;

	try {
		for (; i < count; i++) {
			std::vector<const OrtNode *> nodes;
			std::unique_ptr<Fused> k;
			bool built;

			if (!graph_nodes(ep->api, graphs[i], nodes))
				break;
			if (nodes.size() == 1 && is_op(ep->api, nodes[0], "MatMulInteger")) {
				Kernel *m = new Kernel{};

				k.reset(m);
				k->Compute = k_compute;
				built = build(ep, graphs[i], fused[i], m);
			} else {
				ConvKernel *c = new ConvKernel{};

				k.reset(c);
				k->Compute = c_compute;
				built = build(ep, nodes, fused[i], c);
			}
			k->ort_version_supported = ORT_API_VERSION;
			k->CreateState = k_create;
			k->ReleaseState = k_release;
			k->ep = ep;
			if (!built)
				break;
			infos[i] = k.release();
			g_stats[S_NODES]++;
		}
	} catch (...) {
	}
	if (i == count)
		return nullptr;
	ep_release_infos(self, infos, i);
	return ep->api->CreateStatus(ORT_EP_FAIL, "charsiu: a node could not be prepared");
}

// ---- the factory ------------------------------------------------------------

std::string option(const OrtApi *api, const OrtSessionOptions *so, const char *key, const char *dflt)
{
	std::string full = std::string(kPrefix) + key;
	int has = 0;
	size_t len = 0;

	if (!so || !ok(api, api->HasSessionConfigEntry(so, full.c_str(), &has)) || !has ||
	    !ok(api, api->GetSessionConfigEntry(so, full.c_str(), nullptr, &len)) || !len)
		return dflt;
	std::string v(len, '\0');
	if (!ok(api, api->GetSessionConfigEntry(so, full.c_str(), &v[0], &len)))
		return dflt;
	v.resize(std::strlen(v.c_str()));
	return v;
}

bool number(const std::string &s, uint64_t &out)
{
	if (s.empty() || s.size() > 18 || s.find_first_not_of("0123456789") != std::string::npos)
		return false;
	out = std::strtoull(s.c_str(), nullptr, 10);
	return true;
}

const char *ORT_API_CALL f_name(const OrtEpFactory *) noexcept
{
	return kName;
}

const char *ORT_API_CALL f_vendor(const OrtEpFactory *) noexcept
{
	return "gahingwoo";
}

uint32_t ORT_API_CALL f_vendor_id(const OrtEpFactory *) noexcept
{
	return 0;       // no PCI vendor ID: this is not the chip maker's provider
}

const char *ORT_API_CALL f_version(const OrtEpFactory *) noexcept
{
	return EP_VERSION;
}

/*
 * ONNX Runtime lists an NPU only if DXCore does, which is the MCDM driver
 * (rknpumcdm.sys). Under rknpu.sys there is none, and the provider goes with
 * the CPU device instead. Naming the provider works either way, and so do the
 * selection policies that prefer an NPU. DEFAULT means "prefer the CPU" and
 * picks the first provider of the CPU device: this one under rknpu.sys, because
 * ONNX Runtime ranks its own last, and ONNX Runtime's alone under rknpumcdm.sys
 * (provider_policy_context.cc of 1.23.2 and 1.32.0; the test holds it to that).
 */
OrtStatus *ORT_API_CALL f_devices(OrtEpFactory *self, const OrtHardwareDevice *const *devices, size_t count,
				  OrtEpDevice **out, size_t max, size_t *used) noexcept
try {
	Factory *f = static_cast<Factory *>(self);
	const OrtApi *api = f->api;
	const OrtHardwareDevice *hw = nullptr;
	char what[256] = "";

	*used = 0;
	if (!max)
		return nullptr;
	if (!gemm_probe(what, sizeof(what))) {
		say(api, f->log, ORT_LOGGING_LEVEL_WARNING, what);
		return nullptr;
	}
	for (size_t i = 0; i < count; i++) {
		OrtHardwareDeviceType t = api->HardwareDevice_Type(devices[i]);

		if (t == OrtHardwareDeviceType_NPU) {
			hw = devices[i];
			break;
		}
		if (t == OrtHardwareDeviceType_CPU && !hw)
			hw = devices[i];
	}
	if (!hw)
		return nullptr;
	if (OrtStatus *st = api->GetEpApi()->CreateEpDevice(self, hw, nullptr, nullptr, &out[0]))
		return st;
	*used = 1;
	return nullptr;
} catch (...) {
	return static_cast<Factory *>(self)->api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
}

OrtStatus *ORT_API_CALL f_create_ep(OrtEpFactory *self, const OrtHardwareDevice *const *,
				    const OrtKeyValuePairs *const *, size_t, const OrtSessionOptions *so,
				    const OrtLogger *log, OrtEp **out) noexcept
try {
	Factory *f = static_cast<Factory *>(self);
	const OrtApi *api = f->api;
	std::unique_ptr<Ep> ep(new Ep{});
	std::string verify = option(api, so, "verify", "rows");
	std::string weights = option(api, so, "min_weights", ""), macs = option(api, so, "min_macs", "");
	std::string conv = option(api, so, "min_conv_macs", ""), threads = option(api, so, "conv_threads", "one");
	uint64_t cores = 0;

	*out = nullptr;
	if (!number(option(api, so, "cores", "3"), cores) || cores < 1 || cores > 3)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: cores is 1, 2 or 3");
	if (!macs.empty()) {
		if (!number(macs, ep->opt.min_macs))
			return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: min_macs is a number");
		ep->opt.min_weights = 0;        // the caller's rule instead of ours
	}
	if (!weights.empty() && !number(weights, ep->opt.min_weights))
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: min_weights is a number");
	if (!conv.empty()) {
		if (!number(conv, ep->opt.min_conv_macs))
			return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: min_conv_macs is a number");
		ep->opt.conv_per_byte = 0;
	}
	if (threads != "one" && threads != "all")
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: conv_threads is one or all");
	ep->opt.conv_one_thread = threads == "one";
	if (verify != "off" && verify != "rows" && verify != "first" && verify != "always")
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: verify is off, rows, first or always");
	ep->opt.cores = static_cast<unsigned>(cores);
	ep->opt.verify = verify == "off" ? 0 : verify == "first" ? 1 : verify == "always" ? 2 : 3;
	ep->ort_version_supported = ORT_API_VERSION;
	ep->GetName = ep_name;
	ep->GetCapability = ep_capability;
	ep->Compile = ep_compile;
	ep->ReleaseNodeComputeInfos = ep_release_infos;
	ep->api = api;
	ep->log = log ? log : f->log;
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		// a second session shares the first one's device and its cores
		if (!g_npu.dev)
			g_npu.dev = gemm_open(ep->opt.cores);
		if (g_npu.dev) {
			g_npu.users++;
			ep->npu = true;
		}
	}
	if (!ep->npu)
		say(api, ep->log, ORT_LOGGING_LEVEL_WARNING,
		    "the NPU would not open (another program may have it); this session runs on the CPU");
	*out = ep.release();
	return nullptr;
} catch (...) {
	return static_cast<Factory *>(self)->api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
}

void ORT_API_CALL f_release_ep(OrtEpFactory *, OrtEp *self) noexcept
{
	Ep *ep = static_cast<Ep *>(self);

	if (ep && ep->npu) {
		std::lock_guard<std::mutex> hold(g_npu.lock);

		if (!--g_npu.users) {
			gemm_close(g_npu.dev);
			g_npu.dev = nullptr;
		}
	}
	delete ep;
}

OrtStatus *ORT_API_CALL f_validate(OrtEpFactory *, const OrtHardwareDevice *const *, size_t, const char *,
				   OrtCompiledModelCompatibility *out) noexcept
{
	*out = OrtCompiledModelCompatibility_EP_NOT_APPLICABLE;
	return nullptr;
}

// every tensor stays in ONNX Runtime's CPU memory
OrtStatus *ORT_API_CALL f_allocator(OrtEpFactory *, const OrtMemoryInfo *, const OrtKeyValuePairs *,
				    OrtAllocator **out) noexcept
{
	*out = nullptr;
	return nullptr;
}

void ORT_API_CALL f_release_allocator(OrtEpFactory *, OrtAllocator *) noexcept
{
}

OrtStatus *ORT_API_CALL f_transfer(OrtEpFactory *, OrtDataTransferImpl **out) noexcept
{
	*out = nullptr;
	return nullptr;
}

bool ORT_API_CALL f_streams(const OrtEpFactory *) noexcept
{
	return false;
}

OrtStatus *ORT_API_CALL f_stream(OrtEpFactory *self, const OrtMemoryDevice *, const OrtKeyValuePairs *,
				 OrtSyncStreamImpl **out) noexcept
{
	*out = nullptr;
	return static_cast<Factory *>(self)->api->CreateStatus(ORT_NOT_IMPLEMENTED, "charsiu: no streams");
}

} // namespace

EP_EXPORT OrtStatus *CreateEpFactories(const char *, const OrtApiBase *base, const OrtLogger *log,
				       OrtEpFactory **factories, size_t max, size_t *count)
{
	const OrtApi *api = base->GetApi(ORT_API_VERSION);
	Factory *f;

	*count = 0;
	if (!api)       // older than 1.23, which could not have called this
		return nullptr;
	if (!max)
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: no room for a factory");
	f = new (std::nothrow) Factory{};
	if (!f)
		return api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
	f->ort_version_supported = ORT_API_VERSION;
	f->GetName = f_name;
	f->GetVendor = f_vendor;
	f->GetSupportedDevices = f_devices;
	f->CreateEp = f_create_ep;
	f->ReleaseEp = f_release_ep;
	f->GetVendorId = f_vendor_id;
	f->GetVersion = f_version;
	f->ValidateCompiledModelCompatibilityInfo = f_validate;
	f->CreateAllocator = f_allocator;
	f->ReleaseAllocator = f_release_allocator;
	f->CreateDataTransfer = f_transfer;
	f->IsStreamAware = f_streams;
	f->CreateSyncStreamForDevice = f_stream;
	f->api = api;
	f->log = log;
	factories[0] = f;
	*count = 1;
	return nullptr;
}

EP_EXPORT OrtStatus *ReleaseEpFactory(OrtEpFactory *factory)
{
	delete static_cast<Factory *>(factory);
	return nullptr;
}

/*
 * Counts since the library was loaded: nodes taken; runs on the NPU, too small
 * for it, computed by the CPU because the NPU could not; NPU runs checked
 * against the CPU, and of those wrong. Then the microseconds of the NPU runs by
 * stage: pack, submit, wait, sum (npu_gemm.h says what is in each).

 * Last, of convolutions: output rows checked on the CPU in a run that is not
 * checked whole, and the microseconds that took, all threads' together; and
 * which of its loops the CPU has: 1 plain C, 2 NEON, 3 SDOT (npu_gemm.h).
 */
EP_EXPORT void CharsiuEpGetStats(uint64_t out[S_COUNT + GEMM_STAGES + 3])
{
	uint64_t ns[GEMM_STAGES];

	for (int i = 0; i < S_COUNT; i++)
		out[i] = g_stats[i];
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		gemm_times(ns);
		out[S_COUNT + GEMM_STAGES] = g_rows.rows;
		out[S_COUNT + GEMM_STAGES + 1] = g_rows.ns / 1000;
		out[S_COUNT + GEMM_STAGES + 2] = static_cast<uint64_t>(gemm_cpu_kind());
	}
	for (int i = 0; i < GEMM_STAGES; i++)
		out[S_COUNT + i] = ns[i] / 1000;
}
