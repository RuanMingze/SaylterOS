# 下一步：Intel 核显 2D 支持（Gen7 / 7.5 / 8 / 9，失败回 CPU）

> 交接摘要。读完这一份就能直接开工，不用回头翻聊天记录。
> 写于 2026-12-13，仓库 HEAD 含「virtio-gpu 集成 + 引导黑屏修复 + 拖动残影修复」。
> 本文件是工作笔记，和 `GPU-INTEGRATION.md`、`NEXT-EXE-COMPAT.md` 一样**不提交 git**。

---

## 0. 语言风格与硬规则（用户明确要求）

- 全程**中文思考**、中文回复。
- **多使用 AskUserQuestion**：支持范围、验收口径、优先级这类取舍，列 2–4 个选项让用户拍板。
- **幽默一点**：可以调侃恐龙、调侃 API 覆盖率；技术结论必须严谨，不许用玩笑掩盖没验证的东西。
- **严禁乱猜根因**：先加诊断打点、跑一次、拿数据说话。
- 生产级标准：不许简化、不许 `// 简化：xxx`、不许 demo 化、不许留半成品。
- 前端 / Electron / GUI **绝不用浏览器原生三大弹窗**，必须自绘。
- 禁止 CDN：jsdelivr / qweather / yunzhiapi；可用 openweathermap。
- Node.js 项目用 **pnpm**。
- 技术总结用模板：
  **"为了解决【约束 X】，我们采用【方案 Y】；当前实现可以完成【能力 A】，这个方案适合【当前项目规模】；它的边界是【限制 B】，后续想要【能力 C】，可以按【路线 Z】增量扩展，不用推翻现有代码。"**

---

## 1. 当前状态（开工前必读）

### 1.1 virtio-gpu 已完成并验证（QEMU）

- `src/kernel/virtio_gpu.c/.h`：modern PCI capability 解析、单控制队列、GET_DISPLAY_INFO / RESOURCE_CREATE_2D / ATTACH_BACKING / SET_SCANOUT / TRANSFER_TO_HOST_2D / RESOURCE_FLUSH、fence 同步、超时永久禁用。
- `src/kernel/gpu.c` 已改为多后端分发：`GPU_BACKEND_VIRTIO` 优先，失败落 `GPU_BACKEND_INTEL`，再失败 CPU。
- `vbe.c` 已接入：GPU 扫描输出激活后，`vbe_fb_present()` 把 TTY 脏区批量交给 GPU；`vbe_swap_rect()` 在 GPU 模式下小矩形也走 GPU。
- `shell.c` 提供 `gpu` / `gpu bench [N]` / `gpu off`。
- 实测：1600x900 全屏，**CPU 79,305 µs vs GPU 2,715 µs（约 29 倍）**，60/60 帧命中，无超时。
- 已知边界：virtio-vga 一旦 `SET_SCANOUT` 就无法在线回到 VGA，`gpu off` 在接管后会被拒绝并提示重启；启动失败则完整回 CPU。

### 1.2 引导黑屏已修（B75 场景）

- `src/boot/pm.asm`：改为**先读盘、后切 VBE**；读盘失败恢复 80x25 文本模式并打印 `SaylterOS: KERNEL LOAD FAILED (INT 13h err=0xXX)`。
- `vbe_init` 的 `.vbe_fail` 也显式 `INT 10h AX=0003` 恢复文本模式。
- 真机若还黑屏，先看屏幕错误码，再按 `GPU-INTEGRATION.md` 第 5 节接串口/DEBUG_BOOT 落盘。

### 1.3 Intel 后端现状：Gen9 专用，未真机验证

`src/kernel/gpu.c` 里的 Intel 实现：

