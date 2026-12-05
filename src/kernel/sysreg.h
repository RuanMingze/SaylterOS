/* ============================================================
 * sysreg.h - EXE 注册表重定向后端
 * ------------------------------------------------------------
 * Windows 程序写注册表时，PE 运行时把可支持的值转成两类键：
 *
 *   sys.<name>            已知系统设置 -> etc\system.cfg / etc\desktop.cfg
 *   app.<程序名>.<键>     程序私有设置 -> etc\apps\<程序名>.cfg
 *
 * 其它键（例如 HKLM\SYSTEM 下的硬件数据库）返回 -1，PE 运行时
 * 再把它映射成 ERROR_NOT_SUPPORTED(50) 交给程序。
 *
 * 设计原则：只重定向"能真正生效"的系统设置；不假装保存一个
 * 本系统根本不会读取的值。
 * ============================================================ */

#ifndef SYSREG_H
#define SYSREG_H

/* 写入一个键。返回 0 = 成功，-1 = 不支持。 */
int sysreg_set(const char *key, const char *value);

/* 读取一个键到 out（NUL 结尾）。返回长度，-1 = 不存在/不支持。 */
int sysreg_get(const char *key, char *out, int cap);

#endif /* SYSREG_H */
