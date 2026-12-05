/* ============================================================
 * js_builtin2.c - 内置对象与标准库（第二部分）
 * ------------------------------------------------------------
 * Math / JSON / Date / RegExp / Promise，以及 String.match/search。
 * 数学函数全部自己实现，不依赖 libm。
 * ============================================================ */

#include "js_internal.h"

#ifndef JS_HOST_TEST
#include "x509.h"
#endif

#define JS_PI  3.14159265358979323846
#define JS_2PI 6.28318530717958647692
#define JS_LN2 0.69314718055994530942
#define JS_LN10 2.30258509299404568402

static JsString *S2(JsRuntime *rt, const char *s) {
    return js_string_new_ascii(rt, s);
}

static JsValue arg2(int argc, JsValue *argv, int i) {
    return (i < argc) ? argv[i] : js_undefined();
}

static JsObject *new_arr(JsRuntime *rt, uint32_t cap) {
    return js_array_new(rt, rt->array_proto, cap);
}

/* ============================================================
 * 数学函数
 * ============================================================ */

static double m_reduce_pi(double x) {
    x = js_fmod_d(x, JS_2PI);
    if (x > JS_PI) x -= JS_2PI;
    if (x < -JS_PI) x += JS_2PI;
    return x;
}

static double m_sin(double x) {
    if (x != x) return x;
    x = m_reduce_pi(x);
    double term = x;
    double sum = x;
    double x2 = x * x;
    for (int i = 1; i < 14; i++) {
        term *= -x2 / (double)((2 * i) * (2 * i + 1));
        sum += term;
    }
    return sum;
}

static double m_cos(double x) {
    return m_sin(x + JS_PI / 2.0);
}

static double m_tan(double x) {
    double c = m_cos(x);
    if (c == 0) return 1.0 / 0.0;
    return m_sin(x) / c;
}

static double m_atan(double x) {
    if (x != x) return x;
    if (x > 1.0) return JS_PI / 2.0 - m_atan(1.0 / x);
    if (x < -1.0) return -JS_PI / 2.0 - m_atan(1.0 / x);

    /* 两次半角变换，加快级数收敛 */
    for (int k = 0; k < 3; k++) {
        x = x / (1.0 + js_sqrt_d(1.0 + x * x));
    }

    double term = x;
    double sum = x;
    double x2 = x * x;
    for (int i = 1; i < 40; i++) {
        term *= -x2;
        sum += term / (double)(2 * i + 1);
    }
    return 2.0 * 2.0 * 2.0 * sum;
}

static double m_asin(double x) {
    if (x != x) return x;
    if (x > 1.0 || x < -1.0) return 0.0 / 0.0;
    if (x == 1.0) return JS_PI / 2.0;
    if (x == -1.0) return -JS_PI / 2.0;
    return m_atan(x / js_sqrt_d(1.0 - x * x));
}

static double m_acos(double x) {
    return JS_PI / 2.0 - m_asin(x);
}

static double m_atan2(double y, double x) {
    if (x > 0) return m_atan(y / x);
    if (x < 0 && y >= 0) return m_atan(y / x) + JS_PI;
    if (x < 0 && y < 0) return m_atan(y / x) - JS_PI;
    if (x == 0 && y > 0) return JS_PI / 2.0;
    if (x == 0 && y < 0) return -JS_PI / 2.0;
    return 0.0;
}

