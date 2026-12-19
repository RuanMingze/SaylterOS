# 浏览器渲染引擎重写 — 完整交接文档

> 读者：接手本任务的工程师（含 AI 会话）。
> 权威进度记录仍是 `docs/live-progress.md`；本文件只讲"浏览器渲染引擎"这一条线，
> 包括目标、已实现、缺口、下一步与验证方法。

---

## 1. 目标（用户 2026-12-17 明确）

1. SaylterOS 浏览器访问 `https://ruanftrix.cn` 必须达到与本机 Chrome **一致的效果**。
2. **布局坐标差异必须小于 10px**；不是"看起来差不多"，是逐区块量坐标。
3. 验收范围：**官网全站**（首页、关于、服务、产品、Issue、登录、壁纸、说客等）。
4. 必须包含的视觉项：
   - 图片与图标（PNG / ICO / SVG）
   - 字体度量（字号、字重、行高）
   - 颜色与盒装饰（HSL 变量、背景、圆角、边框）
   - 交互与滚动
   - 动画/过渡、变换、阴影、z-index 堆叠上下文、伪元素生成内容
5. 验收方式：Chrome 与 SaylterOS 各截 1600x900，**逐区块坐标对比表**。

旧实现（`html.c`）是 16x32 字符网格流式排版，物理上不可能满足上述要求，因此新建了
盒模型布局引擎 `html_layout.c`。旧渲染器保留用于"无 DOM 的纯文本响应"回退。

---

## 2. 现状（本轮结束时的准确状态）

编译状态：**通过**。`build.ps1 -Only html_layout,slyertype,gui,net,js_dom,html,image`
退出码 0，`kernel.bin = 2203744 B`（比上一版 +34KB，新引擎已进入链接）。
**尚未在 QEMU 里实跑新引擎，也没有任何坐标对比数据。**

### 2.1 已完成并编译通过

| 模块 | 改动 |
| --- | --- |
| `net.c` / `net.h` | 通用异步请求队列：`net_async_submit/state/take/release/cancel_all`（8 槽 FIFO，单个后台任务串行消费，支持 GET 与 RANGE）；`net_http_job_*` 保留为主页面包装；DNS/TCP connect/send/recv 与每次重定向都检查取消位；`net_poll()` 加自旋锁与 `SYS_NET_RECV` 互斥；串口日志 `[HTTP] get/range n=.. code=..` |
| `task.h` | 任务栈 8KB→32KB；`TASK_MAX` 4→8 |
| `tls.c` | ClientHello 缓冲从 64KB 栈数组改为 4KB 静态缓冲（否则后台任务跑不了 TLS） |
| `slyertype.c/h` | 新增 `slyertype_measure_cp`（任意行高下的真实 advance）、`slyertype_draw_at_buf`（左端对齐 + 基线绘制）、`slyertype_metrics`（行高归一化的 asc/desc，用于基线） |
| `image.c/h` | 新增 `image_load_memory(key, data, len)`：从内存解码 PNG/JPEG/SVG 入缓存，key 去重、预算淘汰 |
| `js_dom.c` | 外链 `<script src>` 改异步队列：`enqueue_script` + `js_dom_script_tick()`；`DOMContentLoaded`/`load` 推迟到队列跑完 |
| `html.c/h` | `<img src>` 远程图片异步槽（`html_img_tick`、`html_set_base_url`、`html_img_reset`），仅用于旧渲染器回退路径 |
| `html_layout.c/h`（新，约 2000 行） | CSS 解析（注释、`@media` 的 min/max-width、`:root` 变量、`var()` 展开、按特异性稳定排序、伪类/属性选择器跳过）；选择器匹配（tag/.class/#id/*、后代与子代、逗号列表）；样式计算（继承 + 标签默认 + 规则 + 内联 style）；布局（block 文档流、行内文字流真实 advance、flex row/column + justify/align/gap/grow、grid 等宽列、absolute）；绘制（背景/圆角/边框/文字/图片占位）；链接热区；图片异步槽 |
| `gui.c` | `br_load_ex` 只投递后台任务；`br_apply_result` + 每帧 `br_job_tick`；外链 CSS 异步（`br_css_tick`，最多 4 份、192KB 缓冲、URL 绝对化）；`br_collect_css`（内联 `<style>` 立即加入 + `<link rel=stylesheet>` 入队）；DOM 存在时渲染切到 `html_layout_render`；链接点击双通道（布局引擎优先、旧渲染器回退）；`gui_browser_title()` 提供加载态标题 |
| `gui_dwm.c` | 浏览器窗口标题先问 `gui_browser_title()` |
| `gui_taskbar.c` | F6：竖排任务栏收起态只显示时间；F5：控制中心面板高度、FLIGHT 标签、滑块间距 |
| `assets/icons/*.svg` | `browser` / `settings` / `sylfault` / `editor` 改为单 `<path>` 多子路径 + `evenodd`（跨元素挖空在规范下无效） |
| `build.ps1` | `-Only` 现在会按逗号拆分参数（`-File` 模式不会自动拆），未知目标直接报错；`html_layout` 已加入编译列表与链接列表 |

