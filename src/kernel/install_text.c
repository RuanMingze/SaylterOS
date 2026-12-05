/* ============================================================
 * install_text.c - 安装向导双语文案
 * ============================================================ */

#include "install_text.h"

struct InstallTextEntry {
    const char *zh;
    const char *en;
};

static const struct InstallTextEntry g_text[IT_COUNT] = {
    [IT_APP_TITLE]          = { "SaylterOS 安装程序", "SaylterOS Setup" },
    [IT_APP_SUBTITLE]       = { "几步即可完成安装", "A few steps to get started" },
    [IT_STEP_OF]            = { "第 %d 步，共 %d 步", "Step %d of %d" },
    [IT_STEP_REGION]        = { "选择地区", "Choose your region" },
    [IT_REGION_HINT]        = { "地区会同时决定时区与界面语言。", "Your region sets the time zone and display language." },
    [IT_STEP_USER]          = { "创建你的用户", "Create your account" },
    [IT_USER_HINT]          = { "用户名只能使用英文字母、数字和下划线。", "Use letters, digits and underscores only." },
    [IT_USERNAME]           = { "用户名", "Username" },
    [IT_PASSWORD]           = { "密码", "Password" },
    [IT_CONFIRM]            = { "确认密码", "Confirm password" },
    [IT_STEP_BOOT]          = { "选择启动模式", "Choose startup mode" },
    [IT_BOOT_HINT]          = { "以后也可以在设置中更改。", "You can change this later in Settings." },
    [IT_BOOT_GUI]           = { "图形桌面", "Desktop" },
    [IT_BOOT_GUI_DESC]      = { "完整图形界面，适合日常使用。", "Full graphical desktop for everyday use." },
    [IT_BOOT_TTY]           = { "TTY 命令行", "Command line" },
    [IT_BOOT_TTY_DESC]      = { "只启动文本终端，占用更低。", "Text terminal only, uses less memory." },
    [IT_STEP_PROGRESS]      = { "正在安装", "Installing" },
    [IT_PROGRESS_PREP]      = { "正在准备账户与配置…", "Preparing account and settings…" },
    [IT_PROGRESS_COPY]      = { "正在写入系统文件…", "Writing system files…" },
    [IT_PROGRESS_VERIFY]    = { "正在检查写入结果…", "Verifying installation…" },
    [IT_PROGRESS_FINISH]    = { "正在完成…", "Finishing up…" },
    [IT_STEP_DONE]          = { "安装完成", "Installation complete" },
    [IT_STEP_ERROR]         = { "安装未完成", "Installation failed" },
    [IT_DONE_HINT]          = { "请移除 U 盘或安装介质，然后重启电脑。", "Remove the USB drive or installation media, then restart." },
    [IT_DONE_USER]          = { "用户", "User" },
    [IT_DONE_REGION]        = { "地区", "Region" },
    [IT_DONE_BOOT]          = { "启动模式", "Startup" },
    [IT_BTN_NEXT]           = { "下一步", "Next" },
    [IT_BTN_BACK]           = { "上一步", "Back" },
    [IT_BTN_INSTALL]        = { "开始安装", "Install" },
    [IT_BTN_REBOOT]         = { "立即重启", "Restart now" },
    [IT_BTN_RETRY]          = { "重试", "Retry" },
    [IT_BTN_SHUTDOWN]       = { "关机", "Shut down" },
    [IT_ERR_NAME]           = { "用户名需以字母开头，只能包含字母、数字和下划线。", "Username must start with a letter and use letters, digits or underscore." },
    [IT_ERR_PASS_SHORT]     = { "密码至少需要 4 个字符。", "Password must be at least 4 characters." },
    [IT_ERR_PASS_MISMATCH]  = { "两次输入的密码不一致。", "The two passwords do not match." },
    [IT_ERR_NO_TARGET]      = { "没有找到可安装的目标磁盘。", "No target disk was found." },
    [IT_ERR_TARGET_SMALL]   = { "目标磁盘空间不足，完整系统至少需要 128MB。", "The target disk is too small (128 MB minimum for the complete system)." },
    [IT_ERR_SOURCE]         = { "安装介质不可用，请重新制作 U 盘。", "The installation media is not usable." },
    [IT_ERR_WRITE]          = { "写入磁盘失败，请检查目标磁盘后重试。", "Writing to the disk failed. Check the disk and retry." },
    [IT_ERR_VERIFY]         = { "写入校验失败，请重试。", "Verification failed. Please retry." },
    [IT_ERR_VBE]            = { "安装程序需要 1024x720 以上的图形模式。", "Setup requires a graphical mode of at least 1024x720." },
    [IT_FULL_NOTE]          = { "将安装完整系统：全部预装应用、壁纸与字体，不是精简版。", "Installs the complete system with all bundled apps, wallpapers and fonts." }
};

const char *install_text(int id, int lang) {
    if (id < 0 || id >= IT_COUNT) return "";
    return lang ? g_text[id].zh : g_text[id].en;
}
