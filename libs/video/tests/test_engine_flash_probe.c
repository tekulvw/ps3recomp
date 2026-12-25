/* Synthetic draw-engine test of RSX_ENGINE_FLASH_PROBE: an input that differs
 * for one picture and comes back is one line, with the value and whether its
 * bytes were rewritten before the flip; steady, moving, alternating and
 * lastingly changed inputs are none. Without the switch nothing is said.
 * No title data. */
#define main old_engine_tests_main
#include "test_rsx_draw_engine.c"
#undef main
#include "rsx_test_programs.h"
#include <unistd.h>

static void store_be_f32(u8* p, float f)
{
    u32 w; memcpy(&w, &f, 4);
    p[0] = (u8)(w >> 24); p[1] = (u8)(w >> 16); p[2] = (u8)(w >> 8); p[3] = (u8)w;
}
static void constant(u32 row, float x) { m(M_VP_UPLOAD_CONST_ID, row); mf(M_VP_UPLOAD_CONST, x); mf(0x1F04, 0); mf(0x1F08, 0); mf(0x1F0C, 1); }
static int count(const char* s, const char* what)
{
    int n = 0;
    for (; (s = strstr(s, what)); s++) n++;
    return n;
}

int main(int argc, char** argv)
{
    const int off = argc > 1 && !strcmp(argv[1], "off");
    if (off) unsetenv("RSX_ENGINE_FLASH_PROBE");
    else setenv("RSX_ENGINE_FLASH_PROBE", "1", 1);
    vm_base = calloc(1, GUEST_BYTES);
    if (!vm_base) return 2;
    ppu_vm_size = GUEST_BYTES;

    /* MOV r0, <inline constant>. */
    const u32 fp = TEX_OFFSET, colour = TEX_OFFSET + 0x1000u;
    rsx_test_fp_instr(vm_base + fp,
        RSX_TEST_FP_OPC(0x01) | RSX_TEST_FP_MASK_XYZW | RSX_TEST_FP_END, 2u | RSX_TEST_FP_SWZ_IDENT);

    FILE* cap = tmpfile();
    if (!cap) return 2;
    fflush(stderr);
    const int saved = dup(2);
    dup2(fileno(cap), 2);

    engine_up();
    m(0x8E4, fp | 2);
    m(0x1D60, 64);
    m(0x1FC0, 0);
    /* o0 = v0, o1 = c5, o2 = v1 (one record per four vertices), o3 = v3
     * (current value), o4 = c6, o5 = c7, o6 = c8. */
    u8 vp[7 * 16];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);
    rsx_test_vp_mov_const_out(vp + 16, 5, 1, 0, 0);
    rsx_test_vp_mov_out(vp + 32, 1, RSX_TEST_VP_SWZ_IDENT, 2, 0);
    rsx_test_vp_mov_out(vp + 48, 3, RSX_TEST_VP_SWZ_IDENT, 3, 0);
    for (u32 i = 0; i < 3; i++) rsx_test_vp_mov_const_out(vp + 64 + 16 * i, 6 + i, 4 + i, 0, i == 2);
    m(0x1E9C, 0);
    for (u32 i = 0; i < sizeof vp / 4; i++) { u32 w; memcpy(&w, vp + i * 4, 4); m(0xB80 + i * 4, w); }
    m(0x1EA0, 0);
    m(M_VTXFMT + 4u, 4u | (4u << 4) | (4u << 8) | (4u << 16));      /* a1: ub4n, divided by 4 */
    m(M_VTXBUF_OFFSET + 4u, 0x80000000u | colour);
    m(M_VTXFMT + 12u, 2u);                                           /* a3: no array */
    memset(vm_base + colour, 0x40, 4);

    for (u32 f = 1; f <= 14; f++) {
        m(M_DEPTH_TEST, 1);
        constant(5, f == 6 ? 9.0f : 1.0f);                           /* one picture */
        constant(6, (float)f);                                       /* moves */
        constant(7, (float)(f & 1u));                                /* alternates */
        constant(8, f < 8 ? 1.0f : 2.0f);                            /* changes for good */
        mf(0x1C30, f == 7 ? 5.0f : 2.0f);
        store_be_f32(vm_base + VTX_OFFSET, (float)f);
        rsx_test_fp_put_word(vm_base + fp + 16, f == 8 ? 0x42C80000u : 0x3F800000u);
        rsx_test_fp_put_word(vm_base + fp + 28, f == 4 ? 0x40400000u : 0); /* last lane only */
        if (f == 5) memset(vm_base + colour, 0xFF, 4);
        if (f != 11) draw_triangle();                                /* left out once */
        if (f == 5) memset(vm_base + colour, 0x40, 4);               /* right too late */
        m(M_DEPTH_TEST, 0);
        constant(5, f == 9 ? 7.0f : 3.0f);
        draw_triangle();                                             /* no depth test: not compared */
        m(0xE944, 0);
        rsx_draw_engine_present();                                   /* a second present is no picture */
    }
    engine_down();

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    static char out[1 << 16];
    rewind(cap);
    out[fread(out, 1, sizeof out - 1, cap)] = 0;
    fclose(cap);

    if (off) CHECK(!strstr(out, "[flash probe]"), "silent without the switch");
    else {
        CHECK(count(out, "[flash probe] on") == 1, "says it is on");
        CHECK(count(out, "[flash probe] t=") == 6, "six lines (%d)", count(out, "[flash probe] t="));
        CHECK(strstr(out, "picture 4 for 1: fp ") && strstr(out, "fragment constant 0 +0x0: 1 0 0 3 ; normally 1 0 0 0"),
              "only W of the last constant changes");
        CHECK(strstr(out, "picture 6 for 1: fp ") && strstr(out, "vertex constant c5 +0x0: 9 0 0 1 ; normally 1 0 0 1"),
              "the transform constant of picture 6");
        CHECK(strstr(out, "picture 7 for 1: fp ") && strstr(out, "current value a3 +0x0: 5 0 0 0 ; normally 2 0 0 0"),
              "the current value of picture 7");
        CHECK(strstr(out, "picture 8 for 1: fp ") && strstr(out, "fragment constant 0 +0x0: 100 0 0 0 ; normally 1 0 0 0"),
              "the fragment constant of picture 8");
        char want[160];
        snprintf(want, sizeof want, "vertex array a1 ea 0x%08X (rewritten by the flip) +0x0: FFFFFFFF ; normally 40404040", colour);
        CHECK(strstr(out, "picture 5 for 1: fp ") && strstr(out, want), "the per-instance colour of picture 5, put right after the draw");
        CHECK(strstr(out, "picture 11 for 1: fp ") && strstr(out, "was not drawn (seen again now)"), "the draw left out of picture 11");
    }
    if (g_failures) fputs(out, stdout);
    printf("%s\n", g_failures ? "FAILED" : "all checks passed");
    return g_failures ? 1 : 0;
}
