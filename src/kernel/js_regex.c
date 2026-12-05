/* ============================================================
 * js_regex.c - 正则表达式引擎
 * ------------------------------------------------------------
 * 递归下降解析 -> AST -> 回溯字节码。
 * 支持：字面量、字符类、.、分组/捕获、非捕获组、前瞻/后顾、
 *       * + ? {m,n}（贪婪/惰性）、^ $ \b \B、反向引用、
 *       i/m/s/g/y 标志、\d \w \s 等转义。
 * ============================================================ */

#include "js_internal.h"

/* ---------------- 指令 ---------------- */

enum {
    I_CHAR = 1,
    I_ANY,
    I_CLASS,
    I_SAVE,
    I_SPLIT,
    I_JMP,
    I_BOL,
    I_EOL,
    I_WORDB,
    I_NWORDB,
    I_BACKREF,
    I_LOOK,
    I_MATCH
};

struct RClass {
    uint8_t bits[32];
    int negate;
    uint16_t *rlo;
    uint16_t *rhi;
    int nr;
    int rcap;
};

struct RInst {
    uint8_t op;
    int     ch;
    int     x;
    int     y;
    int     slot;
    struct RClass *cls;
    struct RInst  *sub;
    int     sub_len;
    int     neg;
    int     behind;
};

struct JsRegex {
    struct RInst *code;
    int code_len;
    int flags;
    int group_count;
    uint16_t *source;
    uint32_t source_len;
};

/* ---------------- AST ---------------- */

enum {
    R_CHAR = 1,
    R_ANY,
    R_CLASS,
    R_SEQ,
    R_ALT,
    R_REPEAT,
    R_GROUP,
    R_BOL,
    R_EOL,
    R_WORDB,
    R_NWORDB,
    R_BACKREF,
    R_LOOK,
    R_EMPTY
};

typedef struct RNode RNode;

struct RNode {
    int type;
    int ch;
    int min;
    int max;       /* -1 = 无限 */
    int greedy;
    int group;     /* 捕获组编号，0 表示非捕获 */
    int neg;       /* 负向前瞻/后顾 */
    int behind;    /* 后顾 */
    int flags;     /* 1 = i */
    struct RClass *cls;
    RNode *child;
    RNode **kids;
    int n;
    int cap;
};

struct RCompiler {
    JsRuntime *rt;
    const uint16_t *p;
    uint32_t len;
    uint32_t pos;
    int flags;
    int group_count;
    int err;
    char errmsg[64];
};

static RNode *rnode_new(JsRuntime *rt, int type) {
    RNode *n = (RNode *)js_allocz(rt, (uint32_t)sizeof(RNode));
    if (!n) return 0;
    n->type = type;
    n->max = 1;
    n->greedy = 1;
    return n;
}

static void rnode_add(JsRuntime *rt, RNode *n, RNode *kid) {
    if (!n || !kid) return;
    if (n->n >= n->cap) {
        int cap = n->cap ? n->cap * 2 : 4;
        RNode **nk = (RNode **)js_allocz(rt, (uint32_t)cap *
                                              (uint32_t)sizeof(RNode *));
        if (!nk) return;
        for (int i = 0; i < n->n; i++) nk[i] = n->kids[i];
        n->kids = nk;
        n->cap = cap;
    }
    n->kids[n->n++] = kid;
}

static void cl_err(struct RCompiler *c, const char *msg) {
    if (c->err) return;
    c->err = 1;
    int i = 0;
    while (msg[i] && i < (int)sizeof(c->errmsg) - 1) {
        c->errmsg[i] = msg[i];
        i++;
    }
    c->errmsg[i] = '\0';
}

/* ---------------- 解析 ---------------- */

static RNode *parse_alt(struct RCompiler *c);

static int is_word16(uint32_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_';
}

static void class_add_ch(struct RClass *cl, uint32_t ch) {
    if (ch < 256) {
        cl->bits[ch >> 3] |= (uint8_t)(1u << (ch & 7));
        return;
    }
    if (cl->nr >= cl->rcap) return;   /* 极小概率；忽略超出的范围 */
    cl->rlo[cl->nr] = (uint16_t)ch;
    cl->rhi[cl->nr] = (uint16_t)ch;
    cl->nr++;
}

