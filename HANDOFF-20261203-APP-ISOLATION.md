# SaylterOS 交接文档（2026-12-03）· 应用内存隔离与异步

> 这份文档是给下一个上下文窗口的完整交接。  
> 任务不是小修小补，而是把 SaylterOS 从“内核态协作式任务”推进到“每应用独立地址空间 + 异步 I/O”的完整进程模型。

---

## 0. 任务与已确认范围

用户目标：

> 开始做系统的应用内存隔离、异步，不互相带崩、操作时卡住一会儿，必须完整，先交接上下文。

用户已明确选择的范围（2026-12-03）：

| 维度 | 选择 |
|---|---|
| 隔离级别 | **完整硬件隔离**：ring 3 + 每进程页表 + 系统调用门 |
| 应用范围 | **全部应用**：Slyz / Slyz3 桌面应用、内置原生 GUI 应用、`.slys` 驱动、TTY 程序 |
| 异步范围 | **全部阻塞操作**：文件、网络、音频、应用启动、长计算 |
| 崩溃行为 | **弹窗选择**：重启应用 / 关闭窗口 |

验收标准（必须逐条满足）：

1. 单个应用野指针、越界写、非法指令、死循环，不导致内核蓝屏，也不影响其他应用和桌面。
2. 应用崩溃后弹出对话框，可选择“重启应用”或“关闭窗口”。
3. 应用执行 SlyzFS 读写、网络、音频等阻塞操作时，桌面输入、窗口重绘、其他应用继续响应。
4. 应用之间不能通过内存互相读写；应用不能直接读写内核内存。
5. 现有 `.slyz` / `.slyz3` / 内置应用 / TTY / `.slys` 驱动的功能回归通过。
6. QEMU 回归：IDE、AHCI、USB、SMP（3 vCPU）至少各跑一遍。

“完整”的定义：不是只加配额或只做协作式让出，而是具备 ring 3、每进程地址空间、系统调用边界、进程级缺页处理和异步 I/O 的完整链路。

---

## 0.1 实施进展（2026-12-03 本轮）

Phase 0 + Phase 1 的核心边界已经落地并在 QEMU 串口实测通过：

| 项 | 状态 |
|---|---|
| 每进程独立 PML4 | 完成：`vm_clone_kernel_pml4()`，PML4[0] 共享内核映射 |
| 用户地址窗口 | 完成：`0x0000400000000000` 起 1GB（PML4[128]），互不重叠 |
| 用户页映射/回收 | 完成：`vm_map_page` / `vm_user_page_present` / `vm_user_phys` / `vm_free_user_space` |
| 进程生命周期 | 完成：`process.h/.c`，创建/加载镜像/运行/销毁/配额 |
| ring 3 | 完成：GDT 用户段 + TSS + `int 0x80` 门（DPL=3） |
| 系统调用 | 完成：exit / write / getpid / yield / putchar，用户指针按页校验 |
| 用户态异常 | 完成：32 个异常桩统一进 C；用户态 #PF/#GP/#UD 只杀进程并记录 RIP/CR2 |
| 内核异常 | 保持 BSOD，不降级 |
| 崩溃策略 | 完成：GUI 模态框 Enter/Y=重启、Esc/N=关闭；连续崩溃上限 3 |
| 自测 | `procselftest`：两进程同 VA 数据隔离 OK，帧数 25592→25592 无泄漏 |
| ring3 演示 | `usertest`：打印成功；野指针 cr2=0xDEADBEEF err=0x7，进程被杀、内核继续 |

新增/修改文件：

- `src/kernel/process.h`、`src/kernel/process.c`
- `src/kernel/usermode.asm`（`process_enter` / `process_abort_to_kernel` / `int 0x80` / 异常桩）
- `src/user/userdemo.asm`（构建期内嵌为 `userdemo_blob`）
- `src/kernel/vm.h`、`src/kernel/vm.c`（帧分配、进程页表、用户空间回收）
- `src/kernel/gui.c`（崩溃弹窗 kind=4）
- `src/kernel/shell.c`（`proc` / `procselftest` / `usertest`，`process_init`）
- `build.ps1`（usermode.asm、process.c、userdemo 内嵌）

已知问题（与进程子系统无关）：`-cpu qemu64 -smp 3` 时第三颗 AP 在启动阶段进入 #UD 复位循环；
`-cpu max -smp 3` 可正常启动（ap2 timeout，2 CPUs online）；`-smp 1/2` 均正常。
该问题发生在 `process_init` 之前，属于既有 AP 启动路径。

### Phase 2（本轮追加）：抢占式多进程

- 定时器（IRQ0，~18.2Hz）替换为内核自己的 `isr_sched_timer`，只在 CPL=3 抢占；
  内核态不抢占。
- 时间片 3 tick（约 165ms）；`SYS_YIELD` 立即让出；`SYS_EXIT` 只结束当前进程。
- 上下文切换保存/恢复全部 15 个通用寄存器 + RIP/CS/RFLAGS/RSP/SS，
  在目标进程内核栈顶部重建完整帧；只重建 iret 帧会丢失 r12/rcx 等寄存器。
