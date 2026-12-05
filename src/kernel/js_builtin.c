/* ============================================================
 * js_builtin.c - 内置对象与标准库（第一部分）
 * ------------------------------------------------------------
 * Object / Function / Array / String / Number / Boolean / Error、
 * console、全局函数、编码函数、定时器、运行时初始化。
 * Math / JSON / Date / RegExp / Promise 在 js_builtin2.c。
 * ============================================================ */

#include "js_internal.h"

#ifdef JS_HOST_TEST
void js_host_console(const char *text) {
    fputs(text, stdout);
    fflush(stdout);
}
void js_host_alert(const char *text) {
    fputs("[alert] ", stdout);
    fputs(text, stdout);
    fputc('\n', stdout);
}
int js_host_confirm(const char *text) {
    fputs("[confirm] ", stdout);
    fputs(text, stdout);
    fputs(" -> true\n", stdout);
    return 1;
}
const char *js_host_prompt(const char *text, const char *def) {
    fputs("[prompt] ", stdout);
    fputs(text, stdout);
    fputc('\n', stdout);
    return def ? def : "";
}
#endif

/* 由 js_builtin2.c 提供 */
void js_init_math(JsRuntime *rt);
void js_init_json(JsRuntime *rt);
void js_init_date(JsRuntime *rt);
void js_init_regexp(JsRuntime *rt);
void js_init_promise(JsRuntime *rt);

/* ============================================================
 * 工具
 * ============================================================ */

static JsString *S(JsRuntime *rt, const char *s) {
    return js_string_new_ascii(rt, s);
}

void js_builtin_value(JsRuntime *rt, JsObject *obj, const char *name,
                      JsValue v) {
    js_obj_define(rt, obj, S(rt, name), v,
                  JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                      JS_PROP_CONFIGURABLE);
}

void js_builtin_add(JsRuntime *rt, JsObject *obj, const char *name,
                    JsNativeFn fn, int is_constructor) {
    JsObject *f = js_native_function_new(rt, name, fn, is_constructor);
    if (!f) return;
    js_obj_define(rt, obj, S(rt, name), js_object_val(f),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
}

void js_builtin_getter(JsRuntime *rt, JsObject *obj, const char *name,
                       JsNativeFn fn) {
    JsObject *f = js_native_function_new(rt, name, fn, 0);
    if (!f) return;
    js_obj_define_accessor(rt, obj, S(rt, name), js_object_val(f),
                           js_undefined(), 0);
}

static JsValue arg_at(int argc, JsValue *argv, int i) {
    return (i < argc) ? argv[i] : js_undefined();
}

static JsObject *this_obj(JsRuntime *rt, JsValue thisv) {
    if (thisv.type == JS_OBJ) return thisv.u.o;
    return js_to_object(rt, thisv);
}

static JsString *this_str(JsRuntime *rt, JsValue thisv) {
    if (thisv.type == JS_STR) return thisv.u.s;
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
        thisv.u.o->primitive.type == JS_STR) {
        return thisv.u.o->primitive.u.s;
    }
    return js_to_string(rt, thisv);
}

static uint32_t obj_len(JsRuntime *rt, JsObject *o) {
    JsValue lv = js_obj_get(rt, o, rt->str_length);
    double d = js_to_number(lv);
    if (!(d > 0)) return 0;
    if (d > 4294967295.0) return 4294967295u;
    return (uint32_t)d;
}

static JsString *index_key(JsRuntime *rt, uint32_t i) {
    char buf[16];
    int p = 0;
    char tmp[12];
    int q = 0;
    uint32_t x = i;
    if (x == 0) tmp[q++] = '0';
    while (x > 0) { tmp[q++] = (char)('0' + (x % 10)); x /= 10; }
    while (q > 0) buf[p++] = tmp[--q];
    buf[p] = '\0';
    return S(rt, buf);
}

static JsValue idx_get(JsRuntime *rt, JsObject *o, uint32_t i) {
    return js_obj_get(rt, o, index_key(rt, i));
}

static void idx_set(JsRuntime *rt, JsObject *o, uint32_t i, JsValue v) {
    js_obj_set(rt, o, index_key(rt, i), v);
}

static int is_array_obj(JsObject *o) {
    return o && o->kind == JS_OBJ_ARRAY;
}

static JsObject *new_array(JsRuntime *rt, uint32_t cap) {
    return js_array_new(rt, rt->array_proto, cap);
}

static void array_push(JsRuntime *rt, JsObject *a, JsValue v) {
    js_array_push(rt, a, v);
}

static double to_int_d(JsValue v, double def) {
    double d = js_to_number(v);
    if (!(d == d)) return def;
    return js_trunc_d(d);
}

static int str_equal_ascii(JsString *s, const char *ascii) {
    if (!s) return ascii[0] == '\0';
    int n = 0;
    while (ascii[n]) n++;
    if ((int)s->len != n) return 0;
    for (int i = 0; i < n; i++) {
        if (s->data[i] != (uint16_t)ascii[i]) return 0;
    }
    return 1;
}

static int string_find(JsString *hay, JsString *needle, uint32_t from) {
    if (!hay || !needle) return -1;
    if (needle->len == 0) return (int)(from <= hay->len ? from : hay->len);
    if (hay->len < needle->len) return -1;
    for (uint32_t i = from; i + needle->len <= hay->len; i++) {
        uint32_t k = 0;
        while (k < needle->len && hay->data[i + k] == needle->data[k]) k++;
        if (k == needle->len) return (int)i;
    }
    return -1;
}

static JsString *substr_units(JsRuntime *rt, JsString *s, uint32_t start,
                              uint32_t count) {
    if (!s) return rt->str_empty;
    if (start > s->len) start = s->len;
    if (count > s->len - start) count = s->len - start;
    return js_string_from_utf16(rt, s->data + start, count);
}

JsValue js_call_method(JsRuntime *rt, JsValue obj, const char *name,
                       int argc, JsValue *argv) {
    JsObject *o = js_to_object(rt, obj);
    if (!o) return js_undefined();

    JsString *key = S(rt, name);
    JsValue fn = js_obj_get(rt, o, key);
    if (!js_is_callable(fn)) {
        if (!rt->has_exception) {
            js_throw_type(rt, "Method is not a function");
        }
        return js_undefined();
    }
    return js_call(rt, fn, obj, argc, argv);
}

/* ============================================================
 * console / 全局函数
 * ============================================================ */

int js_value_to_display(JsRuntime *rt, JsValue v, char *out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = '\0';

    if (v.type == JS_STR) {
        return js_string_to_utf8(v.u.s, out, cap);
    }
    if (v.type == JS_NUM) {
        char buf[64];
        js_number_to_chars(v.u.n, buf, (int)sizeof(buf));
        int i = 0;
        while (buf[i] && i < cap - 1) { out[i] = buf[i]; i++; }
        out[i] = '\0';
        return i;
    }
    if (v.type == JS_BOOL) {
        const char *s = v.u.b ? "true" : "false";
        int i = 0;
        while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return i;
    }
    if (v.type == JS_UNDEF) {
        const char *s = "undefined";
        int i = 0;
        while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return i;
    }
    if (v.type == JS_NULL) {
        const char *s = "null";
        int i = 0;
        while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return i;
    }

    /* 对象 */
    JsObject *o = v.u.o;
    if (!o) return 0;

    if (o->kind == JS_OBJ_ARRAY) {
        int p = 0;
        if (p < cap - 1) out[p++] = '[';
        for (uint32_t i = 0; i < o->length; i++) {
            if (i > 0 && p < cap - 2) {
                out[p++] = ',';
                out[p++] = ' ';
            }
            JsValue e = js_array_get(rt, o, i);
            char tmp[128];
            js_value_to_display(rt, e, tmp, (int)sizeof(tmp));
            for (int k = 0; tmp[k] && p < cap - 1; k++) out[p++] = tmp[k];
        }
        if (p < cap - 1) out[p++] = ']';
        out[p] = '\0';
        return p;
    }

    if (o->kind == JS_OBJ_FUNCTION) {
        const char *pre = "function ";
        int p = 0;
        for (int i = 0; pre[i] && p < cap - 1; i++) out[p++] = pre[i];
        if (o->fn && o->fn->name) {
            char nm[96];
            js_string_to_utf8(o->fn->name, nm, (int)sizeof(nm));
            for (int i = 0; nm[i] && p < cap - 1; i++) out[p++] = nm[i];
        }
        out[p] = '\0';
        return p;
    }

    if (o->kind == JS_OBJ_DATE) {
        const char *s = "[Date]";
        int i = 0;
        while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return i;
    }

    if (o->kind == JS_OBJ_REGEXP) {
        const char *s = "[RegExp]";
        int i = 0;
        while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
        out[i] = '\0';
        return i;
    }

    /* 其它对象：尝试 toString */
    {
        JsValue fn = js_obj_get(rt, o, rt->str_toString);
        if (js_is_callable(fn)) {
            JsValue r = js_call(rt, fn, v, 0, 0);
            if (!rt->has_exception && r.type == JS_STR) {
                return js_string_to_utf8(r.u.s, out, cap);
            }
            if (rt->has_exception) js_take_exception(rt);
        }
    }

    const char *s = "[object Object]";
    int i = 0;
    while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
    out[i] = '\0';
    return i;
}

static JsValue console_write(JsRuntime *rt, int argc, JsValue *argv) {
    char line[1024];
    int p = 0;

    for (int i = 0; i < argc; i++) {
        if (i > 0 && p < (int)sizeof(line) - 1) line[p++] = ' ';
        char tmp[512];
        js_value_to_display(rt, argv[i], tmp, (int)sizeof(tmp));
        for (int k = 0; tmp[k] && p < (int)sizeof(line) - 1; k++) {
            line[p++] = tmp[k];
        }
    }
    line[p++] = '\n';
    line[p] = '\0';

    js_host_console(line);
    return js_undefined();
}

static JsValue console_log_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    return console_write(rt, argc, argv);
}

static JsValue alert_native(JsRuntime *rt, JsValue thisv, int argc,
                            JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    char text[512];
    js_value_to_display(rt, arg_at(argc, argv, 0), text, (int)sizeof(text));
    js_host_alert(text);
    return js_undefined();
}

static JsValue confirm_native(JsRuntime *rt, JsValue thisv, int argc,
                              JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    char text[512];
    js_value_to_display(rt, arg_at(argc, argv, 0), text, (int)sizeof(text));
    return js_bool(js_host_confirm(text));
}

static JsValue prompt_native(JsRuntime *rt, JsValue thisv, int argc,
                             JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    char text[512];
    char def[256];
    js_value_to_display(rt, arg_at(argc, argv, 0), text, (int)sizeof(text));
    js_value_to_display(rt, arg_at(argc, argv, 1), def, (int)sizeof(def));
    const char *r = js_host_prompt(text, def);
    if (!r) return js_null();
    return js_string_val(S(rt, r));
}

/* ---------------- 定时器 ---------------- */

static JsValue set_timer(JsRuntime *rt, int argc, JsValue *argv, int repeat) {
    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Timer callback must be a function");
        return js_undefined();
    }

    double delay = js_to_number(arg_at(argc, argv, 1));
    if (!(delay >= 0)) delay = 0;
    if (delay > 2147483647.0) delay = 2147483647.0;

    JsTimer *t = (JsTimer *)js_allocz(rt, (uint32_t)sizeof(JsTimer));
    if (!t) return js_undefined();

    t->id = ++rt->next_timer_id;
    t->due = rt->now_ms + (uint32_t)delay;
    t->repeat = repeat;
    t->fn = fn;

    int nargs = argc > 2 ? argc - 2 : 0;
    if (nargs > 0) {
        t->args = (JsValue *)js_allocz(rt, (uint32_t)nargs *
                                            (uint32_t)sizeof(JsValue));
        if (t->args) {
            for (int i = 0; i < nargs; i++) t->args[i] = argv[i + 2];
            t->argc = nargs;
        }
    }

    t->next = rt->timers;
    rt->timers = t;

    return js_number((double)t->id);
}

