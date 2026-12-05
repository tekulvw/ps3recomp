#ifndef PS3RECOMP_FS_MOUNT_H
#define PS3RECOMP_FS_MOUNT_H

#include <stdint.h>
#include <string.h>

/* Disc media is read-only even when backed by a writable host directory or
 * private file overlay. Check the guest mount before host path resolution. */
static inline int ps3_fs_path_read_only(const char* path)
{
    if (!path || (*path != '/' && *path != '\\')) return 0;
    /* The translators accept repeated separators, backslashes and leading
     * dot components. Those spellings cannot change a mount's permissions. */
    for (;;) {
        while (*path == '/' || *path == '\\') ++path;
        if (path[0] == '.' && (path[1] == '/' || path[1] == '\\')) ++path;
        else break;
    }
    return strncmp(path, "dev_bdvd", 8) == 0 &&
           (path[8] == '/' || path[8] == '\\' || path[8] == '\0');
}

static inline int ps3_fs_open_mutates(uint32_t flags)
{
    /* CellFs access mode plus O_CREAT (0100), O_TRUNC (01000), O_APPEND (02000). */
    return (flags & 3) != 0 || (flags & (0100 | 01000 | 02000)) != 0;
}

#endif
