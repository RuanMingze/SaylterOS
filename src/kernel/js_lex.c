/* ============================================================
 * js_lex.c - JavaScript 词法分析器
 * ------------------------------------------------------------
 * 输入是 UTF-8 源码，输出记号；标识符/字符串/模板按 UTF-16 存储。
 * 模板字符串由解析器显式驱动：`...${ 之后调用 js_lex_template_part。
 * 正则字面量通过"前一个记号能否结束表达式"来区分除法。
 * ============================================================ */

#include "js_internal.h"

/* ---------------- 关键字表 ---------------- */

struct JsKeyword {
    const char *name;
    int token;
};

static const struct JsKeyword JS_KEYWORDS[] = {
    { "var", TK_VAR },
    { "let", TK_LET },
    { "const", TK_CONST },
    { "function", TK_FUNCTION },
    { "return", TK_RETURN },
    { "if", TK_IF },
    { "else", TK_ELSE },
    { "while", TK_WHILE },
    { "do", TK_DO },
    { "for", TK_FOR },
    { "break", TK_BREAK },
    { "continue", TK_CONTINUE },
    { "new", TK_NEW },
    { "delete", TK_DELETE },
    { "typeof", TK_TYPEOF },
    { "instanceof", TK_INSTANCEOF },
    { "in", TK_IN },
    { "this", TK_THIS },
    { "null", TK_NULL },
    { "true", TK_TRUE },
    { "false", TK_FALSE },
    { "void", TK_VOID },
    { "switch", TK_SWITCH },
    { "case", TK_CASE },
    { "default", TK_DEFAULT },
    { "throw", TK_THROW },
    { "try", TK_TRY },
    { "catch", TK_CATCH },
    { "finally", TK_FINALLY },
    { "class", TK_CLASS },
    { "extends", TK_EXTENDS },
    { "super", TK_SUPER },
    { "static", TK_STATIC },
    { "get", TK_GET },
    { "set", TK_SET },
    { "of", TK_OF },
    { "debugger", TK_DEBUGGER },
    { "with", TK_WITH }
};

void js_lexer_init(JsLexer *lx, JsRuntime *rt, const char *src, uint32_t len) {
    lx->rt = rt;
    lx->src = src;
    lx->len = len;
    lx->pos = 0;
    lx->line = 1;
    lx->prev_type = 0;
    lx->nl_before = 0;
}

void js_token_free(JsRuntime *rt, JsToken *tok) {
    (void)rt;
    if (tok) {
        tok->str = 0;
        tok->type = TK_EOF;
    }
}

static int is_ident_start(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_' || c == '$' || c >= 0x80;
}

