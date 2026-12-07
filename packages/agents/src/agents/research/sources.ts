/**
 * 学术源适配器：把 5 个公开学术接口的响应**归一成同一个 Paper 记录**。
 *
 * ## 为什么必须归一（而不是让模型自己读各家 JSON）
 *
 * 五家的字段名、日期口径、摘要位置全不一样：arXiv 是 Atom XML（摘要在 `<summary>`）、
 * OpenAlex 的摘要是**倒排索引**（`abstract_inverted_index`，得按位置还原）、PubMed 要
 * esearch 拿 id 再 efetch 取摘要、bioRxiv 干脆没有检索接口（只能按日期区间列全量再本地过滤）。
 * 把这些差异留在工具里，模型只面对一种形态——它才不会为「换个源」重新猜一遍字段。
 *
 * ## 三条实现纪律
 *
 * 1. **解析函数是纯函数**（`parseArxivAtom` 等只吃字符串）：测试用真实响应样本做 fixture，
 *    不打网络也能覆盖字段口径；网络层（`searchArxiv`）只负责拼 URL、发请求、套壳。
 * 2. **摘要必须真取到**：追踪前沿时摘要是判断「要不要读全文」的唯一依据。PubMed 因此走
 *    esearch + efetch 两步（esummary 不带摘要），OpenAlex 因此还原倒排索引。
 * 3. **单源失败不许拖垮整次检索**：五源并行，某源 429/超时就记进 `errors` 并继续——
 *    前沿追踪是「尽量多拿到几条」的活，不是「全有或全无」。
 */
import { assertPublicHttpUrl, fetchWithRedirectGuard } from "../../core/shared/fetch-guard"

/** 归一后的论文记录（五源共用；缺的字段就真的缺，不编造）。 */
export interface Paper {
  /** 稳定标识：`{source}:{原生 id}`（去重与「已读」状态的主键）。 */
  id: string
  source: SourceName
  title: string
  abstract: string
  authors: string[]
  /** 发表日期 YYYY-MM-DD（源只给年月时补 -01；完全给不出时为空串）。 */
  published: string
  /** 落地页 URL（优先 DOI / 官方页面）。 */
  url: string
  pdfUrl?: string
  doi?: string
  /** 期刊/会议/预印本库名。 */
  venue?: string
  /** 被引次数（源提供时）。 */
  citations?: number
  /** 源侧类型（article / preprint / review / dataset …）。 */
  type?: string
  /** 学科分类或关键词。 */
  tags?: string[]
}

export type SourceName = "arxiv" | "openalex" | "crossref" | "pubmed" | "biorxiv" | "medrxiv"

export interface SourceMeta {
  name: SourceName
  title: string
  /** 一句话说明它擅长什么（写进工具描述，模型据此选源）。 */
  note: string
  /** 是否需要关键词检索（bioRxiv/medRxiv 只有日期区间，靠本地过滤）。 */
  keywordSearch: boolean
}

export const SOURCES: Record<SourceName, SourceMeta> = {
  arxiv: { name: "arxiv", title: "arXiv", note: "CS/物理/数学预印本，当日新稿最全，带完整摘要与分类", keywordSearch: true },
  openalex: { name: "openalex", title: "OpenAlex", note: "跨学科全量文献图谱，带被引数与开放获取链接（无 key 有共享日额度）", keywordSearch: true },
  crossref: { name: "crossref", title: "Crossref", note: "正式出版的期刊/会议论文（DOI 权威），元数据最规范", keywordSearch: true },
  pubmed: { name: "pubmed", title: "PubMed", note: "生物医学文献（含综述与临床试验），摘要齐全", keywordSearch: true },
  biorxiv: { name: "biorxiv", title: "bioRxiv", note: "生命科学预印本（按日期区间列新稿，本地按关键词过滤）", keywordSearch: false },
  medrxiv: { name: "medrxiv", title: "medRxiv", note: "医学预印本（同 bioRxiv，按日期区间列新稿）", keywordSearch: false },
}

/** 单次检索的公共输入。 */
export interface SearchOptions {
  query: string
  /** 返回条数上限（各源分摊后仍受此约束）。 */
  limit: number
  /** 只要这一天之后发表的（YYYY-MM-DD；空则不限）。 */
  since?: string
  /** 联系人邮箱（Crossref/OpenAlex 的 polite pool，避免共享额度被挤）。 */
  mailto?: string
  /** OpenAlex 免费 key（无 key 走共享日额度，容易被同 IP 的人挤掉）。 */
  openalexKey?: string
  /** 取消信号（任务取消时透传）。 */
  signal?: AbortSignal
  /** 沙箱模式：目标地址须为公网（SSRF 防护，与 fetch_url 同规则）。 */
  sandboxed?: boolean
}

/** 单源检索结果（失败也返回对象，不抛）。 */
export interface SourceResult {
  source: SourceName
  papers: Paper[]
  /** 该源侧的总命中数（源提供时）。 */
  total?: number
  /** 失败原因（成功为空）。 */
  error?: string
  /** 实际发出的请求数（诊断「为何慢」用）。 */
  requests: number
}

