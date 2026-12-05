/* ============================================================
 * install_region.c - 地区 → 语言 / 时区映射
 * ============================================================ */

#include "install_region.h"

static const struct InstallRegion g_regions[] = {
    { "中国大陆",     "China",             1,  8 },
    { "中国香港",     "Hong Kong",         1,  8 },
    { "中国澳门",     "Macau",             1,  8 },
    { "中国台湾",     "Taiwan",            1,  8 },
    { "新加坡",       "Singapore",         1,  8 },
    { "日本",         "Japan",             0,  9 },
    { "韩国",         "Korea",             0,  9 },
    { "美国西部",     "US Pacific",        0, -8 },
    { "美国东部",     "US Eastern",        0, -5 },
    { "英国",         "United Kingdom",    0,  0 },
    { "德国",         "Germany",           0,  1 },
    { "澳大利亚东部", "Australia East",    0, 10 },
    { "协调世界时",   "UTC",               0,  0 }
};

int install_region_count(void) {
    return (int)(sizeof(g_regions) / sizeof(g_regions[0]));
}

const struct InstallRegion *install_region_at(int index) {
    if (index < 0 || index >= install_region_count()) return 0;
    return &g_regions[index];
}
