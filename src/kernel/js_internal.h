/* ============================================================
 * js_internal.h - JavaScript 引擎内部定义
 * ------------------------------------------------------------
 * 只给引擎自己的 .c 文件使用。为了能在宿主（Linux/Windows）上做
 * 单元测试，内存分配与日志通过宏切换；内核里走 kmalloc/printk。
 * ============================================================ */

#ifndef JS_INTERNAL_H
#define JS_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include "js.h"

#ifdef JS_HOST_TEST
#include <stdio.h>
#include <stdlib.h>
#define JS_MALLOC(s)   malloc(s)
#define JS_FREE(p)     free(p)
#define JS_LOG(s)      fputs((s), stdout)
#else
#include "mem.h"
#define JS_MALLOC(s)   kmalloc((uint32_t)(s))
#define JS_FREE(p)     kfree(p)
void js_kernel_log(const char *s);
#define JS_LOG(s)      js_kernel_log(s)
#endif

/* ============================================================
 * 限制
 * ============================================================ */

#define JS_ARENA_CHUNK     (64u * 1024u)
#define JS_MAX_CALL_DEPTH  256
#define JS_MAX_ARGS        65535
#define JS_TRANSCRIPT_MAX  (1024u * 1024u)

/* ============================================================
 * 词法记号
 * ============================================================ */

enum {
    TK_EOF = 0,
    TK_IDENT,
    TK_NUMBER,
    TK_STRING,
    TK_TEMPLATE,
    TK_REGEX,
    TK_PUNCT,
    TK_KEYWORD,

    /* 标点（同时也是运行时运算符编号） */
    TK_LBRACE = 100,
    TK_RBRACE,
    TK_LPAREN,
    TK_RPAREN,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_SEMI,
    TK_COMMA,
    TK_DOT,
    TK_ELLIPSIS,
    TK_QUESTION,
    TK_COLON,
    TK_ARROW,
    TK_ASSIGN,
    TK_ADD_ASSIGN,
    TK_SUB_ASSIGN,
    TK_MUL_ASSIGN,
    TK_DIV_ASSIGN,
    TK_MOD_ASSIGN,
    TK_POW_ASSIGN,
    TK_SHL_ASSIGN,
    TK_SHR_ASSIGN,
    TK_USHR_ASSIGN,
    TK_AND_ASSIGN,
    TK_OR_ASSIGN,
    TK_XOR_ASSIGN,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_PERCENT,
    TK_INC,
    TK_DEC,
    TK_EQ,
    TK_NE,
    TK_SEQ,
    TK_SNE,
    TK_LT,
    TK_GT,
    TK_LE,
    TK_GE,
    TK_SHL,
    TK_SHR,
    TK_USHR,
    TK_AND,
    TK_OR,
    TK_XOR,
    TK_NOT,
    TK_TILDE,
    TK_ANDAND,
    TK_OROR,
    TK_NULLISH,
    TK_POW,

    /* 关键字 */
    TK_VAR = 200,
    TK_LET,
    TK_CONST,
    TK_FUNCTION,
    TK_RETURN,
    TK_IF,
    TK_ELSE,
    TK_WHILE,
    TK_DO,
    TK_FOR,
    TK_BREAK,
    TK_CONTINUE,
    TK_NEW,
    TK_DELETE,
    TK_TYPEOF,
    TK_INSTANCEOF,
    TK_IN,
    TK_THIS,
    TK_NULL,
    TK_TRUE,
    TK_FALSE,
    TK_VOID,
    TK_SWITCH,
    TK_CASE,
    TK_DEFAULT,
    TK_THROW,
    TK_TRY,
    TK_CATCH,
    TK_FINALLY,
    TK_CLASS,
    TK_EXTENDS,
    TK_SUPER,
    TK_STATIC,
    TK_GET,
    TK_SET,
    TK_OF,
    TK_DEBUGGER,
    TK_WITH
};

