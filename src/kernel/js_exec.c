/* ============================================================
 * js_exec.c - JavaScript 解释器
 * ------------------------------------------------------------
 * 树遍历执行 AST：
 *   - 语句：块/if/循环/for-in/for-of/switch/try/throw/label；
 *   - 表达式：完整运算符集合、赋值与解构、调用/构造、类；
 *   - 作用域提升：var 提升到函数作用域，let/const 进入块作用域；
 *   - 函数调用：闭包、this、arguments、默认/剩余参数、super。
 * ============================================================ */

#include "js_internal.h"

static JsResult exec_loop(JsRuntime *rt, JsNode *n, JsEnv *env,
                          JsString *label);
static JsValue make_function(JsRuntime *rt, JsNode *fn, JsEnv *env);
static JsObject *eval_class(JsRuntime *rt, JsNode *cls, JsEnv *env);
static int bind_pattern(JsRuntime *rt, JsNode *pat, JsValue value, JsEnv *env,
                        int mode, int mutable_);
static int g_constructing = 0;
static int g_in_call = 0;

enum {
    BIND_ASSIGN = 0,
    BIND_VAR = 1,
    BIND_LET = 2,
    BIND_CONST = 3,
    BIND_PARAM = 4
};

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

static JsResult res_value(JsValue v) {
    JsResult r;
    r.status = JS_RES_NORMAL;
    r.value = v;
    r.label = 0;
    return r;
}

static JsResult res_throw(JsRuntime *rt) {
    JsResult r;
    r.status = JS_RES_THROW;
    r.value = rt->exception;
    r.label = 0;
    return r;
}

static JsResult res_status(int status, JsString *label) {
    JsResult r;
    r.status = status;
    r.value = js_undefined();
    r.label = label;
    return r;
}

/* ============================================================
 * 作用域提升
 * ============================================================ */

static JsEnv *nearest_func_env(JsEnv *env) {
    JsEnv *e = env;
    while (e && !e->is_function) e = e->parent;
    return e ? e : env;
}

static void declare_pat(JsRuntime *rt, JsNode *pat, JsEnv *env,
                        int initialized, int mutable_) {
    if (!pat) return;

    switch (pat->kind) {
    case N_IDENT:
        js_env_declare(rt, env, pat->str, js_undefined(), initialized,
                       mutable_, 0);
        break;
    case N_PATTERN_ASSIGN:
    case N_PATTERN_REST:
        declare_pat(rt, pat->a, env, initialized, mutable_);
        break;
    case N_PATTERN_ARRAY:
    case N_ARRAY:
        for (int i = 0; i < pat->list_len; i++) {
            declare_pat(rt, pat->list[i], env, initialized, mutable_);
        }
        break;
    case N_PATTERN_OBJECT:
    case N_OBJECT:
        for (int i = 0; i < pat->list_len; i++) {
            JsNode *it = pat->list[i];
            if (!it) continue;
            if (it->kind == N_PROP) declare_pat(rt, it->b, env, initialized, mutable_);
            else if (it->kind == N_PATTERN_REST || it->kind == N_SPREAD) {
                declare_pat(rt, it->a, env, initialized, mutable_);
            }
        }
        break;
    default:
        break;
    }
}

static void hoist_vars(JsRuntime *rt, JsNode *n, JsEnv *func_env) {
    if (!n) return;

    switch (n->kind) {
    case N_VAR:
        if (n->op == TK_VAR) {
            for (int i = 0; i < n->list_len; i++) {
                JsNode *d = n->list[i];
                if (d && d->kind == N_DECL) {
                    declare_pat(rt, d->a, func_env, 1, 1);
                }
            }
        }
        break;

    case N_BLOCK:
        for (int i = 0; i < n->list_len; i++) hoist_vars(rt, n->list[i], func_env);
        break;
    case N_IF:
        hoist_vars(rt, n->b, func_env);
        hoist_vars(rt, n->c, func_env);
        break;
    case N_WHILE:
        hoist_vars(rt, n->b, func_env);
        break;
    case N_DO_WHILE:
        hoist_vars(rt, n->a, func_env);
        break;
    case N_FOR:
        hoist_vars(rt, n->a, func_env);
        hoist_vars(rt, n->d, func_env);
        break;
    case N_FOR_IN:
        hoist_vars(rt, n->a, func_env);
        hoist_vars(rt, n->d, func_env);
        break;
    case N_TRY:
        hoist_vars(rt, n->a, func_env);
        hoist_vars(rt, n->c, func_env);
        hoist_vars(rt, n->d, func_env);
        break;
    case N_SWITCH:
        for (int i = 0; i < n->list_len; i++) hoist_vars(rt, n->list[i], func_env);
        break;
    case N_CASE:
        for (int i = 0; i < n->list_len; i++) hoist_vars(rt, n->list[i], func_env);
        break;
    case N_LABEL:
        hoist_vars(rt, n->a, func_env);
        break;
    default:
        break;
    }
}

