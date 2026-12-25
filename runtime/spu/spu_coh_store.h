/* Raw guest block stores. Source must be stable and disjoint from destination.
 * No recursive lock acquisition: callers inside RMW sections notify in place. */
#ifndef SPU_COH_STORE_H
#define SPU_COH_STORE_H
#include "spu_coh_section.h"
#include <string.h>
#include <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif
int spu_coh_is_reserved(uint32_t);
void spu_coh_notify_write(uint32_t);

/* The full runtime supplies its sticky bitmap before workers start.
 * A standalone HLE fixture may provide just the existing predicate. */
SPU_COH_SHARED const unsigned char* g_spu_coh_store_bits = NULL;
static inline int spu_coh_store_check(uint32_t ea)
{
    const unsigned char* bits = g_spu_coh_store_bits;
    if (!bits) return 1; /* Standalone hosts take the checked path. */
    const uint32_t l = ea >> 7;
    return (__atomic_load_n(bits + (l >> 3), __ATOMIC_ACQUIRE) >> (l & 7)) & 1u;
}

/* Route one line at a time, including partial head and tail. A fill uses the
 * same alignment as a copy so no line gets two wakes for one operation. */
static inline void spu_coh_block(uint32_t ea, uint8_t* dst, const void* src,
                                 int fill, size_t len, const char* kind)
{
    if (!len || len > UINT64_C(0x100000000) - ea) return;
    if (kind && len > 128u - (ea & 127u) && g_spu_coh_crossing)
        g_spu_coh_crossing(kind, ea, len, NULL, 0);
    const uint8_t* s = (const uint8_t*)src;
    const spu_coh_ops* ops = g_spu_coh_ops;
    if (ops && s && len <= UINT32_MAX) {
        ops->write(ea, dst, s, (uint32_t)len, NULL);
        return;
    }
    uint8_t pattern[128];
    if (ops && !s && fill) memset(pattern, fill, sizeof pattern);
    while (len) {
        uint32_t n = 128u - (ea & 127u);
        if (n > len) n = (uint32_t)len;
        if (ops) {
            ops->write(ea, dst, s ? s : (fill ? pattern : NULL), n, NULL);
        } else {
            const int marked = spu_coh_is_reserved(ea);
            if (marked) spu_lockline_lock();
            if (s) memcpy(dst, s, n); else memset(dst, fill, n);
            /* As for DMA, a first mark racing an unlocked copy gets a
             * notification too. Never replay bytes over a peer's commit. */
            if (marked || spu_coh_is_reserved(ea)) {
                if (!marked) spu_lockline_lock();
                spu_coh_notify_write(ea);
                spu_lockline_unlock();
            }
        }
        len -= n; ea += n; dst += n;
        if (s) s += n;
    }
}

/* memmove can overwrite future source bytes in either direction within a
 * piece. Snapshot just the overlapping case to keep ascending publication. */
static inline void spu_coh_move(uint8_t* base, uint32_t d, uint32_t s, uint32_t n)
{
    if (!n || n-1 > UINT32_MAX-d || n-1 > UINT32_MAX-s) return;
    uint8_t* tmp = NULL;
    if ((d > s ? d-s : s-d) < n) {
        tmp = (uint8_t*)malloc(n);
        if (!tmp) abort();
        memcpy(tmp, base+s, n);
    }
    spu_coh_block(d, base+d, tmp ? tmp : base+s, 0, n, "move");
    free(tmp);
}
#ifdef __cplusplus
}
#endif
#endif
