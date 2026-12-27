/* Real present, swapchain and pump paths. No loader, GPU or SDL library.
 * python3 tools/test_vulkan_window.py */
#include <time.h>
static long simulated_ms;
static int skew_realtime;
static int fixture_clock(clockid_t id, struct timespec* out)
{
    if (!simulated_ms) {
        int rc = clock_gettime(id, out);
        if (id == CLOCK_REALTIME && skew_realtime) out->tv_sec -= 10;
        return rc;
    }
    *out = (struct timespec){simulated_ms / 1000, simulated_ms % 1000 * 1000000L};
    return 0;
}
#define clock_gettime fixture_clock
#include "../rsx_vulkan_backend.c"
#include <assert.h>

u32 cellGcm_flip_request_count(void) { return 0; }
void cellGcm_fifo_kick_notify(void) {}
void cellGcm_rsx_consumer_begin(void) {}
void cellGcm_rsx_consumer_end(void) {}

static SDL_Event event, next_event;
static int closed, width = 640, variable;
static VkResult acquire_result, create_result, present_result, support_result, idle_result;
static int no_formats;
static unsigned presents, surfaces, submissions;
static int surface_fails, fail_semaphore, unsupported, timeouts;
static unsigned replacements;
static VkSwapchainKHR live;
static unsigned creates, destroys, acquires, waits, semaphores;
static pthread_t owner;
static pthread_mutex_t driver_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t driver_cv = PTHREAD_COND_INITIALIZER;
static int block, entered, returned, expired, slow;
#ifdef VK_WAYLAND_PRESENTER
static VkResult queue_idle(VkQueue q) { assert(q == s_vk.queue); return VK_SUCCESS; }
#endif
static VkQueue last_queue;
static VkPresentModeKHR mode;
static int concurrent, display_hz = 60;
static atomic_int delay_ms;
static int clears, picture_w, picture_h;

int SDL_GetWindowDisplayIndex(SDL_Window* window)
{
    assert(pthread_equal(owner, pthread_self()));
    return 0;
}
int SDL_GetCurrentDisplayMode(int display, SDL_DisplayMode* out)
{
    assert(pthread_equal(owner, pthread_self()) && display == 0);
    *out = (SDL_DisplayMode){ .refresh_rate = display_hz };
    return 0;
}

int SDL_PollEvent(SDL_Event* e)
{
    if (!event.type) return 0;
    *e = event;
    if (next_event.type) { event = next_event; next_event.type = 0; }
    else event.type = 0;
    return 1;
}
Uint32 SDL_GetWindowID(SDL_Window* w) { return 1; }
void SDL_DestroyWindow(SDL_Window* w) { assert(pthread_equal(owner, pthread_self())); closed++; }
void SDL_QuitSubSystem(Uint32 flags) {}
void SDL_Vulkan_GetDrawableSize(SDL_Window* w, int* x, int* y) { *x = width; *y = 480; }
SDL_bool SDL_Vulkan_CreateSurface(SDL_Window* w, VkInstance i, VkSurfaceKHR* s)
{
    assert(pthread_equal(owner, pthread_self()));
    replacements++;
    if (surface_fails) return SDL_FALSE;
    *s = (VkSurfaceKHR)2;
    return SDL_TRUE;
}

static VkResult idle(VkDevice d) { waits++; return idle_result; }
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
    if (no_formats) { *n = 0; return VK_SUCCESS; }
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
    mode = info->presentMode;
    concurrent = info->imageSharingMode == VK_SHARING_MODE_CONCURRENT;
    if (concurrent) assert(info->queueFamilyIndexCount == 2 &&
                           !info->pQueueFamilyIndices[0] && info->pQueueFamilyIndices[1] == 1);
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
    if (timeouts) { timeouts--; return VK_TIMEOUT; }
    return acquire_result;
}

