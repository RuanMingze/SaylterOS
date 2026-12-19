/* ============================================================
 * system_cfg.h - 全局系统配置（SlyzFS 上的 etc\system.cfg）
 * ------------------------------------------------------------
 * 设计目标：
 *   1. 用普通文本文件保存启动模式，用户可以直接 `nano etc\system.cfg`
 *      修改，和在 Linux 上编辑 /etc 下的配置是同一套心智模型；
 *   2. 解析器只认 `key=value`，`#` 开头为注释，未知键忽略，
 *      这样以后新增配置项不需要改动读取逻辑；
 *   3. 写入时保留文件头注释，只替换 boot.mode 行；
 *   4. 文件不存在时自动创建默认配置（boot.mode=tty），
 *      保证用户第一次 `nano etc\system.cfg` 看到的是一份可编辑的模板。
 * ============================================================ */

#ifndef SYSTEM_CFG_H
#define SYSTEM_CFG_H

#define SYSTEM_CFG_PATH "etc\\system.cfg"

/* 确保 etc 目录与配置文件存在并加载到内存。必须在 SlyzFS 挂载之后调用。 */
void system_cfg_init(void);

/* etc\system.cfg 是否已经存在并成功写入（首次启动导入用户后清标记前检查）。 */
int system_cfg_ready(void);

/* 启动模式：1 = GUI 登录/桌面，0 = TTY shell */
int system_cfg_boot_gui(void);

/* 写回启动模式。内部临时提权到 uid 0，普通用户也能通过 GUI 设置修改。 */
int system_cfg_set_boot_gui(int gui);

/* 时区偏移（整小时，-12 .. +14）。CMOS RTC 按 UTC 解释，
 * 桌面时钟显示 UTC + offset。默认 +8。 */
int system_cfg_timezone(void);

/* 写回时区偏移。会连同当前 boot.mode 一起重写整个配置文件。 */
int system_cfg_set_timezone(int hours);

/* 界面语言：0 = English，1 = 简体中文。默认 1。
 * 配置项写作 lang=zh / lang=en，下次启动生效。 */
int system_cfg_lang(void);
int system_cfg_set_lang(int id);

/* 桌面壁纸：SlyzFS 绝对路径，例如 system\wallpapers\aurora.bmp。
 * 空字符串表示使用内置渐变背景。修改后立即生效（桌面会整屏重绘）。 */
const char *system_cfg_wallpaper(void);
int system_cfg_set_wallpaper(const char *path);

/* 用户头像：SlyzFS 绝对路径。空字符串表示使用首字母渐变头像。 */
const char *system_cfg_avatar(void);
int system_cfg_set_avatar(const char *path);

/* 界面主题：
 *   0 = 科技橙（深色，默认）
 *   1 = 清晰绿（浅色）
 * 配置项写作 theme=dark / theme=light（也接受 orange / green）。 */
#define SYSTEM_THEME_DARK_ORANGE 0
#define SYSTEM_THEME_LIGHT_GREEN 1

int system_cfg_theme(void);
int system_cfg_set_theme(int id);

/* 界面动画：0 = 关闭（默认），1 = 开启淡入淡出。
 * 配置项写作 anim=on / anim=off。低配机器或 QEMU TCG 下关闭可获得
 * 更稳定的帧时间，因此出厂默认关闭。 */
int system_cfg_anim(void);
int system_cfg_set_anim(int on);

/* 材质特效（Mica）：1 = 窗口/任务栏/面板使用壁纸模糊玻璃，0 = 纯色。
 * 配置项写作 mica=on / mica=off，默认 on。即使配置为 on，GPU 后端
 * 不可用时 GUI 也会自动禁用（见 mica.c 的 mica_init）。 */
int system_cfg_mica(void);
int system_cfg_set_mica(int on);

/* ============================================================
 * 网络授时（SNTP）
 * ------------------------------------------------------------
 * 四个配置项都写在 etc\system.cfg：
 *   ntp.auto=1            进入桌面后自动校时一次
 *   ntp.server=<host>     主授时服务器（默认国家授时中心）
 *   ntp.last_status=ok|fail|none
 *   ntp.last_time=<本地时间文本>
 * 备用候选由设置页与内核任务内置，不需要写进配置。
 * ============================================================ */

int  system_cfg_ntp_auto(void);
int  system_cfg_set_ntp_auto(int on);

const char *system_cfg_ntp_server(void);
int  system_cfg_set_ntp_server(const char *host);

const char *system_cfg_ntp_last_status(void);
const char *system_cfg_ntp_last_time(void);
int  system_cfg_set_ntp_last(const char *status, const char *time_text);

#endif /* SYSTEM_CFG_H */
