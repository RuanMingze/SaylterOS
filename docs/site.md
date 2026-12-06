# 静态网站服务（Pro 独占）

## 1. 目标与边界

为了解决【内网机器需要像 IIS 一样直接托管静态站点、又不能在 Ring3 服务里暴露任意文件系统】的约束，我们采用【Ring3 常驻服务 `sited` + 内核 FS 沙箱 `srv\www` + 内核侧 `site deploy`】的方案；当前实现可以完成【HTTP/1.1 的 GET/HEAD/OPTIONS、MIME、目录列表、404/403/405、目录跳转、目录/zip 一键发布】；这个方案适合【当前项目的单机内网规模】；它的边界是【只支持静态资源、明文 HTTP、目录列表条目上限 96、单文件解压上限 4MB、ZIP 总解压上限 256MB、不支持 Range/断点续传】；后续想要【HTTPS、Range、压缩传输、虚拟主机或多站点】，可以按【在 `sited` 内增加 TLS 与 Range 分支、在 `etc\site.cfg` 扩展 vhost 段、复用现有 `etc\remote.key` 的证书/密钥管理】增量扩展，不用推翻现有代码。

## 2. 配置

文件：`etc\site.cfg`

```ini
enabled=0          # 1 = 开机自动启动
port=80            # 默认 80，可改 8080 等
root=srv\www       # 站点根，必须在 srv 子树内
index=index.html   # 目录默认页
listing=1          # 无默认页时输出目录列表
```

首次开机会自动创建 `srv\www` 与默认关闭的配置文件。

## 3. 命令

```text
site status
site enable             # 写 enabled=1 并重启服务
site disable            # 写 enabled=0 并停止服务
site start | stop | restart
site deploy srv\upload\demo          # 目录：复制到 srv\www
site deploy srv\upload\site.zip      # ZIP：解压到 srv\www（store + DEFLATE）
```

`site` 只允许 root。发布源必须在 `srv` 子树内；ZIP 内的绝对路径、`..`、反斜杠/冒号/控制字符会被拒绝。

## 4. 请求处理

- 只接受 `GET`、`HEAD`、`OPTIONS`，其余返回 405 + `Allow`。
- URL 百分号解码后拒绝 `..`、反斜杠、冒号与控制字符，路径最终由内核 `fs_path_take` 再做一次沙箱与前缀校验。
- 目录请求缺少结尾 `/` 时返回 301；`/` 优先返回 `index`，不存在且 `listing=1` 时输出转义后的目录列表。
- 响应固定 `Connection: close`、`X-Content-Type-Options: nosniff`；文件按 8KB 分块发送。
- 请求头上限 4KB、等待上限 10 秒，目录列表单次最多 96 项。

## 5. 安全模型

- `sited` 由内核以 `PROC_CAP_NET | PROC_CAP_FS_SHARE` 加载，启动后 `SYS_SERVICE_BIND` 到 `srv\www`，只能访问站点根。
- 只有 `PROC_CAP_NET` 服务可以监听 80；内核按进程记录端口归属，`accept` 时校验连接槽的本地端口，服务之间不能串会话。
- 站点服务没有认证面，绑定后保留 uid 0（沙箱内读取）；WebDAV 有认证通道，绑定后仍会丢弃 root 凭证。
- 崩溃由内核 supervisor 2 秒退避重启，监听端口随进程销毁一并摘除。

## 6. 验证

```text
site enable
# 宿主机
curl -i http://<guest-ip>/
curl -i http://<guest-ip>/index.html
curl -i http://<guest-ip>/missing.html      # 404
curl -i http://<guest-ip>/%2e%2e/etc%2fsite.cfg   # 400/404，不会越权
```
