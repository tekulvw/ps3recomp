#include "rsx_original_owner.h"
/*
 * ps3recomp - platform-neutral RSX draw engine over the register file
 *
 * The vtable backends in rsx_commands.c are driven by rsx_state, a curated
 * dirty-flag struct that models no primitive restart, no vertex textures and
 * no two-sided stencil, and whose setters fire only at SET_BEGIN_END. The
 * register-file dispatcher in rsx_dispatch.c has all of it already, in
 * portable C, behind the rsx_dispatch_sink interface. This engine implements
 * that sink and drives a backend through the record-oriented interface below,
 * so a title's frame reaches the host API the way the hardware issued it.
 *
 * The engine logic is carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has actually shipped on. That file is
 * vendored and is NOT touched: what moves here is the orchestration, and the
 * comments name the reference line numbers so the two can be compared. The
 * mathematics is already shared and already portable -- rsx_vertex_compact.c,
 * rsx_restart_cuts.h, rsx_texture_layout.c, the two decompilers.
 *
 * The split between engine and backend is semantic, at the granularity the
 * engine thinks in, not a 1:1 wrapper over one host API's calls: resources by
 * what they are for, pipelines from the two HLSL strings plus render state
 * plus the vertex layout, and per-draw binding of what a draw names. Resource
 * state tracking, descriptor lifetime and command encoding belong entirely to
 * the backend, which is why nothing here mentions a barrier.
 *
 * Handles are small integers owned by the backend; 0 always means "none".
 */
#ifndef PS3RECOMP_RSX_DRAW_ENGINE_H
#define PS3RECOMP_RSX_DRAW_ENGINE_H

#include "rsx_dispatch.h"
#include "rsx_native_handoff.h"
#include "rsx_primitives.h"
#include "rsx_texture_layout.h"
#include "rsx_vertex_compact.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the engine hands a backend ------------------------------------ */

/* Surface and texture formats the engine asks for. The texture side is
 * rsx_texfmt's classification, which rsx_texture_decode already produces host
 * rows for, so a backend maps one enum rather than two. */
typedef enum {
    RSX_BE_FMT_NONE = 0,
    RSX_BE_FMT_R8,
    RSX_BE_FMT_R8G8,
    RSX_BE_FMT_R8G8B8A8,      /* decoded colour: always R,G,B,A byte order */
    RSX_BE_FMT_BC1,
    RSX_BE_FMT_BC2,
    RSX_BE_FMT_BC3,
    RSX_BE_FMT_R16,
    RSX_BE_FMT_R16G16,
    RSX_BE_FMT_R16G16F,
    RSX_BE_FMT_R16G16B16A16F, /* SET_SURFACE_FORMAT 0xB, the HDR target    */
    RSX_BE_FMT_R32F,
    RSX_BE_FMT_R32G32B32A32F
} rsx_be_format;

/* One texture unit's sampler, decoded out of SET_TEXTURE_FILTER,
 * SET_TEXTURE_ADDRESS and SET_TEXTURE_CONTROL0 the way rsx_live_draw.c's
 * decode_sampler (1464-1487) reads them. The wrap fields stay as the guest's
 * own 1..8 codes because that is what both backends already translate. */
typedef struct rsx_be_sampler_desc {
    u8  min_linear, mag_linear, mip_linear, mip_present;
    u8  wrap_s, wrap_t, wrap_r;
    /* What the BORDER wrap returns outside 0..1, reduced to the colours
     * every backend can express: SET_TEXTURE_BORDER_COLOR read the way the
     * unit's format reads it (a depth format takes its depth from the low 24
     * bits). 0 transparent black (also the old behaviour), 1 opaque black,
     * 2 opaque white, 3 any other colour, which the backend clamps to the
     * edge texel instead -- nearer than black for the colours seen (a video
     * title's chroma planes border at 0x80, neutral). */
    u8  border;
    float min_lod, max_lod;
} rsx_be_sampler_desc;