static JsValue set_timeout_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    return set_timer(rt, argc, argv, 0);
}

static JsValue set_interval_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    return set_timer(rt, argc, argv, 1);
}

static JsValue clear_timer_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    uint32_t id = (uint32_t)to_int_d(arg_at(argc, argv, 0), 0);
    JsTimer *t = rt->timers;
    while (t) {
        if (t->id == id) {
            t->cancelled = 1;
            break;
        }
        t = t->next;
    }
    return js_undefined();
}

static void timer_remove(JsRuntime *rt, JsTimer *target) {
    JsTimer *prev = 0;
    JsTimer *cur = rt->timers;
    while (cur) {
        if (cur == target) {
            if (prev) prev->next = cur->next;
            else rt->timers = cur->next;
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

void js_tick(JsRuntime *rt, uint32_t now_ms) {
    if (!rt) return;
    rt->now_ms = now_ms;

    for (;;) {
        JsTimer *due = 0;
        for (JsTimer *t = rt->timers; t; t = t->next) {
            if (t->cancelled) continue;
            if ((int32_t)(t->due - now_ms) <= 0) {
                due = t;
                break;
            }
        }
        if (!due) break;

        JsTimer t = *due;
        timer_remove(rt, due);

        if (t.repeat) {
            JsTimer *nt = (JsTimer *)js_allocz(rt, (uint32_t)sizeof(JsTimer));
            if (nt) {
                *nt = t;
                nt->due = now_ms + 16u;
                nt->next = rt->timers;
                rt->timers = nt;
            }
        }

        js_call(rt, t.fn, js_object_val(rt->global), t.argc, t.args);
        if (rt->has_exception) {
            char text[256];
            js_value_to_display(rt, js_take_exception(rt), text,
                                (int)sizeof(text));
            JS_LOG("Uncaught (in timer): ");
            JS_LOG(text);
            JS_LOG("\n");
        }
        js_run_jobs(rt);
    }

    js_run_jobs(rt);
}

int js_has_pending_timers(JsRuntime *rt) {
    if (!rt) return 0;
    for (JsTimer *t = rt->timers; t; t = t->next) {
        if (!t->cancelled) return 1;
    }
    return rt->jobs_head != 0;
}

/* ---------------- 全局函数 ---------------- */

static JsValue parse_int_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsString *s = js_to_string(rt, arg_at(argc, argv, 0));
    int radix = (int)to_int_d(arg_at(argc, argv, 1), 0);
    if (radix != 0 && (radix < 2 || radix > 36)) return js_number(0.0 / 0.0);

    uint32_t used = 0;
    int ok = 0;
    double v = js_parse_int_prefix(s->data, s->len, radix, &used, &ok);
    (void)used;
    if (!ok) return js_number(0.0 / 0.0);
    return js_number(v);
}

static JsValue parse_float_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsString *s = js_to_string(rt, arg_at(argc, argv, 0));
    uint32_t used = 0;
    int ok = 0;
    double v = js_parse_float_prefix(s->data, s->len, &used, &ok);
    (void)used;
    if (!ok) return js_number(0.0 / 0.0);
    return js_number(v);
}

static JsValue is_nan_native(JsRuntime *rt, JsValue thisv, int argc,
                             JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    (void)rt;
    double d = js_to_number(arg_at(argc, argv, 0));
    return js_bool(!(d == d));
}

static JsValue is_finite_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    double d = js_to_number(arg_at(argc, argv, 0));
    if (!(d == d)) return js_bool(0);
    if (d > 1.7976931348623157e308 || d < -1.7976931348623157e308) {
        return js_bool(0);
    }
    return js_bool(1);
}

/* ---------------- URI 编码 ---------------- */

static int uri_unreserved(int c, int component) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9')) {
        return 1;
    }
    if (c == '-' || c == '_' || c == '.' || c == '!' || c == '~' ||
        c == '*' || c == '\'' || c == '(' || c == ')') {
        return 1;
    }
    if (!component && (c == ';' || c == '/' || c == '?' || c == ':' ||
                       c == '@' || c == '&' || c == '=' || c == '+' ||
                       c == '$' || c == ',' || c == '#')) {
        return 1;
    }
    return 0;
}

static JsValue uri_encode(JsRuntime *rt, int argc, JsValue *argv, int component) {
    JsString *s = js_to_string(rt, arg_at(argc, argv, 0));
    char *utf8 = (char *)js_alloc(rt, s->len * 4u + 8u);
    if (!utf8) return js_undefined();
    int n = js_string_to_utf8(s, utf8, (int)(s->len * 4u + 8u));

    char *out = (char *)js_alloc(rt, (uint32_t)n * 3u + 8u);
    if (!out) return js_undefined();

    static const char hex[] = "0123456789ABCDEF";
    int p = 0;
    for (int i = 0; i < n; i++) {
        int c = (uint8_t)utf8[i];
        if (uri_unreserved(c, component)) {
            out[p++] = (char)c;
        } else {
            out[p++] = '%';
            out[p++] = hex[(c >> 4) & 15];
            out[p++] = hex[c & 15];
        }
    }
    out[p] = '\0';

    return js_string_val(js_string_new_utf8(rt, out, p));
}

static JsValue encode_uri_component_native(JsRuntime *rt, JsValue thisv,
                                           int argc, JsValue *argv,
                                           int constructing) {
    (void)thisv;
    (void)constructing;
    return uri_encode(rt, argc, argv, 1);
}

static JsValue encode_uri_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    return uri_encode(rt, argc, argv, 0);
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static JsValue uri_decode(JsRuntime *rt, int argc, JsValue *argv) {
    JsString *s = js_to_string(rt, arg_at(argc, argv, 0));
    char *utf8 = (char *)js_alloc(rt, s->len * 4u + 8u);
    if (!utf8) return js_undefined();

    int p = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t c = s->data[i];
        if (c == '%' && i + 2 < s->len) {
            int h1 = hex_digit(s->data[i + 1]);
            int h2 = hex_digit(s->data[i + 2]);
            if (h1 < 0 || h2 < 0) {
                js_throw_uri(rt, "URI malformed");
                return js_undefined();
            }
            utf8[p++] = (char)((h1 << 4) | h2);
            i += 2;
        } else if (c < 0x80u) {
            utf8[p++] = (char)c;
        } else {
            char tmp[4];
            uint32_t cp = c;
            if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < s->len) {
                uint32_t lo = s->data[i + 1];
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    i++;
                }
            }
            int n = 0;
            if (cp < 0x800u) {
                tmp[n++] = (char)(0xC0u | (cp >> 6));
                tmp[n++] = (char)(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                tmp[n++] = (char)(0xE0u | (cp >> 12));
                tmp[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                tmp[n++] = (char)(0x80u | (cp & 0x3Fu));
            } else {
                tmp[n++] = (char)(0xF0u | (cp >> 18));
                tmp[n++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
                tmp[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                tmp[n++] = (char)(0x80u | (cp & 0x3Fu));
            }
            for (int k = 0; k < n; k++) utf8[p++] = tmp[k];
        }
    }

    return js_string_val(js_string_new_utf8(rt, utf8, p));
}

static JsValue decode_uri_component_native(JsRuntime *rt, JsValue thisv,
                                           int argc, JsValue *argv,
                                           int constructing) {
    (void)thisv;
    (void)constructing;
    return uri_decode(rt, argc, argv);
}

static JsValue decode_uri_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    return uri_decode(rt, argc, argv);
}

static JsValue eval_native(JsRuntime *rt, JsValue thisv, int argc,
                           JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_STR) return v;

    char *src = js_string_dup_utf8(rt, v.u.s);
    if (!src) return js_undefined();

    JsNode *prog = js_parse_program(rt, src, v.u.s->len);
    if (!prog) {
        js_throw_syntax(rt, js_parse_error(rt));
        return js_undefined();
    }
    JsResult r = js_exec_program(rt, prog);
    if (r.status == JS_RES_THROW) {
        if (!rt->has_exception) js_throw(rt, r.value);
        return js_undefined();
    }
    return r.value;
}

/* ============================================================
 * Object
 * ============================================================ */

static JsValue object_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    JsValue v = arg_at(argc, argv, 0);
    if (v.type == JS_UNDEF || v.type == JS_NULL) {
        return js_object_val(js_object_new(rt, rt->object_proto));
    }
    if (v.type == JS_OBJ) return v;
    return js_object_val(js_to_object(rt, v));
}

static JsValue object_keys_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    JsObject *o = js_to_object(rt, v);
    if (!o) return js_undefined();

    JsObject *arr = new_array(rt, 8);

    if (is_array_obj(o)) {
        for (uint32_t i = 0; i < o->length; i++) {
            array_push(rt, arr, js_string_val(index_key(rt, i)));
        }
    }

    for (uint32_t i = 0; i < o->nprops; i++) {
        if (!o->props[i].enumerable) continue;
        array_push(rt, arr, js_string_val(o->props[i].key));
    }
    return js_object_val(arr);
}

static JsValue object_values_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    JsObject *o = js_to_object(rt, v);
    if (!o) return js_undefined();

    JsObject *arr = new_array(rt, 8);

    if (is_array_obj(o)) {
        for (uint32_t i = 0; i < o->length; i++) {
            array_push(rt, arr, js_array_get(rt, o, i));
        }
    }

    for (uint32_t i = 0; i < o->nprops; i++) {
        if (!o->props[i].enumerable) continue;
        array_push(rt, arr, js_obj_get(rt, o, o->props[i].key));
    }
    return js_object_val(arr);
}

static JsValue object_entries_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    JsObject *o = js_to_object(rt, v);
    if (!o) return js_undefined();

    JsObject *arr = new_array(rt, 8);

    for (uint32_t i = 0; i < o->nprops; i++) {
        if (!o->props[i].enumerable) continue;
        JsObject *pair = new_array(rt, 2);
        array_push(rt, pair, js_string_val(o->props[i].key));
        array_push(rt, pair, js_obj_get(rt, o, o->props[i].key));
        array_push(rt, arr, js_object_val(pair));
    }
    return js_object_val(arr);
}

static JsValue object_assign_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue tv = arg_at(argc, argv, 0);
    JsObject *target = js_to_object(rt, tv);
    if (!target) return js_undefined();

    for (int i = 1; i < argc; i++) {
        if (argv[i].type != JS_OBJ) continue;
        JsObject *src = argv[i].u.o;
        for (uint32_t k = 0; k < src->nprops; k++) {
            if (!src->props[k].enumerable) continue;
            js_obj_set(rt, target, src->props[k].key,
                       js_obj_get(rt, src, src->props[k].key));
        }
    }
    return js_object_val(target);
}

static JsValue object_create_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue pv = arg_at(argc, argv, 0);
    if (pv.type != JS_OBJ && pv.type != JS_NULL) {
        js_throw_type(rt, "Object prototype may only be an object or null");
        return js_undefined();
    }

    JsObject *o = js_object_new(rt, pv.type == JS_OBJ ? pv.u.o : 0);
    if (!o) return js_undefined();

    JsValue props = arg_at(argc, argv, 1);
    if (props.type == JS_OBJ) {
        JsObject *pd = props.u.o;
        for (uint32_t i = 0; i < pd->nprops; i++) {
            if (!pd->props[i].enumerable) continue;
            js_obj_define_property(rt, o, pd->props[i].key,
                                   js_obj_get(rt, pd, pd->props[i].key));
        }
    }
    return js_object_val(o);
}

static JsValue object_get_proto_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    JsObject *o = js_to_object(rt, v);
    if (!o) return js_undefined();
    if (!o->proto) return js_null();
    return js_object_val(o->proto);
}

static JsValue object_set_proto_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue ov = arg_at(argc, argv, 0);
    JsValue pv = arg_at(argc, argv, 1);
    if (ov.type != JS_OBJ) {
        js_throw_type(rt, "Object.setPrototypeOf target must be an object");
        return js_undefined();
    }
    if (pv.type != JS_OBJ && pv.type != JS_NULL) {
        js_throw_type(rt, "Prototype must be an object or null");
        return js_undefined();
    }
    ov.u.o->proto = pv.type == JS_OBJ ? pv.u.o : 0;
    return ov;
}