### 2.2 已实测通过（上一轮遗留）

- 浏览器主请求异步化：串口 `[HTTP] job start tid=2` → `[HTTP] job done n=577 code=200`；
  标题栏 `Browser - Loading...` → `Browser`；页面正文渲染；F6 时钟同时验证。
- F5 控制中心布局、图标 evenodd 修复均有截图证据（`%TEMP%\f5b-open.png`、`icons-open.png`）。

---

## 3. 缺口清单（按影响排序，全部要做）

### 3.1 高优先级（不做就明显不对）

1. **`hsl()` 颜色与变量三元组**：站点写法是
   `background-color:hsl(var(--background))`，而变量值是 `40 20% 97%` 这种裸三元组。
   当前 `lx_color` 不认识 `hsl()`，展开后也认不出裸三元组 → 整页配色全错。
2. **`box-sizing: border-box`**：Tailwind preflight 全局设置
   `*,::before,::after{box-sizing:border-box}`。当前引擎是 content-box，
   所有带 padding 的盒子都会偏大，误差远超 10px。
3. **`margin: auto` / 容器居中**：`container mx-auto max-w-7xl` 这类写法决定整页左右边界。
4. **`position: fixed`**：顶部导航 `fixed top-0 left-0 right-0` 现在是按 absolute 处理，
   会跟着内容滚动，坐标完全错。
5. **ICO 解码接入**：`/favicon.ico` 是 ICO 容器，`image_load_memory` 只认 PNG/JPEG/SVG。
   需要接 `ico.c` 的解码路径（`ico.c:234` 已有 `img_png_decode` 的用法可参考）。
6. **字体族匹配**：站点声明 `font-family:Segoe UI,Arial,...`，当前固定用系统默认面，
   字宽可能与 Chrome 差 5%~15%，长文本会累积超出 10px。

### 3.2 用户明确要求、当前完全未做

7. 伪元素生成内容（`::before` / `::after` 的 `content`）。
8. 动画/过渡（至少要让静态终态正确，过渡过程可忽略）。
9. 变换（`transform: translate/scale`，Tailwind 的 `-translate-y-1/2` 大量出现）。
10. 阴影（`box-shadow`，不影响坐标但影响"一致效果"）。
11. z-index 堆叠上下文（导航栏压在内容上、Cookie 卡片在最上层）。
12. 背景图/渐变（`background-image`、`linear-gradient`）。

### 3.3 布局正确性细节

13. `flex` 的 `align-items: stretch` 未真正拉伸子项高度；`flex-basis` 未实现。
14. `grid` 的 `repeat(auto-fit, minmax(...))` 未支持（现在只支持 `repeat(N, ...)` 或数列数）。
15. `line-height: 1.5` 这类无单位小数被 `lx_length` 截成整数 1，当前用 `1.5` 近似兜底，需改成保留小数（用 1/100 定点）。
16. `text-align` 字段已解析但行内流未真正应用（左/中/右）。
17. 圆角边框未画（`border-radius` 只作用于背景填充）。
18. `img` 的 HTML `width`/`height` 属性未读取（只认 CSS）。
19. `overflow: hidden`（裁切）与滚动条样式未处理。
20. 标题/正文的字体缩放（`clamp()`、`text-4xl` 等）依赖 font-size 解析，已支持 px/rem，但 `clamp` 未支持。
21. 内联 `<style>` 与外链 CSS 的**文档顺序**：当前内联先入、外链后入，同特异性时可能覆盖顺序不对。
22. 规则上限 768 条、CSS 文本上限 192KB；站点 CSS 单份 103KB 可容纳，多份 stylesheet 会溢出。


---

## 4. 下一步执行顺序（建议）

1. 修 3.1 的 1~4 项（hsl、border-box、margin auto、fixed），这四项决定"是否能看"。
2. 接 ICO 解码 + 字体族匹配（3.1 的 5、6）。
3. QEMU 实跑 `https://ruanftrix.cn/`，截 1600x900，与 Chrome 逐区块量坐标，
   建立第一张对比表（导航条、logo、标题、副标题、按钮、Cookie 卡片）。
4. 按对比表误差最大的区块，补 3.3 里的布局细节（stretch、grid auto-fit、text-align、圆角边框）。
5. 补 3.2 的伪元素、阴影、z-index、变换、背景图；动画过渡最后做（静态终态先对）。
6. 全站逐页验收（`/about`、`/products`、`/issue`、`/login`、`/wallpapers` 等），
   每页一张对比表，直到坐标差 <10px。
