/* ============================================================
 * js_parse.c - JavaScript 递归下降语法分析
 * ------------------------------------------------------------
 * 覆盖 ES5.1 语句/表达式，并实现 let/const、箭头函数、模板
 * 字符串、解构、展开、默认/剩余参数、class、for-of。
 * 产生 js_internal.h 中定义的 AST；执行在 js_exec.c。
 * ============================================================ */

#include "js_internal.h"

typedef struct JsParser {
    JsRuntime *rt;
    JsLexer    lx;
    JsToken    cur;
    JsToken    prev;
    int        error;
    int        loop_depth;
    int        switch_depth;
} JsParser;

static JsNode *parse_statement(JsParser *p);
static JsNode *parse_block(JsParser *p);
static JsNode *parse_assignment(JsParser *p);
static JsNode *parse_expression(JsParser *p);
static JsNode *parse_primary(JsParser *p);
static JsNode *parse_call_member(JsParser *p);
static JsNode *parse_unary(JsParser *p);

/* ---------------- 基础 ---------------- */

static JsNode *node_new(JsParser *p, int kind) {
    JsNode *n = (JsNode *)js_allocz(p->rt, (uint32_t)sizeof(JsNode));
    if (!n) return 0;
    n->kind = (uint8_t)kind;
    n->line = p->cur.line;
    return n;
}

static void list_add(JsRuntime *rt, JsNode *owner, JsNode *child) {
    if (!owner) return;
    if (owner->list_len >= owner->list_cap) {
        int cap = owner->list_cap ? owner->list_cap * 2 : 8;
        JsNode **nl = (JsNode **)js_allocz(
            rt, (uint32_t)cap * (uint32_t)sizeof(JsNode *));
        if (!nl) return;
        for (int i = 0; i < owner->list_len; i++) nl[i] = owner->list[i];
        owner->list = nl;
        owner->list_cap = cap;
    }
    owner->list[owner->list_len++] = child;
}

static void perr(JsParser *p, const char *msg) {
    if (!p->error) {
        p->error = 1;

        char buf[160];
        int n = 0;
        for (int i = 0; msg[i] && n < (int)sizeof(buf) - 24; i++) {
            buf[n++] = msg[i];
        }
        const char *tail = " (line ";
        for (int i = 0; tail[i] && n < (int)sizeof(buf) - 1; i++) buf[n++] = tail[i];
        {
            char num[12];
            int q = 0;
            int v = p->cur.line;
            char tmp[10];
            int k = 0;
            if (v <= 0) v = 1;
            while (v > 0) { tmp[k++] = (char)('0' + (v % 10)); v /= 10; }
            while (k > 0) num[q++] = tmp[--k];
            num[q] = '\0';
            for (int i = 0; num[i] && n < (int)sizeof(buf) - 2; i++) buf[n++] = num[i];
        }
        if (n < (int)sizeof(buf) - 1) buf[n++] = ')';
        buf[n] = '\0';
        js_set_error_text(p->rt, buf);
    }
}

static void adv(JsParser *p) {
    if (p->error) return;
    p->prev = p->cur;
    if (!js_lex_next(&p->lx, &p->cur)) {
        p->error = 1;
        p->cur.type = TK_EOF;
    }
}

static int is(JsParser *p, int type) {
    return p->cur.type == type;
}

static int expect(JsParser *p, int type, const char *msg) {
    if (p->cur.type != type) {
        perr(p, msg);
        return 0;
    }
    adv(p);
    return 1;
}

static void semicolon(JsParser *p) {
    if (p->cur.type == TK_SEMI) {
        adv(p);
        return;
    }
    if (p->cur.type == TK_RBRACE || p->cur.type == TK_EOF ||
        p->cur.nl_before) {
        return;
    }
    perr(p, "Missing semicolon");
}

static int peek_type(JsParser *p) {
    JsLexer save = p->lx;
    JsToken t;
    if (!js_lex_next(&save, &t)) return TK_EOF;
    return t.type;
}

static void peek_two(JsParser *p, int *t1, int *t2) {
    JsLexer save = p->lx;
    JsToken a, b;
    if (!js_lex_next(&save, &a)) { *t1 = TK_EOF; *t2 = TK_EOF; return; }
    if (!js_lex_next(&save, &b)) { *t1 = a.type; *t2 = TK_EOF; return; }
    *t1 = a.type;
    *t2 = b.type;
}

static int is_assign_op(int t) {
    return t == TK_ASSIGN || t == TK_ADD_ASSIGN || t == TK_SUB_ASSIGN ||
           t == TK_MUL_ASSIGN || t == TK_DIV_ASSIGN || t == TK_MOD_ASSIGN ||
           t == TK_POW_ASSIGN || t == TK_SHL_ASSIGN || t == TK_SHR_ASSIGN ||
           t == TK_USHR_ASSIGN || t == TK_AND_ASSIGN || t == TK_OR_ASSIGN ||
           t == TK_XOR_ASSIGN;
}

