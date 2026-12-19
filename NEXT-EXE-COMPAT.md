# 下一步：PE / EXE 兼容层（Track 03）

> 交接摘要。读完这一份就能直接开工，不用回头翻聊天记录。
> 写于 2026-12-12，仓库 HEAD = `6238a14`（main，已 push）。

---

## 0. 语言风格（用户明确要求，必须遵守）

- 全程**中文思考**，回复用中文。
- **多使用 AskUserQuestion**：方向选择、兼容范围取舍、验收口径这类问题，不要自己拍脑袋，列 2–4 个选项让用户选。
- **幽默一点**：可以调侃恐龙、调侃 API 覆盖率，但技术结论必须严谨，不许用玩笑掩盖没验证的东西。
- 用户明确禁止：乱猜根因。**先加诊断打点、跑一次、拿数据说话**。上一轮就是因为凭空推测被骂了很多次。

---

## 1. 本轮已完成（背景，别重复做）

### 1.1 内核主体统一切换到 System V AMD64 ABI（commit 6238a14）

这件事对 PE 兼容层很关键，因为它划出了新的"跨 ABI 边界"：

| 区域 | ABI |
|---|---|
| 内核主体、NASM 胶水（`usermode.asm` / `pm.asm` / `entry64.asm`）、`.slys` 模块、`slyz3c` 生成代码 | **System V AMD64**（rdi/rsi/rdx/rcx/r8/r9，第 7 个起走栈，无 shadow space，非易失 rbx/rbp/r12-r15） |
| Windows PE 侧：`peruntime.dll`、`slyzc` 产物、UEFI `EFIAPI` | **Microsoft x64**（rcx/rdx/r8/r9 + 32 字节 shadow space + 0x28 栈对齐） |
| 主机工具（ucrt64 编译，如 `mkfs2.exe`） | Microsoft x64；调用 `.slys` 模块时必须 `__attribute__((sysv_abi))` |

**踩过的两个坑，别再踩：**

1. `usermode.asm` 的 `process_enter` / `process_abort_to_kernel` 必须成对保存恢复 `rdi/rsi`（SysV 下本可不管，但它们跨越 ring3 切片，多存一份更稳）。曾因缺保存导致 `vfs_svc_rpc` 的 `req` 指针在 RPC 后变成 `0xF000xxxx` 垃圾。
2. `slyz3c` 生成器：SysV 下**前 6 个参数都在寄存器**（不是 4 个），第 7 个起才走栈，被调者从 `[rbp+16]` 取。改 ABI 后忘了这条，`LIST` 的第 5 个参数 `max` 读成 0，目录列举直接返回 0 项。

### 1.2 fsd 服务化验证通过

- `[VFS] filesystem service online (fsd)`，根目录 3 项
- `dir` / `cat etc\version` / `mkdir` / `rmdir` 全走 fsd
- `ping 10.0.2.2` 4/4 0% loss；`nslookup openweathermap.org` → 15.235.204.135
- `svc` 显示 fsd（0x11）+ netd（0x2）running

### 1.3 用户的分工安排

> "GPU 太难，明天做，开始实现第三步的 exe 兼容层"

所以**不要碰 GPU**，专心 Track 03。

---

## 2. 用户指定的第一步（已完成，结果见第 10 节）

> "第一步运行 run-ide 测试当前的 runexe 没问题"

具体动作：

1. 构建（如果 `build\saylter-ide.img` 不是最新）：见第 5 节。
2. 后台启动 `run-ide.ps1 -Headless -NoReboot`。
3. 等约 80 秒到登录提示，用 sendkeys 登录 `root`。
4. 依次执行：
   - `runexe`（不带参数 → 跑内嵌 demo，即 `samples/pe/hello.exe`）
   - `runexe C:\system\apps\pehello.exe`（如果镜像里预置了的话，先 `dir C:\system\apps` 确认）
   - `runexe C:\system\apps\peclock.exe`
   - `runexe C:\system\apps\peregtest.exe`
   - `runexe C:\system\apps\pecrash.exe`（验证崩溃被捕获、内核不死）