static JsValue math_abs(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_fabs_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_floor(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_floor_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_ceil(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_ceil_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_round(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)rt; (void)t; (void)c;
    double x = js_to_number(arg2(argc, argv, 0));
    if (!(x == x)) return js_number(x);
    if (x < 0 && x >= -0.5) return js_number(-0.0);
    return js_number(js_floor_d(x + 0.5));
}
static JsValue math_trunc(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_trunc_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_sqrt(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_sqrt_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_cbrt(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    double x = js_to_number(arg2(argc, argv, 0));
    if (x < 0) return js_number(-js_pow_d(-x, 1.0 / 3.0));
    return js_number(js_pow_d(x, 1.0 / 3.0));
}
static JsValue math_pow(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_pow_d(js_to_number(arg2(argc, argv, 0)),
                              js_to_number(arg2(argc, argv, 1))));
}
static JsValue math_exp(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_exp_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_log(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_log_d(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_log2(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_log_d(js_to_number(arg2(argc, argv, 0))) / JS_LN2);
}
static JsValue math_log10(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)rt; (void)t; (void)c;
    return js_number(js_log_d(js_to_number(arg2(argc, argv, 0))) / JS_LN10);
}
static JsValue math_sin(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_sin(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_cos(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_cos(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_tan(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_tan(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_asin(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_asin(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_acos(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_acos(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_atan(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_atan(js_to_number(arg2(argc, argv, 0))));
}
static JsValue math_atan2(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)rt; (void)t; (void)c;
    return js_number(m_atan2(js_to_number(arg2(argc, argv, 0)),
                             js_to_number(arg2(argc, argv, 1))));
}
static JsValue math_min(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    if (argc == 0) return js_number(1.0 / 0.0);
    double best = js_to_number(argv[0]);
    for (int i = 1; i < argc; i++) {
        double v = js_to_number(argv[i]);
        if (v != v) return js_number(v);
        if (v < best) best = v;
    }
    return js_number(best);
}
static JsValue math_max(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                        int c) {
    (void)rt; (void)t; (void)c;
    if (argc == 0) return js_number(-1.0 / 0.0);
    double best = js_to_number(argv[0]);
    for (int i = 1; i < argc; i++) {
        double v = js_to_number(argv[i]);
        if (v != v) return js_number(v);
        if (v > best) best = v;
    }
    return js_number(best);
}
static JsValue math_sign(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)rt; (void)t; (void)c;
    double v = js_to_number(arg2(argc, argv, 0));
    if (v != v) return js_number(v);
    if (v > 0) return js_number(1);
    if (v < 0) return js_number(-1);
    return js_number(v);
}
static JsValue math_random(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                           int c) {
    (void)t; (void)argc; (void)argv; (void)c;
    uint32_t x = rt->rand_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rt->rand_state = x ? x : 0x12345678u;
    return js_number((double)(x >> 8) / 16777216.0);
}
static JsValue math_hypot(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                          int c) {
    (void)t; (void)c;
    double sum = 0;
    for (int i = 0; i < argc; i++) {
        double v = js_to_number(argv[i]);
        sum += v * v;
    }
    (void)rt;
    return js_number(js_sqrt_d(sum));
}
static JsValue math_imul(JsRuntime *rt, JsValue t, int argc, JsValue *argv,
                         int c) {
    (void)t; (void)c;
    double a = js_to_number(arg2(argc, argv, 0));
    double b = js_to_number(arg2(argc, argv, 1));
    int32_t ia = 0, ib = 0;
    if (a == a && a < 2147483648.0 && a > -2147483648.0) ia = (int32_t)js_trunc_d(a);
    if (b == b && b < 2147483648.0 && b > -2147483648.0) ib = (int32_t)js_trunc_d(b);
    int64_t r = (int64_t)ia * (int64_t)ib;
    (void)rt;
    return js_number((double)(int32_t)(uint32_t)(uint64_t)r);
}

void js_init_math(JsRuntime *rt) {
    JsObject *math = js_object_new(rt, rt->object_proto);

    js_builtin_value(rt, math, "PI", js_number(JS_PI));
    js_builtin_value(rt, math, "E", js_number(2.718281828459045));
    js_builtin_value(rt, math, "LN2", js_number(JS_LN2));
    js_builtin_value(rt, math, "LN10", js_number(JS_LN10));
    js_builtin_value(rt, math, "SQRT2", js_number(1.4142135623730951));
    js_builtin_value(rt, math, "SQRT1_2", js_number(0.7071067811865476));

    js_builtin_add(rt, math, "abs", math_abs, 0);
    js_builtin_add(rt, math, "floor", math_floor, 0);
    js_builtin_add(rt, math, "ceil", math_ceil, 0);
    js_builtin_add(rt, math, "round", math_round, 0);
    js_builtin_add(rt, math, "trunc", math_trunc, 0);
    js_builtin_add(rt, math, "sqrt", math_sqrt, 0);
    js_builtin_add(rt, math, "cbrt", math_cbrt, 0);
    js_builtin_add(rt, math, "pow", math_pow, 0);
    js_builtin_add(rt, math, "exp", math_exp, 0);
    js_builtin_add(rt, math, "log", math_log, 0);
    js_builtin_add(rt, math, "log2", math_log2, 0);
    js_builtin_add(rt, math, "log10", math_log10, 0);
    js_builtin_add(rt, math, "sin", math_sin, 0);
    js_builtin_add(rt, math, "cos", math_cos, 0);
    js_builtin_add(rt, math, "tan", math_tan, 0);
    js_builtin_add(rt, math, "asin", math_asin, 0);
    js_builtin_add(rt, math, "acos", math_acos, 0);
    js_builtin_add(rt, math, "atan", math_atan, 0);
    js_builtin_add(rt, math, "atan2", math_atan2, 0);
    js_builtin_add(rt, math, "min", math_min, 0);
    js_builtin_add(rt, math, "max", math_max, 0);
    js_builtin_add(rt, math, "sign", math_sign, 0);
    js_builtin_add(rt, math, "random", math_random, 0);
    js_builtin_add(rt, math, "hypot", math_hypot, 0);
    js_builtin_add(rt, math, "imul", math_imul, 0);

    js_builtin_value(rt, rt->global, "Math", js_object_val(math));
}

/* ============================================================
 * JSON
 * ============================================================ */

struct JsonParser {
    JsRuntime *rt;
    JsString *s;
    uint32_t pos;
    int err;
};

static void json_skip_ws(struct JsonParser *p) {
    while (p->pos < p->s->len) {
        uint16_t c = p->s->data[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static int json_hex4(struct JsonParser *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (p->pos >= p->s->len) { p->err = 1; return 0; }
        uint16_t c = p->s->data[p->pos++];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else { p->err = 1; return 0; }
        v = v * 16u + (uint32_t)d;
    }
    *out = v;
    return 1;
}

static int json_parse_value(struct JsonParser *p, JsValue *out, int depth);

static int json_parse_string(struct JsonParser *p, JsString **out) {
    if (p->pos >= p->s->len || p->s->data[p->pos] != '"') return 0;
    p->pos++;

    JsString *str = (JsString *)js_alloc(p->rt, (uint32_t)sizeof(JsString));
    if (!str) { p->err = 1; return 0; }
    str->data = (uint16_t *)js_alloc(p->rt, (p->s->len + 1u) * 2u);
    if (!str->data) { p->err = 1; return 0; }
    str->len = 0;
    str->hash = 0;

    while (p->pos < p->s->len) {
        uint16_t c = p->s->data[p->pos++];
        if (c == '"') {
            str->data[str->len] = 0;
            *out = str;
            return 1;
        }
        if (c != '\\') {
            str->data[str->len++] = c;
            continue;
        }
        if (p->pos >= p->s->len) break;
        uint16_t e = p->s->data[p->pos++];
        switch (e) {
        case '"': str->data[str->len++] = '"'; break;
        case '\\': str->data[str->len++] = '\\'; break;
        case '/': str->data[str->len++] = '/'; break;
        case 'b': str->data[str->len++] = '\b'; break;
        case 'f': str->data[str->len++] = '\f'; break;
        case 'n': str->data[str->len++] = '\n'; break;
        case 'r': str->data[str->len++] = '\r'; break;
        case 't': str->data[str->len++] = '\t'; break;
        case 'u': {
            uint32_t cp = 0;
            if (!json_hex4(p, &cp)) return 0;
            if (cp >= 0xD800u && cp <= 0xDBFFu && p->pos + 1 < p->s->len &&
                p->s->data[p->pos] == '\\' &&
                p->s->data[p->pos + 1] == 'u') {
                p->pos += 2;
                uint32_t lo = 0;
                if (!json_hex4(p, &lo)) return 0;
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    str->data[str->len++] = (uint16_t)cp;
                    str->data[str->len++] = (uint16_t)lo;
                    break;
                }
            }
            str->data[str->len++] = (uint16_t)cp;
            break;
        }
        default:
            str->data[str->len++] = e;
            break;
        }
    }

    p->err = 1;
    return 0;
}

static int json_parse_number(struct JsonParser *p, JsValue *out) {
    uint32_t start = p->pos;
    uint32_t used = 0;
    int ok = 0;
    double v = js_parse_float_prefix(p->s->data + start,
                                     p->s->len - start, &used, &ok);
    if (!ok) return 0;
    p->pos += used;
    *out = js_number(v);
    return 1;
}

static int json_parse_array(struct JsonParser *p, JsValue *out, int depth) {
    p->pos++;   /* [ */
    JsObject *arr = new_arr(p->rt, 8);
    if (!arr) { p->err = 1; return 0; }

    json_skip_ws(p);
    if (p->pos < p->s->len && p->s->data[p->pos] == ']') {
        p->pos++;
        *out = js_object_val(arr);
        return 1;
    }

    for (;;) {
        JsValue v;
        json_skip_ws(p);
        if (!json_parse_value(p, &v, depth + 1)) return 0;
        js_array_push(p->rt, arr, v);

        json_skip_ws(p);
        if (p->pos >= p->s->len) { p->err = 1; return 0; }
        uint16_t c = p->s->data[p->pos++];
        if (c == ']') break;
        if (c != ',') { p->err = 1; return 0; }
    }

    *out = js_object_val(arr);
    return 1;
}

static int json_parse_object(struct JsonParser *p, JsValue *out, int depth) {
    p->pos++;   /* { */
    JsObject *obj = js_object_new(p->rt, p->rt->object_proto);
    if (!obj) { p->err = 1; return 0; }

    json_skip_ws(p);
    if (p->pos < p->s->len && p->s->data[p->pos] == '}') {
        p->pos++;
        *out = js_object_val(obj);
        return 1;
    }

    for (;;) {
        json_skip_ws(p);
        JsString *key = 0;
        if (!json_parse_string(p, &key)) { p->err = 1; return 0; }

        json_skip_ws(p);
        if (p->pos >= p->s->len || p->s->data[p->pos] != ':') {
            p->err = 1;
            return 0;
        }
        p->pos++;

        JsValue v;
        json_skip_ws(p);
        if (!json_parse_value(p, &v, depth + 1)) return 0;
        js_obj_define(p->rt, obj, key, v,
                      JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                          JS_PROP_CONFIGURABLE);

        json_skip_ws(p);
        if (p->pos >= p->s->len) { p->err = 1; return 0; }
        uint16_t c = p->s->data[p->pos++];
        if (c == '}') break;
        if (c != ',') { p->err = 1; return 0; }
    }

    *out = js_object_val(obj);
    return 1;
}

static int json_parse_value(struct JsonParser *p, JsValue *out, int depth) {
    if (depth > 64) { p->err = 1; return 0; }

    json_skip_ws(p);
    if (p->pos >= p->s->len) { p->err = 1; return 0; }

    uint16_t c = p->s->data[p->pos];

    if (c == '"') {
        JsString *s = 0;
        if (!json_parse_string(p, &s)) return 0;
        *out = js_string_val(s);
        return 1;
    }
    if (c == '{') return json_parse_object(p, out, depth);
    if (c == '[') return json_parse_array(p, out, depth);
    if (c == '-' || (c >= '0' && c <= '9')) return json_parse_number(p, out);

    if (p->pos + 4 <= p->s->len && p->s->data[p->pos] == 't' &&
        p->s->data[p->pos + 1] == 'r' && p->s->data[p->pos + 2] == 'u' &&
        p->s->data[p->pos + 3] == 'e') {
        p->pos += 4;
        *out = js_bool(1);
        return 1;
    }
    if (p->pos + 5 <= p->s->len && p->s->data[p->pos] == 'f' &&
        p->s->data[p->pos + 1] == 'a' && p->s->data[p->pos + 2] == 'l' &&
        p->s->data[p->pos + 3] == 's' && p->s->data[p->pos + 4] == 'e') {
        p->pos += 5;
        *out = js_bool(0);
        return 1;
    }
    if (p->pos + 4 <= p->s->len && p->s->data[p->pos] == 'n' &&
        p->s->data[p->pos + 1] == 'u' && p->s->data[p->pos + 2] == 'l' &&
        p->s->data[p->pos + 3] == 'l') {
        p->pos += 4;
        *out = js_null();
        return 1;
    }

    p->err = 1;
    return 0;
}

int js_json_parse_string(JsRuntime *rt, JsString *text, JsValue *out) {
    struct JsonParser p;
    p.rt = rt;
    p.s = text;
    p.pos = 0;
    p.err = 0;

    if (!json_parse_value(&p, out, 0)) return 0;

    json_skip_ws(&p);
    if (p.pos != text->len) return 0;
    return 1;
}

static int json_out_char(char *out, int cap, int *pos, char c) {
    if (*pos >= cap - 1) return 0;
    out[(*pos)++] = c;
    out[*pos] = '\0';
    return 1;
}

static int json_out_str(char *out, int cap, int *pos, const char *s) {
    while (*s) {
        if (!json_out_char(out, cap, pos, *s++)) return 0;
    }
    return 1;
}

static void json_escape(JsRuntime *rt, JsString *s, char *out, int cap,
                        int *pos) {
    (void)rt;
    json_out_char(out, cap, pos, '"');
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t c = s->data[i];
        switch (c) {
        case '"': json_out_str(out, cap, pos, "\\\""); break;
        case '\\': json_out_str(out, cap, pos, "\\\\"); break;
        case '\b': json_out_str(out, cap, pos, "\\b"); break;
        case '\f': json_out_str(out, cap, pos, "\\f"); break;
        case '\n': json_out_str(out, cap, pos, "\\n"); break;
        case '\r': json_out_str(out, cap, pos, "\\r"); break;
        case '\t': json_out_str(out, cap, pos, "\\t"); break;
        default:
            if (c < 0x20u) {
                static const char hex[] = "0123456789abcdef";
                json_out_str(out, cap, pos, "\\u00");
                json_out_char(out, cap, pos, hex[(c >> 4) & 15]);
                json_out_char(out, cap, pos, hex[c & 15]);
            } else if (c < 0x80u) {
                json_out_char(out, cap, pos, (char)c);
            } else {
                char tmp[4];
                uint32_t cp = c;
                int n = 0;
                if (cp < 0x800u) {
                    tmp[n++] = (char)(0xC0u | (cp >> 6));
                    tmp[n++] = (char)(0x80u | (cp & 0x3Fu));
                } else {
                    tmp[n++] = (char)(0xE0u | (cp >> 12));
                    tmp[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                    tmp[n++] = (char)(0x80u | (cp & 0x3Fu));
                }
                for (int k = 0; k < n; k++) json_out_char(out, cap, pos, tmp[k]);
            }
            break;
        }
    }
    json_out_char(out, cap, pos, '"');
}

int js_json_stringify_value(JsRuntime *rt, JsValue v, char *out, int cap,
                            int *pos, int depth) {
    if (depth > 64) return 0;

    switch (v.type) {
    case JS_UNDEF:
    case JS_NULL:
        return json_out_str(out, cap, pos, "null");

    case JS_BOOL:
        return json_out_str(out, cap, pos, v.u.b ? "true" : "false");

    case JS_NUM: {
        if (!(v.u.n == v.u.n)) return json_out_str(out, cap, pos, "null");
        if (v.u.n > 1.7976931348623157e308 ||
            v.u.n < -1.7976931348623157e308) {
            return json_out_str(out, cap, pos, "null");
        }
        char buf[64];
        js_number_to_chars(v.u.n, buf, (int)sizeof(buf));
        return json_out_str(out, cap, pos, buf);
    }

    case JS_STR:
        json_escape(rt, v.u.s, out, cap, pos);
        return 1;

    case JS_OBJ: {
        JsObject *o = v.u.o;
        if (o->kind == JS_OBJ_FUNCTION) return json_out_str(out, cap, pos, "null");

        if (o->kind == JS_OBJ_ARRAY) {
            if (!json_out_char(out, cap, pos, '[')) return 0;
            for (uint32_t i = 0; i < o->length; i++) {
                if (i > 0 && !json_out_char(out, cap, pos, ',')) return 0;
                JsValue e = js_array_get(rt, o, i);
                if (e.type == JS_UNDEF || e.type == JS_OBJ) {
                    if (e.type == JS_OBJ &&
                        e.u.o->kind != JS_OBJ_FUNCTION) {
                        if (!js_json_stringify_value(rt, e, out, cap, pos,
                                                     depth + 1)) {
                            return 0;
                        }
                    } else {
                        if (!json_out_str(out, cap, pos, "null")) return 0;
                    }
                } else {
                    if (!js_json_stringify_value(rt, e, out, cap, pos,
                                                 depth + 1)) {
                        return 0;
                    }
                }
            }
            return json_out_char(out, cap, pos, ']');
        }

        if (!json_out_char(out, cap, pos, '{')) return 0;

        int first = 1;
        for (uint32_t i = 0; i < o->nprops; i++) {
            if (!o->props[i].enumerable) continue;
            JsValue pv = js_obj_get(rt, o, o->props[i].key);
            if (pv.type == JS_UNDEF) continue;
            if (pv.type == JS_OBJ && pv.u.o->kind == JS_OBJ_FUNCTION) continue;

            if (!first && !json_out_char(out, cap, pos, ',')) return 0;
            first = 0;

            json_escape(rt, o->props[i].key, out, cap, pos);
            if (!json_out_char(out, cap, pos, ':')) return 0;
            if (!js_json_stringify_value(rt, pv, out, cap, pos, depth + 1)) {
                return 0;
            }
        }

        return json_out_char(out, cap, pos, '}');
    }
    }

    return json_out_str(out, cap, pos, "null");
}

static JsValue json_parse_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsString *s = js_to_string(rt, arg2(argc, argv, 0));
    if (rt->has_exception) return js_undefined();

    JsValue out;
    if (!js_json_parse_string(rt, s, &out)) {
        js_throw_syntax(rt, "Unexpected token in JSON");
        return js_undefined();
    }
    return out;
}

static JsValue json_stringify_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    int cap = 65536;
    char *buf = (char *)js_alloc(rt, (uint32_t)cap);
    if (!buf) return js_undefined();
    buf[0] = '\0';

    int pos = 0;
    JsValue v = arg2(argc, argv, 0);

    if (v.type == JS_UNDEF) return js_undefined();
    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_FUNCTION) return js_undefined();

    if (!js_json_stringify_value(rt, v, buf, cap, &pos, 0)) {
        return js_undefined();
    }

    return js_string_val(js_string_new_utf8(rt, buf, pos));
}

void js_init_json(JsRuntime *rt) {
    JsObject *json = js_object_new(rt, rt->object_proto);
    js_builtin_add(rt, json, "parse", json_parse_native, 0);
    js_builtin_add(rt, json, "stringify", json_stringify_native, 0);
    js_builtin_value(rt, rt->global, "JSON", js_object_val(json));
}

/* ============================================================
 * Date
 * ============================================================ */

static double date_now_ms(void) {
#ifdef JS_HOST_TEST
    return 1700000000000.0;
#else
    return (double)x509_now_unix() * 1000.0;
#endif
}

static int64_t date_days_from_civil(int y, int m, int d) {
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void date_civil_from_days(int64_t z, int *year, int *month, int *day) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);

    *year = (int)y;
    *month = (int)m;
    *day = (int)d;
}

static void date_parts(double ms, int *year, int *month, int *day,
                       int *hh, int *mm, int *ss, int *mmm, int *wday) {
    int64_t total = (int64_t)js_floor_d(ms);
    int64_t days = total / 86400000;
    int64_t rem = total % 86400000;
    if (rem < 0) { rem += 86400000; days--; }

    date_civil_from_days(days, year, month, day);
    *hh = (int)(rem / 3600000);
    *mm = (int)((rem % 3600000) / 60000);
    *ss = (int)((rem % 60000) / 1000);
    *mmm = (int)(rem % 1000);
    int64_t w = (days + 4) % 7;
    if (w < 0) w += 7;
    *wday = (int)w;
}

static JsObject *new_date(JsRuntime *rt, double ms) {
    JsObject *o = js_object_new(rt, rt->date_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_DATE;
    o->date_ms = ms;
    return o;
}

static double date_parse_iso(JsString *s) {
    /* 支持 YYYY-MM-DD[THH:MM[:SS[.mmm]][Z]] */
    int y = 0, mo = 1, d = 1, hh = 0, mi = 0, ss = 0, mmm = 0;
    uint32_t i = 0;

    if (s->len < 10) return 0.0 / 0.0;

    for (int k = 0; k < 4 && i < s->len; k++) y = y * 10 + (s->data[i++] - '0');
    if (i >= s->len || s->data[i] != '-') return 0.0 / 0.0;
    i++;
    for (int k = 0; k < 2 && i < s->len; k++) mo = mo * 10 + (s->data[i++] - '0');
    if (i >= s->len || s->data[i] != '-') return 0.0 / 0.0;
    i++;
    for (int k = 0; k < 2 && i < s->len; k++) d = d * 10 + (s->data[i++] - '0');

    if (i < s->len && (s->data[i] == 'T' || s->data[i] == ' ')) {
        i++;
        for (int k = 0; k < 2 && i < s->len; k++) hh = hh * 10 + (s->data[i++] - '0');
        if (i < s->len && s->data[i] == ':') i++;
        for (int k = 0; k < 2 && i < s->len; k++) mi = mi * 10 + (s->data[i++] - '0');
        if (i < s->len && s->data[i] == ':') {
            i++;
            for (int k = 0; k < 2 && i < s->len; k++) ss = ss * 10 + (s->data[i++] - '0');
            if (i < s->len && s->data[i] == '.') {
                i++;
                int mult = 100;
                while (i < s->len && s->data[i] >= '0' && s->data[i] <= '9') {
                    mmm += (s->data[i] - '0') * mult;
                    mult /= 10;
                    i++;
                }
            }
        }
    }

    int64_t days = date_days_from_civil(y, mo, d);
    double ms = (double)days * 86400000.0 +
                (double)hh * 3600000.0 + (double)mi * 60000.0 +
                (double)ss * 1000.0 + (double)mmm;
    return ms;
}

static JsValue date_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)thisv;

    double ms = 0;

    if (!constructing) {
        /* Date() 作为函数返回当前时间的字符串 */
        JsObject *d = new_date(rt, date_now_ms());
        if (!d) return js_undefined();
        return js_call_method(rt, js_object_val(d), "toString", 0, 0);
    }

    if (argc == 0) {
        ms = date_now_ms();
    } else if (argc == 1) {
        JsValue v = argv[0];
        if (v.type == JS_NUM) {
            ms = v.u.n;
        } else if (v.type == JS_STR) {
            ms = date_parse_iso(v.u.s);
        } else {
            ms = js_to_number(v);
        }
    } else {
        int y = (int)js_to_number(argv[0]);
        int mo = (int)js_to_number(argv[1]);
        int d = argc > 2 ? (int)js_to_number(argv[2]) : 1;
        int hh = argc > 3 ? (int)js_to_number(argv[3]) : 0;
        int mi = argc > 4 ? (int)js_to_number(argv[4]) : 0;
        int ss = argc > 5 ? (int)js_to_number(argv[5]) : 0;
        int mmm = argc > 6 ? (int)js_to_number(argv[6]) : 0;

        int64_t days = date_days_from_civil(y, mo + 1, d);
        ms = (double)days * 86400000.0 + (double)hh * 3600000.0 +
             (double)mi * 60000.0 + (double)ss * 1000.0 + (double)mmm;
    }

    JsObject *o = new_date(rt, ms);
    return js_object_val(o);
}

static JsValue date_now_native(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)rt; (void)thisv; (void)argc; (void)argv; (void)constructing;
    return js_number(date_now_ms());
}

static JsValue date_parse_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv; (void)constructing;
    JsString *s = js_to_string(rt, arg2(argc, argv, 0));
    return js_number(date_parse_iso(s));
}

static double this_date(JsRuntime *rt, JsValue thisv) {
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_DATE) {
        return thisv.u.o->date_ms;
    }
    js_throw_type(rt, "Date method called on non-Date");
    return 0.0 / 0.0;
}

static JsValue date_get_time_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)argc; (void)argv; (void)constructing;
    return js_number(this_date(rt, thisv));
}

#define DATE_GETTER(name, field)                                            \
    static JsValue name(JsRuntime *rt, JsValue thisv, int argc,             \
                        JsValue *argv, int constructing) {                  \
        (void)argc; (void)argv; (void)constructing;                         \
        double ms = this_date(rt, thisv);                                   \
        int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0, mmm = 0, wd = 0;  \
        date_parts(ms, &y, &mo, &d, &hh, &mi, &ss, &mmm, &wd);              \
        return js_number((double)(field));                                  \
    }

DATE_GETTER(date_get_full_year_native, y)
DATE_GETTER(date_get_month_native, mo - 1)
DATE_GETTER(date_get_date_native, d)
DATE_GETTER(date_get_day_native, wd)
DATE_GETTER(date_get_hours_native, hh)
DATE_GETTER(date_get_minutes_native, mi)
DATE_GETTER(date_get_seconds_native, ss)
DATE_GETTER(date_get_ms_native, mmm)

static JsValue date_to_iso_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)argc; (void)argv; (void)constructing;
    double ms = this_date(rt, thisv);
    if (!(ms == ms)) return js_string_val(S2(rt, "Invalid Date"));

    int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0, mmm = 0, wd = 0;
    date_parts(ms, &y, &mo, &d, &hh, &mi, &ss, &mmm, &wd);

    char buf[64];
    int p = 0;
    int vals[7] = { y, mo, d, hh, mi, ss, mmm };
    int widths[7] = { 4, 2, 2, 2, 2, 2, 3 };
    const char *seps[7] = { "-", "-", "T", ":", ":", ".", "Z" };

    for (int i = 0; i < 7; i++) {
        int v = vals[i];
        if (v < 0) v = 0;
        char tmp[12];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
        while (n < widths[i]) tmp[n++] = '0';
        while (n > 0) buf[p++] = tmp[--n];
        for (int k = 0; seps[i][k]; k++) buf[p++] = seps[i][k];
    }
    buf[p] = '\0';
    return js_string_val(S2(rt, buf));
}

