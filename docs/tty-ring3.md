# TTY 终端改造为 Ring3 独立进程（Slyz3）— 交接文档

> **新会话先读本文，再动手。** 本文是这条改造线的唯一权威起点；
> 项目记忆里的钩子（`project_memory.md` 的“交接摘要”）指向这里。
>
> ## ⚠️ 没有任何现成日志可用
>
> 交接时**手上没有可用的串口日志或崩溃转储**来定位当前这批 GUI 故障。
> `build\serial-run.log` 只有启动阶段的记录，用户实际点击后的行为一条都没留下。
> **新上下文必须自己制造证据**：复现路径、临时插桩（`kserial_puts` 最省事）、
> 定点构建、QEMU 实跑，一步一步来；不要指望“翻日志就能找到答案”，也不要假设
> 之前的会话已经验证过哪些路径——那些结论都没有留下可核查的记录。
>
> 当前构建状态：`SAYLTER_VERSION = 0.3-RC-home`、`SAYLTER_BUILD_NUMBER = 0.3.0.16.3`，
> 镜像 `build\saylter-ide.img` 为最新可跑版本。**此前会话里任何“批准 / 未批准”的结论
> 对新上下文一律无效**，需要按本文重新确认后再动工。

---

## 1. 目标与边界

把 **TTY 终端**（不是 GUI 终端）从内核态实现改造成：

- **Ring3 独立进程**：终端主循环跑在用户态，通过 `int 0x80` 使用系统调用；
- **Slyz3 编写**：终端 UI 与主循环用 Slyz3 脚本（`samples/*.slyz3` → `.slyz`）；
- **功能完全无损**：现有 TTY 的每一项能力都要保留，不允许“先做个精简版”。

非目标：不改 GUI 终端（`gui_taskbar` 里的 Terminal 窗口），不动 GUI 桌面的窗口系统。

---

## 2. 现状事实（2026-12-15 实测规模，改前必读）

| 模块 | 规模 | 职责 |
| --- | --- | --- |
| `src/kernel/shell.c` | **5,693 行** | TTY 终端全部实现：`shell_main`、`readline`、75 个 `cmd_*` 函数、重定向/管道、登录后会话、`slyz_host_sys`（v2 宿主） |
| `src/kernel/tty.c` | 1,389 行 | 字符矩阵 `cells[][]`、滚动区/保留区、光标、UTF-8 宽字符、PS/2 鼠标与回滚历史 |
| `src/kernel/process.c` | 3,469 行 | ring3 进程、GDT 用户段、TSS、`int 0x80` 分派（约 40 个 `SYS_*`）、PE 托管 |
| `src/kernel/slyz3_tty.c` | 909 行 | **Slyz3 的 TTY 宿主**（已存在）：`print/println/input/fs.*/cfg.*/os.*` 的终端实现 |
| `src/kernel/slyzvm3.c` | 1,444 行 | Slyz3 解释器（刻意不依赖内核，Windows 宿主共用） |
| `src/kernel/gui_slyz.c` | 2,137 行 | GUI 侧 Slyz3 宿主（含窗口、gfx、事件） |

**关键结论**：`slyz3_tty.c` 已经是一套可用的 TTY 宿主，但它目前只服务于“在 TTY 里运行 `.slyz` 脚本”，
终端本身仍由 `shell.c` 以内核态实现。改造本质是：**把 `shell.c` 的职责搬进 Slyz3 + ring3**，而不是从零写终端。

---

## 3. 必须无损保留的功能（逐项验收）

1. **命令解析与命令表**：75 个 `cmd_*`、约 80 项内置命令（`help/dir/cd/cat/run/app/ps/mem/net/...`）、
   命令未找到提示、编辑距离 ≤2 的相近命令建议。
