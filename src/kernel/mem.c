/* ============================================================
 * mem.c - 内核堆分配器（first-fit + 相邻块合并）
 * ------------------------------------------------------------
 * 堆区固定在 0x400000（4MB）起 6MB。选择该位置的原因：
 *   1. 内核镜像在 1MB..3MB，栈顶在 0x3FF000，1MB 以下被引导代码
 *      与 VGA/BIOS 区占用，4MB 起是首个不被任何镜像段使用的大块；
 *   2. 传统 PC 的 1MB 以上一定是可用 RAM（E820 type 1），
 *      不需要引入完整内存探测即可安全使用；
 *   3. 不占用 .bss，ACPICA 的命名空间/表缓冲需要多 MB 连续堆，
 *      放在静态段会把 kernel.bin 撑爆。
 * 堆上限 0xA00000 紧邻 VBE backbuffer（0xA00000），两者都不越界。
 *
 * 记账：每个块头额外保存一个归属标签指针（字符串字面量，不复制），
 * 分配/释放时按标签累计占用、峰值与块数。格式化采样时直接遍历
 * 块链表核对，因此既能看"谁在涨"，也能发现记账与真实占用不一致。
 * ============================================================ */

#include "mem.h"

#define KHEAP_BASE   0x400000u
#define KHEAP_SIZE   (6u * 1024u * 1024u)
#define MEM_ALIGN    8u

/* 标签表容量：GUI 侧模块 + 内核子系统 + 兜底 misc，24 个足够。
 * 表满后新标签并入 "misc"，绝不因为记账而让分配失败。 */
#define MEM_TAG_MAX  24

struct MemBlock {
    uint32_t size;              /* 数据区字节数（不含块头） */
    uint32_t free;              /* 1 = 未使用 */
    struct MemBlock *next;
    const char *tag;            /* 归属标签：指向字符串字面量 */
};

struct MemTagSlot {
    char     name[MEM_TAG_NAME_MAX];
    uint32_t live_bytes;
    uint32_t peak_bytes;
    uint32_t live_blocks;
    uint32_t allocs;
    uint32_t frees;
};

static struct MemBlock *g_head = 0;
static int g_initialized = 0;

static uint32_t g_total = 0;
static uint32_t g_used = 0;
static uint32_t g_peak = 0;
static uint32_t g_allocs = 0;
static uint32_t g_frees = 0;
static uint32_t g_failed = 0;

static struct MemTagSlot g_tags[MEM_TAG_MAX];
static int g_tag_count = 0;

static uint32_t mem_align_up(uint32_t value) {
    return (value + MEM_ALIGN - 1u) & ~(MEM_ALIGN - 1u);
}

/* ---- 标签表：字符串按内容比较，不依赖 libc ---- */