static int assign_base_op(int t) {
    switch (t) {
    case TK_ADD_ASSIGN: return TK_PLUS;
    case TK_SUB_ASSIGN: return TK_MINUS;
    case TK_MUL_ASSIGN: return TK_STAR;
    case TK_DIV_ASSIGN: return TK_SLASH;
    case TK_MOD_ASSIGN: return TK_PERCENT;
    case TK_POW_ASSIGN: return TK_POW;
    case TK_SHL_ASSIGN: return TK_SHL;
    case TK_SHR_ASSIGN: return TK_SHR;
    case TK_USHR_ASSIGN: return TK_USHR;
    case TK_AND_ASSIGN: return TK_AND;
    case TK_OR_ASSIGN: return TK_OR;
    case TK_XOR_ASSIGN: return TK_XOR;
    default: return 0;
    }
}

static int bin_prec(int t) {
    switch (t) {
    case TK_NULLISH: return 1;
    case TK_OROR: return 2;
    case TK_ANDAND: return 3;
    case TK_OR: return 4;
    case TK_XOR: return 5;
    case TK_AND: return 6;
    case TK_EQ: case TK_NE: case TK_SEQ: case TK_SNE: return 7;
    case TK_LT: case TK_GT: case TK_LE: case TK_GE:
    case TK_IN: case TK_INSTANCEOF: return 8;
    case TK_SHL: case TK_SHR: case TK_USHR: return 9;
    case TK_PLUS: case TK_MINUS: return 10;
    case TK_STAR: case TK_SLASH: case TK_PERCENT: return 11;
    case TK_POW: return 12;
    default: return 0;
    }
}

/* ---------------- 模式（解构/参数） ---------------- */

static JsNode *parse_pattern(JsParser *p);

static JsNode *parse_pattern_element(JsParser *p) {
    JsNode *pat = parse_pattern(p);
    if (!pat) return 0;
    if (p->cur.type == TK_ASSIGN) {
        adv(p);
        JsNode *def = parse_assignment(p);
        JsNode *n = node_new(p, N_PATTERN_ASSIGN);
        n->a = pat;
        n->b = def;
        return n;
    }
    return pat;
}

static JsNode *parse_pattern(JsParser *p) {
    if (p->cur.type == TK_IDENT) {
        JsNode *n = node_new(p, N_IDENT);
        n->str = p->cur.str;
        adv(p);
        return n;
    }

    if (p->cur.type == TK_LBRACKET) {
        JsNode *n = node_new(p, N_PATTERN_ARRAY);
        adv(p);
        while (!p->error && p->cur.type != TK_RBRACKET) {
            if (p->cur.type == TK_COMMA) {
                list_add(p->rt, n, 0);
                adv(p);
                continue;
            }
            if (p->cur.type == TK_ELLIPSIS) {
                adv(p);
                JsNode *rest = node_new(p, N_PATTERN_REST);
                rest->a = parse_pattern_element(p);
                list_add(p->rt, n, rest);
            } else {
                list_add(p->rt, n, parse_pattern_element(p));
            }
            if (p->cur.type == TK_COMMA) {
                adv(p);
            } else {
                break;
            }
        }
        expect(p, TK_RBRACKET, "Expected ] in array pattern");
        return n;
    }

    if (p->cur.type == TK_LBRACE) {
        JsNode *n = node_new(p, N_PATTERN_OBJECT);
        adv(p);
        while (!p->error && p->cur.type != TK_RBRACE) {
            if (p->cur.type == TK_ELLIPSIS) {
                adv(p);
                JsNode *rest = node_new(p, N_PATTERN_REST);
                rest->a = parse_pattern(p);
                list_add(p->rt, n, rest);
            } else {
                JsNode *prop = node_new(p, N_PROP);
                if (p->cur.type == TK_LBRACKET) {
                    adv(p);
                    prop->a = parse_assignment(p);
                    prop->flags = 1;
                    expect(p, TK_RBRACKET, "Expected ] in object pattern");
                } else {
                    if (p->cur.str) {
                        prop->str = p->cur.str;
                    } else if (p->cur.type == TK_NUMBER) {
                        char buf[40];
                        js_number_to_chars(p->cur.num, buf, (int)sizeof(buf));
                        prop->str = js_string_new_ascii(p->rt, buf);
                    } else {
                        perr(p, "Expected property name in pattern");
                        break;
                    }
                    adv(p);
                }

                if (p->cur.type == TK_COLON) {
                    adv(p);
                    prop->b = parse_pattern_element(p);
                } else if (!prop->flags && prop->str) {
                    /* 简写 { a } / { a = 默认值 } */
                    JsNode *id = node_new(p, N_IDENT);
                    id->str = prop->str;
                    if (p->cur.type == TK_ASSIGN) {
                        adv(p);
                        JsNode *def = parse_assignment(p);
                        JsNode *wrap = node_new(p, N_PATTERN_ASSIGN);
                        wrap->a = id;
                        wrap->b = def;
                        prop->b = wrap;
                    } else {
                        prop->b = id;
                    }
                } else {
                    perr(p, "Expected : in object pattern");
                    break;
                }
                list_add(p->rt, n, prop);
            }

            if (p->cur.type == TK_COMMA) adv(p);
            else break;
        }
        expect(p, TK_RBRACE, "Expected } in object pattern");
        return n;
    }

    perr(p, "Expected binding pattern");
    return 0;
}

