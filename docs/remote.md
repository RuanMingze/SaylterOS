# 远程控制（Pro）

SaylterOS-Pro 的远程控制由三部分组成：

1. **内核能力层**：只读屏幕映射、鼠标/键盘注入、kickall 计数、会话统计；
2. **Ring3 被控端 `rcd`**：TLS 1.3 PSK 服务端、画面采集与差分、输入处理；
3. **Windows C++ 客户端**：TLS 1.3 PSK 客户端、Direct2D 画面、自绘界面。

默认关闭。只有 `etc\remote.cfg` 中 `enabled=1` 且存在配对密钥时才会监听。

---

## 1. 为什么是 TLS 1.3 PSK，而不是证书

为了解决【内核没有 RSA/ECDSA 私钥签名能力，无法做标准 X.509 服务端】这一硬件/实现约束，我们采用 **TLS 1.3 PSK-only（`psk_dhe_ke`）**：

- 密码套件固定 `TLS_AES_128_GCM_SHA256`（0x1301）；
- 密钥交换固定 `secp256r1`（P-256），复用内核 `crypto.c` 的 ECDH；
- 使用 `pre_shared_key` 扩展与本项目客户端完成 binder 证明；
- 不发送 `Certificate` / `CertificateVerify`，不做 0-RTT，不做 HelloRetryRequest。

当前实现可以完成【握手、加密记录层、Finished 双向校验、应用数据全密文】。网络上不存在明文画面、明文输入或明文口令。

这个方案适合【单管理员、少量设备、内网或 VPN 环境】。它的边界是：

- 配对密钥是唯一身份凭证，泄露即等同于被控端控制权；
- 不支持第三方 TLS 客户端（浏览器/OpenSSL）直接连接；
- 没有证书链，因此不提供“服务器身份可公开验证”的属性。

后续想要【基于证书的双向认证】，可以按以下路线增量扩展，不用推翻现有记录层：

1. 在 `crypto.c` 增加 RSA/ECDSA **私钥**运算与自签证书生成；
2. 握手阶段在 PSK 之外增加 `Certificate` + `CertificateVerify`；
3. 客户端信任库导入被控端公钥指纹；
4. 记录层、密钥调度、帧协议保持不变。

---

## 2. 默认关闭与启用

### 2.1 配置

`etc\remote.cfg`：

```ini
enabled=0
port=8443
allow_input=1
max_fps=30
```

- `enabled`：0 = 不监听（默认）；1 = 允许远程控制；
- `port`：TLS 监听端口，1024..65535，默认 8443；
- `allow_input`：1 = 允许鼠标键盘注入；0 = 只观看；
- `max_fps`：画面帧率上限，1..60。

首次开机时，如果配置文件不存在，`shell` 会生成 `enabled=0` 的默认配置，并打印：

```
[Remote] disabled by default (etc\remote.cfg)
```

### 2.2 配对密钥

`etc\remote.key` 保存 32 字节 PSK 的 64 个十六进制字符。

- 只有在 `remote enable` 或 `remote rotate-key` 时才会生成；
- 文件权限沿用 SlyzFS 的 root 账户属性；
- 被控端启动阶段只允许读取 `etc\remote.cfg` 与 `etc\remote.key`，
  绑定共享目录之前不允许写任何文件，也读不到 `etc\shadow`。

### 2.3 命令

```
remote status        # 运行状态、pid、端口、enabled
remote enable        # 生成密钥（如缺失）、写 enabled=1、启动服务、显示配对码
remote disable       # 写 enabled=0、停止服务
remote start         # 启动（要求已有密钥）
remote stop          # 停止
remote restart       # 重启
remote kickall       # 断开当前所有远程会话
remote key           # 显示当前配对码
remote rotate-key    # 轮换密钥并重启服务
```

`remote enable` 输出的配对码示例：

```
remote: pairing key (paste into the Windows client):
  00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff
```

> 该示例只用于测试。正式部署请使用 `remote enable` 现场生成的值。

---

## 3. 架构

### 3.1 内核能力

只有内核加载的 `rcd` 服务镜像会拿到：

```c
PROC_CAP_NET | PROC_CAP_REMOTE
```

`PROC_CAP_REMOTE` 覆盖四项能力，普通应用即使猜到 syscall 号也会被 `EPERM` 拒绝：