static void class_add_range(struct RClass *cl, uint32_t lo, uint32_t hi) {
    if (lo > hi) return;
    if (hi < 256) {
        for (uint32_t ch = lo; ch <= hi; ch++) class_add_ch(cl, ch);
        return;
    }
    if (lo < 256) {
        for (uint32_t ch = lo; ch < 256; ch++) class_add_ch(cl, ch);
        lo = 256;
    }
    /* 非 Latin-1 范围按区间表保存，容量受 rcap（64 段）限制 */
    for (uint32_t ch = lo; ch <= hi && cl->nr < cl->rcap; ch++) {
        cl->rlo[cl->nr] = (uint16_t)ch;
        cl->rhi[cl->nr] = (uint16_t)ch;
        cl->nr++;
    }
}

static void class_fold(struct RClass *cl) {
    for (int ch = 'A'; ch <= 'Z'; ch++) {
        if (cl->bits[ch >> 3] & (1u << (ch & 7))) {
            int lo = ch + 32;
            cl->bits[lo >> 3] |= (uint8_t)(1u << (lo & 7));
        }
    }
    for (int ch = 'a'; ch <= 'z'; ch++) {
        if (cl->bits[ch >> 3] & (1u << (ch & 7))) {
            int up = ch - 32;
            cl->bits[up >> 3] |= (uint8_t)(1u << (up & 7));
        }
    }
}

static void class_add_escape(struct RClass *cl, int ch) {
    switch (ch) {
    case 'd':
        for (int i = '0'; i <= '9'; i++) class_add_ch(cl, (uint32_t)i);
        break;
    case 'w':
        for (int i = '0'; i <= '9'; i++) class_add_ch(cl, (uint32_t)i);
        for (int i = 'a'; i <= 'z'; i++) class_add_ch(cl, (uint32_t)i);
        for (int i = 'A'; i <= 'Z'; i++) class_add_ch(cl, (uint32_t)i);
        class_add_ch(cl, '_');
        break;
    case 's':
        class_add_ch(cl, ' ');
        class_add_ch(cl, '\t');
        class_add_ch(cl, '\n');
        class_add_ch(cl, '\r');
        class_add_ch(cl, '\f');
        class_add_ch(cl, '\v');
        break;
    default:
        break;
    }
}

static uint32_t read_hex(struct RCompiler *c, int digits) {
    uint32_t v = 0;
    for (int i = 0; i < digits && c->pos < c->len; i++) {
        uint16_t ch = c->p[c->pos];
        int d;
        if (ch >= '0' && ch <= '9') d = ch - '0';
        else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
        else break;
        v = v * 16u + (uint32_t)d;
        c->pos++;
    }
    return v;
}

