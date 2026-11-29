#import <AppKit/AppKit.h>
#include "osk_native.h"
#include <stdatomic.h>
/* All AppKit objects remain on the main thread. The guest reads only this bit. */
static _Atomic(int) s_available;
static _Atomic(int) s_input_focused;
static _Atomic(uint64_t) s_input_token,s_input_serial;
static id s_input_focus_observers[4];
static void update_input_focus(void);
int osk_native_macos_input_focused(uint64_t* token){
 uint64_t before,after,current;int focused;unsigned attempts=0;
 do{if(++attempts>8){if(token)*token=0;return 0;}before=atomic_load(&s_input_serial);if(before&1)continue;
  focused=atomic_load(&s_input_focused);current=atomic_load(&s_input_token);after=atomic_load(&s_input_serial);
 }while((before&1)||before!=after);
 if(token)*token=current;return focused;
}
static __weak NSWindow* s_parent;
static NSAlert* s_alert;
static NSTextField* s_field;
static uint64_t s_ui_token;
static id s_close_observer;
static void update_input_focus(void){
 atomic_fetch_add(&s_input_serial,1);
 atomic_store(&s_input_token,s_ui_token);
 atomic_store(&s_input_focused,NSApp.isActive && s_alert && s_parent
  && s_alert.window.sheetParent==s_parent && NSApp.keyWindow==s_alert.window
  && atomic_load(&s_available));
 atomic_fetch_add(&s_input_serial,1);
}
void osk_native_macos_set_window(void* window){
 NSCAssert([NSThread isMainThread],@"OSK window registration must be on main thread");
 if(s_close_observer)[[NSNotificationCenter defaultCenter] removeObserver:s_close_observer];
 for(unsigned i=0;i<4;i++)if(s_input_focus_observers[i])[[NSNotificationCenter defaultCenter] removeObserver:s_input_focus_observers[i]];
 NSArray* names=@[NSApplicationDidBecomeActiveNotification,NSApplicationDidResignActiveNotification,NSWindowDidBecomeKeyNotification,NSWindowDidResignKeyNotification];
 for(unsigned i=0;i<4;i++)s_input_focus_observers[i]=[[NSNotificationCenter defaultCenter] addObserverForName:names[i] object:nil queue:nil usingBlock:^(NSNotification*n){(void)n;update_input_focus();}];
 s_parent=(__bridge NSWindow*)window;
 atomic_store(&s_available,s_parent!=nil);update_input_focus();
 if(s_parent)s_close_observer=[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillCloseNotification object:s_parent queue:nil usingBlock:^(NSNotification* n){
  (void)n;atomic_store(&s_available,0);s_parent=nil;update_input_focus();
  if(s_alert)[NSApp endSheet:s_alert.window returnCode:NSModalResponseCancel];
 }];
}
int osk_native_available(void){return atomic_load(&s_available);}
static NSString* string16(const uint16_t* p){
 NSUInteger n=0;while(n<512 && p[n])n++;
 return [[NSString alloc] initWithCharacters:p length:n];
}
void osk_native_open(const OskNativeRequest* request){
 OskNativeRequest copy=*request;
 dispatch_async(dispatch_get_main_queue(),^{
  if(!osk_native_is_pending(copy.token))return;
  if(!s_parent || !atomic_load(&s_available)){ /* Parent closed before dispatch. */
   osk_native_host_closed(copy.token);return;
  }
  s_ui_token=copy.token;s_alert=[NSAlert new];
  s_alert.messageText=@"Game text input";
  s_alert.informativeText=string16(copy.message);
  [s_alert addButtonWithTitle:@"OK"];[s_alert addButtonWithTitle:@"Cancel"];
  s_field=(copy.panels&0x20000000u)?[NSSecureTextField new]:[NSTextField new];
  s_field.frame=NSMakeRect(0,0,360,24);s_field.stringValue=string16(copy.initial);
  s_alert.accessoryView=s_field;
  NSAlert* alert=s_alert;NSTextField* field=s_field;NSWindow* parent=s_parent;
  /* A user who selects another app/window while this sheet is open owns that
   * focus choice, even if its key window disappears before completion.
   * Delayed notifications for a window that is no longer key are ignored. */
  __block BOOL yielded_focus=NO;
  NSNotificationCenter* nc=[NSNotificationCenter defaultCenter];
  id app_focus=[nc addObserverForName:NSApplicationDidResignActiveNotification object:NSApp queue:nil usingBlock:^(NSNotification* n){
   (void)n;yielded_focus=YES;
  }];
  id window_focus=[nc addObserverForName:NSWindowDidBecomeKeyNotification object:nil queue:nil usingBlock:^(NSNotification* n){
   if(n.object==NSApp.keyWindow && n.object!=parent && n.object!=alert.window)yielded_focus=YES;
  }];
  [alert beginSheetModalForWindow:parent completionHandler:^(NSModalResponse response){
   NSString* text=field.stringValue;NSUInteger n=MIN(text.length,(NSUInteger)512);
   uint16_t units[513]={0};[text getCharacters:units range:NSMakeRange(0,n)];
   osk_native_did_finish(copy.token,response==NSAlertFirstButtonReturn?0:1,units,(uint32_t)n);
   if(s_ui_token==copy.token){
    s_alert=nil;s_field=nil;s_ui_token=0;update_input_focus();
    /* AppKit still attaches the finishing sheet during its completion block;
     * makeKeyWindow is ineffective until that sheet has detached. */
    dispatch_async(dispatch_get_main_queue(),^{
     [nc removeObserver:app_focus];[nc removeObserver:window_focus];
     NSWindow* key=NSApp.keyWindow;
     if(!yielded_focus && NSApp.isActive && parent==s_parent && atomic_load(&s_available)
        && parent.isVisible && !parent.attachedSheet && s_ui_token==0
        && (!key || key==parent || key==alert.window) && osk_native_has_ui_result(copy.token)){
      [parent makeKeyWindow];[parent makeFirstResponder:parent.contentView];
     }
    });
   }else{[nc removeObserver:app_focus];[nc removeObserver:window_focus];}
  }];
  [alert.window makeFirstResponder:field];
  osk_native_did_open(copy.token);update_input_focus();
 });
}
void osk_native_close(uint64_t token){
 dispatch_async(dispatch_get_main_queue(),^{
  if(s_alert && s_ui_token==token)[NSApp endSheet:s_alert.window returnCode:NSModalResponseCancel];
 });
}

void osk_native_confirm(uint64_t token){
 dispatch_async(dispatch_get_main_queue(),^{
  /* Abort/parent close may race with the guest poll's queued action. */
  if(s_alert && s_ui_token==token && s_alert.window.sheetParent==s_parent
     && s_parent && atomic_load(&s_available) && osk_native_is_open(token))
   [s_alert.buttons[0] performClick:nil];
 });
}
