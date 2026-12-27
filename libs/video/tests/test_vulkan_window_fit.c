/* python3 tools/test_vulkan_window_fit.py
 * Only the fields used by the recorder. Check the commands in submission
 * order, including the original full-frame path, without a window system. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int VkCommandBuffer;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { int aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct { int aspectMask, mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct {
    int sType, srcAccessMask, dstAccessMask, oldLayout, newLayout;
    int srcQueueFamilyIndex, dstQueueFamilyIndex, image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;
typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
} VkImageBlit;
typedef union { float float32[4]; } VkClearColorValue;
enum {
    VK_IMAGE_ASPECT_COLOR_BIT = 1, VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
    VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_PIPELINE_STAGE_TRANSFER_BIT,
    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_FILTER_LINEAR
};
static struct {
    u32 width, height, out_w, out_h;
    struct { int img; } color;
    struct { u32 width, height; } sc_extent;
    int sc_images[2];
} s_vk = {1280, 720, 1280, 720, {11}, {0, 0}, {22, 33}};

static int step, bars, left, top, right, bottom;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%ux%u step %d line %d: %s\n", s_vk.sc_extent.width, s_vk.sc_extent.height, \
            step, __LINE__, #expr); exit(1); } } while (0)

static void check_range(const VkImageSubresourceRange *r)
{
    CHECK(r->aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && !r->baseMipLevel && r->levelCount == 1);
    CHECK(!r->baseArrayLayer && r->layerCount == 1);
}

static void vk_barrier_image_on(int cb, int image, int aspect, int layout)
{
    CHECK(step == 0 && cb == 7 && image == 11);
    CHECK(aspect == VK_IMAGE_ASPECT_COLOR_BIT && layout == VK_IMAGE_LAYOUT_GENERAL);
    step++;
}

static void pvkCmdPipelineBarrier(int cb, int src, int dst, int flags, int nmem, void *mem,
                                  int nbuf, void *buf, int count, const VkImageMemoryBarrier *b)
{
    CHECK(cb == 7 && !flags && !nmem && !mem && !nbuf && !buf && count == 1);
    CHECK(b->sType == VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER && b->image == 33);
    CHECK(b->srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && b->dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    check_range(&b->subresourceRange);
    CHECK(src == VK_PIPELINE_STAGE_TRANSFER_BIT);
    CHECK(step == 1 || (bars && step == 3) || step == 3 + 2 * bars);
    int final = step == 3 + 2 * bars;
    CHECK(dst == (final ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT));
    CHECK(b->oldLayout == (step == 1 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
    CHECK(b->newLayout == (final ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
    CHECK(b->srcAccessMask == (step == 1 ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT));
    CHECK(b->dstAccessMask == (final ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT));
    step++;
}

/* Not static: a recorder without a clear must build and fail the checks. */
void pvkCmdClearColorImage(int cb, int image, int layout, const VkClearColorValue *v,
                           int count, const VkImageSubresourceRange *r)
{
    CHECK(bars && step == 2 && cb == 7 && image == 33 && layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(count == 1);
    check_range(r);
    CHECK(!v->float32[0] && !v->float32[1] && !v->float32[2] && v->float32[3] == 1);
    step++;
}

static void pvkCmdBlitImage(int cb, int src, int sl, int dst, int dl, int count, const VkImageBlit *b, int filter)
{
    CHECK(step == 2 + 2 * bars && cb == 7 && src == 11 && dst == 33);
    CHECK(sl == VK_IMAGE_LAYOUT_GENERAL && dl == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(count == 1 && filter == VK_FILTER_LINEAR);
    const VkImageSubresourceLayers layers[] = {b->srcSubresource, b->dstSubresource};
    for (int i = 0; i < 2; i++) {
        CHECK(layers[i].aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && !layers[i].mipLevel);
        CHECK(!layers[i].baseArrayLayer && layers[i].layerCount == 1);
    }
    const VkOffset3D *s = b->srcOffsets, *d = b->dstOffsets;
    CHECK(!s[0].x && !s[0].y && !s[0].z && s[1].z == 1);
    CHECK(s[1].x == (int)s_vk.out_w && s[1].y == (int)s_vk.out_h);
    CHECK(d[0].x == left && d[0].y == top && !d[0].z);
    CHECK(d[1].x == right && d[1].y == bottom && d[1].z == 1);
    step++;
}

int rsx_vulkan_backend_set_present_aspect(u32 width, u32 height);
#include "window_blit.inc"

static void fit(int w, int h, int x, int y, int width, int height)
{
    s_vk.sc_extent.width = w;
    s_vk.sc_extent.height = h;
    left = x; top = y; right = x + width; bottom = y + height;
    bars = width != w || height != h;
    step = 0;
    vk_record_window_blit(7, 1);
    CHECK(step == 4 + 2 * bars);
}

int main(void)
{
    for (int percent = 100; percent <= 400; percent += 50) {
        s_vk.out_w = 1280 * percent / 100;
        s_vk.out_h = 720 * percent / 100;
        fit(1280, 720, 0, 0, 1280, 720);
        fit(3440, 1440, 440, 0, 2560, 1440);
        fit(5120, 1440, 1280, 0, 2560, 1440);
        fit(2560, 1081, 319, 0, 1921, 1081);
        fit(1920, 1200, 0, 60, 1920, 1080);
        fit(1000, 1000, 0, 219, 1000, 562);
        fit(1024, 768, 0, 96, 1024, 576);
        fit(1080, 1920, 0, 656, 1080, 607);
        /* One spare pixel is rounding, two are bars. */
        fit(1366, 768, 0, 0, 1366, 768);
        fit(1921, 1080, 0, 0, 1921, 1080);
        fit(1537, 865, 0, 0, 1537, 865);
        fit(1922, 1080, 1, 0, 1920, 1080);
        fit(1360, 768, 0, 1, 1360, 765);
        fit(2000, 999, 112, 0, 1776, 999);
        fit(1, 8, 0, 3, 1, 1);
        fit(1, 1, 0, 0, 1, 1);
        fit(3840, 2160, 0, 0, 3840, 2160);
    }
    /* Large products and a non-16:9 guest with a rounded present image. */
    fit(16000000, 9000000, 0, 0, 16000000, 9000000);
    fit(20000000, 9000000, 2000000, 0, 16000000, 9000000);
    s_vk.width = 64; s_vk.height = 45; s_vk.out_w = 96; s_vk.out_h = 68;
    fit(1920, 1080, 192, 0, 1536, 1080);
    fit(640, 450, 0, 0, 640, 450);

    /* The host's shape replaces the display's from the next present on. */
    CHECK(rsx_vulkan_backend_set_present_aspect(16, 9) == 0);
    fit(1920, 1080, 0, 0, 1920, 1080);
    s_vk.width = 1280; s_vk.height = 720; s_vk.out_w = 1280; s_vk.out_h = 720;
    CHECK(rsx_vulkan_backend_set_present_aspect(3440, 1440) == 0);
    fit(3440, 1440, 0, 0, 3440, 1440);
    fit(1920, 1080, 0, 138, 1920, 803);
    fit(5120, 1440, 840, 0, 3440, 1440);
    /* Refused values leave it as it was. */
    const u32 bad[][2] = {{0, 0}, {0, 9}, {16, 0}, {65536, 9000}, {9000, 65536},
                          {(u32)-16, (u32)-9}, {17, 1}, {1, 17}, {65535, 1}};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(rsx_vulkan_backend_set_present_aspect(bad[i][0], bad[i][1]) == -1);
        fit(1920, 1080, 0, 138, 1920, 803);
    }
    CHECK(rsx_vulkan_backend_set_present_aspect(16, 1) == 0);
    fit(3, 40, 0, 19, 3, 1);
    CHECK(rsx_vulkan_backend_set_present_aspect(1, 16) == 0);
    fit(40, 3, 19, 0, 1, 3);
    CHECK(rsx_vulkan_backend_set_present_aspect(65535, 65535) == 0);
    fit(16384, 16384, 0, 0, 16384, 16384);
    fit(20000, 16384, 1808, 0, 16384, 16384);
    CHECK(rsx_vulkan_backend_set_present_aspect(1280, 720) == 0);
    fit(3440, 1440, 440, 0, 2560, 1440);
    puts("PASS Vulkan window fit and command order");
}
