# SaylterOS 抢占式调度 + 异步 IO 设计（交接文档）

> 面向下一个上下文窗口。**先完整读完本文再动手**。强制：中文、幽默但严谨、关键决策多 Ask、
> 禁止简化、禁止"最小实现"、必须生产级、必须改 SlyzVM。
>
> 合规声明：本文只借鉴"定时器抢占 + 中断出口切换 + 非阻塞 IO + 完成队列"这类
> **通用技术思想**；所有代码在本仓库内独立实现，不复制任何第三方源码，不沿用其
> 专有 API 名称、文档原文或商标。实现时如遇到具体算法，优先选择公开、无专利风险的
> 经典做法（轮转 + 多级反馈、环形缓冲、状态机），不引入带专利争议的特定算法。

---

## 1. 问题与根因

用户实测：`.\run-ide.ps1 -VirtGpu` → TTY 登录 → `gui` → 进入桌面后**鼠标冻结**。

已定位的根因链：

1. `gui.c` 在登录成功、桌面就绪后调用 `lang_start_background()`；
2. 该函数 `task_spawn("lang", ...)` 起一个内核任务，任务里跑 `lang_sync_remote()`；
3. `lang_sync_remote()` 调用同步阻塞的 `net_http_get()`（DNS → TCP → TLS 握手 → HTTP 收包全在一个函数里空转）；
4. 调度器是**协作式**（`task.c`：只有 `task_yield / task_exit` 两个切换点），TLS 握手循环里没有 yield；
5. GUI 主循环（任务 0）被饿死 → 输入不处理、不重绘 → 鼠标"冻住"，直到网络超时。

结论：这不是"语言包功能写错了"，而是**调度与 IO 模型撑不住任何后台工作**。任何一次
后台网络、磁盘大文件、长时间计算都会冻 UI。所以必须换地基，而不是把功能摘掉。

临时的止血改动（已做，保留）：`gui.c` 里删掉了 `lang_start_background()` 调用。
**它只是止血，不是方案**——本轮要求是抢占 + 异步，做完后语言包同步要恢复，并且
必须全程不阻塞 UI。

---

## 2. 目标 / 非目标

### 目标（本轮必做）

1. **抢占式调度**：时钟中断扣时间片，任务无法靠"不主动让出"独占 CPU。
2. **异步网络**：DNS / TCP / TLS / HTTP 分阶段状态机，每 tick 推进，不阻塞调用方。
3. **SlyzVM 可抢占 + 可挂起恢复**：VM 执行可被打断；阻塞型系统调用让 VM 挂起，
   完成后从挂起处继续，脚本无感知。
4. **语言包异步同步**：启动后（或用户点按钮）异步拉列表与包、校验、写缓存、热切换，
   全程不冻 UI。
5. **设置页异步状态 UI**：显示语言包同步的进度/结果，出错可重试。

### 非目标（本轮不做，写清边界）

- SMP 多核负载均衡（IRQ0 只在 BSP；AP 只算 tick，不参与调度决策）。
- 完整 POSIX 异步 IO / 信号。
- 用户态进程（ring3）的抢占式调度改造：本轮只保证内核任务 + SlyzVM；用户态进程
  的调度器（`process.c` / `pe_run_slice`）保持现状，但接口预留。

---

## 3. 现状事实（已核实，动手前再确认一遍）

| 事实 | 位置 |
| --- | --- |
| 协作式调度，切换只在 `task_yield` / `task_exit` | `src/kernel/task.c`（`task_switch` 只保存 callee-saved：rbp/rbx/rdi/rsi/r12-r15 + rsp） |
| 任务表 `TASK_MAX=4`、栈 8KB、默认配额 64KB、状态 FREE/READY/RUNNING/DEAD | `src/kernel/task.h` |
| IRQ0 定时器 ISR 已存在，**目前只发 EOI** | `src/boot/pm.asm` 约 1217 行 `isr_timer` |
| PIC 已重映射并开放 IRQ0/1/2 | `src/boot/pm.asm` 约 930-945 行 |
| IDT 0x20 → `isr_timer` | `src/boot/pm.asm` 约 881 行 |
| VBE 帧缓冲/backbuffer、GUI 主循环 | `src/kernel/vbe.c`、`src/kernel/gui.c`（`gui_desktop_run`） |
| SlyzVM v3 按预算执行 | `src/kernel/slyzvm3.c`（`int slyz3vm_step(struct Slyz3Vm *vm, uint32_t budget)`，VM 内已有 `yield_request` 字段，约 102-103 行） |
| 网络同步实现 | `src/kernel/net.c`（`net_http_get_ex` 约 2095 行、`net_tcp_recv` 等） |
| TLS 同步握手 | `src/kernel/tls.c` |
| 语言包同步链路（已实现，当前未自动触发） | `src/kernel/lang.c`（`lang_sync_remote`、`lang_start_background`） |
| 设置应用（声明式 + 侧边导航，已重写） | `samples/settings3.slyz3` → `C:\system\apps\settings.slyz` |
| 设置页所需的 UI 扩展已加 | `ui.show` / `ui.value` / `os.uid`：`src/include/slyz.h`、`slyzui.c`、`gui_slyz.c`、`slyz3_tty.c`、`tools/slyz3c/slyz3c.c` |
| 内核内嵌设置页已删除 | `src/kernel/gui.c`（`gui_settings_render` 现只转发给 Slyz3 应用） |

