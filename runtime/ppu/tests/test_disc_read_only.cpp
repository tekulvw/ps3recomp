/* Real filesystem calls on invented disc/HDD files; no game data. */
#define main overlay_fixture_main
#include "test_vfs_overlay.cpp"
#undef main

#ifdef __APPLE__
#define DISC_SYMBOL(name) "_" name
#else
#define DISC_SYMBOL(name) name
#endif
extern "C" int32_t library_truncate(const char*, uint64_t) asm(DISC_SYMBOL("cellFsTruncate"));
extern "C" int32_t library_rename(const char*, const char*) asm(DISC_SYMBOL("cellFsRename"));
extern "C" int32_t library_unlink(const char*) asm(DISC_SYMBOL("cellFsUnlink"));
extern "C" int32_t library_mkdir(const char*, int32_t) asm(DISC_SYMBOL("cellFsMkdir"));
extern "C" int64_t sys_fs_rename(ppu_context*);
extern "C" int64_t sys_fs_unlink(ppu_context*);
extern "C" int64_t sys_fs_mkdir(ppu_context*);
extern "C" int64_t sys_fs_rmdir(ppu_context*);

static constexpr uint32_t PATH2 = 0x1400;
static constexpr uint32_t EROFS_GUEST = 0x80010026;
static const char* disc = "/dev_bdvd/PS3_GAME/USRDIR/run/archive.bin";
static const char* renamed = "/dev_bdvd/PS3_GAME/USRDIR/run/archive.bin2";
static const std::string bytes(1024, 'D');