| syscall | 作用 | 约束 |
|---|---|---|
| `SYS_SCREEN_MAP` | 只读映射 backbuffer | 仅 `PROC_CAP_REMOTE`；页面无写权限 |
| `SYS_INPUT_MOUSE` | 绝对坐标鼠标 + 按钮 + 滚轮 | 坐标夹到屏幕范围；按钮仅低 3 位 |
| `SYS_INPUT_KEY` | PS/2 Set 1 扫描码注入 | 拒绝 0 与 0x7F 以上；扩展键需要显式前缀 |
| `SYS_REMOTE_STAT` | 读取/上报会话状态 | 只能操作自己的统计结构 |
| `SYS_REMOTE_KICKALL` | 递增 kickall 计数 | 被控端在下一个调度点关闭会话 |

WebDAV 与远程控制可以同时监听：网络栈支持两个服务端端口（8080 与 8443），连接槽分别记录 `local_port`。

### 3.2 Ring3 被控端

`rcd` 是原生用户态程序（非 SlyzVM），源码位于：

- `src/user/rcd.c`：配置、会话、帧发送、输入、kickall；
- `src/user/remote_tls.c`：TLS 1.3 PSK 服务端；
- `src/user/rcd_screen.c`：backbuffer 采集、缩放、差分、RLE；
- `src/user/ring3_lib.h`：系统调用、堆、字符串、文件读取。

调度方式与 WebDAV 宿主一致：内核在 shell/GUI/登录的空闲点调用 `process_service_poll()`，远程服务优先获得时间片；服务内部用 `SYS_SERVICE_YIELD/WAIT` 把 CPU 还给内核。

### 3.3 Windows 客户端

`client/RuanftrixRemote/`：

- `main.cpp`：Win32 + Direct2D + DirectWrite，自绘标题栏、连接卡片、画面、状态栏；
- `remote_session.cpp`：后台网络线程、帧拼装、输入队列、统计；
- `tls13_client.cpp`：TLS 1.3 PSK 客户端，直接复用内核 `crypto.c`；
- `CMakeLists.txt` / `build.ps1`：两种构建方式。

客户端不使用系统 MessageBox、系统文件对话框等三大弹窗；所有状态、错误与提示都绘制在界面内。

---

## 4. 画面流

### 4.1 数据源

`SYS_SCREEN_MAP` 映射的是 **backbuffer**（GUI 每帧合成结果），不是 LFB：

- backbuffer 是系统内存，读取稳定且不会撕裂；
- 映射为只读页，被控端无法篡改本机画面；
- 源分辨率任意，服务端按最近邻缩放到 **1280×720**。

### 4.2 切片与差分

- 画面按 **32×32** 像素切片，网格 **40×23 = 920** 块；
- 最后一行 tile 的 720..735 行填 0，客户端只渲染 0..719；
- 每块计算 FNV-1a 哈希，与上一帧比较；
- 首帧发送全部 920 块，之后只发送变化块；
- 每块用 RLE 压缩（`uint16 run + uint32 BGRA`），纯色块通常 7 字节；
- 压缩后不小于原图时退回 RAW（4097 字节）。

### 4.3 帧协议

应用层报文头 16 字节（小端）：

```c
struct RrpHeader {
    uint32_t magic;   /* "RRP1" */
    uint8_t  type;
    uint8_t  flags;
    uint16_t length;
    uint32_t seq;
    uint32_t aux;
};
```

帧序列：

```
FRAME_BEGIN(aux=frame_id)
FRAME_TILE(aux=tile_index, seq=frame_id, payload=编码块) × N
FRAME_END(seq=变化块数, aux=frame_id)
```

每个 tile 是一条 TLS 记录，最大 4113 字节，远低于 16KB 记录上限。

### 4.4 性能边界

当前实现可以完成【30fps 的桌面观看与操作，局域网内典型带宽 0.1–3 Mbps（静态桌面）/ 10–40 Mbps（视频或滚动）】。

它适合【1280×720 及以下的被控端，或更高分辨率但变化区域较小的桌面】。边界是：

- 每帧仍要扫描 920 个 tile 做哈希，QEMU 软件模拟下会占用一个服务时间片；
- 不做运动估计、不做 WebP/H.264 编码；
- 不实现 UDP（用户明确要求），因此弱网下以 TCP 重传保证完整性，代价是延迟抖动。

后续想要【更低带宽/更低延迟】，可以按以下路线增量扩展：

