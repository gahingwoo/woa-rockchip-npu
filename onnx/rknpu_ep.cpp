/*
 * rknpu_ep.cpp - an ONNX Runtime plugin execution provider for the RK3588 NPU
 *
 * It takes one operator, MatMulInteger with constant weights, and leaves the
 * rest to ONNX Runtime's CPU provider. The operator's result is int32 and
 * exact, so every answer can be held to the CPU's bit for bit:
 *
 *   Y = sum (A - za) * (B - zb)
 *     = sum a' b' - zb' * rowsum(a') - za' * colsum(b') + K za' zb'
 *
 * with a' and b' the int8 view of A and B (a uint8 value and its zero point
 * both less 128). Only sum a' b' runs on the NPU; npu_gemm.c adds the rest
 * where it reads the NPU's output, on ONNX Runtime's own threads. A job that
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
#include "npu_gemm.h"
#include "requant.h"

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
	int verify = 1;                 // 0 off, 1 a node's first NPU run, 2 every run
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
	Requant rq;                     // QLinearMatMul: the sums become 8-bit codes
};

struct Kernel : OrtNodeComputeInfo {
	Ep *ep;
	Node node;
	size_t a_at = 0, za_at = 0;     // the fused node's inputs
	std::vector<int8_t> q;          // n rows of k: the CPU's copy
	std::vector<int32_t> colsum;    // of q's rows
	bool zb = false;                // node.zb has a value that is not 0
	gemm_mat *mat = nullptr;        // under g_npu.lock
	std::atomic<bool> checked{false};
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

// one constant float, or one constant 8-bit code as the model has it
bool one_float(const OrtApi *api, const OrtValueInfo *v, float &out)
{
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	const void *p;

	if (!constant(api, v) || !shape_of(api, v, t, d) || t != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
	    d.size() > 1 || (d.size() == 1 && d[0] != 1) || !(p = constant_data(api, v)))
		return false;
	std::memcpy(&out, p, sizeof(out));
	return true;
}

// in: QLinearMatMul's 8 inputs. Out: A, B, A's zero point, B's, as MatMulInteger
// has them, and the requantisation. Scales and zero points: constant, one value.
bool read_qlinear(const OrtApi *api, const OrtValueInfo **in, Requant &rq)
{
	const OrtValueInfo *a = in[0], *za = in[2], *b = in[3], *zb = in[5];
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	float sa, sb, sy;
	const void *p;
	bool u;

	if (!a || !za || !b || !zb || !constant(api, za) || !one_float(api, in[1], sa) ||
	    !one_float(api, in[4], sb) || !one_float(api, in[6], sy) || !constant(api, in[7]) ||
	    !shape_of(api, zb, t, d) || d.size() > 1 || (d.size() == 1 && d[0] != 1) ||
	    !shape_of(api, in[7], t, d) || !int8_type(t, u) || d.size() > 1 || (d.size() == 1 && d[0] != 1) ||
	    !(p = constant_data(api, in[7])))
		return false;
	in[0] = a;
	in[1] = b;
	in[2] = za;
	in[3] = zb;
	return requant_set(rq, sa, sb, sy, u ? *static_cast<const uint8_t *>(p) : *static_cast<const int8_t *>(p), u);
}

// true if this provider computes the node; false leaves it to the CPU provider
bool read_node(const OrtApi *api, const OrtNode *on, Node &r)
{
	const char *op = nullptr, *domain = nullptr;
	const OrtValueInfo *in[8] = {};
	bool ql;
	ONNXTensorElementDataType t;
	std::vector<int64_t> d;
	size_t count = 0;
	bool u;

	if (!ok(api, api->Node_GetOperatorType(on, &op)) || !op ||
	    (!(ql = !std::strcmp(op, "QLinearMatMul")) && std::strcmp(op, "MatMulInteger")) ||
	    !ok(api, api->Node_GetDomain(on, &domain)) ||
	    (domain && *domain && std::strcmp(domain, "ai.onnx")))
		return false;
	if (!ok(api, api->Node_GetNumInputs(on, &count)) || (ql ? count != 8 : count < 2 || count > 4) ||
	    !ok(api, api->Node_GetInputs(on, in, count)))
		return false;
	// QLinearMatMul: its scales and y's zero point, then as MatMulInteger
	if (ql) {
		if (!read_qlinear(api, in, r.rq))
			return false;
		count = 4;
	}

	// B: a constant K x N matrix
	if (!constant(api, in[1]) || !shape_of(api, in[1], t, d) || !int8_type(t, r.b_unsigned) ||
	    d.size() != 2 || d[0] < 1 || d[1] < 1 || d[0] > 65536 || d[1] > 1 << 24)
		return false;
	r.b = in[1];
	r.k = static_cast<unsigned>(d[0]);
	r.n = static_cast<unsigned>(d[1]);

	// A: [..., M, K]
	if (!shape_of(api, in[0], t, d) || !int8_type(t, r.a_unsigned) || d.size() < 2 ||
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
		Node r;

		if (!read_node(api, on, r))
			continue;
		if (!ep->worth(r.n, r.k, r.rows))
			continue;
		fo.ort_version_supported = ORT_API_VERSION;
		fo.drop_constant_initializers = true;   // Compile copies the weights
		if (OrtStatus *st = api->GetEpApi()->EpGraphSupportInfo_AddNodesToFuse(info, &on, 1, &fo))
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
			if (ep->opt.verify == 2 || (ep->opt.verify == 1 && !k->checked)) {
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
	Kernel *k = static_cast<Kernel *>(state);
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

	if (r.rq.on) {
		std::vector<int32_t> sums(m * r.n);

		product(k, static_cast<const uint8_t *>(data), r.a_unsigned ? 0x80 : 0, m, zero, par, sums.data());
		requant_run(r.rq, sums.data(), sums.size(), out);
		return nullptr;
	}
	product(k, static_cast<const uint8_t *>(data), r.a_unsigned ? 0x80 : 0, m, zero, par,
		static_cast<int32_t *>(out));
	return nullptr;
} catch (...) {
	return static_cast<Kernel *>(state)->ep->api->CreateStatus(ORT_EP_FAIL, "charsiu: out of memory");
}

void ORT_API_CALL ep_release_infos(OrtEp *, OrtNodeComputeInfo **infos, size_t count) noexcept
{
	for (size_t i = 0; i < count; i++) {
		Kernel *k = static_cast<Kernel *>(infos[i]);

		if (k && k->mat) {
			std::lock_guard<std::mutex> hold(g_npu.lock);

			gemm_unpack(g_npu.dev, k->mat);
		}
		delete k;
		infos[i] = nullptr;
	}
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
			std::unique_ptr<Kernel> k(new Kernel{});

			k->ort_version_supported = ORT_API_VERSION;
			k->CreateState = k_create;
			k->Compute = k_compute;
			k->ReleaseState = k_release;
			k->ep = ep;
			if (!build(ep, graphs[i], fused[i], k.get()))
				break;
			infos[i] = k.release();
			g_stats[S_NODES]++;
		}
	} catch (...) {
	}
	if (i == count)
		return nullptr;
	ep_release_infos(self, infos, i);
	return ep->api->CreateStatus(ORT_EP_FAIL, "charsiu: a MatMulInteger node could not be prepared");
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
	std::string verify = option(api, so, "verify", "first");
	std::string weights = option(api, so, "min_weights", ""), macs = option(api, so, "min_macs", "");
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
	if (verify != "off" && verify != "first" && verify != "always")
		return api->CreateStatus(ORT_INVALID_ARGUMENT, "charsiu: verify is off, first or always");
	ep->opt.cores = static_cast<unsigned>(cores);
	ep->opt.verify = verify == "off" ? 0 : verify == "first" ? 1 : 2;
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
 */
EP_EXPORT void CharsiuEpGetStats(uint64_t out[S_COUNT + GEMM_STAGES])
{
	uint64_t ns[GEMM_STAGES];

	for (int i = 0; i < S_COUNT; i++)
		out[i] = g_stats[i];
	{
		std::lock_guard<std::mutex> hold(g_npu.lock);

		gemm_times(ns);
	}
	for (int i = 0; i < GEMM_STAGES; i++)
		out[S_COUNT + i] = ns[i] / 1000;
}
