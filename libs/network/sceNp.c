/*
 * ps3recomp - sceNp HLE implementation
 *
 * Provides fake PSN identity so games can proceed through NP checks.
 * The username defaults to "PS3Player" but is configurable.
 */

#include "sceNp.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>     /* timespec_get -- sceNpManagerGetNetworkTime */
#include "ps3emu/guest_call.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */
#include "np_psnr.h"
#include "../system/cellSysutil.h"
#include "../filesystem/edat.h"
#include "np_entitlement_policy.h"
#include "ps3emu/error_codes.h"
#include "sceNpDrm.h"   /* SCE_NP_DRM_ERROR_* */
#include <sys/stat.h>
#ifdef _WIN32
#define NP_DRM_STAT _stat64
#define NP_DRM_STAT_T struct __stat64
#define NP_DRM_IS_REG(m) (((m) & _S_IFREG) != 0)
#else
#define NP_DRM_STAT stat
#define NP_DRM_STAT_T struct stat
#define NP_DRM_IS_REG(m) S_ISREG(m)
#endif

/* runtime/syscalls/sys_fs.c: the guest-path translation the title's own file
 * opens use (PS3_HDD0_ROOT, its overlay, the disc layout fallbacks). */
void sys_fs_translate_path(const char* ps3_path, char* host_path, int host_path_size);


/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int  s_np_initialized = 0;
static int  s_score_initialized = 0;
static char s_fake_username[SCE_NP_ONLINEID_MAX_LENGTH + 1] = "PS3Player";

#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_ticket_lock = SRWLOCK_INIT;
#define TICKET_LOCK() AcquireSRWLockExclusive(&s_ticket_lock)
#define TICKET_UNLOCK() ReleaseSRWLockExclusive(&s_ticket_lock)
#else
#include <pthread.h>
static pthread_mutex_t s_ticket_lock = PTHREAD_MUTEX_INITIALIZER;
#define TICKET_LOCK() pthread_mutex_lock(&s_ticket_lock)
#define TICKET_UNLOCK() pthread_mutex_unlock(&s_ticket_lock)
#endif
static SceNpManagerCallback s_npmgr_cb;
static void* s_npmgr_cb_arg;
/* The account payload is at most 16 bytes; a ticket file at most this many. */
#define NP_LOCAL_TICKET_FILE_MAX 4096
static unsigned char s_local_ticket[NP_LOCAL_TICKET_FILE_MAX];
static u32 s_local_ticket_size;
static int s_ticket_pending, s_ticket_delivering;
static int s_status_pending, s_manager_delivering;
static u64 s_np_generation;

int np_is_initialized(void)
{
    TICKET_LOCK(); int initialized = s_np_initialized; TICKET_UNLOCK();
    return initialized;
}

static int np_local_ticket_enabled(void)
{
    const char* flag = getenv("PS3RECOMP_NP_LOCAL_TICKET");
    return flag && strcmp(flag, "1") == 0;
}

/* Strict ASCII identity; reject rather than silently repairing a wrong name. */
static u32 np_local_account(const char* name, char out[16])
{
    u32 n = 0;
    while (n < 17 && name[n]) {
        unsigned char c = (unsigned char)name[n];
        if (n == 16) return 0;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return 0;
        out[n++] = (char)c;
    }
    return n >= 3 ? n : 0;
}

/* PS3RECOMP_NP_TICKET_FILE names a file whose exact bytes are the ticket. It is
 * read at each request, so a launcher can replace it before every sign-in. A
 * missing, unreadable, empty or oversized file fails the request visibly; it
 * never falls back to the account payload. Returns the size, or 0 on failure. */
#define NP_TICKET_CLAIM_SUFFIX ".claimed"
#ifdef _WIN32
/* The wide path (any Unicode characters), or its claimed sibling. */
static int np_ticket_wide_path(wchar_t* out, size_t capacity, int claimed)
{
    DWORD length = GetEnvironmentVariableW(L"PS3RECOMP_NP_TICKET_FILE", out, (DWORD)capacity);
    size_t extra = claimed ? sizeof(NP_TICKET_CLAIM_SUFFIX) - 1 : 0;
    if (!length || length + extra >= capacity) return 0;
    for (size_t i = 0; i < extra; i++) out[length + i] = (wchar_t)NP_TICKET_CLAIM_SUFFIX[i];
    out[length + extra] = 0;
    return 1;
}
#else
static int np_ticket_claimed_path(const char* path, char* out, size_t capacity)
{
    int n = snprintf(out, capacity, "%s" NP_TICKET_CLAIM_SUFFIX, path);
    return n > 0 && (size_t)n < capacity;
}
#endif

