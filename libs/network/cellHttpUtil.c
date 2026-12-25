/*
 * ps3recomp - cellHttpUtil HLE implementation
 *
 * URL parsing, percent-encoding, and Base64 codec. Pure C, no
 * external dependencies.
 */

#include "cellHttpUtil.h"
#include "cellHttp_local_policy.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */
#include <stddef.h>   /* offsetof */

/* ---------------------------------------------------------------------------
 * Internal helpers
 * -----------------------------------------------------------------------*/

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static const char s_hex[] = "0123456789ABCDEF";

/* Is a character "unreserved" per RFC 3986? */
static int is_unreserved(u8 c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        return 1;
    return (c == '-' || c == '_' || c == '.' || c == '~');
}

/* ---------------------------------------------------------------------------
 * URL parsing
 * -----------------------------------------------------------------------*/

/* Console URI descriptors contain guest EAs, never host-sized pointers.
 * RFC 3986 hierarchical URI syntax; encoded octets remain encoded. */
static int http_uri_range(const void* pointer, uint64_t size)
{
    extern uint32_t ppu_vm_size; /* zero denotes a full 32-bit mapping */
    uintptr_t raw = (uintptr_t)pointer;
    uint64_t end = (uint64_t)raw + size;
    return vm_base && raw && raw <= UINT32_MAX && end <= 0x100000000ull &&
           (!ppu_vm_size || end <= ppu_vm_size);
}

static int http_uri_overlap(u32 a, u32 an, u32 b, u32 bn)
{
    return (uint64_t)a < (uint64_t)b + bn && (uint64_t)b < (uint64_t)a + an;
}

static int http_uri_ipv6(const char* begin, const char* end)
{
    int groups = 0, compressed = 0;
    const char* p = begin;
    if (p == end) return 0;
    if (*p == ':') {
        if (end - p < 2 || p[1] != ':') return 0;
        compressed = 1; p += 2;
    }
    while (p < end) {
        const char* start = p;
        while (p < end && isxdigit((unsigned char)*p)) ++p;
        if (p < end && *p == '.') {
            /* IPv4 embedded in the final two groups. */
            p = start;
            for (int part = 0; part < 4; ++part) {
                unsigned value = 0, digits = 0;
                while (p < end && *p >= '0' && *p <= '9') {
                    value = value * 10 + (unsigned)(*p++ - '0'); ++digits;
                    if (digits > 3 || value > 255) return 0;
                }
                if (!digits) return 0;
                if (part < 3 && (p == end || *p++ != '.')) return 0;
            }
            if (p != end) return 0;
            groups += 2; break;
        }
        if (p == start || p - start > 4) return 0;
        ++groups;
        if (p == end) break;
        if (*p++ != ':') return 0;
        if (p < end && *p == ':') {
            if (compressed) return 0;
            compressed = 1; ++p;
        } else if (p == end) return 0;
    }
    return compressed ? groups < 8 : groups == 8;
}

