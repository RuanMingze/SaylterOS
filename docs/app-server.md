# SaylterOS 应用服务器搭建与发布规范

本文是 SlyzFRun 应用商店服务端的唯一口径：目录怎么放、`index.json`
怎么写、文件怎么传、客户端有哪些硬边界。任何发布脚本与文档都必须与
本文一致。

---

## 1. 服务器需要提供什么

只需要一个**静态 HTTPS 目录**，不需要任何后端接口：

```
https://<your-host>/apps/index.json
https://<your-host>/apps/<id>.slyz
```

- 任意对象存储（Backblaze B2、S3 兼容、阿里云 OSS、腾讯云 COS）都可以；
- 任意静态 Web 服务器（Nginx、Caddy）也可以；
- 客户端只发 GET，不带 Cookie、不带查询串、不带自定义头。

Mini 默认清单地址是：

```
https://saylter-storage.ruanftrix.cn/apps/index.json
```

设备端也可以在 SlyzFRun 的 URL 输入框里改成任意地址。

---

## 2. 目录约定

把下面这一组文件原样上传到 `/apps/` 下：

```
apps/
├── index.json
├── vendor-demo.slyz
├── vendor-guiwin.slyz
└── vendor-hello.slyz
```

`index.json` 与 `.slyz` **必须位于同一目录**，因为清单里的 `url`
默认写成相对文件名。这样整套文件可以搬到任何域名/任何前缀，不用改清单。

---

## 3. index.json 格式

```json
{
  "format": 1,
  "apps": [
    {
      "id": "vendor-demo",
      "name": "Remote Vendor Demo",
      "version": "1.0.0",
      "size": 4367,
      "url": "vendor-demo.slyz"
    }
  ]
}
```

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `format` | 整数 | 是 | 当前固定为 `1`，客户端据此判断清单版本 |
| `apps` | 数组 | 是 | 最多 24 项，超出部分被忽略 |
| `apps[].id` | 字符串 | 是 | 应用唯一标识，只允许 `A-Z a-z 0-9 . - _`，长度 < 40 |
| `apps[].name` | 字符串 | 否 | 列表显示名，最多 63 字节；为空时显示 `id` |
| `apps[].version` | 字符串 | 否 | 显示用版本号，最多 15 字节 |
| `apps[].size` | 整数 | 否 | 文件字节数；`>0` 时客户端做严格校验，`0` 表示不校验 |
| `apps[].url` | 字符串 | 是 | `.slyz` 地址，支持三种写法（见下） |

### 3.1 url 的三种写法

| 写法 | 示例 | 客户端解析结果 |
|---|---|---|
| 绝对地址 | `https://cdn.example.com/apps/a.slyz` | 原样使用 |
| 根相对 | `/apps/a.slyz` | 取清单 URL 的 `scheme://host` 拼接 |
| 同目录相对 | `a.slyz` | 取清单 URL 所在目录拼接 |

推荐同目录相对写法：换域名、换前缀时清单不用改。

### 3.2 id 与文件名的关系

下载保存路径固定为 `system\apps\<id>.slyz`，与 `url` 的文件名无关。
因此：

- `id` 一旦发布就不要改，否则会变成另一个应用；
- 同一个 `id` 重复下载会覆盖本地文件；
- 已知的内置应用名（`calc`、`settings`、`taskmgr`、`files`、`media`）
  会复用对应窗口；其它 `id` 使用通用 Slyz 窗口。

---

## 4. 发布流程

1. 用 `slyz3c` 编译：

   ```powershell
   build\slyz3c.exe compile src\vendor-demo.slyz3 -o upload\vendor-demo.slyz
   ```

2. 取实际字节数，写进 `index.json` 的 `size`：

   ```powershell
   (Get-Item upload\vendor-demo.slyz).Length
   ```

3. **先上传 `.slyz`，最后上传 `index.json`**。
   这样设备端永远不会拿到"清单里有、文件还没有"的中间状态。

4. 上传后自检：

   ```powershell
   curl.exe -I https://<host>/apps/index.json
   curl.exe -I https://<host>/apps/vendor-demo.slyz
   ```

   两者都必须是 `200`，且 `Content-Length` 与 `size` 一致。

### 4.1 Backblaze B2 示例

```powershell
b2 account authorize <keyId> <appKey>
b2 bucket create saylter-apps allPrivate
b2 file upload saylter-apps upload\vendor-demo.slyz apps/vendor-demo.slyz
b2 file upload saylter-apps upload\index.json        apps/index.json
```