static JsValue object_get_own_names(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsObject *o = js_to_object(rt, arg_at(argc, argv, 0));
    if (!o) return js_undefined();

    JsObject *arr = new_array(rt, 8);
    if (is_array_obj(o)) {
        for (uint32_t i = 0; i < o->length; i++) {
            array_push(rt, arr, js_string_val(index_key(rt, i)));
        }
        array_push(rt, arr, js_string_val(rt->str_length));
    }
    for (uint32_t i = 0; i < o->nprops; i++) {
        array_push(rt, arr, js_string_val(o->props[i].key));
    }
    return js_object_val(arr);
}

static JsValue object_define_prop_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue ov = arg_at(argc, argv, 0);
    JsValue kv = arg_at(argc, argv, 1);
    JsValue dv = arg_at(argc, argv, 2);

    if (ov.type != JS_OBJ) {
        js_throw_type(rt, "Object.defineProperty requires an object");
        return js_undefined();
    }

    JsValue key = js_to_property_key(rt, kv);
    if (rt->has_exception) return js_undefined();

    if (!js_obj_define_property(rt, ov.u.o, key.u.s, dv)) return js_undefined();
    return ov;
}

static JsValue object_freeze_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_OBJ) return v;
    JsObject *o = v.u.o;
    for (uint32_t i = 0; i < o->nprops; i++) {
        o->props[i].writable = 0;
        o->props[i].configurable = 0;
    }
    o->extensible = 0;
    return v;
}

static JsValue object_is_frozen_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    (void)rt;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_OBJ) return js_bool(1);
    return js_bool(v.u.o->extensible == 0);
}

static JsValue object_is_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    (void)rt;
    return js_bool(js_same_value(arg_at(argc, argv, 0),
                                 arg_at(argc, argv, 1)));
}

static JsValue object_has_own_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue kv = js_to_property_key(rt, arg_at(argc, argv, 0));
    if (rt->has_exception) return js_undefined();

    JsValue tmp;
    return js_bool(js_obj_get_own(rt, o, kv.u.s, &tmp));
}

static JsValue object_is_proto_of_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_OBJ || thisv.type != JS_OBJ) return js_bool(0);

    JsObject *target = v.u.o;
    JsObject *cur = target->proto;
    while (cur) {
        if (cur == thisv.u.o) return js_bool(1);
        cur = cur->proto;
    }
    (void)rt;
    return js_bool(0);
}

static JsValue object_prop_enum_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue kv = js_to_property_key(rt, arg_at(argc, argv, 0));
    if (rt->has_exception) return js_undefined();

    JsProp *p = js_obj_find_own(o, kv.u.s);
    if (!p) return js_bool(0);
    return js_bool(p->enumerable);
}

static JsValue object_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;

    const char *tag = "Object";
    if (thisv.type == JS_UNDEF) tag = "Undefined";
    else if (thisv.type == JS_NULL) tag = "Null";
    else if (thisv.type == JS_OBJ) {
        JsObject *o = thisv.u.o;
        switch (o->kind) {
        case JS_OBJ_ARRAY: tag = "Array"; break;
        case JS_OBJ_FUNCTION: tag = "Function"; break;
        case JS_OBJ_DATE: tag = "Date"; break;
        case JS_OBJ_REGEXP: tag = "RegExp"; break;
        case JS_OBJ_ERROR: tag = "Error"; break;
        case JS_OBJ_ELEMENT: tag = "HTMLElement"; break;
        case JS_OBJ_DOCUMENT: tag = "HTMLDocument"; break;
        case JS_OBJ_PROMISE: tag = "Promise"; break;
        default: tag = "Object"; break;
        }
    }

    char buf[64];
    int p = 0;
    const char *pre = "[object ";
    for (int i = 0; pre[i]; i++) buf[p++] = pre[i];
    for (int i = 0; tag[i]; i++) buf[p++] = tag[i];
    buf[p++] = ']';
    buf[p] = '\0';
    return js_string_val(S(rt, buf));
}

static JsValue object_value_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)rt;
    (void)argc;
    (void)argv;
    (void)constructing;
    return thisv;
}

/* ============================================================
 * Function
 * ============================================================ */

static JsValue function_call_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    if (!js_is_callable(thisv)) {
        js_throw_type(rt, "Function.prototype.call called on non-function");
        return js_undefined();
    }
    JsValue this_arg = arg_at(argc, argv, 0);
    return js_call(rt, thisv, this_arg,
                   argc > 1 ? argc - 1 : 0, argc > 1 ? argv + 1 : 0);
}

static JsValue function_apply_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    if (!js_is_callable(thisv)) {
        js_throw_type(rt, "Function.prototype.apply called on non-function");
        return js_undefined();
    }

    JsValue this_arg = arg_at(argc, argv, 0);
    JsValue list = arg_at(argc, argv, 1);

    if (list.type == JS_UNDEF || list.type == JS_NULL) {
        return js_call(rt, thisv, this_arg, 0, 0);
    }

    JsObject *lo = js_to_object(rt, list);
    if (!lo) return js_undefined();

    if (lo->kind == JS_OBJ_ARRAY) {
        return js_call(rt, thisv, this_arg, (int)lo->length, lo->elems);
    }

    uint32_t n = obj_len(rt, lo);
    JsValue *args = (JsValue *)js_allocz(rt,
                                         (uint32_t)(n ? n : 1) *
                                             (uint32_t)sizeof(JsValue));
    if (!args) return js_undefined();
    for (uint32_t i = 0; i < n; i++) args[i] = idx_get(rt, lo, i);
    return js_call(rt, thisv, this_arg, (int)n, args);
}

struct BoundInfo {
    JsValue target;
    JsValue thisv;
    JsValue *args;
    int argc;
};

static JsValue bound_function_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    struct BoundInfo *bi = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        bi = (struct BoundInfo *)rt->current_fn->fn->data;
    }
    if (!bi) return js_undefined();

    int total = bi->argc + argc;
    JsValue *args = (JsValue *)js_allocz(
        rt, (uint32_t)(total ? total : 1) * (uint32_t)sizeof(JsValue));
    if (!args) return js_undefined();

    for (int i = 0; i < bi->argc; i++) args[i] = bi->args[i];
    for (int i = 0; i < argc; i++) args[bi->argc + i] = argv[i];

    if (constructing) return js_construct(rt, bi->target, total, args);
    return js_call(rt, bi->target, bi->thisv, total, args);
}

static JsValue function_bind_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    if (!js_is_callable(thisv)) {
        js_throw_type(rt, "Function.prototype.bind called on non-function");
        return js_undefined();
    }

    JsObject *bound = js_native_function_new(rt, "bound", bound_function_native, 1);
    if (!bound) return js_undefined();

    struct BoundInfo *bi = (struct BoundInfo *)js_allocz(
        rt, (uint32_t)sizeof(struct BoundInfo));
    if (!bi) return js_undefined();

    bi->target = thisv;
    bi->thisv = arg_at(argc, argv, 0);

    int n = argc > 1 ? argc - 1 : 0;
    if (n > 0) {
        bi->args = (JsValue *)js_allocz(rt, (uint32_t)n *
                                            (uint32_t)sizeof(JsValue));
        if (bi->args) {
            for (int i = 0; i < n; i++) bi->args[i] = argv[i + 1];
            bi->argc = n;
        }
    }

    bound->fn->data = bi;
    return js_object_val(bound);
}

static JsValue function_to_string_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;

    char buf[160];
    int p = 0;
    const char *pre = "function ";
    for (int i = 0; pre[i]; i++) buf[p++] = pre[i];

    if (thisv.type == JS_OBJ && thisv.u.o->fn && thisv.u.o->fn->name) {
        char nm[96];
        js_string_to_utf8(thisv.u.o->fn->name, nm, (int)sizeof(nm));
        for (int i = 0; nm[i] && p < (int)sizeof(buf) - 8; i++) buf[p++] = nm[i];
    }
    const char *post = "() { [native code] }";
    for (int i = 0; post[i]; i++) buf[p++] = post[i];
    buf[p] = '\0';
    return js_string_val(S(rt, buf));
}

static JsValue function_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    /* Function("a", "b", "return a+b") 动态构造函数 */
    if (argc == 0) {
        JsObject *f = js_native_function_new(rt, "anonymous", 0, 0);
        return js_object_val(f);
    }

    char body[2048];
    int p = 0;
    const char *head = "function anonymous(";
    for (int i = 0; head[i] && p < (int)sizeof(body) - 1; i++) {
        body[p++] = head[i];
    }
    for (int i = 0; i < argc - 1; i++) {
        if (i > 0 && p < (int)sizeof(body) - 1) body[p++] = ',';
        char nm[128];
        js_string_to_utf8(js_to_string(rt, argv[i]), nm, (int)sizeof(nm));
        for (int k = 0; nm[k] && p < (int)sizeof(body) - 1; k++) body[p++] = nm[k];
    }
    const char *mid = ") {\n";
    for (int i = 0; mid[i] && p < (int)sizeof(body) - 1; i++) body[p++] = mid[i];
    {
        char src[1600];
        js_string_to_utf8(js_to_string(rt, argv[argc - 1]), src,
                          (int)sizeof(src));
        for (int i = 0; src[i] && p < (int)sizeof(body) - 8; i++) body[p++] = src[i];
    }
    body[p++] = '\n';
    body[p++] = '}';
    body[p] = '\0';

    JsNode *prog = js_parse_program(rt, body, (uint32_t)p);
    if (!prog) {
        js_throw_syntax(rt, js_parse_error(rt));
        return js_undefined();
    }
    JsResult r = js_exec_program(rt, prog);
    if (r.status == JS_RES_THROW) {
        if (!rt->has_exception) js_throw(rt, r.value);
        return js_undefined();
    }
    return r.value;
}

/* ============================================================
 * Array
 * ============================================================ */

static JsValue array_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;

    if (argc == 1 && argv[0].type == JS_NUM) {
        double d = argv[0].u.n;
        if (!(d >= 0) || d > 4294967295.0 || js_trunc_d(d) != d) {
            js_throw_range(rt, "Invalid array length");
            return js_undefined();
        }
        JsObject *a = new_array(rt, (uint32_t)d);
        if (a) js_array_set_length(rt, a, (uint32_t)d);
        return js_object_val(a);
    }

    JsObject *a = new_array(rt, (uint32_t)(argc > 0 ? argc : 1));
    for (int i = 0; i < argc; i++) array_push(rt, a, argv[i]);
    (void)constructing;
    return js_object_val(a);
}

static JsValue array_is_array_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)rt;
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    return js_bool(v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY);
}

static JsValue array_from_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsValue src = arg_at(argc, argv, 0);
    JsObject *out = new_array(rt, 8);
    if (!out) return js_undefined();

    if (src.type == JS_STR) {
        for (uint32_t i = 0; i < src.u.s->len; i++) {
            array_push(rt, out, js_string_val(
                js_string_from_utf16(rt, src.u.s->data + i, 1)));
        }
    } else if (src.type == JS_OBJ) {
        uint32_t n = obj_len(rt, src.u.o);
        for (uint32_t i = 0; i < n; i++) array_push(rt, out, idx_get(rt, src.u.o, i));
    }
    return js_object_val(out);
}

static JsValue array_of_native(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    JsObject *a = new_array(rt, (uint32_t)(argc > 0 ? argc : 1));
    for (int i = 0; i < argc; i++) array_push(rt, a, argv[i]);
    return js_object_val(a);
}

static JsValue array_push_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    if (is_array_obj(o)) {
        for (int i = 0; i < argc; i++) array_push(rt, o, argv[i]);
        return js_number((double)o->length);
    }

    uint32_t n = obj_len(rt, o);
    for (int i = 0; i < argc; i++) idx_set(rt, o, n++, argv[i]);
    js_obj_set(rt, o, rt->str_length, js_number((double)n));
    return js_number((double)n);
}

