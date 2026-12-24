-- SaylterOS SNS 初次建表。
-- 设计要点：
--   1. 设备用不可猜测的随机 token 标识，不用自增 id（避免枚举）。
--   2. 消息只入队不删除，等客户端 ack；过期由 cron 清理，拉取时也按 expires_at 过滤。
--   3. 幂等键唯一索引：同一条推送重复提交只落一条，避免网络重试造成重复通知。

CREATE TABLE IF NOT EXISTS devices (
  token          TEXT    PRIMARY KEY,
  app_id         TEXT    NOT NULL,
  device_id      TEXT,
  platform       TEXT,
  created_at     INTEGER NOT NULL,
  last_seen_at   INTEGER NOT NULL,
  push_enabled   INTEGER NOT NULL DEFAULT 1
);

-- 同一台机器上的同一个应用重复注册时要返回同一个 token（幂等注册）。
-- device_id 可为空（客户端取不到硬件标识时），空值不参与唯一约束。
CREATE UNIQUE INDEX IF NOT EXISTS idx_devices_identity
  ON devices (app_id, device_id)
  WHERE device_id IS NOT NULL;

CREATE INDEX IF NOT EXISTS idx_devices_last_seen
  ON devices (last_seen_at);

CREATE TABLE IF NOT EXISTS messages (
  id              TEXT    PRIMARY KEY,
  device_token    TEXT    NOT NULL,
  payload         TEXT    NOT NULL,
  created_at      INTEGER NOT NULL,
  expires_at      INTEGER NOT NULL,
  attempts        INTEGER NOT NULL DEFAULT 0,
  idempotency_key TEXT,
  FOREIGN KEY (device_token) REFERENCES devices (token) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_messages_device
  ON messages (device_token, created_at);

CREATE INDEX IF NOT EXISTS idx_messages_expiry
  ON messages (expires_at);

-- 幂等：同一个 key 只允许一条消息。
CREATE UNIQUE INDEX IF NOT EXISTS idx_messages_idempotency
  ON messages (idempotency_key)
  WHERE idempotency_key IS NOT NULL;
