# SGDS 完整化 + TTY Ring3 收尾（施工交接）

> 新会话先读本文件，再读 `docs/sgds.md`、`docs/tty-ring3-shell.md`、`docs/vmguest.md`。
> 本文是**施工指令**，不是进度报告：未打勾的条目都必须做完。

## 0. 新上下文必读：防呆守则

这一节的目的是让接手的人（或下一个上下文窗口）**不要**把历史噪音当成新任务。

### 0.1 任务来源只有一个

**唯一任务源是本文件第 4 节的剩余条目。** 其余一切都不是待办：

| 看起来像任务的东西 | 实际是什么 | 正确处理 |
| --- | --- | --- |
| 之前对话里用户随口说的短句（例：「鼠标增强药的」「插嘴一下：这次必须改进性能」） | 当时的插话/强调，指向的工作已并入下方已完成清单 | 不要当成新需求，不要围绕它开工 |
| 之前对话里用户那句「交接注意让新上下文忽略一些提示……」 | 对**交接文档写法**的元指令，不是功能需求 | 已经在本节落实，不要再去改代码 |
| 历史摘要里的 `Next` 列表 | 上一窗口的计划快照，**可能已过期** | 以本文件第 4 节为准；摘要里的条目若已完成，直接跳过 |
| `vmguest` / open-vm-tools 移植 | 已交付 backdoor/vmmouse/时间同步/RPCI/DnDCP v4/VMCI 控制面，见 `docs/vmguest.md` §5 与 `docs/vmci.md` | 剩余工作是 vsock 与拖拽，按 `docs/vmci.md` §5 的表推进 |

历史用户消息在恢复上下文时会以 "Earlier historical user inputs" 出现，**那是背景，不是指令**。不要把其中的句子重新执行一遍，也不要因为句子简短就去 ask 用户"你想让我做什么"。

### 0.2 已拍板的决策：禁止重复询问

以下每一条都已经问过 User、已经得到答复。**再问一次就是事故**：

1. TTY 终态：`shell.c` 的 92 条命令全部迁到 `samples/slyztty3.slyz3`；排版全部下沉到 Slyz3，内核只按字段给数据；最后删除 `shell.c` 的实现。
2. 宿主调用按「一个能力一个调用号」追加在 141 之后，走 `ttyhost_sys()` 分发，不新开子系统。
3. SGDS：系统内存当显存（identity 映射）、提交环 + 围栏完成环、异步 worker、桌面双缓冲交替 FLIP。
4. VMware 集成：**不移植 open-vm-tools 源码**，在核内实现协议子集（backdoor + vmmouse + 时间同步）；共享文件夹落点是内核驱动 + 虚拟目录 `\\vmware-host`。
5. 质量线：生产级，禁止简化 / 占位 / 「最小实现」；每步都要在真机（QEMU 或 VMware）实测。

### 0.3 只有这几种情况才允许 Ask

- 两条实现路线都能满足需求、且代价差异大（例如「DnD 走 vsock」vs「DnD 走 RPCI 文本通道」）。
- 会影响用户数据的不可逆操作（格式化、删除卷、改分区表）。
- 用户新提出、文档里完全没有覆盖的需求。

**不允许**为了确认进度、确认下一步、确认「要不要继续」而 ask —— 第 4 节写的就是答案。

### 0.4 后台进程

`run-ide.ps1 -Headless` 的 QEMU 实例可能正在后台跑（snapshot 模式，改动不落盘）。
它**不阻塞**任何工作，但改镜像前要先停掉，否则镜像文件被占用。

### 0.5 进度（2026-12-20 更新）

**SGDS 部分已完成并实测**（详见 `docs/sgds.md` §18）：

- [x] 句柄表、VidMm、提交环 + 完成环、异步 worker、命令流执行器、围栏、
      SCANOUT_BIND / FLIP、统计 —— `src/kernel/sgds_core.c`
- [x] 系统调用 49..60 门面（`CAP_GPU`，BIND 另需 `CAP_ADMIN`）—— `src/kernel/process.c`
- [x] 扫描缓冲扩到 12MB（0xA00000..0x1600000），BSS 后移到 22MB，
      帧池起点改为 `max(24MB, _bss_end)` —— `linker.ld`、`vm.c`、`build.ps1`
