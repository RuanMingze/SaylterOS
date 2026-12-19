#ifndef SHELL_H
#define SHELL_H

void shell_main(void);
void gui_main(void);

/* GUI 内嵌终端使用：执行一行命令（不含换行）。
 * 返回 1 = 已执行，0 = 命令不存在，2 = 用户请求退出会话。
 * 输出走 printk，可被 tty_set_output_hook 截获。 */
int shell_exec_line(char *line);

/* 当前 shell 提示符（随 cwd/用户变化，调用方不要长期持有） */
const char *shell_prompt_text(void);

/* 命令历史只读视图（TTY Shell 应用通过 console.history 读取）。
 * index 从 0 开始，越界返回 NULL；写入只发生在内核 readline 里。 */
int shell_history_total(void);
const char *shell_history_text(int index);

/* Shell 程序身份：当前使用的 Shell 程序名（slyztty / slyzgui）。
 * 白名单外的程序永远不能成为 Shell，换 Shell 请求会被拒绝。 */
const char *shell_active_program(void);
int shell_program_allowed(const char *slug);
int shell_program_request(const char *slug);

/* 后台启动一个 .slyz（等价于内核 bg 命令）。返回 1 已启动、
 * 0 找不到文件、-1 启动失败。宿主 sys.spawn 直接转调这里。 */
int shell_run_background(const char *name);

/* 按当前 cwd 解析路径后进入全屏编辑器，返回 editor_run 的结果。
 * 退出后刷新提示符与安全区，调用方（Slyz3 Shell）无需知道这些细节。 */
int shell_editor_open(const char *path);

/* 按当前 shell cwd 把用户输入解析成 SlyzFS 绝对路径。
 * GUI 终端的 nano 需要和 TTY 一致地解析相对路径。成功返回 1。 */
int shell_resolve_input(const char *in, char *out, int cap);

/* 非交互模式：GUI 内嵌终端在执行命令前置 1，结束后清 0。
 * 打开后 read_yes_no 不再阻塞 TTY（有确认回调时走图形模态框），
 * nano 转 GUI 编辑器；passwd/su 由图形模态框取输入。 */
void shell_set_noninteractive(int on);
int  shell_noninteractive(void);

/* GUI 终端 Y/N 确认回调：设置后 ask / rm 确认改走图形模态框，
 * 不再从 TTY 键盘阻塞读取。返回 1=yes，0=no。 */
typedef int (*ShellConfirmFn)(const char *prompt);
void shell_set_confirm_prompt(ShellConfirmFn fn);

#endif
