/*
 * ps3recomp - Vulkan RSX Backend
 *
 * The Linux renderer the README calls "the obvious target". Same host-facing
 * entry points and test hooks as the Metal and headless null backends, so
 * runtime/host/host_posix.c drives it unchanged.
 *
 * Two draw paths, one registered at a time (the FIFO walker feeds both):
 *
 *   - the shared register-file draw engine (rsx_draw_engine.h), the path the
 *     Metal backend takes. The engine owns surfaces, render-to-texture, MRT,
 *     depth textures, vertex compaction and pipeline keys; this backend builds
 *     Vulkan pipelines from the guest's programs (HLSL -> SPIR-V through
 *     glslang, rsx_shader_spirv.h) and executes. Every ps3recomp_host scene
 *     passes on it. Default when guest programs are on.
 *   - the rsx_state vtable: the headless null backend's fixed-function
 *     contract (flat colour, depth test, texture unit 0, point sampling), so
 *     the two agree pixel for pixel. Default otherwise; with guest programs it
 *     also runs them, but has no surfaces (--rtt, --depthtex, --mrt, --mrt-a).
 *
 * Rendering is offscreen; a present reads the frame back (the host's pixel
 * checks), optionally dumps it, and optionally shows it in a window.
 *
 * Vulkan is loaded at run time (dlopen of libvulkan.so.1), not linked, so:
 *   - building needs only the Vulkan headers, not a target-arch libvulkan
 *     (which is what makes cross-compiling for aarch64 straightforward);
 *   - a machine with no Vulkan loader fails init() cleanly instead of failing
 *     to start at all.
 * Only Vulkan 1.0 core entry points are used, so it runs on 1.2-level drivers
 * such as NVIDIA's L4T driver for Tegra X1.
 *
 * Environment:
 *   PS3RECOMP_VK_DEVICE=<n>   pick physical device n (vkEnumeratePhysicalDevices
 *                             order) instead of the first non-CPU device.
 *   PS3RECOMP_VK_DUMP=<path>  write every presented frame to <path> as a
 *                             binary PPM (overwritten each present).
 *   PS3RECOMP_VK_WINDOW=1     also show each presented frame in an SDL2
 *                             window. Rendering and readback are unchanged, so
 *                             every test gives the same result with or without
 *                             it. A fatal window error ends the session.
 *   PS3RECOMP_VK_FULLSCREEN=1 with a window: borderless full screen.
 *   PS3RECOMP_VK_HOLD=<sec>   with a window: keep the last frame on screen
 *                             this long before shutdown closes it.
 *   PS3RECOMP_VK_GUEST_PROGRAMS=1
 *                             run the guest's own vertex/fragment programs
 *                             (needs the translator: glslang at build time),
 *                             which also makes the draw engine the default.
 *   PS3RECOMP_RSX_ENGINE=dispatch|vtable
 *                             pick the path explicitly (the engine's own
 *                             switch, shared with the Metal backend).
 */

#ifndef PS3RECOMP_RSX_VULKAN_BACKEND_H
#define PS3RECOMP_RSX_VULKAN_BACKEND_H

#include "rsx_commands.h"
#include "rsx_frontend.h"
#include "rsx_native_owner.h"
#include "rsx_native_vulkan_image.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Load Vulkan, create the device and the offscreen target, and register as
 * the RSX backend. `title` is only logged (no window at V0).
 * Returns 0 on success, -1 on any failure (reason printed to stderr). */
int  rsx_vulkan_backend_init(u32 width, u32 height, const char* title);

/* Optional, for a host that wraps the draw engine's backend and creates its
 * colour targets larger than the guest asks (a rendering-resolution option):
 * the display image -- the one a flip is blitted into and the window is
 * blitted from -- and the present thread's staging images become `percent`
 * of the display size (each side rounded to the nearest pixel, halves up),
 * so a flipped surface of that size reaches the window at its own
 * resolution rather than through a display-sized copy. The readback
 * present, rsx_vulkan_backend_presented_center() and PS3RECOMP_VK_DUMP then
 * read that image too. Applies on the register-file draw engine path only;
 * the fixed-function path keeps the display size and says so. Takes effect
 * at the next init, or at the current one when called before it returns
 * (from the engine backend's registration, say). 100, the default, changes
 * nothing. Returns 0, or -1 for a percentage outside 100..400. */
int rsx_vulkan_backend_set_present_scale(u32 percent);

/* The shape the window shows the finished picture in. A window of another
 * shape gets the whole picture undistorted and centred, with black bars.
 * Without a call it is the shape of the display size given to init (16:9 for
 * 1280x720). For a host whose picture is meant for another one, such as a
 * wider view rendered into the same display size. Only the ratio counts; the
 * display image, readback and dumps are unchanged. Any thread, any time: the
 * next present recorded uses it, and it stays set across init. Returns 0, or
 * -1 and no change for a side outside 1..65535 or a ratio beyond 16:1. */
int rsx_vulkan_backend_set_present_aspect(u32 width, u32 height);

/* Requires explicit PS3RECOMP_VK_FRONTEND=1 before init (Vulkan1.1), an
 * existing compute-capable graphics queue, and no implicit device creation. */