> 注意：上一轮把字库外置为 `system\fonts\saylter-han.sfont`（SFONT v2，93,313 字形，
> 索引常驻 + 字形缓存），内核 `font_cjk.c` 是"索引 + 4 路组相联缓存 + 按需 seek/read"。
> 网络/调度改动不要碰这条路径。

---

## 4. 总体架构（自研实现，思想对齐通用内核做法）

```
             ┌────────────── 时钟中断（IRQ0 / 可选 LAPIC timer） ──────────────┐
             │  isr_timer: 保存完整现场 → sched_tick() → EOI → 出口检查        │
             │  需要切换则把"完整现场帧"当作任务栈顶，统一 context switch     │
             └───────────────────────────────────────────────────────────────┘
                                   │
        ┌──────────────────────────┴───────────────────────────┐
        │                    scheduler（新模块）                │
        │  就绪队列（多级：INTERACTIVE / NORMAL / BACKGROUND）  │
        │  时间片（tick 计）· 抢占标志 · 阻塞队列 · 唤醒/超时   │
        └───────┬───────────────────────────┬──────────────────┘
                │                           │
      ┌─────────▼──────────┐     ┌──────────▼─────────────┐
      │ 内核任务（GUI/输入）│     │ SlyzVM 任务（应用）    │
      │ 时间片用完被抢占    │     │ 可抢占；系统调用可挂起  │
      └─────────┬──────────┘     └──────────┬─────────────┘
                │                           │
                └───────────┬───────────────┘
                            │
                 ┌──────────▼───────────┐
                 │  net 非阻塞状态机     │
                 │  dns→tcp→tls→http    │
                 │  每 tick net_poll()   │
                 │  完成事件队列（回调）  │
                 └──────────┬───────────┘
                            │
                 ┌──────────▼───────────┐
                 │ lang 异步同步 + 设置页 │
                 └──────────────────────┘
```

---

## 5. 详细设计

### 5.1 时钟与时间片

- tick 频率：**1000 Hz**（1ms）。PIT 通道 0 方波模式，除数 = `1193182 / 1000 ≈ 1193`。
- `isr_timer` 内：
  1. 完整保存现场（见 5.3）；
  2. `g_ticks++`；`sched_tick()`（C 侧）：递减当前任务时间片，到 0 置 `g_need_resched=1`；
     检查阻塞超时队列，到期任务置 READY；
  3. 发 EOI（保留现有 `out 0x20, 0x20`）；
  4. 若 `g_need_resched`，在**中断出口**（恢复现场 / iret 之前）调用
     `sched_switch_from_irq(saved_frame)`，切换 rsp 到下一个任务的完整现场帧。
- 为什么在出口而不是 ISR 中间：中断嵌套与 EOI 顺序更可控；切换点只有一个，
  调试时只需看一处。这与通用内核的"中断返回时调度"一致，属通用思想。
- 可选升级：LAPIC timer（每核独立、精度高）。本轮先 PIT，`sched_tick` 与硬件解耦，
  后续换 LAPIC 只改初始化与 ISR 号。

### 5.2 任务模型扩展

`src/kernel/task.h` 增加：

