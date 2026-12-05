/* ============================================================
 * install_region.h - 地区 → 语言 / 时区映射
 * ============================================================ */

#ifndef SAYLTER_INSTALL_REGION_H
#define SAYLTER_INSTALL_REGION_H

#ifdef __cplusplus
extern "C" {
#endif

struct InstallRegion {
    const char *name_zh;
    const char *name_en;
    int lang;   /* 0 = English, 1 = 简体中文 */
    int tz;     /* 整小时时区偏移 */
};

int install_region_count(void);
const struct InstallRegion *install_region_at(int index);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_INSTALL_REGION_H */
