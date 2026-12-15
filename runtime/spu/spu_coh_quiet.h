/*
 * ps3recomp - quiet coherence lines (PS3RECOMP_COH_QUIET_LINES, opt-in)
 *
 * A mode of the per-line version counter scheme (PS3RECOMP_COH_VERSIONS=1):
 * a marked line that no reservation, watch or waiter holds, and that has been
 * quiet for a while, drops to plain mode, where naturally aligned PPU loads and
 * stores of one value skip the line protocol. Anything that needs the protocol
 * promotes the line back first, waiting out every plain writer. The full
 * specification, invariants and ordering argument: docs/COH_QUIET_LINES.md.
 *
 *   PS3RECOMP_COH_QUIET_LINES=1  plain stores announce, then fence (portable)
 *   PS3RECOMP_COH_QUIET_LINES=2  plain stores announce with a compiler barrier
 *                                only; promotions issue a process-wide barrier
 *                                (Windows, Linux with membarrier; elsewhere it
 *                                runs mode 1 and says so)
 *
 * Read once at startup, after PS3RECOMP_COH_VERSIONS; off without it.
 */
#ifndef SPU_COH_QUIET_H
#define SPU_COH_QUIET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The effective mode: 0 off, 1 fence, 2 asymmetric barrier. */
int spu_coh_quiet_mode(void);

/* A PPU (or host) store of one naturally aligned 1, 2, 4 or 8 byte value, raw
 * guest byte order at src, to host address dst of guest ea, on a line the
 * routing bitmap marks. Returns 1 when it stored the value in plain mode; 0,
 * having stored nothing, when the caller must take the protocol path (the mode
 * is off, the line is in protocol mode, the shape is not one value, ...). */
int spu_coh_quiet_store(uint32_t ea, void* dst, const void* src, unsigned n);

/* Tests and benchmarks only. */
/* Choose the mode without the environment; call before any reservation. A
 * request for mode 2 where it is unavailable gives mode 1. Returns the mode. */
int spu_coh_quiet_force(int mode);
/* Attempt a demotion of ea's line now, ignoring the quiet-time heuristic.
 * Returns 1 when the line is in plain mode afterwards. */
int spu_coh_quiet_force_demote(uint32_t ea);
/* Is ea's line in plain mode (protocol bit clear)? */
int spu_coh_quiet_is_plain(uint32_t ea);
/* The holder count of ea's census slot. */
uint32_t spu_coh_quiet_holders(uint32_t ea);
/* Promotions and demotions since start (always counted). */
unsigned long long spu_coh_quiet_promotions(void);
unsigned long long spu_coh_quiet_demotions(void);

#ifdef __cplusplus
}
#endif

#endif /* SPU_COH_QUIET_H */
