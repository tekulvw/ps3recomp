#ifndef PS3_GUEST_FREAD_H
#define PS3_GUEST_FREAD_H
#include "guest_output.h"
#include <stdio.h>
#include <errno.h>

/* Never hold coherence across host I/O. Publish only bytes actually read.
 * Keep the stream lock across pieces and end each full piece at a guest
 * line boundary, so even an unaligned read publishes each line once. */
static inline size_t guest_fread(uint32_t ea, size_t len, FILE* f)
{
    if (!len || len > UINT64_C(0x100000000)-ea) return 0;
    if (!g_guest_output) return fread(vm_base + ea, 1, len, f);
    uint8_t buffer[4096];
    size_t done = 0;
#ifdef _WIN32
    _lock_file(f);
#else
    flockfile(f);
#endif
    while (done < len) {
        const uint32_t dest = ea + (uint32_t)done;
        size_t part = sizeof buffer - (dest & 127u);
        if (part > len-done) part = len-done;
        const size_t n = fread(buffer, 1, part, f);
        const int saved = errno;
        if (n) g_guest_output(dest, vm_base + dest, buffer, 0, n, NULL);
        errno = saved;
        done += n;
        if (n < part) break;
    }
#ifdef _WIN32
    _unlock_file(f);
#else
    funlockfile(f);
#endif
    if (done > 128u-(ea & 127u) && g_spu_coh_crossing)
        g_spu_coh_crossing("file", ea, done, NULL, 0);
    return done;
}
#endif
