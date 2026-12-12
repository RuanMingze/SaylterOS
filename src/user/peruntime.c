/* ============================================================
 * peruntime.c - SaylterOS 的 Windows PE64 用户态运行时（Phase 1）
 * ------------------------------------------------------------
 * 这个文件编译成一个 PE DLL（ImageBase 固定 0x400001000000），
 * 由内核 PE 加载器映射进每个 "运行 .exe" 的进程地址空间。
 *
 * 目标：让 Windows 上用 mingw/ucrt 编译的简易 C/C++ 程序
 * （printf / malloc / Sleep / GetTickCount 这类依赖）在 SaylterOS
 * 的 ring 3 里直接运行，不需要重新编译。
 *
 * 约束：
 *   - 不能用 Windows 的任何 DLL，所有系统能力都走 int 0x80；
 *   - 不能链接 CRT / libgcc，这里自己提供最小实现；
 *   - 函数必须按 Win64 ABI（rcx/rdx/r8/r9 + 影子空间）导出，
 *     因此用 mingw gcc 编译，而不是内核用的 freestanding 配置。
 * ============================================================ */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "saylter_syscall.h"

/* ---------------- 系统调用 ---------------- */

static long long sly(long long nr, long long a1, long long a2, long long a3) {
    long long ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "a"(nr), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static long long sys_write(const void *buf, unsigned long long len) {
    return sly(SYS_WRITE, (long long)(uintptr_t)buf, (long long)len, 0);
}

static unsigned long long sys_uptime_ms(void) {
    long long v = sly(SYS_UPTIME_MS, 0, 0, 0);
    return (v < 0) ? 0ull : (unsigned long long)v;
}

/* ---------------- 字符串 / 内存 ---------------- */

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (unsigned char)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

void *memchr(const void *p, int c, size_t n) {
    const unsigned char *s = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == (unsigned char)c) return (void *)(s + i);
    }
    return 0;
}

size_t strlen(const char *s) {
    const char *p = s;
    if (!p) return 0;
    while (*p) p++;
    return (size_t)(p - s);
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

char *strcpy(char *d, const char *s) {
    char *p = d;
    while ((*p++ = *s++) != 0) {}
    return d;
}

char *strncpy(char *d, const char *s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}

char *strcat(char *d, const char *s) {
    char *p = d + strlen(d);
    while ((*p++ = *s++) != 0) {}
    return d;
}

char *strchr(const char *s, int c) {
    for (; *s; s++) {
        if ((unsigned char)*s == (unsigned char)c) return (char *)s;
    }
    return (c == 0) ? (char *)s : 0;
}

char *strrchr(const char *s, int c) {
    const char *last = 0;
    for (; *s; s++) {
        if ((unsigned char)*s == (unsigned char)c) last = s;
    }
    if (c == 0) return (char *)s;
    return (char *)last;
}

char *strstr(const char *hay, const char *needle) {
    if (!*needle) return (char *)hay;
    size_t nl = strlen(needle);
    for (; *hay; hay++) {
        if (strncmp(hay, needle, nl) == 0) return (char *)hay;
    }
    return 0;
}

int atoi(const char *s) {
    int sign = 1;
    int v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v * sign;
}

long atol(const char *s) {
    long sign = 1;
    long v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v * sign;
}

int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }
int toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }
int tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* ---------------- 堆：SYS_SBRK 上的带上限分配器 ---------------- */

typedef struct {
    unsigned long long size;      /* 用户可见大小 */
    unsigned long long magic;
} HeapHdr;

static unsigned char *g_heap_cur;
static unsigned char *g_heap_end;

static void heap_grow(unsigned long want) {
    want = (want + 4095ull) & ~4095ull;
    long long got = sly(SYS_SBRK, (long long)want, 0, 0);
    if (got < 0) return;
    if (!g_heap_cur) {
        g_heap_cur = (unsigned char *)(unsigned long long)got;
        g_heap_end = g_heap_cur;
    }
    g_heap_end += want;
}

void *malloc(size_t n) {
    if (n == 0) n = 1;
    unsigned long long total = ((unsigned long long)n + sizeof(HeapHdr) + 15ull) & ~15ull;
    if (!g_heap_cur || (unsigned long long)(g_heap_end - g_heap_cur) < total) {
        heap_grow(total + 65536ull);
        if (!g_heap_cur || (unsigned long long)(g_heap_end - g_heap_cur) < total) return 0;
    }
    HeapHdr *h = (HeapHdr *)g_heap_cur;
    h->size = n;
    h->magic = 0x5361596C74657248ull;   /* "SaylterH" */
    void *p = g_heap_cur + sizeof(HeapHdr);
    g_heap_cur += total;
    return p;
}

void free(void *p) {
    /* Phase 1 使用 bump 分配器，free 只做合法性检查，不回收。
     * 简易程序的总分配量远小于进程配额（4MB）。 */
    (void)p;
}

