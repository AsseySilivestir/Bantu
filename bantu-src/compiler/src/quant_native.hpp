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
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include <malloc.h>
#else
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif
#include <chrono>
#include <filesystem>
#if defined(__aarch64__)
#include "quant_neon.hpp"
#endif
#include <map>
#include <mutex>
#if defined(__x86_64__) || defined(_M_X64)
#define BT_X86 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#define BT_AVX2
#else
#define BT_AVX2 __attribute__((target("avx2")))
#endif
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
//  Quantized-weight matmul over GGUF blocks: shared by the streamed (weights stay in
//  the file) and packed-in-RAM (qt_raw_*) paths.
//
//  Arithmetic, per ggml type of the weight matrix W [N, K]:
//    Q8_0, Q4_0   int8 activations in groups of 32, int8 x int8 -> int32 per group.
//                 BIT-IDENTICAL to qt_matmul.
//    Q4_K, Q6_K   int8 activations in blocks of 256 (scale amax/127, plus the sum of every
//                 16), integer dot against the packed 4/6-bit weights with the per-sub-block
//                 scales (and mins) applied in integers, one float multiply per 256-block.
//                 This is how llama.cpp does it (Q8_K activations); it costs ~1% activation
//                 rounding, the same as Q4_0/Q8_0 already do. Pass exact=true for the old
//                 float path (dequantize a row, float dot): slower, no activation rounding.
//    other        F32 F16 BF16 Q4_1 Q5_0 Q5_1: dequantize a row, float dot.
// ═════════════════════════════════════════════════════════════════════════════
// ── aligned buffers and the file reader used by the streaming path ──────────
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

struct ActPrep {
    size_t M = 0, K = 0;
    std::vector<float> x;                                  // float path
    std::vector<int8_t> xq; std::vector<float> xs;         // Q4_0/Q8_0: groups of 32
    std::vector<int8_t> kq; std::vector<float> kd; std::vector<int16_t> kb;   // Q4_K/Q6_K: blocks of 256 (+ sums of 16)
};
inline bool usesInt32Groups(size_t ty) { return ty == 2 || ty == 8; }
inline bool usesQ8K(size_t ty, bool exact) { return !exact && (ty == 12 || ty == 14); }

inline void prepareAct(ActPrep& A, const std::vector<float>& x, size_t M, size_t K, size_t ty, bool exact) {
    A.M = M; A.K = K;
    if (usesInt32Groups(ty)) {
        const size_t G = K / 32;
        A.xq.resize(M * K); A.xs.resize(M * G);
        for (size_t m = 0; m < M; m++)
            for (size_t g = 0; g < G; g++) {
                const float* p = &x[m * K + g * 32];
                float amax = 0.f;
                for (size_t i = 0; i < 32; i++) amax = std::max(amax, std::fabs(p[i]));
                const float d = amax / 127.f, id = d > 0.f ? 1.f / d : 0.f;
                A.xs[m * G + g] = d;
                int8_t* o = &A.xq[m * K + g * 32];
                for (size_t i = 0; i < 32; i++) o[i] = (int8_t)std::max(-127, std::min(127, (int)std::lround(p[i] * id)));
            }
    } else if (usesQ8K(ty, exact)) {
        const size_t NB = K / 256;
        A.kq.resize(M * K); A.kd.resize(M * NB); A.kb.resize(M * (K / 16));
        for (size_t m = 0; m < M; m++)
            for (size_t b = 0; b < NB; b++) {
                const float* p = &x[m * K + b * 256];
                float amax = 0.f;
                for (size_t i = 0; i < 256; i++) amax = std::max(amax, std::fabs(p[i]));
                const float d = amax / 127.f, id = d > 0.f ? 1.f / d : 0.f;
                A.kd[m * NB + b] = d;
                int8_t* o = &A.kq[m * K + b * 256];
                for (size_t i = 0; i < 256; i++) o[i] = (int8_t)std::max(-127, std::min(127, (int)std::lround(p[i] * id)));
                for (size_t j = 0; j < 16; j++) {
                    int s = 0;
                    for (size_t i = 0; i < 16; i++) s += o[j * 16 + i];
                    A.kb[m * (K / 16) + b * 16 + j] = (int16_t)s;
                }
            }
    } else {
        A.x = x;
    }
}

// one 256-block of Q4_K against 256 int8 activations: returns the contribution (already scaled)
inline float dotQ4Kblock(const uint8_t* blk, const int8_t* a, float da, const int16_t* bs) {
    const float d = halfToFloat(rd16(blk)), dmin = halfToFloat(rd16(blk + 2));
    const uint8_t* sc = blk + 4; const uint8_t* qs = blk + 16;
    int32_t sumi = 0, summ = 0;
    for (int j = 0; j < 4; j++) {
        uint8_t s1, m1, s2, m2;
        k4ScaleMin(2 * j, sc, s1, m1); k4ScaleMin(2 * j + 1, sc, s2, m2);
        int32_t lo = 0, hi = 0;
        for (int l = 0; l < 32; l++) { lo += (int32_t)(qs[l] & 0xF) * (int32_t)a[l]; hi += (int32_t)(qs[l] >> 4) * (int32_t)a[32 + l]; }
        sumi += (int32_t)s1 * lo + (int32_t)s2 * hi;
        summ += (int32_t)m1 * ((int32_t)bs[4 * j] + (int32_t)bs[4 * j + 1]) + (int32_t)m2 * ((int32_t)bs[4 * j + 2] + (int32_t)bs[4 * j + 3]);
        qs += 32; a += 64;
    }
    return da * (d * (float)sumi - dmin * (float)summ);
}
inline float dotQ6Kblock(const uint8_t* blk, const int8_t* a, float da) {
    const uint8_t* ql = blk; const uint8_t* qh = blk + 128; const int8_t* sc = (const int8_t*)(blk + 192);
    const float d = halfToFloat(rd16(blk + 208));
    int32_t sums[16];
    for (int i = 0; i < 16; i++) sums[i] = 0;
    for (int h = 0; h < 2; h++) {
        int32_t* sh = sums + 8 * h;
        for (int l = 0; l < 32; l++) {
            const int is = l / 16;
            const int q1 = (int)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
            const int q2 = (int)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
            const int q3 = (int)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
            const int q4 = (int)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
            sh[is + 0] += q1 * (int32_t)a[l];
            sh[is + 2] += q2 * (int32_t)a[l + 32];
            sh[is + 4] += q3 * (int32_t)a[l + 64];
            sh[is + 6] += q4 * (int32_t)a[l + 96];
        }
        a += 128; ql += 64; qh += 32;
    }
    int32_t total = 0;
    for (int i = 0; i < 16; i++) total += (int32_t)sc[i] * sums[i];
    return da * d * (float)total;
}