static u32 np_read_ticket_file(const char* path, int claimed, unsigned char* out)
{
    if (!*path) {
        fprintf(stderr, "[sceNp] RequestTicket2: PS3RECOMP_NP_TICKET_FILE is set but empty\n");
        return 0;
    }
#ifdef _WIN32
    /* Open by the wide value so a path outside the ANSI code page still works. */
    wchar_t wide[2048];
    FILE* f = NULL;
    if (np_ticket_wide_path(wide, 2048, claimed) && _wfopen_s(&f, wide, L"rb")) f = NULL;
#else
    char claimed_path[4096];
    FILE* f = NULL;
    if (!claimed) f = fopen(path, "rb");
    else if (np_ticket_claimed_path(path, claimed_path, sizeof(claimed_path))) f = fopen(claimed_path, "rb");
#endif
    if (!f) {
        fprintf(stderr, "[sceNp] RequestTicket2: cannot open ticket file %s\n", path);
        return 0;
    }
    /* One byte past the limit distinguishes a full ticket from an oversized one. */
    size_t n = 0, got;
    while (n < NP_LOCAL_TICKET_FILE_MAX &&
           (got = fread(out + n, 1, NP_LOCAL_TICKET_FILE_MAX - n, f)) > 0)
        n += got;
    unsigned char extra;
    int oversized = n == NP_LOCAL_TICKET_FILE_MAX && fread(&extra, 1, 1, f) == 1;
    int failed = ferror(f);
    fclose(f);
    if (failed) {
        fprintf(stderr, "[sceNp] RequestTicket2: cannot read ticket file %s\n", path);
        return 0;
    }
    if (oversized) {
        fprintf(stderr, "[sceNp] RequestTicket2: ticket file %s exceeds %u bytes\n",
                path, (unsigned)NP_LOCAL_TICKET_FILE_MAX);
        return 0;
    }
    if (!n) {
        fprintf(stderr, "[sceNp] RequestTicket2: ticket file %s is empty\n", path);
        return 0;
    }
    return (u32)n;
}

/* PS3RECOMP_NP_TICKET_REFILL=1: every ticket file is used for one request only.
 * The launcher keeps the file filled with a fresh ticket (fetching another once
 * one is taken, and before one expires); the request claims it by renaming it
 * aside, reads it and deletes it, so a ticket is never presented twice and a
 * reconnect always gets a fresh one. While no file is there the request waits
 * for one, up to PS3RECOMP_NP_TICKET_WAIT_MS (default 30000), then fails
 * visibly rather than reuse an old ticket. */
static int np_ticket_refill(void)
{
    const char* flag = getenv("PS3RECOMP_NP_TICKET_REFILL");
    return flag && strcmp(flag, "1") == 0;
}

static unsigned np_ticket_wait_ms(void)
{
    const char* value = getenv("PS3RECOMP_NP_TICKET_WAIT_MS");
    if (!value || !*value) return 30000;
    char* end = NULL;
    unsigned long ms = strtoul(value, &end, 10);
    if (*end || ms > 600000) return 30000;
    return (unsigned)ms;
}

static void np_sleep_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
#endif
}

/* 1: claimed (renamed to the claimed sibling); 0: no file yet; -1: an error. */
static int np_claim_ticket_file(const char* path)
{
#ifdef _WIN32
    wchar_t from[2048], to[2048];
    if (!np_ticket_wide_path(from, 2048, 0) || !np_ticket_wide_path(to, 2048, 1)) return -1;
    if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING)) return 1;
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : -1;
#else
    char to[4096];
    if (!np_ticket_claimed_path(path, to, sizeof(to))) return -1;
    if (rename(path, to) == 0) return 1;
    return errno == ENOENT ? 0 : -1;
#endif
}

static void np_drop_claimed_ticket(const char* path)
{
#ifdef _WIN32
    (void)path;
    wchar_t wide[2048];
    if (np_ticket_wide_path(wide, 2048, 1)) DeleteFileW(wide);
#else
    char claimed[4096];
    if (np_ticket_claimed_path(path, claimed, sizeof(claimed))) remove(claimed);
#endif
}

