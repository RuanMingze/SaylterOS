/* ============================================================
 * install_marker.c - 安装标记扇区
 * ------------------------------------------------------------
 * LBA8190: SLYINST2（安装介质） / SLYSET02（目标盘首次启动）
 * LBA8191: 旧版 SLYBMODE + 1 字节模式
 * ============================================================ */

#include "install_marker.h"

#include "blk.h"
#include "ata.h"

static void im_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0;
}

static int im_magic_eq(const char *a, const char *b) {
    for (int i = 0; i < 8; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static int im_backend_is_usb(void) {
    const char *b = blk_backend();
    if (!b) return 0;
    return b[0] == 'U' && b[1] == 'S' && b[2] == 'B';
}

static int im_ranges_ok(const struct InstallMarker *m) {
    if (m->boot_mode > 1) return 0;
    if (m->timezone < -12 || m->timezone > 14) return 0;
    if (m->lang > 1) return 0;
    /* 完整系统安装器会把整盘（默认 262144 扇区）写进 payload_sectors，
     * 不能再限制在标记扇区之前；上限只用于拦截明显损坏的值。 */
    if (m->payload_sectors < 6144u || m->payload_sectors > 0x10000000u) return 0;
    return 1;
}

int install_marker_media_present(struct InstallMarker *out) {
    struct InstallMarker m;

    if (!blk_read(INSTALL_MARK_LBA, (uint8_t *)&m)) return 0;
    if (!im_magic_eq(m.magic, INSTALL_MAGIC_MEDIA)) return 0;
    if (m.version != INSTALL_MARK_VERSION) return 0;
    if (m.header_size != INSTALL_MARKER_SIZE) return 0;
    if ((m.flags & INSTALL_FLAG_INSTALLER) == 0) return 0;
    if (!im_ranges_ok(&m)) return 0;
    if (!im_backend_is_usb()) return 0;

    if (out) *out = m;
    return 1;
}

int install_marker_setup_present(struct InstallMarker *out) {
    struct InstallMarker m;

    if (!blk_read(INSTALL_MARK_LBA, (uint8_t *)&m)) return 0;
    if (!im_magic_eq(m.magic, INSTALL_MAGIC_SETUP)) return 0;
    if (m.version != INSTALL_MARK_VERSION) return 0;
    if (m.header_size != INSTALL_MARKER_SIZE) return 0;
    if (m.flags & INSTALL_FLAG_FAILED) return 0;
    if (!im_ranges_ok(&m)) return 0;

    if (out) *out = m;
    return 1;
}

int install_marker_legacy_gui(void) {
    uint8_t sec[512];
    if (!blk_read(INSTALL_BOOTMODE_LBA, sec)) return 0;
    static const char magic[8] = { 'S', 'L', 'Y', 'B', 'M', 'O', 'D', 'E' };
    for (int i = 0; i < 8; i++) {
        if (sec[i] != (uint8_t)magic[i]) return 0;
    }
    return sec[8] == 1;
}

void install_marker_clear_boot_disk(void) {
    uint8_t zero[512];
    im_zero(zero, sizeof(zero));
    (void)blk_write(INSTALL_MARK_LBA, zero);
    (void)blk_write(INSTALL_BOOTMODE_LBA, zero);
    (void)blk_flush();
}

int install_marker_write_target(const struct InstallMarker *m) {
    if (!m) return 0;
    if (!ata_write_sector(INSTALL_MARK_LBA, (const uint8_t *)m)) return 0;

    uint8_t legacy[512];
    im_zero(legacy, sizeof(legacy));
    static const char magic[8] = { 'S', 'L', 'Y', 'B', 'M', 'O', 'D', 'E' };
    for (int i = 0; i < 8; i++) legacy[i] = (uint8_t)magic[i];
    legacy[8] = m->boot_mode ? 1 : 0;
    if (!ata_write_sector(INSTALL_BOOTMODE_LBA, legacy)) return 0;

    (void)ata_flush();
    return 1;
}
