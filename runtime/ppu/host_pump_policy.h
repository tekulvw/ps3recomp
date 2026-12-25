/* When a host frame clock owes the window a pump.
 *
 * A frame clock (vblank_ticker in runtime/ppu/tests/boot_main.cpp, frame_clock
 * in templates/project/main.cpp and in the ports made from it) releases every
 * overdue 16 ms tick back to back, up to 240, and each tick may present. With
 * vsync at 60 or 59.94 Hz a present takes about 16.7 ms, longer than the tick
 * it belongs to, so the overdue ticks grow until one pass lasts four seconds.
 * The window pump delivers keyboard, mouse, focus, resize and close; run once
 * per pass, it misses most key presses. It is owed after every present, and
 * after a tick's worth of time without one (a slow FIFO walk), and the frame
 * clock pays between ticks: on its own thread, outside a present or a drain. */
#ifndef PS3RECOMP_HOST_PUMP_POLICY_H
#define PS3RECOMP_HOST_PUMP_POLICY_H
#include <stdint.h>

struct HostPumpState {
    uint64_t last_pump_ms;
    bool presented_since;

    explicit HostPumpState(uint64_t now_ms) : last_pump_ms(now_ms), presented_since(false) {}
    void presented() { presented_since = true; }
    void pumped(uint64_t now_ms) { last_pump_ms = now_ms; presented_since = false; }
    bool due(uint64_t now_ms) const { return presented_since || now_ms - last_pump_ms >= 16; }
};

#endif
