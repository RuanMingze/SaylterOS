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

/* Windows x64 在栈帧超过 4KB 时会插入 ___chkstk_ms 做逐页探测，
 * 而 shim 是 -nostdlib 构建的，没有 CRT 提供这个符号。
 * 这里按 MS 的约定实现：rax = 需要探测的字节数，向栈页逐个写一次。 */
__asm__(
    ".globl ___chkstk_ms\n"
    ".text\n"
    "___chkstk_ms:\n"
    "    pushq %rcx\n"
    "    pushq %rax\n"
    "    cmpq $4096, %rax\n"
    "    leaq 24(%rsp), %rcx\n"
    "    jb 1f\n"
    "2:  subq $4096, %rcx\n"
    "    orq $0, (%rcx)\n"
    "    subq $4096, %rax\n"
    "    cmpq $4096, %rax\n"
    "    jae 2b\n"
    "1:  subq %rax, %rcx\n"
    "    orq $0, (%rcx)\n"
    "    popq %rax\n"
    "    popq %rcx\n"
    "    ret\n"
);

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
#define ERROR_MORE_DATA        234L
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

/* ============================================================
 * user32 + GDI 子集（Track 03：PE 图形应用）
 * ------------------------------------------------------------
 * 模型：内核桌面托管一个 ring3 进程，进程通过 SYS_GUI_* 申请窗口、
 * 画内容、收事件。这里实现 Win32 那一层的"翻译"：
 *
 *   CreateWindowEx  → SYS_GUI_WIN_OPEN（标题 + 内容区尺寸）
 *   FillRect/TextOut/Rectangle/LineTo → SYS_GUI_DRAW（一条绘图指令）
 *   GetMessage      → SYS_GUI_EVENT（队列空时 SYS_YIELD 让出时间片）
 *   DispatchMessage → 调用应用注册的 WndProc
 *
 * 绘制不使用后备缓冲：每条 GDI 指令即时打到窗口内容区，由内核裁剪。
 * 所以 WM_PAINT 必须重画整块内容，和真实 Win32 的"局部无效区域"
 * 语义不完全一样——但应用代码不需要改。
 * ============================================================ */

/* ---- 消息常量（只列本层会生成的） ---- */
#define WM_DESTROY      0x0002u
#define WM_SIZE         0x0005u
#define WM_PAINT        0x000Fu
#define WM_CLOSE        0x0010u
#define WM_QUIT         0x0012u
#define WM_KEYDOWN      0x0100u
#define WM_KEYUP        0x0101u
#define WM_CHAR         0x0102u
#define WM_MOUSEMOVE    0x0200u
#define WM_LBUTTONDOWN  0x0201u
#define WM_LBUTTONUP    0x0202u
#define WM_RBUTTONDOWN  0x0204u
#define WM_RBUTTONUP    0x0205u
#define WM_MOUSELEAVE   0x02A3u
#define WM_MOUSEWHEEL   0x020Au

/* ---- 虚拟键码 ---- */
#define VK_BACK   0x08u
#define VK_TAB    0x09u
#define VK_RETURN 0x0Du
#define VK_ESCAPE 0x1Bu
#define VK_PRIOR  0x21u
#define VK_NEXT   0x22u
#define VK_END    0x23u
#define VK_HOME   0x24u
#define VK_LEFT   0x25u
#define VK_UP     0x26u
#define VK_RIGHT  0x27u
#define VK_DOWN   0x28u
#define VK_DELETE 0x2Eu

#define PR_STOCK_BRUSH_BASE 8u

struct PrBrush {
    uint32_t color;
    uint32_t used;
};

static struct PrBrush g_pr_brushes[16];
static uint32_t g_pr_text_color = 0x00FFFFFFu;
static uint32_t g_pr_bk_color = 0x00000000u;
static int g_pr_pen_x;
static int g_pr_pen_y;

/* 应用注册的窗口过程：layout 与 WNDCLASSEXA 的 lpfnWndProc 一致。 */
typedef long long (*PrWndProc)(void *hwnd, unsigned msg,
                               unsigned long long wp, long long lp);
static PrWndProc g_pr_wndproc;
static int g_pr_quit;
static int g_pr_window_open;

/* 一次事件有时要拆成两条消息（KEYDOWN + CHAR）。第二条在这里排队，
 * 下一次 GetMessage 直接取走，不会丢掉。 */
static int g_pr_pending;
static unsigned g_pr_pending_msg;
static unsigned long long g_pr_pending_wp;

static int pr_draw(uint32_t op, int x, int y, int w, int h, uint32_t color,
                   const char *text, unsigned len) {
    struct SaylterDraw d;
    uint8_t *raw = (uint8_t *)&d;
    for (unsigned i = 0; i < sizeof(d); i++) raw[i] = 0;

    d.op = op;
    d.x = x;
    d.y = y;
    d.w = w;
    d.h = h;
    d.color = color & 0x00FFFFFFu;
    if (text) {
        unsigned n = len < SAYLTER_GUI_TEXT_MAX - 1u ? len
                                                     : SAYLTER_GUI_TEXT_MAX - 1u;
        d.text_len = n;
        for (unsigned i = 0; i < n; i++) d.text[i] = text[i];
    }
    long r = sly(SYS_GUI_DRAW, (long long)(uintptr_t)&d, 0, 0);
    return r >= 0;
}

static uint32_t pr_brush_color(void *brush) {
    uintptr_t v = (uintptr_t)brush;
    if (v >= PR_STOCK_BRUSH_BASE && v < PR_STOCK_BRUSH_BASE + 8u) {
        switch (v - PR_STOCK_BRUSH_BASE) {
        case 0: return 0x00FFFFFFu;   /* WHITE_BRUSH */
        case 1: return 0x00C0C0C0u;   /* LTGRAY_BRUSH */
        case 2: return 0x00808080u;   /* GRAY_BRUSH */
        case 3: return 0x00000000u;   /* BLACK_BRUSH */
        default: return 0x00000000u;  /* HOLLOW / NULL：按黑处理 */
        }
    }
    struct PrBrush *b = (struct PrBrush *)brush;
    if (!b) return g_pr_bk_color;
    if (b >= &g_pr_brushes[0] && b < &g_pr_brushes[16] && b->used) {
        return b->color;
    }
    return g_pr_bk_color;
}

/* ---- 窗口类与窗口 ---- */

static void *pr_register_class(const void *wcx) {
    if (!wcx) return 0;
    /* lpfnWndProc 在 x64 的 WNDCLASSEX 里固定偏移 8：
     * cbSize(4) + style(4) + lpfnWndProc(8)。 */
    g_pr_wndproc = *(PrWndProc *)((const uint8_t *)wcx + 8);
    return (void *)1;     /* ATOM：非 0 即成功 */
}

void *RegisterClassExA(const void *wcx) { return pr_register_class(wcx); }
void *RegisterClassExW(const void *wcx) { return pr_register_class(wcx); }
void *RegisterClassA(const void *wcx) { return pr_register_class(wcx); }
void *RegisterClassW(const void *wcx) { return pr_register_class(wcx); }

static void *pr_create_window(const char *title, int w, int h) {
    if (g_pr_window_open) return (void *)1;

    struct SaylterWinOpen d;
    uint8_t *raw = (uint8_t *)&d;
    for (unsigned i = 0; i < sizeof(d); i++) raw[i] = 0;

    d.width = (uint32_t)(w > 0 ? w : 760);
    d.height = (uint32_t)(h > 0 ? h : 520);
    if (title) {
        unsigned i = 0;
        while (title[i] && i + 1u < SAYLTER_GUI_TITLE_MAX) {
            d.title[i] = title[i];
            i++;
        }
        d.title[i] = '\0';
    }

    long r = sly(SYS_GUI_WIN_OPEN, (long long)(uintptr_t)&d, 0, 0);
    if (r < 0) return 0;
    g_pr_window_open = 1;
    g_pr_quit = 0;
    g_pr_pending = 0;
    return (void *)1;
}