static JsValue date_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)argc; (void)argv; (void)constructing;
    double ms = this_date(rt, thisv);
    if (!(ms == ms)) return js_string_val(S2(rt, "Invalid Date"));

    int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0, mmm = 0, wd = 0;
    date_parts(ms, &y, &mo, &d, &hh, &mi, &ss, &mmm, &wd);

    static const char *months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    static const char *days[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };

    char buf[96];
    int p = 0;
    const char *wdn = days[wd % 7];
    for (int i = 0; wdn[i]; i++) buf[p++] = wdn[i];
    buf[p++] = ' ';
    const char *mn = months[(mo - 1) % 12];
    for (int i = 0; mn[i]; i++) buf[p++] = mn[i];
    buf[p++] = ' ';

    int vals[5] = { d, y, hh, mi, ss };
    int widths[5] = { 2, 4, 2, 2, 2 };
    for (int i = 0; i < 5; i++) {
        int v = vals[i];
        char tmp[12];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
        while (n < widths[i]) tmp[n++] = '0';
        while (n > 0) buf[p++] = tmp[--n];
        if (i == 0) { buf[p++] = ' '; }
        else if (i == 1) { buf[p++] = ' '; }
        else if (i < 4) { buf[p++] = ':'; }
    }

    const char *tail = " GMT+0000 (UTC)";
    for (int i = 0; tail[i]; i++) buf[p++] = tail[i];
    buf[p] = '\0';

    return js_string_val(S2(rt, buf));
}

