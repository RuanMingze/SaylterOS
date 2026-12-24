/**
 * D1 数据访问层。
 *
 * 所有 SQL 都集中在这里，handler 不直接拼 SQL。
 * 绑定参数一律用 `?` 占位，绝不字符串拼接（注入防线）。
 */

export interface DeviceRow {
  token: string;
  app_id: string;
  device_id: string | null;
  platform: string | null;
  created_at: number;
  last_seen_at: number;
}

export interface MessageRow {
  id: string;
  payload: string;
  created_at: number;
  expires_at: number;
}

export interface NewMessage {
  id: string;
  deviceToken: string;
  payload: string;
  createdAt: number;
  expiresAt: number;
  idempotencyKey: string | null;
}

const DEVICE_COLUMNS = "token, app_id, device_id, platform, created_at, last_seen_at";

function isUniqueViolation(error: unknown): boolean {
  if (error instanceof Error) {
    return error.message.includes("UNIQUE constraint failed");
  }
  return false;
}

export async function findDeviceByIdentity(
  db: D1Database,
  appId: string,
  deviceId: string | undefined,
): Promise<DeviceRow | null> {
  if (deviceId === undefined) return null;
  const row = await db
    .prepare(
      `SELECT ${DEVICE_COLUMNS} FROM devices WHERE app_id = ? AND device_id = ? LIMIT 1`,
    )
    .bind(appId, deviceId)
    .first<DeviceRow>();
  return row ?? null;
}

export async function getDevice(db: D1Database, token: string): Promise<DeviceRow | null> {
  const row = await db
    .prepare(`SELECT ${DEVICE_COLUMNS} FROM devices WHERE token = ? LIMIT 1`)
    .bind(token)
    .first<DeviceRow>();
  return row ?? null;
}

/**
 * 插入设备。并发注册同一设备时唯一索引会报冲突——这种情况按"已存在"处理，
 * 由调用方回查并返回同一个 token，实现幂等注册。
 */
export async function insertDevice(
  db: D1Database,
  device: {
    token: string;
    appId: string;
    deviceId: string | null;
    platform: string | null;
    now: number;
  },
): Promise<boolean> {
  try {
    await db
      .prepare(
        `INSERT INTO devices (token, app_id, device_id, platform, created_at, last_seen_at, push_enabled)
         VALUES (?, ?, ?, ?, ?, ?, 1)`,
      )
      .bind(
        device.token,
        device.appId,
        device.deviceId,
        device.platform,
        device.now,
        device.now,
      )
      .run();
    return true;
  } catch (error) {
    if (isUniqueViolation(error)) return false;
    throw error;
  }
}

export async function touchDevice(db: D1Database, token: string, now: number): Promise<void> {
  await db
    .prepare(`UPDATE devices SET last_seen_at = ? WHERE token = ?`)
    .bind(now, token)
    .run();
}

export async function deleteDevice(db: D1Database, token: string): Promise<void> {
  // 外键是 ON DELETE CASCADE，删设备会连带删掉它的消息。
  await db.prepare(`DELETE FROM devices WHERE token = ?`).bind(token).run();
}

export async function countPending(
  db: D1Database,
  token: string,
  now: number,
): Promise<number> {
  const row = await db
    .prepare(`SELECT COUNT(*) AS n FROM messages WHERE device_token = ? AND expires_at > ?`)
    .bind(token, now)
    .first<{ n: number }>();
  return row?.n ?? 0;
}

/**
 * 批量入队。
 *
 * 先用 batch 一次提交（原子、一次往返）；只要有一条撞上幂等唯一索引，
 * 整个 batch 会回滚，此时降级为逐条插入，把冲突的那几条跳过。
 * 这样常见路径（无冲突）是快的，冲突路径仍然正确。
 */
export async function enqueueMany(
  db: D1Database,
  messages: readonly NewMessage[],
): Promise<{ inserted: number; duplicates: number }> {
  if (messages.length === 0) return { inserted: 0, duplicates: 0 };

  const statements = messages.map((message) =>
    db
      .prepare(
        `INSERT INTO messages (id, device_token, payload, created_at, expires_at, attempts, idempotency_key)
         VALUES (?, ?, ?, ?, ?, 0, ?)`,
      )
      .bind(
        message.id,
        message.deviceToken,
        message.payload,
        message.createdAt,
        message.expiresAt,
        message.idempotencyKey,
      ),
  );

  try {
    await db.batch(statements);
    return { inserted: messages.length, duplicates: 0 };
  } catch (error) {
    if (!isUniqueViolation(error)) throw error;
  }

  let inserted = 0;
  let duplicates = 0;
  for (const message of messages) {
    try {
      await db
        .prepare(
          `INSERT INTO messages (id, device_token, payload, created_at, expires_at, attempts, idempotency_key)
           VALUES (?, ?, ?, ?, ?, 0, ?)`,
        )
        .bind(
          message.id,
          message.deviceToken,
          message.payload,
          message.createdAt,
          message.expiresAt,
          message.idempotencyKey,
        )
        .run();
      inserted += 1;
    } catch (error) {
      if (!isUniqueViolation(error)) throw error;
      duplicates += 1;
    }
  }
  return { inserted, duplicates };
}

export async function listMessages(
  db: D1Database,
  token: string,
  now: number,
  limit: number,
): Promise<MessageRow[]> {
  const result = await db
    .prepare(
      `SELECT id, payload, created_at, expires_at
         FROM messages
        WHERE device_token = ? AND expires_at > ?
        ORDER BY created_at ASC, id ASC
        LIMIT ?`,
    )
    .bind(token, now, limit)
    .all<MessageRow>();
  return result.results ?? [];
}

export async function ackMessages(
  db: D1Database,
  token: string,
  ids: readonly string[],
): Promise<number> {
  if (ids.length === 0) return 0;
  const placeholders = ids.map(() => "?").join(", ");
  const result = await db
    .prepare(`DELETE FROM messages WHERE device_token = ? AND id IN (${placeholders})`)
    .bind(token, ...ids)
    .run();
  return result.meta.changes ?? 0;
}

export async function purgeExpired(db: D1Database, now: number): Promise<number> {
  const result = await db.prepare(`DELETE FROM messages WHERE expires_at <= ?`).bind(now).run();
  return result.meta.changes ?? 0;
}
