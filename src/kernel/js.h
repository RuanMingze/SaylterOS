/* ============================================================
 * js.h - SaylterOS JavaScript 引擎（浏览器宿主接口）
 * ------------------------------------------------------------
 * 引擎本身是完整的 ECMAScript 解释器实现：
 *   - 词法/语法分析、AST、作用域链、闭包、this/arguments；
 *   - 值模型（undefined/null/bool/number/字符串/对象）；
 *   - 原型链、属性描述符、getter/setter、数组、函数、类；
 *   - 内置对象与标准库（Object/Array/String/Number/Math/JSON/
 *     Date/RegExp/Error/Promise/console 等）；
 *   - DOM、window/document、事件冒泡、定时器与微任务。
 *
 * 宿主（GUI 浏览器）生命周期：
 *   rt = js_create();
 *   dom = js_dom_parse(html);
 *   js_bind_dom(rt, dom, url);
 *   js_run_scripts(rt, dom);
 *   ... 每帧 js_tick(rt, ms)；点击 js_click(rt, id) ...
 *   js_dom_render_html(rt, dom, buf, cap) -> html_render()
 *   js_destroy(rt); js_dom_free(dom);
 * ============================================================ */

#ifndef JS_H
#define JS_H

#include <stdint.h>

struct JsRuntime;
struct JsDom;

/* 运行时 */
struct JsRuntime *js_create(void);
void js_destroy(struct JsRuntime *rt);

/* 直接执行一段脚本（全局作用域）。成功返回 0；
 * 失败返回 -1，原因用 js_last_error 获取。 */
int js_eval(struct JsRuntime *rt, const char *src, int len);
const char *js_last_error(struct JsRuntime *rt);
int js_error_count(struct JsRuntime *rt);

/* DOM */
struct JsDom *js_dom_parse(const char *html, int len);
void js_dom_free(struct JsDom *dom);

/* 把 DOM 绑定成 window/document（会清空旧的绑定）。 */
void js_bind_dom(struct JsRuntime *rt, struct JsDom *dom, const char *url);

/* 执行 DOM 中的全部 <script>，然后触发 DOMContentLoaded / load。
 * 外链脚本走异步队列：没有外链时事件在本调用内派发，有外链时推迟到
 * js_dom_script_tick() 把队列跑完之后。 */
void js_run_scripts(struct JsRuntime *rt, struct JsDom *dom);

/* 每帧推进外链脚本队列（后台下载 -> 主循环执行）。
 * 返回 1 表示状态有推进，调用方应重新序列化 DOM 并重绘；0 表示无事。 */
int js_dom_script_tick(struct JsRuntime *rt, struct JsDom *dom);

/* 由 DOM 生成 HTML 文本（带 data-js-id，供 html.c 记录点击区域）。
 * 返回写入字节数；cap 不足时截断并返回 -1。 */
int js_dom_render_html(struct JsRuntime *rt, struct JsDom *dom,
                       char *out, int cap);

/* 事件：按 data-js-id 触发 click（会冒泡）。返回处理函数数量。 */
int js_click(struct JsRuntime *rt, int js_id);

/* 定时器与微任务：GUI 每帧调用。now_ms 为单调毫秒。 */
void js_tick(struct JsRuntime *rt, uint32_t now_ms);

/* 是否还有未完成的定时器（用于决定是否需要继续重绘）。 */
int js_has_pending_timers(struct JsRuntime *rt);

#endif /* JS_H */
