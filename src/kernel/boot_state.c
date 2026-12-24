/* ============================================================
 * boot_state.c - 启动状态块实现（裸扇区 LBA17）
 * ------------------------------------------------------------
 * 这一层只做一件事：把"这次启动有没有走到成功盖章"记在一块
 * 512 字节的裸扇区里，让引导器在下一轮启动时能读到。
 *
 * 刻意不使用的东西：
 *   - SlyzFS / VFS / etc\ 下的任何文件：被保护对象不能当计数载体；
 *   - 内存里的静态计数：异常重启会丢掉全部内存状态；
 *   - 表驱动 CRC：1024 字节表对内核 BSS 没必要，位循环在这个
 *     调用频率（每次启动 5~6 次）下开销可以忽略。
 *
 * 与引导器的唯一契约就是 boot_state.h 顶部那张偏移表。任何一方
 * 改动布局都必须同时改另一方，否则 CRC 校验会立刻失败并退化成
 * "全新状态"——不会崩溃，但计数会失真，这是必须避免的。
 * ============================================================ */

#include "boot_state.h"
#include "blk.h"

/* 串口日志原语：定义在 shell.c（kserial_puts 是内核里唯一不依赖
 * tty 的就绪状态、也不走输出钩子的串口出口）。这里只取这两个，
 * 避免为了打几行启动状态把整个 shell.h 拖进来。 */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

/* ---- 扇区内偏移（与 pm.asm 的 BOOT_BLK_* 一一对应） ---- */
#define BS_OFF_MAGIC        0u
#define BS_OFF_CRC          8u
#define BS_OFF_IN_PROGRESS  12u
#define BS_OFF_FAIL_COUNT   13u
#define BS_OFF_HINT_SHOWN   14u
#define BS_OFF_LAST_STAGE   15u
#define BS_OFF_BOOT_SEQ     16u
#define BS_OFF_LAST_FAIL    20u
#define BS_OFF_RECOVERY     21u

/* CRC 覆盖范围：从 boot_in_progress 起到扇区末尾。
 * magic 自身不参与 CRC（magic 就是"这里到底有没有状态块"的判据）。 */
#define BS_CRC_START        12u
#define BS_CRC_LEN          (512u - BS_CRC_START)

/* 引导器 → 内核的快速通道：pm.asm 在跳内核之前把本次的恢复标志
 * 写进低内存。最高位是"这个槽被引导器写过"的标记：UEFI 路径下
 * pm.asm 不运行，槽里是固件残留，不能当有效值。 */
#define BS_RECOVERY_SLOT       0x7D98u
#define BS_RECOVERY_SLOT_VALID 0x80000000u

#define BS_MAGIC_0 'S'
#define BS_MAGIC_1 'L'
#define BS_MAGIC_2 'B'
#define BS_MAGIC_3 'S'
#define BS_MAGIC_4 '1'

static uint8_t g_block[512] __attribute__((aligned(16)));
static int g_loaded = 0;
static int g_valid = 0;
static int g_read_ok = 0;
static int g_recovery = 0;

/* ---------------- 小端读写 ---------------- */

