# 下一步：GPU 集成（QEMU 虚拟 GPU 优先，失败自动降级 CPU）

> 交接摘要。读完这一份就能直接开工，不用回头翻聊天记录。
> 写于 2026-12-13，仓库 HEAD = `4a13318`（main，已 push）。
> 本文件是工作笔记，和 `NEXT-EXE-COMPAT.md` 一样**不提交 git**。

---

## 0. 语言风格与硬规则（用户明确要求）

- 全程**中文思考**、中文回复。
- **多使用 AskUserQuestion**：兼容范围、验收口径、优先级这类取舍，列 2–4 个选项让用户拍板。
- **幽默一点**：可以调侃恐龙、调侃 API 覆盖率；技术结论必须严谨，不许用玩笑掩盖没验证的东西。
- **严禁乱猜根因**：先加诊断打点、跑一次、拿数据说话。上一轮靠这个抓出了两个真 bug。
- 生产级标准：不许简化、不许 `// 简化：xxx`、不许 demo 化、不许留半成品。
- 前端 / Electron / GUI **绝不用浏览器原生三大弹窗**，必须自绘。
- 禁止 CDN：jsdelivr / qweather / yunzhiapi；可用 openweathermap。
- Node.js 项目用 **pnpm**。
- 技术总结用模板：
  **"为了解决【约束 X】，我们采用【方案 Y】；当前实现可以完成【能力 A】，这个方案适合【当前项目规模】；它的边界是【限制 B】，后续想要【能力 C】，可以按【路线 Z】增量扩展，不用推翻现有代码。"**

---

## 1. 今日（12-12/13）已完成，别重复做

### 1.1 PE 图形（Track 03 第二、三步）

- `src/kernel/gui_pe.c`：桌面托管 PE 进程，`WIN_EXTERNAL` 承载窗口，render 回调里跑时间片，键鼠/尺寸/关闭事件入队。
- `peruntime.c`：user32 + GDI 子集、文件打开/保存对话框、右键菜单、多按钮 MessageBox、五形状光标。
- `samples/pe/window.c`：回归样本（消息循环 + GDI + 对话框 + 菜单 + 光标），预置 `C:\system\apps\window.exe`。
- 修掉：`task.c` 的 `task_switch` 仍用 MS x64 的 rcx/rdx 取参（SysV 应为 rdi/rsi）；`keyboard.c` 的 Esc 扫描码映射为 0 被丢弃。
- 详细证据、GUI 自动化测试手册（HMP 注入 / screendump / PPM→PNG）见 `NEXT-EXE-COMPAT.md` 第 11、12 节。

### 1.2 当前仓库状态

- 已推送：`abbdc7a`（user32 窗口宿主）、`4a13318`（对话框/菜单/光标）。
- 工作区只剩用户自己的 `src/driver/audio_drv.c` 本地改动，以及 `.idea/`、`.trae-html-share-packages/` 未跟踪目录——**不要提交**。

---

## 2. GPU 现状盘点（开工前必读，全部有文件行号）

### 2.1 QEMU 侧已经选了 virtio-vga

`run-ide.ps1:151-154`：

```powershell
# 虚拟显卡：virtio-vga 保留 VGA/VBE 兼容层，SeaBIOS 与我们现有的
# VBE 初始化都能工作；后续再为 virtio-gpu 2D 命令加驱动。
$qargs += @('-vga','none','-device','virtio-vga')
```

含义：**VBE 线性帧缓冲照常可用**（所以现在系统能跑 GUI），同时 virtio-gpu 控制队列（PCI function）已经挂在总线上，只是没人驱动。virtio-vga 是 transitional 设备：vendor `0x1AF4`，device `0x1040`（modern 模式下 device id 变为 `0x1040` 保持，subsystem 区分；modern PCI capability 默认启用）。

### 2.2 已有 GPU 骨架，但是 **Intel Gen9 专用**

