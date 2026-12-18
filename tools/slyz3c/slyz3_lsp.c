/*
 * slyz3_lsp.c - SLYZ v3 语言服务器（LSP over stdio）
 * ------------------------------------------------------------
 * 设计取舍：
 *
 *   1. 语法真源唯一。本文件不实现任何词法或语法规则，所有诊断都来自
 *      slyz3_analyze_source()，也就是编译器本体。编辑器与编译器不会漂移。
 *   2. 手写 JSON。仓库的构建链只依赖 gcc，不引入第三方库；这里实现的
 *      是 LSP 实际会用到的最小子集：null/bool/number/string/array/object，
 *      字符串转义与 \uXXXX 解码，深度上限 64。
 *   3. 位置转换在服务端完成。编译器给的是 1-based 行、按字节计数的列；
 *      LSP 要 0-based 行、UTF-16 code unit 计数的列。转换集中在
 *      lsp_position()，其余代码一律使用 LSP 语义。
 *   4. 文档按 URI 存放，didChange 采用全量同步（change = 1）。SLYZ 源文件
 *      通常在几十 KB 量级，全量同步比增量同步的增量计算更省事也更不容易错。
 *
 * 协议范围：initialize / initialized / shutdown / exit、textDocument 的
 * didOpen / didChange / didClose / didSave，以及 publishDiagnostics。
 * 其余能力等对应实现落地后再在 initialize 里声明，避免"声明了却返回 null"。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
/* MinGW 在 -std=c11（__STRICT_ANSI__）下会隐藏 _setmode 的声明，
 * 但 crt 里符号是存在的，这里补一份原型。
 * stdio 必须切到二进制模式：文本模式会把 '\n' 翻成 "\r\n"，
 * 直接破坏 LSP 的 Content-Length 帧。 */
extern int _setmode(int _FileHandle, int _Mode);
#endif

#include "slyz3_lsp.h"

/* ============================================================
 * 动态字符串缓冲
 * ============================================================ */

typedef struct {
    char *data;
    int   len;
    int   cap;
} Buf;

static void buf_init(Buf *b) {
    b->data = 0;
    b->len = 0;
    b->cap = 0;
}

static void buf_free(Buf *b) {
    free(b->data);
    b->data = 0;
    b->len = 0;
    b->cap = 0;
}

static void buf_reserve(Buf *b, int extra) {
    if (b->len + extra + 1 <= b->cap) return;
    int want = b->cap ? b->cap : 256;
    while (want < b->len + extra + 1) want *= 2;
    char *p = (char *)realloc(b->data, (size_t)want);
    if (!p) {
        fprintf(stderr, "slyz3c lsp: out of memory\n");
        exit(1);
    }
    b->data = p;
    b->cap = want;
}

static void buf_write(Buf *b, const char *s, int n) {
    if (n <= 0) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, s, (size_t)n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_puts(Buf *b, const char *s) {
    buf_write(b, s, (int)strlen(s));
}

static void buf_putc(Buf *b, char c) {
    buf_write(b, &c, 1);
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n < (int)sizeof(tmp)) {
        buf_write(b, tmp, n);
        return;
    }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    buf_write(b, big, n);
    free(big);
}

/* 写入一个 JSON 字符串字面量（含引号），按 RFC 8259 转义。 */
static void buf_json_string(Buf *b, const char *s) {
    buf_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        unsigned c = *p;
        switch (c) {
        case '"':  buf_puts(b, "\\\""); break;
        case '\\': buf_puts(b, "\\\\"); break;
        case '\n': buf_puts(b, "\\n"); break;
        case '\r': buf_puts(b, "\\r"); break;
        case '\t': buf_puts(b, "\\t"); break;
        case '\b': buf_puts(b, "\\b"); break;
        case '\f': buf_puts(b, "\\f"); break;
        default:
            if (c < 0x20) buf_printf(b, "\\u%04X", c);
            else buf_putc(b, (char)c);
            break;
        }
    }
    buf_putc(b, '"');
}

/* ============================================================
 * 最小 JSON 解析器
 * ============================================================ */

typedef enum {
    JV_NULL = 0,
    JV_BOOL,
    JV_NUM,
    JV_STR,
    JV_ARR,
    JV_OBJ
} JvKind;

typedef struct Jv Jv;

struct Jv {
    JvKind kind;
    int    bval;
    double nval;
    char  *sval;
    Jv   **items;      /* JV_ARR */
    int    nitems;
    char **keys;       /* JV_OBJ */
    Jv   **vals;
    int    npairs;
};

typedef struct {
    const char *p;
    const char *end;
    int depth;
    int failed;
} JParser;

static void jv_free(Jv *v) {
    if (!v) return;
    switch (v->kind) {
    case JV_STR:
        free(v->sval);
        break;
    case JV_ARR:
        for (int i = 0; i < v->nitems; i++) jv_free(v->items[i]);
        free(v->items);
        break;
    case JV_OBJ:
        for (int i = 0; i < v->npairs; i++) {
            free(v->keys[i]);
            jv_free(v->vals[i]);
        }
        free(v->keys);
        free(v->vals);
        break;
    default:
        break;
    }
    free(v);
}

static void jp_skip(JParser *jp) {
    while (jp->p < jp->end) {
        char c = *jp->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') jp->p++;
        else break;
    }
}

static Jv *jp_value(JParser *jp);

static Jv *jv_new(JvKind kind) {
    Jv *v = (Jv *)calloc(1, sizeof(Jv));
    if (!v) {
        fprintf(stderr, "slyz3c lsp: out of memory\n");
        exit(1);
    }
    v->kind = kind;
    return v;
}