static void destroy_surface(VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks* a)
{
    assert(!live && s);
    surfaces++;
}
static VkResult support(VkPhysicalDevice d, u32 family, VkSurfaceKHR s, VkBool32* ok)
{
    *ok = !unsupported;
    return support_result;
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
    if (dst == s_vk.color.img) return; /* show also copies the staged image */
    const VkOffset3D* d = region->dstOffsets;
    assert(live && dst == s_vk.sc_images[1]);
    const int whole = d[1].x - d[0].x == (int)s_vk.sc_extent.width && d[1].y - d[0].y == (int)s_vk.sc_extent.height;
    assert(clears == !whole);
    clears = 0;
    picture_w = d[1].x - d[0].x; picture_h = d[1].y - d[0].y;
}
static void clear_window(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearColorValue* v,
                         u32 n, const VkImageSubresourceRange* r)
{
    assert(live && image == s_vk.sc_images[1] && layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && n == 1);
    clears++;
}
static atomic_int stop_shapes;
static void* change_shape(void* unused)
{
    while (!atomic_load(&stop_shapes)) {
        assert(!rsx_vulkan_backend_set_present_aspect(2, 1));
        assert(!rsx_vulkan_backend_set_present_aspect(1, 2));
    }
    return NULL;
}
static VkResult reset(VkDevice d, u32 n, const VkFence* f) { return VK_SUCCESS; }
static VkResult wait_fences(VkDevice d, u32 n, const VkFence* f, VkBool32 all, uint64_t t)
{
    return VK_SUCCESS;
}
static VkResult submit(VkQueue q, u32 n, const VkSubmitInfo* si, VkFence f)
{
    assert(q == s_vk.queue);
    if (si->signalSemaphoreCount)
        assert(live && si->waitSemaphoreCount && *si->pSignalSemaphores == s_vk.sc_done[1]);
    else assert(!si->waitSemaphoreCount);
    submissions++;
    return VK_SUCCESS;
}
static VkResult present(VkQueue q, const VkPresentInfoKHR* pi)
{
    assert(live && *pi->pSwapchains == live && *pi->pImageIndices == 1);
    assert(pi->waitSemaphoreCount == 1 && *pi->pWaitSemaphores == s_vk.sc_done[1]);
    last_queue = q;
    presents++;
    int ms = atomic_load(&delay_ms);
    if (ms) nanosleep(&(struct timespec){0, ms * 1000000L}, NULL);
    if (block) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += slow ? 45 : 3;  /* watchdog lets the old shared-queue path fail cleanly */
        pthread_mutex_lock(&driver_mu);
        entered = 1;
        pthread_cond_broadcast(&driver_cv);
        while (block && !expired)
            expired = pthread_cond_timedwait(&driver_cv, &driver_mu, &until) != 0;
        assert(live && *pi->pSwapchains == live && *pi->pImageIndices == 1);
        const VkResult result = present_result;
        returned = 1;
        pthread_cond_broadcast(&driver_cv);
        pthread_mutex_unlock(&driver_mu);
        return result;
    }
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

static void* show_one(void* arg)
{
    rsx_present_show_timing timing = {0};
    vk_pt_show(NULL, 0, &timing);
    return NULL;
}

#ifdef VK_WAYLAND_PRESENTER
static u32 graphics_count;
static void families(VkPhysicalDevice d, u32* count, VkQueueFamilyProperties* props)
{
    *count = 2;
    if (props) {
        props[0] = (VkQueueFamilyProperties){.queueCount = graphics_count};
        props[1] = (VkQueueFamilyProperties){.queueCount = 1};
    }
}
static void get_queue(VkDevice d, u32 family, u32 index, VkQueue* queue)
{
    assert(family == (graphics_count == 1) && index == (graphics_count == 2));
    *queue = (VkQueue)2;
}

static void queue_cases(void)
{
    pvkGetPhysicalDeviceQueueFamilyProperties = families;
    pvkGetDeviceQueue = get_queue;
    for (int i = 0; i < 3; ++i) {
        graphics_count = i ? 1 : 2;
        unsupported = i == 2;
        VkDeviceQueueCreateInfo qci[2] = {{.queueCount = 1}};
        VkDeviceCreateInfo dci = {.queueCreateInfoCount = 1, .pQueueCreateInfos = qci};
        vk_wsi_queues(qci, &dci);
        assert(qci[0].queueCount == graphics_count && dci.queueCreateInfoCount == 1 + (i == 1));
        if (i == 1) assert(qci[1].queueFamilyIndex == 1 && qci[1].queueCount == 1);
        vk_wsi_open(qci[0].queueCount == 2 || dci.queueCreateInfoCount == 2);
        vk_swapchain_clear();
        assert(vk_create_swapchain(&(int){0}) == VK_SUCCESS);
        assert(mode == (i == 2 ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR));
        assert(concurrent == (i == 1));
        vk_present_window();
        assert(last_queue == (i == 2 ? (VkQueue)1 : (VkQueue)2));
        assert(vk_wsi_stop());
    }
    uint64_t start = vkpt_now();
    for (int i = 0; i < 12; i++) vk_present_window();
    assert(vkpt_now() - start >= 150000000ull);
    vk_window_drop(NULL);
    assert(!live && closed && !semaphores);
    puts("PASS same family, concurrent sharing and paced single-queue fallback");
}