static JsValue date_to_utc_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                         JsValue *argv, int constructing) {
    (void)argc; (void)argv; (void)constructing;
    double ms = this_date(rt, thisv);
    if (!(ms == ms)) return js_string_val(S2(rt, "Invalid Date"));
    int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0, mmm = 0, wd = 0;
    date_parts(ms, &y, &mo, &d, &hh, &mi, &ss, &mmm, &wd);
    static const char *days[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    static const char *months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    char buf[96];
    int p = 0;
    const char *wdn = days[wd % 7];
    for (int i = 0; wdn[i]; i++) buf[p++] = wdn[i];
    buf[p++] = ',';
    buf[p++] = ' ';
    const char *mn = months[(mo - 1) % 12];
    for (int i = 0; mn[i]; i++) buf[p++] = mn[i];
    buf[p++] = ' ';
    char tmp[16];
    int n = 0;
    int v = d;
    if (v == 0) tmp[n++] = '0';
    while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) buf[p++] = tmp[--n];
    buf[p++] = ' ';
    n = 0;
    v = y;
    while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) buf[p++] = tmp[--n];
    const char *tail = " 00:00:00 GMT";
    for (int i = 0; tail[i]; i++) buf[p++] = tail[i];
    buf[p] = '\0';
    return js_string_val(S2(rt, buf));
}

