/* ============================================================
 * js_dom.c - DOM、window/document、事件与浏览器宿主接口
 * ------------------------------------------------------------
 * 包含：
 *   - 容错 HTML 解析器（元素/文本/注释/script/style/实体）；
 *   - DOM API（getElementById/querySelector/appendChild/innerHTML...）；
 *   - 事件监听、冒泡、click 分发；
 *   - window/document 全局绑定；
 *   - 序列回 HTML（带 data-js-id，供 html.c 记录点击区域）。
 * ============================================================ */

#include "js_internal.h"
#include "tty.h"
#include "saylter_version.h"

#ifndef JS_HOST_TEST
#include "net.h"
extern void kserial_puts(const char *s);
#endif

static char g_page_url[256];

#ifndef JS_HOST_TEST
void js_kernel_log(const char *s) {
    printk("%s", s ? s : "");
    kserial_puts(s ? s : "");
}

void js_host_console(const char *text) {
    printk("%s", text);
}

void js_host_alert(const char *text) {
    printk("[JS alert] %s\n", text);
}

int js_host_confirm(const char *text) {
    printk("[JS confirm] %s -> true\n", text);
    return 1;
}

const char *js_host_prompt(const char *text, const char *def) {
    printk("[JS prompt] %s\n", text);
    return def ? def : "";
}
#endif

/* 运行时级 DOM 原型（单运行时使用） */
static JsRuntime *g_dom_rt = 0;
static JsObject *g_node_proto = 0;
static JsObject *g_element_proto = 0;
static JsObject *g_document_proto = 0;
static JsObject *g_event_proto = 0;
static JsObject *g_style_proto = 0;
static JsObject *g_classlist_proto = 0;
static JsDomNode *g_window_listeners = 0;

static int strlen_utf8_local(const char *s);
static JsObject *this_obj_rt(JsRuntime *rt, JsValue thisv);
static JsValue arg_dom(JsValue *argv, int argc, int i);
static JsValue dom_get_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                            int *handled);
static int dom_set_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                        JsValue value);

static char *dom_strdup(const char *s) {
    if (!s) s = "";
    int n = 0;
    while (s[n]) n++;
    char *p = (char *)JS_MALLOC((uint32_t)n + 1u);
    if (!p) return 0;
    for (int i = 0; i <= n; i++) p[i] = s[i];
    return p;
}

/* ============================================================
 * 节点管理
 * ============================================================ */

JsDomNode *js_dom_create_node(struct JsDom *dom, int type, const char *tag) {
    JsDomNode *n = (JsDomNode *)JS_MALLOC(sizeof(JsDomNode));
    if (!n) return 0;
    uint8_t *p = (uint8_t *)n;
    for (uint32_t i = 0; i < (uint32_t)sizeof(JsDomNode); i++) p[i] = 0;
    n->type = type;
    n->dom = dom;
    if (tag) n->tag = dom_strdup(tag);
    return n;
}

void js_dom_append(JsDomNode *parent, JsDomNode *child) {
    if (!parent || !child) return;
    child->parent = parent;
    child->prev = parent->last;
    child->next = 0;
    if (parent->last) parent->last->next = child;
    else parent->first = child;
    parent->last = child;
}

void js_dom_remove(JsDomNode *node) {
    if (!node || !node->parent) return;
    JsDomNode *p = node->parent;
    if (node->prev) node->prev->next = node->next;
    else p->first = node->next;
    if (node->next) node->next->prev = node->prev;
    else p->last = node->prev;
    node->parent = 0;
    node->prev = 0;
    node->next = 0;
}

void js_dom_text_set(JsDomNode *node, const char *text) {
    if (!node) return;
    if (node->text) {
        JS_FREE(node->text);
        node->text = 0;
    }
    node->text = dom_strdup(text);
}

const char *js_dom_attr(JsDomNode *node, const char *name) {
    if (!node || !name) return 0;
    for (JsDomAttr *a = node->attrs; a; a = a->next) {
        int i = 0;
        while (a->name[i] && name[i] && a->name[i] == name[i]) i++;
        if (a->name[i] == '\0' && name[i] == '\0') return a->value;
    }
    return 0;
}

void js_dom_set_attr(JsDomNode *node, const char *name, const char *value) {
    if (!node || !name) return;
    for (JsDomAttr *a = node->attrs; a; a = a->next) {
        int i = 0;
        while (a->name[i] && name[i] && a->name[i] == name[i]) i++;
        if (a->name[i] == '\0' && name[i] == '\0') {
            if (a->value) JS_FREE(a->value);
            a->value = dom_strdup(value ? value : "");
            return;
        }
    }

    JsDomAttr *a = (JsDomAttr *)JS_MALLOC(sizeof(JsDomAttr));
    if (!a) return;
    a->name = dom_strdup(name);
    a->value = dom_strdup(value ? value : "");
    a->next = node->attrs;
    node->attrs = a;
}

void js_dom_remove_attr(JsDomNode *node, const char *name) {
    if (!node || !name) return;
    JsDomAttr *prev = 0;
    for (JsDomAttr *a = node->attrs; a; a = a->next) {
        int i = 0;
        while (a->name[i] && name[i] && a->name[i] == name[i]) i++;
        if (a->name[i] == '\0' && name[i] == '\0') {
            if (prev) prev->next = a->next;
            else node->attrs = a->next;
            if (a->name) JS_FREE(a->name);
            if (a->value) JS_FREE(a->value);
            JS_FREE(a);
            return;
        }
        prev = a;
    }
}

/* ============================================================
 * HTML 解析
 * ============================================================ */

struct DomParser {
    struct JsDom *dom;
    const char *s;
    int len;
    int pos;
    JsDomNode *cur;
    JsDomNode *html;
    int fragment;
};

static int p_starts(struct DomParser *p, const char *tag) {
    int i = 0;
    if (p->pos + i >= p->len) return 0;
    if (p->s[p->pos] != '<') return 0;
    i = 1;
    while (tag[i - 1]) {
        if (p->pos + i >= p->len) return 0;
        char a = p->s[p->pos + i];
        char b = tag[i - 1];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (a != b) return 0;
        i++;
    }
    return 1;
}

