/** 网络搜索全局工具（`web_search`）：DeepSeek 搜索服务（`POST /v1/tools/search`）。
 *
 * **配置挂在模型配置条目里**（`GEBAI_LLM_MODELS` 的扁平字段 `search_url` / `search_api_key`，
 * 见 llm.ts `ModelSearchConfig`）：搜索服务与模型服务相互独立——地址与密钥可各配各的，
 * 切换会话的模型配置即切换搜索来源与计费账号。
 * **没配置搜索服务的模型配置不提供本工具**：引擎在 schema 层按任务 env 判定
 * （`AgentEngine` 的配置门控工具），模型既看不到也调不到；本文件只负责「已配置时怎么搜」。
 */
import type { Tool, ToolResult } from "../base/types"
import { endpointUrl, modelSearchConfig, type ModelSearchConfig } from "../llm/llm"
import { truncate } from "../support/truncate"
import { schema, type GlobalToolEntry } from "./shared"

/** 搜索接口端点（与 `search_url` 拼接；`search_url` 已写全路径时原样使用，见 endpointUrl）。 */
const SEARCH_ENDPOINT = "/v1/tools/search"
/** 单次搜索请求超时（服务端 QPS 限制外的慢响应兜底）。 */
const SEARCH_TIMEOUT_MS = 25_000
/** 默认返回条数（接口缺省 10，上限 50）。 */
const SEARCH_DEFAULT_COUNT = 10
const SEARCH_MAX_COUNT = 50

/** 接口单条结果（字段按 DeepSeek Search API 文档；未知字段忽略）。 */
interface SearchItem {
  title?: string
  url?: string
  snippet?: string
  summary?: string
  content?: string
  site_name?: string | null
  date?: string | null
  authority?: number
  rerank_score?: number
}

/** 错误响应 → 人可读说明（区分「必重试」「不可重试」「配置问题」）。 */
function explainStatus(status: number): string {
  switch (status) {
    case 400:
      return "请求不合法（query 须 1~128 字符且不能全空白；count 须 1~50）——改查询后重试"
    case 401:
      return "搜索密钥无效或缺失——检查该模型配置的 search_api_key"
    case 402:
      return "账户余额不足——充值后重试"
    case 403:
      return "请求被安全策略拒绝（该 URL/内容不可抓取）——换一个查询"
    case 404:
      return "搜索服务未取到可用结果（接口返回 404）——确认 search_url 指向搜索服务，或换查询"
    case 408:
      return "服务端读取请求体超时——可重试"
    case 413:
      return "请求体过大——减少 count 或关闭 need_content"
    case 429:
      return "触发搜索 QPS 限制（账户级 100 QPS）——稍后重试"
    case 500:
    case 502:
    case 503:
    case 504:
      return "搜索服务内部错误/下游超时——稍后重试"
    default:
      return "未知错误"
  }
}

/** 单次结果渲染：标题/链接/站点与元信息/摘要/（可选）正文——模型读得懂且便于引用出处。 */
function formatItem(item: SearchItem, index: number, withContent: boolean): string {
  const lines: string[] = []
  lines.push(`${index}. ${item.title?.trim() || "(无标题)"}`)
  lines.push(`   URL: ${item.url ?? ""}`)
  const meta = [
    item.site_name ?? "",
    item.date ? `发布 ${item.date.slice(0, 10)}` : "",
    typeof item.authority === "number" && item.authority >= 0 ? `权威度 ${item.authority}` : "",
    typeof item.rerank_score === "number" ? `相关度 ${item.rerank_score.toFixed(2)}` : "",
  ].filter(Boolean)
  if (meta.length) lines.push(`   ${meta.join(" · ")}`)
  const snippet = item.snippet?.trim()
  if (snippet) lines.push(`   摘要: ${snippet}`)
  const summary = item.summary?.trim()
  if (summary && summary !== snippet) lines.push(`   简述: ${summary}`)
  if (withContent) {
    const content = item.content?.trim()
    // 正文单条即可远超阈值：截断到 4000 字符，防一条长文把整批结果挤掉
    if (content) lines.push(`   正文: ${content.length > 4000 ? `${content.slice(0, 4000)}…（正文已截断）` : content}`)
  }
  return lines.join("\n")
}

async function callSearch(cfg: ModelSearchConfig, body: Record<string, unknown>, signal?: AbortSignal): Promise<{ ok: true; items: SearchItem[] } | { ok: false; message: string }> {
  const url = endpointUrl(cfg.apiBase, SEARCH_ENDPOINT)
  const timeout = AbortSignal.timeout(SEARCH_TIMEOUT_MS)
  const merged = signal ? AbortSignal.any([signal, timeout]) : timeout
  let res: Response
  try {
    res = await fetch(url, {
      method: "POST",
      headers: { "content-type": "application/json", authorization: `Bearer ${cfg.apiKey}`, "user-agent": "gebai-agent" },
      body: JSON.stringify(body),
      signal: merged,
    })
  } catch (err) {
    const e = err as Error
    if (e.name === "AbortError" || e.name === "TimeoutError") return { ok: false, message: `搜索请求超时或已取消（${SEARCH_TIMEOUT_MS / 1000} 秒）` }
    return { ok: false, message: `搜索请求失败: ${e.message}` }
  }
  if (!res.ok) {
    // 错误体是 OpenAI 兼容形态（{error:{message}}）：剥 message 更直观，缺省回落通用说明
    const text = await res.text().catch(() => "")
    let detail = ""
    try {
      const parsed = JSON.parse(text) as { error?: { message?: string } }
      detail = parsed.error?.message ?? ""
    } catch {
      detail = text.slice(0, 200)
    }
    return { ok: false, message: `搜索失败（HTTP ${res.status}）：${explainStatus(res.status)}${detail ? `；接口说明: ${detail}` : ""}` }
  }
  let parsed: unknown
  try {
    parsed = await res.json()
  } catch (err) {
    return { ok: false, message: `搜索响应不是合法 JSON: ${(err as Error).message}` }
  }
  const items = (parsed as { results?: unknown }).results
  if (!Array.isArray(items)) return { ok: false, message: "搜索响应缺少 results 数组（接口形态与预期不符）" }
  return { ok: true, items: items as SearchItem[] }
}

