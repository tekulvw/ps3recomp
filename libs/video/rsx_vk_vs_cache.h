/* Lifetime of the batched Vulkan vertex uniform descriptor. No Vulkan
 * dependencies, so a skipped draw can be exercised without a device. */
#ifndef RSX_VK_VS_CACHE_H
#define RSX_VK_VS_CACHE_H

typedef struct {
    int valid, rebind, pending;
    u64 batch;
} rsx_vk_vs_cache;

static inline void rsx_vk_vs_bind(rsx_vk_vs_cache* c)
{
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
