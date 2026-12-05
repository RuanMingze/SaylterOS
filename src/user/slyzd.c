/* ============================================================
 * slyzd.c - Ring3 Slyz 服务宿主（WebDAV 守护进程）
 * ------------------------------------------------------------
 * 这是运行在 ring 3 的原生小程序：它通过 int 0x80 取得最小系统
 * 能力（文件、TCP 服务端、账户校验），把 SlyzVM3 解释器搬进用户
 * 态，然后从 SlyzFS 读取 system\services\webdav.slyz3 并执行。
 *
 * 安全边界：
 *   - 进程能力位由内核加载时授予；本程序只能监听端口、访问
 *     srv\webdav 共享目录，不能读取 etc\shadow 或写系统目录；
 *   - 共享目录绑定后内核丢弃 root 凭证，每次请求必须先通过
 *     auth.basic 校验，再由内核把 FS 凭证切到该 uid；
 *   - VM 或宿主崩溃只杀死本进程，内核与 shell/GUI 继续运行，
 *     内核 supervisor 会在 2 秒后重新加载。
 *
 * 内存：全部通过 SYS_SBRK 从进程堆分配；VM 的字符串/数组回收走
 * 本文件的 first-fit 分配器，不依赖 libc。
 * ============================================================ */

#include <stdint.h>
#include "slyz3.h"
#include "saylter_syscall.h"

/* 宿主侧的路径缓冲：SlyzFS 路径上限 1024，另加共享目录前缀余量。 */
#define PROC_SHARE_TEXT_MAX 128
#define HOST_PATH_BUF       1200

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

static long svc_yield(void) {
    return sys_call3(SYS_SERVICE_YIELD, 0, 0, 0);
}

static long svc_wait(long ms) {
    if (ms < 0) ms = 0;
    return sys_call3(SYS_SERVICE_WAIT, ms, 0, 0);
}

/* ============================================================
 * 基础字符串 / 内存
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

/* ============================================================
 * 堆分配器（first-fit + 相邻合并）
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
    long old = sys_call3(SYS_SBRK, (long)bytes, 0, 0);
    if (old < 0) {
        svc_log("[slyzd] sbrk failed\n");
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
    svc_log_int("[slyzd] heap alloc failed bytes=", (long)bytes);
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

static void *vm_alloc(uint32_t bytes) {
    return heap_alloc(bytes);
}

static void vm_free(void *ptr) {
    heap_release(ptr);
}

/* ============================================================
 * 文件系统辅助
 * ============================================================ */

static struct SaylterStat g_stat;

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

static int fs_write_all(const char *path, const uint8_t *data, uint32_t len) {
    int fd = fs_open_path(path, 1);
    if (fd < 0) return -1;
    uint32_t done = 0;
    while (done < len) {
        int n = fs_write_fd(fd, data + done, len - done);
        if (n <= 0) break;
        done += (uint32_t)n;
    }
    fs_close_fd(fd);
    return done == len ? (int)len : -1;
}

/* ============================================================
 * 配置与共享目录
 * ============================================================ */

static char g_share[PROC_SHARE_TEXT_MAX];
static int  g_port = 8080;
static int  g_enabled = 1;

static void config_defaults(void) {
    s_copy(g_share, (int)sizeof(g_share), "srv\\webdav");
    g_port = 8080;
    g_enabled = 1;
}