/* Take the launcher's current ticket, waiting for it to be refilled if needed. */
static u32 np_take_ticket_file(const char* path, unsigned char* out)
{
    if (!*path) return np_read_ticket_file(path, 0, out);   /* reports the empty variable */
    const unsigned wait = np_ticket_wait_ms();
    unsigned waited = 0;
    int said = 0;
    for (;;) {
        int claim = np_claim_ticket_file(path);
        if (claim > 0) {
            u32 size = np_read_ticket_file(path, 1, out);
            np_drop_claimed_ticket(path);
            if (size && said) fprintf(stderr, "[sceNp] RequestTicket2: fresh ticket after %u ms\n", waited);
            return size;
        }
        if (claim < 0) {
            fprintf(stderr, "[sceNp] RequestTicket2: cannot claim ticket file %s\n", path);
            return 0;
        }
        if (waited >= wait) {
            fprintf(stderr, "[sceNp] RequestTicket2: no fresh ticket in %s within %u ms; "
                            "an old ticket is never reused\n", path, wait);
            return 0;
        }
        if (!said) {
            fprintf(stderr, "[sceNp] RequestTicket2: waiting for a fresh ticket in %s\n", path);
            said = 1;
        }
        np_sleep_ms(20); waited += 20;
    }
}

static void np_clear_ticket(void)
{
    s_ticket_pending = 0; s_local_ticket_size = 0;
    memset(s_local_ticket, 0, sizeof(s_local_ticket));
}

static void np_cancel_manager(void)
{
    np_clear_ticket(); s_status_pending = 0;
    s_ticket_delivering = s_manager_delivering = 0;
    ++s_np_generation;
}

static int np_local_ticket_available(void)
{
    if (np_local_ticket_enabled()) return 1;
    TICKET_LOCK(); np_clear_ticket(); TICKET_UNLOCK();
    return 0;
}

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/

void sceNpSetFakeUsername(const char* username)
{
    if (username) {
        strncpy(s_fake_username, GUEST_PTR(username, const char*),
            SCE_NP_ONLINEID_MAX_LENGTH);
        s_fake_username[SCE_NP_ONLINEID_MAX_LENGTH] = '\0';
    }
}

const char* np_fake_username(void)
{
    return s_fake_username;
}

/* Build a fake NP ID from the current username (PS3_NP_ONLINE_ID wins, so
 * two instances on one machine can be two players). */
static void np_build_fake_id(SceNpId* npId)
{
    memset(npId, 0, sizeof(SceNpId));
    strncpy(npId->handle.data, np_psnr_online_id(), SCE_NP_ONLINEID_MAX_LENGTH);
    npId->handle.term = '\0';
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 sceNpInit(u32 poolSize, void* poolPtr)
{
    (void)poolSize;
    (void)poolPtr;

    printf("[sceNp] Init(poolSize=%u, username=\"%s\")\n",
           poolSize, np_psnr_online_id());

    TICKET_LOCK();
    if (s_np_initialized) { TICKET_UNLOCK(); return SCE_NP_ERROR_ALREADY_INITIALIZED; }
    s_np_initialized = 1;
    ++s_np_generation;
    TICKET_UNLOCK();
    return CELL_OK;
}

s32 sceNpTerm(void)
{
    printf("[sceNp] Term()\n");

    TICKET_LOCK();
    if (!s_np_initialized) { TICKET_UNLOCK(); return SCE_NP_ERROR_NOT_INITIALIZED; }
    s_np_initialized = 0;
    s_npmgr_cb = NULL; s_npmgr_cb_arg = NULL;
    np_cancel_manager();
    TICKET_UNLOCK();
    return CELL_OK;
}

s32 sceNpGetNpId(s32 userId, SceNpId* npId)
{
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!npId)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    /* A guest address, like every sibling getter's: writing through it
     * untranslated hit a host address and crashed Simpsons Arcade the first
     * time it asked for its NP ID online. */
    npId = GUEST_PTR(npId, SceNpId*);
    np_build_fake_id(npId);
    printf("[sceNp] GetNpId(user=%d) -> \"%s\"\n", userId, np_psnr_online_id());
    return CELL_OK;
}

