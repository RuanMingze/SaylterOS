# SGDS — Saylter Graphics Display Subsystem 规格

> **规格版本**：1.0（草案冻结，实现按本文件验收）
> **文档状态**：架构权威文档。与代码冲突时，以本文件的判据为准；实现偏离必须在本文件追加"更正"条目，不得静默改口径。
> **读者**：实现者、审查者、以及三个月后忘了自己为什么这么写的本人。

---

## 0. 一句话定义

**SGDS（Saylter Graphics Display Subsystem）是 SaylterOS 的 GPU 驱动模型与显示输出子系统，负责从绘图提交到扫描输出之间的全部资源管理、调度、同步与故障恢复。**

它不是一个驱动，也不是一个库，而是**一层模型**：下面是具体 GPU 后端（virtio-gpu、Intel 核显、将来别的），上面是合成器与图形应用，中间是 SGDS 定义的对象、队列、围栏与降级语义。

---

## 1. 命名与免责声明

### 1.1 展开

| 项 | 值 |
| --- | --- |
| 全称 | Saylter Graphics Display Subsystem |
| 缩写 | SGDS |
| 内核符号前缀 | `sgds_` |
| 用户态库名 | `libsgds` |
| 对象句柄类型 | `sgds_handle_t` |
| 规格版本宏 | `SGDS_ABI_VERSION` |

### 1.2 必须随定义一起发布的辨析表

Linux 生态里 `*DM` 这个后缀被登录管理器占满了。SGDS 名字里的 **Display** 指**显示输出管道**（scanout、模式集、页翻转），不指"登录显示界面"。这一条必须写在任何对外介绍里，否则第一印象就跑偏。

| 缩写 | 实际指代 | 与 SGDS 的关系 |
| --- | --- | --- |
| **SGDS** | Saylter Graphics Display Subsystem | 本系统的 GPU 驱动模型 |
| SGDM | Super GNOME Display Manager（传闻，从未公开发布） | **无关**，且本系统**主动让出**该缩写 |
| SDDM | Simple Desktop Display Manager | **无关**，KDE 生态的图形登录管理器 |
| GDM | GNOME Display Manager | **无关** |
| XDM / LightDM / greetd / ly | 各类登录会话管理器 | **无关** |
| SDGs | Sustainable Development Goals（联合国可持续发展目标） | **无关**，多一个字母 G，领域完全不同 |
| WDDM | Windows Display Driver Model | **设计对标对象**，不是同一实现，也不共享代码 |
| KMD / UMD | Kernel / User Mode Driver | SGDS 内部的两个角色，见第 6 节 |

**为什么从 SGDM 改成 SGDS**：`SGDM` 与 GDM 家族只差一个字母，而 GDM 这个缩写已经被 GNOME Display Manager 长期占用；一旦传闻中的 Super GNOME Display Manager 真的发布，`SGDM` 会被直接认领，本项目就要花无限时间去解释谁在先。换到 `SGDS` 之后，与 GDM 家族、与联合国 SDGs 的歧义面同时归零。这是**命名层面的防御**，不是功能变更。

**固定表述**（对外文档、README、发布说明均照抄这一句）：

> SGDS 是 SaylterOS 的 GPU 驱动模型与显示子系统，全称 Saylter Graphics Display Subsystem。它不是 GNOME Display Manager 的加强版，不是 Super GNOME Display Manager（SGDM），与 Linux 上任何名为 GDM、SDDM 的登录管理器没有任何关系，也与联合国可持续发展目标（SDGs）无关。名字中的 Display 指显示输出管道，不是登录界面。

### 1.3 命名禁令

1. SaylterOS 若需要图形登录会话管理器，**禁止**命名为 `*GDM`、`SGDM`、`SGDS`。建议 `slyzgreet` 或 `slyz-session`。
2. 禁止在任何文档里把 SGDS 简称为 "Display Subsystem" 而不带 Graphics 限定词——那听起来像显示器管理。
3. 禁止把 `SGDS` 写成 `Sgds`、`sgds` 开头句（缩写统一大写；代码符号统一小写）。
4. 禁止使用 `SGDSs` 这种复数形式；需要复数时说 "SGDS 子系统" 或 "多个 SGDS 实例"。
5. 禁止在本项目文档里用 `SGDM` 指代本项目，包括历史文档的标题。若需引用旧名，写成 "旧称 SGDM（已弃用）"。

理由很简单：名字一旦和登录管理器撞车，以后每来一个新用户就得解释一遍，解释成本会随用户数线性增长，而改名成本是阶跃的——现在改是改一行，两年后改是改一百个文件加一版发布说明。

---

## 2. 定义的可证伪判据

一个"能搬矩形"的模块不叫驱动模型。以下四条是 **SGDS 1.0 的准入门槛**，缺一条就只能称 "SGDS Preview"：

| # | 判据 | 可观测证据 |
| --- | --- | --- |
| C1 | 存在显存管理器，能报告分配、驻留、预算、失败原因 | `sgds` 命令输出 `local/system used/total`，超预算返回 `SAYLTER_ENOSPC` |
| C2 | 存在至少两个独立 DMA 队列与围栏回收 | `sgds queues` 显示 ≥2 队列，各自的完成序号独立递增 |
| C3 | 提交与上屏解耦：提交是非阻塞的，翻转由围栏驱动 | 提交返回耗时 < 上屏耗时，`sgds stats` 里 `submit_us` 与 `flip_us` 分离 |
| C4 | 超时能复位且画面不花，自动降级可实测 | 人为注入 hang 后 `sgds reset` 成功，下一帧整屏正确 |

