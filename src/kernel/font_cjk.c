/* ============================================================
 * font_cjk.c - 分页式 CJK 点阵字库加载器与字形缓存
 * ------------------------------------------------------------
 * 内存模型（恒定占用，与字库大小无关）：
 *   - 索引表： count × 12B，连续物理页，常驻；
 *   - 字形缓存：512 组 × 4 路 × 396B，连续物理页；
 *   - 文件句柄：常开，避免每次字形 miss 都重新解析 MFT。
 *
 * 渲染路径只有两种分支：命中缓存（纯内存拷贝）或 miss 后一次
 * seek + read。SlyzFS 的 4KB 页缓存会把相邻字形一起带入，
 * 因此连续文本的 miss 成本远低于逐字读盘。
 *
 * 与 Windows 的对应关系：字体文件 = 只读数据源；索引 = 字体
 * 目录缓存；字形槽 = glyph cache；常开句柄 = section handle。
 * ============================================================ */

#include <stdint.h>

#include "font_cjk.h"
#include "vm.h"
#include "task.h"
#include "sched.h"

/* 与其它模块一致：SlyzFS 目录项布局由 slyzfs2_bridge.c 定义。 */
#pragma pack(push, 1)
struct HanDirEntry {
    uint8_t  type;
    uint8_t  flags;
    uint16_t name_len;
    char     name[256];
    uint32_t size;
    uint32_t start_lba;
    uint32_t created_ts;
    uint32_t modified_ts;
    uint16_t mode;
    uint8_t  uid;
    uint8_t  gid;
};
#pragma pack(pop)

extern int   slyzfs_stat(const char *path, struct HanDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_seek(void *fh, uint32_t offset);
extern void  slyzfs_close(void *fh);
extern void  kserial_puts(const char *s);
extern void  kserial_dec32(uint32_t v);

#define HAN_HEADER_SIZE   64u
#define HAN_INDEX_ENTRY   12u
#define HAN_INDEX_MAX     (8u * 1024u * 1024u)
#define HAN_CACHE_SETS    512u
#define HAN_CACHE_WAYS    4u
#define HAN_CACHE_SLOTS   (HAN_CACHE_SETS * HAN_CACHE_WAYS)
#define HAN_RETRY_TICKS   2048u

struct HanSlot {
    uint32_t code;
    uint32_t stamp;
    uint16_t rows;                 /* 32 或 48 */
    uint16_t used;
    uint32_t bits[FONT_CJK_HI_PX * 2u];
};

static uint8_t        *g_index;      /* 索引原始字节（连续物理页） */
static uint32_t        g_count;
static uint32_t        g_data_off;
static uint32_t        g_data_size;
static struct HanSlot *g_cache;
static uint32_t        g_stamp;
static void           *g_fh;
static int             g_state;      /* 0 未尝试, 1 成功, -1 永久失败, -2 暂时失败 */
static const char     *g_error = "";
static uint32_t        g_retry_ticks;

/* ---------------- 小工具 ---------------- */

static uint16_t han_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t han_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 标准 CRC-32（0xEDB88320），半字节表；只在加载时校验索引区。 */
static const uint32_t han_crc_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

static uint32_t han_crc32(const uint8_t *data, uint32_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        c ^= (uint32_t)data[i];
        c = (c >> 4) ^ han_crc_nibble[c & 15u];
        c = (c >> 4) ^ han_crc_nibble[c & 15u];
    }
    return c ^ 0xFFFFFFFFu;
}

static int han_fail(int state, const char *why) {
    g_state = state;
    g_error = why;
    kserial_puts("[font] ");
    kserial_puts(FONT_CJK_PATH);
    kserial_puts(": ");
    kserial_puts(why);
    kserial_puts("\r\n");
    return state;
}

/* ---------------- 索引 ---------------- */

static uint32_t han_index_code(uint32_t i) {
    return han_rd32(g_index + i * HAN_INDEX_ENTRY);
}

static uint16_t han_index_flags(uint32_t i) {
    return han_rd16(g_index + i * HAN_INDEX_ENTRY + 4u);
}

static uint32_t han_index_offset(uint32_t i) {
    return han_rd32(g_index + i * HAN_INDEX_ENTRY + 8u);
}