/* ============================================================
 * 字符串（UTF-16，符合 ES 的 length / charCodeAt 语义）
 * ============================================================ */

typedef struct JsString {
    uint32_t len;
    uint32_t hash;
    uint16_t *data;
} JsString;

/* ============================================================
 * 值
 * ============================================================ */

typedef struct JsObject JsObject;
typedef struct JsEnv JsEnv;
typedef struct JsFunction JsFunction;
typedef struct JsNode JsNode;
typedef struct JsRuntime JsRuntime;

enum {
    JS_UNDEF = 0,
    JS_NULL,
    JS_BOOL,
    JS_NUM,
    JS_STR,
    JS_OBJ
};

typedef struct JsValue {
    uint8_t type;
    union {
        int      b;
        double   n;
        JsString *s;
        JsObject *o;
    } u;
} JsValue;

static inline JsValue js_undefined(void) {
    JsValue v;
    v.type = JS_UNDEF;
    v.u.n = 0;
    return v;
}

static inline JsValue js_null(void) {
    JsValue v;
    v.type = JS_NULL;
    v.u.n = 0;
    return v;
}

static inline JsValue js_bool(int b) {
    JsValue v;
    v.type = JS_BOOL;
    v.u.b = b ? 1 : 0;
    return v;
}

static inline JsValue js_number(double n) {
    JsValue v;
    v.type = JS_NUM;
    v.u.n = n;
    return v;
}

static inline JsValue js_string_val(JsString *s) {
    JsValue v;
    v.type = JS_STR;
    v.u.s = s;
    return v;
}

static inline JsValue js_object_val(JsObject *o) {
    JsValue v;
    v.type = JS_OBJ;
    v.u.o = o;
    return v;
}

/* ============================================================
 * 对象
 * ============================================================ */

typedef struct JsProp {
    JsString *key;
    JsValue   value;
    JsValue   getter;
    JsValue   setter;
    uint8_t   writable;
    uint8_t   enumerable;
    uint8_t   configurable;
    uint8_t   accessor;
} JsProp;

enum {
    JS_OBJ_PLAIN = 0,
    JS_OBJ_ARRAY,
    JS_OBJ_FUNCTION,
    JS_OBJ_DATE,
    JS_OBJ_REGEXP,
    JS_OBJ_ERROR,
    JS_OBJ_BOXED,
    JS_OBJ_ELEMENT,
    JS_OBJ_DOCUMENT,
    JS_OBJ_EVENT,
    JS_OBJ_STYLE,
    JS_OBJ_CLASSLIST,
    JS_OBJ_PROMISE,
    JS_OBJ_NODELIST
};

typedef JsValue (*JsNativeFn)(JsRuntime *rt, JsValue thisv,
                              int argc, JsValue *argv, int constructing);

typedef JsValue (*JsGetHook)(JsRuntime *rt, JsObject *obj, JsString *key,
                             int *handled);
typedef int (*JsSetHook)(JsRuntime *rt, JsObject *obj, JsString *key,
                         JsValue value);

struct JsReaction;

struct JsObject {
    JsObject *proto;
    JsProp   *props;
    uint32_t  nprops;
    uint32_t  props_cap;

    uint8_t   kind;
    uint8_t   extensible;

    JsGetHook get_hook;
    JsSetHook set_hook;
    void     *host;          /* DOM 节点 / 定时器 / 正则等 */

    JsFunction *fn;          /* kind == JS_OBJ_FUNCTION */

    JsValue  *elems;         /* kind == JS_OBJ_ARRAY */
    uint32_t  length;
    uint32_t  elems_cap;

    JsValue   primitive;     /* kind == JS_OBJ_BOXED */
    double    date_ms;       /* kind == JS_OBJ_DATE */
    struct JsRegex *regex;   /* kind == JS_OBJ_REGEXP */

