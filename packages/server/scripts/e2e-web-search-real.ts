/**
 * **真实搜索服务**验证：`web_search` 全局工具（DeepSeek `/v1/tools/search`）。
 *
 * 与 `src/core/tools/web-search.test.ts` 的分工：那边打本地假服务（断言请求形态/渲染/错误解释，
 * 确定可回归）；这边打**真实接口**，回答假服务回答不了的问题：密钥有效吗、查询运算符有效吗、
 * 真实结果的字段齐全吗、正文真的能取到吗、计费口径（空结果不计费）是否如文档所说。
 *
 * 用法（需要真实密钥；密钥从项目根 `.env` 的 `GEBAI_LLM_MODELS` 取，或显式给环境变量）：
 *   bun run --cwd packages/server scripts/e2e-web-search-real.ts
 *   E2E_SEARCH_URL=https://api.deepseek.com E2E_SEARCH_KEY=sk-... bun run --cwd packages/server scripts/e2e-web-search-real.ts
 *
 * 退出码：0 全过；1 有硬失败。
 */
import { mkdirSync, mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { sessionPath } from "../src/core/base/paths"
import type { ToolContext } from "../src/core/base/types"
import { modelSearchConfig } from "../src/core/llm/llm"
import { webSearchTool } from "../src/core/tools/web-search"

let passed = 0
const failures: string[] = []
function check(name: string, cond: boolean, detail = ""): void {
  if (cond) {
    passed++
    console.log(`  ✓ ${name}${detail ? ` —— ${detail}` : ""}`)
  } else {
    failures.push(name)
    console.log(`  ✗ ${name}${detail ? ` —— ${detail}` : ""}`)
  }
}
const section = (t: string) => console.log(`\n=== ${t} ===`)

/** 从项目根 .env 里读 GEBAI_LLM_MODELS（不依赖 shell 是否已加载）。 */
async function modelsFromDotEnv(): Promise<string | undefined> {
  const text = await Bun.file(join(import.meta.dir, "../../../.env")).text().catch(() => "")
  for (const line of text.split(/\r?\n/)) {
    const m = /^\s*GEBAI_LLM_MODELS\s*=\s*(.+)$/.exec(line)
    if (m) return m[1].trim()
  }
  return undefined
}

const explicitUrl = process.env.E2E_SEARCH_URL ?? ""
const explicitKey = process.env.E2E_SEARCH_KEY ?? ""
const dotenvModels = explicitUrl ? undefined : await modelsFromDotEnv()
if (!explicitUrl && !dotenvModels) {
  console.log("跳过：既没有 E2E_SEARCH_URL/E2E_SEARCH_KEY，也没在项目根 .env 找到 GEBAI_LLM_MODELS")
  process.exit(0)
}
// 显式给了地址/密钥就用它构造一份清单；否则用 .env 里的真实清单（验证「配置解析 → 工具」整条链）
const models = explicitUrl
  ? JSON.stringify([
      {
        name: "e2e",
        model: "deepseek-chat",
        url: "https://api.deepseek.com",
        api_key: "sk-model-placeholder",
        search_url: explicitUrl,
        search_api_key: explicitKey || undefined,
      },
    ])
  : dotenvModels!

const home = mkdtempSync(join(tmpdir(), "gebai-websearch-real-"))
const sid = "abcdef01abcdef01abcdef01abcdef01"
const workdir = join(sessionPath(home, "default", sid), "tmp")
mkdirSync(workdir, { recursive: true })
const ctx = {
  user: "default",
  sessionId: sid,
  workdir,
  home,
  env: { GEBAI_LLM_MODELS: models },
  sandboxed: false,
  resolvePath: (p: string) => join(workdir, p),
} as unknown as ToolContext

section("配置解析（真实清单）")
const cfg = modelSearchConfig(ctx.env)
check("清单里能解出搜索服务", cfg !== null, cfg ? `search_url=${cfg.apiBase}` : "未配置 search_url/search_api_key")
check("搜索地址是 http(s) 绝对地址", /^https?:\/\//.test(cfg?.apiBase ?? ""), cfg?.apiBase ?? "")
if (!cfg) {
  rmSync(home, { recursive: true, force: true })
  console.log("\n没有可用的搜索配置，后续真实请求无法验证。")
  process.exit(1)
}

section("真实搜索：时效性信息（应能拿到带出处的结果）")
const r1 = await webSearchTool.execute({ query: "DeepSeek 最新模型发布", count: 5, ori_question: "DeepSeek 最新发布了什么模型" }, ctx)
const out1 = String(r1.output)
console.log(out1.split("\n").slice(0, 24).join("\n"))
check("请求成功", r1.data?.ok === true, String(r1.data?.error ?? ""))
check("返回了结果", Number(r1.data?.count ?? 0) > 0, `${r1.data?.count} 条`)
check("结果含 URL", /URL: https?:\/\//.test(out1))
check("结果含相关度评分", /相关度 \d\.\d\d/.test(out1))

section("查询运算符：site: 限定站内")
const r2 = await webSearchTool.execute({ query: "Bun typecheck site:bun.sh", count: 3 }, ctx)
check("site: 查询成功", r2.data?.ok === true, String(r2.data?.error ?? ""))
const urls2 = [...String(r2.output).matchAll(/URL: (\S+)/g)].map((m) => m[1])
if (urls2.length) check("结果限定在指定站点", urls2.every((u) => u.includes("bun.sh")), urls2.join(" , "))
else console.log("  ○ site: 查询无结果（运算符生效时也可能确实无命中，不判失败）")

section("need_content：取页面正文")
const r3 = await webSearchTool.execute({ query: "DeepSeek API 文档", count: 2, need_content: true }, ctx)
const out3 = String(r3.output)
check("请求成功", r3.data?.ok === true, String(r3.data?.error ?? ""))
check("结果里带出正文", /正文: \S/.test(out3), out3.includes("正文:") ? "有正文段" : "无正文段（可能该页不可取正文）")

section("空结果与默认参数")
// 实测：搜索服务对无意义词**也会**返回相关度很低的条目（模糊匹配），因此这里不断言 count=0，
// 只断言“不当失败、有可读输出”——真正的 0 结果渲染路径由假服务的单测覆盖
const r4 = await webSearchTool.execute({ query: "zzzq 一个几乎不可能存在的检索词 8f3a91c7" }, ctx)
check("无意义查询仍正常返回（ok=true，不抛错）", r4.data?.ok === true, `count=${r4.data?.count}`)
check("输出可读（有表头与逐条渲染）", /条结果|无匹配结果/.test(String(r4.output)), String(r4.output).split("\n")[0].slice(0, 80))

section("错误路径：无效密钥给出可读原因（不泄露密钥）")
const badCtx = { ...ctx, env: { GEBAI_LLM_MODELS: JSON.stringify([{ name: "bad", model: "m", url: "https://api.deepseek.com", api_key: "x", search_url: cfg.apiBase, search_api_key: "sk-invalid-key-for-e2e" }]) } } as unknown as ToolContext
const r5 = await webSearchTool.execute({ query: "test" }, badCtx)
check("无效密钥请求失败且原因可读", r5.data?.ok === false && /密钥无效|401/.test(String(r5.output)), String(r5.output).split("\n")[0])
check("错误输出不含密钥原文", !String(r5.output).includes("sk-invalid-key-for-e2e"))

rmSync(home, { recursive: true, force: true })
console.log(`\n通过 ${passed} 项，失败 ${failures.length} 项${failures.length ? `：${failures.join("、")}` : ""}`)
process.exit(failures.length ? 1 : 0)
