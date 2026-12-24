/**
 * 请求体解析与校验。
 *
 * 原则：
 *   - 所有边界都在这里挡住，handler 里拿到的都是已校验的类型。
 *   - 不做"宽容解析"：字段类型不对就报错，不猜、不转型。
 *   - 请求体流式限长，不 `await request.text()` 一把梭（无界内存风险）。
 */

/** 与 SaylterOS 侧 `notify.send` 的参数约束保持一致，改一边必须改另一边。 */
export const LIMITS = {
  appIdMax: 64,
  deviceIdMax: 128,
  platformMax: 32,
  titleMax: 128,
  bodyMax: 1024,
  assetMax: 512,
  buttonsMax: 3,
  buttonLabelMax: 32,
  buttonActionMax: 64,
  notificationBytesMax: 8192,
  deviceTokensPerPush: 50,
  ackIdsMax: 100,
  requestBodyMax: 16384,
  listLimitMax: 50,
  listLimitDefault: 20,
} as const;

export type DeliveryMode = "drop" | "queue" | "launch";

export interface NotifyButton {
  label: string;
  action?: string;
}

export interface NotifyPayload {
  title?: string;
  body?: string;
  icon?: string;
  image?: string;
  buttons?: NotifyButton[];
  delivery: DeliveryMode;
}

export interface RegisterInput {
  appId: string;
  deviceId?: string;
  platform?: string;
}

export interface PushInput {
  deviceTokens: string[];
  notification: NotifyPayload;
  ttlSeconds: number;
  idempotencyKey?: string;
}

export interface TtlPolicy {
  defaultSeconds: number;
  maxSeconds: number;
}

export type ParseResult<T> =
  | { ok: true; value: T }
  | { ok: false; code: string; message: string };