const UA = "gebai-agent/1.0 (research sub-agent)"
const TIMEOUT_MS = 25_000

/** 统一的 GET：沙箱模式走逐跳 SSRF 校验（与 fetch_url 同一守卫），非沙箱直连。 */
async function get(url: string, opts: SearchOptions, headers: Record<string, string> = {}): Promise<Response> {
  const init: RequestInit = {
    headers: { "user-agent": UA, ...headers },
    signal: opts.signal ? AbortSignal.any([opts.signal, AbortSignal.timeout(TIMEOUT_MS)]) : AbortSignal.timeout(TIMEOUT_MS),
  }
  return opts.sandboxed ? fetchWithRedirectGuard(url, init, assertPublicHttpUrl) : fetch(url, init)
}

/** 单请求取文本 + 状态（错误体也读出来，用于把 429 的原因讲清楚）。 */
async function getText(url: string, opts: SearchOptions, headers?: Record<string, string>): Promise<{ ok: boolean; status: number; text: string }> {
  const res = await get(url, opts, headers)
  const text = await res.text()
  return { ok: res.ok, status: res.status, text }
}

/** 把 HTTP 失败折成一句可行动的话（区分限流/参数/服务端）。 */
function httpError(status: number, text: string, source: SourceName): string {
  const head = text.slice(0, 200).replace(/\s+/g, " ").trim()
  if (status === 429) return `${SOURCES[source].title} 限流（HTTP 429）——稍后重试；Crossref/OpenAlex 建议配 RESEARCH_MAILTO 走 polite pool`
  if (status === 400 || status === 422) return `${SOURCES[source].title} 拒绝查询（HTTP ${status}）：${head || "查询语法不被接受"}`
  if (status >= 500) return `${SOURCES[source].title} 服务端错误（HTTP ${status}），可稍后重试`
  return `${SOURCES[source].title} 请求失败（HTTP ${status}）${head ? `：${head}` : ""}`
}

// ────────────────────────────── 文本解析助手 ──────────────────────────────

