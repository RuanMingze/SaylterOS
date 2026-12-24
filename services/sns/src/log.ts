/**
 * 结构化日志。
 *
 * Workers 的 console.log 会进 Workers Logs（见 wrangler.jsonc 的 observability），
 * 一行一条 JSON 最好检索。约定两条铁律：
 *   1. 永远不打印完整的 device token / 密钥，只打印指纹（前 4 + 后 4）。
 *   2. 事件名用「名词.动词」形式，方便按前缀过滤。
 */

export type LogFields = Record<string, unknown>;

export function log(event: string, fields: LogFields = {}): void {
  console.log(JSON.stringify({ event, ts: Date.now(), ...fields }));
}

/**
 * 把 token 压成可安全写进日志的指纹。
 * 不足 8 个字符时连指纹也不给，避免短 token 被还原。
 */
export function tokenFingerprint(token: string | null | undefined): string {
  if (!token) return "none";
  if (token.length <= 8) return "short";
  return `${token.slice(0, 4)}…${token.slice(-4)}`;
}