static void refresh_case(int hz)
{
    display_hz = hz;
    vk_wsi_open(0);
    vk_swapchain_clear();
    assert(vk_create_swapchain(&(int){0}) == VK_SUCCESS);
    assert(mode == (hz ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR));
    if (hz) {
        vk_present_window();
        uint64_t start = vkpt_now();
        for (int i = 0; i < 30; i++) vk_present_window();
        uint64_t elapsed = vkpt_now() - start;
        fprintf(stderr, "30 frames at %d Hz in %.1f ms\n", hz, elapsed / 1e6);
        assert(elapsed >= 210000000ull && elapsed < 390000000ull);
        event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1,
                                         .event = SDL_WINDOWEVENT_HIDDEN };
        assert(!rsx_vulkan_backend_pump_messages());
        start = vkpt_now();
        for (int i = 0; i < 12; i++) vk_present_window();
        assert(presents == 31 && vkpt_now() - start >= 160000000ull);
    }
    vk_window_drop(NULL);
    puts("PASS single-queue refresh selection");
}

static void resize_burst(void)
{
    for (int i = 0; i < 30; i++) {
        width++;
        event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1,
            .event = i % 2 ? SDL_WINDOWEVENT_SIZE_CHANGED : SDL_WINDOWEVENT_RESIZED };
        assert(!rsx_vulkan_backend_pump_messages());
        vk_present_window();
        assert(!rsx_vulkan_backend_pump_messages());
        vk_present_window();
        nanosleep(&(struct timespec){0, 5000000}, NULL);
    }
    nanosleep(&(struct timespec){0, 150000000}, NULL);
    vk_present_window();
    assert(!rsx_vulkan_backend_pump_messages());
    vk_present_window();
    fprintf(stderr, "30 size events: %u retirements, %u idle waits\n", destroys, waits);
    assert(destroys == 1 && waits == 1 && creates == 2 && s_vk.sc_extent.width == 670);
    vk_window_drop(NULL);
    puts("PASS one rebuild after resize burst");
}

/* Use the real ring, producer pacing and show thread. Stage stands in for
 * the guest GPU copy but still submits through the shared graphics queue. */
static int fake_stage(void* user, u32 slot, u32 surface)
{
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    return vk_queue_submit(&si, VK_NULL_HANDLE) == VK_SUCCESS;
}

static void delayed_frame(int drain)
{
    if (!s_vpt.pt) {
        vk_present_record_end(vk_present_record_begin());
        return;
    }
    vk_eng_present(NULL, 1);
    if (drain) {
        pthread_mutex_lock(&s_vpt.pt->mu);
        while (s_vpt.pt->stats.occupancy)
            pthread_cond_wait(&s_vpt.pt->cv, &s_vpt.pt->mu);
        pthread_mutex_unlock(&s_vpt.pt->mu);
    }
}