1. 在 tile 差分之上增加“脏矩形合并”，减少 16 字节头开销；
2. 增加可选的 zlib/LZ4 块压缩（保持 TCP）；
3. 客户端增加解码缓存与丢帧策略；
4. 若未来允许 UDP，可在现有 RRP 之上增加 FEC 与拥塞控制，而不改 TLS 会话层。

---

## 5. 输入

### 5.1 鼠标

客户端发送屏幕绝对坐标：

```c
struct RrpMouseInput {
    int16_t x, y;
    uint8_t buttons;   /* bit0 左 / bit1 右 / bit2 中 */
    int8_t  wheel;
};
```

内核 `SYS_INPUT_MOUSE`：

- 坐标夹到 `[0, width-16] × [0, height-24]`（光标图片 16×24）；
- 与本地硬件鼠标事件在 `gui_mouse_update()` 内合并，点击/释放边沿语义一致；
- 滚轮通过 `ps2_mouse_post_event` 注入。

### 5.2 键盘

客户端把 Windows 虚拟键转换为 PS/2 Set 1 扫描码：

- `MapVirtualKeyW(vk, MAPVK_VK_TO_VSC)`；
- 扩展键（方向键、Insert/Delete/Home/End/PageUp/PageDown、右 Ctrl/Alt、小键盘除号、NumLock、PrintScreen、菜单键）带 `extended=1`；
- 服务端 `kb_inject_scancode` 先写 `0xE0` 前缀，再写按下码或 `0x80 | scancode`。

注入与 USB HID 键盘共用同一个环形缓冲，因此 TTY、shell、GUI 输入法、快捷键的行为保持一致。

### 5.3 观看模式

`allow_input=0` 时，`rcd` 仍发送画面，但丢弃 `INPUT_MOUSE` / `INPUT_KEY`。适合演示与只读运维。

---

## 6. kickall

被控端本地执行：

```
remote kickall
```

流程：

1. `shell` 调用 `process_remote_kickall()`，递增内核计数器；
2. `rcd` 在下一个调度点通过 `SYS_REMOTE_STAT` 观察到 `kick_seq` 变化；
3. 向当前会话发送 `DISCONNECT(reason=RRP_CLOSE_KICKED)`；
4. 关闭 TLS 会话与 TCP 连接；
5. 客户端状态栏显示“disconnected by remote kickall”。

单会话模型下，kickall 等价于“踢掉当前控制端”。会话统计中的 `kicked` 字段保留累计次数。

---

## 7. 网络安全边界

为了避免服务进程变成通用网络跳板，做了以下约束：

- `rcd` 只拥有 `PROC_CAP_NET | PROC_CAP_REMOTE`，没有 `PROC_CAP_FS_SHARE`、没有 `PROC_CAP_AUTH`；
- 启动阶段 FS 白名单只有 `etc\remote.cfg`、`etc\remote.key`，且只读；
- 监听端口必须 1024..65535；
- 单会话串行：已有控制端时不接受新会话；
- 监听端口带所有者记录：同一端口只能由同一进程重复监听，另一个服务无法抢占；连接槽在 accept 时校验 `local_port` 归属；
- SYN 每秒最多 32 个；已建立连接收到盲 SYN 只回 ACK，不会被伪造 SYN 打断；
- 配对密钥写入后 chmod 0600，`remote` 命令只允许 root；
- 会话结束时复位 Shift/Ctrl/Alt 与扩展键前缀，避免残留修饰键影响本地输入；
- ClientHello 必须同时满足：`TLS_AES_128_GCM_SHA256`、`supported_versions=1.3`、`psk_dhe_ke`、P-256 key_share、PSK identity 与 binder 校验；
- 记录层拒绝非 `application_data` 的外层类型（除握手期的 `change_cipher_spec`）；
- AES-GCM 解密先验证 tag 再写明文；
- 会话失败会关闭 TCP，并由 supervisor 重新加载被控端（2 秒退避）；
- 被控端崩溃只杀死自身进程，内核、shell、GUI 与 WebDAV 不受影响。

后续想要【审计日志/失败封禁/多管理员分级】，可以按以下路线增量扩展：

1. `rcd` 在认证失败时写 `system\logs\remote.log`；
2. 内核记录来源 IP 的失败次数，超过阈值临时拒绝；
3. 配置增加 `allow_from=` CIDR 白名单；
4. 密钥文件增加多 identity 与权限位。

---

## 8. 构建与运行

### 8.1 内核与镜像

