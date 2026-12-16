/* Reserved queue order: the opt-in hold deadline and arrival reservations
 * (docs/native-queue-order-at-arrival.md). The real Vulkan backend runs
 * against a recording stand-in for the queue: no device, GPU or window.
 * Submissions are named by their command buffer handle (1, 2, ... for
 * original work, 100+ for native batches); a present logs PRESENT, a
 * device-idle wait IDLE. argv[1] "env": the PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS
 * run, with a version-1 host only. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rsx_vulkan_backend.c"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

enum { PRESENT = -1, IDLE = -2, MAX_LOG = 256, MAX_FENCE = 256 };
static pthread_mutex_t s_log_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_log[MAX_LOG], s_log_n;
static int s_fence_submitted[MAX_FENCE];
static void log_add(int v) { pthread_mutex_lock(&s_log_mu); assert(s_log_n < MAX_LOG); s_log[s_log_n++] = v; pthread_mutex_unlock(&s_log_mu); }
static int log_count(void) { pthread_mutex_lock(&s_log_mu); int n = s_log_n; pthread_mutex_unlock(&s_log_mu); return n; }
static int log_has(int v) { pthread_mutex_lock(&s_log_mu); int f = 0; for (int i = 0; i < s_log_n; i++) f |= s_log[i] == v; pthread_mutex_unlock(&s_log_mu); return f; }
/* The log since `from` equals the given sequence. */
static void log_expect(int from, const int* want, int n)
{
    pthread_mutex_lock(&s_log_mu);
    if (s_log_n - from != n) { fprintf(stderr, "log has %d entries after %d, want %d:", s_log_n - from, from, n);
        for (int i = from; i < s_log_n; i++) fprintf(stderr, " %d", s_log[i]); fprintf(stderr, "\n"); }
    assert(s_log_n - from == n);
    for (int i = 0; i < n; i++) assert(s_log[from + i] == want[i]);
    pthread_mutex_unlock(&s_log_mu);
}

/* The stand-in queue: submissions land in the log, in queue order. */
static VkResult VKAPI_CALL fake_submit(VkQueue q, uint32_t count, const VkSubmitInfo* si, VkFence fence)
{
    assert(q == s_vk.queue);
    for (uint32_t i = 0; i < count; i++) {
        assert(si[i].commandBufferCount == 1);
        log_add((int)(uintptr_t)si[i].pCommandBuffers[0]);
    }
    if (fence) { assert((uintptr_t)fence < MAX_FENCE); s_fence_submitted[(uintptr_t)fence] = 1; }
    return VK_SUCCESS;
}
/* A fence that never reached the queue would hang a real wait: report it. */
static VkResult VKAPI_CALL fake_wait(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t timeout)
{
    (void)d; (void)all; (void)timeout;
    for (uint32_t i = 0; i < n; i++) if (!s_fence_submitted[(uintptr_t)f[i]]) return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fake_status(VkDevice d, VkFence f) { (void)d; return s_fence_submitted[(uintptr_t)f] ? VK_SUCCESS : VK_NOT_READY; }
static VkResult VKAPI_CALL fake_present(VkQueue q, const VkPresentInfoKHR* pi) { (void)q; (void)pi; log_add(PRESENT); return VK_SUCCESS; }
static VkResult VKAPI_CALL fake_idle(VkDevice d) { (void)d; log_add(IDLE); return VK_SUCCESS; }

/* What the backend links against outside this fixture. */
static rsx_native_watch_observer_fn s_observer; static void* s_observer_user; static int s_observer_sets;
int cellGcm_native_handoff_set_watch_observer(rsx_native_watch_observer_fn fn, void* user)
{
    s_observer_sets++; s_observer = fn; s_observer_user = user; return 0;
}
static int s_consumer_leases;
void cellGcm_rsx_consumer_begin(void) { s_consumer_leases++; }
void cellGcm_rsx_consumer_end(void) { s_consumer_leases--; }
void cellGcm_fifo_kick_notify(void) {}
static int s_engine_guard;   /* the engine's partial-primitive/ready guard */
int rsx_draw_engine_native_registers(const uint32_t* methods, uint32_t* values, uint32_t count)
{
    assert(count == 1 && methods[0] == NV4097_SET_BEGIN_END);
    assert(s_vulkan_owner_thread.original_depth);          /* runs inside the consumer's original scope */
    values[0] = 0; return s_engine_guard;
}

static double ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void sleep_ms(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

/* One original submission, on this thread inside an original scope, as the
 * FIFO consumer makes them. Its fence has the same number. */
static void original(int id)
{
    assert(vulkan_owner_begin(1));
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)id;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    assert(vk_queue_submit(&si, (VkFence)(uintptr_t)id) == VK_SUCCESS);
    vulkan_owner_finish(1);
}
static int native(const rsx_native_queue_order* o, uint64_t token, int id)
{
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)id;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    return o->submit(o->userdata, o->lifetime, token, &si, (void*)(uintptr_t)id);
}
/* A version-1 reservation under the native lease at a clean boundary. */
static int lease_reserve(const rsx_native_queue_order* o, uint64_t* token)
{
    s_vulkan_owner.dirty = 0;                                /* as a successful native boundary leaves it */
    assert(vulkan_borrow_begin(o->userdata, o->lifetime) == 0);
    const int r = o->reserve(o->userdata, o->lifetime, token);
    vulkan_borrow_end(o->userdata, o->lifetime);
    return r;
}
/* The GCM consumer reporting a watch: observer, consume, observer. */
static int s_take_in_consume = 1;
static int arrive(const rsx_native_queue_order_v2* q, uint64_t cookie, int32_t status, uint64_t* token)
{
    *token = 0;
    int taken = -100;
    if (s_observer) s_observer(s_observer_user, cookie, status, RSX_NATIVE_WATCH_BEFORE_CONSUME);
    if (s_take_in_consume) taken = q->take_arrival(q->base.userdata, q->base.lifetime, cookie, token);
    if (s_observer) s_observer(s_observer_user, cookie, status, RSX_NATIVE_WATCH_AFTER_CONSUME);
    return taken;
}
static rsx_native_queue_order_stats stats(const rsx_native_queue_order_v2* q)
{
    rsx_native_queue_order_stats st = { .abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI, .struct_size = sizeof st };
    assert(q->stats(q->base.userdata, q->base.lifetime, &st) == 0);
    return st;
}

