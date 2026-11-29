/*
 * test_rudp_library - library-wide RUDP calls with no RUDP transport.
 *
 * Init, the event handler and the internal I/O thread keep their state for
 * one initialization; CreateContext is refused with the guest ABI's three
 * arguments before any guest write, and everything refuses before Init.
 * Called the way the flat HLE adapter calls it, with guest values in r3..r5.
 *
 *   cc -std=gnu17 -I include -o test_rudp_library libs/network/tests/test_rudp_library.c
 */
#include "../cellRudp.c"

#include <assert.h>
#include <stdlib.h>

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

typedef int32_t (*flat1_t)(uint64_t);
typedef int32_t (*flat2_t)(uint64_t, uint64_t);
typedef int32_t (*flat3_t)(uint64_t, uint64_t, uint64_t);

#define ALLOCATOR 0x1000u
#define HANDLER   0x2000u
#define ARG       0x3000u
#define OPTION    0x4000u

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = calloc(1, 65536);
    if (!vm_base) return 2;
    ppu_vm_size = 65536;
    memset(vm_base, 0xCD, 65536);

    flat1_t init = (flat1_t)(void*)cellRudpInit;
    flat2_t set_handler = (flat2_t)(void*)cellRudpSetEventHandler;
    flat2_t enable_io = (flat2_t)(void*)cellRudpEnableInternalIOThread;
    flat3_t create = (flat3_t)(void*)cellRudpCreateContext;

    /* Before Init every library call refuses. */
    assert(set_handler(HANDLER, ARG) == (int32_t)CELL_RUDP_ERROR_NOT_INITIALIZED);
    assert(enable_io(0x8000, 1001) == (int32_t)CELL_RUDP_ERROR_NOT_INITIALIZED);
    assert(create(HANDLER, ARG, OPTION) == (int32_t)CELL_RUDP_ERROR_NOT_INITIALIZED);
    assert(cellRudpEnd() == (s32)CELL_RUDP_ERROR_NOT_INITIALIZED);

    /* The engine's order: Init(allocator), SetEventHandler, EnableInternalIOThread. */
    assert(init(ALLOCATOR) == CELL_OK);
    assert(init(ALLOCATOR) == (int32_t)CELL_RUDP_ERROR_ALREADY_INITIALIZED);
    assert(set_handler(HANDLER, ARG) == CELL_OK);
    assert(s_event_handler == HANDLER && s_event_arg == ARG);
    assert(set_handler(HANDLER + 8, 0) == CELL_OK);  /* replaced, NULL arg allowed */
    assert(s_event_handler == HANDLER + 8 && s_event_arg == 0);
    assert(enable_io(0x8000, 1001) == CELL_OK);
    assert(s_io_thread_enabled && s_io_stack_size == 0x8000 && s_io_priority == 1001);
    assert(enable_io(0x4000, 500) == (int32_t)CELL_RUDP_ERROR_ALREADY_INITIALIZED);
    assert(s_io_stack_size == 0x8000 && s_io_priority == 1001);

    /* No transport: a context is refused and no guest memory is written. */
    assert(create(HANDLER, ARG, OPTION) == (int32_t)CELL_RUDP_ERROR_NO_TRANSPORT);
    for (unsigned i = 0; i < 65536; i++) assert(vm_base[i] == 0xCD);
    for (unsigned id = 0; id < CELL_RUDP_CTX_MAX; id++)
        assert(cellRudpDestroyContext(id) == (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND);

    /* End forgets the handler and the I/O thread setting; a new Init starts clean. */
    assert(cellRudpEnd() == CELL_OK);
    assert(s_event_handler == 0 && s_event_arg == 0 && !s_io_thread_enabled);
    assert(set_handler(HANDLER, ARG) == (int32_t)CELL_RUDP_ERROR_NOT_INITIALIZED);
    assert(init(0) == CELL_OK);
    assert(enable_io(0x8000, 1001) == CELL_OK);
    assert(cellRudpEnd() == CELL_OK);
    printf("test_rudp_library: OK\n");
    return 0;
}
