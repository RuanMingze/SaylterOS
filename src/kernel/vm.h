#ifndef VM_H
#define VM_H

#include <stdint.h>

/* ============================================================
 * vm.h - 4KB 分页 / 虚拟内存 / 按需分页 / swap
 * ------------------------------------------------------------
 * 设计要点：
 *   1. 引导阶段（pm.asm）建立的 4GB 恒等映射全部使用 2MB 大页，
 *      大页无法表达"单页不存在"，因此按需分页区在启用时必须先把
 *      对应 PD 项拆成 4KB 页表。
 *   2. 按需分页区是一个独立的虚拟地址窗口（默认 0x20000000），
 *      物理页来自 24MB 以上的空闲 RAM 帧池，二者完全解耦。
 *   3. 缺页处理走 #PF 专用入口：pm.asm 保存现场后调用
 *      page_fault_handler()，返回 1 表示已修复，iretq 继续执行。
 *   4. 物理驻留页数受配额约束（默认 1536 页 = 6MB）。达到配额时
 *      按二次机会（clock）算法换出到 swap 文件，而不是直接 OOM。
 * ============================================================ */

#define VM_PAGE_SIZE          4096u
#define VM_DEMAND_BASE        0x20000000u
#define VM_DEMAND_PAGES       4096u        /* 16MB 按需分页窗口 */
#define VM_RESIDENT_LIMIT     2048u        /* 默认驻留配额（8MB） */
#define VM_SWAP_SLOTS         4096u        /* pagefile 容量 4096 个 4KB 槽（16MB） */

/* 初始化：探测 RAM、建立帧池、拆分按需区页表、挂载 pagefile。
 * 必须在 SlyzFS 挂载之后、登录之前调用（swap 文件创建需要 root 身份）。 */
void vm_init(void);

/* #PF C 侧处理函数。fault_addr 取自 CR2，error_code 为 CPU 压栈的错误码，
 * rip 为触发缺页的指令地址。返回 1 = 已修复可续跑，0 = 致命。 */
int page_fault_handler(uint64_t fault_addr, uint64_t error_code, uint64_t rip);

/* 供 shell 使用的查询与操作接口 */
int vm_ready(void);
void vm_dump(void);
void vm_dump_swap(void);
int vm_selftest(void);
int vm_set_resident_limit(uint32_t pages);
uint32_t vm_demand_pages(void);
uint32_t vm_resident_pages(void);
uint32_t vm_fault_count(void);
uint32_t vm_swapout_count(void);
uint32_t vm_swapin_count(void);

/* 设备信息 / 任务管理器使用的只读查询 */
uint64_t vm_total_ram(void);
void     vm_frame_stats(uint32_t *total, uint32_t *free_frames, uint32_t *resident);
uint32_t vm_swap_slots_used(void);
uint32_t vm_swap_slot_capacity(void);

/* 连续物理页分配（恒等映射，返回值可直接当指针用）。
 * 图片解码这类远超内核堆容量（6MB）的大缓冲走这里；物理页不进
 * 按需分页统计，也不参与 swap。bytes 不能为 0，分配失败返回 0。 */
uint32_t vm_alloc_phys_bytes(uint32_t bytes);
void     vm_free_phys_bytes(uint32_t phys, uint32_t bytes);

/* ============================================================
 * 进程地址空间支持（Phase 0）
 * ------------------------------------------------------------
 * 每个进程拥有独立 PML4：PML4[0] 共享内核恒等映射（U/S=0），
 * 用户代码/数据/堆/栈放在独立的高半区窗口（PML4[128] 起），
 * 页表项 U/S=1。这样用户态无法读写内核页，也看不到其他进程。
 * 所有页表页与用户页都来自 4KB 帧池，进程销毁时完整回收。
 * ============================================================ */

#define VM_MAP_PRESENT 0x001ull
#define VM_MAP_WRITE   0x002ull
#define VM_MAP_USER    0x004ull
#define VM_MAP_PWT     0x008ull   /* 写穿透：帧缓冲等 MMIO 映射使用 */
#define VM_MAP_PCD     0x010ull   /* 禁止缓存 */

/* 从帧池分配/释放单个 4KB 物理帧（返回物理地址，0 = 失败）。 */
uint32_t vm_frame_alloc(void);
void     vm_frame_free(uint32_t phys);
void     vm_zero_frame(uint32_t phys);

/* 引导页表根（0x70000）。 */
uint32_t vm_kernel_pml4_phys(void);

/* 克隆内核 PML4：新页表共享全部内核映射（含 4GB 恒等映射与按需区），
 * 用户窗口保持为空。失败返回 0。 */
uint32_t vm_clone_kernel_pml4(void);

/* 在指定页表中把 va 映射到 phys，按需创建中间页表。
 * 只允许用户高半区（PML4 索引非 0），拒绝把内核映射改成用户可访问。 */
int vm_map_page(uint64_t pml4_phys, uint64_t va, uint32_t phys, uint64_t flags);

/* 解除单页用户映射，返回原物理帧（0 = 该页本来就没映射）。
 * 调用方拿到物理帧后自行决定复用还是归还帧池；用于图形表面这种
 * "物理页由外部账本管理、不能随进程地址空间一起回收"的内存。
 * 如果不先解除映射，vm_free_user_space 会在进程销毁时把它当普通
 * 用户页释放，导致重复释放。 */
uint32_t vm_unmap_user_page(uint64_t pml4_phys, uint64_t va);

/* 检查 va 在指定页表中是否已映射且用户可访问。 */
int vm_user_page_present(uint64_t pml4_phys, uint64_t va);

/* 返回 va 对应的物理帧地址（0 = 未映射）。用于内核查写用户缓冲。 */
uint32_t vm_user_phys(uint64_t pml4_phys, uint64_t va);

/* 释放一个进程地址空间里的全部用户页与页表页（保留 PML4 自身与
 * PML4[0] 的共享内核映射）。 */
void vm_free_user_space(uint64_t pml4_phys);

#endif /* VM_H */