static int is_space_ch(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static int is_void_tag(const char *t) {
    static const char *voids[] = {
        "area", "base", "br", "col", "embed", "hr", "img", "input",
        "link", "meta", "param", "source", "track", "wbr", 0
    };
    for (int i = 0; voids[i]; i++) {
        int k = 0;
        while (voids[i][k] && t[k] && voids[i][k] == t[k]) k++;
        if (voids[i][k] == '\0' && t[k] == '\0') return 1;
    }
    return 0;
}

static void p_text(struct DomParser *p, const char *text) {
    if (!p->cur || !text || !text[0]) return;
    JsDomNode *n = js_dom_create_node(p->dom, JS_NODE_TEXT, 0);
    if (!n) return;
    n->text = dom_strdup(text);
    js_dom_append(p->cur, n);
}

static void p_decode_entities(const char *s, int len, char *out, int cap) {
    int p = 0;
    for (int i = 0; i < len && p < cap - 1; i++) {
        if (s[i] != '&') {
            out[p++] = s[i];
            continue;
        }

        int end = -1;
        for (int k = i + 1; k < len && k < i + 12; k++) {
            if (s[k] == ';') { end = k; break; }
        }
        if (end < 0) { out[p++] = '&'; continue; }

        char ent[16];
        int el = end - i - 1;
        if (el <= 0 || el > 10) { out[p++] = '&'; continue; }
        for (int k = 0; k < el; k++) ent[k] = s[i + 1 + k];
        ent[el] = '\0';

        if (ent[0] == '#') {
            int v = 0;
            if (ent[1] == 'x' || ent[1] == 'X') {
                for (int k = 2; ent[k]; k++) {
                    int d = -1;
                    if (ent[k] >= '0' && ent[k] <= '9') d = ent[k] - '0';
                    else if (ent[k] >= 'a' && ent[k] <= 'f') d = ent[k] - 'a' + 10;
                    else if (ent[k] >= 'A' && ent[k] <= 'F') d = ent[k] - 'A' + 10;
                    if (d < 0) break;
                    v = v * 16 + d;
                }
            } else {
                for (int k = 1; ent[k]; k++) {
                    if (ent[k] < '0' || ent[k] > '9') break;
                    v = v * 10 + (ent[k] - '0');
                }
            }

            if (v > 0 && v < 0x80) {
                out[p++] = (char)v;
            } else if (v >= 0x80 && p + 3 < cap) {
                if (v < 0x800) {
                    out[p++] = (char)(0xC0 | (v >> 6));
                    out[p++] = (char)(0x80 | (v & 0x3F));
                } else {
                    out[p++] = (char)(0xE0 | (v >> 12));
                    out[p++] = (char)(0x80 | ((v >> 6) & 0x3F));
                    out[p++] = (char)(0x80 | (v & 0x3F));
                }
            }
        } else if (ent[0] == 'a' && ent[1] == 'm' && ent[2] == 'p' && !ent[3]) {
            out[p++] = '&';
        } else if (ent[0] == 'l' && ent[1] == 't' && !ent[2]) {
            out[p++] = '<';
        } else if (ent[0] == 'g' && ent[1] == 't' && !ent[2]) {
            out[p++] = '>';
        } else if (ent[0] == 'q' && ent[1] == 'u' && ent[2] == 'o' &&
                   ent[3] == 't' && !ent[4]) {
            out[p++] = '"';
        } else if (ent[0] == 'a' && ent[1] == 'p' && ent[2] == 'o' &&
                   ent[3] == 's' && !ent[4]) {
            out[p++] = '\'';
        } else if (ent[0] == 'n' && ent[1] == 'b' && ent[2] == 's' &&
                   ent[3] == 'p' && !ent[4]) {
            out[p++] = ' ';
        } else {
            out[p++] = '&';
            for (int k = 0; k < el && p < cap - 1; k++) out[p++] = ent[k];
            if (p < cap - 1) out[p++] = ';';
        }

        i = end;
    }
    out[p] = '\0';
}

static JsDomNode *p_find_open(const char *tag) {
    (void)tag;
    return 0;
}

static void p_parse_tag(struct DomParser *p) {
    (void)p_find_open;
    int start = p->pos;
    p->pos++;   /* < */

    int closing = 0;
    if (p->pos < p->len && p->s[p->pos] == '/') {
        closing = 1;
        p->pos++;
    }

    char tag[32];
    int tl = 0;
    while (p->pos < p->len && !is_space_ch(p->s[p->pos]) &&
           p->s[p->pos] != '>' && p->s[p->pos] != '/') {
        char c = p->s[p->pos++];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (tl < (int)sizeof(tag) - 1) tag[tl++] = c;
    }
    tag[tl] = '\0';

    if (closing) {
        while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
        if (p->pos < p->len) p->pos++;

        /* 找到同名祖先并弹出 */
        JsDomNode *n = p->cur;
        while (n && n->type != JS_NODE_DOCUMENT) {
            if (n->type == JS_NODE_ELEMENT && n->tag) {
                int k = 0;
                while (n->tag[k] && tag[k] && n->tag[k] == tag[k]) k++;
                if (n->tag[k] == '\0' && tag[k] == '\0') {
                    p->cur = n->parent ? n->parent : p->cur;
                    if (p->cur == 0) p->cur = n;
                    return;
                }
            }
            n = n->parent;
        }
        return;
    }

    JsDomNode *node = js_dom_create_node(p->dom, JS_NODE_ELEMENT, tag);
    if (!node) {
        (void)start;
        return;
    }

    /* 属性 */
    while (p->pos < p->len) {
        while (p->pos < p->len && is_space_ch(p->s[p->pos])) p->pos++;
        if (p->pos >= p->len) break;
        if (p->s[p->pos] == '>') { p->pos++; break; }
        if (p->s[p->pos] == '/') {
            p->pos++;
            if (p->pos < p->len && p->s[p->pos] == '>') p->pos++;
            break;
        }

        char name[40];
        int nl = 0;
        while (p->pos < p->len && !is_space_ch(p->s[p->pos]) &&
               p->s[p->pos] != '=' && p->s[p->pos] != '>' &&
               p->s[p->pos] != '/') {
            char c = p->s[p->pos++];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (nl < (int)sizeof(name) - 1) name[nl++] = c;
        }
        name[nl] = '\0';

        while (p->pos < p->len && is_space_ch(p->s[p->pos])) p->pos++;

        char value[256];
        value[0] = '\0';

        if (p->pos < p->len && p->s[p->pos] == '=') {
            p->pos++;
            while (p->pos < p->len && is_space_ch(p->s[p->pos])) p->pos++;

            if (p->pos < p->len &&
                (p->s[p->pos] == '"' || p->s[p->pos] == '\'')) {
                char q = p->s[p->pos++];
                int vl = 0;
                while (p->pos < p->len && p->s[p->pos] != q) {
                    if (vl < (int)sizeof(value) - 1) {
                        value[vl++] = p->s[p->pos];
                    }
                    p->pos++;
                }
                value[vl] = '\0';
                if (p->pos < p->len) p->pos++;
            } else {
                int vl = 0;
                while (p->pos < p->len && !is_space_ch(p->s[p->pos]) &&
                       p->s[p->pos] != '>') {
                    if (vl < (int)sizeof(value) - 1) {
                        value[vl++] = p->s[p->pos];
                    }
                    p->pos++;
                }
                value[vl] = '\0';
            }
        }

        if (name[0]) {
            char decoded[256];
            p_decode_entities(value, (int)strlen_utf8_local(value),
                              decoded, (int)sizeof(decoded));
            js_dom_set_attr(node, name, decoded);
        }
    }

    /* 结构性标签：html/head/body 挂到固定位置 */
    int is_html = (tag[0] == 'h' && tag[1] == 't' && tag[2] == 'm' &&
                   tag[3] == 'l' && tag[4] == '\0');
    int is_head = (tag[0] == 'h' && tag[1] == 'e' && tag[2] == 'a' &&
                   tag[3] == 'd' && tag[4] == '\0');
    int is_body = (tag[0] == 'b' && tag[1] == 'o' && tag[2] == 'd' &&
                   tag[3] == 'y' && tag[4] == '\0');

    if (!p->fragment && is_html) {
        js_dom_append(p->dom->root, node);
        p->html = node;
        p->dom->html = node;
        p->cur = node;
    } else if (!p->fragment && is_head && p->html) {
        p->dom->head = node;
        js_dom_append(p->html, node);
        p->cur = node;
    } else if (!p->fragment && is_body && p->html) {
        p->dom->body = node;
        js_dom_append(p->html, node);
        p->cur = node;
    } else {
        if (!p->fragment && !p->html) {
            p->html = js_dom_create_node(p->dom, JS_NODE_ELEMENT, "html");
            if (p->html) {
                js_dom_append(p->dom->root, p->html);
                p->cur = p->html;
            }
        }
        if (!p->cur) p->cur = p->html;
        js_dom_append(p->cur, node);

        if (tag[0] == 's' && tag[1] == 'c' && tag[2] == 'r' &&
            tag[3] == 'i' && tag[4] == 'p' && tag[5] == 't' && !tag[6]) {
            /* script：原样读入直到 </script> */
            int ts = p->pos;
            while (p->pos < p->len) {
                if (p_starts(p, "/script")) break;
                p->pos++;
            }
            if (p->pos > ts) {
                JsDomNode *tn = js_dom_create_node(p->dom, JS_NODE_TEXT, 0);
                if (tn) {
                    int n = p->pos - ts;
                    char *buf = (char *)JS_MALLOC((uint32_t)n + 1u);
                    if (buf) {
                        for (int i = 0; i < n; i++) buf[i] = p->s[ts + i];
                        buf[n] = '\0';
                        tn->text = buf;
                        js_dom_append(node, tn);
                    }
                }
            }
            while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
            if (p->pos < p->len) p->pos++;
            return;
        }

        if (tag[0] == 's' && tag[1] == 't' && tag[2] == 'y' &&
            tag[3] == 'l' && tag[4] == 'e' && !tag[5]) {
            int ts = p->pos;
            while (p->pos < p->len) {
                if (p_starts(p, "/style")) break;
                p->pos++;
            }
            if (p->pos > ts) {
                JsDomNode *tn = js_dom_create_node(p->dom, JS_NODE_TEXT, 0);
                if (tn) {
                    int n = p->pos - ts;
                    char *buf = (char *)JS_MALLOC((uint32_t)n + 1u);
                    if (buf) {
                        for (int i = 0; i < n; i++) buf[i] = p->s[ts + i];
                        buf[n] = '\0';
                        tn->text = buf;
                        js_dom_append(node, tn);
                    }
                }
            }
            while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
            if (p->pos < p->len) p->pos++;
            return;
        }

        if (is_void_tag(tag)) return;
        p->cur = node;
    }
}

struct JsDom *js_dom_parse(const char *html, int len) {
    struct JsDom *dom = (struct JsDom *)JS_MALLOC(sizeof(struct JsDom));
    if (!dom) return 0;
    uint8_t *dp = (uint8_t *)dom;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*dom); i++) dp[i] = 0;

    dom->root = js_dom_create_node(dom, JS_NODE_DOCUMENT, 0);
    dom->next_js_id = 1;

    struct DomParser p;
    uint8_t *pp = (uint8_t *)&p;
    for (uint32_t i = 0; i < (uint32_t)sizeof(p); i++) pp[i] = 0;
    p.dom = dom;
    p.s = html;
    p.len = len;
    p.cur = dom->root;

    while (p.pos < p.len) {
        if (p.s[p.pos] == '<') {
            if (p.pos + 3 < p.len && p.s[p.pos + 1] == '!' &&
                p.s[p.pos + 2] == '-' && p.s[p.pos + 3] == '-') {
                p.pos += 4;
                while (p.pos + 2 < p.len &&
                       !(p.s[p.pos] == '-' && p.s[p.pos + 1] == '-' &&
                         p.s[p.pos + 2] == '>')) {
                    p.pos++;
                }
                p.pos += 3;
                continue;
            }
            if (p_starts(&p, "!doctype")) {
                while (p.pos < p.len && p.s[p.pos] != '>') p.pos++;
                if (p.pos < p.len) p.pos++;
                continue;
            }
            if (p.pos + 1 < p.len &&
                (p.s[p.pos + 1] == '!' || p.s[p.pos + 1] == '?')) {
                while (p.pos < p.len && p.s[p.pos] != '>') p.pos++;
                if (p.pos < p.len) p.pos++;
                continue;
            }
            p_parse_tag(&p);
        } else {
            int start = p.pos;
            while (p.pos < p.len && p.s[p.pos] != '<') p.pos++;
            int n = p.pos - start;
            char *buf = (char *)JS_MALLOC((uint32_t)n * 4u + 4u);
            if (buf) {
                char decoded[512];
                if (n > 500) n = 500;
                p_decode_entities(p.s + start, n, decoded,
                                  (int)sizeof(decoded));
                (void)buf;
                p_text(&p, decoded);
                JS_FREE(buf);
            }
        }
    }

    /* 保证 html/head/body 存在 */
    if (!dom->html) {
        dom->html = js_dom_create_node(dom, JS_NODE_ELEMENT, "html");
        if (dom->html) js_dom_append(dom->root, dom->html);
    }
    if (!dom->head) {
        dom->head = js_dom_create_node(dom, JS_NODE_ELEMENT, "head");
        if (dom->head) {
            if (dom->html->first) {
                JsDomNode *first = dom->html->first;
                js_dom_remove(first);
                js_dom_append(dom->head, first);
            }
            js_dom_append(dom->html, dom->head);
        }
    }
    if (!dom->body) {
        dom->body = js_dom_create_node(dom, JS_NODE_ELEMENT, "body");
        if (dom->body) js_dom_append(dom->html, dom->body);
    }

    return dom;
}

static void dom_free_node(JsDomNode *n) {
    if (!n) return;
    JsDomNode *c = n->first;
    while (c) {
        JsDomNode *next = c->next;
        dom_free_node(c);
        c = next;
    }
    if (n->tag) JS_FREE(n->tag);
    if (n->text) JS_FREE(n->text);
    JsDomAttr *a = n->attrs;
    while (a) {
        JsDomAttr *next = a->next;
        if (a->name) JS_FREE(a->name);
        if (a->value) JS_FREE(a->value);
        JS_FREE(a);
        a = next;
    }
    JsListener *l = n->listeners;
    while (l) {
        JsListener *next = l->next;
        JS_FREE(l);
        l = next;
    }
    JS_FREE(n);
}

void js_dom_free(struct JsDom *dom) {
    if (!dom) return;
    dom_free_node(dom->root);
    JS_FREE(dom);
}

/* ============================================================
 * 查询与事件工具
 * ============================================================ */

static JsDomNode *find_by_id(JsDomNode *n, const char *id) {
    if (!n) return 0;
    if (n->type == JS_NODE_ELEMENT) {
        const char *v = js_dom_attr(n, "id");
        if (v) {
            int i = 0;
            while (v[i] && id[i] && v[i] == id[i]) i++;
            if (v[i] == '\0' && id[i] == '\0') return n;
        }
    }
    for (JsDomNode *c = n->first; c; c = c->next) {
        JsDomNode *r = find_by_id(c, id);
        if (r) return r;
    }
    return 0;
}

static int class_has(JsDomNode *n, const char *cls) {
    const char *v = js_dom_attr(n, "class");
    if (!v) return 0;
    int cl = 0;
    while (cls[cl]) cl++;

    int i = 0;
    while (v[i]) {
        while (v[i] == ' ') i++;
        int start = i;
        while (v[i] && v[i] != ' ') i++;
        if (i - start == cl) {
            int k = 0;
            while (k < cl && v[start + k] == cls[k]) k++;
            if (k == cl) return 1;
        }
    }
    return 0;
}

static int tag_is(JsDomNode *n, const char *tag) {
    if (!n || n->type != JS_NODE_ELEMENT || !n->tag) return 0;
    int i = 0;
    while (n->tag[i] && tag[i] && n->tag[i] == tag[i]) i++;
    return n->tag[i] == '\0' && tag[i] == '\0';
}

/* 支持简单复合选择器：tag / #id / .class 以及空格分隔的后代 */
static int sel_match_simple(JsDomNode *n, const char *sel, int len) {
    if (!n || n->type != JS_NODE_ELEMENT) return 0;

    int i = 0;
    if (i < len && sel[i] != '#' && sel[i] != '.') {
        int start = i;
        while (i < len && sel[i] != '#' && sel[i] != '.') i++;
        char tag[32];
        int tl = i - start;
        if (tl >= (int)sizeof(tag)) return 0;
        for (int k = 0; k < tl; k++) tag[k] = sel[start + k];
        tag[tl] = '\0';
        if (!tag_is(n, tag)) return 0;
    }

    while (i < len) {
        char kind = sel[i++];
        int start = i;
        while (i < len && sel[i] != '#' && sel[i] != '.') i++;
        char name[64];
        int nl = i - start;
        if (nl >= (int)sizeof(name)) return 0;
        for (int k = 0; k < nl; k++) name[k] = sel[start + k];
        name[nl] = '\0';

        if (kind == '#') {
            const char *id = js_dom_attr(n, "id");
            if (!id) return 0;
            int k = 0;
            while (id[k] && name[k] && id[k] == name[k]) k++;
            if (id[k] != '\0' || name[k] != '\0') return 0;
        } else {
            if (!class_has(n, name)) return 0;
        }
    }

    return 1;
}

