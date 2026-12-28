/* The Vulkan engine's sampler cache, its log and its retirement, with the
 * production code (tools/test_vulkan_sampler_cache.py extracts it) against
 * counting stand-ins for Vulkan and for batch completion. No GPU, no SDK. */
#include "rsx_draw_engine.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int VkSamplerAddressMode;
typedef unsigned VkSampler, VkFramebuffer, VkPipeline, vk_buffer, vk_image;
typedef struct {
    int sType, magFilter, minFilter, mipmapMode, addressModeU, addressModeV, addressModeW, borderColor;
    float minLod, maxLod;
} VkSamplerCreateInfo;
enum { VK_SUCCESS, VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, VK_FILTER_LINEAR, VK_FILTER_NEAREST,
       VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
       VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
       VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };

enum { FALLBACK = 9999, MAX_MADE = 9000 };
static struct { int device; VkSampler sampler; } s_vk = { 0, FALLBACK };
static VkSamplerCreateInfo made[MAX_MADE];
static u8 dead[MAX_MADE];
static unsigned created, destroyed, attempts, refuse, latched, failures;
static uint64_t now_ns = 1;
static char logged[8192];

static int pvkCreateSampler(int dev, const VkSamplerCreateInfo* ci, void* a, VkSampler* out)
{
    (void)dev; (void)a;
    attempts++;
    if (refuse) return -1;
    if (created + 1 >= MAX_MADE) abort();
    *out = ++created;
    made[*out] = *ci;
    return VK_SUCCESS;
}
static void pvkDestroySampler(int dev, VkSampler s, void* a)
{
    (void)dev; (void)a;
    if (!s || s >= MAX_MADE || dead[s]) abort();   /* never twice, never the fallback */
    dead[s] = 1; destroyed++;
}
static void test_log(const char* fmt, ...)
{
    const size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt); vsnprintf(logged + n, sizeof logged - n, fmt, ap); va_end(ap);
}
#define VK_LOG(...) test_log(__VA_ARGS__)
static uint64_t test_now(void) { return now_ns; }
#define rsx_build_now_ns test_now
static void vk_e5_fail(const char* what) { (void)what; latched++; }
static int vk_e5_reap(u64 until, int wait) { (void)until; (void)wait; return 0; }
#define vk_destroy_image_now(x)        abort()
#define vk_destroy_buffer_now(x)       abort()
#define vk_e5_destroy_spare_or_keep(x) abort()
#define vk_stage_keep_or_destroy(x)    abort()
#define pvkDestroyFramebuffer(...)     abort()
#define pvkDestroyPipeline(...)        abort()

#include "sampler_types.inc"
static int s_bat_on = 1;
static struct { int ready; u64 issued, completed; } s_e5;
static struct { int open; u32 cap, nret, retired; vk_bat_retired* ret; } s_bat;
#include "sampler_cache.inc"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)

/* Clamps as the registers hold them, 1/256ths; trilinear, repeat. */
static VkSampler get(u32 lo, u32 hi)
{
    rsx_be_sampler_desc d;
    memset(&d, 0, sizeof d);
    eng_decode_sampler(0x02060000u, 0x010101u, (lo << 19) | (hi << 7), &d);
    return vk_eng_sampler(&d);
}
static unsigned count(const char* text)
{
    unsigned n = 0;
    for (const char* p = logged; (p = strstr(p, text)); p++) n++;
    return n;
}

/* PS3RECOMP_VK_SAMPLER_LIMIT=N: the old cache with room for N states. */
static int old_behaviour(u32 limit)
{
    VkSampler own[256];
    char line[160];
    s_bat.open = 1;
    for (u32 i = 0; i < limit; i++) {
        own[i] = get(i * 16, 4080);
        CHECK(own[i] != FALLBACK && made[own[i]].minLod == (float)i / 16.0f);
    }
    CHECK(!s_esamp_fallbacks);
    for (u32 i = limit; i < 255; i++) CHECK(get(i * 16, 4080) == FALLBACK);
    for (u32 i = 0; i < limit; i++) CHECK(get(i * 16, 4080) == own[i]);
    const unsigned past = limit < 255 ? 255 - limit : 0;
    CHECK(created == limit && !destroyed && !s_bat.nret && s_esamp_fallbacks == past);
    CHECK(count("sampler fallback used") == (past ? 1u : 0u) && count("OLD behaviour") == 1);
    CHECK(count("(minute)") == 0);
    now_ns += 60000000000ull;
    for (int i = 0; i < 1024; i++) get(0, 4080);
    snprintf(line, sizeof line, "sampler lab (minute): limit=%u states=255 min_lod_states=254 "
             "fallbacks=%u min_lod_fallbacks=%u\n", limit, past, past);
    CHECK(count(line) == 1);
    vk_eng_sampler_lab_end(); vk_eng_sampler_lab_end();
    CHECK(count("sampler lab (exit): limit=") == 1);
    printf("sampler limit %u: %u fallbacks, %u failures\n", limit, past, failures);
    return failures != 0;
}