int rsx_vulkan_backend_frontend_available(void);
rsx_frontend_device *rsx_vulkan_backend_frontend(void);

/* Unregister and destroy every Vulkan object, then unload the library. */
void rsx_vulkan_backend_shutdown(void);

/* Pump on the window owner. 0 to continue (including intentional headless),
 * -1 for close/quit, -2 for a fatal window error. Both stop codes persist. */
int  rsx_vulkan_backend_pump_messages(void);

/* Show the flipped frame in the window if there is one. Same as
 * _present_begin() followed by _present_finish().
 *
 * On the draw engine path a present is direct: the blit into the window is
 * submitted with the GPU waiting for the swapchain image, and the CPU waits
 * for nothing (a short ring of presents stays in flight). The frame is read
 * back to host memory -- the centre pixel for
 * rsx_vulkan_backend_presented_center() and the PS3RECOMP_VK_DUMP file --
 * only for the presents PS3RECOMP_VK_DUMP writes, for every present under
 * PS3RECOMP_VK_PRESENT_READBACK=1, and always on the fixed-function path;
 * such a present waits for the copy. */
void rsx_vulkan_backend_present(void);

/* The same present in two halves, for a host that presents on a thread of its
 * own beside the FIFO walker.
 *
 * _present_begin() reads the flipped surface: it must not run while the
 * walker is draining (call it under the same lock as
 * cellGcm_rsx_process_fifo). On the draw engine path it only records and
 * submits the copy out of that surface (a direct present: the window blit
 * too), and returns at once.
 *
 * _present_finish() waits for a read-back present's copy, reads the frame
 * back, writes the dump and presents to the window; after a direct present
 * it has nothing left to do. It may run while the walker drains the
 * next frame: the next frame's commands are ordered after the copy, so they
 * never reach the presented image. On the fixed-function path, where the
 * walker draws into the presented image itself, _present_begin() does all of
 * it and _present_finish() has nothing left to do. */
void rsx_vulkan_backend_present_begin(void);
void rsx_vulkan_backend_present_finish(void);

/* Centre pixel of the last frame a present copied out, as 0xFFRRGGBB, or 0
 * before the first. Unlike _readback_center(), which on the draw engine path
 * reads the surface as it is now, this is what was shown. */
u32  rsx_vulkan_backend_presented_center(void);

/* The clear colour most recently set through the command stream, ARGB8888. */
u32  rsx_vulkan_backend_debug_color(void);

/* Centre pixel of the last presented frame as 0xFFRRGGBB, or 0 if nothing
 * has been presented yet. */
u32  rsx_vulkan_backend_readback_center(void);

/* Draws of the last presented frame that ran the guest's own programs. */
u32  rsx_vulkan_backend_guest_draws(void);

/* 1 when draws honour the depth bounds test: the draw engine drives the
 * backend and the device has the depthBounds feature (lavapipe in Mesa 25
 * does not). Valid after init. */
int  rsx_vulkan_backend_depth_bounds(void);

/* 1 when draws run the guest's own programs: the HLSL -> SPIR-V translator
 * was built (glslang found) and PS3RECOMP_VK_GUEST_PROGRAMS=1 opts in. Then
 * the shared register-file draw engine (rsx_draw_engine.h) is the default
 * path, as it is Metal's; PS3RECOMP_RSX_ENGINE=vtable selects the older
 * rsx_state path instead. Opt-in while the path grows; needs no initialised
 * backend. */
int  rsx_vulkan_backend_guest_programs(void);

/* Borrow existing native ownership only; no device/queue is created. */
int rsx_vulkan_backend_borrow_owner(rsx_native_owner *);
int rsx_vulkan_backend_borrow_owner_v2(rsx_native_owner_v2 *);
int rsx_vulkan_backend_owner_shutdown_requested(uint64_t lifetime);
int rsx_vulkan_backend_owner_retry_shutdown(uint64_t lifetime);
/* Existing allocation only. image points to rsx_native_vulkan_image payload;
 * retain before dereference. Same-device/queue GENERAL acquisition+handback. */
int rsx_vulkan_backend_borrow_image(uint64_t owner_lifetime,uint32_t backend_surface,rsx_native_image *);
int rsx_vulkan_backend_validate_image_planes(void *,uint64_t,uint64_t,uint64_t,uint32_t);
/* Nonblocking checkpoint of the latest actual original queue fence. Caller
 * holds serialized FIFO consumption. No new submit, GPU wait or minted ticket;
 * 0 reports a real successful fence watermark, -4 pending/no checkpoint. */
int rsx_vulkan_backend_native_boundary(uint64_t *original_ticket);
/* Reserved queue order for native submissions (rsx_native_owner.h); -2 when
 * the native owner is not enabled. */
int rsx_vulkan_backend_queue_order(rsx_native_queue_order *out);
/* Opt-in version 2: hold deadline and arrival reservations
 * (docs/native-queue-order-at-arrival.md). -1 invalid request (abi 2,
 * hold_timeout_ms 1..60000), -2 owner off, -3 not ready. */
int rsx_vulkan_backend_queue_order_v2(rsx_native_queue_order_v2 *out);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_VULKAN_BACKEND_H */