static int sel_match(JsDomNode *n, const char *sel) {
    /* 按空格拆分，从左到右逐级向上匹配 */
    char parts[8][64];
    int np = 0;
    int i = 0;
    int len = (int)strlen_utf8_local(sel);

    while (i < len && np < 8) {
        while (i < len && sel[i] == ' ') i++;
        int start = i;
        while (i < len && sel[i] != ' ') i++;
        int n2 = i - start;
        if (n2 <= 0) continue;
        if (n2 > 63) n2 = 63;
        for (int k = 0; k < n2; k++) parts[np][k] = sel[start + k];
        parts[np][n2] = '\0';
        np++;
    }

    if (np == 0) return 0;
    if (!sel_match_simple(n, parts[np - 1], (int)strlen_utf8_local(parts[np - 1]))) {
        return 0;
    }

    JsDomNode *cur = n->parent;
    for (int pi = np - 2; pi >= 0; pi--) {
        int found = 0;
        while (cur) {
            if (sel_match_simple(cur, parts[pi],
                                 (int)strlen_utf8_local(parts[pi]))) {
                found = 1;
                cur = cur->parent;
                break;
            }
            cur = cur->parent;
        }
        if (!found) return 0;
    }
    return 1;
}

/* ============================================================
 * DOM 包装对象
 * ============================================================ */

static JsString *key_to_string_unused(JsRuntime *rt, JsString *k) {
    (void)rt;
    return k;
}

static int key_is(JsString *key, const char *ascii) {
    if (!key) return 0;
    int n = 0;
    while (ascii[n]) n++;
    if ((int)key->len != n) return 0;
    for (int i = 0; i < n; i++) {
        if (key->data[i] != (uint16_t)ascii[i]) return 0;
    }
    return 1;
}

static JsDomNode *obj_node(JsObject *o) {
    return (JsDomNode *)o->host;
}

static JsValue wrap_node(JsRuntime *rt, JsDomNode *n);

static JsString *node_text(JsRuntime *rt, JsDomNode *n) {
    if (!n) return rt->str_empty;

    if (n->type == JS_NODE_TEXT) {
        return js_string_new_utf8(rt, n->text ? n->text : "", -1);
    }
    if (n->type == JS_NODE_COMMENT) return rt->str_empty;

    JsString *acc = rt->str_empty;
    for (JsDomNode *c = n->first; c; c = c->next) {
        JsString *s = node_text(rt, c);
        acc = js_string_concat(rt, acc, s);
    }
    return acc;
}

/* 简易 HTML 序列化（供 innerHTML / 渲染） */
struct HtmlOut {
    char *buf;
    int cap;
    int pos;
    int overflow;
};

static void out_ch(struct HtmlOut *o, char c) {
    if (o->pos >= o->cap - 1) { o->overflow = 1; return; }
    o->buf[o->pos++] = c;
    o->buf[o->pos] = '\0';
}

static void out_s(struct HtmlOut *o, const char *s) {
    while (s && *s) out_ch(o, *s++);
}

static void out_escape_text(struct HtmlOut *o, const char *s) {
    while (s && *s) {
        char c = *s++;
        if (c == '&') out_s(o, "&amp;");
        else if (c == '<') out_s(o, "&lt;");
        else if (c == '>') out_s(o, "&gt;");
        else out_ch(o, c);
    }
}

static void out_escape_attr(struct HtmlOut *o, const char *s) {
    while (s && *s) {
        char c = *s++;
        if (c == '&') out_s(o, "&amp;");
        else if (c == '"') out_s(o, "&quot;");
        else if (c == '<') out_s(o, "&lt;");
        else if (c == '>') out_s(o, "&gt;");
        else out_ch(o, c);
    }
}

static int node_has_listeners(JsDomNode *n) {
    if (n->listeners) return 1;
    for (JsDomAttr *a = n->attrs; a; a = a->next) {
        if (a->name && a->name[0] == 'o' && a->name[1] == 'n') return 1;
    }
    return 0;
}

static void serialize_node(JsRuntime *rt, JsDomNode *n, struct HtmlOut *o);

static void serialize_children(JsRuntime *rt, JsDomNode *n, struct HtmlOut *o) {
    for (JsDomNode *c = n->first; c; c = c->next) serialize_node(rt, c, o);
}

static void serialize_node(JsRuntime *rt, JsDomNode *n, struct HtmlOut *o) {
    if (!n) return;

    if (n->type == JS_NODE_TEXT) {
        out_escape_text(o, n->text ? n->text : "");
        return;
    }
    if (n->type == JS_NODE_COMMENT) return;

    if (n->type == JS_NODE_DOCUMENT) {
        serialize_children(rt, n, o);
        return;
    }

    if (!n->tag) return;

    out_ch(o, '<');
    out_s(o, n->tag);

    for (JsDomAttr *a = n->attrs; a; a = a->next) {
        if (!a->name) continue;
        out_ch(o, ' ');
        out_s(o, a->name);
        out_s(o, "=\"");
        out_escape_attr(o, a->value ? a->value : "");
        out_ch(o, '"');
    }

    if (node_has_listeners(n)) {
        if (n->js_id == 0 && n->dom) n->js_id = n->dom->next_js_id++;
        char num[16];
        int p = 0;
        int v = n->js_id;
        char tmp[12];
        int q = 0;
        if (v == 0) tmp[q++] = '0';
        while (v > 0) { tmp[q++] = (char)('0' + (v % 10)); v /= 10; }
        while (q > 0) num[p++] = tmp[--q];
        num[p] = '\0';
        out_s(o, " data-js-id=\"");
        out_s(o, num);
        out_ch(o, '"');
    }

    if (is_void_tag(n->tag)) {
        out_s(o, ">");
        return;
    }

    out_ch(o, '>');
    serialize_children(rt, n, o);
    out_s(o, "</");
    out_s(o, n->tag);
    out_ch(o, '>');
}

char *js_dom_inner_html(JsRuntime *rt, JsDomNode *node, int *len) {
    int cap = 65536;
    char *buf = (char *)js_alloc(rt, (uint32_t)cap);
    if (!buf) return 0;

    struct HtmlOut o;
    o.buf = buf;
    o.cap = cap;
    o.pos = 0;
    o.overflow = 0;
    buf[0] = '\0';

    serialize_children(rt, node, &o);
    if (len) *len = o.pos;
    return buf;
}

char *js_dom_outer_html(JsRuntime *rt, JsDomNode *node, int *len) {
    int cap = 65536;
    char *buf = (char *)js_alloc(rt, (uint32_t)cap);
    if (!buf) return 0;

    struct HtmlOut o;
    o.buf = buf;
    o.cap = cap;
    o.pos = 0;
    o.overflow = 0;
    buf[0] = '\0';

    serialize_node(rt, node, &o);
    if (len) *len = o.pos;
    return buf;
}

int js_dom_render_html(JsRuntime *rt, struct JsDom *dom, char *out, int cap) {
    if (!dom || !out || cap <= 1) return -1;

    struct HtmlOut o;
    o.buf = out;
    o.cap = cap;
    o.pos = 0;
    o.overflow = 0;
    out[0] = '\0';

    serialize_node(rt, dom->root, &o);
    return o.overflow ? -1 : o.pos;
}

static JsObject *make_node_object(JsRuntime *rt, JsDomNode *n) {
    JsObject *o = js_object_new(rt, rt->object_proto);
    if (!o) return 0;
    o->host = n;

    if (n->type == JS_NODE_DOCUMENT) {
        o->kind = JS_OBJ_DOCUMENT;
        o->proto = g_document_proto;
    } else {
        o->kind = JS_OBJ_ELEMENT;
        o->proto = g_element_proto;
    }
    return o;
}

JsObject *js_dom_wrap(JsRuntime *rt, JsDomNode *n) {
    if (!n) return 0;
    if (n->wrapper) return n->wrapper;
    JsObject *o = make_node_object(rt, n);
    if (!o) return 0;
    o->get_hook = dom_get_hook;
    o->set_hook = dom_set_hook;
    n->wrapper = o;
    return o;
}

static JsValue wrap_node(JsRuntime *rt, JsDomNode *n) {
    if (!n) return js_null();
    JsObject *o = js_dom_wrap(rt, n);
    return o ? js_object_val(o) : js_null();
}

/* ============================================================
 * DOM 属性钩子
 * ============================================================ */

static JsObject *make_style_obj(JsRuntime *rt, JsDomNode *node);
static JsObject *make_classlist_obj(JsRuntime *rt, JsDomNode *node);

static JsListener *find_listener(JsDomNode *n, const char *type) {
    for (JsListener *l = n->listeners; l; l = l->next) {
        char t[32];
        js_string_to_utf8(l->type, t, (int)sizeof(t));
        int i = 0;
        while (t[i] && type[i] && t[i] == type[i]) i++;
        if (t[i] == '\0' && type[i] == '\0') return l;
    }
    return 0;
}

static void set_on_handler(JsRuntime *rt, JsDomNode *n, const char *type,
                           JsValue fn) {
    JsListener *l = find_listener(n, type);
    if (!js_is_callable(fn)) {
        if (l) {
            JsListener *prev = 0;
            for (JsListener *q = n->listeners; q; q = q->next) {
                if (q == l) {
                    if (prev) prev->next = q->next;
                    else n->listeners = q->next;
                    break;
                }
                prev = q;
            }
        }
        return;
    }

    if (!l) {
        l = (JsListener *)JS_MALLOC(sizeof(JsListener));
        if (!l) return;
        l->type = js_string_new_ascii(rt, type);
        l->fn = fn;
        l->next = n->listeners;
        n->listeners = l;
    } else {
        l->fn = fn;
    }
}