5. 把串口日志里 PE 相关输出（`[PE]` 前缀）与程序输出记录下来，判定 Phase 1 是否仍然健康。

**注意**：ABI 大改刚落地，PE 侧是 MS ABI、内核是 SysV，`pe.c` 只做解析/映射（不直接调用 exe 代码），理论上不受影响；但 `peruntime.dll` 的导出被 PE 程序调用（MS↔MS，没问题），`peruntime` 内部访问内核能力走的是 `int 0x80` 自定义约定（与 C ABI 无关）。**如果 runexe 出问题，先怀疑映射/TEB/导入绑定，不要先怀疑 ABI**——用日志说话。

---

## 3. 现有 PE 基础设施（已具备，别重写）

### 3.1 架构（`src/kernel/pe.h` 顶部注释有完整说明）

```
USER_BASE                 exe 镜像
USER_BASE + 8MB           用户栈（process_create 建立）
PE_SHIM_BASE (USER_BASE + 16MB)   peruntime.dll
USER_HEAP_BASE           堆起点（+32MB）
```

- `src/kernel/pe.c`
  - `pe_parse` / `pe_rva_to_file`：PE32+/PE64 头解析
  - `pe_map_zero` / `pe_write` / `pe_read`：按节映射进目标进程地址空间
  - `pe_apply_relocs`：基址重定位
  - `pe_resolve_imports`：导入表绑定到 shim 导出
  - `pe_rt_load_exports` / `pe_resolve`：解析 `peruntime.dll` 导出
  - `pe_setup_teb`：建立 TEB/PEB
  - `pe_load_image` / `pe_run_image` / `pe_run_path` / `pe_run_demo`
- `src/kernel/pe.h`：对外接口（`pe_runtime_init`、`pe_load_image`、`pe_run_image`、`pe_run_path`、`pe_run_demo`）
- `src/user/peruntime.c`：用户态 libc/kernel32 shim（`printf` / `malloc` / `Sleep` / `GetTickCount` / `_initterm` / `__stdio_common_vfprintf` / `__p___argc` 等一大票 CRT 入口）
- `samples/pe/`：`hello.c`、`clock.c`、`crash.c`、`regtest.c`（4 个回归样本）
- shell 命令：`runexe [path]`（`src/kernel/shell.c` 约 4177 行 `cmd_runexe`，帮助在 812 行）
- 构建：`build.ps1` 里用 ucrt64 gcc 编 `peruntime.dll` + 4 个示例 exe，产物 `build\pehello.exe` / `peclock.exe` / `pecrash.exe` / `peregtest.exe`，并预置进镜像

### 3.2 `slyzup.html` 里 Track 03 的既定验收标准

- 能跑通真实的命令行小工具，而不只有 Hello World
- 导入缺失时给出**可定位**的错误信息（DLL!函数名）
- 程序崩溃时异常被捕获并打印模块与偏移，内核不受影响
- 边界：不是 Wine，不追 API 覆盖率；不支持 .NET / COM / 驱动级程序；遇到直接拒绝并说明原因

---

## 4. 待做的方向（按 slyzup.html 的清单，开工前用 Ask 和用户确认优先级）

1. **导入表按序解析 + 延迟绑定**，缺失时报告 `DLL!函数名`（`doing`）
2. **基址重定位 + TLS 回调链**（`doing`）
3. **kernel32 子集**：文件、进程、时间、内存、注册表（注册表映射到 `sysreg`）
4. **user32 子集**：窗口创建、消息泵、绘制桥接到本系统 GUI（`cmpd` / `SYS_FB_PRESENT` 已有能力）
5. **结构化异常（SEH）**：展开、分发、可读调用栈
6. **PE32 子集加载**（仅计算类程序，不做 WoW64）

建议顺序（待用户确认）：先把 1 + 2 收口（它们是"能不能跑真实工具"的门槛），再做 3，然后 4，5 和 6 放后面。

---

## 5. 构建与测试手册（照抄即可）

