#ifndef PS3RECOMP_RSX_NATIVE_OWNER_H
#define PS3RECOMP_RSX_NATIVE_OWNER_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Temporary host lifetime/ordering metadata, never a renderer command API.
 * Opt in with PS3RECOMP_RSX_NATIVE_OWNER=1 before backend initialization.
 * Getter is unretained; retain(lifetime) must succeed before native dereference.
 * Callbacks and userdata are process-lived. Native try_begin never waits or
 * acquires a consumer lease; success holds original recording/queue ownership
 * through native encode+submit+signal. End on that same thread.
 * Negative poll/status never authorizes GPU-resource release. Native close must
 * genuinely drain before release. Host teardown/reinit refuses retained owners.
 * Explicit shutdown retry belongs to the external host lifecycle thread after
 * successful native close, outside callbacks, and only for a pending request. */
#define RSX_NATIVE_OWNER_ABI 1u
enum rsx_native_owner_backend { RSX_NATIVE_OWNER_METAL=1, RSX_NATIVE_OWNER_VULKAN=2, RSX_NATIVE_OWNER_D3D12=3 };
typedef void (*rsx_native_proc)(void);
typedef struct rsx_native_owner {
    uint32_t abi_version,struct_size,backend,reserved;
    uint64_t lifetime;
    void *device,*queue,*userdata;
    uint32_t queue_family,reserved1;
    void *instance,*physical_device;
    rsx_native_proc (*get_instance_proc)(void *,const char *);
    rsx_native_proc (*get_device_proc)(void *,const char *);
    int (*retain)(void *,uint64_t);
    void (*release)(void *,uint64_t);
    int (*try_begin)(void *,uint64_t);
    void (*end)(void *,uint64_t);
} rsx_native_owner;
#define RSX_NATIVE_OWNER_FEATURE_BC UINT64_C(1)
#define RSX_NATIVE_OWNER_FEATURE_ANISOTROPY UINT64_C(2)
#define RSX_NATIVE_OWNER_FEATURE_DEPTH_BOUNDS UINT64_C(4)
typedef struct rsx_native_owner_v2 {
    uint32_t abi_version,struct_size;
    rsx_native_owner base;
    uint64_t known_features,enabled_features;
} rsx_native_owner_v2;
/* Optional reserved queue order (Vulkan: rsx_vulkan_backend_queue_order;
 * D3D12: rsx_d3d12_backend_queue_order, whose submit_info is described there).
 * reserve, called under the native lease at the native boundary, fixes the
 * next native submission's place: original submissions made after it reach
 * the queue only after that submission. submit, called once per reservation
 * from any thread without the lease, submits `submit_info` (a VkSubmitInfo,
 * with `fence`) and then the original work held behind it; NULL abandons the
 * reservation with the same release. Returns the native submit's VkResult,
 * or a negative owner status. */
#define RSX_NATIVE_QUEUE_ORDER_ABI 1u
typedef struct rsx_native_queue_order {
    uint32_t abi_version,struct_size;
    uint64_t lifetime;
    void *userdata;
    int (*reserve)(void *userdata,uint64_t lifetime,uint64_t *token);
    int (*submit)(void *userdata,uint64_t lifetime,uint64_t token,const void *submit_info,void *fence);
} rsx_native_queue_order;
/* Opt-in version 2 (docs/native-queue-order-at-arrival.md). Request it with
 * abi_version 2 and hold_timeout_ms 1..60000; the getter fills base and the
 * functions below, and from then on every hold of the backend has that
 * deadline. A hold past its deadline is ended by the first thread that would
 * wait for it or be held by it: the held original work reaches the queue in
 * order, submit with that token returns RSX_NATIVE_QUEUE_ORDER_EXPIRED without
 * submitting the native batch, and reservations are refused with -6 until the
 * owner lifetime changes.
 *   arm_arrival: any thread, no lease, after the ring watch `watch_cookie` is
 *     armed and before its writer can run. When that watch reports ARRIVED the
 *     runtime itself, on the FIFO consumer and before the report, puts every
 *     earlier original submission on the queue and starts the hold.
 *     0 armed, -1 invalid, -2 no watch observer, -3 stale, -4 duplicate/full.
 *   take_arrival: from that watch's consume callback. 0 with the token when
 *     the hold started there (pass it exactly once to base.submit, with a batch
 *     or NULL to abandon); the refusal status when it did not (-3 stale, -4
 *     busy, -6 failed); -3 when the cookie was not armed or did not arrive.
 *     Before the report it disarms the cookie (-3). A hold not taken when
 *     consume returns is abandoned.
 *   stats: counters since the process opted in. */
#define RSX_NATIVE_QUEUE_ORDER_V2_ABI 2u
#define RSX_NATIVE_QUEUE_ORDER_EXPIRED (-5)
typedef struct rsx_native_queue_order_stats {
    uint32_t abi_version,struct_size;
    uint64_t reservations,arrival_reservations,arrival_refusals;
    uint64_t held,abandoned,untaken,timeouts,failures;
    uint32_t latched,hold_timeout_ms;
} rsx_native_queue_order_stats;
typedef struct rsx_native_queue_order_v2 {
    uint32_t abi_version,struct_size;
    rsx_native_queue_order base;
    uint32_t hold_timeout_ms,reserved;
    int (*arm_arrival)(void *userdata,uint64_t lifetime,uint64_t watch_cookie);
    int (*take_arrival)(void *userdata,uint64_t lifetime,uint64_t watch_cookie,uint64_t *token);
    int (*stats)(void *userdata,uint64_t lifetime,rsx_native_queue_order_stats *out);
} rsx_native_queue_order_v2;
#ifdef __cplusplus
}
#endif
#endif
