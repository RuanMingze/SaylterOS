/* ============================================================
 * saylter_syscall.h - 内核与 ring3 用户程序共享的系统调用 ABI
 * ------------------------------------------------------------
 * 这个文件必须保持"纯 C + 固定布局"：内核和用户程序各自编译，
 * 不能依赖任何一方独有的类型或宏。
 *
 * int 0x80 调用约定：
 *   rax = 调用号
 *   rdi, rsi, rdx, r10, r8, r9 = 参数
 *   rax = 返回值（负值表示错误）
 * ============================================================ */

#ifndef SAYLTER_SYSCALL_H
#define SAYLTER_SYSCALL_H

#include <stdint.h>
#include "remote_proto.h"

enum {
    SYS_EXIT       = 0,
    SYS_WRITE      = 1,
    SYS_GETPID     = 2,
    SYS_YIELD      = 3,
    SYS_PUTCHAR    = 4,
    SYS_FB_MAP     = 5,   /* rdi = struct SaylterFbInfo *，返回 0 = 成功 */
    SYS_INPUT_POLL = 6,   /* 返回下一个按键字符，0 = 当前无输入 */
    SYS_CPU_FEATURES = 7, /* 返回 CPU_FEAT_* 位掩码 */
    SYS_SBRK       = 8,   /* rdi = 需要增加的字节数，返回旧 brk，-1 = 失败 */
    SYS_UPTIME_MS  = 9,   /* 返回系统启动以来的毫秒数（单调递增） */
    SYS_CFG_SET    = 10,  /* rdi = key, rsi = value；0 = 成功，-1 = 不支持 */
    SYS_CFG_GET    = 11,  /* rdi = key, rsi = out, rdx = cap；返回长度或 -1 */
    SYS_PROG_NAME  = 12,  /* rdi = out, rsi = cap；写入当前程序名，返回长度 */

    /* ---- 常驻服务（Ring3 守护进程）----
     * 由 process_service_poll 在空闲点切入；服务用这两个调用把 CPU
     * 还给内核，保证 shell/GUI 不被后台任务饿死。 */
    SYS_SERVICE_YIELD = 13, /* () 让出到下一次空闲调度 */
    SYS_SERVICE_WAIT  = 14, /* rdi = 毫秒；在指定时间前不再进入服务 */

    SYS_TIME_EPOCH    = 15, /* () -> Unix 秒（RTC，拿不到返回 0） */

    /* ---- 认证 ----
     * 输入完整的 Authorization 头（"Basic ...."）。内核负责 base64、
     * 口令校验与“无密码账户拒绝”，成功返回 uid，并把该 uid 记入本进程
     * 的短期可信集合，供 SYS_FS_SETUID 使用。 */
    SYS_AUTH_BASIC    = 16, /* rdi = header, rsi = len -> uid / -errno */
    SYS_FS_SETUID     = 17, /* rdi = uid（必须最近认证成功过）-> 0 / -errno */
    SYS_SERVICE_BIND  = 18, /* rdi = share path；绑定后 FS 只能访问该子树 */

    /* ---- 文件系统 ---- */
    SYS_FS_OPEN       = 20, /* rdi = path, rsi = mode(0 r,1 w,2 a) -> fd */
    SYS_FS_READ       = 21, /* rdi = fd, rsi = buf, rdx = len -> n / -errno */
    SYS_FS_WRITE      = 22, /* rdi = fd, rsi = buf, rdx = len -> n / -errno */
    SYS_FS_SEEK       = 23, /* rdi = fd, rsi = offset -> 0 / -errno */
    SYS_FS_CLOSE      = 24, /* rdi = fd -> 0 */
    SYS_FS_STAT       = 25, /* rdi = path, rsi = struct SaylterStat* -> 0 / -errno */
    SYS_FS_LIST       = 26, /* rdi = path, rsi = out[], rdx = max -> count / -errno */
    SYS_FS_MKDIR      = 27, /* rdi = path -> 0 / -errno */
    SYS_FS_RMDIR      = 28, /* rdi = path -> 0 / -errno */
    SYS_FS_REMOVE     = 29, /* rdi = path -> 0 / -errno */
    SYS_FS_RENAME     = 30, /* rdi = old, rsi = new -> 0 / -errno */

    /* ---- TCP 服务端（WebDAV）----
     * 只暴露监听/接受/收发/关闭，不提供任意连接外发，避免服务进程
     * 变成网络跳板。端口 >= 1024，且需要内核授予 PROC_CAP_NET。 */
    SYS_NET_LISTEN    = 40, /* rdi = port -> 0 / -errno */
    SYS_NET_ACCEPT    = 41, /* () -> fd / -EAGAIN */
    SYS_NET_RECV      = 42, /* rdi = fd, rsi = buf, rdx = len -> n / 0 / -errno */
    SYS_NET_SEND      = 43, /* rdi = fd, rsi = buf, rdx = len -> n / -errno */
    SYS_NET_CLOSE     = 44, /* rdi = fd -> 0 */
    SYS_NET_PEER      = 45, /* rdi = fd, rsi = struct SaylterPeer* -> 0 / -errno */

