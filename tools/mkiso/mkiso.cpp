/*
 * mkiso.cpp - 生成 SaylterOS 可启动安装 ISO
 * ------------------------------------------------------------
 * 输出一个最小但合法的 ISO9660 镜像，并写入 El Torito 引导目录：
 *   - BIOS 条目：no-emulation，加载 installer_boot.bin + installer_main.bin
 *   - EFI  条目：加载一个 FAT 镜像（内含 EFI/BOOT/BOOTX64.EFI）
 *
 * 布局固定，方便安装器在编译期写死光盘扇区号：
 *   LBA 16   Primary Volume Descriptor
 *   LBA 17   Boot Record Volume Descriptor
 *   LBA 18   Volume Descriptor Set Terminator
 *   LBA 19   El Torito Boot Catalog
 *   LBA 20   根目录
 *   LBA 21   L 路径表
 *   LBA 22   M 路径表
 *   LBA 64   BIOS 引导镜像（boot + main 拼接）
 *   LBA 128  EFI FAT 镜像（最多 2MB）
 *   LBA 2048 payload（完整系统镜像）
 *
 * 用法：
 *   mkiso --out build\saylter-installer.iso
 *         --payload build\saylter-installer.img
 *         --bios-boot build\installer_boot_iso.bin
 *         --bios-main build\installer_main_iso.bin
 *         --efi build\efi-installer.img
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <filesystem>

static const uint32_t SECTOR = 2048;
static const uint32_t LBA_PVD = 16;
static const uint32_t LBA_BRVD = 17;
static const uint32_t LBA_TERM = 18;
static const uint32_t LBA_CAT = 19;
static const uint32_t LBA_ROOT = 20;
static const uint32_t LBA_LPATH = 21;
static const uint32_t LBA_MPATH = 22;
static const uint32_t LBA_BIOS = 64;
static const uint32_t LBA_EFI = 128;
static const uint32_t LBA_PAYLOAD = 2048;
static const uint32_t EFI_MAX_BYTES = 2u * 1024u * 1024u;

static void put16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static void put_both16(uint8_t *p, uint16_t v) {
    put16le(p, v);
    put16be(p + 2, v);
}

static void put_both32(uint8_t *p, uint32_t v) {
    put32le(p, v);
    put32be(p + 4, v);
}

static void iso_date(uint8_t *p) {
    /* 2026-01-01 00:00:00 GMT+0 */
    p[0] = 126;
    p[1] = 1;
    p[2] = 1;
    p[3] = 0;
    p[4] = 0;
    p[5] = 0;
    p[6] = 0;
}

/* 返回带填充的记录长度 */
static int make_dir_record(uint8_t *out, uint32_t lba, uint32_t size,
                           uint8_t flags, const uint8_t *name, int name_len) {
    int len = 33 + name_len;
    int padded = (len + 1) & ~1;

    std::memset(out, 0, (size_t)padded);
    out[0] = (uint8_t)padded;
    out[1] = 0;
    put_both32(out + 2, lba);
    put_both32(out + 10, size);
    iso_date(out + 18);
    out[25] = flags;
    out[26] = 0;
    out[27] = 0;
    put_both16(out + 28, 1);
    out[32] = (uint8_t)name_len;
    std::memcpy(out + 33, name, (size_t)name_len);
    return padded;
}

static bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    std::streamoff n = in.tellg();
    if (n < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize((size_t)n);
    if (n > 0) in.read((char *)out.data(), n);
    return in.good() || in.eof();
}

static bool write_at(std::fstream &fs, uint64_t off, const void *data, size_t n) {
    fs.seekp((std::streamoff)off, std::ios::beg);
    fs.write((const char *)data, (std::streamsize)n);
    return fs.good();
}