static JsValue date_get_tz_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)rt; (void)thisv; (void)argc; (void)argv; (void)constructing;
    return js_number(0);
}

void js_init_date(JsRuntime *rt) {
    JsObject *date_proto = js_object_new(rt, rt->object_proto);
    rt->date_proto = date_proto;

    JsObject *ctor = js_native_function_new(rt, "Date", date_ctor_native, 1);
    js_obj_define(rt, ctor, rt->str_prototype, js_object_val(date_proto),
                  JS_PROP_WRITABLE);
    js_obj_define(rt, date_proto, rt->str_constructor, js_object_val(ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, ctor, "now", date_now_native, 0);
    js_builtin_add(rt, ctor, "parse", date_parse_native, 0);

    js_builtin_add(rt, date_proto, "getTime", date_get_time_native, 0);
    js_builtin_add(rt, date_proto, "valueOf", date_get_time_native, 0);
    js_builtin_add(rt, date_proto, "getFullYear", date_get_full_year_native, 0);
    js_builtin_add(rt, date_proto, "getUTCFullYear", date_get_full_year_native, 0);
    js_builtin_add(rt, date_proto, "getMonth", date_get_month_native, 0);
    js_builtin_add(rt, date_proto, "getUTCMonth", date_get_month_native, 0);
    js_builtin_add(rt, date_proto, "getDate", date_get_date_native, 0);
    js_builtin_add(rt, date_proto, "getUTCDate", date_get_date_native, 0);
    js_builtin_add(rt, date_proto, "getDay", date_get_day_native, 0);
    js_builtin_add(rt, date_proto, "getUTCDay", date_get_day_native, 0);
    js_builtin_add(rt, date_proto, "getHours", date_get_hours_native, 0);
    js_builtin_add(rt, date_proto, "getUTCHours", date_get_hours_native, 0);
    js_builtin_add(rt, date_proto, "getMinutes", date_get_minutes_native, 0);
    js_builtin_add(rt, date_proto, "getUTCMinutes", date_get_minutes_native, 0);
    js_builtin_add(rt, date_proto, "getSeconds", date_get_seconds_native, 0);
    js_builtin_add(rt, date_proto, "getUTCSeconds", date_get_seconds_native, 0);
    js_builtin_add(rt, date_proto, "getMilliseconds", date_get_ms_native, 0);
    js_builtin_add(rt, date_proto, "getUTCMilliseconds", date_get_ms_native, 0);
    js_builtin_add(rt, date_proto, "getTimezoneOffset", date_get_tz_native, 0);
    js_builtin_add(rt, date_proto, "toISOString", date_to_iso_native, 0);
    js_builtin_add(rt, date_proto, "toJSON", date_to_iso_native, 0);
    js_builtin_add(rt, date_proto, "toString", date_to_string_native, 0);
    js_builtin_add(rt, date_proto, "toUTCString", date_to_utc_string_native, 0);
    js_builtin_add(rt, date_proto, "toDateString", date_to_string_native, 0);
    js_builtin_add(rt, date_proto, "toTimeString", date_to_string_native, 0);
    js_builtin_add(rt, date_proto, "toLocaleString", date_to_string_native, 0);

    js_builtin_value(rt, rt->global, "Date", js_object_val(ctor));
}

/* ============================================================
 * RegExp
 * ============================================================ */

static int regex_flag_bits(JsString *flags) {
    int bits = 0;
    if (!flags) return 0;
    for (uint32_t i = 0; i < flags->len; i++) {
        uint16_t c = flags->data[i];
        if (c == 'g') bits |= 1;
        else if (c == 'i') bits |= 2;
        else if (c == 'm') bits |= 4;
        else if (c == 's') bits |= 8;
        else if (c == 'u') bits |= 16;
        else if (c == 'y') bits |= 32;
        else return -1;
    }
    return bits;
}

JsObject *js_regex_new(JsRuntime *rt, JsString *pattern, int flags) {
    char err[64];
    JsRegex *re = js_regex_compile(rt, pattern ? pattern->data : 0,
                                   pattern ? pattern->len : 0, flags, err,
                                   (int)sizeof(err));
    if (!re) {
        js_throw_syntax(rt, err[0] ? err : "Invalid regular expression");
        return 0;
    }

    JsObject *o = js_object_new(rt, rt->regexp_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_REGEXP;
    o->regex = re;

    char flagbuf[8];
    int p = 0;
    if (flags & 1) flagbuf[p++] = 'g';
    if (flags & 2) flagbuf[p++] = 'i';
    if (flags & 4) flagbuf[p++] = 'm';
    if (flags & 8) flagbuf[p++] = 's';
    if (flags & 16) flagbuf[p++] = 'u';
    if (flags & 32) flagbuf[p++] = 'y';
    flagbuf[p] = '\0';

    js_obj_define(rt, o, S2(rt, "source"),
                  js_string_val(pattern ? pattern : rt->str_empty),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    js_obj_define(rt, o, S2(rt, "flags"), js_string_val(S2(rt, flagbuf)),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    js_obj_define(rt, o, S2(rt, "global"), js_bool((flags & 1) ? 1 : 0), 0);
    js_obj_define(rt, o, S2(rt, "ignoreCase"), js_bool((flags & 2) ? 1 : 0), 0);
    js_obj_define(rt, o, S2(rt, "multiline"), js_bool((flags & 4) ? 1 : 0), 0);
    js_obj_define(rt, o, S2(rt, "sticky"), js_bool((flags & 32) ? 1 : 0), 0);
    js_obj_define(rt, o, S2(rt, "unicode"), js_bool((flags & 16) ? 1 : 0), 0);
    js_obj_define(rt, o, S2(rt, "lastIndex"), js_number(0),
                  JS_PROP_WRITABLE);

    return o;
}

int js_regex_global(JsObject *re) {
    if (!re || re->kind != JS_OBJ_REGEXP || !re->regex) return 0;
    return (js_regex_flags(re->regex) & 1) ? 1 : 0;
}

static JsValue regexp_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;

    JsValue patv = arg2(argc, argv, 0);
    JsValue flagv = arg2(argc, argv, 1);

    if (!constructing && patv.type == JS_OBJ &&
        patv.u.o->kind == JS_OBJ_REGEXP && flagv.type == JS_UNDEF) {
        return patv;
    }

    JsString *src = 0;
    int flags = 0;

    if (patv.type == JS_OBJ && patv.u.o->kind == JS_OBJ_REGEXP) {
        JsValue sv = js_obj_get(rt, patv.u.o, S2(rt, "source"));
        src = (sv.type == JS_STR) ? sv.u.s : rt->str_empty;
        flags = js_regex_flags(patv.u.o->regex);
    } else if (patv.type == JS_UNDEF) {
        src = rt->str_empty;
    } else {
        src = js_to_string(rt, patv);
    }

    if (flagv.type != JS_UNDEF) {
        int bits = regex_flag_bits(js_to_string(rt, flagv));
        if (bits < 0) {
            js_throw_syntax(rt, "Invalid regular expression flags");
            return js_undefined();
        }
        flags = bits;
    }

    JsObject *o = js_regex_new(rt, src, flags);
    if (!o) return js_undefined();
    return js_object_val(o);
}

static JsValue regexp_exec_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    if (thisv.type != JS_OBJ || thisv.u.o->kind != JS_OBJ_REGEXP) {
        js_throw_type(rt, "RegExp.prototype.exec called on non-RegExp");
        return js_undefined();
    }

    JsObject *o = thisv.u.o;
    JsRegex *re = o->regex;
    if (!re) return js_null();

    JsString *input = js_to_string(rt, arg2(argc, argv, 0));
    if (rt->has_exception) return js_undefined();

    int flags = js_regex_flags(re);
    int capn = (js_regex_group_count(re) + 1) * 2;
    if (capn > 64) capn = 64;
    int caps[64];

    int start = 0;
    if (flags & 1) {
        double d = js_to_number(js_obj_get(rt, o, S2(rt, "lastIndex")));
        if (d > 0) start = (int)d;
    }

    if (!js_regex_exec(re, input->data, input->len, start, caps, capn)) {
        if (flags & 1) {
            js_obj_set(rt, o, S2(rt, "lastIndex"), js_number(0));
        }
        return js_null();
    }

    if (flags & 1) {
        js_obj_set(rt, o, S2(rt, "lastIndex"), js_number((double)caps[1]));
    }

    JsObject *arr = new_arr(rt, 8);
    for (int g = 0; g < capn / 2; g++) {
        if (caps[g * 2] >= 0) {
            js_array_push(rt, arr, js_string_val(js_string_from_utf16(
                rt, input->data + caps[g * 2],
                (uint32_t)(caps[g * 2 + 1] - caps[g * 2]))));
        } else {
            js_array_push(rt, arr, js_undefined());
        }
    }

    js_obj_define(rt, arr, S2(rt, "index"), js_number((double)caps[0]),
                  JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
    js_obj_define(rt, arr, S2(rt, "input"), js_string_val(input),
                  JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);

    return js_object_val(arr);
}

static JsValue regexp_test_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    JsValue r = regexp_exec_native(rt, thisv, argc, argv, constructing);
    if (rt->has_exception) return js_undefined();
    return js_bool(r.type == JS_OBJ);
}

static JsValue regexp_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)argc; (void)argv; (void)constructing;
    if (thisv.type != JS_OBJ || thisv.u.o->kind != JS_OBJ_REGEXP) {
        return js_string_val(S2(rt, "/undefined/"));
    }
    JsValue sv = js_obj_get(rt, thisv.u.o, S2(rt, "source"));
    JsValue fv = js_obj_get(rt, thisv.u.o, S2(rt, "flags"));
    JsString *src = (sv.type == JS_STR) ? sv.u.s : rt->str_empty;
    JsString *fl = (fv.type == JS_STR) ? fv.u.s : rt->str_empty;

    JsString *acc = S2(rt, "/");
    acc = js_string_concat(rt, acc, src);
    acc = js_string_concat(rt, acc, S2(rt, "/"));
    acc = js_string_concat(rt, acc, fl);
    return js_string_val(acc);
}