```c
enum { TASK_FREE=0, TASK_READY, TASK_RUNNING, TASK_BLOCKED, TASK_DEAD };
enum { TASK_PRIO_INTERACTIVE=0, TASK_PRIO_NORMAL=1, TASK_PRIO_BACKGROUND=2, TASK_PRIO_COUNT };

struct Task {
    ... 现有字段 ...
    int      prio;            /* 多级队列级别 */
    uint32_t slice_left;      /* 剩余时间片（tick） */
    uint32_t slice_init;      /* 初始时间片 */
    uint32_t wait_reason;     /* TASK_WAIT_*，仅 BLOCKED 有效 */
    uint32_t wait_deadline;   /* tick 绝对时间，0 = 无限等待 */
    uint64_t irq_rsp;         /* 被中断抢占时的完整现场栈顶 */
    uint32_t preempt_count;   /* 被抢占次数（任务管理器可见） */
};
```

- 时间片：INTERACTIVE 4 tick、NORMAL 8 tick、BACKGROUND 16 tick。
- 优先级提升：任务被唤醒（尤其 IO 完成）提升到 INTERACTIVE 一个时间片，用完后回落
  （多级反馈的简化版，通用做法）。
- `task_block(reason, timeout_ticks)`：当前任务置 BLOCKED，从就绪队列摘除，
  立即调度；超时后由 tick 唤醒。
- `task_wake(id)`：把任务放回对应优先级就绪队列。
- 保持对旧代码的兼容：`task_yield()` 仍可用（主动让出），语义变为"立即让出剩余时间片"。

### 5.3 中断现场与上下文切换

现有 `task_switch` 只保存 callee-saved，是因为切换点固定在 C 函数里（编译器已保证
其它寄存器由调用者保存）。**抢占切换不能沿用这条约定**：中断可能发生在任意指令处。

设计：

1. ISR 入口统一保存**完整通用寄存器**（rax..r15）+ `iret` 帧（rip/cs/rflags/rsp/ss）。
   若将来允许任务使用 SSE，再追加 `fxsave/fxrstor` 区域（当前内核 `-mno-sse`，先不加，
   但结构体预留 `fpu_area` 指针字段）。
2. 任务栈顶保存的 `rsp` 指向这套完整帧。
3. `sched_switch_from_irq`：把当前 rsp 存进 `g_tasks[cur].irq_rsp`，取下一个任务的
   `irq_rsp` 作为 rsp，执行统一的"恢复完整现场 + iret"出口。
4. `task_switch`（C 侧协作切换）保留原实现，两条路径互不干扰：协作切换保存 callee-saved，
   抢占切换保存完整帧，各自恢复各自的布局——**布局必须用两个不同的入口函数，不能混用**。

风险控制：先在一个"假任务"上验证（任务 A 死循环不让出，任务 B 计数），确认抢占后
计数仍在增长，再接入真实任务。

### 5.4 调度器（新模块 `src/kernel/sched.c` + `sched.h`）

```c
void sched_init(void);                 /* tick 初始化后调用 */
void sched_tick(void);                 /* IRQ0 内调用：时间片/超时 */
int  sched_need_resched(void);
void sched_switch_from_irq(uint64_t *frame_rsp);  /* 由 asm 调用，见 5.3 */
void sched_yield_now(void);            /* 协作让出（供旧代码） */
void sched_block(uint32_t reason, uint32_t timeout_ticks);
void sched_wake(int task_id);
int  sched_pick_next(void);            /* 多级队列取最高优先级就绪任务 */
uint32_t sched_preempt_count(void);    /* 诊断 */
```

- 就绪队列用 3 个位图 + 链表（`TASK_MAX=4`，位图足够；将来扩到 64 仍可）。
- 空闲：没有就绪任务时执行 `hlt`（等中断），不再忙等。
- 临界区：`sched_lock/unlock` 用关中断保存 rflags（`pushfq; cli` / `popfq`），
  所有会在任务上下文修改队列的路径都要包住。

### 5.5 SlyzVM 抢占与挂起恢复

`src/kernel/slyzvm3.c`：

1. 在 `slyz3vm_step` 的指令循环里，每 256 条指令检查 `sched_need_resched()`，
   需要就让出（`sched_yield_now()`）。这保证 VM 长循环不会饿死 GUI。
2. 新增"挂起"语义：系统调用返回特殊码 `SLYZ3_CALL_BLOCKED` 时，
   - 保存 VM 现场（pc、寄存器堆、常量池游标——现有结构已能表示）；
   - 调 `sched_block(TASK_WAIT_NET, timeout)`；
   - 任务被唤醒后从保存的 pc 继续执行。