int main(int argc, char **argv) {
    std::string out_path, payload_path, boot_path, main_path, efi_path;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&](std::string &dst) -> bool {
            if (i + 1 >= argc) return false;
            dst = argv[++i];
            return true;
        };
        if (a == "--out") {
            if (!next(out_path)) return 2;
        } else if (a == "--payload") {
            if (!next(payload_path)) return 2;
        } else if (a == "--bios-boot") {
            if (!next(boot_path)) return 2;
        } else if (a == "--bios-main") {
            if (!next(main_path)) return 2;
        } else if (a == "--efi") {
            if (!next(efi_path)) return 2;
        } else {
            std::fprintf(stderr, "mkiso: unknown argument %s\n", a.c_str());
            return 2;
        }
    }

    if (out_path.empty() || payload_path.empty() || boot_path.empty() ||
        main_path.empty() || efi_path.empty()) {
        std::fprintf(stderr,
                     "usage: mkiso --out <iso> --payload <img> "
                     "--bios-boot <bin> --bios-main <bin> --efi <fat.img>\n");
        return 2;
    }

    std::vector<uint8_t> boot_img, main_img, efi_img;
    if (!read_file(boot_path, boot_img) || boot_img.empty()) {
        std::fprintf(stderr, "mkiso: cannot read %s\n", boot_path.c_str());
        return 1;
    }
    if (!read_file(main_path, main_img) || main_img.empty()) {
        std::fprintf(stderr, "mkiso: cannot read %s\n", main_path.c_str());
        return 1;
    }
    if (!read_file(efi_path, efi_img) || efi_img.empty()) {
        std::fprintf(stderr, "mkiso: cannot read %s\n", efi_path.c_str());
        return 1;
    }

    if ((boot_img.size() + main_img.size()) % 512 != 0) {
        std::fprintf(stderr, "mkiso: BIOS image must be 512-byte aligned\n");
        return 1;
    }
    if (efi_img.size() % 512 != 0) {
        std::fprintf(stderr, "mkiso: EFI image must be 512-byte aligned\n");
        return 1;
    }
    if (efi_img.size() > EFI_MAX_BYTES) {
        std::fprintf(stderr, "mkiso: EFI image too large (%zu > %u)\n",
                     efi_img.size(), EFI_MAX_BYTES);
        return 1;
    }

    std::error_code ec;
    uint64_t payload_bytes = (uint64_t)std::filesystem::file_size(payload_path, ec);
    if (ec || payload_bytes == 0) {
        std::fprintf(stderr, "mkiso: cannot stat %s\n", payload_path.c_str());
        return 1;
    }
    if (payload_bytes % 512 != 0) {
        std::fprintf(stderr, "mkiso: payload must be 512-byte aligned\n");
        return 1;
    }

    std::vector<uint8_t> bios_img;
    bios_img.reserve(boot_img.size() + main_img.size());
    bios_img.insert(bios_img.end(), boot_img.begin(), boot_img.end());
    bios_img.insert(bios_img.end(), main_img.begin(), main_img.end());

    uint32_t bios_sectors = (uint32_t)(bios_img.size() / 512);
    uint32_t efi_sectors = (uint32_t)(efi_img.size() / 512);
    uint32_t payload_lba_count = (uint32_t)((payload_bytes + SECTOR - 1) / SECTOR);
    uint32_t total_lba = LBA_PAYLOAD + payload_lba_count;

    if (bios_sectors > 0xFFFF) {
        std::fprintf(stderr, "mkiso: BIOS image exceeds El Torito limit\n");
        return 1;
    }
    if ((LBA_BIOS + (bios_img.size() + SECTOR - 1) / SECTOR) > LBA_EFI) {
        std::fprintf(stderr, "mkiso: BIOS image overlaps EFI image\n");
        return 1;
    }
    if ((LBA_EFI + (efi_img.size() + SECTOR - 1) / SECTOR) > LBA_PAYLOAD) {
        std::fprintf(stderr, "mkiso: EFI image overlaps payload\n");
        return 1;
    }

    uint64_t total_bytes = (uint64_t)total_lba * SECTOR;

    std::filesystem::remove(out_path, ec);
    std::filesystem::resize_file(out_path, total_bytes, ec);
    if (ec) {
        /* resize_file 对不存在的文件会失败，先创建 */
        std::ofstream create(out_path, std::ios::binary);
        create.put(0);
        create.close();
        std::filesystem::resize_file(out_path, total_bytes, ec);
    }
    if (ec) {
        std::fprintf(stderr, "mkiso: cannot create %s\n", out_path.c_str());
        return 1;
    }

    std::fstream fs(out_path, std::ios::in | std::ios::out | std::ios::binary);
    if (!fs) {
        std::fprintf(stderr, "mkiso: cannot open %s\n", out_path.c_str());
        return 1;
    }

    /* ---- PVD ---- */
    uint8_t pvd[SECTOR];
    std::memset(pvd, 0, sizeof(pvd));
    pvd[0] = 1;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    std::memset(pvd + 8, ' ', 32);
    std::memset(pvd + 40, ' ', 32);
    std::memcpy(pvd + 40, "SAYLTER_OS", 10);
    put_both32(pvd + 80, total_lba);
    put_both16(pvd + 120, 1);
    put_both16(pvd + 124, 1);
    put_both16(pvd + 128, SECTOR);
    put_both32(pvd + 132, 10);         /* path table size */
    put32le(pvd + 140, LBA_LPATH);
    put32le(pvd + 144, 0);
    put32be(pvd + 148, LBA_MPATH);
    put32be(pvd + 152, 0);

    uint8_t root_rec[34];
    const uint8_t dot0[1] = { 0 };
    make_dir_record(root_rec, LBA_ROOT, SECTOR, 2, dot0, 1);
    std::memcpy(pvd + 156, root_rec, 34);

    std::memset(pvd + 190, ' ', 128);
    std::memset(pvd + 318, ' ', 128);
    std::memset(pvd + 446, ' ', 128);
    std::memset(pvd + 574, ' ', 128);
    std::memset(pvd + 702, ' ', 37);
    std::memset(pvd + 739, ' ', 37);
    std::memset(pvd + 776, ' ', 37);
    iso_date(pvd + 813);
    iso_date(pvd + 830);
    std::memset(pvd + 847, '0', 16);
    pvd[863] = 0;
    std::memset(pvd + 864, '0', 16);
    pvd[880] = 0;
    pvd[881] = 1;

    if (!write_at(fs, (uint64_t)LBA_PVD * SECTOR, pvd, sizeof(pvd))) {
        std::fprintf(stderr, "mkiso: write PVD failed\n");
        return 1;
    }

    /* ---- Boot Record Volume Descriptor ---- */
    uint8_t brvd[SECTOR];
    std::memset(brvd, 0, sizeof(brvd));
    brvd[0] = 0;
    std::memcpy(brvd + 1, "CD001", 5);
    brvd[6] = 1;
    std::memcpy(brvd + 7, "EL TORITO SPECIFICATION", 23);
    put32le(brvd + 71, LBA_CAT);
    if (!write_at(fs, (uint64_t)LBA_BRVD * SECTOR, brvd, sizeof(brvd))) {
        std::fprintf(stderr, "mkiso: write boot record failed\n");
        return 1;
    }

    /* ---- Terminator ---- */
    uint8_t term[SECTOR];
    std::memset(term, 0, sizeof(term));
    term[0] = 255;
    std::memcpy(term + 1, "CD001", 5);
    term[6] = 1;
    if (!write_at(fs, (uint64_t)LBA_TERM * SECTOR, term, sizeof(term))) {
        std::fprintf(stderr, "mkiso: write terminator failed\n");
        return 1;
    }

    /* ---- El Torito Boot Catalog ---- */
    uint8_t cat[SECTOR];
    std::memset(cat, 0, sizeof(cat));

    cat[0] = 1;                        /* validation entry */
    cat[1] = 0;                        /* platform x86 */
    std::memcpy(cat + 4, "SaylterOS Installer", 19);
    cat[30] = 0x55;
    cat[31] = 0xAA;

    uint16_t sum = 0;
    for (int i = 0; i < 16; i++) {
        sum = (uint16_t)(sum + (uint16_t)(cat[i * 2] | (cat[i * 2 + 1] << 8)));
    }
    put16le(cat + 28, (uint16_t)(0x10000u - sum));

    /* 默认条目：BIOS no-emulation */
    cat[32] = 0x88;
    cat[33] = 0;
    put16le(cat + 34, 0);              /* load segment */
    cat[36] = 0;
    cat[37] = 0;
    put16le(cat + 38, (uint16_t)bios_sectors);
    put32le(cat + 40, LBA_BIOS);

    /* EFI 扩展：section header + entry */
    cat[64] = 0x91;                    /* more entries follow */
    cat[65] = 0xEF;                    /* EFI platform */
    put16le(cat + 66, 1);
    std::memcpy(cat + 68, "EFI", 3);

    cat[96] = 0x88;
    cat[97] = 0;
    put16le(cat + 98, 0);
    cat[100] = 0;
    cat[101] = 0;
    put16le(cat + 102, (uint16_t)efi_sectors);
    put32le(cat + 104, LBA_EFI);

    if (!write_at(fs, (uint64_t)LBA_CAT * SECTOR, cat, sizeof(cat))) {
        std::fprintf(stderr, "mkiso: write boot catalog failed\n");
        return 1;
    }

    /* ---- 根目录 ---- */
    uint8_t root[SECTOR];
    std::memset(root, 0, sizeof(root));
    int off = 0;
    const uint8_t dot1[1] = { 1 };
    off += make_dir_record(root + off, LBA_ROOT, SECTOR, 2, dot0, 1);
    off += make_dir_record(root + off, LBA_ROOT, SECTOR, 2, dot1, 1);
    const uint8_t sysname[12] = { 'S','Y','S','T','E','M','.','I','M','G',';','1' };
    off += make_dir_record(root + off, LBA_PAYLOAD, (uint32_t)payload_bytes,
                           0, sysname, 12);
    if (off > (int)SECTOR) {
        std::fprintf(stderr, "mkiso: root directory overflow\n");
        return 1;
    }
    if (!write_at(fs, (uint64_t)LBA_ROOT * SECTOR, root, sizeof(root))) {
        std::fprintf(stderr, "mkiso: write root dir failed\n");
        return 1;
    }

    /* ---- 路径表（L/M） ---- */
    uint8_t lpath[SECTOR];
    uint8_t mpath[SECTOR];
    std::memset(lpath, 0, sizeof(lpath));
    std::memset(mpath, 0, sizeof(mpath));

    lpath[0] = 1;
    lpath[1] = 0;
    put32le(lpath + 2, LBA_ROOT);
    put16le(lpath + 6, 1);
    lpath[8] = 1;
    lpath[9] = 0;
    lpath[10] = 0;

    mpath[0] = 1;
    mpath[1] = 0;
    put32be(mpath + 2, LBA_ROOT);
    put16be(mpath + 6, 1);
    mpath[8] = 1;
    mpath[9] = 0;
    mpath[10] = 0;

    if (!write_at(fs, (uint64_t)LBA_LPATH * SECTOR, lpath, sizeof(lpath)) ||
        !write_at(fs, (uint64_t)LBA_MPATH * SECTOR, mpath, sizeof(mpath))) {
        std::fprintf(stderr, "mkiso: write path tables failed\n");
        return 1;
    }

    /* ---- BIOS / EFI 引导镜像 ---- */
    if (!write_at(fs, (uint64_t)LBA_BIOS * SECTOR, bios_img.data(), bios_img.size()) ||
        !write_at(fs, (uint64_t)LBA_EFI * SECTOR, efi_img.data(), efi_img.size())) {
        std::fprintf(stderr, "mkiso: write boot images failed\n");
        return 1;
    }

    /* ---- payload（分块拷贝，避免整文件驻留内存） ---- */
    {
        std::ifstream in(payload_path, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "mkiso: cannot open payload\n");
            return 1;
        }
        fs.seekp((std::streamoff)((uint64_t)LBA_PAYLOAD * SECTOR), std::ios::beg);
        std::vector<char> buf(1u << 20);
        uint64_t left = payload_bytes;
        while (left > 0) {
            size_t n = (size_t)((left > buf.size()) ? buf.size() : left);
            in.read(buf.data(), (std::streamsize)n);
            if (in.gcount() != (std::streamsize)n) {
                std::fprintf(stderr, "mkiso: payload read short\n");
                return 1;
            }
            fs.write(buf.data(), (std::streamsize)n);
            if (!fs.good()) {
                std::fprintf(stderr, "mkiso: payload write failed\n");
                return 1;
            }
            left -= n;
        }
    }

    fs.flush();
    fs.close();

    std::printf("mkiso: OK %s (%llu bytes, %u sectors)\n",
                out_path.c_str(), (unsigned long long)total_bytes, total_lba);
    std::printf("  payload_lba=%u payload_sectors=%u\n",
                LBA_PAYLOAD, payload_lba_count);
    std::printf("  bios_lba=%u bios_sectors=%u efi_lba=%u efi_sectors=%u\n",
                LBA_BIOS, bios_sectors, LBA_EFI, efi_sectors);
    return 0;
}