static void declare_function(JsRuntime *rt, JsEnv *env, JsString *name,
                             JsValue fn) {
    if (!env || !name) return;

    if (env->is_global) {
        if (js_obj_has(rt, env->global, name)) {
            js_obj_set(rt, env->global, name, fn);
        } else {
            js_obj_define(rt, env->global, name, fn,
                          JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
        }
        return;
    }

    for (int i = 0; i < env->nvars; i++) {
        if (js_string_equal(env->vars[i].name, name)) {
            env->vars[i].value = fn;
            env->vars[i].initialized = 1;
            env->vars[i].mutable_ = 1;
            return;
        }
    }

    js_env_declare(rt, env, name, fn, 1, 1, 0);
}

static void predeclare_block(JsRuntime *rt, JsNode *block, JsEnv *env) {
    if (!block) return;

    for (int i = 0; i < block->list_len; i++) {
        JsNode *s = block->list[i];
        if (!s) continue;

        switch (s->kind) {
        case N_VAR:
            if (s->op == TK_VAR) {
                hoist_vars(rt, s, nearest_func_env(env));
            } else {
                for (int k = 0; k < s->list_len; k++) {
                    JsNode *d = s->list[k];
                    if (d && d->kind == N_DECL) {
                        declare_pat(rt, d->a, env, 0, s->op != TK_CONST);
                    }
                }
            }
            break;

        case N_FUNCTION_DECL:
            if (s->a) {
                JsValue fn = make_function(rt, s->a, env);
                declare_function(rt, env, s->a->str, fn);
            }
            break;

        case N_CLASS_DECL:
            if (s->str) {
                js_env_declare(rt, env, s->str, js_undefined(), 0, 1, 0);
            }
            break;

        default:
            hoist_vars(rt, s, nearest_func_env(env));
            break;
        }
    }
}

/* ============================================================
 * 模式绑定
 * ============================================================ */

static JsObject *value_to_pattern_object(JsRuntime *rt, JsValue v) {
    if (v.type == JS_OBJ) return v.u.o;
    if (v.type == JS_STR) return js_to_object(rt, v);
    js_throw_type(rt, "Cannot destructure non-object");
    return 0;
}

static int bind_assignment_name(JsRuntime *rt, JsEnv *env, JsString *name,
                                JsValue v, int mode, int mutable_) {
    if (!name) return 0;

    switch (mode) {
    case BIND_PARAM:
        js_env_declare(rt, env, name, v, 1, 1, 0);
        return 1;
    case BIND_LET:
    case BIND_CONST: {
        JsBinding *b = 0;
        if (env->is_global) {
            js_env_declare(rt, env, name, v, 1, mutable_, 1);
            return 1;
        }
        /* 已由 predeclare 创建，直接赋值 */
        for (int i = 0; i < env->nvars; i++) {
            if (js_string_equal(env->vars[i].name, name)) {
                b = &env->vars[i];
                break;
            }
        }
        if (b) {
            b->value = v;
            b->initialized = 1;
            return 1;
        }
        js_env_declare(rt, env, name, v, 1, mutable_, 0);
        return 1;
    }
    case BIND_VAR: {
        JsEnv *fe = nearest_func_env(env);
        if (fe->is_global) {
            if (!js_obj_has(rt, fe->global, name)) {
                js_obj_define(rt, fe->global, name, v,
                              JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
            } else {
                js_obj_set(rt, fe->global, name, v);
            }
            return 1;
        }
        for (int i = 0; i < fe->nvars; i++) {
            if (js_string_equal(fe->vars[i].name, name)) {
                fe->vars[i].value = v;
                fe->vars[i].initialized = 1;
                return 1;
            }
        }
        js_env_declare(rt, fe, name, v, 1, 1, 0);
        return 1;
    }
    default:
        return js_env_set(rt, env, name, v, rt->strict);
    }
}

static int array_like_get(JsRuntime *rt, JsValue v, uint32_t idx,
                          JsValue *out) {
    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY) {
        *out = js_array_get(rt, v.u.o, idx);
        return 1;
    }
    if (v.type == JS_STR) {
        if (idx < v.u.s->len) {
            *out = js_string_val(
                js_string_from_utf16(rt, v.u.s->data + idx, 1));
        } else {
            *out = js_undefined();
        }
        return 1;
    }
    if (v.type == JS_OBJ) {
        char key[24];
        int p = 0;
        char tmp[12];
        int n = 0;
        uint32_t x = idx;
        if (x == 0) tmp[n++] = '0';
        while (x > 0) { tmp[n++] = (char)('0' + (x % 10)); x /= 10; }
        while (n > 0) key[p++] = tmp[--n];
        key[p] = '\0';
        JsString *ks = js_string_new_ascii(rt, key);
        *out = js_obj_get(rt, v.u.o, ks);
        return 1;
    }
    *out = js_undefined();
    return 0;
}

static int bind_pattern(JsRuntime *rt, JsNode *pat, JsValue value, JsEnv *env,
                        int mode, int mutable_) {
    if (!pat) return 1;

    switch (pat->kind) {
    case N_IDENT:
        return bind_assignment_name(rt, env, pat->str, value, mode, mutable_);

    case N_PATTERN_ASSIGN: {
        JsValue v = value;
        if (v.type == JS_UNDEF && pat->b) {
            v = js_eval_value(rt, pat->b, env);
            if (rt->has_exception) return 0;
        }
        return bind_pattern(rt, pat->a, v, env, mode, mutable_);
    }

    case N_PATTERN_REST:
        return bind_pattern(rt, pat->a, value, env, mode, mutable_);

    case N_PATTERN_ARRAY:
    case N_ARRAY: {
        uint32_t idx = 0;
        for (int i = 0; i < pat->list_len; i++) {
            JsNode *item = pat->list[i];
            if (!item) { idx++; continue; }

            if (item->kind == N_PATTERN_REST || item->kind == N_SPREAD ||
                (item->kind == N_PATTERN_ASSIGN &&
                 item->a && (item->a->kind == N_PATTERN_REST ||
                             item->a->kind == N_SPREAD))) {
                /* 剩余元素 */
                JsObject *rest = js_array_new(rt, rt->array_proto, 4);
                JsValue v;
                while (array_like_get(rt, value, idx, &v)) {
                    js_array_push(rt, rest, v);
                    idx++;
                }
                JsNode *target = item;
                if (item->kind == N_PATTERN_ASSIGN) target = item->a;
                JsNode *inner = (target->kind == N_PATTERN_REST ||
                                 target->kind == N_SPREAD) ? target->a : target;
                if (!bind_pattern(rt, inner, js_object_val(rest), env,
                                  mode, mutable_)) {
                    return 0;
                }
                continue;
            }

            JsValue v;
            array_like_get(rt, value, idx, &v);
            if (!bind_pattern(rt, item, v, env, mode, mutable_)) return 0;
            idx++;
        }
        return 1;
    }

    case N_PATTERN_OBJECT:
    case N_OBJECT: {
        JsObject *obj = value_to_pattern_object(rt, value);
        if (!obj) return 0;

        int used = 0;
        for (int i = 0; i < pat->list_len; i++) {
            JsNode *item = pat->list[i];
            if (!item) continue;

            if (item->kind == N_PATTERN_REST || item->kind == N_SPREAD) {
                JsObject *rest = js_object_new(rt, rt->object_proto);
                for (uint32_t k = 0; k < obj->nprops; k++) {
                    JsProp *pr = &obj->props[k];
                    if (!pr->enumerable) continue;
                    int skip = 0;
                    for (int j = 0; j < pat->list_len; j++) {
                        JsNode *o = pat->list[j];
                        if (o && o->kind == N_PROP && o->str &&
                            js_string_equal(o->str, pr->key)) {
                            skip = 1;
                            break;
                        }
                    }
                    if (!skip) {
                        js_obj_define(rt, rest, pr->key,
                                      js_obj_get(rt, obj, pr->key),
                                      JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                                          JS_PROP_CONFIGURABLE);
                    }
                }
                JsNode *inner = item->a;
                int ok = bind_pattern(rt, inner, js_object_val(rest), env,
                                      mode, mutable_);
                used = 1;
                if (!ok) return 0;
                continue;
            }

            if (item->kind != N_PROP) continue;

            JsString *key = item->str;
            if (item->flags & 1) {
                JsValue kv = js_eval_value(rt, item->a, env);
                if (rt->has_exception) return 0;
                JsValue ks = js_to_property_key(rt, kv);
                key = ks.u.s;
            }
            if (!key) continue;

            JsValue v = js_obj_get(rt, obj, key);
            if (!bind_pattern(rt, item->b, v, env, mode, mutable_)) return 0;
        }
        (void)used;
        return 1;
    }

    default:
        js_throw_syntax(rt, "Invalid assignment target");
        return 0;
    }
}

/* ============================================================
 * 函数与类
 * ============================================================ */

static JsValue make_function(JsRuntime *rt, JsNode *fn, JsEnv *env) {
    JsObject *o = js_function_new(rt, fn->a, env, fn->list, fn->list_len,
                                  (fn->flags & 1) ? 1 : 0,
                                  (fn->flags & 2) ? 1 : 0, fn->str);
    return js_object_val(o);
}

static JsValue class_default_ctor_native(JsRuntime *rt, JsValue thisv,
                                         int argc, JsValue *argv,
                                         int constructing) {
    (void)rt;
    (void)thisv;
    (void)argc;
    (void)argv;
    (void)constructing;
    return js_undefined();
}

/* 生成 `super(...arguments)` 的函数体。 */
static JsNode *make_default_derived_body(JsRuntime *rt) {
    JsNode *body = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    body->kind = N_BLOCK;

    JsNode *stmt = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    stmt->kind = N_EXPR_STMT;

    JsNode *call = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    call->kind = N_CALL;

    JsNode *supern = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    supern->kind = N_SUPER;

    JsNode *spread = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    spread->kind = N_SPREAD;

    JsNode *args = (JsNode *)js_allocz(rt, (uint32_t)sizeof(JsNode));
    args->kind = N_IDENT;
    args->str = rt->str_args_bind;

    spread->a = args;
    call->a = supern;
    list_add(rt, call, spread);
    stmt->a = call;
    list_add(rt, body, stmt);

    return body;
}

static JsObject *make_class_ctor(JsRuntime *rt, JsNode *ctor_member,
                                 JsNode *cls, JsEnv *env, JsObject *parent) {
    JsObject *ctor = 0;

    if (ctor_member && ctor_member->b) {
        JsNode *fn = ctor_member->b;
        ctor = js_function_new(rt, fn->a, env, fn->list, fn->list_len,
                               0, 0, cls->str);
    } else if (parent) {
        JsNode *body = make_default_derived_body(rt);
        ctor = js_function_new(rt, body, rt->global_env, 0, 0, 0, 0, cls->str);
    } else {
        ctor = js_native_function_new(rt, "constructor",
                                      class_default_ctor_native, 1);
        if (cls->str) ctor->fn->name = cls->str;
    }

    if (!ctor) return 0;

    ctor->fn->is_class_ctor = 1;
    ctor->fn->is_derived = parent ? 1 : 0;
    ctor->fn->parent_ctor = parent;

    if (parent) ctor->proto = parent;

    JsObject *parent_proto = rt->object_proto;
    if (parent) {
        JsValue pp = js_obj_get(rt, parent, rt->str_prototype);
        if (pp.type == JS_OBJ && pp.u.o) parent_proto = pp.u.o;
    }

    JsObject *proto = js_object_new(rt, parent_proto);
    js_obj_define(rt, ctor, rt->str_prototype, js_object_val(proto),
                  JS_PROP_WRITABLE);
    js_obj_define(rt, proto, rt->str_constructor, js_object_val(ctor),
                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    int field_count = 0;
    for (int i = 0; i < cls->list_len; i++) {
        JsNode *m = cls->list[i];
        if (m && m->kind == N_CLASS_MEMBER && (m->flags & 32) &&
            !(m->flags & 1)) {
            field_count++;
        }
    }
    if (field_count > 0) {
        ctor->fn->fields = (JsNode **)js_allocz(
            rt, (uint32_t)field_count * (uint32_t)sizeof(JsNode *));
        ctor->fn->field_count = 0;
    }

    for (int i = 0; i < cls->list_len; i++) {
        JsNode *m = cls->list[i];
        if (!m || m->kind != N_CLASS_MEMBER) continue;
        if (ctor_member && m == ctor_member) continue;

        int is_static = (m->flags & 1) ? 1 : 0;

        if (m->flags & 32) {
            if (!is_static && ctor->fn->fields &&
                ctor->fn->field_count < field_count) {
                ctor->fn->fields[ctor->fn->field_count++] = m;
            }
            continue;
        }

        JsString *key = m->str;
        if ((m->flags & 16) && m->a) {
            JsValue kv = js_eval_value(rt, m->a, env);
            if (rt->has_exception) return ctor;
            JsValue ks = js_to_property_key(rt, kv);
            key = ks.u.s;
        }
        if (!key) continue;

        JsNode *fn = m->b;
        if (!fn) continue;

        JsValue fv = make_function(rt, fn, env);
        JsObject *fo = fv.u.o;
        if (!fo) continue;
        fo->fn->home = is_static ? ctor : proto;

        JsObject *target = is_static ? ctor : proto;

        if (m->flags & 2) {
            JsProp *ex = js_obj_find_own(target, key);
            JsValue getter = fv;
            JsValue setter = (ex && ex->accessor) ? ex->setter : js_undefined();
            js_obj_define_accessor(rt, target, key, getter, setter,
                                   JS_PROP_CONFIGURABLE);
        } else if (m->flags & 4) {
            JsProp *ex = js_obj_find_own(target, key);
            JsValue setter = fv;
            JsValue getter = (ex && ex->accessor) ? ex->getter : js_undefined();
            js_obj_define_accessor(rt, target, key, getter, setter,
                                   JS_PROP_CONFIGURABLE);
        } else {
            js_obj_define(rt, target, key, fv,
                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        }
    }

    return ctor;
}

static JsObject *eval_class(JsRuntime *rt, JsNode *cls, JsEnv *env) {
    JsObject *parent = 0;

    if (cls->a) {
        JsValue pv = js_eval_value(rt, cls->a, env);
        if (rt->has_exception) return 0;
        if (pv.type != JS_OBJ || pv.u.o->kind != JS_OBJ_FUNCTION) {
            js_throw_type(rt, "Class extends value is not a constructor");
            return 0;
        }
        parent = pv.u.o;
    }

    JsNode *ctor_member = 0;
    for (int i = 0; i < cls->list_len; i++) {
        JsNode *m = cls->list[i];
        if (m && m->kind == N_CLASS_MEMBER && (m->flags & 8) &&
            !(m->flags & 1)) {
            ctor_member = m;
            break;
        }
    }

    return make_class_ctor(rt, ctor_member, cls, env, parent);
}

/* 初始化实例字段 */
static void init_instance_fields(JsRuntime *rt, JsObject *ctor, JsObject *obj) {
    if (!ctor || !ctor->fn || ctor->fn->field_count == 0) return;

    JsFunction *f = ctor->fn;
    JsEnv *fe = js_env_new(rt, f->env, 0);
    js_env_declare(rt, fe, rt->str_this_bind, js_object_val(obj), 1, 1, 0);

    for (int i = 0; i < f->field_count; i++) {
        JsNode *m = f->fields[i];
        if (!m) continue;

        JsString *key = m->str;
        if ((m->flags & 16) && m->a) {
            JsValue kv = js_eval_value(rt, m->a, f->env);
            if (rt->has_exception) return;
            key = js_to_property_key(rt, kv).u.s;
        }
        if (!key) continue;

        JsValue v = js_undefined();
        if (m->b) {
            v = js_eval_value(rt, m->b, fe);
            if (rt->has_exception) return;
        }
        js_obj_define(rt, obj, key, v,
                      JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                          JS_PROP_CONFIGURABLE);
    }
}

/* ============================================================
 * 调用
 * ============================================================ */

JsValue js_call(JsRuntime *rt, JsValue fn, JsValue thisv,
                int argc, JsValue *argv) {
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Value is not a function");
        return js_undefined();
    }

    JsObject *fo = fn.u.o;
    JsFunction *f = fo->fn;
    if (!f) {
        js_throw_type(rt, "Function object is missing its code");
        return js_undefined();
    }

    if (f->is_class_ctor && !f->native && !g_constructing) {
        js_throw_type(rt, "Class constructor cannot be invoked without 'new'");
        return js_undefined();
    }

    if (rt->call_depth >= JS_MAX_CALL_DEPTH) {
        js_throw_range(rt, "Maximum call stack size exceeded");
        return js_undefined();
    }

    if (f->native) {
        JsObject *saved_fn = rt->current_fn;
        rt->current_fn = fo;
        rt->call_depth++;
        JsValue r = f->native(rt, thisv, argc, argv, g_constructing);
        rt->call_depth--;
        rt->current_fn = saved_fn;
        return r;
    }

    /* 非严格模式下 undefined/null 的 this 变成全局对象 */
    if (!f->is_arrow && !f->strict &&
        (thisv.type == JS_UNDEF || thisv.type == JS_NULL)) {
        thisv = js_object_val(rt->global);
    }

    JsEnv *env = js_env_new(rt, f->env, 1);
    if (!env) return js_undefined();

    if (!f->is_arrow) {
        js_env_declare(rt, env, rt->str_this_bind, thisv, 1, 1, 0);
    }

    if (!f->is_arrow) {
        JsObject *args = js_array_new(rt, rt->array_proto,
                                      (uint32_t)(argc > 0 ? argc : 1));
        for (int i = 0; i < argc; i++) js_array_push(rt, args, argv[i]);
        js_env_declare(rt, env, rt->str_args_bind, js_object_val(args),
                       1, 1, 0);
    }

    if (f->parent_ctor) {
        js_env_declare(rt, env, rt->str_super_ctor,
                       js_object_val(f->parent_ctor), 1, 1, 0);
    }
    if (f->home) {
        js_env_declare(rt, env, rt->str_home_bind, js_object_val(f->home),
                       1, 1, 0);
    }

    /* 命名函数表达式自引用 */
    if (!f->is_arrow && f->name && f->name->len) {
        js_env_declare(rt, env, f->name, fn, 1, 1, 0);
    }

    /* 参数绑定 */
    int ai = 0;
    for (int i = 0; i < f->param_count; i++) {
        JsNode *p = f->params[i];
        if (p && (p->kind == N_PATTERN_REST || p->kind == N_SPREAD)) {
            JsObject *rest = js_array_new(rt, rt->array_proto, 4);
            while (ai < argc) js_array_push(rt, rest, argv[ai++]);
            bind_pattern(rt, p->a, js_object_val(rest), env, BIND_PARAM, 1);
            continue;
        }

        JsValue v = (ai < argc) ? argv[ai] : js_undefined();
        ai++;
        bind_pattern(rt, p, v, env, BIND_PARAM, 1);
        if (rt->has_exception) {
            rt->call_depth--;
            return js_undefined();
        }
    }

    JsValue result = js_undefined();

    rt->call_depth++;
    g_in_call++;

    if (f->is_expr_body) {
        JsResult r = js_eval_expr(rt, f->body, env);
        if (r.status == JS_RES_RETURN) result = r.value;
        else if (r.status == JS_RES_NORMAL) result = r.value;
    } else {
        JsResult r = js_exec_statement(rt, f->body, env);
        if (r.status == JS_RES_RETURN) result = r.value;
        if (r.status == JS_RES_THROW && !rt->has_exception) {
            js_throw(rt, r.value);
        }
    }

    g_in_call--;
    rt->call_depth--;
    return result;
}

JsValue js_construct(JsRuntime *rt, JsValue fn, int argc, JsValue *argv) {
    if (!js_is_callable(fn)) {
        js_throw_type(rt, "Value is not a constructor");
        return js_undefined();
    }

    JsObject *fo = fn.u.o;
    JsFunction *f = fo->fn;
    if (f->is_arrow) {
        js_throw_type(rt, "Arrow function is not a constructor");
        return js_undefined();
    }

    JsValue proto = js_obj_get(rt, fo, rt->str_prototype);
    JsObject *p = (proto.type == JS_OBJ && proto.u.o) ? proto.u.o
                                                      : rt->object_proto;

    JsObject *obj = js_object_new(rt, p);
    if (!obj) return js_undefined();

    init_instance_fields(rt, fo, obj);

    int saved = g_constructing;
    g_constructing = 1;
    JsValue r = js_call(rt, fn, js_object_val(obj), argc, argv);
    g_constructing = saved;

    if (rt->has_exception) return js_undefined();
    if (r.type == JS_OBJ) return r;
    return js_object_val(obj);
}

/* ============================================================
 * 迭代工具
 * ============================================================ */

static int value_iterate(JsRuntime *rt, JsValue v, JsValue **out, int *count) {
    *out = 0;
    *count = 0;

    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY) {
        JsObject *a = v.u.o;
        int n = (int)a->length;
        JsValue *buf = (JsValue *)js_allocz(rt, (uint32_t)(n ? n : 1) *
                                                    (uint32_t)sizeof(JsValue));
        if (!buf) return 0;
        for (int i = 0; i < n; i++) buf[i] = js_array_get(rt, a, (uint32_t)i);
        *out = buf;
        *count = n;
        return 1;
    }

    if (v.type == JS_STR) {
        int n = (int)v.u.s->len;
        JsValue *buf = (JsValue *)js_allocz(rt, (uint32_t)(n ? n : 1) *
                                                    (uint32_t)sizeof(JsValue));
        if (!buf) return 0;
        for (int i = 0; i < n; i++) {
            buf[i] = js_string_val(
                js_string_from_utf16(rt, v.u.s->data + i, 1));
        }
        *out = buf;
        *count = n;
        return 1;
    }

    if (v.type == JS_OBJ) {
        JsValue lenv = js_obj_get(rt, v.u.o, rt->str_length);
        double d = js_to_number(lenv);
        if (d == d && d > 0 && d < 1000000) {
            int n = (int)d;
            JsValue *buf = (JsValue *)js_allocz(
                rt, (uint32_t)n * (uint32_t)sizeof(JsValue));
            if (!buf) return 0;
            for (int i = 0; i < n; i++) array_like_get(rt, v, (uint32_t)i, &buf[i]);
            *out = buf;
            *count = n;
            return 1;
        }
    }

    js_throw_type(rt, "Value is not iterable");
    return 0;
}

static int collect_for_in(JsRuntime *rt, JsValue v, JsString ***out, int *count) {
    *out = 0;
    *count = 0;

    if (v.type == JS_UNDEF || v.type == JS_NULL) return 1;
    if (v.type != JS_OBJ && v.type != JS_STR) return 1;

    int cap = 16;
    int n = 0;
    JsString **keys = (JsString **)js_allocz(
        rt, (uint32_t)cap * (uint32_t)sizeof(JsString *));
    if (!keys) return 0;

    if (v.type == JS_OBJ && v.u.o->kind == JS_OBJ_ARRAY) {
        JsObject *a = v.u.o;
        for (uint32_t i = 0; i < a->length; i++) {
            if (n >= cap) {
                int nc = cap * 2;
                JsString **nk = (JsString **)js_allocz(
                    rt, (uint32_t)nc * (uint32_t)sizeof(JsString *));
                if (!nk) return 0;
                for (int k = 0; k < n; k++) nk[k] = keys[k];
                keys = nk;
                cap = nc;
            }
            char buf[16];
            int p = 0;
            char tmp[12];
            int q = 0;
            uint32_t x = i;
            if (x == 0) tmp[q++] = '0';
            while (x > 0) { tmp[q++] = (char)('0' + (x % 10)); x /= 10; }
            while (q > 0) buf[p++] = tmp[--q];
            buf[p] = '\0';
            keys[n++] = js_string_new_ascii(rt, buf);
        }
    } else if (v.type == JS_STR) {
        for (uint32_t i = 0; i < v.u.s->len; i++) {
            if (n >= cap) {
                int nc = cap * 2;
                JsString **nk = (JsString **)js_allocz(
                    rt, (uint32_t)nc * (uint32_t)sizeof(JsString *));
                if (!nk) return 0;
                for (int k = 0; k < n; k++) nk[k] = keys[k];
                keys = nk;
                cap = nc;
            }
            char buf[16];
            int p = 0;
            char tmp[12];
            int q = 0;
            uint32_t x = i;
            if (x == 0) tmp[q++] = '0';
            while (x > 0) { tmp[q++] = (char)('0' + (x % 10)); x /= 10; }
            while (q > 0) buf[p++] = tmp[--q];
            buf[p] = '\0';
            keys[n++] = js_string_new_ascii(rt, buf);
        }
    }

    if (v.type == JS_OBJ) {
        JsObject *o = v.u.o;
        for (uint32_t i = 0; i < o->nprops; i++) {
            if (!o->props[i].enumerable) continue;
            int extra = 1;
            for (int k = 0; k < n; k++) {
                if (js_string_equal(keys[k], o->props[i].key)) {
                    extra = 0;
                    break;
                }
            }
            if (!extra) continue;
            if (n >= cap) {
                int nc = cap * 2;
                JsString **nk = (JsString **)js_allocz(
                    rt, (uint32_t)nc * (uint32_t)sizeof(JsString *));
                if (!nk) return 0;
                for (int k = 0; k < n; k++) nk[k] = keys[k];
                keys = nk;
                cap = nc;
            }
            keys[n++] = o->props[i].key;
        }
    }

    *out = keys;
    *count = n;
    return 1;
}

/* ============================================================
 * 左值
 * ============================================================ */

struct LRef {
    int kind;          /* 1 = 标识符, 2 = 成员 */
    JsEnv *env;
    JsObject *obj;
    JsString *key;
    JsValue base;
};

static int eval_lref(JsRuntime *rt, JsNode *n, JsEnv *env, struct LRef *ref) {
    if (!n) return 0;

    if (n->kind == N_IDENT) {
        ref->kind = 1;
        ref->env = env;
        ref->key = n->str;
        return 1;
    }

    if (n->kind == N_MEMBER) {
        JsValue base;
        if (n->a) {
            JsValue bv = js_eval_value(rt, n->a, env);
            if (rt->has_exception) return 0;
            base = bv;
        } else {
            base = js_global_get(rt);
        }

        if (n->a) {
            if (base.type == JS_UNDEF || base.type == JS_NULL) {
                js_throw_type(rt, "Cannot read property of null or undefined");
                return 0;
            }
            if (base.type != JS_OBJ) {
                base = js_object_val(js_to_object(rt, base));
                if (rt->has_exception) return 0;
            }
        }

        JsString *key = 0;
        if (n->flags & 1) {
            JsValue kv = js_eval_value(rt, n->b, env);
            if (rt->has_exception) return 0;
            JsValue ks = js_to_property_key(rt, kv);
            key = ks.u.s;
        } else {
            key = n->b ? n->b->str : 0;
        }

        ref->kind = 2;
        ref->obj = base.u.o;
        ref->key = key;
        return 1;
    }

    js_throw_syntax(rt, "Invalid assignment target");
    return 0;
}

static JsValue lref_get(JsRuntime *rt, struct LRef *ref) {
    if (ref->kind == 1) {
        JsValue v;
        int rc = js_env_get(rt, ref->env, ref->key, &v);
        if (rc > 0) return v;
        if (rc < 0) return js_undefined();
        js_throw_reference(rt, "Identifier is not defined");
        return js_undefined();
    }
    return js_obj_get(rt, ref->obj, ref->key);
}

static int lref_set(JsRuntime *rt, struct LRef *ref, JsValue v) {
    if (ref->kind == 1) {
        return js_env_set(rt, ref->env, ref->key, v, rt->strict);
    }
    return js_obj_set(rt, ref->obj, ref->key, v);
}

/* ============================================================
 * 表达式求值
 * ============================================================ */

static JsValue eval_call(JsRuntime *rt, JsNode *n, JsEnv *env) {
    JsValue thisv = js_undefined();
    JsValue fn = js_undefined();

    JsNode *callee = n->a;

    if (callee && callee->kind == N_SUPER) {
        JsValue sc;
        if (js_env_get(rt, env, rt->str_super_ctor, &sc) <= 0 ||
            sc.type != JS_OBJ) {
            js_throw_reference(rt, "super() is only valid in derived classes");
            return js_undefined();
        }
        JsValue this_bind;
        if (js_env_get(rt, env, rt->str_this_bind, &this_bind) <= 0) {
            this_bind = js_object_val(rt->global);
        }

        JsValue *argv = 0;
        int argc = 0;
        if (n->list_len > 0) {
            argv = (JsValue *)js_allocz(rt, (uint32_t)n->list_len *
                                                (uint32_t)sizeof(JsValue));
            if (!argv) return js_undefined();
            for (int i = 0; i < n->list_len; i++) {
                JsNode *an = n->list[i];
                if (an && an->kind == N_SPREAD) {
                    JsValue spread = js_eval_value(rt, an->a, env);
                    if (rt->has_exception) return js_undefined();
                    JsValue *items = 0;
                    int ic = 0;
                    if (!value_iterate(rt, spread, &items, &ic)) return js_undefined();
                    JsValue *na = (JsValue *)js_allocz(
                        rt, (uint32_t)(argc + ic) * (uint32_t)sizeof(JsValue));
                    for (int k = 0; k < argc; k++) na[k] = argv[k];
                    for (int k = 0; k < ic; k++) na[argc + k] = items[k];
                    argv = na;
                    argc += ic;
                } else {
                    argv[argc++] = js_eval_value(rt, an, env);
                    if (rt->has_exception) return js_undefined();
                }
            }
        }

        js_call(rt, sc, this_bind, argc, argv);
        if (rt->has_exception) return js_undefined();
        return this_bind;
    }

    if (callee && callee->kind == N_MEMBER) {
        JsValue base;
        if (callee->a && callee->a->kind == N_SUPER) {
            JsValue home;
            if (js_env_get(rt, env, rt->str_home_bind, &home) <= 0 ||
                home.type != JS_OBJ) {
                js_throw_reference(rt, "super is only valid in methods");
                return js_undefined();
            }
            JsObject *homeo = home.u.o;
            JsObject *proto = homeo->proto;
            JsValue this_bind;
            if (js_env_get(rt, env, rt->str_this_bind, &this_bind) <= 0) {
                this_bind = js_object_val(rt->global);
            }
            JsString *key = 0;
            if (callee->flags & 1) {
                JsValue kv = js_eval_value(rt, callee->b, env);
                if (rt->has_exception) return js_undefined();
                key = js_to_property_key(rt, kv).u.s;
            } else {
                key = callee->b ? callee->b->str : 0;
            }
            if (!proto) {
                js_throw_type(rt, "super has no prototype");
                return js_undefined();
            }
            fn = js_obj_get(rt, proto, key);
            thisv = this_bind;
        } else {
            base = callee->a ? js_eval_value(rt, callee->a, env) : js_global_get(rt);
            if (rt->has_exception) return js_undefined();
            if (base.type == JS_UNDEF || base.type == JS_NULL) {
                js_throw_type(rt, "Cannot read property of null or undefined");
                return js_undefined();
            }
            JsObject *obj = base.u.o;
            if (base.type != JS_OBJ) {
                obj = js_to_object(rt, base);
                if (!obj) return js_undefined();
            }
            JsString *key = 0;
            if (callee->flags & 1) {
                JsValue kv = js_eval_value(rt, callee->b, env);
                if (rt->has_exception) return js_undefined();
                key = js_to_property_key(rt, kv).u.s;
            } else {
                key = callee->b ? callee->b->str : 0;
            }
            fn = js_obj_get(rt, obj, key);
            thisv = base;
        }
    } else {
        fn = callee ? js_eval_value(rt, callee, env) : js_undefined();
        if (rt->has_exception) return js_undefined();
    }

    JsValue *argv = 0;
    int argc = 0;
    int cap = n->list_len > 0 ? n->list_len : 1;
    int dynamic = 0;

    argv = (JsValue *)js_allocz(rt, (uint32_t)cap * (uint32_t)sizeof(JsValue));
    if (!argv) return js_undefined();

    for (int i = 0; i < n->list_len; i++) {
        JsNode *an = n->list[i];
        if (an && an->kind == N_SPREAD) {
            JsValue spread = js_eval_value(rt, an->a, env);
            if (rt->has_exception) return js_undefined();
            JsValue *items = 0;
            int ic = 0;
            if (!value_iterate(rt, spread, &items, &ic)) return js_undefined();

            if (argc + ic > cap) {
                int nc = cap * 2;
                while (nc < argc + ic) nc *= 2;
                JsValue *na = (JsValue *)js_allocz(
                    rt, (uint32_t)nc * (uint32_t)sizeof(JsValue));
                if (!na) return js_undefined();
                for (int k = 0; k < argc; k++) na[k] = argv[k];
                argv = na;
                cap = nc;
            }
            for (int k = 0; k < ic; k++) argv[argc++] = items[k];
            dynamic = 1;
        } else {
            if (argc >= cap) {
                int nc = cap * 2;
                JsValue *na = (JsValue *)js_allocz(
                    rt, (uint32_t)nc * (uint32_t)sizeof(JsValue));
                if (!na) return js_undefined();
                for (int k = 0; k < argc; k++) na[k] = argv[k];
                argv = na;
                cap = nc;
            }
            argv[argc++] = js_eval_value(rt, an, env);
            if (rt->has_exception) return js_undefined();
        }
    }
    (void)dynamic;

    JsValue r = js_call(rt, fn, thisv, argc, argv);
    return r;
}

JsResult js_eval_expr(JsRuntime *rt, JsNode *n, JsEnv *env) {
    if (!n) return res_value(js_undefined());

    switch (n->kind) {
    case N_NUM:
        return res_value(js_number(n->num));

    case N_STR:
        return res_value(js_string_val(n->str ? n->str : rt->str_empty));

    case N_BOOL:
        return res_value(js_bool(n->op));

    case N_NULL:
        return res_value(js_null());

    case N_REGEX: {
        JsObject *re = js_regex_new(rt, n->str, n->op);
        if (!re) return res_throw(rt);
        return res_value(js_object_val(re));
    }

    case N_IDENT: {
        JsValue v;
        int rc = js_env_get(rt, env, n->str, &v);
        if (rc > 0) return res_value(v);
        if (rc == 0) {
            js_throw_reference(rt, "Identifier is not defined");
            return res_throw(rt);
        }
        return res_throw(rt);
    }

    case N_THIS: {
        JsValue v;
        if (js_env_get(rt, env, rt->str_this_bind, &v) > 0) {
            return res_value(v);
        }
        return res_value(js_object_val(rt->global));
    }

    case N_SUPER:
        return res_value(js_undefined());

    case N_ARRAY: {
        JsObject *arr = js_array_new(rt, rt->array_proto,
                                     (uint32_t)(n->list_len > 0 ? n->list_len : 1));
        if (!arr) return res_throw(rt);

        for (int i = 0; i < n->list_len; i++) {
            JsNode *it = n->list[i];
            if (!it) {
                js_array_push(rt, arr, js_undefined());
                continue;
            }
            if (it->kind == N_SPREAD) {
                JsValue v = js_eval_value(rt, it->a, env);
                if (rt->has_exception) return res_throw(rt);
                JsValue *items = 0;
                int ic = 0;
                if (!value_iterate(rt, v, &items, &ic)) return res_throw(rt);
                for (int k = 0; k < ic; k++) js_array_push(rt, arr, items[k]);
            } else {
                JsValue v = js_eval_value(rt, it, env);
                if (rt->has_exception) return res_throw(rt);
                js_array_push(rt, arr, v);
            }
        }
        return res_value(js_object_val(arr));
    }

    case N_OBJECT: {
        JsObject *obj = js_object_new(rt, rt->object_proto);
        if (!obj) return res_throw(rt);

        for (int i = 0; i < n->list_len; i++) {
            JsNode *it = n->list[i];
            if (!it) continue;

            if (it->kind == N_SPREAD) {
                JsValue v = js_eval_value(rt, it->a, env);
                if (rt->has_exception) return res_throw(rt);
                if (v.type == JS_OBJ) {
                    JsObject *src = v.u.o;
                    for (uint32_t k = 0; k < src->nprops; k++) {
                        if (!src->props[k].enumerable) continue;
                        js_obj_define(rt, obj, src->props[k].key,
                                      js_obj_get(rt, src, src->props[k].key),
                                      JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                                          JS_PROP_CONFIGURABLE);
                    }
                }
                continue;
            }

            if (it->kind != N_PROP) continue;

            JsString *key = it->str;
            if (it->flags & 1) {
                JsValue kv = js_eval_value(rt, it->a, env);
                if (rt->has_exception) return res_throw(rt);
                key = js_to_property_key(rt, kv).u.s;
            }
            if (!key) continue;

            if (it->op == 1 || it->op == 2) {
                JsValue fv = make_function(rt, it->b, env);
                JsProp *ex = js_obj_find_own(obj, key);
                JsValue getter = (it->op == 1) ? fv
                                               : (ex && ex->accessor
                                                      ? ex->getter
                                                      : js_undefined());
                JsValue setter = (it->op == 2) ? fv
                                               : (ex && ex->accessor
                                                      ? ex->setter
                                                      : js_undefined());
                js_obj_define_accessor(rt, obj, key, getter, setter,
                                       JS_PROP_ENUMERABLE |
                                           JS_PROP_CONFIGURABLE);
            } else {
                JsValue v = js_eval_value(rt, it->b, env);
                if (rt->has_exception) return res_throw(rt);
                js_obj_define(rt, obj, key, v,
                              JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                                  JS_PROP_CONFIGURABLE);
            }
        }
        return res_value(js_object_val(obj));
    }

    case N_FUNCTION:
        return res_value(make_function(rt, n, env));

    case N_CLASS: {
        JsObject *c = eval_class(rt, n, env);
        if (!c) return res_throw(rt);
        return res_value(js_object_val(c));
    }

    case N_UNARY: {
        if (n->op == TK_TYPEOF && n->a && n->a->kind == N_IDENT) {
            JsValue v;
            if (js_env_get(rt, env, n->a->str, &v) <= 0) {
                if (rt->has_exception) js_take_exception(rt);
                return res_value(
                    js_string_val(js_string_new_ascii(rt, "undefined")));
            }
            return res_value(js_op_unary(rt, n->op, v));
        }

        if (n->op == TK_DELETE) {
            if (n->a && n->a->kind == N_MEMBER) {
                struct LRef ref;
                if (!eval_lref(rt, n->a, env, &ref)) return res_throw(rt);
                int ok = js_obj_delete(rt, ref.obj, ref.key);
                return res_value(js_bool(ok));
            }
            if (n->a && n->a->kind == N_IDENT) {
                return res_value(js_bool(0));
            }
            js_eval_value(rt, n->a, env);
            return res_value(js_bool(1));
        }

        JsValue v = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        return res_value(js_op_unary(rt, n->op, v));
    }

    case N_UPDATE: {
        struct LRef ref;
        if (!eval_lref(rt, n->a, env, &ref)) return res_throw(rt);
        JsValue old = lref_get(rt, &ref);
        if (rt->has_exception) return res_throw(rt);
        double d = js_to_number(old);
        double nd = (n->op == TK_INC) ? d + 1.0 : d - 1.0;
        JsValue nv = js_number(nd);
        if (!lref_set(rt, &ref, nv)) {
            if (!rt->has_exception) js_throw_type(rt, "Assignment failed");
            return res_throw(rt);
        }
        return res_value((n->flags & 1) ? nv : old);
    }

    case N_BINARY: {
        JsValue a = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        JsValue b = js_eval_value(rt, n->b, env);
        if (rt->has_exception) return res_throw(rt);
        JsValue r = js_op_binary(rt, n->op, a, b);
        if (rt->has_exception) return res_throw(rt);
        return res_value(r);
    }

    case N_LOGICAL: {
        JsValue a = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);

        if (n->op == TK_ANDAND) {
            if (!js_to_boolean(a)) return res_value(a);
        } else if (n->op == TK_OROR) {
            if (js_to_boolean(a)) return res_value(a);
        } else {   /* ?? */
            if (a.type != JS_UNDEF && a.type != JS_NULL) return res_value(a);
        }

        JsValue b = js_eval_value(rt, n->b, env);
        if (rt->has_exception) return res_throw(rt);
        return res_value(b);
    }

    case N_ASSIGN: {
        if (n->a && (n->a->kind == N_ARRAY || n->a->kind == N_OBJECT ||
                     n->a->kind == N_PATTERN_ARRAY ||
                     n->a->kind == N_PATTERN_OBJECT)) {
            JsValue v = js_eval_value(rt, n->b, env);
            if (rt->has_exception) return res_throw(rt);
            if (n->op != 0) {
                js_throw_syntax(rt, "Invalid compound destructuring");
                return res_throw(rt);
            }
            if (!bind_pattern(rt, n->a, v, env, BIND_ASSIGN, 1)) {
                return res_throw(rt);
            }
            return res_value(v);
        }

        struct LRef ref;
        if (!eval_lref(rt, n->a, env, &ref)) return res_throw(rt);

        if (n->op == 0) {
            JsValue v = js_eval_value(rt, n->b, env);
            if (rt->has_exception) return res_throw(rt);
            if (!lref_set(rt, &ref, v)) {
                if (!rt->has_exception) js_throw_type(rt, "Assignment failed");
                return res_throw(rt);
            }
            return res_value(v);
        }

        JsValue old = lref_get(rt, &ref);
        if (rt->has_exception) return res_throw(rt);
        JsValue rhs = js_eval_value(rt, n->b, env);
        if (rt->has_exception) return res_throw(rt);
        JsValue v = js_op_binary(rt, n->op, old, rhs);
        if (rt->has_exception) return res_throw(rt);
        if (!lref_set(rt, &ref, v)) {
            if (!rt->has_exception) js_throw_type(rt, "Assignment failed");
            return res_throw(rt);
        }
        return res_value(v);
    }

    case N_COND: {
        JsValue t = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        return js_eval_expr(rt, js_to_boolean(t) ? n->b : n->c, env);
    }

    case N_SEQ: {
        JsValue last = js_undefined();
        for (int i = 0; i < n->list_len; i++) {
            last = js_eval_value(rt, n->list[i], env);
            if (rt->has_exception) return res_throw(rt);
        }
        return res_value(last);
    }

    case N_MEMBER: {
        if (n->a && n->a->kind == N_SUPER) {
            JsValue home;
            if (js_env_get(rt, env, rt->str_home_bind, &home) <= 0 ||
                home.type != JS_OBJ) {
                js_throw_reference(rt, "super is only valid in methods");
                return res_throw(rt);
            }
            JsString *key = 0;
            if (n->flags & 1) {
                JsValue kv = js_eval_value(rt, n->b, env);
                if (rt->has_exception) return res_throw(rt);
                key = js_to_property_key(rt, kv).u.s;
            } else {
                key = n->b ? n->b->str : 0;
            }
            JsObject *proto = home.u.o->proto;
            if (!proto) return res_value(js_undefined());
            return res_value(js_obj_get(rt, proto, key));
        }

        JsValue base = n->a ? js_eval_value(rt, n->a, env) : js_global_get(rt);
        if (rt->has_exception) return res_throw(rt);

        if (base.type == JS_UNDEF || base.type == JS_NULL) {
            js_throw_type(rt, "Cannot read property of null or undefined");
            return res_throw(rt);
        }

        JsString *key = 0;
        if (n->flags & 1) {
            JsValue kv = js_eval_value(rt, n->b, env);
            if (rt->has_exception) return res_throw(rt);
            key = js_to_property_key(rt, kv).u.s;
        } else {
            key = n->b ? n->b->str : 0;
        }
        if (!key) {
            js_throw_type(rt, "Invalid property key");
            return res_throw(rt);
        }

        if (base.type != JS_OBJ) {
            JsObject *o = js_to_object(rt, base);
            if (!o) return res_throw(rt);
            return res_value(js_obj_get(rt, o, key));
        }
        return res_value(js_obj_get(rt, base.u.o, key));
    }

    case N_CALL: {
        JsValue r = eval_call(rt, n, env);
        if (rt->has_exception) return res_throw(rt);
        return res_value(r);
    }

    case N_NEW: {
        JsValue fn = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);

        JsValue *argv = 0;
        int argc = 0;
        int cap = n->list_len > 0 ? n->list_len : 1;
        argv = (JsValue *)js_allocz(rt, (uint32_t)cap * (uint32_t)sizeof(JsValue));
        if (!argv) return res_throw(rt);

        for (int i = 0; i < n->list_len; i++) {
            JsNode *an = n->list[i];
            if (an && an->kind == N_SPREAD) {
                JsValue v = js_eval_value(rt, an->a, env);
                if (rt->has_exception) return res_throw(rt);
                JsValue *items = 0;
                int ic = 0;
                if (!value_iterate(rt, v, &items, &ic)) return res_throw(rt);
                for (int k = 0; k < ic; k++) {
                    if (argc >= cap) {
                        int nc = cap * 2;
                        JsValue *na = (JsValue *)js_allocz(
                            rt, (uint32_t)nc * (uint32_t)sizeof(JsValue));
                        if (!na) return res_throw(rt);
                        for (int q = 0; q < argc; q++) na[q] = argv[q];
                        argv = na;
                        cap = nc;
                    }
                    argv[argc++] = items[k];
                }
            } else {
                argv[argc++] = js_eval_value(rt, an, env);
                if (rt->has_exception) return res_throw(rt);
            }
        }

        JsValue r = js_construct(rt, fn, argc, argv);
        if (rt->has_exception) return res_throw(rt);
        return res_value(r);
    }

    case N_TEMPLATE: {
        JsString *acc = rt->str_empty;
        for (int i = 0; i < n->list_len; i++) {
            JsNode *part = n->list[i];
            if (!part) continue;
            if (part->kind == N_STR) {
                acc = js_string_concat(rt, acc, part->str);
            } else {
                JsValue v = js_eval_value(rt, part, env);
                if (rt->has_exception) return res_throw(rt);
                JsString *s = js_to_string(rt, v);
                if (rt->has_exception) return res_throw(rt);
                acc = js_string_concat(rt, acc, s);
            }
        }
        return res_value(js_string_val(acc));
    }

    case N_TAGGED_TEMPLATE: {
        JsNode *tpl = n->b;
        JsObject *arr = js_array_new(rt, rt->array_proto, 8);
        if (!arr) return res_throw(rt);

        for (int i = 0; i < tpl->list_len; i += 2) {
            JsNode *part = tpl->list[i];
            js_array_push(rt, arr,
                          js_string_val(part ? part->str : rt->str_empty));
        }
        js_obj_define(rt, arr, js_string_new_ascii(rt, "raw"),
                      js_object_val(arr), 0);

        JsValue *argv = (JsValue *)js_allocz(
            rt, (uint32_t)(1 + tpl->list_len / 2) * (uint32_t)sizeof(JsValue));
        if (!argv) return res_throw(rt);

        int argc = 0;
        argv[argc++] = js_object_val(arr);
        for (int i = 1; i < tpl->list_len; i += 2) {
            JsValue v = js_eval_value(rt, tpl->list[i], env);
            if (rt->has_exception) return res_throw(rt);
            argv[argc++] = v;
        }

        JsValue fn = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        JsValue r = js_call(rt, fn, js_undefined(), argc, argv);
        if (rt->has_exception) return res_throw(rt);
        return res_value(r);
    }

    default:
        break;
    }

    js_throw_syntax(rt, "Unsupported expression");
    return res_throw(rt);
}

