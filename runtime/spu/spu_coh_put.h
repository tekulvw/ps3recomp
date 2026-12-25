/* MFC PUTs, including raw-SPU proxy transfers. Preserve first-word-last
 * publication within each line and the issuing SPE's own reservation. */
#ifndef SPU_COH_PUT_H
#define SPU_COH_PUT_H
#include "spu_coherency.h"
#include "spu_line_store.h"

static inline void spu_coh_put_lines(uint32_t ea, uint8_t* dst, const uint8_t* src,
                                     uint32_t size, const spu_context* self)
{
    if (!size || size-1 > UINT32_MAX-ea) return;
    if (g_spu_coh_ops) {
        g_spu_coh_ops->write(ea, dst, src, size, self);
        return;
    }
    while (size) {
        uint32_t n = 128u - (ea & 127u);
        if (n > size) n = size;
        const int held = spu_coh_is_reserved(ea);
        if (held) spu_lockline_lock();
        spu_line_store_piece(dst, src, n);
        if (held || spu_coh_is_reserved(ea)) {
            if (!held) spu_lockline_lock();
            spu_coh_notify_write_except(ea, self);
            spu_lockline_unlock();
        }
        dst += n; src += n; ea += n; size -= n;
    }
}
#endif
