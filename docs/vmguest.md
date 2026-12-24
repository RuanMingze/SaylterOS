# VMware 客户机集成（vmguest）

> 状态：地基三项已实现并在 VMware Workstation 实测通过；剪贴板/拖拽待做（依赖见第 5 节）。
> 代码：[vmguest.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmguest.c)、[vmguest.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmguest.h)

## 1. 为什么不移植 open-vm-tools

为了解决【open-vm-tools 是 glib + X11 + pthread + Linux 系统调用面之上的用户态守护进程】这个依赖约束，我们采用【在核内实现它依赖的协议子集】；当前实现可以完成【时间同步、绝对鼠标指针、backdoor 通路探测】，这个方案适合【自研内核、没有 Linux 兼容层的现状】；它的边界是【没有 vmtoolsd 的插件体系，HGFS/DnD 需要自己实现协议】。

直接把源码搬进来要先造 glib、dlopen、/proc、sysfs、X11/Wayland 一整套兼容层，周期与风险都远高于按协议实现，且出问题时无法区分是"兼容层错"还是"协议错"。

## 2. 协议地基：backdoor 端口

| 项 | 值 | 说明 |
| --- | --- | --- |
| 端口 | `0x5658` | 低带宽通道；高带宽是 `0x5659`，本实现不用 |
| magic | `0x564D5868` | 写 EAX |
| 命令号 | ECX 低 16 位 | 高 16 位是第二参数 |
| 参数 | EBX | 部分命令的第二参数在 ECX 高 16 位 |
| 返回值 | EAX/EBX/ECX/EDX | 每条命令的布局不同 |
| 执行 | `inl %dx, %eax` | 返回后四个寄存器都被宿主改写 |

**关键坑**：不能用"EBX 是否回写 magic"判断命令是否被应答。那只对 `GETVERSION` 这类无输出命令成立；`GETTIMEFULL` 的秒数、`ABSPOINTER_DATA` 的 y 坐标都放在 EBX，回写 magic 的命令会把输出覆盖掉——早期实现因此把成功的命令判成"未应答"。

**另一个坑**：`GETVERSION` 返回的是 backdoor 协议版本（实测 VMware 与 QEMU vmport 都回 6），不是产品版本，也不能用来区分厂商。探测只判"backdoor 可用"，具体能力各自探测。

## 3. 已实现能力

### 3.1 探测

`vmguest_probe()`：`GETVERSION` 后要求 EBX 回写 magic 且 EAX 不为全 1；再用 `GETHWVERSION(17)` 记录硬件版本。QEMU 的 vmport 也会应答 `GETVERSION`，但不实现时间与指针命令，后续两步会各自如实失败。

### 3.2 时间同步

`GETTIMEFULL(46)` 的实测布局（VMware Workstation / hw4）：

| 寄存器 | 含义 | 实测样本 |
| --- | --- | --- |
| EDX | UTC 秒 | `0x6B278255` = 2026-12-20 |
| EBX | 亚秒计数 | `0xD59F8` |
| ECX | 每秒亚秒单位数 | `0xF4240`（1000000，即微秒） |

实现按 EDX→EBX→ECX→EAX 的候选顺序取第一个落在 `[2020-01-01, 2100-01-01)` 的值，再交给 `rtc_set_unix()` 写 CMOS。所有原始寄存器都留在诊断里：布局若再变，现场看到的是原始值而不是一个悄悄写坏的时间。

- 启动时同步一次；`vmguest_tick()` 每秒最多一次（TTY 走 `sched_poll`，GUI 走鼠标轮询处）。
- `vmguest time` 手动触发并打印原始寄存器。

### 3.3 vmmouse 绝对指针

启用流程（与 Linux 主线 `drivers/input/mouse/vmmouse.c` 一致）：

1. `ABSPOINTER_STATUS(40)` 清空残留包；
2. `ABSPOINTER_COMMAND(41)` 发 `ENABLE`（`'REAE'` = `0x45414552`）；
3. 再读 STATUS：低 16 位是队列字节数，必须非 0 且不带 ERROR 位（`0xFFFF0000`）；
4. `ABSPOINTER_DATA(39)` 参数 1，读回版本串，必须等于 `0x3442554A`（`'JB4\0'`）；
5. `ABSPOINTER_RESTRICT(86)` 限制端口到 CPL0（失败不致命）；
6. `ABSPOINTER_COMMAND` 发 `REQUEST_ABSOLUTE`（`'RBAS'` = `0x53424152`）。