// A K-quant weight row unpacked ONCE into plain int8 values plus per-sub-block scales, so the
// dot product against every activation row is a simple, vectorizable int8 x int8 -> int32 sum.
struct KRowU {
    std::vector<int8_t> w;            // K values (Q4_K: 0..15; Q6_K: -32..31)
    std::vector<uint8_t> sc, mn;      // Q4_K: 8 per block (scale, min). Q6_K: sc only (16 per block, signed, stored as uint8)
    std::vector<float> d, dmin;       // per 256-block
};
inline void unpackQ4K(const uint8_t* rp, size_t NB, KRowU& u) {
    u.w.resize(NB * 256); u.sc.resize(NB * 8); u.mn.resize(NB * 8); u.d.resize(NB); u.dmin.resize(NB);
    for (size_t b = 0; b < NB; b++) {
        const uint8_t* blk = rp + b * 144;
        u.d[b] = halfToFloat(rd16(blk)); u.dmin[b] = halfToFloat(rd16(blk + 2));
        const uint8_t* sc = blk + 4; const uint8_t* qs = blk + 16;
        int8_t* w = &u.w[b * 256];
        for (int j = 0; j < 4; j++) {
            k4ScaleMin(2 * j, sc, u.sc[b * 8 + 2 * j], u.mn[b * 8 + 2 * j]);
            k4ScaleMin(2 * j + 1, sc, u.sc[b * 8 + 2 * j + 1], u.mn[b * 8 + 2 * j + 1]);
            for (int l = 0; l < 32; l++) { w[l] = (int8_t)(qs[l] & 0xF); w[32 + l] = (int8_t)(qs[l] >> 4); }
            qs += 32; w += 64;
        }
    }
}
inline void unpackQ6K(const uint8_t* rp, size_t NB, KRowU& u) {
    u.w.resize(NB * 256); u.sc.resize(NB * 16); u.d.resize(NB);
    for (size_t b = 0; b < NB; b++) {
        const uint8_t* blk = rp + b * 210;
        const uint8_t* ql = blk; const uint8_t* qh = blk + 128;
        u.d[b] = halfToFloat(rd16(blk + 208));
        for (int i = 0; i < 16; i++) u.sc[b * 16 + i] = blk[192 + i];
        int8_t* w = &u.w[b * 256];
        for (int h = 0; h < 2; h++) {
            for (int l = 0; l < 32; l++) {
                w[l]      = (int8_t)((int)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32);
                w[l + 32] = (int8_t)((int)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32);
                w[l + 64] = (int8_t)((int)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32);
                w[l + 96] = (int8_t)((int)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32);
            }
            w += 128; ql += 64; qh += 32;
        }
    }
}
inline float dotQ4KRow(const KRowU& u, size_t NB, const int8_t* a, const float* da, const int16_t* bs) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        const int8_t* w = &u.w[b * 256]; const int8_t* ab = a + b * 256; const int16_t* bb = bs + b * 16;
        int32_t sumi = 0, summ = 0;
        for (int sb = 0; sb < 8; sb++) {
            int32_t isum = 0;
            for (int i = 0; i < 32; i++) isum += (int32_t)w[sb * 32 + i] * (int32_t)ab[sb * 32 + i];
            sumi += (int32_t)u.sc[b * 8 + sb] * isum;
            summ += (int32_t)u.mn[b * 8 + sb] * ((int32_t)bb[2 * sb] + (int32_t)bb[2 * sb + 1]);
        }
        acc += da[b] * (u.d[b] * (float)sumi - u.dmin[b] * (float)summ);
    }
    return acc;
}
inline float dotQ6KRow(const KRowU& u, size_t NB, const int8_t* a, const float* da) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        const int8_t* w = &u.w[b * 256]; const int8_t* ab = a + b * 256;
        int32_t total = 0;
        for (int j = 0; j < 16; j++) {
            int32_t isum = 0;
            for (int i = 0; i < 16; i++) isum += (int32_t)w[j * 16 + i] * (int32_t)ab[j * 16 + i];
            total += (int32_t)(int8_t)u.sc[b * 16 + j] * isum;
        }
        acc += da[b] * u.d[b] * (float)total;
    }
    return acc;
}


