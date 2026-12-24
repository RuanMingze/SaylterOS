# SaylterOS SNS（通知推送服务）

> **状态：已部署（2026-12-21）。** 线上地址 <https://sns.ruanftrix.cn>（自定义域名，
> Cloudflare 自动签发证书），D1 库 `saylter-sns`（region WNAM），cron `17 3 * * *`，`SNS_ENV=production`。
> 部署与端到端验证记录见文末「部署记录」。

对应 `todo.md` 的 **T2 通知系统**。SNS 是可选组件：SaylterOS 不接 SNS 也能发本地通知。

## 目录

```
services/sns/
├── wrangler.jsonc          Worker 配置（D1 绑定、cron、可观测性）
├── migrations/0001_init.sql D1 建表
├── src/
│   ├── index.ts            路由与 handler，默认导出 fetch / scheduled
│   ├── validate.ts         请求体解析与校验（所有边界都在这）
│   ├── store.ts            D1 访问层（SQL 只出现在这里）
│   ├── auth.ts             常数时间比较、随机 token
│   ├── http.ts             统一 JSON 响应 / 错误格式
│   └── log.ts              结构化日志（不打印完整 token）
├── test/validate.test.ts   校验层单元测试
└── worker-configuration.d.ts  由 `pnpm cf-typegen` 生成，不要手改
```

## API

| 方法 | 路径 | 鉴权 | 说明 |
| --- | --- | --- | --- |
| GET | `/healthz` | 无 | 健康检查，返回 env 与时间戳 |
| POST | `/v1/devices` | `SNS_PROVISION_KEY` | 注册设备，幂等（同 app + 同 deviceId 返回同一 token） |
| DELETE | `/v1/devices/:token` | 设备自己的 token | 注销设备，级联删除它的消息 |
| POST | `/v1/push` | `SNS_PUSH_KEY` | 投递通知，支持单发/批量（≤50） |
| GET | `/v1/devices/:token/messages?limit=20` | 设备 token | 拉取未过期通知（不删除，等 ack） |
| POST | `/v1/devices/:token/ack` | 设备 token | 确认收到并删除（≤100 条/次） |

### 注册

```http
POST /v1/devices
Authorization: Bearer <SNS_PROVISION_KEY>
Content-Type: application/json

{ "appId": "calc", "deviceId": "<客户机 etc\\device.id>", "platform": "saylter" }
```

```json
{ "deviceToken": "…43 字符…", "createdAt": 1797765000000, "reused": false }
```

- 新注册返回 `201`，重复注册返回 `200` 且 `reused: true`。
- `deviceId` 与 SaylterOS 信任链的 `device_id` **是同一个值**，不要另造一套。

### 投递

```http
POST /v1/push
Authorization: Bearer <SNS_PUSH_KEY>
Idempotency-Key: 7f3c…        （可选，≤128 字符）
Content-Type: application/json

{
  "deviceTokens": ["…"],
  "notification": {
    "title": "构建完成",
    "body": "hello.slys 已生成",
    "icon": "asset:build",
    "image": "https://example.com/shot.png",
    "buttons": [{ "label": "查看", "action": "open" }],
    "delivery": "queue"
  },
  "ttlSeconds": 3600
}
```

```json
{
  "accepted": 1,
  "duplicates": 0,
  "skipped": [{ "token": "…", "reason": "queue_full" }],
  "serverTime": 1797765000000
}
```

- 返回 `202`：只要有一条进队就算接受，逐设备结果看 `skipped`。
- `skipped.reason` 取值：`device_not_found` / `queue_full`。
- `delivery` 三档与 SaylterOS 侧一致：`drop` / `queue` / `launch`，缺省 `queue`。
- 批量推送时幂等键按 `${key}:${token}` 派生，否则第二条就会撞唯一索引。

### 拉取与确认

```http
GET /v1/devices/<token>/messages?limit=20
Authorization: Bearer <token>
```

```json
{
  "messages": [
    { "id": "…", "payload": { "title": "", "body": "", "delivery": "queue" },
      "createdAt": 1797765000000, "expiresAt": 1797768600000 }
  ],
  "serverTime": 1797765001000
}
```

拉取**不删除**消息，必须再调 `POST /v1/devices/<token>/ack` 传 `{ "ids": ["…"] }` 才删。
这样客户端崩溃或断网不会丢通知。

## 鉴权

两把钥匙刻意分开：

- `SNS_PROVISION_KEY`：只能注册设备。
- `SNS_PUSH_KEY`：能往任意已注册设备投递。

即使注册接口被滥用，也拿不到群发能力。两者都用 `crypto.subtle.timingSafeEqual` 比较，
不泄露前缀匹配长度。任一密钥未配置时，相关端点直接 `503 not_configured`，**绝不退化成无鉴权放行**。

设备侧鉴权要求路径里的 token 与 `Authorization: Bearer` 完全一致（常数时间比较），
所以拿到 URL 但没拿到 token 也调不动。