JsValue js_eval_value(JsRuntime *rt, JsNode *n, JsEnv *env) {
    JsResult r = js_eval_expr(rt, n, env);
    if (r.status == JS_RES_THROW) return js_undefined();
    return r.value;
}

/* ============================================================
 * 语句
 * ============================================================ */

static JsResult exec_block(JsRuntime *rt, JsNode *block, JsEnv *parent) {
    JsEnv *env = js_env_new(rt, parent, 0);
    if (!env) return res_value(js_undefined());

    predeclare_block(rt, block, env);

    JsValue last = js_undefined();
    for (int i = 0; i < block->list_len; i++) {
        JsResult r = js_exec_statement(rt, block->list[i], env);
        if (r.status != JS_RES_NORMAL) return r;
        last = r.value;
    }
    return res_value(last);
}

static JsResult exec_loop_body(JsRuntime *rt, JsNode *body, JsEnv *env,
                               JsString *label, int *stop) {
    JsResult r = js_exec_statement(rt, body, env);

    if (r.status == JS_RES_BREAK) {
        if (!r.label || (label && js_string_equal(r.label, label))) {
            *stop = 1;
            return res_value(js_undefined());
        }
        return r;
    }
    if (r.status == JS_RES_CONTINUE) {
        if (!r.label || (label && js_string_equal(r.label, label))) {
            return res_value(js_undefined());
        }
        return r;
    }
    return r;
}