// ── AVX2 kernels (x86-64 only) ──────────────────────────────────────────────
// The integer sums are exact, and the float steps are the same operations in the same order as
// the scalar code, so these return BIT-IDENTICAL results; they are only faster. They are used
// when the CPU reports AVX2 (checked at run time); qt_set_simd(false) forces the scalar path.
#if defined(BT_X86)
inline bool detectAvx2() {
#if defined(_MSC_VER)
    int info[4];
    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuid(info, 1);
    const bool osxsave = (info[2] & (1 << 27)) != 0, avx = (info[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) return false;
    if ((_xgetbv(0) & 6) != 6) return false;
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
#else
    return __builtin_cpu_supports("avx2");
#endif
}
#endif
inline bool& simdEnabledCell() { static bool v = true; return v; }
// NEON is part of every ARM64 CPU, so on aarch64 the fast path is always available (unless disabled).
inline bool useNeon() {
#if defined(__aarch64__)
    return simdEnabledCell();
#else
    return false;
#endif
}
inline bool useAvx2() {
#if defined(BT_X86)
    static const bool has = detectAvx2();
    return has && simdEnabledCell();
#else
    return false;
#endif
}
#if defined(BT_X86)
BT_AVX2 inline int32_t hsumI32(__m256i v) {
    __m128i s = _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4E));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xB1));
    return _mm_cvtsi128_si32(s);
}
BT_AVX2 inline void unpackQ4K_avx2(const uint8_t* rp, size_t NB, KRowU& u) {
    u.w.resize(NB * 256); u.sc.resize(NB * 8); u.mn.resize(NB * 8); u.d.resize(NB); u.dmin.resize(NB);
    const __m256i m4 = _mm256_set1_epi8(0x0F);
    for (size_t b = 0; b < NB; b++) {
        const uint8_t* blk = rp + b * 144;
        u.d[b] = halfToFloat(rd16(blk)); u.dmin[b] = halfToFloat(rd16(blk + 2));
        const uint8_t* sc = blk + 4; const uint8_t* qs = blk + 16;
        int8_t* w = &u.w[b * 256];
        for (int j = 0; j < 4; j++) {
            k4ScaleMin(2 * j, sc, u.sc[b * 8 + 2 * j], u.mn[b * 8 + 2 * j]);
            k4ScaleMin(2 * j + 1, sc, u.sc[b * 8 + 2 * j + 1], u.mn[b * 8 + 2 * j + 1]);
            const __m256i x = _mm256_loadu_si256((const __m256i*)qs);
            _mm256_storeu_si256((__m256i*)w, _mm256_and_si256(x, m4));
            _mm256_storeu_si256((__m256i*)(w + 32), _mm256_and_si256(_mm256_srli_epi16(x, 4), m4));
            qs += 32; w += 64;
        }
    }
}
BT_AVX2 inline float dotQ4KRow_avx2(const KRowU& u, size_t NB, const int8_t* a, const float* da, const int16_t* bs) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        const int8_t* w = &u.w[b * 256]; const int8_t* ab = a + b * 256; const int16_t* bb = bs + b * 16;
        __m256i accv = _mm256_setzero_si256();
        int32_t summ = 0;
        for (int sb = 0; sb < 8; sb++) {
            const __m256i wv = _mm256_loadu_si256((const __m256i*)(w + sb * 32));      // u8 0..15
            const __m256i av = _mm256_loadu_si256((const __m256i*)(ab + sb * 32));     // s8
            const __m256i p = _mm256_maddubs_epi16(wv, av);                            // 16 x s16, |.| <= 3810
            const __m256i sv = _mm256_set1_epi16((short)u.sc[b * 8 + sb]);
            accv = _mm256_add_epi32(accv, _mm256_madd_epi16(sv, p));
            summ += (int32_t)u.mn[b * 8 + sb] * ((int32_t)bb[2 * sb] + (int32_t)bb[2 * sb + 1]);
        }
        const int32_t sumi = hsumI32(accv);
        acc += da[b] * (u.d[b] * (float)sumi - u.dmin[b] * (float)summ);
    }
    return acc;
}
BT_AVX2 inline float dotQ6KRow_avx2(const KRowU& u, size_t NB, const int8_t* a, const float* da, const int16_t* bs) {
    float acc = 0.f;
    const __m256i c32 = _mm256_set1_epi8(32);
    for (size_t b = 0; b < NB; b++) {
        const int8_t* w = &u.w[b * 256]; const int8_t* ab = a + b * 256; const int16_t* bb = bs + b * 16;
        __m256i accv = _mm256_setzero_si256();
        int32_t corr = 0;
        for (int k = 0; k < 8; k++) {
            const int8_t s0 = (int8_t)u.sc[b * 16 + 2 * k], s1 = (int8_t)u.sc[b * 16 + 2 * k + 1];
            const __m256i wu = _mm256_add_epi8(_mm256_loadu_si256((const __m256i*)(w + k * 32)), c32);   // u8 0..63
            const __m256i av = _mm256_loadu_si256((const __m256i*)(ab + k * 32));
            const __m256i p = _mm256_maddubs_epi16(wu, av);                                              // |.| <= 16002
            const __m256i sv = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_set1_epi16((short)s0)), _mm_set1_epi16((short)s1), 1);
            accv = _mm256_add_epi32(accv, _mm256_madd_epi16(sv, p));
            corr += (int32_t)s0 * (int32_t)bb[2 * k] + (int32_t)s1 * (int32_t)bb[2 * k + 1];
        }
        const int32_t total = hsumI32(accv) - 32 * corr;      // (w+32)*a summed, minus 32 * sum(a)
        acc += da[b] * u.d[b] * (float)total;
    }
    return acc;
}
// int32x8 partial sums of one 32-element group
BT_AVX2 inline __m256i q80group(const uint8_t* bp, const int8_t* a, __m256i ones) {
    const __m256i w = _mm256_loadu_si256((const __m256i*)(bp + 2));
    const __m256i av = _mm256_loadu_si256((const __m256i*)a);
    const __m256i p = _mm256_maddubs_epi16(_mm256_sign_epi8(w, w), _mm256_sign_epi8(av, w));
    return _mm256_madd_epi16(p, ones);
}
BT_AVX2 inline __m256i q40group(const uint8_t* bp, const int8_t* a, __m256i ones) {
    const __m128i m4 = _mm_set1_epi8(0x0F);
    const __m128i x = _mm_loadu_si128((const __m128i*)(bp + 2));
    const __m128i lo = _mm_and_si128(x, m4), hi = _mm_and_si128(_mm_srli_epi16(x, 4), m4);
    const __m256i w = _mm256_sub_epi8(_mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1), _mm256_set1_epi8(8));
    const __m256i av = _mm256_loadu_si256((const __m256i*)a);
    const __m256i p = _mm256_maddubs_epi16(_mm256_sign_epi8(w, w), _mm256_sign_epi8(av, w));
    return _mm256_madd_epi16(p, ones);
}
// Four groups share one horizontal reduction (hadd tree). The integer sums are exact, and the
// float accumulation below is the scalar code's order exactly, so the result is bit-identical.
template <int BLK, bool Q4>
BT_AVX2 inline float dotQ0Row_avx2(const uint8_t* rp, size_t G, const int8_t* xr, const float* xs) {
    float acc = 0.f;
    const __m256i ones = _mm256_set1_epi16(1);
    size_t g = 0;
    for (; g + 4 <= G; g += 4) {
        __m256i s[4];
        float sw[4];
        for (int i = 0; i < 4; i++) {
            const uint8_t* bp = rp + (g + i) * BLK;
            sw[i] = halfToFloat(rd16(bp));
            s[i] = Q4 ? q40group(bp, xr + (g + i) * 32, ones) : q80group(bp, xr + (g + i) * 32, ones);
        }
        const __m256i h01 = _mm256_hadd_epi32(s[0], s[1]), h23 = _mm256_hadd_epi32(s[2], s[3]);
        const __m256i h = _mm256_hadd_epi32(h01, h23);
        const __m128i tot = _mm_add_epi32(_mm256_castsi256_si128(h), _mm256_extracti128_si256(h, 1));
        alignas(16) int32_t sums[4];
        _mm_store_si128((__m128i*)sums, tot);
        for (int i = 0; i < 4; i++) acc += (float)sums[i] * xs[g + i] * sw[i];
    }
    for (; g < G; g++) {
        const uint8_t* bp = rp + g * BLK;
        const float sw = halfToFloat(rd16(bp));
        const __m256i v = Q4 ? q40group(bp, xr + g * 32, ones) : q80group(bp, xr + g * 32, ones);
        acc += (float)hsumI32(v) * xs[g] * sw;
    }
    return acc;
}
inline float dotQ80Row_avx2(const uint8_t* rp, size_t G, const int8_t* xr, const float* xs) { return dotQ0Row_avx2<34, false>(rp, G, xr, xs); }
inline float dotQ40Row_avx2(const uint8_t* rp, size_t G, const int8_t* xr, const float* xs) { return dotQ0Row_avx2<18, true>(rp, G, xr, xs); }
#endif

