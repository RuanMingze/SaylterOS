/**
 * 校验层单元测试。
 *
 * 这里覆盖的都是"错了就会静默放行坏数据"的分支：
 *   - 按钮超过 3 个必须报错（与 SaylterOS 侧约束对齐）
 *   - title / body 全空必须报错
 *   - delivery 只接受枚举值
 *   - icon/image 只接受 https 或 asset:
 *   - 请求体超长必须在流式读取阶段就掐断
 */

import { describe, expect, it } from "vitest";
import {
  LIMITS,
  parseAckBody,
  parsePushBody,
  parseRegisterBody,
  readLimitedText,
  readPositiveInt,
} from "../src/validate";

const TTL_POLICY = { defaultSeconds: 604800, maxSeconds: 2592000 };

function makeRequest(body: string, headers: Record<string, string> = {}): Request {
  return new Request("https://sns.example/v1/push", {
    method: "POST",
    headers,
    body,
  });
}

describe("parseRegisterBody", () => {
  it("接受最小合法输入", () => {
    const result = parseRegisterBody({ appId: "calc" });
    expect(result.ok).toBe(true);
    if (result.ok) {
      expect(result.value.appId).toBe("calc");
      expect(result.value.deviceId).toBeUndefined();
    }
  });

  it("拒绝缺少 appId", () => {
    const result = parseRegisterBody({});
    expect(result.ok).toBe(false);
  });

  it("拒绝超长 appId", () => {
    const result = parseRegisterBody({ appId: "a".repeat(LIMITS.appIdMax + 1) });
    expect(result.ok).toBe(false);
  });
});

describe("parsePushBody", () => {
  it("接受只有正文的通知，默认 delivery 为 queue", () => {
    const result = parsePushBody(
      { deviceToken: "tok", notification: { body: "hello" } },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(true);
    if (result.ok) {
      expect(result.value.notification.delivery).toBe("queue");
      expect(result.value.ttlSeconds).toBe(TTL_POLICY.defaultSeconds);
    }
  });

  it("拒绝标题与正文都为空的推送", () => {
    const result = parsePushBody({ deviceToken: "tok", notification: {} }, TTL_POLICY, undefined);
    expect(result.ok).toBe(false);
    if (!result.ok) expect(result.code).toBe("bad_request");
  });

  it("按钮超过 3 个直接拒绝，不静默截断", () => {
    const result = parsePushBody(
      {
        deviceToken: "tok",
        notification: {
          body: "x",
          buttons: [
            { label: "1" },
            { label: "2" },
            { label: "3" },
            { label: "4" },
          ],
        },
      },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(false);
  });

  it("接受 3 个按钮", () => {
    const result = parsePushBody(
      {
        deviceToken: "tok",
        notification: {
          body: "x",
          buttons: [{ label: "1" }, { label: "2" }, { label: "3" }],
        },
      },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(true);
  });

  it("拒绝非法 delivery", () => {
    const result = parsePushBody(
      { deviceToken: "tok", notification: { body: "x", delivery: "popup" } },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(false);
  });

  it("拒绝 http 明文图标", () => {
    const result = parsePushBody(
      { deviceToken: "tok", notification: { body: "x", icon: "http://a/b.png" } },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(false);
  });

  it("接受 asset: 本地资源", () => {
    const result = parsePushBody(
      { deviceToken: "tok", notification: { body: "x", icon: "asset:calc" } },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(true);
  });

  it("拒绝越界的 ttlSeconds", () => {
    const tooShort = parsePushBody(
      { deviceToken: "tok", notification: { body: "x" }, ttlSeconds: 5 },
      TTL_POLICY,
      undefined,
    );
    expect(tooShort.ok).toBe(false);

    const tooLong = parsePushBody(
      { deviceToken: "tok", notification: { body: "x" }, ttlSeconds: TTL_POLICY.maxSeconds + 1 },
      TTL_POLICY,
      undefined,
    );
    expect(tooLong.ok).toBe(false);
  });

  it("批量 token 超过上限直接拒绝", () => {
    const tokens = Array.from({ length: LIMITS.deviceTokensPerPush + 1 }, (_, i) => `t${i}`);
    const result = parsePushBody(
      { deviceTokens: tokens, notification: { body: "x" } },
      TTL_POLICY,
      undefined,
    );
    expect(result.ok).toBe(false);
  });
});

describe("parseAckBody", () => {
  it("接受一组 id", () => {
    const result = parseAckBody({ ids: ["a", "b"] });
    expect(result.ok).toBe(true);
  });

  it("拒绝空数组与非字符串元素", () => {
    expect(parseAckBody({ ids: [] }).ok).toBe(false);
    expect(parseAckBody({ ids: ["a", 1] }).ok).toBe(false);
  });
});

describe("readLimitedText", () => {
  it("超过上限时拒绝，并给出 payload_too_large", async () => {
    const oversized = "x".repeat(1024);
    const result = await readLimitedText(makeRequest(oversized), 16);
    expect(result.ok).toBe(false);
    if (!result.ok) expect(result.code).toBe("payload_too_large");
  });

  it("按 Content-Length 预判超长", async () => {
    const result = await readLimitedText(
      makeRequest("x", { "content-length": "999999" }),
      1024,
    );
    expect(result.ok).toBe(false);
  });

  it("正常读取", async () => {
    const result = await readLimitedText(makeRequest("hello"), 1024);
    expect(result.ok).toBe(true);
    if (result.ok) expect(result.value).toBe("hello");
  });
});

describe("readPositiveInt", () => {
  it("非法配置回落到默认值", () => {
    expect(readPositiveInt(undefined, 7)).toBe(7);
    expect(readPositiveInt("abc", 7)).toBe(7);
    expect(readPositiveInt("-3", 7)).toBe(7);
    expect(readPositiveInt("12", 7)).toBe(12);
  });
});
