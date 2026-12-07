/**
 * 学术研究子代理的工具集（`research_*`）：
 *
 * | 工具 | 干什么 |
 * |---|---|
 * | `search` | 多源并发检索（arXiv/OpenAlex/Crossref/PubMed/bioRxiv/medRxiv），归一、去重、排序 |
 * | `paper` | 按 id/DOI/arXiv-id/PMID 取单篇全文元数据（含完整摘要、作者、开放获取链接） |
 * | `watch` | 追踪主题的增删查（关键词 / 源 / 过滤词 / 节奏） |
 * | `digest` | **增量**：只看自上次以来新出现的（水位落盘，跨会话/跨定时任务有效） |
 * | `brief` | 把一批论文整理成「结论 + 分类 + 进展判断」的结构化简报（落盘 markdown） |
 *
 * ## 三条设计取舍
 *
 * 1. **摘要是判断依据**：所有渲染都带摘要（可截断），因为追踪前沿时模型要回答的是
 *    「这篇值不值得读」——只给标题等于让它猜。
 * 2. **digest 的水位在文件里**：见 store.ts 注释。`mark=false` 提供预览（先看有多少新的再记账）。
 * 3. **brief 落盘**：简报是长期资产（用户会回看、会贴给别人），落 `{GEBAI_HOME}/data/research/briefs/`
 *    并返回路径；同时给出可直接读的 markdown 正文（不落盘也行，但落了才能跨会话引用）。
 */
import { mkdir, writeFile } from "node:fs/promises"
import { join } from "node:path"
import type { Tool, ToolContext, ToolSchema } from "@gebai/sdk"
import { dataSubdir } from "@gebai/sdk/node"
import {
  ALL_SOURCES,
  SOURCES,
  fetchPaper,
  mergePapers,
  resolveSources,
  searchAll,
  type Paper,
  type SearchOptions,
  type SourceName,
} from "./sources"
import { applyFilters, findWatch, loadWatches, removeWatch, researchDir, splitNew, touchWatch, upsertWatch } from "./store"

function schema(properties: Record<string, unknown>, required: string[] = []): ToolSchema {
  return { type: "object", properties, required }
}

const str = (v: unknown): string => (typeof v === "string" ? v.trim() : "")
const num = (v: unknown, fallback: number, min: number, max: number): number => {
  const n = Number(v)
  return Number.isFinite(n) ? Math.min(max, Math.max(min, Math.trunc(n))) : fallback
}
const strList = (v: unknown): string[] => {
  if (Array.isArray(v)) return v.map((x) => String(x).trim()).filter(Boolean)
  if (typeof v === "string") return v.split(/[,，、\n]/).map((s) => s.trim()).filter(Boolean)
  return []
}
/** 请求级沙箱判定：服务端部署模式（沙箱）时外部请求须为公网地址。 */
const sandboxed = (ctx: ToolContext): boolean => (ctx as { sandboxed?: boolean }).sandboxed === true

/** 检索参数构造（mailto / openalex key 从任务 env 取，未配也能跑）。 */
function searchOpts(ctx: ToolContext, signal?: AbortSignal): SearchOptions {
  const env = (ctx as { env?: Record<string, string> }).env ?? {}
  const mailto = env.RESEARCH_MAILTO?.trim()
  const key = env.RESEARCH_OPENALEX_KEY?.trim()
  return {
    query: "",
    limit: 10,
    ...(mailto ? { mailto } : {}),
    ...(key ? { openalexKey: key } : {}),
    ...(signal ? { signal } : {}),
    sandboxed: sandboxed(ctx),
  }
}

