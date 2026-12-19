/* ============================================================
 * html_layout.h - 盒模型布局引擎（CSS 子集 + 任意字号文字）
 * ------------------------------------------------------------
 * 为什么需要它：
 *   旧的 html.c 是 16x32 字符网格的流式排版，只能把网页排成
 *   "可读的文字页面"。要还原真实网站在 Chrome 里的布局，必须按
 *   CSS 盒模型计算坐标：width/height/margin/padding、display:
 *   block/inline/flex/grid、font-size/line-height、绝对定位。
 *
 * 输入：DOM 树（js_dom 提供）+ CSS 文本（外链或内联）
 * 输出：直接绘制到 backbuffer，并给出内容总高度与链接热区。
 *
 * 约束：
 *   - 不使用浮点：所有几何量是像素整数；
 *   - 单位支持 px / % / rem / em / vh / vw；
 *   - 只实现静态布局需要的属性，动画/过渡/伪元素不参与；
 *   - 文字走 slyertype 的任意字号接口，宽度是字体真实 advance，
 *     不再被 16px 网格量化。
 * ============================================================ */

#ifndef HTML_LAYOUT_H
#define HTML_LAYOUT_H

#include <stdint.h>

struct JsDom;
struct JsDomNode;

/* 渲染结果。 */
struct LxResult {
    int content_h;      /* 排版后的总高度（含滚动） */
    int content_w;
    int bg_set;
    uint32_t bg;        /* html/body 的背景色 */
};

/* 设置一份 CSS 文本（外链 CSS 下载完成后调用；内联 <style> 由
 * html_layout_render 自己收集，不需要额外传入）。 */
void html_layout_set_css(const char *css, int len);

/* 追加一份外链 CSS（多次调用会累加，用于多份 stylesheet）。 */
void html_layout_add_css(const char *css, int len);

/* 清空所有 CSS 与链接热区（新导航时调用）。 */
void html_layout_reset(void);

/* 设置页面 URL（相对路径解析用）。 */
void html_layout_set_url(const char *url);

/* 设置媒体查询用的视口尺寸（CSS 解析时 @media 依此求值）。
 * 必须在 html_layout_add_css 之前调用，否则按 1600x900 默认值。 */
void html_layout_set_viewport(int w, int h);

/* 排版并绘制。
 *   dom       : document 根节点（js_dom_parse 的结果）
 *   x/y/w/h   : 内容区屏幕矩形
 *   scroll    : 向下滚动像素
 *   draw      : 0 = 只测量，1 = 同时绘制
 * 返回 0 表示成功。content_h 写进 *out。 */
int html_layout_render(struct JsDom *dom, int x, int y, int w, int h,
                       int scroll, int draw, struct LxResult *out);

/* 命中链接：屏幕坐标 -> 写 href，返回 1。 */
int html_layout_link_at(int px, int py, char *out, int cap);

/* 远程图片队列推进（下载完成 -> 解码入 image 缓存）。 */
int html_layout_img_tick(void);

/* 清空图片槽位（新导航时调用）。 */
void html_layout_img_reset(void);

#endif /* HTML_LAYOUT_H */