static RNode *parse_class(struct RCompiler *c) {
    c->pos++;   /* [ */

    RNode *n = rnode_new(c->rt, R_CLASS);
    if (!n) return 0;

    struct RClass *cl = (struct RClass *)js_allocz(
        c->rt, (uint32_t)sizeof(struct RClass));
    if (!cl) return n;
    cl->rcap = 64;
    cl->rlo = (uint16_t *)js_allocz(c->rt, (uint32_t)cl->rcap * 2u);
    cl->rhi = (uint16_t *)js_allocz(c->rt, (uint32_t)cl->rcap * 2u);
    if (!cl->rlo || !cl->rhi) cl->rcap = 0;

    if (c->pos < c->len && c->p[c->pos] == '^') {
        cl->negate = 1;
        c->pos++;
    }

    int first = 1;
    while (c->pos < c->len) {
        uint16_t ch = c->p[c->pos];

        if (ch == ']' && !first) {
            c->pos++;
            break;
        }
        first = 0;

        if (ch == '\\' && c->pos + 1 < c->len) {
            c->pos++;
            uint16_t e = c->p[c->pos++];
            if (e == 'd' || e == 'w' || e == 's') {
                class_add_escape(cl, e);
                continue;
            }
            if (e == 'D' || e == 'W' || e == 'S') {
                /* 取反类：用独立范围难以表达，退化为加入补集 */
                struct RClass tmp;
                uint8_t *zz = (uint8_t *)&tmp;
                for (uint32_t i = 0; i < (uint32_t)sizeof(tmp); i++) zz[i] = 0;
                tmp.rcap = 0;
                int small = (e == 'D') ? 'd' : (e == 'W') ? 'w' : 's';
                class_add_escape(&tmp, small);
                for (int k = 0; k < 256; k++) {
                    if (!(tmp.bits[k >> 3] & (1u << (k & 7)))) {
                        class_add_ch(cl, (uint32_t)k);
                    }
                }
                continue;
            }
            if (e == 'x') {
                class_add_ch(cl, read_hex(c, 2));
                continue;
            }
            if (e == 'u') {
                class_add_ch(cl, read_hex(c, 4));
                continue;
            }
            if (e == 'n') { class_add_ch(cl, '\n'); continue; }
            if (e == 'r') { class_add_ch(cl, '\r'); continue; }
            if (e == 't') { class_add_ch(cl, '\t'); continue; }
            if (e == 'f') { class_add_ch(cl, '\f'); continue; }
            if (e == 'v') { class_add_ch(cl, '\v'); continue; }
            if (e == 'b') { class_add_ch(cl, '\b'); continue; }
            class_add_ch(cl, e);
            continue;
        }

        c->pos++;

        if (c->pos + 1 < c->len && c->p[c->pos] == '-' &&
            c->p[c->pos + 1] != ']') {
            c->pos++;
            uint32_t hi = c->p[c->pos++];
            if (hi == '\\' && c->pos < c->len) {
                uint16_t e = c->p[c->pos++];
                if (e == 'n') hi = '\n';
                else if (e == 'r') hi = '\r';
                else if (e == 't') hi = '\t';
                else if (e == 'x') hi = read_hex(c, 2);
                else if (e == 'u') hi = read_hex(c, 4);
                else hi = e;
            }
            class_add_range(cl, ch, hi);
        } else {
            class_add_ch(cl, ch);
        }
    }

    if (c->flags & 2) class_fold(cl);
    n->cls = cl;
    return n;
}

/* 转义（分组外的位置） */
static RNode *parse_escape(struct RCompiler *c) {
    c->pos++;   /* \ */
    if (c->pos >= c->len) {
        cl_err(c, "Trailing backslash");
        return 0;
    }

    uint16_t e = c->p[c->pos++];

    if (e >= '1' && e <= '9') {
        RNode *n = rnode_new(c->rt, R_BACKREF);
        n->group = e - '0';
        return n;
    }

    if (e == 'b') return rnode_new(c->rt, R_WORDB);
    if (e == 'B') return rnode_new(c->rt, R_NWORDB);

    if (e == 'd' || e == 'D' || e == 'w' || e == 'W' ||
        e == 's' || e == 'S') {
        RNode *n = rnode_new(c->rt, R_CLASS);
        struct RClass *cl = (struct RClass *)js_allocz(
            c->rt, (uint32_t)sizeof(struct RClass));
        if (!cl) return n;
        cl->rcap = 0;
        int lower = (e == 'd') ? 'd' : (e == 'w') ? 'w' : 's';
        class_add_escape(cl, lower);
        if (e == 'D' || e == 'W' || e == 'S') cl->negate = 1;
        if (c->flags & 2) class_fold(cl);
        n->cls = cl;
        return n;
    }

    uint32_t ch = e;
    if (e == 'n') ch = '\n';
    else if (e == 'r') ch = '\r';
    else if (e == 't') ch = '\t';
    else if (e == 'f') ch = '\f';
    else if (e == 'v') ch = '\v';
    else if (e == '0') ch = 0;
    else if (e == 'x') ch = read_hex(c, 2);
    else if (e == 'u') ch = read_hex(c, 4);
    else if (e == 'c' && c->pos < c->len) {
        ch = c->p[c->pos++] & 0x1Fu;
    }

    RNode *n = rnode_new(c->rt, R_CHAR);
    n->ch = (int)ch;
    n->flags = (c->flags & 2) ? 1 : 0;
    return n;
}