// Rows [0, nrows) of a weight matrix whose bytes start at `base` (rowB bytes per row)
// -> columns n0 .. n0+nrows-1 of y[M, N]. Parallel over groups of 8 rows; each output
// element is written by exactly one task, so the result does not depend on the thread count.
inline void matmulRows(size_t ty, const uint8_t* base, size_t nrows, size_t rowB, size_t K, size_t per, size_t blk,
                       const ActPrep& A, std::vector<float>& y, size_t N, size_t n0) {
    const size_t M = A.M, G = K / 32, NB = K / 256;
    const bool q8k = !A.kq.empty();
    const bool avx2 = useAvx2();
    const bool neon = useNeon();
    const size_t CH = 8, nChunks = (nrows + CH - 1) / CH;
    parallelFor(nChunks, [&](size_t c) {
        std::vector<float> row;
        KRowU ku;
        const bool floatPath = !usesInt32Groups(ty) && !q8k;
        if (floatPath) row.resize(K);
        const size_t r1 = std::min(nrows, (c + 1) * CH);
        for (size_t r = c * CH; r < r1; r++) {
            const uint8_t* rp = base + r * rowB;
            const size_t n = n0 + r;
            if (usesInt32Groups(ty)) {
                for (size_t m = 0; m < M; m++) {
                    const int8_t* xr = &A.xq[m * K];
#if defined(__aarch64__)
                    if (neon) {
                        y[m * N + n] = (ty == 8) ? qneon::q0Row<34, false>(rp, G, xr, &A.xs[m * G], halfToFloat)
                                                 : qneon::q0Row<18, true>(rp, G, xr, &A.xs[m * G], halfToFloat);
                        continue;
                    }
#endif
#if defined(BT_X86)
                    if (avx2) {
                        y[m * N + n] = (ty == 8) ? dotQ80Row_avx2(rp, G, xr, &A.xs[m * G]) : dotQ40Row_avx2(rp, G, xr, &A.xs[m * G]);
                        continue;
                    }
#endif
                    float acc = 0.f;
                    if (ty == 8) {
                        for (size_t g = 0; g < G; g++) {
                            const uint8_t* bp = rp + g * 34;
                            const float sw = halfToFloat(rd16(bp));
                            const int8_t* wq = (const int8_t*)(bp + 2);
                            int32_t sum = 0;
                            for (size_t i = 0; i < 32; i++) sum += (int32_t)xr[g * 32 + i] * (int32_t)wq[i];
                            acc += (float)sum * A.xs[m * G + g] * sw;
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
                            acc += (float)sum * A.xs[m * G + g] * sw;
                        }
                    }
                    y[m * N + n] = acc;
                }
            } else if (q8k) {
#if defined(__aarch64__)
                if (neon) {
                    if (ty == 12) unpackQ4K(rp, NB, ku); else unpackQ6K(rp, NB, ku);
                    for (size_t m = 0; m < M; m++) {
                        const int8_t* aq = &A.kq[m * K];
                        y[m * N + n] = (ty == 12)
                            ? qneon::q4KRow(ku.w.data(), ku.sc.data(), ku.mn.data(), ku.d.data(), ku.dmin.data(), NB, aq, &A.kd[m * NB], &A.kb[m * (K / 16)])
                            : qneon::q6KRow(ku.w.data(), ku.sc.data(), ku.d.data(), NB, aq, &A.kd[m * NB]);
                    }
                    continue;
                }
#endif
#if defined(BT_X86)
                if (avx2) {
                    if (ty == 12) unpackQ4K_avx2(rp, NB, ku); else unpackQ6K(rp, NB, ku);
                    for (size_t m = 0; m < M; m++) {
                        const int8_t* aq = &A.kq[m * K];
                        y[m * N + n] = (ty == 12) ? dotQ4KRow_avx2(ku, NB, aq, &A.kd[m * NB], &A.kb[m * (K / 16)])
                                                  : dotQ6KRow_avx2(ku, NB, aq, &A.kd[m * NB], &A.kb[m * (K / 16)]);
                    }
                    continue;
                }
#endif
                if (ty == 12) unpackQ4K(rp, NB, ku); else unpackQ6K(rp, NB, ku);
                for (size_t m = 0; m < M; m++) {
                    const int8_t* aq = &A.kq[m * K];
                    y[m * N + n] = (ty == 12) ? dotQ4KRow(ku, NB, aq, &A.kd[m * NB], &A.kb[m * (K / 16)])
                                              : dotQ6KRow(ku, NB, aq, &A.kd[m * NB]);
                }
            } else {
                for (size_t b = 0; b < K / per; b++) decodeBlock(ty, rp + b * blk, &row[b * per]);
                for (size_t m = 0; m < M; m++) {
                    const float* xr = &A.x[m * K];
                    // eight independent partial sums: a single running sum is a serial dependency the
                    // compiler cannot vectorize. The order is fixed, so the result is deterministic.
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
}

inline Value finishY(const std::vector<float>& y, size_t M, size_t N, bool f32, const char* who) {
    ArrayPtr out = makeArray({M, N}, f32 ? DType::F32 : DType::F64, who, false);
    if (f32) { float* o = out->ptr<float>(); for (size_t i = 0; i < M * N; i++) o[i] = y[i]; }
    else { double* o = out->ptr<double>(); for (size_t i = 0; i < M * N; i++) o[i] = (double)y[i]; }
    return wrap(out);
}

// timing of the streaming kernel: how long the compute side waited for the disk
struct StreamStats { double ioWaitMs = 0, computeMs = 0, bytes = 0; };
inline StreamStats& streamStats() { static StreamStats s; return s; }
inline double nowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// qt_stream_matmul(x[M,K], path, offset, type, K, N, block_bytes?, direct?, exact?) -> [M,N]
// y = x @ W^T where W is an [N, K] GGUF tensor of ggml type `type` at byte `offset` of `path`,
// read in row-blocks of at most block_bytes (default 4 MiB) through two page-aligned ping-pong
// buffers: block i+1 is read while block i is multiplied. Peak memory: 2 buffers + x + y.
// direct=true on Linux opens O_DIRECT (aligned 4096 reads, page cache bypassed) and falls back to
// buffered reads if refused; qt_stream_mode() reports which was used. Windows is always buffered.
inline Value kernel_stream_matmul(std::vector<Value> a) {
    needQ(a, 6, "qt_stream_matmul(x, path, offset, type, K, N, block_bytes?, direct?, exact?)");
    ArrayPtr X = asArray(a[0]);
    if (!a[1].isString()) throw std::runtime_error("qt_stream_matmul: path must be a string");
    const uint64_t off0 = qIndex(a[2], "qt_stream_matmul", "offset");
    const size_t ty = qIndex(a[3], "qt_stream_matmul", "type"), K = qIndex(a[4], "qt_stream_matmul", "K"), N = qIndex(a[5], "qt_stream_matmul", "N");
    size_t blockBytes = 4u << 20;
    if (a.size() > 6 && !a[6].isNull()) blockBytes = qIndex(a[6], "qt_stream_matmul", "block_bytes");
    const bool wantDirect = a.size() > 7 && !a[7].isNull() && a[7].isBool() && a[7].boolVal;
    const bool exact = a.size() > 8 && !a[8].isNull() && a[8].isBool() && a[8].boolVal;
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
    ActPrep A; prepareAct(A, x, M, K, ty, exact);
    std::vector<float> y(M * N);
    AlignedBuf b0(cap), b1(cap);
    uint8_t* bufs[2] = {b0.p, b1.p};
    auto blockLen = [&](size_t b) { return std::min(R, N - b * R) * rowB; };
    StreamStats& st = streamStats();
    const uint8_t* cur = rd.read(bufs[0], off0, blockLen(0));
    for (size_t b = 0; b < nBlocks; b++) {
        const uint8_t* nxt = nullptr; std::exception_ptr err; std::thread io;
        if (b + 1 < nBlocks)
            io = std::thread([&, b]() {
                try { nxt = rd.read(bufs[(b + 1) & 1], off0 + (uint64_t)(b + 1) * R * rowB, blockLen(b + 1)); }
                catch (...) { err = std::current_exception(); }
            });
        const double t0 = nowMs();
        matmulRows(ty, cur, std::min(R, N - b * R), rowB, K, per, blk, A, y, N, b * R);
        const double t1 = nowMs();
        if (io.joinable()) io.join();
        const double t2 = nowMs();
        st.computeMs += t1 - t0; st.ioWaitMs += t2 - t1; st.bytes += (double)blockLen(b);
        if (err) std::rethrow_exception(err);
        cur = nxt;
    }
    streamModeCell() = rd.usedDirect && !rd.usedBuffered ? "direct" : (rd.usedDirect ? "direct+buffered" : "buffered");
    return finishY(y, M, N, X->dtype == DType::F32, "qt_stream_matmul");
}
// qt_stream_stats(reset?) -> [io_wait_ms, compute_ms, bytes_read] accumulated by qt_stream_matmul
inline Value kernel_stream_stats(std::vector<Value> a) {
    StreamStats& st = streamStats();
    ArrayPtr out = makeArray({3}, DType::F64, "qt_stream_stats", false);
    double* o = out->ptr<double>(); o[0] = st.ioWaitMs; o[1] = st.computeMs; o[2] = st.bytes;
    if (!a.empty() && a[0].isBool() && a[0].boolVal) st = StreamStats();
    return wrap(out);
}

// ── memory-mapped files ─────────────────────────────────────────────────────
// A mapped GGUF costs no copy and no private memory: the weights ARE the operating system's page
// cache. The OS reads pages in on first touch, keeps what fits, and evicts under memory pressure.
struct MappedFile {
    const uint8_t* base = nullptr; size_t size = 0;
#if defined(_WIN32)
    HANDLE hf = INVALID_HANDLE_VALUE, hm = nullptr;
#else
    int fd = -1;
#endif
    ~MappedFile() {
#if defined(_WIN32)
        if (base) UnmapViewOfFile(base);
        if (hm) CloseHandle(hm);
        if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
#else
        if (base) munmap((void*)base, size);
        if (fd >= 0) ::close(fd);
#endif
    }
};
inline std::shared_ptr<MappedFile> mapFile(const std::string& path) {
    static std::map<std::string, std::weak_ptr<MappedFile>> cache;
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    auto it = cache.find(path);
    if (it != cache.end()) { if (auto sp = it->second.lock()) return sp; }
    auto m = std::make_shared<MappedFile>();
#if defined(_WIN32)
    int wl = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wp((size_t)(wl > 0 ? wl : 1), L'\0');
    if (wl > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wl);
    m->hf = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m->hf == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open '" + path + "' for mapping");
    LARGE_INTEGER sz; if (!GetFileSizeEx(m->hf, &sz)) throw std::runtime_error("cannot size '" + path + "'");
    m->size = (size_t)sz.QuadPart;
    m->hm = CreateFileMappingW(m->hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m->hm) throw std::runtime_error("CreateFileMapping failed for '" + path + "'");
    m->base = (const uint8_t*)MapViewOfFile(m->hm, FILE_MAP_READ, 0, 0, 0);
    if (!m->base) throw std::runtime_error("MapViewOfFile failed for '" + path + "' (a 64-bit address space is needed for large models)");
#else
    m->fd = ::open(path.c_str(), O_RDONLY);
    if (m->fd < 0) throw std::runtime_error("cannot open '" + path + "' for mapping");
    off_t sz = ::lseek(m->fd, 0, SEEK_END);
    if (sz <= 0) throw std::runtime_error("cannot size '" + path + "'");
    m->size = (size_t)sz;
    void* b = ::mmap(nullptr, m->size, PROT_READ, MAP_SHARED, m->fd, 0);
    if (b == MAP_FAILED) throw std::runtime_error("mmap failed for '" + path + "'");
    m->base = (const uint8_t*)b;
#endif
    cache[path] = m;
    return m;
}

// ── whole matrices held in RAM as raw GGUF blocks ("packed" mode) ───────────
// A K-quant model cannot be loaded as f32 (a 7B would need ~28 GB) but its raw Q4_K/Q6_K blocks
// are only the size of the file. These handles keep them in memory, so a matmul does no disk I/O.
inline const char* RAWMAT_TAG = "qraw";
struct RawMat { size_t K = 0, N = 0, ty = 0, per = 1, blk = 0; std::vector<uint8_t> data; std::shared_ptr<MappedFile> map; const uint8_t* ptr = nullptr; size_t nbytes = 0; };
using RawMatPtr = std::shared_ptr<RawMat>;
inline RawMatPtr asRaw(const Value& v, const char* who) {
    if (!(v.isNativeHandle() && v.handleTag() == RAWMAT_TAG && v.handle))
        throw std::runtime_error(std::string(who) + ": expected a matrix from qt_raw_load");
    return std::static_pointer_cast<RawMat>(v.handle);
}
inline std::string reprRaw(const std::shared_ptr<void>& h) {
    if (!h) return "<qraw: null>";
    const RawMat& r = *std::static_pointer_cast<RawMat>(h);
    return "<qraw type " + std::to_string(r.ty) + " [N=" + std::to_string(r.N) + ", K=" + std::to_string(r.K) + "]>";
}
inline long long lenRaw(const std::shared_ptr<void>& h) { return h ? (long long)std::static_pointer_cast<RawMat>(h)->N : 0; }

// qt_raw_load(path, offset, type, K, N, mapped?) -> handle.
// mapped=true: no copy and no private memory, the matrix IS the OS-cached file (see MappedFile).
inline Value kernel_raw_load(std::vector<Value> a) {
    needQ(a, 5, "qt_raw_load(path, offset, type, K, N, mapped?)");
    if (!a[0].isString()) throw std::runtime_error("qt_raw_load: path must be a string");
    auto r = std::make_shared<RawMat>();
    const uint64_t off = qIndex(a[1], "qt_raw_load", "offset");
    r->ty = qIndex(a[2], "qt_raw_load", "type"); r->K = qIndex(a[3], "qt_raw_load", "K"); r->N = qIndex(a[4], "qt_raw_load", "N");
    const bool mapped = a.size() > 5 && a[5].isBool() && a[5].boolVal;
    if (!ggufGeom(r->ty, r->per, r->blk)) badGgufType(r->ty, "qt_raw_load");
    if (r->K % r->per != 0) throw std::runtime_error("qt_raw_load: K is not a multiple of the type's block size");
    const size_t total = (r->K / r->per) * r->blk * r->N;
    r->nbytes = total;
    if (mapped) {
        r->map = mapFile(a[0].stringVal);
        if (off + total > r->map->size) throw std::runtime_error("qt_raw_load: the tensor runs past the end of '" + a[0].stringVal + "'");
        r->ptr = r->map->base + off;
        return Value(std::static_pointer_cast<void>(r), RAWMAT_TAG);
    }
    std::ifstream f(a[0].stringVal, std::ios::binary);
    if (!f) throw std::runtime_error("qt_raw_load: cannot open '" + a[0].stringVal + "'");
    f.seekg(0, std::ios::end);
    if (off + total > (uint64_t)f.tellg()) throw std::runtime_error("qt_raw_load: the tensor runs past the end of '" + a[0].stringVal + "'");
    f.seekg((std::streamoff)off);
    r->data.resize(total);
    size_t done = 0;
    while (done < total) {
        const size_t n = std::min<size_t>(total - done, (size_t)64 << 20);
        f.read((char*)&r->data[done], (std::streamsize)n);
        if ((size_t)f.gcount() != n) throw std::runtime_error("qt_raw_load: short read from '" + a[0].stringVal + "'");
        done += n;
    }
    r->ptr = r->data.data();
    return Value(std::static_pointer_cast<void>(r), RAWMAT_TAG);
}
// qt_raw_matmul(x[M,K], handle, exact?) -> [M,N]
inline Value kernel_raw_matmul(std::vector<Value> a) {
    needQ(a, 2, "qt_raw_matmul(x, handle, exact?)");
    ArrayPtr X = asArray(a[0]);
    RawMatPtr R = asRaw(a[1], "qt_raw_matmul");
    const bool exact = a.size() > 2 && !a[2].isNull() && a[2].isBool() && a[2].boolVal;
    std::vector<float> x; size_t M, Kx;
    readMat(*X, x, M, Kx, "qt_raw_matmul");
    if (Kx != R->K) throw std::runtime_error("qt_raw_matmul: x has " + std::to_string(Kx) + " columns but K = " + std::to_string(R->K));
    ActPrep A; prepareAct(A, x, M, R->K, R->ty, exact);
    std::vector<float> y(M * R->N);
    matmulRows(R->ty, R->ptr, R->N, (R->K / R->per) * R->blk, R->K, R->per, R->blk, A, y, R->N, 0);
    return finishY(y, M, R->N, X->dtype == DType::F32, "qt_raw_matmul");
}
// qt_raw_rows(handle, ids) -> [len(ids), K] dequantized rows (embedding lookup)
inline Value kernel_raw_rows(std::vector<Value> a) {
    needQ(a, 2, "qt_raw_rows(handle, ids)");
    RawMatPtr R = asRaw(a[0], "qt_raw_rows");
    ArrayPtr I = asArray(a[1]);
    const size_t T = I->size(), rowB = (R->K / R->per) * R->blk;
    ArrayPtr out = makeArray({T, R->K}, DType::F32, "qt_raw_rows", false);
    float* o = out->ptr<float>();
    for (size_t t = 0; t < T; t++) {
        const double d = getAsDouble(*I, flatOffset(*I, I->shape.size() == 1 ? std::vector<size_t>{t} : std::vector<size_t>{t / I->shape[1], t % I->shape[1]}));
        if (d < 0 || (size_t)d >= R->N) throw std::runtime_error("qt_raw_rows: row " + std::to_string((long long)d) + " is out of range for N = " + std::to_string(R->N));
        const uint8_t* rp = R->ptr + (size_t)d * rowB;
        for (size_t b = 0; b < R->K / R->per; b++) decodeBlock(R->ty, rp + b * R->blk, o + t * R->K + b * R->per);
    }
    return wrap(out);
}
inline Value kernel_raw_nbytes(std::vector<Value> a) {
    needQ(a, 1, "qt_raw_nbytes(handle)");
    return Value((double)asRaw(a[0], "qt_raw_nbytes")->nbytes);
}

// ── attention with a persistent KV cache ────────────────────────────────────
// The per-head work of a decoder layer (RoPE on q and k, appending to the cache, causal softmax
// attention with grouped-query heads) as one native call, so a token costs a handful of
// interpreter calls per layer instead of hundreds. The cache is preallocated and grows by
// doubling; keys are stored AFTER RoPE, positions are absolute, and appending is in place.
inline const char* KV_TAG = "kvcache";
struct KVCache { size_t nkv = 0, hd = 0, cap = 0, len = 0; std::vector<float> k, v; };
using KVPtr = std::shared_ptr<KVCache>;
inline KVPtr asKV(const Value& v, const char* who) {
    if (!(v.isNativeHandle() && v.handleTag() == KV_TAG && v.handle)) throw std::runtime_error(std::string(who) + ": expected a cache from qt_kv_new");
    return std::static_pointer_cast<KVCache>(v.handle);
}
inline std::string reprKV(const std::shared_ptr<void>& h) {
    if (!h) return "<kvcache: null>";
    const KVCache& c = *std::static_pointer_cast<KVCache>(h);
    return "<kvcache len=" + std::to_string(c.len) + " cap=" + std::to_string(c.cap) + ">";
}
inline long long lenKV(const std::shared_ptr<void>& h) { return h ? (long long)std::static_pointer_cast<KVCache>(h)->len : 0; }

// qt_kv_new(n_kv_heads, head_dim, capacity?) -> cache
inline Value kernel_kv_new(std::vector<Value> a) {
    needQ(a, 2, "qt_kv_new(n_kv_heads, head_dim, capacity?)");
    auto c = std::make_shared<KVCache>();
    c->nkv = qIndex(a[0], "qt_kv_new", "n_kv_heads"); c->hd = qIndex(a[1], "qt_kv_new", "head_dim");
    if (c->nkv == 0 || c->hd == 0 || c->hd % 2 != 0) throw std::runtime_error("qt_kv_new: n_kv_heads must be > 0 and head_dim a positive even number");
    c->cap = (a.size() > 2 && !a[2].isNull()) ? qIndex(a[2], "qt_kv_new", "capacity") : 512;
    if (c->cap == 0) c->cap = 1;
    c->k.assign(c->cap * c->nkv * c->hd, 0.f); c->v.assign(c->cap * c->nkv * c->hd, 0.f);
    return Value(std::static_pointer_cast<void>(c), KV_TAG);
}
inline Value kernel_kv_len(std::vector<Value> a) { needQ(a, 1, "qt_kv_len(cache)"); return Value((double)asKV(a[0], "qt_kv_len")->len); }
// qt_kv_truncate(cache, n): forget every position >= n (a rejected speculative draft)
inline Value kernel_kv_truncate(std::vector<Value> a) {
    needQ(a, 2, "qt_kv_truncate(cache, n)");
    KVPtr c = asKV(a[0], "qt_kv_truncate");
    const size_t n = qIndex(a[1], "qt_kv_truncate", "n");
    if (n < c->len) c->len = n;
    return Value((double)c->len);
}
inline float dotN(const float* a, const float* b, size_t n) {
    float s0 = 0.f, s1 = 0.f, s2 = 0.f, s3 = 0.f, s4 = 0.f, s5 = 0.f, s6 = 0.f, s7 = 0.f;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        s0 += a[i] * b[i];         s1 += a[i + 1] * b[i + 1]; s2 += a[i + 2] * b[i + 2]; s3 += a[i + 3] * b[i + 3];
        s4 += a[i + 4] * b[i + 4]; s5 += a[i + 5] * b[i + 5]; s6 += a[i + 6] * b[i + 6]; s7 += a[i + 7] * b[i + 7];
    }
    float s = ((s0 + s1) + (s2 + s3)) + ((s4 + s5) + (s6 + s7));
    for (; i < n; i++) s += a[i] * b[i];
    return s;
}
// qt_attention(q[T, nh*hd], k[T, nkv*hd], v[T, nkv*hd], cache, position, n_heads, rope_base) -> ctx[T, nh*hd]
// q, k, v are the raw projections (before RoPE). `position` must equal the cache length.
inline Value kernel_attention(std::vector<Value> a) {
    needQ(a, 7, "qt_attention(q, k, v, cache, position, n_heads, rope_base)");
    ArrayPtr Q = asArray(a[0]), Kn = asArray(a[1]), Vn = asArray(a[2]);
    KVPtr c = asKV(a[3], "qt_attention");
    const size_t pos0 = qIndex(a[4], "qt_attention", "position"), nh = qIndex(a[5], "qt_attention", "n_heads");
    if (!a[6].isNumber()) throw std::runtime_error("qt_attention: rope_base must be a number");
    const double base = a[6].numberVal;
    std::vector<float> q, k, v; size_t T, qc, T2, kc, T3, vc;
    readMat(*Q, q, T, qc, "qt_attention"); readMat(*Kn, k, T2, kc, "qt_attention"); readMat(*Vn, v, T3, vc, "qt_attention");
    const size_t hd = c->hd, nkv = c->nkv;
    if (nh == 0 || nh % nkv != 0) throw std::runtime_error("qt_attention: n_heads must be a multiple of the cache's n_kv_heads");
    if (qc != nh * hd || kc != nkv * hd || vc != nkv * hd || T2 != T || T3 != T)
        throw std::runtime_error("qt_attention: shapes do not match (q " + std::to_string(T) + "x" + std::to_string(qc) + ", k " + std::to_string(T2) + "x" + std::to_string(kc) + ", expected widths " +
            std::to_string(nh * hd) + " and " + std::to_string(nkv * hd) + ")");
    if (pos0 != c->len) throw std::runtime_error("qt_attention: position " + std::to_string(pos0) + " does not match the cache length " + std::to_string(c->len) + " (a cache must be fed contiguous positions)");
    const size_t need = pos0 + T;
    if (need > c->cap) {
        size_t nc = c->cap; while (nc < need) nc *= 2;
        c->k.resize(nc * nkv * hd, 0.f); c->v.resize(nc * nkv * hd, 0.f); c->cap = nc;
    }
    // RoPE (rotate-half): theta_i = base^(-2i/hd). Tables for the T new positions, in double then float.
    const size_t half = hd / 2;
    std::vector<float> cs(T * half), sn(T * half);
    for (size_t t = 0; t < T; t++)
        for (size_t i = 0; i < half; i++) {
            const double ang = (double)(pos0 + t) * std::pow(base, -2.0 * (double)i / (double)hd);
            cs[t * half + i] = (float)std::cos(ang); sn[t * half + i] = (float)std::sin(ang);
        }
    auto rot = [&](float* vec, size_t t) {
        for (size_t i = 0; i < half; i++) {
            const float x1 = vec[i], x2 = vec[i + half];
            vec[i] = x1 * cs[t * half + i] - x2 * sn[t * half + i];
            vec[i + half] = x2 * cs[t * half + i] + x1 * sn[t * half + i];
        }
    };
    const size_t kvw = nkv * hd;
    for (size_t t = 0; t < T; t++) {
        for (size_t g = 0; g < nkv; g++) rot(&k[t * kvw + g * hd], t);
        for (size_t h = 0; h < nh; h++) rot(&q[t * qc + h * hd], t);
        std::memcpy(&c->k[(pos0 + t) * kvw], &k[t * kvw], kvw * sizeof(float));
        std::memcpy(&c->v[(pos0 + t) * kvw], &v[t * kvw], kvw * sizeof(float));
    }
    c->len = need;
    const float scale = 1.0f / std::sqrt((float)hd);
    const size_t group = nh / nkv;
    std::vector<float> ctx(T * qc);
    const size_t tasks = T * nh;
    parallelFor(tasks, [&](size_t task) {
        const size_t t = task / nh, h = task % nh, g = h / group;
        const size_t S = pos0 + t + 1;                       // causal: keys 0 .. pos
        std::vector<float> sc(S);
        const float* qr = &q[t * qc + h * hd];
        float mx = -INFINITY;
        for (size_t j = 0; j < S; j++) { sc[j] = dotN(qr, &c->k[j * kvw + g * hd], hd) * scale; if (sc[j] > mx) mx = sc[j]; }
        float sum = 0.f;
        for (size_t j = 0; j < S; j++) { sc[j] = std::exp(sc[j] - mx); sum += sc[j]; }
        const float inv = 1.0f / sum;
        float* o = &ctx[t * qc + h * hd];
        for (size_t d = 0; d < hd; d++) o[d] = 0.f;
        for (size_t j = 0; j < S; j++) {
            const float w = sc[j] * inv; const float* vr = &c->v[j * kvw + g * hd];
            for (size_t d = 0; d < hd; d++) o[d] += w * vr[d];
        }
    });
    return finishY(ctx, T, qc, true, "qt_attention");
}

// ── helpers for desktop apps ────────────────────────────────────────────────
// qt_pick_file(title?, description?, pattern?) -> path | null   (Windows: the native Open dialog,
//   owned by the foreground window so it appears on top; null if cancelled or not on Windows)
inline Value kernel_pick_file(std::vector<Value> a) {
#if defined(_WIN32)
    auto w = [](const std::string& u) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, nullptr, 0);
        std::wstring r((size_t)(n > 0 ? n : 1), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, &r[0], n);
        r.resize(wcslen(r.c_str()));
        return r;
    };
    const std::string title = a.size() > 0 && a[0].isString() ? a[0].stringVal : "Choose a file";
    const std::string desc  = a.size() > 1 && a[1].isString() ? a[1].stringVal : "GGUF models (*.gguf)";
    const std::string pat   = a.size() > 2 && a[2].isString() ? a[2].stringVal : "*.gguf";
    std::wstring filter = w(desc); filter.push_back(L'\0'); filter += w(pat); filter.push_back(L'\0');
    filter += L"All files (*.*)"; filter.push_back(L'\0'); filter += L"*.*"; filter.push_back(L'\0');
    typedef BOOL (WINAPI *PFN)(LPOPENFILENAMEW);
    HMODULE lib = LoadLibraryW(L"comdlg32.dll");
    if (!lib) return Value();
    PFN fn = (PFN)GetProcAddress(lib, "GetOpenFileNameW");
    if (!fn) return Value();
    std::vector<wchar_t> file(32768, L'\0');
    const std::wstring wt = w(title);
    OPENFILENAMEW ofn; std::memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetForegroundWindow();
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = file.data(); ofn.nMaxFile = (DWORD)file.size();
    ofn.lpstrTitle = wt.c_str();
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!fn(&ofn)) return Value();
    const int n = WideCharToMultiByte(CP_UTF8, 0, file.data(), -1, nullptr, 0, nullptr, nullptr);
    std::string out((size_t)(n > 0 ? n : 1), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, file.data(), -1, &out[0], n, nullptr, nullptr);
    out.resize(std::strlen(out.c_str()));
    return Value(out);
#else
    (void)a;
    return Value();
#endif
}

// qt_list_files(dir, extension, depth?) -> [{path, name, size}] (extension like ".gguf", case-insensitive;
//   looks `depth` folders deep, default 2; at most 500 entries; a missing folder gives an empty list)
inline Value kernel_list_files(std::vector<Value> a) {
    needQ(a, 2, "qt_list_files(dir, extension, depth?)");
    if (!a[0].isString() || !a[1].isString()) throw std::runtime_error("qt_list_files: dir and extension must be strings");
    const int maxDepth = (a.size() > 2 && a[2].isNumber()) ? (int)a[2].numberVal : 2;
    std::string ext = a[1].stringVal;
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    std::vector<Value> out;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::u8path(a[0].stringVal);
    if (!fs::is_directory(root, ec)) return Value(out);
    std::vector<std::pair<fs::path, int>> stack{{root, 0}};
    while (!stack.empty() && out.size() < 500) {
        auto [dir, depth] = stack.back(); stack.pop_back();
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end && out.size() < 500; it.increment(ec)) {
            std::error_code e2;
            if (it->is_directory(e2)) { if (depth + 1 < maxDepth) stack.push_back({it->path(), depth + 1}); continue; }
            std::string name = it->path().filename().u8string();
            std::string low = name;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            if (low.size() < ext.size() || low.compare(low.size() - ext.size(), ext.size(), ext) != 0) continue;
            ObjectMap m;
            m["path"] = Value(it->path().u8string());
            m["name"] = Value(name);
            m["size"] = Value((double)it->file_size(e2));
            out.push_back(Value(std::move(m)));
        }
    }
    return Value(std::move(out));
}
// qt_mkdir(path) -> true if the folder exists afterwards
inline Value kernel_mkdir(std::vector<Value> a) {
    needQ(a, 1, "qt_mkdir(path)");
    if (!a[0].isString()) throw std::runtime_error("qt_mkdir: path must be a string");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(a[0].stringVal), ec);
    return Value(std::filesystem::is_directory(std::filesystem::u8path(a[0].stringVal), ec));
}