function fail<T>(code: string, message: string): ParseResult<T> {
  return { ok: false, code, message };
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/**
 * 流式读取请求体并限长。
 * 超限时主动 cancel 掉流，不等对端把数据发完。
 */
export async function readLimitedText(
  request: Request,
  maxBytes: number,
): Promise<ParseResult<string>> {
  const declared = request.headers.get("content-length");
  if (declared !== null) {
    const declaredBytes = Number(declared);
    if (!Number.isFinite(declaredBytes) || declaredBytes < 0) {
      return fail("bad_request", "Invalid Content-Length header.");
    }
    if (declaredBytes > maxBytes) {
      return fail("payload_too_large", `Request body exceeds ${maxBytes} bytes.`);
    }
  }

  const stream = request.body;
  if (stream === null) {
    return fail("bad_request", "Request body is required.");
  }

  const reader = stream.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;

  for (;;) {
    const step = await reader.read();
    if (step.done) break;
    const chunk = step.value;
    if (chunk === undefined) continue;
    total += chunk.byteLength;
    if (total > maxBytes) {
      await reader.cancel();
      return fail("payload_too_large", `Request body exceeds ${maxBytes} bytes.`);
    }
    chunks.push(chunk);
  }

  const merged = new Uint8Array(total);
  let offset = 0;
  for (const chunk of chunks) {
    merged.set(chunk, offset);
    offset += chunk.byteLength;
  }

  return { ok: true, value: new TextDecoder().decode(merged) };
}

export async function readJsonObject(
  request: Request,
): Promise<ParseResult<Record<string, unknown>>> {
  const text = await readLimitedText(request, LIMITS.requestBodyMax);
  if (!text.ok) return text;
  if (text.value.trim().length === 0) {
    return fail("bad_request", "Request body must be a JSON object.");
  }

  let parsed: unknown;
  try {
    parsed = JSON.parse(text.value);
  } catch {
    return fail("bad_request", "Request body is not valid JSON.");
  }

  if (!isRecord(parsed)) {
    return fail("bad_request", "Request body must be a JSON object.");
  }
  return { ok: true, value: parsed };
}

/** 读一个可选字符串字段，带长度上限与空串判定。 */
function optionalString(
  source: Record<string, unknown>,
  key: string,
  maxLength: number,
): ParseResult<string | undefined> {
  const raw = source[key];
  if (raw === undefined || raw === null) return { ok: true, value: undefined };
  if (typeof raw !== "string") {
    return fail("bad_request", `Field "${key}" must be a string.`);
  }
  const trimmed = raw.trim();
  if (trimmed.length === 0) return { ok: true, value: undefined };
  if (trimmed.length > maxLength) {
    return fail("bad_request", `Field "${key}" exceeds ${maxLength} characters.`);
  }
  return { ok: true, value: trimmed };
}

function requiredString(
  source: Record<string, unknown>,
  key: string,
  maxLength: number,
): ParseResult<string> {
  const read = optionalString(source, key, maxLength);
  if (!read.ok) return read;
  if (read.value === undefined) {
    return fail("bad_request", `Field "${key}" is required.`);
  }
  return { ok: true, value: read.value };
}

/**
 * icon / image 只允许两种形态：
 *   - `https://...`  远程资源（明确禁止 http 明文）
 *   - `asset:<name>` 客户机本地资源，由客户端自己解析
 * 其它一律拒绝，避免把 javascript:/file: 这类东西透传给客户端。
 */
function validateAsset(value: string, field: string): ParseResult<string> {
  if (value.startsWith("asset:")) {
    const name = value.slice("asset:".length).trim();
    if (name.length === 0) {
      return fail("bad_request", `Field "${field}" has an empty asset name.`);
    }
    return { ok: true, value };
  }
  let url: URL;
  try {
    url = new URL(value);
  } catch {
    return fail("bad_request", `Field "${field}" must be an https URL or "asset:<name>".`);
  }
  if (url.protocol !== "https:") {
    return fail("bad_request", `Field "${field}" must use https.`);
  }
  return { ok: true, value };
}

export function parseRegisterBody(
  source: Record<string, unknown>,
): ParseResult<RegisterInput> {
  const appId = requiredString(source, "appId", LIMITS.appIdMax);
  if (!appId.ok) return appId;

  const deviceId = optionalString(source, "deviceId", LIMITS.deviceIdMax);
  if (!deviceId.ok) return deviceId;

  const platform = optionalString(source, "platform", LIMITS.platformMax);
  if (!platform.ok) return platform;

  const value: RegisterInput = { appId: appId.value };
  if (deviceId.value !== undefined) value.deviceId = deviceId.value;
  if (platform.value !== undefined) value.platform = platform.value;
  return { ok: true, value };
}

function parseButtons(source: Record<string, unknown>): ParseResult<NotifyButton[] | undefined> {
  const raw = source["buttons"];
  if (raw === undefined || raw === null) return { ok: true, value: undefined };
  if (!Array.isArray(raw)) {
    return fail("bad_request", 'Field "buttons" must be an array.');
  }
  if (raw.length > LIMITS.buttonsMax) {
    return fail("bad_request", `Field "buttons" allows at most ${LIMITS.buttonsMax} entries.`);
  }

  const buttons: NotifyButton[] = [];
  for (let index = 0; index < raw.length; index += 1) {
    const entry: unknown = raw[index];
    if (!isRecord(entry)) {
      return fail("bad_request", `Field "buttons[${index}]" must be an object.`);
    }
    const label = requiredString(entry, "label", LIMITS.buttonLabelMax);
    if (!label.ok) return label;
    const action = optionalString(entry, "action", LIMITS.buttonActionMax);
    if (!action.ok) return action;

    const button: NotifyButton = { label: label.value };
    if (action.value !== undefined) button.action = action.value;
    buttons.push(button);
  }
  return { ok: true, value: buttons };
}

function parseNotification(source: Record<string, unknown>): ParseResult<NotifyPayload> {
  const title = optionalString(source, "title", LIMITS.titleMax);
  if (!title.ok) return title;
  const body = optionalString(source, "body", LIMITS.bodyMax);
  if (!body.ok) return body;

  if (title.value === undefined && body.value === undefined) {
    return fail("bad_request", 'Notification requires at least one of "title" or "body".');
  }

  const icon = optionalString(source, "icon", LIMITS.assetMax);
  if (!icon.ok) return icon;
  const image = optionalString(source, "image", LIMITS.assetMax);
  if (!image.ok) return image;

  const buttons = parseButtons(source);
  if (!buttons.ok) return buttons;

  const rawDelivery = source["delivery"];
  let delivery: DeliveryMode = "queue";
  if (rawDelivery !== undefined && rawDelivery !== null) {
    if (rawDelivery !== "drop" && rawDelivery !== "queue" && rawDelivery !== "launch") {
      return fail("bad_request", 'Field "delivery" must be "drop", "queue" or "launch".');
    }
    delivery = rawDelivery;
  }

  const notification: NotifyPayload = { delivery };
  if (title.value !== undefined) notification.title = title.value;
  if (body.value !== undefined) notification.body = body.value;
  if (icon.value !== undefined) {
    const checked = validateAsset(icon.value, "icon");
    if (!checked.ok) return checked;
    notification.icon = checked.value;
  }
  if (image.value !== undefined) {
    const checked = validateAsset(image.value, "image");
    if (!checked.ok) return checked;
    notification.image = checked.value;
  }
  if (buttons.value !== undefined) notification.buttons = buttons.value;

  // 序列化后再量一次：字段各自没超，合起来仍可能超。
  if (new TextEncoder().encode(JSON.stringify(notification)).byteLength > LIMITS.notificationBytesMax) {
    return fail(
      "payload_too_large",
      `Notification exceeds ${LIMITS.notificationBytesMax} bytes after serialization.`,
    );
  }

  return { ok: true, value: notification };
}

function parseDeviceTokens(source: Record<string, unknown>): ParseResult<string[]> {
  const single = source["deviceToken"];
  const many = source["deviceTokens"];

  let list: unknown[];
  if (Array.isArray(many)) {
    list = many;
  } else if (typeof single === "string") {
    list = [single];
  } else {
    return fail("bad_request", 'Field "deviceToken" or "deviceTokens" is required.');
  }

  if (list.length === 0) {
    return fail("bad_request", 'Field "deviceTokens" must not be empty.');
  }
  if (list.length > LIMITS.deviceTokensPerPush) {
    return fail(
      "bad_request",
      `Field "deviceTokens" allows at most ${LIMITS.deviceTokensPerPush} entries.`,
    );
  }

  const tokens: string[] = [];
  for (let index = 0; index < list.length; index += 1) {
    const entry: unknown = list[index];
    if (typeof entry !== "string" || entry.trim().length === 0) {
      return fail("bad_request", `Field "deviceTokens[${index}]" must be a non-empty string.`);
    }
    const token = entry.trim();
    if (token.length > 128) {
      return fail("bad_request", `Field "deviceTokens[${index}]" is too long.`);
    }
    tokens.push(token);
  }
  return { ok: true, value: tokens };
}

export function parsePushBody(
  source: Record<string, unknown>,
  policy: TtlPolicy,
  idempotencyKey: string | undefined,
): ParseResult<PushInput> {
  const tokens = parseDeviceTokens(source);
  if (!tokens.ok) return tokens;

  const rawNotification = source["notification"];
  if (!isRecord(rawNotification)) {
    return fail("bad_request", 'Field "notification" must be an object.');
  }
  const notification = parseNotification(rawNotification);
  if (!notification.ok) return notification;

  let ttlSeconds = policy.defaultSeconds;
  const rawTtl = source["ttlSeconds"];
  if (rawTtl !== undefined && rawTtl !== null) {
    if (typeof rawTtl !== "number" || !Number.isFinite(rawTtl) || !Number.isInteger(rawTtl)) {
      return fail("bad_request", 'Field "ttlSeconds" must be an integer.');
    }
    if (rawTtl < 60 || rawTtl > policy.maxSeconds) {
      return fail("bad_request", `Field "ttlSeconds" must be between 60 and ${policy.maxSeconds}.`);
    }
    ttlSeconds = rawTtl;
  }

  const value: PushInput = {
    deviceTokens: tokens.value,
    notification: notification.value,
    ttlSeconds,
  };
  if (idempotencyKey !== undefined) {
    value.idempotencyKey = idempotencyKey;
  }
  return { ok: true, value };
}

export function parseAckBody(source: Record<string, unknown>): ParseResult<string[]> {
  const raw = source["ids"];
  if (!Array.isArray(raw)) {
    return fail("bad_request", 'Field "ids" must be an array.');
  }
  if (raw.length === 0) {
    return fail("bad_request", 'Field "ids" must not be empty.');
  }
  if (raw.length > LIMITS.ackIdsMax) {
    return fail("bad_request", `Field "ids" allows at most ${LIMITS.ackIdsMax} entries.`);
  }
  const ids: string[] = [];
  for (let index = 0; index < raw.length; index += 1) {
    const entry: unknown = raw[index];
    if (typeof entry !== "string" || entry.trim().length === 0) {
      return fail("bad_request", `Field "ids[${index}]" must be a non-empty string.`);
    }
    ids.push(entry.trim());
  }
  return { ok: true, value: ids };
}

/** 把 env 里的字符串配置安全转成正整数，非法值直接回落到内置默认值。 */
export function readPositiveInt(raw: string | undefined, fallback: number): number {
  if (raw === undefined) return fallback;
  const parsed = Number(raw);
  if (!Number.isFinite(parsed) || !Number.isInteger(parsed) || parsed <= 0) return fallback;
  return parsed;
}
