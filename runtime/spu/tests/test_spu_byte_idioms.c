/* --byte-idioms helpers (spu_helpers.h) against independently written
 * expectations: a shufb whose control an insertion generator produced is that
 * insertion, and the table-driven rotqby/shlqby equal the defined byte rotate
 * and shift. Every insertion position and generator form (d and x), every
 * amount 0..63 with arbitrary high bits. Synthetic vectors only.
 *
 *   cc -std=gnu17 -O2 -I runtime/spu runtime/spu/tests/test_spu_byte_idioms.c -o t && ./t
 * (also with -DSPU_SCALAR_HELPERS, and on x86 at -mssse3 / -msse4.1 / -march=x86-64-v3) */
#include "../spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned cases, failures;
static uint64_t digest = 1469598103934665603ull;
static uint32_t rng = 0x6C8E9CF5u;
static uint32_t next(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
/* SPU byte i of a register: byte i of the big-endian quadword. */
static unsigned byte_at(u128 v, unsigned i) { return (v._u32[i / 4] >> (24 - (i % 4) * 8)) & 255u; }
static void put_byte(u128* v, unsigned i, unsigned b) {
    unsigned shift = 24 - (i % 4) * 8;
    v->_u32[i / 4] = (v->_u32[i / 4] & ~(255u << shift)) | ((b & 255u) << shift);
}
static u128 random_vec(void) { u128 v; for (int i = 0; i < 4; i++) v._u32[i] = next(); return v; }
static u128 splat(uint32_t x) { u128 v; for (int i = 0; i < 4; i++) v._u32[i] = x; return v; }
static void check(const char* what, unsigned k, u128 got, u128 want)
{
    cases++;
    for (int i = 0; i < 4; i++) digest = (digest ^ got._u32[i]) * 1099511628211ull;
    if (memcmp(&got, &want, sizeof got)) {
        if (failures++ < 10)
            printf("FAIL %s %u: got %08X%08X%08X%08X want %08X%08X%08X%08X\n", what, k,
                   got._u32[0], got._u32[1], got._u32[2], got._u32[3], want._u32[0], want._u32[1], want._u32[2], want._u32[3]);
    }
}

/* b with `size` bytes of a's preferred slot (SPU bytes 4-size.. of word 0, or
 * bytes 0..7 for a doubleword) at the aligned position holding p. */
static u128 inserted(u128 a, u128 b, unsigned p, unsigned size)
{
    u128 r = b;
    unsigned at = p & ~(size - 1), from = size == 8 ? 0 : 4 - size;
    for (unsigned k = 0; k < size; k++) put_byte(&r, at + k, byte_at(a, from + k));
    return r;
}

int main(void)
{
    for (unsigned p = 0; p < 16; p++) {
        for (int n = 0; n < 64; n++) {
            u128 a = random_vec(), b = random_vec();
            /* The base register's other words are arbitrary: the generators read word 0. */
            u128 base = random_vec(), index = random_vec();
            int imm = (int)(next() % 64) - 32;
            base._u32[0] = (uint32_t)((int)p - imm);
            index._u32[0] = next();
            u128 bx = base; bx._u32[0] = p - index._u32[0];
            check("insb cbd", p, spu_shufb_insb(a, b, spu_cbd(base, imm)), inserted(a, b, p, 1));
            check("insb cbx", p, spu_shufb_insb(a, b, spu_cbx(bx, index)), inserted(a, b, p, 1));
            check("insh chd", p, spu_shufb_insh(a, b, spu_chd(base, imm)), inserted(a, b, p, 2));
            check("insh chx", p, spu_shufb_insh(a, b, spu_chx(bx, index)), inserted(a, b, p, 2));
            check("insw cwd", p, spu_shufb_insw(a, b, spu_cwd(base, imm)), inserted(a, b, p, 4));
            check("insw cwx", p, spu_shufb_insw(a, b, spu_cwx(bx, index)), inserted(a, b, p, 4));
            check("insd cdd", p, spu_shufb_insd(a, b, spu_cdd(base, imm)), inserted(a, b, p, 8));
            check("insd cdx", p, spu_shufb_insd(a, b, spu_cdx(bx, index)), inserted(a, b, p, 8));
            /* ... and each is the shufb it replaces. */
            check("insw shufb", p, spu_shufb_insw(a, b, spu_cwd(base, imm)), spu_shufb(a, b, spu_cwd(base, imm)));
        }
    }
    for (unsigned n = 0; n < 64; n++) {
        for (int k = 0; k < 16; k++) {
            u128 a = random_vec(), amt = random_vec();
            amt._u32[0] = (next() & ~63u) | n;
            u128 rot = {0}, shl = {0};
            for (unsigned i = 0; i < 16; i++) {
                put_byte(&rot, i, byte_at(a, (i + (n & 15)) & 15));
                put_byte(&shl, i, (n & 31) + i < 16 ? byte_at(a, (n & 31) + i) : 0);
            }
            check("rotqby_tab", n, spu_rotqby_tab(a, amt), rot);
            check("shlqby_tab", n, spu_shlqby_tab(a, amt), shl);
            check("rotqby_tab ref", n, spu_rotqby_tab(a, amt), spu_rotqby_ref(a, amt));
            (void)splat;
        }
    }
    printf("%s cases=%u digest=%016llx\n", failures ? "FAIL" : "PASS", cases, (unsigned long long)digest);
    return failures != 0;
}