int main(void)
{
    const char* limit = getenv("PS3RECOMP_VK_SAMPLER_LIMIT");
    if (limit && atoi(limit) > 0) return old_behaviour((u32)atoi(limit));
    /* Neighbouring clamps are different states, up to the largest. */
    s_bat.open = 1;
    const VkSampler base = get(2048, 2560);
    CHECK(base && base != FALLBACK && get(2048, 2560) == base && created == 1);
    CHECK(made[get(2049, 2560)].minLod == 2049.0f / 256.0f);
    CHECK(made[get(2048, 2561)].maxLod == 2561.0f / 256.0f);
    CHECK(made[get(4095, 4095)].minLod == 4095.0f / 256.0f);
    CHECK(created == 4 && s_esamp_states == 4);

    /* Far more states than the cache holds: each draw of 16 units gets its own
     * clamps, and none of its samplers is retired while it is put together. */
    for (u32 first = 0; first < 1024; first += 16) {
        VkSampler unit[16];
        for (u32 u = 0; u < 16; u++) unit[u] = get(first + u, 4000);
        for (u32 u = 0; u < 16; u++) {
            CHECK(unit[u] != FALLBACK && made[unit[u]].minLod == (float)(first + u) / 256.0f);
            CHECK(get(first + u, 4000) == unit[u]);
        }
    }
    CHECK(!s_esamp_fallbacks && s_esamp_states == 4 + 1024 && created == 4 + 1024);
    CHECK(s_esamp_count == VK_ENG_SAMP_CACHE);
    CHECK(count("more than 64 ") == 1 && count("more than 128 ") == 1 && count("more than 256 ") == 1);
    CHECK(count("fallback") == 0);

    /* Everything pushed out waits for the open batch, then for its ticket. */
    vk_bat_reap();
    CHECK(!destroyed && s_bat.nret == created - VK_ENG_SAMP_CACHE);
    s_bat.open = 0; s_e5.issued = 17; s_e5.completed = 16;
    for (u32 i = 0; i < s_bat.nret; i++) { CHECK(!s_bat.ret[i].ticket); s_bat.ret[i].ticket = 17; }
    vk_bat_reap();
    CHECK(!destroyed);
    get(1500, 4000);                       /* no open batch, one in flight: also waits */
    CHECK(!destroyed);
    s_e5.completed = 17;
    vk_bat_reap();
    CHECK(!s_bat.nret && destroyed == created - VK_ENG_SAMP_CACHE);
    for (u32 i = 0; i < s_esamp_count; i++) CHECK(!dead[s_esamp[i].s]);

    /* A state used all along is not the one that goes. */
    const VkSampler kept = get(1500, 4000);
    for (u32 i = 0; i < 600; i++) { get(i, 3000); CHECK(get(1500, 4000) == kept); }
    /* Nothing in flight: gone at once. */
    CHECK(!s_bat.nret && destroyed == created - VK_ENG_SAMP_CACHE);

    /* A failed creation: said once, tried again only after a second, nothing
     * latched, and the states already there keep working. */
    const unsigned before = attempts;
    refuse = 1;
    for (int i = 0; i < 1000; i++) CHECK(get(5, 77) == FALLBACK && get(6, 77) == FALLBACK);
    CHECK(attempts == before + 1 && s_esamp_fallbacks == 2000 && count("sampler fallback used") == 1);
    CHECK(get(1500, 4000) == kept);
    now_ns += 1000000000ull;
    CHECK(get(5, 77) == FALLBACK && attempts == before + 2);
    refuse = 0;
    now_ns += 1000000000ull;
    const VkSampler healed = get(5, 77);
    CHECK(healed != FALLBACK && made[healed].minLod == 5.0f / 256.0f && get(5, 77) == healed);
    CHECK(get(6, 77) != FALLBACK && count("sampler fallback used") == 1 && !latched);

    /* The count of states stops before its table is full. */
    for (u32 i = 0; i < 4000; i++) get(i, 4094);
    CHECK(s_esamp_states == VK_ENG_SAMP_SEEN / 4 * 3 && !latched);

    CHECK(count(limit ? "=0 ignored" : "unset, fixed cache") == 1 && count("sampler lab (minute)") == 0);
    now_ns += 60000000000ull;
    for (int i = 0; i < 1024; i++) get(1500, 4000);
    CHECK(count("sampler lab (minute): limit=off states=3072 ") == 1);
    CHECK(count("fallbacks=2001 min_lod_fallbacks=2001\n") == 1);
    free(s_bat.ret);
    printf("sampler cache: %u created, %u destroyed, %u failures\n", created, destroyed, failures);
    return failures != 0;
}
