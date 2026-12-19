# TTY Ring3 应用化 + 可切换 Shell（阶段交接）

> 本文件是下一阶段的施工蓝图与验收核对表。新会话先读这里，再读
> `docs/preemptive-async.md`（抢占与 IO 等待的既有约定）。

## 1. 用户拍板的决策（不可偏离）

1. TTY 做成**完整 Ring3 应用**，用 **Slyz3** 编写，命令**全部迁移，一个不漏**。
2. 除**确实只能在内核完成**的操作外，命令逻辑不得直接跑在 Ring0；
   必须走「请求 Ring0 执行 → 回调结果」或「完全 Ring3」。
3. 系统支持**切换 Shell**：`system.cfg` 的 `boot.mode` 废弃，改为
   「一个程序指向当前 Shell」；`bootmode gui` 的含义变成
   **把 Shell 从 `slyztty.slyz` 切换为 `slyzgui.slyz`**。
4. Shell 切换**只允许这两个已认证程序**，任何其它应用都不能被设为 Shell。

## 2. 现状事实（已实测，不要重查）

- 内核 TTY 命令共 **92 个**，全部在 `shell.c` 的 `exec_cmd()` if 链里：
  `a11y acpi adduser app ask audiotest bg bootmode cat cd chmod chown cjk
  clear cls cpu cryptotest curl date dd del df dir dragbench echo edit
  exit fdtest gpu guibench halt help ifconfig ime ip kill linktest logout
  ls md mem min mkdir mouse nano nslookup passwd pfa ping powercfg poweroff
  proc procselftest protect ps pwd quit rd reboot remove ring3test rm rmdir
  run runexe schedtest selftest serial sfc sgds shutdown slyzver smp
  smpusertest su svc svctest swap systeminfo textbench ttybench ttyfont
  uname useradd usertest version vfs vizcormin vm whoami winbench`
- TTY 版 Slyz3 宿主已存在：`src/kernel/slyz3_tty.c`（`slyz3_tty_run`），
  已支持 fs/cfg/time/os/fault 与上一轮新增的 8 个 `tty.*` 宿主调用
  （133–140：clear/cursor/color/scroll/info/key/key_wait/exec）。
- ring3 基础设施可用：`process.c` 提供独立 PML4、TSS.RSP0、int 0x80；
  `selftest` 4/4（proc/fd/ring3/service）是每阶段的判定器；
  `fdtest` 已验证句柄隔离与文件读写。
- 文件访问统一走 VFS → ring3 `fsd`（SVC RPC）；`process_service_rpc`
  已修成每推进一个切片让出一次 CPU。
- 教训（上一阶段，勿踩）：
  - 内核 IDT 接管 0x20 后必须继续调用 `sched_tick()`，否则
    `sched_block` 永不唤醒、网络等待退化成内核态忙等，GUI 冻结数十秒。
  - 不要在 `SYS_YIELD` 里 `sched_switch_to` 同批下一个服务（两套栈帧
    布局混用会切错内核栈，实测内核 #GP）。
  - `svc_seek` 这类"返回偏移"的接口不能兼职表示成败。

## 3. 目标架构

```
┌──────────────────────────────────────────────────────────┐
│ slyztty.slyz（Ring3，Slyz3）   slyzgui.slyz（Ring3）      │
│   ├─ 行编辑 / 历史 / 补全       └─ 桌面与窗口（见 §6 路线） │
│   ├─ 92 条命令的实现                                      │
│   └─ 通过宿主 syscall 请求内核能力，结果回调                │
├──────────────────────────────────────────────────────────┤
│ 宿主层（内核，只做"能力"不做"命令语义"）                    │
│   tty.* 终端控制 · console.* 读写 · diag.* 只读快照         │
│   sys.* 电源/ACPI · net.* 请求-回调 · shell.* 认证与切换    │
├──────────────────────────────────────────────────────────┤
│ 既有服务：fsd（文件）· netd（网络）· cmpd（合成）           │
└──────────────────────────────────────────────────────────┘
```