void *CreateWindowExA(unsigned exstyle, const char *cls, const char *title,
                      unsigned style, int x, int y, int w, int h,
                      void *parent, void *menu, void *inst, void *param) {
    (void)exstyle; (void)cls; (void)style; (void)x; (void)y;
    (void)parent; (void)menu; (void)inst; (void)param;
    return pr_create_window(title, w, h);
}

void *CreateWindowExW(unsigned exstyle, const unsigned short *cls,
                      const unsigned short *title, unsigned style,
                      int x, int y, int w, int h, void *parent, void *menu,
                      void *inst, void *param) {
    char ascii[SAYLTER_GUI_TITLE_MAX];
    int n = 0;
    if (title) {
        while (title[n] && n + 1 < (int)sizeof(ascii)) {
            ascii[n] = (char)(title[n] & 0xFF);
            n++;
        }
    }
    ascii[n] = '\0';
    (void)cls;
    return CreateWindowExA(exstyle, 0, ascii, style, x, y, w, h,
                           parent, menu, inst, param);
}

int DestroyWindow(void *hwnd) {
    (void)hwnd;
    g_pr_window_open = 0;
    g_pr_quit = 1;
    return 1;
}

int ShowWindow(void *hwnd, int cmd) { (void)hwnd; (void)cmd; return 1; }
int UpdateWindow(void *hwnd) { (void)hwnd; return 1; }
int InvalidateRect(void *hwnd, const void *rect, int erase) {
    (void)hwnd; (void)rect; (void)erase;
    return 1;   /* 内核每帧都会投递 WM_PAINT，这里无需记账 */
}
int SetWindowTextA(void *hwnd, const char *text) { (void)hwnd; (void)text; return 1; }
int SetWindowTextW(void *hwnd, const unsigned short *text) {
    (void)hwnd; (void)text; return 1;
}

void PostQuitMessage(int code) { (void)code; g_pr_quit = 1; }

long long DefWindowProcA(void *hwnd, unsigned msg, unsigned long long wp,
                         long long lp) {
    (void)hwnd; (void)msg; (void)wp; (void)lp;
    return 0;
}

long long DefWindowProcW(void *hwnd, unsigned msg, unsigned long long wp,
                         long long lp) {
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ---- 消息队列 ---- */

static int pr_deliver(unsigned char *m, unsigned msg, unsigned long long wp,
                      long long lp) {
    if (!m) return 1;
    *(void **)(m + 0) = (void *)(uintptr_t)1;      /* hwnd */
    *(unsigned *)(m + 8) = msg;                    /* message */
    *(unsigned long long *)(m + 16) = wp;          /* wParam */
    *(long long *)(m + 24) = lp;                   /* lParam */
    *(unsigned *)(m + 32) = 0;                     /* time */
    *(long *)(m + 36) = 0;                         /* pt.x */
    *(long *)(m + 40) = 0;                         /* pt.y */
    *(unsigned *)(m + 44) = 0;                     /* lPrivate */
    return 1;
}

static int pr_poll_message(unsigned char *m) {
    for (;;) {
        if (g_pr_quit) return 0;
        if (g_pr_pending) {
            g_pr_pending = 0;
            return pr_deliver(m, g_pr_pending_msg, g_pr_pending_wp, 0);
        }

        struct SaylterGuiEvent ev;
        long got = sly(SYS_GUI_EVENT, (long long)(uintptr_t)&ev, 0, 0);
        if (got < 0) {
            g_pr_quit = 1;
            return 0;
        }
        if (got == 0) return -1;      /* 暂时没有消息 */

        long long pos = ((long long)(ev.c & 0xFFFF) << 16) | (ev.b & 0xFFFF);
        switch (ev.type) {
        case SAYLTER_GUI_EV_PAINT:
            return pr_deliver(m, WM_PAINT, 0, 0);

        case SAYLTER_GUI_EV_CLOSE:
            return pr_deliver(m, WM_CLOSE, 0, 0);

        case SAYLTER_GUI_EV_RESIZE:
            return pr_deliver(m, WM_SIZE,
                              (unsigned long long)((ev.a & 0xFFFF) |
                                                   ((ev.b & 0xFFFF) << 16)), 0);

        case SAYLTER_GUI_EV_BUTTON:
            return pr_deliver(m, ev.a ? WM_LBUTTONDOWN : WM_LBUTTONUP,
                              ev.a ? 1ull : 0ull, pos);

        case SAYLTER_GUI_EV_MOUSE:
            return pr_deliver(m, WM_MOUSEMOVE, ev.c ? 1ull : 0ull, pos);

        case SAYLTER_GUI_EV_RBUTTON:
            return pr_deliver(m, ev.a ? WM_RBUTTONDOWN : WM_RBUTTONUP,
                              ev.a ? 2ull : 0ull, pos);

        case SAYLTER_GUI_EV_MOVE:
            /* in_window = 0 时坐标为 -1：应用据此清 hover、光标回箭头 */
            if (ev.a < 0 || ev.b < 0) {
                return pr_deliver(m, WM_MOUSELEAVE, 0, 0);
            }
            return pr_deliver(m, WM_MOUSEMOVE, ev.c ? 1ull : 0ull,
                              ((long long)(ev.b & 0xFFFF) << 16) | (ev.a & 0xFFFF));

        case SAYLTER_GUI_EV_WHEEL:
            return pr_deliver(m, WM_MOUSEWHEEL,
                              (unsigned long long)(ev.a & 0xFFFF), 0);

        case SAYLTER_GUI_EV_KEY: {
            unsigned k = (unsigned)ev.a & 0xFFu;
            unsigned vk = 0;
            switch (k) {
            case 0xF1: vk = VK_LEFT; break;
            case 0xF2: vk = VK_RIGHT; break;
            case 0xF3: vk = VK_HOME; break;
            case 0xF4: vk = VK_END; break;
            case 0xF5: vk = VK_DELETE; break;
            case 0xF6: vk = VK_UP; break;
            case 0xF7: vk = VK_DOWN; break;
            case 0xF8: vk = VK_PRIOR; break;
            case 0x08: vk = VK_BACK; break;
            case 0x09: vk = VK_TAB; break;
            case 0x0D: vk = VK_RETURN; break;
            case 0x1B: vk = VK_ESCAPE; break;
            default: break;
            }
            if (vk) return pr_deliver(m, WM_KEYDOWN, vk, 0);
            if (k >= 0x20u && k < 0x7Fu) {
                /* 可打印字符：先 KEYDOWN（虚拟键 = 大写），下一次
                 * GetMessage 再给 WM_CHAR，和真实消息队列的顺序一致。 */
                g_pr_pending = 1;
                g_pr_pending_msg = WM_CHAR;
                g_pr_pending_wp = k;
                unsigned upper = (k >= 'a' && k <= 'z') ? k - 32u : k;
                return pr_deliver(m, WM_KEYDOWN, upper, 0);
            }
            continue;
        }

        default:
            continue;
        }
    }
}

int GetMessageA(void *msg, void *hwnd, unsigned min, unsigned max) {
    (void)hwnd; (void)min; (void)max;
    for (;;) {
        int r = pr_poll_message((unsigned char *)msg);
        if (r > 0) return 1;
        if (r == 0) return 0;
        /* 队列空：主动让出时间片。内核调度器在协作模式下会立刻
         * 把 CPU 交还桌面，一帧不会被耗尽。 */
        sly(SYS_YIELD, 0, 0, 0);
    }
}

int GetMessageW(void *msg, void *hwnd, unsigned min, unsigned max) {
    return GetMessageA(msg, hwnd, min, max);
}

int PeekMessageA(void *msg, void *hwnd, unsigned min, unsigned max,
                 unsigned remove) {
    (void)hwnd; (void)min; (void)max; (void)remove;
    int r = pr_poll_message((unsigned char *)msg);
    return (r > 0) ? 1 : 0;
}

int PeekMessageW(void *msg, void *hwnd, unsigned min, unsigned max,
                 unsigned remove) {
    return PeekMessageA(msg, hwnd, min, max, remove);
}

int TranslateMessage(const void *msg) { (void)msg; return 0; }

long long DispatchMessageA(const void *msg) {
    if (!msg) return 0;
    const unsigned char *m = (const unsigned char *)msg;
    unsigned message = *(const unsigned *)(m + 8);
    unsigned long long wp = *(const unsigned long long *)(m + 16);
    long long lp = *(const long long *)(m + 24);
    if (g_pr_wndproc) return g_pr_wndproc((void *)(uintptr_t)1, message, wp, lp);
    return DefWindowProcA((void *)(uintptr_t)1, message, wp, lp);
}

long long DispatchMessageW(const void *msg) { return DispatchMessageA(msg); }

/* ---- 设备上下文与绘制 ---- */

void *GetDC(void *hwnd) { (void)hwnd; return (void *)1; }
int ReleaseDC(void *hwnd, void *hdc) { (void)hwnd; (void)hdc; return 1; }

void *BeginPaint(void *hwnd, void *ps) {
    (void)hwnd;
    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);

    if (ps) {
        uint8_t *p = (uint8_t *)ps;
        for (unsigned i = 0; i < 72; i++) p[i] = 0;
        *(void **)(p + 0) = (void *)1;          /* hdc */
        *(int *)(p + 8) = 0;                    /* fErase */
        *(int *)(p + 12) = 0;                   /* rcPaint.left */
        *(int *)(p + 16) = 0;
        *(int *)(p + 20) = (int)st.width;
        *(int *)(p + 24) = (int)st.height;
    }
    return (void *)1;
}