/* String.prototype.match / search */
static JsValue string_match_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *so = js_to_object(rt, thisv);
    if (!so) return js_undefined();
    JsString *input = js_to_string(rt, js_object_val(so));

    JsValue patv = arg2(argc, argv, 0);
    JsObject *re = 0;
    if (patv.type == JS_OBJ && patv.u.o->kind == JS_OBJ_REGEXP) {
        re = patv.u.o;
    } else {
        re = js_regex_new(rt, js_to_string(rt, patv), 0);
        if (!re) return js_undefined();
    }

    if (js_regex_global(re)) {
        JsObject *arr = new_arr(rt, 8);
        int capn = (js_regex_group_count(re->regex) + 1) * 2;
        if (capn > 64) capn = 64;
        int caps[64];
        uint32_t pos = 0;
        while (pos <= input->len) {
            if (!js_regex_exec(re->regex, input->data, input->len, (int)pos,
                               caps, capn)) {
                break;
            }
            js_array_push(rt, arr, js_string_val(js_string_from_utf16(
                rt, input->data + caps[0], (uint32_t)(caps[1] - caps[0]))));
            pos = (uint32_t)caps[1];
            if (caps[1] == caps[0]) pos++;
        }
        return arr->length ? js_object_val(arr) : js_null();
    }

    JsValue args[1] = { js_string_val(input) };
    return regexp_exec_native(rt, js_object_val(re), 1, args, 0);
}

static JsValue string_search_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsString *input = js_to_string(rt, thisv);
    JsValue patv = arg2(argc, argv, 0);

    JsObject *re = 0;
    if (patv.type == JS_OBJ && patv.u.o->kind == JS_OBJ_REGEXP) {
        re = patv.u.o;
    } else {
        re = js_regex_new(rt, js_to_string(rt, patv), 0);
        if (!re) return js_undefined();
    }

    int capn = (js_regex_group_count(re->regex) + 1) * 2;
    if (capn > 64) capn = 64;
    int caps[64];
    if (!js_regex_exec(re->regex, input->data, input->len, 0, caps, capn)) {
        return js_number(-1);
    }
    return js_number((double)caps[0]);
}

