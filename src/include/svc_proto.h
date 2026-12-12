/* ============================================================
 * svc_proto.h - ring3 服务请求协议（内核与用户态服务共享）
 * ------------------------------------------------------------
 * 这个头文件是"内核 VFS 客户端"与"ring3 文件系统服务（fsd）"
 * 之间唯一的契约，必须保持纯 C、固定布局、不依赖任何一方独有
 * 的类型。
 *
 * 传输层是进程邮箱（SYS_PORT_SEND / SYS_PORT_RECV）：
 *   - 一条消息最多 SVC_MSG_BYTES 字节，拷贝传递，不共享指针；
 *   - 请求与回复使用同一个结构体，回复把结果写回 status / aux；
 *   - seq 由客户端自增，服务原样回填，用于丢弃过期回复；
 *   - magic 防止把非协议消息误当成回复。
 *
 * 协议版本变化时改 SVC_VERSION，两侧都会在握手阶段拒绝旧版本，
 * 避免磁盘格式或字段语义悄悄漂移。
 * ============================================================ */

#ifndef SVC_PROTO_H
#define SVC_PROTO_H

#include <stdint.h>

#define SVC_MAGIC      0x53435631u   /* "SCV1" */
#define SVC_VERSION    1u
#define SVC_MSG_BYTES  512u
#define SVC_PATH_MAX   232
#define SVC_DATA_BYTES 476

/* 内核邮箱的保留端口号：普通进程的端口号等于 pid（0..PROC_MAX-1），
 * 因此 0xFFFFFFFF 不会与任何真实进程冲突。 */
#define SVC_KERNEL_PORT 0xFFFFFFFFu

/* 操作码。数值一旦发布就不再改变，只能追加。 */
enum {
    SVC_OP_PING = 0,    /* 握手：返回版本与扇区数 */
    SVC_OP_OPEN = 1,    /* path, arg=mode(0 只读 / 1 写) -> status=句柄, aux=大小 */
    SVC_OP_READ = 2,    /* handle, arg=长度 -> status=字节数, data */
    SVC_OP_WRITE = 3,   /* handle, arg=长度, data -> status=字节数 */
    SVC_OP_SEEK = 4,    /* handle, arg=偏移 -> status=新偏移 */
    SVC_OP_CLOSE = 5,   /* handle -> status=0 */
    SVC_OP_STAT = 6,    /* path -> status=0, data=VfsSvcStat */
    SVC_OP_LIST = 7,    /* path, arg=起始序号, aux=容量 -> status=条数, data=条目 */
    SVC_OP_CREATE = 8,  /* path -> status=0 */
    SVC_OP_MKDIR = 9,   /* path -> status=0 */
    SVC_OP_RMDIR = 10,  /* path -> status=0 */
    SVC_OP_REMOVE = 11, /* path -> status=0 */
    SVC_OP_RENAME = 12, /* path + extra -> status=0 */
    SVC_OP_FLUSH = 13,  /* 无参数 -> status=0 */
    SVC_OP_USAGE = 14,  /* 卷容量：status=0, aux=总簇, aux2=已用簇 */
    SVC_OP_SYNC = 15,   /* 落盘并回复扇区统计：aux=读次数, aux2=写次数 */

    /* ---- 网络服务（netd） ----
     * 内核把 ARP / ICMP / UDP 帧转发给 netd，这些操作让内核用一个
     * 同步调用完成"探测一个地址"或"解析一个域名"，语义与内核协议栈
     * 的 net_ping / net_dns_resolve 完全一致。 */
    SVC_OP_NET_PING = 16,   /* arg=IPv4（主机序）, aux=超时ms -> aux=RTT ms */
    SVC_OP_NET_DNS = 17,    /* u.p.path=域名, aux=超时ms -> aux=IPv4（主机序） */
    SVC_OP_NET_STATUS = 18, /* -> aux=本机 IP, aux2=链路可用 */
    SVC_OP_NET_UDP = 19,    /* arg=目标IPv4, handle=源端口, aux=负载长度, data */

    /* ---- 图形合成服务（cmpd）：提交一帧的脏矩形 ----
     * u.data 是 int32[4] 数组（x,y,w,h），aux = 矩形数量。
     * 合成器负责裁剪到屏幕范围、丢弃空矩形，再调用 SYS_FB_PRESENT
     * 把后缓冲的对应区域提交到显存。 */
    SVC_OP_FB_PRESENT = 20
};

/* 服务自报的最高操作码，客户端据此拒绝与旧服务通话。 */
#define SVC_OP_MAX SVC_OP_FB_PRESENT

/* 元数据回复体。字段顺序与 VfsStat 保持一致，但这里是协议结构，
 * 不能直接复用内核头文件（用户态服务看不到内核内部类型）。 */
struct VfsSvcStat {
    uint32_t size;
    uint32_t mode;
    uint32_t type;      /* 1 = 文件，2 = 目录 */
    uint32_t mtime;
    uint32_t uid;
    uint32_t gid;
    char     name[64];
};

/* 目录条目回复体（一次最多 5 条：476 / 88 = 5）。名字上限 64 与
 * SlyzFS 的 52 字节文件名上限匹配，超过的一律截断并以 NUL 结尾。 */
struct VfsSvcDirEntry {
    uint32_t type;
    uint32_t size;
    uint32_t mtime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    char     name[64];
};

#define SVC_DIRENT_BYTES   ((uint32_t)sizeof(struct VfsSvcDirEntry))
#define SVC_DIRENT_MAX     (SVC_DATA_BYTES / SVC_DIRENT_BYTES)

/* 请求 / 回复共用结构体。头 32 字节，载荷 480 字节，合计 512。 */
struct SvcMsg {
    uint32_t magic;     /* SVC_MAGIC */
    uint32_t version;   /* SVC_VERSION（请求）；服务回复自己的版本 */
    uint32_t seq;       /* 客户端自增，服务原样回填 */
    uint32_t op;        /* SVC_OP_* */
    uint32_t handle;    /* 服务侧句柄（READ/WRITE/SEEK/CLOSE） */
    uint32_t arg;       /* mode / offset / len / 起始序号 */
    int32_t  status;    /* 回复：>= 0 成功，负值 = SAYLTER_E* */
    uint32_t aux;       /* 附加返回值（大小 / 条数 / 总簇） */
    uint32_t aux2;      /* 第二附加返回值（已用簇 / 扇区计数） */
    union {
        struct {
            char path[SVC_PATH_MAX];
            char extra[SVC_PATH_MAX];
        } p;
        uint8_t data[SVC_DATA_BYTES];
    } u;
};

_Static_assert(sizeof(struct SvcMsg) == SVC_MSG_BYTES,
               "SvcMsg 必须是 512 字节，否则邮箱装不下一条完整请求");
_Static_assert(sizeof(struct VfsSvcDirEntry) == 88,
               "VfsSvcDirEntry 布局变化会让批量列举错位");
_Static_assert(SVC_DIRENT_MAX >= 4,
               "每个回复至少要能装 4 个目录条目");

#endif /* SVC_PROTO_H */
