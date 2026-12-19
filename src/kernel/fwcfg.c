/* ============================================================
 * fwcfg.c - QEMU fw_cfg 只读访问
 * ------------------------------------------------------------
 * 寄存器（I/O 端口）：
 *   0x510  16 位选择器：写入项编号（或 0x19 = 文件目录）
 *   0x511  8 位数据口：读出一个字节，读位置自动递增
 *
 * 文件目录（selector 0x0019）格式：
 *   u32 count
 *   重复 count 次：
 *     u32 size
 *     u16 select
 *     u16 reserved
 *     char name[56]     固定 56 字节，'\0' 结尾
 *
 * 选择器 0x0000 是签名项，内容为 "QEMU" + 版本号。用它判断设备
 * 是否存在：真实硬件上读 0x510 只会得到浮空值（通常是 0xFF）。
 * ============================================================ */

#include <stdint.h>

#include "io.h"
#include "fwcfg.h"

/* 串口诊断：首次探测与目录遍历结果各打一次，
 * 用来区分"设备不存在"与"名字没匹配上"。 */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

#define FWCFG_SEL          0x510
#define FWCFG_DATA         0x511
#define FWCFG_SIGNATURE    0x0000
#define FWCFG_FILE_DIR     0x0019

#define FWCFG_NAME_MAX     56
#define FWCFG_DIR_MAX      512
#define FWCFG_ITEM_MAX     4095

/* -1 = 未探测，0 = 不存在，1 = 可用 */
static int g_fw_state = -1;
static int g_dir_dumped = 0;

static void fw_select(uint16_t sel) {
    outw(FWCFG_SEL, sel);
}

static uint8_t fw_read_u8(void) {
    return inb(FWCFG_DATA);
}

/* fw_cfg 的所有多字节数值都是大端（见 QEMU docs: fw_cfg.txt）。
 * 不能用 inw/inl 直接读：x86 是小端，端口读会得到字节反序的值，
 * 目录 count 会变成 0x03000000 这类天文数字。 */
static uint16_t fw_read_u16(void) {
    uint16_t v = (uint16_t)fw_read_u8();
    v = (uint16_t)((v << 8) | fw_read_u8());
    return v;
}

static uint32_t fw_read_u32(void) {
    uint32_t v = (uint32_t)fw_read_u8();
    v = (v << 8) | (uint32_t)fw_read_u8();
    v = (v << 8) | (uint32_t)fw_read_u8();
    v = (v << 8) | (uint32_t)fw_read_u8();
    return v;
}

int fwcfg_present(void) {
    if (g_fw_state >= 0) return g_fw_state;

    fw_select(FWCFG_SIGNATURE);
    char sig[4];
    sig[0] = (char)fw_read_u8();
    sig[1] = (char)fw_read_u8();
    sig[2] = (char)fw_read_u8();
    sig[3] = (char)fw_read_u8();

    g_fw_state = (sig[0] == 'Q' && sig[1] == 'E' &&
                  sig[2] == 'M' && sig[3] == 'U') ? 1 : 0;

    kserial_puts("[FWCFG] probe ");
    kserial_puts(g_fw_state ? "ok" : "missing");
    kserial_puts(" sig=");
    for (int i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)sig[i];
        uint8_t hi = (uint8_t)((c >> 4) & 0x0F);
        uint8_t lo = (uint8_t)(c & 0x0F);
        kserial_puts(" ");
        kserial_dec32(hi);
        kserial_dec32(lo);
    }
    kserial_puts("\r\n");

    return g_fw_state;
}

int fwcfg_get_string(const char *name, char *out, int cap) {
    if (!name || !name[0] || !out || cap < 2) return -1;
    if (!fwcfg_present()) return -1;

    out[0] = '\0';

    int want_len = 0;
    while (name[want_len]) want_len++;
    if (want_len >= FWCFG_NAME_MAX) return -1;

    fw_select(FWCFG_FILE_DIR);
    uint32_t count = fw_read_u32();
    if (count == 0 || count > FWCFG_DIR_MAX) return -1;

    int dump = !g_dir_dumped;
    if (dump) {
        g_dir_dumped = 1;
        kserial_puts("[FWCFG] dir count=");
        kserial_dec32(count);
        kserial_puts("\r\n");
    }

    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = fw_read_u32();
        uint16_t sel = fw_read_u16();
        (void)fw_read_u16();

        char nm[FWCFG_NAME_MAX];
        for (int k = 0; k < FWCFG_NAME_MAX; k++) nm[k] = (char)fw_read_u8();

        if (dump && i < 24) {
            nm[FWCFG_NAME_MAX - 1] = '\0';
            kserial_puts("[FWCFG]   ");
            kserial_puts(nm);
            kserial_puts(" size=");
            kserial_dec32(size);
            kserial_puts(" sel=");
            kserial_dec32(sel);
            kserial_puts("\r\n");
        }

        int k = 0;
        int eq = 1;
        for (; k < want_len; k++) {
            if (nm[k] != name[k]) { eq = 0; break; }
        }
        if (!eq || nm[k] != '\0') continue;

        if (size == 0 || size > (uint32_t)FWCFG_ITEM_MAX) return -1;

        fw_select(sel);
        int n = 0;
        for (uint32_t b = 0; b < size; b++) {
            uint8_t c = fw_read_u8();
            if (n < cap - 1) out[n++] = (char)c;
        }
        out[n] = '\0';

        /* 宿主侧字符串常带尾部换行；去掉后才是可用的 URL。 */
        while (n > 0) {
            char c = out[n - 1];
            if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
                out[--n] = '\0';
            } else {
                break;
            }
        }
        return n > 0 ? n : -1;
    }

    return -1;
}