| 能力 | 位置 | 现状 |
|---|---|---|
| 设备名表 | `g_gpu_names[]`（约 283 行） | 只有 Kaby Lake Gen9：0x5916/0x5906/0x591E/0x5912/0x5917/0x5926/0x5927/0x591D/0x591B |
| PCI 探测 | `gpu_init()`（约 740 行） | vendor 0x8086 + class 0x03；不在表里直接返回 0 |
| GGTT | `GGTT_OFFSET 0x00800000`、`ggtt_map` | Gen8+ PTE 布局（present/RW/UC/PAT） |
| BCS ring | `BCS_RING_BASE 0x00022000` + 0x30/0x34/0x38/0x3C | Gen9 |
| forcewake | `FW_BLITTER_SET 0x000A280` / `FW_BLITTER_ACK 0x00130044` | **Gen9 blitter 专用** |
| 2D 命令 | `build_color_blt` 0x54 / `build_copy_blt` 0x53 | Gen6+ 通用 |
| 扫描面 | `PIPE_A_SURF 0x0007019C`（B/C 0x7119C/0x7219C） | i965+ 通用 |
| 缓存属性 | PAT[4]=WC、MTRR 诊断、2MB 大页 PD | 通用 |
| 自测 | 离屏 fill+copy、屏幕 4x4 | 失败即禁用 |

**结论**：B75 的 Ivy Bridge（Gen7，device 0x0152/0x0162 等）不在表里 → `gpu_init()` 返回 0 → 全程 CPU/VBE。这就是「Intel 卡支持」要补的部分。

---

## 2. 目标

支持 Intel Gen7（Ivy Bridge）/ Gen7.5（Haswell）/ Gen8（Broadwell、Skylake）/ Gen9（Kaby Lake、Coffee Lake）常见核显的 **2D blitter 搬运**：

- 复用现有 `gpu.h` 语义，不改变 vbe / GUI / cmpd。
- 任何探测/自测/超时失败 → 永久回 CPU，系统完整可用。
- 不碰 virtio 后端（QEMU 优先，Intel 只在没有 virtio 时启用）。
- 真机验证以 B75（Ivy Bridge）为第一目标。

---

## 3. 已确认的寄存器事实（有来源）

1. **扫描面寄存器跨代通用**：Linux `i9xx_plane_regs.h` 明确写 `_DSPASURF 0x7019C /* i965+ */`，pipe B/C 为 0x7119C / 0x7219C。Gen7/8/9 可以继续用现有常量。
2. **BCS ring 寄存器 Gen6+ 相同**：0x22000 基址，TAIL/HEAD/START/CTL = 0x30/0x34/0x38/0x3C。现有代码可直接用于 Gen7。
3. **XY_COLOR_BLT(0x54) / XY_SRC_COPY_BLT(0x53) Gen6+ 相同**，命令长度字段规则不变。
4. **GGTT**：Gen6+ 都是 GTTMMADR + 0x800000，PTE bit0 present、bit1 RW、bit7 PAT、物理地址 bit39:12。现有 `ggtt_map` 可用。
5. **Ivy Bridge 核显 PCI id**：0x0152（HD 2500/4000 桌面）、0x015A、0x0162（HD 4000）、0x0166、0x016A 等（来源：Intel 社区与 graphics-drivers.eu 的 PCI ID 列表）。

### 3.1 已核实（2026-12-13，全部有来源）

**forcewake 表**（原文档里 0x0A190 / 0x0A280 是错的，已作废）：

| 代 | set | ack | 写法 | 来源 |
|---|---|---|---|---|
| Gen6 | `0x0A18C` | `0x130090` | 普通写 bit0 | coreboot `sandybridge/gma.c`；u-boot `ivybridge_igd.c` |
| Gen7（< C0） | `0x0A18C` | `0x130090` | 普通写 bit0 | 同上 |
| Gen7（≥ C0） | `0x0A188` | `0x130040` | 掩码写，先置 ECOBUS(`0xA180`) bit5 | 同上 |
| Gen7.5 / Gen8 | `0x0A188` | `0x130044` | 掩码写 | coreboot `haswell/gma.c`、`broadwell/gma.c`（`FORCEWAKE_ACK_HSW`） |
| Gen9 | `0x0A188` | `0x130044` | 掩码写 | Linux `gvt/reg.h` `FORCEWAKE_GT_GEN9_REG=0xA188`；`gt/intel_gt_regs.h` |

结论：**原代码的 `0x0A280` 不存在于任何一代**，Gen9 也必须用 `0x0A188`（GT 域，blitter 归它管；渲染域是 `0xA278`/`0x0D84`）。这就是 Gen9 从没在真机验证过的直接原因之一。

**GGTT 位置与大小**：

