/* ============================================================
 * install_core.c - 安装写入与首次启动承接
 * ------------------------------------------------------------
 * 源：USB 安装介质（blk_read，LBA0..payload_sectors-1）
 * 目标：IDE 主盘（ata_write_sector，0x1F0）
 * ============================================================ */

#include "install_core.h"

#include "install_marker.h"
#include "blk.h"
#include "ata.h"
#include "auth.h"
#include "system_cfg.h"

extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

/* 整盘复制缓冲：64 扇区（32KB）。USB 批量读与 ATA 批量写都以这个
 * 粒度发送命令，26 万扇区只需约 4 千条命令，而不是 26 万条。 */
#define INSTALL_BUF_SECTORS 64u
#define INSTALL_IO_BYTES    (INSTALL_BUF_SECTORS * 512u)
#define INSTALL_MIN_SECTORS 65536u

static uint8_t g_io[INSTALL_IO_BYTES] __attribute__((aligned(4096)));
static uint8_t g_cmp[INSTALL_IO_BYTES] __attribute__((aligned(4096)));
static uint8_t g_zero[512] __attribute__((aligned(4096)));

static void inst_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0;
}

static int inst_backend_is_usb(void) {
    const char *b = blk_backend();
    if (!b) return 0;
    return b[0] == 'U' && b[1] == 'S' && b[2] == 'B';
}

static void inst_progress(InstallProgressFn cb, void *ctx, int percent, int stage) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (cb) cb(percent, stage, ctx);
}

static int inst_write_zero(uint32_t lba) {
    for (int i = 0; i < 512; i++) g_zero[i] = 0;
    return ata_write_sector(lba, g_zero);
}

static void inst_fail(uint32_t payload_sectors, uint8_t boot_mode) {
    struct InstallMarker m;
    inst_zero(&m, sizeof(m));
    for (int i = 0; i < 8; i++) m.magic[i] = INSTALL_MAGIC_SETUP[i];
    m.version = INSTALL_MARK_VERSION;
    m.header_size = INSTALL_MARKER_SIZE;
    m.payload_sectors = payload_sectors;
    m.flags = INSTALL_FLAG_FAILED;
    m.boot_mode = boot_mode;

    /* 只让目标盘不可引导，保留已经复制的数据（尤其是完整 SlyzFS），
     * 便于诊断；文件系统头不再清零。 */
    (void)inst_write_zero(0);
    (void)ata_write_sector(INSTALL_MARK_LBA, (const uint8_t *)&m);
    (void)ata_flush();
}