    int       promise_state; /* 0 pending, 1 fulfilled, 2 rejected */
    JsValue   promise_value;
    struct JsReaction *reactions;
};

struct JsFunction {
    JsNativeFn native;
    JsNode    *body;         /* 函数体（N_BLOCK）或箭头表达式 */
    JsNode   **params;       /* 参数模式（N_IDENT / N_ASSIGN / N_SPREAD 等） */
    int        param_count;
    JsEnv     *env;
    int        is_arrow;
    int        is_expr_body;
    int        is_class_ctor;
    int        is_derived;
    int        strict;
    JsString  *name;
    JsObject  *home;         /* super 查找用的原型对象 */
    JsObject  *parent_ctor;  /* 派生类的父构造器 */
    JsNode   **fields;       /* 类实例字段（N_CLASS_MEMBER） */
    int        field_count;
    void      *data;         /* 内置函数的闭包数据 */
};

/* ============================================================
 * 环境 / 作用域
 * ============================================================ */

typedef struct JsBinding {
    JsString *name;
    JsValue   value;
    uint8_t   initialized;
    uint8_t   mutable_;
    uint8_t   deletable;
} JsBinding;

struct JsEnv {
    JsEnv    *parent;
    JsObject *global;        /* 全局对象（所有作用域共享的指针） */
    JsBinding *vars;
    int       nvars;
    int       vars_cap;
    uint8_t   is_function;
    uint8_t   is_global;     /* 本层就是全局作用域 */
};

/* ============================================================
 * AST
 * ============================================================ */

enum {
    N_PROGRAM = 1,
    N_BLOCK,
    N_EMPTY,
    N_EXPR_STMT,
    N_VAR,
    N_DECL,
    N_FUNCTION_DECL,
    N_CLASS_DECL,
    N_IF,
    N_WHILE,
    N_DO_WHILE,
    N_FOR,
    N_FOR_IN,
    N_RETURN,
    N_BREAK,
    N_CONTINUE,
    N_THROW,
    N_TRY,
    N_SWITCH,
    N_CASE,
    N_LABEL,
    N_DEBUGGER,

    N_NUM,
    N_STR,
    N_REGEX,
    N_BOOL,
    N_NULL,
    N_IDENT,
    N_THIS,
    N_SUPER,
    N_ARRAY,
    N_OBJECT,
    N_PROP,
    N_SPREAD,
    N_FUNCTION,
    N_CLASS,
    N_CLASS_MEMBER,
    N_UNARY,
    N_UPDATE,
    N_BINARY,
    N_LOGICAL,
    N_ASSIGN,
    N_COND,
    N_CALL,
    N_NEW,
    N_MEMBER,
    N_SEQ,
    N_TEMPLATE,
    N_TAGGED_TEMPLATE,
    N_PATTERN_ARRAY,
    N_PATTERN_OBJECT,
    N_PATTERN_REST,
    N_PATTERN_ASSIGN
};

struct JsNode {
    uint8_t   kind;
    uint8_t   flags;
    int       op;
    int       line;
    double    num;
    JsString *str;
    JsNode   *a, *b, *c, *d;
    JsNode   *next;
    JsNode  **list;
    int       list_len;
    int       list_cap;

    /* 函数/类成员参数 */
    JsString **params;
    int        param_count;
    int        rest_index;
};

/* 属性描述符用的标志 */
#define JS_PROP_WRITABLE     0x01
#define JS_PROP_ENUMERABLE   0x02
#define JS_PROP_CONFIGURABLE 0x04

/* ============================================================
 * 词法分析器
 * ============================================================ */

typedef struct JsLexer {
    JsRuntime *rt;
    const char *src;
    uint32_t    len;
    uint32_t    pos;
    int         line;
    int         prev_type;
    int         nl_before;
} JsLexer;

