/**
 * 鉴权与随机标识。
 *
 * 两条安全底线：
 *   1. 任何密钥比较都走常数时间比较，避免通过响应时间猜出正确前缀。
 *   2. 任何 token / id 都用 crypto.getRandomValues 生成，绝不用 Math.random。
 *
 * 注意：本文件里的 TextEncoder 是模块级**不可变常量**，不是请求状态。
 * Workers 会在同一个 isolate 里复用模块，存请求数据会导致跨请求串数据。
 */

const encoder = new TextEncoder();

/**
 * 常数时间字符串比较。
 *
 * Cloudflare 的 crypto.subtle.timingSafeEqual 要求两个 buffer 等长，
 * 长度不等会直接抛错——而"抛错"本身就泄露了长度信息。
 * 所以这里先把两者补零到同一长度再比，最后再单独比一次长度。
 */
export async function timingSafeEqualString(a: string, b: string): Promise<boolean> {
  const aBytes = encoder.encode(a);
  const bBytes = encoder.encode(b);
  const len = Math.max(aBytes.length, bBytes.length);

  const aPadded = new Uint8Array(len);
  const bPadded = new Uint8Array(len);
  aPadded.set(aBytes);
  bPadded.set(bBytes);

  const equal = crypto.subtle.timingSafeEqual(aPadded, bPadded);
  return equal && aBytes.length === bBytes.length;
}

/**
 * 从 Authorization 头里取 Bearer 值。格式不合法一律返回 null，
 * 不做宽容解析（宽容解析是绕鉴权的常见入口）。
 */
export function readBearer(request: Request): string | null {
  const raw = request.headers.get("authorization");
  if (!raw) return null;
  const match = /^Bearer[ ]+(\S+)$/i.exec(raw.trim());
  return match?.[1] ?? null;
}

/** 生成 32 字节的随机 token，base64url 编码后是 43 个字符。 */
export function randomToken(byteLength = 32): string {
  const buf = new Uint8Array(byteLength);
  crypto.getRandomValues(buf);
  return base64UrlEncode(buf);
}

export function randomId(): string {
  return crypto.randomUUID();
}

function base64UrlEncode(bytes: Uint8Array): string {
  let binary = "";
  for (const byte of bytes) {
    binary += String.fromCharCode(byte);
  }
  return btoa(binary).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/g, "");
}