static JsValue node_get_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                             int *handled) {
    JsDomNode *n = obj_node(obj);
    if (!n) { *handled = 0; return js_undefined(); }

    *handled = 1;

    if (key_is(key, "nodeType")) {
        return js_number((double)n->type);
    }
    if (key_is(key, "nodeName") || key_is(key, "tagName")) {
        if (n->type == JS_NODE_DOCUMENT) return js_string_val(js_string_new_ascii(rt, "#document"));
        if (n->type == JS_NODE_TEXT) return js_string_val(js_string_new_ascii(rt, "#text"));
        if (!n->tag) return js_string_val(rt->str_empty);
        char up[32];
        int i = 0;
        for (; n->tag[i] && i < 31; i++) {
            char c = n->tag[i];
            if (c >= 'a' && c <= 'z') c -= 32;
            up[i] = c;
        }
        up[i] = '\0';
        return js_string_val(js_string_new_ascii(rt, up));
    }
    if (key_is(key, "id")) {
        const char *v = js_dom_attr(n, "id");
        return js_string_val(js_string_new_utf8(rt, v ? v : "", -1));
    }
    if (key_is(key, "className")) {
        const char *v = js_dom_attr(n, "class");
        return js_string_val(js_string_new_utf8(rt, v ? v : "", -1));
    }
    if (key_is(key, "textContent") || key_is(key, "innerText") ||
        key_is(key, "text")) {
        return js_string_val(node_text(rt, n));
    }
    if (key_is(key, "innerHTML")) {
        int len = 0;
        char *html = js_dom_inner_html(rt, n, &len);
        if (!html) return js_string_val(rt->str_empty);
        return js_string_val(js_string_new_utf8(rt, html, len));
    }
    if (key_is(key, "outerHTML")) {
        int len = 0;
        char *html = js_dom_outer_html(rt, n, &len);
        if (!html) return js_string_val(rt->str_empty);
        return js_string_val(js_string_new_utf8(rt, html, len));
    }
    if (key_is(key, "parentNode") || key_is(key, "parentElement")) {
        return wrap_node(rt, n->parent);
    }
    if (key_is(key, "firstChild")) return wrap_node(rt, n->first);
    if (key_is(key, "lastChild")) return wrap_node(rt, n->last);
    if (key_is(key, "nextSibling")) return wrap_node(rt, n->next);
    if (key_is(key, "previousSibling")) return wrap_node(rt, n->prev);
    if (key_is(key, "children") || key_is(key, "childNodes")) {
        JsObject *arr = js_array_new(rt, rt->array_proto, 8);
        int only_elem = key_is(key, "children");
        for (JsDomNode *c = n->first; c; c = c->next) {
            if (only_elem && c->type != JS_NODE_ELEMENT) continue;
            js_array_push(rt, arr, wrap_node(rt, c));
        }
        return js_object_val(arr);
    }
    if (key_is(key, "ownerDocument")) {
        return wrap_node(rt, n->dom ? n->dom->root : 0);
    }
    if (key_is(key, "style")) {
        JsObject *s = make_style_obj(rt, n);
        return s ? js_object_val(s) : js_undefined();
    }
    if (key_is(key, "classList")) {
        JsObject *s = make_classlist_obj(rt, n);
        return s ? js_object_val(s) : js_undefined();
    }
    if (key_is(key, "value") || key_is(key, "href") || key_is(key, "src") ||
        key_is(key, "type") || key_is(key, "name") ||
        key_is(key, "placeholder") || key_is(key, "title") ||
        key_is(key, "alt") || key_is(key, "lang") || key_is(key, "dir")) {
        char name[32];
        js_string_to_utf8(key, name, (int)sizeof(name));
        const char *v = js_dom_attr(n, name);
        return js_string_val(js_string_new_utf8(rt, v ? v : "", -1));
    }
    if (key_is(key, "checked") || key_is(key, "disabled") ||
        key_is(key, "selected") || key_is(key, "readOnly")) {
        char name[32];
        js_string_to_utf8(key, name, (int)sizeof(name));
        if (name[0] == 'r' && name[1] == 'e') {
            /* readOnly -> readonly */
            name[0] = 'r'; name[1] = 'e'; name[2] = 'a'; name[3] = 'd';
            name[4] = 'o'; name[5] = 'n'; name[6] = 'l'; name[7] = 'y';
            name[8] = '\0';
        }
        const char *v = js_dom_attr(n, name);
        return js_bool(v != 0);
    }
    if (key->len > 2 && key->data[0] == 'o' && key->data[1] == 'n') {
        char ev[32];
        js_string_to_utf8(key, ev, (int)sizeof(ev));
        JsListener *l = find_listener(n, ev + 2);
        return l ? l->fn : js_null();
    }
    if (key_is(key, "size") || key_is(key, "length")) {
        int count = 0;
        for (JsDomNode *c = n->first; c; c = c->next) count++;
        return js_number((double)count);
    }

    *handled = 0;
    return js_undefined();
}

static int node_set_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                         JsValue value) {
    JsDomNode *n = obj_node(obj);
    if (!n) return 0;

    if (key_is(key, "id")) {
        JsString *s = js_to_string(rt, value);
        char *v = js_string_dup_utf8(rt, s);
        js_dom_set_attr(n, "id", v ? v : "");
        return 1;
    }
    if (key_is(key, "className")) {
        JsString *s = js_to_string(rt, value);
        char *v = js_string_dup_utf8(rt, s);
        js_dom_set_attr(n, "class", v ? v : "");
        return 1;
    }
    if (key_is(key, "textContent") || key_is(key, "innerText") ||
        key_is(key, "text")) {
        JsString *s = js_to_string(rt, value);
        char *v = js_string_dup_utf8(rt, s);
        while (n->first) js_dom_remove(n->first);
        JsDomNode *tn = js_dom_create_node(n->dom, JS_NODE_TEXT, 0);
        if (tn) {
            tn->text = dom_strdup(v ? v : "");
            js_dom_append(n, tn);
        }
        return 1;
    }
    if (key_is(key, "innerHTML")) {
        JsString *s = js_to_string(rt, value);
        char *v = js_string_dup_utf8(rt, s);
        JsDomNode *frag = js_dom_parse_fragment(n->dom, v ? v : "",
                                                (int)(s ? s->len : 0));
        while (n->first) js_dom_remove(n->first);
        if (frag) {
            JsDomNode *c = frag->first;
            while (c) {
                JsDomNode *next = c->next;
                js_dom_remove(c);
                js_dom_append(n, c);
                c = next;
            }
        }
        return 1;
    }
    if (key_is(key, "value") || key_is(key, "href") ||
        key_is(key, "src") || key_is(key, "type") ||
        key_is(key, "name") || key_is(key, "placeholder") ||
        key_is(key, "title") || key_is(key, "alt") ||
        key_is(key, "lang") || key_is(key, "dir")) {
        char name[32];
        js_string_to_utf8(key, name, (int)sizeof(name));
        JsString *s = js_to_string(rt, value);
        char *v = js_string_dup_utf8(rt, s);
        js_dom_set_attr(n, name, v ? v : "");
        return 1;
    }
    if (key_is(key, "checked") || key_is(key, "disabled") ||
        key_is(key, "selected")) {
        char name[32];
        js_string_to_utf8(key, name, (int)sizeof(name));
        if (js_to_boolean(value)) js_dom_set_attr(n, name, "");
        else js_dom_remove_attr(n, name);
        return 1;
    }
    if (key->len > 2 && key->data[0] == 'o' && key->data[1] == 'n') {
        char ev[32];
        js_string_to_utf8(key, ev, (int)sizeof(ev));
        set_on_handler(rt, n, ev + 2, value);
        return 1;
    }

    return 0;
}

/* ============================================================
 * style / classList
 * ============================================================ */

static int style_set_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                          JsValue value) {
    JsDomNode *n = (JsDomNode *)obj->host;
    if (!n) return 0;

    char prop[64];
    js_string_to_utf8(key, prop, (int)sizeof(prop));

    /* camelCase -> kebab-case */
    char css[80];
    int p = 0;
    for (int i = 0; prop[i] && p < (int)sizeof(css) - 1; i++) {
        char c = prop[i];
        if (c >= 'A' && c <= 'Z') {
            if (p < (int)sizeof(css) - 2) css[p++] = '-';
            css[p++] = (char)(c + 32);
        } else {
            css[p++] = c;
        }
    }
    css[p] = '\0';

    JsString *vs = js_to_string(rt, value);
    char val[160];
    js_string_to_utf8(vs, val, (int)sizeof(val));

    const char *old = js_dom_attr(n, "style");
    char merged[1024];
    int mp = 0;
    merged[0] = '\0';

    if (old) {
        int i = 0;
        while (old[i]) {
            while (old[i] == ' ') i++;
            int start = i;
            while (old[i] && old[i] != ';') i++;
            int end = i;
            while (end > start && old[end - 1] == ' ') end--;

            int match = 1;
            int colon = -1;
            for (int k = start; k < end; k++) {
                if (old[k] == ':') { colon = k; break; }
            }
            if (colon > 0) {
                int pl = colon - start;
                int cl = p;
                if (pl != cl) match = 0;
                else {
                    for (int k = 0; k < cl; k++) {
                        char a = old[start + k];
                        char b = css[k];
                        if (a >= 'A' && a <= 'Z') a += 32;
                        if (a != b) { match = 0; break; }
                    }
                }
            } else {
                match = 0;
            }

            if (!match) {
                for (int k = start; k < end && mp < (int)sizeof(merged) - 2; k++) {
                    merged[mp++] = old[k];
                }
                merged[mp++] = ';';
                merged[mp++] = ' ';
            }

            if (old[i] == ';') i++;
        }
    }

    for (int i = 0; css[i] && mp < (int)sizeof(merged) - 1; i++) merged[mp++] = css[i];
    if (mp < (int)sizeof(merged) - 1) merged[mp++] = ':';
    if (mp < (int)sizeof(merged) - 1) merged[mp++] = ' ';
    for (int i = 0; val[i] && mp < (int)sizeof(merged) - 1; i++) merged[mp++] = val[i];
    merged[mp] = '\0';

    js_dom_set_attr(n, "style", merged);
    return 1;
}

static JsObject *make_style_obj(JsRuntime *rt, JsDomNode *node) {
    JsObject *o = js_object_new(rt, g_style_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_STYLE;
    o->host = node;
    o->set_hook = style_set_hook;
    return o;
}

static JsValue classlist_add(JsRuntime *rt, JsValue thisv, int argc,
                             JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o || o->kind != JS_OBJ_CLASSLIST) return js_undefined();
    JsDomNode *n = (JsDomNode *)o->host;
    if (!n) return js_undefined();

    for (int i = 0; i < argc; i++) {
        char cls[64];
        js_string_to_utf8(js_to_string(rt, argv[i]), cls, (int)sizeof(cls));
        if (class_has(n, cls)) continue;

        const char *old = js_dom_attr(n, "class");
        char merged[512];
        int p = 0;
        if (old) {
            for (int k = 0; old[k] && p < (int)sizeof(merged) - 2; k++) merged[p++] = old[k];
            if (p > 0 && merged[p - 1] != ' ') merged[p++] = ' ';
        }
        for (int k = 0; cls[k] && p < (int)sizeof(merged) - 1; k++) merged[p++] = cls[k];
        merged[p] = '\0';
        js_dom_set_attr(n, "class", merged);
    }
    return js_undefined();
}

static JsValue classlist_remove(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o || o->kind != JS_OBJ_CLASSLIST) return js_undefined();
    JsDomNode *n = (JsDomNode *)o->host;
    if (!n) return js_undefined();

    const char *old = js_dom_attr(n, "class");
    if (!old) return js_undefined();

    char merged[512];
    int mp = 0;
    int i = 0;

    while (old[i]) {
        while (old[i] == ' ') i++;
        int start = i;
        while (old[i] && old[i] != ' ') i++;
        int end = i;
        if (end <= start) break;

        int remove = 0;
        for (int k = 0; k < argc; k++) {
            char cls[64];
            js_string_to_utf8(js_to_string(rt, argv[k]), cls, (int)sizeof(cls));
            int cl = 0;
            while (cls[cl]) cl++;
            if (end - start == cl) {
                int m = 0;
                while (m < cl && old[start + m] == cls[m]) m++;
                if (m == cl) remove = 1;
            }
        }

        if (!remove) {
            if (mp > 0 && mp < (int)sizeof(merged) - 1) merged[mp++] = ' ';
            for (int k = start; k < end && mp < (int)sizeof(merged) - 1; k++) {
                merged[mp++] = old[k];
            }
        }
    }
    merged[mp] = '\0';
    js_dom_set_attr(n, "class", merged);
    return js_undefined();
}

static JsValue classlist_contains(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o || o->kind != JS_OBJ_CLASSLIST) return js_bool(0);
    JsDomNode *n = (JsDomNode *)o->host;
    if (!n) return js_bool(0);

    char cls[64];
    js_string_to_utf8(js_to_string(rt, arg_dom(argv, argc, 0)), cls,
                      (int)sizeof(cls));
    return js_bool(class_has(n, cls));
}

static JsValue classlist_toggle(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o || o->kind != JS_OBJ_CLASSLIST) return js_bool(0);
    JsDomNode *n = (JsDomNode *)o->host;
    if (!n) return js_bool(0);

    char cls[64];
    js_string_to_utf8(js_to_string(rt, arg_dom(argv, argc, 0)), cls,
                      (int)sizeof(cls));

    if (class_has(n, cls)) {
        JsValue a[1];
        a[0] = arg_dom(argv, argc, 0);
        classlist_remove(rt, thisv, 1, a, 0);
        return js_bool(0);
    }

    JsValue a[1];
    a[0] = arg_dom(argv, argc, 0);
    classlist_add(rt, thisv, 1, a, 0);
    return js_bool(1);
}

static JsObject *make_classlist_obj(JsRuntime *rt, JsDomNode *node) {
    JsObject *o = js_object_new(rt, g_classlist_proto);
    if (!o) return 0;
    o->kind = JS_OBJ_CLASSLIST;
    o->host = node;
    return o;
}

/* ============================================================
 * 辅助
 * ============================================================ */