s32 cellHttpUtilParseUri(CellHttpUri* uri, const char* url,
                         void* pool, u32 pool_size, u32* required)
{
    if (!url) return (s32)CELL_HTTP_UTIL_ERROR_NO_STRING;
    if ((!uri || !pool) && !required) return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;
    if (!http_uri_range(url, 1) || (required && !http_uri_range(required, 4)) ||
        (uri && !http_uri_range(uri, 28)) || (pool && !http_uri_range(pool, pool_size)))
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;

    /* Bound both VM reads and host work, including an unterminated URL. */
    const char* text = GUEST_PTR(url, const char*);
    u32 length = 0;
    while (length < 65536) {
        if (!http_uri_range(url, (uint64_t)length + 1))
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;
        if (!text[length]) break;
        ++length;
    }
    if (length == 65536) return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;

    /* Local-route qualification must see the raw fragment before this parser
     * removes it from the request target. Preserve legacy/capture parsing. */
    if (memchr(text, '#', length)) {
        const char* local = getenv(PS3RECOMP_HTTP_LOCAL_MODE_ENV);
        const char* capture = getenv("PS3RECOMP_HTTP_CAPTURE_ONLY");
        if (local && strcmp(local, "0") != 0 &&
            !(capture && strcmp(capture, "1") == 0))
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    }

    for (u32 i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c == '%') {
            if (i + 2 >= length || hex_digit(text[i+1]) < 0 || hex_digit(text[i+2]) < 0)
                return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
            i += 2;
        } else if (!is_unreserved(c) && !strchr(":/?#[]@!$&'()*+,;=", c)) {
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
        }
    }
    const char* end = text + length;
    const char* colon = memchr(text, ':', length);
    if (!colon || colon == text || !isalpha((unsigned char)*text) ||
        end - colon < 3 || colon[1] != '/' || colon[2] != '/')
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    for (const char* p = text + 1; p < colon; ++p)
        if (!isalnum((unsigned char)*p) && *p != '+' && *p != '-' && *p != '.')
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;

    const char* authority = colon + 3;
    const char* authority_end = authority;
    while (authority_end < end && !strchr("/?#", *authority_end)) ++authority_end;
    const char* host = authority;
    const char* user = "";
    const char* password = "";
    u32 user_len = 0, password_len = 0;
    const char* at = memchr(authority, '@', (size_t)(authority_end - authority));
    if (at) {
        for (const char* p = authority; p < at; ++p)
            if (!is_unreserved((u8)*p) && !strchr("!$&'()*+,;=:%", *p))
                return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
        user = authority;
        const char* separator = memchr(user, ':', (size_t)(at - user));
        user_len = (u32)((separator ? separator : at) - user);
        if (separator) { password = separator + 1; password_len = (u32)(at - password); }
        host = at + 1;
        if (memchr(host, '@', (size_t)(authority_end - host)))
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    }
    const char* host_end = host;
    const char* port_text = NULL;
    if (host < authority_end && *host == '[') {
        const char* close = memchr(host, ']', (size_t)(authority_end - host));
        if (!close || !http_uri_ipv6(host + 1, close))
            return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
        host_end = close + 1;
        if (host_end < authority_end) {
            if (*host_end != ':') return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
            port_text = host_end + 1;
        }
    } else {
        while (host_end < authority_end && *host_end != ':') {
            unsigned char c = (unsigned char)*host_end;
            if (!is_unreserved(c) && !strchr("!$&'()*+,;=%", c))
                return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
            ++host_end;
        }
        if (host_end < authority_end) port_text = host_end + 1;
    }
    if (host == host_end) return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    u32 port = 0;
    u32 scheme_len = (u32)(colon - text);
    if (scheme_len == 4 && tolower((unsigned char)text[0]) == 'h' &&
        tolower((unsigned char)text[1]) == 't' && tolower((unsigned char)text[2]) == 't' &&
        tolower((unsigned char)text[3]) == 'p') port = 80;
    if (scheme_len == 5 && tolower((unsigned char)text[0]) == 'h' &&
        tolower((unsigned char)text[1]) == 't' && tolower((unsigned char)text[2]) == 't' &&
        tolower((unsigned char)text[3]) == 'p' && tolower((unsigned char)text[4]) == 's') port = 443;
    if (port_text) {
        if (port_text == authority_end) return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
        port = 0;
        for (const char* p = port_text; p < authority_end; ++p) {
            if (*p < '0' || *p > '9') return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
            port = port * 10 + (u32)(*p - '0');
            if (port > 65535) return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
        }
    }
    const char* fragment = memchr(authority_end, '#', (size_t)(end - authority_end));
    const char* path_end = fragment ? fragment : end;
    for (const char* p = authority_end; p < end; ++p)
        if (*p == '[' || *p == ']') return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    if (fragment && memchr(fragment + 1, '#', (size_t)(end - fragment - 1)))
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_URI;
    /* Keep the query with the HTTP request target; never send the fragment.
     * Missing path becomes '/', including a URI with only a query. */
    int slash = authority_end == path_end || *authority_end == '?';
    const char* path = authority_end;
    u32 path_len = (u32)(path_end - path) + (u32)slash;
    const char* fields[] = {text, host, user, password, path};
    u32 sizes[] = {scheme_len, (u32)(host_end - host), user_len, password_len, path_len};
    u32 needed = 5;
    for (int i = 0; i < 5; ++i) needed += sizes[i];
    if (!uri || !pool) {
        vm_write32((u32)(uintptr_t)required, needed);
        return CELL_OK;
    }
    if (pool_size < needed) return (s32)CELL_HTTP_UTIL_ERROR_INSUFFICIENT;
    u32 uri_ea = (u32)(uintptr_t)uri, pool_ea = (u32)(uintptr_t)pool;
    u32 required_ea = (u32)(uintptr_t)required;
    if (http_uri_overlap(uri_ea, 28, pool_ea, needed) ||
        (required && (http_uri_overlap(uri_ea, 28, required_ea, 4) ||
                      http_uri_overlap(pool_ea, needed, required_ea, 4))))
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;
    /* Stage all strings before committing, even if the input aliases output. */
    char* packed = malloc(needed);
    if (!packed) return (s32)CELL_HTTP_UTIL_ERROR_NO_MEMORY;
    u32 offsets[5], offset = 0;
    for (int i = 0; i < 5; ++i) {
        offsets[i] = offset;
        if (i == 4 && slash) {
            packed[offset++] = '/';
            memcpy(packed + offset, fields[i], sizes[i] - 1);
            offset += sizes[i] - 1;
        } else {
            memcpy(packed + offset, fields[i], sizes[i]);
            offset += sizes[i];
        }
        packed[offset++] = '\0';
    }
    vm_memcpy_to((uint32_t)(uintptr_t)pool, packed, needed);
    free(packed);
    for (int i = 0; i < 5; ++i) vm_write32(uri_ea + 4*i, pool_ea + offsets[i]);
    vm_write32(uri_ea + 20, port);
    vm_write32(uri_ea + 24, 0);
    if (required) vm_write32(required_ea, needed);
    return CELL_OK;
}