static int mem_streq(const char *a, const char *b) {
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static void mem_strcpy_n(char *dst, const char *src, int cap) {
    int i = 0;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 查找标签槽。create = 0 时只查不建，供释放路径使用；
 * 表满时统一回落到 0 号 "misc"，保证记账永不影响分配。 */
static int mem_tag_index(const char *tag, int create) {
    if (!tag || !tag[0]) tag = "misc";

    for (int i = 0; i < g_tag_count; i++) {
        if (mem_streq(g_tags[i].name, tag)) return i;
    }
    if (!create || g_tag_count >= MEM_TAG_MAX) return 0;

    int i = g_tag_count++;
    mem_strcpy_n(g_tags[i].name, tag, MEM_TAG_NAME_MAX);
    return i;
}

void mem_init(void) {
    if (g_initialized) return;

    g_head = (struct MemBlock *)(uintptr_t)KHEAP_BASE;
    g_head->size = KHEAP_SIZE - (uint32_t)sizeof(struct MemBlock);
    g_head->free = 1;
    g_head->next = 0;
    g_head->tag = "misc";

    g_total = KHEAP_SIZE;
    g_used = 0;
    g_peak = 0;
    g_allocs = 0;
    g_frees = 0;
    g_failed = 0;

    for (int i = 0; i < MEM_TAG_MAX; i++) {
        g_tags[i].name[0] = '\0';
        g_tags[i].live_bytes = 0;
        g_tags[i].peak_bytes = 0;
        g_tags[i].live_blocks = 0;
        g_tags[i].allocs = 0;
        g_tags[i].frees = 0;
    }
    g_tag_count = 0;
    mem_tag_index("misc", 1);

    g_initialized = 1;
}

/* 实际的 first-fit 分配。tag 已保证非空。 */
static void *mem_alloc(uint32_t size, const char *tag) {
    if (!g_initialized) mem_init();
    if (size == 0) return 0;

    uint32_t need = mem_align_up(size);

    struct MemBlock *block = g_head;
    while (block) {
        if (block->free && block->size >= need) {
            /* 如果剩余空间够放一个新块头 + 最小数据，就分裂 */
            if (block->size >= need + (uint32_t)sizeof(struct MemBlock) + MEM_ALIGN) {
                struct MemBlock *split =
                    (struct MemBlock *)((uint8_t *)block + sizeof(struct MemBlock) + need);
                split->size = block->size - need - (uint32_t)sizeof(struct MemBlock);
                split->free = 1;
                split->next = block->next;
                split->tag = "misc";

                block->size = need;
                block->next = split;
            }

            block->free = 0;
            block->tag = tag;

            uint32_t charged = block->size + (uint32_t)sizeof(struct MemBlock);
            g_used += charged;
            g_allocs++;
            if (g_used > g_peak) g_peak = g_used;

            int ti = mem_tag_index(tag, 1);
            g_tags[ti].live_bytes += charged;
            g_tags[ti].live_blocks++;
            g_tags[ti].allocs++;
            if (g_tags[ti].live_bytes > g_tags[ti].peak_bytes) {
                g_tags[ti].peak_bytes = g_tags[ti].live_bytes;
            }

            return (uint8_t *)block + sizeof(struct MemBlock);
        }
        block = block->next;
    }

    g_failed++;
    return 0;
}

void *kmalloc(uint32_t size) {
    return mem_alloc(size, "misc");
}

void *kmalloc_tag(uint32_t size, const char *tag) {
    return mem_alloc(size, (tag && tag[0]) ? tag : "misc");
}

void kfree(void *ptr) {
    if (!ptr || !g_initialized) return;

    struct MemBlock *target =
        (struct MemBlock *)((uint8_t *)ptr - sizeof(struct MemBlock));
    if (target->free) return;   /* 重复释放保护 */

    uint32_t charged = target->size + (uint32_t)sizeof(struct MemBlock);

    int ti = mem_tag_index(target->tag, 0);
    g_tags[ti].frees++;
    if (g_tags[ti].live_blocks > 0) g_tags[ti].live_blocks--;
    g_tags[ti].live_bytes =
        g_tags[ti].live_bytes > charged ? g_tags[ti].live_bytes - charged : 0;

    target->free = 1;
    target->tag = "misc";
    g_used = g_used > charged ? g_used - charged : 0;
    g_frees++;

    /* 向后合并连续空闲块 */
    struct MemBlock *block = g_head;
    while (block) {
        if (block->free && block->next && block->next->free) {
            block->size += (uint32_t)sizeof(struct MemBlock) + block->next->size;
            block->next = block->next->next;
            continue;   /* 合并后可能还能继续合并 */
        }
        block = block->next;
    }
}

int mem_tag_snapshot(struct MemTagView *out, int max) {
    if (!g_initialized) mem_init();
    if (!out || max <= 0) return 0;

    int n = 0;
    for (int i = 0; i < g_tag_count; i++) {
        if (g_tags[i].name[0] == '\0') continue;

        struct MemTagView cur;
        mem_strcpy_n(cur.name, g_tags[i].name, MEM_TAG_NAME_MAX);
        cur.live_bytes = g_tags[i].live_bytes;
        cur.peak_bytes = g_tags[i].peak_bytes;
        cur.live_blocks = g_tags[i].live_blocks;
        cur.allocs = g_tags[i].allocs;
        cur.frees = g_tags[i].frees;

        /* 最多输出 max 条：表满时只有比末位更大才挤进去 */
        if (n >= max) {
            if (!(cur.live_bytes > out[max - 1].live_bytes)) continue;
            n = max - 1;
        }

        /* 按当前占用降序插入；占用相同则累计分配多的在前 */
        int pos = n;
        while (pos > 0) {
            if (out[pos - 1].live_bytes > cur.live_bytes) break;
            if (out[pos - 1].live_bytes == cur.live_bytes &&
                out[pos - 1].allocs >= cur.allocs) break;
            out[pos] = out[pos - 1];
            pos--;
        }
        out[pos] = cur;
        if (n < max) n++;
    }
    return n;
}

void mem_tag_reset(void) {
    if (!g_initialized) mem_init();

    for (int i = 0; i < g_tag_count; i++) {
        g_tags[i].live_bytes = 0;
        g_tags[i].peak_bytes = 0;
        g_tags[i].live_blocks = 0;
        g_tags[i].allocs = 0;
        g_tags[i].frees = 0;
    }
}

void mem_stats(uint32_t *total, uint32_t *used, uint32_t *peak,
               uint32_t *allocs, uint32_t *frees, uint32_t *failed) {
    if (!g_initialized) mem_init();
    if (total) *total = g_total;
    if (used) *used = g_used;
    if (peak) *peak = g_peak;
    if (allocs) *allocs = g_allocs;
    if (frees) *frees = g_frees;
    if (failed) *failed = g_failed;
}

uint32_t mem_free_bytes(void) {
    if (!g_initialized) mem_init();
    return g_total > g_used ? g_total - g_used : 0;
}

uint32_t mem_heap_base(void) {
    return KHEAP_BASE;
}

uint32_t mem_heap_size(void) {
    return KHEAP_SIZE;
}