    /* ---- 远程控制（Pro）----
     * 只有 PROC_CAP_REMOTE 进程可用。默认关闭：被控端在
     * etc\remote.cfg 的 enabled=0 时不会监听。 */
    SYS_SCREEN_MAP    = 46, /* rdi = struct SaylterFbInfo* -> 0；只读映射
                              后缓冲区（屏幕当前合成结果），va 写入 info */
    SYS_INPUT_MOUSE   = 47, /* rdi = x, rsi = y, rdx = buttons, r10 = wheel
                              绝对坐标（屏幕像素），-1 表示保持该轴不变 */
    SYS_INPUT_KEY     = 48, /* rdi = scancode, rsi = down, rdx = extended */
    SYS_REMOTE_STAT   = 49, /* rdi = 0 读取 / 1 上报, rsi = struct RrpStatus* */
    SYS_REMOTE_KICKALL = 50 /* () -> 递增后的 kick 计数，断开全部会话 */
};

/* 文件系统错误码（负值）。 */
#define SAYLTER_EPERM       (-1)
#define SAYLTER_ENOENT      (-2)
#define SAYLTER_EIO         (-3)
#define SAYLTER_EBADF       (-4)
#define SAYLTER_EACCES      (-5)
#define SAYLTER_EEXIST      (-6)
#define SAYLTER_ENOTDIR     (-7)
#define SAYLTER_EISDIR      (-8)
#define SAYLTER_ENOSPC      (-9)
#define SAYLTER_ENAMETOOLONG (-10)
#define SAYLTER_EINVAL      (-11)
#define SAYLTER_EAGAIN      (-12)
#define SAYLTER_ENOTEMPTY   (-13)

#define SAYLTER_STAT_NAME_MAX 256

/* SYS_FS_STAT / SYS_FS_LIST 的元素布局。用户程序与内核各编译一次，
 * 必须保持纯 C、固定宽度、无编译器相关填充。 */
struct SaylterStat {
    uint32_t type;       /* 1 = 文件，2 = 目录 */
    uint32_t flags;      /* bit0 = 受保护 */
    uint32_t size;
    uint32_t modified;   /* Unix 秒，0 = 未知 */
    uint32_t created;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    char     name[SAYLTER_STAT_NAME_MAX];
};

struct SaylterPeer {
    uint32_t ip;         /* 主机字节序 */
    uint16_t port;
    uint16_t reserved;
};

/* 常驻服务镜像头：build.ps1 在平坦二进制前加 40 字节。 */
#define SAYLTER_SVC_MAGIC0 'S'
#define SAYLTER_SVC_MAGIC1 'L'
#define SAYLTER_SVC_MAGIC2 'Y'
#define SAYLTER_SVC_MAGIC3 'Z'
#define SAYLTER_SVC_MAGIC4 'S'
#define SAYLTER_SVC_MAGIC5 'V'
#define SAYLTER_SVC_MAGIC6 'C'
#define SAYLTER_SVC_MAGIC7 '1'

#pragma pack(push, 1)
struct SaylterServiceHeader {
    uint8_t  magic[8];       /* "SLYZSVC1" */
    uint32_t version;        /* 1 */
    uint32_t header_size;    /* sizeof(struct SaylterServiceHeader) */
    uint64_t load_addr;      /* 用户镜像加载地址（USER_BASE） */
    uint32_t image_size;
    uint32_t bss_size;
    uint32_t entry_offset;
    uint32_t reserved;
};
#pragma pack(pop)

/* SYS_CPU_FEATURES 返回位。用户程序据此选择 SSE4.2 / SSE3 / 标量实现。 */
#define CPU_FEAT_SSE    (1u << 0)
#define CPU_FEAT_SSE2   (1u << 1)
#define CPU_FEAT_SSE3   (1u << 2)
#define CPU_FEAT_SSSE3  (1u << 3)
#define CPU_FEAT_SSE41  (1u << 4)
#define CPU_FEAT_SSE42  (1u << 5)
#define CPU_FEAT_AVX    (1u << 6)

/* 最高可用代数：6=SSE4.2 ... 1=SSE，0=标量 */
static inline int saylter_sse_level(uint32_t f) {
    if (f & CPU_FEAT_SSE42) return 6;
    if (f & CPU_FEAT_SSE41) return 5;
    if (f & CPU_FEAT_SSSE3) return 4;
    if (f & CPU_FEAT_SSE3)  return 3;
    if (f & CPU_FEAT_SSE2)  return 2;
    if (f & CPU_FEAT_SSE)   return 1;
    return 0;
}

/* SYS_FB_MAP 的返回结构。内核写入用户地址空间，用户程序只读。 */
struct SaylterFbInfo {
    uint64_t va;        /* 帧缓冲在当前进程中的用户虚拟地址 */
    uint64_t size;      /* 映射大小（字节，页对齐） */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;     /* 每行字节数 */
    uint32_t bpp;
};

#endif /* SAYLTER_SYSCALL_H */