/* The NV4097 render state a pipeline is built from: rsx_live_draw.c's
 * render_state_t (1312-1327) with the D3D12 enums left undecoded, since the
 * guest values are the portable form and each backend has its own table.
 * The stencil REFERENCE is deliberately absent -- it is set on the encoder,
 * not baked into the pipeline, and so is not part of the pipeline key. */
typedef struct rsx_be_render_state {
    u32 alpha_test_enable, alpha_func, alpha_ref_raw, alpha_ref_format;
    u32 blend_enable, sf_rgb, df_rgb, sf_a, df_a, eq_rgb, eq_a;
    u32 depth_test, depth_write, depth_func;
    u32 cull_enable, cull_face, front_face;
    u32 color_mask;
    /* Targets 1..3 of an MRT set: COLOR_MASK_MRT (0x0370), one nibble per
     * target at [4i..4i+3] = A,R,G,B, and BLEND_ENABLE_MRT (0x036C), bit i.
     * Target 0 keeps color_mask/blend_enable. Both reset to 0 (RPCS3). */
    u32 color_mask_mrt, blend_mrt;
    u32 rt_fp16;                    /* the target is an FP16 HDR surface */
    u32 stencil_enable, stencil_two_sided;
    u32 depth_bounds_test;          /* SET_DEPTH_BOUNDS_TEST_ENABLE */
    u32 s_func, s_func_mask, s_write_mask, s_fail, s_zfail, s_zpass;
    u32 bs_func, bs_fail, bs_zfail, bs_zpass;
} rsx_be_render_state;

/* submit_and_wait reasons, for a backend that wants to log or count them. */
#define RSX_BE_FLUSH_VERTEX_RING     0
#define RSX_BE_FLUSH_GUEST_REFERENCE 1
#define RSX_BE_FLUSH_SHUTDOWN        2

/* clear_depth_stencil flags */
#define RSX_BE_CLEAR_DEPTH   0x1u
#define RSX_BE_CLEAR_STENCIL 0x2u

#define RSX_BE_MAX_TEXTURES        RSX_DSP_NUM_TEXTURES
#define RSX_BE_MAX_VERTEX_TEXTURES RSX_DSP_NUM_VERTEX_TEXTURES
/* Colour targets a draw can name: A alone, or an MRT set of A, B, C and D. */
#define RSX_BE_MAX_COLOR_TARGETS   4

/* How many distinct guest textures the engine keeps before it evicts the
 * least recently used one: always at least this many, and exactly this many
 * when the backend gives no memory budget (texture_cache_budget). Public so
 * the eviction test can be exact about where the boundary is rather than
 * assuming a number. */
#define RSX_DRAW_ENGINE_TEXTURE_CACHE 1024
/* With a budget, the cache grows past RSX_DRAW_ENGINE_TEXTURE_CACHE entries
 * while their textures fit in it, up to this many. */
#define RSX_DRAW_ENGINE_TEXTURE_CACHE_MAX 4096

/* ---- the backend interface ---------------------------------------------- */

