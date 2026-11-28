#import "pad_macos.h"
#include "cellPad.h"
#include <stdatomic.h>
#include <time.h>
#import <CoreGraphics/CoreGraphics.h>
#include "../misc/osk_native.h"

static _Atomic(uint32_t) s_keys;
static _Atomic(int) s_focused;
static _Atomic(int) s_owned_focused,s_owned_session_ok;
static _Atomic(uint64_t) s_focus_serial,s_window_id,s_focus_clock;
static _Atomic(int) s_session_active=1;
static _Atomic(uint64_t) s_focus_generation=1;
static NSTimer* s_focus_timer;
static int owned_harness_enabled(void){
 static int enabled=-1;
 if(enabled<0){const char* protocol=getenv("PAD_FILE_PROTOCOL");enabled=protocol&&!strcmp(protocol,"D1");}
 return enabled;
}
static uint64_t focus_now_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;}
static void publish_focus(uint64_t window,int focused){
 atomic_fetch_add(&s_focus_serial,1);
 if(window!=atomic_load(&s_window_id)||focused!=atomic_load(&s_owned_focused))atomic_fetch_add(&s_focus_generation,1);
 atomic_store(&s_window_id,window);atomic_store(&s_owned_focused,focused);atomic_store(&s_focus_clock,focus_now_ms());
 atomic_fetch_add(&s_focus_serial,1);
}
PS3RecompMacOSPadFocus ps3recomp_pad_macos_focus(void){
 PS3RecompMacOSPadFocus r={0};uint64_t before,after,clock=0;unsigned attempts=0;
 do{if(++attempts>8){r.focused=0;return r;}before=atomic_load(&s_focus_serial);if(before&1)continue;
  r.window_id=atomic_load(&s_window_id);r.generation=atomic_load(&s_focus_generation);r.focused=atomic_load(&s_owned_focused);clock=atomic_load(&s_focus_clock);
  after=atomic_load(&s_focus_serial);
 }while((before&1)||before!=after);
#ifdef PS3RECOMP_NATIVE_OSK
 uint64_t osk_generation=0;r.osk_active=osk_native_input_snapshot(&osk_generation);r.generation+=osk_generation;
 r.osk_focused=osk_native_macos_input_focused(&r.osk_token) && atomic_load(&s_owned_session_ok);
#endif
 if(!clock||focus_now_ms()-clock>250){r.focused=0;r.osk_focused=0;}
 if(r.osk_active)r.focused=0;
 return r;
}
/* Keep physical keys separate so releasing an alias does not release the
 * button still held by its other key. Physical codes are layout-independent. */