/** 摘要渲染长度：前沿判断需要能看到「做了什么、结论是什么」，太短等于没给。
 *
 *  **但批量列表必须分级**（实测教训）：20~30 条 × 600 字符 必然超过工具输出截断阀值，
 *  于是每次检索都落盘 + 模型用 read 分次回读，白掉好几个往返（实测日志里一半以上的
 *  工具调用是这种回读）。而固定开销（标题/元信息/作者/链接/id）每条约 400~500 字符，
 *  只靠收缩摘要无法在 20 条时压到 12000 以内——所以三档：
 *
 *  | 条数 | 形态 |
 *  |---|---|
 *  | ≤ 6 | 完整摘要（600 字符）——这个量就是给人挑读的 |
 *  | 7~14 | 摘要按条数线性收缩（下文下限 240 字符） |
 *  | > 14 | **不渲摘要**，一行一条（标题+元信息+链接+id）——这是「先看面」的渡航式用法，摘要用 research_paper 取 |
 */
export const ABSTRACT_RENDER_CHARS = 600
/** 收缩档的摘要下限（再少就不足以判断要不要读）。 */
export const ABSTRACT_BATCH_MIN_CHARS = 240
/** 完整摘要的条数上限（超过就进收缩档）。 */
export const ABSTRACT_FULL_MAX_COUNT = 6
/** 超过这个条数就不渲摘要（只给一行一条）。 */
export const ABSTRACT_OMIT_COUNT = 14
/** 工具输出控制在截断阀值以下的目标（12000 是 truncate 的缺省阈值）。 */
export const RENDER_BUDGET_CHARS = 11_000
/** 每条的固定开销估算（标题+元信息+作者+链接+id），用于预算分配。 */
const PER_PAPER_OVERHEAD = 480

/** 按条数选摘要长度：`null` = 本批不渲摘要（只给一行一条）。 */
export function abstractCharsFor(count: number): number | null {
  if (count <= 0 || count <= ABSTRACT_FULL_MAX_COUNT) return ABSTRACT_RENDER_CHARS
  if (count > ABSTRACT_OMIT_COUNT) return null
  const perPaper = Math.floor(RENDER_BUDGET_CHARS / count) - PER_PAPER_OVERHEAD
  return Math.max(ABSTRACT_BATCH_MIN_CHARS, Math.min(ABSTRACT_RENDER_CHARS, perPaper))
}

const clamp = (s: string, n: number): string => (s.length > n ? `${s.slice(0, n)}…` : s)

/** 单篇渲染（列表/详情/简报共用）：一行标题 + 元信息 + 摘要 + 链接。
 *  `abstractChars`：正数 = 截断到该长度；0 = 全文不截断；`null` = 不渲摘要（一行一条形态）。 */
export function renderPaper(p: Paper & { alsoIn?: SourceName[] }, index?: number, abstractChars: number | null = ABSTRACT_RENDER_CHARS): string {
  const lines: string[] = []
  const head = index !== undefined ? `${index + 1}. ` : ""
  lines.push(`${head}${p.title}`)
  const meta: string[] = []
  meta.push(SOURCES[p.source].title)
  if (p.alsoIn?.length) meta.push(`同见 ${p.alsoIn.map((s) => SOURCES[s].title).join("/")}`)
  if (p.published) meta.push(p.published)
  if (p.venue && p.venue !== SOURCES[p.source].title) meta.push(clamp(p.venue, 60))
  if (typeof p.citations === "number") meta.push(`被引 ${p.citations}`)
  if (p.type) meta.push(p.type)
  lines.push(`   ${meta.filter(Boolean).join(" · ")}`)
  if (p.authors.length) lines.push(`   作者: ${clamp(p.authors.slice(0, 6).join(", ") + (p.authors.length > 6 ? ` 等 ${p.authors.length} 人` : ""), 140)}`)
  if (p.abstract && abstractChars !== null) lines.push(`   摘要: ${abstractChars > 0 ? clamp(p.abstract, abstractChars) : p.abstract}`)
  lines.push(`   链接: ${p.url}${p.pdfUrl ? ` ｜ PDF: ${p.pdfUrl}` : ""}`)
  lines.push(`   id: ${p.id}${p.doi ? ` ｜ DOI: ${p.doi}` : ""}`)
  return lines.join("\n")
}