typedef struct JsToken {
    int        type;
    int        line;
    int        nl_before;
    double     num;
    JsString  *str;       /* 标识符/字符串/模板/正则模式 */
    int        tpl_tail;  /* 模板片段是否以 ` 结束 */
    int        regex_flags;
} JsToken;

/* ============================================================
 * 运行时
 * ============================================================ */

typedef struct JsTimer {
    struct JsTimer *next;
    uint32_t id;
    uint32_t due;
    int      repeat;
    int      cancelled;
    JsValue  fn;
    JsValue *args;
    int      argc;
} JsTimer;

enum {
    JS_JOB_CALL = 1,
    JS_JOB_REACTION
};

typedef struct JsJob {
    struct JsJob *next;
    int      kind;
    JsValue  fn;
    JsValue  thisv;
    JsValue *args;
    int      argc;
    JsObject *promise;
    JsValue  handler;
    JsObject *next_promise;
    int      is_reject;
} JsJob;

struct JsRuntime {
    /* 内存：分块 bump 分配，销毁时整体释放 */
    struct JsMemChunk *chunks;

    JsObject *global;
    JsEnv    *global_env;

    /* 常用原型 */
    JsObject *object_proto;
    JsObject *function_proto;
    JsObject *array_proto;
    JsObject *string_proto;
    JsObject *number_proto;
    JsObject *boolean_proto;
    JsObject *date_proto;
    JsObject *regexp_proto;
    JsObject *error_proto;
    JsObject *promise_proto;
    JsObject *object_ctor;
    JsObject *array_ctor;
    JsObject *string_ctor;
    JsObject *number_ctor;
    JsObject *function_ctor;
    JsObject *error_ctors[7];

    JsValue   exception;
    int       has_exception;
    int       error_count;
    char      error[256];

    int       call_depth;
    int       strict;

    JsString *str_empty;
    JsString *str_length;
    JsString *str_prototype;
    JsString *str_constructor;
    JsString *str_name;
    JsString *str_message;
    JsString *str_value;
    JsString *str_writable;
    JsString *str_enumerable;
    JsString *str_configurable;
    JsString *str_get;
    JsString *str_set;
    JsString *str_toString;
    JsString *str_valueOf;
    JsString *str_this_bind;     /* "\x01this" */
    JsString *str_args_bind;     /* "arguments" */
    JsString *str_home_bind;     /* "\x01home" */
    JsString *str_super_ctor;    /* "\x01super" */

    JsTimer  *timers;
    uint32_t  next_timer_id;
    uint32_t  now_ms;

    JsJob    *jobs_head;
    JsJob    *jobs_tail;

    struct JsDom *dom;
    JsObject *document;
    JsObject *window;
    JsObject *location;
    JsObject *console;

    /* DOM 事件当前状态 */
    int       event_depth;

    JsObject *current_fn;    /* 正在执行的原生函数对象 */
    uint32_t  rand_state;
    uint32_t  script_count;
};

/* ============================================================
 * 内存
 * ============================================================ */

void *js_alloc(JsRuntime *rt, uint32_t size);
void *js_allocz(JsRuntime *rt, uint32_t size);

/* ============================================================
 * 字符串
 * ============================================================ */

JsString *js_string_new_utf8(JsRuntime *rt, const char *s, int len);
JsString *js_string_new_ascii(JsRuntime *rt, const char *s);
JsString *js_string_from_utf16(JsRuntime *rt, const uint16_t *s, uint32_t len);
JsString *js_string_concat(JsRuntime *rt, JsString *a, JsString *b);
int       js_string_equal(JsString *a, JsString *b);
int       js_string_cmp(JsString *a, JsString *b);
int       js_string_to_utf8(JsString *s, char *out, int cap);
char     *js_string_dup_utf8(JsRuntime *rt, JsString *s);

/* ============================================================
 * 值转换与对象 API
 * ============================================================ */

