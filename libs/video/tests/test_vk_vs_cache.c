/* CPU only. Drive the real engine's bind/rebind sequence and the descriptor
 * lifetime helper used by Vulkan. Replace GPU recording with a byte copy. */
#define main old_engine_tests_main
#include "test_rsx_draw_engine.c"
#undef main
#include "rsx_test_programs.h"
#include "rsx_vk_vs_cache.h"

static rsx_vk_vs_cache cache;
static u8 arena[sizeof g_vs_block];
static int skip, reused, full_binds, row_binds;

static void full(void* user, const void* data, u32 bytes)
{
    rsx_vk_vs_bind(&cache);
    stub_bind_vs(user, data, bytes);
    full_binds++;
}

static void rows(void* user, const void* data, u32 bytes, const u32* mask)
{
    (void)user;
    rsx_vk_vs_bind(&cache);
    for (u32 row = 0, n = 0; rsx_be_row_run(mask, &row, &n); row += n)
        memcpy(g_vs_block + row * 16u, (const u8*)data + row * 16u, n * 16u);
    memcpy(g_vs_block + bytes - 32, (const u8*)data + bytes - 32, 32);
    row_binds++;
}

static int rebind(void* user)
{
    (void)user;
    cache.rebind = 1;
    return 1;
}

static void record(void* user, rsx_topology topology, const void* verts, u32 count,
                   u32 stride, const u32* indices, u32 index_count)
{
    if (skip) return; /* e.g. no framebuffer, before arena allocation */
    reused = rsx_vk_vs_reuse(&cache, 1, 7, sizeof arena, sizeof arena);
    if (!reused) {
        memcpy(arena, g_vs_block, sizeof arena);
        rsx_vk_vs_uploaded(&cache, 7);
    }
    stub_draw(user, topology, verts, count, stride, indices, index_count);
}

static float drawn_constant(void)
{
    float f;
    memcpy(&f, arena + 5 * 16, 4);
    return f;
}

static void exercise(int guard, int sparse)
{
    if (guard) setenv("PS3RECOMP_VK_VS_INVALIDATE_ON_BIND", "1", 1);
    else unsetenv("PS3RECOMP_VK_VS_INVALIDATE_ON_BIND");
    rsx_vk_vs_init(&cache);
    full_binds = row_binds = 0;
    g_stub_backend.bind_vs_constants = full;
    g_stub_backend.bind_vs_constant_rows = sparse ? rows : NULL;
    g_stub_backend.rebind_vs_constants = rebind;
    g_stub_backend.draw = record;
    engine_up();

    u8 vp[32];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);
    rsx_test_vp_mov_const_out(vp + 16, 5, 1, 0, 1);
    m(0x1E9C, 0);
    for (u32 i = 0; i < sizeof vp / 4; i++) {
        u32 w;
        memcpy(&w, vp + 4 * i, 4);
        m(0xB80 + 4 * i, w);
    }
    m(0x1EA0, 0);
    rsx_test_fp_mov_r0_col0(vm_base + TEX_OFFSET, RSX_TEST_FP_SWZ_IDENT);
    m(0x8E4, TEX_OFFSET | 2);
    m(0x1D60, 64);
    m(M_VP_UPLOAD_CONST_ID, 5);
    mf(M_VP_UPLOAD_CONST, 1);
    draw_triangle();
    draw_triangle();
    CHECK(reused && drawn_constant() == 1, "ordinary reuse guard=%d sparse=%d", guard, sparse);
    CHECK(!rsx_vk_vs_reuse(&cache, 0, 7, 32, 32) && !rsx_vk_vs_reuse(&cache, 1, 8, 32, 32) &&
          !rsx_vk_vs_reuse(&cache, 1, 7, 32, 16), "closed, changed batch or size cannot reuse");

    skip = 1;
    m(M_VP_UPLOAD_CONST_ID, 5);
    mf(M_VP_UPLOAD_CONST, 2);
    draw_triangle();
    CHECK(cache.pending && stub.n_draw == 2, "new shadow, skipped before upload");
    skip = 0;
    draw_triangle();
    CHECK(cache.rebind && reused == !guard && cache.pending == !guard &&
          drawn_constant() == (guard ? 2 : 1), "after skip guard=%d sparse=%d value=%g", guard, sparse, drawn_constant());
    draw_triangle();
    CHECK(reused && drawn_constant() == (guard ? 2 : 1), "ordinary reuse resumes");
    CHECK((sparse ? row_binds : full_binds) == 2, "only two shadow binds");
    engine_down();
}

int main(void)
{
    setenv("PS3RECOMP_RSX_VS_CONSTANT_ROWS", "1", 1);
    vm_base = calloc(1, GUEST_BYTES);
    if (!vm_base) return 2;
    ppu_vm_size = GUEST_BYTES;
    for (int sparse = 0; sparse <= 1; sparse++)
        for (int guard = 0; guard <= 1; guard++) exercise(guard, sparse);
    free(vm_base);
    return g_failures != 0;
}