当前代码（`gpu.h` 那 8 个入口）满足 C4，不满足 C1/C2/C3，因此现状是 **SGDS Preview**，不是 1.0。这不是自贬，是把"已完成"和"想要"分开记账，免得下次复盘时自己骗自己。

---

## 3. 职责域

### 3.1 属于 SGDS

| 域 | 内容 | WDDM 对应 |
| --- | --- | --- |
| 设备与后端抽象 | 探测、选路、能力枚举、降级 | Dxgkrnl + KMD 加载 |
| 显存管理 | 分配、驻留、预算、驻留状态查询、（2.0）逐出 | VidMm |
| 提交与调度 | 命令流校验、队列、围栏、优先级、（2.0）抢占与时间片 | VidSch |
| 显示输出 | scanout 绑定、模式集、页翻转、脏区上屏 | DMM |
| 上下文与引擎 | 2D/BLIT 上下文；3D/计算引擎枚举与占位 | 引擎抽象 |
| 同步 | 围栏、事件、CPU/GPU 显式同步 | 同步原语 |
| 电源挂钩 | 空闲关引擎、forcewake 生命周期归零 | 电源管理 |
| 故障恢复 | 超时判定、引擎复位、上下文重建、永久降级 | TDR |

### 3.2 明确不属于 SGDS

| 不属于 | 归属 | 说明 |
| --- | --- | --- |
| 登录屏、会话切换、认证 | `slyzgreet`（未实现） | 见 1.3 命名禁令 |
| 窗口布局、合成策略、脏区合并 | `cmpd` / 声明式 UI | SGDS 只接收矩形与翻转请求 |
| 字模、SVG 解码、排版 | `slyertype` / `svg_dec` | CPU 光栅化完再交给 SGDS 搬 |
| 多屏异构、显示热插拔 | 2.0 之后再议 | 已知边界，不是缺陷 |
| 音频、视频编解码 | 各自子系统 | `SGDS_ENGINE_VIDEO` 仅留枚举位 |
| 3D 管线状态、着色器编译 | SGDS 2.0 | 1.0 只冻结接口，不实现 |

---

## 4. 架构分层

```
┌────────────────────────────────────────────────────────────┐
│ 图形应用（PE / v3 Slyz 应用）                                │
├────────────────────────────────────────────────────────────┤
│ 合成器 cmpd（ring3，SAYLTER_CAP_GPU）                        │
│   脏区合并 → 翻转请求                                        │
├────────────────────────────────────────────────────────────┤
│ libsgds（ring3 用户态运行时）                                │
│   命令流构造 / 提交 / 围栏等待 / 状态查询                     │
├──────────── SYS_SGDS_* 系统调用（唯一 ABI 边界）─────────────┤
│ SGDS Core（内核态，sgds_core.c）                             │
│   ├─ 句柄表与能力检查                                        │
│   ├─ VidMm：分配 / 驻留 / 预算                                │
│   ├─ Sched：队列 / 围栏 / 超时                                │
│   ├─ DMM：scanout / 模式 / 翻转                               │
│   └─ Recovery：复位 / 降级状态机                              │
├────────────────────────────────────────────────────────────┤
│ SGDS KMD 后端（可插拔）                                       │
│   ├─ virtio_gpu（virtqueue + resource/transfer/flush）        │
│   ├─ intel_gen（GGTT + BCS ring）                            │
│   └─ none（CPU 软件光栅化，功能完整）                          │
├────────────────────────────────────────────────────────────┤
│ 硬件 / VBE 线性帧缓冲                                        │
└────────────────────────────────────────────────────────────┘
```

### 4.1 内核态内置客户端

当前 GUI 主循环（`gui.c`）在内核上下文运行，短期不会搬到 ring3。这与"1.0 就切分内核/用户态边界"并不矛盾，处理方式如下：

- **ABI 先冻结**：`SYS_SGDS_*` 的语义、结构体、错误码在 1.0 定稿，`libsgds` 按它实现。
- **内核客户端走内部快速路径**：`sgds_kernel_submit()` 与 `SYS_SGDS_SUBMIT` 共用同一份校验与提交逻辑，只是省掉用户态拷贝与能力位检查。**禁止**出现两套语义。
- **迁移顺序**：先让 `cmpd` 走 `libsgds`，再把 GUI 的呈现部分逐步外移。`gui.c` 的绘制原语（`vbe_*`）不在本轮迁移范围。

判断标准：任何在 `SYS_SGDS_SUBMIT` 上成立的语义，`sgds_kernel_submit()` 必须同样成立；反之亦然。写测试时两条路径都要跑。

---

## 5. 对象模型

| 对象 | 生命周期归属 | 说明 |
| --- | --- | --- |
| `adapter` | 内核，全局单例 | 一块 GPU 的物理描述，含后端类型、引擎位图、显存容量 |
| `device` | 用户态持有句柄 | 打开 adapter 得到的逻辑设备，承载能力位与会话 |
| `context` | 用户态持有句柄 | 绑定引擎 + 地址空间，命令流在 context 内解释 |
| `allocation` | 用户态持有句柄 | 一段显存，可映射到 scanout 或作为渲染目标 |
| `queue` | 用户态持有句柄 | DMA 队列，绑定一个 context，独立围栏时间线 |
| `fence` | 值语义（64 位） | 队列时间线上的单调序号，可等待、可查询 |
| `scanout` | 内核，每个显示输出一个 | 绑定 allocation + 源矩形 + 目标模式 |