// qt_set_simd(on) -> previous setting; qt_simd() -> "avx2" or "scalar" (what the kernels will use now)
inline Value kernel_set_simd(std::vector<Value> a) {
    const bool prev = simdEnabledCell();
    if (!a.empty() && a[0].isBool()) simdEnabledCell() = a[0].boolVal;
    return Value(prev);
}
inline Value kernel_simd(std::vector<Value>) {
#if defined(__aarch64__)
    return Value(std::string(useNeon() ? "neon" : "scalar"));
#else
    return Value(std::string(useAvx2() ? "avx2" : "scalar"));
#endif
}

// qt_sysinfo() -> [total_ram_mb, available_ram_mb, logical_cores]; 0 where unknown
inline Value kernel_sysinfo(std::vector<Value>) {
    ArrayPtr out = makeArray({3}, DType::I64, "qt_sysinfo");
    int64_t* o = out->ptr<int64_t>(); o[0] = o[1] = 0; o[2] = (int64_t)std::thread::hardware_concurrency();
#if defined(_WIN32)
    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) { o[0] = (int64_t)(ms.ullTotalPhys >> 20); o[1] = (int64_t)(ms.ullAvailPhys >> 20); }
#elif defined(_SC_PHYS_PAGES)
    const long ps = sysconf(_SC_PAGESIZE), pp = sysconf(_SC_PHYS_PAGES), ap = sysconf(_SC_AVPHYS_PAGES);
    if (ps > 0 && pp > 0) o[0] = (int64_t)((double)pp * ps / 1048576.0);
    if (ps > 0 && ap > 0) o[1] = (int64_t)((double)ap * ps / 1048576.0);