**判定原则**：命令的"行为"属于用户态策略（是否确认、如何排版、
退出码怎么算），一律放 Slyz3；内核只提供不可绕过的原语（读写端口、
改寄存器、挂载、认证校验）。

## 4. 需要新增的宿主 syscall（号段从 141 起）

> 编号必须避开 100–127（VM 内置函数）与 128–140（已用）。
> 每加一个都要在 `tools/slyz3c/slyz3c.c` 的 `g_calls[]` 登记。

### 4.1 控制台与输入（console.*）
| 号 | 名称 | 语义 |
| --- | --- | --- |
| 141 | `console.write` | (buf) 批量写（当前只有 tty.* 逐字符/格式化 print） |
| 142 | `console.read` | (maxlen) 非阻塞读一行（含历史/补全在用户态实现） |
| 143 | `console.size` | () 返回 [列, 行]（与 tty.info 合并去重） |
| 144 | `console.history` | (n) 返回第 n 条历史（内核不再维护命令历史） |

### 4.2 诊断快照（diag.*，只读、结构化）
| 号 | 名称 | 语义 |
| --- | --- | --- |
| 145 | `diag.proc` | (index, field) 进程/任务字段（现有 SLE_SYS_PROC 的扩展版） |
| 146 | `diag.mem` | (key) 内存/堆/帧池快照 |
| 147 | `diag.svc` | (index, field) 服务表快照（名字/状态/重启次数） |
| 148 | `diag.smp` | (key) CPU 数/在线位图/IPI 统计 |
| 149 | `diag.gpu` | (key) GPU 后端/帧统计/超时计数（sgds + virtio） |
| 150 | `diag.net` | (key) 网卡/IP/DNS/RX/TX |
| 151 | `diag.disk` | (key) 卷/簇/已用扇区 |

### 4.3 系统控制（sys.*，真正需要 Ring0 的部分）
| 号 | 名称 | 语义 |
| --- | --- | --- |
| 152 | `sys.power` | (action) reboot / poweroff / halt / acpi-off |
| 153 | `sys.registry` | (key[, value]) 读写 `sysreg`（wallpaper/theme 等） |
| 154 | `sys.sector` | (op, lba, count, buf?) 受控裸扇区读写（仅 root，dd 使用） |
| 155 | `sys.selftest` | (case) 触发内核自检并返回结果（selftest/svctest/...） |
| 156 | `sys.shell` | (program) 设置/查询当前 Shell（白名单见 §5） |

### 4.4 网络请求-回调（net.*，面向命令层）
| 号 | 名称 | 语义 |
| --- | --- | --- |
| 157 | `net.ifconfig` | (key[, value]) 接口状态/静态地址 |
| 158 | `net.http` | (url, outpath) 异步下载，状态由 `net.job` 轮询 |
| 159 | `net.resolve` | (host) → IP 或 nil |
| 160 | `net.ping` | (host, count) 异步，返回 rtt 数组或错误码 |

### 4.5 输入与无障碍（沿用现有控制面）
mouse / ime / a11y / ttyfont / cjk 的**状态查询**并入 `diag.*`，
**设置**并入 `sys.*`（如 `sys.input("mouse", "on")`），避免号段爆炸。

## 5. 可切换 Shell 与认证

### 5.1 配置
- 删除 `system.cfg` 的 `boot.mode`（读取处回退兼容一次，之后彻底移除）。
- 新增 `shell=slyztty` / `shell=slyzgui`（也可写完整路径）。
- `bootmode` 命令保留兼容：`bootmode tty|gui` 内部转成
  `shell=slyztty|slyzgui`，输出提示语同步更新。

### 5.2 白名单与认证（只认这两个）
- 构建期把两个 Shell 的镜像大小 + SHA-256 写进内核的一个常量表
  （`shell_manifest`），随内核一起编译。
- 启动选择流程：
  1. 读配置 `shell`，解析为程序名；
  2. 只接受 `slyztty` / `slyzgui` 两个 slug；
  3. 打开对应 `.slyz`，校验大小与 SHA-256 是否与 `shell_manifest` 一致；
  4. 校验失败或文件缺失 → **回退到内置默认**（`slyztty`），并打印
     `[SHELL] rejected <name>: hash mismatch`；
