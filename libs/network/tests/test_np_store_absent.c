/*
 * test_np_store_absent - the store and purchase entry points with no store.
 *
 * On a console these leave the title for the PlayStation Store. This runtime
 * has no store, so both answer an error (Commerce2 SERVER_ERROR, as its other
 * store requests do; NP DRM INTERNAL) and the title keeps running. Called the
 * way the flat HLE adapter calls them, with integer arguments (r3..r5).
 *
 *   cc -std=gnu17 -I include -o test_np_store_absent libs/network/tests/test_np_store_absent.c
 */
#include "../sceNpCommerce2.c"
#include "../sceNpDrm.c"

#include <assert.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
/* sceNpDrm.c's upgrade-license lookup translates guest paths; unused here. */
int cellfs_translate_path(const char* guest, char* host, size_t size) { (void)guest; (void)host; (void)size; return -1; }

typedef int32_t (*flat0_t)(void);
typedef int32_t (*flat3_t)(uint64_t, uint64_t, uint64_t);

int main(void)
{
    static uint8_t mem[0x10000];
    vm_base = mem;
    ppu_vm_size = sizeof mem;
    memcpy(mem + 0x1000, "UP9000-BCUS98110_00-PRODUCT", 28);

    flat3_t browse = (flat3_t)(void*)sceNpCommerce2ExecuteStoreBrowse;
    flat0_t purchase = (flat0_t)(void*)sceNpDrmExecuteGamePurchase;

    assert(sceNpCommerce2Init() == CELL_OK);
    assert(browse(1, 0x1000, 7) == SCE_NP_COMMERCE2_ERROR_SERVER_ERROR);
    assert(purchase() == SCE_NP_DRM_ERROR_INTERNAL);
    assert(memcmp(mem + 0x1000, "UP9000-BCUS98110_00-PRODUCT", 28) == 0);
    printf("test_np_store_absent: OK\n");
    return 0;
}