int EndPaint(void *hwnd, const void *ps) { (void)hwnd; (void)ps; return 1; }

int GetClientRect(void *hwnd, void *rect) {
    (void)hwnd;
    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);
    if (rect) {
        int *r = (int *)rect;
        r[0] = 0;
        r[1] = 0;
        r[2] = (int)st.width;
        r[3] = (int)st.height;
    }
    return 1;
}

unsigned SetTextColor(void *hdc, unsigned color) {
    (void)hdc;
    unsigned old = g_pr_text_color;
    g_pr_text_color = color & 0x00FFFFFFu;
    return old;
}

unsigned SetBkColor(void *hdc, unsigned color) {
    (void)hdc;
    unsigned old = g_pr_bk_color;
    g_pr_bk_color = color & 0x00FFFFFFu;
    return old;
}

int SetBkMode(void *hdc, int mode) { (void)hdc; (void)mode; return 1; }

void *CreateSolidBrush(unsigned color) {
    for (int i = 0; i < 16; i++) {
        if (!g_pr_brushes[i].used) {
            g_pr_brushes[i].used = 1;
            g_pr_brushes[i].color = color & 0x00FFFFFFu;
            return &g_pr_brushes[i];
        }
    }
    return 0;
}

int DeleteObject(void *obj) {
    uintptr_t v = (uintptr_t)obj;
    if (v >= PR_STOCK_BRUSH_BASE && v < PR_STOCK_BRUSH_BASE + 8u) return 1;
    struct PrBrush *b = (struct PrBrush *)obj;
    if (b >= &g_pr_brushes[0] && b < &g_pr_brushes[16]) b->used = 0;
    return 1;
}

void *SelectObject(void *hdc, void *obj) { (void)hdc; return obj; }
void *GetStockObject(int index) {
    /* GetStockObject 的编号不是连续的画刷下标：WHITE=0、LTGRAY=1、
     * GRAY=2、DKGRAY=3、BLACK=4、NULL/HOLLOW=5。这里把前 5 种映射到
     * pr_brush_color() 认识的颜色，其余一律按黑色处理。 */
    switch (index) {
    case 0: return (void *)(uintptr_t)(PR_STOCK_BRUSH_BASE + 0u);
    case 1: return (void *)(uintptr_t)(PR_STOCK_BRUSH_BASE + 1u);
    case 2:
    case 3: return (void *)(uintptr_t)(PR_STOCK_BRUSH_BASE + 2u);
    default: return (void *)(uintptr_t)(PR_STOCK_BRUSH_BASE + 3u);
    }
}

int FillRect(void *hdc, const void *rect, void *brush) {
    (void)hdc;
    if (!rect) return 0;
    const int *r = (const int *)rect;
    uint32_t color = pr_brush_color(brush);
    pr_draw(SAYLTER_DRAW_FILL, r[0], r[1], r[2] - r[0], r[3] - r[1], color, 0, 0);
    return 1;
}

int FrameRect(void *hdc, const void *rect, void *brush) {
    (void)hdc;
    if (!rect) return 0;
    const int *r = (const int *)rect;
    uint32_t color = pr_brush_color(brush);
    pr_draw(SAYLTER_DRAW_FRAME, r[0], r[1], r[2] - r[0], r[3] - r[1], color, 0, 0);
    return 1;
}

int Rectangle(void *hdc, int l, int t, int r, int b) {
    (void)hdc;
    pr_draw(SAYLTER_DRAW_FRAME, l, t, r - l, b - t, g_pr_text_color, 0, 0);
    return 1;
}

int MoveToEx(void *hdc, int x, int y, void *old) {
    (void)hdc; (void)old;
    g_pr_pen_x = x;
    g_pr_pen_y = y;
    return 1;
}

int LineTo(void *hdc, int x, int y) {
    (void)hdc;
    pr_draw(SAYLTER_DRAW_LINE, g_pr_pen_x, g_pr_pen_y, x, y,
            g_pr_text_color, 0, 0);
    g_pr_pen_x = x;
    g_pr_pen_y = y;
    return 1;
}

int TextOutA(void *hdc, int x, int y, const char *s, int cb) {
    (void)hdc;
    if (!s) return 0;
    unsigned n = (cb < 0) ? (unsigned)strlen(s) : (unsigned)cb;
    pr_draw(SAYLTER_DRAW_TEXT, x, y, 0, 0, g_pr_text_color, s, n);
    return 1;
}

int TextOutW(void *hdc, int x, int y, const unsigned short *s, int cb) {
    char ascii[SAYLTER_GUI_TEXT_MAX];
    if (!s) return 0;
    unsigned limit = (cb < 0) ? (SAYLTER_GUI_TEXT_MAX - 1u) : (unsigned)cb;
    if (limit > SAYLTER_GUI_TEXT_MAX - 1u) limit = SAYLTER_GUI_TEXT_MAX - 1u;
    unsigned n = 0;
    while (n < limit && s[n]) {
        ascii[n] = (char)(s[n] & 0xFF);
        n++;
    }
    ascii[n] = '\0';
    return TextOutA(hdc, x, y, ascii, (int)n);
}