typedef struct { int kind; VkFence fence; double ms; VkResult r; volatile int done; } waiter;
enum { WAIT_FENCE, WAIT_PRESENT, WAIT_IDLE };
static void* waiter_run(void* arg)
{
    waiter* w = (waiter*)arg;
    const double t0 = ms_now();
    if (w->kind == WAIT_FENCE) w->r = vk_fence_wait(w->fence);
    else if (w->kind == WAIT_PRESENT) { VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR }; w->r = vk_queue_present_core(&pi); }
    else { vk_device_idle(); w->r = VK_SUCCESS; }
    w->ms = ms_now() - t0;
    __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void start(pthread_t* t, waiter* w) { assert(pthread_create(t, NULL, waiter_run, w) == 0); }
typedef struct { const rsx_native_queue_order* o; uint64_t token; int id, delay_ms, status; } worker;
static void* worker_run(void* arg)
{
    worker* k = (worker*)arg;
    sleep_ms(k->delay_ms);
    k->status = k->id ? native(k->o, k->token, k->id) : k->o->submit(k->o->userdata, k->o->lifetime, k->token, NULL, NULL);
    return NULL;
}

static void fixture_init(void)
{
    setenv("PS3RECOMP_RSX_NATIVE_OWNER", "1", 1);
    s_vk.device = (VkDevice)(uintptr_t)0xD0;
    s_vk.queue = (VkQueue)(uintptr_t)0xC0;
    pthread_mutex_init(&s_vk.queue_mu, NULL); pthread_mutex_init(&s_vk.present_mu, NULL);   /* as device creation does */
    pvkQueueSubmit = fake_submit; pvkWaitForFences = fake_wait; pvkGetFenceStatus = fake_status;
    pvkQueuePresentKHR = fake_present; pvkDeviceWaitIdle = fake_idle;
    s_vulkan_owner.generation = 1; s_vulkan_owner.retained = 1; s_vulkan_owner.dirty = 0;
}