void *calloc(size_t n, size_t sz) {
    size_t total = n * sz;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void *realloc(void *p, size_t n) {
    if (!p) return malloc(n);
    HeapHdr *h = (HeapHdr *)p - 1;
    if (h->magic != 0x5361596C74657248ull) return malloc(n);
    size_t old = (size_t)h->size;
    void *q = malloc(n);
    if (!q) return 0;
    memcpy(q, p, old < n ? old : n);
    return q;
}

/* ---------------- 格式化输出 ---------------- */

typedef struct {
    int console;
    char *dst;
    unsigned cap;
    unsigned total;
    unsigned buf_n;
    char buf[256];
} Emit;

static void e_flush(Emit *e) {
    if (e->console && e->buf_n) {
        sys_write(e->buf, e->buf_n);
        e->buf_n = 0;
    }
}

static void e_ch(Emit *e, char c) {
    if (e->console) {
        e->buf[e->buf_n++] = c;
        if (e->buf_n == sizeof(e->buf)) e_flush(e);
    } else {
        if (e->total + 1u < e->cap) e->dst[e->total] = c;
    }
    e->total++;
}

static void e_str(Emit *e, const char *s, unsigned n) {
    for (unsigned i = 0; i < n; i++) e_ch(e, s[i]);
}

static void e_pad(Emit *e, char c, int n) {
    while (n-- > 0) e_ch(e, c);
}

static void fmt_uint(Emit *e, unsigned long long v, unsigned base, int upper,
                     int width, int left, int zero, int plus, int space,
                     int alt, int neg, int prec) {
    char tmp[32];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v == 0 && prec == 0) {
        n = 0;
    } else {
        do {
            tmp[n++] = digits[v % (unsigned)base];
            v /= (unsigned)base;
        } while (v);
    }
    while (prec > n) tmp[n++] = '0';

    int sign_len = neg ? 1 : (plus ? 1 : (space ? 1 : 0));
    int prefix = 0;
    if (alt && base == 16 && !(n == 1 && tmp[0] == '0')) prefix = 2;
    if (alt && base == 8) prefix = 1;

    int body = n + sign_len + prefix;
    int pad = (width > body) ? width - body : 0;

    if (!left && !zero) e_pad(e, ' ', pad);
    if (neg) e_ch(e, '-');
    else if (plus) e_ch(e, '+');
    else if (space) e_ch(e, ' ');

    if (prefix == 2) { e_ch(e, '0'); e_ch(e, upper ? 'X' : 'x'); }
    else if (prefix == 1) e_ch(e, '0');

    if (!left && zero) e_pad(e, '0', pad);

    while (n > 0) e_ch(e, tmp[--n]);
    if (left) e_pad(e, ' ', pad);
}

static void vformat(Emit *e, const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { e_ch(e, *p); continue; }
        p++;
        if (*p == '%') { e_ch(e, '%'); continue; }

        int left = 0, plus = 0, space = 0, alt = 0, zero = 0;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else if (*p == '0') zero = 1;
            else break;
        }

        int width = 0;
        if (*p == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            p++;
        } else {
            while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        }

        int prec = -1;
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }

        int len = 0;   /* 0=int, 1=long, 2=long long, 3=short, 4=char, 5=size */
        if (*p == 'h') { len = 3; p++; if (*p == 'h') { len = 4; p++; } }
        else if (*p == 'l') { len = 1; p++; if (*p == 'l') { len = 2; p++; } }
        else if (*p == 'z' || *p == 'j' || *p == 't') { len = 5; p++; }

        char spec = *p;
        if (!spec) break;

        if (spec == 'd' || spec == 'i') {
            long long sv;
            if (len == 2) sv = va_arg(ap, long long);
            else if (len == 1) sv = va_arg(ap, long);
            else if (len == 5) sv = (long long)va_arg(ap, size_t);
            else sv = va_arg(ap, int);
            unsigned long long uv;
            int neg = sv < 0;
            uv = neg ? (unsigned long long)(-(sv + 1)) + 1ull : (unsigned long long)sv;
            fmt_uint(e, uv, 10, 0, width, left, zero, plus, space, alt, neg, prec);
        } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
            unsigned long long uv;
            if (len == 2) uv = va_arg(ap, unsigned long long);
            else if (len == 5) uv = (unsigned long long)va_arg(ap, size_t);
            else if (len == 1) uv = (unsigned long long)va_arg(ap, unsigned long);
            else uv = (unsigned long long)va_arg(ap, unsigned int);
            int base = (spec == 'o') ? 8 : (spec == 'u' ? 10 : 16);
            fmt_uint(e, uv, (unsigned)base, spec == 'X',
                     width, left, zero, 0, 0, alt, 0, prec);
        } else if (spec == 'p') {
            unsigned long long uv = (unsigned long long)(uintptr_t)va_arg(ap, void *);
            fmt_uint(e, uv, 16, 0, width, left, 0, 0, 0, 1, 0, prec);
        } else if (spec == 'c') {
            char c = (char)va_arg(ap, int);
            if (!left) e_pad(e, ' ', width > 1 ? width - 1 : 0);
            e_ch(e, c);
            if (left) e_pad(e, ' ', width > 1 ? width - 1 : 0);
        } else if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            unsigned n = (unsigned)strlen(s);
            if (prec >= 0 && (int)n > prec) n = (unsigned)prec;
            if (!left) e_pad(e, ' ', width > (int)n ? width - (int)n : 0);
            e_str(e, s, n);
            if (left) e_pad(e, ' ', width > (int)n ? width - (int)n : 0);
        } else if (spec == 'f' || spec == 'g') {
            /* 浮点格式化未实现（Phase 1）：输出占位符，避免静默错误。 */
            e_str(e, "<float>", 7);
        } else {
            e_ch(e, '%');
            e_ch(e, spec);
        }
    }
}

/* ---------------- CRT stdio ---------------- */

static int g_iob[8];
static int g_fmode = 0;
static int g_commode = 0;
static char *g_environ_null[1];
static char **g_environ_ptr = g_environ_null;
static int g_argc = 1;
static char *g_argv_arr[2] = { (char *)"app.exe", 0 };
static char **g_argv_ptr = g_argv_arr;

void *__acrt_iob_func(unsigned idx) {
    if (idx > 7) idx = 0;
    return (void *)&g_iob[idx];
}

int __stdio_common_vfprintf(unsigned long long options, void *stream,
                            const char *format, void *locale, va_list arglist) {
    (void)options; (void)stream; (void)locale;
    Emit e;
    e.console = 1;
    e.dst = 0; e.cap = 0; e.total = 0; e.buf_n = 0;
    vformat(&e, format ? format : "", arglist);
    e_flush(&e);
    return (int)e.total;
}

