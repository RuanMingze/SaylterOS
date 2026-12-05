# Ring3 WebDAV 服务

## 1. 定位

WebDAV 是 SaylterOS Pro 的内置文件共享服务。协议栈运行在 **Ring3
用户态**：HTTP 解析、Basic 认证、XML 生成、路径解码与 LOCK 表都在
SlyzVM3 里执行；内核只提供经过校验的 TCP 服务端、文件系统与账户
校验等最小能力。

这样做的直接收益是故障隔离：HTTP/DAV 解析出错、VM 越界、内存耗尽
只会让 `webdavd` 进程被杀死或重启，shell、GUI 与内核继续运行。

## 2. 组件与启动链

```
shell_main
  └─ webdav_service_bootstrap()        # 建目录、写默认配置
       └─ process_service_start_embedded("webdavd")
            ├─ 解析内嵌 slyzd 镜像（SaylterServiceHeader）
            ├─ process_create + process_load_image + BSS 清零
            ├─ 授予 PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_AUTH
            └─ 注册为常驻服务进程
                 │
                 ├─ shell/GUI/登录空闲时 process_service_poll()
                 │    └─ 进入 Ring3，执行一个时间片
                 └─ SlyzVM3 执行 system\apps\webdav.slyz3
                      ├─ auth.basic(Authorization)
                      ├─ fs.stat / fs.open / fs.read_fd / fs.write_fd
                      └─ net.accept / net.recv / net.send
```

- 宿主程序 `slyzd` 随内核镜像编译（`src/user/slyzd.c` + `src/kernel/slyzvm3.c`），
  只有约 37 KB。
- WebDAV 程序本身是 SlyzFS 上的独立文件
  `system\apps\webdav.slyz3`，由宿主通过 FS syscall 读取；换版本只需替换
  该文件，不必重新编译宿主。
- 服务崩溃后内核 supervisor 在 2 秒后重新加载；连续失败不会影响系统。

## 3. 内核 syscall 面

ABI 定义在 `src/include/saylter_syscall.h`，用户程序只能通过
`int 0x80` 调用：

| 编号 | 名称 | 说明 |
|---|---|---|
| 13 / 14 | `SYS_SERVICE_YIELD` / `WAIT` | 服务让出 CPU；WAIT 指定毫秒后唤醒 |
| 16 | `SYS_AUTH_BASIC` | 解析 Basic 头、校验口令，返回 uid |
| 17 | `SYS_FS_SETUID` | 只能切到最近认证成功的 uid，或 0xFFFF 丢弃凭证 |
| 18 | `SYS_SERVICE_BIND` | 绑定共享目录沙箱，同时丢弃 root 凭证 |
| 20-30 | `SYS_FS_*` | open/read/write/seek/close/stat/list/mkdir/rmdir/remove/rename |
| 40-45 | `SYS_NET_*` | listen/accept/recv/send/close/peer |

文件路径在进入 SlyzFS 之前逐段检查：拒绝 `..`、`.`、NUL、反斜杠、
控制字符与超长段；绑定沙箱后只允许 `srv\webdav` 及其子路径。

## 4. 常驻服务调度

现有 Ring3 调度原本是“一批进程跑完再回内核”。常驻服务需要长期存活，
因此新增 `process_service_poll()`：

- 内核在 shell 读行、登录等待、GUI 帧循环的空闲点调用；
- 用一个时间片进入服务进程，`SYS_SERVICE_YIELD/WAIT` 或定时器到期
  时通过 `process_abort_to_kernel` 回到内核；
- 恢复时使用 `process_enter_frame`，从保存的 `ctx` 重建完整寄存器帧，
  不会重新从入口执行；
- 只有 BSP 调用，避免与前台批处理进程争用同一个调度上下文。

## 5. 配置

`etc\webdav.cfg`（首次启动自动创建）：

```ini
# enabled: 1 = 开机自动启动，0 = 关闭
# port: 监听端口（1024..65535）
# share: 共享目录，必须位于 srv 子树内
enabled=1
port=8080
share=srv\webdav
```

修改后执行 `webdav restart`（TTY）或在 GUI 终端执行同一命令。

## 6. 客户端挂载

Windows 资源管理器：

```text
\\<虚拟机 IP>@8080\DavWWWRoot\
```

macOS Finder：`前往 → 连接服务器 → http://<IP>:8080/`。

rclone：

```ini
[os]
type = webdav
url = http://<IP>:8080/
vendor = other
user = root
pass = <在 TTY 里用 passwd root 设置的口令>
```

QEMU 测试时把宿主端口转发到 8080：

```powershell
-netdev user,id=n0,hostfwd=tcp::18080-:8080
curl -u root:口令 http://127.0.0.1:18080/
```

## 7. 支持的方法

`OPTIONS`、`GET`、`HEAD`、`PUT`、`DELETE`、`PROPFIND`（Depth 0/1）、
`PROPPATCH`（只读属性返回 403）、`MKCOL`、`MOVE`、`COPY`、`LOCK`、
`UNLOCK`。

- 所有响应 `Connection: close`，一个连接服务一个请求；
- `LOCK` 是内存排他写锁，默认 1 小时过期，最多 16 个；
- 目录 `DELETE/MOVE/COPY` 递归执行，深度上限 8，单目录最多 64 项；
- `PROPFIND` 单目录最多返回 190 项，超过返回 507；
- 受 SlyzFS 保护位约束的文件不能覆盖或删除。

## 8. 安全边界

**Basic Auth 在 HTTP 上是 base64 明文。** 默认只适合可信内网；不要把
8080 直接暴露到公网。后续可以按路线加入 TLS 与服务端证书。

- `root` 空密码账户被 WebDAV 明确拒绝，必须先用 `passwd root` 设置口令；
- 每次请求验证成功后，内核把进程的文件凭证切到该 uid，失败则切到
  0xFFFF（后续 FS 调用一律 EACCES）；
- 同一 IP 连续 5 次认证失败会锁定 30 秒；
- 服务进程没有执行 shell、修改系统配置、读取 `etc\shadow` 的能力；
- 路径解码拒绝编码斜杠、反斜杠与 `..`，不会逃出共享目录。

## 9. 当前边界与扩展路线

为了解决【裸金属内核里做文件共享、又不能把协议解析放进 Ring0 的
可靠性约束】，我们采用【SlyzVM3 用户态服务 + 最小 syscall 能力面】；
当前实现可以完成【浏览器/资源管理器挂载、列举、上传、下载、改名、
复制、删除与排他锁】，这个方案适合【当前单共享目录、少量并发挂载的
项目规模】；它的边界是【只支持 HTTP、PROPFIND 不返回死属性、单请求
串行处理、共享目录固定为 srv 子树】，后续想要【HTTPS、多共享目录、
死属性持久化、并发连接池与更大的目录列举】，可以按【TLS 由 Ring3
加一层 tls.c → 配置解析支持多个 share → PROPFIND 分页/流式输出 →
服务进程多实例】增量扩展，不用推翻现有 ABI 与协议实现。

## 10. 故障排查

| 现象 | 检查 |
|---|---|
| `webdav status` 显示 stopped | `etc\webdav.cfg` 的 enabled / port / share |
| 401 | 是否执行过 `passwd root`；口令不要为空 |
| 403 `propfind-finite-depth` | 客户端未发 `Depth: 0/1` |
| 423 | 资源被 LOCK，先 `UNLOCK` 或带 `If: (<token>)` |
| 507 | 目录项超过 190/64，或磁盘空间不足 |
| 服务反复重启 | 串口日志中的 `[slyzd]` / `[webdav]` 行 |
