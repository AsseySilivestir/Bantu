// Checks the ARM64 NEON row kernels (quant_neon.hpp) against an independent scalar reference that is
// written straight from the GGUF block layouts. Results must be BIT-IDENTICAL.
// Build (cross): aarch64-linux-gnu-g++ -O2 -static -I ../src qneon_test.cpp -o qneon_test
// Run (QEMU):    qemu-aarch64 ./qneon_test
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>
#include "quant_neon.hpp"

using namespace numba::qneon;
static std::mt19937 rng(12345);
static int fails = 0, checks = 0;

static float h2f(uint16_t h) { __fp16 f; std::memcpy(&f, &h, 2); return (float)f; }
static uint16_t randHalf() {                      // a finite f16 in roughly [-2, 2]
    float f = std::uniform_real_distribution<float>(-2.f, 2.f)(rng);
    __fp16 hf = (__fp16)f; uint16_t h; std::memcpy(&h, &hf, 2); return h;
}
static bool same(float a, float b) { uint32_t x, y; std::memcpy(&x, &a, 4); std::memcpy(&y, &b, 4); return x == y; }
static void check(bool ok, const char* name, int trial) {
    checks++;
    if (!ok) { fails++; if (fails < 10) std::printf("  FAIL %s (trial %d)\n", name, trial); }
}

// ── scalar references, written from the format ────────────────────────────
// Q8_0 (blk 34) / Q4_0 (blk 18): element i of group g is x[g*32+i]; Q4 element i<16 is the low nibble
// of byte i, element i>=16 the high nibble of byte i-16, both minus 8.
template <int BLK, bool Q4>
static float refQ0(const uint8_t* rp, size_t G, const int8_t* x, const float* xs) {
    float acc = 0.f;
    for (size_t g = 0; g < G; g++) {
        const uint8_t* bp = rp + g * BLK;
        const float sw = h2f((uint16_t)(bp[0] | (bp[1] << 8)));
        int32_t sum = 0;
        for (int i = 0; i < 32; i++) {
            int w;
            if (Q4) { const uint8_t b = bp[2 + (i % 16)]; w = (i < 16 ? (b & 0xF) : (b >> 4)) - 8; }
            else w = (int8_t)bp[2 + i];
            sum += (int32_t)x[g * 32 + i] * w;
        }
        acc += (float)sum * xs[g] * sw;
    }
    return acc;
}
static float refQ4K(const int8_t* w, const uint8_t* sc, const uint8_t* mn, const float* d, const float* dmin,
                    size_t NB, const int8_t* a, const float* da, const int16_t* bs) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        int32_t sumi = 0, summ = 0;
        for (int sb = 0; sb < 8; sb++) {
            int32_t isum = 0;
            for (int i = 0; i < 32; i++) isum += (int32_t)w[b * 256 + sb * 32 + i] * (int32_t)a[b * 256 + sb * 32 + i];
            sumi += (int32_t)sc[b * 8 + sb] * isum;
            summ += (int32_t)mn[b * 8 + sb] * ((int32_t)bs[b * 16 + 2 * sb] + (int32_t)bs[b * 16 + 2 * sb + 1]);
        }
        acc += da[b] * (d[b] * (float)sumi - dmin[b] * (float)summ);
    }
    return acc;
}
static float refQ6K(const int8_t* w, const uint8_t* sc, const float* d, size_t NB, const int8_t* a, const float* da) {
    float acc = 0.f;
    for (size_t b = 0; b < NB; b++) {
        int32_t total = 0;
        for (int j = 0; j < 16; j++) {
            int32_t isum = 0;
            for (int i = 0; i < 16; i++) isum += (int32_t)w[b * 256 + j * 16 + i] * (int32_t)a[b * 256 + j * 16 + i];
            total += (int32_t)(int8_t)sc[b * 16 + j] * isum;
        }
        acc += da[b] * d[b] * (float)total;
    }
    return acc;
}

