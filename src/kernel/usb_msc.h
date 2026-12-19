/* ============================================================
 * usb_msc.h - xHCI + USB Mass Storage (Bulk-Only Transport) 块设备
 * ------------------------------------------------------------
 * 供 blk.c 调用。初始化失败（没有 xHCI、没有 U 盘、传输超时）
 * 时 present() 返回 0，块层自动回退 ATA。
 * ============================================================ */

#ifndef USB_MSC_H
#define USB_MSC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 探测并初始化第一个 xHCI 控制器上的第一个 BOT/SCSI 大容量设备。
 * 返回 1 表示可用。可重复调用，已初始化时直接返回状态。 */
int usb_msc_init(void);

int usb_msc_present(void);

/* 512 字节扇区读写，返回 1 成功 / 0 失败 */
int usb_msc_read(uint32_t lba, uint8_t *buf);
int usb_msc_write(uint32_t lba, const uint8_t *buf);

/* 批量扇区读写：READ(10)/WRITE(10) 一次命令搬多个扇区。
 * 安装器整盘复制用它们替代逐扇区往返。 */
int usb_msc_read_multi(uint32_t lba, uint32_t count, uint8_t *buf);
int usb_msc_write_multi(uint32_t lba, uint32_t count, const uint8_t *buf);

/* SCSI SYNCHRONIZE CACHE(10)：把设备写缓存刷到介质。 */
int usb_msc_flush(void);

/* READ CAPACITY 返回的总扇区数 */
uint32_t usb_msc_total_sectors(void);

/* 累计成功读/写扇区数 */
void usb_msc_stats(uint32_t *reads, uint32_t *writes);

/* 设备型号（INQUIRY 的 vendor + product，静态缓冲） */
const char *usb_msc_name(void);

/* 打印 xHCI/端口/legacy hand-off 诊断。
 * verbose=0 用于 dbg 控制台（每端口一行，避免刷屏）；
 * verbose=1 用于 systeminfo（附带实时 USBCMD/USBSTS 与 PortSC 解码）。 */
void usb_msc_diag(int verbose);

/* 不重启、不 HCRST 重新扫描根端口并尝试枚举（dbg 命令 usbrescan）。 */
int usb_msc_rescan(void);

/* ---- USB HID 启动键盘（2.4G 无线键盘接收器 / USB 键盘） ----
 * 复用同一个 xHCI 控制器，使用独立槽位与中断 IN 端点。
 * usb_kbd_poll_report() 非阻塞：有新报告返回 1，并把 8 字节启动
 * 协议报告写入 out8（修饰键 + 保留 + 6 个 HID 键码）。 */
int  usb_kbd_init(void);
int  usb_kbd_poll_report(uint8_t *out8);
int  usb_kbd_present(void);

/* ---- USB HID 启动鼠标（与键盘共用同一个 xHCI 控制器） ----
 * usb_mouse_poll_report() 非阻塞：有新报告返回 1，并把 4 字节写入
 * out（按键位 / dx / dy / 滚轮）。dx 向右为正，dy 向上为正，
 * 上层负责把 dy 取反成屏幕坐标。
 * 与键盘共用事件环，内部按槽位分派，两者不会互抢完成事件。 */
int  usb_mouse_init(void);
int  usb_mouse_poll_report(uint8_t *out, int *len_out);
int  usb_mouse_present(void);

#ifdef __cplusplus
}
#endif

#endif /* USB_MSC_H */