- `src/kernel/gpu.h`（已读全）：对外只有 6 个入口——`gpu_init` / `gpu_start` / `gpu_ready` / `gpu_get_info` / `gpu_copy_rect` / `gpu_copy_all` / `gpu_shutdown` / `gpu_type_name`。每个函数返回值都可判定，注释明确写了"失败调用方回退 CPU"。
- `src/kernel/gpu.c`（37KB，约 1200 行）：Intel Gen9 实现——GGTT 映射、BCS ring、XY_SRC_COPY_BLT、forcewake、PAT/MTRR 写合并、离屏/屏幕自测、超时禁用。
- 在 QEMU 下它**探测不到设备**（vendor 是 0x1AF4，不是 0x8086），`gpu_init()` 返回 0，`gpu_ready()` 恒 0，于是 vbe 全部走 CPU。
- `kernel.c:172` 已经调用 `gpu_init()`；`gpu_start()` 在 tty 起来后调用（搜 `gpu_start` 确认调用点）。

### 2.3 呈现链路：GPU 只需要改 vbe 这一层

```
GUI 主循环（gui.c）
  → dirty 列表 → gui_present_dirty()
      → srv_present.c：优先把脏矩形发给 cmpd（ring3 服务）
      → cmpd 合并脏矩形后调 SYS_FB_PRESENT（process.c:2023）
          → vbe_swap_rect(x,y,w,h)（vbe.c:341）
              → 面积 ≥ VBE_GPU_MIN_PIXELS 时 gpu_copy_rect()（vbe.c:349）
              → 失败则 CPU 逐行 fast_copy_dwords
      → 服务不可用时内核直接 vbe_swap_rect / vbe_swap
```

结论：**virtio-gpu 驱动只要实现 gpu.h 的语义，cmpd / gui / srv_present 一行都不用改**。

- backbuffer 固定物理地址：`BACKBUFFER_PHYS`，由 `vbe_backbuffer_phys()`（vbe.c:299）导出；`vbe_backbuffer_stride()` / `vbe_backbuffer_bytes()` 同理。恒等映射，虚拟地址 = 物理地址。
- 整屏：`vbe_swap()`（vbe.c:317）先试 `gpu_copy_all()`，失败走连续内存拷贝。
- 脏矩形：`vbe_swap_rect()`（vbe.c:341），大面积优先 GPU，失败逐行 CPU。

### 2.4 现有能力/命令

- `shell.c:3725 cmd_gpu()`：只打印 `gpu_get_info` 的字段；`shell.c:4910` 注册 `gpu` 命令。
- **没有 `gpu bench`**，`gpu` 也没有子命令。slyzup.html 的验收标准要求 bench 输出 CPU/GPU 两条耗时。
- 没有任何 virtio 基础设施：全仓库 grep `virtio_` 无匹配（之前只给 QEMU 加了 `virtio-rng-pci`，没有驱动）。**需要从零写 PCI capability 遍历 + split virtqueue。**

### 2.5 对外文档的验收标准（slyzup.html:880-904）

- 让"画一个矩形"从 CPU 的 512 次显存写变成一次 GPU 命令提交，CPU 只组织命令、等 fence。
- 必做清单：backbuffer 物理地址/stride/字节数导出（已完成）；virtio-gpu 2D 资源创建、transfer、flush（QEMU 可复现）；GPU blit/fill 替代 CPU 整屏拷贝，保留 CPU 回退。
- 验收：`gpu bench` 同时输出两条路径帧耗时；1600×900 全屏 blit 的 GPU 路径必须快于 CPU；**人为触发 GPU hang 后能复位并自动回退，画面不花**。
- 边界：不做显示热插拔与多屏异构；GPU 不可用时系统必须完整可用。

---

## 3. 设计方案（推荐，待用户确认细节后实施）

### 3.1 多后端抽象，gpu.h 对外不变

`gpu.c` 内部引入后端表：

```c
typedef struct {
    const char *name;
    int  (*probe)(void);      /* 只探测，不打印屏幕 */
    int  (*start)(void);      /* 建队列/资源/自测；失败即禁用 */
    int  (*copy_rect)(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
    int  (*copy_all)(void);
    void (*shutdown)(void);
} gpu_backend_t;
```

- `gpu_init()`：按优先级 `virtio_gpu_probe()` → `intel_probe()`（现有实现），记下选中的后端。
- `gpu_copy_rect/all`：分发给当前后端；返回 -1 时统计 `fallbacks++`，连续 N 次（建议 3）失败或任一次超时就把后端永久禁用（`gpu_shutdown`），之后热路径直接返回 -1，vbe 走 CPU。
- `gpu_get_info`：扩展字段（virtio 的 io/mmio 地址、队列大小、resource id、fence 超时次数、fallbacks），`gpu` 命令打印；Intel 字段保留。

