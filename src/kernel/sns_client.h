/* ============================================================
 * sns_client.h - SNS 推送客户端
 * ------------------------------------------------------------
 * 服务端已经上线（services/sns，https://sns.ruanftrix.cn），
 * 这里只做客户端：注册设备、拉取消息、ack 删除、失败降级。
 *
 * 与本地通知的关系是"两条独立链路"：
 *   本机应用直接 notify.send -> 内核队列 -> toast（不经过网络）；
 *   SNS 拉到的消息       -> 同一个内核队列 -> toast。
 * 网络不可用时 SNS 客户端整体静默，本地通知一行代码都不受影响。
 * ============================================================ */

#ifndef SNS_CLIENT_H
#define SNS_CLIENT_H

#include <stdint.h>

#define SNS_CFG_PATH   "etc\\sns.cfg"
#define SNS_DEVICE_ID  "etc\\device.id"

/* 读配置并准备设备标识。SlyzFS 挂载之后调用一次。
 * 配置缺失或 enabled=0 时客户端保持休眠（不是错误）。 */
void sns_client_init(void);

/* 每帧调用。内部是"等待 -> 发请求 -> 轮询结果"的状态机，
 * 所有网络动作都走异步 HTTP 任务，绝不在这里同步等待——
 * 同步等待会把桌面主循环冻住（DNS + TLS 最坏六秒）。 */
void sns_client_tick(void);

/* 1 = 已配置且拿到设备 token，可以拉取。 */
int sns_client_ready(void);

/* 人工触发一次拉取（设置页的"立即同步"、诊断命令）。 */
void sns_client_pull_now(void);

/* 一行状态文本，供设置页与 bootinfo 显示。 */
const char *sns_client_status(void);

#endif /* SNS_CLIENT_H */