s32 ps3_http_util_parse_uri_inline(CellHttpUtilUri* uri, const char* url,
                          void* pool, u32 poolSize, u32* required)
{
    (void)pool;
    (void)poolSize;
    (void)required;

    if (!uri || !url)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    /* CellHttpUtilUri is seven char arrays and a trailing u32: the guest
     * layout is identical to ours, so the strings can be written straight
     * through the translated pointer and only `port` needs a byte swap.
     * It is parsed into a local and stored once at the end. */
    u32 uri_ea = (u32)(uintptr_t)uri;
    u32 port = 0;
    uri = GUEST_PTR(uri, CellHttpUtilUri*);
    url = GUEST_PTR(url, const char*);

    memset(uri, 0, sizeof(CellHttpUtilUri));
    port = 0;

    const char* p = url;

    /* Scheme (http, https, etc.) */
    const char* colon = strstr(p, "://");
    if (colon) {
        u32 scheme_len = (u32)(colon - p);
        if (scheme_len >= sizeof(uri->scheme))
            scheme_len = sizeof(uri->scheme) - 1;
        memcpy(uri->scheme, p, scheme_len);
        uri->scheme[scheme_len] = '\0';
        p = colon + 3;
    }

    /* User info (user:pass@) */
    const char* at = strchr(p, '@');
    const char* slash = strchr(p, '/');
    if (at && (!slash || at < slash)) {
        const char* user_colon = strchr(p, ':');
        if (user_colon && user_colon < at) {
            u32 ulen = (u32)(user_colon - p);
            if (ulen >= sizeof(uri->username)) ulen = sizeof(uri->username) - 1;
            memcpy(uri->username, p, ulen);

            u32 plen = (u32)(at - user_colon - 1);
            if (plen >= sizeof(uri->password)) plen = sizeof(uri->password) - 1;
            memcpy(uri->password, user_colon + 1, plen);
        } else {
            u32 ulen = (u32)(at - p);
            if (ulen >= sizeof(uri->username)) ulen = sizeof(uri->username) - 1;
            memcpy(uri->username, p, ulen);
        }
        p = at + 1;
    }

    /* Hostname and port */
    const char* host_end = p;
    while (*host_end && *host_end != '/' && *host_end != '?' && *host_end != '#')
        host_end++;

    /* Check for port */
    const char* port_colon = NULL;
    for (const char* c = p; c < host_end; c++) {
        if (*c == ':') port_colon = c;
    }

    if (port_colon) {
        u32 hlen = (u32)(port_colon - p);
        if (hlen >= sizeof(uri->hostname)) hlen = sizeof(uri->hostname) - 1;
        memcpy(uri->hostname, p, hlen);

        port = 0;
        for (const char* c = port_colon + 1; c < host_end; c++)
            port = port * 10 + (*c - '0');
    } else {
        u32 hlen = (u32)(host_end - p);
        if (hlen >= sizeof(uri->hostname)) hlen = sizeof(uri->hostname) - 1;
        memcpy(uri->hostname, p, hlen);

        /* Default ports */
        if (strcmp(uri->scheme, "https") == 0)
            port = 443;
        else if (strcmp(uri->scheme, "http") == 0)
            port = 80;
    }

    p = host_end;

    /* Path */
    if (*p == '/') {
        const char* path_end = p;
        while (*path_end && *path_end != '?' && *path_end != '#')
            path_end++;
        u32 plen = (u32)(path_end - p);
        if (plen >= sizeof(uri->path)) plen = sizeof(uri->path) - 1;
        memcpy(uri->path, p, plen);
        p = path_end;
    } else {
        strcpy(uri->path, "/");
    }

    /* Query */
    if (*p == '?') {
        p++;
        const char* q_end = strchr(p, '#');
        if (!q_end) q_end = p + strlen(p);
        u32 qlen = (u32)(q_end - p);
        if (qlen >= sizeof(uri->query)) qlen = sizeof(uri->query) - 1;
        memcpy(uri->query, p, qlen);
        p = q_end;
    }

    /* Fragment */
    if (*p == '#') {
        p++;
        u32 flen = (u32)strlen(p);
        if (flen >= sizeof(uri->fragment)) flen = sizeof(uri->fragment) - 1;
        memcpy(uri->fragment, p, flen);
    }

    vm_write32(uri_ea + (u32)offsetof(CellHttpUtilUri, port), port);
    return CELL_OK;
}