int DrawTextA(void *hdc, const char *s, int len, void *rect, unsigned flags) {
    (void)flags;
    if (!s || !rect) return 0;
    const int *r = (const int *)rect;
    int n = (len < 0) ? (int)strlen(s) : len;
    return TextOutA(hdc, r[0] + 4, r[1] + 4, s, n);
}

/* 自绘消息框：不用浏览器/系统原生弹窗，绘制与等待都在窗口内容区里。 */
/* 消息框返回码（与 Win32 的 ID* 常量一致） */
#define PR_IDOK     1
#define PR_IDCANCEL 2
#define PR_IDYES    6
#define PR_IDNO     7

/* 消息框重绘：模态期间桌面会重画窗口内容区，收到 WM_PAINT 必须整块重画。 */
static void pr_msgbox_paint(const char *caption, const char *text,
                            const char *const *labels, int nbtn,
                            const int *btn_x, const int *btn_w,
                            int bx, int by, int bw, int bh, int btn_y) {
    pr_draw(SAYLTER_DRAW_FILL, bx, by, bw, bh, 0x00202429u, 0, 0);
    pr_draw(SAYLTER_DRAW_FRAME, bx, by, bw, bh, 0x00E0A030u, 0, 0);
    if (caption && caption[0]) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 14, 0, 0, 0x00E0A030u,
                caption, (unsigned)strlen(caption));
    }
    if (text && text[0]) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 58, 0, 0, 0x00FFFFFFu,
                text, (unsigned)strlen(text));
    }
    for (int i = 0; i < nbtn; i++) {
        pr_draw(SAYLTER_DRAW_FILL, btn_x[i], btn_y, btn_w[i], 30,
                0x00303640u, 0, 0);
        pr_draw(SAYLTER_DRAW_FRAME, btn_x[i], btn_y, btn_w[i], 30,
                0x00E0A030u, 0, 0);
        pr_draw(SAYLTER_DRAW_TEXT, btn_x[i] + 8, btn_y + 2, 0, 0, 0x00FFFFFFu,
                labels[i], (unsigned)strlen(labels[i]));
    }
}

/* 自绘消息框：按钮按 MB_* 的低 4 位决定，返回值与真实 MessageBox 对齐。
 * 键盘：Enter = 默认按钮，Esc = 取消（无取消按钮时等同默认）；
 * 鼠标：点中按钮矩形即生效。绘制与等待都发生在窗口内容区里。 */
int MessageBoxA(void *hwnd, const char *text, const char *caption,
                unsigned type) {
    (void)hwnd;

    const char *labels[3];
    int values[3];
    int nbtn;
    unsigned buttons = type & 0x0Fu;

    if (buttons == 1u) {                 /* MB_OKCANCEL */
        labels[0] = "[ OK ]";     values[0] = PR_IDOK;
        labels[1] = "[ CANCEL ]"; values[1] = PR_IDCANCEL;
        nbtn = 2;
    } else if (buttons == 4u) {          /* MB_YESNO */
        labels[0] = "[ YES ]"; values[0] = PR_IDYES;
        labels[1] = "[ NO ]";  values[1] = PR_IDNO;
        nbtn = 2;
    } else {                             /* MB_OK 及未知组合 */
        labels[0] = "[ OK ]"; values[0] = PR_IDOK;
        labels[1] = 0;        values[1] = 0;
        nbtn = 1;
    }

    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);

    int w = st.width > 0 ? (int)st.width : 640;
    int h = st.height > 0 ? (int)st.height : 400;
    int bw = 460;
    int bh = 160;
    if (bw > w - 16) bw = w - 16;
    int bx = (w - bw) / 2;
    int by = (h - bh) / 2;
    if (bx < 8) bx = 8;
    if (by < 8) by = 8;

    pr_draw(SAYLTER_DRAW_FILL, bx, by, bw, bh, 0x00202429u, 0, 0);
    pr_draw(SAYLTER_DRAW_FRAME, bx, by, bw, bh, 0x00E0A030u, 0, 0);
    if (caption && caption[0]) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 14, 0, 0, 0x00E0A030u,
                caption, (unsigned)strlen(caption));
    }
    if (text && text[0]) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 58, 0, 0, 0x00FFFFFFu,
                text, (unsigned)strlen(text));
    }

    /* 按钮从右下往左排：先算好矩形，绘制与命中测试共用 */
    int btn_w[3];
    int btn_x[3];
    int total = 0;
    for (int i = nbtn - 1; i >= 0; i--) {
        int tw = (int)strlen(labels[i]) * 16 + 16;
        btn_w[i] = tw;
        total += tw + (i == nbtn - 1 ? 0 : 12);
    }
    int cx = bx + bw - 16 - total;
    for (int i = 0; i < nbtn; i++) {
        btn_x[i] = cx;
        cx += btn_w[i] + 12;
    }
    int btn_y = by + bh - 44;

    const char *const_labels[3];
    for (int i = 0; i < nbtn; i++) const_labels[i] = labels[i];
    pr_msgbox_paint(caption, text, const_labels, nbtn, btn_x, btn_w,
                    bx, by, bw, bh, btn_y);

    int result = values[0];
    for (;;) {
        struct SaylterGuiEvent ev;
        long got = sly(SYS_GUI_EVENT, (long long)(uintptr_t)&ev, 0, 0);
        if (got < 0) {
            g_pr_quit = 1;
            break;
        }
        if (got == 0) {
            sly(SYS_YIELD, 0, 0, 0);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_CLOSE) {
            g_pr_quit = 1;
            break;
        }
        if (ev.type == SAYLTER_GUI_EV_PAINT) {
            pr_msgbox_paint(caption, text, const_labels, nbtn, btn_x, btn_w,
                            bx, by, bw, bh, btn_y);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_KEY) {
            unsigned k = (unsigned)ev.a & 0xFFu;
            if (k == 0x1B) {                 /* Esc */
                result = (nbtn > 1) ? values[1] : values[0];
                break;
            }
            if (k == '\r' || k == '\n' || k == ' ') {
                result = values[0];
                break;
            }
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_BUTTON && ev.a == 0) {
            for (int i = 0; i < nbtn; i++) {
                if (ev.b >= btn_x[i] && ev.b < btn_x[i] + btn_w[i] &&
                    ev.c >= btn_y && ev.c < btn_y + 30) {
                    result = values[i];
                    goto done;
                }
            }
            continue;
        }
        /* MOVE 在模态期间只用于按钮高亮；PAINT 会触发整块重绘。 */
    }
done:
    return result;
}

int MessageBoxW(void *hwnd, const unsigned short *text,
                const unsigned short *caption, unsigned type) {
    char t[SAYLTER_GUI_TEXT_MAX];
    char c[SAYLTER_GUI_TITLE_MAX];
    unsigned i = 0;
    if (text) {
        while (text[i] && i + 1u < (unsigned)sizeof(t)) {
            t[i] = (char)(text[i] & 0xFF);
            i++;
        }
    }
    t[i] = '\0';
    i = 0;
    if (caption) {
        while (caption[i] && i + 1u < (unsigned)sizeof(c)) {
            c[i] = (char)(caption[i] & 0xFF);
            i++;
        }
    }
    c[i] = '\0';
    return MessageBoxA(hwnd, t, c, type);
}

/* ---- 光标 ----
 * LoadCursor 的 name 是 MAKEINTRESOURCE（整数强转指针），不是字符串。
 * 这里把常用的 IDC_* 映射到内核形状编号，句柄值 = 0x1000 + 形状，
 * SetCursor 再解回形状交给 SYS_GUI_CURSOR。 */
