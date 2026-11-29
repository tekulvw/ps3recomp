/*
 * test_np_entitlement - entitlement lookups when none is held.
 *
 * The local NP holds no purchased content: the ID list is empty, and a lookup
 * by ID answers ID_NOT_FOUND without writing the title's entitlement record.
 * Both refuse before sceNpInit. Called the way the flat HLE adapter calls it,
 * with guest addresses in r3/r4.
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
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }

typedef int32_t (*flat2_t)(uint64_t, uint64_t);

#define ENT_ID 0x1000u
#define ENT    0x2000u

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
    assert(sceNpTerm() == CELL_OK);
    assert(by_id(ENT_ID, ENT) == (int32_t)SCE_NP_ERROR_NOT_INITIALIZED);
    printf("test_np_entitlement: OK\n");
    return 0;
}