static JsValue array_pop_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = is_array_obj(o) ? o->length : obj_len(rt, o);
    if (n == 0) return js_undefined();

    JsValue v = idx_get(rt, o, n - 1);
    if (is_array_obj(o)) {
        js_array_set_length(rt, o, n - 1);
    } else {
        js_obj_set(rt, o, index_key(rt, n - 1), js_undefined());
        js_obj_set(rt, o, rt->str_length, js_number((double)(n - 1)));
    }
    return v;
}

static JsValue array_shift_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    if (n == 0) return js_undefined();

    JsValue first = idx_get(rt, o, 0);
    for (uint32_t i = 1; i < n; i++) idx_set(rt, o, i - 1, idx_get(rt, o, i));
    js_obj_set(rt, o, index_key(rt, n - 1), js_undefined());
    if (is_array_obj(o)) js_array_set_length(rt, o, n - 1);
    else js_obj_set(rt, o, rt->str_length, js_number((double)(n - 1)));
    return first;
}

static JsValue array_unshift_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    for (uint32_t i = n; i > 0; i--) {
        idx_set(rt, o, i + (uint32_t)argc - 1, idx_get(rt, o, i - 1));
    }
    for (int i = 0; i < argc; i++) idx_set(rt, o, (uint32_t)i, argv[i]);
    if (is_array_obj(o)) js_array_set_length(rt, o, n + (uint32_t)argc);
    else js_obj_set(rt, o, rt->str_length,
                    js_number((double)(n + (uint32_t)argc)));
    return js_number((double)(n + (uint32_t)argc));
}

static uint32_t clamp_index(double d, uint32_t len, uint32_t def) {
    if (!(d == d)) return def;
    if (d < 0) {
        d += (double)len;
        if (d < 0) return 0;
    }
    if (d > (double)len) return len;
    return (uint32_t)d;
}

static JsValue array_slice_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    uint32_t start = clamp_index(to_int_d(arg_at(argc, argv, 0), 0), n, 0);
    uint32_t end = argc > 1 && argv[1].type != JS_UNDEF
                       ? clamp_index(to_int_d(argv[1], 0), n, n)
                       : n;
    if (end < start) end = start;

    JsObject *out = new_array(rt, end - start + 1);
    for (uint32_t i = start; i < end; i++) array_push(rt, out, idx_get(rt, o, i));
    return js_object_val(out);
}

static JsValue array_splice_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    uint32_t start = clamp_index(to_int_d(arg_at(argc, argv, 0), 0), n, 0);
    uint32_t del;
    if (argc < 2) del = n - start;
    else {
        double d = to_int_d(argv[1], 0);
        if (d < 0) d = 0;
        del = (uint32_t)d;
        if (del > n - start) del = n - start;
    }

    JsObject *removed = new_array(rt, del + 1);
    for (uint32_t i = 0; i < del; i++) array_push(rt, removed, idx_get(rt, o, start + i));

    int ins = argc > 2 ? argc - 2 : 0;

    JsValue *tail = (JsValue *)js_allocz(
        rt, (uint32_t)(n - start - del + 1) * (uint32_t)sizeof(JsValue));
    if (!tail) return js_undefined();
    for (uint32_t i = 0; i < n - start - del; i++) {
        tail[i] = idx_get(rt, o, start + del + i);
    }

    uint32_t w = start;
    for (int i = 0; i < ins; i++) idx_set(rt, o, w++, argv[2 + i]);
    for (uint32_t i = 0; i < n - start - del; i++) idx_set(rt, o, w++, tail[i]);

    uint32_t newlen = n - del + (uint32_t)ins;
    if (newlen < n) {
        for (uint32_t i = newlen; i < n; i++) {
            js_obj_delete(rt, o, index_key(rt, i));
        }
    }
    if (is_array_obj(o)) js_array_set_length(rt, o, newlen);
    else js_obj_set(rt, o, rt->str_length, js_number((double)newlen));

    return js_object_val(removed);
}

static JsValue array_concat_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *out = new_array(rt, 8);
    if (!out) return js_undefined();

    JsValue self = thisv;
    for (int i = -1; i < argc; i++) {
        JsValue v = (i < 0) ? self : argv[i];
        if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY) {
            for (uint32_t k = 0; k < v.u.o->length; k++) {
                array_push(rt, out, js_array_get(rt, v.u.o, k));
            }
        } else {
            array_push(rt, out, v);
        }
    }
    return js_object_val(out);
}

static JsValue array_join_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsString *sep = (argc > 0 && argv[0].type != JS_UNDEF)
                        ? js_to_string(rt, argv[0])
                        : S(rt, ",");

    if (is_array_obj(o)) {
        JsString *acc = rt->str_empty;
        for (uint32_t i = 0; i < o->length; i++) {
            if (i > 0) acc = js_string_concat(rt, acc, sep);
            JsValue v = js_array_get(rt, o, i);
            if (v.type == JS_UNDEF || v.type == JS_NULL) continue;
            JsString *s = js_to_string(rt, v);
            if (rt->has_exception) return js_undefined();
            acc = js_string_concat(rt, acc, s);
        }
        return js_string_val(acc);
    }

    uint32_t n = obj_len(rt, o);
    JsString *acc = rt->str_empty;
    for (uint32_t i = 0; i < n; i++) {
        if (i > 0) acc = js_string_concat(rt, acc, sep);
        JsValue v = idx_get(rt, o, i);
        if (v.type == JS_UNDEF || v.type == JS_NULL) continue;
        acc = js_string_concat(rt, acc, js_to_string(rt, v));
    }
    return js_string_val(acc);
}

static JsValue array_index_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue needle = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);
    uint32_t start = clamp_index(to_int_d(arg_at(argc, argv, 1), 0), n, 0);

    for (uint32_t i = start; i < n; i++) {
        if (js_strict_equal(idx_get(rt, o, i), needle)) {
            return js_number((double)i);
        }
    }
    return js_number(-1);
}

static JsValue array_last_index_of_native(JsRuntime *rt, JsValue thisv,
                                          int argc, JsValue *argv,
                                          int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue needle = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);
    if (n == 0) return js_number(-1);

    int64_t start = (int64_t)n - 1;
    if (argc > 1 && argv[1].type != JS_UNDEF) {
        double d = to_int_d(argv[1], 0);
        if (d < 0) start = (int64_t)n + (int64_t)d;
        else start = (int64_t)d;
    }
    if (start >= (int64_t)n) start = (int64_t)n - 1;

    for (int64_t i = start; i >= 0; i--) {
        if (js_strict_equal(idx_get(rt, o, (uint32_t)i), needle)) {
            return js_number((double)i);
        }
    }
    return js_number(-1);
}

static JsValue array_includes_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_bool(0);

    JsValue needle = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);

    for (uint32_t i = 0; i < n; i++) {
        JsValue v = idx_get(rt, o, i);
        if (js_same_value(v, needle)) return js_bool(1);
        if (v.type == JS_NUM && needle.type == JS_NUM &&
            v.u.n == v.u.n && needle.u.n == needle.u.n &&
            v.u.n == needle.u.n) {
            return js_bool(1);
        }
    }
    return js_bool(0);
}

static JsValue array_for_each_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Callback is not a function");
        return js_undefined();
    }

    uint32_t n = obj_len(rt, o);
    for (uint32_t i = 0; i < n; i++) {
        JsValue args[3];
        args[0] = idx_get(rt, o, i);
        args[1] = js_number((double)i);
        args[2] = thisv;
        js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
    }
    return js_undefined();
}

static JsValue array_map_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Callback is not a function");
        return js_undefined();
    }

    uint32_t n = obj_len(rt, o);
    JsObject *out = new_array(rt, n + 1);

    for (uint32_t i = 0; i < n; i++) {
        JsValue args[3];
        args[0] = idx_get(rt, o, i);
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        array_push(rt, out, r);
    }
    return js_object_val(out);
}

static JsValue array_filter_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Callback is not a function");
        return js_undefined();
    }

    uint32_t n = obj_len(rt, o);
    JsObject *out = new_array(rt, 8);

    for (uint32_t i = 0; i < n; i++) {
        JsValue v = idx_get(rt, o, i);
        JsValue args[3];
        args[0] = v;
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        if (js_to_boolean(r)) array_push(rt, out, v);
    }
    return js_object_val(out);
}

static JsValue array_reduce_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Callback is not a function");
        return js_undefined();
    }

    uint32_t n = obj_len(rt, o);
    uint32_t i = 0;
    JsValue acc;

    if (argc > 1) {
        acc = argv[1];
    } else {
        if (n == 0) {
            js_throw_type(rt, "Reduce of empty array with no initial value");
            return js_undefined();
        }
        acc = idx_get(rt, o, 0);
        i = 1;
    }

    for (; i < n; i++) {
        JsValue args[4];
        args[0] = acc;
        args[1] = idx_get(rt, o, i);
        args[2] = js_number((double)i);
        args[3] = thisv;
        acc = js_call(rt, fn, js_undefined(), 4, args);
        if (rt->has_exception) return js_undefined();
    }
    return acc;
}

static JsValue array_reduce_right_native(JsRuntime *rt, JsValue thisv, int argc,
                                         JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Callback is not a function");
        return js_undefined();
    }

    uint32_t n = obj_len(rt, o);
    int64_t i = (int64_t)n - 1;
    JsValue acc;

    if (argc > 1) {
        acc = argv[1];
    } else {
        if (n == 0) {
            js_throw_type(rt, "Reduce of empty array with no initial value");
            return js_undefined();
        }
        acc = idx_get(rt, o, n - 1);
        i = (int64_t)n - 2;
    }

    for (; i >= 0; i--) {
        JsValue args[4];
        args[0] = acc;
        args[1] = idx_get(rt, o, (uint32_t)i);
        args[2] = js_number((double)i);
        args[3] = thisv;
        acc = js_call(rt, fn, js_undefined(), 4, args);
        if (rt->has_exception) return js_undefined();
    }
    return acc;
}

static JsValue array_some_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_bool(0);

    JsValue fn = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);

    for (uint32_t i = 0; i < n; i++) {
        JsValue args[3];
        args[0] = idx_get(rt, o, i);
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        if (js_to_boolean(r)) return js_bool(1);
    }
    return js_bool(0);
}

static JsValue array_every_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_bool(1);

    JsValue fn = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);

    for (uint32_t i = 0; i < n; i++) {
        JsValue args[3];
        args[0] = idx_get(rt, o, i);
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        if (!js_to_boolean(r)) return js_bool(0);
    }
    return js_bool(1);
}

static JsValue array_find_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue fn = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);

    for (uint32_t i = 0; i < n; i++) {
        JsValue v = idx_get(rt, o, i);
        JsValue args[3];
        args[0] = v;
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        if (js_to_boolean(r)) return v;
    }
    return js_undefined();
}

static JsValue array_find_index_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_number(-1);

    JsValue fn = arg_at(argc, argv, 0);
    uint32_t n = obj_len(rt, o);

    for (uint32_t i = 0; i < n; i++) {
        JsValue args[3];
        args[0] = idx_get(rt, o, i);
        args[1] = js_number((double)i);
        args[2] = thisv;
        JsValue r = js_call(rt, fn, js_undefined(), 3, args);
        if (rt->has_exception) return js_undefined();
        if (js_to_boolean(r)) return js_number((double)i);
    }
    return js_number(-1);
}

static int default_compare(JsRuntime *rt, JsValue a, JsValue b) {
    JsString *sa = js_to_string(rt, a);
    JsString *sb = js_to_string(rt, b);
    if (rt->has_exception) return 0;
    return js_string_cmp(sa, sb);
}

