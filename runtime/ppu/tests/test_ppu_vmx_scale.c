/* vmx_ldexpf and the four VMX scaled conversions that use it, against the C
 * library's ldexp/ldexpf. Synthetic inputs only.
 *
 * vmx_ldexpf must return the same bits as ldexpf, and as (float)ldexp((double)x, n)
 * (MSVC's ldexpf), for every float and every exponent: zeros, denormal inputs
 * and results, infinities, NaNs, overflow and underflow. Checked for every exponent field and sign with a spread of
 * significands, for n in [-400, 400] and at the int extremes, then for random
 * pairs. vcfux, vcfsx, vctsxs and vctuxs are checked lane by lane against the
 * same instructions written with the library call, for every uimm.
 *
 * Build: cc -O2 -I runtime/ppu runtime/ppu/tests/test_ppu_vmx_scale.c -lm
 *        clang-cl /O2 /I runtime\ppu runtime\ppu\tests\test_ppu_vmx_scale.c
 * `test_ppu_vmx_scale bench` also times vcfsx and vctsxs with the library call
 * and with vmx_ldexpf (ns per instruction, four lanes). */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L   /* clock_gettime under -std=c11 */
#endif
#include "ppu_vmx.h"

#include <limits.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Called through volatile pointers so the compiler cannot fold or inline
 * them into something other than the library's answer. */
static double (*volatile crt_ldexp)(double, int) = ldexp;
static float (*volatile crt_ldexpf)(float, int) = ldexpf;

static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float flt(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 16);
}

static unsigned long s_checked, s_failed;

static void check_one(float x, int n)
{
    const uint32_t got = bits(vmx_ldexpf(x, n));
    uint32_t want_f = bits(crt_ldexpf(x, n));
    const uint32_t want_d = bits((float)crt_ldexp((double)x, n));
    s_checked++;
    /* A signalling NaN: MSVC's ldexpf is (float)ldexp((double)x, n), whose
     * conversions quiet it, as vmx_ldexpf does; a native float ldexpf (Apple's
     * libm) may hand it back unchanged. Either way it is the same NaN. */
    const int snan = (bits(x) & 0x7FC00000u) == 0x7F800000u && (bits(x) & 0x003FFFFFu);
    if (snan && want_f == bits(x)) want_f = bits(x) | 0x00400000u;
    if (got != want_f || got != want_d) {
        if (++s_failed <= 20)
            printf("FAIL ldexpf(0x%08X, %d): got 0x%08X, ldexpf 0x%08X, (float)ldexp 0x%08X\n",
                   bits(x), n, got, want_f, want_d);
    }
}

static void check_exponents(float x)
{
    for (int n = -400; n <= 400; n++) check_one(x, n);
    static const int extreme[] = { INT_MIN, INT_MIN + 1, -100000, -1100, -1075, -1074, -1023, -1022,
                               1022, 1023, 1024, 2000, 100000, INT_MAX - 1, INT_MAX };
    for (unsigned i = 0; i < sizeof extreme / sizeof extreme[0]; i++) check_one(x, extreme[i]);
}

static void test_ldexpf(void)
{
    static const uint32_t mant[] = { 0, 1, 2, 3, 0x400000, 0x400001, 0x3FFFFF, 0x7FFFFF, 0x7FFFFE,
                                     0x555555, 0x2AAAAA, 0x000800, 0x7FF800 };
    for (uint32_t e = 0; e < 256; e++)
        for (uint32_t s = 0; s < 2; s++) {
            for (unsigned m = 0; m < sizeof mant / sizeof mant[0]; m++)
                check_exponents(flt(s << 31 | e << 23 | mant[m]));
            for (unsigned k = 0; k < 3; k++)
                check_exponents(flt(s << 31 | e << 23 | (rnd() & 0x7FFFFF)));
        }
    /* Random pairs: any float bits, exponents weighted toward the interesting range. */
    for (unsigned i = 0; i < 4000000; i++) {
        const uint32_t r = rnd();
        const int n = (r & 1) ? (int)(rnd() % 801) - 400 : (int)(rnd() % 701) - 350;
        check_one(flt(rnd() << 16 ^ rnd()), n);
    }
}

/* The four instructions as they were written before vmx_ldexpf, for comparison. */
static void ref_vcfux(uint8_t* r, const uint8_t* b, unsigned uimm)
{ for (int i = 0; i < 4; i++) vmx_sw(r, i, vmx_u(crt_ldexpf((float)vmx_w(b, i), -(int)uimm))); }
static void ref_vcfsx(uint8_t* r, const uint8_t* b, unsigned uimm)
{ for (int i = 0; i < 4; i++) vmx_sw(r, i, vmx_u(crt_ldexpf((float)(int32_t)vmx_w(b, i), -(int)uimm))); }
static void ref_vctsxs(uint8_t* r, const uint8_t* b, unsigned uimm, uint32_t* vscr)
{
    for (int i = 0; i < 4; i++) { float f = vmx_f(vmx_w(b, i)) * crt_ldexpf(1.0f, (int)uimm); int32_t v;
        if (f != f) v = 0;
        else if (f < -2147483648.0f) { v = INT32_MIN; *vscr |= VMX_SAT; }
        else if (f >= 2147483648.0f) { v = INT32_MAX; *vscr |= VMX_SAT; }
        else v = (int32_t)f;
        vmx_sw(r, i, (uint32_t)v); }
}
static void ref_vctuxs(uint8_t* r, const uint8_t* b, unsigned uimm, uint32_t* vscr)
{
    for (int i = 0; i < 4; i++) { float f = vmx_f(vmx_w(b, i)) * crt_ldexpf(1.0f, (int)uimm); uint32_t v;
        if (f != f) v = 0;
        else if (f < 0.0f) { v = 0; *vscr |= VMX_SAT; }
        else if (f >= 4294967296.0f) { v = 0xFFFFFFFFu; *vscr |= VMX_SAT; }
        else v = (uint32_t)f;
        vmx_sw(r, i, v); }
}

