/* Real present, swapchain and pump paths. No loader, GPU or SDL library.
 * python3 tools/test_vulkan_window.py */
#include "../rsx_vulkan_backend.c"
#include <assert.h>

u32 cellGcm_flip_request_count(void) { return 0; }
void cellGcm_fifo_kick_notify(void) {}
void cellGcm_rsx_consumer_begin(void) {}
void cellGcm_rsx_consumer_end(void) {}

static SDL_Event event;
static int closed, width = 640, variable;
static VkResult acquire_result, create_result, present_result;
static unsigned presents, surfaces, submissions;
static int surface_fails, fail_semaphore;
static VkSwapchainKHR live;
static unsigned creates, destroys, acquires, waits, semaphores;
static pthread_t owner;

int SDL_PollEvent(SDL_Event* e)
{
    if (!event.type) return 0;
    *e = event;
    event.type = 0;
    return 1;
}
Uint32 SDL_GetWindowID(SDL_Window* w) { return 1; }
void SDL_DestroyWindow(SDL_Window* w) { assert(pthread_equal(owner, pthread_self())); closed++; }
void SDL_QuitSubSystem(Uint32 flags) {}
void SDL_Vulkan_GetDrawableSize(SDL_Window* w, int* x, int* y) { *x = width; *y = 480; }
SDL_bool SDL_Vulkan_CreateSurface(SDL_Window* w, VkInstance i, VkSurfaceKHR* s)
{
    assert(pthread_equal(owner, pthread_self()));
    if (surface_fails) return SDL_FALSE;
    *s = (VkSurfaceKHR)2;
    return SDL_TRUE;
}

static VkResult idle(VkDevice d) { waits++; return VK_SUCCESS; }
static VkResult caps(VkPhysicalDevice d, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR* c)
{
    assert(pthread_equal(owner, pthread_self()));
    *c = (VkSurfaceCapabilitiesKHR){
        .currentExtent = variable ? (VkExtent2D){UINT32_MAX, UINT32_MAX} : (VkExtent2D){width, 480},
        .minImageExtent = {1, 1}, .maxImageExtent = {4096, 4096},
        .supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .minImageCount = 1 };
    return VK_SUCCESS;
}
static VkResult formats(VkPhysicalDevice d, VkSurfaceKHR s, u32* n, VkSurfaceFormatKHR* f)
{
    *n = 1;
    if (f) *f = (VkSurfaceFormatKHR){ .format = VK_FORMAT_B8G8R8A8_UNORM };
    return VK_SUCCESS;
}
static void properties(VkPhysicalDevice d, VkFormat f, VkFormatProperties* p)
{
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_BLIT_DST_BIT;
}
static VkResult create(VkDevice d, const VkSwapchainCreateInfoKHR* info,
                       const VkAllocationCallbacks* a, VkSwapchainKHR* sc)
{
    assert(width && info->imageExtent.width == width && info->oldSwapchain == live);
    creates++;
    if (create_result) return create_result;
    *sc = live = (VkSwapchainKHR)(uintptr_t)creates;
    return VK_SUCCESS;
}
static void destroy(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks* a)
{
    assert(sc && sc == live);
    live = VK_NULL_HANDLE;
    destroys++;
}
static VkResult images(VkDevice d, VkSwapchainKHR sc, u32* count, VkImage* out)
{
    assert(sc == live);
    *count = 2;
    if (out) { out[0] = (VkImage)1; out[1] = (VkImage)2; }
    return VK_SUCCESS;
}
static VkResult semaphore(VkDevice d, const VkSemaphoreCreateInfo* i,
                          const VkAllocationCallbacks* a, VkSemaphore* s)
{
    if (fail_semaphore && !--fail_semaphore) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *s = (VkSemaphore)(uintptr_t)++semaphores;
    return VK_SUCCESS;
}
static void release(VkDevice d, VkSemaphore s, const VkAllocationCallbacks* a)
{
    assert(s && semaphores);
    semaphores--;
}
static VkResult acquire(VkDevice d, VkSwapchainKHR sc, uint64_t timeout,
                        VkSemaphore s, VkFence f, u32* index)
{
    assert(live && sc == live && s && s_vk.sc_count == 2 && s_vk.sc_done[1]);
    acquires++;
    *index = 1;
    return acquire_result;
}