#define IDC_ARROW       32512u
#define IDC_IBEAM       32513u
#define IDC_WAIT        32514u
#define IDC_CROSS       32515u
#define IDC_UPARROW     32516u
#define IDC_SIZEALL     32646u
#define IDC_HAND        32649u
#define IDC_APPSTARTING 32650u
#define IDC_HELP        32651u

static unsigned long g_pr_cursor = 0x1000u;   /* 当前光标句柄 */

static unsigned long pr_cursor_from_id(unsigned long id) {
    switch (id) {
    case IDC_IBEAM: return SAYLTER_CURSOR_IBEAM;
    case IDC_WAIT:
    case IDC_APPSTARTING: return SAYLTER_CURSOR_WAIT;
    case IDC_CROSS: return SAYLTER_CURSOR_CROSS;
    case IDC_HAND:
    case IDC_HELP:
    case IDC_SIZEALL: return SAYLTER_CURSOR_HAND;
    default: return SAYLTER_CURSOR_ARROW;
    }
}

void *LoadCursorA(void *inst, const char *name) {
    (void)inst;
    return (void *)(uintptr_t)(0x1000u + pr_cursor_from_id((unsigned long)(uintptr_t)name));
}

void *LoadCursorW(void *inst, const unsigned short *name) {
    (void)inst;
    return (void *)(uintptr_t)(0x1000u + pr_cursor_from_id((unsigned long)(uintptr_t)name));
}

void *SetCursor(void *cursor) {
    unsigned long old = g_pr_cursor;
    uintptr_t v = (uintptr_t)cursor;
    unsigned long shape = SAYLTER_CURSOR_ARROW;
    if (v >= 0x1000u && v <= 0x1000u + 32u) shape = (unsigned long)(v - 0x1000u);
    if (shape >= 5u) shape = SAYLTER_CURSOR_ARROW;
    g_pr_cursor = 0x1000u + shape;
    (void)sly(SYS_GUI_CURSOR, (long long)shape, 0, 0);
    return (void *)(uintptr_t)old;
}

int ShowCursor(int show) { (void)show; return 1; }

/* POINT 按值传递（x64 下 8 字节走一个整数寄存器），这里用 int x/y
 * 保证与 windows.h 的 POINT 同尺寸，不能写成 long（会变成 16 字节）。 */
struct PrPoint {
    int x;
    int y;
};

int PtInRect(const void *rect, struct PrPoint pt) {
    if (!rect) return 0;
    const int *r = (const int *)rect;
    if (pt.x < r[0] || pt.x >= r[2]) return 0;
    if (pt.y < r[1] || pt.y >= r[3]) return 0;
    return 1;
}

void *LoadIconA(void *inst, const char *name) { (void)inst; (void)name; return 0; }
void *LoadIconW(void *inst, const unsigned short *name) {
    (void)inst; (void)name; return 0;
}
int SetWindowPos(void *hwnd, void *after, int x, int y, int w, int h,
                 unsigned flags) {
    (void)hwnd; (void)after; (void)x; (void)y; (void)w; (void)h; (void)flags;
    return 1;
}
int GetSystemMetrics(int index) {
    /* 客户区尺寸由窗口自己决定，这里只回答"大致能画多大"，
     * 用于应用的初始布局计算。 */
    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);
    if (index == 0) return st.width > 0 ? (int)st.width : 760;   /* SM_CXSCREEN */
    if (index == 1) return st.height > 0 ? (int)st.height : 520; /* SM_CYSCREEN */
    return 0;
}

/* ============================================================
 * 弹出菜单（右键菜单，Track 03）
 * ------------------------------------------------------------
 * 菜单完全在窗口内容区里自绘：内核只负责把鼠标位置、左/右键与键盘
 * 事件投递上来，菜单的层级、hover、命中测试都由这里做。
 * 返回给调用方的是菜单项 ID，与 Win32 的 TrackPopupMenu(TPM_RETURNCMD)
 * 语义一致；找不到项或按 Esc 返回 0。
 * ============================================================ */

#define PR_MENU_MAX        8
#define PR_MENU_ITEMS      12
#define PR_MENU_TEXT_MAX   40
#define PR_MENU_ITEM_H     34
#define PR_MENU_SEP_H      12

#define MF_STRING    0x0000u
#define MF_SEPARATOR 0x0800u
#define MF_GRAYED    0x0001u
#define MF_DISABLED  0x0002u
#define MF_CHECKED   0x0008u
#define TPM_RETURNCMD 0x0100u

struct PrMenuItem {
    unsigned id;
    unsigned flags;
    char     text[PR_MENU_TEXT_MAX];
};

struct PrMenu {
    int used;
    int count;
    struct PrMenuItem items[PR_MENU_ITEMS];
};

static struct PrMenu g_pr_menus[PR_MENU_MAX];

static struct PrMenu *pr_menu_find(void *handle) {
    uintptr_t v = (uintptr_t)handle;
    if (v < 1u || v > (uintptr_t)PR_MENU_MAX) return 0;
    struct PrMenu *m = &g_pr_menus[v - 1u];
    return m->used ? m : 0;
}

void *CreatePopupMenu(void) {
    for (int i = 0; i < PR_MENU_MAX; i++) {
        if (g_pr_menus[i].used) continue;
        g_pr_menus[i].used = 1;
        g_pr_menus[i].count = 0;
        return (void *)(uintptr_t)(i + 1);
    }
    return 0;
}

static int pr_menu_append(void *handle, unsigned flags, unsigned id,
                          const char *text) {
    struct PrMenu *m = pr_menu_find(handle);
    if (!m || m->count >= PR_MENU_ITEMS) return 0;
    struct PrMenuItem *it = &m->items[m->count];
    it->id = id;
    it->flags = flags;
    unsigned i = 0;
    if (text) {
        while (text[i] && i + 1u < PR_MENU_TEXT_MAX) {
            it->text[i] = text[i];
            i++;
        }
    }
    it->text[i] = '\0';
    m->count++;
    return 1;
}

int AppendMenuA(void *handle, unsigned flags, unsigned long long id,
                const char *text) {
    return pr_menu_append(handle, flags, (unsigned)id, text);
}

int AppendMenuW(void *handle, unsigned flags, unsigned long long id,
                const unsigned short *text) {
    char ascii[PR_MENU_TEXT_MAX];
    unsigned i = 0;
    if (text) {
        while (text[i] && i + 1u < PR_MENU_TEXT_MAX) {
            ascii[i] = (char)(text[i] & 0xFF);
            i++;
        }
    }
    ascii[i] = '\0';
    return pr_menu_append(handle, flags, (unsigned)id, ascii);
}

int DestroyMenu(void *handle) {
    struct PrMenu *m = pr_menu_find(handle);
    if (!m) return 0;
    m->used = 0;
    m->count = 0;
    return 1;
}

/* 菜单面板重绘。模态期间桌面仍会重绘窗口内容区，所以每次收到
 * WM_PAINT 都必须把菜单整块重画一遍，否则会被窗口底色盖掉。 */
