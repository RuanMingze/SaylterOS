/* ============================================================
 * icon.h - 图标资源缓存与绘制
 * ------------------------------------------------------------
 * 这一层负责把"某个图标从哪里来、多大、解码成什么"统一起来，
 * 让 GUI 只需要说"在 (x,y) 画 size×size 的 Files 图标"。
 *
 * 支持的来源：
 *   - SLYO：自研 SVG 容器，按尺寸白名单挑档后栅格化；
 *   - PNG：直接解码，缩放到目标尺寸；
 *   - ICO：Windows 图标，挑最大条目解码（BMP 型与内嵌 PNG 型）；
 *   - SVG：按目标尺寸栅格化。
 *
 * 缓存键是"来源标识 @ 尺寸"。同一路径不同尺寸各自缓存，命中时只
 * 做一次字符串比较，不重复解码。总预算 6MB，超出淘汰最久未用。
 *
 * 内嵌图标（.slyz 的 ICON 段）通过 icon_from_memory 以自定义 key
 * 注册；缓存只保存像素，不持有数据指针，因此应用关闭后缓存依然
 * 安全，只需在窗口销毁时 icon_forget 对应 key。
 * ============================================================ */

#ifndef ICON_H
#define ICON_H

#include <stdint.h>

/* 失败返回值；合法句柄从 0 开始。 */
#define ICON_NONE (-1)

/* 来源格式：AUTO 按魔数自动判定。 */
#define ICON_FMT_AUTO  0
#define ICON_FMT_SLYO  1
#define ICON_FMT_PNG   2
#define ICON_FMT_ICO   3
#define ICON_FMT_SVG   4

/* 从内存数据加载图标。key 由调用方保证唯一（例如 "embed:calc3.slyz:7"）。
 * tint 只对单色来源（SLYO/SVG）生效：SVG 解码器输出的是剪影掩码，
 * 必须由调用方给出前景色；PNG/ICO 自带颜色，忽略 tint。
 * 返回缓存句柄，失败返回 ICON_NONE。 */
int icon_from_memory(const char *key, const uint8_t *data, int len,
                     int format, int size, uint32_t tint);

/* 从 SlyzFS 路径加载图标。缓存键就是路径。 */
int icon_from_file(const char *path, int size, uint32_t tint);

/* 图标原始像素尺寸；非法句柄返回 0。 */
int icon_width(int handle);
int icon_height(int handle);

/* 在 size×size 的方框内等比绘制并居中。 */
void icon_draw(int handle, int x, int y, int size);

/* 按 key 让缓存失效（应用退出时调用）。 */
void icon_forget(const char *key);

/* 清空缓存（切换用户或卸载文件系统前调用）。 */
void icon_cache_clear(void);

/* 当前缓存占用字节数（诊断用）。 */
uint32_t icon_cache_bytes(void);

#endif /* ICON_H */
