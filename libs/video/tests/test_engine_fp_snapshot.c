/* Build as test_rsx_draw_engine, omitting the separate rsx_draw_engine.c.
 * Interpose on the first product walk in this translation unit only. The
 * simulated writer runs synchronously, after memcpy, without a data race. */
#define main old_engine_tests_main
#include "test_rsx_draw_engine.c"
#undef main
#include "rsx_test_programs.h"
#include "rsx_fp_decompiler.h"

static int rewrite;
static u32 first_product(const u8* code, u32 size)
{
    if (rewrite) {
        rewrite = 0;
        u8* live = vm_base + TEX_OFFSET;
        rsx_test_fp_put_word(live, rsx_fp_read_word(live) ^ (1u << 9));
        rsx_test_fp_put_word(live + 28, 0x40000000u);
    }
    return rsx_fp_texture_units(code, size);
}
#define rsx_fp_texture_units first_product
#include "../rsx_draw_engine.c"
#undef rsx_fp_texture_units

int main(void)
{
    setenv("RSX_ENGINE_FLASH_PROBE", "1", 1);
    vm_base = calloc(1, GUEST_BYTES);
    if (!vm_base) return 2;
    ppu_vm_size = GUEST_BYTES;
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
    CHECK(s_flash.drift[0] == 1 && s_flash.drift[1] == 1, "both read sites detected drift");
    CHECK(s_flash.mixed[0] == 1 && s_flash.mixed[1] == 1, "both products differ from the copy");
    u32 w;
    memcpy(&w, g_ps_block + 12, 4);
    CHECK(w == 0x40000000u, "changed W reached backend");
    engine_down();
    free(vm_base);
    return g_failures != 0;
}