static int strlen_utf8_local(const char *s) {
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static JsObject *this_obj_rt(JsRuntime *rt, JsValue thisv) {
    if (thisv.type == JS_OBJ) return thisv.u.o;
    return js_to_object(rt, thisv);
}

static JsValue arg_dom(JsValue *argv, int argc, int i) {
    return (i < argc) ? argv[i] : js_undefined();
}

static JsDomNode *this_node(JsRuntime *rt, JsValue thisv) {
    if (thisv.type != JS_OBJ) return 0;
    if (thisv.u.o->kind != JS_OBJ_ELEMENT &&
        thisv.u.o->kind != JS_OBJ_DOCUMENT) return 0;
    return (JsDomNode *)thisv.u.o->host;
}

static char *jsval_utf8(JsRuntime *rt, JsValue v) {
    JsString *s = js_to_string(rt, v);
    if (rt->has_exception) return 0;
    return js_string_dup_utf8(rt, s);
}

/* ============================================================
 * 元素 / 文档方法
 * ============================================================ */

static JsValue el_get_attribute(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();
    char *name = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!name) return js_undefined();
    const char *v = js_dom_attr(n, name);
    if (!v) return js_null();
    return js_string_val(js_string_new_utf8(rt, v, -1));
}

static JsValue el_set_attribute(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();
    char *name = jsval_utf8(rt, arg_dom(argv, argc, 0));
    char *val = jsval_utf8(rt, arg_dom(argv, argc, 1));
    if (!name) return js_undefined();
    js_dom_set_attr(n, name, val ? val : "");
    return js_undefined();
}

static JsValue el_remove_attribute(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();
    char *name = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (name) js_dom_remove_attr(n, name);
    return js_undefined();
}

static JsValue el_has_attribute(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_bool(0);
    char *name = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!name) return js_bool(0);
    return js_bool(js_dom_attr(n, name) != 0);
}

static JsValue el_append_child(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();

    JsValue cv = arg_dom(argv, argc, 0);
    if (cv.type != JS_OBJ || cv.u.o->kind != JS_OBJ_ELEMENT) {
        js_throw_type(rt, "appendChild requires a DOM node");
        return js_undefined();
    }
    JsDomNode *child = (JsDomNode *)cv.u.o->host;
    if (!child || child == n) return js_undefined();

    if (child->parent) js_dom_remove(child);
    js_dom_append(n, child);
    return cv;
}

static JsValue el_insert_before(JsRuntime *rt, JsValue thisv, int argc,
                                JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();

    JsValue cv = arg_dom(argv, argc, 0);
    JsValue rv = arg_dom(argv, argc, 1);
    if (cv.type != JS_OBJ || cv.u.o->kind != JS_OBJ_ELEMENT) return js_undefined();

    JsDomNode *child = (JsDomNode *)cv.u.o->host;
    if (!child) return js_undefined();
    if (child->parent) js_dom_remove(child);

    JsDomNode *ref = 0;
    if (rv.type == JS_OBJ && rv.u.o->kind == JS_OBJ_ELEMENT) {
        ref = (JsDomNode *)rv.u.o->host;
    }

    if (!ref) {
        js_dom_append(n, child);
        return cv;
    }

    child->parent = n;
    child->next = ref;
    child->prev = ref->prev;
    if (ref->prev) ref->prev->next = child;
    else n->first = child;
    ref->prev = child;
    return cv;
}

static void insert_before_node(JsDomNode *parent, JsDomNode *child,
                               JsDomNode *ref) {
    if (!parent || !child) return;
    if (child == ref) return;
    if (child->parent == parent && child->next == ref) return;

    if (child->parent) js_dom_remove(child);
    if (!ref) {
        js_dom_append(parent, child);
        return;
    }
    child->parent = parent;
    child->next = ref;
    child->prev = ref->prev;
    if (ref->prev) ref->prev->next = child;
    else parent->first = child;
    ref->prev = child;
}

static JsValue el_insert_adjacent(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();

    char *pos = jsval_utf8(rt, arg_dom(argv, argc, 0));
    char *html = jsval_utf8(rt, arg_dom(argv, argc, 1));
    if (!pos || !html) return js_undefined();

    JsDomNode *frag = js_dom_parse_fragment(n->dom, html,
                                            (int)strlen_utf8_local(html));
    if (!frag) return js_undefined();

    int beforebegin = 0, afterbegin = 0, beforeend = 0, afterend = 0;
    {
        const char *p = pos;
        if (p[0] == 'b' && p[1] == 'e' && p[2] == 'f' && p[3] == 'o' &&
            p[4] == 'r' && p[5] == 'e') {
            if (p[6] == 'b') beforebegin = 1;
            else if (p[6] == 'e') beforeend = 1;
        } else if (p[0] == 'a' && p[1] == 'f' && p[2] == 't') {
            if (p[5] == 'b') afterbegin = 1;
            else afterend = 1;
        }
    }

    JsDomNode *parent = beforebegin || afterend ? n->parent : n;
    if (!parent) return js_undefined();

    JsDomNode *ref = 0;
    if (beforebegin) ref = n;
    else if (afterbegin) ref = n->first;
    else if (afterend) ref = n->next;

    JsDomNode *c = frag->first;
    while (c) {
        JsDomNode *next = c->next;
        js_dom_remove(c);

        if (beforeend || afterbegin) {
            if (afterbegin) {
                insert_before_node(parent, c, ref);
                ref = c;
            } else {
                js_dom_append(parent, c);
            }
        } else {
            insert_before_node(parent, c, ref);
        }
        c = next;
    }

    return js_undefined();
}

static void prepend_or_append(JsRuntime *rt, JsDomNode *n, int argc,
                              JsValue *argv, int at_end) {
    if (!n) return;

    JsDomNode *ref = at_end ? 0 : n->first;
    for (int i = 0; i < argc; i++) {
        JsDomNode *child = 0;

        if (argv[i].type == JS_OBJ && argv[i].u.o->kind == JS_OBJ_ELEMENT) {
            child = (JsDomNode *)argv[i].u.o->host;
        } else if (argv[i].type != JS_UNDEF && argv[i].type != JS_NULL) {
            char *text = jsval_utf8(rt, argv[i]);
            if (text) {
                child = js_dom_create_node(n->dom, JS_NODE_TEXT, 0);
                if (child) child->text = dom_strdup(text);
            }
        }

        if (!child) continue;

        if (at_end) {
            if (child->parent) js_dom_remove(child);
            js_dom_append(n, child);
        } else {
            insert_before_node(n, child, ref);
            ref = child;
        }
    }
}

static JsValue el_prepend(JsRuntime *rt, JsValue thisv, int argc,
                          JsValue *argv, int constructing) {
    (void)constructing;
    prepend_or_append(rt, this_node(rt, thisv), argc, argv, 0);
    return js_undefined();
}

static JsValue el_append(JsRuntime *rt, JsValue thisv, int argc,
                         JsValue *argv, int constructing) {
    (void)constructing;
    prepend_or_append(rt, this_node(rt, thisv), argc, argv, 1);
    return js_undefined();
}

static JsValue el_remove_child(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();
    JsValue cv = arg_dom(argv, argc, 0);
    if (cv.type != JS_OBJ || cv.u.o->kind != JS_OBJ_ELEMENT) {
        js_throw_type(rt, "removeChild requires a DOM node");
        return js_undefined();
    }
    JsDomNode *child = (JsDomNode *)cv.u.o->host;
    if (child && child->parent == n) js_dom_remove(child);
    return cv;
}

static JsValue el_remove(JsRuntime *rt, JsValue thisv, int argc, JsValue *argv,
                         int constructing) {
    (void)rt;
    (void)argc;
    (void)argv;
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (n) js_dom_remove(n);
    return js_undefined();
}

static JsValue el_contains(JsRuntime *rt, JsValue thisv, int argc,
                           JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    JsValue cv = arg_dom(argv, argc, 0);
    if (!n || cv.type != JS_OBJ || cv.u.o->kind != JS_OBJ_ELEMENT) {
        return js_bool(0);
    }
    JsDomNode *target = (JsDomNode *)cv.u.o->host;
    while (target) {
        if (target == n) return js_bool(1);
        target = target->parent;
    }
    return js_bool(0);
}

static int collect_one(JsRuntime *rt, JsDomNode *n, const char *sel,
                       JsObject *out) {
    int count = 0;
    if (!n) return 0;
    if (n->type == JS_NODE_ELEMENT && sel_match(n, sel)) {
        js_array_push(rt, out, wrap_node(rt, n));
        count++;
    }
    for (JsDomNode *c = n->first; c; c = c->next) {
        count += collect_one(rt, c, sel, out);
    }
    return count;
}

static JsValue el_query_selector(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_null();
    char *sel = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!sel) return js_null();

    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_ELEMENT && sel_match(c, sel)) {
            return wrap_node(rt, c);
        }
        JsObject *tmp = js_array_new(rt, rt->array_proto, 1);
        if (collect_one(rt, c, sel, tmp) > 0) {
            return js_array_get(rt, tmp, 0);
        }
    }
    return js_null();
}

static JsValue el_query_selector_all(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    JsObject *out = js_array_new(rt, rt->array_proto, 8);
    if (n) {
        char *sel = jsval_utf8(rt, arg_dom(argv, argc, 0));
        if (sel) collect_one(rt, n, sel, out);
    }
    return js_object_val(out);
}

static void walk_tag(JsRuntime *rt, JsDomNode *n, const char *tag,
                     JsObject *out) {
    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_ELEMENT) {
            int all = (tag[0] == '*' && tag[1] == '\0');
            if (all || tag_is(c, tag)) {
                js_array_push(rt, out, wrap_node(rt, c));
            }
        }
        walk_tag(rt, c, tag, out);
    }
}

static JsValue el_get_by_tag(JsRuntime *rt, JsValue thisv, int argc,
                             JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    JsObject *out = js_array_new(rt, rt->array_proto, 8);
    if (!n) return js_object_val(out);
    char *tag = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!tag) return js_object_val(out);
    walk_tag(rt, n, tag, out);
    return js_object_val(out);
}

static void walk_class(JsRuntime *rt, JsDomNode *n, const char *cls,
                       JsObject *out) {
    for (JsDomNode *c = n->first; c; c = c->next) {
        if (c->type == JS_NODE_ELEMENT && class_has(c, cls)) {
            js_array_push(rt, out, wrap_node(rt, c));
        }
        walk_class(rt, c, cls, out);
    }
}

static JsValue el_get_by_class(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    JsObject *out = js_array_new(rt, rt->array_proto, 8);
    if (!n) return js_object_val(out);
    char *cls = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!cls) return js_object_val(out);
    walk_class(rt, n, cls, out);
    return js_object_val(out);
}

static JsValue el_closest(JsRuntime *rt, JsValue thisv, int argc,
                          JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    char *sel = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!n || !sel) return js_null();
    while (n) {
        if (n->type == JS_NODE_ELEMENT && sel_match(n, sel)) {
            return wrap_node(rt, n);
        }
        n = n->parent;
    }
    return js_null();
}

/* ============================================================
 * 事件
 * ============================================================ */

static int event_stopped(JsRuntime *rt, JsObject *ev) {
    JsValue v = js_obj_get(rt, ev, js_string_new_ascii(rt, "__stopped"));
    return js_to_boolean(v);
}

static JsValue event_prevent_default(JsRuntime *rt, JsValue thisv, int argc,
                                     JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_OBJ) {
        js_obj_define(rt, thisv.u.o, js_string_new_ascii(rt, "defaultPrevented"),
                      js_bool(1), JS_PROP_ENUMERABLE);
    }
    return js_undefined();
}

static JsValue event_stop_propagation(JsRuntime *rt, JsValue thisv, int argc,
                                      JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    if (thisv.type == JS_OBJ) {
        js_obj_define(rt, thisv.u.o, js_string_new_ascii(rt, "__stopped"),
                      js_bool(1), 0);
    }
    return js_undefined();
}