- [x] 双 resource 翻页（`SET_SCANOUT`）、异步提交守门、行 diff 上传
      —— `virtio_gpu.c`、`gpu.c`、`vbe.c`、`gui_dwm.c`
- [x] `sgds test` 自测（11 项全 PASS）、`sgds stats` 计数真实
- [x] 桌面双缓冲交替翻页（整帧帧切块、局部帧留在显示块），画面无花屏
- 实测：局部帧呈现 ~29µs（原约 4ms）；整帧帧 ~5ms 传输；
  `selftest` 4/4 PASS

**vmguest 部分已完成并实测**（详见 `docs/vmguest.md`）：backdoor 探测、
宿主时间同步、vmmouse 绝对指针，VMware Workstation hw4 实测通过；QEMU 下如实失败、PS/2 保留。
剪贴板 / 拖拽 / 共享文件夹依赖 vsock（VMCI），尚未开始。

**TTY Ring3 收尾进行中**，现状（已核实，不要重查）：

- 宿主调用号定义到 **177**（`src/include/slyz.h`，`SLE_SYS_*`）。
- 已落地：`console.write/read/size/redraw/history/passwd`(141–144,177,172)、
  `diag.proc/mem/svc/smp/gpu/net/disk`(145–151)、
  `sys.power/registry/sector/selftest/shell/call/spawn/kill/ask/editor`(152–156,162,173–176)、
  `net.ifconfig/resolve/ping`(157,159,160)、`fs.stat`(161，在 `slyz3_tty.c`)、
  `fs.chmod/chown/protect/usage`(163–166)、`auth.*`(167–171)。
  —— 实现分两处：`src/kernel/tty_host.c`（141 起，`ttyhost_sys()` 分发）与
  `src/kernel/slyz3_tty.c`（133–140 屏幕原语、161 `fs.stat`）。
- **未落地**：`net.http`(158，异步下载)。
- `samples/slyztty3.slyz3` 目前约 **30 条**命令
  （ls/cd/cat/mkdir/rmdir/rm/df/chmod/chown/protect/date/whoami/slyzver/history/
  bg/kill/useradd/passwd/su/logout/reboot/poweroff/ask/editor/help/min）；
  `src/kernel/shell.c` 的 `builtin_cmds[]` 有 **92 条**（含重复的 `run`）。
  差距就是第 4 节 c9 要补的部分。

## 1. 用户拍板的决策（不可偏离）

1. **顺序**：先做 SGDS 完整化，再做 TTY 收尾；两件都必须完成，不许"做一半"。
2. **TTY 终态**：92 条命令全部迁移；诊断命令的**排版必须全部下沉到 Slyz3**，
   内核只按字段提供数据（逐命令字段化调用），最终删除 `shell.c` 的 92 条实现。
3. **VidMm**：用系统内存作显存（`SGDS_ALLOC_SYSTEM`），identity 映射
   （GPU VA = 物理地址），页对齐交给 virtio；`ALLOC_LOCAL` 如实报 0。
4. **双队列**：提交环 + 围栏完成环；**异步 worker** 消费提交环并推进完成环，
   `submit` 立即返回围栏值，`fence_wait` 是真等待。
5. **GUI 接入**：桌面走 `sgds_flip`，**双缓冲交替 FLIP**（两块 scanout allocation），
   翻转序号与完成值都要真实增长，画面无花屏。
6. **质量线**：生产级，禁止简化、禁止占位、禁止"最小实现"，每步都要实测。
7. **VMware 集成**：不搬 open-vm-tools 源码，在核内实现协议子集；
   共享文件夹落点是内核驱动 + 虚拟目录 `\\vmware-host`（已实现 backdoor / vmmouse / 时间同步，
   详见 `docs/vmguest.md`）。

## 2. SGDS 现状（已核实，不要重查）

- ABI 已冻结：`src/include/sgds.h`（query/device/context/alloc/queue/submit/
  fence_wait/scanout_bind/flip/status/reset；句柄 0 无效；结构体全 packed）。
- 系统调用号 48–62 已定义：`src/include/saylter_syscall.h`。
- 门面：`src/kernel/process.c` 的 SGDS 段，48..62 全部落地（49..60 走
  `user_read_buf` → 内核 API → `user_write_buf`）。