### 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File D:\Desktop\Ruanftrix\SaylterOS\build.ps1 *> build\build-sysv.log
```

- 全量约 10 分钟（改了 ABI 相关或工具链戳时）；增量通常 1–2 分钟。
- **不要 `make clean`**，不要删 `build\` 里的中间产物（增量靠它们）。
- 构建结束判定：日志出现 `OK saylter-installer.iso (... BIOS+UEFI bootable)`。
- 失败时看 `build\build-sysv.log` 里 `error:` / `FAILED`。

### 运行（无头）

```powershell
Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force
Remove-Item build\serial-run.log -ErrorAction SilentlyContinue
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -Headless -NoReboot
```

- 后台启动后等约 80 秒到 `SaylterOS login:`。
- 串口日志：`build\serial-run.log`。

### 注入按键

```powershell
$s='C:\Users\xmt20\AppData\Local\Temp\saylter-sendkeys.ps1'
pwsh -NoProfile -File $s -Text 'root'
pwsh -NoProfile -File $s -Text 'runexe C:\system\apps\peregtest.exe'
```

- 走 QEMU HMP `tcp:4470`；QEMU 没起来时会 `TcpClient` 拒绝连接。
- 支持 `\`、空格、`:` 等映射；大写字母自动走 shift。

### 收尾

```powershell
Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force
```

---

## 6. 提交纪律

- 每完成一个可验证的小目标：构建 + 跑通 → 立即 `git commit` + `git push origin main`（中文提交信息，写清根因与验证结果）。
- **不许提交**：`src/driver/audio_drv.c`（用户本地改动）、`.idea/`、`.trae-html-share-packages/`。
- 不执行破坏性 git 操作；不 force push。
- 提交前 `git status --porcelain` 核对一遍。

---

## 7. 项目硬规则（用户设定，别踩）

- 前端 / Electron / GUI **绝不用浏览器原生三大弹窗**，必须自绘。
- 禁止 CDN/API：jsdelivr、qweather、yunzhiapi；可用 openweathermap。
- Node.js 项目用 **pnpm**。
- 生产级：不许简化、不许 `// 简化：xxx` 这类占位注释、不许 demo 化。
- 写技术总结用这个模板：**"为了解决【约束 X】，我们采用【方案 Y】；当前实现可以完成【能力 A】，这个方案适合【当前项目规模】；它的边界是【限制 B】，后续想要【能力 C】，可以按【路线 Z】增量扩展，不用推翻现有代码。"**

---

## 8. 关键文件清单

| 文件 | 作用 |
|---|---|
| `src/kernel/pe.c` | PE 加载器主体（解析/映射/重定位/导入/TEB/运行） |
| `src/kernel/pe.h` | 加载器对外接口与地址布局 |
| `src/user/peruntime.c` | 用户态 libc / kernel32 shim（PE 侧 MS ABI） |
| `src/kernel/shell.c` | `runexe` 命令、命令表、帮助文本 |
| `samples/pe/*.c` | 4 个 PE 回归样本 |
| `build.ps1` | 工具链、shim 与样本编译、镜像预置 |
| `slyzup.html` | Track 01–04 的验收标准与边界（对外文档） |
| `src/kernel/process.c` | ring3 进程、服务 RPC（`process_service_rpc`） |
| `src/include/saylter_syscall.h` | 系统调用号与错误码 |

---

## 9. 一句话交接

先跑 `runexe` 把 Phase 1 的四个样本验一遍、拿到基线日志；然后和用户用 Ask 定优先级（导入报告 / 重定位+TLS / kernel32 子集 / user32 子集 / SEH / PE32），一次推进一块，每块都要有串口证据再提交。恐龙还在旁边打呼噜，别吵醒它。

---

## 10. 2026-12-12 本轮进展（commit `9af0994`，已 push）

### 10.1 基线是"坏的"，而且坏得很整齐

四个样本（`runexe` 内嵌 demo、`C:\system\apps\hello.exe`、`clock.exe`、`regtest.exe`、`crash.exe`）
**全部倒在同一行**：

```
[PE] runtime exports: 131
[PE] unresolved import KERNEL32.dll!TlsGetValue
[PE] import binding failed
runexe: loading exe failed
```