static JsValue array_sort_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    JsValue fn = arg_at(argc, argv, 0);
    int has_fn = js_is_callable(fn);

    /* 插入排序（稳定；n 很大时截断，避免极端耗时） */
    if (n > 4096) n = 4096;

    for (uint32_t i = 1; i < n; i++) {
        JsValue key = idx_get(rt, o, i);
        int64_t j = (int64_t)i - 1;

        while (j >= 0) {
            JsValue prev = idx_get(rt, o, (uint32_t)j);
            int cmp;
            if (has_fn) {
                JsValue args[2];
                args[0] = prev;
                args[1] = key;
                JsValue r = js_call(rt, fn, js_undefined(), 2, args);
                if (rt->has_exception) return js_undefined();
                cmp = (int)to_int_d(r, 0);
            } else {
                cmp = default_compare(rt, prev, key);
            }
            if (cmp <= 0) break;
            idx_set(rt, o, (uint32_t)(j + 1), prev);
            j--;
        }
        idx_set(rt, o, (uint32_t)(j + 1), key);
    }

    return thisv;
}

static JsValue array_reverse_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    for (uint32_t i = 0; i < n / 2; i++) {
        JsValue a = idx_get(rt, o, i);
        JsValue b = idx_get(rt, o, n - 1 - i);
        idx_set(rt, o, i, b);
        idx_set(rt, o, n - 1 - i, a);
    }
    return thisv;
}

static JsValue array_fill_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    JsValue v = arg_at(argc, argv, 0);
    uint32_t start = clamp_index(to_int_d(arg_at(argc, argv, 1), 0), n, 0);
    uint32_t end = argc > 2 ? clamp_index(to_int_d(argv[2], 0), n, n) : n;

    for (uint32_t i = start; i < end; i++) idx_set(rt, o, i, v);
    return thisv;
}

static JsValue array_flat_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    int depth = argc > 0 ? (int)to_int_d(argv[0], 1) : 1;
    JsObject *out = new_array(rt, 8);

    for (uint32_t i = 0; i < o->length; i++) {
        JsValue v = js_array_get(rt, o, i);
        if (depth > 0 && v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY) {
            for (uint32_t k = 0; k < v.u.o->length; k++) {
                array_push(rt, out, js_array_get(rt, v.u.o, k));
            }
        } else {
            array_push(rt, out, v);
        }
    }
    return js_object_val(out);
}

static JsValue array_at_native(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    uint32_t n = obj_len(rt, o);
    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0) d += (double)n;
    if (d < 0 || d >= (double)n) return js_undefined();
    return idx_get(rt, o, (uint32_t)d);
}

static JsValue array_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)thisv;
    (void)argc;
    (void)argv;
    (void)constructing;
    return js_call_method(rt, thisv, "join", 0, 0);
}

/* ============================================================
 * String
 * ============================================================ */

static JsValue string_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    JsString *s = argc > 0 ? js_to_string(rt, argv[0]) : rt->str_empty;

    if (!constructing) return js_string_val(s);

    JsObject *o = js_object_new(rt, rt->string_proto);
    if (!o) return js_undefined();
    o->kind = JS_OBJ_BOXED;
    o->primitive = js_string_val(s);
    return js_object_val(o);
}

static JsValue string_from_char_code_native(JsRuntime *rt, JsValue thisv,
                                            int argc, JsValue *argv,
                                            int constructing) {
    (void)thisv;
    (void)constructing;
    uint16_t *buf = (uint16_t *)js_allocz(
        rt, (uint32_t)(argc > 0 ? argc : 1) * 2u);
    if (!buf) return js_undefined();

    for (int i = 0; i < argc; i++) {
        buf[i] = (uint16_t)((uint32_t)to_int_d(argv[i], 0) & 0xFFFFu);
    }
    return js_string_val(js_string_from_utf16(rt, buf, (uint32_t)argc));
}

static JsValue string_from_code_point_native(JsRuntime *rt, JsValue thisv,
                                             int argc, JsValue *argv,
                                             int constructing) {
    (void)thisv;
    (void)constructing;
    uint16_t *buf = (uint16_t *)js_allocz(
        rt, (uint32_t)(argc > 0 ? argc : 1) * 2u + 2u);
    if (!buf) return js_undefined();

    uint32_t out = 0;
    for (int i = 0; i < argc; i++) {
        double d = js_to_number(argv[i]);
        if (!(d >= 0) || d > 0x10FFFF || js_trunc_d(d) != d) {
            js_throw_range(rt, "Invalid code point");
            return js_undefined();
        }
        uint32_t cp = (uint32_t)d;
        if (cp > 0xFFFFu) {
            cp -= 0x10000u;
            buf[out++] = (uint16_t)(0xD800u + (cp >> 10));
            buf[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
        } else {
            buf[out++] = (uint16_t)cp;
        }
    }
    return js_string_val(js_string_from_utf16(rt, buf, out));
}

static JsValue string_value_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_STR) return thisv;
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
        thisv.u.o->primitive.type == JS_STR) {
        return thisv.u.o->primitive;
    }
    js_throw_type(rt, "String.prototype.valueOf called on incompatible value");
    return js_undefined();
}

static JsValue string_char_at_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0 || d >= (double)s->len) return js_string_val(rt->str_empty);
    return js_string_val(js_string_from_utf16(rt, s->data + (uint32_t)d, 1));
}

static JsValue string_char_code_at_native(JsRuntime *rt, JsValue thisv,
                                          int argc, JsValue *argv,
                                          int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0 || d >= (double)s->len) return js_number(0.0 / 0.0);
    return js_number((double)s->data[(uint32_t)d]);
}

static JsValue string_code_point_at_native(JsRuntime *rt, JsValue thisv,
                                           int argc, JsValue *argv,
                                           int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0 || d >= (double)s->len) return js_undefined();

    uint32_t i = (uint32_t)d;
    uint32_t cp = s->data[i];
    if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < s->len) {
        uint32_t lo = s->data[i + 1];
        if (lo >= 0xDC00u && lo <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
        }
    }
    return js_number((double)cp);
}

static JsValue string_index_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    JsString *needle = js_to_string(rt, arg_at(argc, argv, 0));
    uint32_t from = 0;
    if (argc > 1) {
        double d = to_int_d(argv[1], 0);
        if (d < 0) d = 0;
        from = (uint32_t)d;
    }
    return js_number((double)string_find(s, needle, from));
}

static JsValue string_last_index_of_native(JsRuntime *rt, JsValue thisv,
                                           int argc, JsValue *argv,
                                           int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    JsString *needle = js_to_string(rt, arg_at(argc, argv, 0));

    int64_t pos = (int64_t)s->len;
    if (argc > 1 && argv[1].type != JS_UNDEF) {
        double d = to_int_d(argv[1], 0);
        if (d < 0) d = 0;
        pos = (int64_t)d;
    }
    if (pos > (int64_t)s->len) pos = (int64_t)s->len;

    if (needle->len == 0) return js_number((double)pos);
    for (int64_t i = pos; i >= 0; i--) {
        if ((uint64_t)i + needle->len > s->len) continue;
        uint32_t k = 0;
        while (k < needle->len && s->data[i + k] == needle->data[k]) k++;
        if (k == needle->len) return js_number((double)i);
    }
    return js_number(-1);
}

static JsValue string_includes_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    JsString *needle = js_to_string(rt, arg_at(argc, argv, 0));
    return js_bool(string_find(s, needle, 0) >= 0);
}

static JsValue string_starts_with_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    JsString *needle = js_to_string(rt, arg_at(argc, argv, 0));
    if (needle->len > s->len) return js_bool(0);
    for (uint32_t i = 0; i < needle->len; i++) {
        if (s->data[i] != needle->data[i]) return js_bool(0);
    }
    return js_bool(1);
}

static JsValue string_ends_with_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    JsString *needle = js_to_string(rt, arg_at(argc, argv, 0));
    if (needle->len > s->len) return js_bool(0);
    uint32_t off = s->len - needle->len;
    for (uint32_t i = 0; i < needle->len; i++) {
        if (s->data[off + i] != needle->data[i]) return js_bool(0);
    }
    return js_bool(1);
}

static JsValue string_slice_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double ds = to_int_d(arg_at(argc, argv, 0), 0);
    double de = argc > 1 && argv[1].type != JS_UNDEF
                    ? to_int_d(argv[1], 0)
                    : (double)s->len;

    if (ds < 0) ds += (double)s->len;
    if (ds < 0) ds = 0;
    if (ds > (double)s->len) ds = (double)s->len;
    if (de < 0) de += (double)s->len;
    if (de < 0) de = 0;
    if (de > (double)s->len) de = (double)s->len;
    if (de < ds) de = ds;

    return js_string_val(substr_units(rt, s, (uint32_t)ds,
                                      (uint32_t)(de - ds)));
}

static JsValue string_substring_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double ds = to_int_d(arg_at(argc, argv, 0), 0);
    double de = argc > 1 && argv[1].type != JS_UNDEF
                    ? to_int_d(argv[1], 0)
                    : (double)s->len;

    if (ds < 0) ds = 0;
    if (de < 0) de = 0;
    if (ds > (double)s->len) ds = (double)s->len;
    if (de > (double)s->len) de = (double)s->len;
    if (ds > de) { double t = ds; ds = de; de = t; }

    return js_string_val(substr_units(rt, s, (uint32_t)ds,
                                      (uint32_t)(de - ds)));
}

static JsValue string_substr_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double ds = to_int_d(arg_at(argc, argv, 0), 0);
    if (ds < 0) ds += (double)s->len;
    if (ds < 0) ds = 0;
    if (ds > (double)s->len) ds = (double)s->len;

    double len = argc > 1 && argv[1].type != JS_UNDEF
                     ? to_int_d(argv[1], 0)
                     : (double)s->len;
    if (len < 0) len = 0;
    if (ds + len > (double)s->len) len = (double)s->len - ds;

    return js_string_val(substr_units(rt, s, (uint32_t)ds, (uint32_t)len));
}

static JsValue string_split_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    JsObject *out = new_array(rt, 8);
    if (!out) return js_undefined();

    JsValue sepv = arg_at(argc, argv, 0);
    if (sepv.type == JS_UNDEF) {
        array_push(rt, out, js_string_val(s));
        return js_object_val(out);
    }

    JsString *sep = js_to_string(rt, sepv);
    if (sep->len == 0) {
        for (uint32_t i = 0; i < s->len; i++) {
            array_push(rt, out, js_string_val(
                js_string_from_utf16(rt, s->data + i, 1)));
        }
        return js_object_val(out);
    }

    uint32_t start = 0;
    while (start <= s->len) {
        int idx = string_find(s, sep, start);
        if (idx < 0) {
            array_push(rt, out, js_string_val(
                substr_units(rt, s, start, s->len - start)));
            break;
        }
        array_push(rt, out, js_string_val(
            substr_units(rt, s, start, (uint32_t)idx - start)));
        start = (uint32_t)idx + sep->len;
    }

    return js_object_val(out);
}

static int is_trim_space(uint16_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
           c == '\f' || c == 0xA0u;
}

static JsValue string_trim_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    uint32_t a = 0, b = s->len;
    while (a < b && is_trim_space(s->data[a])) a++;
    while (b > a && is_trim_space(s->data[b - 1])) b--;
    return js_string_val(substr_units(rt, s, a, b - a));
}

static JsValue string_trim_start_native(JsRuntime *rt, JsValue thisv, int argc,
                                        JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    uint32_t a = 0;
    while (a < s->len && is_trim_space(s->data[a])) a++;
    return js_string_val(substr_units(rt, s, a, s->len - a));
}

static JsValue string_trim_end_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();
    uint32_t b = s->len;
    while (b > 0 && is_trim_space(s->data[b - 1])) b--;
    return js_string_val(substr_units(rt, s, 0, b));
}

static JsValue string_case_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing, int upper) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    uint16_t *buf = (uint16_t *)js_allocz(rt, (s->len + 1u) * 2u);
    if (!buf) return js_undefined();
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t c = s->data[i];
        if (upper) {
            if (c >= 'a' && c <= 'z') c -= 32;
        } else {
            if (c >= 'A' && c <= 'Z') c += 32;
        }
        buf[i] = c;
    }
    return js_string_val(js_string_from_utf16(rt, buf, s->len));
}