static RNode *parse_atom(struct RCompiler *c) {
    if (c->pos >= c->len) return rnode_new(c->rt, R_EMPTY);

    uint16_t ch = c->p[c->pos];

    if (ch == '(') {
        c->pos++;

        int neg = 0, behind = 0, capture = 1;

        if (c->pos < c->len && c->p[c->pos] == '?') {
            c->pos++;
            capture = 0;
            if (c->pos < c->len) {
                uint16_t k = c->p[c->pos];
                if (k == ':') {
                    c->pos++;
                } else if (k == '=' || k == '!') {
                    neg = (k == '!');
                    c->pos++;
                    RNode *n = rnode_new(c->rt, R_LOOK);
                    n->neg = neg;
                    n->child = parse_alt(c);
                    if (c->pos < c->len && c->p[c->pos] == ')') c->pos++;
                    else cl_err(c, "Missing ) in lookahead");
                    return n;
                } else if (k == '<') {
                    c->pos++;
                    if (c->pos < c->len &&
                        (c->p[c->pos] == '=' || c->p[c->pos] == '!')) {
                        neg = (c->p[c->pos] == '!');
                        c->pos++;
                        RNode *n = rnode_new(c->rt, R_LOOK);
                        n->neg = neg;
                        n->behind = 1;
                        n->child = parse_alt(c);
                        if (c->pos < c->len && c->p[c->pos] == ')') c->pos++;
                        else cl_err(c, "Missing ) in lookbehind");
                        return n;
                    }
                    cl_err(c, "Unsupported group syntax");
                    return rnode_new(c->rt, R_EMPTY);
                } else {
                    cl_err(c, "Unsupported group syntax");
                    return rnode_new(c->rt, R_EMPTY);
                }
            }
        }

        int group = 0;
        if (capture) group = ++c->group_count;

        RNode *child = parse_alt(c);
        if (c->pos < c->len && c->p[c->pos] == ')') c->pos++;
        else cl_err(c, "Missing )");

        if (!capture) return child;

        RNode *n = rnode_new(c->rt, R_GROUP);
        n->group = group;
        n->child = child;
        return n;
    }

    if (ch == '[') return parse_class(c);
    if (ch == '.') { c->pos++; return rnode_new(c->rt, R_ANY); }
    if (ch == '^') { c->pos++; return rnode_new(c->rt, R_BOL); }
    if (ch == '$') { c->pos++; return rnode_new(c->rt, R_EOL); }
    if (ch == '\\') return parse_escape(c);

    c->pos++;
    RNode *n = rnode_new(c->rt, R_CHAR);
    n->ch = ch;
    n->flags = (c->flags & 2) ? 1 : 0;
    return n;
}

static int parse_uint(struct RCompiler *c, int *ok) {
    int v = 0;
    int any = 0;
    while (c->pos < c->len && c->p[c->pos] >= '0' && c->p[c->pos] <= '9') {
        if (v < 10000) v = v * 10 + (c->p[c->pos] - '0');
        c->pos++;
        any = 1;
    }
    *ok = any;
    return v;
}

static RNode *parse_repeat(struct RCompiler *c) {
    RNode *atom = parse_atom(c);
    if (!atom) return 0;

    int min = 1, max = 1;
    int has = 0;

    if (c->pos < c->len) {
        uint16_t ch = c->p[c->pos];
        if (ch == '*') { min = 0; max = -1; c->pos++; has = 1; }
        else if (ch == '+') { min = 1; max = -1; c->pos++; has = 1; }
        else if (ch == '?') { min = 0; max = 1; c->pos++; has = 1; }
        else if (ch == '{') {
            uint32_t save = c->pos;
            c->pos++;
            int ok1 = 0, ok2 = 0;
            int m = parse_uint(c, &ok1);
            int n = m;
            if (c->pos < c->len && c->p[c->pos] == ',') {
                c->pos++;
                if (c->pos < c->len && c->p[c->pos] == '}') {
                    n = -1;
                } else {
                    n = parse_uint(c, &ok2);
                    if (!ok2) n = m;
                }
            }
            if (c->pos < c->len && c->p[c->pos] == '}' && ok1) {
                c->pos++;
                min = m;
                max = n;
                has = 1;
            } else {
                c->pos = save;
            }
        }
    }

    if (!has) return atom;

    RNode *n = rnode_new(c->rt, R_REPEAT);
    n->min = min;
    n->max = max;
    n->child = atom;
    n->greedy = 1;

    if (c->pos < c->len && c->p[c->pos] == '?') {
        n->greedy = 0;
        c->pos++;
    }

    return n;
}