数据面：`STATUS` 的低 16 位是待读字节数（必须 4 的倍数），`DATA` 参数 4 一次取一个完整包：EAX=x、EBX=y、ECX=z(wheel)、EDX=flags。坐标是 0..0xFFFF 的归一化值，按当前 VBE 模式缩放到像素；`EDX` 的 `0x00010000` 位表示相对包，`0x20/0x10/0x08` 分别是左/右/中键。

接入方式：绝对坐标转换成"相对上次位置的增量"投递到统一鼠标队列（`ps2_mouse_post_event`），GUI/TTY/应用不需要任何改动。启用成功后调用 `ps2_mouse_disable()` 接管指针；`ps2_mouse_init()` 里加了守卫，vmmouse 活动时不会被重新打开（两路上报会让指针速度翻倍）。

出错（STATUS 带 ERROR 位）时自动 `DISABLE` 并恢复 PS/2，保证用户至少还有鼠标。

### 3.4 诊断命令

```
vmguest                 backdoor 版本、vmmouse 状态与包数、时间同步次数与原始寄存器
vmguest probe           重新探测
vmguest time            立刻同步并打印原始寄存器
vmguest mouse on|off    开关 vmmouse
```

## 4. 实测证据（VMware Workstation，hw4）

```
[VMG] VMware backdoor v0.6 hw4
[VMG] host time synced to RTC (unix 1797751499)
[VMG] vmmouse absolute pointer enabled
```

`1797751499` 与当时的 UTC 秒一致（北京时间 15:24 → UTC 07:24），RTC 写入路径与日期换算都验证过。

QEMU 下（无 VMware backdoor，只有 vmport）：

```
[VMG] VMware backdoor v0.6 hw0
[VMG] time sync failed: GETTIMEFULL returned implausible time (...)
[VMG] vmmouse not available: vmmouse did not report queues after enable (PS/2 kept)
```

不崩、不假装成功、PS/2 仍然可用。

## 5. 拖拽 / 剪贴板：已打通的地基与真实通路

### 5.1 代码位置

| 文件 | 职责 |
| --- | --- |
| `src/kernel/vmrpci.c/.h` | backdoor 第 2 层消息通道：RPCI（请求）与 TCLO（事件）两条通道、低带宽 4 字节分片与高带宽 `rep insb/outsb`、`"1 "/"0 "` 应答解析 |
| `src/kernel/vmdnd.c/.h` | DnDCP V4 协议：版本协商、PING/PING_REPLY、剪贴板序列化与双向同步、大消息分片 |
| `src/kernel/clipboard.c/.h` | 内核级系统剪贴板（64KB UTF-8、来源标记、变化订阅） |
| `src/kernel/shell.c` | `vmguest rpc <cmd>`、`clip get/set/pull/clear/status` |

协议常量与字段布局全部来自 `third_party/open-vm-tools`（已浅克隆 `stable-13.0.5`），
对应关系写在每个文件的头部注释里，不靠记忆。

### 5.2 实测到的事实（VMware Workstation 17.5 / hw4）

```
[RPCI] channels: request 0x0 ('RPCI'), events 0x1 ('TCLO')
[RPCI] host acknowledged self-test
[DND] copypaste V4 ready (caps 0x15)
[DND] 5s diag: rx 0 tx 1 clip 0 caps 0x15 session 0
```

宿主侧 `vmware.log`：

```
Guest: SaylterOS: RPCI channel ready
DnDCP: set guest controllers to version 4
GuestRpcSendTimedOut: message to toolbox-dnd timed out.
```

解释：

- **RPCI（`'RPCI'` = 0x49435052）通了**：`vmguest rpc` 能发宿主命令并拿到 `"1 "` 应答，
  版本协商（`vmx.capability.copypaste_version` → 4）与 `log` 自检全部成功，宿主日志里有对应行。
- **宿主接受 Copypaste V4**：`DnDCP: set guest controllers to version 4`。
- **但宿主投递给 `toolbox-dnd` 的消息全部超时**（8 秒），我们两条 backdoor 通道都扫过，
  `rx` 始终 0 —— 宿主根本没把消息放进 backdoor 消息队列。

### 5.3 结论：现代 VMware 的 guestRpc 走 vsock

`open-vm-tools` 的 `lib/rpcIn/rpcin.c:1769` 与 `lib/include/vmware/guestrpc/tclodefs.h:59`：