static void destroy_surface(VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks* a)
{
    assert(!live && s);
    surfaces++;
}
static VkResult support(VkPhysicalDevice d, u32 family, VkSurfaceKHR s, VkBool32* ok)
{
    *ok = VK_TRUE;
    return VK_SUCCESS;
}
static VkResult reset_cmd(VkCommandBuffer cb, VkCommandBufferResetFlags f) { return VK_SUCCESS; }
static VkResult begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) { return VK_SUCCESS; }
static VkResult end(VkCommandBuffer cb) { return VK_SUCCESS; }
static void barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                    VkDependencyFlags flags, u32 n, const VkMemoryBarrier* mem, u32 b,
                    const VkBufferMemoryBarrier* buf, u32 i, const VkImageMemoryBarrier* img) {}
static void blit(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl,
                 u32 n, const VkImageBlit* region, VkFilter f)
{
    assert(live && dst == s_vk.sc_images[1] && region->dstOffsets[1].x == width);
}
static VkResult reset(VkDevice d, u32 n, const VkFence* f) { return VK_SUCCESS; }
static VkResult wait_fences(VkDevice d, u32 n, const VkFence* f, VkBool32 all, uint64_t t)
{
    return VK_SUCCESS;
}
static VkResult submit(VkQueue q, u32 n, const VkSubmitInfo* si, VkFence f)
{
    if (si->signalSemaphoreCount)
        assert(live && si->waitSemaphoreCount && *si->pSignalSemaphores == s_vk.sc_done[1]);
    else assert(!si->waitSemaphoreCount);
    submissions++;
    return VK_SUCCESS;
}
static VkResult present(VkQueue q, const VkPresentInfoKHR* pi)
{
    assert(live && *pi->pSwapchains == live && *pi->pImageIndices == 1);
    presents++;
    return present_result;
}

static void lose(void)
{
    acquire_result = VK_ERROR_OUT_OF_DATE_KHR;
    vk_present_window();
    assert(rsx_vulkan_backend_pump_messages() == 0);
    assert(s_vk.windowed && !closed);
}

static void* worker_loss(void* arg)
{
    rsx_present_show_timing timing = {0};
    assert(!vk_pt_show(NULL, 0, &timing));
    return NULL;
}