static JsValue string_to_upper_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    return string_case_native(rt, thisv, argc, argv, constructing, 1);
}

static JsValue string_to_lower_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    return string_case_native(rt, thisv, argc, argv, constructing, 0);
}

static JsValue string_concat_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    for (int i = 0; i < argc; i++) {
        s = js_string_concat(rt, s, js_to_string(rt, argv[i]));
        if (rt->has_exception) return js_undefined();
    }
    return js_string_val(s);
}

static JsValue string_repeat_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0 || d > 100000) {
        js_throw_range(rt, "Invalid count value");
        return js_undefined();
    }
    int n = (int)d;

    if (n == 0 || s->len == 0) return js_string_val(rt->str_empty);

    uint32_t total = s->len * (uint32_t)n;
    uint16_t *buf = (uint16_t *)js_allocz(rt, ((uint32_t)total + 1u) * 2u);
    if (!buf) return js_undefined();

    uint32_t p = 0;
    for (int k = 0; k < n; k++) {
        for (uint32_t i = 0; i < s->len; i++) buf[p++] = s->data[i];
    }
    return js_string_val(js_string_from_utf16(rt, buf, total));
}

static JsValue string_pad_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing, int start) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double target = to_int_d(arg_at(argc, argv, 0), 0);
    if (target <= (double)s->len) return js_string_val(s);
    if (target > 100000) target = 100000;

    JsString *pad = argc > 1 && argv[1].type != JS_UNDEF
                        ? js_to_string(rt, argv[1])
                        : S(rt, " ");
    if (pad->len == 0) return js_string_val(s);

    uint32_t need = (uint32_t)target - s->len;
    uint16_t *buf = (uint16_t *)js_allocz(rt, ((uint32_t)target + 1u) * 2u);
    if (!buf) return js_undefined();

    if (start) {
        uint32_t fill = 0;
        for (uint32_t i = 0; i < need; i++) {
            buf[fill++] = pad->data[i % pad->len];
        }
        for (uint32_t i = 0; i < s->len; i++) buf[fill++] = s->data[i];
    } else {
        for (uint32_t i = 0; i < s->len; i++) buf[i] = s->data[i];
        for (uint32_t i = 0; i < need; i++) {
            buf[s->len + i] = pad->data[i % pad->len];
        }
    }
    return js_string_val(js_string_from_utf16(rt, buf, (uint32_t)target));
}

static JsValue string_pad_start_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    return string_pad_native(rt, thisv, argc, argv, constructing, 1);
}

static JsValue string_pad_end_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    return string_pad_native(rt, thisv, argc, argv, constructing, 0);
}

static JsValue string_at_native(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    double d = to_int_d(arg_at(argc, argv, 0), 0);
    if (d < 0) d += (double)s->len;
    if (d < 0 || d >= (double)s->len) return js_undefined();
    return js_string_val(js_string_from_utf16(rt, s->data + (uint32_t)d, 1));
}

static JsValue string_locale_compare_native(JsRuntime *rt, JsValue thisv,
                                            int argc, JsValue *argv,
                                            int constructing) {
    (void)constructing;
    JsString *a = this_str(rt, thisv);
    JsString *b = js_to_string(rt, arg_at(argc, argv, 0));
    if (rt->has_exception) return js_undefined();
    return js_number((double)js_string_cmp(a, b));
}

/* replace：支持字符串与 RegExp，替换串支持 $1..$9 / $& */
static JsString *expand_replacement(JsRuntime *rt, JsString *tmpl,
                                    JsString *matched, JsString *input,
                                    int *caps, int capn,
                                    JsObject *captures) {
    JsString *acc = rt->str_empty;
    for (uint32_t i = 0; i < tmpl->len; i++) {
        uint16_t c = tmpl->data[i];
        if (c != '$' || i + 1 >= tmpl->len) {
            uint16_t one[1] = { c };
            acc = js_string_concat(rt, acc,
                                   js_string_from_utf16(rt, one, 1));
            continue;
        }

        uint16_t n = tmpl->data[i + 1];
        if (n == '$') {
            uint16_t one[1] = { '$' };
            acc = js_string_concat(rt, acc, js_string_from_utf16(rt, one, 1));
            i++;
        } else if (n == '&') {
            acc = js_string_concat(rt, acc, matched);
            i++;
        } else if (n >= '1' && n <= '9') {
            int g = n - '0';
            if (captures) {
                JsValue v = js_array_get(rt, captures, (uint32_t)g);
                if (v.type == JS_STR) acc = js_string_concat(rt, acc, v.u.s);
            } else if (g * 2 + 1 < capn && caps[g * 2] >= 0) {
                JsString *s = js_string_from_utf16(
                    rt, input->data + caps[g * 2],
                    (uint32_t)(caps[g * 2 + 1] - caps[g * 2]));
                acc = js_string_concat(rt, acc, s);
            }
            i++;
        } else {
            uint16_t one[1] = { '$' };
            acc = js_string_concat(rt, acc, js_string_from_utf16(rt, one, 1));
        }
    }
    return acc;
}

static JsValue string_replace_impl(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int all) {
    JsString *s = this_str(rt, thisv);
    if (rt->has_exception) return js_undefined();

    JsValue patv = arg_at(argc, argv, 0);
    JsValue repv = arg_at(argc, argv, 1);

    JsString *acc = rt->str_empty;
    uint32_t last = 0;

    if (patv.type == JS_OBJ && patv.u.o->kind == JS_OBJ_REGEXP &&
        patv.u.o->regex) {
        JsRegex *re = patv.u.o->regex;
        int flags = js_regex_flags(re);
        int capn = (js_regex_group_count(re) + 1) * 2;
        if (capn > 64) capn = 64;
        int caps[64];
        uint32_t search = 0;

        while (search <= s->len) {
            if (!js_regex_exec(re, s->data, s->len, (int)search, caps, capn)) break;

            uint32_t ms = (uint32_t)caps[0];
            uint32_t me = (uint32_t)caps[1];

            acc = js_string_concat(
                rt, acc, js_string_from_utf16(rt, s->data + last, ms - last));

            JsString *matched = js_string_from_utf16(rt, s->data + ms, me - ms);

            JsString *repl = 0;
            if (js_is_callable(repv)) {
                JsObject *args = new_array(rt, 8);
                array_push(rt, args, js_string_val(matched));
                for (int g = 1; g < capn / 2; g++) {
                    if (caps[g * 2] >= 0) {
                        array_push(rt, args,
                                   js_string_val(js_string_from_utf16(
                                       rt, s->data + caps[g * 2],
                                       (uint32_t)(caps[g * 2 + 1] -
                                                  caps[g * 2]))));
                    } else {
                        array_push(rt, args, js_undefined());
                    }
                }
                array_push(rt, args, js_number((double)ms));
                array_push(rt, args, js_string_val(s));
                JsValue rv = js_call(rt, repv, js_undefined(), args->length,
                                     args->elems);
                if (rt->has_exception) return js_undefined();
                repl = js_to_string(rt, rv);
            } else {
                JsString *tmpl = js_to_string(rt, repv);
                repl = expand_replacement(rt, tmpl, matched, s, caps, capn, 0);
            }

            acc = js_string_concat(rt, acc, repl);
            last = me;

            if (me == ms) {
                if (me < s->len) {
                    acc = js_string_concat(
                        rt, acc, js_string_from_utf16(rt, s->data + me, 1));
                    last = me + 1;
                    search = me + 1;
                } else {
                    break;
                }
            } else {
                search = me;
            }

        if (!all && !(flags & 1)) break;
        }

        acc = js_string_concat(
            rt, acc, js_string_from_utf16(rt, s->data + last, s->len - last));
        return js_string_val(acc);
    }

    JsString *needle = js_to_string(rt, patv);
    if (rt->has_exception) return js_undefined();

    if (needle->len == 0) {
        JsString *acc2 = rt->str_empty;
        for (uint32_t i = 0; i < s->len; i++) {
            JsString *matched = js_string_from_utf16(rt, s->data + i, 1);
            JsString *repl;
            if (js_is_callable(repv)) {
                JsValue a[3];
                a[0] = js_string_val(matched);
                a[1] = js_number((double)i);
                a[2] = js_string_val(s);
                JsValue rv = js_call(rt, repv, js_undefined(), 3, a);
                if (rt->has_exception) return js_undefined();
                repl = js_to_string(rt, rv);
            } else {
                JsString *tmpl = js_to_string(rt, repv);
                repl = expand_replacement(rt, tmpl, matched, s, 0, 0, 0);
            }
            acc2 = js_string_concat(rt, acc2, repl);
            acc2 = js_string_concat(rt, acc2, matched);
        }
        return js_string_val(acc2);
    }

    for (;;) {
        int idx = string_find(s, needle, last);
        if (idx < 0) break;

        acc = js_string_concat(
            rt, acc, js_string_from_utf16(rt, s->data + last,
                                          (uint32_t)idx - last));

        JsString *matched = needle;
        JsString *repl;
        if (js_is_callable(repv)) {
            JsValue a[3];
            a[0] = js_string_val(matched);
            a[1] = js_number((double)idx);
            a[2] = js_string_val(s);
            JsValue rv = js_call(rt, repv, js_undefined(), 3, a);
            if (rt->has_exception) return js_undefined();
            repl = js_to_string(rt, rv);
        } else {
            JsString *tmpl = js_to_string(rt, repv);
            repl = expand_replacement(rt, tmpl, matched, s, 0, 0, 0);
        }

        acc = js_string_concat(rt, acc, repl);
        last = (uint32_t)idx + needle->len;

        if (!all) break;
    }

    acc = js_string_concat(rt, acc, js_string_from_utf16(rt, s->data + last,
                                                          s->len - last));
    return js_string_val(acc);
}

static JsValue string_replace_native(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    return string_replace_impl(rt, thisv, argc, argv, 0);
}

static JsValue string_replace_all_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)constructing;
    return string_replace_impl(rt, thisv, argc, argv, 1);
}

/* match / search / test 依赖正则对象，放在 js_builtin2.c 里实现并注册。 */

/* ============================================================
 * Number / Boolean
 * ============================================================ */

static JsString *number_to_radix(JsRuntime *rt, double v, int radix) {
    if (radix < 2 || radix > 36) {
        js_throw_range(rt, "toString() radix must be between 2 and 36");
        return rt->str_empty;
    }
    if (!(v == v)) return S(rt, "NaN");
    if (v > 1.7976931348623157e308) return S(rt, "Infinity");
    if (v < -1.7976931348623157e308) return S(rt, "-Infinity");
    if (v == 0) return S(rt, "0");

    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";

    int neg = v < 0;
    if (neg) v = -v;

    char buf[128];
    int p = 0;

    double ip = js_floor_d(v);
    double fp = v - ip;

    char tmp[80];
    int n = 0;
    if (ip == 0) {
        tmp[n++] = '0';
    } else if (ip < 9.0e18) {
        int64_t iv = (int64_t)ip;
        while (iv > 0) {
            tmp[n++] = digits[(int)(iv % radix)];
            iv /= radix;
        }
    } else {
        /* 超大整数的近似输出 */
        js_number_to_chars(ip, tmp, (int)sizeof(tmp));
        n = 0;
        while (tmp[n]) n++;
        for (int i = 0; i < n; i++) buf[p++] = tmp[i];
        n = 0;
    }

    if (neg && p < (int)sizeof(buf) - 1) buf[p++] = '-';
    while (n > 0) buf[p++] = tmp[--n];

    if (fp > 0 && p < (int)sizeof(buf) - 4) {
        buf[p++] = '.';
        for (int i = 0; i < 16 && fp > 0; i++) {
            fp *= (double)radix;
            int d = (int)js_floor_d(fp);
            buf[p++] = digits[d & 31];
            fp -= (double)d;
        }
        while (p > 0 && buf[p - 1] == '0') p--;
        if (p > 0 && buf[p - 1] == '.') p--;
    }

    buf[p] = '\0';
    return S(rt, buf);
}