如果桶是私有的，需要额外配置公开下载域名与授权；SlyzFRun 不会带
任何鉴权头，**清单与文件必须允许匿名 GET**。

### 4.2 S3 兼容 / OSS / COS

用 `rclone copy upload\ remote:saylter-apps/apps/` 即可。
注意不要开启会改写响应的功能（例如自动 gzip、重定向到登录页）。

### 4.3 Nginx

```nginx
location /apps/ {
    root /srv/saylter;
    autoindex off;
    types {
        application/json      json;
        application/octet-stream slyz;
    }
    add_header Cache-Control "public, max-age=300";
}
```

`index.json` 建议 5 分钟缓存或 `no-cache`；`.slyz` 可以长缓存，
但文件名里应带版本（例如 `vendor-demo-100.slyz`），否则覆盖后
CDN 可能继续发旧文件。

---

## 5. 客户端硬边界（发布前必须知道）

| 约束 | 数值/行为 | 影响 |
|---|---|---|
| 单文件上限 | 256 KB（262144 字节缓冲） | 超过会报 `app exceeds 256 KB` |
| 清单项数 | 24 | 超出静默忽略 |
| HTTP 重定向 | **不跟随** | 301/302 会直接失败；不要用会跳转的短链 |
| HTTP 认证 | 不支持 | 必须是匿名可读 |
| 断点续传 | 不支持 | 大文件不要用当前版本分发 |
| 压缩传输 | 不发 `Accept-Encoding` | 服务器不要强制 gzip |
| TLS | 校验公共 CA | 必须使用公共 CA 签发的证书，不能自签 |
| 下载期间 UI | 暂停并先刷状态行 | 属于同步网络实现，非卡死 |

内置根证书位于镜像的 `system\certs\ca.pem`（118 个公共根），
Let's Encrypt、DigiCert 等主流 CA 均可通过校验。

---

## 6. 设备端验证步骤

1. 开机进入 SlyzFRun（Mini 默认窗口）；
2. 确认 URL 为 `https://<host>/apps/index.json`；
3. 按回车或点 `Fetch`；
4. 状态行应显示 `<N> app(s) available`，列表出现应用名/版本/大小；
5. 按 `↓` 选中第一项，回车；状态行经过 `Downloading ...` 后应用全屏运行；
6. 再次打开 SlyzFRun，文件已保存在 `system\apps\<id>.slyz`。

屏幕键盘：点屏幕右侧中部的把手展开，再点一次收回；`123` 切换符号页，
`Shift` 切换大小写，方向键可直接操作列表。

---

## 7. 故障排查

| 现象 | 原因 | 处理 |
|---|---|---|
| `connect failed` | 域名解析失败或端口不可达 | 检查 DNS/A 记录与 443 |
| `TLS handshake failed` | 协议/套件不兼容 | 使用 TLS 1.2+、常规 RSA/ECDSA 证书 |
| `TLS verify failed` | 自签或链不完整 | 换公共 CA 证书，补全中间证书 |
| `HTTP 404` | 路径错或文件未上传 | 核对 `/apps/` 前缀与大小写 |
| `HTTP 301/302` | 地址发生跳转 | 直接使用最终地址 |
| `invalid index.json` | JSON 语法错/缺 `apps` | 用 `ConvertFrom-Json` 先校验 |
| `size mismatch` | `size` 与实际字节数不一致 | 重新取文件长度 |
| `not a Slyz program` | 上传了源码或压缩包 | 只上传 `slyz3c` 编译产物 |
| 列表为空 | `apps` 为空或 `id/url` 缺失 | 至少保证 `id` 与 `url` 非空 |

---

## 8. 当前实现边界与扩展路线

为了解决【嵌入式设备内存与实现复杂度约束】，我们采用【静态清单 +
单文件整体下载 + 公共 CA 校验】；当前实现可以完成【从厂商服务器获取
清单、按需下载并立即运行 .slyz】，这个方案适合【当前 Mini 应用体量
（单文件远小于 256 KB）】；它的边界是【不支持断点续传、分块流式下载、
签名校验与多级清单】，后续想要【大文件分发 / 灰度 / 完整性校验】，
可以按【Range 流式写入 → 清单增加 sha256 与最低系统版本 → 清单签名】
增量扩展，不用推翻现有协议。