static void repeated_slow(int threaded)
{
    if (threaded) {
        for (int i = 0; i < VK_PT_SHOW_SLOTS; ++i) s_vpt.show_acquire[i] = (VkSemaphore)4;
        for (int i = 0; i < RSX_PRESENT_THREAD_MAX_DEPTH; ++i) s_vpt.img[i].img = (VkImage)1;
        const rsx_present_hooks hooks = { NULL, fake_stage, vk_pt_show, vk_pt_discard };
        s_vpt.pt = rsx_present_thread_create(&hooks, 3);
        assert(s_vpt.pt);
    }
    atomic_store(&delay_ms, 300);
    delayed_frame(1);   /* pay the first bound once */
    assert(atomic_load(&s_vk.wsi_stalled));
    uint64_t start = vkpt_now();
    unsigned frames = 0;
    while (vkpt_now() - start < 3000000000ull && frames <= 190) {
        delayed_frame(0);
        frames++;
    }
    fprintf(stderr, "%s: %u flips in %.3f s with 300 ms presents\n",
            threaded ? "show" : "direct", frames, (vkpt_now() - start) / 1e9);
    assert(frames >= 165 && frames <= 190 && atomic_load(&s_vk.wsi_stalled));
    if (threaded) {
        rsx_present_thread_stats stats;
        rsx_present_thread_get_stats(s_vpt.pt, &stats);
        assert(stats.presented >= 160 && !stats.stage_failed);
    }
    atomic_store(&delay_ms, 20);
    start = vkpt_now();
    while (atomic_load(&s_vk.wsi_stalled) && vkpt_now() - start < 1000000000ull)
        delayed_frame(1);
    assert(!atomic_load(&s_vk.wsi_stalled));
    start = vkpt_now();
    delayed_frame(1);
    assert(vkpt_now() - start >= 18000000ull);   /* synchronous again */
    if (threaded) {
        rsx_present_thread_destroy(s_vpt.pt);
        s_vpt.pt = NULL;
    }
}

static void followup(const char* which)
{
    if (!strcmp(which, "burst")) resize_burst();
    else if (!strcmp(which, "clock")) {
        atomic_store(&delay_ms, 300);
        skew_realtime = 1;
        uint64_t start = vkpt_now();
        vk_present_window();
        uint64_t elapsed = vkpt_now() - start;
        fprintf(stderr, "bound with skewed realtime: %.1f ms\n", elapsed / 1e6);
        assert(elapsed >= 85000000ull && elapsed < 240000000ull);
        assert(atomic_load(&s_vk.wsi_stalled));
        pthread_mutex_lock(&s_wsi.mu);
        while (s_wsi.busy) pthread_cond_wait(&s_wsi.cv, &s_wsi.mu);
        pthread_mutex_unlock(&s_wsi.mu);
    } else repeated_slow(!strcmp(which, "slow-show"));
    if (live) vk_window_drop(NULL);
    assert(!live && closed);
    printf("PASS %s\n", which);
}
#endif