### 5.1 引擎枚举

```c
enum sgds_engine {
    SGDS_ENGINE_BLIT    = 0,  /* 2D 拷贝/填充，1.0 必须实现 */
    SGDS_ENGINE_RENDER  = 1,  /* 3D，1.0 返回 SAYLTER_EIO（未实现） */
    SGDS_ENGINE_COMPUTE = 2,  /* 计算，1.0 返回 SAYLTER_EIO（未实现） */
    SGDS_ENGINE_VIDEO   = 3   /* 视频，仅占位，不实现 */
};
```

1.0 只允许 `context` 绑定 `SGDS_ENGINE_BLIT`。绑定其它引擎一律 `SAYLTER_EIO`，并在 `err` 字段写明 `engine not implemented`。**不允许**返回 0 再假装能用。

### 5.2 显存分配类型

```c
enum sgds_alloc_kind {
    SGDS_ALLOC_SYSTEM = 0,  /* 系统内存 + GGTT/双端映射，1.0 唯一可用类型 */
    SGDS_ALLOC_LOCAL  = 1   /* 本地显存，1.0 仅 virtio 后端可报告容量，不实际分配 */
};
```

1.0 的驻留策略：**全常驻，不逐出**。但 ABI 里保留 `residency` 字段与 `SGDS_RESIDENCY_EVICTED` 状态值，2.0 实现逐出时不需要改结构体布局。这是唯一一处"为将来留位"，其余留位一律禁止——留位留多了，代码里全是没人填的空洞。

---

## 6. 内核/用户态 ABI（1.0 冻结）

### 6.1 系统调用号段

现有编号最大为 41（`SYS_TEXT_DRAW`，`src/include/saylter_syscall.h:135`）。SGDS 占用 **48–63**，`42–47` 预留给其它子系统，不得挪用。

| 号 | 名称 | 入参 | 返回 | 能力 |
| --- | --- | --- | --- | --- |
| 48 | `SYS_SGDS_QUERY` | `rdi = struct sgds_query *` | 0 / 负错误码 | 无 |
| 49 | `SYS_SGDS_DEVICE_OPEN` | `rdi = struct sgds_device_open *` | 句柄 / 负错误码 | `CAP_GPU` |
| 50 | `SYS_SGDS_DEVICE_CLOSE` | `rdi = 句柄` | 0 / 负错误码 | `CAP_GPU` |
| 51 | `SYS_SGDS_CONTEXT_CREATE` | `rdi = struct sgds_context_desc *` | 句柄 / 负错误码 | `CAP_GPU` |
| 52 | `SYS_SGDS_CONTEXT_DESTROY` | `rdi = 句柄` | 0 / 负错误码 | `CAP_GPU` |
| 53 | `SYS_SGDS_ALLOC` | `rdi = struct sgds_alloc_desc *` | 句柄 / 负错误码 | `CAP_GPU` |
| 54 | `SYS_SGDS_FREE` | `rdi = 句柄` | 0 / 负错误码 | `CAP_GPU` |
| 55 | `SYS_SGDS_QUEUE_CREATE` | `rdi = struct sgds_queue_desc *` | 句柄 / 负错误码 | `CAP_GPU` |
| 56 | `SYS_SGDS_QUEUE_DESTROY` | `rdi = 句柄` | 0 / 负错误码 | `CAP_GPU` |
| 57 | `SYS_SGDS_SUBMIT` | `rdi = struct sgds_submit *` | 围栏值 / 负错误码 | `CAP_GPU` |
| 58 | `SYS_SGDS_FENCE_WAIT` | `rdi = struct sgds_fence_wait *` | 0 / `ETIMEDOUT` | `CAP_GPU` |
| 59 | `SYS_SGDS_SCANOUT_BIND` | `rdi = struct sgds_scanout_bind *` | 0 / 负错误码 | `CAP_GPU` + `CAP_ADMIN` |
| 60 | `SYS_SGDS_FLIP` | `rdi = struct sgds_flip *` | 0 / 负错误码 | `CAP_GPU` |
| 61 | `SYS_SGDS_STATUS` | `rdi = struct sgds_status *` | 0 / 负错误码 | 无 |
| 62 | `SYS_SGDS_RESET` | `rdi = 引擎掩码, rsi = 标志` | 0 / 负错误码 | `CAP_ADMIN` |
| 63 | 预留 | — | — | — |

**为什么 FLIP 和 SUBMIT 分开**：合成器需要在"我已经提交完这一帧所有绘制"和"这一帧可以显示了"之间插入围栏等待与可能的跳过策略。合成一个调用会把这两个语义焊死，2.0 加多缓冲与预测性翻转时必然推翻 ABI。

**为什么 SCANOUT_BIND 要 `CAP_ADMIN`**：绑定扫描输出等于抢屏幕。普通图形应用能改 scanout 就能做全屏钓鱼界面，这是权限问题，不是技术问题。

### 6.2 公共结构体

以下结构体全部 `packed`，字段顺序冻结。新增字段只能追加到尾部，且必须靠 `size` 字段协商。