static void config_parse(const char *text) {
    char line[160];
    int li = 0;
    for (int i = 0; ; i++) {
        char c = text[i];
        if (c == '\r') continue;
        if (c != '\n' && c != '\0') {
            if (li < (int)sizeof(line) - 1) line[li++] = c;
            continue;
        }
        line[li] = '\0';
        li = 0;

        int s = 0;
        while (line[s] == ' ' || line[s] == '\t') s++;
        if (line[s] == '\0' || line[s] == '#') {
            if (c == '\0') break;
            continue;
        }
        char *eq = line + s;
        while (*eq && *eq != '=') eq++;
        if (*eq == '=') {
            *eq = '\0';
            char *key = line + s;
            char *val = eq + 1;
            while (*val == ' ' || *val == '\t') val++;
            int vl = s_len(val);
            while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = '\0';

            if (s_icmp(key, "enabled") == 0) {
                g_enabled = (s_icmp(val, "1") == 0 || s_icmp(val, "true") == 0 ||
                             s_icmp(val, "on") == 0);
            } else if (s_icmp(key, "port") == 0) {
                int v = 0;
                int ok = 1;
                for (const char *p = val; *p; p++) {
                    if (*p < '0' || *p > '9') { ok = 0; break; }
                    v = v * 10 + (*p - '0');
                    if (v > 65535) { ok = 0; break; }
                }
                if (ok && v >= 1024 && v <= 65535) g_port = v;
            } else if (s_icmp(key, "share") == 0) {
                if (s_ncmp(val, "srv", 3) == 0 &&
                    (val[3] == '\0' || val[3] == '\\')) {
                    s_copy(g_share, (int)sizeof(g_share), val);
                }
            }
        }
        if (c == '\0') break;
    }
}

/* 把 Slyz 程序里的相对路径映射到沙箱内。 */
static int host_path(const char *in, char *out, int cap) {
    if (!in || !out || cap < 8) return 0;
    if (s_ncmp(in, "C:", 2) == 0 || s_ncmp(in, "c:", 2) == 0) {
        const char *p = in + 2;
        while (*p == '\\' || *p == '/') p++;
        s_copy(out, cap, p);
        return 1;
    }
    if (s_ncmp(in, "srv", 3) == 0 && (in[3] == '\\' || in[3] == '/' || in[3] == '\0')) {
        s_copy(out, cap, in);
        return 1;
    }
    if (in[0] == '\0' || (in[0] == '.' && in[1] == '\0') ||
        (in[0] == '/' && in[1] == '\0') || (in[0] == '\\' && in[1] == '\0')) {
        s_copy(out, cap, g_share);
        return 1;
    }

    s_copy(out, cap, g_share);
    s_cat(out, cap, "\\");
    if (s_len(out) + s_len(in) >= cap) return 0;
    s_cat(out, cap, in);
    return 1;
}

/* ============================================================
 * Slyz 值辅助
 * ============================================================ */

/* slyzvm3.c 只包含解释器，v2 的值访问函数不在用户程序里链接；
 * 这里按 ABI 提供宿主需要的两个只读访问器。 */
const char *slyz_val_str(const struct SlyzVal *v, int *len) {
    if (!v || v->type != SLYZ_T_STR || !v->u.obj) {
        if (len) *len = 0;
        return 0;
    }
    if (len) *len = (int)v->u.obj->len;
    return (const char *)v->u.obj->data;
}

int slyz_val_arr_len(const struct SlyzVal *v) {
    if (!v || v->type != SLYZ_T_ARR || !v->u.obj) return -1;
    return (int)v->u.obj->len;
}

static int arg_int(struct SlyzVal *args, uint16_t argc, int i) {
    if (i >= (int)argc) return 0;
    return (int)slyz_val_int(&args[i]);
}

static const char *arg_str(struct SlyzVal *args, uint16_t argc, int i, int *len) {
    if (i >= (int)argc) {
        if (len) *len = 0;
        return "";
    }
    return slyz_val_str(&args[i], len);
}

static void ret_int(struct SlyzVal *ret, int64_t v) {
    slyz3_ret_int(ret, v);
}