static JsResult exec_loop(JsRuntime *rt, JsNode *n, JsEnv *env,
                          JsString *label) {
    int stop = 0;

    if (n->kind == N_WHILE) {
        while (!stop) {
            JsValue t = js_eval_value(rt, n->a, env);
            if (rt->has_exception) return res_throw(rt);
            if (!js_to_boolean(t)) break;

            JsResult r = exec_loop_body(rt, n->b, env, label, &stop);
            if (r.status != JS_RES_NORMAL) return r;
        }
        return res_value(js_undefined());
    }

    if (n->kind == N_DO_WHILE) {
        while (!stop) {
            JsResult r = exec_loop_body(rt, n->a, env, label, &stop);
            if (r.status != JS_RES_NORMAL) return r;
            if (stop) break;

            JsValue t = js_eval_value(rt, n->b, env);
            if (rt->has_exception) return res_throw(rt);
            if (!js_to_boolean(t)) break;
        }
        return res_value(js_undefined());
    }

    if (n->kind == N_FOR) {
        JsEnv *loop_env = env;
        if (n->a && n->a->kind == N_VAR && n->a->op != TK_VAR) {
            loop_env = js_env_new(rt, env, 0);
            predeclare_block(rt, n->a, loop_env);
        }

        if (n->a) {
            JsResult r = js_exec_statement(rt, n->a, loop_env);
            if (r.status != JS_RES_NORMAL) return r;
        }

        while (!stop) {
            if (n->b) {
                JsValue t = js_eval_value(rt, n->b, loop_env);
                if (rt->has_exception) return res_throw(rt);
                if (!js_to_boolean(t)) break;
            }

            JsResult r = exec_loop_body(rt, n->d, loop_env, label, &stop);
            if (r.status != JS_RES_NORMAL) return r;
            if (stop) break;

            if (n->c) {
                js_eval_value(rt, n->c, loop_env);
                if (rt->has_exception) return res_throw(rt);
            }
        }
        return res_value(js_undefined());
    }

    if (n->kind == N_FOR_IN) {
        JsValue right = js_eval_value(rt, n->b, env);
        if (rt->has_exception) return res_throw(rt);

        if (n->flags & 1) {
            /* for-of */
            JsValue *items = 0;
            int count = 0;
            if (!value_iterate(rt, right, &items, &count)) return res_throw(rt);

            for (int i = 0; i < count && !stop; i++) {
                JsEnv *iter_env = env;
                if (n->a && n->a->kind == N_VAR && n->a->op != TK_VAR) {
                    iter_env = js_env_new(rt, env, 0);
                    predeclare_block(rt, n->a, iter_env);
                }

                if (n->a) {
                    if (n->a->kind == N_VAR) {
                        JsNode *d = n->a->list_len > 0 ? n->a->list[0] : 0;
                        if (d && d->kind == N_DECL) {
                            int mode = (n->a->op == TK_VAR) ? BIND_VAR
                                                            : (n->a->op == TK_CONST
                                                                   ? BIND_CONST
                                                                   : BIND_LET);
                            if (!bind_pattern(rt, d->a, items[i], iter_env,
                                              mode, n->a->op != TK_CONST)) {
                                return res_throw(rt);
                            }
                        }
                    } else {
                        struct LRef ref;
                        if (!eval_lref(rt, n->a, iter_env, &ref)) {
                            return res_throw(rt);
                        }
                        if (!lref_set(rt, &ref, items[i])) {
                            return res_throw(rt);
                        }
                    }
                }

                JsResult r = exec_loop_body(rt, n->d, iter_env, label, &stop);
                if (r.status != JS_RES_NORMAL) return r;
            }
            return res_value(js_undefined());
        }

        JsString **keys = 0;
        int count = 0;
        if (!collect_for_in(rt, right, &keys, &count)) return res_throw(rt);

        for (int i = 0; i < count && !stop; i++) {
            JsEnv *iter_env = env;
            if (n->a && n->a->kind == N_VAR && n->a->op != TK_VAR) {
                iter_env = js_env_new(rt, env, 0);
                predeclare_block(rt, n->a, iter_env);
            }

            if (n->a) {
                if (n->a->kind == N_VAR) {
                    JsNode *d = n->a->list_len > 0 ? n->a->list[0] : 0;
                    if (d && d->kind == N_DECL) {
                        int mode = (n->a->op == TK_VAR) ? BIND_VAR
                                                        : (n->a->op == TK_CONST
                                                               ? BIND_CONST
                                                               : BIND_LET);
                        if (!bind_pattern(rt, d->a,
                                          js_string_val(keys[i]), iter_env,
                                          mode, n->a->op != TK_CONST)) {
                            return res_throw(rt);
                        }
                    }
                } else {
                    struct LRef ref;
                    if (!eval_lref(rt, n->a, iter_env, &ref)) {
                        return res_throw(rt);
                    }
                    if (!lref_set(rt, &ref, js_string_val(keys[i]))) {
                        return res_throw(rt);
                    }
                }
            }

            JsResult r = exec_loop_body(rt, n->d, iter_env, label, &stop);
            if (r.status != JS_RES_NORMAL) return r;
        }
        return res_value(js_undefined());
    }

    return res_value(js_undefined());
}