static void pr_menu_paint(const struct PrMenu *m, int x, int y,
                          int box_w, int box_h, int hover) {
    pr_draw(SAYLTER_DRAW_FILL, x, y, box_w, box_h, 0x001C2026u, 0, 0);
    pr_draw(SAYLTER_DRAW_FRAME, x, y, box_w, box_h, 0x00E0A030u, 0, 0);
    int iy = y + 4;
    for (int i = 0; i < m->count; i++) {
        const struct PrMenuItem *it = &m->items[i];
        if (it->flags & MF_SEPARATOR) {
            pr_draw(SAYLTER_DRAW_LINE, x + 10, iy + 5, x + box_w - 10, iy + 5,
                    0x00424A55u, 0, 0);
            iy += PR_MENU_SEP_H;
            continue;
        }
        if (i == hover) {
            pr_draw(SAYLTER_DRAW_FILL, x + 4, iy, box_w - 8, PR_MENU_ITEM_H,
                    0x00303640u, 0, 0);
        }
        uint32_t color = (it->flags & (MF_GRAYED | MF_DISABLED))
                             ? 0x00808A95u : 0x00FFFFFFu;
        pr_draw(SAYLTER_DRAW_TEXT, x + 18, iy + 1, 0, 0, color,
                it->text, (unsigned)strlen(it->text));
        iy += PR_MENU_ITEM_H;
    }
}

/* 在 (x,y) 处弹出菜单，阻塞到用户选中或取消。 */
int TrackPopupMenu(void *handle, unsigned flags, int x, int y,
                   unsigned reserved, void *hwnd, const void *rect) {
    (void)flags; (void)reserved; (void)hwnd; (void)rect;

    struct PrMenu *m = pr_menu_find(handle);
    if (!m || m->count == 0) return 0;

    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);
    int cw = st.width > 0 ? (int)st.width : 640;
    int ch = st.height > 0 ? (int)st.height : 400;

    int box_w = 240;
    int box_h = 8;
    for (int i = 0; i < m->count; i++) {
        struct PrMenuItem *it = &m->items[i];
        if (it->flags & MF_SEPARATOR) {
            box_h += PR_MENU_SEP_H;
            continue;
        }
        int tw = (int)strlen(it->text) * 16 + 56;
        if (tw > box_w) box_w = tw;
        box_h += PR_MENU_ITEM_H;
    }
    box_h += 8;
    if (box_w > cw - 8) box_w = cw - 8;
    if (x + box_w > cw - 4) x = cw - box_w - 4;
    if (y + box_h > ch - 4) y = ch - box_h - 4;
    if (x < 4) x = 4;
    if (y < 4) y = 4;

    int hover = 0;
    for (int i = 0; i < m->count; i++) {
        if (!(m->items[i].flags & MF_SEPARATOR)) { hover = i; break; }
    }

    /* 绘制：面板 + 每项文字；选中项整行高亮 */
    pr_menu_paint(m, x, y, box_w, box_h, hover);

    int result = 0;
    for (;;) {
        struct SaylterGuiEvent ev;
        long got = sly(SYS_GUI_EVENT, (long long)(uintptr_t)&ev, 0, 0);
        if (got < 0) {
            g_pr_quit = 1;
            break;
        }
        if (got == 0) {
            sly(SYS_YIELD, 0, 0, 0);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_CLOSE) {
            g_pr_quit = 1;
            break;
        }
        if (ev.type == SAYLTER_GUI_EV_PAINT) {
            pr_menu_paint(m, x, y, box_w, box_h, hover);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_KEY) {
            unsigned k = (unsigned)ev.a & 0xFFu;
            if (k == 0x1B) break;                       /* Esc 取消 */
            if (k == 0xF6 || k == 0xF7) {               /* 上下移动 */
                int step = (k == 0xF6) ? -1 : 1;
                for (int n = 0; n < m->count; n++) {
                    hover += step;
                    if (hover < 0) hover = m->count - 1;
                    if (hover >= m->count) hover = 0;
                    if (!(m->items[hover].flags & MF_SEPARATOR) &&
                        !(m->items[hover].flags & (MF_GRAYED | MF_DISABLED))) {
                        break;
                    }
                }
                pr_menu_paint(m, x, y, box_w, box_h, hover);
                continue;
            }
            if (k == '\r' || k == '\n') {
                if (hover >= 0 && hover < m->count &&
                    !(m->items[hover].flags & (MF_SEPARATOR | MF_GRAYED | MF_DISABLED))) {
                    result = (int)m->items[hover].id;
                }
                break;
            }
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_MOVE) {
            int mx = ev.a;
            int my = ev.b;
            int ry = y + 4;
            for (int i = 0; i < m->count; i++) {
                struct PrMenuItem *it = &m->items[i];
                if (it->flags & MF_SEPARATOR) {
                    ry += PR_MENU_SEP_H;
                    continue;
                }
                if (mx >= x && mx < x + box_w && my >= ry &&
                    my < ry + PR_MENU_ITEM_H) {
                    if (hover != i) {
                        hover = i;
                        pr_menu_paint(m, x, y, box_w, box_h, hover);
                    }
                    break;
                }
                ry += PR_MENU_ITEM_H;
            }
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_BUTTON && ev.a == 0) {
            int mx = ev.b;
            int my = ev.c;
            int ry = y + 4;
            for (int i = 0; i < m->count; i++) {
                struct PrMenuItem *it = &m->items[i];
                if (it->flags & MF_SEPARATOR) {
                    ry += PR_MENU_SEP_H;
                    continue;
                }
                if (mx >= x && mx < x + box_w && my >= ry &&
                    my < ry + PR_MENU_ITEM_H) {
                    if (!(it->flags & (MF_GRAYED | MF_DISABLED))) {
                        result = (int)it->id;
                    }
                    goto tracked;
                }
                ry += PR_MENU_ITEM_H;
            }
            /* 点在菜单外 = 取消 */
            break;
        }
    }
tracked:
    return result;
}

/* ============================================================
 * 文件打开 / 保存对话框（comdlg32 子集）
 * ------------------------------------------------------------
 * 数据面直接走 SYS_READDIR（内核 VFS → fsd 服务），所以对话框看到的
 * 是真实目录内容。键盘操作：上下选择、回车进入/确认、退格回上级、
 * Esc 取消；保存模式下可输入文件名。
 *
 * OPENFILENAMEA 是应用编译期按 windows.h 布局给出的结构，这里用
 * 固定偏移读写，避免依赖 peruntime 自己再定义一遍结构体：
 *   +0  lStructSize      +8  hwndOwner        +16 hInstance
 *   +24 lpstrFilter      +48 lpstrFile        +56 nMaxFile
 *   +64 lpstrFileTitle   +80 lpstrInitialDir  +88 lpstrTitle
 *   +96 Flags            +100 nFileOffset     +102 nFileExtension
 * ============================================================ */

#define PR_PATH_MAX      260
#define PR_FDLG_ROWS     7
#define PR_FDLG_ENTRIES  32
#define PR_FDLG_ROW_H    34

struct PrFileDialog {
    char dir[PR_PATH_MAX];
    char name[PR_PATH_MAX];
    char title[64];
    char error[64];
    struct SaylterDirEntry entries[PR_FDLG_ENTRIES];
    int  count;
    int  sel;
    int  save_mode;
};

static char *pr_ofn_ptr(void *ofn, int off) {
    return *(char **)((uint8_t *)ofn + off);
}

static unsigned pr_ofn_u32(void *ofn, int off) {
    return *(unsigned *)((uint8_t *)ofn + off);
}

static void pr_ofn_set_u32(void *ofn, int off, unsigned v) {
    *(unsigned *)((uint8_t *)ofn + off) = v;
}

static void pr_ofn_set_u16(void *ofn, int off, unsigned short v) {
    *(unsigned short *)((uint8_t *)ofn + off) = v;
}