```powershell
cd D:\Desktop\Ruanftrix\SaylterOS-pro
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

构建会：

1. 编译 `rcd.c` / `remote_tls.c` / `rcd_screen.c` / `crypto.c`；
2. 链接到 `USER_BASE`（0x400000000000）；
3. 加 40 字节 `SaylterServiceHeader`；
4. 以 `rcd_blob` 嵌入内核；
5. 生成 `build\saylter-ide.img` 与安装镜像。

### 8.2 Windows 客户端

```powershell
cd D:\Desktop\Ruanftrix\SaylterOS-pro\client\RuanftrixRemote
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

产出 `build\RuanftrixRemote.exe`。也支持 CMake：

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build --config Release
```

客户端要求 Windows 10/11（Direct2D / DirectWrite 系统组件）。

### 8.3 首次连接

1. 被控端 TTY 登录 root；
2. 执行 `remote enable`；
3. 记下配对码；
4. Windows 客户端输入 `IP:8443` 与配对码；
5. 点击“连接”；
6. 状态变为“已连接”，画面出现后即可操作。

QEMU 测试时通过 `hostfwd` 映射端口，例如：

```powershell
qemu-system-x86_64 ... -netdev user,id=n0,hostfwd=tcp::18443-:8443
```

客户端连接 `127.0.0.1:18443`。

---

## 9. 验证记录

在 QEMU（`pc` / `qemu64` / 256MB / `-snapshot`）上完成的端到端验证：

- TLS 1.3 PSK 握手成功，客户端验证 server Finished，服务端验证 client Finished；
- `HELLO_ACK` 返回源屏幕 1600×900、协议画面 1280×720、网格 40×23；
- 首帧 920 个 tile 全部到达；
- 连续 70–179 帧差分正常，RTT 78–203ms；
- 键盘注入完成 TTY 登录（`Welcome, root (uid 0)`）；
- shell 执行 `remote kickall`，客户端收到 `DISCONNECT(reason=1)`；
- 默认关闭状态下，客户端无法完成握手；
- WebDAV 与远程控制可同时监听（8080 / 8443），互不打断会话。

---

## 10. 已知边界与扩展路线

| 能力 | 当前实现 | 边界 | 增量扩展 |
|---|---|---|---|
| 传输 | TLS 1.3 PSK over TCP | 无 UDP、无 0-RTT | RRP 上层加 FEC/拥塞控制 |
| 身份 | 32 字节 PSK | 无证书链 | 增加私钥签名与证书握手 |
| 画面 | 1280×720 BGRA + tile 差分 + RLE | 无视频编码 | 增加 LZ4/zlib 与脏矩形合并 |
| 输入 | 鼠标绝对坐标 + PSK 扫描码 | 无剪贴板/文件传输 | 增加 RRP 消息类型与分块传输 |
| 会话 | 单控制端串行 | 不支持并发观看 | 连接池按 `session_id` 隔离 |
| 审计 | 串口日志 + 状态统计 | 无持久化审计 | 写 `system\logs\remote.log` |
| 加密随机源 | RDRAND + TSC 混合 | QEMU TCG 无 RDRAND 时熵较低 | 增加 virtio-rng / 启动熵池 |

---

## 11. 文件清单

| 文件 | 作用 |
|---|---|
| `src/include/remote_proto.h` | 三端共享的帧协议、配置与状态结构 |
| `src/user/rcd.c` | 被控端主循环 |
| `src/user/remote_tls.c` | TLS 1.3 PSK 服务端 |
| `src/user/remote_tls.h` | 服务端会话结构 |
| `src/user/rcd_screen.c` | 画面采集/缩放/差分/RLE |
| `src/user/rcd_screen.h` | 画面采集接口 |
| `src/user/ring3_lib.h` | Ring3 运行时 |
| `src/user/rcd.ld` | 用户态链接脚本 |
| `src/kernel/process.c` | 远程 syscall、多服务 supervisor |
| `src/kernel/process.h` | `PROC_CAP_REMOTE`、远程服务 API |
| `src/kernel/keyboard.c` | `kb_inject_scancode` |
| `src/kernel/gui_core.c` | `gui_inject_mouse_abs` |
| `src/kernel/net.c` | 双监听端口 |
| `src/kernel/shell.c` | `remote` 命令与开机引导 |
| `client/RuanftrixRemote/` | Windows C++ 客户端 |
| `docs/remote.md` | 本文档 |