s32 sceNpGetOnlineId(s32 userId, SceNpOnlineId* onlineId)
{
    onlineId = GUEST_PTR(onlineId, SceNpOnlineId*);
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!onlineId)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    memset(onlineId, 0, sizeof(SceNpOnlineId));
    strncpy(onlineId->data, np_psnr_online_id(), SCE_NP_ONLINEID_MAX_LENGTH);
    onlineId->term = '\0';

    printf("[sceNp] GetOnlineId(user=%d) -> \"%s\"\n", userId, np_psnr_online_id());
    return CELL_OK;
}

s32 sceNpGetOnlineName(s32 userId, SceNpOnlineName* onlineName)
{
    onlineName = GUEST_PTR(onlineName, SceNpOnlineName*);
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!onlineName)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    memset(onlineName, 0, sizeof(SceNpOnlineName));
    strncpy(onlineName->data, np_psnr_online_id(),
            SCE_NP_ONLINENAME_MAX_LENGTH - 1);

    printf("[sceNp] GetOnlineName(user=%d) -> \"%s\"\n",
           userId, np_psnr_online_id());
    return CELL_OK;
}

s32 sceNpGetUserProfile(s32 userId, SceNpUserInfo* userInfo)
{
    userInfo = GUEST_PTR(userInfo, SceNpUserInfo*);
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!userInfo)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    memset(userInfo, 0, sizeof(SceNpUserInfo));
    np_build_fake_id(&userInfo->npId);
    strncpy(userInfo->onlineName.data, np_psnr_online_id(),
            SCE_NP_ONLINENAME_MAX_LENGTH - 1);
    /* Leave avatar URL empty */

    printf("[sceNp] GetUserProfile(user=%d) -> \"%s\"\n",
           userId, np_psnr_online_id());
    return CELL_OK;
}

s32 sceNpGetAccountRegion(s32 userId, u32* region)
{
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!region)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    /* Region: US (SCEA) = 0x5553 ('US') */
    vm_write32((u32)(uintptr_t)region, (u32)0x5553);

    printf("[sceNp] GetAccountRegion(user=%d) -> US\n", userId);
    return CELL_OK;
}

s32 sceNpGetAccountAge(s32 userId, s32* age)
{
    (void)userId;

    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!age)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    vm_write32((u32)(uintptr_t)age, 25); /* default adult age */
    printf("[sceNp] GetAccountAge(user=%d) -> 25\n", userId);
    return CELL_OK;
}