主机侧 `objdump -p build\pehello.exe` 数出来：hello.exe 导入 44 个符号（KERNEL32 + 9 个
api-ms-win-crt-*），shim 能提供其中 43 个，只缺 `TlsGetValue`。
所以这不是"映射坏了/TEB 坏了"，是导入表第一个缺口就把整个加载按死——旧实现遇到第一个
缺失直接 `return 0`，既不告诉你后面还缺什么，也一行代码都跑不起来。

### 10.2 做了什么（按用户选的方案 A）

| 改动 | 文件 | 说明 |
|---|---|---|
| TLS 四件套 | `src/user/peruntime.c` | `TlsAlloc` / `TlsFree` / `TlsGetValue` / `TlsSetValue`，槽位表在 TEB+0x58 |
| TEB 契约 | `src/include/saylter_syscall.h` | `SAYLTER_PE_TLS_SLOTS = 64`，加载器与 shim 共用同一个常量 |
| TEB 初始化 | `src/kernel/pe.c` | `USER_TLS_BASE`（`USER_BASE + 14MB + 4KB`）清零后挂到 TEB+0x58；TEB+0x68 = LastErrorValue |
| LastError | `src/user/peruntime.c` | `GetLastError` / `SetLastError` 改走 `gs:0x68`，与 Win64 TEB 布局一致 |
| 导入全量报告 | `src/kernel/pe.c` | 遍历整张表，逐条打印 `[PE] missing import DLL!函数`（上限 24 条），末尾统一输出 `symbols / dlls / resolved / missing` |
| 串口双写修复 | `src/kernel/process.c` | `tty_putchar` 已经镜像到 COM1，`SYS_WRITE` 再直写一遍导致程序输出"双打"；现在只在 `serial off` 时才直写，并改成一次调用一次批量回写 |

`pe_runtime_init` 现在报 135 个导出（131 + 4 个 TLS 函数）。

### 10.3 验证证据（QEMU 无头 + 串口）

```
[PE] imports: 43 symbols / 10 dlls, resolved 43, missing 0   ← hello / clock
[PE] imports: 46 symbols / 10 dlls, resolved 46, missing 0   ← regtest
[PE] imports: 41 symbols /  9 dlls, resolved 41, missing 0   ← crash
hello.exe exited with 0 / clock.exe exited with 0 / regtest.exe exited with 0
[PROC] user fault: vec=14 rip=0x0000267C cr2=0x00000010 err=0x00000007 pid=2
runexe: crash.exe crashed (see crash dialog / serial log)    ← 内核存活，回到 shell
```

### 10.4 本节留下的边界（下一轮要处理的）

- TLS 只覆盖**动态**槽位（`TlsAlloc` 系列）。`.exe` 自带的 TLS 目录
  （`IMAGE_DIRECTORY_ENTRY_TLS` 的静态模板 + `AddressOfIndex` + 回调链）还没解析，
  所以带 `__declspec(thread)` 全局变量的程序会读到 0。
- 导入缺失时仍然是"报告完就拒绝加载"，还没有绑定到统一失败桩（会谈 Track 03 第 1 项
  的"延迟绑定/失败桩"部分）。
- 序号导入（ordinal）只报告不支持，不做解析。

---

## 11. Track 03 第二步：PE 图形应用（user32 子集 + 桌面托管）

用户要求："写一个 C 程序，打开后创建一个窗口，有一些测试内容，我们的系统 GUI 模式可以运行"。
选型（用户拍板）：**GDI 原语直通内核 UI** + **异步托管 + 完整键鼠交互**。

### 11.1 结构