static int han_lookup(uint32_t cp) {
    int lo = 0;
    int hi = (int)g_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        uint32_t v = han_index_code((uint32_t)mid);
        if (v == cp) return mid;
        if (v < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* ---------------- 字形缓存 ---------------- */

static struct HanSlot *han_cache_slot(uint32_t cp, int hi) {
    uint32_t set = (cp * 2654435761u) & (HAN_CACHE_SETS - 1u);
    struct HanSlot *base = &g_cache[set * HAN_CACHE_WAYS];
    uint16_t want = hi ? FONT_CJK_HI_PX : FONT_CJK_W;

    struct HanSlot *victim = &base[0];
    for (uint32_t w = 0; w < HAN_CACHE_WAYS; w++) {
        if (base[w].used && base[w].code == cp && base[w].rows == want) {
            base[w].stamp = ++g_stamp;
            return &base[w];
        }
        if (!base[w].used) {
            victim = &base[w];
            break;
        }
        if (base[w].stamp < victim->stamp) victim = &base[w];
    }
    return victim;
}

static int han_read_glyph(struct HanSlot *slot, uint32_t cp, int idx, int hi) {
    if (idx < 0) return 0;
    int has_hi = (han_index_flags((uint32_t)idx) & 1u) != 0;
    if (hi && !has_hi) return 0;

    uint32_t len = hi ? FONT_CJK_GLYPH_HI : FONT_CJK_GLYPH_LO;
    uint32_t off = g_data_off + han_index_offset((uint32_t)idx) +
                   (hi ? FONT_CJK_GLYPH_LO : 0u);
    if (off + len > g_data_off + g_data_size) return 0;

    if (!slyzfs_seek(g_fh, off)) return 0;
    uint32_t got = 0;
    uint8_t *dst = (uint8_t *)slot->bits;
    while (got < len) {
        int n = slyzfs_read(g_fh, dst + got, (int)(len - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    if (got != len) return 0;

    slot->code = cp;
    slot->rows = hi ? FONT_CJK_HI_PX : FONT_CJK_W;
    slot->used = 1;
    slot->stamp = ++g_stamp;
    return 1;
}

static struct HanSlot *han_glyph(uint32_t cp, int want_hi) {
    if (g_state == 0 || g_state == -2) (void)font_cjk_ensure();
    if (g_state != 1) return 0;

    int idx = han_lookup(cp);
    if (idx < 0) return 0;
    int hi = want_hi && (han_index_flags((uint32_t)idx) & 1u) != 0;

    uint16_t want = hi ? FONT_CJK_HI_PX : FONT_CJK_W;
    struct HanSlot *slot = han_cache_slot(cp, hi);
    if (slot->used && slot->code == cp && slot->rows == want) {
        slot->stamp = ++g_stamp;
        return slot;
    }
    if (!han_read_glyph(slot, cp, idx, hi)) {
        slot->used = 0;
        return 0;
    }
    return slot;
}

/* ---------------- 加载 ---------------- */

int font_cjk_load(const char *path) {
    if (g_state == 1) return 0;
    if (g_state == -1) return -1;
    if (!path || !path[0]) return han_fail(-1, "empty path");

    struct HanDirEntry ent;
    if (!slyzfs_stat(path, &ent)) {
        return han_fail(-2, "not found");
    }
    if (ent.type == 0x02) return han_fail(-1, "is a directory");
    if (ent.size < HAN_HEADER_SIZE || ent.size > FONT_CJK_FILE_MAX) {
        return han_fail(-2, "bad file size");
    }

    void *fh = slyzfs_open(path, "r");
    if (!fh) return han_fail(-2, "open failed");

    uint8_t hdr[HAN_HEADER_SIZE];
    uint32_t got = 0;
    while (got < HAN_HEADER_SIZE) {
        int n = slyzfs_read(fh, hdr + got, (int)(HAN_HEADER_SIZE - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    if (got != HAN_HEADER_SIZE) {
        slyzfs_close(fh);
        return han_fail(-4, "short header");
    }
    if (hdr[0] != 'S' || hdr[1] != 'F' || hdr[2] != 'O' || hdr[3] != 'N') {
        slyzfs_close(fh);
        return han_fail(-2, "bad magic");
    }
    uint16_t version = han_rd16(hdr + 4);
    uint16_t cell_lo = han_rd16(hdr + 8);
    uint16_t cell_hi = han_rd16(hdr + 10);
    uint32_t count = han_rd32(hdr + 12);
    uint32_t index_off = han_rd32(hdr + 16);
    uint32_t index_size = han_rd32(hdr + 20);
    uint32_t data_off = han_rd32(hdr + 24);
    uint32_t data_size = han_rd32(hdr + 28);
    uint32_t index_crc = han_rd32(hdr + 32);

    if (version != 2) {
        slyzfs_close(fh);
        return han_fail(-2, "unsupported version");
    }
    if (cell_lo != FONT_CJK_W || cell_hi != FONT_CJK_HI_PX) {
        slyzfs_close(fh);
        return han_fail(-2, "cell size mismatch");
    }
    if (count == 0 || count > 200000u) {
        slyzfs_close(fh);
        return han_fail(-2, "bad glyph count");
    }
    if (index_off != HAN_HEADER_SIZE) {
        slyzfs_close(fh);
        return han_fail(-2, "bad index offset");
    }
    if (index_size != count * HAN_INDEX_ENTRY || index_size > HAN_INDEX_MAX) {
        slyzfs_close(fh);
        return han_fail(-2, "bad index size");
    }
    if (data_off != index_off + index_size) {
        slyzfs_close(fh);
        return han_fail(-2, "bad data offset");
    }
    if (data_size == 0 || (uint32_t)ent.size < data_off + data_size) {
        slyzfs_close(fh);
        return han_fail(-2, "truncated file");
    }

    if (!vm_ready()) {
        slyzfs_close(fh);
        return han_fail(-2, "vm not ready");
    }

    uint32_t index_phys = vm_alloc_phys_bytes(index_size);
    if (!index_phys) {
        slyzfs_close(fh);
        return han_fail(-3, "no memory for index");
    }
    uint32_t cache_bytes = (uint32_t)sizeof(struct HanSlot) * HAN_CACHE_SLOTS;
    uint32_t cache_phys = vm_alloc_phys_bytes(cache_bytes);
    if (!cache_phys) {
        vm_free_phys_bytes(index_phys, index_size);
        slyzfs_close(fh);
        return han_fail(-3, "no memory for glyph cache");
    }

    if (!slyzfs_seek(fh, index_off)) {
        vm_free_phys_bytes(cache_phys, cache_bytes);
        vm_free_phys_bytes(index_phys, index_size);
        slyzfs_close(fh);
        return han_fail(-4, "seek index failed");
    }
    uint8_t *index = (uint8_t *)(uintptr_t)index_phys;
    got = 0;
    while (got < index_size) {
        int n = slyzfs_read(fh, index + got, (int)(index_size - got));
        if (n <= 0) break;
        got += (uint32_t)n;

        /* 索引区可能有数 MB（二十万字形 × 12B），逐块读取要经过
         * 文件服务 RPC；加载发生在 GUI 启动阶段，整段独占 CPU 会
         * 直接表现为首屏卡顿。每跨过 256KB 边界交还一次时间片，
         * 让登录动画/桌面绘制拿到完整切片。任务系统未就绪时
         * task_current() 为 0，跳过让出，早期调用行为不变。 */
        if ((got & 0x3FFFFu) < (uint32_t)n && task_current()) sched_yield_now();
    }
    if (got != index_size) {
        vm_free_phys_bytes(cache_phys, cache_bytes);
        vm_free_phys_bytes(index_phys, index_size);
        slyzfs_close(fh);
        return han_fail(-4, "short index");
    }
    if (han_crc32(index, index_size) != index_crc) {
        vm_free_phys_bytes(cache_phys, cache_bytes);
        vm_free_phys_bytes(index_phys, index_size);
        slyzfs_close(fh);
        return han_fail(-5, "index crc mismatch");
    }

    struct HanSlot *cache = (struct HanSlot *)(uintptr_t)cache_phys;
    __builtin_memset(cache, 0, cache_bytes);

    g_index = index;
    g_count = count;
    g_data_off = data_off;
    g_data_size = data_size;
    g_cache = cache;
    g_stamp = 1;
    g_fh = fh;
    g_state = 1;
    g_error = "";

    kserial_puts("[font] ");
    kserial_dec32(count);
    kserial_puts(" glyphs, index ");
    kserial_dec32(index_size);
    kserial_puts("B, cache ");
    kserial_dec32(cache_bytes);
    kserial_puts("B\r\n");
    return 0;
}

int font_cjk_ensure(void) {
    if (g_state == 1) return 0;
    if (g_state == -1) return -1;
    if (g_state == -2) {
        if (++g_retry_ticks < HAN_RETRY_TICKS) return -1;
        g_retry_ticks = 0;
    }
    return font_cjk_load(FONT_CJK_PATH);
}

int font_cjk_loaded(void) {
    return g_state == 1;
}

int font_cjk_count(void) {
    return g_state == 1 ? (int)g_count : 0;
}

const char *font_cjk_error(void) {
    return g_error;
}

/* ---------------- 对外查询 ---------------- */

const uint32_t *font_cjk_bitmap(uint32_t cp) {
    struct HanSlot *slot = han_glyph(cp, 0);
    if (!slot) return 0;
    return slot->bits;
}

const uint32_t *font_cjk_bitmap_hi(uint32_t cp) {
    struct HanSlot *slot = han_glyph(cp, 1);
    if (!slot) return 0;
    return slot->bits;
}

int font_cjk_index(uint16_t cp) {
    if (g_state == 0 || g_state == -2) (void)font_cjk_ensure();
    if (g_state != 1) return -1;
    return han_lookup((uint32_t)cp);
}

uint32_t font_cjk_row(int idx, int row) {
    if (g_state != 1 || idx < 0 || (uint32_t)idx >= g_count) return 0;
    if (row < 0 || row >= FONT_CJK_H) return 0;
    struct HanSlot *slot = han_glyph(han_index_code((uint32_t)idx), 0);
    if (!slot) return 0;
    return slot->bits[row];
}