int        js_to_boolean(JsValue v);
double     js_to_number(JsValue v);
JsString  *js_to_string(JsRuntime *rt, JsValue v);
JsObject  *js_to_object(JsRuntime *rt, JsValue v);
JsValue    js_to_primitive(JsRuntime *rt, JsValue v, int hint);
JsValue    js_to_property_key(JsRuntime *rt, JsValue v);

/* 字符串 -> 数字（完整匹配；允许首尾空白） */
int        js_string_to_number(JsString *s, double *out);
/* 从字符串前缀解析浮点数；used 返回消耗的 UTF-16 单元数。 */
double     js_parse_float_prefix(const uint16_t *s, uint32_t len,
                                 uint32_t *used, int *ok);
/* 从字符串前缀解析整数（radix=0 自动判断 0x/0b/0o）。 */
double     js_parse_int_prefix(const uint16_t *s, uint32_t len, int radix,
                               uint32_t *used, int *ok);

int        js_same_value(JsValue a, JsValue b);
int        js_strict_equal(JsValue a, JsValue b);
int        js_loose_equal(JsRuntime *rt, JsValue a, JsValue b);
int        js_is_callable(JsValue v);

JsObject  *js_object_new(JsRuntime *rt, JsObject *proto);
JsObject  *js_array_new(JsRuntime *rt, JsObject *proto, uint32_t cap);
JsObject  *js_native_function_new(JsRuntime *rt, const char *name,
                                  JsNativeFn fn, int is_constructor);
JsObject  *js_function_new(JsRuntime *rt, JsNode *body, JsEnv *env,
                           JsNode **params, int param_count,
                           int is_arrow, int is_expr_body, JsString *name);
JsObject  *js_error_new(JsRuntime *rt, int kind, const char *message);

JsProp    *js_obj_find_own(JsObject *obj, JsString *key);
JsProp    *js_obj_find(JsRuntime *rt, JsObject *obj, JsString *key,
                       JsObject **holder_out);
void       js_obj_define(JsRuntime *rt, JsObject *obj, JsString *key,
                         JsValue value, uint8_t flags);
void       js_obj_define_accessor(JsRuntime *rt, JsObject *obj, JsString *key,
                                  JsValue getter, JsValue setter,
                                  uint8_t flags);
JsValue    js_obj_get(JsRuntime *rt, JsObject *obj, JsString *key);
int        js_obj_set(JsRuntime *rt, JsObject *obj, JsString *key, JsValue v);
int        js_obj_delete(JsRuntime *rt, JsObject *obj, JsString *key);
int        js_obj_has(JsRuntime *rt, JsObject *obj, JsString *key);
int        js_obj_get_own(JsRuntime *rt, JsObject *obj, JsString *key,
                          JsValue *out);
int        js_obj_define_property(JsRuntime *rt, JsObject *obj, JsString *key,
                                  JsValue desc);

void       js_array_push(JsRuntime *rt, JsObject *arr, JsValue v);
void       js_array_set_length(JsRuntime *rt, JsObject *arr, uint32_t len);
void       js_array_ensure(JsRuntime *rt, JsObject *arr, uint32_t cap);
JsValue    js_array_get(JsRuntime *rt, JsObject *arr, uint32_t index);

/* 无 libm 的数学函数（js_value.c 实现） */
double js_floor_d(double d);
double js_ceil_d(double d);
double js_round_d(double d);
double js_trunc_d(double d);
double js_fabs_d(double d);
double js_fmod_d(double a, double b);
double js_pow_d(double base, double expv);
double js_sqrt_d(double x);
double js_exp_d(double x);
double js_log_d(double x);

JsValue    js_call(JsRuntime *rt, JsValue fn, JsValue thisv,
                   int argc, JsValue *argv);
JsValue    js_construct(JsRuntime *rt, JsValue fn, int argc, JsValue *argv);

/* ============================================================
 * 异常
 * ============================================================ */