s32 cellHttpUtilBuildUri(char* urlBuf, u32 urlBufSize,
                          const CellHttpUtilUri* uri, u32* written)
{
    if (!urlBuf || !uri)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    u32 port = vm_read32((u32)(uintptr_t)uri + (u32)offsetof(CellHttpUtilUri, port));
    urlBuf = GUEST_PTR(urlBuf, char*);
    uri    = GUEST_PTR(uri, const CellHttpUtilUri*);

    int n = snprintf(urlBuf, urlBufSize, "%s://%s",
                     uri->scheme[0] ? uri->scheme : "http",
                     uri->hostname);
    if (n < 0) return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;

    /* Append port if non-default */
    int default_port = (strcmp(uri->scheme, "https") == 0) ? 443 : 80;
    if (port && port != (u32)default_port) {
        n += snprintf(urlBuf + n, urlBufSize - n, ":%u", port);
    }

    /* Path */
    n += snprintf(urlBuf + n, urlBufSize - n, "%s",
                  uri->path[0] ? uri->path : "/");

    /* Query */
    if (uri->query[0])
        n += snprintf(urlBuf + n, urlBufSize - n, "?%s", uri->query);

    /* Fragment */
    if (uri->fragment[0])
        n += snprintf(urlBuf + n, urlBufSize - n, "#%s", uri->fragment);

    if (written)
        vm_write32((u32)(uintptr_t)written, (u32)n);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * URL encoding / decoding
 * -----------------------------------------------------------------------*/

/* Host-pointer core, shared by the guest entry point and by
 * cellHttpUtilFormUrlEncode.
 *
 * FormUrlEncode used to call cellHttpUtilEscapeUri directly, which is an HLE
 * ENTRY POINT: it translates its arguments as guest EAs. Two of the three
 * pointers it was handed were already host pointers (out, and the address of a
 * local u32 for `written`), so translating them a second time sent the escaped
 * output and its length somewhere else entirely. An entry point cannot be
 * called from inside the library it lives in. */
static s32 http_escape_uri_host(char* out, u32 outSize,
                                const u8* src, u32 srcSize, u32* written)
{
    if (!out || !src)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    u32 pos = 0;
    for (u32 i = 0; i < srcSize; i++) {
        if (is_unreserved(src[i])) {
            if (pos >= outSize)
                return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;
            out[pos++] = (char)src[i];
        } else {
            if (pos + 3 > outSize)
                return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;
            out[pos++] = '%';
            out[pos++] = s_hex[(src[i] >> 4) & 0xF];
            out[pos++] = s_hex[src[i] & 0xF];
        }
    }

    if (pos < outSize)
        out[pos] = '\0';

    if (written)
        *written = pos;

    return CELL_OK;
}

s32 cellHttpUtilEscapeUri(char* out, u32 outSize,
                           const u8* src, u32 srcSize, u32* written)
{
    u32 n = 0;
    s32 rc = http_escape_uri_host(GUEST_PTR(out, char*), outSize,
                                  GUEST_PTR(src, const u8*), srcSize, &n);
    if (rc == CELL_OK && written)
        vm_write32((u32)(uintptr_t)written, n);
    return rc;
}

s32 cellHttpUtilUnescapeUri(u8* out, u32 outSize,
                             const char* src, u32* required)
{
    src = GUEST_PTR(src, const char*);
    out = GUEST_PTR(out, u8*);
    if (!src)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;
    if (!out && !required)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    u32 srcSize = (u32)strlen(src);
    u32 pos = 0;
    for (u32 i = 0; i < srcSize; i++) {
        if (out && pos >= outSize)
            return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;

        u8 decoded;
        if (src[i] == '%' && i + 2 < srcSize) {
            int hi = hex_digit(src[i + 1]);
            int lo = hex_digit(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded = (u8)((hi << 4) | lo);
                i += 2;
            } else {
                decoded = (u8)src[i];
            }
        } else {
            decoded = (u8)src[i];
        }

        if (out)
            out[pos] = decoded;
        pos++;
    }

    if (required)
        vm_write32((u32)(uintptr_t)required, (u32)pos);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Form URL encoding
 * -----------------------------------------------------------------------*/

s32 cellHttpUtilFormUrlEncode(char* out, u32 outSize,
                               const char* key, const char* value, u32* written)
{
    if (!out || !key || !value)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    out   = GUEST_PTR(out, char*);
    key   = GUEST_PTR(key, const char*);
    value = GUEST_PTR(value, const char*);

    u32 key_esc_len = outSize;
    u32 pos = 0;

    /* Encode key */
    s32 rc = http_escape_uri_host(out, outSize, (const u8*)key,
                                    (u32)strlen(key), &key_esc_len);
    if (rc != CELL_OK) return rc;
    pos = key_esc_len;

    /* = */
    if (pos >= outSize)
        return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;
    out[pos++] = '=';

    /* Encode value */
    u32 val_esc_len = outSize - pos;
    rc = http_escape_uri_host(out + pos, outSize - pos, (const u8*)value,
                                (u32)strlen(value), &val_esc_len);
    if (rc != CELL_OK) return rc;
    pos += val_esc_len;

    if (pos < outSize)
        out[pos] = '\0';

    if (written)
        vm_write32((u32)(uintptr_t)written, (u32)pos);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Base64
 * -----------------------------------------------------------------------*/

static const char s_b64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Firmware ABI (NID 0x83FAA354). See RPCS3 cellHttpUtil's three-argument
 * declaration/error checks; encode bytes per RFC 4648 section 4. No URI or
 * network state is involved. Unlike the convenience helper below, this
 * export neither takes a capacity nor appends a NUL. */
s32 cellHttpUtilBase64Encoder(char* out, const void* input, u32 len)
{
    if (!input || !len)
        return (s32)CELL_HTTP_UTIL_ERROR_NO_STRING;
    if (!out)
        return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;

    /* HLE receives raw register values: reject upper bits before narrowing,
     * otherwise e.g. 0x100000000 aliases guest EA zero. */
    if ((uintptr_t)input > UINT32_MAX || (uintptr_t)out > UINT32_MAX)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;

    extern uint32_t ppu_vm_size; /* zero denotes the full 32-bit mapping */
    const u32 src_ea = (u32)(uintptr_t)input;
    const u32 dst_ea = (u32)(uintptr_t)out;
    const uint64_t needed = (((uint64_t)len + 2) / 3) * 4;
    const uint64_t src_end = (uint64_t)src_ea + len;
    const uint64_t dst_end = (uint64_t)dst_ea + needed;
    /* Reject wrap/invalid ranges before any read or partial output. The
     * absent capacity argument cannot establish the caller's allocation. */
    if (!vm_base || src_end > 0x100000000ull || dst_end > 0x100000000ull ||
        (ppu_vm_size && (src_end > ppu_vm_size || dst_end > ppu_vm_size)))
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_LENGTH;

    const u8* data = GUEST_PTR(input, const u8*);
    char* encoded = GUEST_PTR(out, char*);
    u32 pos = 0;
    for (u32 i = 0; i < len;) {
        const u32 remaining = len - i;
        u32 n = (u32)data[i++] << 16;
        if (remaining > 1) n |= (u32)data[i++] << 8;
        if (remaining > 2) n |= data[i++];
        encoded[pos++] = s_b64_table[(n >> 18) & 63];
        encoded[pos++] = s_b64_table[(n >> 12) & 63];
        encoded[pos++] = remaining > 1 ? s_b64_table[(n >> 6) & 63] : '=';
        encoded[pos++] = remaining > 2 ? s_b64_table[n & 63] : '=';
    }
    return CELL_OK;
}

s32 cellHttpUtilBase64Encode(char* out, u32 outSize,
                              const u8* data, u32 dataSize, u32* written)
{
    if (!out || !data)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    u32 needed = ((dataSize + 2) / 3) * 4;
    if (needed >= outSize)
        return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;

    u32 pos = 0;
    for (u32 i = 0; i < dataSize; i += 3) {
        u32 n = ((u32)data[i]) << 16;
        if (i + 1 < dataSize) n |= ((u32)data[i + 1]) << 8;
        if (i + 2 < dataSize) n |= data[i + 2];

        out[pos++] = s_b64_table[(n >> 18) & 0x3F];
        out[pos++] = s_b64_table[(n >> 12) & 0x3F];
        out[pos++] = (i + 1 < dataSize) ? s_b64_table[(n >> 6) & 0x3F] : '=';
        out[pos++] = (i + 2 < dataSize) ? s_b64_table[n & 0x3F] : '=';
    }

    out[pos] = '\0';
    if (written)
        vm_write32((u32)(uintptr_t)written, (u32)pos);

    return CELL_OK;
}

static int b64_decode_char(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

s32 cellHttpUtilBase64Decode(u8* out, u32 outSize,
                              const char* encoded, u32 encodedLen, u32* written)
{
    if (!out || !encoded)
        return (s32)CELL_HTTP_UTIL_ERROR_INVALID_PARAM;

    u32 pos = 0;
    for (u32 i = 0; i < encodedLen; i += 4) {
        int a = (i < encodedLen) ? b64_decode_char(encoded[i]) : 0;
        int b = (i + 1 < encodedLen) ? b64_decode_char(encoded[i + 1]) : 0;
        int c = (i + 2 < encodedLen) ? b64_decode_char(encoded[i + 2]) : -1;
        int d = (i + 3 < encodedLen) ? b64_decode_char(encoded[i + 3]) : -1;

        if (a < 0 || b < 0)
            return (s32)CELL_HTTP_UTIL_ERROR_PARSE_FAILED;

        u32 triple = ((u32)a << 18) | ((u32)b << 12);
        if (c >= 0) triple |= ((u32)c << 6);
        if (d >= 0) triple |= (u32)d;

        if (pos >= outSize) return (s32)CELL_HTTP_UTIL_ERROR_NO_BUFFER;
        out[pos++] = (u8)((triple >> 16) & 0xFF);

        if (c >= 0 && pos < outSize)
            out[pos++] = (u8)((triple >> 8) & 0xFF);

        if (d >= 0 && pos < outSize)
            out[pos++] = (u8)(triple & 0xFF);
    }

    if (written)
        vm_write32((u32)(uintptr_t)written, (u32)pos);

    return CELL_OK;
}