### 3.2 virtio-gpu modern PCI 驱动（`src/kernel/virtio_gpu.c` + `.h`）

1. **PCI 探测**：遍历 bus/slot/func，匹配 vendor `0x1AF4` 且 device `0x1040`/`0x1050`（0x1040 = virtio-vga，0x1050 = virtio-gpu-pci）。开启 memory space + bus master（command register bit1/bit2）。
2. **capability 遍历**：PCI status bit4 = cap list，从 `0x34` 读第一个 cap 偏移，按 `cap_id=0x09`（vendor specific）找到四种结构：
   - `VIRTIO_PCI_CAP_COMMON_CFG`（cfg_type=1）
   - `VIRTIO_PCI_CAP_NOTIFY_CFG`（cfg_type=2，末尾多 4 字节 notify_off_multiplier）
   - `VIRTIO_PCI_CAP_DEVICE_CFG`（cfg_type=4）
   - `VIRTIO_PCI_CAP_ISR_CFG`（cfg_type=3，轮询模式可以不用）
   每项给出 BAR index + offset + length + 64 位 BAR 处理。
3. **virtio 1.0 初始化序列**（必须按规范顺序）：
   `status=0` → `ACKNOWLEDGE(1)` → `DRIVER(2)` → 读 `device_feature` 交集（要 `VIRTIO_F_VERSION_1(32)`）→ 写 `driver_feature` → `FEATURES_OK(8)` 并回读确认 → 读 `num_queues` → 配 `queue_select=0`（control queue）→ 写 `queue_size`（QEMU 通常是 1024，我们取 min(64, size)）→ 写 desc/avail/used 的物理地址（4KB 对齐、DMA 可读区）→ `queue_enable=1` → `DRIVER_OK(4)`。
4. **virtqueue（split ring v1）**：
   - desc 表：16 字节 × N（addr/len/flags/next）。
   - avail ring：flags/idx/ring[N]/used_event。
   - used ring：flags/idx/ring[N]（id/len）/avail_event。
   - 提交：填 desc 链 → `avail->ring[idx % N] = head` → `wmb()` → `avail->idx++` → `wmb()` → 写 notify 地址（`queue_notify`，32 位）。
   - 回收：轮询 `used->idx`（`rmb()`），比对期望值；每次轮询读一次 ISR cap 清中断（或不开中断）。
   - 全部缓冲区用内核静态对齐内存（`.bss` + 4KB 对齐），不依赖 kmalloc 的物理连续性。
5. **命令序列（2D，全部带 fence）**：
   ```
   GET_DISPLAY_INFO                      → 校验 scanout 0 的 enabled 与分辨率
   RESOURCE_CREATE_2D  id=1, format=B8G8R8A8_UNORM, 1600x900
   RESOURCE_ATTACH_BACKING id=1, entries=[{addr=BACKBUFFER_PHYS, len=backbuffer_bytes}]
   SET_SCANOUT        scanout_id=0, rect=(0,0,1600,900), resource_id=1
   每帧：TRANSFER_TO_HOST_2D id=1, rect=(x,y,w,h), offset=x*4+y*stride
         RESOURCE_FLUSH     id=1, rect=(x,y,w,h), offset=0
   ```
   注意：`TRANSFER_TO_HOST_2D` 的 `offset` 是相对资源起点的字节偏移；flush 只需要 rect。
6. **fence 与超时**：
   - 每条命令 `flags = VIRTIO_GPU_FLAG_FENCE(1)`，`fence_id = ++counter`。
   - 轮询 used ring，上限建议 200ms（用 `net_now_ms()`），超时 → `timeouts++` → 后端永久禁用 → 返回 -1 → vbe 立即 CPU 回退。
   - **一帧最多一次 transfer+flush**：`copy_rect` 内部把矩形并到上一次，或直接整屏 transfer；先做简单正确版本（整屏 transfer），bench 后再优化。
7. **文档/降级开关**：`gpu off` / `gpu reset` 子命令（bench 与手动验证用），内部调用 `gpu_shutdown()` 或重建后端。

### 3.3 降级状态机（用户硬要求）