/** XML 实体与 CDATA 归一（arXiv 摘要里 `&amp;`/`&#xa0;` 很常见）。 */
function decodeXml(s: string): string {
  return s
    .replace(/<!\[CDATA\[([\s\S]*?)\]\]>/g, "$1")
    .replace(/&#x([0-9a-fA-F]+);/g, (_, h: string) => String.fromCodePoint(Number.parseInt(h, 16)))
    .replace(/&#(\d+);/g, (_, d: string) => String.fromCodePoint(Number(d)))
    .replace(/&lt;/g, "<")
    .replace(/&gt;/g, ">")
    .replace(/&quot;/g, '"')
    .replace(/&apos;/g, "'")
    .replace(/&nbsp;/g, " ")
    .replace(/&amp;/g, "&")
}

/** 取首个 `<tag ...>…</tag>` 的文本（无则空串）。 */
function tagText(xml: string, tag: string): string {
  const m = new RegExp(`<${tag}(?:\\s[^>]*)?>([\\s\\S]*?)</${tag}>`).exec(xml)
  return m ? decodeXml(m[1]).trim() : ""
}

/** 取全部 `<tag ...>…</tag>` 的文本。 */
function tagAll(xml: string, tag: string): string[] {
  const out: string[] = []
  const re = new RegExp(`<${tag}(?:\\s[^>]*)?>([\\s\\S]*?)</${tag}>`, "g")
  for (let m = re.exec(xml); m; m = re.exec(xml)) out.push(decodeXml(m[1]).trim())
  return out
}

/** 压缩空白（各源摘要里换行/多空格很多，进上下文前归一）。 */
function squish(s: string): string {
  return s.replace(/\s+/g, " ").trim()
}

/** 日期归一：`2026`/`2026-06`/`2026-06-01`/`2026/06/01`/`2026 Feb 3` → `YYYY-MM-DD`（给不出返回空串）。 */
export function normalizeDate(raw: string): string {
  const s = (raw ?? "").trim()
  if (!s) return ""
  const iso = /^(\d{4})-(\d{1,2})(?:-(\d{1,2}))?/.exec(s)
  if (iso) return `${iso[1]}-${iso[2].padStart(2, "0")}-${(iso[3] ?? "1").padStart(2, "0")}`
  const slash = /^(\d{4})\/(\d{1,2})(?:\/(\d{1,2}))?/.exec(s)
  if (slash) return `${slash[1]}-${slash[2].padStart(2, "0")}-${(slash[3] ?? "1").padStart(2, "0")}`
  const year = /^(\d{4})\b/.exec(s)
  if (!year) return ""
  // 年之后可能是 `Feb`/`February`/`3`/`Feb 3`：按词切（PubMed 的 PubDate 是这种形态）
  const rest = s.slice(year[1].length).trim().split(/\s+/).filter(Boolean)
  const months = ["jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"]
  let month = 1
  let day = 1
  for (const token of rest) {
    const mi = months.indexOf(token.slice(0, 3).toLowerCase())
    if (mi >= 0) {
      month = mi + 1
      continue
    }
    const n = Number.parseInt(token, 10)
    if (Number.isInteger(n) && n >= 1 && n <= 31 && day === 1) day = n
  }
  // 单独一个 1~12 的数字且没月名：按“月份”理解（如 `2026 3`）
  if (rest.length === 1 && month === 1) {
    const n = Number.parseInt(rest[0], 10)
    if (Number.isInteger(n) && n >= 1 && n <= 12) month = n
  }
  return `${year[1]}-${String(month).padStart(2, "0")}-${String(day).padStart(2, "0")}`
}

/** DOI 归一（去 URL 前缀、小写）——跨源去重的主键。 */
export function normalizeDoi(raw: string | undefined | null): string {
  if (!raw) return ""
  return raw
    .trim()
    .replace(/^https?:\/\/(dx\.)?doi\.org\//i, "")
    .replace(/^doi:\s*/i, "")
    .toLowerCase()
}

// ────────────────────────────── arXiv ──────────────────────────────

/** arXiv 查询拼装：带字段前缀/运算符的原样透传（`cat:cs.CL AND ti:retrieval`），否则按整句短语检索。 */
export function arxivQuery(query: string): string {
  const q = query.trim()
  if (!q) return "all:*"
  if (/\b(AND|OR|ANDNOT)\b/.test(q) || /\b(all|ti|abs|au|cat|co|jr|rn|id):/.test(q)) return q
  return `all:"${q.replace(/"/g, "")}"`
}

/** 解析 arXiv Atom（纯函数，测试用真实样本）。 */
export function parseArxivAtom(xml: string): Paper[] {
  const out: Paper[] = []
  const re = /<entry>([\s\S]*?)<\/entry>/g
  for (let m = re.exec(xml); m; m = re.exec(xml)) {
    const e = m[1]
    const rawId = tagText(e, "id") // http://arxiv.org/abs/2612.07423v1
    const arxivId = (/abs\/([^<]+)$/.exec(rawId)?.[1] ?? "").replace(/v\d+$/, "")
    if (!arxivId) continue
    const title = squish(tagText(e, "title"))
    if (!title) continue
    // category 是自闭合标签（`<category term="cs.DB" scheme=.../>`），不能用成对标签匹配
    const cats = [...e.matchAll(/<category[^>]*\bterm="([^"]+)"/g)].map((c) => c[1])
    const pdf = /<link[^>]*title="pdf"[^>]*href="([^"]+)"/.exec(e)?.[1] ?? `https://arxiv.org/pdf/${arxivId}`
    const doi = tagText(e, "arxiv:doi")
    const journal = tagText(e, "arxiv:journal_ref")
    out.push({
      id: `arxiv:${arxivId}`,
      source: "arxiv",
      title,
      abstract: squish(tagText(e, "summary")),
      authors: tagAll(e, "name"),
      published: normalizeDate(tagText(e, "published")),
      url: `https://arxiv.org/abs/${arxivId}`,
      pdfUrl: pdf.replace(/^http:/, "https:"),
      ...(doi ? { doi: normalizeDoi(doi) } : {}),
      venue: journal || "arXiv",
      ...(cats.length ? { tags: cats } : {}),
      type: "preprint",
    })
  }
  return out
}

export async function searchArxiv(opts: SearchOptions): Promise<SourceResult> {
  const max = Math.min(100, Math.max(1, opts.limit * 2)) // 多取一倍，客户端按 since 过滤后仍够
  const url =
    `http://export.arxiv.org/api/query?search_query=${encodeURIComponent(arxivQuery(opts.query))}` +
    `&start=0&max_results=${max}&sortBy=submittedDate&sortOrder=descending`
  try {
    const r = await getText(url, opts)
    if (!r.ok) return { source: "arxiv", papers: [], error: httpError(r.status, r.text, "arxiv"), requests: 1 }
    const total = Number(/<opensearch:totalResults[^>]*>(\d+)</.exec(r.text)?.[1] ?? 0) || undefined
    let papers = parseArxivAtom(r.text)
    if (opts.since) papers = papers.filter((p) => !p.published || p.published >= opts.since!)
    return { source: "arxiv", papers, ...(total !== undefined ? { total } : {}), requests: 1 }
  } catch (err) {
    return { source: "arxiv", papers: [], error: `arXiv 请求异常：${(err as Error).message}`, requests: 1 }
  }
}

// ────────────────────────────── OpenAlex ──────────────────────────────

/** 还原 OpenAlex 的倒排摘要索引（`{word: [pos...]}` → 原序文本）；null/空返回空串。 */
export function rebuildAbstract(index: Record<string, number[]> | null | undefined): string {
  if (!index || typeof index !== "object") return ""
  const slots: string[] = []
  for (const [word, positions] of Object.entries(index)) {
    if (!Array.isArray(positions)) continue
    for (const p of positions) if (Number.isInteger(p) && p >= 0) slots[p] = word
  }
  return squish(slots.filter((w) => typeof w === "string").join(" "))
}

interface OpenAlexWork {
  id?: string
  doi?: string | null
  display_name?: string
  title?: string
  publication_date?: string
  publication_year?: number
  type?: string
  cited_by_count?: number
  abstract_inverted_index?: Record<string, number[]> | null
  authorships?: Array<{ author?: { display_name?: string } }>
  primary_location?: { landing_page_url?: string | null; pdf_url?: string | null; source?: { display_name?: string } | null }
  open_access?: { is_oa?: boolean; oa_url?: string | null }
  keywords?: Array<{ display_name?: string }>
  concepts?: Array<{ display_name?: string }>
}

/** OpenAlex 结果 → Paper（纯函数）。 */
export function parseOpenAlex(json: unknown): Paper[] {
  const results = (json as { results?: OpenAlexWork[] } | null)?.results
  if (!Array.isArray(results)) return []
  const out: Paper[] = []
  for (const w of results) {
    const title = squish(w.display_name ?? w.title ?? "")
    if (!title) continue
    const doi = normalizeDoi(w.doi ?? "")
    const nativeId = (w.id ?? "").replace(/^https?:\/\/openalex\.org\//, "")
    if (!nativeId && !doi) continue
    const landing = w.primary_location?.landing_page_url ?? (doi ? `https://doi.org/${doi}` : "")
    out.push({
      id: `openalex:${nativeId || doi}`,
      source: "openalex",
      title,
      abstract: rebuildAbstract(w.abstract_inverted_index),
      authors: (w.authorships ?? []).map((a) => squish(a.author?.display_name ?? "")).filter(Boolean),
      published: normalizeDate(w.publication_date ?? (w.publication_year ? String(w.publication_year) : "")),
      url: landing || `https://openalex.org/${nativeId}`,
      ...(w.primary_location?.pdf_url ? { pdfUrl: w.primary_location.pdf_url } : w.open_access?.oa_url ? { pdfUrl: w.open_access.oa_url } : {}),
      ...(doi ? { doi } : {}),
      ...(w.primary_location?.source?.display_name ? { venue: w.primary_location.source.display_name } : {}),
      ...(typeof w.cited_by_count === "number" ? { citations: w.cited_by_count } : {}),
      ...(w.type ? { type: w.type } : {}),
      ...((w.keywords ?? w.concepts ?? []).length ? { tags: (w.keywords ?? w.concepts ?? []).map((k) => squish(k.display_name ?? "")).filter(Boolean) } : {}),
    })
  }
  return out
}

const OPENALEX_SELECT =
  "id,doi,display_name,publication_date,publication_year,type,cited_by_count,abstract_inverted_index,authorships,primary_location,open_access,keywords,referenced_works_count"

export async function searchOpenAlex(opts: SearchOptions): Promise<SourceResult> {
  const params = new URLSearchParams({
    search: opts.query,
    "per-page": String(Math.min(50, Math.max(1, opts.limit * 2))),
    sort: "publication_date:desc",
    select: OPENALEX_SELECT,
  })
  const filters = ["type:article"]
  if (opts.since) filters.push(`from_publication_date:${opts.since}`)
  params.set("filter", filters.join(","))
  if (opts.mailto) params.set("mailto", opts.mailto)
  if (opts.openalexKey) params.set("api_key", opts.openalexKey)
  try {
    const r = await getText(`https://api.openalex.org/works?${params.toString()}`, opts)
    if (!r.ok) return { source: "openalex", papers: [], error: httpError(r.status, r.text, "openalex"), requests: 1 }
    const parsed = JSON.parse(r.text) as { meta?: { count?: number } }
    const total = typeof parsed.meta?.count === "number" ? parsed.meta.count : undefined
    return { source: "openalex", papers: parseOpenAlex(parsed), ...(total !== undefined ? { total } : {}), requests: 1 }
  } catch (err) {
    return { source: "openalex", papers: [], error: `OpenAlex 请求异常：${(err as Error).message}`, requests: 1 }
  }
}

// ────────────────────────────── Crossref ──────────────────────────────

interface CrossrefItem {
  DOI?: string
  title?: string[]
  abstract?: string
  author?: Array<{ given?: string; family?: string; name?: string }>
  issued?: { "date-parts"?: number[][] }
  published?: { "date-parts"?: number[][] }
  "container-title"?: string[]
  "is-referenced-by-count"?: number
  URL?: string
  type?: string
  subject?: string[]
}

/** Crossref 结果 → Paper（纯函数）。摘要是 JATS 片段，去标签归一。 */
export function parseCrossref(json: unknown): Paper[] {
  const items = (json as { message?: { items?: CrossrefItem[] } } | null)?.message?.items
  if (!Array.isArray(items)) return []
  const out: Paper[] = []
  for (const it of items) {
    const doi = normalizeDoi(it.DOI ?? "")
    const title = squish((it.title ?? [])[0] ?? "")
    if (!title) continue
    if (!doi) continue
    const parts = it.issued?.["date-parts"]?.[0] ?? it.published?.["date-parts"]?.[0]
    const published = parts?.length ? normalizeDate(parts.map((n, i) => (i === 0 ? String(n) : String(n).padStart(2, "0"))).join("-")) : ""
    const authors = (it.author ?? []).map((a) => squish(a.name || [a.given, a.family].filter(Boolean).join(" "))).filter(Boolean)
    out.push({
      id: `crossref:${doi}`,
      source: "crossref",
      title,
      abstract: squish((it.abstract ?? "").replace(/<[^>]+>/g, " ")),
      authors,
      published,
      url: it.URL || `https://doi.org/${doi}`,
      doi,
      ...((it["container-title"] ?? [])[0] ? { venue: squish((it["container-title"] ?? [])[0]) } : {}),
      ...(typeof it["is-referenced-by-count"] === "number" ? { citations: it["is-referenced-by-count"] } : {}),
      ...(it.type ? { type: it.type } : {}),
      ...((it.subject ?? []).length ? { tags: it.subject!.map(squish).filter(Boolean) } : {}),
    })
  }
  return out
}

export async function searchCrossref(opts: SearchOptions): Promise<SourceResult> {
  const params = new URLSearchParams({
    "query.bibliographic": opts.query,
    rows: String(Math.min(50, Math.max(1, opts.limit * 2))),
    sort: "published",
    order: "desc",
    select: "DOI,title,author,abstract,issued,container-title,is-referenced-by-count,URL,subject,type",
  })
  // 出版日过滤：Crossref 的 from-pub-date 要求 YYYY-MM-DD
  params.set("filter", `from-pub-date:${opts.since ?? "2000-01-01"}`)
  if (opts.mailto) params.set("mailto", opts.mailto)
  try {
    const r = await getText(`https://api.crossref.org/works?${params.toString()}`, opts)
    if (!r.ok) return { source: "crossref", papers: [], error: httpError(r.status, r.text, "crossref"), requests: 1 }
    const parsed = JSON.parse(r.text) as { message?: { "total-results"?: number } }
    const total = typeof parsed.message?.["total-results"] === "number" ? parsed.message["total-results"] : undefined
    return { source: "crossref", papers: parseCrossref(parsed), ...(total !== undefined ? { total } : {}), requests: 1 }
  } catch (err) {
    return { source: "crossref", papers: [], error: `Crossref 请求异常：${(err as Error).message}`, requests: 1 }
  }
}

// ────────────────────────────── PubMed ──────────────────────────────

/** PubMed efetch XML → Paper（纯函数）。摘要可能有多个 Label 段，拼成一段并保留段名。 */
export function parsePubmedXml(xml: string): Paper[] {
  const out: Paper[] = []
  const re = /<PubmedArticle>([\s\S]*?)<\/PubmedArticle>/g
  for (let m = re.exec(xml); m; m = re.exec(xml)) {
    const a = m[1]
    const pmid = tagText(a, "PMID")
    const title = squish(tagText(a, "ArticleTitle"))
    if (!pmid || !title) continue
    const sections: string[] = []
    const absRe = /<Abstract>([\s\S]*?)<\/Abstract>/
    const abs = absRe.exec(a)
    if (abs) {
      const seg = /<AbstractText(?:\s+Label="([^"]*)")?(?:\s+[^>]*)?>([\s\S]*?)<\/AbstractText>/g
      for (let s = seg.exec(abs[1]); s; s = seg.exec(abs[1])) {
        const label = s[1] ? `${s[1]}: ` : ""
        const text = squish(decodeXml(s[2]))
        if (text) sections.push(`${label}${text}`)
      }
    }
    const doi = (/<ELocationID EIdType="doi"[^>]*>([\s\S]*?)<\/ELocationID>/.exec(a)?.[1] ?? "") ||
      (/<ArticleId IdType="doi">([\s\S]*?)<\/ArticleId>/.exec(a)?.[1] ?? "")
    const journal = squish(tagText(a, "Title")) // Journal/Title
    const pubDateBlock = /<PubDate>([\s\S]*?)<\/PubDate>/.exec(a)?.[1] ?? ""
    const year = tagText(pubDateBlock, "Year")
    const month = tagText(pubDateBlock, "Month")
    const day = tagText(pubDateBlock, "Day")
    const published = year ? normalizeDate(`${year}-${month || "1"}-${day || "1"}`) : ""
    const authors: string[] = []
    const authorRe = /<Author(?:\s[^>]*)?>([\s\S]*?)<\/Author>/g
    for (let au = authorRe.exec(a); au; au = authorRe.exec(a)) {
      const name = [tagText(au[1], "ForeName"), tagText(au[1], "LastName")].filter(Boolean).join(" ").trim() ||
        tagText(au[1], "CollectiveName")
      if (name) authors.push(name)
    }
    out.push({
      id: `pubmed:${pmid}`,
      source: "pubmed",
      title,
      abstract: sections.join(" "),
      authors,
      published,
      url: `https://pubmed.ncbi.nlm.nih.gov/${pmid}/`,
      ...(normalizeDoi(doi) ? { doi: normalizeDoi(doi) } : {}),
      ...(journal ? { venue: journal } : {}),
      ...(/<PublicationType[^>]*>([\s\S]*?)<\/PublicationType>/.test(a) ? { type: tagText(a, "PublicationType") } : {}),
    })
  }
  return out
}

/** PubMed 检索（esearch 取 id → efetch 取摘要；两请求间留间隔避免 3 req/s 限流）。 */
export async function searchPubmed(opts: SearchOptions): Promise<SourceResult> {
  const retmax = Math.min(50, Math.max(1, opts.limit))
  const esParams = new URLSearchParams({
    db: "pubmed",
    term: opts.query,
    retmax: String(retmax),
    retmode: "json",
    sort: "date",
    ...(opts.since ? { datetype: "pdat", mindate: opts.since.replace(/-/g, "/"), maxdate: new Date().toISOString().slice(0, 10).replace(/-/g, "/") } : {}),
    ...(opts.mailto ? { email: opts.mailto } : {}),
    tool: "gebai-agent",
  })
  let requests = 0
  try {
    const search = await getText(`https://eutils.ncbi.nlm.nih.gov/entrez/eutils/esearch.fcgi?${esParams.toString()}`, opts)
    requests += 1
    if (!search.ok) return { source: "pubmed", papers: [], error: httpError(search.status, search.text, "pubmed"), requests }
    const parsed = JSON.parse(search.text) as { esearchresult?: { count?: string; idlist?: string[] } }
    const ids = parsed.esearchresult?.idlist ?? []
    const total = Number(parsed.esearchresult?.count ?? "") || undefined
    if (!ids.length) return { source: "pubmed", papers: [], ...(total !== undefined ? { total } : {}), requests }
    await new Promise((r) => setTimeout(r, 400)) // 官方建议无 key 时 ≤3 req/s
    const fetchParams = new URLSearchParams({ db: "pubmed", id: ids.join(","), retmode: "xml" })
    const ef = await getText(`https://eutils.ncbi.nlm.nih.gov/entrez/eutils/efetch.fcgi?${fetchParams.toString()}`, opts)
    requests += 1
    if (!ef.ok) return { source: "pubmed", papers: [], error: httpError(ef.status, ef.text, "pubmed"), requests }
    return { source: "pubmed", papers: parsePubmedXml(ef.text), ...(total !== undefined ? { total } : {}), requests }
  } catch (err) {
    return { source: "pubmed", papers: [], error: `PubMed 请求异常：${(err as Error).message}`, requests }
  }
}

// ────────────────────────────── bioRxiv / medRxiv ──────────────────────────────

interface BiorxivItem {
  title?: string
  abstract?: string
  authors?: string
  doi?: string
  date?: string
  version?: string
  type?: string
  category?: string
  published?: string
}

/** bioRxiv/medRxiv 明细 → Paper（纯函数）。注意：接口只有日期区间，没有关键词检索。 */
export function parseBiorxiv(json: unknown, server: "biorxiv" | "medrxiv"): Paper[] {
  const collection = (json as { collection?: BiorxivItem[] } | null)?.collection
  if (!Array.isArray(collection)) return []
  const out: Paper[] = []
  const seen = new Set<string>()
  for (const it of collection) {
    const doi = normalizeDoi(it.doi ?? "")
    const title = squish(it.title ?? "")
    if (!doi || !title) continue
    // 同一 DOI 的多个版本：只留最新（接口按日期升序返回，后来的覆盖前面的）
    if (seen.has(doi)) {
      const idx = out.findIndex((p) => p.doi === doi)
      if (idx >= 0) out.splice(idx, 1)
    }
    seen.add(doi)
    out.push({
      id: `${server}:${doi}`,
      source: server,
      title,
      abstract: squish(it.abstract ?? ""),
      authors: (it.authors ?? "").split(";").map((s) => squish(s)).filter(Boolean),
      published: normalizeDate(it.date ?? it.published ?? ""),
      url: `https://www.${server}.org/content/${doi}`,
      doi,
      venue: server === "biorxiv" ? "bioRxiv" : "medRxiv",
      ...(it.category ? { tags: [it.category] } : {}),
      type: it.type || "preprint",
    })
  }
  return out
}

/** 关键词过滤（bioRxiv 无检索接口：取日期区间内的全量后在本地按词命中过滤）。 */
export function filterByKeywords(papers: Paper[], query: string): Paper[] {
  const terms = query
    .toLowerCase()
    .split(/[\s,，、]+/)
    .map((t) => t.trim())
    .filter((t) => t.length >= 2)
  if (!terms.length) return papers
  return papers.filter((p) => {
    const hay = `${p.title} ${p.abstract} ${(p.tags ?? []).join(" ")}`.toLowerCase()
    return terms.some((t) => hay.includes(t))
  })
}

/** bioRxiv/medRxiv 检索：按 `since` 到今天的区间翻页（每页 100 条），本地关键词过滤。 */
export async function searchBiorxiv(opts: SearchOptions, server: "biorxiv" | "medrxiv" = "biorxiv"): Promise<SourceResult> {
  const today = new Date().toISOString().slice(0, 10)
  const from = opts.since || new Date(Date.now() - 14 * 86_400_000).toISOString().slice(0, 10)
  const interval = `${from}/${today}`
  let requests = 0
  const collected: Paper[] = []
  try {
    // 最多翻 3 页（300 条）：前沿追踪看的是「最近新增」，不需要全量归档
    for (let page = 0; page < 3; page++) {
      const r = await getText(`https://api.${server}.org/details/${server}/${interval}/${page * 100}`, opts)
      requests += 1
      if (!r.ok) {
        if (collected.length) break // 前几页有货就先交，不因翻页失败丢掉结果
        return { source: server, papers: [], error: httpError(r.status, r.text, server), requests }
      }
      const parsed = JSON.parse(r.text) as { messages?: Array<{ total?: string; count?: number }> }
      const pagePapers = parseBiorxiv(parsed, server)
      collected.push(...pagePapers)
      const count = parsed.messages?.[0]?.count ?? pagePapers.length
      if (count < 100) break
      await new Promise((res) => setTimeout(res, 300))
    }
    const filtered = filterByKeywords(collected, opts.query)
    return { source: server, papers: filtered, total: collected.length, requests }
  } catch (err) {
    return { source: server, papers: collected, total: collected.length, error: `${server} 请求异常：${(err as Error).message}`, requests }
  }
}

// ────────────────────────────── 编排：多源并发 + 去重 + 排序 ──────────────────────────────

export const ALL_SOURCES: SourceName[] = ["arxiv", "openalex", "crossref", "pubmed", "biorxiv", "medrxiv"]

/** 解析源名清单（支持 `all`、逗号分隔、别名）；未知名忽略。 */
export function resolveSources(input: string[] | undefined | null): SourceName[] {
  const raw = (input ?? []).flatMap((s) => String(s).split(",")).map((s) => s.trim().toLowerCase()).filter(Boolean)
  if (!raw.length || raw.includes("all")) return [...ALL_SOURCES]
  const dm: Record<string, SourceName> = { "medrxiv": "medrxiv", "med-rxiv": "medrxiv" }
  const out: SourceName[] = []
  for (const name of raw) {
    const hit = dm[name] ?? (ALL_SOURCES.includes(name as SourceName) ? (name as SourceName) : undefined)
    if (hit && !out.includes(hit)) out.push(hit)
  }
  return out
}

/** 去重键：DOI 优先（跨源同一篇的唯一硬标识），其次**归一标题**——
 *  不可用 arXiv id 当跨源键：arXiv 预印本与正式出版的两条记录里只有标题是共同信息。 */
function dedupeKey(p: Paper): string {
  if (p.doi) return `doi:${p.doi}`
  return `t:${p.title.toLowerCase().replace(/[^\p{L}\p{N}]+/gu, "")}`
}

/**
 * 合并多源结果：去重（保留信息更全的那条，并把另一源的 id 记进 `alsoIn`）+ 排序。
 * 排序口径可解释：`date`（默认，新的在前）/ `citations`（被引多的在前，无被引垫底）/ `relevance`（保持源侧顺序）。
 */
export function mergePapers(results: SourceResult[], opts: { sort?: "date" | "citations" | "relevance"; limit?: number } = {}): Array<Paper & { alsoIn?: SourceName[] }> {
  const byId = new Map<string, Paper & { alsoIn?: SourceName[] }>()
  for (const r of results) {
    for (const p of r.papers) {
      const key = dedupeKey(p)
      const prev = byId.get(key)
      if (!prev) {
        byId.set(key, { ...p })
        continue
      }
      // 保留「摘要更长 / 有被引数 / 有 venue」的那条：同一篇论文不同源的信息量不一样
      const richer = (a: Paper, b: Paper): Paper => (b.abstract.length > a.abstract.length ? b : a)
      const winner = richer(prev, p)
      const loser = winner === prev ? p : prev
      const alsoIn: SourceName[] = [...(prev.alsoIn ?? []), ...((p as Paper & { alsoIn?: SourceName[] }).alsoIn ?? [])]
      if (loser.source !== winner.source && !alsoIn.includes(loser.source)) alsoIn.push(loser.source)
      byId.set(key, {
        ...winner,
        citations: Math.max(prev.citations ?? 0, p.citations ?? 0) || undefined,
        venue: winner.venue ?? loser.venue,
        pdfUrl: winner.pdfUrl ?? loser.pdfUrl,
        doi: winner.doi ?? loser.doi,
        ...(alsoIn.length ? { alsoIn: [...new Set(alsoIn)] } : {}),
      })
    }
  }
  const list = [...byId.values()]
  const sort = opts.sort ?? "date"
  if (sort === "date") list.sort((a, b) => (b.published || "").localeCompare(a.published || ""))
  else if (sort === "citations") list.sort((a, b) => (b.citations ?? -1) - (a.citations ?? -1) || (b.published || "").localeCompare(a.published || ""))
  return opts.limit && opts.limit > 0 ? list.slice(0, opts.limit) : list
}

/** 多源并发检索（单源失败只记 errors，不影响其余）。 */
export async function searchAll(
  opts: SearchOptions & { sources?: SourceName[] },
): Promise<{ results: SourceResult[]; papers: Array<Paper & { alsoIn?: SourceName[] }>; errors: string[]; requests: number }> {
  const sources = opts.sources?.length ? opts.sources : [...ALL_SOURCES]
  const tasks = sources.map((s) => {
    if (s === "arxiv") return searchArxiv(opts)
    if (s === "openalex") return searchOpenAlex(opts)
    if (s === "crossref") return searchCrossref(opts)
    if (s === "pubmed") return searchPubmed(opts)
    return searchBiorxiv(opts, s)
  })
  const settled = await Promise.allSettled(tasks)
  const results: SourceResult[] = settled.map((r, i) =>
    r.status === "fulfilled" ? r.value : { source: sources[i], papers: [], error: `内部异常：${String(r.reason)}`, requests: 0 },
  )
  const errors = results.filter((r) => r.error).map((r) => r.error!)
  const requests = results.reduce((n, r) => n + r.requests, 0)
  return { results, papers: mergePapers(results), errors, requests }
}

// ────────────────────────────── 单篇取详情 ──────────────────────────────

/** 按 id/doi/arxiv-id/PMID 取单篇（arXiv 走 id_list；DOI 走 Crossref 再回落 OpenAlex）。
 *  `opts.query` 不参与——fetchPaper 只需要 `id`，保留 SearchOptions 是为了复用连接/沙箱/取消参数。 */
export async function fetchPaper(opts: SearchOptions & { id: string }): Promise<{ paper?: Paper; error?: string; requests: number }> {
  const raw = opts.id.trim()
  const m = /^(arxiv|openalex|crossref|pubmed|biorxiv|medrxiv):(.+)$/i.exec(raw)
  const source = m ? (m[1].toLowerCase() as SourceName) : undefined
  const key = m ? m[2] : raw
  let requests = 0
  try {
    if (source === "arxiv" || (!source && /^\d{4}\.\d{4,5}(v\d+)?$/.test(key))) {
      const id = key.replace(/v\d+$/, "")
      const r = await getText(`http://export.arxiv.org/api/query?id_list=${encodeURIComponent(id)}&max_results=1`, opts)
      requests += 1
      if (!r.ok) return { error: httpError(r.status, r.text, "arxiv"), requests }
      const papers = parseArxivAtom(r.text)
      return papers.length ? { paper: papers[0], requests } : { error: `arXiv 未找到 ${id}`, requests }
    }
    if (source === "pubmed" || (!source && /^\d{6,9}$/.test(key))) {
      const r = await getText(`https://eutils.ncbi.nlm.nih.gov/entrez/eutils/efetch.fcgi?db=pubmed&id=${encodeURIComponent(key)}&retmode=xml`, opts)
      requests += 1
      if (!r.ok) return { error: httpError(r.status, r.text, "pubmed"), requests }
      const papers = parsePubmedXml(r.text)
      return papers.length ? { paper: papers[0], requests } : { error: `PubMed 未找到 PMID ${key}`, requests }
    }
    const doi = normalizeDoi(source === "crossref" || source === "openalex" ? key : raw)
    // DOI 形态校验（`10.xxxx/suffix`）：不校验的话任意串都会拿去查 Crossref，
    // 用户看到的会是源侧 404/400 而不是「你给的东西不是论文标识」——后者才是可行动的。
    if (!doi || !/^10\.\d{3,9}\/\S+$/.test(doi)) return { error: `无法识别的论文标识：${raw}（支持 arxiv:ID / doi:10.xxxx/yyy / pubmed:PMID / openalex:Wxxxx，或裸 DOI / arXiv id / PMID）`, requests }
    // Crossref 优先（元数据规范），失败（如限流）回落 OpenAlex
    const cr = await getText(`https://api.crossref.org/works/${encodeURIComponent(doi)}${opts.mailto ? `?mailto=${encodeURIComponent(opts.mailto)}` : ""}`, opts)
    requests += 1
    if (cr.ok) {
      const parsed = JSON.parse(cr.text) as { message?: CrossrefItem }
      const papers = parseCrossref({ message: { items: parsed.message ? [parsed.message] : [] } })
      if (papers.length) return { paper: papers[0], requests }
    }
    const oa = await getText(`https://api.openalex.org/works/https://doi.org/${encodeURIComponent(doi)}?select=${OPENALEX_SELECT}`, opts)
    requests += 1
    if (oa.ok) {
      const parsed = JSON.parse(oa.text) as OpenAlexWork & { results?: OpenAlexWork[] }
      const papers = parseOpenAlex({ results: Array.isArray(parsed.results) ? parsed.results : [parsed] })
      if (papers.length) return { paper: papers[0], requests }
    }
    return { error: `未找到 DOI ${doi}（Crossref${cr.ok ? "" : ` HTTP ${cr.status}`} / OpenAlex${oa.ok ? "" : ` HTTP ${oa.status}`}）`, requests }
  } catch (err) {
    return { error: `取详情异常：${(err as Error).message}`, requests }
  }
}