- 任何其它程序（包括用户自己编译的）都不能成为 Shell——`sys.shell`
  只接受上述两个 slug，参数不是它们就直接返回 `-1`。

### 5.3 启动分发
```
kernel_main → shell_main
  → auth_login()                       （登录保持不变）
  → shell_program = shell_pick()       （配置 + 白名单 + 哈希校验）
  → slyz3_tty_run(slyztty.slyz)        （TTY Shell）
    或 slyz3_gui_run(slyzgui.slyz)     （GUI Shell）
```
`gui_main()` 在过渡期由 `slyzgui.slyz` 通过宿主 syscall
`sys.guisession()` 进入（"请求 Ring0 执行再回调"），保证"Shell 是程序"
的语义先成立；桌面本体随后按 §6 逐步下沉。

## 6. 分阶段实施（每阶段以 `selftest` + 新命令冒烟为判定）

| 阶段 | 内容 | 判定 |
| --- | --- | --- |
| T1 | 新增 141–156 的骨架 syscall（返回 `-ENOSYS` 也算通），`g_calls` 登记；`slyztty.slyz` 只实现 `help/echo/clear/cd/pwd/ls/cat` | `run slyztty` 可交互，`selftest` 4/4 |
| T2 | 文件类命令全部迁移（mkdir/rmdir/rm/del/df/cp/mv 语义用 fs.* 组合） | 与内核版逐条对比输出 |
| T3 | 诊断类迁移（ps/proc/svc/smp/cpu/mem/vm/pfa/swap/gpu/sgds/net/disk） | 每条命令输出与内核版一致（字段顺序可不同） |
| T4 | 系统控制迁移（reboot/poweroff/acpi/powercfg/sysreg），`sys.sector` 供 dd | 重启、关机、dd 实测 |
| T5 | 网络命令迁移（ifconfig/ip/curl/ping/nslookup），异步 + 轮询 | 与 `net_http_get` 结果对比 |
| T6 | 输入/无障碍/字体命令迁移（mouse/ime/a11y/cjk/ttyfont） | 设置项即时生效 |
| T7 | Shell 切换与认证（§5），删除 `boot.mode` | 配置篡改被拒；两 Shell 均可进 |
| T8 | 拆旧地基：删除 `shell.c` 的 92 条命令实现与命令历史 | `selftest` 全绿 + 逐命令核对表全勾 |

**验收铁律**：每阶段结束都跑 `selftest`（4/4）与本阶段命令冒烟，
全绿才允许进入下一阶段；任何一条命令没迁移完，不得删除内核版实现。

## 7. 92 条命令的迁移归属（核对表）

- **纯 Ring3（用现有 fs/cfg/time/os + tty.* 即可）**：
  `help min echo clear cls cat ls dir cd pwd date uname whoami version
   exit quit logout su passwd useradd adduser mkdir rmdir rm remove del
   df app run nano edit bg kill chmod chown protect ask systeminfo`
- **需新 syscall（请求 Ring0 执行 + 回调）**：
  `reboot poweroff halt shutdown acpi powercfg bootmode dd proc ps svc
   smp cpu mem vm swap pfa gpu sgds serial sfc vfs` +
   `selftest svctest fdtest ring3test usertest smpusertest procselftest
   cryptotest schedtest linktest` + `textbench winbench guibench ttybench
   dragbench audiotest`
- **网络（经 netd 请求-回调）**：`ifconfig ip curl ping nslookup`
- **输入/硬件**：`mouse ime a11y cjk ttyfont`
- **Shell 自身**：`gui`（切换 GUI Shell）、`runexe`（PE 宿主，保留）
- 备注：`vizcormin`/`slyzver` 是样例程序入口，迁移后由 TTY Shell 直接
  `run` 对应 `.slyz`，不再需要内核分发。

## 8. 边界与风险（诚实记录）

