/* ============================================================
 * mkinstmark.cpp - 生成安装介质标记扇区
 * ------------------------------------------------------------
 * build.ps1 在复制出完整系统安装镜像后，把本工具生成的 512 字节
 * 写到 LBA 8190；内核的 install_marker_media_present() 读取它，
 * 判断"这是一张安装介质"，从而进入安装向导。
 *
 * 用法：
 *   mkinstmark <out.bin> <payload_sectors> <payload_end_lba>
 *              [--magic SLYINST2|SLYSET02] [--boot-mode 0|1]
 *              [--flags N]
 *
 * 字段布局直接复用 src/include/install_marker.h，保证构建期与
 * 内核看到的是同一份结构体，不再手写偏移。
 * ============================================================ */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "install_marker.h"

static void usage(void) {
    std::fprintf(stderr,
                 "usage: mkinstmark <out.bin> <payload_sectors> <payload_end_lba>\n"
                 "                  [--magic SLYINST2|SLYSET02] [--boot-mode 0|1]\n"
                 "                  [--flags N]\n");
}

int main(int argc, char **argv) {
    if (argc < 4) {
        usage();
        return 1;
    }

    const char *out = argv[1];
    unsigned long payload = std::strtoul(argv[2], nullptr, 0);
    unsigned long end_lba = std::strtoul(argv[3], nullptr, 0);
    const char *magic = INSTALL_MAGIC_MEDIA;
    int boot_mode = 0;
    unsigned flags = INSTALL_FLAG_INSTALLER;

    for (int i = 4; i < argc; i++) {
        if (std::strcmp(argv[i], "--magic") == 0 && i + 1 < argc) {
            magic = argv[++i];
        } else if (std::strcmp(argv[i], "--boot-mode") == 0 && i + 1 < argc) {
            boot_mode = std::atoi(argv[++i]) ? 1 : 0;
        } else if (std::strcmp(argv[i], "--flags") == 0 && i + 1 < argc) {
            flags = (unsigned)std::strtoul(argv[++i], nullptr, 0);
        } else {
            usage();
            return 1;
        }
    }

    if (payload < 6144ul || payload > 0x10000000ul) {
        std::fprintf(stderr, "mkinstmark: payload_sectors 超出合理范围: %lu\n", payload);
        return 1;
    }

    InstallMarker m;
    std::memset(&m, 0, sizeof(m));
    std::memcpy(m.magic, magic, 8);
    m.version = INSTALL_MARK_VERSION;
    m.header_size = INSTALL_MARKER_SIZE;
    m.payload_sectors = (uint32_t)payload;
    m.flags = (uint16_t)flags;
    m.boot_mode = (uint8_t)boot_mode;
    m.payload_end_lba = (uint32_t)end_lba;
    m.build_id = (uint32_t)std::time(nullptr);

    FILE *f = std::fopen(out, "wb");
    if (!f) {
        std::fprintf(stderr, "mkinstmark: cannot create %s\n", out);
        return 1;
    }
    const size_t wrote = std::fwrite(&m, 1, sizeof(m), f);
    const int closed = std::fclose(f);
    if (wrote != sizeof(m) || closed != 0) {
        std::fprintf(stderr, "mkinstmark: write failed\n");
        return 1;
    }

    std::printf("mkinstmark: %s magic=%.8s payload=%u end_lba=%u flags=0x%04X\n",
                out, m.magic, (unsigned)m.payload_sectors,
                (unsigned)m.payload_end_lba, (unsigned)m.flags);
    return 0;
}
