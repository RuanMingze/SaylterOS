/* ============================================================
 * auth.h - 用户账户与登录
 * ------------------------------------------------------------
 * 账户库保存在 SlyzFS 中：
 *   etc\passwd   name:uid:gid:home      （0644，所有人可读）
 *   etc\shadow   name:salt:hash         （0600，仅 root 可读）
 * 口令以 SHA-256(salt + password) 存储，salt 每次改密重新生成。
 * root 的 hash 为空，表示无密码账户（默认状态）。
 * ============================================================ */

#ifndef AUTH_H
#define AUTH_H

#include <stdint.h>

#define AUTH_NAME_MAX  24
#define AUTH_MAX_USERS 16

struct AuthUser {
    char    name[AUTH_NAME_MAX];
    uint8_t uid;
    uint8_t gid;
    char    home[40];
    char    salt[17];   /* 16 个 hex 字符 + 结尾 */
    char    hash[65];   /* PBKDF2-HMAC-SHA256 十六进制；空串表示无密码 */
    uint32_t iters;     /* PBKDF2 迭代次数；0 = 旧格式（已废弃，拒绝登录） */
};

/* 确保 etc/passwd、etc/shadow 与 root 账户存在（首次启动时创建） */
void auth_init(void);

/* 交互式登录循环，成功后把身份写入 FS 层并返回 1 */
int auth_login(void);

/* 当前登录用户；未登录返回 0 */
const struct AuthUser *auth_current(void);

/* 命令实现：创建用户 / 修改口令 */
int auth_useradd(const char *name);
int auth_passwd(const char *name);

/* 用户名规则：字母开头，字母/数字/下划线，长度 1..23。 */
int auth_name_valid(const char *name);

/* 安装向导：用明文密码生成 salt + PBKDF2 记录（不落盘）。 */
int auth_make_password_record(const char *password,
                              char salt_out[17], char hash_out[65],
                              uint32_t *iters_out);

/* 首次启动：用安装向导给定的 salt/hash/iters 创建或更新账户（幂等）。 */
int auth_import_user(const char *name, const char *salt,
                     uint32_t iters, const char *hash);

/* su：验证目标用户口令并切换身份（root 切换无需口令） */
int auth_switch_to(const char *name);

/* 清除当前身份，回到 uid 0（root 上下文），用于 logout */
void auth_logout(void);

/* 校验用户名与口令，成功返回 uid，失败返回 -1 */
int auth_verify(const char *name, const char *password);

/* ---- GUI 登录所需的只读账户视图 ----
 * 账户表在 auth_load 时从 etc\passwd / etc\shadow 解析，顺序稳定。
 * 调用方不得持有返回指针跨过下一次 auth_load/auth_reload。 */
int auth_user_count(void);
const struct AuthUser *auth_user_at(int index);

/* 非交互登录：供 GUI 登录页使用。成功后设置当前身份并把 SlyZFS
 * 的操作者切到该 uid；成功返回 uid（root 为 0），失败返回 -1。 */
int auth_login_as(const char *name, const char *password);

/* 从磁盘重新加载账户表（GUI 刷新用户列表时使用） */
void auth_reload(void);

/* 读取一行（回显）/ 读取口令（回显 *） */
void auth_read_line(char *buf, int max);
void auth_read_password(char *buf, int max);

/* GUI 终端口令输入回调：设置后 auth_read_password 不再阻塞 TTY，
 * 改由调用方（GUI 模态框）取密码。返回 1=确认，0=取消。 */
typedef int (*AuthPasswordPromptFn)(const char *prompt, char *buf, int cap);
void auth_set_password_prompt(AuthPasswordPromptFn fn);

#endif /* AUTH_H */