- **本轮不能一次做完**：92 条命令 + 8 个阶段，按表推进，每阶段可回退。
- **GUI Shell 化不是本轮目标**：`slyzgui.slyz` 先作为"进入现有 GUI 会话"
  的壳（`sys.guisession()`），桌面 C 代码暂留内核；真正把桌面搬进 Ring3
  属于后续独立阶段，理由是桌面涉及输入法、合成器、PE/Slyz 应用宿主等
  大量既有内核设施，一次性下沉会同时引爆多个子系统。
- **`sys.sector` 是特权口子**：只允许 root，且限制单次扇区数与目标卷，
  否则 TTY 应用就成了裸盘写工具。
- **认证只验证两个文件**：白名单是编译期常量，运行期不可改；这满足
  "拒绝任何其它应用"，但**不构成通用签名机制**，后续要支持第三方
  Shell 需要另行设计证书链。

## 9. 当前进度（已完成部分，实测通过）

**目标与约束**：为了让 TTY 命令不再绑死在内核 if 链里、并支持"Shell 是
一个可被指派的程序"，我们采用「Ring3 Shell + 宿主能力层」的方案。

**已经能做的事**（QEMU 实测，`run slyztty`）：

- `samples/slyztty3.slyz3` 覆盖原 shell 的全部 91 条命令，核对脚本
  检查结果为 `MISSING=0`；`help` / `min` 输出与内核版同源。
- 完全 Ring3：提示符、行编辑（方向键 / Home / End / Del / 退格 /
  历史翻阅）、路径规范化、`ls`/`cat`/`mkdir`/`rmdir`/`rm` 确认、
  `df` 排版、`chmod`/`chown`/`protect`、`whoami`/`uname`/`date`/
  `ver`/`slyzver`、`ask`。
- 请求 Ring0 执行再回调：`sys.call(cmdline, 1)` 用 `tty_set_output_hook`
  捕获输出并交回文本，Shell 决定显示方式；`sys.call(cmdline, 0)`
  透传用于会阻塞或会启动程序的命令（`run`/`app`/`curl`/`dd`/`logout`）。
- 宿主号段 141–177 全部有真实实现：`console.*`、`diag.*`（proc/mem/
  svc/smp/gpu/net/disk）、`sys.power/registry/sector/selftest/shell/
  call/spawn/kill/ask/editor`、`auth.*`、`fs.chmod/chown/protect/
  usage/stat`、`net.ifconfig/resolve/ping`。

**这一版解决的三个实测问题**：

1. 长行丢字/回车丢失：逐字符 `console.write` 每字符回写一次帧缓冲，
   40 字符以上的行在 1600x900 下慢到键盘缓冲溢出。新增
   `console.redraw(text,pos,plen,row,prev)`，内部
   `tty_begin_batch/tty_end_batch` 把整次重绘合成一次回写。
2. `fs.rmdir` / `fs.stat` 未在编译器 `g_calls` 登记，脚本无法调用。
3. `cfg.keys` 声明 `keys[7]` 却初始化 8 个键，`avatar` 被编译器丢弃。

**边界（诚实记录）**：

- 诊断类命令的**排版**仍在内核（走 `sys.call` 回调文本）。这符合
  "请求 Ring0 执行再回调"，但还不是"完全 Ring3 排版"。
- Ring3 Shell 内还不能用中文输入法：`ime_key` 与候选栏绘制没有
  暴露成调用，当前只处理 ASCII 可打印字符。
- Shell 切换（T7）尚未接线：`sys.shell` 已做白名单校验与身份记录，
  但启动分发与 SHA-256 校验表还没落地，`boot.mode` 仍由内核读取。

**下一步（增量路线，不推翻现有代码）**：

1. 把 38 条 `sys.call` 诊断命令逐条换成 `diag.*` 字段 + Shell 排版，
   每换一条就在核对表打勾，全部换完才删除内核实现。
2. 新增 `console.ime(ch)` 与候选栏绘制调用，让 Ring3 Shell 支持中文。
3. 落地 T7：`shell_manifest` 常量表 + 启动分发 + 废弃 `boot.mode`。
4. T8 删除 `shell.c` 的命令实现，`selftest` 4/4 作为回归闸门。

