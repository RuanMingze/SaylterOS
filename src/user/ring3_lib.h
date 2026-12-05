/* ============================================================
 * ring3_lib.h - Ring3 常驻服务的最小运行时（header-only）
 * ------------------------------------------------------------
 * 被控端 rcd 与 WebDAV 宿主运行在同一个裸机用户态环境：
 *   - 没有 libc、没有链接器运行时；
 *   - 系统调用使用 int 0x80，参数走 rdi/rsi/rdx/r10；
 *   - 内存全部来自 SYS_SBRK，本文件提供 first-fit + 合并的堆；
 *   - 文件访问走 SYS_FS_*，只用于服务启动阶段读取配置。
 *
 * 这个头文件只包含头文件级实现，方便 rcd.c / rcd_screen.c /
 * remote_tls.c 共享，而不引入额外目标文件。
 * ============================================================ */

#ifndef SAYLTER_RING3_LIB_H
#define SAYLTER_RING3_LIB_H

#include <stdint.h>
#include "saylter_syscall.h"

/* ============================================================
 * 系统调用
 * ============================================================ */

static inline long sys_call3(long nr, long a, long b, long c) {
    register long rax __asm__("rax") = nr;
    register long rdi __asm__("rdi") = a;
    register long rsi __asm__("rsi") = b;
    register long rdx __asm__("rdx") = c;
    register long r10 __asm__("r10") = 0;
    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                      : "memory", "cc");
    return rax;
}

static inline long sys_call4(long nr, long a, long b, long c, long d) {
    register long rax __asm__("rax") = nr;
    register long rdi __asm__("rdi") = a;
    register long rsi __asm__("rsi") = b;
    register long rdx __asm__("rdx") = c;
    register long r10 __asm__("r10") = d;
    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                      : "memory", "cc");
    return rax;
}

static inline long svc_yield(void) {
    return sys_call3(SYS_SERVICE_YIELD, 0, 0, 0);
}

static inline long svc_wait(long ms) {
    if (ms < 0) ms = 0;
    return sys_call3(SYS_SERVICE_WAIT, ms, 0, 0);
}

static inline uint32_t svc_now_ms(void) {
    return (uint32_t)sys_call3(SYS_UPTIME_MS, 0, 0, 0);
}

static inline long svc_sbrk(uint32_t bytes) {
    return sys_call3(SYS_SBRK, (long)bytes, 0, 0);
}

/* ============================================================
 * 输出
 * ============================================================ */

static void svc_write(const char *s, int len) {
    if (s && len > 0) sys_call3(SYS_WRITE, (long)(uintptr_t)s, (long)len, 0);
}

static void svc_log(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    svc_write(s, n);
}

static void svc_log_int(const char *prefix, long v) {
    svc_log(prefix);
    char tmp[24];
    int n = 0;
    if (v < 0) {
        tmp[n++] = '-';
        v = -v;
    }
    char rev[20];
    int r = 0;
    if (v == 0) rev[r++] = '0';
    while (v > 0 && r < (int)sizeof(rev)) {
        rev[r++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (r > 0) tmp[n++] = rev[--r];
    svc_write(tmp, n);
    svc_log("\n");
}

static void svc_log_hex(const char *prefix, uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    svc_log(prefix);
    char tmp[11];
    tmp[0] = '0';
    tmp[1] = 'x';
    for (int i = 0; i < 8; i++) {
        tmp[2 + i] = hex[(v >> (28 - i * 4)) & 0xF];
    }
    tmp[10] = '\0';
    svc_log(tmp);
    svc_log("\n");
}

/* ============================================================
 * 字符串 / 内存
 * ============================================================ */

static int s_len(const char *s) {
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int s_cmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int s_ncmp(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == 0) return 0;
    }
    return 0;
}

static int s_icmp(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void s_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0) return;
    if (src) {
        while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    }
    dst[i] = '\0';
}

static void s_cat(char *dst, int cap, const char *src) {
    if (!dst || cap <= 0 || !src) return;
    int n = s_len(dst);
    int i = 0;
    while (src[i] && n + i < cap - 1) { dst[n + i] = src[i]; i++; }
    dst[n + i] = '\0';
}