#define RSX_BE_HAS_COLOR_SNAPSHOT 1
#define RSX_BE_HAS_CHECKED_COMPLETION 1
typedef struct rsx_draw_backend {
    void* user;

    /* Lifecycle and submission. submit_and_wait is fully synchronous: the
     * engine recycles its staging the moment it returns, which is the same
     * contract as rsx_live_draw.c's ld_flush (1659-1736). */
    int  (*init)(void* user, u32 width, u32 height);
    void (*shutdown)(void* user);
    void (*submit_and_wait)(void* user, u32 reason);

    /* Textures. `remap` is the raw TEXTURE_CONTROL1 crossbar and `rsx_fmt`
     * the SET_TEXTURE_FORMAT byte it is decoded against, because the crossbar
     * is a property of the view rather than of the pixels. Levels arrive one
     * upload each, already decoded to host rows by rsx_texture_decode. */
    u32  (*texture_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                           u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    void (*texture_upload)(void* user, u32 texture, u32 face, u32 mip,
                           u32 w, u32 h, const void* src, u32 row_bytes,
                           u32 rows);
    void (*texture_release)(void* user, u32 texture);

    /* Colour targets. `seed` is the guest's own bytes for the surface,
     * decoded to R,G,B,A rows, or NULL when they could not be resolved: a
     * title CPU-initialises its render targets and then samples them before
     * anything draws into them, which is why the D3D12 backend's off_rt_get
     * seeds a new target the same way. */
    u32  (*color_target_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                                const void* seed, u32 seed_row_bytes);
    void (*color_target_release)(void* user, u32 surface);
    /* Optional. Write R,G,B,A rows into a rectangle of a colour target: pixels
     * the guest put there outside any draw, with a 2D transfer. NULL when the
     * backend cannot, and the engine then leaves the target as it is. */
    void (*color_target_write)(void* user, u32 surface, u32 x, u32 y, u32 w,
                               u32 h, const void* rows, u32 row_bytes);
    /* A texture handle for a colour target a texture unit names, wearing that
     * unit's TEXTURE_CONTROL1 crossbar. An uploaded texture bakes the crossbar
     * in when it is decoded, so only a surface bind needs this; 0 means the
     * backend has no view and the engine binds the target itself. */
    u32  (*surface_view)(void* user, u32 surface, u32 remap, u32 rsx_format);

    /* One depth target per guest zeta address. */
    u32  (*depth_target_create)(void* user, u32 w, u32 h);
    void (*depth_target_release)(void* user, u32 depth);
    /* Resolve a depth target into a sampleable texture and return it; 0 when
     * the backend cannot. The engine only asks after a depth-writing draw. The
     * engine owns the result and releases it with texture_release once it has
     * a newer snapshot of the same target. A backend may keep one texture per
     * depth target and return that same handle again, refilled: the engine
     * then keeps it and releases nothing. */
    u32  (*depth_snapshot)(void* user, u32 depth, u32 w, u32 h);

    /* Pipelines, from the decompilers' HLSL plus the state that selects a
     * variant. This is the one call that hides D3DCompile against glslang
     * plus spirv-cross plus -newLibraryWithSource:, and the input layout with
     * it. 0 means the pair could not be built; the engine caches that.
     *
     * `rt_count` is how many colour attachments the pass will have, and every
     * one of them takes target A's blend and colour mask: a zero-initialised
     * secondary attachment writes nothing at all, which would leave a
     * deferred pass with only its first G-buffer plane. It is part of the
     * engine's pipeline key, because a host API matches a pipeline's
     * attachments against the pass it is encoded in. */
    u32  (*pipeline_create)(void* user, const char* vs_hlsl, const char* ps_hlsl,
                            const rsx_be_render_state* rs,
                            const rsx_vertex_layout_plan* layout,
                            u32 vertex_stride, rsx_be_format rt_fmt,
                            u32 rt_count);
    void (*pipeline_release)(void* user, u32 pipeline);

    /* Per-draw binding. The backend owns every ring the D3D12 engine used to
     * own itself, so the engine hands over CPU-side arrays and never mentions
     * a descriptor. */
    /* The colour targets this draw writes, and the depth attachment under
     * them. `count` is 1 for an ordinary draw and up to
     * RSX_BE_MAX_COLOR_TARGETS for an MRT set, whose members are all target
     * A's size and format -- the rule both render paths bind by, and the one
     * a host API enforces on a pass's attachments. */
    void (*bind_targets)(void* user, const u32* surfaces, u32 count, u32 depth);
    void (*bind_pipeline)(void* user, u32 pipeline);
    void (*bind_vs_constants)(void* user, const void* data, u32 bytes);
    void (*bind_ps_constants)(void* user, const void* data, u32 bytes);
    void (*bind_textures)(void* user, const u32* textures,
                          const rsx_be_sampler_desc* samplers, u32 mask);
    void (*bind_vertex_textures)(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask);
    void (*set_viewport)(void* user, float x, float y, float w, float h);
    void (*set_scissor)(void* user, u32 x, u32 y, u32 w, u32 h);
    void (*set_stencil_ref)(void* user, u32 ref);
    /* Optional: the depth bounds for the next draw, called before every
     * draw like the stencil reference. The test itself is pipeline state
     * (rsx_be_render_state.depth_bounds_test); a backend that leaves this
     * NULL draws as if the test were off. */
    void (*set_depth_bounds)(void* user, float min, float max);
    /* One draw. `indices` is NULL for a non-indexed one. Everything the
     * hardware has and the host does not -- quads, quad strips, fans,
     * polygons -- has already been expanded into a triangle list by the time
     * it gets here, so the topology is only ever one a host API has. */
    void (*draw)(void* user, rsx_topology topology, const void* vertices,
                 u32 vertex_count, u32 stride, const u32* indices,
                 u32 index_count);

    /* Clears, which are ordered against draws rather than folded into a pass:
     * a title draws the world, clears depth, and draws the weapon over it. */
    void (*clear_color)(void* user, u32 surface, const float rgba[4]);
    void (*clear_depth_stencil)(void* user, u32 depth, u32 flags,
                                float depth_value, u8 stencil);

    /* Present the named surface, and read a rectangle of one back. The rows
     * come back in the format the target was created with, so R,G,B,A for an
     * ordinary colour surface. */
    void (*present)(void* user, u32 surface);
    void (*readback)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                     void* out, u32 out_pitch);

    /* Optional: read a rectangle of a depth target back as floats in [0, 1],
     * `out_pitch` bytes per row. Returns 0 on success. The engine uses it to
     * store a depth buffer into guest memory when a texture reads those bytes
     * in a format of its own (a D24S8 buffer as A8R8G8B8, a Z16 shadow map as
     * DEPTH16); left NULL, such a texture reads guest memory as it is. */
    int  (*depth_readback)(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                           float* out, u32 out_pitch);
    /* Optional: store the top-left w x h of a depth target into `dst` as
     * D24S8 lays it out -- one big-endian word per pixel, depth clamped to
     * [0, 1] (NaN to 0) and rounded to 24 bits in the top three bytes, a zero
     * stencil byte -- after every recorded draw, converting on the GPU. The
     * bytes must equal what depth_readback plus the engine's own conversion
     * store. Returns 0 on success; on failure the engine falls back to
     * depth_readback. */
    int  (*depth_store_z24)(void* user, u32 depth, u32 w, u32 h,
                            u8* dst, u32 dst_pitch);
    /* Optional, with depth_store_z24: a texture reading the top-left w x h
     * of the words the last successful store wrote as linear A8R8G8B8 or
     * D8R8G8B8 (rsx_fmt, crossbar `remap`), sampling exactly as
     * texture_create + texture_upload of their decoded bytes would, built
     * on the GPU from the backend's own copy. 0 when it cannot; the engine
     * then decodes and uploads. */
    u32  (*depth_z24_texture)(void* user, u32 w, u32 h, u32 remap, u32 rsx_fmt);
    /* Optional: a texture that samples, as linear A8R8G8B8 or D8R8G8B8
     * (rsx_fmt, crossbar `remap`), exactly the D24S8 words depth_store_z24
     * would store for the top-left w x h of `depth`, built entirely on the
     * GPU. The conversion must be encoded at the backend's next submission,
     * after every draw recorded before this call; the engine submits with
     * submit_async right after, so no CPU wait and no guest write happen.
     * 0 when it cannot; the engine then stores through guest memory. */
    u32  (*depth_z24_view)(void* user, u32 depth, u32 w, u32 h, u32 remap, u32 rsx_fmt);
    /* Optional same-target colour feedback. Return a fresh, immutable texture
     * of the target's full physical extent and storage format. Its GPU copy
     * must execute after all preceding writes and before the next draw. The
     * engine owns the returned handle and releases it with texture_release.
     * 0 is a checked failure; NULL retains the legacy guest-upload route. */
    u32 (*color_snapshot)(void* user, u32 surface);

    /* Optional. 3D textures (SET_TEXTURE_FORMAT dimension 3, CONTROL3 depth):
     * a volume of `depth` slices per level, each slice one upload of decoded
     * rows. A backend that leaves these NULL gets the first slice as a 2D
     * texture through texture_create/texture_upload, as before. */
    u32  (*texture_create_3d)(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 depth, u32 mips, u32 remap, u32 rsx_fmt);
    void (*texture_upload_3d)(void* user, u32 texture, u32 z, u32 mip,
                              u32 w, u32 h, const void* src, u32 row_bytes);
    /* Optional certificate: 1 only after accepted work completes without error.
     * Appended for source compatibility; the old void callback is not proof. */
    int (*submit_and_wait_checked)(void* user, u32 reason);
    /* Optional bounded diagnostics: fence preceding work and point-sample
     * the actual selected 2D texture/view at mip 0 into an RGBA8 byte file.
     * Called only for explicitly armed capture offsets, before their draw. */
    int (*capture_texture_rgba8)(void* user, u32 texture, const char* path);
    /* Optional consumer-owned genuine completion tickets. Async submission
     * copies staging and retains all encoded resources until terminal status.
     * status: -1 failure/unknown,0 pending,1 actual successful completion. */
    u64 (*submit_async)(void* user,u32 reason);
    int (*completion_status)(void* user,u64 ticket,int wait);
    /* Optional. The next draw uses exactly the vertex constants the last
     * bind_vs_constants handed over: the engine asks only when not one byte
     * changed since. Return 1 when the backend reuses what it already holds
     * (it may keep the upload it made for the previous draw), 0 to have the
     * engine call bind_vs_constants with the bytes instead. */
    int (*rebind_vs_constants)(void* user);
    /* Optional pair: host-format vertex streams (rsx_vertex_host_streams_build,
     * PS3RECOMP_RSX_HOST_VERTEX_FORMATS). pipeline_create_host is
     * pipeline_create with one RSX_HOST_VF_* format per layout slot instead
     * of the float4 stride: slot i is attribute location i, read from its own
     * vertex buffer of tightly packed elements. draw_host draws with those
     * streams: `data` holds them all (`data_bytes`), slot i at offsets[i],
     * `vertex_count` elements each; `index_size` is 2 or 4. */
    u32  (*pipeline_create_host)(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                 const rsx_be_render_state* rs,
                                 const rsx_vertex_layout_plan* layout,
                                 const u8* host_formats, rsx_be_format rt_fmt,
                                 u32 rt_count);
    void (*draw_host)(void* user, rsx_topology topology, const void* data, u32 data_bytes,
                      const u32* offsets, u32 streams, u32 vertex_count,
                      const void* indices, u32 index_count, u32 index_size);
    /* Optional. bind_vs_constants for a program that reads only some rows:
     * the block is `bytes` long (512 constant rows, then the viewport
     * transform's two), the program reads the rows set in `row_mask` (bit r
     * of row_mask[r / 32], 16 words) and the last two, and the rest may hold
     * anything. The backend may stage just those (rsx_be_row_run walks them).
     * Without it the engine calls bind_vs_constants. */
    void (*bind_vs_constant_rows)(void* user, const void* data, u32 bytes,
                                  const u32* row_mask);
    /* Optional. 1 when `texture`, which texture_create made with exactly these
     * arguments, can take new contents through texture_upload of every face
     * and level into the same handle: every use recorded before those uploads
     * still reads the old contents and every use after them the new ones. The
     * engine then re-uploads a texture whose guest bytes changed into the
     * handle it has, instead of creating a new texture and releasing the old
     * one. 0, or NULL, keeps creating a new one. */
    int  (*texture_reusable)(void* user, u32 texture, rsx_be_format fmt, u32 w, u32 h,
                             u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    /* Optional. How many bytes of host texture data the engine's texture
     * cache may keep resident, asked once, after init: the cache then keeps
     * more than RSX_DRAW_ENGINE_TEXTURE_CACHE textures while the decoded
     * size of all of them fits (never fewer, never more than
     * RSX_DRAW_ENGINE_TEXTURE_CACHE_MAX). 0, or NULL, keeps the fixed
     * RSX_DRAW_ENGINE_TEXTURE_CACHE entries. */
    u64  (*texture_cache_budget)(void* user);
} rsx_draw_backend;

/* The next run of set rows in a 512-row mask at or after *row: its first row
 * in *row and its length in *count. 0 when none is left. */
static inline int rsx_be_row_run(const u32* row_mask, u32* row, u32* count)
{
    u32 r = *row;
    while (r < 512u && !(row_mask[r >> 5] >> (r & 31u))) r = (r | 31u) + 1u;
    while (r < 512u && !((row_mask[r >> 5] >> (r & 31u)) & 1u)) r++;
    if (r >= 512u) return 0;
    u32 e = r;
    while (e < 512u && ((row_mask[e >> 5] >> (e & 31u)) & 1u)) {
        if ((e & 31u) == 0 && row_mask[e >> 5] == 0xFFFFFFFFu) e += 32u; else e++;
    }
    *row = r; *count = e - r;
    return 1;
}

/* Does a block of `bytes` (rows, then the transform's two) hold every row
 * set in the mask? */
static inline int rsx_be_row_mask_fits(const u32* row_mask, u32 bytes)
{
    if (!row_mask || bytes < 32u) return 0;
    const u32 rows = (bytes - 32u) / 16u;
    u32 row = 0, n = 0, end = 0;
    for (; rsx_be_row_run(row_mask, &row, &n); row += n) end = row + n;
    return end <= rows;
}

/* ---- the engine --------------------------------------------------------- */

/* Register the backend the engine drives. Passing NULL unregisters it. */
void rsx_draw_engine_set_backend(const rsx_draw_backend* backend);

/* Is the engine the path this run takes? True when PS3RECOMP_RSX_ENGINE names
 * "dispatch" (or the backend asked for it by default) and a backend has been
 * registered. Read once and cached, so it is cheap in the FIFO walker. */
int  rsx_draw_engine_enabled(void);

/* Called by a backend that wants the engine to be the default path with no
 * environment set. PS3RECOMP_RSX_ENGINE=vtable still turns it off. */
void rsx_draw_engine_set_default(int on);

/* A runner with its own RSX IO map supplies its address resolver before init.
 * NULL restores the toolkit's cellGcm mapping. */
void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user);

