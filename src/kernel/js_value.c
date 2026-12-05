/* ============================================================
 * js_value.c - 值模型、字符串、对象、环境、运算符与异常
 * ------------------------------------------------------------
 * 这里实现 ECMAScript 的运行时核心：
 *   - UTF-16 字符串（与 ES 的 length/charCodeAt 语义一致）；
 *   - 属性表 + 原型链 + accessor；
 *   - 作用域链与 var/let/const 绑定；
 *   - ToPrimitive / ToNumber / ToString / ToObject；
 *   - 二元/一元运算符与异常对象。
 * 函数调用与语句执行在 js_exec.c。
 * ============================================================ */

#include "js_internal.h"

/* ============================================================
 * 内存：分块 bump 分配
 * ============================================================ */

struct JsMemChunk {
    struct JsMemChunk *next;
    uint32_t used;
    uint32_t cap;
};

void *js_alloc(JsRuntime *rt, uint32_t size) {
    if (!rt) return 0;
    if (size == 0) size = 1;
    size = (size + 7u) & ~7u;

    struct JsMemChunk *c = rt->chunks;
    if (!c || c->used + size > c->cap) {
        uint32_t cap = JS_ARENA_CHUNK;
        if (size + 16u > cap) cap = size + 16u;

        struct JsMemChunk *nc =
            (struct JsMemChunk *)JS_MALLOC(sizeof(*nc) + cap);
        if (!nc) return 0;
        nc->next = rt->chunks;
        nc->used = 0;
        nc->cap = cap;
        rt->chunks = nc;
        c = nc;
    }

    void *p = (uint8_t *)(c + 1) + c->used;
    c->used += size;
    return p;
}

void *js_allocz(JsRuntime *rt, uint32_t size) {
    void *p = js_alloc(rt, size);
    if (!p) return 0;
    uint8_t *d = (uint8_t *)p;
    for (uint32_t i = 0; i < size; i++) d[i] = 0;
    return p;
}

static void js_free_chunks(JsRuntime *rt) {
    struct JsMemChunk *c = rt->chunks;
    while (c) {
        struct JsMemChunk *next = c->next;
        JS_FREE(c);
        c = next;
    }
    rt->chunks = 0;
}