int main() {
    std::uniform_int_distribution<int> i8(-127, 127), nib(0, 255), u6(0, 63), w6(-32, 31), u8(0, 255);
    std::uniform_real_distribution<float> fr(0.001f, 2.f);
    for (int t = 0; t < 300; t++) {
        const size_t G = 1 + (t % 9) * 4;                       // 4..36 groups of 32
        // activations
        std::vector<int8_t> x(G * 32); std::vector<float> xs(G);
        for (auto& v : x) v = (int8_t)i8(rng);
        for (auto& v : xs) v = fr(rng);
        // Q8_0 row
        std::vector<uint8_t> q8(G * 34);
        for (size_t g = 0; g < G; g++) {
            uint16_t h = randHalf(); q8[g * 34] = h & 0xFF; q8[g * 34 + 1] = h >> 8;
            for (int i = 0; i < 32; i++) q8[g * 34 + 2 + i] = (uint8_t)(int8_t)(i == 0 && t % 3 == 0 ? -128 : (int)(u8(rng) % 256) - 128);
        }
        check(same(q0Row<34, false>(q8.data(), G, x.data(), xs.data(), h2f), refQ0<34, false>(q8.data(), G, x.data(), xs.data())), "Q8_0 row", t);
        // Q4_0 row
        std::vector<uint8_t> q4(G * 18);
        for (size_t g = 0; g < G; g++) {
            uint16_t h = randHalf(); q4[g * 18] = h & 0xFF; q4[g * 18 + 1] = h >> 8;
            for (int i = 0; i < 16; i++) q4[g * 18 + 2 + i] = (uint8_t)nib(rng);
        }
        check(same(q0Row<18, true>(q4.data(), G, x.data(), xs.data(), h2f), refQ0<18, true>(q4.data(), G, x.data(), xs.data())), "Q4_0 row", t);

        // Q4_K row (unpacked form, as the engine feeds it): NB 256-blocks
        const size_t NB = 1 + (t % 4);
        std::vector<int8_t> a(NB * 256); std::vector<float> da(NB); std::vector<int16_t> bs(NB * 16);
        for (auto& v : a) v = (int8_t)i8(rng);
        for (auto& v : da) v = fr(rng);
        for (size_t b = 0; b < NB; b++) for (int j = 0; j < 16; j++) { int s = 0; for (int i = 0; i < 16; i++) s += a[b * 256 + j * 16 + i]; bs[b * 16 + j] = (int16_t)s; }
        std::vector<int8_t> w4(NB * 256); std::vector<uint8_t> sc4(NB * 8), mn4(NB * 8); std::vector<float> d4(NB), dm4(NB);
        for (auto& v : w4) v = (int8_t)(nib(rng) & 15);
        for (auto& v : sc4) v = (uint8_t)u6(rng);
        for (auto& v : mn4) v = (uint8_t)u6(rng);
        for (auto& v : d4) v = fr(rng) * 0.1f;
        for (auto& v : dm4) v = fr(rng) * 0.1f;
        check(same(q4KRow(w4.data(), sc4.data(), mn4.data(), d4.data(), dm4.data(), NB, a.data(), da.data(), bs.data()),
                   refQ4K(w4.data(), sc4.data(), mn4.data(), d4.data(), dm4.data(), NB, a.data(), da.data(), bs.data())), "Q4_K row", t);

        // Q6_K row
        std::vector<int8_t> w6v(NB * 256); std::vector<uint8_t> sc6(NB * 16); std::vector<float> d6(NB);
        for (auto& v : w6v) v = (int8_t)w6(rng);
        for (auto& v : sc6) v = (uint8_t)(int8_t)(int)(u8(rng) % 256 - 128);
        for (auto& v : d6) v = fr(rng) * 0.05f;
        check(same(q6KRow(w6v.data(), sc6.data(), d6.data(), NB, a.data(), da.data()),
                   refQ6K(w6v.data(), sc6.data(), d6.data(), NB, a.data(), da.data())), "Q6_K row", t);
    }
    // a known answer: 32 activations of 3 against Q8 weights of 2 with scale 1.0 and 1.0 -> 192
    uint8_t blk[34]; uint16_t one; { __fp16 f = 1.0f; std::memcpy(&one, &f, 2); }
    blk[0] = one & 0xFF; blk[1] = one >> 8; for (int i = 0; i < 32; i++) blk[2 + i] = 2;
    int8_t xv[32]; for (int i = 0; i < 32; i++) xv[i] = 3; float xsv = 1.0f;
    check(q0Row<34, false>(blk, 1, xv, &xsv, h2f) == 192.0f, "known answer 32*3*2 = 192", -1);
    std::printf("qneon: %d checks, %d failures\n", checks, fails);
    std::printf("RESULT: %s\n", fails ? "FAILURES" : "ALL GREEN");
    return fails ? 1 : 0;
}
