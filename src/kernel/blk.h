/* ============================================================
 * blk.h - 块设备抽象层
 * ------------------------------------------------------------
 * 上层（SlyzFS / GUI / shell）只依赖这里，不再直接绑定 ATA。
 * 启动时 blk_init() 先尝试 USB(xHCI MSC)，成功则所有扇区读写走
 * U 盘；失败则回退到原来的 ATA PIO。
 * ============================================================ */

#ifndef BLK_H
#define BLK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 探测后端。可重复调用；已初始化时直接返回。 */
void blk_init(void);

/* 只探测 USB(xHCI/EHCI) 后端，不碰 AHCI/ATA。
 * 调试模式在 ACPI 初始化之前需要落盘时使用。
 * 调试日志绝不能回退到主板内置 SATA/ATA 盘：U 盘启动时回退会直接
 * 写坏系统盘，所以这里只允许 USB。 */
int blk_try_usb(void);

/* 是否有可用磁盘 */
int blk_present(void);

/* 512 字节扇区读写，返回 1 成功 / 0 失败 */
int blk_read(uint32_t lba, uint8_t *buf);
int blk_write(uint32_t lba, const uint8_t *buf);

/* 批量写：ATA 走多扇区 PIO，USB 走多扇区 WRITE(10)，其它后端逐扇区。
 * 疯狂模式的帧转储一次要写几十 KB，必须避免逐扇区命令握手。 */
int blk_write_multi(uint32_t lba, uint32_t count, const uint8_t *buf);

/* 批量读：ATA 后端优先走总线主控 DMA（大幅减少 PIO 端口访问），
 * 其它后端或 DMA 不可用时逐扇区回退。成功返回 1。 */
int blk_read_multi(uint32_t lba, uint32_t count, uint8_t *buf);

/* 把设备写缓存刷到介质。文件系统在日志提交 / close / unmount
 * 之后调用；机械盘与 USB 盘的掉电一致性依赖它。 */
int blk_flush(void);

/* 总扇区数 */
uint32_t blk_total_sectors(void);

/* 累计成功读/写扇区数 */
void blk_stats(uint32_t *reads, uint32_t *writes);

/* "USB3(xHCI/MSC)" / "USB2(EHCI/MSC)" / "SATA(AHCI)" / "NVMe(PCIe)" / "ATA PIO" */
const char *blk_backend(void);

/* 选中的后端上是否验证到本系统的引导盘签名（LBA6144 的 .slys 头）。
 * 返回 0 说明"盘在、但不是本系统的盘"：文件系统模块必然加载失败，
 * 这个值就是给启动日志与 bootinfo 用的直接证据。 */
int blk_boot_sig_ok(void);

/* 各后端的探测结果位图：bit0=ATA、bit1=xHCI、bit2=EHCI、bit3=AHCI、
 * bit4=NVMe。真机排查"为什么没选中 U 盘"时，这张表比任何错误码都直接。 */
uint8_t blk_probe_mask(void);

#ifdef __cplusplus
}
#endif

#endif /* BLK_H */