/* Run unchanged against aff256af too. Only the optional queue setup differs. */
static void covered(const char* which)
{
    const int direct = !strcmp(which, "direct");
    vk_pg_init();
    s_vk.queue = (VkQueue)1;
    s_vk.eng_active = 1;
    for (u32 i = 0; i < VK_PRESENT_SLOTS; i++) {
        s_vk.present_cmds[i] = (VkCommandBuffer)(uintptr_t)(i + 1);
        s_vk.present_fences[i] = (VkFence)(uintptr_t)(i + 1);
    }
    s_vpt.img[0].img = (VkImage)1;
    s_vpt.show_acquire[0] = (VkSemaphore)4;
    assert(mode == VK_PRESENT_MODE_FIFO_KHR);
#ifdef VK_WAYLAND_PRESENTER
    if (!strcmp(which, "queues")) { queue_cases(); return; }
    if (!strcmp(which, "refresh")) { refresh_case(120); return; }
    if (!strcmp(which, "unknown")) { refresh_case(0); return; }
    assert(vk_wsi_start((VkQueue)2));
    if (!strcmp(which, "burst") || !strcmp(which, "clock") ||
        !strcmp(which, "slow-direct") || !strcmp(which, "slow-show")) {
        followup(which);
        return;
    }
#endif
    if (!strcmp(which, "normal")) {
        for (unsigned i = 1; i <= 12; ++i) {
            vk_present_window();
            assert(presents == i && acquires == i && submissions == i);
        }
        assert(last_queue == (VkQueue)2);
        vk_window_drop(NULL);
        assert(!live && closed && !semaphores);
        puts("PASS normal FIFO, one synchronous return per frame");
        return;
    }
    slow = !strcmp(which, "long");
    block = 1;
    pthread_t show;
    if (direct) vk_present_record_end((VkCommandBuffer)1);
    else assert(!pthread_create(&show, NULL, show_one, NULL));
    pthread_mutex_lock(&driver_mu);
    while (!entered) pthread_cond_wait(&driver_cv, &driver_mu);
    pthread_mutex_unlock(&driver_mu);
    /* A real guest submission needs queue_mu. On the old backend it can
     * return only AFTER the driver's watchdog ends the present. */
    for (int i = 0; i < 64; ++i)
        assert(vk_queue_submit(&(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO}, NULL) == VK_SUCCESS);
    pthread_mutex_lock(&driver_mu);
    assert(!returned && !expired && "guest submissions blocked behind present");
    pthread_mutex_unlock(&driver_mu);
    if (!direct) assert(!pthread_join(show, NULL));
    assert(last_queue == (VkQueue)2 && submissions == 65);
    uint64_t start = vkpt_now();
    const int frames = slow ? 1951 : 24;
    for (int i = 0; i < frames; ++i) {
        VkCommandBuffer cb = vk_present_record_begin();
        assert(cb);
        vk_present_record_end(cb);
    }
    assert(vkpt_now() - start >= 300000000ull);
    assert(submissions == 65u + frames && presents == 1 && acquires == 1);
    if (slow) {
        assert(vkpt_now() - start >= 32000000000ull);
        printf("submitted %d offscreen frames over %.3f s while present was blocked\n",
               frames, (vkpt_now() - start) / 1e9);
    }
#ifdef VK_WAYLAND_PRESENTER
    pvkQueueWaitIdle = queue_idle;
    assert(vk_device_idle() == VK_SUCCESS && !waits);
#endif
    const int quit = !strcmp(which, "blocked-quit");
    const int resize = !strcmp(which, "resize");
    if (quit || resize) {
        width = 960;
        event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1,
            .event = quit ? SDL_WINDOWEVENT_CLOSE : SDL_WINDOWEVENT_SIZE_CHANGED };
        assert(rsx_vulkan_backend_pump_messages() == (quit ? -1 : 0));
        if (quit) vk_window_drop(NULL);
        else {
            nanosleep(&(struct timespec){0, 150000000}, NULL);
            vk_present_window();
        }
        assert(!waits && !destroys && live && !closed);
    }
    pthread_mutex_lock(&driver_mu);
    assert(!returned && !expired);
    if (!strcmp(which, "late-loss")) present_result = VK_ERROR_SURFACE_LOST_KHR;
    block = 0;
    pthread_cond_broadcast(&driver_cv);
    while (!returned) pthread_cond_wait(&driver_cv, &driver_mu);
    pthread_mutex_unlock(&driver_mu);
#ifdef VK_WAYLAND_PRESENTER
    if (quit) {
        /* Simulate a later shutdown after the driver has fully returned. */
        pthread_mutex_lock(&s_wsi.mu);
        while (s_wsi.busy) pthread_cond_wait(&s_wsi.cv, &s_wsi.mu);
        pthread_mutex_unlock(&s_wsi.mu);
    }
#endif
    if (!quit) {
        start = vkpt_now();
        present_result = VK_SUCCESS;
        /* A fast probe, then a synchronous frame. Don't inspect the
         * driver's counters until the worker has handed them back. */
        while (atomic_load(&s_vk.wsi_stalled) && vkpt_now() - start < 1000000000ull) {
            vk_present_window();
            assert(!rsx_vulkan_backend_pump_messages());
        }
        assert(!atomic_load(&s_vk.wsi_stalled));
        assert(presents == 3 && acquires == 3 && vkpt_now() - start < 1000000000ull);
        if (resize) assert(destroys == 1 && s_vk.sc_extent.width == 960);
        if (!strcmp(which, "late-loss")) assert(replacements == 1 && destroys == 1);
    }
    vk_window_drop(NULL);
    if (s_vk.present_acquire[0]) release(s_vk.device, s_vk.present_acquire[0], NULL);
    assert(closed && !live && !semaphores);
    printf("PASS guest progress during blocked present, %s\n", which);
}