/* ---------------- 参数表 ---------------- */

static JsNode *parse_params(JsParser *p) {
    JsNode *list = node_new(p, N_EMPTY);
    if (!expect(p, TK_LPAREN, "Expected ( in parameter list")) return list;

    while (!p->error && p->cur.type != TK_RPAREN) {
        if (p->cur.type == TK_ELLIPSIS) {
            adv(p);
            JsNode *rest = node_new(p, N_PATTERN_REST);
            rest->a = parse_pattern_element(p);
            list_add(p->rt, list, rest);
            break;
        }
        list_add(p->rt, list, parse_pattern_element(p));
        if (p->cur.type == TK_COMMA) {
            adv(p);
            if (p->cur.type == TK_RPAREN) break;
        } else {
            break;
        }
    }

    expect(p, TK_RPAREN, "Expected ) in parameter list");
    return list;
}

/* ---------------- 函数 ---------------- */

static JsNode *parse_function_body(JsParser *p) {
    return parse_block(p);
}

static JsNode *parse_method_tail(JsParser *p, JsString *name, int flags) {
    JsNode *fn = node_new(p, N_FUNCTION);
    fn->str = name;
    fn->flags = (uint8_t)flags;

    JsNode *params = parse_params(p);
    fn->list = params->list;
    fn->list_len = params->list_len;
    fn->list_cap = params->list_cap;

    fn->a = parse_function_body(p);
    return fn;
}

/* 当前位置是 function 关键字。is_decl 表示语句位置。 */
static JsNode *parse_function(JsParser *p, int is_decl) {
    adv(p);   /* function */

    JsNode *fn = node_new(p, N_FUNCTION);
    if (p->cur.type == TK_IDENT) {
        fn->str = p->cur.str;
        adv(p);
    } else if (!is_decl) {
        fn->str = 0;
    } else {
        perr(p, "Function declaration requires a name");
        return fn;
    }

    JsNode *params = parse_params(p);
    fn->list = params->list;
    fn->list_len = params->list_len;
    fn->list_cap = params->list_cap;

    fn->a = parse_function_body(p);

    if (!is_decl) return fn;

    JsNode *decl = node_new(p, N_FUNCTION_DECL);
    decl->a = fn;
    decl->str = fn->str;
    return decl;
}

/* 箭头函数体（=> 已经消费） */
static JsNode *parse_arrow_body(JsParser *p, JsNode *fn) {
    fn->flags |= 1;   /* arrow */
    if (p->cur.type == TK_LBRACE) {
        fn->a = parse_function_body(p);
    } else {
        fn->flags |= 2;   /* expression body */
        fn->a = parse_assignment(p);
    }
    return fn;
}

static JsNode *parse_paren_or_arrow(JsParser *p) {
    JsLexer save_lx = p->lx;
    JsToken save_cur = p->cur;
    JsToken save_prev = p->prev;
    int save_error = p->error;

    JsNode *params = parse_params(p);
    if (!p->error && p->cur.type == TK_ARROW) {
        adv(p);
        JsNode *fn = node_new(p, N_FUNCTION);
        fn->list = params->list;
        fn->list_len = params->list_len;
        fn->list_cap = params->list_cap;
        return parse_arrow_body(p, fn);
    }

    p->lx = save_lx;
    p->cur = save_cur;
    p->prev = save_prev;
    p->error = save_error;

    expect(p, TK_LPAREN, "Expected (");
    JsNode *e = parse_expression(p);
    expect(p, TK_RPAREN, "Expected )");
    return e;
}

/* ---------------- 数组 / 对象 / 模板 ---------------- */

static JsNode *parse_array_literal(JsParser *p) {
    JsNode *n = node_new(p, N_ARRAY);
    adv(p);   /* [ */

    while (!p->error && p->cur.type != TK_RBRACKET) {
        if (p->cur.type == TK_COMMA) {
            list_add(p->rt, n, 0);
            adv(p);
            continue;
        }
        if (p->cur.type == TK_ELLIPSIS) {
            adv(p);
            JsNode *sp = node_new(p, N_SPREAD);
            sp->a = parse_assignment(p);
            list_add(p->rt, n, sp);
        } else {
            list_add(p->rt, n, parse_assignment(p));
        }
        if (p->cur.type == TK_COMMA) adv(p);
        else break;
    }

    expect(p, TK_RBRACKET, "Expected ] in array literal");
    return n;
}

