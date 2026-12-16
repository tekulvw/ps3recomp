/*
 * test_np_entitlement - entitlement lookups, with and without a grant policy.
 *
 * By default the local NP holds no purchased content: the ID list is empty,
 * and a lookup by ID answers ID_NOT_FOUND without writing the title's
 * entitlement record. PS3RECOMP_NP_ENTITLEMENTS grants named IDs (listed and
 * answered) or "*" (answered by name, never listed), as non-consumable records
 * with nothing to consume; a malformed policy grants nothing. Both refuse
 * before sceNpInit. Called the way the flat HLE adapter calls it, with guest
 * addresses in r3/r4.
 *
 *   cc -std=gnu17 -I include -o test_np_entitlement libs/network/tests/test_np_entitlement.c
 */
#include "../sceNp.c"

#include <assert.h>
#include <stdlib.h>

ps3_guest_caller_fn g_ps3_guest_caller;
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
int np_psnr_enabled(void) { return 0; }
const char* np_psnr_online_id(void) { return "PS3Player"; }
s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8]) { (void)opd; (void)args; return 0; }
void edat_add_klicensee(const uint8_t klic[16]) { (void)klic; }
void sys_fs_translate_path(const char* p, char* h, int n) { if (n > 0) { (void)p; h[0] = 0; } }   /* sceNpDrmIsAvailable */
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }

typedef int32_t (*flat2_t)(uint64_t, uint64_t);

#define ENT_ID 0x1000u
#define ENT    0x2000u
#define LIST   0x3000u

static uint32_t be32(uint32_t ea)
{
    return (uint32_t)vm_base[ea] << 24 | (uint32_t)vm_base[ea + 1] << 16 |
           (uint32_t)vm_base[ea + 2] << 8 | vm_base[ea + 3];
}

static void policy(const char* value)
{
    if (value) assert(setenv("PS3RECOMP_NP_ENTITLEMENTS", value, 1) == 0);
    else assert(unsetenv("PS3RECOMP_NP_ENTITLEMENTS") == 0);
}

static void assert_untouched(void)
{
    for (int i = 0; i < 64; i++) assert(vm_base[ENT + i] == 0xCD);
}

static void assert_owned(const char* id)
{
    size_t n = strlen(id);
    assert(memcmp(vm_base + ENT, id, n) == 0);
    for (size_t i = n; i < 48; i++) assert(vm_base[ENT + i] == 0);  /* id pad, no dates */
    assert(be32(ENT + 48) == 0);  /* non-consumable */
    assert(be32(ENT + 52) == 0);  /* nothing remaining to consume */
    assert(be32(ENT + 56) == 0);
    assert(be32(ENT + 60) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = calloc(1, 65536);
    if (!vm_base) return 2;
    ppu_vm_size = 65536;
    memcpy(vm_base + ENT_ID, "MAGPREMIUM000001", 17);
    memset(vm_base + ENT, 0xCD, 64);

    flat2_t by_id = (flat2_t)(void*)sceNpManagerGetEntitlementById;
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_NOT_INITIALIZED);

    assert(sceNpInit(131072, (void*)(uintptr_t)0x4000) == CELL_OK);
    assert(sceNpManagerGetEntitlementIdList(NULL, 0) == 0);
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_ID_NOT_FOUND);
    for (int i = 0; i < 64; i++) assert(vm_base[ENT + i] == 0xCD);
    assert(by_id(0, ENT) == (int32_t)SCE_NP_ERROR_INVALID_ARGUMENT);
    assert(by_id(ENT_ID, 0) == (int32_t)SCE_NP_ERROR_INVALID_ARGUMENT);

    flat2_t list = (flat2_t)(void*)sceNpManagerGetEntitlementIdList;
    /* A wildcard answers by name but cannot be enumerated. */
    policy("*");
    assert(list(0, 0) == 0);
    assert(by_id(ENT_ID, ENT) == CELL_OK);
    assert_owned("MAGPREMIUM000001");
    /* A full 32-byte ID with no terminator in guest memory. */
    memset(vm_base + ENT, 0xCD, 64);
    memset(vm_base + ENT_ID, 'Z', 32); vm_base[ENT_ID + 32] = 'Q';
    assert(by_id(ENT_ID, ENT) == CELL_OK);
    assert(memcmp(vm_base + ENT, "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ", 32) == 0);
    memcpy(vm_base + ENT_ID, "MAGPREMIUM000001", 17);

    /* Named IDs: listed in order (IDs longer than 32 bytes are licenses only,
     * never listed), clipped to the guest's buffer, and answered by name. */
    policy("MAGPREMIUM000001,UP0000-TEST00000_00-SYNTHETIC0000000,MAGGEAR2");
    assert(list(0, 0) == 2);
    memset(vm_base + LIST, 0xEE, 3 * 32);
    assert(list(LIST, 1) == 1);
    assert(memcmp(vm_base + LIST, "MAGPREMIUM000001", 16) == 0);
    for (int i = 16; i < 32; i++) assert(vm_base[LIST + i] == 0);
    assert(vm_base[LIST + 32] == 0xEE);
    assert(list(LIST, 3) == 2);
    assert(memcmp(vm_base + LIST + 32, "MAGGEAR2", 9) == 0);
    assert(vm_base[LIST + 64] == 0xEE);
    memset(vm_base + ENT, 0xCD, 64);
    assert(by_id(ENT_ID, ENT) == CELL_OK);
    assert_owned("MAGPREMIUM000001");
    memset(vm_base + ENT, 0xCD, 64);
    memcpy(vm_base + ENT_ID, "MAGPREMIUM000002", 17);
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_ID_NOT_FOUND);
    assert_untouched();

    /* A malformed policy grants nothing, and neither does an empty one. */
    memcpy(vm_base + ENT_ID, "MAGPREMIUM000001", 17);
    const char* refused[] = { "MAGPREMIUM000001,", ",*", "*,MAG PREMIUM", "MAG/1",
                              "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "" };
    for (unsigned i = 0; i < sizeof refused / sizeof *refused; i++) {
        policy(refused[i]);
        assert(list(0, 0) == 0);
        assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_ID_NOT_FOUND);
        assert_untouched();
    }
    policy(NULL);
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_ID_NOT_FOUND);

    policy("*");
    assert(sceNpTerm() == CELL_OK);
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_NOT_INITIALIZED);
    assert(list(0, 0) == (int32_t)SCE_NP_ERROR_NOT_INITIALIZED);
    printf("test_np_entitlement: OK\n");
    return 0;
}
