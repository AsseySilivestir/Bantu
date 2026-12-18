// ═════════════════════════════════════════════════════════════════════════════
//  quant_native.hpp — the `qt_` native family: int8 / int4 weight matrices,
//  quantized matmul, and GGUF block decoders.
//
//  WP1.5 (the CPU half) and WP1.1 (GGUF) of BANTU-LLM / SPEC / 001.
//
//  ── layout: the same blocks GGUF uses ─────────────────────────────────────
//  A weight matrix is stored OUTPUT-MAJOR: row n of the [N, K] matrix holds the
//  K weights that produce output n, split into groups of 32 along K. Each group
//  has one f32 scale. Q8: 32 int8. Q4: 16 bytes, byte j holding element j in
//  its low nibble and element j+16 in its high nibble, value = nibble - 8 —
//  exactly ggml's Q8_0 / Q4_0, so a GGUF tensor's blocks drop in unchanged
//  (qt_from_blocks) and a btorch [in, out] weight is packed by qt_pack.
//
//  ── the matmul ─────────────────────────────────────────────────────────────
//  y[m,n] = sum_k x[m,k] * w[n,k]. Each activation row is quantized per group
//  of 32 to int8 (scale = amax/127), then every group's dot product is an
//  int8*int8 -> int32 sum, scaled by (activation scale * weight scale) in float.
//  A group is at most 32 products of magnitude <= 127*127, i.e. <= 516,128, so
//  the int32 accumulator CANNOT wrap or saturate — this is by construction, not
//  by clamping. Groups are combined in float in ascending order.
//
//  Threading: output columns are split into chunks whose boundaries depend on N
//  alone (parallel.hpp's contract), each output element is written by exactly
//  one chunk, so the result is bit-identical at any thread count.
//
//  Not provided: SIMD intrinsics (AVX2/VNNI/SDOT). The loops are written so the
//  compiler can vectorize them; no speedup over fp32 is claimed beyond what is
//  measured in docs/btext.md.
// ═════════════════════════════════════════════════════════════════════════════

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <fstream>
#include <iostream>
#include <cstdio>
#include <thread>
#include <exception>
#if defined(_WIN32)
#include <malloc.h>
#else
#include <stdlib.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif
#include "parallel.hpp"