## 约束

| 项 | 值 | 出处 |
| --- | --- | --- |
| 按钮数 | ≤ 3 | `validate.ts` LIMITS，与 OS 侧 `notify.send` 对齐 |
| 标题 / 正文 | 128 / 1024 字符 | 同上 |
| icon / image | `https://` 或 `asset:<name>` | 禁止 `http://`，禁 `javascript:`/`file:` |
| 通知序列化后 | ≤ 8 KB | 超了在写库前就拒 |
| 请求体 | ≤ 16 KB | 流式读取阶段掐断，不 `await text()` 一把梭 |
| 单设备未读 | ≤ 100（`SNS_MAX_PENDING_PER_DEVICE`） | 超了返回 `queue_full`，避免不 ack 把库撑爆 |
| TTL | 60 秒 ~ 30 天，默认 7 天 | `wrangler.jsonc` 的 vars |
| 批量投递 | ≤ 50 个设备/次 | `LIMITS.deviceTokensPerPush` |

已知边界：

- **不支持 Web Push**（按 `todo.md` 的拍板）。
- 没有做基于时间窗的速率限制，靠"两把钥匙 + 单设备未读上限"兜底。
- 过期消息由 cron（每天 03:17）清理，拉取时也按 `expires_at` 过滤，所以过期消息不会被下发。

## 本地开发

```bash
cd services/sns
pnpm install

cp .dev.vars.example .dev.vars       # 填两个占位 key
pnpm db:migrate:local                # 建本地 D1 表
pnpm typecheck
pnpm test                            # 18 个校验层用例
pnpm dev                             # 本地起在 http://127.0.0.1:8787
```

`pnpm cf-typegen` 会重新生成 `worker-configuration.d.ts`——**改了 `wrangler.jsonc` 就要重跑**，
否则 `Env` 类型和实际绑定会漂移。

## 部署记录（2026-12-21 已执行）

| 步骤 | 结果 |
| --- | --- |
| `wrangler login` | OAuth 完成，账号 `Xmt20160124@outlook.com's Account` |
| `wrangler d1 create saylter-sns` | `b5428dcc-689b-4131-94a1-99beb862d3d1`，region WNAM |
| 填 `database_id` + `SNS_ENV=production` | 已写入 `wrangler.jsonc`，并重跑 `pnpm cf-typegen` |
| `wrangler secret put SNS_PROVISION_KEY` | 32 字节随机，64 位十六进制 |
| `wrangler secret put SNS_PUSH_KEY` | 同上，两把钥匙不同值 |
| `pnpm db:migrate:remote` | `0001_init.sql` 8 条命令执行成功 |
| `wrangler deploy` | Version ID `70eb832c-9a04-43f2-9dd6-4f12cd4bd188` |
| 自定义域名 | `sns.ruanftrix.cn`（`custom_domain`，DNS 与证书自动） |

**注意**：挂了自定义域名后 `workers.dev` 会被自动关闭（wrangler 的默认行为）。
如果想同时保留 `saylter-sns.<subdomain>.workers.dev` 作为备用入口，在 `wrangler.jsonc` 里显式加
`"workers_dev": true` 再部署一次即可。

线上验证（全部通过）：

- `GET /healthz` → `200 {"ok":true,"env":"production",...}`
- 错误 key 调 `POST /v1/devices` → `403 forbidden`（缺 header 才是 `401 unauthorized`，与 `src/index.ts` 一致）
- 正确 provision key 注册 → `deviceToken` 43 字符、`reused:false`
- push key 投递 → `accepted:1`，拉取到 1 条 `delivery:"queue"`，`ack` 返回 `deleted:1`，再拉为空
- 测试设备已 `DELETE /v1/devices/:token` 清理，线上库不留垃圾数据

密钥只存在于 `wrangler secret` 与部署者本地，**不要写进仓库**；`.dev.vars` 里的是本地开发用的占位值，与线上无关。

## 测试

- 已跑：`test/validate.test.ts`，18 个用例，覆盖按钮上限、空标题正文、非法 delivery、
  http 图标、越界 TTL、超长请求体、配置回退等"错了就会静默放行坏数据"的分支。
- 待补：路由 + D1 的集成测试。需要 `@cloudflare/vitest-plugin` 的 `cloudflareTest` 插件
  与 `applyD1Migrations`，本次未引入未验证的脚手架，部署前补。

## 与 SaylterOS 侧的对应关系

| OS 侧 | SNS 侧 |
| --- | --- |
| `notify.send({...})` 的本地通知 | `POST /v1/push` 的远端通知，字段一一对应 |
| `delivery: drop / queue / launch` | 原样透传，由客户端解释 |
| `etc\device.id` | 注册时的 `deviceId`，同一份实现 |
| `notify.pendingActions()` | 拉取后 `ack` 之前的消息 |
