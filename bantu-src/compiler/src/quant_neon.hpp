// ═════════════════════════════════════════════════════════════════════════════
//  quant_neon.hpp — ARM64 NEON dot products for the quantized row kernels.
//
//  Standalone (no Bantu types) so it can be tested alone under QEMU. Used by quant_native.hpp on
//  aarch64. Every function here does the SAME integer sums and the SAME float operations, in the
//  same order, as the scalar code it replaces, so the results are bit-identical to it (tested in
//  tests/qneon_test.cpp). Integer sums are exact; the only float steps are the per-group
//  (float)sum * scale * weight_scale products, done in the scalar order.
// ═════════════════════════════════════════════════════════════════════════════
#pragma once
#if defined(__aarch64__)
#include <arm_neon.h>
#include <cstddef>
#include <cstdint>

namespace numba {
namespace qneon {

// Σ a[i]·w[i] over 32 int8 lanes. |a| <= 127 (activations are clamped), so the two products summed
// into any int16 lane (<= 2·128·127 = 32512) cannot overflow.
inline int32_t dot32(int8x16_t a0, int8x16_t a1, int8x16_t w0, int8x16_t w1) {
    int16x8_t p0 = vmull_s8(vget_low_s8(a0), vget_low_s8(w0));
    p0 = vmlal_s8(p0, vget_high_s8(a0), vget_high_s8(w0));
    int16x8_t p1 = vmull_s8(vget_low_s8(a1), vget_low_s8(w1));
    p1 = vmlal_s8(p1, vget_high_s8(a1), vget_high_s8(w1));
    int32x4_t s = vpaddlq_s16(p0);
    s = vpadalq_s16(s, p1);
    return vaddvq_s32(s);
}
// Σ a[i]·w[i] over 16 int8 lanes.
inline int32_t dot16(int8x16_t a, int8x16_t w) {
    int16x8_t p = vmull_s8(vget_low_s8(a), vget_low_s8(w));
    p = vmlal_s8(p, vget_high_s8(a), vget_high_s8(w));
    return vaddvq_s32(vpaddlq_s16(p));
}

// One row of a Q8_0 (BLK=34, Q4=false) or Q4_0 (BLK=18, Q4=true) weight matrix against one
// int8-activation row: groups of 32, per group (float)sum · xs[g] · ws[g], accumulated in order.
template <int BLK, bool Q4>
inline float q0Row(const uint8_t* rp, size_t G, const int8_t* xr, const float* xs, float (*h2f)(uint16_t)) {
    float acc = 0.f;
    const uint8x16_t m4 = vdupq_n_u8(0x0F);
    const int8x16_t c8 = vdupq_n_s8(8);
    for (size_t g = 0; g < G; g++) {
        const uint8_t* bp = rp + g * BLK;
        const float sw = h2f((uint16_t)(bp[0] | (bp[1] << 8)));
        const int8x16_t a0 = vld1q_s8(xr + g * 32), a1 = vld1q_s8(xr + g * 32 + 16);
        int8x16_t w0, w1;
        if (Q4) {
            const uint8x16_t x = vld1q_u8(bp + 2);
            w0 = vsubq_s8(vreinterpretq_s8_u8(vandq_u8(x, m4)), c8);          // low nibbles -> elements 0..15
            w1 = vsubq_s8(vreinterpretq_s8_u8(vshrq_n_u8(x, 4)), c8);         // high nibbles -> 16..31
        } else {
            w0 = vld1q_s8((const int8_t*)(bp + 2));
            w1 = vld1q_s8((const int8_t*)(bp + 18));
        }
        const int32_t sum = dot32(a0, a1, w0, w1);
        acc += (float)sum * xs[g] * sw;
    }
    return acc;
}

// One row of a Q4_K weight matrix (unpacked to int8 values 0..15 with per-sub-block scale/min), against
// one row of int8 activations (256-blocks, with the per-16 sums bs). Mirrors dotQ4KRow in the scalar code.
inline float q4KRow(const int8_t* w, const uint8_t* sc, const uint8_t* mn, const float* d, const float* dmin,
                    size_t NB, const int8_t* a, const float* da, const int16_t* bs) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        const int8_t* wb = w + b * 256; const int8_t* ab = a + b * 256; const int16_t* bb = bs + b * 16;
        int32_t sumi = 0, summ = 0;
        for (int sb = 0; sb < 8; sb++) {
            const int32_t isum = dot32(vld1q_s8(ab + sb * 32), vld1q_s8(ab + sb * 32 + 16),
                                       vld1q_s8(wb + sb * 32), vld1q_s8(wb + sb * 32 + 16));
            sumi += (int32_t)sc[b * 8 + sb] * isum;
            summ += (int32_t)mn[b * 8 + sb] * ((int32_t)bb[2 * sb] + (int32_t)bb[2 * sb + 1]);
        }
        acc += da[b] * (d[b] * (float)sumi - dmin[b] * (float)summ);
    }
    return acc;
}

// One row of a Q6_K weight matrix (values -32..31, per-16 signed scales), mirrors dotQ6KRow.
inline float q6KRow(const int8_t* w, const uint8_t* sc, const float* d, size_t NB, const int8_t* a, const float* da) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        const int8_t* wb = w + b * 256; const int8_t* ab = a + b * 256;
        int32_t total = 0;
        for (int j = 0; j < 16; j++) {
            const int32_t isum = dot16(vld1q_s8(ab + j * 16), vld1q_s8(wb + j * 16));
            total += (int32_t)(int8_t)sc[b * 16 + j] * isum;
        }
        acc += da[b] * d[b] * (float)total;
    }
    return acc;
}

} // namespace qneon
} // namespace numba
#endif