namespace numba {
namespace quant {

inline const char* QMAT_TAG = "qmat";
constexpr size_t GROUP = 32;

struct QMat {
    int    bits = 8;                 // 8 or 4
    size_t K = 0, N = 0;             // y = x[., K] * W^T, W is [N, K]
    std::vector<float>   scales;     // N * (K/32)
    std::vector<int8_t>  q8;         // bits == 8: N*K
    std::vector<uint8_t> q4;         // bits == 4: N*K/2
};
using QMatPtr = std::shared_ptr<QMat>;

inline bool isQMat(const Value& v) {
    return v.isNativeHandle() && v.handleTag() == QMAT_TAG && v.handle;
}
inline QMatPtr asQMat(const Value& v, const char* who) {
    if (!isQMat(v)) {
        throw std::runtime_error(std::string(who) + ": expected a quantized matrix from qt_pack / "
            "qt_from_blocks (got " + (v.isNativeHandle() ? "<" + v.handleTag() + ">" : v.toString()) + ")");
    }
    return std::static_pointer_cast<QMat>(v.handle);
}
inline Value wrapQMat(QMatPtr q) { return Value(std::static_pointer_cast<void>(q), QMAT_TAG); }

inline std::string reprQMat(const std::shared_ptr<void>& h) {
    if (!h) return "<qmat: null>";
    const QMat& q = *std::static_pointer_cast<QMat>(h);
    return "<qmat int" + std::to_string(q.bits) + " [N=" + std::to_string(q.N) + ", K=" + std::to_string(q.K) + "]>";
}
inline long long lenQMat(const std::shared_ptr<void>& h) {
    return h ? (long long)std::static_pointer_cast<QMat>(h)->N : 0;
}

inline void needQ(const std::vector<Value>& a, size_t n, const char* usage) {
    if (a.size() < n) throw std::runtime_error(std::string("usage: ") + usage);
}
inline size_t qIndex(const Value& v, const char* who, const char* what) {
    if (!v.isNumber() || v.numberVal < 0 || v.numberVal != std::floor(v.numberVal))
        throw std::runtime_error(std::string(who) + ": " + what + " must be a non-negative integer");
    return (size_t)v.numberVal;
}

// ── half floats ─────────────────────────────────────────────────────────────
inline float halfToFloat(uint16_t h) {
    const uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, out;
    if (e == 0) {
        if (m == 0) out = s;
        else { // subnormal
            e = 127 - 15 + 1;
            while (!(m & 0x400u)) { m <<= 1; e--; }
            m &= 0x3FFu;
            out = s | (e << 23) | (m << 13);
        }
    } else if (e == 31) out = s | 0x7F800000u | (m << 13);
    else out = s | ((e + 127 - 15) << 23) | (m << 13);
    float f; std::memcpy(&f, &out, 4); return f;
}

// ── reading a 2-D array as floats, through its strides ──────────────────────
inline void readMat(const NdArray& A, std::vector<float>& out, size_t& r, size_t& c, const char* who) {
    if (A.shape.size() != 2) throw std::runtime_error(std::string(who) + ": expected a 2-d array, got " + shapeStr(A.shape));
    r = A.shape[0]; c = A.shape[1];
    out.resize(r * c);
    for (size_t i = 0; i < r; i++)
        for (size_t j = 0; j < c; j++) out[i * c + j] = (float)getAsDouble(A, flatOffset(A, {i, j}));
}

// ── packing ────────────────────────────────────────────────────────────────
// w: output-major [N, K] floats.
inline QMatPtr packRows(const std::vector<float>& w, size_t N, size_t K, int bits, const char* who) {
    if (K % GROUP != 0)
        throw std::runtime_error(std::string(who) + ": K = " + std::to_string(K) + " is not a multiple of 32; "
            "groups of 32 along the input dimension are the unit of quantization");
    auto q = std::make_shared<QMat>();
    q->bits = bits; q->K = K; q->N = N;
    const size_t G = K / GROUP;
    q->scales.assign(N * G, 0.f);
    if (bits == 8) q->q8.assign(N * K, 0); else q->q4.assign(N * K / 2, 0);
    for (size_t n = 0; n < N; n++) {
        for (size_t g = 0; g < G; g++) {
            const float* x = &w[n * K + g * GROUP];
            float amax = 0.f;
            for (size_t i = 0; i < GROUP; i++) amax = std::max(amax, std::fabs(x[i]));
            const float d = amax / (bits == 8 ? 127.f : 7.f);
            const float id = d > 0.f ? 1.f / d : 0.f;
            q->scales[n * G + g] = d;
            if (bits == 8) {
                int8_t* o = &q->q8[n * K + g * GROUP];
                for (size_t i = 0; i < GROUP; i++) {
                    int v = (int)std::lround(x[i] * id);
                    o[i] = (int8_t)std::max(-127, std::min(127, v));
                }
            } else {
                uint8_t* o = &q->q4[(n * G + g) * 16];
                for (size_t j = 0; j < 16; j++) {
                    int lo = std::max(-8, std::min(7, (int)std::lround(x[j] * id))) + 8;
                    int hi = std::max(-8, std::min(7, (int)std::lround(x[j + 16] * id))) + 8;
                    o[j] = (uint8_t)(lo | (hi << 4));
                }
            }
        }
    }
    return q;
}

// qt_pack(w, bits, transposed?) -> qmat.  transposed=false: w is btorch's [in, out].
inline Value kernel_pack(std::vector<Value> a) {
    needQ(a, 2, "qt_pack(w, bits, transposed?)");
    ArrayPtr W = asArray(a[0]);
    const size_t bits = qIndex(a[1], "qt_pack", "bits");
    if (bits != 8 && bits != 4) throw std::runtime_error("qt_pack: bits must be 8 or 4");
    const bool transposed = a.size() > 2 && !a[2].isNull() && a[2].isBool() && a[2].boolVal;
    std::vector<float> f; size_t r, c;
    readMat(*W, f, r, c, "qt_pack");
    if (transposed) return wrapQMat(packRows(f, r, c, (int)bits, "qt_pack"));
    std::vector<float> t(f.size());                      // [K, N] -> [N, K]
    for (size_t k = 0; k < r; k++) for (size_t n = 0; n < c; n++) t[n * r + k] = f[k * c + n];
    return wrapQMat(packRows(t, c, r, (int)bits, "qt_pack"));
}

// qt_from_blocks(bytes, "q8_0" | "q4_0", K, N) -> qmat, from raw GGUF blocks.
inline Value kernel_from_blocks(std::vector<Value> a) {
    needQ(a, 4, "qt_from_blocks(bytes, type, K, N)");
    if (!a[0].isString() || !a[1].isString()) throw std::runtime_error("qt_from_blocks: bytes and type must be strings");
    const std::string& raw = a[0].stringVal;
    const std::string& ty = a[1].stringVal;
    const size_t K = qIndex(a[2], "qt_from_blocks", "K"), N = qIndex(a[3], "qt_from_blocks", "N");
    int bits;
    if (ty == "q8_0") bits = 8; else if (ty == "q4_0") bits = 4;
    else throw std::runtime_error("qt_from_blocks: type '" + ty + "' is not supported (q8_0, q4_0)");
    if (K % GROUP != 0) throw std::runtime_error("qt_from_blocks: K is not a multiple of 32");
    const size_t G = K / GROUP, bsz = bits == 8 ? 34 : 18;
    if (raw.size() != N * G * bsz)
        throw std::runtime_error("qt_from_blocks: " + std::to_string(raw.size()) + " bytes, but [N=" + std::to_string(N) +
            ", K=" + std::to_string(K) + "] needs " + std::to_string(N * G * bsz));
    auto q = std::make_shared<QMat>();
    q->bits = bits; q->K = K; q->N = N;
    q->scales.resize(N * G);
    if (bits == 8) q->q8.resize(N * K); else q->q4.resize(N * K / 2);
    const uint8_t* p = (const uint8_t*)raw.data();
    for (size_t b = 0; b < N * G; b++, p += bsz) {
        uint16_t h = (uint16_t)(p[0] | (p[1] << 8));
        q->scales[b] = halfToFloat(h);
        if (bits == 8) std::memcpy(&q->q8[b * GROUP], p + 2, GROUP);
        else std::memcpy(&q->q4[b * 16], p + 2, 16);
    }
    return wrapQMat(q);
}

// dequantized weight w[n][k]
inline float qWeight(const QMat& q, size_t n, size_t k) {
    const size_t G = q.K / GROUP, g = k / GROUP, i = k % GROUP;
    const float d = q.scales[n * G + g];
    if (q.bits == 8) return d * (float)q.q8[n * q.K + k];
    const uint8_t b = q.q4[(n * G + g) * 16 + (i % 16)];
    const int v = (i < 16 ? (b & 0xF) : (b >> 4)) - 8;
    return d * (float)v;
}

// qt_matmul(x[M,K], qmat) -> [M,N]
inline Value kernel_matmul(std::vector<Value> a) {
    needQ(a, 2, "qt_matmul(x, qmat)");
    ArrayPtr X = asArray(a[0]);
    QMatPtr Q = asQMat(a[1], "qt_matmul");
    std::vector<float> x; size_t M, K;
    readMat(*X, x, M, K, "qt_matmul");
    if (K != Q->K) throw std::runtime_error("qt_matmul: x has " + std::to_string(K) + " columns but the weight expects K = " + std::to_string(Q->K));
    const size_t N = Q->N, G = K / GROUP;
    // activations -> int8 groups
    std::vector<int8_t> xq(M * K);
    std::vector<float> xs(M * G);
    for (size_t m = 0; m < M; m++)
        for (size_t g = 0; g < G; g++) {
            const float* p = &x[m * K + g * GROUP];
            float amax = 0.f;
            for (size_t i = 0; i < GROUP; i++) amax = std::max(amax, std::fabs(p[i]));
            const float d = amax / 127.f, id = d > 0.f ? 1.f / d : 0.f;
            xs[m * G + g] = d;
            int8_t* o = &xq[m * K + g * GROUP];
            for (size_t i = 0; i < GROUP; i++) o[i] = (int8_t)std::max(-127, std::min(127, (int)std::lround(p[i] * id)));
        }
    const bool f32 = X->dtype == DType::F32;
    ArrayPtr out = makeArray({M, N}, f32 ? DType::F32 : DType::F64, "qt_matmul", false);
    std::vector<float> y(M * N);
    const size_t CH = 64, nChunks = (N + CH - 1) / CH;
    const QMat& q = *Q;
    auto body = [&](size_t c) {
        const size_t n0 = c * CH, n1 = std::min(N, n0 + CH);
        for (size_t n = n0; n < n1; n++) {
            for (size_t m = 0; m < M; m++) {
                const int8_t* xr = &xq[m * K];
                float acc = 0.f;
                if (q.bits == 8) {
                    const int8_t* wr = &q.q8[n * K];
                    for (size_t g = 0; g < G; g++) {
                        int32_t s = 0;
                        for (size_t i = 0; i < GROUP; i++) s += (int32_t)xr[g * GROUP + i] * (int32_t)wr[g * GROUP + i];
                        acc += (float)s * xs[m * G + g] * q.scales[n * G + g];
                    }
                } else {
                    const uint8_t* wr = &q.q4[n * (K / 2)];
                    for (size_t g = 0; g < G; g++) {
                        int32_t s = 0;
                        const int8_t* xg = &xr[g * GROUP];
                        const uint8_t* wg = &wr[g * 16];
                        for (size_t j = 0; j < 16; j++) {
                            s += (int32_t)xg[j] * (int32_t)((wg[j] & 0xF) - 8);
                            s += (int32_t)xg[j + 16] * (int32_t)((wg[j] >> 4) - 8);
                        }
                        acc += (float)s * xs[m * G + g] * q.scales[n * G + g];
                    }
                }
                y[m * N + n] = acc;
            }
        }
    };
    parallelFor(nChunks, body);
    if (f32) { float* o = out->ptr<float>(); for (size_t i = 0; i < M * N; i++) o[i] = y[i]; }
    else { double* o = out->ptr<double>(); for (size_t i = 0; i < M * N; i++) o[i] = (double)y[i]; }
    return wrap(out);
}

// qt_matmul_t(g[M,N], qmat) -> [M,K] = g @ W  (W dequantized on the fly).
// This is the gradient of qt_matmul with respect to x: it lets a frozen
// quantized layer sit inside a trained model (QLoRA-style).
inline Value kernel_matmul_t(std::vector<Value> a) {
    needQ(a, 2, "qt_matmul_t(g, qmat)");
    ArrayPtr Gm = asArray(a[0]);
    QMatPtr Q = asQMat(a[1], "qt_matmul_t");
    std::vector<float> g; size_t M, N;
    readMat(*Gm, g, M, N, "qt_matmul_t");
    if (N != Q->N) throw std::runtime_error("qt_matmul_t: g has " + std::to_string(N) + " columns but the weight has N = " + std::to_string(Q->N));
    const size_t K = Q->K;
    const bool f32 = Gm->dtype == DType::F32;
    ArrayPtr out = makeArray({M, K}, f32 ? DType::F32 : DType::F64, "qt_matmul_t", false);
    std::vector<float> y(M * K, 0.f);
    const size_t CH = 64, nChunks = (M + CH - 1) / CH;
    const QMat& q = *Q;
    std::vector<float> row(K);
    // one weight row is dequantized once and applied to every output row of g
    // (sequential over n so the sum order is fixed); parallel over m chunks.
    std::vector<float> W(N * K);
    for (size_t n = 0; n < N; n++) for (size_t k = 0; k < K; k++) W[n * K + k] = qWeight(q, n, k);
    auto body = [&](size_t c) {
        const size_t m0 = c * CH, m1 = std::min(M, m0 + CH);
        for (size_t m = m0; m < m1; m++)
            for (size_t n = 0; n < N; n++) {
                const float gv = g[m * N + n];
                const float* w = &W[n * K];
                float* o = &y[m * K];
                for (size_t k = 0; k < K; k++) o[k] += gv * w[k];
            }
    };
    parallelFor(nChunks, body);
    if (f32) { float* o = out->ptr<float>(); for (size_t i = 0; i < M * K; i++) o[i] = y[i]; }
    else { double* o = out->ptr<double>(); for (size_t i = 0; i < M * K; i++) o[i] = (double)y[i]; }
    return wrap(out);
}

// qt_dequant(qmat, transposed?) -> [K,N] (btorch layout) or [N,K] when transposed.
inline Value kernel_dequant(std::vector<Value> a) {
    needQ(a, 1, "qt_dequant(qmat, transposed?)");
    QMatPtr Q = asQMat(a[0], "qt_dequant");
    const bool tr = a.size() > 1 && !a[1].isNull() && a[1].isBool() && a[1].boolVal;
    const size_t N = Q->N, K = Q->K;
    ArrayPtr out = makeArray(tr ? std::vector<size_t>{N, K} : std::vector<size_t>{K, N}, DType::F64, "qt_dequant", false);
    double* o = out->ptr<double>();
    for (size_t n = 0; n < N; n++) for (size_t k = 0; k < K; k++) o[tr ? n * K + k : k * N + n] = (double)qWeight(*Q, n, k);
    return wrap(out);
}

// qt_rows(qmat, ids) -> [len(ids), K]: dequantized rows (embedding lookup).
inline Value kernel_rows(std::vector<Value> a) {
    needQ(a, 2, "qt_rows(qmat, ids)");
    QMatPtr Q = asQMat(a[0], "qt_rows");
    ArrayPtr I = asArray(a[1]);
    const size_t T = I->size(), K = Q->K;
    ArrayPtr out = makeArray({T, K}, DType::F32, "qt_rows", false);
    float* o = out->ptr<float>();
    for (size_t t = 0; t < T; t++) {
        const double d = getAsDouble(*I, flatOffset(*I, I->shape.size() == 1 ? std::vector<size_t>{t} : std::vector<size_t>{t / I->shape[1], t % I->shape[1]}));
        if (d < 0 || (size_t)d >= Q->N) throw std::runtime_error("qt_rows: row " + std::to_string((long long)d) + " is out of range for N = " + std::to_string(Q->N));
        for (size_t k = 0; k < K; k++) o[t * K + k] = qWeight(*Q, (size_t)d, k);
    }
    return wrap(out);
}

inline Value kernel_shape(std::vector<Value> a) {
    needQ(a, 1, "qt_shape(qmat)");
    QMatPtr Q = asQMat(a[0], "qt_shape");
    ArrayPtr out = makeArray({2}, DType::I64, "qt_shape");
    out->ptr<int64_t>()[0] = (int64_t)Q->K; out->ptr<int64_t>()[1] = (int64_t)Q->N;
    return wrap(out);
}
inline Value kernel_nbytes(std::vector<Value> a) {
    needQ(a, 1, "qt_nbytes(qmat)");
    QMatPtr Q = asQMat(a[0], "qt_nbytes");
    return Value((double)(Q->scales.size() * 4 + Q->q8.size() + Q->q4.size()));
}
inline Value kernel_bits(std::vector<Value> a) {
    needQ(a, 1, "qt_bits(qmat)");
    return Value((double)asQMat(a[0], "qt_bits")->bits);
}

// ── GGUF block decoders ─────────────────────────────────────────────────────
// ggml type ids: 0 F32, 1 F16, 2 Q4_0, 3 Q4_1, 6 Q5_0, 7 Q5_1, 8 Q8_0,
// 12 Q4_K, 14 Q6_K, 30 BF16. Anything else raises by name.
inline bool ggufGeom(size_t ty, size_t& per, size_t& blk) {
    switch (ty) {
        case 0:  per = 1;   blk = 4;   return true;
        case 1:  per = 1;   blk = 2;   return true;
        case 30: per = 1;   blk = 2;   return true;
        case 2:  per = 32;  blk = 18;  return true;
        case 3:  per = 32;  blk = 20;  return true;
        case 6:  per = 32;  blk = 22;  return true;
        case 7:  per = 32;  blk = 24;  return true;
        case 8:  per = 32;  blk = 34;  return true;
        case 12: per = 256; blk = 144; return true;
        case 14: per = 256; blk = 210; return true;
        default: return false;
    }
}
[[noreturn]] inline void badGgufType(size_t ty, const char* who) {
    throw std::runtime_error(std::string(who) + ": ggml type " + std::to_string(ty) +
        " is not supported (F32=0 F16=1 Q4_0=2 Q4_1=3 Q5_0=6 Q5_1=7 Q8_0=8 Q4_K=12 Q6_K=14 BF16=30)");
}
inline void k4ScaleMin(int j, const uint8_t* q, uint8_t& d, uint8_t& m) {
    if (j < 4) { d = q[j] & 63; m = q[j + 4] & 63; }
    else { d = (q[j + 4] & 0xF) | ((q[j - 4] >> 6) << 4); m = (q[j + 4] >> 4) | ((q[j] >> 6) << 4); }
}
inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
// One block of type `ty` at p -> `per` floats at y.
inline void decodeBlock(size_t ty, const uint8_t* p, float* y) {
    switch (ty) {
    case 0: std::memcpy(y, p, 4); break;
    case 1: y[0] = halfToFloat(rd16(p)); break;
    case 30: { uint32_t u = (uint32_t)rd16(p) << 16; std::memcpy(y, &u, 4); break; }
    case 2: {
        const float d = halfToFloat(rd16(p));
        for (int j = 0; j < 16; j++) { y[j] = ((int)(p[2 + j] & 0xF) - 8) * d; y[j + 16] = ((int)(p[2 + j] >> 4) - 8) * d; }
        break; }
    case 3: {
        const float d = halfToFloat(rd16(p)), m = halfToFloat(rd16(p + 2));
        for (int j = 0; j < 16; j++) { y[j] = (p[4 + j] & 0xF) * d + m; y[j + 16] = (p[4 + j] >> 4) * d + m; }
        break; }
    case 6: {
        const float d = halfToFloat(rd16(p));
        uint32_t qh; std::memcpy(&qh, p + 2, 4);
        for (int j = 0; j < 16; j++) {
            const int x0 = ((p[6 + j] & 0xF) | (int)(((qh >> j) << 4) & 0x10)) - 16;
            const int x1 = ((p[6 + j] >> 4) | (int)((qh >> (j + 12)) & 0x10)) - 16;
            y[j] = x0 * d; y[j + 16] = x1 * d;
        }
        break; }
    case 7: {
        const float d = halfToFloat(rd16(p)), m = halfToFloat(rd16(p + 2));
        uint32_t qh; std::memcpy(&qh, p + 4, 4);
        for (int j = 0; j < 16; j++) {
            const int x0 = (p[8 + j] & 0xF) | (int)(((qh >> j) << 4) & 0x10);
            const int x1 = (p[8 + j] >> 4) | (int)((qh >> (j + 12)) & 0x10);
            y[j] = x0 * d + m; y[j + 16] = x1 * d + m;
        }
        break; }
    case 8: {
        const float d = halfToFloat(rd16(p));
        for (int j = 0; j < 32; j++) y[j] = (float)(int8_t)p[2 + j] * d;
        break; }
    case 12: {
        const float d = halfToFloat(rd16(p)), dmin = halfToFloat(rd16(p + 2));
        const uint8_t* sc = p + 4; const uint8_t* qs = p + 16;
        int is = 0; float* o = y;
        for (int j = 0; j < 256; j += 64) {
            uint8_t s1, m1, s2, m2;
            k4ScaleMin(is, sc, s1, m1); k4ScaleMin(is + 1, sc, s2, m2);
            const float d1 = d * s1, mm1 = dmin * m1, d2 = d * s2, mm2 = dmin * m2;
            for (int l = 0; l < 32; l++) *o++ = d1 * (qs[l] & 0xF) - mm1;
            for (int l = 0; l < 32; l++) *o++ = d2 * (qs[l] >> 4) - mm2;
            qs += 32; is += 2;
        }
        break; }
    case 14: {
        const uint8_t* ql = p; const uint8_t* qh = p + 128; const int8_t* sc = (const int8_t*)(p + 192);
        const float d = halfToFloat(rd16(p + 208));
        float* o = y;
        for (int h = 0; h < 2; h++) {
            for (int l = 0; l < 32; l++) {
                const int is = l / 16;
                const int q1 = (int)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
                const int q2 = (int)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
                const int q3 = (int)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
                const int q4 = (int)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
                o[l]      = d * sc[is + 0] * q1;
                o[l + 32] = d * sc[is + 2] * q2;
                o[l + 64] = d * sc[is + 4] * q3;
                o[l + 96] = d * sc[is + 6] * q4;
            }
            o += 128; ql += 64; qh += 32; sc += 8;
        }
        break; }
    }
}

// qt_dequant_gguf(bytes, type_id, n_elements) -> f32 [n].
inline Value kernel_dequant_gguf(std::vector<Value> a) {
    needQ(a, 3, "qt_dequant_gguf(bytes, type_id, n)");
    if (!a[0].isString()) throw std::runtime_error("qt_dequant_gguf: bytes must be a byte string");
    const std::string& raw = a[0].stringVal;
    const size_t ty = qIndex(a[1], "qt_dequant_gguf", "type_id"), n = qIndex(a[2], "qt_dequant_gguf", "n");
    size_t per = 1, blk = 0;
    if (!ggufGeom(ty, per, blk)) badGgufType(ty, "qt_dequant_gguf");
    if (n % per != 0) throw std::runtime_error("qt_dequant_gguf: " + std::to_string(n) + " elements is not a whole number of blocks");
    if (raw.size() != (n / per) * blk)
        throw std::runtime_error("qt_dequant_gguf: " + std::to_string(raw.size()) + " bytes, but " + std::to_string(n) +
            " elements of this type need " + std::to_string((n / per) * blk));
    ArrayPtr out = makeArray({n}, DType::F32, "qt_dequant_gguf", false);
    float* y = out->ptr<float>();
    const uint8_t* p = (const uint8_t*)raw.data();
    for (size_t b = 0; b < n / per; b++, p += blk, y += per) decodeBlock(ty, p, y);
    return wrap(out);
}

// ── file access and the GGUF header ─────────────────────────────────────────
// Bantu copies a string on every access, so a multi-megabyte GGUF header cannot
// be walked from Bantu a few bytes at a time. These two kernels do the walking
// natively: one parses the header into JSON (which json.parse then reads in a
// single call), the other reads a byte range so a tensor can be loaded without
// holding the whole file in memory.
//
// qt_read_range(path, offset, n) -> byte string
inline Value kernel_read_range(std::vector<Value> a) {
    needQ(a, 3, "qt_read_range(path, offset, n)");
    if (!a[0].isString()) throw std::runtime_error("qt_read_range: path must be a string");
    const size_t off = qIndex(a[1], "qt_read_range", "offset"), n = qIndex(a[2], "qt_read_range", "n");
    if (n > ((size_t)1 << 31)) throw std::runtime_error("qt_read_range: a single read is limited to 2 GiB");
    std::ifstream f(a[0].stringVal, std::ios::binary);
    if (!f) throw std::runtime_error("qt_read_range: cannot open '" + a[0].stringVal + "'");
    f.seekg(0, std::ios::end);
    const size_t size = (size_t)f.tellg();
    if (off > size || n > size - off)
        throw std::runtime_error("qt_read_range: bytes " + std::to_string(off) + ".." + std::to_string(off + n) +
            " are outside '" + a[0].stringVal + "' (" + std::to_string(size) + " bytes)");
    std::string buf(n, '\0');
    f.seekg((std::streamoff)off);
    if (n) f.read(&buf[0], (std::streamsize)n);
    if (!f && n) throw std::runtime_error("qt_read_range: short read from '" + a[0].stringVal + "'");
    return Value(buf);
}

struct GgufReader {
    std::ifstream f; size_t size = 0, pos = 0; std::string path;
    void need(size_t n) {
        if (n > size - pos) throw std::runtime_error("qt_gguf_header: '" + path + "' is truncated (needed " +
            std::to_string(n) + " bytes at offset " + std::to_string(pos) + ")");
    }
    template <class T> T get() { need(sizeof(T)); T v; f.read((char*)&v, sizeof(T)); pos += sizeof(T); return v; }
    std::string str() {
        const uint64_t n = get<uint64_t>();
        if (n > ((uint64_t)1 << 28)) throw std::runtime_error("qt_gguf_header: a string of " + std::to_string(n) + " bytes is not plausible");
        need((size_t)n);
        std::string s((size_t)n, '\0'); if (n) f.read(&s[0], (std::streamsize)n); pos += (size_t)n; return s;
    }
};
inline void jsonStr(std::string& o, const std::string& s) {
    o += '"';
    for (unsigned char c : s) {
        if (c == '"') o += "\\\""; else if (c == '\\') o += "\\\\";
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    o += '"';
}
inline void jsonNum(std::string& o, double d) {
    if (!std::isfinite(d)) { o += "null"; return; }
    char b[40]; std::snprintf(b, sizeof b, "%.17g", d); o += b;
}
inline void ggufValue(GgufReader& r, uint32_t t, std::string& o, int depth) {
    switch (t) {
        case 0: jsonNum(o, r.get<uint8_t>()); break;
        case 1: jsonNum(o, r.get<int8_t>()); break;
        case 2: jsonNum(o, r.get<uint16_t>()); break;
        case 3: jsonNum(o, r.get<int16_t>()); break;
        case 4: jsonNum(o, r.get<uint32_t>()); break;
        case 5: jsonNum(o, r.get<int32_t>()); break;
        case 6: jsonNum(o, r.get<float>()); break;
        case 7: o += r.get<uint8_t>() ? "true" : "false"; break;
        case 8: jsonStr(o, r.str()); break;
        case 10: jsonNum(o, (double)r.get<uint64_t>()); break;
        case 11: jsonNum(o, (double)r.get<int64_t>()); break;
        case 12: jsonNum(o, r.get<double>()); break;
        case 9: {
            if (depth > 2) throw std::runtime_error("qt_gguf_header: arrays nested too deeply");
            const uint32_t et = r.get<uint32_t>(); const uint64_t n = r.get<uint64_t>();
            if (n > ((uint64_t)1 << 28)) throw std::runtime_error("qt_gguf_header: an array of " + std::to_string(n) + " elements is not plausible");
            o += '[';
            for (uint64_t i = 0; i < n; i++) { if (i) o += ','; ggufValue(r, et, o, depth + 1); }
            o += ']'; break;
        }
        default: throw std::runtime_error("qt_gguf_header: unknown metadata value type " + std::to_string(t));
    }
}
// qt_gguf_header(path) -> JSON text:
//   {"version", "alignment", "data_offset", "kv": {...}, "tensors": [{name, dims, type, offset}]}
// offsets are relative to data_offset. dims are in ggml order (dims[0] is the
// contiguous axis, i.e. the input dimension of a linear layer).
inline Value kernel_gguf_header(std::vector<Value> a) {
    needQ(a, 1, "qt_gguf_header(path)");
    if (!a[0].isString()) throw std::runtime_error("qt_gguf_header: path must be a string");
    GgufReader r; r.path = a[0].stringVal;
    r.f.open(r.path, std::ios::binary);
    if (!r.f) throw std::runtime_error("qt_gguf_header: cannot open '" + r.path + "'");
    r.f.seekg(0, std::ios::end); r.size = (size_t)r.f.tellg(); r.f.seekg(0);
    char magic[4]; r.need(4); r.f.read(magic, 4); r.pos = 4;
    if (std::memcmp(magic, "GGUF", 4) != 0) throw std::runtime_error("qt_gguf_header: '" + r.path + "' is not a GGUF file (bad magic)");
    const uint32_t version = r.get<uint32_t>();
    if (version < 2 || version > 3) throw std::runtime_error("qt_gguf_header: GGUF version " + std::to_string(version) + " is not supported (2, 3)");
    const uint64_t nT = r.get<uint64_t>(), nKV = r.get<uint64_t>();
    if (nT > 1000000 || nKV > 1000000) throw std::runtime_error("qt_gguf_header: implausible tensor/metadata counts");
    std::string o = "{\"version\":" + std::to_string(version) + ",\"kv\":{";
    double alignment = 32;
    for (uint64_t i = 0; i < nKV; i++) {
        const std::string key = r.str(); const uint32_t t = r.get<uint32_t>();
        if (i) o += ',';
        jsonStr(o, key); o += ':';
        std::string val; ggufValue(r, t, val, 0);
        if (key == "general.alignment" && t <= 11 && t != 6 && t != 7 && t != 8 && t != 9) alignment = std::atof(val.c_str());
        o += val;
    }
    o += "},\"tensors\":[";
    for (uint64_t i = 0; i < nT; i++) {
        const std::string name = r.str(); const uint32_t nd = r.get<uint32_t>();
        if (nd > 8) throw std::runtime_error("qt_gguf_header: tensor '" + name + "' has " + std::to_string(nd) + " dimensions");
        if (i) o += ',';
        o += "{\"name\":"; jsonStr(o, name); o += ",\"dims\":[";
        for (uint32_t d = 0; d < nd; d++) { if (d) o += ','; jsonNum(o, (double)r.get<uint64_t>()); }
        const uint32_t ty = r.get<uint32_t>(); const uint64_t off = r.get<uint64_t>();
        o += "],\"type\":" + std::to_string(ty) + ",\"offset\":"; jsonNum(o, (double)off); o += '}';
    }
    const size_t al = alignment >= 1 ? (size_t)alignment : 32;
    const size_t dataOff = (r.pos + al - 1) / al * al;
    o += "],\"alignment\":" + std::to_string(al) + ",\"data_offset\":" + std::to_string(dataOff) + "}";
    return Value(o);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Out-of-core matmul: the weight matrix stays in the file.
//
//  qt_stream_matmul(x[M,K], path, offset, type, K, N, block_bytes?, direct?) -> [M,N]
//
//  y = x @ W^T where W is an [N, K] GGUF tensor of ggml type `type` starting at
//  byte `offset` of `path`. W is split into row-blocks of at most `block_bytes`
//  (default 4 MiB); two page-aligned buffers ping-pong, so block i+1 is read from
//  disk while block i is multiplied. Peak memory is 2 buffers + x + y, however
//  large W is (Golub & Van Loan block-row partitioning: the row-blocks of W are
//  independent, so y is the stacked block products).
//
//  Arithmetic: Q8_0 / Q4_0 use exactly the int8 x int8 -> int32 group dot of
//  qt_matmul, so a streamed result is BIT-IDENTICAL to the resident one. Every
//  other type (F32 F16 BF16 Q4_1 Q5_0 Q5_1 Q4_K Q6_K) is dequantized one row at a
//  time and dotted in float against the unquantized activations.
//
//  I/O: with direct=true on Linux the file is opened O_DIRECT and every read is
//  aligned to 4096 (offset, length and destination) per the usual rules, bypassing
//  the page cache; if the open or a read is refused (tmpfs, some overlay
//  filesystems) it falls back to buffered reads. qt_stream_mode() reports which
//  was actually used. Windows uses buffered reads: FILE_FLAG_NO_BUFFERING is not
//  implemented.
// ═════════════════════════════════════════════════════════════════════════════
inline uint8_t* alignedAlloc(size_t n) {
#if defined(_WIN32)
    return (uint8_t*)_aligned_malloc(n, 4096);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 4096, n) != 0) return nullptr;
    return (uint8_t*)p;
#endif
}
inline void alignedFree(void* p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}
struct AlignedBuf {
    uint8_t* p = nullptr;
    explicit AlignedBuf(size_t n) { p = alignedAlloc(n); if (!p) throw std::runtime_error("qt_stream_matmul: cannot allocate a " + std::to_string(n) + "-byte buffer"); }
    ~AlignedBuf() { if (p) alignedFree(p); }
    AlignedBuf(const AlignedBuf&) = delete; AlignedBuf& operator=(const AlignedBuf&) = delete;
};
inline std::string& streamModeCell() { static std::string m = "none"; return m; }

struct BlockReader {
    std::string path; std::ifstream f; uint64_t size = 0; int dfd = -1; bool direct = false; bool usedDirect = false, usedBuffered = false;
    void open(const std::string& p, bool wantDirect) {
        path = p;
        f.open(p, std::ios::binary);
        if (!f) throw std::runtime_error("qt_stream_matmul: cannot open '" + p + "'");
        f.seekg(0, std::ios::end); size = (uint64_t)f.tellg();
#if defined(__linux__) && defined(O_DIRECT)
        if (wantDirect) { dfd = ::open(p.c_str(), O_RDONLY | O_DIRECT); direct = dfd >= 0; }
#else
        (void)wantDirect;
#endif
    }
    ~BlockReader() {
#if defined(__linux__)
        if (dfd >= 0) ::close(dfd);
#endif
    }
    // buf: 4096-aligned, capacity >= len + 8192. Returns a pointer to the bytes at `off`.
    const uint8_t* read(uint8_t* buf, uint64_t off, size_t len) {
        if (off > size || len > size - off)
            throw std::runtime_error("qt_stream_matmul: bytes " + std::to_string(off) + ".." + std::to_string(off + len) +
                " are outside '" + path + "' (" + std::to_string(size) + " bytes)");
#if defined(__linux__)
        if (direct) {
            const uint64_t aoff = off & ~(uint64_t)4095, pad = off - aoff;
            const size_t alen = (size_t)((pad + len + 4095) & ~(uint64_t)4095), need = (size_t)pad + len;
            size_t got = 0; bool failed = false;
            while (got < need) {
                ssize_t r = ::pread(dfd, buf + got, alen - got, (off_t)(aoff + got));
                if (r <= 0) { failed = true; break; }
                got += (size_t)r;
            }
            if (!failed) { usedDirect = true; return buf + pad; }
            direct = false;                    // refused: carry on buffered, for this and every later read
        }
#endif
        f.clear(); f.seekg((std::streamoff)off);
        f.read((char*)buf, (std::streamsize)len);
        if ((size_t)f.gcount() != len) throw std::runtime_error("qt_stream_matmul: short read from '" + path + "'");
        usedBuffered = true;
        return buf;
    }
};

inline Value kernel_stream_matmul(std::vector<Value> a) {
    needQ(a, 6, "qt_stream_matmul(x, path, offset, type, K, N, block_bytes?, direct?)");
    ArrayPtr X = asArray(a[0]);
    if (!a[1].isString()) throw std::runtime_error("qt_stream_matmul: path must be a string");
    const uint64_t off0 = qIndex(a[2], "qt_stream_matmul", "offset");
    const size_t ty = qIndex(a[3], "qt_stream_matmul", "type"), K = qIndex(a[4], "qt_stream_matmul", "K"), N = qIndex(a[5], "qt_stream_matmul", "N");
    size_t blockBytes = 4u << 20;
    if (a.size() > 6 && !a[6].isNull()) blockBytes = qIndex(a[6], "qt_stream_matmul", "block_bytes");
    const bool wantDirect = a.size() > 7 && !a[7].isNull() && a[7].isBool() && a[7].boolVal;
    size_t per = 1, blk = 0;
    if (!ggufGeom(ty, per, blk)) badGgufType(ty, "qt_stream_matmul");
    if (K % per != 0) throw std::runtime_error("qt_stream_matmul: K = " + std::to_string(K) + " is not a multiple of this type's block size (" + std::to_string(per) + ")");
    std::vector<float> x; size_t M, Kx;
    readMat(*X, x, M, Kx, "qt_stream_matmul");
    if (Kx != K) throw std::runtime_error("qt_stream_matmul: x has " + std::to_string(Kx) + " columns but K = " + std::to_string(K));
    const size_t rowB = (K / per) * blk;
    const size_t R = std::max<size_t>(1, blockBytes / rowB);
    const size_t nBlocks = (N + R - 1) / R;
    const size_t cap = std::max(blockBytes, rowB) + 8192;
    BlockReader rd; rd.open(a[1].stringVal, wantDirect);
    if (off0 + (uint64_t)N * rowB > rd.size)
        throw std::runtime_error("qt_stream_matmul: a [N=" + std::to_string(N) + ", K=" + std::to_string(K) + "] tensor at offset " + std::to_string(off0) +
            " runs past the end of '" + a[1].stringVal + "'");
    const bool intPath = (ty == 2 || ty == 8);
    const size_t G = K / 32;
    std::vector<int8_t> xq; std::vector<float> xs;
    if (intPath) {
        xq.resize(M * K); xs.resize(M * G);
        for (size_t m = 0; m < M; m++)
            for (size_t g = 0; g < G; g++) {
                const float* p = &x[m * K + g * 32];
                float amax = 0.f;
                for (size_t i = 0; i < 32; i++) amax = std::max(amax, std::fabs(p[i]));
                const float d = amax / 127.f, id = d > 0.f ? 1.f / d : 0.f;
                xs[m * G + g] = d;
                int8_t* o = &xq[m * K + g * 32];
                for (size_t i = 0; i < 32; i++) o[i] = (int8_t)std::max(-127, std::min(127, (int)std::lround(p[i] * id)));
            }
    }
    std::vector<float> y(M * N);
    AlignedBuf b0(cap), b1(cap);
    uint8_t* bufs[2] = {b0.p, b1.p};
    auto blockLen = [&](size_t b) { return std::min(R, N - b * R) * rowB; };
    auto compute = [&](const uint8_t* base, size_t rowsInBlock, size_t n0) {
        const size_t CH = 8, nChunks = (rowsInBlock + CH - 1) / CH;
        parallelFor(nChunks, [&](size_t c) {
            std::vector<float> row;
            if (!intPath) row.resize(K);
            const size_t r1 = std::min(rowsInBlock, (c + 1) * CH);
            for (size_t r = c * CH; r < r1; r++) {
                const uint8_t* rp = base + r * rowB;
                const size_t n = n0 + r;
                if (intPath) {
                    for (size_t m = 0; m < M; m++) {
                        const int8_t* xr = &xq[m * K];
                        float acc = 0.f;
                        if (ty == 8) {
                            for (size_t g = 0; g < G; g++) {
                                const uint8_t* bp = rp + g * 34;
                                const float sw = halfToFloat(rd16(bp));
                                const int8_t* wq = (const int8_t*)(bp + 2);
                                int32_t sum = 0;
                                for (size_t i = 0; i < 32; i++) sum += (int32_t)xr[g * 32 + i] * (int32_t)wq[i];
                                acc += (float)sum * xs[m * G + g] * sw;
                            }
                        } else {
                            for (size_t g = 0; g < G; g++) {
                                const uint8_t* bp = rp + g * 18;
                                const float sw = halfToFloat(rd16(bp));
                                const uint8_t* wq = bp + 2;
                                int32_t sum = 0;
                                const int8_t* xg = &xr[g * 32];
                                for (size_t j = 0; j < 16; j++) {
                                    sum += (int32_t)xg[j] * (int32_t)((wq[j] & 0xF) - 8);
                                    sum += (int32_t)xg[j + 16] * (int32_t)((wq[j] >> 4) - 8);
                                }
                                acc += (float)sum * xs[m * G + g] * sw;
                            }
                        }
                        y[m * N + n] = acc;
                    }
                } else {
                    for (size_t b = 0; b < K / per; b++) decodeBlock(ty, rp + b * blk, &row[b * per]);
                    for (size_t m = 0; m < M; m++) {
                        const float* xr = &x[m * K];
                        // eight independent partial sums: a single running sum is a serial
                        // dependency the compiler cannot vectorize. The order is fixed, so
                        // the result is still deterministic.
                        float a0 = 0.f, a1 = 0.f, a2 = 0.f, a3 = 0.f, a4 = 0.f, a5 = 0.f, a6 = 0.f, a7 = 0.f;
                        size_t k = 0;
                        for (; k + 8 <= K; k += 8) {
                            a0 += xr[k]     * row[k];     a1 += xr[k + 1] * row[k + 1];
                            a2 += xr[k + 2] * row[k + 2]; a3 += xr[k + 3] * row[k + 3];
                            a4 += xr[k + 4] * row[k + 4]; a5 += xr[k + 5] * row[k + 5];
                            a6 += xr[k + 6] * row[k + 6]; a7 += xr[k + 7] * row[k + 7];
                        }
                        float acc = ((a0 + a1) + (a2 + a3)) + ((a4 + a5) + (a6 + a7));
                        for (; k < K; k++) acc += xr[k] * row[k];
                        y[m * N + n] = acc;
                    }
                }
            }
        });
    };
    const uint8_t* cur = rd.read(bufs[0], off0, blockLen(0));
    for (size_t b = 0; b < nBlocks; b++) {
        const uint8_t* nxt = nullptr; std::exception_ptr err; std::thread io;
        if (b + 1 < nBlocks)
            io = std::thread([&, b]() {
                try { nxt = rd.read(bufs[(b + 1) & 1], off0 + (uint64_t)(b + 1) * R * rowB, blockLen(b + 1)); }
                catch (...) { err = std::current_exception(); }
            });
        compute(cur, std::min(R, N - b * R), b * R);
        if (io.joinable()) io.join();
        if (err) std::rethrow_exception(err);
        cur = nxt;
    }
    streamModeCell() = rd.usedDirect && !rd.usedBuffered ? "direct" : (rd.usedDirect ? "direct+buffered" : "buffered");
    const bool f32 = X->dtype == DType::F32;
    ArrayPtr out = makeArray({M, N}, f32 ? DType::F32 : DType::F64, "qt_stream_matmul", false);
    if (f32) { float* o = out->ptr<float>(); for (size_t i = 0; i < M * N; i++) o[i] = y[i]; }
    else { double* o = out->ptr<double>(); for (size_t i = 0; i < M * N; i++) o[i] = (double)y[i]; }
    return wrap(out);
}
inline Value kernel_stream_mode(std::vector<Value>) { return Value(streamModeCell()); }

// ── console I/O for interactive apps ────────────────────────────────────────
// Bantu has no way to read a line from stdin or to print without a newline.
// qt_stdin_line() -> string | null at EOF   (trailing \r\n stripped)
// qt_out(text)                              (no newline, flushed immediately)
// qt_console_utf8()                         (Windows: switch the console to UTF-8; else no-op)
#if defined(_WIN32)
extern "C" __declspec(dllimport) int __stdcall SetConsoleOutputCP(unsigned int);
extern "C" __declspec(dllimport) int __stdcall SetConsoleCP(unsigned int);
#endif
inline Value kernel_stdin_line(std::vector<Value>) {
    std::string line;
    if (!std::getline(std::cin, line)) return Value();
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return Value(line);
}
inline Value kernel_out(std::vector<Value> a) {
    for (const Value& v : a) {
        const std::string t = v.isString() ? v.stringVal : v.toString();
        std::fwrite(t.data(), 1, t.size(), stdout);
    }
    std::fflush(stdout);
    return Value();
}
inline Value kernel_console_utf8(std::vector<Value>) {
#if defined(_WIN32)
    SetConsoleOutputCP(65001); SetConsoleCP(65001);
    return Value(true);
#else
    return Value(false);
#endif
}

inline void registerQuantBuiltins(const DefineFn& define) {
    registerHandleRepr(QMAT_TAG, &reprQMat);
    registerHandleLen(QMAT_TAG, &lenQMat);
    define("qt_pack",         kernel_pack);
    define("qt_from_blocks",  kernel_from_blocks);
    define("qt_matmul",       kernel_matmul);
    define("qt_matmul_t",     kernel_matmul_t);
    define("qt_dequant",      kernel_dequant);
    define("qt_rows",         kernel_rows);
    define("qt_shape",        kernel_shape);
    define("qt_nbytes",       kernel_nbytes);
    define("qt_bits",         kernel_bits);
    define("qt_dequant_gguf", kernel_dequant_gguf);
    define("qt_gguf_header",  kernel_gguf_header);
    define("qt_read_range",   kernel_read_range);
    define("qt_stream_matmul", kernel_stream_matmul);
    define("qt_stream_mode",  kernel_stream_mode);
    define("qt_stdin_line",   kernel_stdin_line);
    define("qt_out",          kernel_out);
    define("qt_console_utf8", kernel_console_utf8);
}

} // namespace quant
} // namespace numba