#endif
    return wrap(out);
}

inline Value kernel_stream_mode(std::vector<Value>) { return Value(streamModeCell()); }

// ── console I/O for interactive apps ────────────────────────────────────────
// Bantu has no way to read a line from stdin or to print without a newline.
// qt_stdin_line() -> string | null at EOF   (trailing \r\n stripped)
// qt_out(text)                              (no newline, flushed immediately)
// qt_console_utf8()                         (Windows: switch the console to UTF-8; else no-op)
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
    registerHandleRepr(KV_TAG, &reprKV);
    registerHandleLen(KV_TAG, &lenKV);
    registerHandleRepr(RAWMAT_TAG, &reprRaw);
    registerHandleLen(RAWMAT_TAG, &lenRaw);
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
    define("qt_stream_stats", kernel_stream_stats);
    define("qt_raw_load",     kernel_raw_load);
    define("qt_raw_matmul",   kernel_raw_matmul);
    define("qt_raw_rows",     kernel_raw_rows);
    define("qt_raw_nbytes",   kernel_raw_nbytes);
    define("qt_sysinfo",      kernel_sysinfo);
    define("qt_pick_file",    kernel_pick_file);
    define("qt_list_files",   kernel_list_files);
    define("qt_mkdir",        kernel_mkdir);
    define("qt_kv_new",       kernel_kv_new);
    define("qt_kv_len",       kernel_kv_len);
    define("qt_kv_truncate",  kernel_kv_truncate);
    define("qt_attention",    kernel_attention);
    define("qt_set_simd",     kernel_set_simd);
    define("qt_simd",         kernel_simd);
    define("qt_stdin_line",   kernel_stdin_line);
    define("qt_out",          kernel_out);
    define("qt_console_utf8", kernel_console_utf8);
}

} // namespace quant
} // namespace numba