void js_init_regexp(JsRuntime *rt) {
    JsObject *proto = js_object_new(rt, rt->object_proto);
    rt->regexp_proto = proto;

    JsObject *ctor = js_native_function_new(rt, "RegExp",
                                            regexp_ctor_native, 1);
    js_obj_define(rt, ctor, rt->str_prototype, js_object_val(proto),
                  JS_PROP_WRITABLE);
    js_obj_define(rt, proto, rt->str_constructor, js_object_val(ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, proto, "exec", regexp_exec_native, 0);
    js_builtin_add(rt, proto, "test", regexp_test_native, 0);
    js_builtin_add(rt, proto, "toString", regexp_to_string_native, 0);

    js_builtin_value(rt, rt->global, "RegExp", js_object_val(ctor));

    js_builtin_add(rt, rt->string_proto, "match", string_match_native, 0);
    js_builtin_add(rt, rt->string_proto, "search", string_search_native, 0);
}

/* ============================================================
 * Promise
 * ============================================================ */

struct JsReaction {
    struct JsReaction *next;
    JsValue on_ok;
    JsValue on_err;
    JsObject *next_promise;
};

void js_enqueue_job(JsRuntime *rt, JsJob *job) {
    if (!job) return;
    job->next = 0;
    if (rt->jobs_tail) rt->jobs_tail->next = job;
    else rt->jobs_head = job;
    rt->jobs_tail = job;
}

static void promise_settle(JsRuntime *rt, JsObject *p, int state, JsValue v) {
    if (p->promise_state != 0) return;

    p->promise_state = state;
    p->promise_value = v;

    struct JsReaction *r = p->reactions;
    p->reactions = 0;

    while (r) {
        struct JsReaction *next = r->next;
        JsJob *job = (JsJob *)js_allocz(rt, (uint32_t)sizeof(JsJob));
        if (job) {
            job->kind = JS_JOB_REACTION;
            job->promise = p;
            job->handler = (state == 1) ? r->on_ok : r->on_err;
            job->next_promise = r->next_promise;
            job->is_reject = (state == 2);
            js_enqueue_job(rt, job);
        }
        r = next;
    }
}

void js_promise_resolve_value(JsRuntime *rt, JsObject *promise, JsValue v) {
    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_PROMISE) {
        JsObject *src = v.u.o;
        if (src == promise) {
            js_throw_type(rt, "Chaining cycle detected for promise");
            return;
        }

        /* 通过 then 转发状态 */
        JsValue then = js_obj_get(rt, src, S2(rt, "then"));
        if (js_is_callable(then)) {
            JsObject *okfn = js_native_function_new(rt, "", 0, 0);
            JsObject *errfn = js_native_function_new(rt, "", 0, 0);
            (void)okfn;
            (void)errfn;
            /* 直接排队转发：简单且避免构造额外闭包 */
            if (src->promise_state == 1) {
                js_promise_resolve_value(rt, promise, src->promise_value);
            } else if (src->promise_state == 2) {
                promise_settle(rt, promise, 2, src->promise_value);
            } else {
                struct JsReaction *r = (struct JsReaction *)js_allocz(
                    rt, (uint32_t)sizeof(struct JsReaction));
                if (r) {
                    r->next_promise = promise;
                    r->on_ok = js_undefined();
                    r->on_err = js_undefined();
                    r->next = src->reactions;
                    src->reactions = r;
                }
            }
            return;
        }
    }

    promise_settle(rt, promise, 1, v);
}

void js_promise_reject_value(JsRuntime *rt, JsObject *promise, JsValue v) {
    promise_settle(rt, promise, 2, v);
}

static JsValue promise_capability_resolve(JsRuntime *rt, JsValue thisv,
                                          int argc, JsValue *argv,
                                          int constructing) {
    (void)thisv;
    (void)constructing;
    JsObject *p = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        p = (JsObject *)rt->current_fn->fn->data;
    }
    if (p) js_promise_resolve_value(rt, p, arg2(argc, argv, 0));
    return js_undefined();
}

static JsValue promise_capability_reject(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)thisv;
    (void)constructing;
    JsObject *p = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        p = (JsObject *)rt->current_fn->fn->data;
    }
    if (p) js_promise_reject_value(rt, p, arg2(argc, argv, 0));
    return js_undefined();
}

JsObject *js_promise_new(JsRuntime *rt) {
    JsObject *o = js_object_new(rt, rt->promise_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_PROMISE;
    o->promise_state = 0;
    o->promise_value = js_undefined();
    o->reactions = 0;
    return o;
}

static JsValue promise_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    JsValue ex = arg2(argc, argv, 0);
    if (!js_is_callable(ex)) {
        js_throw_type(rt, "Promise resolver is not a function");
        return js_undefined();
    }

    JsObject *p = js_promise_new(rt);
    if (!p) return js_undefined();

    JsObject *res = js_native_function_new(rt, "", promise_capability_resolve, 0);
    JsObject *rej = js_native_function_new(rt, "", promise_capability_reject, 0);
    if (res) res->fn->data = p;
    if (rej) rej->fn->data = p;

    JsValue args[2];
    args[0] = js_object_val(res);
    args[1] = js_object_val(rej);
    js_call(rt, ex, js_undefined(), 2, args);
    if (rt->has_exception) {
        JsValue err = js_take_exception(rt);
        promise_settle(rt, p, 2, err);
    }

    return js_object_val(p);
}

static JsValue promise_then_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    if (thisv.type != JS_OBJ || thisv.u.o->kind != JS_OBJ_PROMISE) {
        js_throw_type(rt, "Promise.prototype.then called on non-Promise");
        return js_undefined();
    }

    JsObject *p = thisv.u.o;
    JsObject *next = js_promise_new(rt);
    if (!next) return js_undefined();

    struct JsReaction *r = (struct JsReaction *)js_allocz(
        rt, (uint32_t)sizeof(struct JsReaction));
    if (!r) return js_undefined();

    r->on_ok = arg2(argc, argv, 0);
    r->on_err = arg2(argc, argv, 1);
    r->next_promise = next;

    if (p->promise_state == 0) {
        r->next = p->reactions;
        p->reactions = r;
    } else {
        JsJob *job = (JsJob *)js_allocz(rt, (uint32_t)sizeof(JsJob));
        if (job) {
            job->kind = JS_JOB_REACTION;
            job->promise = p;
            job->handler = (p->promise_state == 1) ? r->on_ok : r->on_err;
            job->next_promise = next;
            job->is_reject = (p->promise_state == 2);
            js_enqueue_job(rt, job);
        }
    }

    return js_object_val(next);
}

static JsValue promise_catch_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsValue args[2];
    args[0] = js_undefined();
    args[1] = arg2(argc, argv, 0);
    return promise_then_native(rt, thisv, 2, args, 0);
}

struct FinallyData {
    JsValue cb;
    JsValue value;
    int is_reject;
};

static JsValue promise_finally_ok_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)thisv;
    (void)constructing;
    struct FinallyData *fd = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        fd = (struct FinallyData *)rt->current_fn->fn->data;
    }
    if (!fd) return js_undefined();

    JsValue r = js_call(rt, fd->cb, js_undefined(), 0, 0);
    if (rt->has_exception) return js_undefined();
    if (r.type == JS_OBJ && r.u.o->kind == JS_OBJ_PROMISE) {
        /* 等回调完成后再返回原值：这里简化为直接返回 */
    }
    (void)argv;
    (void)argc;
    return fd->value;
}

static JsValue promise_finally_err_native(JsRuntime *rt, JsValue thisv,
                                          int argc, JsValue *argv,
                                          int constructing) {
    (void)thisv;
    (void)constructing;
    (void)argv;
    (void)argc;
    struct FinallyData *fd = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        fd = (struct FinallyData *)rt->current_fn->fn->data;
    }
    if (!fd) return js_undefined();

    js_call(rt, fd->cb, js_undefined(), 0, 0);
    if (rt->has_exception) return js_undefined();

    js_throw(rt, fd->value);
    return js_undefined();
}

static JsValue promise_finally_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)constructing;
    JsValue cb = arg2(argc, argv, 0);

    JsValue value = js_undefined();
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_PROMISE) {
        value = thisv.u.o->promise_value;
    }

    struct FinallyData *fd = (struct FinallyData *)js_allocz(
        rt, (uint32_t)sizeof(struct FinallyData));
    if (!fd) return js_undefined();
    fd->cb = js_is_callable(cb) ? cb : js_undefined();
    fd->value = value;

    JsObject *ok = js_native_function_new(rt, "", promise_finally_ok_native, 0);
    JsObject *er = js_native_function_new(rt, "", promise_finally_err_native, 0);
    if (ok) ok->fn->data = fd;
    if (er) er->fn->data = fd;

    JsValue args[2];
    args[0] = js_object_val(ok);
    args[1] = js_object_val(er);
    return promise_then_native(rt, thisv, 2, args, 0);
}