int  rsx_draw_engine_init(u32 width, u32 height);
void rsx_draw_engine_shutdown(void);

/* One FIFO method, with its subchannel bits still on: the engine masks them
 * out itself, as rsx_live_draw_method (6902-6976) does, because a title whose
 * SPU-built command lists bind NV4097 to another subchannel would otherwise
 * write its state into the wrong register bank. */
void rsx_draw_engine_method(u32 method, u32 arg);
#define RSX_ENGINE_HAS_PICTURE_IDENTITIES 1
void rsx_draw_engine_method_at(u32 method,u32 arg,u32 data_ea);

/* cellGcmSetDisplayBuffer, so the flip can resolve a buffer id to a surface
 * the engine has actually rendered rather than to whatever is bound. */
void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height);

/* The guest's SET_REFERENCE sync point: submit and wait, so a title spinning
 * on its fence sees the GPU catch up. */
void rsx_draw_engine_flush(void);
int rsx_draw_engine_async_available(void);
/* Surfaces the engine stored over a cached texture's bytes again with the
 * same pixels, which therefore were not decoded or uploaded again
 * (PS3RECOMP_RSX_TEXTURE_REWRITE_HASH). */
unsigned long long rsx_draw_engine_texture_rewrites_unchanged(void);
/* Depth snapshots taken of a target the guest had only cleared since its
 * last store (docs/DEPTH_READS_FROM_THE_GPU.md). */