2. **行编辑**：Insert 切换插入/覆盖、左右方向键、Home/End、Backspace/Delete、历史上下翻。
3. **输出重定向与管道**：现有 `>` / `>>` 语义（仅在 token 起始位置识别），输出 hook 捕获 `printk`。
4. **UTF-8 与中文宽字符**：汉字占两格、续格不重复出墨、颜色、清屏、滚动区 + 保留区（安全区）。
5. **PS/2 鼠标**：滚轮翻回滚历史、光标闪烁、**输出期间鼠标不冻结**（`gfx_present_with_mouse` 的输入泵）。
6. **登录/账户/权限**：root 与普通用户能力差异、`cwd` 与提示符刷新（`root@os:~#` / `alice@os:home\alice$`）。
7. **退出路径**：`exit` / `logout` / `reboot` / `poweroff` 的行为与现在一致。

---

## 4. 真正的技术障碍（按难度排序）

### 4.1 75 个内置命令都是内核函数直调（最大工作量）

`cmd_dir` 调 VFS、`cmd_ip` 调 net、`cmd_run` 调 VM、`cmd_runexe` 调 PE 加载、`cmd_useradd` 调 auth……
搬到 ring3 后每一项都要经过系统调用。**这不是写 UI 能解决的，是命令层的系统调用化**。

建议：先在 ring3 建一个“命令服务”进程，把命令分成四组按依赖迁移：

- 只读文件类（`dir/ls/cat/pwd/stat`）→ 依赖已有 `SYS_OPEN/READ/FSTAT/READDIR`，最容易搬；
- 配置与信息类（`version/uname/systeminfo/mem/ps/date`）→ 需要新增几个只读系统调用；
- 写文件类（`dd/rm/mkdir/chmod/chown`）→ 需要 `SYS_WRITEFILE/UNLINK/MKDIR/CHMOD`，注意权限检查仍在 SlyzFS 层；
- 特权与外设类（`reboot/poweroff/useradd/su/net/gui`）→ 需要能力位（`SYS_CAP_GET` 已存在），必须保持“仅 root 可用”。

### 4.2 重定向依赖 `printk` 的内核 hook

现在重定向是“`g_out_hook` 捕获 `printk` 输出再经 VFS 写文件”。
ring3 下没有 `printk`，必须改成“命令把输出写入标准输出句柄”，重定向由终端在用户态完成。
**这一步会牵动全部命令的输出路径**，建议在迁移第一批命令时就确定下来，否则后面要返工。

### 4.3 行编辑依赖 `tty.c` 的内部状态

`readline` 直接操作 `cells[][]`、`scroll_limit`、保留区（安全区）。
ring3 进程访问不到这些内核状态，必须由内核继续提供“字符网格 + 保留区”的绘制服务，
或者让终端自己持有字符矩阵、内核只负责把矩形块上屏。**当前没有这样的接口**，是新增设计的核心。

### 4.4 登录与权限

`auth.c` 的登录流程、`etc\passwd` / `etc\shadow` 读取、`slyzfs_set_uid` 的临时提权都在内核态。
ring3 终端需要“以某 uid 执行命令”的能力，且不能让普通用户借此提权。

---

## 5. 建议的分阶段路线

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| T1 | 定接口：字符网格服务（内核 → 终端）与标准输出/重定向模型 | 设计评审通过，不写实现 |
| T2 | ring3 终端骨架：登录后替换 `shell_main` 的提示符与行编辑，命令仍回落到内核 | 打字、方向键、历史正常 |
| T3 | 迁移第一批只读命令（`dir/ls/cat/pwd/version`） | 输出、重定向、中文全部等价 |
| T4 | 迁移配置/信息类命令 | `systeminfo` 等输出与现在逐字节一致 |
| T5 | 迁移写文件类 + 权限校验 | 普通用户越权被拒，错误文案不变 |
| T6 | 迁移特权/外设类 | `su`/`reboot`/`net` 行为不变 |
| T7 | 拆掉 `shell.c` 的旧路径，保留一个 `shell_kernel_legacy()` 兜底开关 | `SAYLTER_TTY_KERNEL=1` 可回退 |

---

