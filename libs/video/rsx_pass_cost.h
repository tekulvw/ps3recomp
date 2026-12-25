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
enum rsx_stage { RP_FIFO, RP_VERTEX, RP_BIND, RP_ENCODE, RP_WAIT, RP_GPU_WAIT, RP_IDLE, RP_GAP, RP_STAGES };
extern int rsx_pass_enabled;
void rsx_pass_enable(uint32_t label);
void rsx_pass_tag(uint32_t release, unsigned pass, unsigned fence);
void rsx_pass_release(uint32_t label, uint32_t io, uint32_t value, int terminal);
void rsx_pass_reference(void);
void rsx_pass_fifo_loss(const char* reason, uint32_t get, uint32_t put);
/* Lab only. The arm file must be absent at startup. */
int rsx_pass_ablate(const char* mode, const char* arm_file);
int rsx_pass_skip(void);
void rsx_pass_report_seen(void);
int rsx_pass_draw_begin(void);
int rsx_pass_after_main(void);
void rsx_pass_target(int display, int blended);
void rsx_pass_stage(unsigned stage);
void rsx_pass_draw_end(void);
void rsx_pass_wait(int begin);
void rsx_pass_gpu_wait(int begin);
void rsx_pass_trace_clock(uint64_t base_ns, uint64_t (*now_ns)(void));
#ifdef __cplusplus
}
#endif
#endif
