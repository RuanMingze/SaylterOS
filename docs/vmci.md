# VMCI 设备驱动（vsock 的物理地基）

> 状态：**阶段 1（控制面 datagram）已实现并在 VMware Workstation 17.5 实测通过**；
> **阶段 2（backdoor 事件通道）已把时序钉死到源码级，但宿主仍未放行 guest→host 结果，
> 详见 §5，下一步转 vsock**。
> 代码：[vmci.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmci.c)、[vmci.h](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmci.h)、
> [vmrpci.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmrpci.c)、[vmdnd.c](file:///d:/Desktop/Ruanftrix/SaylterOS/src/kernel/vmdnd.c)
> 参考源码：`third_party/linux-vmw_vmci/`（Linux 主线 drivers/misc/vmw_vmci 全量）、
> `third_party/open-vm-tools/open-vm-tools/lib/include/vmci_defs.h`

## 1. 为什么必须做 VMCI

为了解决【宿主向客户机投递拖拽/剪贴板事件】这个约束，我们采用【backdoor 双通道 + DnDCP V4】
（见 `docs/vmguest.md` §5）；当前实现可以完成【版本协商、PING、剪贴板报文构造与解析】，
这个方案适合【协议层验证】；它的边界是【宿主根本不往 backdoor 队列里放事件】，
后续想要【真正可用的双向剪贴板】，可以按【VMCI 设备 + vsock 监听 975/976】增量扩展，
backdoor 通道保留作为回退，不用推翻现有代码。

实测证据（`vmware.log`，启用 VMCI 前）：

```
VSOCKPROXY: No vmci device present.
VMCIDatagram: Attempt to create handle (14) with no device
GuestRpcSendTimedOut: message to toolbox-dnd timed out.
```

宿主在 guest 没有 VMCI 设备时，连 vsocket 都建不起来，`toolbox-dnd` 的消息只能判超时。

## 2. 设备与协议（全部来自源码，不凭记忆）

| 项 | 值 | 出处 |
| --- | --- | --- |
| PCI ID | `15AD:0740` | `vmci_guest.c:31` |
| 寄存器基址 | BAR0（IO 空间时是端口号） | `vmci_guest.c:102-115` |
| CONTROL / ICR / IMR | `0x04` / `0x08` / `0x0C` | `vmci_defs.h:44-46` |
| DATA_OUT / DATA_IN | `0x10` / `0x14` | `vmci_defs.h:47-48` |
| CAPS | `0x18` | `vmci_defs.h:49` |
| RESULT_LOW / HIGH | `0x1C` / `0x20` | `vmci_defs.h:50-51` |
| datagram 头 | `{u32 dst_cid, dst_res, src_cid, src_res; u64 payload_size}` = 24 字节 | `vmw_vmci_defs.h:518` |
| datagram 上限 | `17 * 4096` = 69632 字节 | `vmw_vmci_defs.h:538` |
| 发送 | `rep outsb` 到 `DATA_OUT`，再读 `RESULT_LOW` | `vmci_guest.c:180-183` |
| 接收 | `rep insb` 从 `DATA_IN` 读一页，按 8 字节对齐步进，遇到 `dst_res == INVALID` 结束 | `vmci_guest.c:305-420` |
| hypervisor 上下文 | `cid = 0` | `vmci_defs.h:296` |
| 取本机 cid | 发 datagram 到 `{0, VMCI_GET_CONTEXT_ID=1}`，返回值即 cid | `vmci_guest.c:88-100` |
| 能力检查 | 发 datagram 到 `{0, VMCI_RESOURCES_QUERY=0}`，返回 `0x01` 表示支持 | `vmci_guest.c:258-290` |

**踩过的坑（第一个真机上就撞上的）**：资源查询的 payload 不是两个 u32，而是
`struct vmci_resource_query_msg { u32 num_resources; u32 _padding; u32 resources[1]; }`
（`vmw_vmci_defs.h:612`）。少发 `_padding` 那 4 个字节，宿主直接判报文非法，
表现为 `[VMCI] unavailable: resources-query failed`——设备明明在，能力检查却失败。

## 3. 实测结果

串口（`build\vmware\saylter\serial.log`）：

```
[VMCI] device ready: context 0xFD70BF3 caps 0x8000003C
```

宿主日志（同一个 boot）：

```
HgfsChannelActivateChannel: HGFS [vmci] channel ACTIVATED.
GuestRpc: Successfully created RPCI listening socket.
GuestRpc: Using vsocket for TCLO messaging is disabled.
DnDCP: set guest controllers to version 4
GuestRpcSendTimedOut: message to toolbox-dnd timed out.
```

读法：

- **VMCI 设备与 hypercall 完全可用**：能力检查、取 context id 都成功。
- 宿主侧 HGFS 的 vmci 通道已激活，并且**创建了 RPCI listening socket**（vsock 976 的服务端）。
- `Using vsocket for TCLO messaging is disabled`：宿主当前把 host→guest 命令投递仍放在
  backdoor 上，没有走 vsock。
- 但 `GuestRpcSendTimedOut` **仍然出现**，我们两条 backdoor 通道（RPCI id 0、TCLO id 1）
  都在 5ms 级别轮询，`rx` 仍是 0。**这是下一步要解开的唯一谜题**：
  宿主声称走 backdoor，消息却没进任何一条我们打开的通道。

## 4. vmx 配置（少一项设备就不出现）

沿用 `E:\文档\Virtual Machines\Ubuntu x64\Ubuntu x64.vmx` 的可用组合：

```
virtualHW.version = "21"
guestOS = "ubuntu-64"
vmci0.present = "TRUE"
vmci0.id = "265751539"
pciBridge0.present = "TRUE"
hpet0.present = "TRUE"
```

之前用 `virtualHW.version = "20"` + `guestOS = "other"` + 负数 `vmci0.id` 时，VMX 直接打印
`VSOCKPROXY: No vmci device present.`，设备根本不创建。

**注意**：VMware 在每次关机时会重写 `.vmx`，把它认为无效的项删掉。改完配置后要确认它还在，
再做磁盘转换与启动。

## 5. backdoor 事件通道：实测结论（2026-12-20）

为了解决【宿主只肯把消息投给"正在取消息"的 guest】这个约束，我们采用
【先 RECVSIZE、发送前留间隔、reset 不回结果】的时序；当前实现可以完成
【通道打开、reset 握手、宿主按 40~50ms 的节奏重投 reset、心跳空包有 50%
被接受】；这个方案适合【把协议层钉死在源码上做真机对照】；它的边界是
【宿主始终没有放行 guest→host 的任何结果字节，`[DND] 5s diag` 的 rx 恒为 0】，
后续想要【真正可用的双向剪贴板】，可以按【vsock 975/976 + queue pair】增量扩展，
backdoor 侧这些时序代码保留为回退路径，不用推翻。

### 5.1 已经确证的事实（不是推测）

| 事实 | 证据 |
| --- | --- |
| 宿主投递的第一条命令是 `reset`（5 字节、无尾 NUL） | `[TCLO] rx 5 bytes "reset"` |
| 在 guest 取走 reset 之前发任何东西都会被判协议错 | `GuestRpc: Channel 1, protocol error: the guest application was expected to fetch VMware Workstation's reset rpc before sending any result` |
| 回 `"ATR toolbox-dnd"` 正文（`rpcChannel.c:238` 的写法）被拒 | `[RPCI] hb send status 0x0 (chan 0, size 15)` |
| 回空结果（0 字节）的 `SENDSIZE` 也被拒 | `[RPCI] send-size status 0x0 (chan 0, size 0, hb 0)` |
| 与接收相隔约 20ms 的同一条空 `SENDSIZE` 被接受 | `[RPCI] send-size status 0x81 (chan 0, size 0, hb 1)` |
| 与通道号无关：TCLO 拿 0 号或 1 号结果一样 | 两种打开顺序都实测过 |
| 低带宽分片在宿主置 HB 位后会被拒 | `[TCLO] ATR send failed: host rejected send-payload` |
| RPCI 请求通道完全正常（同为 HB 发送） | `[RPCI] host acknowledged self-test`，以及 `vmguest rpc` 能拿到宿主回复 |

### 5.2 由此得到的实现规则

1. **打开 TCLO 之后什么都不发**，等宿主投 reset（`vmrpci_open`）。
2. **reset 不回复**：reset 的"应答"是下一次 RECVSIZE（ATR），不是一条结果消息。
3. **发送前留间隔**：距上次成功接收不足 `RPCI_EVT_TX_GAP_MS`(10ms) 时不发。
4. **不做低带宽回退**：宿主置了 `MESSAGE_STATUS_HB` 就只认高带宽一次性发送。
5. **心跳空包 20ms 一次**，它既是"我还在"的声明，也是 ATR。

### 5.3 仍未解开的点

`GuestRpc: Channel N, protocol error: expected an ATR from the guest application`
在每次 reset 之后都会出现，即使 guest 已经按上面四条把能做的都做了。
说明宿主在 backdoor 通道上等待的"ATR"还有一层我们没有复现的约定
（open-vm-tools 的 `RpcInLoop` 是先 `RpcInSend(in, 0)` 再 `Message_Receive`，
两者的差别只在"谁先谁后"这一点上，而我们已经两种顺序都试过）。
**结论：这条路的继续投入产出比很低，转到 vsock。**

## 6. 下一步（按顺序）

| 步骤 | 内容 | 验收 |
| --- | --- | --- |
| 1 | vsock 客户端：guest 连宿主 976（RPCI listening socket）/975（TCLO） | 能通过 socket 拿到宿主应答 |
| 2 | queue pair 分配（`VMCI_QUEUEPAIR_ALLOC=10`）与通知位图、doorbell（`VMCI_DOORBELL_LINK=3`/`NOTIFY=5`） | 分配成功，回环一条数据 |
| 3 | 把 `vmrpci` 的传输后端切到 vsock（保留 backdoor 回退） | 剪贴板双向同步 |
| 4 | 拖拽：`dnd.transport` 解包 + 文件落盘 SlyzFS | 从宿主拖一个文件进客户机 |

客户机侧的剪贴板入口已经接好，不依赖宿主也能用：
`Ctrl+Shift+C` / `Ctrl+Ins` 复制当前命令行，`Ctrl+Shift+V` / `Shift+Ins` 粘贴
（换行会折成空格，避免粘贴多行文本时连跑多条命令）。

## 7. 构建与测试（本机）

```
.\build.ps1
vmrun -T ws stop build\vmware\saylter\saylter.vmx hard   # 必须等 3 秒
qemu-img convert -f raw -O vmdk build\saylter-ide.img build\vmware\saylter\saylter-ide.vmdk
vmrun -T ws start build\vmware\saylter\saylter.vmx nogui
# 串口输出：build\vmware\saylter\serial.log；宿主日志：build\vmware\saylter\vmware.log
```

内置诊断命令：`vmci`（设备状态/上下文/能力/计数）、`vmci test`（重发 get-context-id）、
`vmguest rpc <命令>`（backdoor RPCI）、`clip`（系统剪贴板与 DnD 状态）。