/* Without the opt-in: no observer, no deadline; a hold still holds a fence
 * wait and a present for as long as the reservation is open, as before. */
static void check_off_by_default(void)
{
    rsx_native_queue_order o = { .abi_version = RSX_NATIVE_QUEUE_ORDER_ABI, .struct_size = sizeof o };
    assert(rsx_vulkan_backend_queue_order(&o) == 0 && o.lifetime == 1);
    assert(!s_observer && !s_observer_sets);
    const int from = log_count();
    original(1);
    uint64_t token = 0;
    assert(lease_reserve(&o, &token) == 0 && token);
    assert(s_hold.active && !s_hold.deadline_ns);
    original(2);
    assert(vk_fence_status((VkFence)(uintptr_t)2) == VK_NOT_READY);
    pthread_t tf, tp; waiter wf = { .kind = WAIT_FENCE, .fence = (VkFence)(uintptr_t)2 }, wp = { .kind = WAIT_PRESENT };
    start(&tf, &wf); start(&tp, &wp);
    sleep_ms(400);                                           /* longer than any deadline used below */
    assert(!__atomic_load_n(&wf.done, __ATOMIC_ACQUIRE) && !__atomic_load_n(&wp.done, __ATOMIC_ACQUIRE));
    assert(s_hold.active && !s_hold.timeouts);
    assert(native(&o, token, 100) == VK_SUCCESS);
    pthread_join(tf, NULL); pthread_join(tp, NULL);
    assert(wf.r == VK_SUCCESS && wp.r == VK_SUCCESS);
    log_expect(from, (int[]){ 1, 100, 2, PRESENT }, 4);
    assert(native(&o, token, 101) == -3);                    /* consumed: an unknown token, as before */
    assert(!s_hold.timeouts && !s_hold.latched && !s_hold.expired_token && s_hold.timeout_read && !s_hold.env_timeout_ns);
    printf("off by default: no observer, no deadline; a fence wait and a present held %.0f ms until the native submit\n", wf.ms);
}

/* The hold starts at the arrival, on the consumer, with no lease; the native
 * worker alone releases it; the consumer goes on recording meanwhile. */
