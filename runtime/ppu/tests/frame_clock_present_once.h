/* Virtual host for the frame clock loops: each guest flip is presented once.
 * tools/test_frame_clock_present_once.py compiles this, then the actual text of
 * vblank_ticker (boot_main.cpp) or frame_clock (templates/project/main.cpp),
 * then main() below, so the loop itself is under test. Time is simulated, so
 * every run is identical. The display is a FIFO (vsync) swapchain whose present
 * blocks while its images are all queued. A flip the FIFO executes is pending
 * until taken; one the guest only prepared is counted but never pending. */
#if __has_include("host_pump_policy.h")
#include "host_pump_policy.h"
#endif
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

#ifndef FRAME_CLOCK_MAIN
using DWORD = unsigned long;
using LPVOID = void*;
using ULONGLONG = unsigned long long;
#define WINAPI
#define WINDOW_WIDTH 64
#define WINDOW_HEIGHT 64
#define RSX_BACKEND_NAME "virtual"

struct Scenario {
    const char* name = "";
    double refresh_hz = 60;       /* 0: present never blocks */
    double render_ms = 5;         /* guest time per frame */
    double walk_ms = 0.5;         /* host time to drain one frame's commands */
    bool waits_for_flip = true;   /* the title starts a frame when its last flip completed */
    bool prepares = false;        /* flips are counted, never pending */
    double first_flip_at_ms = 0, freeze_at_ms = 1e18;
    double seconds = 60;
};
static struct World {
    Scenario s;
    double t = 0;
    std::deque<double> shown_at;  /* three images: two may wait behind the one shown */
    double ready_at = 0;
    bool rendering = true, flip_waiting = false, pending = false;
    unsigned flips = 0;
    unsigned long ticks = 0;
    std::vector<unsigned> presents;  /* of each flip, by its count; [0] before the first */
} w;
struct Stop {};

static void spend(double ms) { w.t += ms; if (w.t > w.s.seconds * 1000) throw Stop{}; }
static void display_present()
{
    w.presents.resize(w.flips + 1);
    ++w.presents[w.flips];
    spend(0.02);
    if (w.s.refresh_hz <= 0) return;
    const double period = 1000.0 / w.s.refresh_hz;
    while (!w.shown_at.empty() && w.shown_at.front() <= w.t) w.shown_at.pop_front();
    if (w.shown_at.size() >= 2) {
        const double until = w.shown_at.front();
        w.shown_at.pop_front();
        if (until > w.t) spend(until - w.t);
    }
    const double after = w.shown_at.empty() ? w.t : std::max(w.t, w.shown_at.back());
    w.shown_at.push_back((double)((long long)(after / period + 1e-6) + 1) * period);
}
static void idle_wait(unsigned ms)
{
    double until = w.t + ms;
    if (w.rendering && w.ready_at > w.t) until = std::min(until, w.ready_at);
    spend(std::max(until - w.t, 0.01));
}