export const webSearchTool: Tool = {
  name: "web_search",
  label: "联网搜索中",
  description:
    "网络搜索（DeepSeek 搜索服务）：按查询返回排好序的网页结果（标题/链接/站点/发布时间/权威度/摘要，可选页面正文）。" +
    "需要最新或外部事实、需要引用出处时用。默认先只要摘要（便宜且紧凑）；确认某一条才是你需要的，再对它用 fetch_url 取全文，" +
    "或重搜时开 need_content（整批带正文会很占上下文）。" +
    "查询支持 site:/-site:/-词/\"精确短语\"/lang:/after:/before: 等运算符；结果按相关度排序（1.5 分以上为高质量）。",
  card: { titleParams: ["query"], args: "none" },
  parameters: schema(
    {
      query: { type: "string", description: "搜索词（1~128 字符，不能全空白）；支持 site: example.com、-site:、-词、\"精确短语\"、lang:zh,en、after:2025、before:2026-06-01 等运算符" },
      count: { type: "integer", description: `返回条数 1~${SEARCH_MAX_COUNT}（默认 ${SEARCH_DEFAULT_COUNT}）；只影响条数、不影响计费` },
      ori_question: { type: "string", description: "触发本次搜索的用户原始问题（1~128 字符，可选）：帮助服务理解查询意图" },
      need_content: { type: "boolean", description: "是否同时返回页面正文（默认 false；开启后结果更长、适合需要原文细节时）" },
    },
    ["query"],
  ),
  outputSchema: schema(
    {
      ok: { type: "boolean", description: "搜索是否成功（输出文本可用）" },
      count: { type: "integer", description: "实际返回的结果条数（0 = 无匹配）" },
      error: { type: "string", description: "失败原因（ok=false 时）" },
    },
    ["ok"],
  ),
  async execute(args, ctx): Promise<ToolResult> {
    const query = String(args.query ?? "").trim()
    if (!query) return { output: "web_search 失败：query 不能为空。", data: { ok: false, error: "query 不能为空" } }
    if (query.length > 128) return { output: `web_search 失败：query 最长 128 字符（当前 ${query.length}）。`, data: { ok: false, error: "query 过长" } }
    const rawCount = Number(args.count ?? SEARCH_DEFAULT_COUNT)
    const count = Number.isFinite(rawCount) ? Math.min(SEARCH_MAX_COUNT, Math.max(1, Math.trunc(rawCount))) : SEARCH_DEFAULT_COUNT
    const needContent = args.need_content === true || args.need_content === "true"
    const cfg = modelSearchConfig(ctx.env)
    if (!cfg) {
      // 正常路径下引擎已在 schema 层隐藏本工具（未配置搜索服务）；走到这里是会话 env 与注册时不一致
      return {
        output:
          "web_search 不可用：当前模型配置没有搜索服务。请在 GEBAI_LLM_MODELS 的配置条目里加 search_url / search_api_key（扁平字段，缺省回落该条目的 url/api_key），或切换到带搜索的配置。",
        data: { ok: false, error: "未配置搜索服务" },
      }
    }
    const body: Record<string, unknown> = { query, count }
    const oriQuestion = typeof args.ori_question === "string" ? args.ori_question.trim() : ""
    if (oriQuestion) body.ori_question = oriQuestion.slice(0, 128)
    if (needContent) body.need_content = true

    const res = await callSearch(cfg, body, ctx.signal)
    if (!res.ok) return { output: `web_search ${res.message}`, data: { ok: false, error: res.message } }
    if (!res.items.length) {
      return { output: `搜索「${query}」无匹配结果（0 条）。可换关键词、放宽 site:/时间运算符，或直接给出结论并说明未检索到外部依据。`, data: { ok: true, count: 0 } }
    }
    const header = [
      `搜索「${query}」：${res.items.length} 条结果（DeepSeek 搜索服务）。引用时请带上 URL；标 1.5 分以上相关度为高质量结果。`,
      needContent ? "（已请求页面正文）" : "",
    ]
      .filter(Boolean)
      .join("")
    const text = `${header}\n\n${res.items.map((it, i) => formatItem(it, i + 1, needContent)).join("\n\n")}`
    return { ...(await truncate(text, "web_search", ctx)), data: { ok: true, count: res.items.length } }
  },
}

export const globalTools: GlobalToolEntry[] = [{ name: "web_search", tool: webSearchTool }]