static RNode *parse_seq(struct RCompiler *c) {
    RNode *seq = rnode_new(c->rt, R_SEQ);

    while (c->pos < c->len) {
        uint16_t ch = c->p[c->pos];
        if (ch == '|' || ch == ')') break;
        RNode *r = parse_repeat(c);
        if (!r) break;
        if (r->type == R_EMPTY && c->err) break;
        rnode_add(c->rt, seq, r);
    }

    return seq;
}

static RNode *parse_alt(struct RCompiler *c) {
    RNode *first = parse_seq(c);
    if (c->pos >= c->len || c->p[c->pos] != '|') return first;

    RNode *alt = rnode_new(c->rt, R_ALT);
    rnode_add(c->rt, alt, first);

    while (c->pos < c->len && c->p[c->pos] == '|') {
        c->pos++;
        rnode_add(c->rt, alt, parse_seq(c));
    }

    return alt;
}

/* ---------------- 编译为字节码 ---------------- */

struct RCode {
    JsRuntime *rt;
    struct RInst *v;
    int n;
    int cap;
    int err;
    int flags;
};

static int emit(struct RCode *rc, int op) {
    if (rc->n >= rc->cap) {
        int cap = rc->cap ? rc->cap * 2 : 32;
        struct RInst *nv = (struct RInst *)js_allocz(
            rc->rt, (uint32_t)cap * (uint32_t)sizeof(struct RInst));
        if (!nv) { rc->err = 1; return 0; }
        for (int i = 0; i < rc->n; i++) nv[i] = rc->v[i];
        rc->v = nv;
        rc->cap = cap;
    }
    struct RInst *in = &rc->v[rc->n];
    uint8_t *p = (uint8_t *)in;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*in); i++) p[i] = 0;
    in->op = (uint8_t)op;
    return rc->n++;
}

static void compile_node(struct RCode *rc, RNode *n);

static void compile_class_inst(struct RCode *rc, RNode *n) {
    int idx = emit(rc, I_CLASS);
    if (idx >= 0 && rc->v) rc->v[idx].cls = n->cls;
}

static void compile_repeat_inst(struct RCode *rc, RNode *n) {
    RNode *child = n->child;
    int min = n->min;
    int max = n->max;

    if (min > 1000) min = 1000;
    if (max > 1000) max = 1000;

    for (int i = 0; i < min && !rc->err; i++) compile_node(rc, child);

    if (max == -1) {
        /* 星号循环 */
        int top = rc->n;
        int sp = emit(rc, I_SPLIT);
        if (sp < 0) return;

        int body = rc->n;
        compile_node(rc, child);
        int jmp = emit(rc, I_JMP);
        if (jmp >= 0) rc->v[jmp].x = top;
        int after = rc->n;

        if (n->greedy) {
            rc->v[sp].x = body;
            rc->v[sp].y = after;
        } else {
            rc->v[sp].x = after;
            rc->v[sp].y = body;
        }
        return;
    }

    for (int i = min; i < max && !rc->err; i++) {
        int sp = emit(rc, I_SPLIT);
        if (sp < 0) return;
        int body = rc->n;
        compile_node(rc, child);
        int after = rc->n;
        if (n->greedy) {
            rc->v[sp].x = body;
            rc->v[sp].y = after;
        } else {
            rc->v[sp].x = after;
            rc->v[sp].y = body;
        }
    }
}