```
probe 失败 ──────────────► ABSENT（gpu_ready=0，vbe 走 CPU，系统完整）
probe 成功 → start 失败 ─► DISABLED（同 ABSENT，但 gpu 命令显示失败原因）
ready ──copy 超时/错误 N 次─► DEGRADED → 立即 DISABLED（当前帧及后续全部 CPU）
```

- 热路径只读一个 `g_backend_ready` 标志，不做任何 PCI/MMIO 操作。
- 每次降级都打 `[GPU] backend disabled: ...` 到串口，`gpu` 命令能查到原因与计数。
- **画面不花**：降级发生在 `gpu_copy_rect` 返回 -1 之后，vbe 紧接着用 CPU 重画同一矩形；GPU 半途失败时 backbuffer 未变，CPU 覆盖即恢复。

### 3.4 `gpu bench`（验收必需）

- `gpu bench`：跑同一组操作两遍——CPU 路径（强制 `gpu_shutdown()` 或临时绕过）与 GPU 路径，各 60 帧，输出每帧平均/最大耗时（`net_now_us()`），并打印命中/回退次数。
- 判据：1600×900 全屏 blit，GPU 平均耗时 < CPU；若 GPU 比 CPU 慢或不可用，明确打印"保持 CPU 路径"。

---

## 4. 分阶段实施与验证（每阶段独立可回滚）

| 阶段 | 内容 | 验证方式 |
|---|---|---|
| P1 | PCI 探测 + capability 解析 + `gpu` 命令展示 virtio 设备/BAR/cap 偏移 | `gpu` 输出 vendor/device、common/notify/device 配置地址；串口无异常 |
| P2 | queue 配置 + `GET_DISPLAY_INFO`（不显示，只读响应） | `gpu` 显示 "display info 1600x900, enabled=1"；fence 正常回收 |
| P3 | 资源创建 + attach + set_scanout + 首次 transfer/flush（画一块自测色块） | 屏幕上能看到色块；`gpu` 里 `blits=1` |
| P4 | 接入 `vbe_swap` / `vbe_swap_rect`，替换 CPU 拷贝 | GUI 正常显示，窗口拖动/菜单/截图都正常；`gpu` 里 `blits` 随帧增长 |
| P5 | `gpu bench` + `gpu off` 强制降级 | bench 打印两条耗时；`gpu off` 后画面继续正常（CPU 回退） |
| P6 | 文档（slyzup GPU 段落状态更新）+ 提交 push | `git status` 干净、串口证据归档 |

每阶段完成后：构建 → QEMU 验证 → `git commit` + `git push`（中文提交信息，写清根因与验证结果）。

---

## 5. 构建与测试手册（照抄）

