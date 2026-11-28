/* Native Metal-window keyboard fallback for controller port zero. */
#ifndef PS3RECOMP_PAD_MACOS_H
#define PS3RECOMP_PAD_MACOS_H
#include <stdint.h>
/* Atomic snapshot; AppKit events write on the main thread, guest polls elsewhere. */
typedef struct {
    uint16_t buttons;
    uint8_t analog_lx, analog_ly, analog_rx, analog_ry;
    uint8_t left_stick, right_stick;   /* a key of that stick is held */
} PS3RecompMacOSPadState;
PS3RecompMacOSPadState ps3recomp_pad_macos_state(void);
uint16_t ps3recomp_pad_macos_buttons(void);
typedef struct {
    uint64_t window_id, generation, osk_token;
    int focused, osk_active, osk_focused;
} PS3RecompMacOSPadFocus;
/* Host-published identity/focus only. Never asks AppKit from a guest thread. */
PS3RecompMacOSPadFocus ps3recomp_pad_macos_focus(void);
#ifdef __OBJC__
#import <AppKit/AppKit.h>
@interface PS3RecompPadView : NSView
@end
#endif
#endif