## 6. 本轮已完成、可直接复用的成果

这些是 slyzver 页面时落地的，改造终端时会反复用到：

- **`SLE_SYS_VER_INFO = 128`**：`ver.info(key)` 返回产品名/对外版本/内部构建号/架构/版本分支/版权/许可文案。
  实现：`slyz3_tty.c` 的 `slyz_ver_info_text()`，`gui_slyz.c` 与 `slyz3_tty.c` 两处分派，`slyz3c.c` 已登记。
- **`SLE_SYS_WIN_FIXED = 129`**：`win.fixed(on)`，固定尺寸窗口（禁缩放/禁最大化）。
- **SlyzVM 抢占钩子**：两个宿主的 `ops->tick` 已接入 `sched_need_resched` + `sched_yield_now`，
  `slyzvm3.c` 保持零内核依赖。长循环脚本不再冻桌面。
- **只读文件链路**：`mkfs2` 支持 `<src>=<dst>|<八进制 mode>`；`system\docs\license.txt` 为 0444；
  `dir` 列表用文件名后的 `[R]` 标记只读。
- **抢占式调度地基**：`src/kernel/sched.c` + `src/kernel/clock.c`（PIT 1 kHz、统一 TSC 时钟）。

---

## 7. 已确认的坑（不要重踩）

1. **`build.ps1` 的增量编译不跟踪头文件依赖**。改 `saylter_version.h` / `slyz.h` 这类公共头后，
   必须显式把引用它的 `.c` 一起重编，否则镜像里留旧宏值（表现为“改了版本号但界面没变”）。
   例：`-Only 'slyz3_tty','shell','gui_slyz','kernel'`。
2. **`SAYLTER_VERSION` 与 `SAYLTER_BUILD_NUMBER` 是两回事**。前者参与镜像 LBA18 版本块、
   `C:\etc\version`、sfc 校验、User-Agent，**禁止随手改**；后者只给 winver/slyzver 展示。
3. **窗口标题有兜底陷阱**：`gui_dwm.c` 的标题链最后一个分支是 `"Settings"`，
   新增窗口 ID 时如果忘了加分支，就会顶着 Settings 的标题。（已改成“先问应用自定义标题，再查内置表”。）
4. **`g_apps` 是按数组索引遍历、按 `.win` 匹配**，不要用 `g_apps[win]` 直接索引（`WIN_SLYZVER=10`，
   而数组只有 9 项，直接索引会越界）。
5. **QEMU 会锁住 `build\saylter-ide.img`**：构建前先确认没有残留 `qemu-system-x86_64`，
   也不要用后台任务启动 QEMU（会留幽灵进程锁文件）。
6. **`slyzvm3.c` 刻意不依赖内核**（Windows 端宿主共用同一份解释器），任何抢占/调度逻辑
   只能通过 `ops->tick` 注入，不能在里面 `#include "sched.h"`。
7. 重定向只在 token 起始位置识别；`printk` 的 vsprintf 不支持 `%6u` 这类宽度修饰符。

---

## 8. 不要用定时任务推进这条改造

曾经建过一次性定时任务（ID `a7610a42`，原定 2026-12-15 19:00 触发），**已删除**。
原因：定时触发时无法补充上下文、无法回答提问、无法按实测结果调整方向，
而这个改造必须边讨论边推进（接口设计、命令分组、权限模型都需要确认）。
**结论：只记录在文档待办里，由用户明确说“开始”再动工。**

---

## 9. 验证清单（端到端）

- [ ] `.\run-ide.ps1 -VirtGpu`：TTY 登录后终端提示符、打字回显正常。
- [ ] 方向键/Home/End/Insert/Backspace/Delete/历史上下翻 全部可用。
- [ ] `dir` / `ls` 中文文件名、`[R]` 只读标记、宽字符对齐正常。
- [ ] `cat` 大文件时不冻输入（鼠标可动）。
- [ ] `>` / `>>` 重定向与管道语义与改造前逐字节一致。
- [ ] 普通用户执行 `useradd` / `reboot` 被拒绝，错误文案不变。
- [ ] `exit` / `logout` / `reboot` / `poweroff` 行为不变。
- [ ] 串口日志里能看到 ring3 终端进程的启动与退出记录。