static JsResult exec_switch(JsRuntime *rt, JsNode *n, JsEnv *env,
                            JsString *label) {
    JsValue disc = js_eval_value(rt, n->a, env);
    if (rt->has_exception) return res_throw(rt);

    int start = -1;
    int def = -1;

    for (int i = 0; i < n->list_len; i++) {
        JsNode *c = n->list[i];
        if (!c || c->kind != N_CASE) continue;
        if (c->flags & 1) {
            def = i;
            continue;
        }
        JsValue t = js_eval_value(rt, c->a, env);
        if (rt->has_exception) return res_throw(rt);
        if (js_strict_equal(disc, t)) {
            start = i;
            break;
        }
    }

    if (start < 0) start = def;
    if (start < 0) return res_value(js_undefined());

    for (int i = start; i < n->list_len; i++) {
        JsNode *c = n->list[i];
        if (!c || c->kind != N_CASE) continue;

        for (int k = 0; k < c->list_len; k++) {
            JsResult r = js_exec_statement(rt, c->list[k], env);
            if (r.status == JS_RES_BREAK) {
                if (!r.label || (label && js_string_equal(r.label, label))) {
                    return res_value(js_undefined());
                }
                return r;
            }
            if (r.status != JS_RES_NORMAL) return r;
        }
    }

    return res_value(js_undefined());
}

