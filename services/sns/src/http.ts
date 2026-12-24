/**
 * HTTP 响应的统一出口。
 *
 * 所有响应都是 JSON，且必须带 cache-control: no-store —— 推送内容里可能有
 * 用户数据，不允许任何中间层缓存。
 */

const JSON_HEADERS: HeadersInit = {
  "content-type": "application/json; charset=utf-8",
  "cache-control": "no-store",
};

export function json(body: unknown, status = 200): Response {
  return new Response(JSON.stringify(body), { status, headers: JSON_HEADERS });
}

export function empty(status: number): Response {
  return new Response(null, { status, headers: JSON_HEADERS });
}

/**
 * 错误响应格式固定为 { error: { code, message } }。
 * code 是给客户端做分支用的稳定字符串，message 是给人看的。
 */
export function apiError(status: number, code: string, message: string): Response {
  return json({ error: { code, message } }, status);
}

/**
 * 405 必须带 Allow 头，否则客户端没法知道该用哪个方法。
 */
export function methodNotAllowed(allow: readonly string[]): Response {
  const headers = new Headers(JSON_HEADERS);
  headers.set("allow", allow.join(", "));
  return new Response(
    JSON.stringify({
      error: { code: "method_not_allowed", message: `Allowed: ${allow.join(", ")}` },
    }),
    { status: 405, headers },
  );
}

export function notFound(): Response {
  return apiError(404, "not_found", "No route matches this path.");
}