```c
#define SGDS_ABI_VERSION  0x00010000u   /* 1.0 */

struct sgds_query {
    uint32_t abi_version;      /* 出参：内核实现的 ABI 版本 */
    uint32_t adapter_count;    /* 出参：可用适配器数量 */
    uint32_t backend;          /* 出参：0=none 1=intel 2=virtio */
    uint32_t engines;          /* 出参：引擎位图，bit(n) 对应 sgds_engine n */
    uint32_t local_bytes;      /* 出参：本地显存容量，0 表示没有 */
    uint32_t system_bytes;     /* 出参：可用于 GPU 的系统内存容量 */
    uint32_t exhausted_bytes;  /* 出参：已分配字节 */
    uint32_t scanout_count;    /* 出参：扫描输出数量 */
    uint32_t scanout_w;        /* 出参：当前模式宽 */
    uint32_t scanout_h;        /* 出参：当前模式高 */
    uint32_t scanout_format;   /* 出参：0=B8G8R8A8 */
    uint32_t state;            /* 出参：SGDS_STATE_* */
    char     backend_name[24]; /* 出参：后端名，NUL 结尾 */
    char     err[64];          /* 出参：最近一次失败原因，NUL 结尾 */
};

struct sgds_device_open {
    uint32_t size;             /* 入参：本结构体字节数 */
    uint32_t adapter_index;    /* 入参：0 起 */
    uint32_t flags;            /* 入参：保留，必须为 0 */
    uint32_t out_handle;       /* 出参：device 句柄 */
};

struct sgds_context_desc {
    uint32_t size;
    uint32_t device;           /* 入参：device 句柄 */
    uint32_t engine;           /* 入参：sgds_engine */
    uint32_t flags;            /* 入参：SGDS_CTX_* 位 */
    uint32_t out_handle;
};

struct sgds_alloc_desc {
    uint32_t size;
    uint32_t device;
    uint32_t kind;             /* 入参：sgds_alloc_kind */
    uint32_t bytes;            /* 入参：必须 4096 对齐 */
    uint32_t align;            /* 入参：0 = 默认 4096 */
    uint32_t flags;            /* 入参：SGDS_ALLOC_* 位 */
    uint32_t out_handle;
    uint32_t out_gpu_va;       /* 出参：GPU 虚拟地址，供命令流引用 */
    uint32_t out_cpu_va;       /* 出参：CPU 可写映射地址，不可映射时为 0 */
};

struct sgds_queue_desc {
    uint32_t size;
    uint32_t context;          /* 入参：context 句柄 */
    uint32_t depth;            /* 入参：请求深度，内核可下调 */
    uint32_t priority;         /* 入参：0..3，越大越高，1.0 仅记录 */
    uint32_t out_handle;
    uint32_t out_depth;        /* 出参：实际深度 */
};

struct sgds_submit {
    uint32_t size;
    uint32_t queue;            /* 入参 */
    uint32_t cmdbuf;           /* 入参：allocation 句柄，内含 SGDS 命令流 */
    uint32_t cmd_offset;       /* 入参：命令流在 allocation 内的字节偏移 */
    uint32_t cmd_bytes;        /* 入参：命令流字节数，必须 8 对齐 */
    uint32_t fence_out;        /* 出参：本次提交的围栏值（低 32 位） */
    uint64_t fence_out64;      /* 出参：完整围栏值 */
};

struct sgds_fence_wait {
    uint32_t size;
    uint32_t queue;
    uint32_t pad;
    uint32_t timeout_ms;       /* 入参：0 = 不等待只查询 */
    uint64_t fence;            /* 入参：等待该值及以下全部完成 */
    uint64_t completed_out;    /* 出参：实际已完成值 */
};

struct sgds_scanout_bind {
    uint32_t size;
    uint32_t scanout_id;       /* 入参：0 起，1.0 仅 0 */
    uint32_t allocation;       /* 入参：必须是 SGDS_ALLOC_SCANOUT */
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t mode_w;
    uint32_t mode_h;
    uint32_t format;           /* 入参：0=B8G8R8A8 */
    uint32_t flags;
};

struct sgds_flip {
    uint32_t size;
    uint32_t scanout_id;
    uint32_t allocation;
    uint32_t wait_queue;       /* 入参：0xFFFFFFFF = 不等待围栏 */
    uint32_t pad;
    uint64_t wait_fence;       /* 入参：等到该值再翻转 */
    uint64_t flip_seq_out;     /* 出参：翻转序号 */
};

struct sgds_status {
    uint32_t size;
    uint32_t state;            /* 出参：SGDS_STATE_* */
    uint32_t queues;           /* 出参：活跃队列数 */
    uint32_t contexts;         /* 出参：活跃上下文数 */
    uint32_t allocs;           /* 出参：活跃分配数 */
    uint64_t submits;          /* 出参：累计提交次数 */
    uint64_t flips;            /* 出参：累计翻转次数 */
    uint64_t submit_us;        /* 出参：提交路径累计微秒 */
    uint64_t flip_us;          /* 出参：翻转路径累计微秒 */
    uint64_t waits_us;         /* 出参：围栏等待累计微秒 */
    uint32_t timeouts;         /* 出参：超时次数 */
    uint32_t resets;           /* 出参：复位次数 */
    uint32_t fallbacks;        /* 出参：降级到 CPU 的帧数 */
    uint32_t last_error;       /* 出参：最近错误码 */
    char     err[64];
};
```

### 6.3 标志位