/** 各源的检索可用性说明（失败时报因，成功但空也说明该源特性）。 */
function sourceReport(results: Array<{ source: SourceName; papers: Paper[]; total?: number; error?: string }>): string {
  const parts = results.filter((r) => r.source !== "medrxiv" || r.papers.length || r.error)
  return parts
    .map((r) => {
      const label = SOURCES[r.source].title
      if (r.error) return `${label} ✗ ${r.error}`
      return `${label} ${r.papers.length} 条${r.total !== undefined ? `（命中 ${r.total}）` : ""}`
    })
    .join(" ｜ ")
}

export const searchTool: Tool = {
  name: "search",
  description:
    "多源学术检索（arXiv / OpenAlex / Crossref / PubMed / bioRxiv / medRxiv）：并发查各源 → 归一去重 → 排序，" +
    "返回统一形态的论文记录（标题/作者/日期/期刊/被引/摘要/DOI/开放获取链接）。" +
    "sources 缺省查全部（可用 all 或逗号分隔指定）；sort=date 最新优先 / citations 被引最多优先 / relevance 按源侧相关度。" +
    "bioRxiv/medRxiv 没有关键词检索接口（按日期区间列新稿后在本地按词过滤），故需要 since 才准；缺省回看最近 14 天。" +
    "只读、免审批。",
  parameters: schema(
    {
      query: { type: "string", description: "检索查询。支持各源原生语法：arXiv 可用 cat:cs.CL AND ti:retrieval；PubMed 可用 MeSH 与 AND/OR；Crossref/OpenAlex 按自然语言匹配" },
      sources: { type: "array", items: { type: "string" }, description: `源清单（缺省全部）：${ALL_SOURCES.join(" / ")}` },
      limit: { type: "integer", description: "返回条数上限（1~60，默认 10）" },
      since: { type: "string", description: "只取该日期之后发表的（YYYY-MM-DD）" },
      sort: { type: "string", enum: ["date", "citations", "relevance"], description: "排序口径（默认 date）" },
      expand: { type: "boolean", description: "是否把摘要展开到完整长度（默认每条截断 600 字符；需要精读判断时开）" },
    },
    ["query"],
  ),
  outputSchema: schema(
    {
      ok: { type: "boolean", description: "是否至少有一个源成功" },
      count: { type: "integer", description: "去重后返回的论文条数" },
      sources: { type: "string", description: "各源命中情况（含失败原因）" },
      errors: { type: "array", items: { type: "string" }, description: "失败源的原因清单" },
    },
    ["ok", "count"],
  ),
  async execute(args, ctx) {
    const query = str(args.query)
    if (!query) return { output: "research_search 失败：query 不能为空。", data: { ok: false, count: 0 } }
    const limit = num(args.limit, 10, 1, 60)
    const sort = (["date", "citations", "relevance"] as const).includes(args.sort as never) ? (args.sort as "date" | "citations" | "relevance") : "date"
    const sources = resolveSources(strList(args.sources))
    if (!sources.length) return { output: `research_search 失败：未知源。可用：${ALL_SOURCES.join("、")}`, data: { ok: false, count: 0 } }
    const since = str(args.since)
    const res = await searchAll({
      ...searchOpts(ctx, ctx.signal),
      query,
      limit,
      ...(since ? { since } : {}),
      sources,
    })
    const papers = mergePapers(res.results, { sort, limit })
    const report = sourceReport(res.results)
    if (!papers.length) {
      const failAll = res.results.every((r) => r.error)
      return {
        output: `research_search「${query}」无结果。${failAll ? "所有源都请求失败——" : ""}各源：${report}\n建议：换更宽的关键词（先用 1~2 个核心术语）、去掉 since 限制，或减少 sources 到 1~2 个重试。`,
        data: { ok: !failAll, count: 0, sources: report, errors: res.errors },
      }
    }
    const expand = args.expand === true
    // 默认按条数分级（expand 才给全文）：防“每次检索都落盘再分次 read 回读”的往返浪费
    const abstractChars = expand ? 0 : abstractCharsFor(papers.length)
    const rendered = papers.map((p, i) => renderPaper(p, i, abstractChars))
    const note = expand
      ? ""
      : abstractChars === null
        ? `\n（${papers.length} 条较多，本批**不渲摘要**——先看标题挑，再用 research_paper id=<该条 id> 取完整摘要）`
        : abstractChars < ABSTRACT_RENDER_CHARS
          ? `\n（摘要已按条数收缩到 ${abstractChars} 字符——全文用 research_paper id=<该条 id>，或传 expand=true）`
          : ""
    const header = `检索「${query}」：${papers.length} 篇（去重后，共 ${res.requests} 次请求）。各源：${report}${note}`
    return {
      output: `${header}\n\n${rendered.join("\n\n")}`,
      data: { ok: true, count: papers.length, sources: report, errors: res.errors },
    }
  },
}

