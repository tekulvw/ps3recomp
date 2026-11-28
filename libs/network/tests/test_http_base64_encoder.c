/* Console ABI, synthetic guest memory only. No HTTP requests or title data. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../cellHttpUtil.c"

uint8_t* vm_base;
uint32_t ppu_vm_size;
/* Unrelated utility helpers use vm_write32; this isolated byte-codec fixture
 * has no reservations or write watch. */
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

static void vector(const void* bytes, u32 length, const char* expected)
{
    const u32 src = 0x100, dst = 0x200;
    size_t n = strlen(expected);
    memset(vm_base + dst - 1, 0xa5, 100);
    memcpy(vm_base + src, bytes, length);
    /* A console pointer is an EA, not an already translated host pointer. */
    assert(cellHttpUtilBase64Encoder((char*)(uintptr_t)dst,
                                   (const void*)(uintptr_t)src, length) == CELL_OK);
    assert(memcmp(vm_base + dst, expected, n) == 0);
    assert(vm_base[dst - 1] == 0xa5 && vm_base[dst + n] == 0xa5);
}

int main(void)
{
    vm_base = calloc(1, 4096);
    assert(vm_base);
    ppu_vm_size = 4096;
    vector("f", 1, "Zg==");
    vector("fo", 2, "Zm8=");
    vector("foo", 3, "Zm9v");
    vector("foob", 4, "Zm9vYg==");
    vector("fooba", 5, "Zm9vYmE=");
    vector("foobar", 6, "Zm9vYmFy");
    const u8 binary[] = {0, 0xff, 0x80, 0xfa, 0xfb, 0xfc};
    vector(binary, sizeof binary, "AP+A+vv8");
    const u8 digest[20] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19};
    vector(digest, sizeof digest, "AAECAwQFBgcICQoLDA0ODxAREhM=");
    /* The caller owns the terminator after its exact 28-byte output. */
    vm_base[0x21c] = 0;
    assert(cellHttpUtilBase64Encoder((char*)0x200, (const void*)0x100, 20) == CELL_OK);
    assert(strlen((char*)vm_base + 0x200) == 28 && vm_base[0x21d] == 0xa5);
    memset(vm_base + 0x200, 0xa5, 32);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200, NULL, 1) == 0x80711003u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200, (void*)0x100, 0) == 0x80711003u);
    assert((u32)cellHttpUtilBase64Encoder(NULL, (void*)0x100, 1) == 0x80711002u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200, (void*)0xfffffff0u, 32) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0xfffffff0u, (void*)0x100, 20) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200, (void*)4090, 20) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)4090, (void*)0x100, 20) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200, (void*)0x100, UINT32_MAX) == 0x80711009u);
#if UINTPTR_MAX > UINT32_MAX
    /* Reject raw non-32-bit pointers rather than aliasing their low EA. */
    memset(vm_base, 0x5a, 32);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200,
           (const void*)(uintptr_t)0x100000000ull, 1) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)(uintptr_t)0x100000000ull,
           (const void*)0x100, 1) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200,
           (const void*)(uintptr_t)0x100000100ull, 1) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)(uintptr_t)0x100000200ull,
           (const void*)0x100, 1) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)0x200,
           (const void*)UINTPTR_MAX, 1) == 0x80711009u);
    assert((u32)cellHttpUtilBase64Encoder((char*)UINTPTR_MAX,
           (const void*)0x100, 1) == 0x80711009u);
    for (u32 i = 0; i < 32; ++i) assert(vm_base[i] == 0x5a);
#endif
    for (u32 i = 0; i < 32; ++i) assert(vm_base[0x200+i] == 0xa5);
    free(vm_base);
    puts("PASS: console Base64 encoder vectors, guest ABI, exact writes and invalid ranges");
    return 0;
}