- 用户态崩溃不再终止整批进程：`sched_after_current_stopped()` 选择下一个就绪进程，
  没有就绪进程才退回内核。
- 新增 `process_run_batch()` 与 `schedtest` 命令。

实测（单核，`-cpu max`）：

```
schedtest: returned -4, ticks=151 switches=11
  spin: state=3 exit=-4 ticks=136
  talk: state=3 exit=0  ticks=14
  boom: state=4 exit=-1 ticks=0
schedtest: PASS
```

结论：死循环进程（spin）持续占用 CPU 时，打印进程（talk）仍能完成并正常退出；
崩溃进程（boom）只杀死自己。QEMU `-cpu qemu64 -smp 3` 的 AP2 #UD 复位问题依旧存在，
`-cpu max` 可启动（ap2 timeout，2 CPUs online）。

### 0.2 夜间自检（2026-12-03 追加）

按用户清单逐项完成并实测（`-machine pc -cpu max -smp 4 -m 256`）：

| 项 | 结果 |
|---|---|
| 蓝屏只在内核 | 保持：`bsod()` 只在 ring0 被调用；用户态 #PF/#GP/#UD 走 `process_user_fault()` 杀进程。`usertest` 野指针后内核继续，无 BSOD。 |
| 4 核正常 | 4 CPUs reported / 4 online；`smp` 显示 cpu0..3 各 `work=8`，并行池真实分担渲染分片。 |
| 分页文件正常 | `etc\pagefile.os` 每次启动重建、16MB、保护位=1；`pfa` 通过：`swap-out=6144 swap-in=4096 resident=2048`。 |
| SSE4.2 / SSE3 / 标量降级 | 新增 `cpu.c`：CPUID 检测 SSE/SSE2/SSE3/SSSE3/SSE4.1/SSE4.2/AVX，开 CR0/CR4 的 OSFXSR/OSXMMEXCPT；每进程 512B FXSAVE 区域，切换时 `fxsave/fxrstor`；`SYS_CPU_FEATURES` 暴露位掩码给用户程序做实现选择。内核自身仍 `-mno-sse`，没有 SSE 的机器走纯标量。实测 `SSE level=SSE4.2 features=0x7F`。 |
| 抢占式调度 | `schedtest` PASS：spin 持续死循环时 talk 正常 exit(0)，boom 崩溃只杀自己。 |

**SMP 根因与修复（重要）**

- QEMU TCG 下“定向 SIPI 到 APIC ID 2/4”会让 ICR delivery-status 长期不清，
  这些 AP 永远不启动（AP1/AP3 正常，表现为隔一个成功一个）。
- 修复：改为 **广播 INIT + 广播 SIPI（all excluding self）**；
  trampoline 增加自旋锁串行化 16→64 位切换；64 位阶段按本核 LAPIC ID
  从 `g_ap_stacks` 选择独立栈。
- AP 的 LINT0 改为 masked：8259 的 IRQ0 只由 BSP 接收，
  否则 AP 会抢走定时器 tick（tick 进不了 `sched_timer`，用户死循环不被抢占）。
- 局限：用户进程目前仍只在 BSP 上运行；4 核参与并行渲染/工作池。
  真正的每核用户进程队列 + TLB shootdown 留到后续。

**新增 Phase（计划里没有的）**

- Phase 7：SMP 广播启动、每核栈、AP LINT0 屏蔽、每核工作量统计（已完成）。
- Phase 8：pagefile 生命周期与预分配（已完成）。
- Phase 9：CPU 特性检测 / SSE 分级 / FXSAVE 上下文（已完成，用户态实现分派待 Phase 3/4 使用）。
- Phase 10：每核用户调度队列与跨核 TLB shootdown（未开始）。

### 已确认的架构决策（2026-12-03）

- `.slys`：借鉴 Windows 驱动模型，但分阶段：关键/启动路径驱动留在内核（类 WDM/KMDF），
  非关键驱动迁移到用户态（类 UMDF）。当前 `.slys` 先列为“可信内核模块”，
  应用层照常隔离；后续再定义用户态驱动 ABI。
- GUI：合成器、桌面 shell、登录页都必须是独立的 ring 3 进程（类似 dwm/explorer/winlogon），
  内核只保留帧缓冲映射、输入事件注入、共享内存/句柄等最小系统调用。
  这是 Phase 3 的主要工作，需要先定义 display server 协议（surface + damage + input）。

尚未开始：Phase 3 应用/桌面/登录迁移、Phase 4 异步 I/O、Phase 5 全应用崩溃策略、Phase 6 全量回归。

## 0.3 EXE 兼容 Phase 1（2026-12-04 完成）

目标：让 Windows 上正常编译的简易 C/C++ 程序（依赖 libc/kernel32）
在 ring 3 直接运行。已实现并在 QEMU 串口实测通过。