```c
/* context flags */
#define SGDS_CTX_LOW_LATENCY    (1u << 0)  /* 提交后立即通知，不等批量 */

/* alloc flags */
#define SGDS_ALLOC_SCANOUT      (1u << 0)  /* 可作为扫描输出源 */
#define SGDS_ALLOC_CPU_WRITE    (1u << 1)  /* 需要 CPU 可写映射 */
#define SGDS_ALLOC_CPU_READ     (1u << 2)  /* 需要 CPU 可读回 */
```

### 6.4 错误码映射

沿用 `src/include/saylter_syscall.h:163-171` 现有错误码，**SGDS 不新造错误码**：

| 情形 | 返回 |
| --- | --- |
| 参数非法 / 结构体 size 不匹配 / 未对齐 | `SAYLTER_EINVAL` |
| 句柄不存在或已关闭 | `SAYLTER_EBADF` |
| 缺 `CAP_GPU` 或 `CAP_ADMIN` | `SAYLTER_EPERM` |
| 显存预算耗尽 / 句柄表满 | `SAYLTER_ENOSPC` |
| 引擎未实现 / 后端不可用 / 设备错误 | `SAYLTER_EIO` |
| 围栏等待超时 | `SAYLTER_ETIMEDOUT` |
| 适配器不存在（无 GPU） | `SAYLTER_ENOENT` |

细节原因写进结构体的 `err` 字段。**禁止**用 `EIO` 掩盖参数错误，也**禁止**在 `err` 里放未经过滤的内核地址或寄存器值。

---

## 7. SGDS 命令流（SCS，SGDS Command Stream）

### 7.1 为什么不让用户态写硬件命令

直接暴露 `MI_*` 指令等于把 GPU 交给任意 ring3 进程，一条构造错误的指令就能让整机挂死或改写别的进程显存。所以 1.0 定义一层**中立命令流**，KMD 负责翻译成硬件命令。

### 7.2 编码

- 每条命令 8 字节对齐：`uint16 opcode`、`uint16 flags`、`uint32 size`（含头部），随后是 payload。
- 所有偏移与地址均为 **allocation 句柄 + 字节偏移**，不是裸物理地址。
- 命令流总字节数必须 8 对齐，否则 `EINVAL`。

```c
struct sgds_cmd_hdr {
    uint16_t opcode;
    uint16_t flags;
    uint32_t size;      /* 含头部，8 对齐 */
};
```

### 7.3 1.0 命令集

| opcode | 名称 | payload | 语义 |
| --- | --- | --- | --- |
| `0x0000` | `NOP` | 无 | 对齐填充 |
| `0x0001` | `FILL_RECT` | `dst, dst_off, stride, x, y, w, h, color` | 在目标 allocation 上填充纯色 |
| `0x0002` | `COPY_RECT` | `src, src_off, src_stride, dst, dst_off, dst_stride, x, y, w, h` | 矩形拷贝，支持重叠语义由后端决定 |
| `0x0003` | `WAIT_FENCE` | `queue, fence` | GPU 侧等待另一队列 |
| `0x0004` | `SIGNAL_FENCE` | `value` | 显式推进本队列围栏 |
| `0x0005` | `EVENT` | `tag` | 写入事件环，供用户态轮询 |

payload 字段全部 32 位小端，`stride` 为字节数。`0x0006` 以上保留给 2.0 的 3D 与计算。

### 7.4 校验规则（内核必须全做，不得省略）

1. `size` 与 opcode 期望长度一致，且 8 对齐。
2. 所有引用的 allocation 属于调用方 device。
3. 矩形必须完全落在目标 allocation 的 `bytes` 内（按 `stride` 计算）。
4. `stride >= w * 4`，`w/h` 非零且不超过 16384。
5. 命令流总字节数不超过 `SGDS_CMDBUF_MAX_BYTES`（1.0 定为 64 KiB）。
6. 任一校验失败：整条命令流不执行，返回 `EINVAL`，不产生部分副作用。

第 6 条是重点。部分执行会让调用方无法判断屏幕处于什么状态，比直接失败糟糕得多。

---

## 8. 队列、围栏与提交语义

### 8.1 队列

- 1.0 要求至少 **2 个队列**（`SGDS_ENGINE_BLIT` 下可创建多个 context，各自队列）。Intel 后端用 BCS ring + 软件模拟第二队列；virtio 后端用控制队列 + 派生队列。
- 队列深度由内核下调，出参回报实际值，调用方必须按出参使用。
- 队列销毁时若仍有未完成围栏，内核负责等待或复位，**不能**留下悬空命令。

### 8.2 围栏

- 每个队列一条独立单调时间线，64 位。
- `SYS_SGDS_SUBMIT` 成功返回时，围栏值已经分配（不代表完成）。
- `SYS_SGDS_FENCE_WAIT` 支持 `timeout_ms = 0` 的非阻塞查询。
- 围栏回收基于环形缓冲的 `completed` 序号；回收必须 `rmb()`，提交必须 `wmb()`，与现有 `gpu.c` 的内存序约定一致。

### 8.3 非阻塞要求

提交路径**禁止**忙等硬件完成。1.0 允许在提交内部做一次短轮询（上限 `SGDS_SUBMIT_SPIN_US = 200`），超过就返回，让调用方用围栏等。理由：桌面 60fps，单帧预算 16.6ms，提交里卡 5ms 就等于把帧率腰斩。

