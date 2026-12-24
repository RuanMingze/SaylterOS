/**
 * SaylterOS SNS（通知推送服务）入口。
 *
 * 端点：
 *   GET    /healthz                          健康检查（不需要鉴权）
 *   POST   /v1/devices                       注册设备（需 provision key）
 *   DELETE /v1/devices/:token                注销设备（需设备自己的 token）
 *   POST   /v1/push                          投递通知（需 push key）
 *   GET    /v1/devices/:token/messages       拉取待收通知（需设备 token）
 *   POST   /v1/devices/:token/ack            确认收到并删除（需设备 token）
 *
 * 鉴权分两把钥匙：
 *   SNS_PROVISION_KEY  低权限，只能注册设备
 *   SNS_PUSH_KEY       高权限，能往任意已注册设备投递
 * 分开的意义：即使注册接口被滥用，也拿不到群发能力。
 */

import { randomId, randomToken, readBearer, timingSafeEqualString } from "./auth";
import { apiError, empty, json, methodNotAllowed, notFound } from "./http";
import { log, tokenFingerprint } from "./log";
import {
  ackMessages,
  countPending,
  deleteDevice,
  enqueueMany,
  findDeviceByIdentity,
  getDevice,
  insertDevice,
  listMessages,
  purgeExpired,
  touchDevice,
  type NewMessage,
} from "./store";
import {
  LIMITS,
  parseAckBody,
  parsePushBody,
  parseRegisterBody,
  readJsonObject,
  readPositiveInt,
  type NotifyPayload,
} from "./validate";

interface Ctx {
  request: Request;
  env: Env;
  url: URL;
  params: Record<string, string>;
}

type Handler = (ctx: Ctx) => Promise<Response>;

interface Route {
  method: string;
  /** 形如 ["v1", "devices", ":token", "messages"]，":name" 表示参数。 */
  segments: readonly string[];
  handler: Handler;
}

const ROUTES: readonly Route[] = [
  { method: "GET", segments: ["healthz"], handler: handleHealth },
  { method: "POST", segments: ["v1", "devices"], handler: handleRegister },
  { method: "DELETE", segments: ["v1", "devices", ":token"], handler: handleUnregister },
  { method: "GET", segments: ["v1", "devices", ":token", "messages"], handler: handlePull },
  { method: "POST", segments: ["v1", "devices", ":token", "ack"], handler: handleAck },
  { method: "POST", segments: ["v1", "push"], handler: handlePush },
];

/** 服务端密钥没配好时直接 503，绝不退化成"无鉴权放行"。 */
function requireSecret(value: string | undefined, name: string): Response | null {
  if (value === undefined || value.trim().length < 16) {
    return apiError(503, "not_configured", `${name} is not configured on this deployment.`);
  }
  return null;
}

async function requireKey(request: Request, expected: string): Promise<Response | null> {
  const provided = readBearer(request);
  if (provided === null) {
    return apiError(401, "unauthorized", "Missing Authorization: Bearer <key> header.");
  }
  if (!(await timingSafeEqualString(provided, expected))) {
    return apiError(403, "forbidden", "Invalid key.");
  }
  return null;
}

/** 设备身份校验：路径里的 token 与 Bearer 必须一致，且设备确实存在。 */
async function requireDevice(
  ctx: Ctx,
  token: string,
): Promise<{ device: { token: string }; error: Response } | { device: { token: string } }> {
  const bearer = readBearer(ctx.request);
  if (bearer === null) {
    return { device: { token }, error: apiError(401, "unauthorized", "Missing device token.") };
  }
  if (!(await timingSafeEqualString(bearer, token))) {
    return {
      device: { token },
      error: apiError(403, "forbidden", "Bearer token does not match the path token."),
    };
  }
  const row = await getDevice(ctx.env.SNS_DB, token);
  if (row === null) {
    return { device: { token }, error: apiError(404, "device_not_found", "Unknown device token.") };
  }
  return { device: { token } };
}

function isErrorOutcome(
  value: { device: { token: string }; error?: Response },
): value is { device: { token: string }; error: Response } {
  return value.error !== undefined;
}

async function handleHealth(ctx: Ctx): Promise<Response> {
  return json({ ok: true, env: ctx.env.SNS_ENV, ts: Date.now() });
}

