/* ============================================================
 * install_marker.h - 安装介质 / 首次启动标记扇区（内核与构建工具共用）
 * ------------------------------------------------------------
 * LBA8190：安装介质标记 SLYINST2，或目标盘首次启动参数 SLYSET02。
 * LBA8191：旧版 "SLYBMODE" + 1 字节启动模式，保留兼容。
 *
 * 安装介质标记只放在安装镜像里；目标盘首次启动读取 SLYSET02，
 * 写入 etc\system.cfg 与用户账户后清空。
 * ============================================================ */

#ifndef SAYLTER_INSTALL_MARKER_H
#define SAYLTER_INSTALL_MARKER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INSTALL_MARK_LBA       8190u
#define INSTALL_BOOTMODE_LBA   8191u
#define INSTALL_MARK_VERSION   1u

#define INSTALL_MAGIC_MEDIA    "SLYINST2"
#define INSTALL_MAGIC_SETUP    "SLYSET02"

#define INSTALL_FLAG_INSTALLER     0x0001u
#define INSTALL_FLAG_USER_PENDING  0x0002u
#define INSTALL_FLAG_FAILED        0x0004u
#define INSTALL_FLAG_CONFIG_READY  0x0008u

#pragma pack(push, 1)
struct InstallMarker {
    char     magic[8];          /* 0   SLYINST2 / SLYSET02 */
    uint16_t version;           /* 8    */
    uint16_t header_size;       /* 10   512 */
    uint32_t payload_sectors;   /* 12   引导+内核+模块占用的扇区数 */
    uint16_t flags;             /* 16   INSTALL_FLAG_* */
    uint8_t  boot_mode;         /* 18   0=tty, 1=gui */
    int8_t   timezone;          /* 19   -12..14 */
    uint8_t  lang;              /* 20   0=en, 1=zh */
    uint8_t  region_id;         /* 21   */
    uint16_t reserved0;         /* 22   */
    uint32_t iters;             /* 24   PBKDF2 迭代次数 */
    char     username[24];      /* 28   */
    char     salt[17];          /* 52   */
    uint8_t  pad0[3];           /* 69   */
    char     hash[65];          /* 72   */
    uint8_t  pad1[3];           /* 137  */
    uint32_t payload_end_lba;   /* 140  */
    uint32_t build_id;          /* 144  */
    uint8_t  reserved[364];     /* 148..511 */
};
#pragma pack(pop)

#define INSTALL_MARKER_SIZE 512

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_INSTALL_MARKER_H */