static void pr_path_copy(char *dst, const char *src, unsigned cap) {
    unsigned i = 0;
    if (!dst || cap == 0) return;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int pr_path_len(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void pr_path_join(char *out, const char *dir, const char *name,
                         unsigned cap) {
    unsigned o = 0;
    int dlen = pr_path_len(dir);
    for (int i = 0; i < dlen && o + 1u < cap; i++) out[o++] = dir[i];
    if (o > 0 && out[o - 1u] != '\\' && out[o - 1u] != '/' && o + 1u < cap) {
        out[o++] = '\\';
    }
    for (int i = 0; name && name[i] && o + 1u < cap; i++) out[o++] = name[i];
    out[o] = '\0';
}

/* dir 去掉最后一级；已经是根目录时不变。 */
static void pr_path_parent(char *dir) {
    int len = pr_path_len(dir);
    while (len > 0 && (dir[len - 1] == '\\' || dir[len - 1] == '/')) len--;
    while (len > 0 && dir[len - 1] != '\\' && dir[len - 1] != '/') len--;
    while (len > 1 && (dir[len - 1] == '\\' || dir[len - 1] == '/')) len--;
    if (len <= 0) {
        dir[0] = 'C';
        dir[1] = ':';
        dir[2] = '\\';
        dir[3] = '\0';
        return;
    }
    dir[len] = '\0';
}

static int pr_isdir(const struct SaylterDirEntry *e) {
    return (e->type & 0x0Fu) == SAYLTER_TYPE_DIR;
}

/* 目录项排序：目录在前，同类按名字升序（简单选择排序，最多 32 项）。 */
static void pr_sort_entries(struct PrFileDialog *d) {
    for (int i = 0; i < d->count; i++) {
        int best = i;
        for (int j = i + 1; j < d->count; j++) {
            int bd = pr_isdir(&d->entries[best]);
            int jd = pr_isdir(&d->entries[j]);
            if (jd > bd) {
                best = j;
                continue;
            }
            if (jd == bd) {
                const char *a = d->entries[best].name;
                const char *b = d->entries[j].name;
                int k = 0;
                while (a[k] && b[k] && a[k] == b[k]) k++;
                if ((unsigned char)b[k] < (unsigned char)a[k]) best = j;
            }
        }
        if (best != i) {
            struct SaylterDirEntry tmp = d->entries[i];
            d->entries[i] = d->entries[best];
            d->entries[best] = tmp;
        }
    }
}

static void pr_fdlg_load(struct PrFileDialog *d) {
    int n = (int)sly(SYS_READDIR, (long long)(uintptr_t)d->dir,
                     (long long)(uintptr_t)d->entries, PR_FDLG_ENTRIES);
    if (n < 0) {
        d->count = 0;
        pr_path_copy(d->error, "cannot read this directory", sizeof(d->error));
        return;
    }
    if (n > PR_FDLG_ENTRIES) n = PR_FDLG_ENTRIES;
    d->count = n;
    d->error[0] = '\0';
    pr_sort_entries(d);
    if (d->sel >= d->count) d->sel = d->count > 0 ? d->count - 1 : 0;
}

static void pr_fdlg_draw(const struct PrFileDialog *d, int bx, int by,
                         int bw, int bh, int hover_row, int hover_ok,
                         int ok_x, int ok_y, int ok_w) {
    pr_draw(SAYLTER_DRAW_FILL, bx, by, bw, bh, 0x001C2026u, 0, 0);
    pr_draw(SAYLTER_DRAW_FRAME, bx, by, bw, bh, 0x00E0A030u, 0, 0);
    pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 12, 0, 0, 0x00E0A030u,
            d->title[0] ? d->title : "File", (unsigned)strlen(d->title));
    pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 50, 0, 0, 0x0080C8FFu,
            d->dir, (unsigned)strlen(d->dir));
    if (d->error[0]) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + 50, 0, 0, 0x00E06060u,
                d->error, (unsigned)strlen(d->error));
    }

    int list_y = by + 92;
    pr_draw(SAYLTER_DRAW_FRAME, bx + 16, list_y - 6, bw - 32,
            PR_FDLG_ROWS * PR_FDLG_ROW_H + 12, 0x00424A55u, 0, 0);

    int first = 0;
    if (d->sel >= PR_FDLG_ROWS) first = d->sel - PR_FDLG_ROWS + 1;
    for (int r = 0; r < PR_FDLG_ROWS; r++) {
        int idx = first + r;
        if (idx >= d->count) break;
        int ry = list_y + r * PR_FDLG_ROW_H;
        if (hover_row == idx) {
            pr_draw(SAYLTER_DRAW_FILL, bx + 20, ry - 4, bw - 40,
                    PR_FDLG_ROW_H - 2, 0x00303640u, 0, 0);
        }
        const struct SaylterDirEntry *e = &d->entries[idx];
        char label[PR_PATH_MAX];
        pr_path_copy(label, e->name, sizeof(label));
        if (pr_isdir(e)) {
            int len = pr_path_len(label);
            if (len + 1 < (int)sizeof(label)) {
                label[len] = '\\';
                label[len + 1] = '\0';
            }
        }
        uint32_t color = pr_isdir(e) ? 0x00FFD080u : 0x00FFFFFFu;
        pr_draw(SAYLTER_DRAW_TEXT, bx + 28, ry, 0, 0, color,
                label, (unsigned)strlen(label));
    }

    if (d->save_mode) {
        pr_draw(SAYLTER_DRAW_TEXT, bx + 16, by + bh - 92, 0, 0, 0x0080C8FFu,
                "name:", 5);
        pr_draw(SAYLTER_DRAW_TEXT, bx + 96, by + bh - 92, 0, 0, 0x00FFFFFFu,
                d->name, (unsigned)strlen(d->name));
    }

    pr_draw(SAYLTER_DRAW_FILL, ok_x, ok_y, ok_w, 34,
            hover_ok ? 0x00404A56u : 0x00303640u, 0, 0);
    pr_draw(SAYLTER_DRAW_FRAME, ok_x, ok_y, ok_w, 34, 0x00E0A030u, 0, 0);
    pr_draw(SAYLTER_DRAW_TEXT, ok_x + 12, ok_y + 1, 0, 0, 0x00FFFFFFu,
            "[ ENTER ]", 9);
}