async function handleRegister(ctx: Ctx): Promise<Response> {
  const secretError = requireSecret(ctx.env.SNS_PROVISION_KEY, "SNS_PROVISION_KEY");
  if (secretError !== null) return secretError;
  const denied = await requireKey(ctx.request, ctx.env.SNS_PROVISION_KEY);
  if (denied !== null) return denied;

  const body = await readJsonObject(ctx.request);
  if (!body.ok) return apiError(400, body.code, body.message);

  const input = parseRegisterBody(body.value);
  if (!input.ok) return apiError(400, input.code, input.message);

  const now = Date.now();
  const db = ctx.env.SNS_DB;

  const existing = await findDeviceByIdentity(db, input.value.appId, input.value.deviceId);
  if (existing !== null) {
    await touchDevice(db, existing.token, now);
    log("device.register.reused", {
      appId: input.value.appId,
      token: tokenFingerprint(existing.token),
    });
    return json({
      deviceToken: existing.token,
      createdAt: existing.created_at,
      reused: true,
    });
  }

  const token = randomToken(32);
  const inserted = await insertDevice(db, {
    token,
    appId: input.value.appId,
    deviceId: input.value.deviceId ?? null,
    platform: input.value.platform ?? null,
    now,
  });

  if (!inserted) {
    // 并发注册同一设备：唯一索引挡住了第二条，回查拿回同一个 token。
    const raced = await findDeviceByIdentity(db, input.value.appId, input.value.deviceId);
    if (raced !== null) {
      await touchDevice(db, raced.token, now);
      log("device.register.raced", {
        appId: input.value.appId,
        token: tokenFingerprint(raced.token),
      });
      return json({
        deviceToken: raced.token,
        createdAt: raced.created_at,
        reused: true,
      });
    }
    return apiError(409, "conflict", "Device registration conflicted; please retry.");
  }

  log("device.register.created", {
    appId: input.value.appId,
    token: tokenFingerprint(token),
  });
  return json({ deviceToken: token, createdAt: now, reused: false }, 201);
}

async function handleUnregister(ctx: Ctx): Promise<Response> {
  const token = ctx.params["token"] ?? "";
  if (token.length === 0) {
    return apiError(400, "bad_request", "Device token is required.");
  }
  const outcome = await requireDevice(ctx, token);
  if (isErrorOutcome(outcome)) return outcome.error;

  await deleteDevice(ctx.env.SNS_DB, token);
  log("device.unregister", { token: tokenFingerprint(token) });
  return empty(204);
}

async function handlePush(ctx: Ctx): Promise<Response> {
  const secretError = requireSecret(ctx.env.SNS_PUSH_KEY, "SNS_PUSH_KEY");
  if (secretError !== null) return secretError;
  const denied = await requireKey(ctx.request, ctx.env.SNS_PUSH_KEY);
  if (denied !== null) return denied;

  const rawIdempotency = ctx.request.headers.get("idempotency-key");
  let idempotencyKey: string | undefined;
  if (rawIdempotency !== null) {
    const trimmed = rawIdempotency.trim();
    if (trimmed.length === 0 || trimmed.length > 128) {
      return apiError(400, "bad_request", "Idempotency-Key must be 1..128 characters.");
    }
    idempotencyKey = trimmed;
  }

  const body = await readJsonObject(ctx.request);
  if (!body.ok) return apiError(400, body.code, body.message);

  const policy = {
    defaultSeconds: readPositiveInt(ctx.env.SNS_DEFAULT_TTL_SECONDS, 604800),
    maxSeconds: readPositiveInt(ctx.env.SNS_MAX_TTL_SECONDS, 2592000),
  };
  const input = parsePushBody(body.value, policy, idempotencyKey);
  if (!input.ok) return apiError(400, input.code, input.message);

  const db = ctx.env.SNS_DB;
  const now = Date.now();
  const maxPending = readPositiveInt(ctx.env.SNS_MAX_PENDING_PER_DEVICE, 100);
  const payload = JSON.stringify(input.value.notification);
  const expiresAt = now + input.value.ttlSeconds * 1000;

  const pendingMessages: NewMessage[] = [];
  const skipped: { token: string; reason: string }[] = [];

  for (const token of input.value.deviceTokens) {
    const device = await getDevice(db, token);
    if (device === null) {
      skipped.push({ token, reason: "device_not_found" });
      continue;
    }
    const pending = await countPending(db, token, now);
    if (pending >= maxPending) {
      skipped.push({ token, reason: "queue_full" });
      continue;
    }
    pendingMessages.push({
      id: randomId(),
      deviceToken: token,
      payload,
      createdAt: now,
      expiresAt,
      // 多设备推送时幂等键要按设备派生，否则唯一索引会让第二条就撞车。
      idempotencyKey:
        idempotencyKey === undefined
          ? null
          : input.value.deviceTokens.length === 1
            ? idempotencyKey
            : `${idempotencyKey}:${token}`,
    });
  }

  const queued = await enqueueMany(db, pendingMessages);

  log("push.accepted", {
    accepted: queued.inserted,
    duplicates: queued.duplicates,
    skipped: skipped.length,
    delivery: input.value.notification.delivery,
  });

  return json(
    {
      accepted: queued.inserted,
      duplicates: queued.duplicates,
      skipped,
      serverTime: now,
    },
    202,
  );
}