export const paperTool: Tool = {
  name: "paper",
  description:
    "取单篇论文详情（完整摘要/全部作者/期刊/被引/DOI/开放获取与 PDF 链接）。" +
    "接受 id（arxiv:2612.07423 / pubmed:43056665 / doi:10.1145/xxx / openalex:W123）、裸 arXiv id（2612.07423）、裸 PMID（43056665）或裸 DOI。" +
    "追踪到一篇想深读时用；只读、免审批。",
  parameters: schema({ id: { type: "string", description: "论文标识：id / DOI / arXiv id / PMID" } }, ["id"]),
  outputSchema: schema({ ok: { type: "boolean" }, id: { type: "string" }, error: { type: "string" } }, ["ok"]),
  async execute(args, ctx) {
    const id = str(args.id)
    if (!id) return { output: "research_paper 失败：id 不能为空。", data: { ok: false } }
    const r = await fetchPaper({ ...searchOpts(ctx, ctx.signal), query: id, id })
    if (!r.paper) return { output: `research_paper「${id}」失败：${r.error ?? "未找到"}`, data: { ok: false, id, ...(r.error ? { error: r.error } : {}) } }
    const p = r.paper
    // 详情页给完整摘要（不截断）：深读判断靠它
    return { output: renderPaper(p, undefined, 0), data: { ok: true, id: p.id } }
  },
}