/* ---- the names the loops use ---- */
static ULONGLONG GetTickCount64() { return (ULONGLONG)w.t; }
static void Sleep(unsigned ms) { idle_wait(ms); }
static void cellGcm_fifo_kick_wait(unsigned ms) { idle_wait(ms); }
static void cellGcmTickVBlank() { ++w.ticks; spend(0.001); }
static void cellGcmTickFlip()
{
    if (w.s.waits_for_flip && w.flip_waiting) {
        w.flip_waiting = false;
        w.rendering = true;
        w.ready_at = w.t + w.s.render_ms;
    }
}
static void cellGcm_rsx_process_fifo()   /* one flip per drain at most, as the walker stops there */
{
    spend(0.005);
    if (!w.rendering || w.t < w.ready_at || w.t < w.s.first_flip_at_ms || w.t >= w.s.freeze_at_ms) return;
    spend(w.s.walk_ms);
    ++w.flips;
    if (!w.s.prepares) w.pending = true;
    if (w.s.waits_for_flip) { w.rendering = false; w.flip_waiting = true; }
    else w.ready_at = std::max(w.ready_at + w.s.render_ms, w.t - w.s.render_ms);
}
static int cellGcm_take_flip_pending() { const bool was = w.pending; w.pending = false; return was; }
static unsigned cellGcm_flip_request_count() { return w.flips; }
static void present_guest_frame() { display_present(); }
static int rsx_backend_init(int, int, const char*) { return 0; }
static void rsx_backend_present() { display_present(); }
static int rsx_backend_pump() { spend(0.02); return 0; }
/* boot_main only */
static int s_rsx_live;
static const char* cellGame_get_title() { return nullptr; }
static int rsx_live_draw_enabled() { return 0; }
static int rsx_live_draw_init(...) { return -1; }
static int rsx_null_backend_init(int, int, const char*) { return 0; }
static void* rsx_null_backend_get_hwnd() { return nullptr; }
static void rsx_null_backend_suppress_present(int) {}
static const uint8_t* rsx_live_guest_ptr(void*, uint32_t, uint32_t, uint32_t) { return nullptr; }
static int sys_event_queue_inject(...) { return 0; }
static void rsx_present_frame() { display_present(); }
static int rsx_pump_messages() { spend(0.02); return 0; }

#else  /* FRAME_CLOCK_MAIN: after the loop */

static int failures;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s: %s\n", w.s.name, #cond); ++failures; } } while (0)

struct Result { unsigned long presents, repeated, missed; };
static Result run(const Scenario& s)
{
    w = World{};
    w.s = s;
    try { FRAME_CLOCK_MAIN(nullptr); } catch (Stop) {}
    w.presents.resize(w.flips + 1);
    Result r{};
    for (unsigned i = 1; i <= w.flips; ++i) {
        r.presents += w.presents[i];
        r.repeated += w.presents[i] > 1;
        r.missed += !w.presents[i];
    }
    std::printf("%-32s flips/s=%5.1f presents/s=%5.1f repeated=%-4lu missed=%lu before the first=%u vblanks=%lu\n", s.name,
                w.flips / s.seconds, r.presents / s.seconds, r.repeated, r.missed, w.presents[0], w.ticks);
    return r;
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const struct { const char* name; bool waits; double render, walk; } guests[] = {
        {"every tick", true, 5, 0.5}, {"every other tick", true, 25, 3}, {"free-running", false, 25, 1}};
    for (const double hz : {59.94, 60.0, 62.5, 120.0, 144.0, 0.0})
        for (const auto& guest : guests) {
            char name[64];
            std::snprintf(name, sizeof name, "%.5g Hz, %s", hz, guest.name);
            Scenario s;
            s.name = name; s.refresh_hz = hz; s.waits_for_flip = guest.waits;
            s.render_ms = guest.render; s.walk_ms = guest.walk;
            const Result r = run(s);
            /* The end of the run may cut off the last flip's present. */
            CHECK(w.flips > 1000 && r.repeated == 0 && r.missed <= 1);
            /* The vblank count is the clock's own: one per 16 ms. */
            CHECK(w.ticks + 3 >= s.seconds * 62.5 && w.ticks <= s.seconds * 62.5 + 2);
        }

    Scenario boot;                       /* until the first flip the window is presented freely */
    boot.name = "boots for 10 s"; boot.first_flip_at_ms = 10000; boot.refresh_hz = 144;
    const Result b = run(boot);
    CHECK(w.presents[0] > 1000 && b.repeated == 0 && b.missed <= 1);

    Scenario prepared;                   /* never pending: only the outer pass sees these */
    prepared.name = "prepared flips"; prepared.prepares = true; prepared.waits_for_flip = false; prepared.render_ms = 20;
    const Result p = run(prepared);
    CHECK(w.flips > 1000 && p.repeated == 0 && p.missed <= 1);

    Scenario frozen;                     /* the last picture before a freeze is shown */
    frozen.name = "frozen after 10 s"; frozen.freeze_at_ms = 10000;
    const Result f = run(frozen);
    CHECK(w.flips > 100 && f.repeated == 0 && f.missed == 0);

    std::printf("[frame_clock_present_once] %s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
#endif