function parseStoredPayload(raw: string): NotifyPayload | string {
  try {
    const parsed: unknown = JSON.parse(raw);
    if (typeof parsed === "object" && parsed !== null) {
      return parsed as NotifyPayload;
    }
    return raw;
  } catch {
    // 理论上写库前已经校验过；真出现说明库里被外部改过，原样返回让客户端自己判断。
    return raw;
  }
}

async function handlePull(ctx: Ctx): Promise<Response> {
  const token = ctx.params["token"] ?? "";
  if (token.length === 0) {
    return apiError(400, "bad_request", "Device token is required.");
  }
  const outcome = await requireDevice(ctx, token);
  if (isErrorOutcome(outcome)) return outcome.error;

  const rawLimit = ctx.url.searchParams.get("limit");
  let limit: number = LIMITS.listLimitDefault;
  if (rawLimit !== null) {
    const parsed = Number(rawLimit);
    if (!Number.isFinite(parsed) || !Number.isInteger(parsed) || parsed <= 0) {
      return apiError(400, "bad_request", 'Query "limit" must be a positive integer.');
    }
    limit = Math.min(parsed, LIMITS.listLimitMax);
  }

  const now = Date.now();
  const db = ctx.env.SNS_DB;
  const rows = await listMessages(db, token, now, limit);
  await touchDevice(db, token, now);

  return json({
    messages: rows.map((row) => ({
      id: row.id,
      payload: parseStoredPayload(row.payload),
      createdAt: row.created_at,
      expiresAt: row.expires_at,
    })),
    serverTime: now,
  });
}

async function handleAck(ctx: Ctx): Promise<Response> {
  const token = ctx.params["token"] ?? "";
  if (token.length === 0) {
    return apiError(400, "bad_request", "Device token is required.");
  }
  const outcome = await requireDevice(ctx, token);
  if (isErrorOutcome(outcome)) return outcome.error;

  const body = await readJsonObject(ctx.request);
  if (!body.ok) return apiError(400, body.code, body.message);

  const ids = parseAckBody(body.value);
  if (!ids.ok) return apiError(400, ids.code, ids.message);

  const deleted = await ackMessages(ctx.env.SNS_DB, token, ids.value);
  log("push.acked", { token: tokenFingerprint(token), deleted });
  return json({ deleted });
}

async function dispatch(request: Request, env: Env, url: URL): Promise<Response> {
  const segments = url.pathname.split("/").filter((part) => part.length > 0);
  const method = request.method.toUpperCase();

  let pathMatched = false;
  const allowed: string[] = [];

  for (const route of ROUTES) {
    if (route.segments.length !== segments.length) continue;

    const params: Record<string, string> = {};
    let matched = true;
    for (let index = 0; index < route.segments.length; index += 1) {
      const pattern = route.segments[index];
      const actual = segments[index];
      if (pattern === undefined || actual === undefined) {
        matched = false;
        break;
      }
      if (pattern.startsWith(":")) {
        params[pattern.slice(1)] = decodeURIComponent(actual);
        continue;
      }
      if (pattern !== actual) {
        matched = false;
        break;
      }
    }
    if (!matched) continue;

    pathMatched = true;
    allowed.push(route.method);
    if (route.method !== method) continue;

    return route.handler({ request, env, url, params });
  }

  if (pathMatched && allowed.length > 0) {
    return methodNotAllowed(allowed);
  }
  return notFound();
}

export default {
  async fetch(request: Request, env: Env, _ctx: ExecutionContext): Promise<Response> {
    const url = new URL(request.url);
    const started = Date.now();
    try {
      const response = await dispatch(request, env, url);
      log("request.completed", {
        method: request.method,
        path: url.pathname,
        status: response.status,
        ms: Date.now() - started,
        colo: request.cf?.colo,
      });
      return response;
    } catch (error) {
      // 显式 try/catch，不用 passThroughOnException：后者会把错误吞成无结构的 5xx。
      log("request.failed", {
        method: request.method,
        path: url.pathname,
        ms: Date.now() - started,
        message: error instanceof Error ? error.message : String(error),
      });
      return apiError(500, "internal_error", "Unexpected server error.");
    }
  },

  async scheduled(
    _controller: ScheduledController,
    env: Env,
    _ctx: ExecutionContext,
  ): Promise<void> {
    const now = Date.now();
    const removed = await purgeExpired(env.SNS_DB, now);
    log("maintenance.purged", { removed, ts: now });
  },
} satisfies ExportedHandler<Env>;