int main(int argc, char** argv)
{
    owner = pthread_self();
    s_vk.instance = (VkInstance)1;
    pvkDestroySurfaceKHR = destroy_surface;
    pvkGetPhysicalDeviceSurfaceSupportKHR = support;
    pvkResetCommandBuffer = reset_cmd;
    pvkBeginCommandBuffer = begin;
    pvkEndCommandBuffer = end;
    pvkCmdPipelineBarrier = barrier;
    pvkCmdBlitImage = blit;
    pvkResetFences = reset;
    pvkWaitForFences = wait_fences;
    pvkQueueSubmit = submit;
    pvkQueuePresentKHR = present;
    pthread_mutex_init(&s_vk.queue_mu, NULL);
    s_vk.device = (VkDevice)1;
    s_vk.windowed = 1;
    s_vk.window = (SDL_Window*)1;
    s_vk.surface = (VkSurfaceKHR)1;
    pvkDeviceWaitIdle = idle;
    pvkGetPhysicalDeviceSurfaceCapabilitiesKHR = caps;
    pvkGetPhysicalDeviceSurfaceFormatsKHR = formats;
    pvkGetPhysicalDeviceFormatProperties = properties;
    pvkCreateSwapchainKHR = create;
    pvkDestroySwapchainKHR = destroy;
    pvkGetSwapchainImagesKHR = images;
    pvkCreateSemaphore = semaphore;
    pvkDestroySemaphore = release;
    pvkAcquireNextImageKHR = acquire;
    /* Match startup on both the original and the fixed backend. */
    s_vk.sem_acquire = (VkSemaphore)1;
    semaphores = 1;
    assert(vk_create_swapchain() == 0);

    if (argc > 1 && !strcmp(argv[1], "quit")) {
        width = 0;
        lose();
        event.type = SDL_QUIT;
        width = 640;
        assert(rsx_vulkan_backend_pump_messages() == -1 && !live);
        vk_window_drop(NULL);
        assert(closed == 1 && !semaphores);
        puts("PASS quit while suspended");
        return 0;
    }
    if (argc > 1) {
        /* The optional show thread must never touch SDL, even on failure. */
        surface_fails = !strcmp(argv[1], "surface");
        acquire_result = surface_fails ? VK_ERROR_SURFACE_LOST_KHR : VK_ERROR_DEVICE_LOST;
        s_vpt.img[0].img = (VkImage)1;
        s_vpt.show_acquire[0] = (VkSemaphore)4;
        pthread_t worker;
        assert(!pthread_create(&worker, NULL, worker_loss, NULL));
        assert(!pthread_join(worker, NULL));
        assert(!closed && acquires == 1);
        assert(rsx_vulkan_backend_pump_messages() == 0);
        assert(closed == 1 && !live && !semaphores && !s_vk.windowed && surfaces == 1);
        vk_present_window();
        assert(rsx_vulkan_backend_pump_messages() == 0 && creates == 1 && acquires == 1);
        printf("PASS permanent %s loss handled on window thread\n", argv[1]);
        return 0;
    }

    /* A single zero sample on restore must not close the window. */
    width = 0;
    lose();
    width = 800;
    assert(rsx_vulkan_backend_pump_messages() == 0);
    assert(live && s_vk.sc_extent.width == 800 && destroys == 1 && creates == 2);
    acquire_result = VK_SUCCESS;
    vk_present_window();
    assert(presents == 1);

    /* Variable extent: do not clamp a zero drawable up to the minimum.
     * Repeated direct presents must still submit their offscreen work. */
    variable = 1;
    present_result = VK_ERROR_OUT_OF_DATE_KHR;
    vk_present_window();
    width = 0;
    assert(rsx_vulkan_backend_pump_messages() == 0);
    assert(!live && !s_vk.sc_count && !s_vk.sc_done[0] && !s_vk.sc_images[0]);
    unsigned before = waits, calls = acquires, submitted = submissions;
    s_vk.eng_active = 1;
    uint64_t start = vkpt_now();
    for (int i = 0; i < 60; ++i) {
        vk_present_record_end((VkCommandBuffer)1);
        assert(rsx_vulkan_backend_pump_messages() == 0);
    }
    assert(vkpt_now() - start >= 800000000ull);
    s_show.pending = 1;
    assert(vk_show_service_locked() && !s_show.pending);
    assert(submissions == submitted + 60 && waits == before && acquires == calls && creates == 2);
    width = 960;
    event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1, .event = SDL_WINDOWEVENT_MINIMIZED };
    assert(rsx_vulkan_backend_pump_messages() == 0 && !live);
    event.window.event = SDL_WINDOWEVENT_RESTORED;
    event.type = SDL_WINDOWEVENT;
    assert(rsx_vulkan_backend_pump_messages() == 0 && live);
    present_result = VK_SUCCESS;
    vk_present_record_end((VkCommandBuffer)1);
    assert(presents == 3);

    create_result = VK_ERROR_INITIALIZATION_FAILED;
    lose();
    assert(!live && destroys == 3 && creates == 4);
    create_result = VK_SUCCESS;
    assert(rsx_vulkan_backend_pump_messages() == 0 && live && creates == 5);
    acquire_result = VK_SUCCESS;
    vk_present_window();
    assert(presents == 4);
    /* Abandon a partial chain (one semaphore succeeded) and recover. */
    fail_semaphore = 2;
    lose();
    assert(!live && semaphores == 2 && !s_vk.sc_done[0]);
    assert(rsx_vulkan_backend_pump_messages() == 0 && live && semaphores == 4);
    acquire_result = VK_ERROR_SURFACE_LOST_KHR;
    vk_present_window();
    assert(rsx_vulkan_backend_pump_messages() == 0 && surfaces == 1 && live);
    acquire_result = VK_SUCCESS;
    vk_present_window();
    assert(presents == 5);

    width = 0;
    lose();
    assert(!live);
    event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1, .event = SDL_WINDOWEVENT_CLOSE };
    width = 640;  /* Close wins over a simultaneous restore. */
    assert(rsx_vulkan_backend_pump_messages() == -1 && !live);
    assert(rsx_vulkan_backend_pump_messages() == -1 && !live);
    vk_window_drop(NULL);
    /* The direct ring owns its acquire semaphore until backend shutdown. */
    assert(closed == 1 && semaphores == 1 && s_vk.present_acquire[0]);
    release(s_vk.device, s_vk.present_acquire[0], NULL);
    pthread_mutex_destroy(&s_vk.queue_mu);
    puts("PASS zero once / prolonged / restore, pacing, create failure, surface recovery and close");
    return 0;
}