static void compile_node(struct RCode *rc, RNode *n) {
    if (!n || rc->err) return;

    switch (n->type) {
    case R_CHAR: {
        int i = emit(rc, I_CHAR);
        if (i >= 0) {
            rc->v[i].ch = n->ch;
            rc->v[i].neg = n->flags;   /* 1 = 忽略大小写 */
        }
        break;
    }
    case R_ANY: emit(rc, I_ANY); break;
    case R_CLASS: compile_class_inst(rc, n); break;
    case R_BOL: emit(rc, I_BOL); break;
    case R_EOL: emit(rc, I_EOL); break;
    case R_WORDB: emit(rc, I_WORDB); break;
    case R_NWORDB: emit(rc, I_NWORDB); break;

    case R_BACKREF: {
        int i = emit(rc, I_BACKREF);
        if (i >= 0) rc->v[i].slot = n->group * 2;
        break;
    }

    case R_SEQ:
        for (int i = 0; i < n->n; i++) compile_node(rc, n->kids[i]);
        break;

    case R_ALT: {
        int *jmps = (int *)js_allocz(
            rc->rt, (uint32_t)n->n * (uint32_t)sizeof(int));
        int jc = 0;

        for (int i = 0; i < n->n; i++) {
            if (i == n->n - 1) {
                compile_node(rc, n->kids[i]);
                break;
            }
            int sp = emit(rc, I_SPLIT);
            if (sp < 0) break;

            int body = rc->n;
            compile_node(rc, n->kids[i]);
            int jmp = emit(rc, I_JMP);
            if (jmp >= 0 && jmps) jmps[jc++] = jmp;

            int next = rc->n;
            if (rc->v) {
                rc->v[sp].x = body;
                rc->v[sp].y = next;
            }
        }

        if (jmps) {
            for (int i = 0; i < jc; i++) rc->v[jmps[i]].x = rc->n;
        }
        break;
    }

    case R_GROUP: {
        int s = emit(rc, I_SAVE);
        if (s >= 0) rc->v[s].slot = n->group * 2;
        compile_node(rc, n->child);
        int e = emit(rc, I_SAVE);
        if (e >= 0) rc->v[e].slot = n->group * 2 + 1;
        break;
    }

    case R_REPEAT:
        compile_repeat_inst(rc, n);
        break;

    case R_LOOK: {
        struct RCode sub;
        uint8_t *sp = (uint8_t *)&sub;
        for (uint32_t i = 0; i < (uint32_t)sizeof(sub); i++) sp[i] = 0;
        sub.rt = rc->rt;
        sub.flags = rc->flags;

        compile_node(&sub, n->child);
        emit(&sub, I_MATCH);

        int i = emit(rc, I_LOOK);
        if (i >= 0) {
            rc->v[i].sub = sub.v;
            rc->v[i].sub_len = sub.n;
            rc->v[i].neg = n->neg;
            rc->v[i].behind = n->behind;
        }
        break;
    }

    default:
        break;
    }
}

/* ---------------- 匹配 ---------------- */

struct RThread {
    int pc;
    int pos;
    int undo;
};

struct RUndo {
    int slot;
    int old;
};

#define R_MAX_THREADS 1024
#define R_MAX_UNDO    4096

static int class_match(struct RClass *cl, uint32_t ch) {
    int hit = 0;
    if (ch < 256) {
        hit = (cl->bits[ch >> 3] >> (ch & 7)) & 1;
    } else {
        for (int i = 0; i < cl->nr; i++) {
            if (ch >= cl->rlo[i] && ch <= cl->rhi[i]) {
                hit = 1;
                break;
            }
        }
    }
    return cl->negate ? !hit : hit;
}

static int fold_ch(uint32_t ch) {
    if (ch >= 'A' && ch <= 'Z') return (int)(ch + 32);
    return (int)ch;
}

static int run_vm(struct RInst *code, int clen, int flags,
                  const uint16_t *s, uint32_t slen,
                  int start, int *caps, int capn);

