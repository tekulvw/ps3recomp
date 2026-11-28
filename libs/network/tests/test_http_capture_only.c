/* Real guest-EA SendRequest path. Network tripwires terminate the subprocess
 * if capture-only mode fails to stop before DNS/socket/connect. */
#ifdef _WIN32
#include <stdio.h>
int main(void) { puts("SKIP: POSIX fixture only"); return 0; }
#else
#include <sys/socket.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int capture_dns(const char* node, const char* service,
                       const struct addrinfo* hints, struct addrinfo** result)
{
    (void)node; (void)service; (void)hints; (void)result;
    puts("NETWORK TRIPWIRE DNS"); fflush(stdout); _Exit(91);
}
static int capture_socket(int domain, int type, int protocol)
{
    (void)domain; (void)type; (void)protocol;
    puts("NETWORK TRIPWIRE SOCKET"); fflush(stdout); _Exit(92);
}
static int capture_connect(int fd, const struct sockaddr* addr, socklen_t len)
{
    (void)fd; (void)addr; (void)len;
    puts("NETWORK TRIPWIRE CONNECT"); fflush(stdout); _Exit(93);
}
#define getaddrinfo capture_dns
#define socket capture_socket
#define connect capture_connect
#include "../cellHttp.c"
#include "../../../runtime/memory/vm_watch.c"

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

int main(int argc, char** argv)
{
    vm_base = calloc(1, 65536); ppu_vm_size = 65536;
    if (!vm_base) return 1;
    strcpy((char*)vm_base + 0x100, "http");
    strcpy((char*)vm_base + 0x120, "diagnostic.example.invalid");
    strcpy((char*)vm_base + 0x180, "/endpoint/check?QUERY_HMAC_SECRET_CANARY#FRAGMENT_SECRET_CANARY");
    if (argc == 2 && strcmp(argv[1], "fragment") == 0)
        strcpy((char*)vm_base + 0x180, "/endpoint/check#FRAGMENT_SECRET_CANARY");
    strcpy((char*)vm_base + 0x1F0, "POST");
    strcpy((char*)vm_base + 0x400, "BODY_SECRET_CANARY");
    vm_write32(0x200, 0x100); vm_write32(0x204, 0x120);
    vm_write32(0x208, 0); vm_write32(0x20C, 0);
    vm_write32(0x210, 0x180); vm_write32(0x214, 8080);
    vm_write32(0x218, 0);
    if (cellHttpInit(NULL, 0) != CELL_OK ||
        cellHttpCreateClient((CellHttpClientId*)(uintptr_t)0x300) != CELL_OK)
        return 2;
    CellHttpClientId client = *(CellHttpClientId*)(vm_base + 0x300);
    if (cellHttpCreateTransaction((CellHttpTransId*)(uintptr_t)0x304, client,
            (const char*)(uintptr_t)0x1F0, (const CellHttpUri*)(uintptr_t)0x200) != CELL_OK)
        return 3;
    CellHttpTransId trans = vm_read32(0x304);
    if (argc == 2 && strcmp(argv[1], "invalid") == 0)
        return cellHttpSendRequest(CELL_HTTP_MAX_TRANSACTIONS, NULL, 0, NULL)
                    == CELL_HTTP_ERROR_NOT_FOUND ? 0 : 7;
    if (getenv("PS3RECOMP_HTTP_CAPTURE_ONLY") &&
        strcmp(getenv("PS3RECOMP_HTTP_CAPTURE_ONLY"), "1") == 0) {
        strcpy((char*)vm_base + 0x500, "HEADER_NAME_SECRET_CANARY");
        strcpy((char*)vm_base + 0x540, "HEADER_HMAC_SECRET_CANARY");
        if (cellHttpAddRequestHeader(trans, (char*)(uintptr_t)0x500,
                                    (char*)(uintptr_t)0x540) != CELL_OK)
            return 6;
    }
    if (argc == 2 && strcmp(argv[1], "aborted") == 0) {
        cellHttpAbortTransaction(trans);
        return cellHttpSendRequest(trans, (void*)(uintptr_t)0x400, 18,
                    (u32*)(uintptr_t)0x308) == CELL_HTTP_ERROR_ABORTED ? 0 : 4;
    }
    cellHttpSendRequest(trans, (void*)(uintptr_t)0x400, 18, (u32*)(uintptr_t)0x308);
    return 5;
}
#endif