---

## 10. 关键文件索引

| 用途 | 文件 |
| --- | --- |
| TTY 终端本体（待迁移） | `src/kernel/shell.c` |
| 终端绘制与输入 | `src/kernel/tty.c`、`src/kernel/keyboard.c`、`src/kernel/mouse.c` |
| ring3 进程与 int 0x80 | `src/kernel/process.c`、`src/include/saylter_syscall.h` |
| Slyz3 解释器 | `src/kernel/slyzvm3.c`、`src/include/slyz3.h` |
| Slyz3 的 TTY 宿主（复用起点） | `src/kernel/slyz3_tty.c` |
| Slyz3 的 GUI 宿主（参考窗口/事件） | `src/kernel/gui_slyz.c`、`src/kernel/slyzui.c` |
| 系统调用编号 | `src/include/slyz.h`（0-99 已用，100-127 是内置函数，**128 起可用**） |
| 编译器内建表 | `tools/slyz3c/slyz3c.c` 的 `g_calls`（新增 API 必须登记，否则撞号） |
| 调度与时钟 | `src/kernel/sched.c`、`src/kernel/clock.c` |
| 构建 | `build.ps1`（`-Only` 组、内核源码列表、预置文件列表） |

---

## 11. 当前待查故障（交接时最新反馈，**零日志证据**）

以下 4 个现象是交接时刻用户刚反馈的，**没有留下任何日志、转储或复现录像**。
新上下文必须自己复现、自己插桩，不要假设其中任何一条已经被验证过。

### 11.1 整个系统“有点死”

响应变慢、卡顿，但没有完全冻结（抢占生效，动几下能恢复）。
优先怀疑：某个应用每帧加载失败后反复重试；或 `g_apps` 扩容（8→9）后
桌面图标/搜索面板的循环次数或布局计算变化。

### 11.2 设置应用侧边栏“残废”

只显示一个“个性化”标签，且点不动。
`settings3.slyz3` 是声明式 UI（`ui.markup` + `ui.style`），
`gui_slyz.c` 在 `slyzui_create(0, 0, 640, 554)` 时给了**固定初始尺寸**，
之后每帧用 `slyzui_set_view(a->ui, content.x, content.y, content.w, content.h)` 更新。
重点查：初始 640×554 与实际 content 尺寸不一致时，侧边栏布局是否按错误高度裁剪。

### 11.3 Files 默认提示文件夹为空

需要手动“down”（导航）才能看到内容。
重点查：`files3.slyz3` 的默认起始路径解析（home/cwd），以及 `SlyzFS` 挂载后
目录项高水位线与 `VFS` 列表接口的返回值。

### 11.4 About 窗口标题正常但内容空白

标题已修复（`gui_dwm.c` 现在先取应用自定义标题）。内容仍空白。
已在 `gui_app_start` 每个失败点加了串口标记：
`[APP] fail: stat/size|open|read|vm3 create|too big|alloc|no slot`，成功打印 `[APP] loaded v3`。
**先跑一次看这行**，再决定往哪查。

一个已观察到的结构差异（未验证是否根因）：
`gui_slyz.c` 的 v2 绘制路径会设置 `g_slyz_current = a` 并 `vbe_push_clip(content...)`，
而 v3 路径只做了 `slyzui_set_view` + `slyz3vm_step`，没有显式设置当前应用与裁剪。
如果 `gfx.*` 系调用依赖 `g_slyz_current`，纯 `gfx.*` 的 v3 应用（如 `slyzver3.slyz3`、
`guiwin3.slyz3`）可能画不出来。**先用 guiwin3 对照实验**：它能显示，说明不是这条路；
它也不显示，就是 v3 纯 gfx 路径的问题。