static void check_vector(const uint8_t* b, unsigned uimm)
{
    uint8_t got[16], want[16];
    uint32_t vg, vw;
    s_checked += 4;
    vmx_vcfux(got, b, uimm); ref_vcfux(want, b, uimm);
    if (memcmp(got, want, 16) && ++s_failed <= 20) printf("FAIL vcfux uimm=%u\n", uimm);
    vmx_vcfsx(got, b, uimm); ref_vcfsx(want, b, uimm);
    if (memcmp(got, want, 16) && ++s_failed <= 20) printf("FAIL vcfsx uimm=%u\n", uimm);
    vg = vw = 0; vmx_vctsxs(got, b, uimm, &vg); ref_vctsxs(want, b, uimm, &vw);
    if ((memcmp(got, want, 16) || vg != vw) && ++s_failed <= 20) printf("FAIL vctsxs uimm=%u\n", uimm);
    vg = vw = 0; vmx_vctuxs(got, b, uimm, &vg); ref_vctuxs(want, b, uimm, &vw);
    if ((memcmp(got, want, 16) || vg != vw) && ++s_failed <= 20) printf("FAIL vctuxs uimm=%u\n", uimm);
}

static void test_vector_ops(void)
{
    static const uint32_t edge[] = {
        0, 1, 2, 3, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x00FFFFFF, 0x01000000, 0x01000001,
        0x7FFFFFBF, 0x7FFFFFC0, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFF7F, 0xFFFFFF80, 0xFFFFFFFF,
        0x3F800000, 0xBF800000, 0x4F000000, 0xCF000000, 0x4F800000, 0x7F7FFFFF, 0xFF7FFFFF,
        0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0xFFC00001, 0x00000001, 0x807FFFFF, 0x00800000 };
    const unsigned ne = sizeof edge / sizeof edge[0];
    uint8_t b[16];
    for (unsigned uimm = 0; uimm < 32; uimm++) {
        for (unsigned i = 0; i < ne; i++) {
            for (int l = 0; l < 4; l++) vmx_sw(b, l, edge[(i + (unsigned)l * 7u) % ne]);
            check_vector(b, uimm);
        }
        for (unsigned k = 0; k < 50000; k++) {
            for (int l = 0; l < 4; l++) vmx_sw(b, l, rnd() << 16 ^ rnd());
            check_vector(b, uimm);
        }
    }
}

static double now_s(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
#endif
}

/* The same instruction, the uimm a constant as at a lifted call site. */
static void lib_vcfsx(void* d, const void* b_, unsigned uimm)
{
    const uint8_t* b = (const uint8_t*)b_; uint8_t r[16];
    for (int i = 0; i < 4; i++) vmx_sw(r, i, vmx_u(ldexpf((float)(int32_t)vmx_w(b, i), -(int)uimm)));
    memcpy(d, r, 16);
}
static void lib_vctsxs(void* d, const void* b_, unsigned uimm, uint32_t* vscr)
{ uint8_t r[16]; ref_vctsxs(r, (const uint8_t*)b_, uimm, vscr); memcpy(d, r, 16); }

static void bench(void)
{
    enum { N = 4000000 };
    uint8_t v[16], o[16];
    uint32_t vscr = 0;
    for (int l = 0; l < 4; l++) vmx_sw(v, l, rnd());
    volatile uint32_t sink = 0;
    for (int pass = 0; pass < 2; pass++) {
        double t0 = now_s();
        for (unsigned i = 0; i < N; i++) { v[3] = (uint8_t)i; lib_vcfsx(o, v, 15); sink += o[0]; }
        double t1 = now_s();
        for (unsigned i = 0; i < N; i++) { v[3] = (uint8_t)i; vmx_vcfsx(o, v, 15); sink += o[0]; }
        double t2 = now_s();
        for (unsigned i = 0; i < N; i++) { v[3] = (uint8_t)i; lib_vctsxs(o, v, 15, &vscr); sink += o[0]; }
        double t3 = now_s();
        for (unsigned i = 0; i < N; i++) { v[3] = (uint8_t)i; vmx_vctsxs(o, v, 15, &vscr); sink += o[0]; }
        double t4 = now_s();
        if (pass) printf("vcfsx  library %.1f ns, vmx_ldexpf %.1f ns\nvctsxs library %.1f ns, vmx_ldexpf %.1f ns\n",
                         (t1 - t0) * 1e9 / N, (t2 - t1) * 1e9 / N, (t3 - t2) * 1e9 / N, (t4 - t3) * 1e9 / N);
    }
    (void)sink;
}

int main(int argc, char** argv)
{
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
    test_ldexpf();
    test_vector_ops();
    if (s_failed) { printf("FAIL: %lu of %lu checks differ from the C library\n", s_failed, s_checked); return 1; }
    printf("PASS: vmx_ldexpf and vcfux/vcfsx/vctsxs/vctuxs match the C library (%lu checks)\n", s_checked);
    return 0;
}
