/*
 * test_edat_guest_klicensee's second file: sceNp.c (sceNpDrmIsAvailable[2])
 * and the runtime symbols it links against. See test_edat_guest_klicensee.c.
 */
#include "../../network/sceNp.c"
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
/* sys_fs.c's translation, reduced to the one mount this fixture uses:
 * /dev_hdd0/ is the test's scratch directory. */
const char* g_test_hdd0_root;
void sys_fs_translate_path(const char* ps3_path, char* host_path, int host_path_size)
{
    if (g_test_hdd0_root && strncmp(ps3_path, "/dev_hdd0/", 10) == 0)
        snprintf(host_path, (size_t)host_path_size, "%s/%s", g_test_hdd0_root, ps3_path + 10);
    else
        snprintf(host_path, (size_t)host_path_size, "%s", ps3_path);
}