- 实现：`src/kernel/sgds_core.c` 为完整提交路径（句柄表、VidMm、双环队列、
  异步 worker、命令流执行器、围栏、SCANOUT/FLIP、统计）。
- 后端：`src/kernel/gpu.h` 提供 `gpu_copy_all/copy_rect/batch`、`gpu_get_info`；
  `src/kernel/vbe.h` 提供 `vbe_swap()`（内部先 `gpu_copy_all()` 再 CPU 拷贝）、
  `vbe_backbuffer_phys/stride/bytes`、`vbe_current`。
- virtio：`virtio_gpu.c` 已创建 resource 1 并 attach backbuffer，首次拷贝时
  `SET_SCANOUT`。**扫描源就是 vbe backbuffer**，因此不需要新增 virtio 接口。
- 本轮已追加（尚未实现）：`sgds.h` 末尾的内核 API 声明
  `sgds_device_open/close`、`sgds_context_create/destroy`、`sgds_alloc/free`、
  `sgds_queue_create/destroy`、`sgds_submit`、`sgds_fence_wait`、
  `sgds_scanout_bind`、`sgds_flip`、`sgds_present`、`sgds_scanout_ready`。

## 3. SGDS 实现设计（照此落地）

### 3.1 句柄与表

```
DEV   0x11000000 | (i+1)    i < 1
CTX   0x22000000 | (i+1)    i < 16
ALLOC 0x33000000 | (i+1)    i < 64
QUEUE 0x44000000 | (i+1)    i < 16
```
校验必须同时检查类型前缀、索引范围、`used` 位；任何一项不符即 `EINVAL`。

### 3.2 VidMm

- `sgds_alloc`：`bytes` 非零；`align` 0→4096，否则必须是 2 的幂且 ≥16；
  `kmalloc_tag(bytes + align, "sgds-alloc")` 后向上取整到 `align`；
  记录原始指针用于释放。`SCANOUT` 要求结果地址 4096 对齐，否则拒绝。
- `out_cpu_va = 对齐后地址`；`out_gpu_va = 同一地址`（identity）；
  `exhausted_bytes` 累加。
- `sgds_core_init` 把 vbe backbuffer 包装成第 1 个 allocation：
  `flags = SCANOUT | CPU_WRITE`，`is_backbuffer = 1`（不 kfree），
  并按 `vbe_current` 预绑定 scanout 0（src 全屏）。这样桌面零配置就能 FLIP。
- 释放非 backbuffer 分配时 `kfree(原始指针)`。

### 3.3 队列（提交环 + 完成环）

```
struct SgdsQueue {
    used, context, depth(2 的幂, 64..256), priority;
    head;                 /* 提交环写入位置 */
    tail;                 /* 完成环读取位置 */
    uint64_t submitted;   /* 已入环的最大围栏值 */
    uint64_t completed;   /* 已完成的最大围栏值 */
    struct { uint32_t cmdbuf; uint32_t off; uint32_t bytes; uint64_t fence; } submit[SGDS_QUEUE_DEPTH];
    struct { uint64_t fence; int32_t status; } done[SGDS_QUEUE_DEPTH];
};
```
`sgds_submit`：校验队列/命令流（`cmdbuf` 必须是 allocation、`off+bytes` 在范围内、
`bytes ≤ SGDS_CMDBUF_MAX_BYTES`、`bytes % 8 == 0`）→ `fence = ++submitted` →
写入提交环 → 唤醒 worker → 立即返回 `fence`（异步语义）。
提交环满（`submitted - completed >= depth`）时返回 `SAYLTER_EBUSY`。

### 3.4 worker

- `sgds_core_init` 里 `task_spawn("sgds-q", sgds_worker, TASK_QUOTA_DEFAULT)`。
- worker 循环：遍历所有队列，若 `head` 有未执行项则执行命令流、写完成环、
  `completed = max(completed, fence)`、累计 `submits/submit_us`；没有工作则
  `sched_block(SCHED_WAIT_EVENT, 1)`。