JsValue js_dom_make_event(JsRuntime *rt, JsString *type, JsDomNode *target) {
    JsObject *e = js_object_new(rt, g_event_proto);
    if (!e) return js_undefined();
    e->kind = JS_OBJ_EVENT;
    e->host = target;

    js_obj_define(rt, e, js_string_new_ascii(rt, "type"), js_string_val(type),
                  JS_PROP_ENUMERABLE);
    js_obj_define(rt, e, js_string_new_ascii(rt, "target"),
                  wrap_node(rt, target), JS_PROP_ENUMERABLE);
    js_obj_define(rt, e, js_string_new_ascii(rt, "currentTarget"),
                  wrap_node(rt, target), JS_PROP_ENUMERABLE);
    js_obj_define(rt, e, js_string_new_ascii(rt, "bubbles"), js_bool(1),
                  JS_PROP_ENUMERABLE);
    js_obj_define(rt, e, js_string_new_ascii(rt, "cancelable"), js_bool(1),
                  JS_PROP_ENUMERABLE);
    js_obj_define(rt, e, js_string_new_ascii(rt, "defaultPrevented"),
                  js_bool(0), JS_PROP_ENUMERABLE);
    js_builtin_add(rt, e, "preventDefault", event_prevent_default, 0);
    js_builtin_add(rt, e, "stopPropagation", event_stop_propagation, 0);
    js_builtin_add(rt, e, "stopImmediatePropagation", event_stop_propagation, 0);
    return js_object_val(e);
}

static int invoke_listeners(JsRuntime *rt, JsDomNode *n, JsString *type,
                            JsValue event) {
    int count = 0;
    for (JsListener *l = n->listeners; l; l = l->next) {
        if (!js_string_equal(l->type, type)) continue;
        if (!js_is_callable(l->fn)) continue;

        JsValue args[1];
        args[0] = event;
        js_call(rt, l->fn, wrap_node(rt, n), 1, args);
        count++;
        if (rt->has_exception) break;
        if (event.type == JS_OBJ && event_stopped(rt, event.u.o)) break;
    }
    return count;
}

void js_dom_dispatch(JsRuntime *rt, JsString *type, JsDomNode *target) {
    if (!target || !rt->document) return;
    if (rt->event_depth > 8) return;

    JsValue event = js_dom_make_event(rt, type, target);
    if (rt->has_exception) return;

    rt->event_depth++;

    JsDomNode *n = target;
    while (n) {
        if (event.type == JS_OBJ) {
            js_obj_define(rt, event.u.o,
                          js_string_new_ascii(rt, "currentTarget"),
                          wrap_node(rt, n), JS_PROP_ENUMERABLE);
        }
        invoke_listeners(rt, n, type, event);
        if (rt->has_exception) break;
        if (event.type == JS_OBJ && event_stopped(rt, event.u.o)) break;
        n = n->parent;
    }

    rt->event_depth--;
    js_run_jobs(rt);
}

void js_dom_dispatch_window(JsRuntime *rt, JsString *type) {
    if (!g_window_listeners) return;
    JsValue event = js_dom_make_event(rt, type, rt->dom ? rt->dom->root : 0);
    if (rt->has_exception) return;
    invoke_listeners(rt, g_window_listeners, type, event);
    if (rt->has_exception) js_take_exception(rt);
    js_run_jobs(rt);
}

int js_click(JsRuntime *rt, int js_id) {
    if (!rt || !rt->dom || js_id <= 0) return 0;

    JsDomNode *stack[512];
    int sp = 0;
    stack[sp++] = rt->dom->root;

    while (sp > 0) {
        JsDomNode *n = stack[--sp];
        if (n->js_id == js_id) {
            JsString *type = js_string_new_ascii(rt, "click");
            js_dom_dispatch(rt, type, n);
            return 1;
        }
        for (JsDomNode *c = n->last; c; c = c->prev) {
            if (sp < 512) stack[sp++] = c;
        }
    }
    return 0;
}

static JsValue el_add_listener(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o) return js_undefined();

    JsDomNode *n = 0;
    if (o->kind == JS_OBJ_ELEMENT || o->kind == JS_OBJ_DOCUMENT) {
        n = (JsDomNode *)o->host;
    } else if (g_window_listeners && o == rt->window) {
        n = g_window_listeners;
    }
    if (!n) return js_undefined();

    JsValue fn = arg_dom(argv, argc, 1);
    if (!js_is_callable(fn)) return js_undefined();

    JsString *type = js_to_string(rt, arg_dom(argv, argc, 0));
    if (rt->has_exception) return js_undefined();

    for (JsListener *l = n->listeners; l; l = l->next) {
        if (js_string_equal(l->type, type) && js_strict_equal(l->fn, fn)) {
            return js_undefined();
        }
    }

    JsListener *l = (JsListener *)JS_MALLOC(sizeof(JsListener));
    if (!l) return js_undefined();
    l->type = type;
    l->fn = fn;
    l->next = n->listeners;
    n->listeners = l;
    return js_undefined();
}

static JsValue el_remove_listener(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)constructing;
    JsObject *o = this_obj_rt(rt, thisv);
    if (!o) return js_undefined();

    JsDomNode *n = 0;
    if (o->kind == JS_OBJ_ELEMENT || o->kind == JS_OBJ_DOCUMENT) {
        n = (JsDomNode *)o->host;
    } else if (g_window_listeners && o == rt->window) {
        n = g_window_listeners;
    }
    if (!n) return js_undefined();

    JsValue fn = arg_dom(argv, argc, 1);
    JsString *type = js_to_string(rt, arg_dom(argv, argc, 0));
    if (rt->has_exception) return js_undefined();

    JsListener *prev = 0;
    JsListener *cur = n->listeners;
    while (cur) {
        if (js_string_equal(cur->type, type) && js_strict_equal(cur->fn, fn)) {
            if (prev) prev->next = cur->next;
            else n->listeners = cur->next;
            return js_undefined();
        }
        prev = cur;
        cur = cur->next;
    }
    return js_undefined();
}

static JsValue el_click_method(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)argc;
    (void)argv;
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (n) {
        JsString *type = js_string_new_ascii(rt, "click");
        js_dom_dispatch(rt, type, n);
    }
    return js_undefined();
}

static JsValue el_dispatch_event(JsRuntime *rt, JsValue thisv, int argc,
                                 JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    JsValue ev = arg_dom(argv, argc, 0);
    if (!n || ev.type != JS_OBJ) return js_bool(0);

    JsValue tv = js_obj_get(rt, ev.u.o, js_string_new_ascii(rt, "type"));
    JsString *type = (tv.type == JS_STR) ? tv.u.s
                                         : js_string_new_ascii(rt, "event");

    rt->event_depth++;
    JsDomNode *cur = n;
    while (cur) {
        invoke_listeners(rt, cur, type, ev);
        if (rt->has_exception) break;
        if (event_stopped(rt, ev.u.o)) break;
        cur = cur->parent;
    }
    rt->event_depth--;
    js_run_jobs(rt);
    return js_bool(1);
}

/* ============================================================
 * document
 * ============================================================ */

static JsValue doc_get_by_id(JsRuntime *rt, JsValue thisv, int argc,
                             JsValue *argv, int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_null();
    char *id = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!id) return js_null();
    JsDomNode *found = find_by_id(n, id);
    return found ? wrap_node(rt, found) : js_null();
}

static JsValue doc_create_element(JsRuntime *rt, JsValue thisv, int argc,
                                  JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    char *tag = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!tag) return js_undefined();

    char low[32];
    int i = 0;
    for (; tag[i] && i < 31; i++) {
        char c = tag[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        low[i] = c;
    }
    low[i] = '\0';

    JsDomNode *n = js_dom_create_node(rt->dom, JS_NODE_ELEMENT, low);
    if (!n) return js_null();
    n->dom = rt->dom;
    return wrap_node(rt, n);
}

static JsValue doc_create_text(JsRuntime *rt, JsValue thisv, int argc,
                               JsValue *argv, int constructing) {
    (void)thisv;
    (void)constructing;
    char *text = jsval_utf8(rt, arg_dom(argv, argc, 0));
    if (!text) return js_undefined();

    JsDomNode *n = js_dom_create_node(rt->dom, JS_NODE_TEXT, 0);
    if (!n) return js_null();
    n->text = dom_strdup(text);
    return wrap_node(rt, n);
}

static JsValue doc_create_fragment(JsRuntime *rt, JsValue thisv, int argc,
                                   JsValue *argv, int constructing) {
    (void)thisv;
    (void)argc;
    (void)argv;
    (void)constructing;
    JsDomNode *n = js_dom_create_node(rt->dom, JS_NODE_ELEMENT, "fragment");
    if (!n) return js_null();
    return wrap_node(rt, n);
}

static JsValue doc_write(JsRuntime *rt, JsValue thisv, int argc, JsValue *argv,
                         int constructing) {
    (void)constructing;
    JsDomNode *n = this_node(rt, thisv);
    if (!n) return js_undefined();
    JsDomNode *body = (n->type == JS_NODE_DOCUMENT && n->dom) ? n->dom->body : n;
    if (!body) return js_undefined();

    for (int i = 0; i < argc; i++) {
        char *text = jsval_utf8(rt, argv[i]);
        if (!text) continue;
        int len = strlen_utf8_local(text);
        JsDomNode *frag = js_dom_parse_fragment(n->dom, text, len);
        if (!frag) continue;
        JsDomNode *c = frag->first;
        while (c) {
            JsDomNode *next = c->next;
            js_dom_remove(c);
            js_dom_append(body, c);
            c = next;
        }
    }
    return js_undefined();
}

/* ============================================================
 * 原型安装与绑定
 * ============================================================ */

static void define_dom_proto_methods(JsRuntime *rt) {
    js_builtin_add(rt, g_element_proto, "getAttribute", el_get_attribute, 0);
    js_builtin_add(rt, g_element_proto, "setAttribute", el_set_attribute, 0);
    js_builtin_add(rt, g_element_proto, "removeAttribute", el_remove_attribute, 0);
    js_builtin_add(rt, g_element_proto, "hasAttribute", el_has_attribute, 0);
    js_builtin_add(rt, g_element_proto, "appendChild", el_append_child, 0);
    js_builtin_add(rt, g_element_proto, "insertBefore", el_insert_before, 0);
    js_builtin_add(rt, g_element_proto, "insertAdjacentHTML", el_insert_adjacent, 0);
    js_builtin_add(rt, g_element_proto, "prepend", el_prepend, 0);
    js_builtin_add(rt, g_element_proto, "append", el_append, 0);
    js_builtin_add(rt, g_element_proto, "removeChild", el_remove_child, 0);
    js_builtin_add(rt, g_element_proto, "remove", el_remove, 0);
    js_builtin_add(rt, g_element_proto, "contains", el_contains, 0);
    js_builtin_add(rt, g_element_proto, "querySelector", el_query_selector, 0);
    js_builtin_add(rt, g_element_proto, "querySelectorAll", el_query_selector_all, 0);
    js_builtin_add(rt, g_element_proto, "getElementsByTagName", el_get_by_tag, 0);
    js_builtin_add(rt, g_element_proto, "getElementsByClassName", el_get_by_class, 0);
    js_builtin_add(rt, g_element_proto, "closest", el_closest, 0);
    js_builtin_add(rt, g_element_proto, "addEventListener", el_add_listener, 0);
    js_builtin_add(rt, g_element_proto, "removeEventListener",
                   el_remove_listener, 0);
    js_builtin_add(rt, g_element_proto, "dispatchEvent", el_dispatch_event, 0);
    js_builtin_add(rt, g_element_proto, "click", el_click_method, 0);

    js_builtin_add(rt, g_document_proto, "getElementById", doc_get_by_id, 0);
    js_builtin_add(rt, g_document_proto, "getElementsByTagName", el_get_by_tag, 0);
    js_builtin_add(rt, g_document_proto, "getElementsByClassName",
                   el_get_by_class, 0);
    js_builtin_add(rt, g_document_proto, "querySelector", el_query_selector, 0);
    js_builtin_add(rt, g_document_proto, "querySelectorAll",
                   el_query_selector_all, 0);
    js_builtin_add(rt, g_document_proto, "createElement", doc_create_element, 0);
    js_builtin_add(rt, g_document_proto, "createTextNode", doc_create_text, 0);
    js_builtin_add(rt, g_document_proto, "createDocumentFragment",
                   doc_create_fragment, 0);
    js_builtin_add(rt, g_document_proto, "addEventListener", el_add_listener, 0);
    js_builtin_add(rt, g_document_proto, "removeEventListener",
                   el_remove_listener, 0);
    js_builtin_add(rt, g_document_proto, "write", doc_write, 0);

    js_builtin_add(rt, g_classlist_proto, "add", classlist_add, 0);
    js_builtin_add(rt, g_classlist_proto, "remove", classlist_remove, 0);
    js_builtin_add(rt, g_classlist_proto, "toggle", classlist_toggle, 0);
    js_builtin_add(rt, g_classlist_proto, "contains", classlist_contains, 0);
}