static JsString *parse_property_key(JsParser *p, JsNode **computed, int *is_computed) {
    *computed = 0;
    *is_computed = 0;

    if (p->cur.type == TK_LBRACKET) {
        adv(p);
        *computed = parse_assignment(p);
        *is_computed = 1;
        expect(p, TK_RBRACKET, "Expected ] in computed property");
        return 0;
    }

    if (p->cur.str) {
        JsString *s = p->cur.str;
        adv(p);
        return s;
    }

    if (p->cur.type == TK_NUMBER) {
        char buf[40];
        js_number_to_chars(p->cur.num, buf, (int)sizeof(buf));
        adv(p);
        return js_string_new_ascii(p->rt, buf);
    }

    perr(p, "Expected property name");
    return 0;
}

static JsNode *parse_object_literal(JsParser *p) {
    JsNode *n = node_new(p, N_OBJECT);
    adv(p);   /* { */

    while (!p->error && p->cur.type != TK_RBRACE) {
        if (p->cur.type == TK_ELLIPSIS) {
            adv(p);
            JsNode *sp = node_new(p, N_SPREAD);
            sp->a = parse_assignment(p);
            list_add(p->rt, n, sp);
        } else {
            JsNode *prop = node_new(p, N_PROP);

            int getset = 0;
            if (p->cur.type == TK_GET || p->cur.type == TK_SET) {
                int t1, t2;
                peek_two(p, &t1, &t2);
                if ((t1 == TK_IDENT || t1 == TK_STRING || t1 == TK_NUMBER) &&
                    t2 == TK_LPAREN) {
                    getset = (p->cur.type == TK_GET) ? 1 : 2;
                    adv(p);
                }
            }

            JsNode *computed = 0;
            int is_computed = 0;
            JsString *key = parse_property_key(p, &computed, &is_computed);
            prop->str = key;
            prop->a = computed;
            prop->flags = is_computed ? 1 : 0;

            if (getset) {
                prop->op = getset;
                if (p->cur.type != TK_LPAREN) {
                    perr(p, "Expected ( in accessor");
                    break;
                }
                prop->b = parse_method_tail(p, key, getset == 1 ? 4 : 8);
            } else if (p->cur.type == TK_COLON) {
                adv(p);
                prop->op = 0;
                prop->b = parse_assignment(p);
            } else if (p->cur.type == TK_LPAREN) {
                prop->op = 3;   /* 方法 */
                prop->b = parse_method_tail(p, key, 0);
            } else if (!is_computed && key) {
                /* 简写 { a } */
                prop->op = 0;
                JsNode *id = node_new(p, N_IDENT);
                id->str = key;
                prop->b = id;
            } else {
                perr(p, "Expected : or ( in object literal");
                break;
            }

            list_add(p->rt, n, prop);
        }

        if (p->cur.type == TK_COMMA) adv(p);
        else break;
    }

    expect(p, TK_RBRACE, "Expected } in object literal");
    return n;
}

static JsNode *parse_template(JsParser *p) {
    JsNode *n = node_new(p, N_TEMPLATE);

    for (;;) {
        JsNode *part = node_new(p, N_STR);
        part->str = p->cur.str;
        list_add(p->rt, n, part);

        if (p->cur.tpl_tail) {
            adv(p);
            break;
        }

        adv(p);   /* 进入 ${ 后的第一个记号 */
        list_add(p->rt, n, parse_expression(p));

        if (p->cur.type != TK_RBRACE) {
            perr(p, "Expected } in template literal");
            break;
        }

        JsToken t;
        if (!js_lex_template_part(&p->lx, &t)) {
            perr(p, "Unterminated template literal");
            break;
        }
        p->cur = t;
    }

    return n;
}

/* ---------------- class ---------------- */

static JsNode *parse_class(JsParser *p, int is_decl) {
    adv(p);   /* class */

    JsNode *cls = node_new(p, N_CLASS);
    if (p->cur.type == TK_IDENT) {
        cls->str = p->cur.str;
        adv(p);
    }

    if (p->cur.type == TK_EXTENDS) {
        adv(p);
        cls->a = parse_call_member(p);
    }

    if (p->cur.type != TK_LBRACE) {
        perr(p, "Expected { in class body");
        return cls;
    }
    adv(p);

    while (!p->error && p->cur.type != TK_RBRACE) {
        if (p->cur.type == TK_SEMI) { adv(p); continue; }

        JsNode *m = node_new(p, N_CLASS_MEMBER);

        if (p->cur.type == TK_STATIC) {
            int t1 = peek_type(p);
            if (t1 != TK_LPAREN && t1 != TK_ASSIGN) {
                m->flags |= 1;
                adv(p);
            }
        }

        int getset = 0;
        if (p->cur.type == TK_GET || p->cur.type == TK_SET) {
            int t1, t2;
            peek_two(p, &t1, &t2);
            if ((t1 == TK_IDENT || t1 == TK_STRING || t1 == TK_NUMBER) &&
                t2 == TK_LPAREN) {
                getset = (p->cur.type == TK_GET) ? 1 : 2;
                adv(p);
            }
        }

        JsNode *computed = 0;
        int is_computed = 0;
        JsString *key = parse_property_key(p, &computed, &is_computed);
        m->str = key;
        m->a = computed;
        if (is_computed) m->flags |= 16;

        if (getset) {
            m->flags |= (getset == 1) ? 2 : 4;
            if (p->cur.type != TK_LPAREN) {
                perr(p, "Expected ( in class accessor");
                break;
            }
            m->b = parse_method_tail(p, key, 0);
        } else if (p->cur.type == TK_LPAREN) {
            if (key && key->len == 11 &&
                key->data[0] == 'c' && key->data[1] == 'o' &&
                key->data[2] == 'n' && key->data[3] == 's' &&
                key->data[4] == 't' && key->data[5] == 'r' &&
                key->data[6] == 'u' && key->data[7] == 'c' &&
                key->data[8] == 't' && key->data[9] == 'o' &&
                key->data[10] == 'r') {
                m->flags |= 8;
            }
            m->b = parse_method_tail(p, key, 0);
        } else {
            /* 字段 */
            m->flags |= 32;
            if (p->cur.type == TK_ASSIGN) {
                adv(p);
                m->b = parse_assignment(p);
            }
            if (p->cur.type == TK_SEMI) adv(p);
        }

        list_add(p->rt, cls, m);
    }

    expect(p, TK_RBRACE, "Expected } after class body");

    if (!is_decl) return cls;

    JsNode *decl = node_new(p, N_CLASS_DECL);
    decl->a = cls;
    decl->str = cls->str;
    return decl;
}

