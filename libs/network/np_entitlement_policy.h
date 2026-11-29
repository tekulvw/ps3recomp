/* Explicit grant policy for NP entitlements and upgrade licenses.
 *
 * Off by default: with PS3RECOMP_NP_ENTITLEMENTS unset or empty, nothing is
 * granted and every caller keeps its "no purchased content" answer.
 *
 * PS3RECOMP_NP_ENTITLEMENTS is a comma-separated list of tokens. A token is
 * either "*" or an ID of 1..47 characters from [A-Za-z0-9_-]. "*" grants any
 * ID that is asked about by name. A named ID is also granted, and if it fits a
 * 32-byte entitlement ID it is also listed when a title enumerates its
 * entitlements. "*" cannot be enumerated: no ID is invented. If any token is
 * malformed, the whole policy is refused, nothing is granted and a message says
 * so.
 *
 * This decides license answers only. It never makes a file exist: DRM
 * availability of real files, store and purchase flows are not affected.
 * The value is read on every call; it is a startup setting, not a live toggle.
 */
#ifndef PS3RECOMP_NP_ENTITLEMENT_POLICY_H
#define PS3RECOMP_NP_ENTITLEMENT_POLICY_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NP_ENT_POLICY_ENV "PS3RECOMP_NP_ENTITLEMENTS"
#define NP_ENT_POLICY_ID_MAX 47      /* longest content ID plus room */
#define NP_ENT_POLICY_LISTED_MAX 32  /* SceNpEntitlementId is 32 bytes */
#define NP_ENT_POLICY_TOKENS_MAX 64

typedef struct NpEntPolicy {
    int wildcard;
    unsigned count;
    char ids[NP_ENT_POLICY_TOKENS_MAX][NP_ENT_POLICY_ID_MAX + 1];
} NpEntPolicy;

static int np_ent_policy_id_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

/* Parses `text` into `out`. Returns 1 when the policy grants something, 0 when it
 * is off or refused. A refused policy prints one message to stderr per parse. */
static int np_ent_policy_parse(const char* text, NpEntPolicy* out)
{
    memset(out, 0, sizeof *out);
    if (!text || !*text) return 0;
    const char* p = text;
    for (unsigned token = 1;; token++) {
        const char* end = strchr(p, ',');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        int ok = n > 0 && n <= NP_ENT_POLICY_ID_MAX && token <= NP_ENT_POLICY_TOKENS_MAX;
        if (ok && n == 1 && *p == '*') {
            out->wildcard = 1;
        } else {
            for (size_t i = 0; ok && i < n; i++) ok = np_ent_policy_id_char(p[i]);
            if (ok) { memcpy(out->ids[out->count], p, n); out->ids[out->count][n] = 0; out->count++; }
        }
        if (!ok) {
            fprintf(stderr, "[sceNp] %s refused: token %u is not \"*\" or an ID of 1..%d "
                    "characters [A-Za-z0-9_-] (at most %d tokens); granting nothing\n",
                    NP_ENT_POLICY_ENV, token,
                    NP_ENT_POLICY_ID_MAX, NP_ENT_POLICY_TOKENS_MAX);
            memset(out, 0, sizeof *out);
            return 0;
        }
        if (!end) break;
        p = end + 1;
    }
    return out->wildcard || out->count;
}

static int np_ent_policy_load(NpEntPolicy* out)
{
    return np_ent_policy_parse(getenv(NP_ENT_POLICY_ENV), out);
}

/* 1 when `id` (NUL-terminated host string) is granted by the current policy. */
static int np_ent_policy_grants(const char* id)
{
    NpEntPolicy policy;
    if (!id || !*id || !np_ent_policy_load(&policy)) return 0;
    if (policy.wildcard) return 1;
    for (unsigned i = 0; i < policy.count; i++)
        if (strcmp(policy.ids[i], id) == 0) return 1;
    return 0;
}

#endif
