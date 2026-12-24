/* ============================================================
 * boot_state.h - 启动状态块（裸扇区 LBA13）
 * ------------------------------------------------------------
 * 为什么需要这个模块
 *   恢复环境要能"连续三次登录前失败就自动进入"，前提是失败次数
 *   必须落盘。而"启动失败"的典型形态恰恰是文件系统驱动加载失败
 *   （ntfs.sys / slyzfs2.slys 起不来），所以计数载体**不能是被
 *   保护对象**：写 etc\bootfail.cnt 这种方案在驱动挂掉时根本不成立。
 *
 *   因此计数放在引导盘上的一块裸扇区里：
 *     - 读者写者只有两方：引导器（src\boot\pm.asm）与内核早期；
 *     - 两者都不经过 SlyzFS、不经过 VFS，直接做 512 字节扇区 I/O；
 *     - 文件系统完全不可用时，计数与恢复环境判定照常工作。
 *
 * 扇区布局（512 字节，与 pm.asm 逐字节一致，禁止重排）
 *   偏移 0   : magic "SLBS1" + 3 个 0（8 字节，便于 8 字节对齐读取）
 *   偏移 8   : crc32（小端），覆盖偏移 12..511
 *   偏移 12  : boot_in_progress u8
 *   偏移 13  : fail_count u8
 *   偏移 14  : hint_shown u8
 *   偏移 15  : last_stage u8
 *   偏移 16  : boot_seq u32
 *   偏移 20  : last_fail_stage u8
 *   偏移 21  : recovery_requested u8
 *   偏移 22  : reserved u16
 *   偏移 24  : reserved 至 511
 *
 * 状态机（唯一自洽的解释，与 todo.md 的验收标准逐条对应）
 *   引导器每次启动做且只做这些事：
 *     1. 读 LBA13，magic + crc32 校验失败 → 当作全新状态（fail_count=0）。
 *        绝不因为"扇区是垃圾"就把用户锁进恢复环境。
 *     2. 若 boot_in_progress==1（上次没走到盖章就断了）：
 *          a. hint_shown==1 → 上次是在"即将进入恢复环境"的提示阶段被
 *             中断的，用户的意思是不进恢复环境：fail_count=0、hint=0。
 *             这就是需求里的"提示阶段再强制重启一次就作废"。
 *          b. 否则 fail_count++ 并记下 last_fail_stage。
 *     3. fail_count>=3 → 本次带恢复标志；同时 hint_shown=1，
 *        让"在提示阶段强关"这条逃生门只对这一次有效。
 *     4. 写回 boot_in_progress=1、boot_seq++、last_stage=EARLY。
 *
 *   盖章（也就是"这次真的启动成功了"）：
 *     - 正常启动进到登录界面之前 → boot_mark_ok()，全清。
 *     - 恢复环境进到 recovery> 提示符 → boot_mark_recovery_ok()，
 *       只清 in_progress/hint，保留 fail_count，于是退出恢复环境后
 *       仍然满足 fail_count>=3，不会又去尝试"正常启动"再崩三次。
 *     - 恢复环境的 reboot 命令 → boot_state_clear_failures()，显式清零。
 *
 *   盖章动作本身不依赖 SlyzFS：它只写一个裸扇区，所以"文件系统挂了"
 *   不会被误判成"启动成功"。
 * ============================================================ */

#ifndef BOOT_STATE_H
#define BOOT_STATE_H

#include <stdint.h>

#define BOOT_STATE_LBA 17u

/* 阶段枚举：只写一个字节，不做字符串日志（日志走 RAW_LOG 那套）。
 * 数值是持久化格式的一部分，只能追加、不能改已有值。 */
#define BOOT_STAGE_NONE      0u  /* 没有记录过 */
#define BOOT_STAGE_EARLY     1u  /* 引导器已接管（pm.asm 写） */
#define BOOT_STAGE_KERNEL    2u  /* 内核 C 入口开始跑 */
#define BOOT_STAGE_STORAGE   3u  /* 块设备就绪 */
#define BOOT_STAGE_FS        4u  /* SlyzFS 挂载尝试完成 */
#define BOOT_STAGE_SERVICES  5u  /* 系统服务启动完成 */
#define BOOT_STAGE_LOGIN     6u  /* 即将进入登录（正常启动的盖章点） */
#define BOOT_STAGE_RECOVERY  7u  /* 恢复环境提示符就绪 */

/* 诊断快照：bootinfo 命令直接打印这些字段。 */
struct BootStateInfo {
    int      loaded;            /* 状态块是否已从盘上读进内存 */
    int      valid;             /* magic + crc32 是否都通过 */
    int      read_ok;           /* 最近一次扇区读是否成功 */
    uint8_t  boot_in_progress;
    uint8_t  fail_count;
    uint8_t  hint_shown;
    uint8_t  last_stage;
    uint8_t  last_fail_stage;
    uint8_t  recovery_requested;
    uint32_t boot_seq;
    uint32_t crc_stored;
    uint32_t crc_calc;
};

/* 阶段枚举 → 可读名称（英文，终端只保证 ASCII）。 */
const char *boot_stage_name(uint8_t stage);

/* 从 LBA13 读状态块。必须在 blk_init() 之后调用（blk 未就绪时
 * 会退化为"内存里的全新状态"，不会崩溃）。
 * 返回 1 = 读到并通过校验；0 = 无效/读取失败（已按全新状态初始化）。 */
int boot_state_load(void);

/* 本次启动是否恢复环境。
 * 依据两条独立线索取"或"：引导器写进低内存 0x7D98 的标志（不依赖
 * 任何块设备，最可靠）、以及状态块里的 recovery_requested 字节。 */
int boot_recovery_mode(void);

/* 推进阶段并立即写盘。写盘失败只记串口，不影响启动流程。 */
int boot_state_set_stage(uint8_t stage);

/* 正常启动成功盖章：清 boot_in_progress / fail_count / hint_shown /
 * recovery_requested，last_stage 记为 LOGIN。 */
void boot_mark_ok(void);

/* 恢复环境就绪盖章：清 boot_in_progress / hint_shown /
 * recovery_requested，保留 fail_count（保证重启后仍然进恢复环境）。 */
void boot_mark_recovery_ok(void);

/* 显式清零失败计数（恢复环境的 reboot 命令用）。 */
int boot_state_clear_failures(void);

/* 拷贝一份诊断快照。 */
void boot_state_info(struct BootStateInfo *out);

#endif /* BOOT_STATE_H */