---

## 9. 显存管理（VidMm）

### 9.1 1.0 能力

| 能力 | 1.0 状态 |
| --- | --- |
| 分配 / 释放 | 实现，4 KiB 粒度，地址从 GGTT 或 virtio backing 中取 |
| 预算统计 | 实现，`sgds_query` 与 `sgds_status` 报告 |
| 超预算拒绝 | 实现，返回 `ENOSPC` |
| 常驻 | 全常驻 |
| 逐出 / 换入 | 不实现，`SGDS_RESIDENCY_EVICTED` 仅作为未来状态值保留 |
| 碎片整理 | 不实现 |

### 9.2 约束

1. 分配地址必须记录映射表，进程退出时全部回收。泄漏在显存上比泄漏在堆上致命——内存有 swap，显存没有。
2. `out_gpu_va` 对 Intel 后端是 GGTT 偏移，对 virtio 后端是资源内偏移，语义统一为"命令流可引用"，禁止调用方假设它是物理地址。
3. CPU 映射（`out_cpu_va`）走现有恒等映射区，不引入新的页表机制；`SGDS_ALLOC_CPU_WRITE` 未设置时返回 0。

---

## 10. 显示输出与翻转

### 10.1 1.0 范围

- 单 scanout（id 0）、单模式（当前 GUI 固定 1600×900）、格式 B8G8R8A8。
- 模式集仅在启动时一次，运行中修改返回 `EIO` 并在 `err` 写明 `mode change unsupported`。
- 页翻转：至少双缓冲。翻转必须等 `wait_fence`，未给围栏时立即翻。

### 10.2 与 VBE 的关系

`vbe.c` 的 `vbe_swap()` / `vbe_swap_rect()` 保留为 **CPU 回退路径**，不删除。SGDS 就绪时，呈现链变为：

```
cmpd/libsgds → SYS_SGDS_SUBMIT（FILL/COPY） → SYS_SGDS_FLIP → KMD scanout
```

SGDS 不可用时回落为：

```
cmpd → SYS_FB_PRESENT(32) → vbe_swap_rect → gpu_copy_rect 或 CPU 拷贝
```

`SYS_FB_PRESENT` 标注为 **legacy 呈现路径**，1.0 期间保留且必须可用，2.0 评估移除。不移除的理由很实际：它是当前唯一被实跑验证过的上屏路径，砍掉它等于砍掉唯一的对照基准。

### 10.3 翻转失败处理

翻转失败不得让屏幕停在半帧。规则：

1. 翻转失败 → 立即用 CPU 路径把该帧整屏重画。
2. 连续 3 次翻转失败 → 后端进入 `DEGRADED` 并永久降级。
3. 降级时若后端曾 `SET_SCANOUT`（virtio 特性），必须先归还扫描输出给 VGA，否则 CPU 直写 LFB 不会显示——这是 `gpu_take_full_swap_request()` 已经在处理的问题，SGDS 必须继承这套善后逻辑。

---

## 11. 状态机与故障恢复

```
        ┌──────────┐  probe 失败
        │ ABSENT   │◄───────────────────────────┐
        └──────────┘                            │
             │ probe 成功                       │
             ▼                                  │
        ┌──────────┐  start/自测失败             │
        │DISABLED  │────────────────────────────┤
        └──────────┘                            │
             │ 自测通过                         │
             ▼                                  │
        ┌──────────┐  超时/连续错误              │
        │  READY   │──────────────►┌──────────┐ │
        └──────────┘               │ DEGRADED │─┘
             ▲                     └──────────┘
             │ 复位成功                  │ 复位失败
        ┌──────────┐                    ▼
        │RECOVERING│◄──────────── 永久 CPU 路径
        └──────────┘
```

| 状态 | `sgds_ready()` | 热路径行为 | 可见证据 |
| --- | --- | --- | --- |
| `ABSENT` | 0 | 全 CPU | `[SGDS] no adapter` |
| `DISABLED` | 0 | 全 CPU | `[SGDS] backend disabled: <原因>` |
| `READY` | 1 | 走 GPU | `sgds` 显示 `state=ready` |
| `DEGRADED` | 0 | 全 CPU | `sgds` 显示 `state=degraded` + `timeouts` |
| `RECOVERING` | 0 | 全 CPU | `[SGDS] reset in progress` |

### 11.1 超时与复位

1. 围栏等待超时：`ETIMEDOUT`，`timeouts++`，不改状态。
2. 连续 3 次提交超时，或任一硬件 hang 检测命中：进入 `RECOVERING`，尝试引擎复位。
3. 复位成功：重建队列与上下文，状态回 `READY`；已分配的 allocation 保持有效（内容不保证）。
4. 复位失败：`DEGRADED`，永久 CPU，`resets` 与 `last_error` 留证。
5. **任何路径下屏幕不得出现花屏**，这是硬约束，验收必测。

---

## 12. 与现有代码的映射