```
GUESTRPC_TCLO_VSOCK_LISTEN_PORT 975    /* host -> guest 命令投递 */
GUESTRPC_RPCI_VSOCK_LISTEN_PORT 976    /* guest -> host 请求 */
```

`rpcin.c:1735` 的 `VMTOOLS_USE_VSOCKET` 分支会先 `AsyncSocket_ConnectVMCI` 连 vsock，
失败才回退到 `Message_Open(0x4f4c4354)`。宿主侧（VMX 闭源实现）同样优先 vsock：
它连不上 guest 的 975 端口就直接判定超时，不会回退到 backdoor。

所以：为了解决【宿主→客户机的拖拽/剪贴板事件投递】这个约束，我们采用【backdoor 双通道 +
DnDCP V4 实现】；当前实现可以完成【版本协商、PING、剪贴板消息的构造与解析】，
这个方案适合【老版本 VMware 与已实现 vsock 之后的阶段】；它的边界是【宿主当前只认 vsock，
backdoor 上收不到事件】，后续想要【真正可用的双向剪贴板】，可以按【实现 VMCI 设备驱动 +
guest 侧监听 975/976】增量扩展，backdoor 通道保留作为回退路径，不用推翻现有代码。

### 5.4 下一阶段：VMCI / vsock

| 步骤 | 内容 | 验收 |
| --- | --- | --- |
| 1 | 探测 PCI `15AD:0740`，映射 BAR0，读 VMCI 能力寄存器 | 能打印设备版本与队列对数 |
| 2 | VMCI hypercall（`inl` 到 VMCI 端口或 MMIO 命令寄存器）分配 queue pair | 分配/回收成功，回环一条消息 |
| 3 | vsock 层：guest 监听 975（TCLO）与 976（RPCI），host 连接后收发 | 宿主 `GuestRpcSendTimedOut` 消失，`rx` 增长 |
| 4 | 把 `vmrpci` 的传输后端从 backdoor 切到 vsock（保留回退） | 剪贴板双向同步实测 |
| 5 | 拖拽：`dnd.transport` 解包、文件落盘到 SlyzFS | 从宿主拖一个文件进客户机 |


| 边界 | 现状 | 后续路线 |
| --- | --- | --- |
| 拖拽 / 剪贴板事件接收 | backdoor 上收不到宿主事件（宿主只认 vsock，见 §5.3） | 实现 VMCI/vsock 后在 975/976 上监听，见 §5.4 |
| 共享文件夹（HGFS） | 未实现。传统 HGFS 走 RPCI 文本命令，新版走 vsock | 若有 vsock，HGFS 与 DnD 共用同一通道；内核驱动 + 虚拟目录 `\\vmware-host\\` 的落点已由用户确认 |
| 仅绝对指针 | 无"光标形状由宿主提供"（VMware 的 cursor 更新需要额外协议） | 需要时从 vsock 的 tools 通道取光标位图 |
| 时间同步精度 | 秒级，按需写 RTC | 需要亚秒精度时用 EBX/ECX 的亚秒值校准 TSC 偏移，不影响现有接口 |

## 6. 构建与部署（本机）

```
# 1) 构建
.\build.ps1

# 2) 裸镜像转 VMware 磁盘
qemu-img convert -f raw -O vmdk build\saylter-ide.img build\vmware\saylter\saylter-ide.vmdk

# 3) 无界面启动（串口输出到 build\vmware\saylter\serial.log）
"E:\Program Files (x6)\VMware\VMware Workstation\vmrun.exe" -T ws start build\vmware\saylter\saylter.vmx nogui
```

> 本机 VMware Workstation 的安装路径是 `E:\Program Files (x6)\VMware\VMware Workstation\`
> （注意是 `x6`，不是 `x86`），注册表 `HKLM\SOFTWARE\WOW6432Node\VMware, Inc.\VMware Workstation`
> 的 `InstallPath` 可以确认。
>
> 重新部署前必须 `vmrun -T ws stop <vmx> hard` 并等 3 秒：VM 没完全退出就转换会得到
> 内容不一致的 vmdk，表现为启动早期随机 `[PM] EXCEPTION vector=0x08`（#DF）。

`.vmx` 里 `serial0.fileType = "file"`、`vmmouse.present = "TRUE"`、`tools.syncTime = "FALSE"`（时间同步由本实现负责，避免宿主与 guest 双写 RTC）。