/* ---------------- for ---------------- */

static JsNode *parse_var_decl(JsParser *p, int kind) {
    JsNode *n = node_new(p, N_VAR);
    n->op = kind;

    for (;;) {
        JsNode *decl = node_new(p, N_DECL);
        decl->a = parse_pattern_element(p);
        if (p->cur.type == TK_ASSIGN) {
            adv(p);
            decl->b = parse_assignment(p);
        }
        list_add(p->rt, n, decl);

        if (p->cur.type == TK_COMMA) {
            adv(p);
            continue;
        }
        break;
    }

    return n;
}

static JsNode *parse_for(JsParser *p) {
    adv(p);   /* for */
    expect(p, TK_LPAREN, "Expected ( after for");

    JsNode *init = 0;
    int kind = -1;

    if (p->cur.type == TK_VAR) { kind = TK_VAR; adv(p); init = parse_var_decl(p, TK_VAR); }
    else if (p->cur.type == TK_LET) { kind = TK_LET; adv(p); init = parse_var_decl(p, TK_LET); }
    else if (p->cur.type == TK_CONST) { kind = TK_CONST; adv(p); init = parse_var_decl(p, TK_CONST); }
    else if (p->cur.type != TK_SEMI) {
        init = parse_expression(p);
    }

    if (p->cur.type == TK_IN || p->cur.type == TK_OF) {
        int is_of = (p->cur.type == TK_OF);
        adv(p);

        JsNode *n = node_new(p, N_FOR_IN);
        n->flags = (uint8_t)(is_of ? 1 : 0);
        n->op = kind;
        n->a = init;
        n->b = is_of ? parse_assignment(p) : parse_expression(p);
        expect(p, TK_RPAREN, "Expected ) after for-in");
        p->loop_depth++;
        n->d = parse_statement(p);
        p->loop_depth--;
        return n;
    }

    expect(p, TK_SEMI, "Expected ; in for");

    JsNode *n = node_new(p, N_FOR);
    n->a = init;
    if (p->cur.type != TK_SEMI) n->b = parse_expression(p);
    expect(p, TK_SEMI, "Expected ; in for");

    if (p->cur.type != TK_RPAREN) n->c = parse_expression(p);
    expect(p, TK_RPAREN, "Expected ) after for");

    p->loop_depth++;
    n->d = parse_statement(p);
    p->loop_depth--;
    return n;
}

/* ---------------- 语句 ---------------- */

static JsNode *parse_block(JsParser *p) {
    JsNode *n = node_new(p, N_BLOCK);
    if (!expect(p, TK_LBRACE, "Expected {")) return n;

    while (!p->error && p->cur.type != TK_RBRACE && p->cur.type != TK_EOF) {
        JsNode *s = parse_statement(p);
        if (s) list_add(p->rt, n, s);
    }

    expect(p, TK_RBRACE, "Expected }");
    return n;
}

static JsNode *parse_switch(JsParser *p) {
    adv(p);   /* switch */
    expect(p, TK_LPAREN, "Expected ( after switch");

    JsNode *n = node_new(p, N_SWITCH);
    n->a = parse_expression(p);
    expect(p, TK_RPAREN, "Expected ) after switch");

    if (!expect(p, TK_LBRACE, "Expected { after switch")) return n;

    p->switch_depth++;
    JsNode *current = 0;

    while (!p->error && p->cur.type != TK_RBRACE && p->cur.type != TK_EOF) {
        if (p->cur.type == TK_CASE) {
            adv(p);
            JsNode *c = node_new(p, N_CASE);
            c->a = parse_expression(p);
            expect(p, TK_COLON, "Expected : after case");
            current = c;
            list_add(p->rt, n, c);
            continue;
        }
        if (p->cur.type == TK_DEFAULT) {
            adv(p);
            JsNode *c = node_new(p, N_CASE);
            c->flags = 1;
            expect(p, TK_COLON, "Expected : after default");
            current = c;
            list_add(p->rt, n, c);
            continue;
        }
        if (!current) {
            perr(p, "Statement before first case");
            break;
        }
        JsNode *s = parse_statement(p);
        if (s) list_add(p->rt, current, s);
    }

    p->switch_depth--;
    expect(p, TK_RBRACE, "Expected } after switch");
    return n;
}