unsigned long long rsx_draw_engine_cleared_depth_snapshots(void);
/* Depth targets not stored into guest memory because the texture read at
 * their address is compressed, so other data lies there now; one count per
 * write to the target. */
unsigned long long rsx_draw_engine_depth_stores_kept_back(void);
/* The same for colour targets: not sampled as a compressed texture. */
unsigned long long rsx_draw_engine_surfaces_not_sampled(void);
/* Texture reads of depth that reached neither a snapshot, a GPU view nor a
 * guest-memory store (see the engine's one-time report). */
u64 rsx_draw_engine_depth_unstored_count(void);
/* Draws that bound vertex constants, and draws that reused the previous
 * draw's unchanged ones through rebind_vs_constants. */
void rsx_draw_engine_vs_constant_counts(unsigned long long* binds, unsigned long long* rebinds);
/* Of those binds, the ones made through bind_vs_constant_rows, and the bytes
 * they asked to be staged (the rows the program reads and the transform's). */
void rsx_draw_engine_vs_constant_row_counts(unsigned long long* row_binds, unsigned long long* row_bytes);
/* Fragment-program product lookups served from the engine's memo, and the
 * ones that walked the microcode (a new or changed program). */
void rsx_draw_engine_fp_memo_counts(unsigned long long* hits, unsigned long long* misses);
/* Draws whose pipeline-key inputs equaled the previous draw's (no key hash or
 * table probe), and draws that computed the key. */