int install_execute(const struct InstallOptions *opt,
                    InstallProgressFn cb, void *ctx) {
    if (!opt || opt->payload_sectors < 6144u) return INST_ERR_MARKER;

    const uint32_t payload = opt->payload_sectors;

    inst_progress(cb, ctx, 2, INST_STAGE_PREP);

    if (!inst_backend_is_usb()) return INST_ERR_SOURCE_BACKEND;
    if (blk_total_sectors() < payload) return INST_ERR_SOURCE_READ;
    if (!ata_disk_present()) return INST_ERR_NO_TARGET;
    if (ata_total_sectors() < INSTALL_MIN_SECTORS ||
        ata_total_sectors() < payload) {
        return INST_ERR_TARGET_SMALL;
    }

    struct InstallMarker m;
    inst_zero(&m, sizeof(m));
    for (int i = 0; i < 8; i++) m.magic[i] = INSTALL_MAGIC_SETUP[i];
    m.version = INSTALL_MARK_VERSION;
    m.header_size = INSTALL_MARKER_SIZE;
    m.payload_sectors = payload;
    m.flags = INSTALL_FLAG_USER_PENDING | INSTALL_FLAG_CONFIG_READY;
    m.boot_mode = opt->boot_mode ? 1 : 0;
    m.timezone = opt->timezone;
    m.lang = opt->lang ? 1 : 0;
    m.region_id = opt->region_id;
    m.payload_end_lba = payload;

    if (!auth_make_password_record(opt->password, m.salt, m.hash, &m.iters)) {
        return INST_ERR_ACCOUNT;
    }
    for (int i = 0; i < 23 && opt->username[i]; i++) m.username[i] = opt->username[i];

    inst_progress(cb, ctx, 5, INST_STAGE_PREP);

    kserial_puts("[INSTALL] payload sectors=");
    kserial_dec32(payload);
    kserial_puts(" target sectors=");
    kserial_dec32(ata_total_sectors());
    kserial_puts("\r\n");

    /* 先让目标盘不可引导，避免中途失败时残留旧系统。 */
    if (!inst_write_zero(0)) return INST_ERR_TARGET_WRITE;

    int last_percent = 5;
    for (uint32_t lba = 0; lba < payload; ) {
        uint32_t n = payload - lba;
        if (n > INSTALL_BUF_SECTORS) n = INSTALL_BUF_SECTORS;

        int ok = blk_read_multi(lba, n, g_io);
        if (!ok) {
            ok = 1;
            for (uint32_t i = 0; i < n; i++) {
                if (!blk_read(lba + i, g_io + i * 512u)) { ok = 0; break; }
            }
        }
        if (!ok) {
            inst_fail(payload, m.boot_mode);
            return INST_ERR_SOURCE_READ;
        }

        if (!ata_write_multi(lba, n, g_io)) {
            inst_fail(payload, m.boot_mode);
            return INST_ERR_TARGET_WRITE;
        }

        lba += n;
        int percent = 5 + (int)((lba * 65u) / payload);
        if (percent != last_percent) {
            last_percent = percent;
            inst_progress(cb, ctx, percent, INST_STAGE_COPY);
        }
    }
    (void)ata_flush();
    kserial_puts("[INSTALL] copy done\r\n");
    inst_progress(cb, ctx, 70, INST_STAGE_VERIFY);

    for (uint32_t lba = 0; lba < payload; ) {
        uint32_t n = payload - lba;
        if (n > INSTALL_BUF_SECTORS) n = INSTALL_BUF_SECTORS;

        if (!blk_read_multi(lba, n, g_io)) {
            int ok = 1;
            for (uint32_t i = 0; i < n; i++) {
                if (!blk_read(lba + i, g_io + i * 512u)) { ok = 0; break; }
            }
            if (!ok) {
                inst_fail(payload, m.boot_mode);
                return INST_ERR_SOURCE_READ;
            }
        }

        if (!ata_read_multi(lba, n, g_cmp)) {
            for (uint32_t i = 0; i < n; i++) {
                if (!ata_read_sector(lba + i, g_cmp + i * 512u)) {
                    inst_fail(payload, m.boot_mode);
                    return INST_ERR_VERIFY;
                }
            }
        }

        uint32_t bytes = n * 512u;
        for (uint32_t i = 0; i < bytes; i++) {
            if (g_cmp[i] != g_io[i]) {
                inst_fail(payload, m.boot_mode);
                return INST_ERR_VERIFY;
            }
        }

        lba += n;
        int percent = 70 + (int)((lba * 20u) / payload);
        inst_progress(cb, ctx, percent, INST_STAGE_VERIFY);
    }

    if (!install_marker_write_target(&m)) {
        inst_fail(payload, m.boot_mode);
        return INST_ERR_MARKER;
    }

    kserial_puts("[INSTALL] verify done, marker written\r\n");
    inst_progress(cb, ctx, 100, INST_STAGE_DONE);
    return INST_OK;
}

int install_apply_first_boot(void) {
    struct InstallMarker m;

    if (!install_marker_setup_present(&m)) {
        if (system_cfg_ready() && install_marker_legacy_gui()) {
            install_marker_clear_boot_disk();
        }
        return 0;
    }

    int ok = 1;
    if ((m.flags & INSTALL_FLAG_USER_PENDING) && m.username[0]) {
        kserial_puts("[INSTALL] first boot: importing user ");
        kserial_puts(m.username);
        kserial_puts("\r\n");
        if (!auth_import_user(m.username, m.salt, m.iters, m.hash)) ok = 0;
    }

    if (ok && system_cfg_ready()) {
        install_marker_clear_boot_disk();
        kserial_puts("[INSTALL] first boot: done, marker cleared\r\n");
    }
    return ok ? 1 : 0;
}