export const watchTool: Tool = {
  name: "watch",
  description:
    "追踪主题管理（action 三选一）：list 列出全部追踪主题与上次运行情况；add/update 新增或更新（query 必填，" +
    "sources 指定源、mustInclude/exclude 过滤词、cadence 期望节奏）；remove 删除（连同水位）。" +
    "主题与水位落 {GEBAI_HOME}/data/research/，跨会话与定时任务有效。只改本地状态、免审批。",
  parameters: schema(
    {
      action: { type: "string", enum: ["list", "add", "update", "remove"], description: "操作" },
      id: { type: "string", description: "主题 id（update/remove 用；add 时省略则按 name 生成）" },
      name: { type: "string", description: "主题名（人可读，也是默认 id 来源）" },
      query: { type: "string", description: "检索查询（add/update 必填）" },
      sources: { type: "array", items: { type: "string" }, description: `关注的源（缺省全部）：${ALL_SOURCES.join(" / ")}` },
      mustInclude: { type: "array", items: { type: "string" }, description: "必含词（标题/摘要须含其中之一）" },
      exclude: { type: "array", items: { type: "string" }, description: "排除词（如 survey 过滤综述）" },
      cadence: { type: "string", description: "期望节奏（如 每日 / 每周一 / 0 9 * * *），供定时任务参考" },
    },
    ["action"],
  ),
  outputSchema: schema({ ok: { type: "boolean" }, id: { type: "string" }, count: { type: "integer" } }, ["ok"]),
  async execute(args, ctx) {
    const home = ctx.home
    const action = str(args.action) || "list"
    if (action === "list") {
      const watches = await loadWatches(home)
      if (!watches.length) {
        return {
          output: `还没有追踪主题。用 research_watch action=add name="<主题名>" query="<检索词>" 建一个（例：name="RAG 前沿", query="retrieval augmented generation", sources=["arxiv","openalex"], cadence="每日"）。`,
          data: { ok: true, count: 0 },
        }
      }
      const lines = watches.map((w) =>
        [
          `- ${w.name}（id: ${w.id}）`,
          `  查询: ${w.query}`,
          `  源: ${w.sources.length ? w.sources.join("/") : "全部"}`,
          w.mustInclude?.length ? `  必含: ${w.mustInclude.join("、")}` : "",
          w.exclude?.length ? `  排除: ${w.exclude.join("、")}` : "",
          w.cadence ? `  节奏: ${w.cadence}` : "",
          `  上次: ${w.lastRunAt ? `${w.lastRunAt}（${w.lastCount ?? 0} 篇）` : "从未运行"}`,
        ]
          .filter(Boolean)
          .join("\n"),
      )
      return { output: `追踪主题 ${watches.length} 个：\n\n${lines.join("\n\n")}\n\n取增量用 research_digest（id 传主题 id）。`, data: { ok: true, count: watches.length } }
    }
    if (action === "remove") {
      const ref = str(args.id) || str(args.name)
      if (!ref) return { output: "research_watch 失败：remove 需要 id（或 name）。", data: { ok: false } }
      const removed = await removeWatch(home, ref)
      return {
        output: removed ? `已删除追踪主题「${ref}」及其水位。` : `未找到追踪主题「${ref}」（用 action=list 查看现有 id）。`,
        data: { ok: removed, ...(removed ? {} : { error: "未找到" }) },
      }
    }
    // add / update
    const query = str(args.query)
    if (!query) return { output: "research_watch 失败：add/update 需要 query。", data: { ok: false } }
    const name = str(args.name) || query.slice(0, 40)
    const sources = strList(args.sources)
    const watch = await upsertWatch(home, {
      ...(str(args.id) ? { id: str(args.id) } : {}),
      name,
      query,
      sources,
      ...(strList(args.mustInclude).length ? { mustInclude: strList(args.mustInclude) } : {}),
      ...(strList(args.exclude).length ? { exclude: strList(args.exclude) } : {}),
      ...(str(args.cadence) ? { cadence: str(args.cadence) } : {}),
    })
    return {
      output: `已${action === "update" ? "更新" : "保存"}追踪主题「${watch.name}」（id: ${watch.id}）\n  查询: ${watch.query}\n  源: ${watch.sources.length ? watch.sources.join("/") : "全部"}${
        watch.mustInclude?.length ? `\n  必含: ${watch.mustInclude.join("、")}` : ""
      }${watch.exclude?.length ? `\n  排除: ${watch.exclude.join("、")}` : ""}${watch.cadence ? `\n  节奏: ${watch.cadence}` : ""}\n\n下一步：research_digest id=${watch.id} 取首次增量（首跑会把当前全部视为新）。`,
      data: { ok: true, id: watch.id },
    }
  },
}