/* x86 的 x87 状态：内核没有初始化 FPU 时，double 运算会 #NM。 */
#ifndef JS_HOST_TEST
static void js_fpu_init(void) {
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0,%0" : "=r"(cr0));
    cr0 &= ~((uint64_t)1 << 2);      /* EM = 0 */
    cr0 &= ~((uint64_t)1 << 3);      /* TS = 0 */
    cr0 |= ((uint64_t)1 << 1);       /* MP = 1 */
    __asm__ volatile ("mov %0,%%cr0" :: "r"(cr0));

    uint64_t cr4;
    __asm__ volatile ("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= ((uint64_t)1 << 9);       /* OSFXSR */
    cr4 |= ((uint64_t)1 << 10);      /* OSXMMEXCPT */
    __asm__ volatile ("mov %0,%%cr4" :: "r"(cr4));

    __asm__ volatile ("fninit");
}
#endif

/* ============================================================
 * 字符串
 * ============================================================ */

static uint32_t str_hash_units(const uint16_t *s, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

JsString *js_string_from_utf16(JsRuntime *rt, const uint16_t *s, uint32_t len) {
    JsString *str = (JsString *)js_alloc(rt, (uint32_t)sizeof(JsString));
    if (!str) return 0;
    str->len = len;
    str->hash = 0;
    str->data = (uint16_t *)js_alloc(rt, (len + 1u) * 2u);
    if (!str->data) {
        str->data = 0;
        str->len = 0;
        return str;
    }
    for (uint32_t i = 0; i < len; i++) str->data[i] = s ? s[i] : 0;
    str->data[len] = 0;
    str->hash = str_hash_units(str->data, len);
    return str;
}

static uint32_t utf8_decode_one(const uint8_t *p, uint32_t avail,
                                uint32_t *used) {
    uint8_t c = p[0];
    if (c < 0x80u) {
        *used = 1;
        return c;
    }
    if ((c & 0xE0u) == 0xC0u && avail >= 2) {
        *used = 2;
        return ((uint32_t)(c & 0x1Fu) << 6) | (p[1] & 0x3Fu);
    }
    if ((c & 0xF0u) == 0xE0u && avail >= 3) {
        *used = 3;
        return ((uint32_t)(c & 0x0Fu) << 12) |
               ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
    }
    if ((c & 0xF8u) == 0xF0u && avail >= 4) {
        *used = 4;
        return ((uint32_t)(c & 0x07u) << 18) |
               ((uint32_t)(p[1] & 0x3Fu) << 12) |
               ((uint32_t)(p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
    }
    *used = 1;
    return 0xFFFDu;
}

JsString *js_string_new_utf8(JsRuntime *rt, const char *s, int len) {
    if (!s) len = 0;
    if (len < 0) {
        len = 0;
        while (s[len]) len++;
    }

    uint32_t units = 0;
    const uint8_t *p = (const uint8_t *)s;
    uint32_t off = 0;
    while (off < (uint32_t)len) {
        uint32_t used = 0;
        uint32_t cp = utf8_decode_one(p + off, (uint32_t)len - off, &used);
        off += used;
        units += (cp > 0xFFFFu) ? 2u : 1u;
    }

    JsString *str = (JsString *)js_alloc(rt, (uint32_t)sizeof(JsString));
    if (!str) return 0;
    str->len = units;
    str->hash = 0;
    str->data = (uint16_t *)js_alloc(rt, (units + 1u) * 2u);
    if (!str->data) {
        str->data = 0;
        str->len = 0;
        return str;
    }

    uint32_t out = 0;
    off = 0;
    while (off < (uint32_t)len) {
        uint32_t used = 0;
        uint32_t cp = utf8_decode_one(p + off, (uint32_t)len - off, &used);
        off += used;
        if (cp > 0xFFFFu) {
            cp -= 0x10000u;
            str->data[out++] = (uint16_t)(0xD800u + (cp >> 10));
            str->data[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
        } else {
            str->data[out++] = (uint16_t)cp;
        }
    }
    str->data[out] = 0;
    str->hash = str_hash_units(str->data, units);
    return str;
}

JsString *js_string_new_ascii(JsRuntime *rt, const char *s) {
    int len = 0;
    if (s) { while (s[len]) len++; }
    return js_string_new_utf8(rt, s, len);
}

JsString *js_string_concat(JsRuntime *rt, JsString *a, JsString *b) {
    if (!a) a = rt->str_empty;
    if (!b) b = rt->str_empty;
    uint32_t la = a ? a->len : 0;
    uint32_t lb = b ? b->len : 0;

    JsString *str = (JsString *)js_alloc(rt, (uint32_t)sizeof(JsString));
    if (!str) return 0;
    str->len = la + lb;
    str->hash = 0;
    str->data = (uint16_t *)js_alloc(rt, (la + lb + 1u) * 2u);
    if (!str->data) {
        str->data = 0;
        str->len = 0;
        return str;
    }
    for (uint32_t i = 0; i < la; i++) str->data[i] = a->data[i];
    for (uint32_t i = 0; i < lb; i++) str->data[la + i] = b->data[i];
    str->data[la + lb] = 0;
    str->hash = str_hash_units(str->data, str->len);
    return str;
}

int js_string_equal(JsString *a, JsString *b) {
    if (a == b) return 1;
    if (!a || !b || a->len != b->len) return 0;
    for (uint32_t i = 0; i < a->len; i++) {
        if (a->data[i] != b->data[i]) return 0;
    }
    return 1;
}

int js_string_cmp(JsString *a, JsString *b) {
    uint32_t la = a ? a->len : 0;
    uint32_t lb = b ? b->len : 0;
    uint32_t n = la < lb ? la : lb;
    for (uint32_t i = 0; i < n; i++) {
        if (a->data[i] < b->data[i]) return -1;
        if (a->data[i] > b->data[i]) return 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

static int utf8_emit(uint32_t cp, char *out) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

int js_string_to_utf8(JsString *s, char *out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = '\0';
    if (!s) return 0;

    int p = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t cp = s->data[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < s->len) {
            uint32_t lo = s->data[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                i++;
            }
        }
        if (cp >= 0xD800u && cp <= 0xDFFFu) cp = 0xFFFDu;

        char tmp[4];
        int n = utf8_emit(cp, tmp);
        if (p + n >= cap) break;
        for (int k = 0; k < n; k++) out[p++] = tmp[k];
    }
    out[p] = '\0';
    return p;
}

char *js_string_dup_utf8(JsRuntime *rt, JsString *s) {
    int cap = (int)(s ? s->len : 0) * 4 + 1;
    char *buf = (char *)js_alloc(rt, (uint32_t)cap);
    if (!buf) return 0;
    js_string_to_utf8(s, buf, cap);
    return buf;
}

/* ============================================================
 * 数值工具（无 libm）
 * ============================================================ */

static int js_is_nan_d(double d) {
    return !(d == d);
}

static int js_is_inf_d(double d) {
    return d > 1.7976931348623157e308 || d < -1.7976931348623157e308;
}

double js_floor_d(double d) {
    if (js_is_nan_d(d) || js_is_inf_d(d)) return d;
    if (d >= 9.0e18 || d <= -9.0e18) return d;
    int64_t i = (int64_t)d;
    double t = (double)i;
    if (t > d) t -= 1.0;
    return t;
}

double js_ceil_d(double d) {
    if (js_is_nan_d(d) || js_is_inf_d(d)) return d;
    if (d >= 9.0e18 || d <= -9.0e18) return d;
    int64_t i = (int64_t)d;
    double t = (double)i;
    if (t < d) t += 1.0;
    return t;
}

double js_trunc_d(double d) {
    if (js_is_nan_d(d) || js_is_inf_d(d)) return d;
    if (d >= 9.0e18 || d <= -9.0e18) return d;
    return (double)(int64_t)d;
}

double js_round_d(double d) {
    if (js_is_nan_d(d) || js_is_inf_d(d)) return d;
    return js_floor_d(d + 0.5);
}

double js_fabs_d(double d) {
    return d < 0 ? -d : d;
}

double js_fmod_d(double a, double b) {
    if (js_is_nan_d(a) || js_is_nan_d(b) || js_is_inf_d(a) || b == 0) {
        return 0.0 / 0.0;
    }
    if (js_is_inf_d(b)) return a;
    double q = js_trunc_d(a / b);
    return a - q * b;
}

/* 整数幂 + 一般幂（exp/log 实现见下） */
double js_exp_d(double x) {
    /* exp(x) = 2^k * exp(r), r ∈ [-ln2/2, ln2/2] */
    const double LN2 = 0.69314718055994530942;
    int64_t k = (int64_t)js_floor_d(x / LN2 + 0.5);
    double r = x - (double)k * LN2;

    double term = 1.0;
    double sum = 1.0;
    for (int i = 1; i < 32; i++) {
        term *= r / (double)i;
        sum += term;
        if (term < 1e-17 && term > -1e-17) break;
    }

    /* 2^k */
    double scale = 1.0;
    if (k > 0) {
        for (int64_t i = 0; i < k; i++) scale *= 2.0;
    } else {
        for (int64_t i = 0; i < -k; i++) scale *= 0.5;
    }
    return sum * scale;
}

double js_log_d(double x) {
    if (x <= 0) return 0.0 / 0.0;
    /* 把 x 规约到 [sqrt(0.5), sqrt(2))，log(x) = k*ln2 + log(m) */
    const double LN2 = 0.69314718055994530942;
    int k = 0;
    while (x >= 1.4142135623730951) { x *= 0.5; k++; }
    while (x < 0.7071067811865476) { x *= 2.0; k--; }

    double t = (x - 1.0) / (x + 1.0);
    double t2 = t * t;
    double term = t;
    double sum = 0.0;
    for (int i = 1; i < 80; i += 2) {
        sum += term / (double)i;
        term *= t2;
        if (term < 1e-18 && term > -1e-18) break;
    }
    return (double)k * LN2 + 2.0 * sum;
}

double js_pow_d(double base, double expv) {
    if (expv == 0) return 1.0;
    if (js_is_nan_d(expv)) return 0.0 / 0.0;

    /* 整数指数：快速幂，避免 log 的精度损失 */
    if (js_trunc_d(expv) == expv && js_fabs_d(expv) <= 1024.0) {
        int neg = expv < 0;
        int64_t e = (int64_t)(neg ? -expv : expv);
        double r = 1.0;
        double b = base;
        while (e > 0) {
            if (e & 1) r *= b;
            b *= b;
            e >>= 1;
        }
        return neg ? 1.0 / r : r;
    }

    if (base < 0) return 0.0 / 0.0;
    if (base == 0) {
        return expv > 0 ? 0.0 : 1.0 / 0.0;
    }

    return js_exp_d(expv * js_log_d(base));
}

double js_sqrt_d(double x) {
    if (js_is_nan_d(x) || x < 0) return 0.0 / 0.0;
    if (x == 0) return 0;
    double r = x > 1 ? x : 1.0;
    for (int i = 0; i < 80; i++) {
        double next = 0.5 * (r + x / r);
        if (js_fabs_d(next - r) < 1e-15) { r = next; break; }
        r = next;
    }
    return r;
}

/* 10 的幂查找（指数范围 -308..308） */
static const double JS_POW10[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static double js_pow10(int e) {
    if (e >= 0 && e <= 22) return JS_POW10[e];
    double r = 1.0;
    if (e > 0) {
        for (int i = 0; i < e; i++) r *= 10.0;
    } else {
        for (int i = 0; i < -e; i++) r *= 0.1;
    }
    return r;
}

void js_number_to_chars(double v, char *out, int cap) {
    if (!out || cap < 8) {
        if (out && cap > 0) out[0] = '\0';
        return;
    }

    if (js_is_nan_d(v)) {
        const char *s = "NaN";
        int i = 0;
        while (s[i]) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return;
    }
    if (js_is_inf_d(v)) {
        const char *s = v < 0 ? "-Infinity" : "Infinity";
        int i = 0;
        while (s[i]) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return;
    }
    if (v == 0) {
        out[0] = '0';
        out[1] = '\0';
        return;
    }

    int p = 0;
    if (v < 0) {
        out[p++] = '-';
        v = -v;
    }

    /* 安全范围内的整数直接按十进制输出 */
    if (v == js_floor_d(v) && v < 9.0e18) {
        int64_t iv = (int64_t)v;
        char tmp[24];
        int n = 0;
        while (iv > 0) {
            tmp[n++] = (char)('0' + (int)(iv % 10));
            iv /= 10;
        }
        while (n > 0) out[p++] = tmp[--n];
        out[p] = '\0';
        return;
    }

    /* 15 位有效数字的规约 */
    int exp = 0;
    double m = v;
    while (m >= 10.0) { m *= 0.1; exp++; }
    while (m < 1.0) { m *= 10.0; exp--; }

    int64_t digits = (int64_t)(m * 1.0e14 + 0.5);
    if (digits >= 1000000000000000LL) {
        digits /= 10;
        exp++;
    }

    char d[20];
    int nd = 0;
    if (digits == 0) {
        d[nd++] = '0';
    } else {
        while (digits > 0) {
            d[nd++] = (char)('0' + (int)(digits % 10));
            digits /= 10;
        }
    }
    /* 反转为正序并去掉尾随零 */
    char ds[20];
    for (int i = 0; i < nd; i++) ds[i] = d[nd - 1 - i];
    while (nd > 1 && ds[nd - 1] == '0') nd--;

    if (exp < -5 || exp >= 21) {
        out[p++] = ds[0];
        if (nd > 1) {
            out[p++] = '.';
            for (int i = 1; i < nd; i++) out[p++] = ds[i];
        }
        out[p++] = 'e';
        if (exp >= 0) out[p++] = '+';
        else { out[p++] = '-'; exp = -exp; }

        char tmp[8];
        int n = 0;
        if (exp == 0) tmp[n++] = '0';
        while (exp > 0) { tmp[n++] = (char)('0' + (exp % 10)); exp /= 10; }
        while (n > 0) out[p++] = tmp[--n];
        out[p] = '\0';
        return;
    }

    if (exp >= 0) {
        int int_len = exp + 1;
        int i = 0;
        for (; i < nd && i < int_len; i++) out[p++] = ds[i];
        for (; i < int_len; i++) out[p++] = '0';
        if (i < nd) {
            out[p++] = '.';
            for (; i < nd; i++) out[p++] = ds[i];
        }
    } else {
        out[p++] = '0';
        out[p++] = '.';
        for (int i = 0; i < -exp - 1; i++) out[p++] = '0';
        for (int i = 0; i < nd; i++) out[p++] = ds[i];
    }
    out[p] = '\0';
}

/* ============================================================
 * 数字解析
 * ============================================================ */

static int is_space16(uint16_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\v' || c == '\f' || c == 0xA0u || c == 0xFEFFu;
}

static int digit_value16(uint16_t c, int radix) {
    int v;
    if (c >= '0' && c <= '9') v = (int)(c - '0');
    else if (c >= 'a' && c <= 'z') v = (int)(c - 'a') + 10;
    else if (c >= 'A' && c <= 'Z') v = (int)(c - 'A') + 10;
    else return -1;
    return v < radix ? v : -1;
}

double js_parse_float_prefix(const uint16_t *s, uint32_t len,
                             uint32_t *used, int *ok) {
    uint32_t i = 0;
    int neg = 0;
    if (used) *used = 0;
    if (ok) *ok = 0;

    while (i < len && is_space16(s[i])) i++;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        i++;
    }

    /* Infinity */
    {
        static const char *inf = "Infinity";
        uint32_t k = 0;
        while (i + k < len && inf[k] && s[i + k] == (uint16_t)inf[k]) k++;
        if (inf[k] == '\0') {
            if (used) *used = i + k;
            if (ok) *ok = 1;
            return neg ? -1.0 / 0.0 : 1.0 / 0.0;
        }
    }

    double value = 0.0;
    int any = 0;

    while (i < len && s[i] >= '0' && s[i] <= '9') {
        value = value * 10.0 + (double)(s[i] - '0');
        i++;
        any = 1;
    }

    if (i < len && s[i] == '.') {
        i++;
        double scale = 0.1;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            value += (double)(s[i] - '0') * scale;
            scale *= 0.1;
            i++;
            any = 1;
        }
    }

    if (!any) {
        if (used) *used = i;
        return 0.0 / 0.0;
    }

    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        uint32_t save = i;
        i++;
        int eneg = 0;
        if (i < len && (s[i] == '+' || s[i] == '-')) {
            eneg = (s[i] == '-');
            i++;
        }
        int anye = 0;
        int ev = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            if (ev < 10000) ev = ev * 10 + (int)(s[i] - '0');
            i++;
            anye = 1;
        }
        if (!anye) {
            i = save;
        } else {
            if (eneg) ev = -ev;
            if (ev > 400) ev = 400;
            if (ev < -400) ev = -400;
            value *= js_pow10(ev);
        }
    }

    if (used) *used = i;
    if (ok) *ok = 1;
    return neg ? -value : value;
}

double js_parse_int_prefix(const uint16_t *s, uint32_t len, int radix,
                           uint32_t *used, int *ok) {
    uint32_t i = 0;
    int neg = 0;
    if (used) *used = 0;
    if (ok) *ok = 0;

    while (i < len && is_space16(s[i])) i++;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        i++;
    }

    if (radix == 0) {
        radix = 10;
        if (i + 1 < len && s[i] == '0') {
            uint16_t c = s[i + 1];
            if (c == 'x' || c == 'X') { radix = 16; i += 2; }
            else if (c == 'b' || c == 'B') { radix = 2; i += 2; }
            else if (c == 'o' || c == 'O') { radix = 8; i += 2; }
        }
    } else if (radix == 16) {
        if (i + 1 < len && s[i] == '0' &&
            (s[i + 1] == 'x' || s[i + 1] == 'X')) {
            i += 2;
        }
    }

    double value = 0.0;
    int any = 0;
    while (i < len) {
        int d = digit_value16(s[i], radix);
        if (d < 0) break;
        value = value * (double)radix + (double)d;
        i++;
        any = 1;
    }

    if (!any) {
        if (used) *used = i;
        return 0.0 / 0.0;
    }

    if (used) *used = i;
    if (ok) *ok = 1;
    return neg ? -value : value;
}

int js_string_to_number(JsString *s, double *out) {
    if (!s || s->len == 0) {
        if (out) *out = 0;
        return 1;
    }

    uint32_t i = 0;
    while (i < s->len && is_space16(s->data[i])) i++;
    uint32_t end = s->len;
    while (end > i && is_space16(s->data[end - 1])) end--;
    if (i == end) {
        if (out) *out = 0;
        return 1;
    }

    uint32_t used = 0;
    int ok = 0;

    if (s->data[i] == '0' && i + 2 < end &&
        (s->data[i + 1] == 'x' || s->data[i + 1] == 'X' ||
         s->data[i + 1] == 'b' || s->data[i + 1] == 'B' ||
         s->data[i + 1] == 'o' || s->data[i + 1] == 'O')) {
        double v = js_parse_int_prefix(s->data + i, end - i, 0, &used, &ok);
        if (ok && i + used == end) {
            if (out) *out = v;
            return 1;
        }
        return 0;
    }

    double v = js_parse_float_prefix(s->data + i, end - i, &used, &ok);
    if (ok && i + used == end) {
        if (out) *out = v;
        return 1;
    }
    return 0;
}

/* ============================================================
 * 类型转换
 * ============================================================ */

int js_to_boolean(JsValue v) {
    switch (v.type) {
    case JS_UNDEF: return 0;
    case JS_NULL:  return 0;
    case JS_BOOL:  return v.u.b != 0;
    case JS_NUM:   return !(v.u.n == 0 || js_is_nan_d(v.u.n));
    case JS_STR:   return v.u.s && v.u.s->len != 0;
    case JS_OBJ:   return 1;
    }
    return 0;
}

double js_to_number(JsValue v) {
    switch (v.type) {
    case JS_UNDEF: return 0.0 / 0.0;
    case JS_NULL:  return 0.0;
    case JS_BOOL:  return v.u.b ? 1.0 : 0.0;
    case JS_NUM:   return v.u.n;
    case JS_STR: {
        double d = 0;
        if (js_string_to_number(v.u.s, &d)) return d;
        return 0.0 / 0.0;
    }
    case JS_OBJ: return 0.0 / 0.0;
    }
    return 0.0 / 0.0;
}

JsValue js_to_primitive(JsRuntime *rt, JsValue v, int hint) {
    if (v.type != JS_OBJ) return v;
    if (!v.u.o) return js_undefined();

    JsString *first = (hint == 2) ? rt->str_toString : rt->str_valueOf;
    JsString *second = (hint == 2) ? rt->str_valueOf : rt->str_toString;

    for (int pass = 0; pass < 2; pass++) {
        JsString *name = pass == 0 ? first : second;
        JsValue fn = js_obj_get(rt, v.u.o, name);
        if (js_is_callable(fn)) {
            JsValue r = js_call(rt, fn, v, 0, 0);
            if (rt->has_exception) return js_undefined();
            if (r.type != JS_OBJ) return r;
        }
    }

    js_throw_type(rt, "Cannot convert object to primitive value");
    return js_undefined();
}

JsString *js_to_string(JsRuntime *rt, JsValue v) {
    char buf[64];

    switch (v.type) {
    case JS_UNDEF: return js_string_new_ascii(rt, "undefined");
    case JS_NULL:  return js_string_new_ascii(rt, "null");
    case JS_BOOL:  return js_string_new_ascii(rt, v.u.b ? "true" : "false");
    case JS_STR:   return v.u.s ? v.u.s : rt->str_empty;
    case JS_NUM:
        js_number_to_chars(v.u.n, buf, (int)sizeof(buf));
        return js_string_new_ascii(rt, buf);
    case JS_OBJ: {
        JsValue p = js_to_primitive(rt, v, 2);
        if (rt->has_exception) return rt->str_empty;
        if (p.type == JS_OBJ) {
            js_throw_type(rt, "Cannot convert object to string");
            return rt->str_empty;
        }
        return js_to_string(rt, p);
    }
    }
    return rt->str_empty;
}

JsObject *js_to_object(JsRuntime *rt, JsValue v) {
    if (v.type == JS_OBJ) return v.u.o;
    if (v.type == JS_UNDEF || v.type == JS_NULL) {
        js_throw_type(rt, "Cannot convert undefined or null to object");
        return 0;
    }

    JsObject *o = js_object_new(rt, 0);
    if (!o) return 0;
    o->kind = JS_OBJ_BOXED;
    o->primitive = v;

    if (v.type == JS_STR) o->proto = rt->string_proto;
    else if (v.type == JS_NUM) o->proto = rt->number_proto;
    else o->proto = rt->boolean_proto;

    return o;
}

JsValue js_to_property_key(JsRuntime *rt, JsValue v) {
    if (v.type == JS_STR) return v;
    JsString *s = js_to_string(rt, v);
    return js_string_val(s);
}

int js_same_value(JsValue a, JsValue b) {
    if (a.type != b.type) return 0;
    switch (a.type) {
    case JS_UNDEF:
    case JS_NULL: return 1;
    case JS_BOOL: return a.u.b == b.u.b;
    case JS_NUM: {
        double x = a.u.n, y = b.u.n;
        if (js_is_nan_d(x) && js_is_nan_d(y)) return 1;
        if (x == 0 && y == 0) {
            return (1.0 / x < 0) == (1.0 / y < 0);
        }
        return x == y;
    }
    case JS_STR: return js_string_equal(a.u.s, b.u.s);
    case JS_OBJ: return a.u.o == b.u.o;
    }
    return 0;
}

int js_strict_equal(JsValue a, JsValue b) {
    if (a.type != b.type) return 0;
    switch (a.type) {
    case JS_UNDEF:
    case JS_NULL: return 1;
    case JS_BOOL: return a.u.b == b.u.b;
    case JS_NUM: return a.u.n == b.u.n;   /* NaN != NaN */
    case JS_STR: return js_string_equal(a.u.s, b.u.s);
    case JS_OBJ: return a.u.o == b.u.o;
    }
    return 0;
}

int js_loose_equal(JsRuntime *rt, JsValue a, JsValue b) {
    if (a.type == b.type) return js_strict_equal(a, b);

    if ((a.type == JS_NULL && b.type == JS_UNDEF) ||
        (a.type == JS_UNDEF && b.type == JS_NULL)) {
        return 1;
    }

    if (a.type == JS_NUM && b.type == JS_STR) {
        return a.u.n == js_to_number(b);
    }
    if (a.type == JS_STR && b.type == JS_NUM) {
        return js_to_number(a) == b.u.n;
    }
    if (a.type == JS_BOOL) {
        return js_loose_equal(rt, js_number(a.u.b ? 1 : 0), b);
    }
    if (b.type == JS_BOOL) {
        return js_loose_equal(rt, a, js_number(b.u.b ? 1 : 0));
    }
    if (a.type == JS_OBJ && b.type != JS_OBJ) {
        return js_loose_equal(rt, js_to_primitive(rt, a, 0), b);
    }
    if (b.type == JS_OBJ && a.type != JS_OBJ) {
        return js_loose_equal(rt, a, js_to_primitive(rt, b, 0));
    }
    return 0;
}

int js_is_callable(JsValue v) {
    return v.type == JS_OBJ && v.u.o && v.u.o->kind == JS_OBJ_FUNCTION;
}

/* ============================================================
 * 对象
 * ============================================================ */

JsObject *js_object_new(JsRuntime *rt, JsObject *proto) {
    JsObject *o = (JsObject *)js_allocz(rt, (uint32_t)sizeof(JsObject));
    if (!o) return 0;
    o->proto = proto;
    o->kind = JS_OBJ_PLAIN;
    o->extensible = 1;
    return o;
}

JsObject *js_array_new(JsRuntime *rt, JsObject *proto, uint32_t cap) {
    JsObject *o = js_object_new(rt, proto);
    if (!o) return 0;
    o->kind = JS_OBJ_ARRAY;
    if (cap > 0) {
        o->elems = (JsValue *)js_allocz(rt, cap * (uint32_t)sizeof(JsValue));
        o->elems_cap = o->elems ? cap : 0;
    }
    return o;
}

static JsObject *js_function_alloc(JsRuntime *rt, const char *name,
                                   JsNativeFn native) {
    JsObject *o = js_object_new(rt, rt->function_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_FUNCTION;

    JsFunction *fn = (JsFunction *)js_allocz(rt, (uint32_t)sizeof(JsFunction));
    if (!fn) return 0;
    fn->native = native;
    fn->name = name ? js_string_new_ascii(rt, name) : rt->str_empty;
    o->fn = fn;

    if (name && name[0]) {
        js_obj_define(rt, o, rt->str_name, js_string_val(fn->name),
                      JS_PROP_CONFIGURABLE);
    }
    return o;
}

JsObject *js_native_function_new(JsRuntime *rt, const char *name,
                                 JsNativeFn fn, int is_constructor) {
    JsObject *o = js_function_alloc(rt, name, fn);
    if (!o) return 0;
    o->fn->is_class_ctor = is_constructor ? 1 : 0;

    /* 构造器带一个空的 prototype 对象 */
    if (is_constructor) {
        JsObject *proto = js_object_new(rt, rt->object_proto);
        if (proto) {
            js_obj_define(rt, proto, rt->str_constructor, js_object_val(o),
                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
            js_obj_define(rt, o, rt->str_prototype, js_object_val(proto),
                          JS_PROP_WRITABLE);
        }
    }
    return o;
}

JsObject *js_function_new(JsRuntime *rt, JsNode *body, JsEnv *env,
                          JsNode **params, int param_count,
                          int is_arrow, int is_expr_body, JsString *name) {
    JsObject *o = js_function_alloc(rt, 0, 0);
    if (!o) return 0;

    JsFunction *fn = o->fn;
    fn->body = body;
    fn->env = env;
    fn->is_arrow = is_arrow;
    fn->is_expr_body = is_expr_body;
    fn->name = name ? name : rt->str_empty;

    if (param_count > 0) {
        fn->params = (JsNode **)js_allocz(rt, (uint32_t)param_count *
                                              (uint32_t)sizeof(JsNode *));
        if (fn->params) {
            for (int i = 0; i < param_count; i++) fn->params[i] = params[i];
            fn->param_count = param_count;
        }
    }

    if (name && name->len) {
        js_obj_define(rt, o, rt->str_name, js_string_val(name),
                      JS_PROP_CONFIGURABLE);
    }

    JsObject *proto = js_object_new(rt, rt->object_proto);
    if (proto) {
        js_obj_define(rt, proto, rt->str_constructor, js_object_val(o),
                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        js_obj_define(rt, o, rt->str_prototype, js_object_val(proto),
                      JS_PROP_WRITABLE);
    }

    return o;
}

JsObject *js_error_new(JsRuntime *rt, int kind, const char *message) {
    JsObject *proto = rt->error_proto;
    if (kind >= 0 && kind < 7 && rt->error_ctors[kind]) {
        JsValue pv = js_obj_get(rt, rt->error_ctors[kind], rt->str_prototype);
        if (pv.type == JS_OBJ && pv.u.o) proto = pv.u.o;
    }

    JsObject *o = js_object_new(rt, proto);
    if (!o) return 0;
    o->kind = JS_OBJ_ERROR;

    JsString *msg = js_string_new_ascii(rt, message ? message : "");
    js_obj_define(rt, o, rt->str_message, js_string_val(msg),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    return o;
}

JsProp *js_obj_find_own(JsObject *obj, JsString *key) {
    if (!obj || !key) return 0;
    for (uint32_t i = 0; i < obj->nprops; i++) {
        if (js_string_equal(obj->props[i].key, key)) return &obj->props[i];
    }
    return 0;
}

JsProp *js_obj_find(JsRuntime *rt, JsObject *obj, JsString *key,
                    JsObject **holder_out) {
    JsObject *cur = obj;
    while (cur) {
        JsProp *p = js_obj_find_own(cur, key);
        if (p) {
            if (holder_out) *holder_out = cur;
            return p;
        }
        cur = cur->proto;
    }
    (void)rt;
    if (holder_out) *holder_out = 0;
    return 0;
}

static void js_obj_grow_props(JsRuntime *rt, JsObject *obj) {
    uint32_t cap = obj->props_cap ? obj->props_cap * 2u : 8u;
    JsProp *np = (JsProp *)js_allocz(rt, cap * (uint32_t)sizeof(JsProp));
    if (!np) return;
    for (uint32_t i = 0; i < obj->nprops; i++) np[i] = obj->props[i];
    obj->props = np;
    obj->props_cap = cap;
}

/* 数组索引：'0' 或 [1-9][0-9]*，且 < 2^32-1 */
static int js_string_index(JsString *key, uint32_t *out) {
    if (!key || key->len == 0 || key->len > 10) return 0;
    if (key->data[0] == '0') {
        if (key->len != 1) return 0;
        *out = 0;
        return 1;
    }
    double v = 0;
    for (uint32_t i = 0; i < key->len; i++) {
        if (key->data[i] < '0' || key->data[i] > '9') return 0;
        v = v * 10.0 + (double)(key->data[i] - '0');
    }
    if (v >= 4294967295.0) return 0;
    *out = (uint32_t)v;
    return 1;
}

void js_array_ensure(JsRuntime *rt, JsObject *arr, uint32_t cap) {
    if (cap <= arr->elems_cap) return;
    uint32_t nc = arr->elems_cap ? arr->elems_cap : 8u;
    while (nc < cap) nc *= 2u;
    JsValue *np = (JsValue *)js_allocz(rt, nc * (uint32_t)sizeof(JsValue));
    if (!np) return;
    for (uint32_t i = 0; i < arr->length; i++) np[i] = arr->elems[i];
    arr->elems = np;
    arr->elems_cap = nc;
}

void js_obj_define(JsRuntime *rt, JsObject *obj, JsString *key,
                   JsValue value, uint8_t flags) {
    if (!obj || !key) return;

    if (obj->kind == JS_OBJ_ARRAY) {
        if (key == rt->str_length || js_string_equal(key, rt->str_length)) {
            js_array_set_length(rt, obj, (uint32_t)js_to_number(value));
            return;
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx)) {
            js_array_ensure(rt, obj, idx + 1u);
            if (idx < obj->elems_cap) obj->elems[idx] = value;
            if (idx >= obj->length) obj->length = idx + 1u;
            return;
        }
    }

    JsProp *p = js_obj_find_own(obj, key);
    if (!p) {
        if (obj->nprops >= obj->props_cap) js_obj_grow_props(rt, obj);
        if (obj->nprops >= obj->props_cap) return;
        p = &obj->props[obj->nprops++];
        p->key = key;
        p->getter = js_undefined();
        p->setter = js_undefined();
        p->accessor = 0;
    }

    p->value = value;
    p->writable = (flags & JS_PROP_WRITABLE) ? 1 : 0;
    p->enumerable = (flags & JS_PROP_ENUMERABLE) ? 1 : 0;
    p->configurable = (flags & JS_PROP_CONFIGURABLE) ? 1 : 0;
    p->accessor = 0;
}

void js_obj_define_accessor(JsRuntime *rt, JsObject *obj, JsString *key,
                            JsValue getter, JsValue setter, uint8_t flags) {
    if (!obj || !key) return;

    JsProp *p = js_obj_find_own(obj, key);
    if (!p) {
        if (obj->nprops >= obj->props_cap) js_obj_grow_props(rt, obj);
        if (obj->nprops >= obj->props_cap) return;
        p = &obj->props[obj->nprops++];
        p->key = key;
    }

    p->value = js_undefined();
    p->getter = getter;
    p->setter = setter;
    p->accessor = 1;
    p->writable = 0;
    p->enumerable = (flags & JS_PROP_ENUMERABLE) ? 1 : 0;
    p->configurable = (flags & JS_PROP_CONFIGURABLE) ? 1 : 0;
}

JsValue js_obj_get(JsRuntime *rt, JsObject *obj, JsString *key) {
    if (!obj || !key) return js_undefined();

    if (obj->kind == JS_OBJ_ARRAY) {
        if (js_string_equal(key, rt->str_length)) {
            return js_number((double)obj->length);
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx)) {
            if (idx < obj->length) return js_array_get(rt, obj, idx);
            return js_undefined();
        }
    }

    if (obj->kind == JS_OBJ_BOXED && obj->primitive.type == JS_STR) {
        JsString *s = obj->primitive.u.s;
        if (js_string_equal(key, rt->str_length)) {
            return js_number((double)(s ? s->len : 0));
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx)) {
            if (s && idx < s->len) {
                return js_string_val(
                    js_string_from_utf16(rt, s->data + idx, 1));
            }
            return js_undefined();
        }
    }

    JsProp *p = js_obj_find_own(obj, key);
    if (p) {
        if (p->accessor) {
            if (!js_is_callable(p->getter)) return js_undefined();
            return js_call(rt, p->getter, js_object_val(obj), 0, 0);
        }
        return p->value;
    }

    if (obj->get_hook) {
        int handled = 0;
        JsValue v = obj->get_hook(rt, obj, key, &handled);
        if (handled) return v;
    }

    if (obj->proto) return js_obj_get(rt, obj->proto, key);
    return js_undefined();
}

int js_obj_set(JsRuntime *rt, JsObject *obj, JsString *key, JsValue v) {
    if (!obj || !key) return 0;

    if (obj->kind == JS_OBJ_ARRAY) {
        if (js_string_equal(key, rt->str_length)) {
            js_array_set_length(rt, obj, (uint32_t)js_to_number(v));
            return 1;
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx)) {
            js_array_ensure(rt, obj, idx + 1u);
            if (idx < obj->elems_cap) obj->elems[idx] = v;
            if (idx >= obj->length) obj->length = idx + 1u;
            return 1;
        }
    }

    if (obj->kind == JS_OBJ_BOXED && obj->primitive.type == JS_STR) {
        JsString *s = obj->primitive.u.s;
        if (js_string_equal(key, rt->str_length)) return 0;
        uint32_t idx = 0;
        if (js_string_index(key, &idx) && s && idx < s->len) return 0;
    }

    JsProp *p = js_obj_find_own(obj, key);
    if (p) {
        if (p->accessor) {
            if (!js_is_callable(p->setter)) return 0;
            js_call(rt, p->setter, js_object_val(obj), 1, &v);
            return !rt->has_exception;
        }
        if (!p->writable) return 0;
        p->value = v;
        return 1;
    }

    if (obj->set_hook) {
        if (obj->set_hook(rt, obj, key, v)) return 1;
    }

    /* 原型上的 accessor */
    JsObject *holder = 0;
    JsProp *ip = js_obj_find(rt, obj->proto, key, &holder);
    if (ip && ip->accessor) {
        if (!js_is_callable(ip->setter)) return 0;
        js_call(rt, ip->setter, js_object_val(obj), 1, &v);
        return !rt->has_exception;
    }

    if (!obj->extensible) return 0;

    js_obj_define(rt, obj, key, v,
                  JS_PROP_WRITABLE | JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    return 1;
}

int js_obj_delete(JsRuntime *rt, JsObject *obj, JsString *key) {
    if (!obj || !key) return 1;

    if (obj->kind == JS_OBJ_ARRAY) {
        uint32_t idx = 0;
        if (js_string_index(key, &idx)) {
            if (idx < obj->elems_cap) obj->elems[idx] = js_undefined();
            return 1;
        }
    }

    for (uint32_t i = 0; i < obj->nprops; i++) {
        if (js_string_equal(obj->props[i].key, key)) {
            if (!obj->props[i].configurable) return 0;
            for (uint32_t j = i + 1; j < obj->nprops; j++) {
                obj->props[j - 1] = obj->props[j];
            }
            obj->nprops--;
            return 1;
        }
    }
    (void)rt;
    return 1;
}

int js_obj_has(JsRuntime *rt, JsObject *obj, JsString *key) {
    if (obj && key && obj->kind == JS_OBJ_BOXED &&
        obj->primitive.type == JS_STR) {
        JsString *s = obj->primitive.u.s;
        if (js_string_equal(key, rt->str_length)) return 1;
        uint32_t idx = 0;
        if (js_string_index(key, &idx) && s && idx < s->len) return 1;
    }
    return js_obj_find(rt, obj, key, 0) != 0;
}

int js_obj_get_own(JsRuntime *rt, JsObject *obj, JsString *key, JsValue *out) {
    if (!obj || !key) return 0;

    if (obj->kind == JS_OBJ_ARRAY) {
        if (js_string_equal(key, rt->str_length)) {
            if (out) *out = js_number((double)obj->length);
            return 1;
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx) && idx < obj->length) {
            if (out) *out = js_array_get(rt, obj, idx);
            return 1;
        }
    }

    if (obj->kind == JS_OBJ_BOXED && obj->primitive.type == JS_STR) {
        JsString *s = obj->primitive.u.s;
        if (js_string_equal(key, rt->str_length)) {
            if (out) *out = js_number((double)(s ? s->len : 0));
            return 1;
        }
        uint32_t idx = 0;
        if (js_string_index(key, &idx) && s && idx < s->len) {
            if (out) {
                *out = js_string_val(
                    js_string_from_utf16(rt, s->data + idx, 1));
            }
            return 1;
        }
    }

    JsProp *p = js_obj_find_own(obj, key);
    if (p) {
        if (p->accessor) {
            if (!js_is_callable(p->getter)) {
                if (out) *out = js_undefined();
                return 1;
            }
            if (out) *out = js_call(rt, p->getter, js_object_val(obj), 0, 0);
            return 1;
        }
        if (out) *out = p->value;
        return 1;
    }
    return 0;
}

int js_obj_define_property(JsRuntime *rt, JsObject *obj, JsString *key,
                           JsValue desc) {
    if (!obj || desc.type != JS_OBJ) {
        js_throw_type(rt, "Property description must be an object");
        return 0;
    }

    JsObject *d = desc.u.o;
    JsValue gv = js_obj_get(rt, d, rt->str_get);
    JsValue sv = js_obj_get(rt, d, rt->str_set);
    int has_get = js_obj_has(rt, d, rt->str_get) && gv.type != JS_UNDEF;
    int has_set = js_obj_has(rt, d, rt->str_set) && sv.type != JS_UNDEF;

    if (has_get || has_set || js_obj_has(rt, d, rt->str_get) ||
        js_obj_has(rt, d, rt->str_set)) {
        js_obj_define_accessor(rt, obj, key,
                               has_get ? gv : js_undefined(),
                               has_set ? sv : js_undefined(),
                               JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        return 1;
    }

    JsValue val = js_obj_get(rt, d, rt->str_value);
    uint8_t flags = 0;
    if (js_to_boolean(js_obj_get(rt, d, rt->str_writable))) {
        flags |= JS_PROP_WRITABLE;
    }
    if (js_to_boolean(js_obj_get(rt, d, rt->str_enumerable))) {
        flags |= JS_PROP_ENUMERABLE;
    }
    if (js_to_boolean(js_obj_get(rt, d, rt->str_configurable))) {
        flags |= JS_PROP_CONFIGURABLE;
    }

    js_obj_define(rt, obj, key, val, flags);
    return 1;
}

void js_array_push(JsRuntime *rt, JsObject *arr, JsValue v) {
    if (!arr) return;
    js_array_ensure(rt, arr, arr->length + 1u);
    if (arr->length < arr->elems_cap) {
        arr->elems[arr->length] = v;
    }
    arr->length++;
}

void js_array_set_length(JsRuntime *rt, JsObject *arr, uint32_t len) {
    (void)rt;
    if (!arr) return;
    if (len > arr->elems_cap) {
        /* 通过 ensure 扩容 */
        js_array_ensure(rt, arr, len);
    }
    if (len > arr->length && arr->elems_cap >= len) {
        for (uint32_t i = arr->length; i < len; i++) {
            arr->elems[i] = js_undefined();
        }
    }
    arr->length = len;
}

JsValue js_array_get(JsRuntime *rt, JsObject *arr, uint32_t index) {
    (void)rt;
    if (!arr || index >= arr->length) return js_undefined();
    if (index < arr->elems_cap) return arr->elems[index];
    return js_undefined();
}

/* ============================================================
 * 环境
 * ============================================================ */

JsEnv *js_env_new(JsRuntime *rt, JsEnv *parent, int is_function) {
    JsEnv *env = (JsEnv *)js_allocz(rt, (uint32_t)sizeof(JsEnv));
    if (!env) return 0;
    env->parent = parent;
    env->global = parent ? parent->global : 0;
    env->is_function = is_function ? 1 : 0;
    return env;
}

JsEnv *js_global_env_new(JsRuntime *rt, JsObject *global) {
    JsEnv *env = (JsEnv *)js_allocz(rt, (uint32_t)sizeof(JsEnv));
    if (!env) return 0;
    env->global = global;
    env->is_function = 1;
    env->is_global = 1;
    return env;
}

static JsBinding *js_env_find_local(JsEnv *env, JsString *name) {
    if (!env) return 0;
    for (int i = 0; i < env->nvars; i++) {
        if (js_string_equal(env->vars[i].name, name)) return &env->vars[i];
    }
    return 0;
}

int js_env_has_local(JsEnv *env, JsString *name) {
    return js_env_find_local(env, name) != 0;
}

static void js_env_add_binding(JsRuntime *rt, JsEnv *env, JsString *name,
                               JsValue init, int initialized, int mutable_,
                               int deletable) {
    if (env->nvars >= env->vars_cap) {
        int cap = env->vars_cap ? env->vars_cap * 2 : 8;
        JsBinding *nv = (JsBinding *)js_allocz(
            rt, (uint32_t)cap * (uint32_t)sizeof(JsBinding));
        if (!nv) return;
        for (int i = 0; i < env->nvars; i++) nv[i] = env->vars[i];
        env->vars = nv;
        env->vars_cap = cap;
    }

    JsBinding *b = &env->vars[env->nvars++];
    b->name = name;
    b->value = init;
    b->initialized = initialized ? 1 : 0;
    b->mutable_ = mutable_ ? 1 : 0;
    b->deletable = deletable ? 1 : 0;
}

int js_env_declare(JsRuntime *rt, JsEnv *env, JsString *name,
                   JsValue init, int initialized, int mutable_,
                   int is_global) {
    if (!env || !name) return 0;

    if (env->is_global || is_global) {
        JsObject *g = env->global ? env->global : rt->global;
        if (!js_obj_has(rt, g, name)) {
            js_obj_define(rt, g, name, init,
                          JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
        } else if (initialized) {
            js_obj_set(rt, g, name, init);
        }
        return 1;
    }

    JsBinding *b = js_env_find_local(env, name);
    if (b) {
        if (!b->initialized && initialized) {
            b->value = init;
            b->initialized = 1;
            return 1;
        }
        if (initialized) {
            js_throw_syntax(rt, "Identifier has already been declared");
            return 0;
        }
        return 1;
    }

    js_env_add_binding(rt, env, name, init, initialized, mutable_, 0);
    return 1;
}

int js_env_get(JsRuntime *rt, JsEnv *env, JsString *name, JsValue *out) {
    JsEnv *cur = env;
    while (cur) {
        if (cur->is_global) {
            JsValue v;
            if (js_obj_get_own(rt, cur->global, name, &v)) {
                if (out) *out = v;
                return 1;
            }
        } else {
            JsBinding *b = js_env_find_local(cur, name);
            if (b) {
                if (!b->initialized) {
                    js_throw_reference(rt, "Cannot access before initialization");
                    return -1;
                }
                if (out) *out = b->value;
                return 1;
            }
        }
        cur = cur->parent;
    }
    return 0;
}

int js_env_set(JsRuntime *rt, JsEnv *env, JsString *name, JsValue v,
               int strict) {
    JsEnv *cur = env;
    while (cur) {
        if (cur->is_global) {
            if (js_obj_has(rt, cur->global, name)) {
                if (!js_obj_set(rt, cur->global, name, v)) {
                    if (strict) {
                        js_throw_type(rt, "Cannot assign to read only property");
                        return 0;
                    }
                }
                return 1;
            }
        } else {
            JsBinding *b = js_env_find_local(cur, name);
            if (b) {
                if (!b->initialized) {
                    js_throw_reference(rt, "Cannot access before initialization");
                    return 0;
                }
                if (!b->mutable_) {
                    if (strict) {
                        js_throw_type(rt, "Assignment to constant variable");
                        return 0;
                    }
                    return 1;
                }
                b->value = v;
                return 1;
            }
        }
        cur = cur->parent;
    }

    if (strict) {
        js_throw_reference(rt, "Assignment to undeclared variable");
        return 0;
    }

    /* 非严格模式：隐式全局 */
    js_obj_define(rt, rt->global, name, v,
                  JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
    return 1;
}

/* ============================================================
 * 异常
 * ============================================================ */

void js_set_error_text(JsRuntime *rt, const char *text) {
    int i = 0;
    if (!rt) return;
    while (text && text[i] && i < (int)sizeof(rt->error) - 1) {
        rt->error[i] = text[i];
        i++;
    }
    rt->error[i] = '\0';
}

void js_throw(JsRuntime *rt, JsValue v) {
    rt->exception = v;
    rt->has_exception = 1;
}

void js_throw_error(JsRuntime *rt, int kind, const char *message) {
    JsObject *e = js_error_new(rt, kind, message);
    js_throw(rt, js_object_val(e));
    js_set_error_text(rt, message);
}

void js_throw_type(JsRuntime *rt, const char *message) {
    js_throw_error(rt, 1, message);
}

void js_throw_reference(JsRuntime *rt, const char *message) {
    js_throw_error(rt, 2, message);
}

void js_throw_syntax(JsRuntime *rt, const char *message) {
    js_throw_error(rt, 3, message);
}

void js_throw_range(JsRuntime *rt, const char *message) {
    js_throw_error(rt, 4, message);
}

void js_throw_uri(JsRuntime *rt, const char *message) {
    js_throw_error(rt, 6, message);
}

int js_has_exception(JsRuntime *rt) {
    return rt && rt->has_exception;
}

JsValue js_take_exception(JsRuntime *rt) {
    JsValue v = rt->exception;
    rt->exception = js_undefined();
    rt->has_exception = 0;
    return v;
}

/* ============================================================
 * 运算符
 * ============================================================ */

static int32_t js_to_int32(double d) {
    if (js_is_nan_d(d) || js_is_inf_d(d)) return 0;
    double t = js_trunc_d(d);
    double m = js_fmod_d(t, 4294967296.0);
    if (m < 0) m += 4294967296.0;
    return (int32_t)(uint32_t)m;
}

static uint32_t js_to_uint32(double d) {
    return (uint32_t)js_to_int32(d);
}

static int js_number_cmp(double a, double b) {
    if (a < b) return -1;
    if (a > b) return 1;
    if (a == b) return 0;
    return 2;   /* NaN */
}

JsValue js_op_binary(JsRuntime *rt, int op, JsValue a, JsValue b) {
    switch (op) {
    case TK_PLUS: {
        JsValue pa = js_to_primitive(rt, a, 0);
        if (rt->has_exception) return js_undefined();
        JsValue pb = js_to_primitive(rt, b, 0);
        if (rt->has_exception) return js_undefined();

        if (pa.type == JS_STR || pb.type == JS_STR) {
            JsString *sa = js_to_string(rt, pa);
            JsString *sb = js_to_string(rt, pb);
            if (rt->has_exception) return js_undefined();
            return js_string_val(js_string_concat(rt, sa, sb));
        }
        return js_number(js_to_number(pa) + js_to_number(pb));
    }

    case TK_MINUS:
        return js_number(js_to_number(a) - js_to_number(b));
    case TK_STAR:
        return js_number(js_to_number(a) * js_to_number(b));
    case TK_SLASH: {
        double x = js_to_number(a), y = js_to_number(b);
        return js_number(x / y);
    }
    case TK_PERCENT:
        return js_number(js_fmod_d(js_to_number(a), js_to_number(b)));
    case TK_POW:
        return js_number(js_pow_d(js_to_number(a), js_to_number(b)));

    case TK_LT:
    case TK_GT:
    case TK_LE:
    case TK_GE: {
        JsValue pa = js_to_primitive(rt, a, 0);
        JsValue pb = js_to_primitive(rt, b, 0);
        if (rt->has_exception) return js_undefined();

        int c;
        if (pa.type == JS_STR && pb.type == JS_STR) {
            c = js_string_cmp(pa.u.s, pb.u.s);
        } else {
            c = js_number_cmp(js_to_number(pa), js_to_number(pb));
        }

        int r = 0;
        if (op == TK_LT) r = (c == -1);
        else if (op == TK_GT) r = (c == 1);
        else if (op == TK_LE) r = (c == -1 || c == 0);
        else r = (c == 1 || c == 0);
        return js_bool(r);
    }

    case TK_EQ:
        return js_bool(js_loose_equal(rt, a, b));
    case TK_NE:
        return js_bool(!js_loose_equal(rt, a, b));
    case TK_SEQ:
        return js_bool(js_strict_equal(a, b));
    case TK_SNE:
        return js_bool(!js_strict_equal(a, b));

    case TK_AND:
        return js_number((double)(js_to_int32(js_to_number(a)) &
                                  js_to_int32(js_to_number(b))));
    case TK_OR:
        return js_number((double)(js_to_int32(js_to_number(a)) |
                                  js_to_int32(js_to_number(b))));
    case TK_XOR:
        return js_number((double)(js_to_int32(js_to_number(a)) ^
                                  js_to_int32(js_to_number(b))));
    case TK_SHL:
        return js_number((double)js_to_int32(
            (double)(js_to_int32(js_to_number(a)) <<
                     (js_to_uint32(js_to_number(b)) & 31u))));
    case TK_SHR:
        return js_number((double)(js_to_int32(js_to_number(a)) >>
                                  (js_to_uint32(js_to_number(b)) & 31u)));
    case TK_USHR:
        return js_number((double)(js_to_uint32(js_to_number(a)) >>
                                  (js_to_uint32(js_to_number(b)) & 31u)));

    case TK_IN: {
        if (b.type != JS_OBJ) {
            js_throw_type(rt, "'in' requires an object");
            return js_undefined();
        }
        JsValue key = js_to_property_key(rt, a);
        return js_bool(js_obj_has(rt, b.u.o, key.u.s));
    }

    case TK_INSTANCEOF: {
        if (!js_is_callable(b)) {
            js_throw_type(rt, "Right-hand side of instanceof is not callable");
            return js_undefined();
        }
        if (a.type != JS_OBJ) return js_bool(0);

        JsValue proto = js_obj_get(rt, b.u.o, rt->str_prototype);
        if (proto.type != JS_OBJ) {
            js_throw_type(rt, "Function has non-object prototype");
            return js_undefined();
        }

        JsObject *cur = a.u.o->proto;
        while (cur) {
            if (cur == proto.u.o) return js_bool(1);
            cur = cur->proto;
        }
        return js_bool(0);
    }
    }

    return js_undefined();
}

JsValue js_op_unary(JsRuntime *rt, int op, JsValue a) {
    switch (op) {
    case TK_NOT:
        return js_bool(!js_to_boolean(a));
    case TK_TILDE:
        return js_number((double)(~js_to_int32(js_to_number(a))));
    case TK_PLUS:
        return js_number(js_to_number(a));
    case TK_MINUS:
        return js_number(-js_to_number(a));
    case TK_VOID:
        return js_undefined();
    case TK_TYPEOF:
        switch (a.type) {
        case JS_UNDEF: return js_string_val(js_string_new_ascii(rt, "undefined"));
        case JS_NULL:  return js_string_val(js_string_new_ascii(rt, "object"));
        case JS_BOOL:  return js_string_val(js_string_new_ascii(rt, "boolean"));
        case JS_NUM:   return js_string_val(js_string_new_ascii(rt, "number"));
        case JS_STR:   return js_string_val(js_string_new_ascii(rt, "string"));
        case JS_OBJ:
            if (js_is_callable(a)) {
                return js_string_val(js_string_new_ascii(rt, "function"));
            }
            return js_string_val(js_string_new_ascii(rt, "object"));
        }
        break;
    }
    return js_undefined();
}

/* ============================================================
 * 运行时创建 / 销毁
 * ============================================================ */

struct JsRuntime *js_create(void) {
    JsRuntime *rt = (JsRuntime *)JS_MALLOC(sizeof(JsRuntime));
    if (!rt) return 0;

    uint8_t *p = (uint8_t *)rt;
    for (uint32_t i = 0; i < (uint32_t)sizeof(JsRuntime); i++) p[i] = 0;

#ifndef JS_HOST_TEST
    js_fpu_init();
#endif

    rt->exception = js_undefined();
    rt->str_empty = js_string_new_ascii(rt, "");

    rt->str_length = js_string_new_ascii(rt, "length");
    rt->str_prototype = js_string_new_ascii(rt, "prototype");
    rt->str_constructor = js_string_new_ascii(rt, "constructor");
    rt->str_name = js_string_new_ascii(rt, "name");
    rt->str_message = js_string_new_ascii(rt, "message");
    rt->str_value = js_string_new_ascii(rt, "value");
    rt->str_writable = js_string_new_ascii(rt, "writable");
    rt->str_enumerable = js_string_new_ascii(rt, "enumerable");
    rt->str_configurable = js_string_new_ascii(rt, "configurable");
    rt->str_get = js_string_new_ascii(rt, "get");
    rt->str_set = js_string_new_ascii(rt, "set");
    rt->str_toString = js_string_new_ascii(rt, "toString");
    rt->str_valueOf = js_string_new_ascii(rt, "valueOf");
    rt->str_this_bind = js_string_new_ascii(rt, "\x01this");
    rt->str_args_bind = js_string_new_ascii(rt, "arguments");
    rt->str_home_bind = js_string_new_ascii(rt, "\x01home");
    rt->str_super_ctor = js_string_new_ascii(rt, "\x01super");

    js_builtins_init(rt);
    return rt;
}

void js_destroy(JsRuntime *rt) {
    if (!rt) return;
    js_free_chunks(rt);
    JS_FREE(rt);
}