| 项 | 状态 |
|---|---|
| PE64 加载器 | 完成：`src/kernel/pe.c/.h`，解析 MZ/PE、PE32+、映射 section、应用 `.reloc`（DIR64/HIGHLOW）、绑定导入表 |
| 用户态运行时 shim | 完成：`src/user/peruntime.c` 编译成 PE DLL（ImageBase `0x400001000000`），导出 112 个符号 |
| 支持的 API | printf 系（走 `__stdio_common_vfprintf`/`vsprintf`）、puts、malloc/free/realloc/calloc、strlen/mem*/str*、exit/_exit/abort、CRT 启动（`_initterm`、`_set_app_type`、`__p___argc/argv/environ`）、Sleep/GetTickCount64/GetLastError/WriteFile/GetStdHandle/VirtualProtect/VirtualQuery/HeapAlloc 等 |
| TEB/PEB | 完成：每进程最小 TEB/PEB/RTL_USER_PROCESS_PARAMETERS（含 CommandLine/ImagePathName/空环境块）；调度器切换时写 `IA32_GS_BASE` |
| 用户堆 | 完成：新增 `SYS_SBRK`（32MB..256MB），`SYS_UPTIME_MS`（IRQ0 累加单调毫秒） |
| 命令 | `runexe [path]`：不带参数运行内嵌示例；带路径从 SlyzFS 读取 |
| 示例 | `samples/pe/hello.c`、`clock.c`、`crash.c`；构建期自动编译并预置到 `C:\system\apps\` |

实测（`-cpu qemu64 -smp 2`，串口）：

```
root@os:~# runexe
[PE] runtime exports: 112
[PE] entering hello.exe entry=0x00001480
SaylterOS PE64 compatibility runtime
hello from a Windows-compiled PE, tick=55385 ms
  malloc/strcpy work @ 0x400002000050
  int=1234 hex=0000beef str=ok
  ...
runexe: hello.exe exited with 0

root@os:~# runexe c:\system\apps\clock.exe
[22:14:39] uptime=79200 ms
...（每 500ms 一次，共 10 次）
runexe: c:\system\apps\clock.exe exited with 0
```

已知限制（Phase 1 范围）：

- 浮点格式化（`%f/%g`）未实现，输出 `<float>` 占位；
- `free()` 采用 bump 分配器不回收（总分配量受 4MB 进程配额限制）；
- 只支持 PE32+ x86-64；ordinal 导入、TLS 回调、SEH/unwind 不处理；
- 控制台程序输出到 TTY/串口；GUI 窗口需要后续的 surface 协议（Phase 3）。

## 0.4 构建系统迁移到 ELF 交叉工具链（2026-12-04 完成）

工具链在 `Ruanftrix-Dev.vhdx`（挂载为 `E:`）：

- `E:\dev\x86_64-elf-tools-windows` → `x86_64-elf-gcc 15.2`
- `E:\dev\i686-elf-tools-windows` → `i686-elf-gcc 15.2`

迁移范围（目标侧全部改用真 ELF 工具链）：

| 组件 | 之前 | 现在 |
|---|---|---|
| 内核 | ucrt64 g++ + `-Wl,--image-base=0`（PE 伪装 ELF） | `x86_64-elf-gcc` + `-T linker.ld`，真 ELF64 |
| ACPICA / 驱动 audio.slys / vizcormin.slys | ucrt64 gcc | x86_64-elf-gcc |
| 主机工具（mkfs2/mkslys/slyzc/slyz3c/mkasset/mkslyzd/mkinstmark） | ucrt64 gcc | 保持 ucrt64（需在 Windows 直接运行） |
| UEFI BOOTX64.EFI | ucrt64 gcc | 保持 ucrt64（UEFI 需要 PE32+） |
| PE 运行时 shim / 示例 exe | ucrt64 gcc | 保持 ucrt64（本来就是 Windows PE） |

关键点：

- **必须加 `-mabi=ms`**：内核的 NASM 胶水（entry64/usermode/ap_tramp）与
  `.slys` 模块按 Microsoft x64 ABI 互相调用；ELF 默认 SysV ABI 会导致
  参数寄存器错位、文件系统模块挂载失败并最终内核异常。`-mabi=ms` 后
  行为与旧构建一致。
- 新增 `src/include/freestanding/{string.h,stdlib.h}`，只加入目标代码
  的 include 路径，给无 libc 的 ELF 工具链提供声明；主机工具不受影响。
- 含 `float/double` 的内核文件（js_*、svg_dec、mp3、faultlab）单独用
  `-msse2 -mfpmath=sse -fno-tree-vectorize` 编译，其余保持 `-mno-sse`。
- `build.ps1` 增加 `.toolchain` 戳：工具链/ABI 变化时强制全量重编，
  并清掉 `build\acpica`、`build\driver`、`build\vizcormin`。
- 附带收益：musl 静态应用（`hello.slys`）现在能正常构建并通过
  `app hello.slys` 运行。

实测：内核启动、SlyzFS 挂载、`procselftest PASS`、`schedtest PASS`、
`usertest`（用户态野指针只杀进程）、`runexe`（PE hello）、
`app hello.slys`（musl）均通过。

## 0.5 Phase 10：每核用户调度 + TLB shootdown（2026-12-04 完成核心部分）

| 项 | 实现 |
|---|---|
| 每核调度状态 | `g_cpu_sched[SMP_MAX_CPUS]`：current / list / deadline / queue_mode 全部按 CPU 独立 |
| 跨核切换协议 | 删除全局 `sched_switch_frame`；`syscall_dispatch` / `exception_dispatch` / `sched_timer` 改为返回目标内核栈帧指针，汇编用 RAX 判断是否换栈 |
| AP ring3 基础设施 | 每核 GDT + `g_tss[cpu]`；AP 在空闲循环里 `process_ap_poll()` 完成 `lgdt/ltr/lidt` 后进入用户态；TSS.RSP0 按当前 CPU 设置 |
| 共享用户队列 | `process_run_batch_smp()` 发布批次；BSP + 所有 AP 通过原子 `g_batch_next` 领进程，跑到退出/崩溃/预算耗尽 |
| AP 抢占 | BSP 的 IRQ0 广播 0xF3 IPI；AP 的 `sched_timer_ipi()` 做时间片与预算检查并 EOI LAPIC |
| TLB shootdown | 0xF1 IPI：目标核重载 CR3 并回 ACK；`process_destroy()` 释放地址空间前广播 |
| 关键修复 | pm.asm 的 0xF0 IPI 处理原来不写 LAPIC EOI，导致 AP 只响应第一次唤醒；现写 `0xFEE000B0` |

实测（`-cpu qemu64 -smp 2`，串口）：

```
root@os:~# smpusertest
smpusertest: 2 CPU online, 4 processes, budget 140 ticks
smpusertest: done=4 ticks=145 switches=0 cpus_used=2
  cpu0 ran 2 process(es)
  cpu1 ran 2 process(es)
  talk1: state=3 exit=0
  talk2: state=3 exit=0
  spin : state=3 exit=-4
  boom : state=4 exit=-1