export const digestTool: Tool = {
  name: "digest",
  description:
    "**增量**追踪：只返回自上次 digest 以来**新出现**的论文（水位落 {GEBAI_HOME}/data/research/seen/，" +
    "跨会话、跨定时任务有效）。可传主题 id（先 research_watch 建）或直接给 query 临时追踪。" +
    "mark=false 只看不记账（预览有多少新的）；首跑会把当前全部视为新，所以首跑建议 limit 放大一次性建立基线。" +
    "返回里同时给出「重复 N 篇（已见过，略过）」，让你知道水位在工作。只读、免审批。",
  parameters: schema(
    {
      id: { type: "string", description: "追踪主题 id（省略则用 query 临时追踪，水位记在临时主题下）" },
      query: { type: "string", description: "临时检索词（未建主题时用）" },
      sources: { type: "array", items: { type: "string" }, description: "临时源清单（缺省沿用主题设置或全部）" },
      limit: { type: "integer", description: "本次最多看多少条（1~60，默认 20）" },
      since: { type: "string", description: "只取该日期之后发表的（YYYY-MM-DD）；省略时用主题的历史水位" },
      mark: { type: "boolean", description: "是否记账（默认 true；false = 只看不记账）" },
      sort: { type: "string", enum: ["date", "citations", "relevance"], description: "排序（默认 date）" },
    },
    [],
  ),
  outputSchema: schema(
    {
      ok: { type: "boolean" },
      fresh: { type: "integer", description: "本次新增条数" },
      repeated: { type: "integer", description: "已见过而略过的条数" },
      watchId: { type: "string" },
    },
    ["ok", "fresh"],
  ),
  async execute(args, ctx) {
    const home = ctx.home
    const ref = str(args.id)
    const watch = ref ? await findWatch(home, ref) : undefined
    if (ref && !watch) {
      const all = await loadWatches(home)
      return {
        output: `未找到追踪主题「${ref}」。现有：${all.length ? all.map((w) => `${w.name}（${w.id}）`).join("、") : "无"}——用 research_watch action=add 建，或直接传 query 临时追踪。`,
        data: { ok: false, fresh: 0, error: "主题不存在" },
      }
    }
    const query = watch?.query ?? str(args.query)
    if (!query) return { output: "research_digest 失败：需要 id（已有主题）或 query（临时追踪）。", data: { ok: false, fresh: 0 } }
    const sources = watch?.sources?.length ? watch.sources : strList(args.sources)
    const limit = num(args.limit, 20, 1, 60)
    const sort = (["date", "citations", "relevance"] as const).includes(args.sort as never) ? (args.sort as "date" | "citations" | "relevance") : "date"
    // 未建主题的临时追踪：水位记在 temp-<query 哈希> 名下（同一查询第二次就只报新的）
    const watchId = watch?.id ?? `temp-${Buffer.from(query).toString("base64url").slice(0, 24)}`
    // 检索下界：显式 since 优先；否则取「上次运行 − 回看窗」——**不能直接用 lastRunAt**：
    // 论文的「发表日期」早于它被源收录/索引的时间（arXiv 公告延迟、PubMed 滞后索引、
    // Crossref 的 issued 可能是预印本日期），用 lastRunAt 当硬下界会把这类文章永久漏掉。
    // 真正的去重靠水位（seen），since 只是减少噪声与请求量。
    const lookbackDays = 7
    const since =
      str(args.since) ||
      (watch?.lastRunAt ? new Date(new Date(watch.lastRunAt).getTime() - lookbackDays * 86_400_000).toISOString().slice(0, 10) : "")
    const res = await searchAll({ ...searchOpts(ctx, ctx.signal), query, limit, ...(since ? { since } : {}), sources: resolveSources(sources) })
    const merged = mergePapers(res.results, { sort, limit })
    const filtered = watch ? applyFilters(merged, { mustInclude: watch.mustInclude, exclude: watch.exclude }) : merged
    const { fresh, repeated } = await splitNew(home, watchId, filtered, { mark: args.mark !== false })
    if (watch) await touchWatch(home, watch.id, fresh.length)
    const report = sourceReport(res.results)
    const label = watch ? watch.name : `临时追踪「${query}」`
    if (!fresh.length) {
      return {
        output: `${label}：本次无新增（已见过 ${repeated} 篇${merged.length ? "" : "，且源侧无结果"}）。各源：${report}${since ? `\n检索下界：${since}` : ""}\n${
          repeated ? "水位在正常工作——看到的都是上次已报过的。" : "若这是首次运行且没有结果，把 query 放宽或把 limit 调大再试。"
        }`,
        data: { ok: true, fresh: 0, repeated, watchId },
      }
    }
    const abstractChars = abstractCharsFor(fresh.length)
    const rendered = fresh.map((p, i) => renderPaper(p, i, abstractChars))
    const body = rendered.join("\n\n")
    const omitNote = abstractChars === null ? `\n（${fresh.length} 条较多，本批不渲摘要——用 research_paper id=<该条 id> 取完整摘要）` : ""
    const previewNote = args.mark === false ? "（本次为**预览**：未记账——传 mark=true 或省略即记账）" : "已记账：下次只会看到更新的。"
    return {
      output: `${label}：**新增 ${fresh.length} 篇**（已见过 ${repeated} 篇略过）。各源：${report}${since ? `\n检索下界：${since}` : ""}${omitNote}\n\n${body}\n\n${previewNote}`,
      data: { ok: true, fresh: fresh.length, repeated, watchId },
    }
  },
}

