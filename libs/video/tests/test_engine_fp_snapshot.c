/* Build as test_rsx_draw_engine, omitting the separate rsx_draw_engine.c.
 * Interpose on the first product walk in this translation unit only. The
 * simulated writer runs synchronously, after memcpy, without a data race. */
#define main old_engine_tests_main
#include "test_rsx_draw_engine.c"
#undef main
#include "rsx_test_programs.h"
#include "rsx_fp_decompiler.h"

static int rewrite, private_walk;
static u32 first_product(const u8* code, u32 size)
{
    if (rewrite) {
        rewrite = 0;
        private_walk = code != vm_base + TEX_OFFSET;
        u8* live = vm_base + TEX_OFFSET;
        rsx_test_fp_put_word(live, rsx_fp_read_word(live) ^ (1u << 9));
        rsx_test_fp_put_word(live + 28, 0x40000000u);
    }
    return rsx_fp_texture_units(code, size);
}
#define rsx_fp_texture_units first_product
#include "../rsx_draw_engine.c"
#undef rsx_fp_texture_units

static void exercise(int snapshot, int mode, int probe)
{
    if (snapshot) setenv("PS3RECOMP_RSX_FP_SNAPSHOT", "1", 1);
    else unsetenv("PS3RECOMP_RSX_FP_SNAPSHOT");
    if (probe) setenv("RSX_ENGINE_FLASH_PROBE", "1", 1);
    else unsetenv("RSX_ENGINE_FLASH_PROBE");
    setenv("PS3RECOMP_RSX_PIPELINE_REUSE", mode == 1 ? "1" : mode == 2 ? "2" : "0", 1);
    printf("snapshot=%d reuse=%d probe=%d\n", snapshot, mode, probe);
    engine_up();
    u8 vp[16], original[32] = {0};
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 1);
    m(0x1E9C, 0);
    for (u32 i = 0; i < 4; i++) {
        u32 w;
        memcpy(&w, vp + i * 4, 4);
        m(0xB80 + i * 4, w);
    }
    m(0x1EA0, 0);
    rsx_test_fp_instr(original, RSX_TEST_FP_OPC(RSX_TEST_FP_OP_MOV) |
        RSX_TEST_FP_MASK_XYZW | RSX_TEST_FP_END, 2u | RSX_TEST_FP_SWZ_IDENT);
    rsx_test_fp_put_word(original + 28, 0x3F800000u);
    memcpy(vm_base + TEX_OFFSET, original, sizeof original);
    m(0x8E4, TEX_OFFSET | 2);
    m(0x1D60, 64);
    m(M_DEPTH_TEST, 1);
    rewrite = 1;
    draw_triangle();
    CHECK(stub.n_draw == 1 && !rewrite, "writer ran between private copy and product walks");
    CHECK(private_walk == snapshot, "texture analysis uses the selected bytes");
    if (probe) {
        CHECK(s_flash.drift[0] == 1 && s_flash.drift[1] == 1, "both read sites detected drift");
        CHECK(s_flash.mixed[0] == !snapshot && s_flash.mixed[1] == !snapshot,
              "only live walks mix both products");
    }
    const u8* selected = snapshot ? original : vm_base + TEX_OFFSET;
    CHECK(g.pipelines[0].fp_hash == eng_fp_debug_hash(selected, sizeof original),
          "debug identity agrees with the selected program");
    static char text[sizeof s_ps_hlsl];
    rsx_fp_text_state state = { .ctrl = 64 };
    u32 slots = 0;
    CHECK(rsx_fp_build_text(selected, sizeof original, &state, text, sizeof text, &slots) > 0 &&
          slots == 1 && !strcmp(text, s_ps_hlsl), "shader text agrees with the selected program");
    u32 w;
    memcpy(&w, g_ps_block + 12, 4);
    CHECK(w == (snapshot ? 0x3F800000u : 0x40000000u), "backend sees the selected W");
    if (snapshot) {
        /* A reuse entry tagged with the live bytes after the rewrite would
         * incorrectly return the old pipeline and old W here. */
        draw_triangle();
        memcpy(&w, g_ps_block + 12, 4);
        CHECK(stub.n_pipeline_create == 2 && w == 0x40000000u, "next draw takes new structure and W");
        memcpy(vm_base + TEX_OFFSET, original, sizeof original);
        draw_triangle();
        draw_triangle();
        memcpy(&w, g_ps_block + 12, 4);
        CHECK(stub.n_draw == 4 && stub.n_pipeline_create == 2 && w == 0x3F800000u &&
              !s_preuse.mismatches, "restored bytes hit a consistent memo and pipeline");
    }
    if (probe && !snapshot) {
        /* This fixture also has access to the probe's internal comparison.
         * Adjacent IDs 7 and 8 straddle a record boundary, 8 and 9 do not. */
        const rsx_vertex_ref refs[] = { {7, 0}, {8, 0}, {9, 0} };
        float decoded[3][8] = { {0}, {1}, {1} };
        eng_flash_instances(1, (const u8*)decoded, sizeof decoded[0], refs, 3, 4);
        CHECK(!s_flash.splits, "a change between instances is ordinary");
        decoded[2][3] = 1;
        eng_flash_instances(1, (const u8*)decoded, sizeof decoded[0], refs, 3, 4);
        CHECK(s_flash.splits == 1 && s_flash.divided == 2, "two values for the same instance");
    }
    engine_down();
}

int main(void)
{
    vm_base = calloc(1, GUEST_BYTES);
    if (!vm_base) return 2;
    ppu_vm_size = GUEST_BYTES;
    exercise(0, 0, 1);
    for (int mode = 0; mode <= 2; mode++) exercise(1, mode, 1);
    exercise(1, 0, 0);
    free(vm_base);
    return g_failures != 0;
}
