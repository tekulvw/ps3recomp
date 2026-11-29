/*
 * test_gem_no_device - the cellGem imports a Move title makes with no Move connected.
 *
 * MAG 2.12's Training load asks cellGemGetTrackerHue; with it unregistered the
 * strict runtime halted on the import. Each call is made the way the flat HLE
 * adapter makes it, through a function pointer taking integer arguments
 * (r3..r6), with guest addresses in the pointer slots. Per-controller queries
 * report NOT_CONNECTED and write nothing; settings are accepted; everything
 * refuses before cellGemInit.
 *
 *   cc -std=gnu17 -I include -o test_gem_no_device libs/hardware/tests/test_gem_no_device.c
 */
#include "../cellGem.c"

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

typedef int32_t (*flat1_t)(uint64_t);
typedef int32_t (*flat2_t)(uint64_t, uint64_t);
typedef int32_t (*flat4_t)(uint64_t, uint64_t, uint64_t, uint64_t);

#define ATTR   0x1000u   /* CellGemAttribute: version, maxConnect, ... */
#define HUE    0x2000u   /* the title's hue variable */
#define STATE  0x3000u   /* the title's inertial state buffer */

static int untouched(uint32_t ea, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (vm_base[ea + i] != 0xCD) return 0;
    return 1;
}

int main(void)
{
    static uint8_t mem[0x10000];
    vm_base = mem;
    ppu_vm_size = sizeof mem;
    memset(mem + HUE, 0xCD, 4);
    memset(mem + STATE, 0xCD, 128);

    flat2_t tracker_hue = (flat2_t)(void*)cellGemGetTrackerHue;
    flat4_t inertial = (flat4_t)(void*)cellGemGetInertialState;
    flat1_t invalidate = (flat1_t)(void*)cellGemInvalidateCalibration;
    flat2_t rumble = (flat2_t)(void*)cellGemSetRumble;
    flat2_t filter = (flat2_t)(void*)cellGemFilterState;
    flat1_t prepare = (flat1_t)(void*)cellGemPrepareCamera;   /* the float quality arrives in f1, unused */

    /* Before cellGemInit every call refuses. */
    assert(tracker_hue(0, HUE) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    assert(inertial(0, 0, 0, STATE) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    assert(invalidate(0) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    assert(rumble(0, 0x80) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    assert(filter(0, 1) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    assert(prepare(500) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);

    vm_write32(ATTR, 2);      /* version */
    vm_write32(ATTR + 4, 1);  /* maxConnect */
    assert(cellGemInit((const CellGemAttribute*)(uintptr_t)ATTR) == CELL_OK);

    /* No Move is connected: the per-controller queries say so and write nothing. */
    assert(tracker_hue(0, HUE) == (int32_t)CELL_GEM_ERROR_NOT_CONNECTED);
    assert(untouched(HUE, 4));
    assert(tracker_hue(0, 0) == (int32_t)CELL_GEM_ERROR_INVALID_ARGUMENT);
    assert(inertial(0, 0, 0, STATE) == (int32_t)CELL_GEM_ERROR_NOT_CONNECTED);
    assert(untouched(STATE, 128));
    assert(inertial(0, 0, 0, 0) == (int32_t)CELL_GEM_ERROR_INVALID_ARGUMENT);
    assert(invalidate(0) == (int32_t)CELL_GEM_ERROR_NOT_CONNECTED);
    assert(rumble(0, 0x80) == (int32_t)CELL_GEM_ERROR_NOT_CONNECTED);

    /* Tracking settings and camera preparation are accepted, as Reset and
     * EnableMagnetometer are. */
    assert(filter(0, 1) == CELL_OK);
    assert(prepare(500) == CELL_OK);

    assert(cellGemEnd() == CELL_OK);
    assert(tracker_hue(0, HUE) == (int32_t)CELL_GEM_ERROR_NOT_INITIALIZED);
    printf("test_gem_no_device: OK\n");
    return 0;
}