```
window.exe (ucrt64 gcc, -lgdi32 -luser32)
   │  RegisterClassExA / CreateWindowExA / GetMessage / DispatchMessage
   │  BeginPaint / FillRect / TextOutA / Rectangle / MoveToEx / LineTo
   ▼
peruntime.dll（MS x64 ABI）：把上面每个调用翻译成一条 int 0x80
   │  SYS_GUI_WIN_OPEN / SYS_GUI_DRAW / SYS_GUI_EVENT / SYS_GUI_STATE / SYS_GUI_WIN_CLOSE
   ▼
src/kernel/gui_pe.c：桌面侧宿主
   │  借用 WIN_EXTERNAL（GuiExternalHost）承载窗口
   │  render 回调里跑一个时间片 → 应用处理 WM_PAINT 并即时画进内容区
   ▼
gui_dwm.c 的 gui_ext_fill_rect / gui_ext_draw_text / gui_ext_draw_frame / gui_ext_draw_line（裁剪到内容区）
```

关键点：

- **异步托管**：`cmd_runexe` 先用 `pe_imports_dll("USER32.dll")` 判断是控制台还是图形程序；
  图形程序交给 `gui_pe_launch()`，命令立即返回，桌面每帧推进一个时间片。
  控制台程序保持原来的同步 `pe_run_path()`。
- **不卡桌面**：peruntime 的 `GetMessage` 队列空时调 `SYS_YIELD`，切片立刻回内核；
  不会像轮询那样把一帧拖成 55ms 的 timer tick。实测帧率正常、输入无延迟。
- **按需重绘**：`gui_pe_frame()` 只在"有新事件 / 距上次重画 30 帧"时标脏内容区，
  静态界面不再每帧重画（QEMU 软件渲染下这是明显开销）。
- **生命周期**：窗口 X → `win_close` → `GuiExternalHost.close` → 投递 WM_CLOSE →
  应用 `DestroyWindow` + `PostQuitMessage` → 进程 `SYS_EXIT` → 宿主回收并清窗口；
  应用耍赖不退时 5s 后强杀（`GUI_PE_CLOSE_WAIT`）。
- `samples/pe/window.c`：真 Win32 程序（消息循环 + GDI + 点击计数 + 键盘缓冲 + Esc 退出），
  构建产物 `build\pewindow.exe` 预置为 `C:\system\apps\window.exe`。

### 11.2 顺手揪出的两个真 bug

| 现象 | 根因（有证据） | 修复 |
|---|---|---|
| **一进桌面整机复位**（登录成功 → `login_done` → `[PM] VBE 4F00` 重启循环） | `src/kernel/task.c` 的 `task_switch` 内联汇编仍按 **MS x64** 取参：`movq %rsp,(%rcx)` / `movq %rdx,%rsp`。内核已切 SysV（rdi/rsi），第一次 `task_yield()` 就把栈指针写到随机寄存器上 → 三重故障复位 | 改成 `%rdi` / `%rsi`，并在注释里写死 ABI 约定 |
| **GUI 里按 Esc 毫无反应** | `keyboard.c` 的 `normal_map[0x01] = 0`，Esc 被当成"无字符"丢弃；而 GUI 里 `key == 27` 的处理（关 SLYZ 窗口、取消对话框、PE 应用退出）一直是死代码 | `normal_map/shift_map` 的 0x01 改成 27 |

定位方法（可复用）：在 `gui_desktop_run` 主循环各阶段插 `kserial_puts` 打点，
跑一次就知道死在 `task_yield()`，而不是靠猜。

### 11.3 验证证据（QEMU 无头 + HMP 注入 + screendump）

```
[GUI-PE] hosted window.exe pid=3 entry=0x00001490
[GUI-PE] window "SaylterOS PE window demo" 620x440
[GUI-PE] paint 1 content=620x440
[GUI-PE] paint 21600 content=1564x762      ← 最大化后内容区跟着变，WM_SIZE 生效
```

截图确认：

- 窗口标题、内容区文字、矩形边框、分隔线全部由 GDI 指令画出；
- 键入 `abc` → `Keyboard buffer: abc`，`last virtual key = 0x43`（'c'）；
- 点击内容区 → `click (310,225), total 1`、`clicks = 1`（`WM_LBUTTONDOWN` 坐标是内容区局部坐标）；
- 点最大化按钮 → 内容区重排（`WM_SIZE`），文字与边框跟上新尺寸。

### 11.4 本节边界