void rsx_draw_engine_pipeline_memo_counts(unsigned long long* hits, unsigned long long* misses);
/* PS3RECOMP_RSX_PIPELINE_REUSE: draws that kept the previous draw's pipeline,
 * draws that gathered it, and (in verify mode 2) disagreements. */
void rsx_draw_engine_pipeline_reuse_counts(unsigned long long* hits, unsigned long long* misses,
                                           unsigned long long* mismatches);
/* Tests: what a write to register index `ridx` means to the pipeline key
 * (bit 0 relevant: it bumps the generation; bit 1 comparable: a write of the
 * value already there does not). */
unsigned rsx_draw_engine_pipeline_reuse_register_class(u32 ridx);
/* Tests: the engine's own per-method class bits for register index `ridx`
 * (4 plain for the dispatcher, 8 texture-unit offset word, 16 texture-unit
 * format word, 32 tracked by the external-program status). */
unsigned rsx_draw_engine_method_class(u32 ridx);
/* Repeat texture binds in one frame after a guest-memory write that missed
 * the texture (no re-check), and those a write may have touched (checked). */
void rsx_draw_engine_dirty_filter_counts(unsigned long long* skipped, unsigned long long* rechecked);
/* Draws uploaded as host-format vertex streams, and triangle lists the
 * builder refused (they took the float4 path). */