static uint32_t bs_rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void bs_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void bs_memzero(uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

/* ---------------- CRC32（IEEE 802.3，反射多项式） ----------------
 * 与引导器的实现必须完全一致：初始 0xFFFFFFFF、逐位右移、
 * 多项式 0xEDB88320、结果再取反。 */
static uint32_t bs_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ---------------- 内部辅助 ---------------- */

static void bs_write_magic(void) {
    g_block[BS_OFF_MAGIC + 0] = (uint8_t)BS_MAGIC_0;
    g_block[BS_OFF_MAGIC + 1] = (uint8_t)BS_MAGIC_1;
    g_block[BS_OFF_MAGIC + 2] = (uint8_t)BS_MAGIC_2;
    g_block[BS_OFF_MAGIC + 3] = (uint8_t)BS_MAGIC_3;
    g_block[BS_OFF_MAGIC + 4] = (uint8_t)BS_MAGIC_4;
    g_block[BS_OFF_MAGIC + 5] = 0;
    g_block[BS_OFF_MAGIC + 6] = 0;
    g_block[BS_OFF_MAGIC + 7] = 0;
}

static int bs_magic_ok(void) {
    return g_block[BS_OFF_MAGIC + 0] == (uint8_t)BS_MAGIC_0 &&
           g_block[BS_OFF_MAGIC + 1] == (uint8_t)BS_MAGIC_1 &&
           g_block[BS_OFF_MAGIC + 2] == (uint8_t)BS_MAGIC_2 &&
           g_block[BS_OFF_MAGIC + 3] == (uint8_t)BS_MAGIC_3 &&
           g_block[BS_OFF_MAGIC + 4] == (uint8_t)BS_MAGIC_4;
}

/* 构造一份"全新状态"：magic 正确、计数全零。
 * 这只发生在首次启动、扇区被擦除、或引导器与内核布局不一致时。 */
static void bs_make_fresh(void) {
    bs_memzero(g_block, 512);
    bs_write_magic();
    g_block[BS_OFF_IN_PROGRESS] = 0;
    g_block[BS_OFF_FAIL_COUNT] = 0;
    g_block[BS_OFF_HINT_SHOWN] = 0;
    g_block[BS_OFF_LAST_STAGE] = BOOT_STAGE_NONE;
    bs_wr32(&g_block[BS_OFF_BOOT_SEQ], 0);
    g_block[BS_OFF_LAST_FAIL] = BOOT_STAGE_NONE;
    g_block[BS_OFF_RECOVERY] = 0;
}

/* 把内存里的状态块写回裸扇区。
 * flush=1 时必须刷到介质：盖章这类"下次启动要看到"的写入，
 * 落在设备写缓存里等于没写（异常断电就丢）。 */
static int bs_store(int flush) {
    bs_wr32(&g_block[BS_OFF_CRC], bs_crc32(&g_block[BS_CRC_START], BS_CRC_LEN));

    if (!blk_present()) {
        kserial_puts("[BOOT] state store skipped: no block device\r\n");
        return 0;
    }

    if (!blk_write(BOOT_STATE_LBA, g_block)) {
        kserial_puts("[BOOT] state store failed (write)\r\n");
        return 0;
    }
    if (flush && !blk_flush()) {
        kserial_puts("[BOOT] state store failed (flush)\r\n");
        return 0;
    }
    return 1;
}

/* ---------------- 对外接口 ---------------- */

const char *boot_stage_name(uint8_t stage) {
    switch (stage) {
    case BOOT_STAGE_NONE:     return "none";
    case BOOT_STAGE_EARLY:    return "early-bootloader";
    case BOOT_STAGE_KERNEL:   return "kernel-entry";
    case BOOT_STAGE_STORAGE:  return "storage-ready";
    case BOOT_STAGE_FS:       return "filesystem";
    case BOOT_STAGE_SERVICES: return "services";
    case BOOT_STAGE_LOGIN:    return "login";
    case BOOT_STAGE_RECOVERY: return "recovery";
    default:                  return "unknown";
    }
}

int boot_state_load(void) {
    g_loaded = 1;
    g_valid = 0;
    g_read_ok = 0;

    /* 先取引导器的快速通道标志。它不依赖任何块设备，即使下面的
     * 扇区读失败也能正确进入恢复环境。 */
    {
        uint32_t slot = *(volatile uint32_t *)(uintptr_t)BS_RECOVERY_SLOT;
        if ((slot & BS_RECOVERY_SLOT_VALID) != 0u) {
            g_recovery = (int)(slot & 1u);
        } else {
            g_recovery = 0;
        }
    }

    if (!blk_present()) {
        kserial_puts("[BOOT] state unavailable: no block device\r\n");
        bs_make_fresh();
        return 0;
    }

    if (!blk_read(BOOT_STATE_LBA, g_block)) {
        kserial_puts("[BOOT] state read failed, treating as fresh\r\n");
        bs_make_fresh();
        return 0;
    }
    g_read_ok = 1;

    if (!bs_magic_ok()) {
        kserial_puts("[BOOT] state magic mismatch, treating as fresh\r\n");
        bs_make_fresh();
        return 0;
    }

    {
        uint32_t stored = bs_rd32(&g_block[BS_OFF_CRC]);
        uint32_t calc = bs_crc32(&g_block[BS_CRC_START], BS_CRC_LEN);
        if (stored != calc) {
            kserial_puts("[BOOT] state crc mismatch, treating as fresh\r\n");
            bs_make_fresh();
            return 0;
        }
    }

    g_valid = 1;
    if (g_block[BS_OFF_RECOVERY] != 0u) g_recovery = 1;

    kserial_puts("[BOOT] state loaded: seq=");
    kserial_dec32(bs_rd32(&g_block[BS_OFF_BOOT_SEQ]));
    kserial_puts(" fails=");
    kserial_dec32((uint32_t)g_block[BS_OFF_FAIL_COUNT]);
    kserial_puts(" recovery=");
    kserial_dec32((uint32_t)(g_recovery ? 1u : 0u));
    kserial_puts("\r\n");
    return 1;
}

int boot_recovery_mode(void) {
    if (!g_loaded) boot_state_load();
    return g_recovery;
}

int boot_state_set_stage(uint8_t stage) {
    if (!g_loaded) boot_state_load();

    g_block[BS_OFF_LAST_STAGE] = stage;

    int ok = bs_store(0);
    kserial_puts("[BOOT] stage=");
    kserial_puts(boot_stage_name(stage));
    kserial_puts(ok ? " saved\r\n" : " not-saved\r\n");
    return ok;
}

void boot_mark_ok(void) {
    if (!g_loaded) boot_state_load();

    g_block[BS_OFF_IN_PROGRESS] = 0;
    g_block[BS_OFF_FAIL_COUNT] = 0;
    g_block[BS_OFF_HINT_SHOWN] = 0;
    g_block[BS_OFF_RECOVERY] = 0;
    g_block[BS_OFF_LAST_STAGE] = BOOT_STAGE_LOGIN;
    g_recovery = 0;

    if (bs_store(1)) {
        kserial_puts("[BOOT] boot marked ok (counters cleared)\r\n");
    } else {
        kserial_puts("[BOOT] boot mark failed: counters stay on disk\r\n");
    }
}

void boot_mark_recovery_ok(void) {
    if (!g_loaded) boot_state_load();

    /* 刻意保留 fail_count：退出恢复环境后 reboot 不会变成"又在
     * 正常启动里崩三次"，只有显式的 reboot 命令才清零。 */
    g_block[BS_OFF_IN_PROGRESS] = 0;
    g_block[BS_OFF_HINT_SHOWN] = 0;
    g_block[BS_OFF_RECOVERY] = 0;
    g_block[BS_OFF_LAST_STAGE] = BOOT_STAGE_RECOVERY;
    g_recovery = 0;

    if (bs_store(1)) {
        kserial_puts("[BOOT] recovery marked ready (fail_count kept)\r\n");
    } else {
        kserial_puts("[BOOT] recovery mark failed\r\n");
    }
}

int boot_state_clear_failures(void) {
    if (!g_loaded) boot_state_load();

    g_block[BS_OFF_IN_PROGRESS] = 0;
    g_block[BS_OFF_FAIL_COUNT] = 0;
    g_block[BS_OFF_HINT_SHOWN] = 0;
    g_block[BS_OFF_RECOVERY] = 0;
    g_block[BS_OFF_LAST_FAIL] = BOOT_STAGE_NONE;
    g_block[BS_OFF_LAST_STAGE] = BOOT_STAGE_NONE;
    g_recovery = 0;

    int ok = bs_store(1);
    kserial_puts(ok ? "[BOOT] failure counters cleared\r\n"
                    : "[BOOT] failure counters clear failed\r\n");
    return ok;
}

void boot_state_info(struct BootStateInfo *out) {
    if (!out) return;
    if (!g_loaded) boot_state_load();

    out->loaded             = g_loaded;
    out->valid              = g_valid;
    out->read_ok            = g_read_ok;
    out->boot_in_progress   = g_block[BS_OFF_IN_PROGRESS];
    out->fail_count         = g_block[BS_OFF_FAIL_COUNT];
    out->hint_shown         = g_block[BS_OFF_HINT_SHOWN];
    out->last_stage         = g_block[BS_OFF_LAST_STAGE];
    out->last_fail_stage    = g_block[BS_OFF_LAST_FAIL];
    out->recovery_requested = g_block[BS_OFF_RECOVERY];
    out->boot_seq           = bs_rd32(&g_block[BS_OFF_BOOT_SEQ]);
    out->crc_stored         = bs_rd32(&g_block[BS_OFF_CRC]);
    out->crc_calc           = bs_crc32(&g_block[BS_CRC_START], BS_CRC_LEN);
}