- 同一时刻只托管一个 PE 窗口（桌面只有一个 `WIN_EXTERNAL`）。
- 只有 GDI 原语（填充/边框/直线/文本），没有位图、画刷图案、圆角、字体选择。
- 没有 `WinMain`（样本用 `main`）；`MessageBoxA/W` 是自绘覆盖层 + 阻塞等待，不是模态窗口类。
- 鼠标按下/抬起依赖 PS/2 单字节输出缓冲，HMP 连续注入时偶发丢包；
  人工操作没问题，自动化测试尽量用键盘。
- `WM_PAINT` 语义是"重画整块内容区"，没有真正的 invalid region。

### 11.5 GUI 自动化测试手册（这次总结出来的）

```powershell
# 1. 必须不带 -NoReboot，否则 guest reboot 时 QEMU 直接退出、镜像改动也丢了
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -Headless

# 2. TTY 登录 → 切 GUI → 重启（同一 QEMU 进程内，snapshot 的改动还在）
pwsh -File $env:TEMP\saylter-sendkeys.ps1 -Text 'root'
pwsh -File $env:TEMP\saylter-sendkeys.ps1 -Text 'bootmode gui'
pwsh -File $env:TEMP\saylter-sendkeys.ps1 -Text 'reboot'

# 3. 图形登录页：回车（root 无密码）
pwsh -File $env:TEMP\saylter-hmp.ps1 -Cmd 'sendkey ret'

# 4. 桌面无焦点时按 t 直接开终端（gui.c 的键盘快捷键），再敲命令
pwsh -File $env:TEMP\saylter-hmp.ps1 -Cmd 'sendkey t'
pwsh -File $env:TEMP\saylter-sendkeys.ps1 -Text 'runexe C:\system\apps\window.exe'

# 5. 截图（PPM → PNG 才能被看图工具打开）
pwsh -File $env:TEMP\saylter-hmp.ps1 -Cmd 'screendump d:/.../build/shot.ppm'
pwsh -File $env:TEMP\saylter-ppm2png.ps1 -In ...shot.ppm -Out ...shot.png
```

注意事项：

- HMP 每条命令前先发一个空行、命令后停 400ms 再断开，否则首条命令可能被握手套接吞掉。
- 图形登录页的按键**是**有效的；之前"按键没反应"是整机在登录成功后立刻复位（见 11.2）。
- 鼠标移动用相对增量，一次别给太大（>100 会丢包），分段移动并在每段之间 sleep。

---

## 12. Track 03 第三步：常用对话框与光标

用户选择："常用对话框与光标"。

### 12.1 新增能力

| 能力 | 实现位置 | 说明 |
|---|---|---|
| 文件打开/保存对话框 | `peruntime.c` `pr_file_dialog` | 自绘：标题、当前路径、目录列表（`SYS_READDIR` 读真实目录）、`[ ENTER ]` 按钮；键盘上下选择、回车进入目录/确认、退格回上级、Esc 取消；保存模式可输入文件名；回填 `lpstrFile` 与 `nFileOffset/nFileExtension` |
| 右键弹出菜单 | `peruntime.c` `TrackPopupMenu` | `CreatePopupMenu` / `AppendMenuA/W` / `DestroyMenu`；菜单在内容区自绘，支持分隔线、灰化项、方向键 + 回车、鼠标 hover 与点击，`TPM_RETURNCMD` 返回命令 ID |
| 消息框按钮 | `peruntime.c` `MessageBoxA/W` | 按 `MB_*` 低 4 位生成 OK/OKCANCEL/YESNO，返回 `IDOK/IDCANCEL/IDYES/IDNO`；Enter 默认、Esc 取消、可点按钮 |
| 光标形状 | `gui_core.c` + `SYS_GUI_CURSOR` | 5 种形状（箭头/I 形/手形/等待/十字），`LoadCursorA` 解析 `IDC_*`，`SetCursor` 走系统调用；桌面负责像素与热区，应用退出或指针移出窗口时自动恢复箭头 |
| 鼠标移动/右键转发 | `gui.c` + `GuiExternalHost.move/rclick` | 逐帧把指针位置与右键交给应用，应用据此做 hover 与 `SetCursor` |

