/* Source capability for an explicit, single-route local HTTP diagnostic. */
#ifndef PS3_CELL_HTTP_LOCAL_POLICY_H
#define PS3_CELL_HTTP_LOCAL_POLICY_H
#define PS3RECOMP_HTTP_LOCAL_POLICY_VERSION 1u
#define PS3RECOMP_HTTP_LOCAL_MODE_ENV "PS3RECOMP_HTTP_LOCAL_ONLY"
#define PS3RECOMP_HTTP_LOCAL_METHOD_ENV "PS3RECOMP_HTTP_LOCAL_METHOD"
#define PS3RECOMP_HTTP_LOCAL_HOST_ENV "PS3RECOMP_HTTP_LOCAL_HOST"
#define PS3RECOMP_HTTP_LOCAL_PORT_ENV "PS3RECOMP_HTTP_LOCAL_PORT"
#define PS3RECOMP_HTTP_LOCAL_PATH_ENV "PS3RECOMP_HTTP_LOCAL_PATH"
/* Unset/exact0 is legacy OFF; exact1 selects policy. Any other explicit
 * value (including empty) restricts logs and stops85 before network.
 * Console ParseUri rejects a raw fragment before descriptor normalization in
 * selected local mode; legacy/capture parsing is preserved. Semantic source
 * qualification includes cellHttp.c, this header and cellHttpUtil.c.
 * Capture-only1 always takes priority. Tuple must be GET, canonical
 * RFC1918/127 IPv4, decimal port1..65535, printable slash path without query,
 * fragment, whitespace/control or backslash. Explicit http URI, no credentials,
 * no truncation and no request body/content length are required. Custom headers
 * must fit the existing request buffer, have no CRLF/control injection, and not
 * contradict Host/zero-body framing; otherwise the request stops before network.
 * Each send is rechecked, then existing real transport uses numeric-only IPv4 resolution.
 * Nonmatch/malformed stops85 before any network; no URI/Host rewrite, fake
 * response or redirect following. Default legacy HTTP behavior is unchanged. */
#endif