static JsValue number_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)constructing;
    double v;
    if (thisv.type == JS_NUM) v = thisv.u.n;
    else if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
             thisv.u.o->primitive.type == JS_NUM) {
        v = thisv.u.o->primitive.u.n;
    } else {
        js_throw_type(rt, "Number.prototype.toString called on non-number");
        return js_undefined();
    }

    int radix = 10;
    if (argc > 0 && argv[0].type != JS_UNDEF) {
        radix = (int)to_int_d(argv[0], 10);
    }
    return js_string_val(number_to_radix(rt, v, radix));
}

static JsValue number_to_fixed_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)constructing;
    double v = js_to_number(thisv);
    int digits = (int)to_int_d(arg_at(argc, argv, 0), 0);
    if (digits < 0) digits = 0;
    if (digits > 100) digits = 100;

    if (!(v == v)) return js_string_val(S(rt, "NaN"));
    if (v > 1.7976931348623157e308) return js_string_val(S(rt, "Infinity"));
    if (v < -1.7976931348623157e308) return js_string_val(S(rt, "-Infinity"));

    int neg = v < 0;
    if (neg) v = -v;

    double scale = 1.0;
    for (int i = 0; i < digits; i++) scale *= 10.0;
    double scaled = v * scale;
    double rounded = js_floor_d(scaled + 0.5);
    if (rounded >= 9.0e18) {
        char tmp[64];
        js_number_to_chars(neg ? -v : v, tmp, (int)sizeof(tmp));
        return js_string_val(S(rt, tmp));
    }

    int64_t iv = (int64_t)rounded;
    char buf[128];
    int p = 0;

    char tmp[32];
    int n = 0;
    if (iv == 0) tmp[n++] = '0';
    while (iv > 0) { tmp[n++] = (char)('0' + (iv % 10)); iv /= 10; }

    if (neg && p < (int)sizeof(buf) - 1) buf[p++] = '-';

    if (n <= digits) {
        buf[p++] = '0';
        if (digits > 0) buf[p++] = '.';
        for (int i = 0; i < digits - n; i++) buf[p++] = '0';
        while (n > 0) buf[p++] = tmp[--n];
    } else {
        int int_digits = n - digits;
        for (int i = 0; i < int_digits && n > 0; i++) {
            buf[p++] = tmp[--n];
        }
        if (digits > 0) {
            buf[p++] = '.';
            while (n > 0) buf[p++] = tmp[--n];
        } else {
            n = 0;
        }
    }
    buf[p] = '\0';
    return js_string_val(S(rt, buf));
}

static JsValue number_value_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_NUM) return thisv;
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
        thisv.u.o->primitive.type == JS_NUM) {
        return thisv.u.o->primitive;
    }
    js_throw_type(rt, "Number.prototype.valueOf called on non-number");
    return js_number(0.0 / 0.0);
}

static JsValue number_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    double d = argc > 0 ? js_to_number(argv[0]) : 0;

    if (!constructing) return js_number(d);

    JsObject *o = js_object_new(rt, rt->number_proto);
    if (!o) return js_undefined();
    o->kind = JS_OBJ_BOXED;
    o->primitive = js_number(d);
    return js_object_val(o);
}

static JsValue number_is_integer_native(JsRuntime *rt, JsValue thisv, int argc,
                                        JsValue *argv, int constructing) {
    (void)rt;
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_NUM) return js_bool(0);
    double d = v.u.n;
    return js_bool(d == d && js_trunc_d(d) == d && d < 9.0e18 && d > -9.0e18);
}

static JsValue number_is_finite_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)rt;
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    if (v.type != JS_NUM) return js_bool(0);
    double d = v.u.n;
    return js_bool(d == d && d < 1.7976931348623157e308 &&
                   d > -1.7976931348623157e308);
}

static JsValue number_is_nan_native(JsRuntime *rt, JsValue thisv, int argc,
                                    JsValue *argv, int constructing) {
    (void)rt;
    (void)thisv;
    (void)constructing;
    JsValue v = arg_at(argc, argv, 0);
    return js_bool(v.type == JS_NUM && !(v.u.n == v.u.n));
}

static JsValue boolean_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)thisv;
    int b = argc > 0 ? js_to_boolean(argv[0]) : 0;

    if (!constructing) return js_bool(b);

    JsObject *o = js_object_new(rt, rt->boolean_proto);
    if (!o) return js_undefined();
    o->kind = JS_OBJ_BOXED;
    o->primitive = js_bool(b);
    return js_object_val(o);
}

static JsValue boolean_to_string_native(JsRuntime *rt, JsValue thisv,
                                        int argc, JsValue *argv,
                                        int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_BOOL) return js_string_val(S(rt, thisv.u.b ? "true" : "false"));
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
        thisv.u.o->primitive.type == JS_BOOL) {
        return js_string_val(S(rt, thisv.u.o->primitive.u.b ? "true" : "false"));
    }
    js_throw_type(rt, "Boolean.prototype.toString called on non-boolean");
    return js_undefined();
}

static JsValue boolean_value_of_native(JsRuntime *rt, JsValue thisv, int argc,
                                       JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_BOOL) return thisv;
    if (thisv.type == JS_OBJ && thisv.u.o->kind == JS_OBJ_BOXED &&
        thisv.u.o->primitive.type == JS_BOOL) {
        return thisv.u.o->primitive;
    }
    js_throw_type(rt, "Boolean.prototype.valueOf called on non-boolean");
    return js_undefined();
}

/* ============================================================
 * Error
 * ============================================================ */