### 12.2 这一轮踩到/修掉的坑

1. **大栈帧未提供 `___chkstk_ms`**：peruntime 新增的文件对话框有 ~4KB 栈帧，
   gcc 会插入栈探测调用，而 shim 是 `-nostdlib` 构建 → 链接失败。补了一段
   x64 栈探测汇编（逐页触碰保护页）。
2. **模态界面被窗口底色盖掉**：应用进入模态对话框后不再处理 `WM_PAINT`，
   而桌面重绘会把内容区填成窗口底色，表现为"对话框闪一下消失"。
   修法：消息框、菜单、文件对话框三个模态循环都必须响应 `SAYLTER_GUI_EV_PAINT`
   整块重绘。
3. **切光标形状时光标消失**：`gui_cursor_set_shape` 只擦不画，
   而主循环只在有脏矩形或位移时才重画光标。改成擦除后立刻用新形状画回原位。
4. **符号上限撞墙**：shim 导出从 131 涨到 190+，`PE_SYM_MAX=192` 已经顶到上限，
   提到 512。导入统计行顺带打印导入目录 rva/size，方便下次定位映射问题。

### 12.3 验证证据（截图 + 串口）

```
[PE] import dir 诊断并入统计行：
[PE] imports: 74 symbols / 12 dlls, resolved 74, missing 0
[GUI-PE] hosted window.exe pid=3 / window "SaylterOS PE window demo" 640x460
```

截图确认：

- 按 `O` → 自绘文件对话框："Open a file / C:\Programs / VizCormin\ / hello.slys / [ ENTER ]"
- 方向键选中 `hello.slys` → 回车 → 主窗口状态行 `dialog returned 1`、`picked: C:\Programs\hello.slys`
- 右键 → 菜单（Open file… / About this window / Exit）；键盘选择 About → 消息框（OK / CANCEL）
- Esc → 状态行 `MessageBox returned 2`（IDCANCEL）

### 12.4 边界与已知问题

- 光标形状通过 `WM_MOUSEMOVE → SetCursor → SYS_GUI_CURSOR` 链路与按钮 hover 高亮
  间接验证；HMP 注入的相对位移在 PS/2 单字节缓冲下会丢包，
  自动截图抓不到稳定光标位置，人工操作不受影响。
- 文件对话框只支持单层路径浏览、无过滤/排序下拉、无新建文件夹。
- 菜单不支持子菜单、图标、勾选态渲染（`MF_CHECKED` 只记录不画）。
- `GetOpenFileNameW` 复用 ANSI 实现（宽字符只取低字节），非 ASCII 路径会失真。

---

## 13. Track 03 第四步：真正独立的 ring3 GUI 应用（计算器）

> 2026-12-13。动机是用户原话：**"寻址隔离做了一半，也没有独立进程，意味着可能互相带崩，我自己用都要骂人。"**
> 这一节解决的是架构债，不是调试工具。

### 13.1 结论（按约定模板）

**为了解决**"GUI 应用全在内核 VM 里跑、共享内核地址空间，一个应用出错会拖死整个桌面"这个硬件/业务约束，
**我们采用**"独立 ring3 进程 + 每窗口离屏表面（DX 式）+ 文字由内核字体代画（GDI 式）"的混合渲染方案；
**当前实现可以完成**：一个真实计算器应用的完整生命周期 —— 开窗、自绘像素、系统矢量字体、键盘/鼠标/hover、窗口最大化后弹性重排、Esc 或关闭按钮退出、进程与表面内存全部回收；
**这个方案适合**当前"单桌面、单窗口宿主、应用数量个位数"的项目规模；
**它的边界是**：同一时刻只托管一个原生窗口（`GUI_PE_MAX = 1`）、只支持纯色矩形自绘（没有位图/贴图/圆角抗锯齿）、文字字号受 16px 单元格网格限制、任务管理器仍按 `Task` 而不是 `Process` 展示；
**后续想要**"多窗口并存、图像与动画、任务管理器按进程统计内存"，
**可以按**"先扩 `GUI_PE_MAX` 与每窗口独立宿主 → 再把 `SlyzUI` 运行时下沉到 ring3 进程 → 最后给任务管理器接 `Process` 统计与内存标签"的路线增量扩展，不用推翻现有代码。

