/* Lifetime of the batched Vulkan vertex uniform descriptor. No Vulkan
 * dependencies, so a skipped draw can be exercised without a device. */
#ifndef RSX_VK_VS_CACHE_H
#define RSX_VK_VS_CACHE_H

#include "ps3emu/ps3types.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    int valid, rebind, pending, invalidate_on_bind;
    u64 batch;
} rsx_vk_vs_cache;

static inline void rsx_vk_vs_init(rsx_vk_vs_cache* c)
{
    const char* e = getenv("PS3RECOMP_VK_VS_INVALIDATE_ON_BIND");
    memset(c, 0, sizeof *c);
    c->invalidate_on_bind = e && !strcmp(e, "1");
}

static inline void rsx_vk_vs_bind(rsx_vk_vs_cache* c)
{
    /* A later rebind only vouches for the shadow. Retire the previous
     * descriptor here, before any of the draw's early returns. */
    if (c->invalidate_on_bind) c->valid = 0;
    c->rebind = 0;
    c->pending = 1;  /* shadow changed, no corresponding arena upload yet */
}

static inline int rsx_vk_vs_reuse(const rsx_vk_vs_cache* c, int open, u64 batch,
                                  u64 last_bytes, u64 bytes)
{
    return c->rebind && c->valid && open && c->batch == batch && last_bytes == bytes;
}

static inline void rsx_vk_vs_uploaded(rsx_vk_vs_cache* c, u64 batch)
{
    c->batch = batch;
    c->valid = 1;
    c->pending = 0;
}
#endif
