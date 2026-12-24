/* ============================================================
 * slyz_ring3.h - SLYZ v3 应用的 ring3 宿主（内核侧）
 * ------------------------------------------------------------
 * 为什么存在：
 *   旧实现把解释器放在内核里，由桌面主循环每帧喂 6000 步
 *   （gui_slyz.c 的 slyz3vm_step）。那套模型下应用是"合作式"的：
 *   它不主动 gfx.flush，内核就只能干等；它死循环，桌面就一起卡死；
 *   它踩坏内存，整个内核跟着崩。这三件事都不能接受。
 *
 * 现在：
 *   每个 .slyz 应用是独立 ring3 进程，解释器随进程加载（slyzrun），
 *   宿主能力经 int 0x80 的 SYS_SLYZ_* 回到内核。时间片由定时器
 *   tick 抢占（process_run_batch_resume），应用退出/缺页/非法指令
 *   只杀自己。内核对应用的态度从"相信它会让出"变成"到点就换人"。
 *
 * 与桌面接口的关系：
 *   对外仍然是 gui_slyz.h 那套"按窗口号索引"的接口
 *   （gui_app_start / gui_app_render / gui_app_click ...），
 *   桌面与 dwm 不需要知道应用跑在哪个特权级。
 * ============================================================ */

#ifndef SLYZ_RING3_H
#define SLYZ_RING3_H

#include <stdint.h>

#include "ui.h"
#include "process.h"
#include "saylter_syscall.h"

/* 同时运行的 SLYZ 应用数量上限。窗口总数仍受 GUI_WIN_MAX 约束。 */
#define SLYZ_R3_MAX        4

/* 事件环形队列深度：一帧内可能有键盘连击 + 鼠标移动 + 点击，
 * 32 条足够覆盖一个刷新周期；满了丢最旧的（PAINT 会补上）。 */
#define SLYZ_R3_EVT_MAX    32

/* 解释器进程的地址空间配额。slyzvm3 的 arena、镜像副本、字符串对象
 * 都从这里出，4MB 对普通脚本应用足够；大应用由调用方显式提高。 */
#define SLYZ_R3_QUOTA      (8u * 1024u * 1024u)

/* 参数块在应用地址空间中的固定位置与内容由 saylter_syscall.h 定义
 * （内核与用户态共用同一份 ABI，两边不可能对不上）。 */
#define SLYZ_R3_ARGS_VA    SAYLTER_SLYZ_ARGS_VA
#define SLYZ_R3_ARGS_MAGIC SAYLTER_SLYZ_ARGS_MAGIC
#define SLYZ_R3_PATH_MAX   SAYLTER_SLYZ_PATH_MAX

/* 参数块与用户态共用同一份结构体定义，只有一种布局。 */
typedef struct SaylterSlyzRunArgs SlyzRunArgs;

/* ============================================================
 * 生命周期（由 gui_slyz.c 委托调用）
 * ============================================================ */

/* 在指定窗口上启动一个 .slyz 应用。返回 1 = 已接管。 */
int  slyz_r3_start(int win, const char *path);

/* 带启动参数的版本：通知的 launch 档用它把 "notify:<id>:<button>"
 * 交给应用，与 pendingActions 队列构成两条独立的事件通道。 */
int  slyz_r3_start_arg(int win, const char *path, const char *arg);

/* headless 启动：不建窗口、不绑桌面，只跑脚本（卸载程序 .slyzu、
 * 后台维护任务）。win 记为 -1，退出后槽位由 slyz_r3_frame 回收。 */
int  slyz_r3_start_headless(const char *path, const char *arg);

/* 把一次按钮点击推进目标 pid 的事件队列（SAYLTER_GUI_EV_NOTIFY）。
 * 返回 1 = 应用在线且已投递；0 = 应用不在场或没绑定回调函数。 */
int  slyz_r3_notify_hook(uint32_t pid, uint32_t notify_id, uint32_t button);

/* 停止并回收某个窗口上的应用（进程强杀、表面释放）。 */
void slyz_r3_stop(int win);

/* 该窗口是否由 ring3 应用接管。 */
int  slyz_r3_active(int win);

/* 合成一帧：把应用写好的表面拷进窗口内容区。
 * 返回 1 = 该窗口由 ring3 应用接管；0 = 没有应用。 */
int  slyz_r3_render(int win, ui_rect content);