3. 需要新增的系统调用（编号接在现有 `SLE_SYS_*` 之后，**不要复用**）：
   - `net.async_get(url, id)`：发起异步 GET，返回 0 表示已受理；
   - `net.async_state(id)`：0 进行中 / 1 完成 / <0 错误；
   - `net.async_text(id)`：完成后取正文（宿主分配缓冲，脚本读取）。
   宿主侧实现放在 `gui_slyz.c` 的 sys 分派里，回调把结果放进完成队列。
4. 现有所有同步系统调用不变，脚本兼容。

### 5.6 非阻塞网络栈

目标：`net_http_get` 保留（兼容浏览器现有代码），新增非阻塞接口。

```c
/* 请求对象：一次 HTTP(S) GET 的完整状态。 */
struct NetReq {
    int      state;        /* NET_REQ_IDLE / DNS / TCP / TLS / SEND / RECV / DONE / FAIL */
    int      err;          /* NET_HTTP_ERR_* 或新错误码 */
    uint32_t deadline;     /* tick 绝对超时 */
    char     url[256];
    char    *out;          /* 完成后的正文（调用方缓冲或宿主分配） */
    int      cap, len;
    uint8_t  tls_ctx[/* tls.c 现场 */];
};

int  net_req_start(struct NetReq *req, const char *url, char *out, int cap);
void net_req_poll(struct NetReq *req);   /* 每 tick 推进一步，绝不阻塞 */
void net_poll(void);                      /* 遍历活动请求（由主循环/tick 调用） */
```

实现要点：

- DNS：现有 `net_dns_resolve` 是同步等待。改为"发查询 + 每 tick 检查响应表"，
  或复用现有超时循环但把等待切成 tick 粒度（每次 `net_poll` 只等 1ms）。
- TCP：SYN 已发后由收包路径置状态，`net_poll` 只检查状态位。
- TLS：`tls.c` 的握手改成**可重入状态机**（ClientHello → ServerHello → 证书 →
  Finished），记录"下一步该读/该写"，每次 poll 只推进一步，不整段空转。
  这是本轮最大的改造点，建议单独一个提交、单独验证。
- HTTP：头部按行解析到 `\r\n\r\n`，正文按 `Content-Length` 或 chunked 累计。
- 完成：`net_poll` 把 DONE/FAIL 放入完成队列，唤醒等待该请求的任务 / 触发脚本回调。

### 5.7 语言包异步同步

`src/kernel/lang.c` 重构为异步：

```c
void lang_async_start(void);        /* 拉列表 + 当前语言包，立即返回 */
void lang_async_poll(void);         /* 主循环每帧调用，推进状态机 */
int  lang_async_state(void);        /* LANG_SYNC_IDLE/RUNNING/OK/FAILED */
const char *lang_async_status(void);/* 给 UI 的一行文本 */
int  lang_async_progress(void);     /* 0..100 */
```

- 内部用 5.6 的非阻塞请求，两个阶段：`list.json` → 当前语言包；
- 校验 SHA-256（现有 `sha256_hex`）→ 写 `system\lang\<code>.json` → `lang_load_text` 热切换；
- 触发点：登录桌面后调一次 `lang_async_start()`（此时不会冻 UI），
  另外设置页提供"检查更新"按钮；
- 失败保留旧包与内置表，状态文本给出错误原因（网络 / 校验 / 磁盘）。

### 5.8 设置页异步状态 UI

`samples/settings3.slyz3` 增加"语言与更新"区块：

- 显示 `lang_async_status()`（通过新系统调用 `lang.state()` 读取）；
- 按钮"检查语言包更新" → `lang.sync()`（异步受理，立即返回）；
- `on tick` 轮询状态并 `ui.set` 更新文本，不阻塞。

需要在 `slyz.h` / `gui_slyz.c` / `slyz3c.c` 增加：

```c
#define SLE_SYS_LANG_SYNC    69u  /* ()  发起异步同步，0 已受理 */
#define SLE_SYS_LANG_STATE   70u  /* ()  0 空闲 1 进行 2 成功 <0 失败 */
#define SLE_SYS_LANG_STATUS  71u  /* ()  一行状态文本（UTF-8） */
#define SLE_SYS_LANG_PROGRESS 72u /* ()  0..100 */
```

> 注意编号：现有已用到 68（`SLE_SYS_UID`）、70-77（gfx）、78-89、90-98。
> 实施前重新核对一遍 `src/include/slyz.h`，避免撞号（撞号会被当成内置函数，
> 历史上有过这个坑）。

---

## 6. 分阶段实施与验收