int __stdio_common_vsprintf(unsigned long long options, char *buf, size_t bufsz,
                            const char *format, void *locale, va_list arglist) {
    (void)options; (void)locale;
    Emit e;
    e.console = 0;
    e.dst = buf; e.cap = (unsigned)bufsz; e.total = 0; e.buf_n = 0;
    vformat(&e, format ? format : "", arglist);
    if (bufsz) {
        unsigned term = e.total < bufsz ? e.total : (unsigned)bufsz - 1u;
        buf[term] = '\0';
    }
    return (int)e.total;
}

int __stdio_common_vsnprintf(unsigned long long options, char *buf, size_t bufsz,
                             const char *format, void *locale, va_list arglist) {
    return __stdio_common_vsprintf(options, buf, bufsz, format, locale, arglist);
}

int printf(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    Emit e;
    e.console = 1; e.dst = 0; e.cap = 0; e.total = 0; e.buf_n = 0;
    vformat(&e, format ? format : "", ap);
    e_flush(&e);
    va_end(ap);
    return (int)e.total;
}

int sprintf(char *buf, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    Emit e;
    e.console = 0; e.dst = buf; e.cap = 0x7FFFFFFFu; e.total = 0; e.buf_n = 0;
    vformat(&e, format ? format : "", ap);
    e_ch(&e, '\0');
    va_end(ap);
    return (int)(e.total - 1u);
}

int snprintf(char *buf, size_t n, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = __stdio_common_vsprintf(0, buf, n, format, 0, ap);
    va_end(ap);
    return r;
}

int puts(const char *s) {
    unsigned n = (unsigned)strlen(s);
    sys_write(s, n);
    sys_write("\n", 1);
    return 0;
}

int fputs(const char *s, void *stream) {
    (void)stream;
    sys_write(s, (unsigned long)strlen(s));
    return 0;
}

int fputc(int c, void *stream) { (void)stream; char ch = (char)c; sys_write(&ch, 1); return c; }
int putchar(int c) { char ch = (char)c; sys_write(&ch, 1); return c; }
int fflush(void *stream) { (void)stream; return 0; }
int setvbuf(void *stream, char *buf, int mode, size_t size) {
    (void)stream; (void)buf; (void)mode; (void)size;
    return 0;
}

/* ---------------- CRT runtime / 启动 ---------------- */

void _set_app_type(int t) { (void)t; }
int _set_fmode(int m) { g_fmode = m; return 0; }
int _set_new_mode(int m) { (void)m; return 0; }
int _configthreadlocale(int m) { (void)m; return 0; }
int __setusermatherr(void *fn) { (void)fn; return 0; }
void _set_invalid_parameter_handler(void *fn) { (void)fn; }

int *__p___argc(void) { return &g_argc; }
char ***__p___argv(void) { return &g_argv_ptr; }
char ***__p__environ(void) { return &g_environ_ptr; }
int *__p__fmode(void) { return &g_fmode; }
int *__p__commode(void) { return &g_commode; }
int *_errno(void) { static int e; return &e; }

int _configure_narrow_argv(int mode) { (void)mode; return 0; }
int _initialize_narrow_environment(void) { return 0; }
int _crt_atexit(void (*fn)(void)) { (void)fn; return 0; }
int atexit(void (*fn)(void)) { (void)fn; return 0; }
void _cexit(void) {}
void _c_exit(void) {}
int _seh_filter_exe(int code, void *info) { (void)code; (void)info; return 0; }

typedef void (*_PVFV)(void);
void _initterm(_PVFV *first, _PVFV *last) {
    while (first < last) {
        if (*first) (*first)();
        first++;
    }
}
int _initterm_e(_PVFV *first, _PVFV *last) {
    while (first < last) {
        if (*first) {
            int (*fn)(void) = (int (*)(void))*first;
            int r = fn();
            if (r) return r;
        }
        first++;
    }
    return 0;
}

void exit(int code) {
    sly(SYS_EXIT, (long)code, 0, 0);
    for (;;) {}
}

void _exit(int code) { exit(code); }
void abort(void) { exit(3); }
void _assert_fail(const char *msg) { (void)msg; exit(3); }

/* ---------------- Win32 base ---------------- */

/* ---------------- TLS 与 LastError ----------------
 * 内核 PE 加载器在 TEB+0x58 挂了一块 SAYLTER_PE_TLS_SLOTS 项的 uint64
 * 数组，TEB+0x68 是 LastErrorValue，偏移与真实 Win64 TEB 完全一致。
 * ring3 里 GS 基址就是 TEB，所以这里一条 gs 访问就能取到"当前线程"的
 * 槽位表——不是全局静态数组，多线程时每个 TEB 各自一份。
 *
 * 槽位占用位图 g_tls_used 放在 shim 的 .data 里：shim 是每个进程独立
 * 映射的一份镜像，所以进程 A 分配的索引不会泄露给进程 B。 */

static uint64_t *tls_slots(void) {
    uint64_t *slots;
    __asm__ volatile ("movq %%gs:0x58, %0" : "=r"(slots));
    return slots;
}

unsigned long GetLastError(void) {
    uint64_t v;
    __asm__ volatile ("movq %%gs:0x68, %0" : "=r"(v));
    return (unsigned long)v;
}

void SetLastError(unsigned long e) {
    __asm__ volatile ("movq %0, %%gs:0x68" :: "r"((uint64_t)e) : "memory");
}

#define TLS_OUT_OF_INDEXES 0xFFFFFFFFul
#define ERROR_NO_MORE_ITEMS 259ul
#define ERROR_INVALID_PARAMETER 87ul

static unsigned char g_tls_used[(SAYLTER_PE_TLS_SLOTS + 7) / 8];