static void print_val(struct Slyz3Vm *vm, const struct SlyzVal *v, int newline) {
    int len = 0;
    const char *s = slyz_val_str(v, &len);
    if (s) {
        svc_write(s, len);
        if (newline) svc_write("\n", 1);
        return;
    }
    if (v->type == SLYZ_T_INT) {
        svc_log_int("", (long)v->u.i);
        return;
    }
    int n = slyz_val_arr_len(v);
    if (n >= 0) {
        char tmp[32];
        tmp[0] = '[';
        int pos = 1;
        if (n == 0) {
            tmp[pos++] = ']';
        } else {
            int vv = n;
            char rev[16];
            int r = 0;
            while (vv > 0 && r < 16) { rev[r++] = (char)('0' + vv % 10); vv /= 10; }
            while (r > 0 && pos < 20) tmp[pos++] = rev[--r];
            tmp[pos++] = ' ';
            tmp[pos++] = 'i';
            tmp[pos++] = 't';
            tmp[pos++] = 'e';
            tmp[pos++] = 'm';
            tmp[pos++] = 's';
            tmp[pos++] = ']';
        }
        svc_write(tmp, pos);
        if (newline) svc_write("\n", 1);
        return;
    }
    svc_log(newline ? "nil\n" : "nil");
}

/* ============================================================
 * 宿主系统调用实现
 * ============================================================ */

static int host_copy_file(const char *src, const char *dst) {
    int in = fs_open_path(src, 0);
    if (in < 0) return -1;
    int out = fs_open_path(dst, 1);
    if (out < 0) {
        fs_close_fd(in);
        return -1;
    }

    uint8_t *buf = (uint8_t *)heap_alloc(8192);
    if (!buf) {
        fs_close_fd(in);
        fs_close_fd(out);
        return -1;
    }

    int total = 0;
    for (;;) {
        int n = fs_read_fd(in, buf, 8192);
        if (n < 0) { total = -1; break; }
        if (n == 0) break;
        int w = fs_write_fd(out, buf, (uint32_t)n);
        if (w != n) { total = -1; break; }
        total += n;
    }
    heap_release(buf);
    fs_close_fd(out);
    fs_close_fd(in);
    return total;
}

static int net_peer_text(int fd, char *out, int cap, int *port_out) {
    struct SaylterPeer peer;
    if (!out || cap < 16) return 0;
    if ((long)sys_call3(SYS_NET_PEER, fd, (long)(uintptr_t)&peer, 0) != 0) return 0;

    uint32_t ip = peer.ip;
    char tmp[24];
    int pos = 0;
    for (int i = 3; i >= 0; i--) {
        uint32_t v = (ip >> (i * 8)) & 0xFFu;
        if (v >= 100) tmp[pos++] = (char)('0' + v / 100);
        if (v >= 10) tmp[pos++] = (char)('0' + (v / 10) % 10);
        tmp[pos++] = (char)('0' + v % 10);
        if (i > 0) tmp[pos++] = '.';
    }
    tmp[pos] = '\0';
    s_copy(out, cap, tmp);
    if (port_out) *port_out = peer.port;
    return 1;
}

static void civil_from_days(uint32_t days, int *year, int *month, int *day) {
    int32_t z = (int32_t)days + 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int32_t y = (int32_t)yoe + era * 400;
    uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    uint32_t mp = (5u * doy + 2u) / 153u;
    uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    int32_t m = (int32_t)mp + (mp < 10u ? 3 : -9);
    y += (m <= 2);
    if (year) *year = (int)y;
    if (month) *month = (int)m;
    if (day) *day = (int)d;
}

static void put2(char *out, int v) {
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
}

static void put4(char *out, int v) {
    out[0] = (char)('0' + (v / 1000) % 10);
    out[1] = (char)('0' + (v / 100) % 10);
    out[2] = (char)('0' + (v / 10) % 10);
    out[3] = (char)('0' + v % 10);
}