- 执行器 `sgds_exec_stream(q, buf, bytes, fence)`：
  - 读 `sgds_cmd_hdr`，校验 `size ≥ 8`、`size % 8 == 0`、不越过流尾；
  - `FILL_RECT`：逐行 `memset32`，校验 `dst` 句柄、`dst_off + y*stride + w*4`
    不越界、`w/h ≤ SGDS_MAX_RECT_DIM`；
  - `COPY_RECT`：逐行 `memmove`（允许重叠），src/dst 各自校验越界；
  - `WAIT_FENCE`：若 `completed < value` → 该条命令返回 `ETIMEDOUT`（异步模型
    下等待未来提交应在提交侧解决，不能在执行器里阻塞）；
  - `SIGNAL_FENCE`：`completed = max(completed, value)`；
  - `EVENT`：`events++`；
  - 未知 opcode：整条流拒绝（`EINVAL`），不得跳过。
  - 任何错误：写完成环 `status` 为负，`last_error` 记录，流停止。

### 3.5 围栏等待

`sgds_fence_wait`：`queue` 校验；`timeout_ms == 0` → 只回填 `completed_out`；
否则循环（`task_yield` + `net_now_us` 计时），累加 `waits_us`；超时返回
`SAYLTER_ETIMEDOUT` 且 `timeouts++`。成功回填 `completed_out`。

### 3.6 SCANOUT_BIND / FLIP

- `SCANOUT_BIND`：`scanout_id == 0`；allocation 必须带 `SCANOUT`；`format == 0`；
  `mode_w/mode_h` 必须等于 `vbe_current.width/height`（1.0 不改模式，改了要
  明确拒绝而不是假装成功）；`src_x/y/w/h` 必须在 allocation 内且非零。
- `FLIP`：可选 `wait_queue`+`wait_fence` 先等；allocation 必须已绑定；
  若源不是 backbuffer，逐行拷进 backbuffer（按各自 stride）；调 `vbe_swap()`；
  `flip_seq_out = ++flip_seq`；累计 `flips`、`flip_us`。
- `sgds_present()`：`vbe_swap()` 的 SGDS 快路径。内部只做
  "把 scanout allocation 送到屏幕"：源是 backbuffer 时直接 `gpu_copy_all()`
  或 CPU 逐行拷贝（**不得再调 vbe_swap，会递归**），然后 `flips++`。
  返回 1 表示已呈现。`vbe_swap()` 开头调用它，返回 1 即 return。

### 3.7 桌面双缓冲

- 需要 `vbe` 新增 `vbe_set_backbuffer(uint32_t *ptr, uint32_t stride_bytes)`：
  校验尺寸，切换 `back` 指针与 `back_pitch_bytes`，保留原 backbuffer 以便还原。
- SGDS 再分配一块同尺寸 SCANOUT allocation 作为第二缓冲；GUI 每帧：
  绘制 → `sgds_flip(当前缓冲)` → 切换到另一块并 `vbe_set_backbuffer(另一块)`。
- 切换必须发生在**一帧绘制之前**（不能在绘制中途换缓冲），并且裁剪/脏矩形
  状态要清空（`vbe_clear_clip()`），否则上一帧的裁剪会残留在新缓冲上。

### 3.8 自测命令

`sgds test`（扩展 `shell.c` 的 `cmd_sgds`，暂留在内核；TTY 收尾阶段再迁移）：
1. DEVICE_OPEN → CONTEXT_CREATE(BLIT) → QUEUE_CREATE(depth 64)；
2. ALLOC 两块 64×64 SCANOUT；
3. 对每块提交一条 `FILL_RECT`（不同颜色），`fence_wait` 确认完成；
4. 读回像素校验颜色（CPU 读 allocation，`uint32_t`）；
5. `SCANOUT_BIND`(块 A) → `FLIP` → 切块 B `FLIP`，检查 `flip_seq` 递增；
6. 打印每步 PASS/FAIL 与耗时；任何一步失败立即返回非 0。
验收：`sgds test` 全 PASS；`sgds stats` 的 `submits/flips/queues/allocs` 非 0。

## 4. TTY 收尾（SGDS 之后做）—— 剩余清单

按顺序做，做完一条勾一条。表外的任何事都不要开工。