| 现有 | 位置 | 在 SGDS 中的角色 | 迁移动作 |
| --- | --- | --- | --- |
| `gpu.h` 8 个入口 | [gpu.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gpu.h) | SGDS KMD 的 2D 子集 | 保留为后端接口，外层套 `sgds_core` |
| `gpu.c` Intel 后端 | [gpu.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gpu.c) | `SGDS_BACKEND_INTEL` | 不改内部，补 `submit(cmdbuf)` 入口 |
| `virtio_gpu.c` | [virtio_gpu.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/virtio_gpu.c) | `SGDS_BACKEND_VIRTIO` | 补围栏时间线与多队列 |
| `vbe_swap*` | [vbe.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vbe.c) | CPU 回退 + DMM 退化路径 | 保留，加 `sgds` 就绪判断 |
| `srv_present.c` | [srv_present.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/srv_present.c) | 呈现桥 | 增加 libsgds 分支 |
| `SYS_FB_PRESENT`(32) | [saylter_syscall.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/include/saylter_syscall.h#L87) | legacy 呈现 ABI | 保留，2.0 评估移除 |
| `cmpd` 服务 | `src/services/cmpd.c` | 合成器客户端 | 改用 `libsgds` |
| `gui.c` 主循环 | `src/kernel/gui.c` | 内核内置客户端 | 走 `sgds_kernel_submit()` |

---

## 13. 版本阶梯

| 版本 | 内容 | 判据 |
| --- | --- | --- |
| **Preview**（现状） | 多后端、同步 blit、超时永久降级 | C4 |
| **1.0** | VidMm 基础 + 双队列 + 围栏 + 非阻塞提交 + 翻转 + `libsgds` ABI 冻结 | C1–C4 全满足 |
| **2.0** | 抢占与时间片、逐出与换入、`SGDS_ENGINE_RENDER`、`libsgds` 完整运行时、TDR 式上下文重建 | 新增判据另立 |

1.0 不实现 3D 与计算，只冻结枚举与命令流保留位。理由：当前系统全部绘制是 2D 矩形与字形掩码，先把 2D 的调度与同步做正确，比同时开三条战线可靠。

---

## 14. 验收

### 14.1 命令

| 命令 | 期望输出 |
| --- | --- |
| `sgds` | 后端名、ABI 版本、状态、显存 used/total、队列数、翻转数、超时数 |
| `sgds stats` | 提交/翻转/等待的累计与均值微秒 |
| `sgds bench` | GPU 与 CPU 两条路径同尺寸搬运耗时对照，命中与回退计数 |
| `sgds reset` | 人为复位，返回成功/失败与耗时 |
| `sgds off` | 强制降级，画面继续正常 |

### 14.2 必测场景

1. **空载**：无 GPU（`-vga std`）时全 CPU，系统完整，`sgds` 报 `ABSENT`。
2. **正常**：`virtio-vga` 下 `state=ready`，连续 600 帧无超时。
3. **注入 hang**：强制后端不回收围栏，验证 `ETIMEDOUT` → 降级 → 下一帧整屏正确、无残留。
4. **复位**：`sgds reset` 后队列重建、围栏从新时间线开始、旧 allocation 句柄行为符合文档。
5. **权限**：无 `CAP_GPU` 进程调用 `SYS_SGDS_SUBMIT` 返回 `EPERM`；无 `CAP_ADMIN` 调用 `SYS_SGDS_SCANOUT_BIND` 返回 `EPERM`。
6. **恶意命令流**：越界矩形、错误 stride、size 不符、跨 device 引用，全部 `EINVAL` 且**零副作用**。
7. **预算**：分配到 `ENOSPC` 边界，释放后可再分配。

### 14.3 画面判据

任何降级、复位、失败场景结束后，截取的画面必须与预期帧**逐像素一致**（允许光标层差异）。"看起来差不多"不算通过。

---

## 15. 已定边界

| 边界 | 说明 | 后续扩展路线 |
| --- | --- | --- |
| 单 scanout、单模式 | 运行中不改分辨率 | 2.0 加多 scanout 与模式热切换，ABI 已有 `scanout_id` 字段 |
| 全常驻、无逐出 | 显存不足直接 `ENOSPC` | 2.0 实现逐出，`residency` 字段已留 |
| 仅 2D 引擎 | 3D/计算返回 `EIO` | 2.0 定义 3D 命令集，opcode `0x0006` 起 |
| Intel 后端为单 ring | 第二队列软件模拟 | 2.0 按代际启用 RCS/VCS |
| 无 IOMMU | descriptor 直接用物理地址 | 引入 vIOMMU 时补映射层，ABI 不变 |

---

## 16. 术语

| 术语 | 含义 |
| --- | --- |
| SCS | SGDS Command Stream，中立命令流 |
| KMD | Kernel Mode Driver，SGDS 内核后端 |
| UMD | User Mode Driver，`libsgds` |
| VidMm | 显存管理组件（借 WDDM 名称，非同一实现） |
| Sched | 调度与围栏组件 |
| DMM | 显示模式管理组件 |
| 围栏 | 队列时间线上的单调完成序号 |
| 翻转 | 把某个 allocation 设为扫描输出源的动作 |
| 降级 | 从 GPU 路径永久切换到 CPU 路径 |

---

## 17. 变更记录

| 日期 | 变更 | 依据 |
| --- | --- | --- |
| 2026-12-19 | 建立本规格：判据、对象模型、ABI 号段 48–63、命令流、状态机、验收 | 用户确认：1.0 只做 2D 呈现，3D/计算留接口；1.0 即冻结内核/用户态 ABI |
| 2026-12-19 | **更名**：SGDM（Saylter GPU Display Manager）→ SGDS（Saylter Graphics Display Subsystem），`sgdm_` → `sgds_`，`libsgdm` → `libsgds`，`SYS_SGDM_*` → `SYS_SGDS_*`，文件 `docs/sgdm.md` → `docs/sgds.md` | 用户决定：`SGDM` 与 GDM 家族只差一个字母，存在被 "Super GNOME Display Manager" 认领的风险；`SGDS` 同时避开 GDM 家族与联合国 SDGs 的歧义 |
| 2026-12-20 | 提交路径落地（48..62 全部可用）、双资源翻页、异步提交与行 diff 上传；`sgds_cmd_event` 补 pad 到 16 字节以满足 8 字节对齐 | 用户要求"这次必须改进性能"，见 §18 |

---

## 18. 1.0 实现状态（2026-12-20）

### 18.1 已实现（可实测）

| 能力 | 落点 | 实测证据 |
| --- | --- | --- |
| 句柄表（DEV/CTX/ALLOC/QUEUE） | [sgds_core.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/sgds_core.c) | `sgds test` 句柄 PASS |
| VidMm（系统内存作显存、identity 映射） | 同上 | `ALLOC_LOCAL` 如实返回 `ENOSPC`；SCANOUT 强制页对齐 |
| 提交环 + 围栏完成环 + 异步 worker | 同上 | `submit` 立即返回围栏值，`fence_wait` 真等待 |
| 命令流执行器（FILL/COPY/WAIT/SIGNAL/EVENT） | 同上 | 越界/对齐/未知 opcode 整条流拒绝 |
| SCANOUT_BIND / FLIP / present | 同上 + [vbe.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vbe.c) | `sgds test` double flip seq 1→2 |
| 内核/用户态门面 49..60 | [process.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/process.c) | 无 `CAP_GPU` 返回 `EPERM`，BIND 另需 `CAP_ADMIN` |
| 桌面双缓冲翻页 | [gui_dwm.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/gui_dwm.c) | GUI 启动日志 `slots 2`，画面无花屏 |

### 18.2 性能改造：为什么不是"再加一层搬运"

为了解决【virtio 扫描输出固定挂在单块 guest 物理内存（resource 1）、任何呈现都必须让设备从那一块取像素】这个硬件/后端约束，我们采用【双 resource + `SET_SCANOUT` 切指针 + 异步提交 + 按行 diff 上传】；当前实现可以完成【两块扫描面交替翻页、局部帧零搬运、整帧帧只传变化行带】，这个方案适合【当前 1600x900 单屏、脏矩形驱动的桌面合成规模】；它的边界是【每块扫描面各自占用一份物理内存（12MB 预留区刚好装两块）、只有 virtio 后端支持切换（Intel/CPU 回退为单缓冲）】。

三条具体措施与收益：

1. **翻页不再搬像素**。第二块扫描面在 `virtio_gpu_start` 里注册成 resource 2 并 attach 自己的物理区，FLIP = `SET_SCANOUT`，零 CPU 拷贝。
2. **局部帧零搬运**。局部帧永远画在"当前正在显示的那块"上，脏矩形直接上传到该块的 resource；`vbe_present_scanout` 在局部帧不做任何事。实测**局部帧呈现从约 4ms 降到 29µs**（原来每条脏矩形同步等宿主往返）。
3. **整帧帧只传变化行带**。整帧帧才切到另一块，切块后先把上一帧整帧复制过去（`vbe_copy_front_to_back`），呈现时逐行比较、按 12 行容差合并成行带上传（`vbe_upload_diff_rows`）。比较是纯内存读，比整屏 5.6MB 宿主传输便宜一个数量级。

异步提交的守门规则：同一时刻只允许一批在途，任何新提交（含同步命令 `vgpu_cmd`）之前由 `vgpu_submit_guard` 补等待。因此"等待"从渲染关键路径挪到了下一次提交之前——设备通常已经完成，等待≈0。`virtio_gpu_shutdown` 必须清 `g_pending`/`g_batch_count`，否则禁用后所有提交会永远卡在"等上一批回收"。

### 18.3 当前边界（如实记录）

| 边界 | 现状 | 后续路线 |
| --- | --- | --- |
| 整帧帧 CPU 渲染约 13ms | 软件全绘 + MICA 背景模糊（每 5 秒约 24ms）是剩余瓶颈，与传输无关 | 先做渲染缓存（壁纸/MICA 结果复用）、再按块复用上一帧像素；不需要改 SGDS 接口 |
| 行 diff 只按整行粒度 | 窄条变化也会上传整行宽度 | 改成 64×64 tile diff，接口不变 |
| 只有 virtio 支持双资源 | Intel/CPU 回退到单缓冲，FLIP 走 CPU 同步路径 | Intel 侧可映射第二块 GGTT 并改 LFB 的 scanout 基址，需在 gpu.h 增同类入口 |
| 命令流为 CPU 执行器 | 无 GPU 时也能提交，语义一致 | 2.0 把 FILL/COPY 下发给设备 2D 引擎，命令流编码不变 |

### 18.4 验收（本轮已跑）

| 项 | 结果 |
| --- | --- |
| `sgds test` | 11 项全 PASS（分配/提交/围栏/像素读回/EVENT/双缓冲翻转 seq 1→2） |
| `sgds stats` | submits/flips/presents/events 计数与实测一致（3/2/7/2） |
| `selftest` | 4 passed, 0 failed |
| GUI 画面 | 壁纸、图标、任务栏、时钟、光标完整，无花屏/残影 |
| 局部帧呈现 | PERF `last≈29µs` |
