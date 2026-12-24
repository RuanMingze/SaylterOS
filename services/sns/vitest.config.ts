import { defineConfig } from "vitest/config";

/**
 * 这里只跑"纯逻辑"单元测试（请求体解析与校验），不需要 Workers 运行时。
 * 集成测试（真打路由 + 真连 D1）需要 @cloudflare/vitest-plugin，见 README
 * 的「测试」一节——部署前补上，现在不引入未验证的脚手架。
 */
export default defineConfig({
  test: {
    include: ["test/**/*.test.ts"],
    environment: "node",
  },
});
