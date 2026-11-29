/*
 * ps3recomp - cellRudp HLE
 *
 * Sony's reliable UDP protocol for game networking.
 * This runtime has no RUDP transport. The library-wide calls (init, the
 * event handler, the internal I/O thread) keep their state; creating a
 * context is refused, so nothing is ever sent or received.
 */

#ifndef PS3RECOMP_CELL_RUDP_H
#define PS3RECOMP_CELL_RUDP_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes */
#define CELL_RUDP_ERROR_NOT_INITIALIZED       0x80770001
#define CELL_RUDP_ERROR_ALREADY_INITIALIZED   0x80770002
#define CELL_RUDP_ERROR_INVALID_ARGUMENT      0x80770003
#define CELL_RUDP_ERROR_OUT_OF_MEMORY         0x80770004
#define CELL_RUDP_ERROR_NOT_CONNECTED         0x80770005
#define CELL_RUDP_ERROR_CTX_NOT_FOUND         0x80770006
#define CELL_RUDP_ERROR_TIMEOUT               0x80770007
#define CELL_RUDP_ERROR_WOULDBLOCK            0x80770008
/* Runtime-defined: there is no RUDP transport to carry a context. */
#define CELL_RUDP_ERROR_NO_TRANSPORT          0x8077000A

/* Constants */
#define CELL_RUDP_CTX_MAX           8
#define CELL_RUDP_MAX_PAYLOAD       1200

/* Context state */
#define CELL_RUDP_STATE_IDLE        0
#define CELL_RUDP_STATE_CONNECTING  1
#define CELL_RUDP_STATE_CONNECTED   2
#define CELL_RUDP_STATE_CLOSING     3

/* Types */
typedef u32 CellRudpCtxId;

typedef struct CellRudpOption {
    u32 maxRetransmit;
    u32 timeoutMs;
    u32 keepAliveMs;
    u32 reserved[4];
} CellRudpOption;

typedef void (*CellRudpEventHandler)(CellRudpCtxId ctxId, u32 event,
                                       s32 errorCode, void* arg);

/* Functions */
/* The guest passes its allocator; the runtime allocates nothing for it. */
s32 cellRudpInit(void* allocator);
s32 cellRudpEnd(void);

/* The library-wide event handler (a guest function descriptor) and its
 * argument, kept until cellRudpEnd. No transport exists, so no event is ever
 * raised and the handler is never called. */
s32 cellRudpSetEventHandler(u32 handler, u32 arg);
/* Accepts the internal I/O thread's stack size and priority once per
 * initialization. With no transport there is no I/O for a thread to process,
 * so none is started; a second call answers ALREADY_INITIALIZED. */
s32 cellRudpEnableInternalIOThread(u32 stackSize, u32 priority);

/* Guest ABI: (context event handler, arg, option pointer). Refused with
 * NO_TRANSPORT before touching guest memory. */
s32 cellRudpCreateContext(u32 handler, u32 arg, u32 option);
s32 cellRudpDestroyContext(CellRudpCtxId ctxId);

s32 cellRudpBind(CellRudpCtxId ctxId, u16 port);
s32 cellRudpConnect(CellRudpCtxId ctxId, u32 addr, u16 port);
s32 cellRudpClose(CellRudpCtxId ctxId);

s32 cellRudpSend(CellRudpCtxId ctxId, const void* data, u32 size);
s32 cellRudpRecv(CellRudpCtxId ctxId, void* data, u32 size, u32* received);

s32 cellRudpGetState(CellRudpCtxId ctxId, s32* state);
s32 cellRudpFlush(CellRudpCtxId ctxId);
s32 cellRudpPoll(CellRudpCtxId ctxId, s32 events, s32* revents, u32 timeoutMs);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_RUDP_H */
