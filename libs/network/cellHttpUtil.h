/*
 * ps3recomp - cellHttpUtil HLE
 *
 * HTTP utility functions: URL parsing, encoding, cookie management,
 * and header manipulation.
 */

#ifndef PS3RECOMP_CELL_HTTP_UTIL_H
#define PS3RECOMP_CELL_HTTP_UTIL_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"
#include "cellHttp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Error codes
 * -----------------------------------------------------------------------*/
#define CELL_HTTP_UTIL_ERROR_INVALID_PARAM  0x80711001
#define CELL_HTTP_UTIL_ERROR_NO_MEMORY      0x80711001
#define CELL_HTTP_UTIL_ERROR_NO_BUFFER      0x80711002
#define CELL_HTTP_UTIL_ERROR_NO_STRING      0x80711003
#define CELL_HTTP_UTIL_ERROR_INSUFFICIENT   0x80711004
#define CELL_HTTP_UTIL_ERROR_INVALID_URI    0x80711005
#define CELL_HTTP_UTIL_ERROR_INVALID_LENGTH 0x80711009
#define CELL_HTTP_UTIL_ERROR_PARSE_FAILED   0x80711004

/* ---------------------------------------------------------------------------
 * Types
 * -----------------------------------------------------------------------*/

typedef struct CellHttpUtilUri {
    char scheme[16];
    char hostname[256];
    char path[1024];
    char query[1024];
    char fragment[256];
    char username[64];
    char password[64];
    u32  port;
} CellHttpUtilUri;

/* ---------------------------------------------------------------------------
 * URL parsing
 * -----------------------------------------------------------------------*/

/* Console ABI: writes exactly 28 guest bytes; strings live in caller pool.
 * NULL descriptor/pool with required queries its BE32 pool size. */
s32 cellHttpUtilParseUri(CellHttpUri* uri, const char* url,
                          void* pool, u32 poolSize, u32* required);
/* Historical inline-array convenience API, not a firmware export. BuildUri
 * below continues to consume this layout. */
s32 ps3_http_util_parse_uri_inline(CellHttpUtilUri* uri, const char* url,
                          void* pool, u32 poolSize, u32* required);
s32 cellHttpUtilBuildUri(char* urlBuf, u32 urlBufSize,
                          const CellHttpUtilUri* uri, u32* written);

/* ---------------------------------------------------------------------------
 * URL encoding / decoding
 * -----------------------------------------------------------------------*/

s32 cellHttpUtilEscapeUri(char* out, u32 outSize,
                           const u8* src, u32 srcSize, u32* written);
s32 cellHttpUtilUnescapeUri(u8* out, u32 outSize,
                             const char* src, u32* required);

/* ---------------------------------------------------------------------------
 * Header helpers
 * -----------------------------------------------------------------------*/

s32 cellHttpUtilFormUrlEncode(char* out, u32 outSize,
                               const char* key, const char* value, u32* written);

/* Console export: exactly 4 * ceil(len / 3) bytes, no trailing NUL.
 * The ABI has no capacity argument; the caller owns that output allocation.
 * Pointers are guest EAs, as for every other HLE entry point. */
s32 cellHttpUtilBase64Encoder(char* out, const void* input, u32 len);

/* Existing capacity-taking convenience encode/decode helpers. */
s32 cellHttpUtilBase64Encode(char* out, u32 outSize,
                              const u8* data, u32 dataSize, u32* written);
s32 cellHttpUtilBase64Decode(u8* out, u32 outSize,
                              const char* encoded, u32 encodedLen, u32* written);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_HTTP_UTIL_H */