static void fmt_http_date(uint32_t epoch, char out[40]) {
    static const char *const wd[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const mo[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    uint32_t days = epoch / 86400u;
    uint32_t secs = epoch % 86400u;
    int y = 1970, m = 1, d = 1;
    civil_from_days(days, &y, &m, &d);
    const char *w = wd[(days + 4u) % 7u];
    const char *mn = mo[(m >= 1 && m <= 12) ? m - 1 : 0];
    out[0] = w[0]; out[1] = w[1]; out[2] = w[2];
    out[3] = ','; out[4] = ' ';
    put2(out + 5, d);
    out[7] = ' ';
    out[8] = mn[0]; out[9] = mn[1]; out[10] = mn[2];
    out[11] = ' ';
    put4(out + 12, y);
    out[16] = ' ';
    put2(out + 17, (int)(secs / 3600u));
    out[19] = ':';
    put2(out + 20, (int)((secs / 60u) % 60u));
    out[22] = ':';
    put2(out + 23, (int)(secs % 60u));
    out[25] = ' ';
    out[26] = 'G'; out[27] = 'M'; out[28] = 'T'; out[29] = '\0';
}

static void fmt_iso_date(uint32_t epoch, char out[24]) {
    uint32_t days = epoch / 86400u;
    uint32_t secs = epoch % 86400u;
    int y = 1970, m = 1, d = 1;
    civil_from_days(days, &y, &m, &d);
    put4(out + 0, y);
    out[4] = '-';
    put2(out + 5, m);
    out[7] = '-';
    put2(out + 8, d);
    out[10] = 'T';
    put2(out + 11, (int)(secs / 3600u));
    out[13] = ':';
    put2(out + 14, (int)((secs / 60u) % 60u));
    out[16] = ':';
    put2(out + 17, (int)(secs % 60u));
    out[19] = 'Z';
    out[20] = '\0';
}

static int webdav_sys(struct Slyz3Vm *vm, uint16_t id,
                      struct SlyzVal *args, uint16_t argc,
                      struct SlyzVal *ret) {
    slyz3_ret_nil(ret);

    switch (id) {
    case SLE_SYS_PRINT:
        if (argc > 0) print_val(vm, &args[0], 0);
        return 0;
    case SLE_SYS_PRINTLN:
        if (argc > 0) print_val(vm, &args[0], 1);
        return 0;
    case SLE_SYS_EPRINT:
        if (argc > 0) print_val(vm, &args[0], 1);
        return 0;

    case SLE_SYS_FS_READ: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) return 0;
        int n = 0;
        uint8_t *data = fs_read_all(full, &n, 1024 * 1024);
        if (!data) {
            ret_int(ret, -1);
            return 0;
        }
        if (slyz3_ret_str(vm, ret, (const char *)data, n) == 0) ret_int(ret, -1);
        heap_release(data);
        return 0;
    }

    case SLE_SYS_FS_WRITE: {
        int plen = 0, dlen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        const char *data = arg_str(args, argc, 1, &dlen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        ret_int(ret, fs_write_all(full, (const uint8_t *)data, (uint32_t)dlen));
        return 0;
    }

    case SLE_SYS_FS_EXISTS: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, 0); return 0; }
        struct SaylterStat st;
        ret_int(ret, fs_stat_path(full, &st) == 0 ? 1 : 0);
        return 0;
    }

    case SLE_SYS_FS_LIST: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        struct SaylterStat *list = (struct SaylterStat *)heap_alloc(
            sizeof(struct SaylterStat) * 200);
        if (!list) { ret_int(ret, -1); return 0; }
        int n = (int)sys_call3(SYS_FS_LIST, (long)(uintptr_t)full,
                               (long)(uintptr_t)list, 200);
        if (n < 0) { heap_release(list); ret_int(ret, -1); return 0; }
        struct SlyzVal arr;
        if (!slyz3_ret_arr(vm, &arr, n)) { heap_release(list); ret_int(ret, -1); return 0; }
        for (int i = 0; i < n; i++) {
            struct SlyzVal s;
            if (!slyz3_ret_str(vm, &s, list[i].name, s_len(list[i].name))) continue;
            slyz3_arr_set(vm, &arr, i, s);
        }
        *ret = arr;
        heap_release(list);
        return 0;
    }

    case SLE_SYS_FS_ENTRIES:
    case SLE_SYS_FS_LIST_EX: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        struct SaylterStat *list = (struct SaylterStat *)heap_alloc(
            sizeof(struct SaylterStat) * 200);
        if (!list) { ret_int(ret, -1); return 0; }
        int n = (int)sys_call3(SYS_FS_LIST, (long)(uintptr_t)full,
                               (long)(uintptr_t)list, 200);
        if (n < 0) { heap_release(list); ret_int(ret, -1); return 0; }

        struct SlyzVal outer;
        if (!slyz3_ret_arr(vm, &outer, n)) { heap_release(list); ret_int(ret, -1); return 0; }
        for (int i = 0; i < n; i++) {
            struct SlyzVal inner;
            if (!slyz3_ret_arr(vm, &inner, 5)) continue;
            struct SlyzVal v;
            if (slyz3_ret_str(vm, &v, list[i].name, s_len(list[i].name)) != 0)
                slyz3_arr_set(vm, &inner, 0, v);
            slyz3_ret_int(&v, (int64_t)list[i].type);
            slyz3_arr_set(vm, &inner, 1, v);
            slyz3_ret_int(&v, (int64_t)list[i].size);
            slyz3_arr_set(vm, &inner, 2, v);
            slyz3_ret_int(&v, (int64_t)list[i].flags);
            slyz3_arr_set(vm, &inner, 3, v);
            slyz3_ret_int(&v, (int64_t)list[i].modified);
            slyz3_arr_set(vm, &inner, 4, v);
            slyz3_arr_set(vm, &outer, i, inner);
        }
        *ret = outer;
        heap_release(list);
        return 0;
    }

    case SLE_SYS_FS_REMOVE:
    case SLE_SYS_FS_MKDIR:
    case SLE_SYS_FS_RMDIR: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        long nr = (id == SLE_SYS_FS_REMOVE) ? SYS_FS_REMOVE :
                  (id == SLE_SYS_FS_MKDIR) ? SYS_FS_MKDIR : SYS_FS_RMDIR;
        long rc = sys_call3(nr, (long)(uintptr_t)full, 0, 0);
        ret_int(ret, rc);
        return 0;
    }

    case SLE_SYS_FS_COPY: {
        int alen = 0, blen = 0;
        const char *a = arg_str(args, argc, 0, &alen);
        const char *b = arg_str(args, argc, 1, &blen);
        char fa[HOST_PATH_BUF];
        char fb[HOST_PATH_BUF];
        if (!host_path(a, fa, (int)sizeof(fa)) || !host_path(b, fb, (int)sizeof(fb))) {
            ret_int(ret, -1);
            return 0;
        }
        ret_int(ret, host_copy_file(fa, fb));
        return 0;
    }

    case SLE_SYS_FS_MOVE: {
        int alen = 0, blen = 0;
        const char *a = arg_str(args, argc, 0, &alen);
        const char *b = arg_str(args, argc, 1, &blen);
        char fa[HOST_PATH_BUF];
        char fb[HOST_PATH_BUF];
        if (!host_path(a, fa, (int)sizeof(fa)) || !host_path(b, fb, (int)sizeof(fb))) {
            ret_int(ret, -1);
            return 0;
        }
        long rc = sys_call3(SYS_FS_RENAME, (long)(uintptr_t)fa, (long)(uintptr_t)fb, 0);
        ret_int(ret, rc == 0 ? 0 : -1);
        return 0;
    }

    case SLE_SYS_TIME_NOW:
        ret_int(ret, sys_call3(SYS_TIME_EPOCH, 0, 0, 0));
        return 0;
    case SLE_SYS_TIME_HTTP: {
        int ts = arg_int(args, argc, 0);
        char buf[40];
        fmt_http_date((uint32_t)ts, buf);
        slyz3_ret_str(vm, ret, buf, s_len(buf));
        return 0;
    }
    case SLE_SYS_TIME_ISO: {
        int ts = arg_int(args, argc, 0);
        char buf[24];
        fmt_iso_date((uint32_t)ts, buf);
        slyz3_ret_str(vm, ret, buf, s_len(buf));
        return 0;
    }
    case SLE_SYS_TIME_MS:
        ret_int(ret, sys_call3(SYS_UPTIME_MS, 0, 0, 0));
        return 0;
    case SLE_SYS_SLEEP: {
        int ms = arg_int(args, argc, 0);
        if (ms < 0) ms = 0;
        svc_wait(ms);
        return 0;
    }

    case SLE_SYS_NET_LISTEN: {
        int port = arg_int(args, argc, 0);
        long rc = sys_call3(SYS_NET_LISTEN, port, 0, 0);
        ret_int(ret, rc);
        return 0;
    }
    case SLE_SYS_NET_ACCEPT: {
        long fd = sys_call3(SYS_NET_ACCEPT, 0, 0, 0);
        ret_int(ret, fd);
        return 0;
    }
    case SLE_SYS_NET_RECV: {
        int fd = arg_int(args, argc, 0);
        int max = arg_int(args, argc, 1);
        if (max <= 0 || max > 8192) max = 8192;
        uint8_t *buf = (uint8_t *)heap_alloc((uint32_t)max);
        if (!buf) { svc_log("[slyzd] recv buffer alloc failed\n"); ret_int(ret, -1); return 0; }
        long n = sys_call3(SYS_NET_RECV, fd, (long)(uintptr_t)buf, max);
        if (n > 0) {
            if (slyz3_ret_str(vm, ret, (const char *)buf, (int)n) == 0) ret_int(ret, -1);
        } else if (n == 0) {
            slyz3_ret_nil(ret);
        } else {
            ret_int(ret, -1);
        }
        heap_release(buf);
        return 0;
    }
    case SLE_SYS_NET_SEND: {
        int fd = arg_int(args, argc, 0);
        int dlen = 0;
        const char *data = arg_str(args, argc, 1, &dlen);
        long n = sys_call3(SYS_NET_SEND, fd, (long)(uintptr_t)data, dlen);
        ret_int(ret, n);
        return 0;
    }
    case SLE_SYS_NET_CLOSE: {
        int fd = arg_int(args, argc, 0);
        ret_int(ret, sys_call3(SYS_NET_CLOSE, fd, 0, 0));
        return 0;
    }
    case SLE_SYS_NET_PEER: {
        int fd = arg_int(args, argc, 0);
        char ip[24];
        int port = 0;
        if (!net_peer_text(fd, ip, (int)sizeof(ip), &port)) { ret_int(ret, -1); return 0; }
        struct SlyzVal arr;
        if (!slyz3_ret_arr(vm, &arr, 2)) { ret_int(ret, -1); return 0; }
        struct SlyzVal v;
        if (slyz3_ret_str(vm, &v, ip, s_len(ip)) != 0) slyz3_arr_set(vm, &arr, 0, v);
        slyz3_ret_int(&v, port);
        slyz3_arr_set(vm, &arr, 1, v);
        *ret = arr;
        return 0;
    }

    case SLE_SYS_AUTH_BASIC: {
        int hlen = 0;
        const char *hdr = arg_str(args, argc, 0, &hlen);
        long uid = sys_call3(SYS_AUTH_BASIC, (long)(uintptr_t)hdr, hlen, 0);
        if (uid >= 0) {
            sys_call3(SYS_FS_SETUID, uid, 0, 0);
            ret_int(ret, uid);
        } else {
            sys_call3(SYS_FS_SETUID, 0xFFFF, 0, 0);
            ret_int(ret, -1);
        }
        return 0;
    }

    case SLE_SYS_FS_SETUID: {
        int uid = arg_int(args, argc, 0);
        ret_int(ret, sys_call3(SYS_FS_SETUID, uid, 0, 0));
        return 0;
    }

    case SLE_SYS_SERVICE_BIND: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        s_copy(full, (int)sizeof(full), path);
        long rc = sys_call3(SYS_SERVICE_BIND, (long)(uintptr_t)full, 0, 0);
        if (rc == 0) s_copy(g_share, (int)sizeof(g_share), path);
        ret_int(ret, rc);
        return 0;
    }

    case SLE_SYS_FS_OPEN: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        int mode = arg_int(args, argc, 1);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        int fd = fs_open_path(full, mode);
        ret_int(ret, fd);
        return 0;
    }
    case SLE_SYS_FS_READ_FD: {
        int fd = arg_int(args, argc, 0);
        int max = arg_int(args, argc, 1);
        if (max <= 0 || max > 65536) max = 8192;
        uint8_t *buf = (uint8_t *)heap_alloc((uint32_t)max);
        if (!buf) { ret_int(ret, -1); return 0; }
        int n = fs_read_fd(fd, buf, (uint32_t)max);
        if (n > 0) {
            if (slyz3_ret_str(vm, ret, (const char *)buf, n) == 0) ret_int(ret, -1);
        } else if (n == 0) {
            slyz3_ret_nil(ret);
        } else {
            ret_int(ret, -1);
        }
        heap_release(buf);
        return 0;
    }
    case SLE_SYS_FS_WRITE_FD: {
        int fd = arg_int(args, argc, 0);
        int dlen = 0;
        const char *data = arg_str(args, argc, 1, &dlen);
        ret_int(ret, fs_write_fd(fd, data, (uint32_t)dlen));
        return 0;
    }
    case SLE_SYS_FS_SEEK: {
        int fd = arg_int(args, argc, 0);
        int off = arg_int(args, argc, 1);
        ret_int(ret, sys_call3(SYS_FS_SEEK, fd, off, 0));
        return 0;
    }
    case SLE_SYS_FS_CLOSE: {
        int fd = arg_int(args, argc, 0);
        ret_int(ret, fs_close_fd(fd));
        return 0;
    }
    case SLE_SYS_FS_STAT: {
        int plen = 0;
        const char *path = arg_str(args, argc, 0, &plen);
        char full[HOST_PATH_BUF];
        if (!host_path(path, full, (int)sizeof(full))) { ret_int(ret, -1); return 0; }
        struct SaylterStat st;
        if (fs_stat_path(full, &st) != 0) { ret_int(ret, -1); return 0; }

        struct SlyzVal arr;
        if (!slyz3_ret_arr(vm, &arr, 8)) { ret_int(ret, -1); return 0; }
        struct SlyzVal v;
        slyz3_ret_int(&v, (int64_t)st.type);    slyz3_arr_set(vm, &arr, 0, v);
        slyz3_ret_int(&v, (int64_t)st.flags);   slyz3_arr_set(vm, &arr, 1, v);
        slyz3_ret_int(&v, (int64_t)st.size);    slyz3_arr_set(vm, &arr, 2, v);
        slyz3_ret_int(&v, (int64_t)st.modified);slyz3_arr_set(vm, &arr, 3, v);
        slyz3_ret_int(&v, (int64_t)st.created); slyz3_arr_set(vm, &arr, 4, v);
        slyz3_ret_int(&v, (int64_t)st.mode);    slyz3_arr_set(vm, &arr, 5, v);
        slyz3_ret_int(&v, (int64_t)st.uid);     slyz3_arr_set(vm, &arr, 6, v);
        slyz3_ret_int(&v, (int64_t)st.gid);     slyz3_arr_set(vm, &arr, 7, v);
        *ret = arr;
        return 0;
    }

    case SLE_SYS_CFG_GET: {
        int klen = 0;
        const char *key = arg_str(args, argc, 0, &klen);
        if (s_icmp(key, "webdav.port") == 0) {
            ret_int(ret, g_port);
        } else if (s_icmp(key, "webdav.enabled") == 0) {
            ret_int(ret, g_enabled);
        } else if (s_icmp(key, "webdav.share") == 0) {
            slyz3_ret_str(vm, ret, g_share, s_len(g_share));
        }
        return 0;
    }

    case SLE_SYS_EXIT: {
        int code = arg_int(args, argc, 0);
        slyz3vm_request_exit(vm, code);
        return 0;
    }

    default:
        return 0;
    }
}