static void dom_protos_init(JsRuntime *rt) {
    if (g_dom_rt == rt) return;
    g_dom_rt = rt;

    g_node_proto = js_object_new(rt, rt->object_proto);
    g_element_proto = js_object_new(rt, g_node_proto);
    g_document_proto = js_object_new(rt, g_node_proto);
    g_event_proto = js_object_new(rt, rt->object_proto);
    g_style_proto = js_object_new(rt, rt->object_proto);
    g_classlist_proto = js_object_new(rt, rt->object_proto);

    define_dom_proto_methods(rt);

    if (g_window_listeners) JS_FREE(g_window_listeners);
    g_window_listeners = (JsDomNode *)JS_MALLOC(sizeof(JsDomNode));
    if (g_window_listeners) {
        uint8_t *p = (uint8_t *)g_window_listeners;
        for (uint32_t i = 0; i < sizeof(JsDomNode); i++) p[i] = 0;
    }
}

static void define_location(JsRuntime *rt, const char *url) {
    JsObject *loc = js_object_new(rt, rt->object_proto);
    rt->location = loc;

    const char *href = url ? url : "";
    const char *colon = 0;
    const char *host = 0;

    for (const char *p = href; *p; p++) {
        if (*p == ':' && !colon) colon = p;
        if (p[0] == '/' && p[1] == '/' && !host) host = p + 2;
    }

    char proto[16];
    int pl = 0;
    if (colon) {
        for (const char *p = href; p < colon && pl < 15; p++) proto[pl++] = *p;
        proto[pl++] = ':';
    }
    proto[pl] = '\0';

    char hostbuf[128];
    hostbuf[0] = '\0';
    if (host) {
        int i = 0;
        while (host[i] && host[i] != '/' && i < 127) {
            hostbuf[i] = host[i];
            i++;
        }
        hostbuf[i] = '\0';
    }

    js_builtin_value(rt, loc, "href",
                     js_string_val(js_string_new_utf8(rt, href, -1)));
    js_builtin_value(rt, loc, "protocol",
                     js_string_val(js_string_new_ascii(rt, proto)));
    js_builtin_value(rt, loc, "host",
                     js_string_val(js_string_new_utf8(rt, hostbuf, -1)));
    js_builtin_value(rt, loc, "hostname",
                     js_string_val(js_string_new_utf8(rt, hostbuf, -1)));
    js_builtin_value(rt, loc, "pathname", js_string_val(js_string_new_ascii(rt, "/")));
    js_builtin_value(rt, loc, "search", js_string_val(rt->str_empty));
    js_builtin_value(rt, loc, "hash", js_string_val(rt->str_empty));

    js_builtin_value(rt, rt->global, "location", js_object_val(loc));
}

void js_bind_dom(JsRuntime *rt, struct JsDom *dom, const char *url) {
    if (!rt) return;

    {
        int i = 0;
        if (url) {
            while (url[i] && i < (int)sizeof(g_page_url) - 1) {
                g_page_url[i] = url[i];
                i++;
            }
        }
        g_page_url[i] = '\0';
    }

    dom_protos_init(rt);

    rt->dom = dom;
    if (dom) dom->rt = rt;

    rt->window = rt->global;
    js_builtin_value(rt, rt->global, "window", js_object_val(rt->global));
    js_builtin_value(rt, rt->global, "self", js_object_val(rt->global));
    js_builtin_value(rt, rt->global, "top", js_object_val(rt->global));
    js_builtin_value(rt, rt->global, "parent", js_object_val(rt->global));

    if (dom && dom->root) {
        rt->document = js_dom_wrap(rt, dom->root);
        if (rt->document) {
            rt->document->proto = g_document_proto;
            rt->document->get_hook = dom_get_hook;
            rt->document->set_hook = dom_set_hook;
            js_builtin_value(rt, rt->global, "document",
                             js_object_val(rt->document));
        }
    }

    define_location(rt, url);

    JsObject *nav = js_object_new(rt, rt->object_proto);
    js_builtin_value(rt, nav, "userAgent",
                     js_string_val(js_string_new_ascii(rt, "SaylterOS/" SAYLTER_VERSION)));
    js_builtin_value(rt, nav, "platform",
                     js_string_val(js_string_new_ascii(rt, "SaylterOS")));
    js_builtin_value(rt, nav, "language",
                     js_string_val(js_string_new_ascii(rt, "en-US")));
    {
        JsObject *langs = js_array_new(rt, rt->array_proto, 2);
        js_array_push(rt, langs,
                      js_string_val(js_string_new_ascii(rt, "en-US")));
        js_array_push(rt, langs,
                      js_string_val(js_string_new_ascii(rt, "en")));
        js_builtin_value(rt, nav, "languages", js_object_val(langs));
    }
    js_builtin_value(rt, rt->global, "navigator", js_object_val(nav));

    js_builtin_value(rt, rt->global, "innerWidth", js_number(1280));
    js_builtin_value(rt, rt->global, "innerHeight", js_number(720));
    js_builtin_value(rt, rt->global, "devicePixelRatio", js_number(1));
    js_builtin_value(rt, rt->global, "name", js_string_val(rt->str_empty));
}

/* document.body / head / title 通过钩子处理 */
static JsValue document_extra_get(JsRuntime *rt, JsObject *obj, JsString *key,
                                  int *handled) {
    JsDomNode *n = obj_node(obj);
    if (!n || n->type != JS_NODE_DOCUMENT) { *handled = 0; return js_undefined(); }

    if (key_is(key, "body")) {
        *handled = 1;
        return wrap_node(rt, n->dom ? n->dom->body : 0);
    }
    if (key_is(key, "head")) {
        *handled = 1;
        return wrap_node(rt, n->dom ? n->dom->head : 0);
    }
    if (key_is(key, "documentElement")) {
        *handled = 1;
        return wrap_node(rt, n->dom ? n->dom->html : 0);
    }
    if (key_is(key, "title")) {
        *handled = 1;
        JsDomNode *head = n->dom ? n->dom->head : 0;
        if (!head) return js_string_val(rt->str_empty);
        JsDomNode *t = head->first;
        while (t) {
            if (tag_is(t, "title")) return js_string_val(node_text(rt, t));
            t = t->next;
        }
        return js_string_val(rt->str_empty);
    }
    if (key_is(key, "readyState")) {
        *handled = 1;
        return js_string_val(js_string_new_ascii(rt, "complete"));
    }

    *handled = 0;
    return js_undefined();
}

static int document_extra_set(JsRuntime *rt, JsObject *obj, JsString *key,
                              JsValue v) {
    JsDomNode *n = obj_node(obj);
    if (!n || n->type != JS_NODE_DOCUMENT) return 0;

    if (key_is(key, "title")) {
        JsString *s = js_to_string(rt, v);
        char *text = js_string_dup_utf8(rt, s);

        JsDomNode *head = n->dom ? n->dom->head : 0;
        if (!head) return 1;

        JsDomNode *t = head->first;
        while (t) {
            if (tag_is(t, "title")) break;
            t = t->next;
        }
        if (!t) {
            t = js_dom_create_node(n->dom, JS_NODE_ELEMENT, "title");
            if (!t) return 1;
            js_dom_append(head, t);
        }
        while (t->first) js_dom_remove(t->first);
        JsDomNode *tn = js_dom_create_node(n->dom, JS_NODE_TEXT, 0);
        if (tn) {
            tn->text = dom_strdup(text ? text : "");
            js_dom_append(t, tn);
        }
        return 1;
    }
    return 0;
}

static JsValue dom_get_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                            int *handled) {
    if (obj->kind == JS_OBJ_DOCUMENT) {
        JsValue v = document_extra_get(rt, obj, key, handled);
        if (*handled) return v;
    }
    return node_get_hook(rt, obj, key, handled);
}

static int dom_set_hook(JsRuntime *rt, JsObject *obj, JsString *key,
                        JsValue value) {
    if (obj->kind == JS_OBJ_DOCUMENT) {
        if (document_extra_set(rt, obj, key, value)) return 1;
    }
    return node_set_hook(rt, obj, key, value);
}

/* ============================================================
 * 片段解析与脚本
 * ============================================================ */

JsDomNode *js_dom_parse_fragment(struct JsDom *dom, const char *html, int len) {
    if (!dom || !html) return 0;

    JsDomNode *holder = js_dom_create_node(dom, JS_NODE_ELEMENT, "fragment");
    if (!holder) return 0;

    struct DomParser p;
    uint8_t *pp = (uint8_t *)&p;
    for (uint32_t i = 0; i < (uint32_t)sizeof(p); i++) pp[i] = 0;
    p.dom = dom;
    p.s = html;
    p.len = len;
    p.cur = holder;
    p.fragment = 1;

    while (p.pos < p.len) {
        if (p.s[p.pos] == '<') {
            if (p.pos + 3 < p.len && p.s[p.pos + 1] == '!' &&
                p.s[p.pos + 2] == '-' && p.s[p.pos + 3] == '-') {
                p.pos += 4;
                while (p.pos + 2 < p.len &&
                       !(p.s[p.pos] == '-' && p.s[p.pos + 1] == '-' &&
                         p.s[p.pos + 2] == '>')) {
                    p.pos++;
                }
                p.pos += 3;
                continue;
            }
            p_parse_tag(&p);
        } else {
            int start = p.pos;
            while (p.pos < p.len && p.s[p.pos] != '<') p.pos++;
            int n = p.pos - start;
            if (n > 4000) n = 4000;
            char *decoded = (char *)JS_MALLOC((uint32_t)n * 4u + 8u);
            if (decoded) {
                p_decode_entities(p.s + start, n, decoded,
                                  (int)((uint32_t)n * 4u + 8u));
                p_text(&p, decoded);
                JS_FREE(decoded);
            }
        }
    }

    return holder;
}

int js_eval(JsRuntime *rt, const char *src, int len) {
    if (!rt || !src) return -1;

    rt->error[0] = '\0';

    JsNode *prog = js_parse_program(rt, src, (uint32_t)len);
    if (!prog) {
        js_set_error_text(rt, js_parse_error(rt));
        rt->error_count++;
        JS_LOG("[JS] SyntaxError: ");
        JS_LOG(rt->error);
        JS_LOG("\n");
        return -1;
    }

    JsResult r = js_exec_program(rt, prog);
    js_run_jobs(rt);

    if (r.status == JS_RES_THROW || rt->has_exception) {
        JsValue exc = rt->has_exception ? js_take_exception(rt) : r.value;

        char text[256];
        js_value_to_display(rt, exc, text, (int)sizeof(text));

        if (exc.type == JS_OBJ) {
            JsValue msg = js_obj_get(rt, exc.u.o, rt->str_message);
            if (msg.type == JS_STR) {
                js_string_to_utf8(msg.u.s, text, (int)sizeof(text));
            }
        }

        js_set_error_text(rt, text[0] ? text : "Uncaught exception");
        rt->error_count++;
        JS_LOG("[JS] Uncaught: ");
        JS_LOG(rt->error);
        JS_LOG("\n");
        return -1;
    }

    return 0;
}