s32 sceNpGetMyLanguages(SceNpMyLanguages* langs)
{
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;

    if (!langs)
        return SCE_NP_ERROR_INVALID_ARGUMENT;

    u32 langs_ea = (u32)(uintptr_t)langs;
    vm_write32(langs_ea + 0, SCE_NP_LANG_ENGLISH);
    vm_write32(langs_ea + 4, 0);
    vm_write32(langs_ea + 8, 0);

    printf("[sceNp] GetMyLanguages() -> English\n");
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * NP Manager (sign-in state)
 *
 * The toolkit runs with a fake local profile but no live PSN connection. So the
 * manager reports OFFLINE — games gate their online flows on GetStatus and skip
 * them cleanly — while the identity getters still hand back the fake account,
 * matching how NP behaves on a real signed-in-but-disconnected console.
 * Imported by most online-capable titles.
 * -----------------------------------------------------------------------*/

/* No purchased content is provisioned by the local NP implementation unless
 * the explicit grant policy (np_entitlement_policy.h,
 * PS3RECOMP_NP_ENTITLEMENTS) names some. The API returns the number of IDs,
 * so (NULL, 0) is a valid count query. Only IDs the policy names are listed:
 * "*" answers lookups by name but cannot invent IDs to enumerate. */
#define NP_ENTITLEMENT_ID_SIZE 32u
#define NP_ENTITLEMENT_RECORD_SIZE 64u
#define NP_ENTITLEMENT_TYPE_NON_CONSUMABLE 0u

s32 sceNpManagerGetEntitlementIdList(void* entIdList, u32 entIdListNum)
{
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;
    NpEntPolicy policy;
    u32 listed = 0;
    if (np_ent_policy_load(&policy)) {
        const u32 out = (u32)(uintptr_t)entIdList;
        for (unsigned i = 0; i < policy.count; i++) {
            size_t n = strlen(policy.ids[i]);
            if (n > NP_ENTITLEMENT_ID_SIZE) continue;  /* not an entitlement ID */
            if (out) {
                if (listed >= entIdListNum) break;
                char id[NP_ENTITLEMENT_ID_SIZE] = {0};
                memcpy(id, policy.ids[i], n);
                vm_memcpy_to(out + listed * NP_ENTITLEMENT_ID_SIZE, id, sizeof id);
            }
            listed++;
        }
    }
    printf("[sceNp] GetEntitlementIdList -> %u (%s)\n", (unsigned)listed,
           listed ? "granted by " NP_ENT_POLICY_ENV : "no purchased content");
    return (s32)listed;
}

/* The same truth as the list above. Without a grant, a lookup by ID finds
 * nothing and leaves the guest's entitlement record untouched. A granted ID
 * is reported as a non-consumable entitlement with no expiry and nothing left
 * to consume, so a grant never starts a title's consumption flow. */
s32 sceNpManagerGetEntitlementById(const char* entId, void* ent)
{
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;
    if (!entId || !ent)
        return SCE_NP_ERROR_INVALID_ARGUMENT;
    char id[NP_ENTITLEMENT_ID_SIZE + 1] = {0};
    vm_memcpy_from(id, (u32)(uintptr_t)entId, NP_ENTITLEMENT_ID_SIZE);
    if (!np_ent_policy_grants(id)) {
        printf("[sceNp] GetEntitlementById -> ID_NOT_FOUND (no purchased content)\n");
        return SCE_NP_ERROR_ID_NOT_FOUND;
    }
    /* SceNpEntitlement: id[32], createdDate, expireDate (0: none), type,
     * remainingCount, consumedCount, padding. */
    unsigned char record[NP_ENTITLEMENT_RECORD_SIZE] = {0};
    memcpy(record, id, strlen(id));
    const u32 out = (u32)(uintptr_t)ent;
    vm_memcpy_to(out, record, sizeof record);
    vm_write32(out + 48, NP_ENTITLEMENT_TYPE_NON_CONSUMABLE);
    vm_write32(out + 52, 0);
    vm_write32(out + 56, 0);
    printf("[sceNp] GetEntitlementById(%s) -> owned (granted by " NP_ENT_POLICY_ENV ")\n", id);
    return CELL_OK;
}

s32 sceNpManagerGetStatus(s32* status)
{
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;
    if (!status)
        return SCE_NP_ERROR_INVALID_ARGUMENT;
    /* `status` is a GUEST address -- the HLE ABI adapter passes pointer
     * parameters straight through as guest values, so dereferencing one
     * writes to whatever host address shares that number. Same trap as
     * cellGcmSys had. Tokyo Jungle calls this during its online init. */
    /* Signed in when there is a psnr server to be signed in to. */
    int local = np_local_ticket_available();
    s32 st = (np_psnr_enabled() || local) ? SCE_NP_MANAGER_STATUS_ONLINE : SCE_NP_MANAGER_STATUS_OFFLINE;
    vm_write32((uint32_t)(uintptr_t)status, (uint32_t)st);
    { static s32 last = -2;
      if (st != last) printf("[sceNp] ManagerGetStatus() -> %s\n", st < 0 ? "OFFLINE" : "ONLINE");
      last = st; }
    return CELL_OK;
}

s32 sceNpManagerRegisterCallback(SceNpManagerCallback callback, void* arg)
{
    TICKET_LOCK();
    if (!s_np_initialized) { TICKET_UNLOCK(); return SCE_NP_ERROR_NOT_INITIALIZED; }
    np_cancel_manager();
    s_npmgr_cb     = callback;
    s_npmgr_cb_arg = arg;
    s_status_pending = callback && (np_psnr_enabled() || np_local_ticket_enabled());
    TICKET_UNLOCK();
    printf("[sceNp] ManagerRegisterCallback()\n");
    /* Sign-in and ticket notifications share a cancellable registration. */
    return CELL_OK;
}

s32 sceNpManagerUnregisterCallback(void)
{
    TICKET_LOCK();
    s_npmgr_cb     = NULL;
    s_npmgr_cb_arg = NULL;
    np_cancel_manager();
    TICKET_UNLOCK();
    return CELL_OK;
}

s32 sceNpManagerRequestTicket2(const SceNpId* npId, const SceNpTicketVersion* version,
    const char* serviceId, const void* cookie, u32 cookieSize,
    const char* entitlementId, u32 consumedCount)
{
    TICKET_LOCK();
    if (!s_np_initialized) { TICKET_UNLOCK(); return SCE_NP_ERROR_NOT_INITIALIZED; }
    u64 generation = s_np_generation;
    TICKET_UNLOCK();
    if (!npId || !serviceId || cookieSize > 1024 || (cookieSize && !cookie))
        return SCE_NP_AUTH_EINVALID_ARGUMENT;
    if (!np_local_ticket_available()) return SCE_NP_ERROR_OFFLINE;
    /* No cookie/entitlement authority exists in this local provider. */
    if (cookieSize || entitlementId || consumedCount) return (s32)CELL_ENOSYS;
    if (version && (vm_read16((u32)(uintptr_t)version) != 2 ||
                   vm_read16((u32)(uintptr_t)version + 2) != 1))
        return SCE_NP_AUTH_EINVALID_ARGUMENT;
    if (!vm_read8((u32)(uintptr_t)serviceId)) return SCE_NP_AUTH_EINVALID_ARGUMENT;
    const SceNpId* id = GUEST_PTR(npId, const SceNpId*);
    char requested[16], configured[16];
    if (id->handle.term) return SCE_NP_AUTH_EINVALID_ARGUMENT;
    u32 size = np_local_account(id->handle.data, requested);
    u32 configured_size = np_local_account(np_psnr_online_id(), configured);
    if (!size || !configured_size) return SCE_NP_AUTH_EINVALID_ARGUMENT;
    if (size != configured_size || memcmp(requested, configured, size))
        return SCE_NP_ERROR_DIFFERENT_USER;
    /* The file is read outside the lock; only a complete read is published. */
    unsigned char file_ticket[NP_LOCAL_TICKET_FILE_MAX];
    const char* file = getenv("PS3RECOMP_NP_TICKET_FILE");
    const unsigned char* payload = (const unsigned char*)requested;
    if (file) {
        size = np_ticket_refill() ? np_take_ticket_file(file, file_ticket)
                                  : np_read_ticket_file(file, 0, file_ticket);
        if (!size) {
            /* Never leave an earlier sign-in's ticket for GetTicket to return. */
            TICKET_LOCK();
            if (!s_ticket_pending && !s_ticket_delivering) np_clear_ticket();
            TICKET_UNLOCK();
            return (s32)SCE_NP_ERROR_INTERNAL;
        }
        payload = file_ticket;
    }
    TICKET_LOCK();
    if (!s_np_initialized || generation != s_np_generation) {
        TICKET_UNLOCK(); return SCE_NP_ERROR_NOT_INITIALIZED;
    }
    if (!s_npmgr_cb) { TICKET_UNLOCK(); return SCE_NP_ERROR_INVALID_STATE; }
    if (s_ticket_pending || s_ticket_delivering) { TICKET_UNLOCK(); return SCE_NP_AUTH_EBUSY; }
    memcpy(s_local_ticket, payload, size); s_local_ticket_size = size;
    s_ticket_pending = 1;
    TICKET_UNLOCK();
    printf("[sceNp] RequestTicket2: local %s pending (%u bytes, not PSN)\n",
           file ? "ticket file" : "account payload", size);
    return CELL_OK;
}

/* Delivered only on the game's normal sysutil polling thread. Keep the request
 * busy during guest execution and retain it if no guest dispatcher exists. */
void ps3_np_ticket_tick(void)
{
    TICKET_LOCK();
    ps3_guest_caller_fn caller = g_ps3_guest_caller;
    if (!np_local_ticket_enabled()) {
        np_clear_ticket();
        if (!np_psnr_enabled()) s_status_pending = 0;
    }
    if (!s_np_initialized || (!s_status_pending && !s_ticket_pending) || s_manager_delivering || !s_npmgr_cb || !caller) {
        TICKET_UNLOCK(); return;
    }
    u32 opd = (u32)(uintptr_t)s_npmgr_cb, arg = (u32)(uintptr_t)s_npmgr_cb_arg;
    u64 generation = s_np_generation;
    u32 event = s_status_pending ? SCE_NP_MANAGER_STATUS_ONLINE : SCE_NP_MANAGER_EVENT_GOT_TICKET;
    u32 result = s_status_pending ? 0 : s_local_ticket_size;
    if (s_status_pending) s_status_pending = 0;
    else { s_ticket_pending = 0; s_ticket_delivering = 1; }
    s_manager_delivering = 1;
    TICKET_UNLOCK();
    caller(opd, event, result, arg, 0, 0, 0, 0, 0);
    TICKET_LOCK();
    if (generation == s_np_generation) s_ticket_delivering = s_manager_delivering = 0;
    TICKET_UNLOCK();
}

s32 sceNpManagerGetTicket(void* buffer, u32* bufferSize)
{
    if (!np_is_initialized()) return SCE_NP_ERROR_NOT_INITIALIZED;
    if (!bufferSize) return SCE_NP_ERROR_INVALID_ARGUMENT;
    if (!np_local_ticket_available()) return SCE_NP_ERROR_OFFLINE;
    TICKET_LOCK();
    if (!s_np_initialized) { TICKET_UNLOCK(); return SCE_NP_ERROR_NOT_INITIALIZED; }
    if (!s_local_ticket_size || s_ticket_pending) { TICKET_UNLOCK(); return SCE_NP_ERROR_INVALID_STATE; }
    u32 size_ea = (u32)(uintptr_t)bufferSize, size = s_local_ticket_size;
    if (buffer && vm_read32(size_ea) < size) {
        vm_write32(size_ea, size); TICKET_UNLOCK(); return SCE_NP_ERROR_INSUFFICIENT_BUFFER;
    }
    if (buffer) vm_memcpy_to((u32)(uintptr_t)buffer, s_local_ticket, size);
    vm_write32(size_ea, size);
    TICKET_UNLOCK();
    printf("[sceNp] GetTicket: local ticket (%u bytes, not PSN)\n", size);
    return CELL_OK;
}

/* Identity getters: reuse the fake-profile implementations (offline-with-account). */
s32 sceNpManagerGetNpId(SceNpId* npId)               { return sceNpGetNpId(0, npId); }
s32 sceNpManagerGetOnlineId(SceNpOnlineId* onlineId) { return sceNpGetOnlineId(0, onlineId); }
s32 sceNpManagerGetOnlineName(SceNpOnlineName* name) { return sceNpGetOnlineName(0, name); }
s32 sceNpManagerGetAccountAge(s32* age)              { return sceNpGetAccountAge(0, age); }

/* Parental controls: an unrestricted adult account. Unimplemented, these
 * returned OK without writing, and the title read whatever was in its stack. */
s32 sceNpManagerGetContentRatingFlag(s32* isRestricted, s32* age)
{
    if (!np_is_initialized()) return SCE_NP_ERROR_NOT_INITIALIZED;
    if (isRestricted) vm_write32((u32)(uintptr_t)isRestricted, 0);
    if (age) vm_write32((u32)(uintptr_t)age, 25);
    return CELL_OK;
}

s32 sceNpManagerGetChatRestrictionFlag(s32* isRestricted)
{
    if (!np_is_initialized()) return SCE_NP_ERROR_NOT_INITIALIZED;
    if (isRestricted) vm_write32((u32)(uintptr_t)isRestricted, 0);
    return CELL_OK;
}

/* Signed-in account details a linked (ticket) title asks for next; see
 * docs/cell-game-update.md, "Other imports on a linked account's online path". */
s32 sceNpManagerGetMyLanguages(SceNpMyLanguages* langs) { return sceNpGetMyLanguages(langs); }

s32 sceNpManagerGetAccountRegion(void* countryCode, s32* language)
{
    if (!np_is_initialized()) return SCE_NP_ERROR_NOT_INITIALIZED;
    if (!countryCode && !language) return SCE_NP_ERROR_INVALID_ARGUMENT;
    if (countryCode) {
        u32 ea = (u32)(uintptr_t)countryCode;
        vm_write8(ea + 0, 'u'); vm_write8(ea + 1, 's');
        vm_write8(ea + 2, 0);   vm_write8(ea + 3, 0);
    }
    if (language) vm_write32((u32)(uintptr_t)language, SCE_NP_LANG_ENGLISH);
    printf("[sceNp] ManagerGetAccountRegion() -> us, English\n");
    return CELL_OK;
}

/* Microseconds from 0001-01-01 to 1970-01-01. */
#define NP_RTC_UNIX_EPOCH_US 62135596800000000ull

s32 sceNpManagerGetNetworkTime(void* tick)
{
    if (!np_is_initialized()) return SCE_NP_ERROR_NOT_INITIALIZED;
    if (!tick) return SCE_NP_ERROR_INVALID_ARGUMENT;
    if (!np_psnr_enabled() && !np_local_ticket_available()) {   /* as GetStatus */
        printf("[sceNp] ManagerGetNetworkTime() -> OFFLINE\n");
        return SCE_NP_ERROR_OFFLINE;
    }
    struct timespec now;
    timespec_get(&now, TIME_UTC);
    u64 us = (u64)now.tv_sec * 1000000ull + (u64)now.tv_nsec / 1000ull;
    vm_write64((u32)(uintptr_t)tick, NP_RTC_UNIX_EPOCH_US + us);
    printf("[sceNp] ManagerGetNetworkTime() -> host UTC\n");
    return CELL_OK;
}

/* Score setup is local even while the NP manager is offline. Games may
 * initialize it before starting the worker that decides whether to use PSN. */
s32 sceNpScoreInit(void)
{
    if (s_score_initialized)
        return SCE_NP_COMMUNITY_ERROR_ALREADY_INITIALIZED;
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;
    s_score_initialized = 1;
    return CELL_OK;
}

s32 sceNpScoreTerm(void)
{
    if (!s_score_initialized)
        return SCE_NP_COMMUNITY_ERROR_NOT_INITIALIZED;
    if (!np_is_initialized())
        return SCE_NP_ERROR_NOT_INITIALIZED;
    s_score_initialized = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * NPDRM
 *
 * On hardware sceNpDrmIsAvailable[2](klicensee, path) checks the licence for an
 * NPDRM file and leaves the klicensee with the kernel, so later cellFsOpen calls
 * on EDATs return plaintext. Free (license type 3) and disc-bound game data use a
 * title-specific klicensee that only the game knows; record it for the EDAT
 * reader (libs/filesystem/edat.c), which verifies it against each file's
 * dev_hash before using it. The two calls differ only in licence-check details
 * that do not apply here.
 *
 * The answer is for the file the title names. A path that resolves to no
 * ordinary file answers CELL_ENOENT, as the title's own open of it would, and
 * records no klicensee. Titles use this to decide what content is installed: a
 * licence-only EDAT for each add-on pack that is present only when the pack is
 * (docs/np-entitlement-grants.md). A present file is available; its licence is
 * not verified, so an installed pack needs no console licence (RIF/RAP).
 * -----------------------------------------------------------------------*/

/* A miss is looked up again a few times before it is final: Windows stat()
 * can transiently fail for a file that exists (see sys_fs_translate_path). */
static int np_drm_file_present(const char* path, char* host_path, size_t host_size)
{
    sys_fs_translate_path(path, host_path, (int)host_size);
    for (int attempt = 0; attempt < 3; attempt++) {
        NP_DRM_STAT_T st;
        if (NP_DRM_STAT(host_path, &st) == 0) return NP_DRM_IS_REG(st.st_mode);
        if (errno != ENOENT && errno != ENOTDIR) break;
#ifdef _WIN32
        Sleep(5);
#else
        { struct timespec delay = { 0, 5 * 1000 * 1000 }; nanosleep(&delay, NULL); }
#endif
    }
    return 0;
}

static s32 np_drm_is_available(const u8* k_licensee, const char* drm_path)
{
    const u8* k = GUEST_PTR(k_licensee, const u8*);
    const char* path = GUEST_PTR(drm_path, const char*);
    if (!path || !*path) {
        fprintf(stderr, "[sceNp] DRM availability check: (no path) -> INVALID_PARAM\n");
        return SCE_NP_DRM_ERROR_INVALID_PARAM;
    }
    char host_path[1024];
    if (!np_drm_file_present(path, host_path, sizeof host_path)) {
        fprintf(stderr, "[sceNp] DRM availability check: %s -> not installed (CELL_ENOENT, %s)\n",
                path, host_path);
        return (s32)CELL_ENOENT;
    }
    /* A NULL klicensee is legal for content that needs none; nothing to record. */
    if (k) edat_add_klicensee(k);
    fprintf(stderr, "[sceNp] DRM availability check: %s -> available\n", path);
    return CELL_OK;
}

s32 sceNpDrmIsAvailable(const u8* k_licensee, const char* drm_path)
{
    return np_drm_is_available(k_licensee, drm_path);
}

s32 sceNpDrmIsAvailable2(const u8* k_licensee, const char* drm_path)
{
    return np_drm_is_available(k_licensee, drm_path);
}