static const struct { unsigned short code; uint16_t button; } s_map[] = {
    {7, CELL_PAD_CTRL_CROSS}, {6, CELL_PAD_CTRL_SQUARE},
    {8, CELL_PAD_CTRL_CIRCLE}, {9, CELL_PAD_CTRL_TRIANGLE},
    {36, CELL_PAD_CTRL_START}, {76, CELL_PAD_CTRL_START},
    {49, CELL_PAD_CTRL_SELECT},
    {12, CELL_PAD_CTRL_L1}, {14, CELL_PAD_CTRL_R1},
    {15, CELL_PAD_CTRL_L2}, {17, CELL_PAD_CTRL_R2},
    {3, CELL_PAD_CTRL_L3}, {5, CELL_PAD_CTRL_R3},
    {123, CELL_PAD_CTRL_LEFT}, {124, CELL_PAD_CTRL_RIGHT},
    {125, CELL_PAD_CTRL_DOWN}, {126, CELL_PAD_CTRL_UP},
    /* Stick keys have no digital-button alias: WASD left, IJKL right. */
    {34, 0}, {40, 0}, {38, 0}, {37, 0},
    {13, 0}, {1, 0}, {0, 0}, {2, 0},
};
_Static_assert(sizeof(s_map)/sizeof(s_map[0]) <= 32, "physical key mask capacity");
static uint32_t key_slot(unsigned short code) {
    for (unsigned i=0; i<sizeof(s_map)/sizeof(s_map[0]); i++)
        if (s_map[i].code == code) return 1u << i;
    return 0;
}
static uint8_t stick_axis(uint32_t keys, unsigned short negative, unsigned short positive) {
    int direction = !!(keys & key_slot(positive)) - !!(keys & key_slot(negative));
    return direction < 0 ? 0 : direction > 0 ? 255 : 128;
}
PS3RecompMacOSPadState ps3recomp_pad_macos_state(void) {
    PS3RecompMacOSPadState state = {0, 128, 128, 128, 128, 0, 0};
    if (!atomic_load(&s_focused)) return state;
    /* All buttons and both sticks derive from one physical-key snapshot. */
    uint32_t keys = atomic_load(&s_keys);
    for (unsigned i=0; i<sizeof(s_map)/sizeof(s_map[0]); i++)
        if (keys & (1u << i)) state.buttons |= s_map[i].button;
    state.analog_lx = stick_axis(keys, 0, 2);   /* A / D */
    state.analog_ly = stick_axis(keys, 13, 1);  /* W / S */
    state.analog_rx = stick_axis(keys, 38, 37); /* J / L */
    state.analog_ry = stick_axis(keys, 34, 40); /* I / K */
    state.left_stick = (keys & (key_slot(13) | key_slot(1) | key_slot(0) | key_slot(2))) != 0;
    state.right_stick = (keys & (key_slot(34) | key_slot(40) | key_slot(38) | key_slot(37))) != 0;
    return state;
}
uint16_t ps3recomp_pad_macos_buttons(void) {
    return ps3recomp_pad_macos_state().buttons;
}
@implementation PS3RecompPadView
- (BOOL)acceptsFirstResponder { return YES; }
- (void)updateHarnessFocus {
    if(!owned_harness_enabled())return;
    /* Cocoa state is sampled only on its owner thread. A stalled UI publisher
     * expires in the guest snapshot. No activation or input event is sent. */
    NSDictionary* session=CFBridgingRelease(CGSessionCopyCurrentDictionary());
    BOOL unlocked=session && ![session[@"CGSSessionScreenIsLocked"] boolValue]
        && [session[(__bridge NSString*)kCGSessionOnConsoleKey] boolValue];
    atomic_store(&s_owned_session_ok,atomic_load(&s_session_active)&&unlocked);
    BOOL focused=atomic_load(&s_owned_session_ok)&&NSApp.isActive&&self.window.isKeyWindow
        && self.window.firstResponder==self && !self.window.attachedSheet;
    publish_focus(self.window ? (uint64_t)self.window.windowNumber : 0,focused);
}
- (void)applicationChanged:(NSNotification*)note {(void)note;[self updateHarnessFocus];}
- (void)sessionLost:(NSNotification*)note {(void)note;atomic_store(&s_session_active,0);[self releaseKeys];}
- (void)sessionRestored:(NSNotification*)note {(void)note;atomic_store(&s_session_active,1);[self updateHarnessFocus];}
- (void)releaseKeys {
    publish_focus(atomic_load(&s_window_id),0);
    atomic_store(&s_focused,0);
    atomic_store(&s_keys, 0);
}
- (BOOL)becomeFirstResponder {
    atomic_store(&s_focused,self.window.isKeyWindow);
    [self updateHarnessFocus];
    return YES;
}
- (BOOL)resignFirstResponder { [self releaseKeys]; return YES; }
- (void)windowBecameKey:(NSNotification*)note {
    (void)note;
    if(self.window.firstResponder==self)atomic_store(&s_focused,1);
    [self updateHarnessFocus];
}
- (void)windowLostKey:(NSNotification*)note { (void)note; [self releaseKeys]; }
- (void)viewWillMoveToWindow:(NSWindow*)newWindow {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [s_focus_timer invalidate];s_focus_timer=nil;
    [self releaseKeys];
    [super viewWillMoveToWindow:newWindow];
    if (newWindow) {
        NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:self selector:@selector(applicationChanged:) name:NSApplicationDidBecomeActiveNotification object:NSApp];
        [nc addObserver:self selector:@selector(applicationChanged:) name:NSApplicationDidResignActiveNotification object:NSApp];
        NSNotificationCenter* workspace=[NSWorkspace sharedWorkspace].notificationCenter;
        [workspace addObserver:self selector:@selector(sessionLost:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
        [workspace addObserver:self selector:@selector(sessionRestored:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
        __weak PS3RecompPadView* weakSelf=self;
        if(owned_harness_enabled()){
        s_focus_timer=[NSTimer timerWithTimeInterval:0.05 repeats:YES block:^(NSTimer*t){(void)t;[weakSelf updateHarnessFocus];}];
        [[NSRunLoop mainRunLoop] addTimer:s_focus_timer forMode:NSRunLoopCommonModes];
        }
        [nc addObserver:self selector:@selector(windowBecameKey:) name:NSWindowDidBecomeKeyNotification object:newWindow];
        [nc addObserver:self selector:@selector(windowLostKey:) name:NSWindowDidResignKeyNotification object:newWindow];
        [nc addObserver:self selector:@selector(windowLostKey:) name:NSWindowWillCloseNotification object:newWindow];
    }
}
- (void)keyDown:(NSEvent*)event {
    /* Preserve application shortcuts; consume unbound game keys to avoid NSBeep. */
    if (event.modifierFlags & NSEventModifierFlagCommand) { atomic_store(&s_keys, 0); [super keyDown:event]; return; }
    if (!atomic_load(&s_focused)) return;
    atomic_fetch_or(&s_keys, key_slot(event.keyCode));
}
- (void)keyUp:(NSEvent*)event {
    atomic_fetch_and(&s_keys, (uint32_t)~key_slot(event.keyCode));
}
- (void)flagsChanged:(NSEvent*)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) atomic_store(&s_keys, 0);
    [super flagsChanged:event];
}
- (void)dealloc { [[NSNotificationCenter defaultCenter] removeObserver:self]; [self releaseKeys]; }
@end