### 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File D:\Desktop\Ruanftrix\SaylterOS\build.ps1 *> build\build-sysv.log
```

- 全量约 9–10 分钟；增量 1–2 分钟。**不要 make clean**，不要删 `build\` 中间产物。
- 完成标志：日志出现 `OK saylter-installer.iso (... BIOS+UEFI bootable)`。
- 失败看 `build\build-sysv.log` 里 `error:` / `FAILED`。

### 跑 QEMU（注意别带 -NoReboot，否则 guest 重启时 QEMU 直接退出）

```powershell
Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force
Remove-Item build\serial-run.log -ErrorAction SilentlyContinue
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -Headless
```

### 注入按键 / 截图（HMP tcp:4470）

```powershell
$s='C:\Users\xmt20\AppData\Local\Temp\saylter-sendkeys.ps1'
$h='C:\Users\xmt20\AppData\Local\Temp\saylter-hmp.ps1'      # 单条 HMP 命令
pwsh -NoProfile -File $s -Text 'root'
pwsh -NoProfile -File $s -Text 'gpu'
pwsh -NoProfile -File $h -Cmd 'screendump d:/.../build/shot.ppm'
pwsh -NoProfile -File C:\Users\xmt20\AppData\Local\Temp\saylter-ppm2png.ps1 -In ...pp m -Out ...png
```

- HMP 每条命令前先发空行、命令后停 400ms 再断开，否则首条可能被握手套接吞掉。
- GUI 需要：TTY 登录 → `bootmode gui` → `reboot`（同一 QEMU 进程内 snapshot 改动保留）→ 图形登录页回车 → 无焦点时按 `t` 开终端。
- 鼠标注入是 PS/2 单字节缓冲，连续大位移会丢包：分段移动、每段 sleep，别指望精确点击。
- 截图工具见 `saylter-ppm2png.ps1`（PPM→PNG）与 `saylter-crop.ps1`（放大局部）。

### GPU 验证关键字

- 串口：`[GPU]`、`[VIRTIO]`、`backend disabled`、`fence timeout`
- 命令：`gpu`（状态）、`gpu bench`（双路径耗时）、`gpu off`（强制降级）
- 画面：`screendump` 对比 GPU/CPU 两种模式，确认无花屏

---

## 6. 已知坑与风险（先记住，别踩）

1. **virtio-vga 的 modern cap 是否开启**：QEMU 默认 `disable-modern=off`，cap 链里应该有 COMMON/NOTIFY/DEVICE/ISR。若只有一个 legacy IO BAR，先打印 cap 链原始字节再决定（别猜）。
2. **物理地址与 IOMMU**：没有 vIOMMU，descriptor 里直接写 guest 物理地址；backbuffer 在 `BACKBUFFER_PHYS`（低地址），安全。队列内存用 4KB 对齐 BSS，避免 kmalloc 的物理不连续。
3. **队列内存的可见性**：提交前 `wmb()`（或 `__sync_synchronize()`），读 used 后 `rmb()`；QEMU 在 x86 上对 WB 内存做 DMA 读取是**不保证**看到未刷新的 cacheline 的（设备用普通内存读），必要时对 desc/avail 区做 `clflush`（Intel 后端里已有 `gpu_clflush_range` 可复用思路）。
4. **notify 写的是 16 位队列号**（modern notify 是 16-bit queue index），别写成 32 位。
5. **status 位顺序**：FEATURES_OK 必须设置后回读确认；否则后续队列配置无效。
6. **分辨率/模式变化**：`vbe_set_mode` 换分辨率后必须重建 resource 与 scanout（先查是否支持动态；当前 GUI 固定 1600×900，可先只支持启动时一次）。
7. **超时必须放弃阻塞式等待**：桌面 60fps，单帧 GPU 等待超过 5ms 就要考虑跳过 GPU 用 CPU，避免卡顿。建议首次实现 200ms 超时用于正确性验证，P4 之后再调成"连续 3 帧超时即禁用"。
8. **不要动 `src/driver/audio_drv.c`**（用户本地改动），不要提交 `.idea/`、`.trae-html-share-packages/`。
9. **Intel 后端不要删**：它是裸金属路径，virtio 只是新增后端；两边共用 gpu.h 语义。

---

## 7. 关键文件清单

| 文件 | 作用 |
|---|---|
| `src/kernel/gpu.h` | GPU 对外接口（保持稳定） |
| `src/kernel/gpu.c` | Intel Gen9 后端（现有）；将改造为多后端分发 |
| `src/kernel/virtio_gpu.c/.h` | **新建**：virtio-gpu 2D 驱动（PCI cap、virtqueue、resource/transfer/flush、fence） |
| `src/kernel/vbe.c` | GPU 优先 / CPU 回退的呈现路径（322、349、299 行） |
| `src/kernel/vbe.h` | backbuffer 物理信息接口 |
| `src/kernel/process.c` | `SYS_FB_PRESENT`（2023 行）→ vbe_swap_rect |
| `src/kernel/shell.c` | `gpu` 命令（3725 行）→ 扩 `bench/off/reset` |
| `src/kernel/srv_present.c` | cmpd 服务化呈现（失败回退内核 vbe） |
| `src/services/cmpd.c` | 脏矩形合并 + SYS_FB_PRESENT |
| `run-ide.ps1` | QEMU 参数（151-154 行 virtio-vga） |
| `build.ps1` | 编译源列表（新增 virtio_gpu.o 要加进去） |
| `slyzup.html` | GPU Track 的验收标准（880-904 行） |
| `NEXT-EXE-COMPAT.md` | 上一轮 PE 图形交接（GUI 自动化手册） |

---

## 8. 一句话交接

先 `gpu` 看一眼当前 Intel 后端在 QEMU 下怎么"装作不存在"，然后新建 `virtio_gpu.c` 按 P1→P5 走：PCI cap → 队列 → GET_DISPLAY_INFO → 资源/scanout → 接入 vbe → bench + 强制降级。每一步都要串口/截图证据，失败就回 CPU，绝不让画面花。恐龙这次想拆显卡？先把 fence 焊死。
