/* Virtual host for the frame clock loops. tools/test_frame_clock_input_pump.py
 * compiles this, then the actual text of vblank_ticker (boot_main.cpp) or
 * frame_clock (templates/project/main.cpp), then main() below, so the loop
 * itself is under test. Time is simulated: two minutes take milliseconds and
 * every run is identical. The display is a FIFO (vsync) swapchain whose present
 * blocks while its images are all queued, the guest renders and flips, and a
 * player taps a key for 150 ms once a second; only the window pump reads it. */
#include "host_pump_policy.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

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
    bool waits_for_flip = false;  /* the title starts a frame when its last flip completed */
    double stall_ms = 0;          /* one long host stall, at 10 s */
    double close_at_ms = 0;       /* the player closes the window */
    double seconds = 120;
};
static struct World {
    Scenario s;
    double t = 0;
    std::deque<double> shown_at;  /* three images: two may wait behind the one shown */
    double ready_at = 0;
    bool rendering = true, executed_waiting = false;
    unsigned executed = 0, taken = 0;
    unsigned long pumps = 0, ticks = 0, presents = 0, presents_after_close = 0;
    unsigned burst = 0, max_burst = 0, frames_since_pump = 0, max_frames_since_pump = 0;
    double last_pump = 0, max_pump_gap = 0, closed_at = 0;
    bool in_backend = false, reentered = false;
    int seen = 0, last_seen = -1;
} w;
struct Stop {};

static void spend(double ms) { w.t += ms; if (w.t > w.s.seconds * 1000) throw Stop{}; }
static void enter() { if (w.in_backend) w.reentered = true; w.in_backend = true; }
static void leave() { w.in_backend = false; }

static void display_present()
{
    enter();
    spend(0.02);
    if (w.s.refresh_hz > 0) {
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
    ++w.presents;
    if (w.closed_at) ++w.presents_after_close;
    w.max_frames_since_pump = std::max(w.max_frames_since_pump, ++w.frames_since_pump);
    leave();
}
static int window_pump()
{
    enter();
    spend(0.02);
    ++w.pumps;
    w.max_pump_gap = std::max(w.max_pump_gap, w.t - w.last_pump);
    w.last_pump = w.t;
    w.frames_since_pump = 0;
    const int tap = (int)(w.t / 1000) - 1;
    if (tap >= 0 && w.t - (tap + 1) * 1000.0 < 150 && tap != w.last_seen) { w.last_seen = tap; ++w.seen; }
    leave();
    if (w.s.close_at_ms && w.t >= w.s.close_at_ms) { if (!w.closed_at) w.closed_at = w.t; return -1; }
    return 0;
}
static void idle_wait(unsigned ms)
{
    w.burst = 0;
    double until = w.t + ms;
    if (w.rendering && w.ready_at > w.t) until = std::min(until, w.ready_at);
    spend(std::max(until - w.t, 0.01));
}

/* ---- the names the loops use ---- */
static ULONGLONG GetTickCount64() { return (ULONGLONG)w.t; }
static void Sleep(unsigned ms) { idle_wait(ms); }
static void cellGcm_fifo_kick_wait(unsigned ms) { idle_wait(ms); }
static void cellGcmTickVBlank() { ++w.ticks; w.max_burst = std::max(w.max_burst, ++w.burst); spend(0.001); }
static void cellGcmTickFlip()
{
    if (w.s.waits_for_flip && w.executed_waiting) {
        w.executed_waiting = false;
        w.rendering = true;
        w.ready_at = w.t + w.s.render_ms;
    }
}
static void cellGcm_rsx_process_fifo()
{
    enter();
    spend(0.005);
    if (w.s.stall_ms && w.t >= 10000) { const double ms = w.s.stall_ms; w.s.stall_ms = 0; spend(ms); }
    if (w.rendering && w.t >= w.ready_at) {
        spend(w.s.walk_ms);
        ++w.executed;
        if (w.s.waits_for_flip) { w.rendering = false; w.executed_waiting = true; }
        else w.ready_at = std::max(w.ready_at + w.s.render_ms, w.t - w.s.render_ms);
    }
    leave();
}
static int cellGcm_take_flip_pending() { if (w.taken == w.executed) return 0; w.taken = w.executed; return 1; }
static unsigned cellGcm_flip_request_count() { return w.executed; }
static void present_guest_frame() { display_present(); }
static int rsx_backend_init(int, int, const char*) { return 0; }
static void rsx_backend_present() { display_present(); }
static int rsx_backend_pump() { return window_pump(); }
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
static int rsx_pump_messages() { return window_pump(); }

#else  /* FRAME_CLOCK_MAIN: after the loop */

static int failures;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s: %s\n", w.s.name, #cond); ++failures; } } while (0)

static void run(const Scenario& s)
{
    w = World{};
    w.s = s;
    try { FRAME_CLOCK_MAIN(nullptr); } catch (Stop) {}
    const double sec = w.t / 1000;
    std::printf("%-26s pumps/10s=%6.1f frames/s=%5.1f vblanks/s=%5.2f longest gap=%6.1f ms "
                "frames per pump<=%-3u burst<=%-3u taps %d/%d\n", s.name, w.pumps * 10 / sec, w.presents / sec,
                w.ticks / sec, w.max_pump_gap, w.max_frames_since_pump, w.max_burst, w.seen, (int)sec - 1);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (const bool waits : {true, false})
        for (const double hz : {59.94, 60.0, 75.0, 120.0, 144.0, 0.0}) {
            char name[64];
            std::snprintf(name, sizeof name, "%s, %.5g Hz", waits ? "flip-paced" : "free-running", hz);
            Scenario s;
            s.name = name; s.refresh_hz = hz; s.waits_for_flip = waits;
            run(s);
            CHECK(w.max_frames_since_pump <= 1);   /* pumped for every displayed frame */
            CHECK(w.max_pump_gap < 40);
            CHECK(w.seen >= (int)w.s.seconds - 1);
            CHECK(!w.reentered);
            CHECK(w.max_burst <= 240);
            /* The vblank rate the loops always had: 1000/16 ms, or about the
             * display's when presents hold every tick longer than that. */
            CHECK(w.ticks / (w.t / 1000) > (hz > 0 && hz < 62.5 ? hz * 0.97 : 62.4) && w.ticks / (w.t / 1000) < 62.6);
        }

    Scenario slow;                       /* a drain slower than the tick starves it too */
    slow.name = "20 ms drain, 144 Hz"; slow.refresh_hz = 144; slow.walk_ms = 20; slow.render_ms = 0;
    run(slow);
    CHECK(w.max_frames_since_pump <= 1 && w.max_pump_gap < 60 && w.seen >= (int)w.s.seconds - 1);

    Scenario stall;                      /* vblanks a stall held back are still delivered */
    stall.name = "2 s stall, 144 Hz"; stall.refresh_hz = 144; stall.waits_for_flip = true; stall.stall_ms = 2000;
    run(stall);
    CHECK(w.max_burst >= 120 && w.max_burst <= 240 && w.ticks / (w.t / 1000) > 62.4);

    Scenario close;                      /* closing is seen at once; the clock keeps ticking */
    close.name = "closed at 60 s, 60 Hz"; close.close_at_ms = 60000;
    run(close);
    CHECK(w.closed_at && w.closed_at < 60040);
    CHECK(w.presents_after_close <= 1);
    CHECK(w.ticks / (w.t / 1000) > 58);

    std::printf("[frame_clock_input_pump] %s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
#endif