const char *js_last_error(JsRuntime *rt) {
    return rt ? rt->error : "JavaScript error";
}

int js_error_count(JsRuntime *rt) {
    return rt ? rt->error_count : 0;
}

void js_dom_script_start(JsDomNode *script) {
    (void)script;
}

static void copy_cstr(char *dst, int cap, const char *src, int n) {
    int i = 0;
    for (; i < n && i < cap - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

/* 把脚本 src 解析成绝对 URL。 */
static void resolve_script_url(const char *src, char *out, int cap) {
    if (!src || !src[0] || cap <= 1) {
        if (cap > 0) out[0] = '\0';
        return;
    }

    /* 已经是绝对 URL */
    if ((src[0] == 'h' && src[1] == 't' && src[2] == 't' && src[3] == 'p') ||
        (src[0] == 'd' && src[1] == 'a' && src[2] == 't' && src[3] == 'a')) {
        copy_cstr(out, cap, src, strlen_utf8_local(src));
        return;
    }

    char scheme[16];
    int sl = 0;
    const char *p = g_page_url;
    while (*p && *p != ':' && sl < 15) scheme[sl++] = *p++;
    scheme[sl] = '\0';

    const char *host = 0;
    {
        const char *q = g_page_url;
        while (*q) {
            if (q[0] == '/' && q[1] == '/') { host = q + 2; break; }
            q++;
        }
    }

    int pos = 0;

    if (src[0] == '/' && src[1] == '/') {
        for (int i = 0; scheme[i] && pos < cap - 2; i++) out[pos++] = scheme[i];
        if (pos < cap - 1) out[pos++] = ':';
        for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
        out[pos] = '\0';
        return;
    }

    if (src[0] == '/') {
        for (int i = 0; scheme[i] && pos < cap - 2; i++) out[pos++] = scheme[i];
        if (pos < cap - 1) out[pos++] = ':';
        if (pos < cap - 2) out[pos++] = '/';
        if (pos < cap - 1) out[pos++] = '/';
        if (host) {
            for (int i = 0; host[i] && host[i] != '/' && pos < cap - 1; i++) {
                out[pos++] = host[i];
            }
        }
        for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
        out[pos] = '\0';
        return;
    }

    /* 相对路径：取 base 直到最后一个 '/' */
    int cut = 0;
    for (int i = 0; g_page_url[i]; i++) {
        if (g_page_url[i] == '/') cut = i + 1;
    }
    for (int i = 0; i < cut && pos < cap - 1; i++) out[pos++] = g_page_url[i];
    for (int i = 0; src[i] && pos < cap - 1; i++) out[pos++] = src[i];
    out[pos] = '\0';
}

/* ============================================================
 * 外链脚本的异步加载队列
 * ------------------------------------------------------------
 * 脚本下载必须在后台任务里完成：主循环里同步 net_http_get 会把整个
 * 窗口冻住，这正是 F9 的第二条成因。这里把 <script src> 按 DOM 顺序
 * 排队，每帧由 js_dom_script_tick() 推进一个状态变化，下载完成后再在
 * 主循环里执行代码——执行是纯 CPU 工作，不能放进网络任务。
 *
 * DOMContentLoaded / load 推迟到队列清空后派发，否则页面脚本还没跑
 * 就告诉它"文档就绪"，依赖脚本的初始化逻辑会全部落空。
 * ============================================================ */

#define JSDOM_SCRIPT_QUEUE 8
#define JSDOM_SCRIPT_MAX   (256 * 1024)

struct JsScriptJob {
    int used;
    JsDomNode *node;
    char url[512];
    int ticket;
};

static struct JsScriptJob g_script_job[JSDOM_SCRIPT_QUEUE];
static JsRuntime *g_script_rt;
static struct JsDom *g_script_dom;
static int g_script_pending;
static int g_script_ready_sent;
static char g_script_buf[JSDOM_SCRIPT_MAX];

static void run_script_code(JsRuntime *rt, const char *name,
                            const char *code, int len) {
    int rc = js_eval(rt, code, len);
    if (rc == 0) return;

    /* 在错误前加上脚本文件名，便于定位 */
    char msg[220];
    int p = 0;
    const char *base = name;
    for (int i = 0; name[i]; i++) {
        if (name[i] == '/') base = name + i + 1;
    }
    for (int i = 0; base[i] && p < 60; i++) msg[p++] = base[i];
    msg[p++] = ':';
    msg[p++] = ' ';
    const char *err = js_last_error(rt);
    for (int i = 0; err[i] && p < (int)sizeof(msg) - 1; i++) msg[p++] = err[i];
    msg[p] = '\0';
    js_set_error_text(rt, msg);
    JS_LOG("[JS] ");
    JS_LOG(msg);
    JS_LOG("\n");
}

static void enqueue_script(JsDomNode *node, const char *url) {
    for (int i = 0; i < JSDOM_SCRIPT_QUEUE; i++) {
        if (g_script_job[i].used) continue;

        g_script_job[i].used = 1;
        g_script_job[i].node = node;
        g_script_job[i].ticket = -1;
        int p = 0;
        while (url[p] && p < (int)sizeof(g_script_job[i].url) - 1) {
            g_script_job[i].url[p] = url[p];
            p++;
        }
        g_script_job[i].url[p] = '\0';
        g_script_pending++;
        return;
    }

    /* 队列满：真实页面不会有 8 个以上外链脚本；多余的直接跳过，
     * 绝不退回同步加载——那会把主循环重新冻住。 */
    JS_LOG("[JS] too many external scripts, skipped: ");
    JS_LOG(url);
    JS_LOG("\n");
}

static void run_one_script(JsRuntime *rt, JsDomNode *script) {
    const char *type = js_dom_attr(script, "type");
    if (type && type[0]) {
        int is_js = 0;
        for (int i = 0; type[i]; i++) {
            if (type[i] == 'j' && type[i + 1] == 'a' && type[i + 2] == 'v' &&
                type[i + 3] == 'a') {
                is_js = 1;
                break;
            }
            if (type[i] == 'e' && type[i + 1] == 'c' && type[i + 2] == 'm') {
                is_js = 1;
                break;
            }
        }
        if (!is_js) return;
    }

    const char *src_attr = js_dom_attr(script, "src");
    if (src_attr && src_attr[0]) {
        char url[512];
        resolve_script_url(src_attr, url, (int)sizeof(url));

#ifdef JS_HOST_TEST
        /* 宿主测试没有网络：保持"加载失败"语义 */
        char msg[256];
        int p = 0;
        const char *prefix = "Failed to load script: ";
        for (int i = 0; prefix[i] && p < (int)sizeof(msg) - 2; i++) {
            msg[p++] = prefix[i];
        }
        for (int i = 0; url[i] && p < (int)sizeof(msg) - 1; i++) {
            msg[p++] = url[i];
        }
        msg[p] = '\0';
        js_set_error_text(rt, msg);
        rt->error_count++;
        JS_LOG("[JS] ");
        JS_LOG(msg);
        JS_LOG("\n");
#else
        /* 下载交给后台任务，执行由 js_dom_script_tick 按 DOM 顺序推进 */
        enqueue_script(script, url);
#endif
        return;
    }

    JsDomNode *text = script->first;
    while (text && text->type != JS_NODE_TEXT) text = text->next;
    if (!text || !text->text) return;

    js_eval(rt, text->text, strlen_utf8_local(text->text));
}

static void run_scripts_walk(JsRuntime *rt, JsDomNode *n) {
    if (!n) return;
    if (n->type == JS_NODE_ELEMENT && tag_is(n, "script")) {
        run_one_script(rt, n);
        return;
    }
    for (JsDomNode *c = n->first; c; c = c->next) run_scripts_walk(rt, c);
}

static void dispatch_ready_events(JsRuntime *rt, struct JsDom *dom) {
    JsString *dcl = js_string_new_ascii(rt, "DOMContentLoaded");
    js_dom_dispatch(rt, dcl, dom->root);

    JsString *load = js_string_new_ascii(rt, "load");
    js_dom_dispatch_window(rt, load);
    js_dom_dispatch(rt, load, dom->root);
}

void js_run_scripts(JsRuntime *rt, struct JsDom *dom) {
    if (!rt || !dom) return;

    /* 新页面：把上一页还没下载完的脚本请求全部退回队列 */
    for (int i = 0; i < JSDOM_SCRIPT_QUEUE; i++) {
        if (g_script_job[i].used && g_script_job[i].ticket >= 0) {
            net_async_release(g_script_job[i].ticket);
        }
        g_script_job[i].used = 0;
        g_script_job[i].ticket = -1;
        g_script_job[i].node = 0;
        g_script_job[i].url[0] = '\0';
    }
    g_script_rt = rt;
    g_script_dom = dom;
    g_script_pending = 0;
    g_script_ready_sent = 0;

    run_scripts_walk(rt, dom->root);

    if (g_script_pending == 0) {
        /* 没有外链脚本：保持原来的"立即派发"语义 */
        dispatch_ready_events(rt, dom);
        g_script_ready_sent = 1;
    }
}

/* 每帧推进一次外链脚本队列。返回 1 表示状态有推进（调用方应刷新
 * DOM 序列化结果并重绘），返回 0 表示无事可做。 */
int js_dom_script_tick(JsRuntime *rt, struct JsDom *dom) {
#ifdef JS_HOST_TEST
    (void)rt;
    (void)dom;
    return 0;
#else
    if (!rt || !dom) return 0;
    if (rt != g_script_rt || dom != g_script_dom) return 0;

    if (g_script_pending == 0) {
        if (g_script_ready_sent) return 0;
        g_script_ready_sent = 1;
        dispatch_ready_events(rt, dom);
        return 1;
    }

    for (int i = 0; i < JSDOM_SCRIPT_QUEUE; i++) {
        struct JsScriptJob *j = &g_script_job[i];
        if (!j->used) continue;

        if (j->ticket < 0) {
            j->ticket = net_async_submit(NET_ASYNC_GET, j->url, 0, 0,
                                         g_script_buf,
                                         (int)sizeof(g_script_buf) - 1, 0);
            if (j->ticket < 0) return 0;   /* 请求队列满：下一帧再试 */
            return 0;                      /* 串行：一次只推进一个请求 */
        }

        int st = net_async_state(j->ticket);
        if (st == NET_ASYNC_PENDING || st == NET_ASYNC_RUNNING) return 0;

        int code = 0;
        int len = 0;
        uint32_t total = 0;
        net_async_take(j->ticket, &code, &len, &total);

        char url_copy[512];
        int p = 0;
        while (j->url[p] && p < (int)sizeof(url_copy) - 1) {
            url_copy[p] = j->url[p];
            p++;
        }
        url_copy[p] = '\0';

        j->ticket = -1;
        j->used = 0;
        if (g_script_pending > 0) g_script_pending--;

        if (len <= 0) {
            char msg[300];
            int q = 0;
            const char *prefix = "Failed to load script: ";
            for (int k = 0; prefix[k] && q < (int)sizeof(msg) - 2; k++) {
                msg[q++] = prefix[k];
            }
            for (int k = 0; url_copy[k] && q < (int)sizeof(msg) - 1; k++) {
                msg[q++] = url_copy[k];
            }
            msg[q] = '\0';
            js_set_error_text(rt, msg);
            rt->error_count++;
            JS_LOG("[JS] ");
            JS_LOG(msg);
            JS_LOG("\n");
            return 1;
        }

        g_script_buf[len] = '\0';
        run_script_code(rt, url_copy, g_script_buf, len);
        return 1;
    }

    return 0;
#endif
}