- 表项起点 = BAR0 长度的一半。HSW PRM Volume 12：GTTMMADR「4MB = 2MB MMIO + 2MB GTT」；6th Gen Datasheet：16MB = 2MB MMIO + 6MB 保留 + 8MB GTT。
- 表项宽度：Gen6/7/7.5 = 4 字节；Gen8/9 = 8 字节。数量 = (BAR/2) / 宽度。
- Gen6/7 还能用 PCI 0x50 bit9:8（GGMS）读到固件声明的 GTT 大小，取较小值。

**PTE 编码**（Linux `gt/intel_gtt.h`）：

| 代 | 编码 | 说明 |
|---|---|---|
| Gen6/7 | `phys | ((phys>>28)&0xFF0) | (1<<1) | 1` | bit2:1 = 01 即 uncached |
| Gen7.5 | `phys | ((phys>>28)&0x7F0) | 1` | 缓存位全 0 即 uncached |
| Gen8/9 | `phys | 0x1 | 0x2 | 0x18` | present | RW | PWT\|PCD（PPAT=3=UC） |

关键提醒：**Gen6/7 的 PTE 没有 RW 位，bit3/4 也不属于缓存字段**。照抄 Gen8 的 `0x18` 会把物理地址位写脏——这个坑比 forcewake 更隐蔽。

---

## 4. 设计

### 4.1 代际表

在 `gpu.c` 内部加：

```c
enum {
    GPU_GEN_UNKNOWN = 0,
    GPU_GEN_7,       /* Ivy Bridge */
    GPU_GEN_7_5,     /* Haswell */
    GPU_GEN_8,       /* Broadwell / Skylake */
    GPU_GEN_9        /* Kaby Lake / Coffee Lake */
};

typedef struct {
    uint16_t id;
    uint8_t  gen;
    const char *name;
} gpu_id_entry_t;
```

`gpu_name_for()` 扩展为 `gpu_id_lookup()`，同时返回 gen 和名字。`gpu_info_t` 增加 `gen` 字段（诊断用），`gpu` 命令打印。

### 4.2 forcewake 按代分发

```c
static uint32_t g_fw_set;
static uint32_t g_fw_ack;
static uint32_t g_fw_bit;
```

`gpu_init()` 探测到设备后按 gen 填这三个值，`gpu_forcewake_get/put` 不再写死寄存器。

- Gen7 / 7.5：set = 0x0A18C，ack = 0x0A190，bit = 1（render）。
- Gen8：set = 0x0A188，ack = 0x0A18C，bit = 1。
- Gen9：保持现有 blitter 域（0x0A280 / 0x130044，bit = 1）。

### 4.3 不改变的部分

- GGTT 映射、ring 提交、2D 命令构造、自测流程、超时禁用逻辑全部复用。
- `gpu_ready()` / `gpu_copy_rect()` / `gpu_copy_all()` 对 vbe 的语义不变。
- virtio 分支完全不动。

### 4.4 自测强化（真机盲发命令的安全网）

在现有「离屏 fill + copy」「屏幕 4x4」之外，增加：

1. **GGTT 回读**：写入一个已知 PTE，读回校验，确认 GGTT 可写。
2. **ring 前进检查**：提交一条 `MI_NOOP`（或最小 XY_COLOR_BLT），确认 HEAD 追上 TAIL；超时立即禁用。
3. **屏幕自测前后保存/恢复像素**：现有实现已做，保留。

任何一步失败都打 `[GPU] ... FAILED, fallback to CPU` 并清 `g_ready`。

---

## 5. 分阶段实施

| 阶段 | 内容 | 验证 |
|---|---|---|
| I1 | 代际表 + `gen` 诊断字段 + `gpu` 命令打印；不改变任何行为 | QEMU 构建通过，`gpu` 命令显示 `gen`（virtio 下显示 n/a） |
| I2 | Gen7 forcewake / GGTT aperture 适配；B75 真机首次跑 Intel 后端 | 串口或 DEBUG_BOOT 落盘看到 `[GPU] offscreen self-test passed` / `display self-test passed` |
| I3 | Gen7.5 / Gen8 forcewake 适配（纯寄存器表扩展） | 有对应真机则验证；没有则保持「探测到但自测失败即回 CPU」 |
| I4 | Gen9 现有路径回归（确保没被破坏）+ 文档 | QEMU（virtio）与真机（若有 Gen9）各跑一次 |
| I5 | `gpu bench` 在 Intel 后端下可用；文档更新 + 提交 push | bench 输出 CPU/GPU 两条耗时 |