static int pr_fdlg_run(struct PrFileDialog *d) {
    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (unsigned i = 0; i < sizeof(st); i++) raw[i] = 0;
    (void)sly(SYS_GUI_STATE, (long long)(uintptr_t)&st, 0, 0);

    int cw = st.width > 0 ? (int)st.width : 640;
    int ch = st.height > 0 ? (int)st.height : 400;
    int bw = 660;
    int bh = PR_FDLG_ROWS * PR_FDLG_ROW_H + 230;
    if (bw > cw - 16) bw = cw - 16;
    if (bh > ch - 16) bh = ch - 16;
    int bx = (cw - bw) / 2;
    int by = (ch - bh) / 2;
    if (bx < 8) bx = 8;
    if (by < 8) by = 8;

    int ok_w = 150;
    int ok_x = bx + bw - ok_w - 16;
    int ok_y = by + bh - 50;
    int hover_ok = 0;

    pr_fdlg_draw(d, bx, by, bw, bh, d->sel, hover_ok, ok_x, ok_y, ok_w);

    for (;;) {
        struct SaylterGuiEvent ev;
        long got = sly(SYS_GUI_EVENT, (long long)(uintptr_t)&ev, 0, 0);
        if (got < 0) {
            g_pr_quit = 1;
            return 0;
        }
        if (got == 0) {
            sly(SYS_YIELD, 0, 0, 0);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_CLOSE) {
            g_pr_quit = 1;
            return 0;
        }

        int redraw = 0;
        int action = 0;   /* 0 无 / 1 确认 / 2 取消 */

        if (ev.type == SAYLTER_GUI_EV_PAINT) {
            pr_fdlg_draw(d, bx, by, bw, bh, d->sel, hover_ok, ok_x, ok_y, ok_w);
            continue;
        }
        if (ev.type == SAYLTER_GUI_EV_KEY) {
            unsigned k = (unsigned)ev.a & 0xFFu;
            if (k == 0x1B) {
                action = 2;
            } else if (k == 0xF6) {
                if (d->count > 0) d->sel = (d->sel + d->count - 1) % d->count;
                redraw = 1;
            } else if (k == 0xF7) {
                if (d->count > 0) d->sel = (d->sel + 1) % d->count;
                redraw = 1;
            } else if (k == 0x08) {
                if (d->save_mode && d->name[0]) {
                    int len = pr_path_len(d->name);
                    d->name[len - 1] = '\0';
                    redraw = 1;
                } else {
                    pr_path_parent(d->dir);
                    d->sel = 0;
                    pr_fdlg_load(d);
                    redraw = 1;
                }
            } else if (k == '\r' || k == '\n') {
                if (d->save_mode && d->name[0]) {
                    action = 1;
                } else if (d->count > 0 && pr_isdir(&d->entries[d->sel])) {
                    char next[PR_PATH_MAX];
                    pr_path_join(next, d->dir, d->entries[d->sel].name,
                                 sizeof(next));
                    pr_path_copy(d->dir, next, sizeof(d->dir));
                    d->sel = 0;
                    pr_fdlg_load(d);
                    redraw = 1;
                } else if (d->count > 0) {
                    action = 1;
                }
            } else if (k >= 0x20 && k < 0x7Fu) {
                if (d->save_mode) {
                    int len = pr_path_len(d->name);
                    if (len + 1 < (int)sizeof(d->name)) {
                        d->name[len] = (char)k;
                        d->name[len + 1] = '\0';
                        redraw = 1;
                    }
                }
            }
        } else if (ev.type == SAYLTER_GUI_EV_MOVE) {
            int mx = ev.a;
            int my = ev.b;
            int hover_ok_now = (mx >= ok_x && mx < ok_x + ok_w &&
                                my >= ok_y && my < ok_y + 34) ? 1 : 0;
            if (hover_ok_now != hover_ok) {
                hover_ok = hover_ok_now;
                redraw = 1;
            }
            int list_y = by + 92;
            int row = (my - list_y + 4) / PR_FDLG_ROW_H;
            int first = 0;
            if (d->sel >= PR_FDLG_ROWS) first = d->sel - PR_FDLG_ROWS + 1;
            int idx = first + row;
            if (mx >= bx + 16 && mx < bx + bw - 16 && my >= list_y - 6 &&
                row >= 0 && row < PR_FDLG_ROWS && idx >= 0 && idx < d->count) {
                if (d->sel != idx) {
                    d->sel = idx;
                    redraw = 1;
                }
            }
        } else if (ev.type == SAYLTER_GUI_EV_BUTTON && ev.a == 0) {
            int mx = ev.b;
            int my = ev.c;
            if (mx >= ok_x && mx < ok_x + ok_w && my >= ok_y && my < ok_y + 34) {
                action = 1;
            } else {
                int list_y = by + 92;
                int row = (my - list_y + 4) / PR_FDLG_ROW_H;
                int first = 0;
                if (d->sel >= PR_FDLG_ROWS) first = d->sel - PR_FDLG_ROWS + 1;
                int idx = first + row;
                if (mx >= bx + 16 && mx < bx + bw - 16 && my >= list_y - 6 &&
                    row >= 0 && row < PR_FDLG_ROWS && idx >= 0 && idx < d->count) {
                    d->sel = idx;
                    if (pr_isdir(&d->entries[idx])) {
                        char next[PR_PATH_MAX];
                        pr_path_join(next, d->dir, d->entries[idx].name,
                                     sizeof(next));
                        pr_path_copy(d->dir, next, sizeof(d->dir));
                        d->sel = 0;
                        pr_fdlg_load(d);
                        redraw = 1;
                    }
                }
            }
        }

        /* 覆盖层直接重绘：模态期间应用不会收到 WM_PAINT。 */
        if (redraw) {
            pr_fdlg_draw(d, bx, by, bw, bh, d->sel, hover_ok, ok_x, ok_y, ok_w);
        }
        if (action == 2) return 0;
        if (action == 1) {
            if (d->count > 0 && pr_isdir(&d->entries[d->sel]) && !d->save_mode) {
                char next[PR_PATH_MAX];
                pr_path_join(next, d->dir, d->entries[d->sel].name, sizeof(next));
                pr_path_copy(d->dir, next, sizeof(d->dir));
                d->sel = 0;
                pr_fdlg_load(d);
                pr_fdlg_draw(d, bx, by, bw, bh, d->sel, hover_ok, ok_x, ok_y, ok_w);
                continue;
            }
            return 1;
        }
    }
}

static int pr_file_dialog(void *ofn, int save_mode) {
    if (!ofn) return 0;

    struct PrFileDialog d;
    for (unsigned i = 0; i < sizeof(d); i++) ((uint8_t *)&d)[i] = 0;
    d.save_mode = save_mode;
    d.sel = 0;

    const char *initial = pr_ofn_ptr(ofn, 80);
    const char *title = pr_ofn_ptr(ofn, 88);
    if (title && title[0]) pr_path_copy(d.title, title, sizeof(d.title));
    else pr_path_copy(d.title, save_mode ? "Save As" : "Open", sizeof(d.title));

    if (initial && initial[0]) pr_path_copy(d.dir, initial, sizeof(d.dir));
    else pr_path_copy(d.dir, "C:\\", sizeof(d.dir));
    pr_fdlg_load(&d);

    int ok = pr_fdlg_run(&d);
    if (!ok) return 0;

    char path[PR_PATH_MAX];
    if (save_mode) {
        if (!d.name[0]) return 0;
        pr_path_join(path, d.dir, d.name, sizeof(path));
    } else {
        if (d.count <= 0) return 0;
        pr_path_join(path, d.dir, d.entries[d.sel].name, sizeof(path));
    }

    char *out = pr_ofn_ptr(ofn, 48);
    unsigned cap = pr_ofn_u32(ofn, 56);
    if (!out || cap == 0) return 0;

    unsigned n = 0;
    while (path[n] && n + 1u < cap) {
        out[n] = path[n];
        n++;
    }
    out[n] = '\0';

    /* nFileOffset = 文件名在路径里的起始下标；nFileExtension = '.' 的下标。
     * 真实 comdlg32 也填这两个字段，应用常用它们做显示与后缀判断。 */
    int basename_at = 0;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '\\' || path[i] == '/') basename_at = i + 1;
    }
    int ext_at = 0;
    for (int i = basename_at; path[i]; i++) {
        if (path[i] == '.') ext_at = i;
    }
    pr_ofn_set_u16(ofn, 100, (unsigned short)basename_at);
    pr_ofn_set_u16(ofn, 102, (unsigned short)ext_at);
    return 1;
}

int GetOpenFileNameA(void *ofn) { return pr_file_dialog(ofn, 0); }
int GetSaveFileNameA(void *ofn) { return pr_file_dialog(ofn, 1); }

int GetOpenFileNameW(void *ofn) { return pr_file_dialog(ofn, 0); }
int GetSaveFileNameW(void *ofn) { return pr_file_dialog(ofn, 1); }

unsigned CommDlgExtendedError(void) { return 0; }

/* DLL 入口：加载器不会执行它，只是让链接器满意。 */
void pe_shim_start(void) {
    for (;;) sly(SYS_YIELD, 0, 0, 0);
}