static JsNode *parse_try(JsParser *p) {
    adv(p);   /* try */
    JsNode *n = node_new(p, N_TRY);
    n->a = parse_block(p);

    if (p->cur.type == TK_CATCH) {
        adv(p);
        JsNode *param = 0;
        if (p->cur.type == TK_LPAREN) {
            adv(p);
            param = parse_pattern(p);
            expect(p, TK_RPAREN, "Expected ) after catch parameter");
        }
        n->b = param;
        n->c = parse_block(p);
    }

    if (p->cur.type == TK_FINALLY) {
        adv(p);
        n->d = parse_block(p);
    }

    if (!n->c && !n->d) perr(p, "Missing catch or finally");
    return n;
}

static JsNode *parse_statement(JsParser *p) {
    switch (p->cur.type) {
    case TK_SEMI: {
        JsNode *n = node_new(p, N_EMPTY);
        adv(p);
        return n;
    }

    case TK_LBRACE:
        return parse_block(p);

    case TK_VAR:
        adv(p);
        {
            JsNode *n = parse_var_decl(p, TK_VAR);
            semicolon(p);
            return n;
        }
    case TK_LET:
    case TK_CONST: {
        int kind = p->cur.type;
        adv(p);
        JsNode *n = parse_var_decl(p, kind);
        semicolon(p);
        return n;
    }

    case TK_FUNCTION:
        return parse_function(p, 1);

    case TK_CLASS:
        return parse_class(p, 1);

    case TK_IF: {
        adv(p);
        JsNode *n = node_new(p, N_IF);
        expect(p, TK_LPAREN, "Expected ( after if");
        n->a = parse_expression(p);
        expect(p, TK_RPAREN, "Expected ) after if");
        n->b = parse_statement(p);
        if (p->cur.type == TK_ELSE) {
            adv(p);
            n->c = parse_statement(p);
        }
        return n;
    }

    case TK_WHILE: {
        adv(p);
        JsNode *n = node_new(p, N_WHILE);
        expect(p, TK_LPAREN, "Expected ( after while");
        n->a = parse_expression(p);
        expect(p, TK_RPAREN, "Expected ) after while");
        p->loop_depth++;
        n->b = parse_statement(p);
        p->loop_depth--;
        return n;
    }

    case TK_DO: {
        adv(p);
        JsNode *n = node_new(p, N_DO_WHILE);
        p->loop_depth++;
        n->a = parse_statement(p);
        p->loop_depth--;
        if (!expect(p, TK_WHILE, "Expected while after do")) return n;
        expect(p, TK_LPAREN, "Expected ( after while");
        n->b = parse_expression(p);
        expect(p, TK_RPAREN, "Expected ) after while");
        semicolon(p);
        return n;
    }

    case TK_FOR:
        return parse_for(p);

    case TK_RETURN: {
        adv(p);
        JsNode *n = node_new(p, N_RETURN);
        if (p->cur.type != TK_SEMI && p->cur.type != TK_RBRACE &&
            p->cur.type != TK_EOF && !p->cur.nl_before) {
            n->a = parse_expression(p);
        }
        semicolon(p);
        return n;
    }

    case TK_BREAK:
    case TK_CONTINUE: {
        int is_break = (p->cur.type == TK_BREAK);
        adv(p);
        JsNode *n = node_new(p, is_break ? N_BREAK : N_CONTINUE);
        if (p->cur.type == TK_IDENT && !p->cur.nl_before) {
            n->str = p->cur.str;
            adv(p);
        }
        semicolon(p);
        return n;
    }

    case TK_THROW: {
        adv(p);
        JsNode *n = node_new(p, N_THROW);
        if (p->cur.nl_before) {
            perr(p, "Illegal newline after throw");
            return n;
        }
        n->a = parse_expression(p);
        semicolon(p);
        return n;
    }

    case TK_SWITCH:
        return parse_switch(p);

    case TK_TRY:
        return parse_try(p);

    case TK_DEBUGGER: {
        JsNode *n = node_new(p, N_DEBUGGER);
        adv(p);
        semicolon(p);
        return n;
    }

    case TK_WITH:
        perr(p, "with is not supported");
        adv(p);
        return 0;

    case TK_IDENT:
        if (peek_type(p) == TK_COLON) {
            JsNode *n = node_new(p, N_LABEL);
            n->str = p->cur.str;
            adv(p);
            expect(p, TK_COLON, "Expected : after label");
            n->a = parse_statement(p);
            return n;
        }
        break;

    default:
        break;
    }

    JsNode *n = node_new(p, N_EXPR_STMT);
    n->a = parse_expression(p);
    semicolon(p);
    return n;
}