static JsValue error_ctor_native(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;

    int kind = 0;
    if (rt->current_fn && rt->current_fn->fn) {
        kind = (int)(uintptr_t)rt->current_fn->fn->data;
    }

    JsObject *e = js_error_new(rt, kind, "");
    if (!e) return js_undefined();
    if (argc > 0 && argv[0].type != JS_UNDEF) {
        JsString *msg = js_to_string(rt, argv[0]);
        js_obj_define(rt, e, rt->str_message, js_string_val(msg),
                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return js_object_val(e);
}

static JsValue error_to_string_native(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsObject *o = this_obj(rt, thisv);
    if (!o) return js_undefined();

    JsValue nv = js_obj_get(rt, o, S(rt, "name"));
    JsValue mv = js_obj_get(rt, o, rt->str_message);

    JsString *name = (nv.type == JS_STR) ? nv.u.s : S(rt, "Error");
    JsString *msg = (mv.type == JS_STR) ? mv.u.s : rt->str_empty;

    if (name->len == 0) return js_string_val(msg);
    if (msg->len == 0) return js_string_val(name);
    return js_string_val(js_string_concat(
        rt, js_string_concat(rt, name, S(rt, ": ")), msg));
}

/* ============================================================
 * 初始化
 * ============================================================ */

static JsObject *make_error_ctor(JsRuntime *rt, const char *name,
                                 JsObject *proto, int kind) {
    JsObject *ctor = js_native_function_new(rt, name, error_ctor_native, 1);
    if (!ctor) return 0;

    js_obj_define(rt, ctor, rt->str_prototype, js_object_val(proto),
                  JS_PROP_WRITABLE);
    js_obj_define(rt, proto, rt->str_constructor, js_object_val(ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    js_builtin_value(rt, proto, "name", js_string_val(S(rt, name)));
    js_builtin_value(rt, proto, "message", js_string_val(rt->str_empty));
    ctor->fn->data = (void *)(uintptr_t)kind;
    return ctor;
}

void js_builtins_init(JsRuntime *rt) {
    rt->rand_state = 0x9E3779B9u;

    /* 原型链：Object.prototype 是根 */
    rt->object_proto = js_object_new(rt, 0);

    /* Function.prototype 本身必须是可调用的函数对象 */
    JsObject *fproto = js_native_function_new(rt, "", 0, 0);
    rt->function_proto = fproto;
    fproto->proto = rt->object_proto;

    js_obj_define(rt, rt->object_proto, rt->str_constructor, js_undefined(),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    /* 全局对象 */
    rt->global = js_object_new(rt, rt->object_proto);
    rt->global_env = js_global_env_new(rt, rt->global);

    /* ---- Object ---- */
    JsObject *object_ctor = js_native_function_new(rt, "Object",
                                                   object_ctor_native, 1);
    rt->object_ctor = object_ctor;
    js_obj_define(rt, object_ctor, rt->str_prototype,
                  js_object_val(rt->object_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, rt->object_proto, rt->str_constructor,
                  js_object_val(object_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, object_ctor, "keys", object_keys_native, 0);
    js_builtin_add(rt, object_ctor, "values", object_values_native, 0);
    js_builtin_add(rt, object_ctor, "entries", object_entries_native, 0);
    js_builtin_add(rt, object_ctor, "assign", object_assign_native, 0);
    js_builtin_add(rt, object_ctor, "create", object_create_native, 0);
    js_builtin_add(rt, object_ctor, "getPrototypeOf", object_get_proto_native, 0);
    js_builtin_add(rt, object_ctor, "setPrototypeOf", object_set_proto_native, 0);
    js_builtin_add(rt, object_ctor, "getOwnPropertyNames",
                   object_get_own_names, 0);
    js_builtin_add(rt, object_ctor, "defineProperty",
                   object_define_prop_native, 0);
    js_builtin_add(rt, object_ctor, "freeze", object_freeze_native, 0);
    js_builtin_add(rt, object_ctor, "isFrozen", object_is_frozen_native, 0);
    js_builtin_add(rt, object_ctor, "is", object_is_native, 0);

    js_builtin_add(rt, rt->object_proto, "hasOwnProperty",
                   object_has_own_native, 0);
    js_builtin_add(rt, rt->object_proto, "isPrototypeOf",
                   object_is_proto_of_native, 0);
    js_builtin_add(rt, rt->object_proto, "propertyIsEnumerable",
                   object_prop_enum_native, 0);
    js_builtin_add(rt, rt->object_proto, "toString",
                   object_to_string_native, 0);
    js_builtin_add(rt, rt->object_proto, "valueOf",
                   object_value_of_native, 0);

    /* ---- Function ---- */
    js_builtin_add(rt, rt->function_proto, "call", function_call_native, 0);
    js_builtin_add(rt, rt->function_proto, "apply", function_apply_native, 0);
    js_builtin_add(rt, rt->function_proto, "bind", function_bind_native, 0);
    js_builtin_add(rt, rt->function_proto, "toString",
                   function_to_string_native, 0);

    JsObject *function_ctor = js_native_function_new(rt, "Function",
                                                     function_ctor_native, 1);
    rt->function_ctor = function_ctor;
    js_obj_define(rt, function_ctor, rt->str_prototype,
                  js_object_val(rt->function_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, rt->function_proto, rt->str_constructor,
                  js_object_val(function_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    function_ctor->proto = rt->function_proto;

    /* ---- Array ---- */
    JsObject *array_proto = js_array_new(rt, rt->object_proto, 0);
    rt->array_proto = array_proto;

    JsObject *array_ctor = js_native_function_new(rt, "Array",
                                                  array_ctor_native, 1);
    rt->array_ctor = array_ctor;
    js_obj_define(rt, array_ctor, rt->str_prototype,
                  js_object_val(array_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, array_proto, rt->str_constructor,
                  js_object_val(array_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, array_ctor, "isArray", array_is_array_native, 0);
    js_builtin_add(rt, array_ctor, "from", array_from_native, 0);
    js_builtin_add(rt, array_ctor, "of", array_of_native, 0);

    js_builtin_add(rt, array_proto, "push", array_push_native, 0);
    js_builtin_add(rt, array_proto, "pop", array_pop_native, 0);
    js_builtin_add(rt, array_proto, "shift", array_shift_native, 0);
    js_builtin_add(rt, array_proto, "unshift", array_unshift_native, 0);
    js_builtin_add(rt, array_proto, "slice", array_slice_native, 0);
    js_builtin_add(rt, array_proto, "splice", array_splice_native, 0);
    js_builtin_add(rt, array_proto, "concat", array_concat_native, 0);
    js_builtin_add(rt, array_proto, "join", array_join_native, 0);
    js_builtin_add(rt, array_proto, "indexOf", array_index_of_native, 0);
    js_builtin_add(rt, array_proto, "lastIndexOf",
                   array_last_index_of_native, 0);
    js_builtin_add(rt, array_proto, "includes", array_includes_native, 0);
    js_builtin_add(rt, array_proto, "forEach", array_for_each_native, 0);
    js_builtin_add(rt, array_proto, "map", array_map_native, 0);
    js_builtin_add(rt, array_proto, "filter", array_filter_native, 0);
    js_builtin_add(rt, array_proto, "reduce", array_reduce_native, 0);
    js_builtin_add(rt, array_proto, "reduceRight",
                   array_reduce_right_native, 0);
    js_builtin_add(rt, array_proto, "some", array_some_native, 0);
    js_builtin_add(rt, array_proto, "every", array_every_native, 0);
    js_builtin_add(rt, array_proto, "find", array_find_native, 0);
    js_builtin_add(rt, array_proto, "findIndex", array_find_index_native, 0);
    js_builtin_add(rt, array_proto, "sort", array_sort_native, 0);
    js_builtin_add(rt, array_proto, "reverse", array_reverse_native, 0);
    js_builtin_add(rt, array_proto, "fill", array_fill_native, 0);
    js_builtin_add(rt, array_proto, "flat", array_flat_native, 0);
    js_builtin_add(rt, array_proto, "at", array_at_native, 0);
    js_builtin_add(rt, array_proto, "toString", array_to_string_native, 0);

    /* ---- String ---- */
    JsObject *string_proto = js_object_new(rt, rt->object_proto);
    rt->string_proto = string_proto;

    JsObject *string_ctor = js_native_function_new(rt, "String",
                                                   string_ctor_native, 1);
    rt->string_ctor = string_ctor;
    js_obj_define(rt, string_ctor, rt->str_prototype,
                  js_object_val(string_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, string_proto, rt->str_constructor,
                  js_object_val(string_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, string_ctor, "fromCharCode",
                   string_from_char_code_native, 0);
    js_builtin_add(rt, string_ctor, "fromCodePoint",
                   string_from_code_point_native, 0);

    js_builtin_add(rt, string_proto, "valueOf", string_value_of_native, 0);
    js_builtin_add(rt, string_proto, "toString", string_value_of_native, 0);
    js_builtin_add(rt, string_proto, "charAt", string_char_at_native, 0);
    js_builtin_add(rt, string_proto, "charCodeAt", string_char_code_at_native, 0);
    js_builtin_add(rt, string_proto, "codePointAt",
                   string_code_point_at_native, 0);
    js_builtin_add(rt, string_proto, "indexOf", string_index_of_native, 0);
    js_builtin_add(rt, string_proto, "lastIndexOf",
                   string_last_index_of_native, 0);
    js_builtin_add(rt, string_proto, "includes", string_includes_native, 0);
    js_builtin_add(rt, string_proto, "startsWith", string_starts_with_native, 0);
    js_builtin_add(rt, string_proto, "endsWith", string_ends_with_native, 0);
    js_builtin_add(rt, string_proto, "slice", string_slice_native, 0);
    js_builtin_add(rt, string_proto, "substring", string_substring_native, 0);
    js_builtin_add(rt, string_proto, "substr", string_substr_native, 0);
    js_builtin_add(rt, string_proto, "split", string_split_native, 0);
    js_builtin_add(rt, string_proto, "trim", string_trim_native, 0);
    js_builtin_add(rt, string_proto, "trimStart", string_trim_start_native, 0);
    js_builtin_add(rt, string_proto, "trimEnd", string_trim_end_native, 0);
    js_builtin_add(rt, string_proto, "toUpperCase",
                   string_to_upper_native, 0);
    js_builtin_add(rt, string_proto, "toLowerCase",
                   string_to_lower_native, 0);
    js_builtin_add(rt, string_proto, "concat", string_concat_native, 0);
    js_builtin_add(rt, string_proto, "repeat", string_repeat_native, 0);
    js_builtin_add(rt, string_proto, "padStart", string_pad_start_native, 0);
    js_builtin_add(rt, string_proto, "padEnd", string_pad_end_native, 0);
    js_builtin_add(rt, string_proto, "at", string_at_native, 0);
    js_builtin_add(rt, string_proto, "localeCompare",
                   string_locale_compare_native, 0);
    js_builtin_add(rt, string_proto, "replace", string_replace_native, 0);
    js_builtin_add(rt, string_proto, "replaceAll",
                   string_replace_all_native, 0);

    /* ---- Number ---- */
    JsObject *number_proto = js_object_new(rt, rt->object_proto);
    rt->number_proto = number_proto;

    JsObject *number_ctor = js_native_function_new(rt, "Number",
                                                   number_ctor_native, 1);
    rt->number_ctor = number_ctor;
    js_obj_define(rt, number_ctor, rt->str_prototype,
                  js_object_val(number_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, number_proto, rt->str_constructor,
                  js_object_val(number_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_value(rt, number_ctor, "MAX_VALUE",
                     js_number(1.7976931348623157e308));
    js_builtin_value(rt, number_ctor, "MIN_VALUE", js_number(5e-324));
    js_builtin_value(rt, number_ctor, "NaN", js_number(0.0 / 0.0));
    js_builtin_value(rt, number_ctor, "POSITIVE_INFINITY",
                     js_number(1.0 / 0.0));
    js_builtin_value(rt, number_ctor, "NEGATIVE_INFINITY",
                     js_number(-1.0 / 0.0));
    js_builtin_value(rt, number_ctor, "EPSILON", js_number(2.220446049250313e-16));
    js_builtin_value(rt, number_ctor, "MAX_SAFE_INTEGER",
                     js_number(9007199254740991.0));
    js_builtin_value(rt, number_ctor, "MIN_SAFE_INTEGER",
                     js_number(-9007199254740991.0));

    js_builtin_add(rt, number_ctor, "isInteger", number_is_integer_native, 0);
    js_builtin_add(rt, number_ctor, "isFinite", number_is_finite_native, 0);
    js_builtin_add(rt, number_ctor, "isNaN", number_is_nan_native, 0);
    js_builtin_add(rt, number_ctor, "isSafeInteger",
                   number_is_integer_native, 0);

    js_builtin_add(rt, number_proto, "toString", number_to_string_native, 0);
    js_builtin_add(rt, number_proto, "toFixed", number_to_fixed_native, 0);
    js_builtin_add(rt, number_proto, "toPrecision", number_to_string_native, 0);
    js_builtin_add(rt, number_proto, "valueOf", number_value_of_native, 0);

    /* ---- Boolean ---- */
    JsObject *boolean_proto = js_object_new(rt, rt->object_proto);
    rt->boolean_proto = boolean_proto;

    JsObject *boolean_ctor = js_native_function_new(rt, "Boolean",
                                                    boolean_ctor_native, 1);
    js_obj_define(rt, boolean_ctor, rt->str_prototype,
                  js_object_val(boolean_proto), JS_PROP_WRITABLE);
    js_obj_define(rt, boolean_proto, rt->str_constructor,
                  js_object_val(boolean_ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    js_builtin_add(rt, boolean_proto, "toString",
                   boolean_to_string_native, 0);
    js_builtin_add(rt, boolean_proto, "valueOf", boolean_value_of_native, 0);

    /* ---- Error 家族 ---- */
    JsObject *error_proto = js_object_new(rt, rt->object_proto);
    rt->error_proto = error_proto;

    JsObject *error_ctor = make_error_ctor(rt, "Error", error_proto, 0);
    rt->error_ctors[0] = error_ctor;

    static const char *error_names[6] = {
        "TypeError", "ReferenceError", "SyntaxError",
        "RangeError", "EvalError", "URIError"
    };
    for (int i = 0; i < 6; i++) {
        JsObject *p = js_object_new(rt, error_proto);
        rt->error_ctors[i + 1] = make_error_ctor(rt, error_names[i], p, i + 1);
    }

    js_builtin_add(rt, error_proto, "toString", error_to_string_native, 0);

    /* ---- console ---- */
    JsObject *console = js_object_new(rt, rt->object_proto);
    rt->console = console;
    js_builtin_add(rt, console, "log", console_log_native, 0);
    js_builtin_add(rt, console, "info", console_log_native, 0);
    js_builtin_add(rt, console, "warn", console_log_native, 0);
    js_builtin_add(rt, console, "error", console_log_native, 0);
    js_builtin_add(rt, console, "debug", console_log_native, 0);

    /* ---- 全局 ---- */
    js_obj_define(rt, rt->global, S(rt, "undefined"), js_undefined(), 0);
    js_obj_define(rt, rt->global, S(rt, "NaN"), js_number(0.0 / 0.0), 0);
    js_obj_define(rt, rt->global, S(rt, "Infinity"), js_number(1.0 / 0.0), 0);

    js_builtin_value(rt, rt->global, "globalThis", js_object_val(rt->global));
    js_builtin_value(rt, rt->global, "Object", js_object_val(object_ctor));
    js_builtin_value(rt, rt->global, "Function", js_object_val(function_ctor));
    js_builtin_value(rt, rt->global, "Array", js_object_val(array_ctor));
    js_builtin_value(rt, rt->global, "String", js_object_val(string_ctor));
    js_builtin_value(rt, rt->global, "Number", js_object_val(number_ctor));
    js_builtin_value(rt, rt->global, "Boolean", js_object_val(boolean_ctor));
    js_builtin_value(rt, rt->global, "Error", js_object_val(error_ctor));
    for (int i = 0; i < 6; i++) {
        js_builtin_value(rt, rt->global, error_names[i],
                         js_object_val(rt->error_ctors[i + 1]));
    }
    js_builtin_value(rt, rt->global, "console", js_object_val(console));

    js_builtin_add(rt, rt->global, "parseInt", parse_int_native, 0);
    js_builtin_add(rt, rt->global, "parseFloat", parse_float_native, 0);
    js_builtin_add(rt, rt->global, "isNaN", is_nan_native, 0);
    js_builtin_add(rt, rt->global, "isFinite", is_finite_native, 0);
    js_builtin_add(rt, rt->global, "encodeURIComponent",
                   encode_uri_component_native, 0);
    js_builtin_add(rt, rt->global, "decodeURIComponent",
                   decode_uri_component_native, 0);
    js_builtin_add(rt, rt->global, "encodeURI", encode_uri_native, 0);
    js_builtin_add(rt, rt->global, "decodeURI", decode_uri_native, 0);
    js_builtin_add(rt, rt->global, "eval", eval_native, 0);
    js_builtin_add(rt, rt->global, "alert", alert_native, 0);
    js_builtin_add(rt, rt->global, "confirm", confirm_native, 0);
    js_builtin_add(rt, rt->global, "prompt", prompt_native, 0);
    js_builtin_add(rt, rt->global, "setTimeout", set_timeout_native, 0);
    js_builtin_add(rt, rt->global, "setInterval", set_interval_native, 0);
    js_builtin_add(rt, rt->global, "clearTimeout", clear_timer_native, 0);
    js_builtin_add(rt, rt->global, "clearInterval", clear_timer_native, 0);

    /* ---- 其它内置 ---- */
    js_init_math(rt);
    js_init_json(rt);
    js_init_date(rt);
    js_init_regexp(rt);
    js_init_promise(rt);
}

/* 供 js_builtin2.c 使用 */
void js_define_global_method(JsRuntime *rt, const char *name, JsNativeFn fn,
                             int ctor) {
    js_builtin_add(rt, rt->global, name, fn, ctor);
}

void js_define_global_value(JsRuntime *rt, const char *name, JsValue v) {
    js_builtin_value(rt, rt->global, name, v);
}