/* ============================================================
 * 入口
 * ============================================================ */

static const struct Slyz3Ops g_ops = {
    webdav_sys,
    vm_alloc,
    vm_free,
    0,
    svc_log
};

static const char *const g_service_path = "system\\apps\\webdav.slyz3";
static const char *const g_config_path = "etc\\webdav.cfg";

void __attribute__((section(".text.start"), noreturn)) _start(void) {
    config_defaults();

    /* 读取配置：失败时使用默认值，不阻塞服务启动。 */
    int clen = 0;
    uint8_t *cfg = fs_read_all(g_config_path, &clen, 8192);
    if (cfg) {
        config_parse((const char *)cfg);
        heap_release(cfg);
    }

    svc_log("[slyzd] ring3 service host starting\n");

    if (!g_enabled) {
        svc_log("[slyzd] webdav disabled by etc\\webdav.cfg\n");
        for (;;) svc_wait(1000);
    }

    int img_len = 0;
    uint8_t *image = fs_read_all(g_service_path, &img_len, 1024 * 1024);
    if (!image) {
        svc_log("[slyzd] cannot read ");
        svc_log(g_service_path);
        svc_log("\n");
        svc_wait(2000);
        sys_call3(SYS_EXIT, 2, 0, 0);
    }

    if (!slyz3_is_binary(image, img_len)) {
        svc_log("[slyzd] webdav.slyz3 is not a SLYZ3 image\n");
        heap_release(image);
        svc_wait(2000);
        sys_call3(SYS_EXIT, 3, 0, 0);
    }

    /* 程序和配置已经读入内存，此时才绑定共享目录并丢弃 root 凭证；
     * 之后所有 FS 访问都必须先通过 auth.basic 切换 uid。 */
    long bind_rc = sys_call3(SYS_SERVICE_BIND, (long)(uintptr_t)g_share, 0, 0);
    if (bind_rc != 0) {
        svc_log_int("[slyzd] bind failed: ", bind_rc);
        heap_release(image);
        svc_wait(2000);
        sys_call3(SYS_EXIT, 1, 0, 0);
    }

    long lr = sys_call3(SYS_NET_LISTEN, g_port, 0, 0);
    if (lr != 0) {
        svc_log_int("[slyzd] listen failed: ", lr);
        heap_release(image);
        svc_wait(2000);
        sys_call3(SYS_EXIT, 4, 0, 0);
    }
    svc_log_int("[slyzd] listening on port ", g_port);

    struct Slyz3Vm *vm = slyz3vm_create(image, img_len, &g_ops, "webdav");
    if (!vm) {
        svc_log("[slyzd] VM create failed\n");
        heap_release(image);
        svc_wait(2000);
        sys_call3(SYS_EXIT, 5, 0, 0);
    }

    for (;;) {
        int rc = slyz3vm_step(vm, 4000);
        if (rc == 0) {
            svc_log("[slyzd] webdav program exited\n");
            break;
        }
        if (rc < 0) {
            svc_log("[slyzd] webdav runtime error: ");
            const char *err = slyz3vm_error(vm);
            svc_log(err ? err : "unknown");
            svc_log("\n");
            break;
        }
        /* 每个解释器时间片把 CPU 还给内核，保证 shell/GUI 响应。 */
        svc_yield();
    }

    slyz3vm_destroy(vm);
    heap_release(image);
    svc_wait(2000);
    sys_call3(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