void rsx_draw_engine_host_vertex_counts(unsigned long long* draws, unsigned long long* refused);
/* Same-target colour reads the backend could not copy (no color_snapshot). */
u64 rsx_draw_engine_feedback_unserved_count(void);
u64 rsx_draw_engine_submit_async(void);
/* 1 while the command stream is inside a primitive (between BEGIN and END),
 * where rsx_draw_engine_submit_async refuses: the draw is not recorded yet. */
int rsx_draw_engine_in_primitive(void);
int rsx_draw_engine_completion_status(u64 ticket,int wait);
void rsx_draw_engine_set_report_barrier(int (*barrier)(void));

int rsx_draw_engine_flush_checked(void);
int rsx_draw_engine_checked_ready(void);
/* Publish a CPU write before exposing its guest allocation. Cache work stays
 * on the renderer consumer; this conservative generation invalidates all hashes. */
void rsx_draw_engine_mark_guest_dirty(u32 ea, u32 bytes);

/* ---- texture source override ---------------------------------------------
 *
 * An embedding application may show its own picture in place of a guest
 * texture, without writing guest memory: a game's button icons, for
 * example, replaced by key caps for a keyboard player. With no override set
 * (the default) nothing changes and the cost is one pointer test per decode.
 *
 * The override is asked each time a guest 2D texture is decoded (a cache
 * miss, or guest bytes that changed), with the texture's registers and its
 * guest source bytes. It returns 0 for "not mine". Otherwise it returns
 * RSX_TEXTURE_OVERRIDE_INTEREST, and may set *replacement to `span` bytes in
 * the same format and layout, which are decoded instead of the guest bytes
 * (NULL keeps the guest bytes). The replacement must stay valid until the
 * call that receives it returns to the engine's caller; the engine copies it
 * out during the decode.
 *
 * Every call to rsx_draw_engine_set_texture_override, including one that
 * sets the same function again, starts a new override generation: textures
 * that the override took an interest in are decoded again, with a fresh
 * question, the next time they are used. Others are not touched. Call it from
 * any thread; the question is asked on the renderer thread. */