每阶段都必须：编译通过 → 定点构建（`build.ps1 -Only`）→ 串口日志验证 → 至少一次
QEMU 运行验证。不要一次全改完再测。

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P1 | `sched.c/h` + IRQ0 tick + 时间片 + 抢占标志（先不真切换） | 串口每 1000 tick 打点；GUI 不冻 |
| P2 | 完整现场保存 + 中断出口切换；假任务验证 | 双任务计数交替增长；`preempt_count` 可见 |
| P3 | `sched_block/wake` + 超时；GUI 任务优先级 | 阻塞任务超时自动唤醒 |
| P4 | SlyzVM 抢占（每 256 指令检查） | VM 长循环不再卡桌面；脚本行为不变 |
| P5 | `net` 非阻塞：DNS/TCP/HTTP 先做，TLS 后做 | `curl` 同步路径仍可用；异步请求不冻 UI |
| P6 | TLS 握手状态机化 | 浏览器打开 https 页面期间鼠标可动 |
| P7 | `lang` 异步 + 设置页状态 UI | 登录后自动同步，界面全程可交互 |
| P8 | 任务管理器/诊断补字段（抢占次数、阻塞原因） | `ps`/任务管理器显示正常 |

---

## 7. 风险与回滚

1. **中断现场保存不完整** → 随机崩。缓解：先只保存 GPR + iret 帧（内核禁用 SSE），
   在 ISR 出口加"帧校验"（检查 cs/ss 是否合法），异常立刻蓝屏而不是静默跑飞。
2. **切换点混用布局**（协作 vs 抢占）→ 栈错位。缓解：两个入口函数、各自恢复，
   代码里用不同的 `struct` 描述帧。
3. **临界区未关中断** → 队列竞争。缓解：所有队列操作只经 `sched_*` 接口，
   接口内部关中断；代码评审时全局搜"直接改 g_tasks"。
4. **TLS 状态机化引入协议错误** → 握手失败。缓解：先保留同步实现做 A/B，
   用固定站点对比握手结果；失败自动回退同步（并打日志）。
5. **回滚**：`sched` 通过编译开关 `SAYLTER_PREEMPT=1` 控制；关掉时 IRQ0 只计数不发调度，
   行为回到今天。网络异步独立于调度，可单独回滚。

---

## 8. 验证清单（端到端）

- [ ] `.\run-ide.ps1 -VirtGpu`：TTY → `gui` → 桌面鼠标可自由移动、点击有响应。
- [ ] 打开设置：侧边栏五页可切换，选中态高亮；宽度/中文渲染正常。
- [ ] 打开浏览器访问 `https://saylter-storage.ruanftrix.cn/lang/list.json`：
      加载期间鼠标可动、窗口可拖。
- [ ] 登录后语言包自动同步：串口出现 `[lang]` 阶段日志；`system\lang\zh-Hans.json` 落盘。
- [ ] 断网重启：不报错、不冻、回退内置表。
- [ ] 任务管理器看到抢占计数增长；`ps` 输出正常。
- [ ] 连续运行 10 分钟：无内存持续上涨（`mem` 命令看标签）、无死锁。

---

## 9. 待办（上一轮遗留，与本轮一起收尾）

1. **桌面图标设置生效**：设置页已写 `etc\desktop.cfg` 的 `iconsize/showicons/aligngrid`，
   但内核 `gui.c` 还没读。需要：读取 → 格子尺寸/图标尺寸/是否绘制/拖动吸附。
2. **显示页生效**：`etc\display.cfg` 的 `dpi/width/height` 已写入，内核未读。
   DPI 与分辨率是两件独立的事（用户明确要求）：
   - 分辨率：运行期切 VBE 模式风险高（BIOS 重入 + SMM），建议放入启动阶段或独立轮次；
   - DPI：全局 UI 缩放需要贯穿文本绘制与组件尺寸，单独评估。
3. **Config 管理器**：设置页已实现（仅 root、列表/编辑/保存），需要真机验证保存后
   `etc\system.cfg` 注释保留、值正确。
4. **语言包部署文件**：`assets/lang/` 下 5 个 JSON 已就绪，服务器已上线；
   本轮异步链路打通后要回归一次 SHA-256 校验。
5. **字体**：外置字库已验证（93,313 字形、索引 + 缓存），但"48 档在真实标题场景"
   还没截图验证。
