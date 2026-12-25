/* Syscall result buffers. Small standalone hosts can link the syscall
 * modules without an SPU runtime. The full runtime installs the block
 * writer at startup under both coherence schemes. */
#ifndef PS3_GUEST_OUTPUT_H
#define PS3_GUEST_OUTPUT_H
#include "../spu/spu_coh_ops.h"
#include "../../include/ps3emu/endian.h"
#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t* vm_base;
SPU_COH_SHARED void (*g_guest_output)(uint32_t, uint8_t*, const void*, int, size_t, const char*) = 0;

static inline void guest_output(uint32_t ea, const void* data, size_t n)
{
    if (!n || n > UINT64_C(0x100000000) - ea) return;
    if (g_guest_output) g_guest_output(ea, vm_base + ea, data, 0, n, "output");
    else if (data) memcpy(vm_base + ea, data, n);
    else memset(vm_base + ea, 0, n);
}
static inline void guest_output32(uint32_t ea, uint32_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    value = ps3_bswap32(value);
#endif
    guest_output(ea, &value, sizeof value);
}
static inline void guest_output64(uint32_t ea, uint64_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    value = ps3_bswap64(value);
#endif
    guest_output(ea, &value, sizeof value);
}
#ifdef __cplusplus
}
#endif
#endif