/** 简报落盘目录（`{GEBAI_HOME}/data/research/briefs`）。 */
export function briefsDir(home: string): string {
  return join(researchDir(home), "briefs")
}

/** 文件名安全化（保留中文，去掉路径分隔与非法字符）。 */
export function safeFileName(name: string): string {
  return String(name)
    .replace(/[\\/:*?"<>|\u0000-\u001f]/g, "-")
    .replace(/\s+/g, " ")
    .trim()
    .slice(0, 80) || "brief"
}

export const briefTool: Tool = {
  name: "brief",
  description:
    "把一批论文整理成**结构化简报**并落盘（{GEBAI_HOME}/data/research/briefs/{name}-{日期}.md）：" +
    "传入 markdown 正文（自己写好的结论与分类），本工具负责加元信息头（主题/时间/来源统计）、落盘并返回路径。" +
    "简报是长期资产——写成可回看、可粘贴给别人的形态：先给结论（这一批里真正的进展是什么），再按主题分组，每条带 id 与链接便于追溯。" +
    "只写自己的产物目录、免审批。",
  parameters: schema(
    {
      name: { type: "string", description: "简报标题（也是文件名主名）" },
      content: { type: "string", description: "简报正文（markdown）" },
      query: { type: "string", description: "本次追踪的检索式（写进头部便于复现）" },
      papers: { type: "array", items: { type: "string" }, description: "涉及的论文 id 清单（写进头部便于追溯）" },
    },
    ["name", "content"],
  ),
  outputSchema: schema({ ok: { type: "boolean" }, path: { type: "string" }, chars: { type: "integer" } }, ["ok"]),
  async execute(args, ctx) {
    const name = str(args.name)
    const content = str(args.content)
    if (!name || !content) return { output: "research_brief 失败：name 与 content 都需要。", data: { ok: false } }
    const day = new Date().toISOString().slice(0, 10)
    const file = join(briefsDir(ctx.home), `${safeFileName(name)}-${day}.md`)
    const ids = strList(args.papers)
    const head = [
      `# ${name}`,
      "",
      `- 生成时间: ${new Date().toISOString()}`,
      `- 检索式: ${str(args.query) || "（未记录）"}`,
      `- 涉及论文: ${ids.length} 篇${ids.length ? `（id: ${ids.slice(0, 40).join(", ")}${ids.length > 40 ? " …" : ""}）` : ""}`,
      "",
      "---",
      "",
    ].join("\n")
    const body = `${head}${content}\n`
    await mkdir(briefsDir(ctx.home), { recursive: true })
    await writeFile(file, body, "utf8")
    const rel = file.slice(dataSubdir(ctx.home, "").length + 1)
    return {
      output: `简报已落盘：${file}\n（相对 data/: ${rel}，${body.length} 字符）\n\n可直接在回复里引用该路径，或把正文自行贴出。`,
      data: { ok: true, path: file, chars: body.length },
    }
  },
}

export const researchTools: Record<string, Tool> = {
  search: searchTool,
  paper: paperTool,
  watch: watchTool,
  digest: digestTool,
  brief: briefTool,
}