/* 事件投递（内容区局部坐标）。 */
void slyz_r3_click(int win, int x, int y, int button);
void slyz_r3_mouse(int win, int x, int y, int down);
void slyz_r3_key(int win, int ch);
void slyz_r3_wheel(int win, int delta);
void slyz_r3_resize(int win, int w, int h);

/* 应用已退出或请求关闭窗口时返回 1。 */
int  slyz_r3_should_close(int win);

/* 状态文本（崩溃原因 / 退出原因），没有应用时返回 0。 */
const char *slyz_r3_status(int win);

/* 应用通过 win.title() 设置的窗口标题，未设置返回 0。 */
const char *slyz_r3_title(int win);

/* 应用镜像路径（图标查找需要"同名文件"），没有应用返回 0。 */
const char *slyz_r3_path(int win);

/* 最近一次 slyz_r3_start 失败的原因（面向用户的中文/英文短句）。
 * 启动失败必须能说清卡在哪一步：静默返回 0 只会让终端显示一句
 * "cannot start"，排查时既看不到路径也看不到阶段。 */
const char *slyz_r3_last_error(void);

/* 桌面主循环每帧调用一次：给每个存活应用一个时间片并回收退出的进程。 */
void slyz_r3_frame(void);

/* 初始化槽表（桌面启动时调用一次）。 */
void slyz_r3_init(void);

/* ============================================================
 * 系统调用入口（process.c 的 int 0x80 分派调用）
 * ------------------------------------------------------------
 * 返回值语义与 saylter_syscall.h 一致：>= 0 成功，负值是 SAYLTER_E*。
 * 所有带指针的参数都是"用户态地址"，实现内部必须经
 * 用户页表拷贝，不能直接解引用。
 * ============================================================ */

int64_t slyz_r3_sys_text_out(struct Process *p, uint64_t va, uint64_t len,
                             uint64_t mode);
int64_t slyz_r3_sys_win_open(struct Process *p, uint64_t desc_va);
int64_t slyz_r3_sys_win_state(struct Process *p, uint64_t state_va);
int64_t slyz_r3_sys_win_title(struct Process *p, uint64_t va, uint64_t len);
int64_t slyz_r3_sys_win_close(struct Process *p);
int64_t slyz_r3_sys_surface(struct Process *p, uint64_t info_va);
int64_t slyz_r3_sys_commit(struct Process *p, uint64_t x, uint64_t y,
                           uint64_t w, uint64_t h);
int64_t slyz_r3_sys_text_draw(struct Process *p, uint64_t desc_va);
int64_t slyz_r3_sys_event(struct Process *p, uint64_t event_va);
int64_t slyz_r3_sys_flush(struct Process *p);

int64_t slyz_r3_sys_img_load(struct Process *p, uint64_t path_va, uint64_t len);
int64_t slyz_r3_sys_img_info(struct Process *p, uint64_t handle,
                             uint64_t w_va, uint64_t h_va);
int64_t slyz_r3_sys_img_draw(struct Process *p, uint64_t handle,
                             uint64_t x, uint64_t y, uint64_t w, uint64_t h);
int64_t slyz_r3_sys_img_draw_circle(struct Process *p, uint64_t handle,
                                    uint64_t cx, uint64_t cy,
                                    uint64_t radius);
int64_t slyz_r3_sys_img_free(struct Process *p, uint64_t handle);

int64_t slyz_r3_sys_cfg_get(struct Process *p, uint64_t key_va, uint64_t key_len,
                            uint64_t out_va, uint64_t cap);
int64_t slyz_r3_sys_cfg_set(struct Process *p, uint64_t key_va, uint64_t key_len,
                            uint64_t val_va, uint64_t val_len);
int64_t slyz_r3_sys_cfg_keys(struct Process *p, uint64_t out_va, uint64_t cap);
/* ui.theme(slot)：返回 0xRRGGBB；槽位越界返回 SAYLTER_EINVAL。 */
int64_t slyz_r3_sys_theme_get(struct Process *p, uint64_t slot);
int64_t slyz_r3_sys_time_now(struct Process *p);
int64_t slyz_r3_sys_time_local(struct Process *p, uint64_t out_va);
int64_t slyz_r3_sys_time_text(struct Process *p, uint64_t kind,
                              uint64_t out_va, uint64_t cap);