static int is_ident_part(uint8_t c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static int is_digit(uint8_t c) {
    return c >= '0' && c <= '9';
}

static int is_hex(uint8_t c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* UTF-8 -> Unicode 码点 */
static uint32_t lex_utf8(const uint8_t *p, uint32_t avail, uint32_t *used) {
    uint8_t c = p[0];
    if (c < 0x80u) { *used = 1; return c; }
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

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 分配一个可容纳 cap 个 UTF-16 单元的字符串对象。 */
static JsString *str_alloc(JsRuntime *rt, uint32_t cap) {
    JsString *s = (JsString *)js_alloc(rt, (uint32_t)sizeof(JsString));
    if (!s) return 0;
    s->len = 0;
    s->hash = 0;
    s->data = (uint16_t *)js_alloc(rt, (cap + 1u) * 2u);
    if (!s->data) {
        s->data = 0;
        return s;
    }
    return s;
}

static void str_finish(JsString *s) {
    if (!s || !s->data) return;
    s->data[s->len] = 0;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < s->len; i++) {
        h ^= s->data[i];
        h *= 16777619u;
    }
    s->hash = h ? h : 1u;
}

static void skip_space(JsLexer *lx) {
    lx->nl_before = 0;

    for (;;) {
        if (lx->pos >= lx->len) return;

        uint8_t c = (uint8_t)lx->src[lx->pos];

        if (c == '\n') {
            lx->line++;
            lx->nl_before = 1;
            lx->pos++;
            continue;
        }
        if (c == '\r') {
            lx->nl_before = 1;
            lx->pos++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
            lx->pos++;
            continue;
        }
        if (c == '/' && lx->pos + 1 < lx->len) {
            uint8_t n = (uint8_t)lx->src[lx->pos + 1];
            if (n == '/') {
                lx->pos += 2;
                while (lx->pos < lx->len && lx->src[lx->pos] != '\n') {
                    lx->pos++;
                }
                continue;
            }
            if (n == '*') {
                lx->pos += 2;
                while (lx->pos + 1 < lx->len) {
                    if (lx->src[lx->pos] == '\n') {
                        lx->line++;
                        lx->nl_before = 1;
                    }
                    if (lx->src[lx->pos] == '*' &&
                        lx->src[lx->pos + 1] == '/') {
                        lx->pos += 2;
                        break;
                    }
                    lx->pos++;
                }
                continue;
            }
        }
        if (c == 0xEFu && lx->pos + 2 < lx->len &&
            (uint8_t)lx->src[lx->pos + 1] == 0xBBu &&
            (uint8_t)lx->src[lx->pos + 2] == 0xBFu) {
            lx->pos += 3;
            continue;
        }
        return;
    }
}

static int regex_allowed(int prev_type) {
    switch (prev_type) {
    case TK_IDENT:
    case TK_NUMBER:
    case TK_STRING:
    case TK_TEMPLATE:
    case TK_REGEX:
    case TK_RPAREN:
    case TK_RBRACKET:
    case TK_RBRACE:
    case TK_INC:
    case TK_DEC:
    case TK_THIS:
    case TK_SUPER:
    case TK_TRUE:
    case TK_FALSE:
    case TK_NULL:
        return 0;
    default:
        return 1;
    }
}

/* 读取一个字符串字面量（引号已在 pos）。 */
static int lex_string(JsLexer *lx, JsToken *tok) {
    uint8_t quote = (uint8_t)lx->src[lx->pos++];
    uint32_t cap = lx->len - lx->pos + 1u;
    JsString *s = str_alloc(lx->rt, cap);
    if (!s) return 0;

    uint32_t out = 0;

    while (lx->pos < lx->len) {
        uint8_t c = (uint8_t)lx->src[lx->pos];

        if (c == quote) {
            lx->pos++;
            s->len = out;
            str_finish(s);
            tok->type = TK_STRING;
            tok->str = s;
            return 1;
        }

        if (c == '\n' || c == '\r') {
            js_set_error_text(lx->rt, "Unterminated string literal");
            return 0;
        }

        if (c != '\\') {
            if (c < 0x80u) {
                s->data[out++] = c;
                lx->pos++;
            } else {
                uint32_t used = 0;
                uint32_t cp = lex_utf8((const uint8_t *)lx->src + lx->pos,
                                       lx->len - lx->pos, &used);
                lx->pos += used;
                if (cp > 0xFFFFu) {
                    cp -= 0x10000u;
                    s->data[out++] = (uint16_t)(0xD800u + (cp >> 10));
                    s->data[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
                } else {
                    s->data[out++] = (uint16_t)cp;
                }
            }
            continue;
        }

        lx->pos++;
        if (lx->pos >= lx->len) break;
        uint8_t e = (uint8_t)lx->src[lx->pos++];

        switch (e) {
        case 'n': s->data[out++] = '\n'; break;
        case 'r': s->data[out++] = '\r'; break;
        case 't': s->data[out++] = '\t'; break;
        case 'b': s->data[out++] = '\b'; break;
        case 'f': s->data[out++] = '\f'; break;
        case 'v': s->data[out++] = '\v'; break;
        case '0': s->data[out++] = 0; break;
        case '\n': lx->line++; break;
        case '\r':
            if (lx->pos < lx->len && lx->src[lx->pos] == '\n') lx->pos++;
            lx->line++;
            break;
        case 'x': {
            int h1 = lx->pos < lx->len ? hex_val((uint8_t)lx->src[lx->pos]) : -1;
            int h2 = lx->pos + 1 < lx->len ? hex_val((uint8_t)lx->src[lx->pos + 1]) : -1;
            if (h1 >= 0 && h2 >= 0) {
                s->data[out++] = (uint16_t)((h1 << 4) | h2);
                lx->pos += 2;
            } else {
                s->data[out++] = 'x';
            }
            break;
        }
        case 'u': {
            if (lx->pos < lx->len && lx->src[lx->pos] == '{') {
                lx->pos++;
                uint32_t cp = 0;
                int any = 0;
                while (lx->pos < lx->len && lx->src[lx->pos] != '}') {
                    int h = hex_val((uint8_t)lx->src[lx->pos]);
                    if (h < 0) break;
                    cp = cp * 16u + (uint32_t)h;
                    lx->pos++;
                    any = 1;
                }
                if (lx->pos < lx->len && lx->src[lx->pos] == '}') lx->pos++;
                if (!any || cp > 0x10FFFFu) cp = 0xFFFDu;
                if (cp > 0xFFFFu) {
                    cp -= 0x10000u;
                    s->data[out++] = (uint16_t)(0xD800u + (cp >> 10));
                    s->data[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
                } else {
                    s->data[out++] = (uint16_t)cp;
                }
            } else {
                int h[4];
                int ok = 1;
                for (int i = 0; i < 4; i++) {
                    h[i] = (lx->pos + i < lx->len)
                               ? hex_val((uint8_t)lx->src[lx->pos + i])
                               : -1;
                    if (h[i] < 0) ok = 0;
                }
                if (ok) {
                    s->data[out++] = (uint16_t)((h[0] << 12) | (h[1] << 8) |
                                                (h[2] << 4) | h[3]);
                    lx->pos += 4;
                } else {
                    s->data[out++] = 'u';
                }
            }
            break;
        }
        default:
            s->data[out++] = e;
            break;
        }
    }

    js_set_error_text(lx->rt, "Unterminated string literal");
    return 0;
}

/* 读取数字。 */
static int lex_number(JsLexer *lx, JsToken *tok) {
    uint32_t start = lx->pos;
    int base = 10;
    int any = 0;
    double value = 0;

    if (lx->src[lx->pos] == '0' && lx->pos + 1 < lx->len) {
        uint8_t n = (uint8_t)lx->src[lx->pos + 1];
        if (n == 'x' || n == 'X') { base = 16; lx->pos += 2; }
        else if (n == 'b' || n == 'B') { base = 2; lx->pos += 2; }
        else if (n == 'o' || n == 'O') { base = 8; lx->pos += 2; }
    }

    if (base != 10) {
        while (lx->pos < lx->len) {
            uint8_t c = (uint8_t)lx->src[lx->pos];
            if (c == '_') { lx->pos++; continue; }
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            if (v >= base) break;
            value = value * (double)base + (double)v;
            lx->pos++;
            any = 1;
        }
        if (!any) {
            js_set_error_text(lx->rt, "Invalid numeric literal");
            return 0;
        }
        tok->type = TK_NUMBER;
        tok->num = value;
        return 1;
    }

    /* 小数点开头 */
    int is_float = 0;

    while (lx->pos < lx->len) {
        uint8_t c = (uint8_t)lx->src[lx->pos];
        if (c == '_') { lx->pos++; continue; }
        if (!is_digit(c)) break;
        value = value * 10.0 + (double)(c - '0');
        lx->pos++;
        any = 1;
    }

    if (lx->pos < lx->len && lx->src[lx->pos] == '.') {
        is_float = 1;
        lx->pos++;
        double scale = 0.1;
        while (lx->pos < lx->len) {
            uint8_t c = (uint8_t)lx->src[lx->pos];
            if (c == '_') { lx->pos++; continue; }
            if (!is_digit(c)) break;
            value += (double)(c - '0') * scale;
            scale *= 0.1;
            lx->pos++;
            any = 1;
        }
    }

    if (!any) {
        js_set_error_text(lx->rt, "Invalid numeric literal");
        return 0;
    }

    if (lx->pos < lx->len &&
        (lx->src[lx->pos] == 'e' || lx->src[lx->pos] == 'E')) {
        uint32_t save = lx->pos;
        lx->pos++;
        int eneg = 0;
        if (lx->pos < lx->len &&
            (lx->src[lx->pos] == '+' || lx->src[lx->pos] == '-')) {
            eneg = (lx->src[lx->pos] == '-');
            lx->pos++;
        }
        int ev = 0;
        int anye = 0;
        while (lx->pos < lx->len && is_digit((uint8_t)lx->src[lx->pos])) {
            if (ev < 400) ev = ev * 10 + (lx->src[lx->pos] - '0');
            lx->pos++;
            anye = 1;
        }
        if (anye) {
            if (eneg) ev = -ev;
            if (ev > 400) ev = 400;
            if (ev < -400) ev = -400;
            {
                double scale = 1.0;
                if (ev > 0) { for (int i = 0; i < ev; i++) scale *= 10.0; }
                else if (ev < 0) { for (int i = 0; i < -ev; i++) scale *= 0.1; }
                value *= scale;
            }
            is_float = 1;
        } else {
            lx->pos = save;
        }
    }

    (void)is_float;
    (void)start;
    tok->type = TK_NUMBER;
    tok->num = value;
    return 1;
}

/* 读取正则字面量。 */
static int lex_regex(JsLexer *lx, JsToken *tok) {
    lx->pos++;   /* '/' */
    uint32_t cap = lx->len - lx->pos + 1u;
    JsString *s = str_alloc(lx->rt, cap);
    if (!s) return 0;

    uint32_t out = 0;
    int in_class = 0;
    int closed = 0;

    while (lx->pos < lx->len) {
        uint8_t c = (uint8_t)lx->src[lx->pos];

        if (c == '\n' || c == '\r') break;

        if (c == '\\') {
            s->data[out++] = c;
            lx->pos++;
            if (lx->pos < lx->len) {
                s->data[out++] = (uint8_t)lx->src[lx->pos++];
            }
            continue;
        }

        if (c == '[') in_class = 1;
        else if (c == ']') in_class = 0;
        else if (c == '/' && !in_class) {
            lx->pos++;
            closed = 1;
            break;
        }

        s->data[out++] = c;
        lx->pos++;
    }

    if (!closed) {
        js_set_error_text(lx->rt, "Unterminated regular expression");
        return 0;
    }

    int flags = 0;
    while (lx->pos < lx->len) {
        uint8_t c = (uint8_t)lx->src[lx->pos];
        if (c == 'g') flags |= 1;
        else if (c == 'i') flags |= 2;
        else if (c == 'm') flags |= 4;
        else if (c == 's') flags |= 8;
        else if (c == 'u') flags |= 16;
        else if (c == 'y') flags |= 32;
        else break;
        lx->pos++;
    }

    s->len = out;
    str_finish(s);

    tok->type = TK_REGEX;
    tok->str = s;
    tok->regex_flags = flags;
    return 1;
}

/* 读取一个模板片段：pos 指向反引号之后或 `}` 之后。 */
int js_lex_template_part(JsLexer *lx, JsToken *tok) {
    uint32_t cap = lx->len - lx->pos + 1u;
    JsString *s = str_alloc(lx->rt, cap);
    if (!s) return 0;

    uint32_t out = 0;
    int tail = 0;

    while (lx->pos < lx->len) {
        uint8_t c = (uint8_t)lx->src[lx->pos];

        if (c == '`') {
            lx->pos++;
            tail = 1;
            break;
        }

        if (c == '$' && lx->pos + 1 < lx->len &&
            lx->src[lx->pos + 1] == '{') {
            lx->pos += 2;
            tail = 0;
            break;
        }

        if (c == '\\') {
            lx->pos++;
            if (lx->pos >= lx->len) break;
            uint8_t e = (uint8_t)lx->src[lx->pos++];
            switch (e) {
            case 'n': s->data[out++] = '\n'; break;
            case 'r': s->data[out++] = '\r'; break;
            case 't': s->data[out++] = '\t'; break;
            case 'b': s->data[out++] = '\b'; break;
            case 'f': s->data[out++] = '\f'; break;
            case 'v': s->data[out++] = '\v'; break;
            case '`': s->data[out++] = '`'; break;
            case '$': s->data[out++] = '$'; break;
            case '\\': s->data[out++] = '\\'; break;
            case '\n': lx->line++; break;
            case '\r':
                if (lx->pos < lx->len && lx->src[lx->pos] == '\n') lx->pos++;
                lx->line++;
                break;
            case 'u': {
                if (lx->pos < lx->len && lx->src[lx->pos] == '{') {
                    lx->pos++;
                    uint32_t cp = 0;
                    while (lx->pos < lx->len && lx->src[lx->pos] != '}') {
                        int h = hex_val((uint8_t)lx->src[lx->pos]);
                        if (h < 0) break;
                        cp = cp * 16u + (uint32_t)h;
                        lx->pos++;
                    }
                    if (lx->pos < lx->len && lx->src[lx->pos] == '}') lx->pos++;
                    if (cp > 0x10FFFFu) cp = 0xFFFDu;
                    if (cp > 0xFFFFu) {
                        cp -= 0x10000u;
                        s->data[out++] = (uint16_t)(0xD800u + (cp >> 10));
                        s->data[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
                    } else {
                        s->data[out++] = (uint16_t)cp;
                    }
                } else {
                    int h[4];
                    int ok = 1;
                    for (int i = 0; i < 4; i++) {
                        h[i] = (lx->pos + i < lx->len)
                                   ? hex_val((uint8_t)lx->src[lx->pos + i])
                                   : -1;
                        if (h[i] < 0) ok = 0;
                    }
                    if (ok) {
                        s->data[out++] = (uint16_t)((h[0] << 12) | (h[1] << 8) |
                                                    (h[2] << 4) | h[3]);
                        lx->pos += 4;
                    }
                }
                break;
            }
            default:
                s->data[out++] = e;
                break;
            }
            continue;
        }

        if (c == '\n') { lx->line++; }

        if (c < 0x80u) {
            s->data[out++] = c;
            lx->pos++;
        } else {
            uint32_t used = 0;
            uint32_t cp = lex_utf8((const uint8_t *)lx->src + lx->pos,
                                   lx->len - lx->pos, &used);
            lx->pos += used;
            if (cp > 0xFFFFu) {
                cp -= 0x10000u;
                s->data[out++] = (uint16_t)(0xD800u + (cp >> 10));
                s->data[out++] = (uint16_t)(0xDC00u + (cp & 0x3FFu));
            } else {
                s->data[out++] = (uint16_t)cp;
            }
        }
    }

    s->len = out;
    str_finish(s);

    tok->type = TK_TEMPLATE;
    tok->str = s;
    tok->tpl_tail = tail;
    return 1;
}

/* 标点/运算符。返回 1 表示成功。 */
static int lex_punct(JsLexer *lx, JsToken *tok) {
    const char *p = lx->src + lx->pos;
    uint32_t left = lx->len - lx->pos;

#define MATCH3(a,b,c) (left >= 3 && p[0]==(a) && p[1]==(b) && p[2]==(c))
#define MATCH4(a,b,c,d) (left >= 4 && p[0]==(a) && p[1]==(b) && p[2]==(c) && p[3]==(d))
#define MATCH2(a,b) (left >= 2 && p[0]==(a) && p[1]==(b))

    int type = 0;
    uint32_t adv = 1;

    if (MATCH4('>','>','>','=')) { type = TK_USHR_ASSIGN; adv = 4; }
    else if (MATCH3('>','>','>')) { type = TK_USHR; adv = 3; }
    else if (MATCH3('=','=','=')) { type = TK_SEQ; adv = 3; }
    else if (MATCH3('!','=','=')) { type = TK_SNE; adv = 3; }
    else if (MATCH3('*','*','=')) { type = TK_POW_ASSIGN; adv = 3; }
    else if (MATCH3('<','<','=')) { type = TK_SHL_ASSIGN; adv = 3; }
    else if (MATCH3('>','>','=')) { type = TK_SHR_ASSIGN; adv = 3; }
    else if (MATCH3('.','.','.')) { type = TK_ELLIPSIS; adv = 3; }
    else if (MATCH2('=','>')) { type = TK_ARROW; adv = 2; }
    else if (MATCH2('=','=')) { type = TK_EQ; adv = 2; }
    else if (MATCH2('!','=')) { type = TK_NE; adv = 2; }
    else if (MATCH2('<','=')) { type = TK_LE; adv = 2; }
    else if (MATCH2('>','=')) { type = TK_GE; adv = 2; }
    else if (MATCH2('<','<')) { type = TK_SHL; adv = 2; }
    else if (MATCH2('>','>')) { type = TK_SHR; adv = 2; }
    else if (MATCH2('&','&')) { type = TK_ANDAND; adv = 2; }
    else if (MATCH2('|','|')) { type = TK_OROR; adv = 2; }
    else if (MATCH2('?','?')) { type = TK_NULLISH; adv = 2; }
    else if (MATCH2('+','+')) { type = TK_INC; adv = 2; }
    else if (MATCH2('-','-')) { type = TK_DEC; adv = 2; }
    else if (MATCH2('+','=')) { type = TK_ADD_ASSIGN; adv = 2; }
    else if (MATCH2('-','=')) { type = TK_SUB_ASSIGN; adv = 2; }
    else if (MATCH2('*','=')) { type = TK_MUL_ASSIGN; adv = 2; }
    else if (MATCH2('/','=')) { type = TK_DIV_ASSIGN; adv = 2; }
    else if (MATCH2('%','=')) { type = TK_MOD_ASSIGN; adv = 2; }
    else if (MATCH2('&','=')) { type = TK_AND_ASSIGN; adv = 2; }
    else if (MATCH2('|','=')) { type = TK_OR_ASSIGN; adv = 2; }
    else if (MATCH2('^','=')) { type = TK_XOR_ASSIGN; adv = 2; }
    else if (MATCH2('*','*')) { type = TK_POW; adv = 2; }
    else {
        switch (p[0]) {
        case '{': type = TK_LBRACE; break;
        case '}': type = TK_RBRACE; break;
        case '(': type = TK_LPAREN; break;
        case ')': type = TK_RPAREN; break;
        case '[': type = TK_LBRACKET; break;
        case ']': type = TK_RBRACKET; break;
        case ';': type = TK_SEMI; break;
        case ',': type = TK_COMMA; break;
        case '.': type = TK_DOT; break;
        case '?': type = TK_QUESTION; break;
        case ':': type = TK_COLON; break;
        case '=': type = TK_ASSIGN; break;
        case '+': type = TK_PLUS; break;
        case '-': type = TK_MINUS; break;
        case '*': type = TK_STAR; break;
        case '/': type = TK_SLASH; break;
        case '%': type = TK_PERCENT; break;
        case '<': type = TK_LT; break;
        case '>': type = TK_GT; break;
        case '&': type = TK_AND; break;
        case '|': type = TK_OR; break;
        case '^': type = TK_XOR; break;
        case '!': type = TK_NOT; break;
        case '~': type = TK_TILDE; break;
        default:
            return 0;
        }
    }

    lx->pos += adv;
    tok->type = type;
    return 1;

#undef MATCH2
#undef MATCH3
#undef MATCH4
}

int js_lex_next(JsLexer *lx, JsToken *tok) {
    if (!lx || !tok) return 0;

    tok->type = TK_EOF;
    tok->line = lx->line;
    tok->nl_before = 0;
    tok->num = 0;
    tok->str = 0;
    tok->tpl_tail = 0;
    tok->regex_flags = 0;

    skip_space(lx);
    tok->line = lx->line;
    tok->nl_before = lx->nl_before;

    if (lx->pos >= lx->len) {
        lx->prev_type = TK_EOF;
        tok->type = TK_EOF;
        return 1;
    }

    uint8_t c = (uint8_t)lx->src[lx->pos];

    /* 标识符 / 关键字 */
    if (is_ident_start(c)) {
        uint32_t start = lx->pos;
        while (lx->pos < lx->len &&
               is_ident_part((uint8_t)lx->src[lx->pos])) {
            lx->pos++;
        }
        uint32_t n = lx->pos - start;
        JsString *name = js_string_new_utf8(lx->rt, lx->src + start, (int)n);

        int kw = 0;
        if (n < 16) {
            char word[16];
            for (uint32_t i = 0; i < n; i++) word[i] = lx->src[start + i];
            word[n] = '\0';
            for (uint32_t i = 0;
                 i < sizeof(JS_KEYWORDS) / sizeof(JS_KEYWORDS[0]); i++) {
                const char *k = JS_KEYWORDS[i].name;
                uint32_t j = 0;
                while (k[j] && word[j] == k[j]) j++;
                if (k[j] == '\0' && word[j] == '\0') {
                    kw = JS_KEYWORDS[i].token;
                    break;
                }
            }
        }

        tok->type = kw ? kw : TK_IDENT;
        tok->str = name;
        lx->prev_type = tok->type;
        return 1;
    }

    if (is_digit(c) || (c == '.' && lx->pos + 1 < lx->len &&
                        is_digit((uint8_t)lx->src[lx->pos + 1]))) {
        if (!lex_number(lx, tok)) {
            tok->type = TK_EOF;
            return 0;
        }
        lx->prev_type = TK_NUMBER;
        return 1;
    }

    if (c == '\'' || c == '"') {
        if (!lex_string(lx, tok)) {
            tok->type = TK_EOF;
            return 0;
        }
        lx->prev_type = TK_STRING;
        return 1;
    }

    if (c == '`') {
        lx->pos++;
        if (!js_lex_template_part(lx, tok)) {
            tok->type = TK_EOF;
            return 0;
        }
        lx->prev_type = TK_TEMPLATE;
        return 1;
    }

    if (c == '/' && regex_allowed(lx->prev_type) &&
        !(lx->pos + 1 < lx->len && lx->src[lx->pos + 1] == '=')) {
        if (!lex_regex(lx, tok)) {
            tok->type = TK_EOF;
            return 0;
        }
        lx->prev_type = TK_REGEX;
        return 1;
    }

    if (!lex_punct(lx, tok)) {
        js_set_error_text(lx->rt, "Unexpected character");
        tok->type = TK_EOF;
        return 0;
    }

    lx->prev_type = tok->type;
    return 1;
}