smpusertest: PASS
```

回归：`procselftest PASS`、`schedtest PASS`、`runexe`（PE hello）正常。

4 核复测（`-cpu qemu64 -smp 4`）：4 CPUs online，并行池 units0..3 各 8；
`smpusertest` 显示 `cpus_used=4`，cpu0..3 各运行 1 个进程，PASS。
`runexe` 在 4 核下同样正常。早先记录的 qemu64 AP2 复位未再出现。

当前边界：

- 共享队列模式目前由 `smpusertest` 使用；普通 shell 命令仍走 BSP 的轮转调度（`process_run_batch`）。
- PIT 仍只接在 BSP；AP 的 tick 来自 BSP 广播的 0xF3 IPI。
- AP 执行用户批次期间不参与并行渲染池（会等批次结束）。
- 4 核 qemu64 的 AP2 复位是既有问题；4 核验证需 `-cpu max`。

## 0.6 EXE 注册表重定向（2026-12-04 完成）

Windows 程序写注册表时，受支持的设置被重定向到配置文件，不支持的返回错误：

| 来源 | 去处 |
|---|---|
| `HKCU\Software\SaylterOS` 下的值 | `etc\system.cfg`（`sys.<键>`） |
| 主题 / 壁纸 / 语言 / 时区等系统项 | `system.cfg`，同时同步到内存里的 system_cfg |
| 其它软件的键（如 `HKCU\Software\<程序>`） | `etc\apps\<程序名>.cfg`（键名扁平化） |
| `HKLM\SYSTEM/HARDWARE/SAM/SECURITY` | 不支持，返回 `ERROR_NOT_SUPPORTED (50)` |

实现：`src/kernel/sysreg.c/.h`（SlyzFS 上的 `key=value` 读写，保留未知行），
`src/user/peruntime.c` 的 `Reg*` API 负责映射；新增 `SYS_CFG_SET/GET/PROG_NAME`。
验收程序 `samples/pe/regtest.c`，预置到 `C:\system\apps\regtest.exe`。

实测（改动后多次复跑）：theme=0、timezone=0、未知键=50、Query theme=light、
app WindowX=120、HKLM\SYSTEM=50、进程退出码 0。

## 0.7 GUI / TTY 性能（2026-12-04）

### 关键结论（验收标准：Nielsen 0.1s 即时阈值）

| 场景 | 优化前 | 现在 |
|---|---|---|
| 桌面空闲帧时间 | 0.3~1.5ms（RTC 每帧读） | **17~23µs** |
| 光标移动/小脏区 | ~1ms 上屏 | 0.3~0.9ms |
| 窗口区域重绘（900×600 完整 expose） | 42~114ms 渲染 + 4~9ms 上屏 | **41.8ms**（点阵）/ 80.0ms（smooth） |
| 拖动窗口每步（900×600） | 78~98ms（高负载 221~312ms） | **avg 10.1ms / min 7.2ms / max 22.0ms** |
| 全屏 blit（1600×900） | 47ms（avg），max 551ms | **7.5~11.7ms**，verify 0/4096 误差 |
| TTY 输出一行 | ~27ms（smooth + 串口） | ~13ms（bitmap，可用 `serial off` 免串口） |
| 启动到登录提示 | 数分钟（16MB pagefile PIO 预写） | **~35~41s** |

### 已做的优化

1. **RTC 读数缓存**（`gui_core.c: gui_clock_local`）：任务栏时钟原来每帧读
   RTC（10+ 次 0x70/0x71 端口访问），改为 1 秒缓存。桌面空闲帧时间降 20 倍。
2. **pagefile 惰性分配**（`slyzfs2_bridge.c`）：不再在启动时用 ATA PIO 写
   16MB 零（每次启动一两分钟），首次换出时按块扩展。启动从数分钟降到 ~35s。
3. **字形路径**：`vbe.c` 新增 `vbe_set_smooth_text()`，默认关闭 SlyerType
   逐像素混合，走 16×32 点阵（3~5µs/字符）。`ttyfont smooth` 可恢复。
4. **128 位 SSE 写入**：`vbe.c` 改为 `-msse2` 编译，字形行/内存搬运用
   `movdqu`（每行 4 次 16B 写代替 16 次 4B 写），上屏带宽提升。
5. **8042 轮询限流**（`gui_core.c: gui_keyboard_poll/gui_kb_read`）：同一毫秒
   只真正访问一次 8042，字符进环形缓冲。渲染路径里的上千次端口陷入消失。
6. **串口镜像开关**：`serial off` 关闭每字符同步写 COM1（每字符约 94µs），
   交互时只写屏幕。另加 `ttybench`/`textbench`/`guibench` 三个测量命令。
7. **启动加速**：`-Accel whpx` 参数已加到 `run-ide.ps1`（需 Windows 虚拟机
   监控程序平台；WHPX 下 AP 唤醒目前会超时，仅单核可用）。
8. **拖动快速路径**（`vbe.c: vbe_back_blit_move`、`gui_dwm.c: gui_drag_apply`）：
   拖动时窗口内容不变，直接把 backbuffer 里上一帧的窗口（含阴影）按位移
   搬移（重叠时按方向反序拷贝），只重绘旧位置让出来的差集背景。
   新位置不参与场景重绘，由“仅上屏矩形”直接 blit。
   实测 50 步往返：avg 10.1ms（render 1.1ms + blit 4.8ms + 搬移约 4ms），
   min 7.2ms，max 22.0ms；`dragbench [n]` 可复测。
9. **混合与查表优化**：`blend_over` 用 `(x*257+32768)>>16` 代替 3 次 /255；
   `vbe_blend_rect` 用 256 项栈上乘法表；透明文本也受 `g_smooth_text` 控制。

### 已知残留（不阻塞，但没到 60fps）

- 窗口完整 expose（打开/最大化）仍 41.8ms（点阵）/80.0ms（smooth）；
  拖动已单独走快速路径，不再受影响。下一步可把窗口框/阴影预渲染成位图。
- `winbench` 在 900×600 窗口上测得 41.8/80.0ms 的差距即点阵与平滑字形比。
- 整屏重绘（登录切换、主题切换）约 66~75ms，一次性开销。
- TTY 一行 ~13ms：点阵渲染与串口各占一部分；启动日志量大的阶段仍偏慢。
- 多核并行上屏实测**更慢**且会花屏，已回退（QEMU 下 VGA 写是串行化的）。
- `rep movsq` 在 TCG 里每条指令固定开销 6~9µs，已从热路径移除。

## 0.8 GPU 现状（2026-12-04）

- 本机：NVIDIA GeForce 940MX（10DE:134D，仅识别，display-only）+ Intel HD
  Graphics 620（8086:5916，`gpu.c` 已有 Gen9 2D BLT 后端）。
- QEMU 默认 VBE：`gpu_copy_all/rect` 返回失败后走 CPU 拷贝（已用 SSE）。
- `run-ide.ps1 -VirtGpu` 使用 virtio-vga（保留 VBE 兼容层），virtio-gpu 2D
  命令驱动尚未实现。
- 下一步优先级建议：QEMU virtio-gpu 2D → Intel 更多代际 BLT → NVIDIA 仅
  display-only（无公开 2D 引擎资料）。

## 1. 当前代码事实（已核对）

### 1.1 任务模型：不是进程

- `src/kernel/task.h:2-12`：明确写着“任务不是完整的进程（没有独立地址空间）”“调度为协作式”“真正的硬件分页与地址空间隔离尚未实现”。
- `src/kernel/task.h:34-57`：`struct Task` 只有 id/state/name/rsp/entry、内存配额、8 个分配块记录；没有 CR3、用户栈、句柄表、信号、退出状态。
- `src/kernel/task.c:58-66`：`task_pick_next()` 轮转选择 READY 任务；无优先级、无时间片。
- `src/kernel/task.c:188-206`：`task_yield()` 是唯一的切换点，保存 callee-saved 寄存器与 rsp；不在中断里切栈。
- `src/kernel/task.c:242-250`：VM 每 1024 条指令调用 `task_account_step()`，内部 `task_yield()`。
- `TASK_MAX = 4`，其中任务 0 是内核/shell，实际只剩 3 个任务槽。

### 1.2 内存管理：共享内核地址空间

- `src/kernel/mem.c:2-12`：内核堆固定在物理地址 `0x400000`，大小 6 MB，first-fit + 相邻合并。
- `src/kernel/mem.h:14-30`：`kmalloc/kfree`，无地址空间概念。
- `src/kernel/vm.h:6-19`、`src/kernel/vm.c:1-33`：
  - 引导阶段 `pm.asm` 建立 4 GB 恒等映射，全部是 2 MB 大页。
  - PML4 = `0x70000`，PDPT = `0x71000`，PD[0..3] = `0x72000..0x75000`。
  - 只有一个 16 MB 按需分页窗口 `0x20000000`。
  - 4 KB 帧池从 24 MB 起；32 MB–160 MB 是 `.slys` 模块固定映射区，帧池避开。
  - swap 文件 `etc\pagefile.os`，4096 个 4 KB 槽。
- `src/kernel/vm.c:505-639`：缺页处理；保护违规、保留位、越界、present 页错误、swap-in 失败、OOM 等多处直接 `vm_panic_page_fault()` → `bsod()`。
- 没有每进程页表、没有 CR3 切换、没有跨核 TLB shootdown（README 370-379 也写明）。

### 1.3 没有 ring 3 / 系统调用门

- `src/boot/pm.asm:7-14`：只建了 4 GB 恒等映射；GDT/IDT 是内核态门，没有用户代码段、TSS、ring 3 栈。
- `src/slyzlibc/syscall.c:128-129`：明确写着“SaylterOS 内核没有配置 STAR/LSTAR/SFMASK，ring0 里执行 syscall 会直接…”。
- `src/slyzlibc/include/syscall_arch.h:6-10`：musl 的 `syscall` 指令被替换成 C 函数 `__slyz_syscall()`，不是 CPU 特权切换。
- `src/kernel/slys.c:484` 起：`.slys` 的 POSIX 垫片直接调用内核函数，不是系统调用。

结论：现在的“syscall”只是函数调用；要做硬件隔离，必须从 GDT/TSS/IDT/MSR 开始补。

### 1.4 Slyz 应用已有“软件 VM 隔离”，但不彻底

- `src/kernel/gui_slyz.h:1-16`：每个 SLYZ 桌面应用有独立 VM 实例和窗口；崩溃只终止该 VM。
- `src/kernel/gui_slyz.c:1944-2006`：
  - v2 每帧 `slyzvm_step(a->vm, 120000)`；
  - v3 每帧 `slyz3vm_step(a->vm3, 6000)`；
  - 返回 `<0` 时标记 `state=2`，绘制崩溃页，不直接蓝屏。
- 但是：
  - `src/kernel/gui_slyz.c:205-211`：`slyz_gui_alloc()` 直接 `kmalloc()`。
  - `src/kernel/gui_slyz.c:1700-1706`：`slyz3_gui_alloc()` 直接 `kmalloc()`。
  - `src/kernel/gui_slyz.c:1807`：应用镜像用 `kmalloc()` 加载。
  - 因此多个应用共享 6 MB 内核堆；一个应用可以耗尽/踩坏其他应用或内核的数据。
  - `src/kernel/gui_slyz.c:1818`、`303`、`321`：SlyzFS 读写是同步调用，直接阻塞 GUI 主循环。
- `src/kernel/slyzvm.h:66-83`：`SlyzVmOps.alloc/free` 是宿主回调，这是未来接每应用 arena / 用户态分配器的天然入口。
- `src/kernel/slyzvm.h:107-113`：`slyzvm_request_yield()` 已支持“画一帧就暂停”，是异步化的现有钩子。

### 1.5 GUI 主循环是同步的

- `src/kernel/gui.c:4371-4382`：GUI 主循环 `for (;;)`，键盘无字符时 `gui_mouse_update(); gui_delay_ms(4);`。
- `src/kernel/gui.c:334-450`：登录界面同样是同步轮询 + `for (volatile ...)` 空转。
- `src/kernel/gui.c:7176` 起、`7354-7359`：主循环同步分发鼠标/键盘，没有异步事件队列。
- 应用渲染和 VM 步进发生在 GUI 主循环里；任何阻塞式 FS/网络/音频调用都会冻结整个桌面。

### 1.6 `.slys` 驱动/模块

- `src/kernel/slys.c:1-14`：固定加载地址、不重定位、FNV-1a 校验、镜像最大 4 MB、BSS 最大 16 MB。
- `.slys` 模块通过 `slys.c` 暴露的内核 API 直接调用 `blk/net/tty/gui/task` 等内核函数（`src/kernel/slys.c:16-31` 的 include 列表）。
- 要把它纳入 ring 3，必须定义用户态驱动 ABI（或把它明确列为“可信内核模块”，不进入隔离边界）。这是全项目里成本最高的一块。

### 1.7 构建与运行

- 构建：`powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1`；调试/疯狂模式：`-Debug` / `-Crazy`。
- 运行 IDE：`.\run-ide.ps1`；持久化：`-Persist`；无窗口：`-Headless`；USB/SATA/地狱模式见脚本头注释。
- 串口日志：`build\serial-run.log`。
- 工具链：`D:\msys2-64\ucrt64\bin` 的 gcc/g++/objcopy/nm/size；nasm 在 `D:\msys2-64\mingw64\bin`。
- 编译参数：`-O0`（大部分）+ `-O2`（tty/vbe/editor 热路径），`-mno-sse -mno-sse2 -mcmodel=small -mno-red-zone -fno-stack-protector`。

---

## 2. 目标架构

### 2.1 进程

```
struct Process {
    uint64_t pml4_phys;        // 每进程页表根
    uint64_t kernel_rsp0;      // TSS RSP0
    uint64_t user_entry;       // 用户入口
    uint64_t user_stack_top;
    uint32_t pid;
    uint32_t quota_bytes;      // 用户内存配额
    uint32_t used_bytes;
    uint32_t state;            // FREE/READY/RUNNING/DEAD/FAULTED
    uint64_t cr3;
    // 句柄表、GUI surface、事件队列、退出码、崩溃信息
};
```

### 2.2 地址空间

- 内核映射：高半区（或至少固定一段）在所有进程 PML4 中共享，PTE 的 U/S=0。
- 用户区：每个进程从固定 VA（例如 `0x0000000000400000`）映射自己的代码/数据/堆/栈，U/S=1。
- 用户页必须来自现有 4 KB 帧池；32–160 MB 的 `.slys` 模块区要重新规划，不能与用户区冲突。
- 进程销毁时回收全部用户页和页表页。

### 2.3 ring 3 + 系统调用

- GDT：内核代码/数据 + 用户代码/数据 + TSS。
- TSS：RSP0 指向该进程的内核栈；`ltr` 加载。
- IDT：`int 0x80` 门 DPL=3（或配置 `STAR/LSTAR/SFMASK` 走 `syscall`）。
- 系统调用 ABI：编号 + 最多 6 参数 + 返回值；内核必须做用户指针校验（copy-in/copy-out），不能直接解引用用户指针。
- 用户异常（#PF/#GP/#UD 等）→ 杀死当前进程，记录 RIP/CR2/错误码，通知 GUI 弹窗；内核异常仍进 BSOD。

### 2.4 调度

- `Task` 增加 CR3/进程指针；切换时写 CR3 并刷 TLB（单核 `invlpg`/`mov cr3`；SMP 需要 IPI shootdown）。
- 线程模型可以先做“一进程一线程”，后续再加多线程。
- 时间片：建议在 PIT/APIC 定时器里做抢占，或在 GUI 帧循环里做强制定量让出；用户要求“全部阻塞操作异步”，最终需要内核抢占或可睡眠系统调用。
- 进程状态与现有 `struct Task` 合并或分层：`Process` 管地址空间/句柄，`Task` 管执行上下文/栈。

### 2.5 异步 I/O

- 内核建立 I/O 请求队列 + worker 任务（磁盘、网络、音频各一条或统一池）。
- 系统调用提交请求后，把进程标记为 `BLOCKED`，调度器切走；完成中断/worker 把进程改回 `READY`。
- GUI 合成器保持在 ring 0（或独立进程），始终能响应输入和重绘。
- 需要新的同步原语：等待队列、完成队列、超时；不能用自旋等待。

### 2.6 应用迁移

| 应用类型 | 迁移方式 |
|---|---|
| `.slyz` / `.slyz3` | 把 Slyz VM 运行时整体移到用户态进程，FS/GUI/输入/时间/os 走系统调用；VM 堆由用户态分配器管理，配额由内核页表限制 |
| 内置原生 GUI 应用 | 重写为用户态程序 + 窗口 surface 协议；合成器在 kernel/独立进程 |
| `.slys` 驱动 | 最后处理；要么定义用户态驱动 ABI，要么明确列为“可信内核模块”并排除在隔离目标外 |
| TTY 程序 | 走用户态 TTY/pipe + 系统调用 |

---

## 3. 分阶段计划与验收

### Phase 0：进程与地址空间基础设施

- 新增 `src/kernel/process.h` / `process.c`：进程创建/销毁、PML4 克隆、用户页映射、配额、页表回收。
- 复用 `vm.c` 的帧分配器；新增 `vm_clone_kernel_pml4()`、`vm_map_user_page()`、`vm_unmap_range()`。
- 扩展 `build.ps1` 编译新文件。
- 验收：内核自测创建一个进程，映射 4 KB 用户页，读写正确，销毁后帧数回到初始值。

### Phase 1：ring 3、系统调用门、进程级缺页

- 修改 `pm.asm`：GDT 用户段、TSS、`ltr`、`int 0x80` 门（DPL=3）、TSS RSP0。
- 新增系统调用入口（汇编保存现场 + C 分派）。
- 缺页处理区分 CPL：用户态 → 杀进程 + 记录信息；内核态 → 原有 BSOD。
- 验收：一个最小用户程序（打印 + 故意野指针）运行；野指针后内核不蓝屏，进程被杀，桌面继续；串口打印故障信息。

### Phase 2：进程调度与地址空间切换

- `Task`/`Process` 合并或关联；上下文切换保存用户寄存器、CR3、RSP0。
- 定时器抢占或帧循环强制时间片；`task_yield` 仍保留给内核任务。
- SMP：AP 执行用户任务时的 TLB shootdown。
- 验收：两个用户进程并发跑；一个死循环不饿死另一个；一个崩溃不影响另一个。

### Phase 3：应用迁移

- Slyz/Slyz3 运行时用户态化：VM 解释器、堆、syscall 垫片。
- 内置 GUI 应用用户态化；窗口 surface/输入协议。
- `.slys` 驱动：用户态 ABI 或明确例外。
- TTY 程序。
- 验收：现有桌面应用、文件管理器、编辑器、终端全部在隔离模型中运行；功能回归。

### Phase 4：异步 I/O

- 文件/SlyzFS、网络、音频、应用启动全部改为请求 + 等待队列。
- 系统调用可睡眠；GUI 合成器不被阻塞。
- 验收：大文件读写、网络请求、音频播放时桌面 60 FPS 响应；其他应用不卡。

### Phase 5：崩溃弹窗与策略

- 内核把崩溃信息（pid、名称、RIP、CR2、错误码）发给 GUI。
- 弹窗：重启应用 / 关闭窗口 / 查看详情；连续崩溃循环保护。
- 验收：故意崩溃的应用弹出对话框；重启可用；其他应用不受影响。

### Phase 6：回归与性能

- QEMU：IDE、AHCI、USB、SMP 3 vCPU、256 MB。
- 原有 MySaylerVM 网站不受影响（独立目录）。
- 记录启动时间、帧率、内存占用。

---

## 4. 立即下一步（新上下文从这里开始）

1. 读 `src/boot/pm.asm` 的 GDT/IDT/page-table 段（约 500-1150 行）和 `src/kernel/kernel.c` 的初始化顺序。
2. 设计并实现 Phase 0：`process.h/c` + `vm_clone_kernel_pml4` + 用户页映射 + 自测。
3. 再做 Phase 1 的 ring 3 spike：一个最小用户程序 + `int 0x80` 打印 + 故意缺页。
4. 暂时不要动 `gui_slyz.c` 的 VM 逻辑；先把进程/地址空间/异常边界打穿。
5. 每完成一个 Phase，先跑 QEMU 串口验证，再进入下一个。

---

## 5. 风险与约束

- **`.slys` 驱动是最大风险**：它们直接调用内核 API，且固定加载地址；用户态化需要新的驱动 ABI。若时间不够，应明确列为“可信内核模块”例外，而不是假装隔离。
- **SMP/TLB**：现在 AP 不访问按需区；用户进程跑在 AP 上必须做 TLB shootdown，否则页表切换会读到旧映射。
- **内存布局冲突**：32–160 MB 是模块固定区；用户进程需要新的 VA 区域和帧来源，不能覆盖模块。
- **没有 SSE**：上下文切换/用户程序编译要遵守 `-mno-sse`，否则需要额外保存 XMM。
- **6 MB 内核堆**：用户态迁移后，应用数据应走页帧/用户堆，不能再往 `kmalloc` 里塞。
- **兼容性**：现有 `.slyz`/`.slyz3`/内置应用/驱动必须回归；不能为了隔离破坏已有功能。
- **构建**：`build.ps1` 是手写编译列表，新增 `.c`/`.asm` 必须同步加入。

---

## 6. 本次会话已完成的其他事项（避免下一个上下文重复）

网站 `website/` 已完成 MySaylerVM 独立工作台：

- `public/mysayltervm/index.html` / `mysayltervm.css` / `mysayltervm.js`
- QEMU-WASM 在页面内直接运行，无 iframe
- `server.js` 增加 COOP/COEP、`/api/vm/proxy`、VM 路径 no-cache
- `worker.mjs` 同步增加了隔离头与代理
- 83 个公共 GitHub 镜像、页面首字节延迟排序、自动回退
- 串口面板、`saylterWasmDiagnostics()`
- Alpha3 TTY 镜像补零到 32 MB，修复 SlyzFS 挂载失败
- 版本号 `20261203b`，避免旧 JS 缓存

这些与内核任务相互独立，不要改坏。

---

## 7. 常用命令

| 用途 | 命令 |
|---|---|
| 构建 | `powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1` |
| 调试构建 | `... -File build.ps1 -Debug` |
| 疯狂模式 | `... -File build.ps1 -Crazy` |
| 运行 IDE | `.\run-ide.ps1` |
| 无窗口运行 | `.\run-ide.ps1 -Headless` |
| 串口日志 | `build\serial-run.log` |
| 网站本地 | `cd website && node server.js`（:8000） |

---

## 8. 待确认（不阻塞开工，但会影响 Phase 3）

1. `.slys` 驱动是否接受“可信内核模块”例外？如果必须用户态，需要先设计驱动 ABI。
2. 用户进程是否允许抢占？建议是；若暂时保持协作式，长计算仍需应用主动让出。
3. GUI 合成器是否保持在 ring 0？建议保持，先隔离应用，再考虑合成器独立进程。
4. 兼容性优先级：现有应用全部必须跑，还是允许分批迁移？

---

**交接结论：** 先做 Phase 0/1 的进程 + 页表 + ring 3 + 缺页杀进程 spike，打穿边界后再迁移应用和异步 I/O。不要一上来改 `gui_slyz.c`。
