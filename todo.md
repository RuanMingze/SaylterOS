# SaylterOS 待办（TODO）

> 记录规则：每条待办写清【需求】【已拍板约束】【现状与依赖】【实现清单】【验收标准】。
> 完成一条就在「已完成」里补一行 `T# 名称 — 提交/文档 — 一句话结论`，正文保留，方便回溯为什么这么做。
> 本文件只记"还没做"和"做完了的事实"，不记过程流水。

***

## 已完成

- **T1 恢复环境** — 2026-12-21，[pm.asm](file:///d:/Desktop/Ruanftrix/SaylterOS/src/boot/pm.asm) / [boot_state.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/boot_state.c) / [shell.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/shell.c) / [kernel.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/kernel.c) / [gui.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gui.c) / [audio.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/audio.c) / [build.ps1](file:///d:/Desktop/Ruanftrix/SaylterOS/build.ps1) — 计数落在裸扇区（原 LBA13，2026-12-23 后移到 LBA17），连续三次登录前失败进恢复环境、提示期强关作废、SlyzFS 不可用时恢复环境照常可用；VMware 与 QEMU 双跑实测通过。
- **T2 SNS 服务端部署** — 2026-12-21，[services/sns](file:///d:/Desktop/Ruanftrix/SaylterOS/services/sns) — Workers + D1 已上线 <https://sns.ruanftrix.cn>（自定义域名），两把钥匙分离、cron 清理、注册→推送→拉取→ack 线上实测通过。
- **T2 通知系统（本地 + Slyz3 API + GUI + applist + SNS 客户端）** — 2026-12-22，[notification.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/notification.c) / [gui_notify.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gui_notify.c) / [applist.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/applist.c) / [sns_client.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/sns_client.c) / [slyz_notify.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/include/slyz_notify.h) — 内核通知核心 + 四个 Slyz3 宿主完整 API + 右下角分组浮层与通知中心 + 截图排除 + `.slyzu` headless 入口 + SNS 异步客户端；串口与截图双证据见下方落地记录。

***

## T1 恢复环境（Recovery Environment）

### 需求

1. **触发条件**：连续三次在**登录之前**启动失败（蓝屏 / 异常重启），自动进入恢复环境。
2. **可见性**：进入恢复环境之前，早期加载条必须**明确提示**（当前已累计几次、这次是第几次、下一步会发生什么）。
3. **作废规则**：如果在加载条提示阶段**再被强制重启一次**，累计计数作废，回到正常启动流程，继续尝试进原系统。
4. **恢复环境能力**：保留负责"恢复"和"请求支援"的命令，`curl` 必须可用。
5. **服务裁剪**：恢复环境里禁用非必要系统服务（至少包括音频服务）。

### 已拍板约束

- 计数必须**落盘**，不能只靠内存：异常重启会丢掉一切内存状态。
- 触发判定只认"登录之前"的失败：进入登录界面之后的崩溃不计入（否则用户态程序崩溃会把系统拖进恢复环境）。
- 恢复环境**不是**重新安装：不动用户数据分区，只提供修复、回滚、导出、联网求援。
- 恢复环境里不加载音频驱动/服务；网络必须保留（`curl` 依赖它）。
- **计数载体不能是被保护对象**（2026-12-20 修正）：Windows 连 `ntfs.sys` 都加载失败时照样能计数进 WinRE，
  因为 bootmgr 的计数根本不在文件系统里。所以计数**不许写 `etc\` 下的文件**，
  必须由**引导器直接读写裸扇区**完成——文件系统驱动挂了也照常计数。
- 恢复环境**不能依赖 SlyzFS**：它是"最后一道门"，不能和要救的对象同生共死。

### 现状与依赖

- 目前**没有**启动失败计数，也没有恢复环境入口；`kernel.c` 每次启动都按固定顺序初始化。
- `curl` 已实现：`netcmd_curl`（[netcmds.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/netcmds.c#L554)），恢复环境可直接复用，不必另写。
- 服务注册集中在 [process.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/process.c)（`[SVC] fsd: started` / `[SVC] netd: started` 那套），需要一个"恢复模式"开关来裁剪启动集合。
- 启动早期（`pm.asm` → 长模式入口）到 `[KERNEL]` 之间是最容易 #DF 的区间，计数必须在进入这段之前就已在盘上。
- **引导盘布局（2026-12-23 调整，已核实 `build.ps1`）**：`LBA1..4`=stage2、`LBA5..16`=pm
  （`pm.bin` 4565B → 12 扇区）、**`LBA17`=T1 启动状态块**、`LBA18`=版本固化块、
  `LBA19`=内核起点、`LBA6144`=SlyzFS 模块、`LBA7280`=引导器原始快照、`LBA7296..7423`=内核裸日志、
  `LBA7424..8160`=疯狂模式画面、`LBA8192`=FS。
  → 状态块从 LBA13 后移到 **LBA17**，把 pm 的可用区从 4096B 扩到 6144B：
    加 EDID + VBE 模式优选 + 原始快照后，旧上限会把 `-Crazy` 诊断构建直接卡死在断言上。
  → 代价：免除清单（T3，尚未实现）暂时没有独立扇区，落地时按同一张表重新排布。

### 实现清单

1. **状态块：裸扇区 `LBA17`（512B），不经过任何文件系统**

   ```
   magic "SLBS1" | crc32 | boot_in_progress u8 | fail_count u8
   hint_shown u8 | last_stage u8 | boot_seq u32 | last_fail_stage u8
   ```

   - 读者写者只有两方：**引导器（stage2/pm.asm）** 与**内核早期（ATA PIO 就绪后）**。
     任何一方都不许经过 SlyzFS。
   - 引导器启动第一步：`boot_in_progress==1` → 上次没走完 → `fail_count++`。
   - **作废规则**：若 `hint_shown==1` 且 `boot_in_progress==1` → 用户是在提示阶段强关的 →
     `fail_count=0`、`hint_shown=0`，正常启动（这就是"再强关一次就作废"）。
   - `fail_count>=3` → 本次带 `recovery=1` 引导参数交给内核。
   - 随后写回 `boot_in_progress=1`、`boot_seq++`、`last_stage=EARLY`。
2. **阶段推进**：每个关键阶段（进长模式、挂载 ATA、挂载 SlyzFS、启动服务、进登录）
   更新 `last_stage`。**只写一个字节的枚举，不做字符串日志**（日志走 RAW\_LOG 那套）。
3. **成功盖章**：内核在"即将进入登录提示"时调 `boot_mark_ok()`
   （ATA 裸写：`boot_in_progress=0`、`fail_count=0`、`hint_shown=0`）。
   盖章动作本身**不依赖 SlyzFS**，所以文件系统挂了也不会误判成"启动成功"。
4. **加载条提示**：在 VBE 画面画一条进度提示，同时串口打一行，例如
   `[RECOVERY] boot failure 2/3 — enter recovery next boot (force reboot now cancels)`；
   显示这一刻写 `hint_shown=1`。
5. **三次触发**：`fail_count>=3` 时跳过常规启动流程，直接进恢复环境（`recovery>` 提示符）。
6. **恢复环境的"不依赖 SlyzFS"最小能力**（先做这些，够用且一定能跑）：
   - `curl`（内核内建，已有）
   - `bootinfo`（读并显示 LBA17 状态块：失败次数、上次停在哪一阶段）
   - `resetsig`（把 T3 的免除清单从内嵌副本重刷回 LBA14..17）
   - `reboot` / `poweroff`
7. **恢复环境的"需要 SlyzFS"增强能力**（检测到 SlyzFS 可用时才注册，挂不上就明确说明"不可用"）：
   - `vfs` / `fsck`、`sfc`（`SFC-DESIGN.md` 规格可复用）、`logdump`、`rollback`
8. **服务裁剪**：恢复模式下不启动音频驱动（`build\audio.slys` 不加载）、不启动无关后台服务；
   `netd`/`fsd` 能启动就启动（curl 与文件系统增强能力依赖）。
9. **退出**：`reboot` 后计数清零并尝试正常启动；连续三次进入恢复环境后不再自动重试，停在恢复环境等人工介入。

### 验收标准

- 人为连杀三次（登录前），第 4 次启动进入恢复环境，加载条显示 `3/3` 且提示文案明确。
- 在提示阶段强关一次 → 计数归零，下一次正常进系统。
- **文件系统驱动挂掉也能计数**：把 `slyzfs2.slys` 从盘上删掉（或改名）→ 连续重启三次后**仍然进入恢复环境**
  （证明计数走裸扇区，不依赖 SlyzFS）。这条是本次修正的核心验收。
- 恢复环境在 SlyzFS 不可用时仍能执行 `curl` / `bootinfo` / `resetsig` / `reboot`；
  增强命令显示"不可用"而不是崩溃。
- 恢复环境内 `curl http://<可达地址>` 能拿到响应；串口日志里**没有**音频驱动初始化行。
- 登录之后的崩溃/重启不会让计数增长（连续重启 5 次仍正常启动）。

***

### 落地记录（2026-12-21）

**为了解决「文件系统驱动挂掉时仍要能数启动失败次数」这个硬件/业务约束，我们采用「引导器用 BIOS int 13h 直接读写裸扇区 LBA17」的方案；当前实现可以完成「连续三次登录前失败自动进恢复环境、提示阶段强关作废、SlyzFS 完全不可用时恢复环境照常可用」这些能力，这个方案适合当前的单盘、单机、BIOS/UEFI 双引导的项目规模；它的边界是「LBA17 只容得下 512 字节状态、pm.bin 因此不能超过 6144 字节（内存侧更紧：5632 字节）」 —— 这条边界在 2026-12-23 被 EDID/VBE 优选/原始快照顶到过，处理方式是把状态块从 LBA13 后移到 LBA17 而不是砍功能；后续想要「网页式恢复界面 / 多盘冗余计数 / 快照回滚 / T3 免除清单」，可以按「把状态块与清单一起迁到独立保留区 + 恢复环境接入 GUI 框架」的路线增量扩展，不用推翻现有代码。**

- **载体**：LBA17，`magic "SLBS1"` + 偏移 8 的 CRC32（覆盖 12..511）。写者只有两方：
  引导器（[pm.asm](file:///d:/Desktop/Ruanftrix/SaylterOS/src/boot/pm.asm) 的 `boot_state_probe`，BIOS int 13h）
  与内核（[boot_state.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/boot_state.c)，走 `blk_read/blk_write`）。
  两边都不经过 SlyzFS，这是"驱动挂了也能计数"的唯一保证。
- **判定**：`boot_in_progress==1` → `fail_count++`；`hint_shown==1 && boot_in_progress==1` → 计数清零（提示阶段强关 = 作废）；
  `fail_count>=3` → 本次 `recovery=1` 并置 `hint_shown=1`（逃生门只对这一次有效）。`recovery_requested` 每次重算，
  绝不沿用旧值，否则上一次盖章失败留下的 1 会让下一次启动莫名进恢复环境。
- **盖章三档**：正常启动进登录前 `boot_mark_ok()` 全清；恢复环境到 `recovery>` 后 `boot_mark_recovery_ok()`
  **保留 fail_count**（断电重进恢复环境，不会再去正常启动里崩三次）；恢复环境的 `reboot` 才清零。
- **提示**：数字与"下一步会发生什么"由内核在 VBE 启动画面上显示（`kernel_boot_notice()`），同时写串口；
  引导器保持静默，只负责判定与落盘。
- **恢复环境**：`shell.c` 的 `recovery_main()`，在安装介质检测之后、SlyzFS 挂载之前分流。
  白名单命令 `curl / ip / ping / nslookup / bootinfo / resetsig / logdump / sfc / reboot / poweroff / help`；
  `fsck`、`rollback` 明确报"未实现"，其余一律"不可用"。`resetsig` 在 T3 清单落地前如实报告
  "盘上无清单、镜像内无内嵌副本、未改写引导区"。
- **服务裁剪**：不进 GUI（因此不加载 `audio.slys`），并在 `audio_init()` 里加恢复模式闸门；
  恢复环境不启动 fsd/netd，`curl` 走内核协议栈——恢复环境里"一定能跑"优先于"功能齐全"。
- **体积硬约束**：`pm.bin` 必须 ≤ 6144 字节（LBA5..16，磁盘约束），且 ≤ 5632 字节（内存约束，不得压到 0x9C00 的 VBE 查询缓冲）；LBA17 就是状态块本身。
  `build.ps1` 已加断言 `PM OVERLAPS BOOT STATE BLOCK`。当前 4026 字节，只余约 70 字节，
  往 `pm.asm` 加任何逻辑之前先量体积。
- **验证证据**：连杀三次 → 第 4 次进恢复环境并显示 `Boot failure 3/3 - entering recovery environment`；
  提示阶段强关 → 下次 `state loaded: fails=0` 正常启动；把 `slyzfs2.slys` 整段清零 →
  `[SLYS] raw: bad magic`、卷不可用，恢复环境照进且 `bootinfo` 照跑；`curl` 真实打到宿主 HTTP 服务
  （服务端收到 `User-Agent: SaylterOS/0.3-RC-home (x86_64)`）；盘上状态块 CRC 由内核、引导器、宿主脚本三方复算一致。
- **验证通道（可复用经验）**：`vmrun` 没有 sendkey，PowerShell `SendKeys` 与 computer-use 在当前桌面会话
  拿不到前台输入。可靠做法是把 vmdk 转 raw，用
  `qemu-system-x86_64 -display none -serial file:... -monitor tcp:127.0.0.1:4444,server,nowait -accel tcg,thread=single`
  启动，再向 monitor 逐键写 `sendkey <key>`（间隔约 140ms，`ret` 为回车），guest 的 printk 双写串口即可看到输出。
- **已知边界**：`logdump` 把 `system\logs\serial.log` 打到 printk，而 printk 又落盘同一个文件，
  有 256KB 上限兜底但未在真机执行过；要用之前先确认日志不会自放大。

***

## T2 通知系统（本地通知 + SNS 服务器）

### 需求

1. **Slyz 应用可以发送通知**。参数：
   - 标题（title）
   - 正文（body）
   - 图标（icon）
   - 图片（image）
   - 按钮（buttons，**最多 3 个**）
   - 其中部分参数不是必选（至少要有标题或正文之一）。
2. **本地通知**：不经过任何服务器，直接在本机弹。
3. **SNS 服务器**：类似 WNS / APNs 的推送服务，**暂不支持 Web Push**。
4. SNS **不是必须**：应用既可以直接发本地通知，也可以走 SNS。

### 已拍板约束

- 通知 UI 必须是自绘的（右下角 toast + 通知中心历史列表 + 根据任务栏位置调整）。
- 按钮最多 3 个；超过直接拒绝并返回明确错误，不做静默截断。
- 本地通知与 SNS 两条链路要能**各自独立工作**：SNS 不可用时本地通知不能受影响。
- 通知内容要能在**断网/重启**后仍然可查（历史列表落盘）。
- **交互风格学 macOS，但位置保持右下角不变**（2026-12-20 拍板）：不做"搬到右上角"这种改动。
- **同应用多通知自动折叠、可展开**：
  - 同一 `app` 的通知在右下角**堆叠成一组**，只完整显示最新一条，下面露出若干层的"堆叠感"；
  - 组上显示条数角标（如 `3`）；点击角标或该组 → 展开显示该应用的全部通知；
  - 折叠组内点单条 → 关闭该条；整组关闭 → 该应用全部清除；
  - 不同应用之间**按时间顺序排队**，不互相折叠。
- **截图默认不带通知**：系统的截图功能（`gui_dialog_open_screenshot`）拍出来的画面里**不能有 toast / 通知中心**。
  这是"通知是临时浮层、不属于桌面内容"的语义，和 macOS 一致。
- **按钮点击怎么交付，由应用在 `notify.send` 时自己选**（三选一，不是系统替它决定）：
  - `delivery: "drop"` —— 一次性。应用不在就没收，用户点了等于没点。
  - `delivery: "queue"` —— 暂存。点击记进通知记录，应用下次启动用 `notify.pendingActions()` 取走。
  - `delivery: "launch"` —— **系统立刻拉起应用执行**。
- **`launch` 有硬门槛**：应用必须在 `applist.cfg` 里有一条**有效注册**（主程序路径与卸载程序都有效），否则 `notify.send` 直接返回错误、不弹通知。没注册还想拉起，就是不允许，不做静默降级。

### 开工顺序（2026-12-20 拍板）

先做**本地通知**整条链路（内核队列 → Slyz API → toast/通知中心 → 历史落盘），
再做 `applist.cfg` 与 `launch` 模式，**SNS 服务端放最后**（纯后端，与 OS 零耦合，随时能插）。

### 现状与依赖

- 目前没有通知子系统；`clipboard.c` 的"监听 + 队列"结构可以借鉴（单例 + 变更回调）。
- 图片解码已有基础：`img_src.c`（BMP/PNG 资源加载），图标/图片可直接复用。
- GUI 侧有 `gui_dwm.c` / `gui_dialog.c`，toast 需要新增一个独立的浮层窗口类型，不能塞进现有对话框。
- 网络侧有 `net.c` + TLS（`tls.c`），SNS 客户端走 HTTPS 有现成栈。
- 目前**没有应用注册表**：`applist.cfg` 是 T2 要新增的东西，`launch` 模式依赖它先落地。

### 实现清单

1. **内核侧 `notification.c`**
   - 描述结构：`id / app / title / body / icon / image / buttons[3] / delivery / created_ms / read / ttl`
   - 队列：环形缓冲 + 去重（同 app 同 title 合并计数）
   - 持久化：`etc\notify\` 下的日志文件，启动时回放最近 N 条
   - 节流：每应用每秒最多 N 条，超出折叠成"还有 X 条"
   - **待点击动作队列**：`delivery=queue` 的点击记成 `{id, buttonIndex, at_ms}` 落盘，供应用下次启动取走
2. **`applist.cfg`（新增，`launch` 的前置）**
   - 位置：`etc\applist.cfg`，一行一个应用，字段至少包含
     `appId` / 显示名 / 主程序路径 / 卸载程序路径
   - **主程序路径**：指向 **`.slyz`** 或 **`.slys`**（两者都要过 T3 的信任链）。
     0.3 **只支持这两种**，原生 `.exe` 留到 0.4——解析器结构上预留分支，
     但 0.3 遇到 `.exe` 一律判无效并给出明确诊断，不做"先收下以后再说"。
   - **卸载程序路径**：指向新增的 **`.slyzu` 文件**，与 `.slyz` 是**两种**
     扩展名、两套执行语义，不允许共用同一个文件。
   - **有效性判定**：主程序是存在的 `.slyz`、卸载程序是存在的 `.slyzu`，
     两者都满足才算"有效注册"；`.exe`、扩展名不符、文件缺失、
     字段缺失，都按无效处理并留一条诊断（不静默忽略）。
   - **由这个决定带出来的必然事项**：`.slyzu` 是新文件类型，
     `launch` 拉起 `.slyz` 走 Slyz3 运行时即可，而 `.slyzu` 需要一个
     明确的执行入口（哪个组件负责跑它）；这一条在实现 `launch` 时必须
     一并定下来，否则"卸载程序有效"这条判定没有可执行的下游。
3. **Slyz API**
   - `notify.send({title, body, icon, image, buttons, delivery}) -> id`
   - `notify.cancel(id)`
   - `notify.list()`
   - `notify.pendingActions() -> [{id, buttonIndex, at}]`
   - 按钮回调：应用在本进程内时走 `notify.onAction(fn(id, buttonIndex))`
4. **`launch` 模式的拉起**
   - 点击 → 校验 `applist.cfg` 有效注册 → 立刻创建进程执行主程序
   - **把 `(notificationId, buttonIndex)` 同时写进待点击动作队列**，再随拉起参数传一份：
     应用无论"读到参数"还是"启动后查队列"都能拿到，任一条路径失效都不会丢事件
   - 拉起失败（路径失效/被删）→ toast 上标红并写一条诊断，不重试拉起
5. **GUI（右下角，行为学 macOS）**
   - 位置固定在右下角；滑入/停留/滑出
   - **堆叠单位是"应用组"不是"单条"**：最多同时显示 3 组（不同应用），同应用一律折叠进已有组
   - 折叠态：完整显示最新一条，下方露出 1~2 层"堆叠边"体现还有更多，右上角计数角标（`3`）
   - 展开态：点击角标/组 → 该组向下展开全部条目，可滚动；再点收起
   - 点击 toast 正文 → 打开通知中心并高亮该条；点击按钮 → 走 `delivery` 语义
   - 通知中心：按应用分组的历史列表 + 已读/未读 + 单条删除 + 按应用清除
   - 按钮渲染：最多 3 个，横向排列，超长省略
   - **截图排除**：通知层带 `exclude_from_capture` 标志。
     落点在 [gui_dialog.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gui_dialog.c#L192) 的 `dlg_capture()`：
     它现在直接整帧拷 `vbe_backbuffer_phys()`。改为"先置排除标志 → 强制整帧重绘一帧（不带通知层）
     → 拷贝 → 清标志恢复"，这样拍出来的是"通知不存在"的桌面，而不是把通知像素涂掉（涂掉会连下面的窗口一起糊掉）。
6. **SNS 服务端**（**已部署：`services/sns/`，2026-12-21；线上 <https://sns.ruanftrix.cn>**）
   - Workers + D1；`GET /healthz`、`POST /v1/devices`、`DELETE /v1/devices/:token`、
     `POST /v1/push`、`GET /v1/devices/:token/messages`、`POST /v1/devices/:token/ack`
   - 两把钥匙：`SNS_PROVISION_KEY`（只能注册）/ `SNS_PUSH_KEY`（只能投递），常数时间比较
   - 拉取不删、必须 ack 才删；过期由 cron 每天清理；单设备未读上限 100
   - 约束与 OS 侧对齐：按钮 ≤3、`delivery` 三档、`icon/image` 只收 `https://` 或 `asset:`
   - 设备标识：优先 VMware uuid / 网卡 MAC，退化到安装时生成的随机 id
   - 线上：D1 `saylter-sns`（WNAM，`b5428dcc-689b-4131-94a1-99beb862d3d1`）、自定义域名 `sns.ruanftrix.cn`、
     cron `17 3 * * *`、`SNS_ENV=production`；端到端（注册→推送→拉取→ack）已实测通过，细节见该目录 README。
7. **SNS 客户端**：`notify.channel{...}` 注册与拉取；失败时静默降级为本地通知，并在通知中心标一条"未送达"。

### 验收标准

- Slyz 应用调用 `notify.send` 后 200ms 内出现 toast；带 3 个按钮时按钮可点、回调收到正确索引。
- **折叠**：同一应用连发 3 条 → 右下角只有 1 组，显示最新正文 + 角标 `3`；
  点击后展开出 3 条，再点收起；两个不同应用各发 2 条 → 显示 2 组、互不折叠。
- **截图排除**：通知显示期间调系统截图 → 生成的 BMP 里**看不到** toast/通知中心；
  关闭通知再截图 → 画面与桌面一致（说明不是靠"事后涂白"，而是重绘时就没画）。
- 传 4 个按钮 → 返回明确错误，不弹通知。
- `delivery: "drop"`：应用退出后点按钮，无拉起、无残留动作。
- `delivery: "queue"`：应用退出后点按钮，重开应用调 `notify.pendingActions()` 能拿到 `{id, buttonIndex}`。
- `delivery: "launch"`：应用未注册 `applist.cfg` → `notify.send` 返回错误且不弹通知；
  已有效注册（`.slyz` 主程序 + `.slyzu` 卸载程序都在）→ 点按钮后应用被立刻拉起，
  且参数与 `pendingActions()` 两条路都能拿到同一次点击。
- 主程序写成 `.exe`、或卸载程序写成 `.slyz`（扩展名不符）→ `launch` 判无效并报错，
  错误信息要说明"0.3 只支持 .slyz / 卸载程序必须是 .slyzu"。
- `applist.cfg` 里主程序路径被删掉后再点按钮 → 标红 + 诊断，不重复拉起。
- 断网时本地通知照常弹出；恢复网络后 SNS 队列能补投。
- 重启后通知中心仍能看到未读历史，未取走的 `queue` 动作也还在。
- SNS 服务端在无客户端在线时把消息排队，客户端上线后按 TTL 投递，确认后删除。

### 落地记录（2026-12-22）

**为了解决「Slyz3 的值模型只有 nil / int / 字符串 / 数组、没有 map 也没有函数值，而通知要承载 8 个可选字段与一个按钮回调」这个语言层约束，我们采用「分步构建草稿 + 事件流注入 Hook」的方案；当前实现可以完成「本地通知全链路（队列→折叠→节流→落盘→右下角分组浮层→通知中心）+ 三档 delivery + `.slyzu` headless 拉起 + SNS 异步拉取」这些能力，这个方案适合当前「单机、单用户、同时最多几十条通知」的项目规模；它的边界是「通知 API 只能逐字段构建、不能写对象字面量；通知中心一屏画完不做虚拟滚动；SNS 只在图形会话里按 60 秒周期拉取」，后续想要「`notify.send({...})` 这种写法 / 上千条历史 / 真正的后台推送唤醒」，可以按「给 Slyz3 增加 map 类型 + 通知中心分页 + 把拉取下沉到 netd 服务」的路线增量扩展，不用推翻现有代码。**

#### 落地形态

- **内核核心**：[notification.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/notification.c)
  64 条环形表 + 32 条待点击动作队列；同应用同标题折叠计数；每应用每秒 5 条节流
  （超出叠成"还有 X 条"）；TTL 用墙上时间判，跨重启仍然准确。
  落盘是**单库定长槽**：`etc\notify\notify.db` 55840 字节
  = 32B 头 + 64×864B 记录槽 + 32×16B 动作槽，CRC32 覆盖全库，
  版本不符整库丢弃重建。图片走 `etc\notify\img\<hash>.<ext>` 旁路，
  库里只存引用。删除单条是回收槽位，不是打墓碑。
- **应用身份**：用 `.slyz` 文件的 stem（`calc` / `files` / …），
  **不是进程名**——所有 Slyz 应用的进程都叫 `slyzrun`，
  用进程名会让计算器和文件管理器的通知折叠进同一组。
  这一条在实现中踩过一次，属于必须写进记录的坑。
- **只弹一次**：记录带 `shown` 位。右下角的组到点消失后，
  同步逻辑不会因为"仍未读"把它重新弹回来；重启回放的历史一律
  标记为已上屏，只进通知中心。
- **Slyz3 API**：`slyz.h` 178..194 共 17 个动作，语义是分步构建
  `notify.begin → title/body/icon/image/button/delivery/ttl → send`，
  外加 `hook / cancel / list / count / read / remove / pending / launch`。
  草稿结构与纯函数放在 [slyz_notify.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/include/slyz_notify.h)，
  四个宿主共用同一份，谁都不需要各自复制"字段怎么填、按钮怎么数"：
  - [slyzrun.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/user/slyzrun.c)（ring3 图形应用，完整 Hook 在这里生效）
  - [slyz3_tty.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/slyz3_tty.c)（内核终端宿主）
  - [run_cmd.c](file:///d:/Desktop/Ruanftrix/SaylterOS/tools/slyzhost/run_cmd.c)、
    [slyzrt_host.c](file:///d:/Desktop/Ruanftrix/SaylterOS/tools/slyzc/slyzrt_host.c)
    （两个命令行宿主：完整本地表 + 提交时打一行到 stdout，能力边界写在代码里）
- **完整 Hook（非轮询）**：`notify.hook(handler)` 由编译器把 handler 解析成
  函数索引（语言里没有函数值），一半交给宿主填进 `SaylterNotifySend.hook_func`，
  一半进编译器主循环的 `SAYLTER_GUI_EV_NOTIFY` 分支。
  按钮点击时内核 `slyz_r3_notify_hook()` 直接往目标 pid 的事件队列推一条事件，
  解释器下一帧就把事件变成对 handler 的调用——脚本里没有一行轮询。
- **ABI 拆分**：Windows 的 `<sys/stat.h>` 会把 `SYS_OPEN` 定义成宏，
  和 `saylter_syscall.h` 的 enum 撞名。通知的结构体与字段上限因此
  拆到 [slyz_notify_abi.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/include/slyz_notify_abi.h)，
  命令行宿主只依赖它，不拉整张调用号表。
- **GUI 层**：[gui_notify.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gui_notify.c)
  右下角固定位置、最多 3 个应用组、折叠态露 1~2 层堆叠边 + 计数角标、
  展开态可滚动、悬停暂停倒计时；通知中心按应用分组、已读未读、单条删 / 按应用清 / 全部清；
  任务栏铃铛带未读角标，无焦点按 `n` 也能开合（键盘层拿不到 Win 修饰键，
  用与 f/e/t/b/s/m 同一套的无焦点单键）。
- **截图排除**：`dlg_capture()` 先置 `gui_notify_set_suppressed(1)`，
  调 `gui_notify_repaint_background()` 把通知覆盖区按真实桌面重绘并上屏，
  再拷像素，最后清标志。拍出来是"通知不存在"的桌面，不是把通知涂成色块。
- **applist 与 launch**：[applist.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/applist.c)
  解析 `etc\applist.cfg`（`appId | 显示名 | 主程序 | 卸载程序`）；
  有效注册 = 存在的 `.slyz`/`.slys` 主程序 + 存在的 `.slyzu` 卸载程序，
  `.exe` 明确拒绝并给出"0.3 只支持 .slyz / .slys"的诊断。
  `.slyzu` 的执行入口定为 `slyz_r3_start_headless()`（`args.gui=0`、`win=-1`，
  退出后槽位由 `slyz_r3_frame` 回收）。launch 点击走三通道：
  事件注入 + 动作队列 + 启动参数 `notify:<id>:<button>`，任一条失效都不丢事件。
- **SNS 客户端**：[sns_client.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/sns_client.c)
  读 `etc\sns.cfg`，设备 id 复用 `etc\device.id`（与 T3 同一份）；
  注册 → 拉取 → ack 全走**异步 HTTP 任务**，绝不在这里同步等待
  （同步 DNS+TLS 最坏六秒，每 60 秒卡一次桌面是不可接受的）。
  为此给 net 层补了 POST 与"带 Bearer 的 GET"（`http_client_ex` 一条实现，
  重定向 / chunked / TLS 校验只有一份代码）。失败只记状态、下次周期再试，
  本地通知一行代码都不受影响。
- **TTY 会话也有通知**：`shell_main` 挂载 SlyzFS 后调 `notification_init()`，
  提示符循环里调 `notification_tick()`。终端脚本发的通知会真的落盘，
  进图形会话后能在通知中心看到（历史标记已上屏，不会重新弹 toast）。

#### 验收证据

- 串口（QEMU + `-serial stdio`，TTY 会话跑 `run system\apps\notifytty.slyz`）：
  `send a = 1`、`send b = 1`（同标题折叠回同一 id）、`send c = 2`、
  `button4 = -1`（第 4 个按钮明确拒绝）、`send d = 3`、
  `send empty = -1`（空内容拒绝）、`count = 3`、
  `list0 id=3 app=slyztty title=按钮上限`、`list1 id=2 title=新邮件`、
  `pending = nil`、`launch = []`。
- 落盘：`dir etc\notify` → `notify.db 55840` 字节 + `img` 目录，
  与设计的 `DB_BYTES` 完全一致。
- 图形会话：`gui` 进入桌面后按 `n` 打开通知中心，`screendump` 截图可见
  按应用分组的"通知"面板、三条历史、时间戳、`全部清除` / `清除` 按钮、
  任务栏铃铛。第一版按钮宽度不够导致文字被面板右边缘裁掉，已按
  "汉字 32px/字"重算并复验通过。
- 构建：`.\build.ps1` 全绿，`kernel.bin 2,440,680 B`，
  `pm.bin 4565 B`（LBA17 状态块约束未被破坏；2026-12-23 从 4026B 增长到 4565B，上限同步从 4096B 放宽到 6144B）。

#### 尚未覆盖（下一轮）

- 通知 toast 的「点正文打开通知中心并高亮」只做了代码路径，没做自动化点击验证
  （QEMU 里 PS/2 相对鼠标无法稳定定位到卡片按钮）。
- `delivery=launch` 的端到端（点按钮 → 拉起 → 参数与队列双通道）需要在
  GUI 里手工点一次；`applist.cfg` 里还没有真实第三方应用条目，
  目前只有一个空表。
- SNS 客户端只做了代码与状态机，尚未对着线上 `sns.ruanftrix.cn` 跑一轮
  真实注册→推送→拉取→ack（需要配置 `etc\sns.cfg` 的 provision key）。

***

## T3 应用准入与信任链（slyz 必须有有效注册才能运行）

### 需求

1. **强制准入**：`.slyz` 要能运行，必须存在有效的应用注册条目；没有就拒绝执行（不是警告，是拒绝）。
2. **免除清单**：写在**引导扇区**，不可篡改，由 Ruanftrix 维护（系统自带/官方可信应用）。
3. **申请通道**：应用可以往 `saylter@ruanftrix.cn` 发申请，审核通过后拿到授权。
4. **安全底线**：恶意软件不能"把签名偷来"就跑；同时**不能对每次运行都做全文件哈希校验**（性能不可接受）。

### 已拍板约束

- 主程序是 `.slyz`；`.exe` 在 0.3 不考虑（见 T2）。
- 免除清单的信任根在引导区，**内核运行时只读**。
- 准入判定与 `applist.cfg` 是两件事：`applist.cfg` 是用户可见的元数据（显示名/图标/路径），**不是**信任来源；被篡改只影响展示，不影响是否放行。

### 现状与依赖

- **密码学缺口**：`crypto.c` 只有 SHA-256 / HMAC-SHA256，**没有非对称签名**。要做签名体系，需新增 **Ed25519 验签**（内核只需 verify，私钥永不上设备）。
- 引导区保留扇区已有先例：**LBA18** 是 512B 版本固化块（`sfc repair --full` 读它），**LBA7280** 起是 `pm.asm` 的裸日志槽。免除清单顺着这套约定排。
- 写盘能力：安装器/构建期写引导区已有先例（`build.ps1` 写 LBA18），运行期内核不写。
- **`.slys` 的现状（已核实）**：64B 头 = magic `"SLYSDRV\0"`(0..7) / version(8) / header\_size(10) /
  load\_addr(12) / image\_size(16) / bss\_size(20) / entry\_off(24) / **checksum(32)** / **name(40..62, ≤23 字节)**；
  `slys_load`（[slys.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/slys.c#L117)）目前**只校验结构与 checksum，没有任何信任判定** ——
  谁放一个文件进去就能加载，这是 T3 要堵的口子。
- **`checksum` 是简单求和**，只能防传输错误；篡改检测必须靠 SHA-256 + 签名，两者不可混用。

### 设计（三层信任）

**① 信任根：引导区一块，整块签名（LBA14..17，4 扇区 = 2048B）**

> 位置由 `build.ps1` 的实际布局倒推（**别再用 LBA19**：那里是内核起点）：
> `LBA1`=stage2、`LBA5..16`=pm、**`LBA17`=T1 启动状态块**、`LBA18`=版本固化块、`LBA19`=内核。
> 构建期必须断言 `pm` 尾部 ≤ LBA17。
> （T3 免除清单原计划占 `LBA14..17`，与 pm 扩容冲突，尚未实现，落地时按新表重新排布。）

```
偏移 0   magic "SLX1"
         ver u16 | count u16 | reserved
entries  { appId[24], digest[32], size u64, flags u32 }   // 64B/条，约 30 条
末尾     signature[64]                                     // 覆盖 magic..entries
```

- 内核启动**验一次签**（O(1)，与条目数无关），结果缓存在内存。
- "不可篡改"靠**改了就验签失败**，不是靠物理只读：失败 → 信任降级（非自带 slyz 一律不跑）+ 引导进 T1 恢复环境。
- 容量溢出：安装器拒绝写入、构建期报错，**不许静默截断**。

**② 第三方授权：单条签名，放可写区**

- `etc\trust\<appId>.sig`，每应用一个。
- 公钥分两把：`K_boot` 只签免除清单，`K_app` 只签第三方条目，互不污染。
- 签名覆盖 `appId + digest + size` 三元组，且 `appId` 必须等于 **slyz 文件头里的 appId**。

**③ 运行时缓存：解决"不能太严格校验哈希"**

- 只有未命中缓存才算 SHA-256；缓存键 = `size + mtime`，命中直接放行（O(1)）。
- 文件一改 → 键变化 → 强制重算 → 摘要不符 → 拒绝。

**防"偷签名"对照**

| 攻击                     | 结果                                 |
| ---------------------- | ---------------------------------- |
| 拷合法 `.sig` 到自己文件旁      | 摘要不匹配 → 拒                          |
| 改 slyz 文件头冒充合法 appId   | 文件摘要变 → 签名不匹配 → 拒                  |
| 改 `applist.cfg` 指向合法应用 | 等于运行合法应用本身，无害                      |
| 改引导区免除清单               | 整块验签失败 → 降级 + 进恢复环境                |
| 打包整个合法应用（含 `.sig`）重新分发 | 签名有效 —— **唯一缺口**，需"设备绑定"才堵得住（见待拍板） |

### 已拍板：`.slys` 与 `.slyz` 同等适用（2026-12-20）

`.slys`（`mkslys` 打包的原生镜像，64B 头）**继承同一套运行规则**，不是另立一套：

| 项目   | `.slyz`                        | `.slys`                                                   |
| ---- | ------------------------------ | --------------------------------------------------------- |
| 身份来源 | 文件内 appId                      | **头 +40 起的 name 字段（≤23 字节）**，正好装进免除清单的 `appId[24]`        |
| 完整性  | 内容 SHA-256                     | 内容 SHA-256（**头里的 `checksum` 只是简单求和，只防传输错误，不防篡改，不能当安全校验**） |
| 准入   | 免除清单 / `etc\trust\<appId>.sig` | 同上，同一套代码、同一套公钥                                            |
| 运行前置 | 信任通过                           | 信任通过（在 `slys_load` 跳到 `entry` 之前判定）                       |
| 卸载程序 | `.slyzu`                       | `.slyzu`（同样不许共用）                                          |

实现落点（`.slys` 特有）：

1. `slys_load` 现有校验顺序保持不变（magic / version / 大小 / 地址 / checksum），
   **在"读完镜像、准备跳转"之前**插入 `trust_check_app(name, path)`；
   读盘时顺手算 SHA-256，不额外多读一次盘。
2. 不通过 → **清零已写入的目标区**再返回失败，不许留下"半加载"的模块。
3. 免除清单条目加 `TRUST_FLAG_NATIVE` 位，标记这是原生代码（驱动级权限），
   便于审计"哪些是危险件"，但**判定规则与 `.slyz` 完全一致**（不因危险就放宽，也不因危险就额外要私钥）。
4. 信任 ≠ 注册：**驱动只需要过信任链，不需要 `applist.cfg` 条目**
   （驱动不会被 `launch` 拉起，也不该出现在应用列表里）。

### 启动顺序的硬约束（`.slys` 带出来的）

外部盘上的系统驱动（`audio.slys` @0x02000000、`slyzfs2.slys` @0x04000000）也走 `slys_load`。
表面上会出现一个死锁：清单坏了 → 文件系统驱动加载不了 → 连恢复环境都进不去。

**但这个死锁的正确解法不是在信任链上开后门**（比如把 `slyzfs2.slys` 的摘要内嵌内核当"免检牌"），
而是让**进恢复环境这件事根本不依赖文件系统**（见 T1：状态块在裸扇区 LBA17，
`curl`/`bootinfo`/`resetsig`/`reboot` 全是内核内建、不碰 SlyzFS）。于是降级行为可以很干脆：

- **清单验签失败 → 降级**：本次**不加载任何外部 `.slys`**（包括 `slyzfs2.slys`），直接进恢复环境，
  用 `resetsig` 从内核内嵌副本重刷清单，重启即恢复。
- **降级态下不去信任盘上的任何驱动，哪怕摘要匹配**：降级的前提就是"盘上内容可疑"，
  再去拿一个盘上的可执行文件当信任来源，等于把钥匙挂在门上。
- 正常路径下 `slyzfs2.slys` 本来就在免除清单里（出厂安装写入），
  所以"驱动能加载"是**清单有效的常态**，不是特殊豁免。
- 禁止用"路径白名单"做信任：攻击者把恶意 `.slys` 放到那个路径就绕过了。

### 已拍板：签发的两档（2026-12-20）

签名条目里的 `flags` 用一位表示档位，**由签发方（Ruanftrix）在签的时候决定**，不是运行时猜：

- `TRUST_FLAG_DEVICE_BOUND` **置位** → 签名覆盖 `appId + digest + size + device_id`。
  运行时要拿当前设备 id 比对，换机器/重装直接失效（高价值、付费、内部应用用这一档）。
- **不置位** → 签名只覆盖 `appId + digest + size`，整包可以合法转发（普通应用用这一档）。

配套：

- `device_id` 来源顺序：VMware uuid → 网卡 MAC → 安装时生成的随机 id（落 `etc\device.id`，与 T2 的 SNS 设备标识复用同一份）。
- 设备绑定档被换机拒绝时，错误信息必须写明"该应用绑定设备，请重新申请"，**不能只说"校验失败"**——否则用户会以为文件坏了。
- 同一个应用允许先发"不绑定"档、后发"绑定"档（升级路径），以 `etc\trust\` 里的最新条目为准。

### 已拍板：0.3 的申请通道

- `slyzapply <appId>` 生成一段**可复制的申请码**（appId + digest + size + device\_id + 版本），用户自己发到 `saylter@ruanftrix.cn`。
- 审核通过后回一个 `.sig` 文件，`slyztrust import <file>` 写入 `etc\trust\` 并**立即验签**；验不过就拒绝写入（不许先落地再校验）。
- 0.3 **不做** OS 直发 SMTP（项目没有邮件栈），也不做 HTTP 自助申请；邮件只作人工备用通道的入口，不占实现。

### 实现清单

1. `crypto` 增加 Ed25519 verify（`ed25519_verify(pub, msg, len, sig)`），公钥编译期注入。
2. 引导区布局：`BOOTSTATE_LBA = 17`（T1 状态块，已实现）；`EXEMPT_LBA` / `EXEMPT_SECTORS`
   待定 —— 原计划的 `LBA14..17` 已在 2026-12-23 被 pm 扩容占用，落地时与本表一起重排；
   构建期断言三件事：`pm` 尾部 ≤ 13、清单尾部 ≤ 18（版本块）、内核起点仍是 19。任何一条不满足直接构建失败。
3. `build.ps1`：写免除清单（`--exempt <签名文件>`），无签名文件时写"空清单 + 合法签名"，不要写半截。
4. 内核 `trust.c`：启动验签 → `trust_state ∈ {ok, degraded}`；提供 `trust_check_app(appId, path)`。
5. 运行入口：`slyz` 执行前必须过 `trust_check_app`；失败返回明确错误（区分"未注册"与"注册但校验失败"）。
6. `applist.cfg` 只做元数据；条目存在 ≠ 可信，两者都要过。
7. 工具：`slyzapply <appId>` 生成可复制申请码；`slyztrust import <file>` 写入 `etc\trust\` 并立即验签。
8. 降级态行为：拒绝非自带 slyz/slys，串口与通知中心各留一条诊断，提示进恢复环境。
9. `.slys` 接入：`slys_load` 跳转前插入 `trust_check_app(name, path)`；失败清零目标区；
   读盘时顺带算 SHA-256。**不做摘要豁免牌**：清单验签失败时一个外部 `.slys` 都不加载，
   靠 T1 的内建恢复能力兜底（`resetsig` 重刷清单）。
10. `.slys` 的 appId 取头 +40 的 name 字段（≤23 字节），与 `appId[24]` 对齐；
    name 为空或非法字符 → 判无效并报错，不许回落成"用文件名"。
11. `device_id` 获取与持久化（VMware uuid → MAC → 随机，落 `etc\device.id`），与 T2 的 SNS 设备标识共用同一份实现，不许各写一套。
12. **`device_id` 的完整性（否则设备绑定形同虚设）**：
    - 优先级必须是**硬件不可改值**：VMware uuid（`vmguest` 可读）→ 网卡 MAC。这两者用户态改不动，攻击者拿不到"别人的 id"。
    - 只有在两者都取不到时才退化到随机 id；随机 id **不能只放 `etc\device.id`**（可写），
      必须同时写进引导区的一个保留槽（与免除清单同一套只读机制）或由清单签名覆盖，
      否则"改 `etc\device.id` 冒充别机"就能让绑定档跨机生效。
    - 任何情况下 `trust_check_app` 用的是**可信来源算出的 device\_id**，不是直接读 `etc\device.id`。

### 验收标准

- 未注册的 `.slyz` 直接运行 → 明确拒绝，错误信息能区分"没注册"与"注册了但校验不过"。
- 免除清单里的应用 → 正常运行；把清单所在扇区手动改一个字节 → 下次启动降级并进恢复环境。
- 篡改伪造：拷合法 `.sig` 到自家文件旁 / 改文件头冒充 appId → 均被拒。
- 修改 slyz 内容（mtime 变化）→ 下一次运行被拒（缓存不背锅）。
- 连续运行同一 slyz 100 次 → 只有第一次做摘要计算（日志/计数可证），其余走缓存。
- **绑定档**：把 `etc\device.id` 改掉（模拟换机）→ 绑定档应用被拒，且提示"绑定设备，请重新申请"；不绑定档应用照常运行。
- **绑定档反例（关键）**：把 `etc\device.id` 改成"另一台机器的值"后再拷入该机器的合法包 → **必须仍然被拒**（证明取 device\_id 时不信任这个文件）。
- **`.slys` 同权**：未进清单/无 `.sig` 的外部 `.slys` → 拒绝加载，且目标区被清零（不残留半加载模块）。
- **清单损坏不自锁**：手动破坏引导区清单 → 系统仍能起（只靠内核内建模块）并进入恢复环境；
  `resetsig` 能从内嵌副本重刷清单，重启后恢复完整功能。
- **降级态不信任盘上驱动**：清单损坏时，即使 `slyzfs2.slys` 内容完全正确也不加载（证明没开摘要豁免后门）。
- **路径白名单反例**：把恶意 `.slys` 改名成 `slyzfs2.slys` 放到原路径 → 仍被拒（证明校验用的是摘要不是文件名）。
- `slyztrust import` 一个被篡改过的 `.sig` → 拒绝写入，文件不落地。

***

## 已完成

（空）

## 构建系统改造（2026-12-23）

- **进度条**：真实计数（阶段权重 + 阶段内「已处理/总数」），单行原地刷新，输出重定向时自动关闭。
- **增量判断统一到脚本前部**（Need-Compile / Need-BuildFile / Need-BuildFileNoStamp / Test-Stale）：
  之前的调用点在函数定义之前，PowerShell 报「术语未识别」并被 2>&1 吞进日志，
  表面上构建成功，实际所有判断静默失效——这才是「每次都全量」的真正原因。
- **$depStamp 不再包含 build.ps1 自身**；改用编译参数指纹 build\.cflags，只有参数真的变了才全量。
- **链接按 .o 时间戳增量**；objcopy、pm.bin（含 KERNEL_SECTORS 参数戳）、字体嵌入、nasm 全部增量。
- **musl config.mak** 内容一致时不写盘（否则时间戳变化会让 make 全量重编整个库）。
- **镜像 I/O 改进程内 C#**（SaylterImgIo）：不再每次扇区写都启动 dd.exe；512MB 安装盘复制走 File.Copy。
- **ISO 与两处扇区镜像加时间戳判断**。
- 实测：改动后首次 22s，**无改动构建 9.6s**（原 5–8 分钟）。
- 待办：musl hello 与 UEFI 安装器（mkefiimg）仍每轮重做，可再加参数戳；ideImg 的增量判断还需复核。