static JsValue promise_resolve_static(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg2(argc, argv, 0);
    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_PROMISE) return v;

    JsObject *p = js_promise_new(rt);
    if (!p) return js_undefined();
    js_promise_resolve_value(rt, p, v);
    return js_object_val(p);
}

static JsValue promise_reject_static(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsObject *p = js_promise_new(rt);
    if (!p) return js_undefined();
    js_promise_reject_value(rt, p, arg2(argc, argv, 0));
    return js_object_val(p);
}

struct AllState {
    JsObject *out;
    JsObject *result;
    int remaining;
    int settled;
};

struct AllItem {
    struct AllState *st;
    int index;
};

static JsValue promise_all_ok_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    struct AllItem *it = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        it = (struct AllItem *)rt->current_fn->fn->data;
    }
    if (!it || !it->st || it->st->settled) return js_undefined();

    if (it->index >= 0 && (uint32_t)it->index < it->st->result->length) {
        it->st->result->elems[it->index] =
            (argc > 0) ? argv[0] : js_undefined();
    }

    if (--it->st->remaining == 0) {
        it->st->settled = 1;
        js_promise_resolve_value(rt, it->st->out,
                                 js_object_val(it->st->result));
    }
    return js_undefined();
}

static JsValue promise_all_err_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    struct AllItem *it = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        it = (struct AllItem *)rt->current_fn->fn->data;
    }
    if (!it || !it->st || it->st->settled) return js_undefined();

    it->st->settled = 1;
    js_promise_reject_value(rt, it->st->out,
                            (argc > 0) ? argv[0] : js_undefined());
    return js_undefined();
}

static JsValue promise_all_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    JsObject *out = js_promise_new(rt);
    if (!out) return js_undefined();

    JsValue list = arg2(argc, argv, 0);
    JsObject *lo = js_to_object(rt, list);
    if (!lo) return js_undefined();

    uint32_t n = lo->length;
    JsObject *result = new_arr(rt, n + 1);
    if (!result) return js_undefined();
    js_array_set_length(rt, result, n);
    for (uint32_t i = 0; i < n; i++) {
        if (i < result->elems_cap) result->elems[i] = js_undefined();
    }

    if (n == 0) {
        js_promise_resolve_value(rt, out, js_object_val(result));
        return js_object_val(out);
    }

    struct AllState *st = (struct AllState *)js_allocz(
        rt, (uint32_t)sizeof(struct AllState));
    if (!st) return js_undefined();
    st->out = out;
    st->result = result;
    st->remaining = (int)n;
    st->settled = 0;

    for (uint32_t i = 0; i < n; i++) {
        JsValue v = js_array_get(rt, lo, i);

        if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_PROMISE) {
            struct AllItem *item = (struct AllItem *)js_allocz(
                rt, (uint32_t)sizeof(struct AllItem));
            if (!item) continue;
            item->st = st;
            item->index = (int)i;

            JsObject *ok = js_native_function_new(rt, "",
                                                  promise_all_ok_native, 0);
            JsObject *er = js_native_function_new(rt, "",
                                                  promise_all_err_native, 0);
            if (ok) ok->fn->data = item;
            if (er) er->fn->data = item;

            JsValue args[2];
            args[0] = js_object_val(ok);
            args[1] = js_object_val(er);
            js_call_method(rt, v, "then", 2, args);
        } else {
            if (i < result->elems_cap) result->elems[i] = v;
            if (--st->remaining == 0) {
                st->settled = 1;
                js_promise_resolve_value(rt, out, js_object_val(result));
            }
        }
    }

    return js_object_val(out);
}

struct RaceState {
    JsObject *out;
    int settled;
};

static JsValue promise_race_ok_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    struct RaceState *st = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        st = (struct RaceState *)rt->current_fn->fn->data;
    }
    if (!st || st->settled) return js_undefined();
    st->settled = 1;
    js_promise_resolve_value(rt, st->out, arg2(argc, argv, 0));
    return js_undefined();
}

static JsValue promise_race_err_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    struct RaceState *st = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        st = (struct RaceState *)rt->current_fn->fn->data;
    }
    if (!st || st->settled) return js_undefined();
    st->settled = 1;
    js_promise_reject_value(rt, st->out, arg2(argc, argv, 0));
    return js_undefined();
}

static JsValue promise_race_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    JsObject *out = js_promise_new(rt);
    if (!out) return js_undefined();

    JsValue list = arg2(argc, argv, 0);
    JsObject *lo = js_to_object(rt, list);
    if (!lo) return js_undefined();

    uint32_t n = lo->length;
    if (n == 0) return js_object_val(out);

    struct RaceState *st = (struct RaceState *)js_allocz(
        rt, (uint32_t)sizeof(struct RaceState));
    if (!st) return js_undefined();
    st->out = out;
    st->settled = 0;

    for (uint32_t i = 0; i < n && !st->settled; i++) {
        JsValue v = js_array_get(rt, lo, i);

        if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_PROMISE) {
            JsObject *ok = js_native_function_new(rt, "",
                                                  promise_race_ok_native, 0);
            JsObject *er = js_native_function_new(rt, "",
                                                  promise_race_err_native, 0);
            if (ok) ok->fn->data = st;
            if (er) er->fn->data = st;

            JsValue args[2];
            args[0] = js_object_val(ok);
            args[1] = js_object_val(er);
            js_call_method(rt, v, "then", 2, args);
        } else {
            st->settled = 1;
            js_promise_resolve_value(rt, out, v);
            break;
        }
    }

    return js_object_val(out);
}

void js_run_jobs(JsRuntime *rt) {
    int guard = 0;

    while (rt->jobs_head && guard++ < 100000) {
        JsJob *job = rt->jobs_head;
        rt->jobs_head = job->next;
        if (!rt->jobs_head) rt->jobs_tail = 0;

        if (job->kind == JS_JOB_CALL) {
            js_call(rt, job->fn, job->thisv, job->argc, job->args);
        } else if (job->kind == JS_JOB_REACTION) {
            JsObject *p = job->promise;
            JsObject *next = job->next_promise;
            JsValue handler = job->handler;

            if (js_is_callable(handler)) {
                JsValue r = js_call(rt, handler, js_undefined(), 1,
                                    &p->promise_value);
                if (rt->has_exception) {
                    JsValue err = js_take_exception(rt);
                    if (next) js_promise_reject_value(rt, next, err);
                } else if (next) {
                    js_promise_resolve_value(rt, next, r);
                }
            } else if (next) {
                if (job->is_reject) {
                    js_promise_reject_value(rt, next, p->promise_value);
                } else {
                    js_promise_resolve_value(rt, next, p->promise_value);
                }
            }
        }

        if (rt->has_exception) {
            js_take_exception(rt);
        }
    }
}

void js_init_promise(JsRuntime *rt) {
    JsObject *proto = js_object_new(rt, rt->object_proto);
    rt->promise_proto = proto;

    JsObject *ctor = js_native_function_new(rt, "Promise",
                                            promise_ctor_native, 1);
    js_obj_define(rt, ctor, rt->str_prototype, js_object_val(proto),
                  JS_PROP_WRITABLE);
    js_obj_define(rt, proto, rt->str_constructor, js_object_val(ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, proto, "then", promise_then_native, 0);
    js_builtin_add(rt, proto, "catch", promise_catch_native, 0);
    js_builtin_add(rt, proto, "finally", promise_finally_native, 0);
    js_builtin_add(rt, ctor, "resolve", promise_resolve_static, 0);
    js_builtin_add(rt, ctor, "reject", promise_reject_static, 0);
    js_builtin_add(rt, ctor, "all", promise_all_native, 0);
    js_builtin_add(rt, ctor, "race", promise_race_native, 0);

    js_builtin_value(rt, rt->global, "Promise", js_object_val(ctor));
}
