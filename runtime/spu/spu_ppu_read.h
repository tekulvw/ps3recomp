/* Scalar/quadword PPU observations of previously marked MFC publication lines. */
#ifndef PS3_SPU_PPU_READ_H
#define PS3_SPU_PPU_READ_H
#include <stdint.h>
#define PS3_SPU_PPU_READ_VERSION 1u
#ifdef __cplusplus
extern "C" {
#endif
extern const unsigned char* const g_spu_coh_bitmap;
extern const int* const g_spu_coh_armed;
/* Does not mark or lock. Both ends are checked for an unaligned access that
 * crosses a 128-byte boundary. Unmarked reads retain their existing fast path.
 * A reader that selected that path before a line's FIRST mark can still overlap
 * its first publication. This is not an all-memory/all-writer atomicity API. */
static inline int ps3_spu_ppu_read_marked(uint32_t ea,uint32_t size)
{
    if(!size||size>16u||(uint64_t)ea+size>0x100000000ull ||
            !__atomic_load_n(g_spu_coh_armed,__ATOMIC_ACQUIRE))return 0;
    const uint32_t first=ea>>7,last=(ea+size-1u)>>7;
    return ((__atomic_load_n(g_spu_coh_bitmap+(first>>3),__ATOMIC_ACQUIRE)>>(first&7)) |
            (__atomic_load_n(g_spu_coh_bitmap+(last>>3),__ATOMIC_ACQUIRE)>>(last&7)))&1u;
}
/* Copy raw guest bytes under the corresponding existing writer ownership.
 * Caller supplies valid mapped src/dst, size 1..16 and nonwrapping 32-bit EA.
 * Returns 0 success, -1 invalid arguments; preserves errno. No endian conversion,
 * reservation, epoch, mark, notification, allocation or guest write.
 * Default: existing global lock (unless this thread already owns it).
 * Versions: each marked line's ownership, unless held by this host section;
 * releases unchanged. Unaligned cross-line reads are piecewise, not an atomic
 * multi-line snapshot. Generated/HLE inline and raw loads must opt into this
 * helper separately; this header alone cannot change their observations. */
int ps3_spu_ppu_read_copy(uint32_t ea,const void* src,void* dst,uint32_t size);
/* Tests only: PS3RECOMP_PPU_READ_SNAPSHOT without the environment. */
void ps3_spu_ppu_read_snapshot_force(int on);
#ifdef __cplusplus
}
#endif
#endif