static int run_vm(struct RInst *code, int clen, int flags,
                  const uint16_t *s, uint32_t slen,
                  int start, int *caps, int capn) {
    struct RThread *stack = (struct RThread *)JS_MALLOC(
        (uint32_t)sizeof(struct RThread) * R_MAX_THREADS);
    struct RUndo *undo = (struct RUndo *)JS_MALLOC(
        (uint32_t)sizeof(struct RUndo) * R_MAX_UNDO);
    if (!stack || !undo) {
        if (stack) JS_FREE(stack);
        if (undo) JS_FREE(undo);
        return 0;
    }

    int sp = 0;
    int up = 0;
    int matched = 0;

    caps[0] = start;

    stack[sp].pc = 0;
    stack[sp].pos = start;
    stack[sp].undo = 0;
    sp++;

    while (sp > 0 && !matched) {
        struct RThread t = stack[--sp];

        while (up > t.undo) {
            up--;
            caps[undo[up].slot] = undo[up].old;
        }

        int pc = t.pc;
        int pos = t.pos;
        int failed = 0;

        while (!failed) {
            if (pc < 0 || pc >= clen) { failed = 1; break; }

            struct RInst *in = &code[pc];

            switch (in->op) {
            case I_CHAR: {
                if (pos >= (int)slen) { failed = 1; break; }
                int ch = s[pos];
                if (in->neg) {
                    if (fold_ch((uint32_t)ch) != fold_ch((uint32_t)in->ch)) {
                        failed = 1;
                        break;
                    }
                } else if (ch != in->ch) {
                    failed = 1;
                    break;
                }
                pos++;
                pc++;
                break;
            }

            case I_ANY:
                if (pos >= (int)slen) { failed = 1; break; }
                if (!(flags & 8) && s[pos] == '\n') { failed = 1; break; }
                pos++;
                pc++;
                break;

            case I_CLASS:
                if (pos >= (int)slen) { failed = 1; break; }
                if (!class_match(in->cls, s[pos])) { failed = 1; break; }
                pos++;
                pc++;
                break;

            case I_SAVE:
                if (up < R_MAX_UNDO) {
                    undo[up].slot = in->slot;
                    undo[up].old = caps[in->slot];
                    up++;
                }
                caps[in->slot] = pos;
                pc++;
                break;

            case I_SPLIT:
                if (sp < R_MAX_THREADS) {
                    stack[sp].pc = in->y;
                    stack[sp].pos = pos;
                    stack[sp].undo = up;
                    sp++;
                }
                pc = in->x;
                break;

            case I_JMP:
                pc = in->x;
                break;

            case I_BOL:
                if (!(pos == 0 || ((flags & 4) && s[pos - 1] == '\n'))) {
                    failed = 1;
                } else {
                    pc++;
                }
                break;

            case I_EOL:
                if (!(pos == (int)slen ||
                      ((flags & 4) && pos < (int)slen && s[pos] == '\n'))) {
                    failed = 1;
                } else {
                    pc++;
                }
                break;

            case I_WORDB:
            case I_NWORDB: {
                int before = (pos > 0) && is_word16(s[pos - 1]);
                int after = (pos < (int)slen) && is_word16(s[pos]);
                int b = (before != after);
                if (in->op == I_NWORDB) b = !b;
                if (!b) failed = 1;
                else pc++;
                break;
            }

            case I_BACKREF: {
                int a = caps[in->slot];
                int b = caps[in->slot + 1];
                if (a < 0 || b < 0 || b < a) { failed = 1; break; }
                int n = b - a;
                if (pos + n > (int)slen) { failed = 1; break; }
                int ok = 1;
                for (int i = 0; i < n; i++) {
                    int c1 = s[a + i];
                    int c2 = s[pos + i];
                    if (flags & 2) {
                        if (fold_ch((uint32_t)c1) != fold_ch((uint32_t)c2)) {
                            ok = 0;
                            break;
                        }
                    } else if (c1 != c2) {
                        ok = 0;
                        break;
                    }
                }
                if (!ok) { failed = 1; break; }
                pos += n;
                pc++;
                break;
            }

            case I_LOOK: {
                int snapshot[64];
                int n = capn < 64 ? capn : 64;
                for (int i = 0; i < n; i++) snapshot[i] = caps[i];

                int ok = 0;

                if (!in->behind) {
                    ok = run_vm(in->sub, in->sub_len, flags, s, slen, pos,
                                caps, capn);
                } else {
                    for (int j = 0; j <= pos && !ok; j++) {
                        if (run_vm(in->sub, in->sub_len, flags, s, slen, j,
                                   caps, capn)) {
                            if (caps[1] == pos) ok = 1;
                        }
                        for (int i = 0; i < n; i++) caps[i] = snapshot[i];
                    }
                }

                if (in->neg) {
                    for (int i = 0; i < n; i++) caps[i] = snapshot[i];
                    if (ok) failed = 1;
                    else pc++;
                } else {
                    if (!ok) {
                        for (int i = 0; i < n; i++) caps[i] = snapshot[i];
                        failed = 1;
                    } else {
                        pc++;
                    }
                }
                break;
            }

            case I_MATCH:
                caps[1] = pos;
                matched = 1;
                failed = 1;
                break;

            default:
                failed = 1;
                break;
            }
        }
    }

    JS_FREE(stack);
    JS_FREE(undo);
    return matched;
}