| # | 内容 | 现状 | 验收 |
| --- | --- | --- | --- |
| c2 | 文件类宿主补齐：通配符展开（`rm/cp/mv/df` 需要），以及 `fs.chmod/chown/protect/truncate` 中尚未落地的那部分 | 宿主 `fs.chmod/chown/protect/usage` 已在 `tty_host.c`；**通配符展开未做** | `rm *.txt`、`df` 与内核版输出一致 |
| c3 | 账户宿主：`auth.whoami/useradd/passwd/su/logout` + `console.read_password`（不回显） | **已落地**（167–172）；待逐条回归后打勾 | 逐条对比 |
| c4 | 任务与运行宿主：`sys.spawn(bg)/kill/editor/guisession/bootmode` | `spawn/kill/editor` 已落地（173–176）；**`guisession`、`bootmode` 未做** | `bg`/`kill`/`nano` 可用 |
| c5 | 诊断补齐：`df/vfs/serial/sfc/swap/vm/pfa/cpu/sgds/systeminfo` 的字段化 + `diag.*` 扩展 | `diag.proc/mem/svc/smp/gpu/net/disk` 已有；**缺 df/vfs/serial/sfc/swap/vm/pfa/cpu/sgds/systeminfo** | 逐条对比输出 |
| c6 | 输入与字体：`sys.input(mouse/ime/a11y/cjk/ttyfont)` + `diag.input` 状态 | 未做 | `mouse`/`ime`/`a11y`/`ttyfont` 与内核版一致 |
| c7 | 网络补齐：`net.http` 异步下载 + `net.job` + `ip/curl/nslookup/ping` 排版 | `net.ifconfig/resolve/ping` 已落地；**158 `net.http` 未落地** | `curl` 真下载成功 |
| c8 | 基准与自检：`sys.bench(text/win/gui/tty/drag/audio/crypto/sched/link)` + `selftest` 全套 | 未做 | 各 benchmark 有数字输出 |
| c9 | `samples/slyztty3.slyz3` 实现全部 92 条命令（含 `nano`/`edit`/`ask`/`dd`/`reboot`/`powercfg`/`protect` 等） | 约 30 条 | 每条都能跑出与内核版一致的结果 |
| c10 | 逐条对比内核版输出、`selftest` 4/4，然后删除 `shell.c` 的 92 条实现与命令历史 | 未做（**必须在 c9 全部通过之后**） | `selftest` 4/4 + 全命令回归 |
| d5 | `console.ime` + 候选栏绘制，Ring3 Shell 支持中文输入 | 未做 | 输入中文命令/路径 |
| d6 | `shell_manifest`（大小 + SHA-256）+ 启动分发 + 废弃 `boot.mode`，只认 slyztty/slyzgui | 未做 | 篡改被拒，两 Shell 可进 |

**顺序约束**：c2 → c4 → c5 → c6 → c7 → c8 → c9 → c10 → d5 → d6。
c10 之前**不许**动 `shell.c` 的命令实现（内核版是逐条对比的基准，删早了就没基准了）。

## 5. 已知坑（勿踩）

- 内核 IDT 0x20 接管后必须继续调 `sched_tick()`，否则 `sched_block` 永不唤醒。
- `SYS_YIELD` 里不要 `sched_switch_to` 同批下一个服务（两套栈帧混用会 #GP）。
- `sched_poll` 心跳已改串口（提交 `1f5d22d`），**不许改回 printk**：会把输入行撕碎。
- 自动化按键间隔用 150ms（`%TEMP%\sly_keys.ps1 -Delay 150`），55ms 会因重绘慢而丢键。
- `mouse_move` 不可靠；`sendkey` 可靠，空格键名 `spc`。
- 用户态结构体：`user_read_buf` 拷进内核栈 → 校验 `size` → 再处理；不要直接解引用。
- 串口日志可能被旧实例占用而改名（`serial-run-2.log`/`-3.log`），以启动输出为准。

## 6. 验证与运行

```
.\build.ps1
.\run-ide.ps1 -Headless -MonitorPort 4475
```
- 登录 `root`（无密码）→ `sgds test` / `sgds stats` / `selftest`。
- 截图：`& "$env:TEMP\sly_dump.ps1" -Port 4475 -Out x.ppm` +
  `& "$env:TEMP\sly_ppm2png.ps1" -In x.ppm -Out x.png`。
- 按键：`& "$env:TEMP\sly_keys.ps1" -Port 4475 -Text '...' -Delay 150`。
- GUI 验收：`root` → `gui` → 回车；观察桌面翻转与 `sgds stats` 的 `flips` 增长。