### 13.2 新增 ABI（`src/include/saylter_syscall.h`）

| 调用 | 参数 | 语义 |
|---|---|---|
| `SYS_WIN_SURFACE` (39) | `rdi = struct SaylterSurface *` | 申请/复用窗口内容区的离屏表面，返回虚拟地址、宽高、pitch |
| `SYS_WIN_COMMIT` (40) | `rdi=x, rsi=y, rdx=w, r10=h` | 提交脏区，桌面下一帧合成 |
| `SYS_TEXT_DRAW` (41) | `rdi = struct SaylterTextDraw *` | 系统字体渲染字符串，支持对齐、字号、超宽自动省略 |

内核侧实现分别在 `gui_pe.c`（`gui_pe_sys_surface` / `gui_pe_sys_commit` / `gui_pe_sys_text`）与 `slyertype.c`（`slyertype_draw_cell_argb`：把字形覆盖率掩码 alpha 混合进任意 ARGB 缓冲）。

### 13.3 内存与回收契约

- 表面 = 帧池连续物理页（`vm_alloc_phys_bytes`），逐页映射到 `USER_SURF_BASE`（768MB 处），与帧缓冲窗口（512MB）、堆（32–256MB）互不重叠。
- 表面字节计入 `Process.used_bytes`，因此进程配额与后续任务管理器能看到。
- **回收顺序不可颠倒**：先 `pe_surface_release`（`vm_unmap_user_page` + `vm_free_phys_bytes`），再 `process_destroy`；否则 `vm_free_user_space` 会把表面页当普通用户页重复释放。

### 13.4 验证证据（QEMU 无头 + HMP + screendump）

```
[GUI-PE] hosted calc.exe pid=3 entry=0x00000000
[GUI-PE] window "Calculator" 420x560
[GUI-PE] surface 420x560 pages=230      ← 942KB 离屏表面
[GUI-PE] surface 1564x762 pages=1164    ← 最大化后按新内容区重建（4.7MB）
[GUI-PE] app exited pid=3 paints=300    ← Esc 关闭，进程退出、无 leak guard
```

截图逐项确认：7+8=15；最大化后 4×5 按钮铺满 1564×762 且字号跟随；标题完整显示 `Calculator`；数字与桌面标题栏同一套矢量字形。

### 13.5 本轮修掉的真 bug

| 现象 | 根因 | 修复 |
|---|---|---|
| 点 Esc 关窗 → 内核 #GP 蓝屏（STOP 0x0000000D） | `gui_pe_sys_close`（应用 syscall 上下文）→ `gui_external_close` → `pe_host_close` → `pe_run_slice`，在 syscall 里嵌套 `process_run_batch_resume` 破坏调度栈 | `pe_host_close` 只入队 CLOSE 事件，时间片统一由 `gui_pe_frame` 推进 |
| 构建报 `RAW LOG OVERLAP: loadEnd=0x381200 > LBA7168` | 内核涨到 2.6MB，越过调试预留区起点 | `RAW_LOG_LBA` 7168→7200、`DBG_RAW_LBA` 7296→7328、`CRAZY_LBA` 7424→7456（上限 736），三处同步 |

### 13.6 已知边界（下一轮）

- 单窗口宿主：`GUI_PE_MAX = 1`，第二个图形应用会被拒绝。
- 没有位图/贴图/圆角/阴影，只有纯色矩形；图像要等表面模式支持 `SYS_IMG_*` 或应用自带解码。
- 文字依赖内核字体：字号是 16px 单元格的整数倍才能对齐，任意字号需要 SlyterType 支持按像素高度渲染。
- 缩放窗口会重建表面（`pe_surface_alloc` 尺寸变化即 release + alloc），中间有一帧黑底。
- 任务管理器的 MEMORY 列仍读 `Task.used`（内核任务恒 0），看不到 `Process.used_bytes`。