static JsResult exec_try(JsRuntime *rt, JsNode *n, JsEnv *env) {
    JsResult r = n->a ? js_exec_statement(rt, n->a, env)
                      : res_value(js_undefined());

    if (r.status == JS_RES_THROW) {
        JsValue exc = rt->has_exception ? js_take_exception(rt) : r.value;

        if (n->c) {
            JsEnv *catch_env = js_env_new(rt, env, 0);
            if (n->b && catch_env) {
                bind_pattern(rt, n->b, exc, catch_env, BIND_LET, 1);
            }
            JsResult cr = js_exec_statement(rt, n->c, catch_env ? catch_env : env);
            if (cr.status == JS_RES_THROW) {
                if (!rt->has_exception) js_throw(rt, cr.value);
                r = cr;
            } else if (cr.status != JS_RES_NORMAL) {
                r = cr;
            } else {
                r = res_value(js_undefined());
            }
        } else {
            js_throw(rt, exc);
            r = res_throw(rt);
        }
    }

    if (n->d) {
        JsResult fr = js_exec_statement(rt, n->d, env);
        if (fr.status != JS_RES_NORMAL) return fr;
    }

    return r;
}

JsResult js_exec_statement(JsRuntime *rt, JsNode *n, JsEnv *env) {
    if (!n) return res_value(js_undefined());

    switch (n->kind) {
    case N_PROGRAM: {
        predeclare_block(rt, n, env);
        JsValue last = js_undefined();
        for (int i = 0; i < n->list_len; i++) {
            JsResult r = js_exec_statement(rt, n->list[i], env);
            if (r.status != JS_RES_NORMAL) return r;
            last = r.value;
        }
        return res_value(last);
    }

    case N_BLOCK:
        return exec_block(rt, n, env);

    case N_EMPTY:
        return res_value(js_undefined());

    case N_EXPR_STMT:
        return js_eval_expr(rt, n->a, env);

    case N_VAR: {
        for (int i = 0; i < n->list_len; i++) {
            JsNode *d = n->list[i];
            if (!d || d->kind != N_DECL) continue;

            JsValue v = js_undefined();
            if (d->b) {
                v = js_eval_value(rt, d->b, env);
                if (rt->has_exception) return res_throw(rt);
            }

            int mode;
            if (n->op == TK_VAR) mode = BIND_VAR;
            else if (n->op == TK_CONST) mode = BIND_CONST;
            else mode = BIND_LET;

            if (!bind_pattern(rt, d->a, v, env, mode, n->op != TK_CONST)) {
                return res_throw(rt);
            }
        }
        return res_value(js_undefined());
    }

    case N_FUNCTION_DECL:
        /* 已由 predeclare 建立 */
        return res_value(js_undefined());

    case N_CLASS_DECL: {
        JsObject *c = eval_class(rt, n->a, env);
        if (!c) return res_throw(rt);
        if (n->str) {
            js_env_declare(rt, env, n->str, js_object_val(c), 1, 1, 0);
        }
        return res_value(js_undefined());
    }

    case N_IF: {
        JsValue t = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        if (js_to_boolean(t)) return js_exec_statement(rt, n->b, env);
        return n->c ? js_exec_statement(rt, n->c, env)
                    : res_value(js_undefined());
    }

    case N_WHILE:
    case N_DO_WHILE:
    case N_FOR:
    case N_FOR_IN:
        return exec_loop(rt, n, env, 0);

    case N_RETURN: {
        JsValue v = js_undefined();
        if (n->a) {
            v = js_eval_value(rt, n->a, env);
            if (rt->has_exception) return res_throw(rt);
        }
        JsResult r;
        r.status = JS_RES_RETURN;
        r.value = v;
        r.label = 0;
        return r;
    }

    case N_BREAK:
        return res_status(JS_RES_BREAK, n->str);

    case N_CONTINUE:
        return res_status(JS_RES_CONTINUE, n->str);

    case N_THROW: {
        JsValue v = js_eval_value(rt, n->a, env);
        if (rt->has_exception) return res_throw(rt);
        js_throw(rt, v);
        return res_throw(rt);
    }

    case N_TRY:
        return exec_try(rt, n, env);

    case N_SWITCH:
        return exec_switch(rt, n, env, 0);

    case N_LABEL: {
        JsNode *child = n->a;
        if (!child) return res_value(js_undefined());

        if (child->kind == N_WHILE || child->kind == N_DO_WHILE ||
            child->kind == N_FOR || child->kind == N_FOR_IN) {
            return exec_loop(rt, child, env, n->str);
        }
        if (child->kind == N_SWITCH) {
            return exec_switch(rt, child, env, n->str);
        }

        JsResult r = js_exec_statement(rt, child, env);
        if (r.status == JS_RES_BREAK && r.label &&
            js_string_equal(r.label, n->str)) {
            return res_value(js_undefined());
        }
        return r;
    }

    case N_DEBUGGER:
        return res_value(js_undefined());

    default:
        return js_eval_expr(rt, n, env);
    }
}

/* ============================================================
 * 顶层入口
 * ============================================================ */

JsResult js_exec_program(JsRuntime *rt, JsNode *program) {
    return js_exec_statement(rt, program, rt->global_env);
}

/* 全局对象访问（供 N_MEMBER 默认基座使用）。 */
JsObject *js_get_global(JsRuntime *rt) {
    return rt->global;
}

JsValue js_global_get(JsRuntime *rt) {
    return js_object_val(rt->global);
}