/* ---------------- 公共接口 ---------------- */

JsRegex *js_regex_compile(JsRuntime *rt, const uint16_t *pattern, uint32_t plen,
                          int flags, char *err, int errcap) {
    struct RCompiler c;
    uint8_t *cp = (uint8_t *)&c;
    for (uint32_t i = 0; i < (uint32_t)sizeof(c); i++) cp[i] = 0;

    c.rt = rt;
    c.p = pattern;
    c.len = plen;
    c.flags = flags;

    RNode *ast = parse_alt(&c);
    if (c.pos < c.len && !c.err) {
        cl_err(&c, "Unexpected character in pattern");
    }
    if (c.err) {
        if (err && errcap > 0) {
            int i = 0;
            while (c.errmsg[i] && i < errcap - 1) {
                err[i] = c.errmsg[i];
                i++;
            }
            err[i] = '\0';
        }
        return 0;
    }

    JsRegex *re = (JsRegex *)js_allocz(rt, (uint32_t)sizeof(JsRegex));
    if (!re) return 0;

    re->flags = flags;
    re->group_count = c.group_count;
    re->source_len = plen;
    re->source = (uint16_t *)js_allocz(rt, (plen + 1u) * 2u);
    if (re->source) {
        for (uint32_t i = 0; i < plen; i++) re->source[i] = pattern[i];
        re->source[plen] = 0;
    }

    struct RCode rc;
    uint8_t *rp = (uint8_t *)&rc;
    for (uint32_t i = 0; i < (uint32_t)sizeof(rc); i++) rp[i] = 0;
    rc.rt = rt;
    rc.flags = flags;

    emit(&rc, I_SAVE);
    if (rc.v) rc.v[0].slot = 0;

    compile_node(&rc, ast);

    emit(&rc, I_SAVE);
    if (rc.v && rc.n >= 2) rc.v[rc.n - 1].slot = 1;

    emit(&rc, I_MATCH);

    if (rc.err) return 0;

    re->code = rc.v;
    re->code_len = rc.n;
    return re;
}

int js_regex_exec(JsRegex *re, const uint16_t *input, uint32_t len,
                  int start, int *caps, int cap_count) {
    if (!re || !re->code) return 0;

    if (start < 0) start = 0;
    if (start > (int)len) return 0;

    for (int i = 0; i < cap_count; i++) caps[i] = -1;

    int sticky = (re->flags & 32) ? 1 : 0;

    for (int pos = start; pos <= (int)len; pos++) {
        for (int i = 0; i < cap_count; i++) caps[i] = -1;
        if (run_vm(re->code, re->code_len, re->flags, input, len, pos,
                   caps, cap_count)) {
            return 1;
        }
        if (sticky) break;
    }

    return 0;
}

int js_regex_flags(JsRegex *re) {
    return re ? re->flags : 0;
}

int js_regex_group_count(JsRegex *re) {
    return re ? re->group_count : 0;
}

int js_regex_source(JsRegex *re, uint16_t *out, int cap) {
    if (!re || !out || cap <= 0) return 0;
    int n = (int)re->source_len;
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) out[i] = re->source[i];
    out[n] = 0;
    return n;
}