void       js_throw(JsRuntime *rt, JsValue v);
void       js_throw_error(JsRuntime *rt, int kind, const char *message);
void       js_throw_type(JsRuntime *rt, const char *message);
void       js_throw_reference(JsRuntime *rt, const char *message);
void       js_throw_syntax(JsRuntime *rt, const char *message);
void       js_throw_range(JsRuntime *rt, const char *message);
void       js_throw_uri(JsRuntime *rt, const char *message);
void       js_set_error_text(JsRuntime *rt, const char *text);
int        js_has_exception(JsRuntime *rt);
JsValue    js_take_exception(JsRuntime *rt);

/* ============================================================
 * 词法 / 语法
 * ============================================================ */

void  js_lexer_init(JsLexer *lx, JsRuntime *rt, const char *src, uint32_t len);
int   js_lex_next(JsLexer *lx, JsToken *tok);
int   js_lex_template_part(JsLexer *lx, JsToken *tok);
void  js_token_free(JsRuntime *rt, JsToken *tok);
JsNode *js_parse_program(JsRuntime *rt, const char *src, uint32_t len);
const char *js_parse_error(JsRuntime *rt);

/* ============================================================
 * 执行
 * ============================================================ */

typedef struct JsResult {
    int      status;    /* 0 正常, 1 return, 2 break, 3 continue, 4 throw */
    JsValue  value;
    JsString *label;
} JsResult;

enum {
    JS_RES_NORMAL = 0,
    JS_RES_RETURN = 1,
    JS_RES_BREAK = 2,
    JS_RES_CONTINUE = 3,
    JS_RES_THROW = 4
};

JsResult   js_exec_program(JsRuntime *rt, JsNode *program);
JsResult   js_exec_statement(JsRuntime *rt, JsNode *n, JsEnv *env);
JsResult   js_eval_expr(JsRuntime *rt, JsNode *n, JsEnv *env);
JsValue    js_eval_value(JsRuntime *rt, JsNode *n, JsEnv *env);
JsEnv     *js_env_new(JsRuntime *rt, JsEnv *parent, int is_function);
JsEnv     *js_global_env_new(JsRuntime *rt, JsObject *global);
int        js_env_has_local(JsEnv *env, JsString *name);
int        js_env_get(JsRuntime *rt, JsEnv *env, JsString *name, JsValue *out);
int        js_env_set(JsRuntime *rt, JsEnv *env, JsString *name, JsValue v,
                      int strict);
int        js_env_declare(JsRuntime *rt, JsEnv *env, JsString *name,
                          JsValue init, int initialized, int mutable_,
                          int is_global);

JsValue    js_op_binary(JsRuntime *rt, int op, JsValue a, JsValue b);
JsValue    js_op_unary(JsRuntime *rt, int op, JsValue a);

/* ============================================================
 * 内置对象
 * ============================================================ */

void  js_builtins_init(JsRuntime *rt);
void  js_builtin_add(JsRuntime *rt, JsObject *obj, const char *name,
                     JsNativeFn fn, int is_constructor);
void  js_builtin_value(JsRuntime *rt, JsObject *obj, const char *name,
                       JsValue v);
void  js_builtin_getter(JsRuntime *rt, JsObject *obj, const char *name,
                        JsNativeFn fn);
JsValue    js_call_method(JsRuntime *rt, JsValue obj, const char *name,
                       int argc, JsValue *argv);
JsObject *js_get_global(JsRuntime *rt);
JsValue    js_global_get(JsRuntime *rt);

void  js_number_to_chars(double v, char *out, int cap);
int   js_value_to_display(JsRuntime *rt, JsValue v, char *out, int cap);

/* JSON */
int   js_json_parse_string(JsRuntime *rt, JsString *text, JsValue *out);
int   js_json_stringify_value(JsRuntime *rt, JsValue v, char *out, int cap,
                              int *pos, int depth);