static void m_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void m_zero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static int m_cmp(const void *a, const void *b, uint32_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (uint32_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

/* 十六进制（小写）编解码。返回写入字节数；bad hex 返回 -1。 */
static int hex_decode(const char *in, uint32_t in_len, uint8_t *out, uint32_t cap) {
    if ((in_len & 1u) != 0 || in_len / 2u > cap) return -1;
    uint32_t n = 0;
    for (uint32_t i = 0; i < in_len; i += 2) {
        int hi = -1, lo = -1;
        char a = in[i], b = in[i + 1];
        if (a >= '0' && a <= '9') hi = a - '0';
        else if (a >= 'a' && a <= 'f') hi = a - 'a' + 10;
        else if (a >= 'A' && a <= 'F') hi = a - 'A' + 10;
        if (b >= '0' && b <= '9') lo = b - '0';
        else if (b >= 'a' && b <= 'f') lo = b - 'a' + 10;
        else if (b >= 'A' && b <= 'F') lo = b - 'A' + 10;
        if (hi < 0 || lo < 0) return -1;
        out[n++] = (uint8_t)((hi << 4) | lo);
    }
    return (int)n;
}

/* ============================================================
 * 堆：first-fit + 相邻合并
 * ============================================================ */

struct HeapBlock {
    uint32_t size;              /* 数据区字节数 */
    uint32_t free;
    struct HeapBlock *next;
};

static struct HeapBlock *g_heap;
static uint8_t *g_heap_end;

static int heap_grow(uint32_t bytes) {
    if (bytes < 65536u) bytes = 65536u;
    bytes = (bytes + 4095u) & ~4095u;
    long old = svc_sbrk(bytes);
    if (old < 0) {
        svc_log("[rcd] sbrk failed\n");
        return 0;
    }
    uint8_t *base = (uint8_t *)(uintptr_t)old;
    struct HeapBlock *b = (struct HeapBlock *)base;
    b->size = bytes - (uint32_t)sizeof(struct HeapBlock);
    b->free = 1;
    b->next = 0;
    g_heap_end = base + bytes;

    if (!g_heap) {
        g_heap = b;
    } else {
        struct HeapBlock *p = g_heap;
        while (p->next) p = p->next;
        p->next = b;
    }
    return 1;
}

static void *heap_alloc(uint32_t bytes) {
    if (bytes == 0) bytes = 1;
    bytes = (bytes + 15u) & ~15u;

    for (int pass = 0; pass < 2; pass++) {
        for (struct HeapBlock *b = g_heap; b; b = b->next) {
            if (!b->free || b->size < bytes) continue;
            uint32_t remain = b->size - bytes;
            if (remain >= sizeof(struct HeapBlock) + 16u) {
                struct HeapBlock *n =
                    (struct HeapBlock *)((uint8_t *)b + sizeof(struct HeapBlock) + bytes);
                n->size = remain - (uint32_t)sizeof(struct HeapBlock);
                n->free = 1;
                n->next = b->next;
                b->next = n;
                b->size = bytes;
            }
            b->free = 0;
            return (void *)((uint8_t *)b + sizeof(struct HeapBlock));
        }
        if (pass == 0) {
            if (!heap_grow(bytes + 65536u)) return 0;
        }
    }
    svc_log_int("[rcd] heap alloc failed bytes=", (long)bytes);
    return 0;
}

static void heap_release(void *ptr) {
    if (!ptr) return;
    struct HeapBlock *b =
        (struct HeapBlock *)((uint8_t *)ptr - sizeof(struct HeapBlock));
    b->free = 1;

    struct HeapBlock *p = g_heap;
    while (p) {
        if (p->free && p->next && p->next->free &&
            (uint8_t *)p + sizeof(struct HeapBlock) + p->size == (uint8_t *)p->next) {
            p->size += (uint32_t)sizeof(struct HeapBlock) + p->next->size;
            p->next = p->next->next;
            continue;
        }
        p = p->next;
    }
}

/* ============================================================
 * 文件系统（仅服务启动阶段）
 * ============================================================ */

static int fs_stat_path(const char *path, struct SaylterStat *out) {
    return (int)sys_call3(SYS_FS_STAT, (long)(uintptr_t)path,
                          (long)(uintptr_t)out, 0);
}

static int fs_open_path(const char *path, int mode) {
    return (int)sys_call3(SYS_FS_OPEN, (long)(uintptr_t)path, mode, 0);
}

static int fs_read_fd(int fd, void *buf, uint32_t len) {
    return (int)sys_call3(SYS_FS_READ, fd, (long)(uintptr_t)buf, (long)len);
}

static int fs_write_fd(int fd, const void *buf, uint32_t len) {
    return (int)sys_call3(SYS_FS_WRITE, fd, (long)(uintptr_t)buf, (long)len);
}

static int fs_close_fd(int fd) {
    return (int)sys_call3(SYS_FS_CLOSE, fd, 0, 0);
}

static uint8_t *fs_read_all(const char *path, int *out_len, int max) {
    struct SaylterStat st;
    if (fs_stat_path(path, &st) != 0) return 0;
    if (st.type != 1) return 0;
    if (st.size == 0 || st.size > (uint32_t)max) return 0;

    uint8_t *buf = (uint8_t *)heap_alloc(st.size + 1);
    if (!buf) return 0;

    int fd = fs_open_path(path, 0);
    if (fd < 0) {
        heap_release(buf);
        return 0;
    }

    uint32_t got = 0;
    while (got < st.size) {
        int n = fs_read_fd(fd, buf + got, st.size - got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    fs_close_fd(fd);

    if (got != st.size) {
        heap_release(buf);
        return 0;
    }
    buf[got] = '\0';
    if (out_len) *out_len = (int)got;
    return buf;
}

/* ============================================================
 * 网络
 * ============================================================ */

static int net_listen_port(int port) {
    return (int)sys_call3(SYS_NET_LISTEN, port, 0, 0);
}

static int net_accept_fd(void) {
    return (int)sys_call3(SYS_NET_ACCEPT, 0, 0, 0);
}

static int net_recv_fd(int fd, void *buf, uint32_t len) {
    return (int)sys_call3(SYS_NET_RECV, fd, (long)(uintptr_t)buf, (long)len);
}

static int net_send_fd(int fd, const void *buf, uint32_t len) {
    return (int)sys_call3(SYS_NET_SEND, fd, (long)(uintptr_t)buf, (long)len);
}

static int net_close_fd(int fd) {
    return (int)sys_call3(SYS_NET_CLOSE, fd, 0, 0);
}

static int net_peer_fd(int fd, struct SaylterPeer *out) {
    return (int)sys_call3(SYS_NET_PEER, fd, (long)(uintptr_t)out, 0);
}

#endif /* SAYLTER_RING3_LIB_H */
