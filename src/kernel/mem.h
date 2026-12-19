/* ============================================================
 * mem.h - 内核堆分配器
 * ------------------------------------------------------------
 * 使用 1MB 以上的物理内存作为堆区（0x100000 起 1MB），
 * 不占用 .bss —— 当前内核 BSS 已接近 640KB 红线，没有空间再放数组。
 * 分配器为 first-fit + 相邻合并，提供总/已用/峰值统计。
 * ============================================================ */

#ifndef MEM_H
#define MEM_H

#include <stdint.h>

/* 初始化堆：在 KHEAP_BASE 处建立一个大空闲块。重复调用无副作用。 */
void mem_init(void);

/* 分配 / 释放。size 为 0 或内存不足返回 0。 */
void *kmalloc(uint32_t size);
void kfree(void *ptr);

/* 带归属标签的分配：标签只参与记账，不改变 first-fit 策略。
 * tag 必须是编译期字符串字面量（块头只存指针，不复制内容），
 * 未标标签的分配统一计入 "misc"。用于定位"谁在涨"，
 * 也让后续按模块做配额/回收时有统一入口。 */
void *kmalloc_tag(uint32_t size, const char *tag);

/* 标签统计快照：按当前占用字节降序写入 out，返回实际条目数。
 * 每条包含 名称 / 当前占用 / 峰值 / 当前块数 / 累计分配 / 累计释放。 */
#define MEM_TAG_NAME_MAX 24
struct MemTagView {
    char     name[MEM_TAG_NAME_MAX];
    uint32_t live_bytes;
    uint32_t peak_bytes;
    uint32_t live_blocks;
    uint32_t allocs;
    uint32_t frees;
};
int  mem_tag_snapshot(struct MemTagView *out, int max);

/* 清零所有标签计数（不影响堆本身，用于"从此刻起看增长"）。 */
void mem_tag_reset(void);

/* 统计信息 */
void mem_stats(uint32_t *total, uint32_t *used, uint32_t *peak,
               uint32_t *allocs, uint32_t *frees, uint32_t *failed);

/* 当前空闲字节数 */
uint32_t mem_free_bytes(void);

/* 堆区物理范围，供内存命令展示 */
uint32_t mem_heap_base(void);
uint32_t mem_heap_size(void);

#endif /* MEM_H */