typedef struct {
    u32 location, offset, format, width, height, levels, pitch, remap;
    u32 span;           /* bytes of the source, all levels */
    const u8* bytes;    /* the guest source bytes */
} rsx_texture_source;
#define RSX_TEXTURE_OVERRIDE_INTEREST 1
typedef int (*rsx_texture_override_fn)(void* user, const rsx_texture_source* source,
                                       const u8** replacement);
void rsx_draw_engine_set_texture_override(rsx_texture_override_fn fn, void* user);

/* Present whatever the frame has recorded, for a host that drives the flip
 * itself rather than through the FIFO's 0xE944. */
void rsx_draw_engine_present(void);
/* A runner retiring a queued flip names the buffer explicitly. */
void rsx_draw_engine_present_buffer(u32 buffer_id);
/* A flip the engine never sees as 0xE944 (a 0xFEAD driver word or the SetFlip
 * HLE, both handled by cellGcmSys): remember the buffer for the host's next
 * rsx_draw_engine_present() without presenting now. */
void rsx_draw_engine_note_flip(u32 buffer_id);

/* Guest memory and the surfaces the engine renders on the host GPU, kept
 * coherent around a 2D transfer (NV3089) that the FIFO walker performs on
 * guest memory. A title copies its rendered scene out to main memory for
 * post-processing, back into VRAM, and into its display buffer with such
 * transfers; on the engine those pixels exist only on the GPU.
 *
 * Before the transfer reads guest bytes, guest_read writes the pixels of any
 * engine surface in that rectangle back to guest memory. After it writes,
 * guest_wrote pushes the guest bytes into any engine surface the rectangle
 * falls in. `offset` is the rectangle's first byte, `pitch` the guest row
 * pitch, `w` and `h` in 32-bit pixels. Only 8-bit-per-channel surfaces laid
 * out with the same pitch take part; anything else is left alone. */
void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h);
void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h);

/* --- test hooks ---------------------------------------------------------- */

/* Draws that ran the guest's OWN programs in the last presented frame. A draw
 * through the built-in pair is not one of them. */
u32  rsx_draw_engine_guest_draws(void);

/* The centre pixel of the surface the last flip presented, as A8R8G8B8 --
 * the convention the RSX clear colour arrives in, so a host can compare the
 * two. Zero when nothing has been presented or the surface is not an
 * 8-bit-per-channel one. */
u32  rsx_draw_engine_readback_center(void);

/* ---- pieces the engine exposes for its own tests ------------------------ */
/*
 * These are the neutral parts the unit tests in libs/video/tests exercise
 * without a GPU: the surface set's keying, the texture cache's revalidation
 * and eviction, the pipeline key's stability, and restart-cut expansion.
 */

/* Decode the NV4097 render state out of the register file. */
void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* out);

/* Fold the structural render state into a pipeline key. The alpha REFERENCE
 * and everything else that lives in a constant buffer are deliberately left
 * out, so a title changing constants per draw does not multiply pipelines --
 * rsx_live_draw.c's ld_hash_structural_render_state (3148-3187). */
u64  rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash);

/* How many indices the topology expansion produces for `source_refs`
 * references cut at `cuts`, and the indices themselves. `indices` must have
 * room for the count. Triangle strips alternate winding per segment; a quad
 * strip pairs its vertices from each segment's own start, and a polygon is a
 * fan around each segment's own first vertex. */
u32  rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                          const u32* cuts, u32 cut_count);
void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices);

void rsx_draw_engine_set_owner_hooks(const rsx_original_owner_hooks *hooks);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DRAW_ENGINE_H */
