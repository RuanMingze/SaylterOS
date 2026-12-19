/* ============================================================
 * pe.h - Windows PE64 可执行文件加载器（EXE 兼容 Phase 1）
 * ------------------------------------------------------------
 * Phase 1 的目标：让 Windows 上编译的简易 C/C++ 程序（依赖
 * printf / malloc / Sleep / GetTickCount 等）在 ring 3 里直接运行。
 *
 * 组成：
 *   1. peruntime.c 编译成 PE DLL（固定 ImageBase），作为用户态
 *      libc/kernel32 的 shim，内核把它映射到每个运行 exe 的进程。
 *   2. 本文件负责解析 exe 的 PE 头、映射 section、应用 .reloc、
 *      把导入表绑定到 shim 导出的函数地址。
 *
 * 地址布局（每个进程私有）：
 *   USER_BASE            exe 镜像
 *   USER_BASE + 8MB      用户栈（process_create 建立）
 *   PE_SHIM_BASE         运行时 shim（16MB 处）
 *   USER_HEAP_BASE       堆起点（32MB 处）
 *   USER_BASE + 14MB     TEB / PEB / ProcessParameters / 字符串区
 *   USER_BASE + 14MB+4KB TLS 槽位表（TEB+0x58 指向它，见
 *                        saylter_syscall.h 的 SAYLTER_PE_TLS_SLOTS）
 * ============================================================ */

#ifndef PE_H
#define PE_H

#include <stdint.h>
#include "process.h"

#define PE_SHIM_BASE   (USER_BASE + 0x01000000ull)

struct Process;

/* 解析内嵌 shim 的导出表；只需成功一次。返回 1 = 就绪。 */
int pe_runtime_init(void);

/* 把 TEB、运行时 shim、目标镜像装进一个已创建的进程，返回入口 VA
 * （0 = 失败）。不运行进程，供 GUI 托管这类"帧驱动"场景使用。 */
uint64_t pe_prepare_process(struct Process *p, const char *name,
                            const void *image, uint32_t len);

/* 镜像的导入表里是否引用了某个 DLL（大小写不敏感）。
 * 桌面用它判断程序是不是图形应用：导入 USER32.dll 的程序交给 GUI
 * 托管，其余按控制台程序同步运行。 */
int pe_imports_dll(const void *image, uint32_t len, const char *dll);

/* 把 PE 镜像加载进进程地址空间，返回入口 VA（0 = 失败）。
 * load_base = 0 时使用 USER_BASE。 */
uint64_t pe_load_image(struct Process *p, const void *image, uint32_t len,
                       uint64_t load_base);

/* 运行内存中的 PE 镜像（自动创建/销毁进程）。返回退出码或负值。 */
int pe_run_image(const char *name, const void *image, uint32_t len);

/* 从 SlyzFS 读取 exe 并运行。返回 1 = 成功启动并结束。 */
int pe_run_path(const char *path);

/* 运行构建期内嵌的示例 exe（samples/pe/hello.exe）。 */
int pe_run_demo(void);

/* 从 PE 的 RT_GROUP_ICON / RT_ICON 资源里提取图标，重组成标准 ICO
 * 内存镜像写入 out。成功返回 1 并设置 *out_len；资源缺失或任何一层
 * 读取失败返回 0。cap 建议给 1MB 以上（256×256 的 32 位图标约
 * 256KB，多尺寸合计可能接近 1MB）。 */
int pe_extract_icon(const uint8_t *file, uint32_t len,
                    uint8_t *out, uint32_t cap, uint32_t *out_len);

#endif /* PE_H */