static void jp_utf8_append(Buf *b, unsigned cp) {
    if (cp < 0x80) {
        buf_putc(b, (char)cp);
    } else if (cp < 0x800) {
        buf_putc(b, (char)(0xC0 | (cp >> 6)));
        buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        buf_putc(b, (char)(0xE0 | (cp >> 12)));
        buf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        buf_putc(b, (char)(0xF0 | (cp >> 18)));
        buf_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        buf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static int jp_hex4(JParser *jp, unsigned *out) {
    if (jp->end - jp->p < 4) return 0;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = jp->p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    jp->p += 4;
    *out = v;
    return 1;
}

static char *jp_string(JParser *jp) {
    if (jp->p >= jp->end || *jp->p != '"') {
        jp->failed = 1;
        return 0;
    }
    jp->p++;
    Buf b;
    buf_init(&b);
    buf_puts(&b, "");
    while (jp->p < jp->end) {
        unsigned char c = (unsigned char)*jp->p++;
        if (c == '"') {
            return b.data;
        }
        if (c < 0x20) {
            jp->failed = 1;
            break;
        }
        if (c != '\\') {
            buf_putc(&b, (char)c);
            continue;
        }
        if (jp->p >= jp->end) {
            jp->failed = 1;
            break;
        }
        char esc = *jp->p++;
        switch (esc) {
        case '"':  buf_putc(&b, '"'); break;
        case '\\': buf_putc(&b, '\\'); break;
        case '/':  buf_putc(&b, '/'); break;
        case 'b':  buf_putc(&b, '\b'); break;
        case 'f':  buf_putc(&b, '\f'); break;
        case 'n':  buf_putc(&b, '\n'); break;
        case 'r':  buf_putc(&b, '\r'); break;
        case 't':  buf_putc(&b, '\t'); break;
        case 'u': {
            unsigned cp = 0;
            if (!jp_hex4(jp, &cp)) {
                jp->failed = 1;
                break;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF &&
                jp->end - jp->p >= 6 && jp->p[0] == '\\' && jp->p[1] == 'u') {
                const char *save = jp->p;
                jp->p += 2;
                unsigned lo = 0;
                if (jp_hex4(jp, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else {
                    jp->p = save;
                }
            }
            jp_utf8_append(&b, cp);
            break;
        }
        default:
            jp->failed = 1;
            break;
        }
        if (jp->failed) break;
    }
    jp->failed = 1;
    free(b.data);
    return 0;
}

static Jv *jp_array(JParser *jp) {
    Jv *v = jv_new(JV_ARR);
    jp->p++;                    /* '[' */
    jp_skip(jp);
    if (jp->p < jp->end && *jp->p == ']') {
        jp->p++;
        return v;
    }
    for (;;) {
        Jv *item = jp_value(jp);
        if (jp->failed) {
            jv_free(item);
            jv_free(v);
            return 0;
        }
        Jv **grown = (Jv **)realloc(v->items, sizeof(Jv *) * (size_t)(v->nitems + 1));
        if (!grown) {
            fprintf(stderr, "slyz3c lsp: out of memory\n");
            exit(1);
        }
        v->items = grown;
        v->items[v->nitems++] = item;
        jp_skip(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            jp_skip(jp);
            continue;
        }
        if (jp->p < jp->end && *jp->p == ']') {
            jp->p++;
            return v;
        }
        jp->failed = 1;
        jv_free(v);
        return 0;
    }
}

static Jv *jp_object(JParser *jp) {
    Jv *v = jv_new(JV_OBJ);
    jp->p++;                    /* '{' */
    jp_skip(jp);
    if (jp->p < jp->end && *jp->p == '}') {
        jp->p++;
        return v;
    }
    for (;;) {
        char *key = jp_string(jp);
        if (jp->failed) {
            free(key);
            jv_free(v);
            return 0;
        }
        jp_skip(jp);
        if (jp->p >= jp->end || *jp->p != ':') {
            free(key);
            jp->failed = 1;
            jv_free(v);
            return 0;
        }
        jp->p++;
        jp_skip(jp);
        Jv *val = jp_value(jp);
        if (jp->failed) {
            free(key);
            jv_free(val);
            jv_free(v);
            return 0;
        }
        char **gk = (char **)realloc(v->keys, sizeof(char *) * (size_t)(v->npairs + 1));
        Jv **gv = (Jv **)realloc(v->vals, sizeof(Jv *) * (size_t)(v->npairs + 1));
        if (!gk || !gv) {
            fprintf(stderr, "slyz3c lsp: out of memory\n");
            exit(1);
        }
        v->keys = gk;
        v->vals = gv;
        v->keys[v->npairs] = key;
        v->vals[v->npairs] = val;
        v->npairs++;
        jp_skip(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            jp_skip(jp);
            continue;
        }
        if (jp->p < jp->end && *jp->p == '}') {
            jp->p++;
            return v;
        }
        jp->failed = 1;
        jv_free(v);
        return 0;
    }
}

static Jv *jp_value(JParser *jp) {
    if (++jp->depth > 64) {
        jp->failed = 1;
        jp->depth--;
        return 0;
    }
    jp_skip(jp);
    Jv *result = 0;
    if (jp->p >= jp->end) {
        jp->failed = 1;
        jp->depth--;
        return 0;
    }
    char c = *jp->p;
    if (c == '{') {
        result = jp_object(jp);
    } else if (c == '[') {
        result = jp_array(jp);
    } else if (c == '"') {
        char *s = jp_string(jp);
        if (s) {
            result = jv_new(JV_STR);
            result->sval = s;
        }
    } else if (c == 't' && jp->end - jp->p >= 4 && memcmp(jp->p, "true", 4) == 0) {
        jp->p += 4;
        result = jv_new(JV_BOOL);
        result->bval = 1;
    } else if (c == 'f' && jp->end - jp->p >= 5 && memcmp(jp->p, "false", 5) == 0) {
        jp->p += 5;
        result = jv_new(JV_BOOL);
        result->bval = 0;
    } else if (c == 'n' && jp->end - jp->p >= 4 && memcmp(jp->p, "null", 4) == 0) {
        jp->p += 4;
        result = jv_new(JV_NULL);
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        const char *start = jp->p;
        if (*jp->p == '-') jp->p++;
        while (jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') jp->p++;
        if (jp->p < jp->end && *jp->p == '.') {
            jp->p++;
            while (jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') jp->p++;
        }
        if (jp->p < jp->end && (*jp->p == 'e' || *jp->p == 'E')) {
            jp->p++;
            if (jp->p < jp->end && (*jp->p == '+' || *jp->p == '-')) jp->p++;
            while (jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') jp->p++;
        }
        char tmp[64];
        int n = (int)(jp->p - start);
        if (n <= 0 || n >= (int)sizeof(tmp)) {
            jp->failed = 1;
        } else {
            memcpy(tmp, start, (size_t)n);
            tmp[n] = '\0';
            result = jv_new(JV_NUM);
            result->nval = strtod(tmp, 0);
        }
    } else {
        jp->failed = 1;
    }
    jp->depth--;
    return result;
}

static Jv *json_parse(const char *text, int len) {
    JParser jp;
    jp.p = text;
    jp.end = text + len;
    jp.depth = 0;
    jp.failed = 0;
    Jv *v = jp_value(&jp);
    if (jp.failed) {
        jv_free(v);
        return 0;
    }
    return v;
}

static Jv *jv_get(Jv *obj, const char *key) {
    if (!obj || obj->kind != JV_OBJ) return 0;
    for (int i = 0; i < obj->npairs; i++) {
        if (strcmp(obj->keys[i], key) == 0) return obj->vals[i];
    }
    return 0;
}

static const char *jv_get_string(Jv *obj, const char *key) {
    Jv *v = jv_get(obj, key);
    return (v && v->kind == JV_STR) ? v->sval : 0;
}

static int jv_get_int(Jv *obj, const char *key, int def) {
    Jv *v = jv_get(obj, key);
    return (v && v->kind == JV_NUM) ? (int)v->nval : def;
}

/* ============================================================
 * 帧读写（Content-Length）
 * ============================================================ */

#define LSP_HEADER_MAX   8192
#define LSP_BODY_MAX     (8 * 1024 * 1024)

static int read_frame(Buf *body) {
    char header[LSP_HEADER_MAX];
    int content_length = -1;

    for (;;) {
        if (!fgets(header, (int)sizeof(header), stdin)) return 0;
        /* 去掉行尾 \r\n */
        size_t n = strlen(header);
        while (n > 0 && (header[n - 1] == '\n' || header[n - 1] == '\r')) {
            header[--n] = '\0';
        }
        if (n == 0) break;      /* 空行：头部结束 */
        if (strncmp(header, "Content-Length:", 15) == 0) {
            content_length = atoi(header + 15);
        }
    }

    if (content_length < 0) {
        fprintf(stderr, "slyz3c lsp: missing Content-Length\n");
        return 0;
    }
    if (content_length > LSP_BODY_MAX) {
        fprintf(stderr, "slyz3c lsp: message too large (%d bytes)\n", content_length);
        return 0;
    }

    buf_reserve(body, content_length);
    int got = (int)fread(body->data, 1, (size_t)content_length, stdin);
    if (got != content_length) {
        fprintf(stderr, "slyz3c lsp: truncated body (%d/%d)\n", got, content_length);
        return 0;
    }
    body->data[content_length] = '\0';
    body->len = content_length;
    return 1;
}

static void write_frame(const char *body, int len) {
    printf("Content-Length: %d\r\n\r\n", len);
    fwrite(body, 1, (size_t)len, stdout);
    fflush(stdout);
}

/* ============================================================
 * 文档表
 * ============================================================ */

#define LSP_DOC_MAX      64

typedef struct {
    char *uri;
    char *path;
    char *text;
    int   len;
    int   version;
} LspDoc;

static LspDoc g_docs[LSP_DOC_MAX];
static int g_ndocs = 0;

static void doc_clear(LspDoc *d) {
    free(d->uri);
    free(d->path);
    free(d->text);
    memset(d, 0, sizeof(*d));
}

static int percent_decode(const char *in, char *out, int out_size) {
    int o = 0;
    for (int i = 0; in[i] && o < out_size - 1; i++) {
        if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            int hi = in[i + 1], lo = in[i + 2];
            int hv = (hi >= '0' && hi <= '9') ? hi - '0'
                   : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
                   : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
            int lv = (lo >= '0' && lo <= '9') ? lo - '0'
                   : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
                   : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
            if (hv >= 0 && lv >= 0) {
                out[o++] = (char)((hv << 4) | lv);
                i += 2;
                continue;
            }
        }
        out[o++] = in[i];
    }
    out[o] = '\0';
    return o;
}

static char *dup_string(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) {
        fprintf(stderr, "slyz3c lsp: out of memory\n");
        exit(1);
    }
    memcpy(p, s, n + 1);
    return p;
}

/* file:///d%3A/work/a.slyz3 -> d:/work/a.slyz3 */
static char *uri_to_path(const char *uri) {
    static char decoded[1024];
    const char *rest = uri;
    if (strncmp(uri, "file://", 7) == 0) rest = uri + 7;
    if (rest[0] == '/') rest++;
    int n = percent_decode(rest, decoded, (int)sizeof(decoded));
    if (n >= 2 && decoded[0] == '/' && decoded[2] == ':') {
        decoded[0] = decoded[1];
        decoded[1] = ':';
    }
    return decoded;
}

static LspDoc *doc_find(const char *uri) {
    for (int i = 0; i < g_ndocs; i++) {
        if (strcmp(g_docs[i].uri, uri) == 0) return &g_docs[i];
    }
    return 0;
}

static LspDoc *doc_open(const char *uri) {
    LspDoc *existing = doc_find(uri);
    if (existing) return existing;
    if (g_ndocs >= LSP_DOC_MAX) {
        /* 超出上限时丢弃最早的一个，避免长时间运行把内存吃满。 */
        doc_clear(&g_docs[0]);
        memmove(&g_docs[0], &g_docs[1], sizeof(LspDoc) * (size_t)(g_ndocs - 1));
        g_ndocs--;
    }
    LspDoc *d = &g_docs[g_ndocs++];
    memset(d, 0, sizeof(*d));
    d->uri = dup_string(uri);
    char *path = uri_to_path(uri);
    d->path = dup_string(path);
    return d;
}

static void doc_close(const char *uri) {
    for (int i = 0; i < g_ndocs; i++) {
        if (strcmp(g_docs[i].uri, uri) == 0) {
            doc_clear(&g_docs[i]);
            memmove(&g_docs[i], &g_docs[i + 1], sizeof(LspDoc) * (size_t)(g_ndocs - i - 1));
            g_ndocs--;
            return;
        }
    }
}

static void doc_set_text(LspDoc *d, const char *text) {
    free(d->text);
    d->text = dup_string(text ? text : "");
    d->len = (int)strlen(d->text);
}

/* ============================================================
 * 位置换算：编译器 (1-based 行, 按字节列) -> LSP (0-based 行, UTF-16 列)
 * ============================================================ */

static int utf8_seq_len(unsigned char c) {
    if ((c & 0x80) == 0) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static void lsp_position(const char *text, int len, int line1, int col1,
                         int *out_line, int *out_char) {
    int line = 1;
    int i = 0;
    while (i < len && line < line1) {
        if (text[i] == '\n') line++;
        i++;
    }
    int line_start = i;
    int target = line_start + (col1 > 0 ? col1 - 1 : 0);
    if (target > len) target = len;

    int units = 0;
    int p = line_start;
    while (p < target) {
        int step = utf8_seq_len((unsigned char)text[p]);
        if (p + step > target) break;
        units += (step == 4) ? 2 : 1;
        p += step;
    }
    *out_line = line1 - 1;
    if (*out_line < 0) *out_line = 0;
    *out_char = units;
}

/* 行尾的 UTF-16 列号，用来把诊断范围拉到整行末尾。 */
static int lsp_line_end_char(const char *text, int len, int line0) {
    int line = 0;
    int i = 0;
    while (i < len && line < line0) {
        if (text[i] == '\n') line++;
        i++;
    }
    int units = 0;
    while (i < len && text[i] != '\n' && text[i] != '\r') {
        int step = utf8_seq_len((unsigned char)text[i]);
        if (i + step > len) break;
        units += (step == 4) ? 2 : 1;
        i += step;
    }
    return units;
}

/* ============================================================
 * 诊断发布
 * ============================================================ */

#define LSP_DIAG_MAX 256

/* 编译器只有一份全局 AST，所有符号查询都读它。workspace/symbol 会遍历
 * 多个文档，若不记录"当前分析的是谁"，后续 documentSymbol 就会拿到
 * 别的文件的符号。这里用 (文档指针, 版本号) 做一次简单缓存。 */
static LspDoc *g_analyzed_doc = 0;
static int g_analyzed_version = -1;

static int analyze_doc(LspDoc *d, Slyz3LspDiag *diags, int max) {
    int n = slyz3_analyze_source(d->path, d->text, d->len, diags, max);
    g_analyzed_doc = d;
    g_analyzed_version = d->version;
    return n;
}

static void ensure_analyzed(LspDoc *d) {
    if (g_analyzed_doc == d && g_analyzed_version == d->version) return;
    static Slyz3LspDiag diags[LSP_DIAG_MAX];
    analyze_doc(d, diags, LSP_DIAG_MAX);
}

static void publish_diagnostics(LspDoc *d) {
    if (!d || !d->text) return;

    static Slyz3LspDiag diags[LSP_DIAG_MAX];
    int count = analyze_doc(d, diags, LSP_DIAG_MAX);

    Buf b;
    buf_init(&b);
    buf_puts(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    buf_json_string(&b, d->uri);
    buf_printf(&b, ",\"version\":%d,\"diagnostics\":[", d->version);

    for (int i = 0; i < count; i++) {
        int sl = 0, sc = 0;
        lsp_position(d->text, d->len, diags[i].line, diags[i].col, &sl, &sc);
        int el = sl;
        int ec = lsp_line_end_char(d->text, d->len, sl);
        if (ec < sc) ec = sc;

        if (i) buf_putc(&b, ',');
        buf_printf(&b, "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                       "\"end\":{\"line\":%d,\"character\":%d}},"
                       "\"severity\":%d,\"source\":\"slyz3c\",\"message\":",
                   sl, sc, el, ec, diags[i].severity ? 2 : 1);
        buf_json_string(&b, diags[i].message);
        buf_putc(&b, '}');
    }

    buf_puts(&b, "]}}");
    write_frame(b.data, b.len);
    buf_free(&b);
}

/* ============================================================
 * 消息处理
 * ============================================================ */

static void send_response_ok(Jv *id) {
    Buf b;
    buf_init(&b);
    buf_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->kind == JV_NUM) buf_printf(&b, "%d", (int)id->nval);
    else if (id && id->kind == JV_STR) buf_json_string(&b, id->sval);
    else buf_puts(&b, "null");
    buf_puts(&b, ",\"result\":null}");
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void send_error(Jv *id, int code, const char *message) {
    Buf b;
    buf_init(&b);
    buf_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->kind == JV_NUM) buf_printf(&b, "%d", (int)id->nval);
    else if (id && id->kind == JV_STR) buf_json_string(&b, id->sval);
    else buf_puts(&b, "null");
    buf_printf(&b, ",\"error\":{\"code\":%d,\"message\":", code);
    buf_json_string(&b, message);
    buf_puts(&b, "}}");
    write_frame(b.data, b.len);
    buf_free(&b);
}

/* ============================================================
 * 文本级定位：只判断标识符边界，不做任何语法判断
 * ============================================================ */

static int is_ident_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.';
}

/* LSP (行, UTF-16 列) -> 字节偏移 */
static int offset_at(const char *text, int len, int line0, int char0) {
    int line = 0;
    int i = 0;
    while (i < len && line < line0) {
        if (text[i] == '\n') line++;
        i++;
    }
    int units = 0;
    while (i < len && units < char0) {
        int step = utf8_seq_len((unsigned char)text[i]);
        if (i + step > len) break;
        int u = (step == 4) ? 2 : 1;
        if (units + u > char0) break;
        units += u;
        i += step;
    }
    return i;
}

/* 取光标处的标识符（允许 fs.write 这种点号形式），返回 1 表示命中 */
static int ident_span(const char *text, int len, int line0, int char0,
                      int *out_start, int *out_end) {
    int pos = offset_at(text, len, line0, char0);
    int s = pos;
    int e = pos;
    while (s > 0 && is_ident_char((unsigned char)text[s - 1])) s--;
    while (e < len && is_ident_char((unsigned char)text[e])) e++;
    while (s < e && text[s] == '.') s++;
    while (e > s && text[e - 1] == '.') e--;
    if (e <= s) return 0;
    *out_start = s;
    *out_end = e;
    return 1;
}

static void cursor_position(Jv *params, int *line0, int *char0) {
    Jv *pos = jv_get(params, "position");
    *line0 = jv_get_int(pos, "line", 0);
    *char0 = jv_get_int(pos, "character", 0);
}

static int lookup_symbol(const Slyz3Symbol *syms, int n, const char *name, Slyz3Symbol *found) {
    for (int i = 0; i < n; i++) {
        if (strcmp(syms[i].name, name) == 0) {
            *found = syms[i];
            return 1;
        }
    }
    return 0;
}

static int lookup_builtin(const char *name, int *argc) {
    char tmp[SLYZ3_SYM_NAME_MAX];
    int n = slyz3_builtin_count();
    for (int i = 0; i < n; i++) {
        int a = 0;
        if (!slyz3_builtin_at(i, tmp, (int)sizeof(tmp), &a)) continue;
        if (strcmp(tmp, name) == 0) {
            *argc = a;
            return 1;
        }
    }
    return 0;
}

static void write_id(Buf *b, Jv *id) {
    buf_puts(b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->kind == JV_NUM) buf_printf(b, "%d", (int)id->nval);
    else if (id && id->kind == JV_STR) buf_json_string(b, id->sval);
    else buf_puts(b, "null");
    buf_puts(b, ",\"result\":");
}

/* 声明位置 -> LSP range 片段 */
static void write_symbol_range(Buf *b, const char *text, int len,
                               int line1, int col1) {
    int sl = 0, sc = 0;
    lsp_position(text, len, line1, col1, &sl, &sc);
    int ec = lsp_line_end_char(text, len, sl);
    if (ec < sc) ec = sc;
    buf_printf(b, "{\"start\":{\"line\":%d,\"character\":%d},"
                  "\"end\":{\"line\":%d,\"character\":%d}}", sl, sc, sl, ec);
}

static int symbol_kind_lsp(int kind) {
    switch (kind) {
    case SLYZ3_SYM_FUNCTION: return 12;   /* Function */
    case SLYZ3_SYM_HANDLER:  return 24;   /* Event */
    case SLYZ3_SYM_BUILTIN:  return 12;   /* Function */
    default:                 return 13;   /* Variable */
    }
}

static LspDoc *doc_from_params(Jv *params) {
    Jv *td = jv_get(params, "textDocument");
    if (!td) return 0;
    const char *uri = jv_get_string(td, "uri");
    if (!uri) return 0;
    return doc_find(uri);
}

/* ============================================================
 * 特性：文档符号 / 补全 / 悬停 / 跳转定义
 * ============================================================ */

#define LSP_SYM_MAX 512

static void handle_document_symbol(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }

    ensure_analyzed(d);
    static Slyz3Symbol syms[LSP_SYM_MAX];
    int n = slyz3_collect_symbols(syms, LSP_SYM_MAX);

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    for (int i = 0; i < n; i++) {
        if (i) buf_putc(&b, ',');
        buf_puts(&b, "{\"name\":");
        buf_json_string(&b, syms[i].name);
        buf_puts(&b, ",\"detail\":");
        buf_json_string(&b, syms[i].detail);
        buf_printf(&b, ",\"kind\":%d,\"range\":", symbol_kind_lsp(syms[i].kind));
        write_symbol_range(&b, d->text, d->len, syms[i].line, syms[i].col);
        buf_puts(&b, ",\"selectionRange\":");
        write_symbol_range(&b, d->text, d->len, syms[i].line, syms[i].col);
        buf_putc(&b, '}');
    }
    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_completion(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }

    ensure_analyzed(d);
    static Slyz3Symbol syms[LSP_SYM_MAX];
    int n = slyz3_collect_symbols(syms, LSP_SYM_MAX);

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    int first = 1;

    int nkw = slyz3_keyword_count();
    for (int i = 0; i < nkw; i++) {
        char kw[64];
        if (!slyz3_keyword_at(i, kw, (int)sizeof(kw))) continue;
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_puts(&b, "{\"label\":");
        buf_json_string(&b, kw);
        buf_puts(&b, ",\"kind\":14,\"detail\":\"关键字\"}");
    }

    for (int i = 0; i < n; i++) {
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_puts(&b, "{\"label\":");
        buf_json_string(&b, syms[i].name);
        buf_printf(&b, ",\"kind\":%d,\"detail\":", symbol_kind_lsp(syms[i].kind));
        buf_json_string(&b, syms[i].detail);
        buf_putc(&b, '}');
    }

    int nb = slyz3_builtin_count();
    for (int i = 0; i < nb; i++) {
        char name[SLYZ3_SYM_NAME_MAX];
        int argc = 0;
        if (!slyz3_builtin_at(i, name, (int)sizeof(name), &argc)) continue;
        char detail[SLYZ3_SYM_DETAIL_MAX];
        snprintf(detail, sizeof(detail), "内建 %s/%d", name, argc);
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_puts(&b, "{\"label\":");
        buf_json_string(&b, name);
        buf_puts(&b, ",\"kind\":3,\"detail\":");
        buf_json_string(&b, detail);
        buf_putc(&b, '}');
    }

    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_hover(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    int line0 = 0, char0 = 0;
    cursor_position(params, &line0, &char0);
    int s = 0, e = 0;
    if (!ident_span(d->text, d->len, line0, char0, &s, &e)) {
        send_response_ok(id);
        return;
    }

    char name[SLYZ3_SYM_NAME_MAX];
    int name_len = e - s;
    if (name_len >= (int)sizeof(name)) name_len = (int)sizeof(name) - 1;
    memcpy(name, d->text + s, (size_t)name_len);
    name[name_len] = '\0';

    ensure_analyzed(d);
    static Slyz3Symbol syms[LSP_SYM_MAX];
    int n = slyz3_collect_symbols(syms, LSP_SYM_MAX);

    char detail[SLYZ3_SYM_DETAIL_MAX];
    detail[0] = '\0';
    Slyz3Symbol found;
    if (lookup_symbol(syms, n, name, &found)) {
        snprintf(detail, sizeof(detail), "%s", found.detail);
    } else {
        int argc = 0;
        if (lookup_builtin(name, &argc)) {
            snprintf(detail, sizeof(detail), "%s/%d  （编译器内建）", name, argc);
        }
    }

    if (!detail[0]) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_puts(&b, "{\"contents\":{\"kind\":\"markdown\",\"value\":");
    char md[SLYZ3_SYM_DETAIL_MAX + 32];
    snprintf(md, sizeof(md), "```slyz\n%s\n```", detail);
    buf_json_string(&b, md);
    buf_puts(&b, "}}");
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_definition(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    int line0 = 0, char0 = 0;
    cursor_position(params, &line0, &char0);
    int s = 0, e = 0;
    if (!ident_span(d->text, d->len, line0, char0, &s, &e)) {
        send_response_ok(id);
        return;
    }

    char name[SLYZ3_SYM_NAME_MAX];
    int name_len = e - s;
    if (name_len >= (int)sizeof(name)) name_len = (int)sizeof(name) - 1;
    memcpy(name, d->text + s, (size_t)name_len);
    name[name_len] = '\0';

    ensure_analyzed(d);
    static Slyz3Symbol syms[LSP_SYM_MAX];
    int n = slyz3_collect_symbols(syms, LSP_SYM_MAX);
    Slyz3Symbol found;
    if (!lookup_symbol(syms, n, name, &found)) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    buf_puts(&b, "{\"uri\":");
    buf_json_string(&b, d->uri);
    buf_puts(&b, ",\"range\":");
    write_symbol_range(&b, d->text, d->len, found.line, found.col);
    buf_puts(&b, "}]");
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

/* 字节偏移 -> LSP (0-based 行, UTF-16 列) */
static void lsp_position_from_offset(const char *text, int len, int offset,
                                     int *out_line, int *out_char) {
    if (offset > len) offset = len;
    int line = 0;
    int line_start = 0;
    for (int i = 0; i < offset; i++) {
        if (text[i] == '\n') {
            line++;
            line_start = i + 1;
        }
    }
    int units = 0;
    int p = line_start;
    while (p < offset) {
        int step = utf8_seq_len((unsigned char)text[p]);
        if (p + step > offset) break;
        units += (step == 4) ? 2 : 1;
        p += step;
    }
    *out_line = line;
    *out_char = units;
}

static void write_offset_range(Buf *b, const char *text, int len, int start, int end) {
    int sl = 0, sc = 0, el = 0, ec = 0;
    lsp_position_from_offset(text, len, start, &sl, &sc);
    lsp_position_from_offset(text, len, end, &el, &ec);
    buf_printf(b, "{\"start\":{\"line\":%d,\"character\":%d},"
                  "\"end\":{\"line\":%d,\"character\":%d}}", sl, sc, el, ec);
}

/* ============================================================
 * 第二批：折叠、文档内高亮、选择范围
 * ============================================================ */

static void handle_folding_range(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');

    int stack[512];
    int sp = 0;
    int line = 0;
    int first = 1;
    for (int i = 0; i < d->len; i++) {
        char c = d->text[i];
        if (c == '\n') {
            line++;
        } else if (c == '{') {
            if (sp < (int)(sizeof(stack) / sizeof(stack[0]))) stack[sp++] = line;
        } else if (c == '}') {
            if (sp > 0) {
                int start = stack[--sp];
                if (line > start) {
                    if (!first) buf_putc(&b, ',');
                    first = 0;
                    buf_printf(&b, "{\"startLine\":%d,\"endLine\":%d}", start, line);
                }
            }
        }
    }

    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_document_highlight(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    int line0 = 0, char0 = 0;
    cursor_position(params, &line0, &char0);
    int s = 0, e = 0;
    if (!ident_span(d->text, d->len, line0, char0, &s, &e)) {
        send_response_ok(id);
        return;
    }

    char name[SLYZ3_SYM_NAME_MAX];
    int name_len = e - s;
    if (name_len >= (int)sizeof(name)) name_len = (int)sizeof(name) - 1;
    memcpy(name, d->text + s, (size_t)name_len);
    name[name_len] = '\0';

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    int first = 1;
    for (int i = 0; i + name_len <= d->len; i++) {
        if (memcmp(d->text + i, name, (size_t)name_len) != 0) continue;
        if (i > 0 && is_ident_char((unsigned char)d->text[i - 1])) continue;
        int end = i + name_len;
        if (end < d->len && is_ident_char((unsigned char)d->text[end])) continue;
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_puts(&b, "{\"range\":");
        write_offset_range(&b, d->text, d->len, i, end);
        buf_puts(&b, ",\"kind\":1}");
        i = end - 1;
    }
    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_selection_range(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    Jv *positions = jv_get(params, "positions");
    if (!positions || positions->kind != JV_ARR) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');

    for (int k = 0; k < positions->nitems; k++) {
        int line0 = jv_get_int(positions->items[k], "line", 0);
        int char0 = jv_get_int(positions->items[k], "character", 0);
        int pos = offset_at(d->text, d->len, line0, char0);

        int ls = 0, cs = 0, le = 0, ce = 0;
        lsp_position_from_offset(d->text, d->len, pos, &ls, &cs);
        (void)cs;

        /* 第一层：整行 */
        int line_start = pos;
        while (line_start > 0 && d->text[line_start - 1] != '\n') line_start--;
        int line_end = pos;
        while (line_end < d->len && d->text[line_end] != '\n') line_end++;

        int sl = 0, sc = 0, el = 0, ec = 0;
        lsp_position_from_offset(d->text, d->len, line_start, &sl, &sc);
        lsp_position_from_offset(d->text, d->len, line_end, &el, &ec);
        (void)le;
        (void)ce;

        if (k) buf_putc(&b, ',');
        buf_printf(&b, "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                       "\"end\":{\"line\":%d,\"character\":%d}},"
                       "\"parent\":{\"range\":{\"start\":{\"line\":0,\"character\":0},"
                       "\"end\":{\"line\":%d,\"character\":0}}}}",
                   sl, sc, el, ec, ls);
    }

    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

/* ============================================================
 * 语义高亮：token 流来自编译器词法
 * ============================================================ */

#define LSP_TOKEN_MAX 16384

static void handle_semantic_tokens(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }

    ensure_analyzed(d);
    static Slyz3Symbol syms[LSP_SYM_MAX];
    int nsym = slyz3_collect_symbols(syms, LSP_SYM_MAX);

    static Slyz3Token toks[LSP_TOKEN_MAX];
    int nt = slyz3_scan_tokens(d->text, d->len, toks, LSP_TOKEN_MAX);

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_puts(&b, "{\"data\":[");
    int prev_line = 0;
    int prev_char = 0;
    int first = 1;

    for (int i = 0; i < nt; i++) {
        int sl = 0, sc = 0, el = 0, ec = 0;
        lsp_position_from_offset(d->text, d->len, toks[i].start, &sl, &sc);
        lsp_position_from_offset(d->text, d->len, toks[i].end, &el, &ec);
        /* LSP 的语义 token 必须单行；跨行字符串直接跳过，
         * 交给编辑器的普通语法着色兜底。 */
        if (sl != el) continue;
        int width = ec - sc;
        if (width <= 0) continue;

        int type;
        if (toks[i].kind == SLYZ3_TOK_KEYWORD) {
            type = 0;
        } else if (toks[i].kind == SLYZ3_TOK_IDENT) {
            type = 2;
            int nlen = toks[i].end - toks[i].start;
            char name[SLYZ3_SYM_NAME_MAX];
            if (nlen > 0 && nlen < (int)sizeof(name)) {
                memcpy(name, d->text + toks[i].start, (size_t)nlen);
                name[nlen] = '\0';
                for (int k = 0; k < nsym; k++) {
                    if (syms[k].name[0] && strcmp(syms[k].name, name) == 0) {
                        if (syms[k].kind == SLYZ3_SYM_FUNCTION) type = 1;
                        break;
                    }
                }
            }
        } else if (toks[i].kind == SLYZ3_TOK_NUMBER) {
            type = 3;
        } else if (toks[i].kind == SLYZ3_TOK_STRING) {
            type = 4;
        } else {
            type = 5;
        }

        int dl = sl - prev_line;
        int dc = (dl == 0) ? (sc - prev_char) : sc;
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_printf(&b, "%d,%d,%d,%d,0", dl, dc, width, type);
        prev_line = sl;
        prev_char = sc;
    }

    buf_puts(&b, "]}");
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

/* ============================================================
 * 导航与重构：引用、重命名、工作区符号
 * ============================================================ */

/* 扫描一个文档里所有同名标识符，写入 Location 数组（不含开头 '[' 与结尾 ']'）。 */
static int write_occurrences(Buf *b, LspDoc *d, const char *name, int first) {
    int name_len = (int)strlen(name);
    if (name_len <= 0) return first;
    for (int i = 0; i + name_len <= d->len; i++) {
        if (memcmp(d->text + i, name, (size_t)name_len) != 0) continue;
        if (i > 0 && is_ident_char((unsigned char)d->text[i - 1])) continue;
        int end = i + name_len;
        if (end < d->len && is_ident_char((unsigned char)d->text[end])) continue;

        if (!first) buf_putc(b, ',');
        first = 0;
        buf_puts(b, "{\"uri\":");
        buf_json_string(b, d->uri);
        buf_puts(b, ",\"range\":");
        write_offset_range(b, d->text, d->len, i, end);
        buf_putc(b, '}');
        i = end - 1;
    }
    return first;
}

/* 把光标处的标识符取出来，失败返回 0。 */
static int ident_at_cursor(LspDoc *d, Jv *params, char *name, int name_size,
                           int *out_start, int *out_end) {
    int line0 = 0, char0 = 0;
    cursor_position(params, &line0, &char0);
    int s = 0, e = 0;
    if (!ident_span(d->text, d->len, line0, char0, &s, &e)) return 0;
    int n = e - s;
    if (n <= 0 || n >= name_size) return 0;
    memcpy(name, d->text + s, (size_t)n);
    name[n] = '\0';
    if (out_start) *out_start = s;
    if (out_end) *out_end = e;
    return 1;
}

static void handle_references(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    char name[SLYZ3_SYM_NAME_MAX];
    if (!ident_at_cursor(d, params, name, (int)sizeof(name), 0, 0)) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    write_occurrences(&b, d, name, 1);
    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_prepare_rename(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    char name[SLYZ3_SYM_NAME_MAX];
    int s = 0, e = 0;
    if (!ident_at_cursor(d, params, name, (int)sizeof(name), &s, &e)) {
        send_response_ok(id);
        return;
    }

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_puts(&b, "{\"range\":");
    write_offset_range(&b, d->text, d->len, s, e);
    buf_puts(&b, ",\"placeholder\":");
    buf_json_string(&b, name);
    buf_putc(&b, '}');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_rename(Jv *id, Jv *params) {
    LspDoc *d = doc_from_params(params);
    if (!d || !d->text) {
        send_response_ok(id);
        return;
    }
    const char *new_name = jv_get_string(params, "newName");
    char old_name[SLYZ3_SYM_NAME_MAX];
    if (!new_name || !new_name[0] ||
        !ident_at_cursor(d, params, old_name, (int)sizeof(old_name), 0, 0)) {
        send_response_ok(id);
        return;
    }

    /* 新名字必须是合法标识符，否则拒绝整个重命名。 */
    for (const char *p = new_name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            send_error(id, -32602, "newName is not a valid identifier");
            return;
        }
    }

    int name_len = (int)strlen(old_name);
    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_puts(&b, "{\"changes\":{");
    buf_json_string(&b, d->uri);
    buf_puts(&b, ":[");
    int first = 1;
    for (int i = 0; i + name_len <= d->len; i++) {
        if (memcmp(d->text + i, old_name, (size_t)name_len) != 0) continue;
        if (i > 0 && is_ident_char((unsigned char)d->text[i - 1])) continue;
        int end = i + name_len;
        if (end < d->len && is_ident_char((unsigned char)d->text[end])) continue;
        if (!first) buf_putc(&b, ',');
        first = 0;
        buf_puts(&b, "{\"range\":");
        write_offset_range(&b, d->text, d->len, i, end);
        buf_puts(&b, ",\"newText\":");
        buf_json_string(&b, new_name);
        buf_putc(&b, '}');
        i = end - 1;
    }
    buf_puts(&b, "]}}");
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_workspace_symbol(Jv *id, Jv *params) {
    const char *query = jv_get_string(params, "query");

    Buf b;
    buf_init(&b);
    write_id(&b, id);
    buf_putc(&b, '[');
    int first = 1;

    for (int i = 0; i < g_ndocs; i++) {
        LspDoc *d = &g_docs[i];
        if (!d->text || !d->uri) continue;
        ensure_analyzed(d);
        static Slyz3Symbol syms[LSP_SYM_MAX];
        int n = slyz3_collect_symbols(syms, LSP_SYM_MAX);
        for (int k = 0; k < n; k++) {
            if (query && query[0] && !strstr(syms[k].name, query)) continue;
            if (!first) buf_putc(&b, ',');
            first = 0;
            buf_puts(&b, "{\"name\":");
            buf_json_string(&b, syms[k].name);
            buf_printf(&b, ",\"kind\":%d,\"location\":{\"uri\":", symbol_kind_lsp(syms[k].kind));
            buf_json_string(&b, d->uri);
            buf_puts(&b, ",\"range\":");
            write_symbol_range(&b, d->text, d->len, syms[k].line, syms[k].col);
            buf_puts(&b, "}}");
        }
    }

    buf_putc(&b, ']');
    buf_putc(&b, '}');
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_initialize(Jv *id) {
    Buf b;
    buf_init(&b);
    buf_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (id && id->kind == JV_NUM) buf_printf(&b, "%d", (int)id->nval);
    else if (id && id->kind == JV_STR) buf_json_string(&b, id->sval);
    else buf_puts(&b, "null");
    buf_puts(&b, ",\"result\":{");
    buf_puts(&b, "\"capabilities\":{");
    /* 全量同步：change = 1。保存时把内容一并送来，便于立即重算诊断。 */
    buf_puts(&b, "\"textDocumentSync\":{\"openClose\":true,\"change\":1,"
                 "\"save\":{\"includeText\":true}}");
    buf_puts(&b, ",\"positionEncoding\":\"utf-16\"");
    buf_puts(&b, ",\"completionProvider\":{\"resolveProvider\":false,"
                 "\"triggerCharacters\":[\".\"]}");
    buf_puts(&b, ",\"hoverProvider\":true");
    buf_puts(&b, ",\"definitionProvider\":true");
    buf_puts(&b, ",\"documentSymbolProvider\":true");
    buf_puts(&b, ",\"foldingRangeProvider\":true");
    buf_puts(&b, ",\"documentHighlightProvider\":true");
    buf_puts(&b, ",\"selectionRangeProvider\":true");
    buf_puts(&b, ",\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":"
                 "[\"keyword\",\"function\",\"variable\",\"number\",\"string\",\"operator\"],"
                 "\"tokenModifiers\":[]},\"full\":true}");
    buf_puts(&b, ",\"referencesProvider\":true");
    buf_puts(&b, ",\"renameProvider\":{\"prepareProvider\":true}");
    buf_puts(&b, ",\"workspaceSymbolProvider\":true");
    buf_puts(&b, "},\"serverInfo\":{\"name\":\"slyz3c\",\"version\":\"3.0\"}}}");
    write_frame(b.data, b.len);
    buf_free(&b);
}

static void handle_did_open(Jv *params) {
    Jv *td = jv_get(params, "textDocument");
    if (!td) return;
    const char *uri = jv_get_string(td, "uri");
    const char *text = jv_get_string(td, "text");
    if (!uri) return;
    LspDoc *d = doc_open(uri);
    d->version = jv_get_int(td, "version", 0);
    doc_set_text(d, text);
    publish_diagnostics(d);
}

static void handle_did_change(Jv *params) {
    Jv *td = jv_get(params, "textDocument");
    if (!td) return;
    const char *uri = jv_get_string(td, "uri");
    if (!uri) return;
    LspDoc *d = doc_find(uri);
    if (!d) return;
    d->version = jv_get_int(td, "version", d->version);

    Jv *changes = jv_get(params, "contentChanges");
    if (changes && changes->kind == JV_ARR && changes->nitems > 0) {
        /* 全量同步约定：取最后一项的 text。若客户端发来带 range 的增量，
         * 这里的 change = 1 已经声明只支持全量，客户端不会这样发。 */
        Jv *last = changes->items[changes->nitems - 1];
        const char *text = jv_get_string(last, "text");
        if (text) doc_set_text(d, text);
    }
    publish_diagnostics(d);
}

static void handle_did_close(Jv *params) {
    Jv *td = jv_get(params, "textDocument");
    if (!td) return;
    const char *uri = jv_get_string(td, "uri");
    if (!uri) return;
    LspDoc *d = doc_find(uri);
    if (d) {
        /* 关闭后清空诊断，避免编辑器里残留红波浪线。 */
        Buf b;
        buf_init(&b);
        buf_puts(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
                     "\"params\":{\"uri\":");
        buf_json_string(&b, uri);
        buf_puts(&b, ",\"diagnostics\":[]}}");
        write_frame(b.data, b.len);
        buf_free(&b);
    }
    doc_close(uri);
}

static void handle_did_save(Jv *params) {
    Jv *td = jv_get(params, "textDocument");
    if (!td) return;
    const char *uri = jv_get_string(td, "uri");
    if (!uri) return;
    LspDoc *d = doc_find(uri);
    if (!d) return;
    const char *text = jv_get_string(params, "text");
    if (text) doc_set_text(d, text);
    publish_diagnostics(d);
}

int slyz3_lsp_run(void) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    Buf body;
    buf_init(&body);
    int initialized = 0;

    for (;;) {
        body.len = 0;
        if (!read_frame(&body)) break;

        Jv *msg = json_parse(body.data, body.len);
        if (!msg) {
            /* 解析失败时无法拿到 id，按协议只能忽略这条消息。 */
            fprintf(stderr, "slyz3c lsp: malformed JSON message\n");
            continue;
        }

        const char *method = jv_get_string(msg, "method");
        Jv *id = jv_get(msg, "id");
        Jv *params = jv_get(msg, "params");
        int is_request = (id != 0);

        if (!method) {
            /* 客户端发来的响应（例如对服务端请求的回复），当前服务端不发请求，忽略。 */
            jv_free(msg);
            continue;
        }

        if (strcmp(method, "initialize") == 0) {
            handle_initialize(id);
            initialized = 1;
        } else if (strcmp(method, "initialized") == 0) {
            /* 通知，无响应 */
        } else if (strcmp(method, "shutdown") == 0) {
            if (is_request) send_response_ok(id);
        } else if (strcmp(method, "exit") == 0) {
            jv_free(msg);
            break;
        } else if (strcmp(method, "textDocument/didOpen") == 0) {
            handle_did_open(params);
        } else if (strcmp(method, "textDocument/didChange") == 0) {
            handle_did_change(params);
        } else if (strcmp(method, "textDocument/didClose") == 0) {
            handle_did_close(params);
        } else if (strcmp(method, "textDocument/didSave") == 0) {
            handle_did_save(params);
        } else if (strcmp(method, "textDocument/documentSymbol") == 0) {
            if (is_request) handle_document_symbol(id, params);
        } else if (strcmp(method, "textDocument/completion") == 0) {
            if (is_request) handle_completion(id, params);
        } else if (strcmp(method, "textDocument/hover") == 0) {
            if (is_request) handle_hover(id, params);
        } else if (strcmp(method, "textDocument/definition") == 0) {
            if (is_request) handle_definition(id, params);
        } else if (strcmp(method, "textDocument/foldingRange") == 0) {
            if (is_request) handle_folding_range(id, params);
        } else if (strcmp(method, "textDocument/documentHighlight") == 0) {
            if (is_request) handle_document_highlight(id, params);
        } else if (strcmp(method, "textDocument/selectionRange") == 0) {
            if (is_request) handle_selection_range(id, params);
        } else if (strcmp(method, "textDocument/semanticTokens/full") == 0) {
            if (is_request) handle_semantic_tokens(id, params);
        } else if (strcmp(method, "textDocument/references") == 0) {
            if (is_request) handle_references(id, params);
        } else if (strcmp(method, "textDocument/prepareRename") == 0) {
            if (is_request) handle_prepare_rename(id, params);
        } else if (strcmp(method, "textDocument/rename") == 0) {
            if (is_request) handle_rename(id, params);
        } else if (strcmp(method, "workspace/symbol") == 0) {
            if (is_request) handle_workspace_symbol(id, params);
        } else if (strcmp(method, "$/cancelRequest") == 0) {
            /* 通知，无响应；分析是同步的，没有可取消的任务。 */
        } else {
            if (is_request) {
                send_error(id, -32601, "method not found");
            }
        }

        jv_free(msg);
    }

    buf_free(&body);
    for (int i = 0; i < g_ndocs; i++) doc_clear(&g_docs[i]);
    g_ndocs = 0;
    (void)initialized;
    return 0;
}