7. 把每轮对比结果写进 `docs/live-progress.md`，不要只留在对话里。

---

## 5. 验证方法（可直接照做）

### 5.1 Chrome 标准答案

```powershell
& "C:\Program Files\Google\Chrome\Application\chrome.exe" --headless=new `
  --disable-gpu --hide-scrollbars --window-size=1600,900 `
  --screenshot="$env:TEMP\site-standard.png" --virtual-time-budget=8000 `
  https://ruanftrix.cn/
```

### 5.2 SaylterOS 侧

- 镜像：`build\saylter-gui.img`（`-GuiBoot` 生成，预置 `boot.mode=gui` 与 `taskbar=right`）。
- 登录 + 点击：`%TEMP%\gui-click.ps1`（参数 `-Dx/-Dy` 控制鼠标相对位移，实测 1:1 无缩放）。
- 右侧任务栏 Browser 图标中心：**(1556, 343)**（1600x900、`taskbar=right`）。
- 地址栏输入用 monitor `sendkey`：`:` = `shift-semicolon`、`/` = `slash`、`.` = `dot`；
  先按 `backspace` 清空默认地址（`https://example.com/` 共 20 字符）。
- PPM→PNG：`%TEMP%\ppm2png.ps1 -In x.ppm -Out x.png`。
- 串口日志看 `[HTTP]` 行可确认请求/样式表/图片是否走了后台队列。

### 5.3 构建

```powershell
# 定点（注意：-Only 现在支持逗号，且会校验目标名）
.\build.ps1 -Only html_layout,gui,net,js_dom,image,html,slyertype
# 验证镜像
.\build.ps1 -Only gui -GuiBoot -ImagePath build\saylter-gui.img
```

**新增 .c 文件必须同时改两处**：编译列表（`foreach ($f in @(...))`）与链接列表
（`$elfLinkArgs` 后面那串 `"$bld\xxx.o"`），漏掉会报 `undefined reference`。

---

## 6. 关键实现约定（改代码前必读）

- **坐标约定**：布局引擎内部所有 y 都是"未减滚动的屏幕坐标"，
  绘制时统一 `y - g_scroll`；`g_vx/g_vy/g_vw/g_vh/g_scroll/g_draw` 是全局状态，引擎不可重入。
- **字体**：文字必须走 `slyertype_measure_cp` + `slyertype_draw_at_buf`，
  别再用 16px 网格；`em` 高度取 `font_px * 1.2` 反推字号。
- **单连接**：主页面、外链 CSS、外链脚本、图片全部共用 `net_async_*` 队列，
  任何新网络需求都必须走它，禁止直接 `net_http_get*`（会阻塞主循环）。
- **取消语义**：新导航调用 `net_http_job_start`（内部 `net_async_cancel_all`），
  排队项直接作废，执行项看到取消位后毫秒级退出。
- **样式优先级**：规则按特异性升序应用，同特异性保持源码顺序；内联 `style` 最后覆盖。
- **无 libc / 无浮点**：小数一律用整数定点（例如 line-height 用 ×100 存）。

---

## 7. 已知坑

1. `build.ps1 -Only` 曾经在 `-File` 模式下把 `a,b` 当单串，导致"编译成功但全是旧 .o"。
   现在已修（按逗号拆分 + 未知目标报错），但仍要确认日志里的 `targets:` 是拆分后的列表。
2. `-Only gui` 会展开成整组 8 个文件，比只编 `gui` 慢，属预期。
3. QEMU monitor 的 `mouse_move` 只路由 PS/2；USB 鼠标需要 QMP `input-send-event`（曾导致实例退出，慎用）。
4. 桌面/任务栏截图里如果有蓝色圆点图标，说明 SVG 素材又用了"跨元素挖空"的写法，按 E16 的规则改成单 path。
5. 布局引擎每帧都会跑测量遍 + 绘制遍；flex/grid 内部还有两遍。先在 QEMU 里看 `[PERF]` 帧时间，
   如果掉帧，把测量结果缓存到节点（按宽度分桶）再优化。

---

## 8. 用户偏好（不可违反）

- 中文回答；代码注释也用中文。
- 生产级完整实现，禁止简化、禁止 demo、禁止 `//简化：xxx` 之类注释。
- 禁止浏览器自带三大弹窗（alert/confirm/prompt），必须自绘。
- 禁止 CDN：jsdelivr、qweather、yunzhiapi；允许 openweathermap。
- Node 项目用 pnpm。
- 版本号 `SAYLTER_VERSION = "0.3-RC-home"` 禁改。
- 多 Ask，但问完要真的按答案执行，不能把"做不完"当借口。
- 用户已授权在任务完成后关闭本机（`shutdown /s`），仅限明确要求时执行。
