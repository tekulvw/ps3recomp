/*
 * ps3recomp - cellRudp HLE implementation
 *
 * No RUDP transport. Library-wide state (init, event handler, internal I/O
 * thread settings) is kept; context creation is refused before any guest
 * write, so the per-context calls below only ever see unknown contexts.
 */

#include "cellRudp.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */

/* Internal state */

static int s_initialized = 0;
static u32 s_event_handler, s_event_arg;
static int s_io_thread_enabled;
static u32 s_io_stack_size, s_io_priority;

typedef struct {
    int in_use;
    s32 state;
} RudpCtx;

static RudpCtx s_ctx[CELL_RUDP_CTX_MAX];

/* API */

s32 cellRudpInit(void* allocator)
{
    (void)allocator;
    printf("[cellRudp] Init()\n");
    if (s_initialized)
        return (s32)CELL_RUDP_ERROR_ALREADY_INITIALIZED;
    memset(s_ctx, 0, sizeof(s_ctx));
    s_event_handler = s_event_arg = 0;
    s_io_thread_enabled = 0;
    s_io_stack_size = s_io_priority = 0;
    s_initialized = 1;
    return CELL_OK;
}

s32 cellRudpEnd(void)
{
    printf("[cellRudp] End()\n");
    if (!s_initialized)
        return (s32)CELL_RUDP_ERROR_NOT_INITIALIZED;
    s_event_handler = s_event_arg = 0;
    s_io_thread_enabled = 0;
    s_initialized = 0;
    return CELL_OK;
}

s32 cellRudpSetEventHandler(u32 handler, u32 arg)
{
    if (!s_initialized)
        return (s32)CELL_RUDP_ERROR_NOT_INITIALIZED;
    s_event_handler = handler;
    s_event_arg = arg;
    printf("[cellRudp] SetEventHandler(0x%08x, 0x%08x): kept; no transport raises events\n",
           (unsigned)handler, (unsigned)arg);
    return CELL_OK;
}

s32 cellRudpEnableInternalIOThread(u32 stackSize, u32 priority)
{
    if (!s_initialized)
        return (s32)CELL_RUDP_ERROR_NOT_INITIALIZED;
    if (s_io_thread_enabled)
        return (s32)CELL_RUDP_ERROR_ALREADY_INITIALIZED;
    s_io_thread_enabled = 1;
    s_io_stack_size = stackSize;
    s_io_priority = priority;
    printf("[cellRudp] EnableInternalIOThread(stack=0x%x, prio=%u): no transport, no I/O to process\n",
           (unsigned)stackSize, (unsigned)priority);
    return CELL_OK;
}

s32 cellRudpCreateContext(u32 handler, u32 arg, u32 option)
{
    if (!s_initialized)
        return (s32)CELL_RUDP_ERROR_NOT_INITIALIZED;
    fprintf(stderr, "[cellRudp] CreateContext(handler=0x%08x, arg=0x%08x, option=0x%08x) refused: "
            "this runtime has no RUDP transport\n", (unsigned)handler, (unsigned)arg, (unsigned)option);
    return (s32)CELL_RUDP_ERROR_NO_TRANSPORT;
}

s32 cellRudpDestroyContext(CellRudpCtxId ctxId)
{
    printf("[cellRudp] DestroyContext(%u)\n", ctxId);
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    s_ctx[ctxId].in_use = 0;
    return CELL_OK;
}

s32 cellRudpBind(CellRudpCtxId ctxId, u16 port)
{
    (void)port;
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    return CELL_OK;
}

s32 cellRudpConnect(CellRudpCtxId ctxId, u32 addr, u16 port)
{
    (void)addr; (void)port;
    printf("[cellRudp] Connect() - offline\n");
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    return (s32)CELL_RUDP_ERROR_NOT_CONNECTED;
}

s32 cellRudpClose(CellRudpCtxId ctxId)
{
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    s_ctx[ctxId].state = CELL_RUDP_STATE_IDLE;
    return CELL_OK;
}

s32 cellRudpSend(CellRudpCtxId ctxId, const void* data, u32 size)
{
    (void)data; (void)size;
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    return (s32)CELL_RUDP_ERROR_NOT_CONNECTED;
}

s32 cellRudpRecv(CellRudpCtxId ctxId, void* data, u32 size, u32* received)
{
    (void)data; (void)size;
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    if (received) vm_write32((u32)(uintptr_t)received, (u32)0);
    return (s32)CELL_RUDP_ERROR_NOT_CONNECTED;
}

s32 cellRudpGetState(CellRudpCtxId ctxId, s32* state)
{
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    if (!state) return (s32)CELL_RUDP_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)state, (u32)s_ctx[ctxId].state);
    return CELL_OK;
}

s32 cellRudpFlush(CellRudpCtxId ctxId)
{
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    return CELL_OK;
}

s32 cellRudpPoll(CellRudpCtxId ctxId, s32 events, s32* revents, u32 timeoutMs)
{
    (void)events; (void)timeoutMs;
    if (ctxId >= CELL_RUDP_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)CELL_RUDP_ERROR_CTX_NOT_FOUND;
    if (revents) vm_write32((u32)(uintptr_t)revents, (u32)0);
    return CELL_OK;
}