/* ---------------- 表达式 ---------------- */

static JsNode *parse_binary(JsParser *p, int min_prec) {
    JsNode *left = parse_unary(p);

    for (;;) {
        int op = p->cur.type;
        int prec = bin_prec(op);
        if (prec == 0 || prec < min_prec) break;

        adv(p);

        int next_min = (op == TK_POW) ? prec : prec + 1;
        JsNode *right = parse_binary(p, next_min);

        int is_logic = (op == TK_ANDAND || op == TK_OROR || op == TK_NULLISH);
        JsNode *n = node_new(p, is_logic ? N_LOGICAL : N_BINARY);
        n->op = op;
        n->a = left;
        n->b = right;
        left = n;
    }

    return left;
}

static JsNode *parse_conditional(JsParser *p) {
    JsNode *cond = parse_binary(p, 1);
    if (p->cur.type == TK_QUESTION) {
        adv(p);
        JsNode *n = node_new(p, N_COND);
        n->a = cond;
        n->b = parse_assignment(p);
        expect(p, TK_COLON, "Expected : in conditional expression");
        n->c = parse_assignment(p);
        return n;
    }
    return cond;
}

static JsNode *parse_assignment(JsParser *p) {
    JsNode *left = parse_conditional(p);

    if (is_assign_op(p->cur.type)) {
        int op = p->cur.type;
        adv(p);
        JsNode *n = node_new(p, N_ASSIGN);
        n->op = (op == TK_ASSIGN) ? 0 : assign_base_op(op);
        n->a = left;
        n->b = parse_assignment(p);
        return n;
    }

    return left;
}

static JsNode *parse_expression(JsParser *p) {
    JsNode *first = parse_assignment(p);
    if (p->cur.type != TK_COMMA) return first;

    JsNode *n = node_new(p, N_SEQ);
    list_add(p->rt, n, first);
    while (p->cur.type == TK_COMMA) {
        adv(p);
        list_add(p->rt, n, parse_assignment(p));
    }
    return n;
}

static JsNode *parse_arguments(JsParser *p) {
    JsNode *args = node_new(p, N_EMPTY);
    expect(p, TK_LPAREN, "Expected ( in call");

    while (!p->error && p->cur.type != TK_RPAREN) {
        if (p->cur.type == TK_ELLIPSIS) {
            adv(p);
            JsNode *sp = node_new(p, N_SPREAD);
            sp->a = parse_assignment(p);
            list_add(p->rt, args, sp);
        } else {
            list_add(p->rt, args, parse_assignment(p));
        }
        if (p->cur.type == TK_COMMA) {
            adv(p);
            if (p->cur.type == TK_RPAREN) break;
        } else {
            break;
        }
    }

    expect(p, TK_RPAREN, "Expected ) in call");
    return args;
}

static JsNode *parse_suffixes(JsParser *p, JsNode *base) {
    for (;;) {
        if (p->cur.type == TK_DOT) {
            adv(p);
            if (p->cur.type != TK_IDENT && p->cur.type < TK_VAR) {
                perr(p, "Expected property name after .");
                break;
            }
            JsNode *key = node_new(p, N_IDENT);
            key->str = p->cur.str;
            adv(p);
            JsNode *m = node_new(p, N_MEMBER);
            m->a = base;
            m->b = key;
            base = m;
        } else if (p->cur.type == TK_LBRACKET) {
            adv(p);
            JsNode *m = node_new(p, N_MEMBER);
            m->a = base;
            m->b = parse_expression(p);
            m->flags = 1;
            expect(p, TK_RBRACKET, "Expected ] after property");
            base = m;
        } else if (p->cur.type == TK_LPAREN) {
            JsNode *args = parse_arguments(p);
            JsNode *c = node_new(p, N_CALL);
            c->a = base;
            c->list = args->list;
            c->list_len = args->list_len;
            c->list_cap = args->list_cap;
            base = c;
        } else if (p->cur.type == TK_TEMPLATE) {
            JsNode *tpl = parse_template(p);
            JsNode *t = node_new(p, N_TAGGED_TEMPLATE);
            t->a = base;
            t->b = tpl;
            base = t;
        } else {
            break;
        }
    }
    return base;
}