static void host_write(const std::string& path, const std::string& value)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { perror(path.c_str()); exit(2); }
    if (fwrite(value.data(), 1, value.size(), f) != value.size()) exit(2);
    fclose(f);
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    static uint8_t memory[0x20000];
    vm_base = memory;
    ppu_vfs_root = argv[1];
    const std::string path = std::string(argv[1]) + "/PS3_GAME/USRDIR/run/archive.bin";
    const std::string overlay = getenv("PS3_VFS_OVERLAY") ? getenv("PS3_VFS_OVERLAY") : "";
    const std::string selected = overlay.empty() ? path : overlay + "/PS3_GAME/USRDIR/run/archive.bin";

    // This is the exact destructive request observed at the guest API boundary.
    put_path(disc);
    CHECK(uint32_t(library_truncate(guest_ptr<const char>(PATH), 500)) == EROFS_GUEST,
          "disc truncate to 500 bytes returns EROFS");
    CHECK(file_bytes(path) == bytes && file_bytes(selected) == bytes,
          "disc truncate preserves both original and private overlay bytes");
    host_write(path, bytes); host_write(selected, bytes);

    for (FileLayer layer : {PPU, LIBRARY, SYSCALL}) {
        for (uint32_t flags : {uint32_t(CELL_FS_O_WRONLY), uint32_t(CELL_FS_O_RDWR),
                uint32_t(CELL_FS_O_RDONLY | CELL_FS_O_TRUNC),
                uint32_t(CELL_FS_O_RDONLY | CELL_FS_O_CREAT),
                uint32_t(CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC)}) {
            put_path(disc);
            ppu_context c = {}; c.gpr[3] = PATH; c.gpr[4] = flags; c.gpr[5] = FDP;
            vm_write32(FDP, 0x12345678);
            int64_t result;
            if (layer == PPU) { cellFsOpen(&c); result = c.gpr[3]; }
            else if (layer == LIBRARY) result = library_open(guest_ptr<const char>(PATH), flags, guest_ptr<int32_t>(FDP), nullptr, 0);
            else result = sys_fs_open(&c);
            CHECK(uint32_t(result) == EROFS_GUEST && rd32(FDP) == 0x12345678,
                  "disc layer %d write/create/truncate open 0x%x refused without fd", layer, flags);
            if (result == 0) layer_close(layer, int(rd32(FDP)));
            CHECK(file_bytes(path) == bytes && file_bytes(selected) == bytes,
                  "disc layer %d denied open leaves mounted bytes intact", layer);
            host_write(path, bytes); host_write(selected, bytes);
        }
        CHECK(layer_read(layer, disc) == bytes, "disc layer %d read still works", layer);
        CHECK(layer_write(layer, "/dev_hdd0/game/X/USRDIR/run/settings.bin", 'H'),
              "HDD layer %d remains writable", layer);
    }
    for (const char* alias : {"//dev_bdvd/PS3_GAME/USRDIR/run/archive.bin",
                             "/dev_bdvd\\PS3_GAME/USRDIR/run/archive.bin",
                             "/./dev_bdvd/PS3_GAME/USRDIR/run/archive.bin"}) {
        put_path(alias);
        ppu_context c = {}; c.gpr[3] = PATH; c.gpr[4] = 2; c.gpr[5] = FDP;
        const int64_t r = sys_fs_open(&c);
        CHECK(uint32_t(r) == EROFS_GUEST, "noncanonical disc mount writable open is refused: %s", alias);
        if (r == 0) layer_close(SYSCALL, int(rd32(FDP)));
    }

    for (bool syscall : {false, true}) {
        for (bool into_disc : {false, true}) {
            const char* from = into_disc ? "/dev_hdd0/game/X/USRDIR/run/other.bin" : disc;
            const char* to = into_disc ? disc : renamed;
            put_path(from); strcpy(reinterpret_cast<char*>(vm_base + PATH2), to);
            ppu_context c = {}; c.gpr[3] = PATH; c.gpr[4] = PATH2;
            int64_t r = syscall ? sys_fs_rename(&c) : library_rename(guest_ptr<const char>(PATH), guest_ptr<const char>(PATH2));
            CHECK(uint32_t(r) == EROFS_GUEST, "layer %d rename %s disc returns EROFS", syscall, into_disc ? "into" : "from");
            CHECK(file_bytes(path) == bytes && file_bytes(selected) == bytes,
                  "rename cannot remove or replace disc bytes");
            // Restore fixture after an intentionally failing pre-fix run.
            host_write(path, bytes); host_write(selected, bytes);
        }
        put_path(disc); ppu_context c = {}; c.gpr[3] = PATH;
        int64_t r = syscall ? sys_fs_unlink(&c) : library_unlink(guest_ptr<const char>(PATH));
        CHECK(uint32_t(r) == EROFS_GUEST && file_bytes(selected) == bytes,
              "layer %d disc unlink refused and bytes retained", syscall);
        host_write(path, bytes); host_write(selected, bytes);
        put_path("/dev_bdvd/PS3_GAME/USRDIR/run/newdir"); c = {}; c.gpr[3] = PATH; c.gpr[4] = 0755;
        r = syscall ? sys_fs_mkdir(&c) : library_mkdir(guest_ptr<const char>(PATH), 0755);
        CHECK(uint32_t(r) == EROFS_GUEST, "layer %d disc mkdir returns EROFS", syscall);
    }
    // Literal guest ABI flags catch disagreement between the three headers.
    const char* created = "/dev_hdd0/game/X/USRDIR/run/created.bin";
    int fd = layer_open(SYSCALL, created, 000002 | 000100);
    CHECK(fd >= 0, "raw syscall guest O_RDWR|O_CREAT creates an HDD file");
    if (fd >= 0) layer_close(SYSCALL, fd);
    const std::string hdd_file = std::string(getenv("PS3_HDD0_ROOT")) + "/game/X/USRDIR/run/other.bin";
    host_write(hdd_file, "AB");
    fd = layer_open(SYSCALL, "/dev_hdd0/game/X/USRDIR/run/other.bin", 000001 | 002000);
    if (fd >= 0) {
        vm_base[BUF] = 'C';
        ppu_context w = {}; w.gpr[3] = uint32_t(fd); w.gpr[4] = BUF; w.gpr[5] = 1; w.gpr[6] = NREAD;
        CHECK(sys_fs_write(&w) == 0, "raw syscall append write succeeds");
        layer_close(SYSCALL, fd);
    }
    CHECK(fd >= 0 && file_bytes(hdd_file) == "ABC", "raw syscall guest O_APPEND appends without overwriting");
    put_path("/dev_bdvd/PS3_GAME/USRDIR/run/empty");
    ppu_context c = {}; c.gpr[3] = PATH;
    CHECK(uint32_t(sys_fs_rmdir(&c)) == EROFS_GUEST, "disc rmdir returns EROFS");
    struct stat st;
    CHECK(stat((std::string(argv[1]) + "/PS3_GAME/USRDIR/run/empty").c_str(), &st) == 0,
          "disc directory remains present");
    CHECK(file_bytes(path + "2") == "<missing>", "no renamed disc artifact was created");
    printf("disc readonly: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