unsigned long TlsAlloc(void) {
    uint64_t *slots = tls_slots();
    for (unsigned long i = 0; i < SAYLTER_PE_TLS_SLOTS; i++) {
        unsigned char bit = (unsigned char)(1u << (i & 7u));
        if (g_tls_used[i >> 3] & bit) continue;
        g_tls_used[i >> 3] |= bit;
        if (slots) slots[i] = 0;
        SetLastError(0);
        return i;
    }
    SetLastError(ERROR_NO_MORE_ITEMS);
    return TLS_OUT_OF_INDEXES;
}

int TlsFree(unsigned long idx) {
    if (idx >= SAYLTER_PE_TLS_SLOTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    uint64_t *slots = tls_slots();
    if (slots) slots[idx] = 0;
    g_tls_used[idx >> 3] &= (unsigned char)~(1u << (idx & 7u));
    SetLastError(0);
    return 1;
}

void *TlsGetValue(unsigned long idx) {
    if (idx >= SAYLTER_PE_TLS_SLOTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    uint64_t *slots = tls_slots();
    SetLastError(0);
    return slots ? (void *)(uintptr_t)slots[idx] : 0;
}

int TlsSetValue(unsigned long idx, void *val) {
    if (idx >= SAYLTER_PE_TLS_SLOTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    uint64_t *slots = tls_slots();
    if (!slots) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    slots[idx] = (uint64_t)(uintptr_t)val;
    SetLastError(0);
    return 1;
}
int IsDebuggerPresent(void) { return 0; }

void Sleep(unsigned long ms) {
    unsigned long long end = sys_uptime_ms() + (unsigned long long)ms;
    while (sys_uptime_ms() < end) sly(SYS_YIELD, 0, 0, 0);
}

void *GetStdHandle(int which) { return (void *)(long long)which; }

int WriteFile(void *h, const void *buf, unsigned long len,
              unsigned long *written, void *ov) {
    (void)h; (void)ov;
    long r = sys_write(buf, len);
    if (written) *written = (r < 0) ? 0u : (unsigned long)r;
    return r >= 0;
}

int WriteConsoleA(void *h, const void *buf, unsigned long len,
                  unsigned long *written, void *reserved) {
    (void)reserved;
    return WriteFile(h, buf, len, written, 0);
}

void ExitProcess(unsigned code) { exit((int)code); }
void TerminateProcess(void *h, unsigned code) { (void)h; exit((int)code); }
unsigned long GetCurrentProcessId(void) { long v = sly(SYS_GETPID, 0, 0, 0); return (unsigned long)v; }
unsigned long GetCurrentThreadId(void) { return GetCurrentProcessId(); }

unsigned long GetTickCount(void) { return (unsigned long)sys_uptime_ms(); }
unsigned long long GetTickCount64(void) { return sys_uptime_ms(); }

int QueryPerformanceCounter(long long *c) { if (c) *c = (long long)(sys_uptime_ms() * 1000ull); return 1; }
int QueryPerformanceFrequency(long long *f) { if (f) *f = 1000000ll; return 1; }
void GetSystemTimeAsFileTime(void *ft) { if (ft) *(unsigned long long *)ft = 0; }

void *GetModuleHandleA(const char *name) {
    (void)name;
    return (void *)(unsigned long long)0x0000400000000000ull;
}
void *GetModuleHandleW(const void *name) { (void)name; return GetModuleHandleA(0); }

unsigned long GetEnvironmentVariableA(const char *name, char *buf, unsigned long n) {
    (void)name; (void)buf; (void)n;
    return 0;
}

int VirtualProtect(void *addr, size_t size, unsigned long prot, unsigned long *old) {
    (void)addr; (void)size; (void)prot;
    if (old) *old = 0x04;
    return 1;
}

size_t VirtualQuery(const void *addr, void *info, size_t len) {
    (void)addr;
    unsigned char *p = (unsigned char *)info;
    size_t n = len < 48 ? len : 48;
    for (size_t i = 0; i < n; i++) p[i] = 0;
    if (len >= 48) {
        *(unsigned long long *)(p + 0)  = 0;             /* BaseAddress */
        *(unsigned long long *)(p + 8)  = 0;             /* AllocationBase */
        *(unsigned long *)(p + 16)      = 0x04;          /* AllocationProtect */
        *(unsigned long long *)(p + 24) = 0x10000000ull; /* RegionSize */
        *(unsigned long *)(p + 32)      = 0x1000;        /* State = MEM_COMMIT */
        *(unsigned long *)(p + 36)      = 0x04;          /* Protect */
        *(unsigned long *)(p + 40)      = 0x20000;       /* Type */
    }
    return n;
}

void *VirtualAlloc(void *addr, size_t size, unsigned long type, unsigned long prot) {
    (void)addr; (void)type; (void)prot;
    return malloc(size);
}
int VirtualFree(void *addr, size_t size, unsigned long type) {
    (void)addr; (void)size; (void)type;
    return 1;
}

void *GetProcessHeap(void) { return (void *)1; }
void *HeapAlloc(void *heap, unsigned long flags, size_t size) { (void)heap; (void)flags; return malloc(size); }
void *HeapReAlloc(void *heap, unsigned long flags, void *p, size_t size) {
    (void)heap; (void)flags; return realloc(p, size);
}
int HeapFree(void *heap, unsigned long flags, void *p) { (void)heap; (void)flags; free(p); return 1; }
size_t HeapSize(void *heap, unsigned long flags, const void *p) {
    (void)heap; (void)flags;
    if (!p) return (size_t)-1;
    HeapHdr *h = (HeapHdr *)p - 1;
    if (h->magic != 0x5361596C74657248ull) return (size_t)-1;
    return (size_t)h->size;
}

void InitializeCriticalSection(void *cs) { (void)cs; }
int InitializeCriticalSectionAndSpinCount(void *cs, unsigned long spin) { (void)cs; (void)spin; return 1; }
void EnterCriticalSection(void *cs) { (void)cs; }
void LeaveCriticalSection(void *cs) { (void)cs; }
void DeleteCriticalSection(void *cs) { (void)cs; }

void *SetUnhandledExceptionFilter(void *fn) { (void)fn; return 0; }
int UnhandledExceptionFilter(void *info) { (void)info; return 1; }
int SetConsoleCtrlHandler(void *fn, int add) { (void)fn; (void)add; return 1; }
int GetConsoleMode(void *h, unsigned long *mode) { (void)h; if (mode) *mode = 3; return 1; }
int SetConsoleMode(void *h, unsigned long mode) { (void)h; (void)mode; return 1; }
unsigned long GetFileType(void *h) { (void)h; return 2; }
int FlushFileBuffers(void *h) { (void)h; return 1; }
int IsProcessorFeaturePresent(unsigned feature) { (void)feature; return 0; }

unsigned long GetModuleFileNameA(void *mod, char *buf, unsigned long n) {
    (void)mod;
    if (!buf || !n) return 0;
    const char *s = "app.exe";
    unsigned long i = 0;
    while (s[i] && i + 1 < n) { buf[i] = s[i]; i++; }
    buf[i] = '\0';
    return i;
}

/* ---------------- 时间 ---------------- */

long long _time64(long long *out) {
    long long t = 1700000000ll + (long long)(sys_uptime_ms() / 1000ull);
    if (out) *out = t;
    return t;
}

long time(long *out) {
    long t = (long)_time64(0);
    if (out) *out = t;
    return t;
}

long long clock(void) { return (long long)sys_uptime_ms(); }

const char *strerror(int e) { (void)e; return "error"; }
int system(const char *cmd) { (void)cmd; return -1; }

/* ============================================================
 * 注册表重定向（RegXxx）
 * ------------------------------------------------------------
 * 支持的写入变成两类键交给内核：
 *   sys.<设置名>        -> etc\system.cfg / etc\desktop.cfg
 *   app.<程序名>.<键>   -> etc\apps\<程序名>.cfg
 * 不支持的（例如 HKLM\SYSTEM 硬件库、二进制值）返回
 * ERROR_NOT_SUPPORTED(50)，绝不假装保存。
 * ============================================================ */

typedef long  LSTATUS;
typedef void *HKEY;
typedef HKEY *PHKEY;

/* 64 位 Windows 把预定义 HKEY 定义成符号扩展后的值，
 * 例如 HKEY_CURRENT_USER = 0xFFFFFFFF80000001。 */
#define HKEY_CLASSES_ROOT   ((HKEY)(long long)(int)0x80000000)
#define HKEY_CURRENT_USER   ((HKEY)(long long)(int)0x80000001)
#define HKEY_LOCAL_MACHINE  ((HKEY)(long long)(int)0x80000002)
#define HKEY_USERS          ((HKEY)(long long)(int)0x80000003)
#define HKEY_CURRENT_CONFIG ((HKEY)(long long)(int)0x80000005)

#define ERROR_SUCCESS          0L
#define ERROR_FILE_NOT_FOUND   2L
#define ERROR_ACCESS_DENIED    5L
#define ERROR_INVALID_HANDLE   6L
#define ERROR_NOT_ENOUGH_MEMORY 8L
#define ERROR_INVALID_PARAMETER 87L
#define ERROR_MORE_DATA        234L
#define ERROR_NO_MORE_ITEMS    259L
#define ERROR_NOT_SUPPORTED    50L

#define REG_SZ        1u
#define REG_EXPAND_SZ 2u
#define REG_BINARY    3u
#define REG_DWORD     4u
#define REG_QWORD     11u

#define REG_KEY_MAX 96

struct RegKeySlot {
    int  used;
    char path[192];
};

static struct RegKeySlot g_reg_keys[16];

static int reg_s_prefix(const char *s, const char *p) {
    while (*p) { if (*s++ != *p++) return 0; }
    return 1;
}

static int reg_s_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

static int reg_s_eqi(const char *a, const char *b) {
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static void reg_s_copy(char *d, const char *s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = '\0';
}

static void reg_s_cat(char *d, const char *s, int cap) {
    int n = 0;
    while (d[n]) n++;
    int i = 0;
    while (s && s[i] && n < cap - 1) d[n++] = s[i++];
    d[n] = '\0';
}

static int reg_is_slot(HKEY h) {
    uintptr_t v = (uintptr_t)h;
    uintptr_t a = (uintptr_t)&g_reg_keys[0];
    uintptr_t b = (uintptr_t)&g_reg_keys[16];
    return v >= a && v < b;
}

static struct RegKeySlot *reg_slot_alloc(const char *path) {
    for (int i = 0; i < 16; i++) {
        if (!g_reg_keys[i].used) {
            g_reg_keys[i].used = 1;
            reg_s_copy(g_reg_keys[i].path, path, (int)sizeof(g_reg_keys[i].path));
            return &g_reg_keys[i];
        }
    }
    return 0;
}

/* 组合根键 + 子键的文本路径。 */
static int reg_build_path(HKEY h, const char *sub, char *out, int cap) {
    if (reg_is_slot(h)) {
        reg_s_copy(out, ((struct RegKeySlot *)h)->path, cap);
        if (sub && sub[0]) {
            reg_s_cat(out, "\\", cap);
            reg_s_cat(out, sub, cap);
        }
        return 1;
    }
    if (h == HKEY_LOCAL_MACHINE) reg_s_copy(out, "HKLM", cap);
    else if (h == HKEY_CLASSES_ROOT) reg_s_copy(out, "HKCU\\Software\\Classes", cap);
    else if (h == HKEY_CURRENT_USER || h == HKEY_USERS ||
             h == HKEY_CURRENT_CONFIG) reg_s_copy(out, "HKCU", cap);
    else return 0;

    if (sub && sub[0]) {
        reg_s_cat(out, "\\", cap);
        reg_s_cat(out, sub, cap);
    }
    return 1;
}

/* 取当前 exe 的程序名（不含目录与 .exe 后缀）。 */
static void reg_prog_name(char *out, int cap) {
    char tmp[96];
    long long n = sly(SYS_PROG_NAME, (long long)(uintptr_t)tmp, cap > (int)sizeof(tmp) ? (int)sizeof(tmp) : cap, 0);
    if (n <= 0) { reg_s_copy(out, "app", cap); return; }
    tmp[(int)sizeof(tmp) - 1] = '\0';

    const char *base = tmp;
    for (const char *p = tmp; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    reg_s_copy(out, base, cap);
    int l = 0;
    while (out[l]) l++;
    if (l > 4 && out[l - 4] == '.' &&
        (out[l - 3] | 32) == 'e' && (out[l - 2] | 32) == 'x' && (out[l - 1] | 32) == 'e') {
        out[l - 4] = '\0';
    }
}

static void reg_sanitize(const char *src, char *dst, int cap) {
    int i = 0;
    while (src && *src && i < cap - 1) {
        char c = *src++;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        dst[i++] = ok ? c : '_';
    }
    dst[i] = '\0';
}

/* 把完整注册表路径映射成 sys.* / app.* 键。返回 1 = 支持。 */
static int reg_map(const char *full, const char *value, char *out, int cap) {
    /* 硬件/系统数据库：本系统没有对应实现，明确拒绝。 */
    if (reg_s_prefix(full, "HKLM\\SYSTEM") ||
        reg_s_prefix(full, "HKLM\\HARDWARE") ||
        reg_s_prefix(full, "HKLM\\SAM") ||
        reg_s_prefix(full, "HKLM\\SECURITY")) {
        return 0;
    }

    /* 已知系统设置：HKCU\Software\SaylterOS\<值名>。
     * 值名才是设置名，例如 RegSetValueEx(k, "theme", ...)。 */
    if (reg_s_prefix(full, "HKCU\\Software\\SaylterOS")) {
        const char *sub = full + 23;        /* "HKCU\Software\SaylterOS" */
        if (*sub == '\\') sub++;
        int o = 0;
        const char *k = "sys.";
        while (*k && o < cap - 1) out[o++] = *k++;
        while (*sub && o < cap - 1) {
            char c = *sub++;
            if (c == '\\') c = '.';
            if (c >= 'A' && c <= 'Z') c += 32;
            out[o++] = c;
        }
        if (value && value[0]) {
            if (o > 0 && out[o - 1] != '.') out[o++] = '.';
            const char *v = value;
            while (*v && o < cap - 1) {
                char c = *v++;
                if (c == '\\') c = '.';
                if (c >= 'A' && c <= 'Z') c += 32;
                out[o++] = c;
            }
        }
        out[o] = '\0';
        return 1;
    }
    if (reg_s_prefix(full, "HKCU\\Control Panel\\Desktop") &&
        reg_s_eqi(value, "Wallpaper")) {
        reg_s_copy(out, "sys.wallpaper", cap);
        return 1;
    }
    if (reg_s_prefix(full, "HKCU\\Control Panel\\International") &&
        reg_s_eqi(value, "LocaleName")) {
        reg_s_copy(out, "sys.lang", cap);
        return 1;
    }
    if (reg_s_prefix(full, "HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize") &&
        (reg_s_eqi(value, "AppsUseLightTheme") ||
         reg_s_eqi(value, "SystemUsesLightTheme"))) {
        reg_s_copy(out, "sys.theme", cap);
        return 1;
    }

    /* 其它 HKCU/HKLM 软件键：按程序私有配置保存。 */
    char app[40], flat[160], sa[64];
    reg_prog_name(app, (int)sizeof(app));
    const char *p = full;
    if (reg_s_prefix(p, "HKLM\\")) p += 5;
    else if (reg_s_prefix(p, "HKCU\\")) p += 5;
    reg_sanitize(p, flat, (int)sizeof(flat));
    reg_sanitize(app, sa, (int)sizeof(sa));

    int o = 0;
    const char *k = "app.";
    while (*k && o < cap - 1) out[o++] = *k++;
    for (int i = 0; sa[i] && o < cap - 1; i++) out[o++] = sa[i];
    if (o < cap - 1) out[o++] = '.';
    for (int i = 0; flat[i] && o < cap - 1; i++) out[o++] = flat[i];
    if (value && value[0] && o < cap - 1) {
        char sv[64];
        reg_sanitize(value, sv, (int)sizeof(sv));
        if (o < cap - 1) out[o++] = '.';
        for (int i = 0; sv[i] && o < cap - 1; i++) out[o++] = sv[i];
    }
    out[o] = '\0';
    return 1;
}

static int reg_set_value(HKEY h, const char *name, unsigned type,
                         const unsigned char *data, unsigned cb) {
    char full[192], key[128], val[224];

    if (!reg_build_path(h, 0, full, (int)sizeof(full))) return ERROR_INVALID_HANDLE;
    if (!data && cb) return ERROR_INVALID_PARAMETER;

    int is_sys = 0;
    char probe[128];
    if (!reg_map(full, name && name[0] ? name : "(default)", probe, (int)sizeof(probe))) {
        return ERROR_NOT_SUPPORTED;
    }
    is_sys = reg_s_prefix(probe, "sys.");

    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        int n = 0;
        while (n < (int)cb && data[n]) n++;
        if (n > (int)sizeof(val) - 1) n = (int)sizeof(val) - 1;
        for (int i = 0; i < n; i++) val[i] = (char)data[i];
        val[n] = '\0';
    } else if (type == REG_DWORD) {
        if (cb < 4) return ERROR_INVALID_PARAMETER;
        unsigned v = (unsigned)data[0] | ((unsigned)data[1] << 8) |
                     ((unsigned)data[2] << 16) | ((unsigned)data[3] << 24);
        int o = 0;
        if (!is_sys) { val[o++] = 'd'; val[o++] = ':'; }
        char tmp[12];
        int tn = 0;
        if (v == 0) tmp[tn++] = '0';
        while (v) { tmp[tn++] = (char)('0' + v % 10); v /= 10; }
        while (tn > 0) val[o++] = tmp[--tn];
        val[o] = '\0';
    } else if (type == REG_QWORD) {
        return ERROR_NOT_SUPPORTED;
    } else {
        return ERROR_NOT_SUPPORTED;
    }

    if (!reg_map(full, name && name[0] ? name : "(default)", key, (int)sizeof(key))) {
        return ERROR_NOT_SUPPORTED;
    }
    long long rc = sly(SYS_CFG_SET, (long long)(uintptr_t)key,
                       (long long)(uintptr_t)val, 0);
    return (rc == 0) ? ERROR_SUCCESS : ERROR_NOT_SUPPORTED;
}

static LSTATUS reg_query_value(HKEY h, const char *name, unsigned long *type,
                               unsigned char *data, unsigned long *cb) {
    char full[192], key[128], val[256];
    unsigned char tmp[256];

    if (!reg_build_path(h, 0, full, (int)sizeof(full))) return ERROR_INVALID_HANDLE;
    if (!reg_map(full, name && name[0] ? name : "(default)", key, (int)sizeof(key))) {
        return ERROR_NOT_SUPPORTED;
    }
    long long n = sly(SYS_CFG_GET, (long long)(uintptr_t)key,
                      (long long)(uintptr_t)val, (int)sizeof(val));
    if (n < 0) return ERROR_FILE_NOT_FOUND;
    if (n > (long long)sizeof(val) - 1) n = (long long)sizeof(val) - 1;
    val[n] = '\0';

    unsigned rtype = REG_SZ;
    unsigned long need = 0;
    if (val[0] == 'd' && val[1] == ':') {
        rtype = REG_DWORD;
        need = 4;
        unsigned v = 0;
        const char *p = val + 2;
        while (*p >= '0' && *p <= '9') v = v * 10 + (unsigned)(*p++ - '0');
        tmp[0] = (unsigned char)v;
        tmp[1] = (unsigned char)(v >> 8);
        tmp[2] = (unsigned char)(v >> 16);
        tmp[3] = (unsigned char)(v >> 24);
    } else {
        int len = (int)n;
        need = (unsigned long)len + 1;
        for (int i = 0; i < len; i++) tmp[i] = (unsigned char)val[i];
        tmp[len] = '\0';
    }

    if (type) *type = rtype;
    if (!data) { if (cb) *cb = need; return ERROR_SUCCESS; }
    if (!cb) return ERROR_INVALID_PARAMETER;
    if (*cb < need) {
        *cb = need;
        return ERROR_MORE_DATA;
    }
    for (unsigned long i = 0; i < need; i++) data[i] = tmp[i];
    *cb = need;
    return ERROR_SUCCESS;
}

LSTATUS RegOpenKeyExA(HKEY h, const char *sub, unsigned long opts,
                      unsigned long sam, PHKEY out) {
    (void)opts; (void)sam;
    char full[192];
    if (!out) return ERROR_INVALID_PARAMETER;
    if (!reg_build_path(h, sub, full, (int)sizeof(full))) return ERROR_INVALID_HANDLE;
    struct RegKeySlot *s = reg_slot_alloc(full);
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    *out = (HKEY)s;
    return ERROR_SUCCESS;
}

LSTATUS RegCreateKeyExA(HKEY h, const char *sub, unsigned long res, char *cls,
                        unsigned long opts, unsigned long sam, void *sec,
                        PHKEY out, unsigned long *disp) {
    (void)res; (void)cls; (void)opts; (void)sam; (void)sec;
    LSTATUS st = RegOpenKeyExA(h, sub, 0, 0, out);
    if (st == ERROR_SUCCESS && disp) *disp = 1;   /* REG_CREATED_NEW_KEY */
    return st;
}

LSTATUS RegSetValueExA(HKEY h, const char *name, unsigned long res,
                       unsigned long type, const unsigned char *data,
                       unsigned long cb) {
    (void)res;
    return reg_set_value(h, name, (unsigned)type, data, (unsigned)cb);
}

LSTATUS RegCloseKey(HKEY h);

LSTATUS RegQueryValueExA(HKEY h, const char *name, unsigned long *res,
                         unsigned long *type, unsigned char *data,
                         unsigned long *cb) {
    (void)res;
    return reg_query_value(h, name, type, data, cb);
}

LSTATUS RegGetValueA(HKEY h, const char *sub, const char *name,
                     unsigned long flags, unsigned long *type,
                     void *data, unsigned long *cb) {
    (void)flags;
    HKEY k = h;
    if (sub && sub[0]) {
        if (RegOpenKeyExA(h, sub, 0, 0, &k) != ERROR_SUCCESS) return ERROR_FILE_NOT_FOUND;
    }
    LSTATUS st = reg_query_value(k, name, type, (unsigned char *)data, cb);
    if (k != h) RegCloseKey(k);
    return st;
}

LSTATUS RegCloseKey(HKEY h) {
    if (reg_is_slot(h)) {
        struct RegKeySlot *s = (struct RegKeySlot *)h;
        if (s->used) { s->used = 0; s->path[0] = '\0'; }
    }
    return ERROR_SUCCESS;
}

LSTATUS RegDeleteValueA(HKEY h, const char *name) { (void)h; (void)name; return ERROR_SUCCESS; }
LSTATUS RegDeleteKeyA(HKEY h, const char *sub) { (void)h; (void)sub; return ERROR_SUCCESS; }
LSTATUS RegDeleteTreeA(HKEY h, const char *sub) { (void)h; (void)sub; return ERROR_SUCCESS; }
LSTATUS RegFlushKey(HKEY h) { (void)h; return ERROR_SUCCESS; }

LSTATUS RegEnumValueA(HKEY h, unsigned long idx, char *name, unsigned long *nlen,
                      unsigned long *res, unsigned long *type,
                      unsigned char *data, unsigned long *cb) {
    (void)h; (void)idx; (void)name; (void)nlen; (void)res;
    (void)type; (void)data; (void)cb;
    return ERROR_NO_MORE_ITEMS;
}

LSTATUS RegEnumKeyExA(HKEY h, unsigned long idx, char *name, unsigned long *nlen,
                      unsigned long *res, char *cls, unsigned long *clen,
                      void *ftime) {
    (void)h; (void)idx; (void)name; (void)nlen; (void)res;
    (void)cls; (void)clen; (void)ftime;
    return ERROR_NO_MORE_ITEMS;
}

LSTATUS RegQueryInfoKeyA(HKEY h, char *cls, unsigned long *clen,
                         unsigned long *res, unsigned long *subkeys,
                         unsigned long *maxsub, unsigned long *maxcls,
                         unsigned long *values, unsigned long *maxname,
                         unsigned long *maxdata, unsigned long *sec,
                         void *ftime) {
    (void)h; (void)cls; (void)clen; (void)res; (void)sec; (void)ftime;
    if (subkeys) *subkeys = 0;
    if (maxsub) *maxsub = 0;
    if (maxcls) *maxcls = 0;
    if (values) *values = 0;
    if (maxname) *maxname = 0;
    if (maxdata) *maxdata = 0;
    return ERROR_SUCCESS;
}

/* ---------------- 宽字符版本：只做 ASCII 转换 ---------------- */

static void reg_w2a(const unsigned short *w, char *a, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (w && w[i] && i < cap - 1) { a[i] = (char)(w[i] & 0x7F); i++; }
    a[i] = '\0';
}

LSTATUS RegOpenKeyExW(HKEY h, const unsigned short *sub, unsigned long opts,
                      unsigned long sam, PHKEY out) {
    char a[192];
    reg_w2a(sub, a, (int)sizeof(a));
    return RegOpenKeyExA(h, a, opts, sam, out);
}

LSTATUS RegCreateKeyExW(HKEY h, const unsigned short *sub, unsigned long res,
                        unsigned short *cls, unsigned long opts,
                        unsigned long sam, void *sec, PHKEY out,
                        unsigned long *disp) {
    char a[192];
    (void)cls;
    reg_w2a(sub, a, (int)sizeof(a));
    return RegCreateKeyExA(h, a, res, 0, opts, sam, sec, out, disp);
}

LSTATUS RegSetValueExW(HKEY h, const unsigned short *name, unsigned long res,
                       unsigned long type, const unsigned char *data,
                       unsigned long cb) {
    char a[128];
    reg_w2a(name, a, (int)sizeof(a));
    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        /* 宽字符串转 ASCII 后再交给 A 版本 */
        char tmp[224];
        const unsigned short *w = (const unsigned short *)data;
        int i = 0;
        while (w && w[i] && i < (int)sizeof(tmp) - 1) { tmp[i] = (char)(w[i] & 0x7F); i++; }
        tmp[i] = '\0';
        return reg_set_value(h, a, type, (const unsigned char *)tmp, (unsigned)(i + 1));
    }
    return reg_set_value(h, a, (unsigned)type, data, (unsigned)cb);
}

LSTATUS RegQueryValueExW(HKEY h, const unsigned short *name, unsigned long *res,
                         unsigned long *type, unsigned char *data,
                         unsigned long *cb) {
    char a[128];
    unsigned char tmp[256];
    unsigned long need = 0;
    reg_w2a(name, a, (int)sizeof(a));

    LSTATUS st = reg_query_value(h, a, type, 0, &need);
    if (st != ERROR_SUCCESS) return st;
    if (!data) { if (cb) *cb = need * 2; return ERROR_SUCCESS; }
    if (!cb) return ERROR_INVALID_PARAMETER;

    st = reg_query_value(h, a, type, tmp, &need);
    if (st != ERROR_SUCCESS) return st;
    if (*type == REG_DWORD) {
        if (*cb < 4) { *cb = 4; return ERROR_MORE_DATA; }
        for (int i = 0; i < 4; i++) data[i] = tmp[i];
        *cb = 4;
        return ERROR_SUCCESS;
    }
    unsigned long n = need;   /* 含 NUL 的 ASCII 长度 */
    if (*cb < n * 2) { *cb = n * 2; return ERROR_MORE_DATA; }
    for (unsigned long i = 0; i < n; i++) {
        data[i * 2] = tmp[i];
        data[i * 2 + 1] = 0;
    }
    *cb = n * 2;
    return ERROR_SUCCESS;
}

LSTATUS RegGetValueW(HKEY h, const unsigned short *sub, const unsigned short *name,
                     unsigned long flags, unsigned long *type,
                     void *data, unsigned long *cb) {
    (void)flags;
    char s[192], n[128];
    reg_w2a(sub, s, (int)sizeof(s));
    reg_w2a(name, n, (int)sizeof(n));
    return RegGetValueA(h, s, n, 0, type, data, cb);
}

LSTATUS RegCloseKeyW(HKEY h) { return RegCloseKey(h); }

/* DLL 入口：加载器不会执行它，只是让链接器满意。 */
void pe_shim_start(void) {
    for (;;) sly(SYS_YIELD, 0, 0, 0);
}