static JsNode *parse_new(JsParser *p) {
    adv(p);   /* new */

    JsNode *callee = parse_primary(p);
    for (;;) {
        if (p->cur.type == TK_DOT) {
            adv(p);
            if (p->cur.type != TK_IDENT && p->cur.type < TK_VAR) {
                perr(p, "Expected property name after .");
                break;
            }
            JsNode *m = node_new(p, N_MEMBER);
            JsNode *key = node_new(p, N_IDENT);
            key->str = p->cur.str;
            adv(p);
            m->a = callee;
            m->b = key;
            callee = m;
        } else if (p->cur.type == TK_LBRACKET) {
            adv(p);
            JsNode *m = node_new(p, N_MEMBER);
            m->a = callee;
            m->b = parse_expression(p);
            m->flags = 1;
            expect(p, TK_RBRACKET, "Expected ] after property");
            callee = m;
        } else {
            break;
        }
    }

    JsNode *n = node_new(p, N_NEW);
    n->a = callee;
    if (p->cur.type == TK_LPAREN) {
        JsNode *args = parse_arguments(p);
        n->list = args->list;
        n->list_len = args->list_len;
        n->list_cap = args->list_cap;
    }

    /* new 表达式之后仍然可以有成员访问/调用：new Date().toISOString() */
    return parse_suffixes(p, n);
}

static JsNode *parse_call_member(JsParser *p) {
    JsNode *base = parse_primary(p);
    return parse_suffixes(p, base);
}

static JsNode *parse_unary(JsParser *p) {
    int t = p->cur.type;

    if (t == TK_DELETE || t == TK_VOID || t == TK_TYPEOF ||
        t == TK_NOT || t == TK_TILDE || t == TK_PLUS || t == TK_MINUS) {
        adv(p);
        JsNode *n = node_new(p, N_UNARY);
        n->op = t;
        n->a = parse_unary(p);
        return n;
    }

    if (t == TK_INC || t == TK_DEC) {
        adv(p);
        JsNode *n = node_new(p, N_UPDATE);
        n->op = t;
        n->flags = 1;   /* prefix */
        n->a = parse_unary(p);
        return n;
    }

    if (t == TK_NEW) return parse_new(p);

    JsNode *node = parse_call_member(p);

    while ((p->cur.type == TK_INC || p->cur.type == TK_DEC) &&
           !p->cur.nl_before) {
        JsNode *n = node_new(p, N_UPDATE);
        n->op = p->cur.type;
        n->flags = 0;
        n->a = node;
        adv(p);
        node = n;
    }

    return node;
}

static JsNode *parse_primary(JsParser *p) {
    JsNode *n = 0;

    switch (p->cur.type) {
    case TK_NUMBER:
        n = node_new(p, N_NUM);
        n->num = p->cur.num;
        adv(p);
        return n;

    case TK_STRING:
        n = node_new(p, N_STR);
        n->str = p->cur.str;
        adv(p);
        return n;

    case TK_REGEX:
        n = node_new(p, N_REGEX);
        n->str = p->cur.str;
        n->op = p->cur.regex_flags;
        adv(p);
        return n;

    case TK_TRUE:
    case TK_FALSE:
        n = node_new(p, N_BOOL);
        n->op = (p->cur.type == TK_TRUE) ? 1 : 0;
        adv(p);
        return n;

    case TK_NULL:
        n = node_new(p, N_NULL);
        adv(p);
        return n;

    case TK_THIS:
        n = node_new(p, N_THIS);
        adv(p);
        return n;

    case TK_SUPER:
        n = node_new(p, N_SUPER);
        adv(p);
        return n;

    case TK_IDENT:
        if (peek_type(p) == TK_ARROW) {
            JsString *name = p->cur.str;
            adv(p);   /* ident */
            adv(p);   /* => */
            JsNode *fn = node_new(p, N_FUNCTION);
            JsNode *pat = node_new(p, N_IDENT);
            pat->str = name;
            list_add(p->rt, fn, pat);
            return parse_arrow_body(p, fn);
        }
        n = node_new(p, N_IDENT);
        n->str = p->cur.str;
        adv(p);
        return n;

    case TK_LPAREN:
        return parse_paren_or_arrow(p);

    case TK_LBRACKET:
        return parse_array_literal(p);

    case TK_LBRACE:
        return parse_object_literal(p);

    case TK_FUNCTION:
        return parse_function(p, 0);

    case TK_CLASS:
        return parse_class(p, 0);

    case TK_TEMPLATE:
        return parse_template(p);

    default:
        perr(p, "Unexpected token");
        adv(p);
        return 0;
    }
}

/* ---------------- 入口 ---------------- */

JsNode *js_parse_program(JsRuntime *rt, const char *src, uint32_t len) {
    JsParser p;
    uint8_t *pp = (uint8_t *)&p;
    for (uint32_t i = 0; i < (uint32_t)sizeof(p); i++) pp[i] = 0;

    p.rt = rt;
    js_lexer_init(&p.lx, rt, src, len);
    p.prev.type = TK_EOF;

    if (!js_lex_next(&p.lx, &p.cur)) {
        p.error = 1;
        js_set_error_text(rt, "Lexical error");
    }

    JsNode *program = node_new(&p, N_PROGRAM);
    while (!p.error && p.cur.type != TK_EOF) {
        JsNode *s = parse_statement(&p);
        if (s) list_add(rt, program, s);
    }

    if (p.error) return 0;
    return program;
}

const char *js_parse_error(JsRuntime *rt) {
    return rt->error[0] ? rt->error : "Syntax error";
}
