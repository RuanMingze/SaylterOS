/* vdisk.h - Pro 版虚拟磁盘（文件容器 + SlydxFS 第二实例） */
#ifndef SAYLTER_VDISK_H
#define SAYLTER_VDISK_H

#include <stdint.h>

int  vdisk_create(const char *name, uint32_t mb);
int  vdisk_format(const char *name);
int  vdisk_mount(const char *name);
void vdisk_umount(void);
int  vdisk_mounted(void);
uint32_t vdisk_sectors(void);
uint32_t vdisk_used_sectors(void);
const char *vdisk_name(void);

#endif