int main(int argc, char** argv)
{
    owner = pthread_self();
    assert(!rsx_vulkan_backend_pump_messages());  /* intentionally headless */
    s_vk.instance = (VkInstance)1;
    pvkDestroySurfaceKHR = destroy_surface;
    pvkGetPhysicalDeviceSurfaceSupportKHR = support;
    pvkResetCommandBuffer = reset_cmd;
    pvkBeginCommandBuffer = begin;
    pvkEndCommandBuffer = end;
    pvkCmdPipelineBarrier = barrier;
    pvkCmdBlitImage = blit;
    pvkCmdClearColorImage = clear_window;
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
    assert(vk_create_swapchain(&(int){0}) == 0);

    if (argc > 1 && !strncmp(argv[1], "covered-", 8)) {
        covered(argv[1] + 8);
        return 0;
    }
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
    if (argc > 1 && !strcmp(argv[1], "retry")) {
        simulated_ms = 1000;
        width = 0;
        lose();
        for (int i = 0; i < 10; ++i) {
            simulated_ms += 100;
            assert(!rsx_vulkan_backend_pump_messages() && !live);
        }
        width = 640;
        create_result = VK_NOT_READY;
        simulated_ms += 100;
        assert(!rsx_vulkan_backend_pump_messages() && creates == 2);
        create_result = VK_ERROR_INITIALIZATION_FAILED;
        for (int i = 1; i <= 300; ++i) {
            simulated_ms++;
            assert(!rsx_vulkan_backend_pump_messages() && creates == 2 + i / 100);
        }
        create_result = acquire_result = VK_SUCCESS;
        simulated_ms += 100;
        assert(!rsx_vulkan_backend_pump_messages() && live);
        vk_present_window();
        assert(presents == 1);
        puts("PASS changed reasons and 100 ms retry interval");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "formats")) {
        simulated_ms = 1000;
        no_formats = 1;
        lose();
        assert(!live);
        /* A TV reconnects on the retry at the visible failure limit. */
        for (int i = 1; i < 300; i++) {
            simulated_ms += 100;
            assert(!rsx_vulkan_backend_pump_messages() && !live);
        }
        no_formats = 0;
        simulated_ms += 100;
        assert(!rsx_vulkan_backend_pump_messages() && live);
        acquire_result = VK_SUCCESS;
        vk_present_window();
        assert(presents == 1);
        /* A later outage gets a fresh budget, shared across failure types.
         * Long interruptions must contribute no time. */
        idle_result = VK_ERROR_OUT_OF_HOST_MEMORY;
        lose();
        assert(live);
        idle_result = VK_SUCCESS;
        simulated_ms += 10000;
        create_result = VK_ERROR_FEATURE_NOT_PRESENT;
        assert(!rsx_vulkan_backend_pump_messages() && !live);
        event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1, .event = SDL_WINDOWEVENT_MINIMIZED };
        assert(!rsx_vulkan_backend_pump_messages());
        simulated_ms += 90000;
        event.window.event = SDL_WINDOWEVENT_RESTORED;
        event.type = SDL_WINDOWEVENT;
        assert(!rsx_vulkan_backend_pump_messages());
        simulated_ms += 10000;
        create_result = VK_ERROR_INITIALIZATION_FAILED;
        assert(!rsx_vulkan_backend_pump_messages());
        width = 0;
        simulated_ms += 100;
        assert(!rsx_vulkan_backend_pump_messages());
        simulated_ms += 90000;
        width = 640;
        assert(!rsx_vulkan_backend_pump_messages());
        /* Hide and restore may both be queued when pumping resumes. */
        event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1, .event = SDL_WINDOWEVENT_HIDDEN };
        next_event.window = (SDL_WindowEvent){ .type = SDL_WINDOWEVENT, .windowID = 1, .event = SDL_WINDOWEVENT_SHOWN };
        simulated_ms += 90000;
        assert(!rsx_vulkan_backend_pump_messages());
        /* The two 10 s stalls above count 1 s each, so 28 s remain. */
        for (int i = 1; i < 280; i++) {
            simulated_ms += 100;
            assert(!rsx_vulkan_backend_pump_messages());
        }
        simulated_ms += 100;
        assert(rsx_vulkan_backend_pump_messages() == -2);
        puts("PASS transient empty formats, visible time, pauses and budget reset");
        return 0;
    }
    if (argc > 1) {
        simulated_ms = 1000;
        surface_fails = !strcmp(argv[1], "surface");
        unsupported = !strcmp(argv[1], "support");
        if (!strcmp(argv[1], "lost")) create_result = VK_ERROR_SURFACE_LOST_KHR;
        timeouts = 1;  /* A visible present thread keeps this picture. */
        acquire_result = !strcmp(argv[1], "device") ? VK_ERROR_DEVICE_LOST : VK_ERROR_SURFACE_LOST_KHR;
        s_vpt.img[0].img = (VkImage)1;
        s_vpt.show_acquire[0] = (VkSemaphore)4;
        pthread_t worker;
        assert(!pthread_create(&worker, NULL, worker_loss, NULL));
        assert(!pthread_join(worker, NULL));
        assert(!closed && acquires == 2);
        if (acquire_result == VK_ERROR_SURFACE_LOST_KHR) {
            width = 0;
            for (int i = 0; i < 400; ++i) {
                assert(!rsx_vulkan_backend_pump_messages() && !replacements);
                simulated_ms += 100;
            }
            width = 640;
            for (int i = 0; i < 300; ++i) {
                assert(!rsx_vulkan_backend_pump_messages() && replacements == i + 1 && !closed);
                simulated_ms += 100;
            }
        }
        assert(rsx_vulkan_backend_pump_messages() == -2);
        unsigned attempts = creates;
        assert(rsx_vulkan_backend_pump_messages() == -2 && creates == attempts);
        vk_window_drop(NULL);  /* as with close, teardown belongs to the host */
        assert(closed == 1 && !live && !semaphores);
        printf("PASS fatal recovery case %s ends the session\n", argv[1]);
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

    simulated_ms = (long)(vkpt_now() / 1000000ull) + 100;
    create_result = VK_ERROR_INITIALIZATION_FAILED;
    lose();
    assert(!live && destroys == 3 && creates == 4);
    create_result = VK_SUCCESS;
    simulated_ms += 100;
    assert(rsx_vulkan_backend_pump_messages() == 0 && live && creates == 5);
    acquire_result = VK_SUCCESS;
    vk_present_window();
    assert(presents == 4);
    /* Abandon a partial chain (one semaphore succeeded) and recover. */
    fail_semaphore = 2;
    lose();
    assert(!live && semaphores == 2 && !s_vk.sc_done[0]);
    simulated_ms += 100;
    assert(rsx_vulkan_backend_pump_messages() == 0 && live && semaphores == 4);
    acquire_result = VK_ERROR_SURFACE_LOST_KHR;
    vk_present_window();
    surface_fails = 1;
    assert(!rsx_vulkan_backend_pump_messages() && !closed && !live);
    surface_fails = 0;
    unsupported = 1;
    simulated_ms += 100;
    assert(!rsx_vulkan_backend_pump_messages() && !closed && !live);
    unsupported = 0;
    support_result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    simulated_ms += 100;
    assert(!rsx_vulkan_backend_pump_messages() && !closed && !live);
    support_result = VK_SUCCESS;
    simulated_ms += 100;
    assert(!rsx_vulkan_backend_pump_messages() && replacements == 4 && live);
    acquire_result = VK_SUCCESS;
    vk_present_window();
    assert(presents == 5 && picture_w == (int)s_vk.sc_extent.width && picture_h == 480);
    /* The host's shape: used by the next present, whole when another thread
     * changes it, and kept until it is set again. */
    s_vk.width = 1280; s_vk.height = 720;
    vk_present_window();
    assert(presents == 6 && picture_w == 853 && picture_h == 480);
    assert(!rsx_vulkan_backend_set_present_aspect(4, 1));
    vk_present_window();
    assert(presents == 7 && picture_w == 960 && picture_h == 240);
    assert(!rsx_vulkan_backend_set_present_aspect(1, 2));
    pthread_t shapes;
    assert(!pthread_create(&shapes, NULL, change_shape, NULL));
    for (int i = 0; i < 200000; ++i) {
        vk_record_window_blit((VkCommandBuffer)1, 1);
        assert((picture_w == 960 && picture_h == 480) || (picture_w == 240 && picture_h == 480));
    }
    atomic_store(&stop_shapes, 1);
    pthread_join(shapes, NULL);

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