int64_t slyz_r3_sys_audio_play(struct Process *p, uint64_t path_va,
                               uint64_t len);
int64_t slyz_r3_sys_audio_stop(struct Process *p);
int64_t slyz_r3_sys_audio_pause(struct Process *p, uint64_t paused);
int64_t slyz_r3_sys_audio_query(struct Process *p, uint64_t which);
int64_t slyz_r3_sys_audio_volume(struct Process *p, uint64_t volume);

int64_t slyz_r3_sys_ui_markup(struct Process *p, uint64_t va, uint64_t len);
int64_t slyz_r3_sys_ui_style(struct Process *p, uint64_t va, uint64_t len);
int64_t slyz_r3_sys_ui_present(struct Process *p, uint64_t out_va, uint64_t cap);
int64_t slyz_r3_sys_ui_set(struct Process *p, uint64_t id_va, uint64_t id_len,
                           uint64_t text_va, uint64_t text_len);
int64_t slyz_r3_sys_ui_get(struct Process *p, uint64_t id_va, uint64_t id_len,
                           uint64_t out_va, uint64_t cap);
int64_t slyz_r3_sys_ui_show(struct Process *p, uint64_t id_va, uint64_t id_len,
                            uint64_t on);
int64_t slyz_r3_sys_ui_value(struct Process *p, uint64_t id_va, uint64_t id_len,
                             uint64_t value);

int64_t slyz_r3_sys_info(struct Process *p, uint64_t key);
int64_t slyz_r3_sys_fault(struct Process *p, uint64_t kind);
int64_t slyz_r3_sys_exec(struct Process *p, uint64_t cmd_va, uint64_t len);
int64_t slyz_r3_sys_open(struct Process *p, uint64_t path_va, uint64_t len);
int64_t slyz_r3_sys_beep(struct Process *p, uint64_t freq, uint64_t ms);
int64_t slyz_r3_sys_proc(struct Process *p, uint64_t index, uint64_t field);

int64_t slyz_r3_sys_fs_read(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va, uint64_t cap);
int64_t slyz_r3_sys_fs_write(struct Process *p, uint64_t path_va,
                             uint64_t path_len, uint64_t text_va,
                             uint64_t text_len);
int64_t slyz_r3_sys_fs_exists(struct Process *p, uint64_t path_va,
                              uint64_t path_len);
int64_t slyz_r3_sys_fs_list(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va, uint64_t cap,
                            uint64_t with_meta);
int64_t slyz_r3_sys_fs_remove(struct Process *p, uint64_t path_va,
                              uint64_t path_len);
int64_t slyz_r3_sys_fs_mkdir(struct Process *p, uint64_t path_va,
                             uint64_t path_len);
int64_t slyz_r3_sys_fs_rmdir(struct Process *p, uint64_t path_va,
                             uint64_t path_len);
int64_t slyz_r3_sys_fs_copy(struct Process *p, uint64_t src_va, uint64_t src_len,
                            uint64_t dst_va, uint64_t dst_len);
int64_t slyz_r3_sys_fs_move(struct Process *p, uint64_t src_va, uint64_t src_len,
                            uint64_t dst_va, uint64_t dst_len);
int64_t slyz_r3_sys_fs_stat(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va);

/* ============================================================
 * 通知系统（T2）入口
 * ------------------------------------------------------------
 * 独立的 notification.c 实现队列、折叠、持久化与 UI；这里只做
 * "用户态参数 -> 内核结构"的搬运与权限/参数校验。
 * ============================================================ */

int64_t slyz_r3_sys_notify_send(struct Process *p, uint64_t req_va);
int64_t slyz_r3_sys_notify_cancel(struct Process *p, uint64_t id);
int64_t slyz_r3_sys_notify_list(struct Process *p, uint64_t index,
                                uint64_t entry_va);
int64_t slyz_r3_sys_notify_action(struct Process *p, uint64_t action_va);

/* 补充动作：计数、已读、删除。与 cancel 区分开是因为"标记已读"
 * 绝不能顺手把通知删掉。三条都只允许操作本进程自己发的通知。 */
int64_t slyz_r3_sys_notify_count(struct Process *p);
int64_t slyz_r3_sys_notify_read(struct Process *p, uint64_t id);
int64_t slyz_r3_sys_notify_remove(struct Process *p, uint64_t id);

#endif /* SLYZ_RING3_H */