/* Promise */
void  js_enqueue_job(JsRuntime *rt, JsJob *job);
void  js_promise_resolve_value(JsRuntime *rt, JsObject *promise, JsValue v);
void  js_promise_reject_value(JsRuntime *rt, JsObject *promise, JsValue v);
JsObject *js_promise_new(JsRuntime *rt);
void  js_run_jobs(JsRuntime *rt);

/* ============================================================
 * DOM
 * ============================================================ */

enum {
    JS_NODE_ELEMENT = 1,
    JS_NODE_TEXT = 3,
    JS_NODE_COMMENT = 8,
    JS_NODE_DOCUMENT = 9
};

typedef struct JsDomAttr {
    char *name;
    char *value;
    struct JsDomAttr *next;
} JsDomAttr;

typedef struct JsListener {
    struct JsListener *next;
    JsString *type;
    JsValue   fn;
} JsListener;

typedef struct JsDomNode {
    int   type;
    char *tag;            /* 小写标签名（元素） */
    char *text;           /* 文本/注释内容（UTF-8） */
    JsDomAttr *attrs;
    struct JsDomNode *parent;
    struct JsDomNode *first;
    struct JsDomNode *last;
    struct JsDomNode *prev;
    struct JsDomNode *next;
    struct JsDom *dom;
    JsObject *wrapper;
    JsListener *listeners;
    int   js_id;
} JsDomNode;

struct JsDom {
    JsRuntime *rt;
    JsDomNode *root;      /* document 节点 */
    JsDomNode *html;
    JsDomNode *head;
    JsDomNode *body;
    int        next_js_id;
    int        refs;
};

/* js_dom.c 内部接口 */
JsDomNode *js_dom_create_node(struct JsDom *dom, int type, const char *tag);
void       js_dom_append(JsDomNode *parent, JsDomNode *child);
void       js_dom_remove(JsDomNode *node);
void       js_dom_text_set(JsDomNode *node, const char *text);
const char *js_dom_attr(JsDomNode *node, const char *name);
void       js_dom_set_attr(JsDomNode *node, const char *name, const char *value);
void       js_dom_remove_attr(JsDomNode *node, const char *name);
JsObject  *js_dom_wrap(JsRuntime *rt, JsDomNode *node);
void       js_dom_bind_window(JsRuntime *rt, struct JsDom *dom, const char *url);
void       js_dom_dispatch(JsRuntime *rt, JsString *type, JsDomNode *target);
void       js_dom_dispatch_window(JsRuntime *rt, JsString *type);
void       js_dom_script_start(JsDomNode *script);
char      *js_dom_outer_html(JsRuntime *rt, JsDomNode *node, int *len);
char      *js_dom_inner_html(JsRuntime *rt, JsDomNode *node, int *len);
JsDomNode *js_dom_parse_fragment(struct JsDom *dom, const char *html, int len);
JsValue    js_dom_make_event(JsRuntime *rt, JsString *type, JsDomNode *target);

/* 正则 */
typedef struct JsRegex JsRegex;
JsRegex *js_regex_compile(JsRuntime *rt, const uint16_t *pattern, uint32_t plen,
                          int flags, char *err, int errcap);
int      js_regex_exec(JsRegex *re, const uint16_t *input, uint32_t len,
                       int start, int *caps, int cap_count);
int      js_regex_flags(JsRegex *re);
int      js_regex_group_count(JsRegex *re);
int      js_regex_source(JsRegex *re, uint16_t *out, int cap);
JsObject *js_regex_new(JsRuntime *rt, JsString *pattern, int flags);
int      js_regex_global(JsObject *re);

/* 宿主回调（js_dom.c 提供；宿主测试里由 js_builtin.c 提供） */
void  js_host_console(const char *text);
void  js_host_alert(const char *text);
int   js_host_confirm(const char *text);
const char *js_host_prompt(const char *text, const char *default_value);

#endif /* JS_INTERNAL_H */