每阶段完成后：构建 → 验证 → `git commit` + `git push`（中文提交信息，写清根因与验证结果）。

---

## 6. 构建与测试手册

### 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File D:\Desktop\Ruanftrix\SaylterOS\build.ps1 *> build\build-sysv.log
```

- 全量约 9–10 分钟；增量 1–2 分钟。**不要 make clean**。
- 完成标志：`OK saylter-installer.iso (... BIOS+UEFI bootable)`。
- 失败看 `build\build-sysv.log` 的 `error:` / `FAILED`。

### QEMU（virtio 回归）

```powershell
Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force
Remove-Item build\serial-run.log -ErrorAction SilentlyContinue
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -Headless -VirtGpu
```

### 真机（B75）

1. `tools\mkusb.ps1 -Image build\saylter-ide.img`（管理员 PowerShell，选 USB 盘，输入 `WRITE`）。
2. BIOS：开 CSM/Legacy，关 Secure Boot，U 盘优先插 **USB 2.0 口**。
3. 如果黑屏：新引导会打印 `KERNEL LOAD FAILED (INT 13h err=0xXX)`；把错误码带回来。
4. 有串口时接 COM1（9600 8N1）看 `[GPU]` 行；没有串口时用 `-Debug` 构建的 DEBUG_BOOT 落盘日志。

### 诊断关键字

- `[GPU] found ...`、`[GPU] offscreen self-test passed`、`[GPU] display self-test passed`
- `[GPU] ... FAILED, fallback to CPU`
- `gpu` 命令的 `gen` / `state` / `blits` / `timeouts`

---

## 7. 已知坑与风险

1. **真机盲发命令可能挂引擎**：所有 Intel 路径必须先 forcewake、再离屏自测，失败立即禁用；绝不在未自测通过时碰扫描面。
2. **forcewake 寄存器按代不同**：现有 0x0A280/0x130044 是 Gen9 blitter，Gen7 用 0x0A18C/0x0A190。
3. **RC6**：GT 进入 RC6 后 ring 寄存器访问会被丢弃；forcewake 必须成功并保持到 shutdown。
4. **Gen7 GGTT aperture 可能只有 1–2GB**：分配前打印 GGTT 前 16 项，确认范围。
5. **真机没有串口**：优先用 DEBUG_BOOT 落盘日志，或引导阶段屏幕错误码。
6. **屏幕 4x4 自测会被 GUI 覆盖**：保存/恢复原像素，且只在启动早期跑一次。
7. **不要动 virtio 路径**：QEMU 下 virtio 优先，Intel 只作为裸金属后端。
8. **不要提交**：`src/driver/audio_drv.c`（用户本地改动）、`.idea/`、`.trae-html-share-packages/`；两个 `.md` 交接文档保持 untracked。
9. **B75 的 Legacy USB**：U 盘插 USB 3.0 口可能读盘失败，这是引导黑屏的高概率原因，与 Intel GPU 无关。

---

## 8. 关键文件清单

| 文件 | 作用 |
|---|---|
| `src/kernel/gpu.h` | 统一接口；已含 `backend`、virtio 诊断字段、`gpu_scanout_active`、`gpu_bench` |
| `src/kernel/gpu.c` | 多后端分发 + Intel Gen9 实现（本次主要修改点） |
| `src/kernel/virtio_gpu.c/.h` | virtio 后端（不要改） |
| `src/kernel/vbe.c` | GPU 优先/CPU 回退、TTY GPU 呈现（不要改语义） |
| `src/kernel/shell.c` | `gpu` / `gpu bench` / `gpu off` |
| `src/boot/pm.asm` | VBE 与内核加载顺序（已修） |
| `build.ps1` | `gpu.c` 用 `$cfFastSseArgs` 编译（SSE2），`virtio_gpu.c` 用 `$cfFastArgs` |
| `tools/mkusb.ps1` | 写 U 盘 |

---

## 9. 一句话交接

Intel 后端现在是 Gen6~Gen9 的统一实现：设备 ID 表照 i915 的 `i915_pciids.h` 建，forcewake 按代准备候选并用 ack 位判定，GTT 起点用「BAR 的一半 + 扫描面反查」定位，PTE 按代编码，自测四段（GGTT 回读 / ring 前进 / 离屏 fill+copy / 屏幕 4x4）。任何一段不通过就永久回 CPU。细节见 §10。

---

## 10. 实现记录（2026-12-13）

### 10.1 改了哪些文件

| 文件 | 改动 |
|---|---|
| `src/kernel/gpu.c` | 代际表（SNB/IVB/HSW/BDW/SKL/KBL/CFL 共 155 个 ID）；`gpu_id_lookup()`；forcewake 候选表 + ack 判定；`pci_bar_size()`；`ggtt_locate()` 用扫描面反查定位表；按代 PTE 编码；GGTT 自顶向下分配；`ggtt_verify()` 回读校验；`gpu_intel_fail()` 统一失败出口；`gpu_note()/gpu_note_hex()` 把启动期原因写进 `g_info.err` |
| `src/kernel/gpu.h` | `gpu_info_t` 增加 `gen / pte_bytes / bar_bytes / ggtt_base / ggtt_entries / fw_set / fw_ack`；新增 `GPU_GEN_*` 与 `gpu_gen_label()` |
| `src/kernel/shell.c` | `gpu` 命令打印代际、PTE 宽度、BAR 大小、GGTT 位置、forcewake 寄存器；Intel 分支显示 `errors` 与 `last note` |

### 10.2 已验证

- 全量构建通过：`OK saylter-installer.iso (138,412,032 bytes / BIOS+UEFI bootable)`。
- QEMU + `-VirtGpu`：`gpu` 显示 virtio 2D 加速，`gpu bench 30` 全部命中 GPU 路径（CPU 101,433µs vs GPU 4,830µs），virtio 路径无回归。
- QEMU 无 virtio：`gpu` 打印 `no supported display device (CPU rendering)`，CPU 回退正常，无异常。

### 10.3 还需要真机验证（用户机器：笔记本核显，无串口）

1. `tools\mkusb.ps1 -Image build\saylter-ide.img` 写 U 盘启动。
2. 进系统后执行 `gpu`，看四行关键信息：
   - `device : gen X, pte Y bytes, bar Z KB` —— 代际/表项宽度认错会立刻暴露；
   - `ggtt : base 0x… , N entries` —— 起点是否为 2MB / 8MB；
   - `forcewake : set 0x… ack 0x…` —— 是否命中候选；
   - `state : blitter acceleration` 或 `CPU fallback` + `last note`。
3. 启动日志里按顺序应看到：`[GPU] found …` → `forcewake ack ok` → `GGTT readback ok` → `BCS ring advancing` → `offscreen self-test passed` → `display self-test passed`。
4. 跑 `gpu bench 60`，确认 `hit=60/60` 且 GPU 路径明显快于 CPU。
5. 如果卡在某一步，把 `gpu` 的 `last note` 和最后一行 `[GPU]` 原文带回来——每条失败都有对应原因串，不需要猜。

### 10.4 技术总结

为了解决【裸金属上没有 virtio-gpu、CPU 全屏拷贝在 1600x900 下吃满一个核】的约束，我们采用【Gen6~Gen9 统一的 GGTT + BCS blitter 2D 后端：forcewake 按代列候选、PTE 按代编码、GTT 位置用扫描面反查、四段自测通过才启用】；当前实现可以完成【backbuffer → 扫描面的整块或矩形搬运，以及窗口/终端局部刷新】，这个方案适合【单核、无 3D 与视频解码需求、只有 2D 搬运的当前项目规模】；它的边界是【只做 2D blitter，不碰 3D/纹理解码；Gen10 及以后与独显不在支持表内；依赖 BIOS/VBE 已经初始化好的显示面；一旦自测失败或 ring 超时会永久回 CPU，不要求在线恢复】，后续想要【Gen11+ 支持或硬件光标/多平面】，可以按【在 `gpu_id_entry_t` 加代际条目、在 forcewake 候选表加一组寄存器、若 PTE 语义变化再加一个编码分支】的路线增量扩展，不用推翻现有代码。