static void check_arrival_submit(const rsx_native_queue_order_v2* q)
{
    const rsx_native_queue_order* o = &q->base;
    assert(q->arm_arrival(o->userdata, o->lifetime, 0) == -1);
    assert(q->arm_arrival(o->userdata, o->lifetime + 1, 11) == -3);
    assert(q->arm_arrival(o->userdata, o->lifetime, 11) == 0);
    assert(q->arm_arrival(o->userdata, o->lifetime, 11) == -4);           /* armed once */
    const int from = log_count();
    original(3);                                                          /* before the header */
    const rsx_native_queue_order_stats before = stats(q);
    s_vulkan_owner.dirty = 1;                                             /* the lease could not be had here */
    uint64_t token = 0;
    assert(arrive(q, 11, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token);
    assert(s_hold.active && s_hold.token == token && s_hold.deadline_ns);
    assert(!s_consumer_leases && !s_vulkan_owner_thread.original_depth);  /* scope closed again */
    original(4); original(5);                                             /* after the header: held */
    pthread_t tp, tw; waiter wp = { .kind = WAIT_PRESENT };
    worker k = { .o = o, .token = token, .id = 101, .delay_ms = 60 };
    start(&tp, &wp); assert(pthread_create(&tw, NULL, worker_run, &k) == 0);
    pthread_join(tw, NULL); pthread_join(tp, NULL);
    assert(k.status == VK_SUCCESS && wp.r == VK_SUCCESS);
    log_expect(from, (int[]){ 3, 101, 4, 5, PRESENT }, 5);
    const rsx_native_queue_order_stats after = stats(q);
    assert(after.arrival_reservations == before.arrival_reservations + 1 && after.timeouts == before.timeouts);
    assert(after.held == before.held + 2 && !after.latched && after.hold_timeout_ms == q->hold_timeout_ms);
    assert(q->take_arrival(o->userdata, o->lifetime, 11, &token) == -3 && !token);   /* taken once */
    printf("arrival: native batch lands between the work before and after the header; a present waited %.0f ms for it\n", wp.ms);
}

static void check_abandon(const rsx_native_queue_order_v2* q)
{
    const rsx_native_queue_order* o = &q->base;
    const rsx_native_queue_order_stats before = stats(q);
    /* Taken, then abandoned by the host. */
    int from = log_count();
    uint64_t token = 0;
    assert(q->arm_arrival(o->userdata, o->lifetime, 12) == 0);
    assert(arrive(q, 12, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token);
    original(6);
    log_expect(from, NULL, 0);
    assert(o->submit(o->userdata, o->lifetime, token, NULL, NULL) == VK_SUCCESS);
    log_expect(from, (int[]){ 6 }, 1);
    /* Not taken in consume: abandoned when consume returns, never left held. */
    from = log_count();
    assert(q->arm_arrival(o->userdata, o->lifetime, 13) == 0);
    s_take_in_consume = 0;
    s_observer(s_observer_user, 13, RSX_NATIVE_WATCH_ARRIVED, RSX_NATIVE_WATCH_BEFORE_CONSUME);
    assert(s_hold.active);
    original(7);
    s_observer(s_observer_user, 13, RSX_NATIVE_WATCH_ARRIVED, RSX_NATIVE_WATCH_AFTER_CONSUME);
    s_take_in_consume = 1;
    assert(!s_hold.active);
    log_expect(from, (int[]){ 7 }, 1);
    assert(q->take_arrival(o->userdata, o->lifetime, 13, &token) == -3 && !token);
    /* Disarmed before the report, and an outcome other than ARRIVED: no hold. */
    assert(q->arm_arrival(o->userdata, o->lifetime, 14) == 0);
    assert(q->take_arrival(o->userdata, o->lifetime, 14, &token) == -3);
    assert(arrive(q, 14, RSX_NATIVE_WATCH_ARRIVED, &token) == -3 && !s_hold.active);
    const int32_t failed[] = { RSX_NATIVE_WATCH_MISMATCH, RSX_NATIVE_WATCH_SKIPPED, RSX_NATIVE_WATCH_EXPIRED, RSX_NATIVE_WATCH_VM_RETIRED };
    for (int i = 0; i < 4; i++) {
        assert(q->arm_arrival(o->userdata, o->lifetime, 20 + i) == 0);
        assert(arrive(q, 20 + i, failed[i], &token) == -3 && !token && !s_hold.active);
    }
    /* An unarmed cookie is not observed. */
    assert(arrive(q, 29, RSX_NATIVE_WATCH_ARRIVED, &token) == -3 && !s_hold.active);
    const rsx_native_queue_order_stats after = stats(q);
    assert(after.abandoned == before.abandoned + 2 && after.untaken == before.untaken + 1);
    assert(after.arrival_reservations == before.arrival_reservations + 2 && after.timeouts == before.timeouts);
    puts("abandon: an abandoned or untaken arrival hold releases its work; a disarmed or failed watch starts none");
}

static void check_refusals(const rsx_native_queue_order_v2* q)
{
    const rsx_native_queue_order* o = &q->base;
    const rsx_native_queue_order_stats before = stats(q);
    uint64_t token = 0, lease = 0;
    /* Another hold is active. */
    assert(lease_reserve(o, &lease) == 0);
    assert(q->arm_arrival(o->userdata, o->lifetime, 30) == 0);
    assert(arrive(q, 30, RSX_NATIVE_WATCH_ARRIVED, &token) == -4 && !token && s_hold.token == lease);
    assert(native(o, lease, 102) == VK_SUCCESS);
    /* An open primitive. */
    s_vulkan_partial_primitives = 1;
    assert(q->arm_arrival(o->userdata, o->lifetime, 31) == 0);
    assert(arrive(q, 31, RSX_NATIVE_WATCH_ARRIVED, &token) == -4 && !s_hold.active);
    s_vulkan_partial_primitives = 0;
    /* The engine's guard, which runs inside the consumer's scope. */
    s_vk.eng_active = 1; s_engine_guard = -4;
    assert(q->arm_arrival(o->userdata, o->lifetime, 32) == 0);
    assert(arrive(q, 32, RSX_NATIVE_WATCH_ARRIVED, &token) == -4 && !s_hold.active);
    s_engine_guard = 0;
    assert(q->arm_arrival(o->userdata, o->lifetime, 33) == 0);
    assert(arrive(q, 33, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token && s_hold.active);
    assert(o->submit(o->userdata, o->lifetime, token, NULL, NULL) == VK_SUCCESS);
    s_vk.eng_active = 0;
    /* This thread holds the native lease: the arrival is refused, nothing waits. */
    s_vulkan_owner.dirty = 0;
    assert(vulkan_borrow_begin(o->userdata, o->lifetime) == 0);
    assert(q->arm_arrival(o->userdata, o->lifetime, 34) == 0);
    s_observer(s_observer_user, 34, RSX_NATIVE_WATCH_ARRIVED, RSX_NATIVE_WATCH_BEFORE_CONSUME);
    vulkan_borrow_end(o->userdata, o->lifetime);
    assert(q->take_arrival(o->userdata, o->lifetime, 34, &token) == -4 && !s_hold.active);
    s_observer(s_observer_user, 34, RSX_NATIVE_WATCH_ARRIVED, RSX_NATIVE_WATCH_AFTER_CONSUME);
    const rsx_native_queue_order_stats after = stats(q);
    assert(after.arrival_refusals == before.arrival_refusals + 4);
    puts("refusals: an active hold, an open primitive, the engine guard and a held native lease refuse an arrival hold");
}

/* Nobody submits: the first waiter past the deadline releases the held work,
 * the late native batch is refused, and reservations latch off. */
static void check_timeout(const rsx_native_queue_order_v2* q)
{
    const rsx_native_queue_order* o = &q->base;
    const rsx_native_queue_order_stats before = stats(q);
    int from = log_count();
    uint64_t token = 0;
    assert(q->arm_arrival(o->userdata, o->lifetime, 40) == 0);
    assert(arrive(q, 40, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token);
    original(8);
    const double t0 = ms_now();
    assert(vk_fence_wait((VkFence)(uintptr_t)8) == VK_SUCCESS);           /* the consumer waits on its own held work */
    const double waited = ms_now() - t0;
    assert(waited >= q->hold_timeout_ms * 0.9 && waited < 5000.0);
    log_expect(from, (int[]){ 8 }, 1);
    assert(native(o, token, 103) == RSX_NATIVE_QUEUE_ORDER_EXPIRED && !log_has(103));
    rsx_native_queue_order_stats st = stats(q);
    assert(st.timeouts == before.timeouts + 1 && st.latched);
    uint64_t lease = 0;
    assert(lease_reserve(o, &lease) == -6 && !lease);
    assert(q->arm_arrival(o->userdata, o->lifetime, 41) == 0);
    assert(arrive(q, 41, RSX_NATIVE_WATCH_ARRIVED, &token) == -6 && !s_hold.active);
    printf("deadline: a fence wait on held work returned after %.0f ms (deadline %u ms); the late native batch was refused (-5) and reservations latched off (-6)\n",
           waited, q->hold_timeout_ms);
}

/* A present, a device-idle wait and an original submission each end an
 * overdue hold. The latch is per owner lifetime, so a new one starts clean. */
static void check_present_and_idle(rsx_native_queue_order_v2* q)
{
    s_vulkan_owner.generation = 2;
    rsx_native_queue_order_v2 again = { .abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI, .struct_size = sizeof again,
                                        .hold_timeout_ms = q->hold_timeout_ms };
    assert(rsx_vulkan_backend_queue_order_v2(&again) == 0 && again.base.lifetime == 2);
    *q = again;
    const rsx_native_queue_order* o = &q->base;
    const rsx_native_queue_order_stats before = stats(q);
    assert(!before.latched);
    static const int kinds[] = { WAIT_PRESENT, WAIT_IDLE };
    static const int tags[] = { PRESENT, IDLE };
    for (int i = 0; i < 2; i++) {
        const int from = log_count();
        uint64_t token = 0;
        assert(q->arm_arrival(o->userdata, o->lifetime, 50 + i) == 0);
        assert(arrive(q, 50 + i, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token);
        original(10 + i);
        pthread_t t; waiter w = { .kind = kinds[i] };
        start(&t, &w); pthread_join(t, NULL);
        assert(w.ms >= q->hold_timeout_ms * 0.9 && w.ms < 5000.0);
        log_expect(from, (int[]){ 10 + i, tags[i] }, 2);
        assert(native(o, token, 104 + i) == RSX_NATIVE_QUEUE_ORDER_EXPIRED);
        printf("deadline: a %s during a hold returned after %.0f ms with the held work released first\n",
               i ? "device-idle wait" : "present", w.ms);
        s_vulkan_owner.generation++;                                       /* a new lifetime clears the latch */
        again = (rsx_native_queue_order_v2){ .abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI, .struct_size = sizeof again,
                                            .hold_timeout_ms = q->hold_timeout_ms };
        assert(rsx_vulkan_backend_queue_order_v2(&again) == 0);
        *q = again;
    }
    /* Nobody waits: the next original submission past the deadline ends the hold. */
    const int from = log_count();
    uint64_t token = 0;
    assert(q->arm_arrival(o->userdata, o->lifetime, 52) == 0);
    assert(arrive(q, 52, RSX_NATIVE_WATCH_ARRIVED, &token) == 0 && token);
    original(12);
    sleep_ms((int)q->hold_timeout_ms + 50);
    original(13);
    log_expect(from, (int[]){ 12, 13 }, 2);
    assert(!s_hold.active && stats(q).timeouts == before.timeouts + 3);
    puts("deadline: an original submission past the deadline releases the held work and goes straight to the queue");
}

/* PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS bounds a version-1 host's holds too. */
static void check_env_timeout(void)
{
    rsx_native_queue_order o = { .abi_version = RSX_NATIVE_QUEUE_ORDER_ABI, .struct_size = sizeof o };
    assert(rsx_vulkan_backend_queue_order(&o) == 0);
    uint64_t token = 0;
    assert(lease_reserve(&o, &token) == 0 && token && s_hold.deadline_ns);
    assert(!s_observer);                                                   /* the env alone registers nothing */
    const int from = log_count();
    original(1);
    const double t0 = ms_now();
    assert(vk_fence_wait((VkFence)(uintptr_t)1) == VK_SUCCESS);
    const double waited = ms_now() - t0;
    assert(waited >= 150 * 0.9 && waited < 5000.0);
    log_expect(from, (int[]){ 1 }, 1);
    assert(native(&o, token, 100) == RSX_NATIVE_QUEUE_ORDER_EXPIRED && !log_has(100));
    assert(lease_reserve(&o, &token) == -6 && s_hold.timeouts == 1);
    printf("env deadline: a version-1 hold released after %.0f ms; late batch refused, reservations latched\n", waited);
}

int main(int argc, char** argv)
{
    fixture_init();
    if (argc > 1 && !strcmp(argv[1], "env")) {
        check_env_timeout();
        puts("PASS: PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS bounds version-1 holds");
        return 0;
    }
    unsetenv("PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS");
    check_off_by_default();
    rsx_native_queue_order_v2 q = { .abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI, .struct_size = sizeof q, .hold_timeout_ms = 0 };
    assert(rsx_vulkan_backend_queue_order_v2(&q) == -1);                  /* a deadline is required */
    q.hold_timeout_ms = 60001; assert(rsx_vulkan_backend_queue_order_v2(&q) == -1);
    q.hold_timeout_ms = 200; q.reserved = 1; assert(rsx_vulkan_backend_queue_order_v2(&q) == -1);
    q.reserved = 0; q.abi_version = 1; assert(rsx_vulkan_backend_queue_order_v2(&q) == -1);
    q.abi_version = RSX_NATIVE_QUEUE_ORDER_V2_ABI;
    assert(rsx_vulkan_backend_queue_order_v2(&q) == 0 && q.base.lifetime == 1 && q.arm_arrival && q.take_arrival && q.stats);
    assert(s_observer == vulkan_order_watch_observed && s_observer_user == &s_vulkan_owner);
    check_arrival_submit(&q);
    check_abandon(&q);
    check_refusals(&q);
    check_timeout(&q);
    check_present_and_idle(&q);
    puts("PASS: arrival reservations order native work at the header without the lease; abandon and untaken holds release; "
         "the opt-in deadline releases held work for fence, present, device-idle and submission, refuses the late batch and latches; "
         "off by default the hold is unchanged");
    return 0;
}