6. **TTY 终端改造为 ring3 独立进程（Slyz3 编写，功能无损）**：当前 TTY 终端仍在
   `shell.c` 里以内核态实现（`shell_main` / `readline` / 内置命令表）。计划改为
   ring3 独立进程 + Slyz3 脚本主循环，内核只保留最小宿主与系统调用，逻辑不再回落
   到 `shell.c`。必须逐项保留并验收：
   - 命令解析、内置命令全表、命令未找到提示与相近命令建议；
   - 行编辑：Insert 插入/覆盖、左右方向键、Backspace/Delete、Home/End、历史上下翻；
   - 输出重定向与管道语法等价；
   - UTF-8 与中文宽字符（汉字两格、续格不重复出墨）、颜色、清屏、滚动区与保留区；
   - PS/2 鼠标滚轮翻回滚历史、光标闪烁、输出期间鼠标不冻结（`gfx_present_with_mouse`
     的输入泵要继续生效）；
   - 登录/账户/权限（root 与普通用户能力差异）、cwd 与提示符刷新；
   - 退出到内核或重启的路径不变。

   实现要点：新增系统调用号接在 `src/include/slyz.h` 现有编号之后，并在
   `tools/slyz3c/slyz3c.c` 的 `g_calls` 表登记（撞号会被当成内置函数，历史上踩过）；
   参考 `slyz3_tty.c`（TTY 宿主）与 `gui_pe.c`（ring3 图形应用范式）、`process.c`
   （ring3 进程与 int 0x80）。本条只作为文档待办记录，不设定时任务——定时任务
   无法在触发时补充上下文，不适合这类需要边讨论边推进的改造。

---

## 10. 关键文件索引

| 用途 | 文件 |
| --- | --- |
| 任务与切换 | `src/kernel/task.c` / `task.h`（`task_switch`、`task_yield`） |
| 中断与 IRQ0 | `src/boot/pm.asm`（`isr_timer` 1217 行附近、PIC 930 行附近、IDT 881 行附近） |
| 调度器（待建） | `src/kernel/sched.c` / `sched.h` |
| SlyzVM | `src/kernel/slyzvm3.c`（`slyz3vm_step` 1017 行） |
| 网络 | `src/kernel/net.c`（`net_http_get_ex` 2095、`net_tcp_*`）、`net.h` |
| TLS | `src/kernel/tls.c` |
| 语言包 | `src/kernel/lang.c` / `lang.h`（`lang_sync_remote`、`lang_load_text`） |
| 设置应用 | `samples/settings3.slyz3`（声明式 + 侧边导航 + Config 管理器） |
| 设置页宿主 | `src/kernel/gui.c`（`gui_settings_render` 现在只转发 Slyz3）、`gui_slyz.c` |
| SlyzUI | `src/kernel/slyzui.c` / `slyzui.h`（`ui.show`/`ui.value` 已实现） |
| 系统调用号 | `src/include/slyz.h`（55-68 已用，70 起 gfx，务必核对再取号） |
| 编译器内建表 | `tools/slyz3c/slyz3c.c`（`g_calls` 表，新增 API 必须登记） |
| 构建 | `build.ps1`（`-Only` 组；内核编译列表 682/685 行） |
| 字库 | `src/kernel/font_cjk.c`（SFONT v2 分页加载）、`assets/fonts/saylter-han.sfont` |

---

## 11. 已确认的坑（不要重踩）

1. `build.ps1 -Only` 用 `-File` 调用时，`-Only a,b,c` 会被当成**一个字符串**，
   导致什么都没重编。必须 `-Command "& '.\build.ps1' -Only 'a','b'"`。
2. 仓库源文件是 **CRLF**；用脚本整体重写文件会变成 LF，diff 爆炸。改完用二进制方式
   统一转回 CRLF。
3. `build.ps1` 必须保持 UTF-8 **with BOM**（否则 PowerShell 5.1 按 GBK 解析中文注释出错）。
4. Slyz3 脚本里 `on`、`key`、`start` 是保留字，不能当变量/参数名。
5. 动态 markup 里的路径必须把 `\` 转义成 `\\`，否则 `system\wallpapers` 变成
   `systemwallpapers`。
6. `slyzfs` 单文件写入超过连续空闲区会失败（`data_append` 有 extent 上限 8），
   15MB 字库能写进去是因为构建期分配连续；新增超大文件前先看剩余空间。
7. 协作式调度下 `TLS` 握手会冻死 GUI（本文起因）。抢占做完前，**不要**在任何
   主循环里直接调用 `net_http_get`。
8. 用户要求：禁止浏览器三大弹窗、禁止 CDN（jsdelivr/qweather/yunzhiapi）、
   主题色跟随设置、UI 文案必须入语言包。
