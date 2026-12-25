#ifndef RSX_PASS_COST_H
#define RSX_PASS_COST_H
/* Optional FIFO diagnostics. Configure before workers start. The application
 * supplies a run identity from a producer, never guest pointers or live data.
 * A run opens at the matching self-addressed texture release, and closes at
 * its terminal release. Off without a producer. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum rsx_pass {
    RP_UNKNOWN, RP_DEPTH, RP_OTHER, RP_SHADOW0, RP_SHADOW1, RP_MAIN,
    RP_POST, RP_UI, RP_COUNT
};
enum rsx_stage { RP_FIFO, RP_VERTEX, RP_BIND, RP_ENCODE, RP_WAIT, RP_GAP, RP_STAGES };
extern int rsx_pass_enabled;
void rsx_pass_enable(uint32_t label);
void rsx_pass_tag(uint32_t release, unsigned pass, unsigned fence);
void rsx_pass_release(uint32_t label, uint32_t io, uint32_t value);
void rsx_pass_reference(void);
void rsx_pass_lost(void);
int rsx_pass_draw_begin(void);
int rsx_pass_after_main(void);
void rsx_pass_target(int display, int blended);
void rsx_pass_stage(unsigned stage);
void rsx_pass_draw_end(void);
void rsx_pass_wait(int begin);
#ifdef __cplusplus
}
#endif
#endif
