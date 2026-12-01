#ifndef PS3RECOMP_VFS_OVERLAY_H
#define PS3RECOMP_VFS_OVERLAY_H

#include <stddef.h>

/* Capability checked by ports that require the optional HDD file overlay. */
#define PS3RECOMP_HDD0_OVERLAY_VERSION 1

#ifdef __cplusplus
extern "C" {
#endif

/* Apply only the optional HDD file overlay. Returns 1 for a replacement. */
int ps3_vfs_hdd0_overlay_apply(char* path, size_t cap);
/* Shared translator tail: HDD overlay, disc layout fallback, disc overlay. */
void ps3_vfs_ps3game_fallback(char* path, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
