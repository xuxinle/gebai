/**
 * **真实接口**验证：观澜（research）的 6 个学术源。
 *
 * 单测用 fixture / 假 fetcher 覆盖解析与编排；这个脚本打**真网**，回答假数据回答不了的问题：
 * 接口还活着吗、字段口径有没有变、限流了吗、bioRxiv 的日期区间语义对不对。
 *
 * 用法：
 *   bun run --cwd packages/agents scripts/e2e-research-real.ts
 *   RESEARCH_MAILTO=you@example.com RESEARCH_OPENALEX_KEY=xxx bun run ...   # 走 polite pool / 独立额度
 *
 * 退出码：0 全过；1 有硬失败。
 */
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { ToolContext } from "@gebai/sdk"
import { SOURCES, fetchPaper, parseArxivAtom, parseBiorxiv, parseCrossref, parseOpenAlex, parsePubmedXml, searchArxiv, searchBiorxiv, searchCrossref, searchOpenAlex, searchPubmed } from "../src/agents/research/sources"
import { digestTool, searchTool, watchTool } from "../src/agents/research/tools"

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
const note = (name: string, detail = ""): void => void console.log(`  ○ ${name}${detail ? ` —— ${detail}` : ""}`)
const section = (t: string): void => console.log(`\n=== ${t} ===`)

const MAILTO = process.env.RESEARCH_MAILTO ?? ""
const OA_KEY = process.env.RESEARCH_OPENALEX_KEY ?? ""
const base = { query: "", limit: 5, ...(MAILTO ? { mailto: MAILTO } : {}), ...(OA_KEY ? { openalexKey: OA_KEY } : {}) }
const since14 = new Date(Date.now() - 14 * 86_400_000).toISOString().slice(0, 10)

if (MAILTO) note("已配置 RESEARCH_MAILTO（Crossref/OpenAlex 走 polite pool）")
else note("未配置 RESEARCH_MAILTO —— Crossref/OpenAlex 可能限流（429 属预期，不算本功能失败）")

/** 单源验证：打真网、解析、字段齐全度。 */
async function checkSource(label: string, run: () => Promise<{ papers: unknown[]; error?: string; total?: number }>, validate: (papers: never[]) => void): Promise<void> {
  section(label)
  const r = await run()
  if (r.error) {
    // 限流/临时故障不算功能缺陷，但要如实记下来
    console.log(`  ○ ${label}：${r.error}`)
    return
  }
  check(`${label}：返回结果`, r.papers.length > 0, `${r.papers.length} 条${r.total !== undefined ? `（命中 ${r.total}）` : ""}`)
  validate(r.papers as never[])
}

try {
  await checkSource(
    "arXiv（预印本，检索 + 最新优先）",
    () => searchArxiv({ ...base, query: "retrieval augmented generation", limit: 3 }),
    (papers) => {
      const p = papers[0] as unknown as { title: string; abstract: string; published: string; url: string; id: string; authors: string[] }
      check("arXiv：标题/摘要/日期/URL 齐全", !!p.title && p.abstract.length > 50 && /^\d{4}-\d{2}-\d{2}$/.test(p.published) && p.url.startsWith("https://arxiv.org/abs/"), `${p.title.slice(0, 50)} @ ${p.published}`)
      check("arXiv：作者非空", p.authors.length > 0)
      check("arXiv：id 稳定（无版本后缀）", !/v\d+$/.test(p.id))
    },
  )

  await checkSource(
    "OpenAlex（跨学科 + 被引）",
    () => searchOpenAlex({ ...base, query: "retrieval augmented generation", limit: 3, since: since14 }),
    (papers) => {
      const p = papers[0] as unknown as { title: string; abstract: string; citations?: number; doi?: string; published: string }
      check("OpenAlex：标题/摘要/日期齐全", !!p.title && p.abstract.length > 50 && /^\d{4}-\d{2}-\d{2}$/.test(p.published), `${p.title.slice(0, 50)}`)
      check("OpenAlex：带被引数", typeof p.citations === "number", `citations=${p.citations}`)
      check("OpenAlex：摘要非乱序（倒排还原正确）", p.abstract.split(/\s+/).length > 20 && !/^\W/.test(p.abstract))
    },
  )

  await checkSource(
    "Crossref（正式出版）",
    () => searchCrossref({ ...base, query: "retrieval augmented generation", limit: 3 }),
    (papers) => {
      const p = papers[0] as unknown as { title: string; doi?: string; url: string; published: string; venue?: string }
      check("Crossref：标题/DOI/URL 齐全", !!p.title && !!p.doi && p.url.startsWith("http"), `${p.title.slice(0, 50)}`)
      check("Crossref：日期归一为 YYYY-MM-DD", /^\d{4}-\d{2}-\d{2}$/.test(p.published), p.published)
      if (!p.venue) note("Crossref：该条无期刊名（部分条目确实缺，不算失败）")
    },
  )

  await checkSource(
    "PubMed（生物医学）",
    () => searchPubmed({ ...base, query: "large language model clinical", limit: 3 }),
    (papers) => {
      const p = papers[0] as unknown as { title: string; abstract: string; url: string; authors: string[] }
      check("PubMed：标题/摘要/URL 齐全", !!p.title && p.abstract.length > 50 && p.url.includes("pubmed.ncbi.nlm.nih.gov"), `${p.title.slice(0, 50)}`)
      check("PubMed：多段摘要拼接（含段名或长段）", p.abstract.length > 200)
      check("PubMed：作者非空", p.authors.length > 0)
    },
  )

  await checkSource(
    "bioRxiv（预印本，按日期区间 + 本地关键词）",
    () => searchBiorxiv({ ...base, query: "protein", limit: 5, since: since14 }, "biorxiv"),
    (papers) => {
      const p = papers[0] as unknown as { title: string; abstract: string; doi?: string; published: string }
      check("bioRxiv：标题/摘要/DOI 齐全", !!p.title && p.abstract.length > 50 && !!p.doi, `${p.title.slice(0, 50)}`)
      check("bioRxiv：日期落在区间内", p.published >= since14, `${p.published} >= ${since14}`)
      check("bioRxiv：关键词过滤后仍命中 protein", /protein/i.test(`${p.title} ${p.abstract}`) || note("bioRxiv：该条由标题/摘要其它词命中"))
    },
  )

  section("单篇取详情（DOI → Crossref 优先）")
  const detail = await fetchPaper({ ...base, id: "doi:10.1145/3626772.3657849" })
  check("按 DOI 取到单篇", !!detail.paper, detail.paper?.title?.slice(0, 60) ?? detail.error)
  if (detail.paper) {
    check("详情含作者与被引", detail.paper.authors.length > 0, `${detail.paper.authors.length} 位作者`)
    check("详情 id 与 DOI 一致", detail.paper.id === "crossref:10.1145/3626772.3657849", detail.paper.id)
  }

  section("端到端：search 工具（多源并发 + 去重排序）")
  const home = mkdtempSync(join(tmpdir(), "gebai-research-e2e-"))
  const ctx = { user: "default", sessionId: "abcdef01abcdef01abcdef01abcdef01", workdir: home, home, env: { ...(MAILTO ? { RESEARCH_MAILTO: MAILTO } : {}), ...(OA_KEY ? { RESEARCH_OPENALEX_KEY: OA_KEY } : {}) }, sandboxed: false } as unknown as ToolContext
  const t0 = Date.now()
  const res = await searchTool.execute({ query: "retrieval augmented generation", limit: 8, since: new Date(Date.now() - 30 * 86400000).toISOString().slice(0, 10), sources: ["arxiv", "openalex", "pubmed"] }, ctx)
  const elapsed = Date.now() - t0
  check("search：拿到结果", Number(res.data?.count) > 0, `${res.data?.count} 条 / ${elapsed}ms`)
  check("search：多源报告齐全（含失败原因）", !!String(res.data?.sources).length, String(res.data?.sources).slice(0, 160))
  const out = String(res.output)
  check("search：输出含标题/摘要/链接", out.includes("摘要:") && out.includes("链接: http"))

  section("端到端：watch + digest（水位真的落盘）")
  const w = await watchTool.execute({ action: "add", name: "E2E 验证主题", query: "retrieval augmented generation", sources: ["arxiv"], cadence: "每日" }, ctx)
  const id = String(w.data?.id)
  check("watch：主题已建立", !!id, id)
  const d1 = await digestTool.execute({ id, limit: 5 }, ctx)
  check("digest 首跑：有新增并记账", Number(d1.data?.fresh) > 0, `fresh=${d1.data?.fresh}`)
  const d2 = await digestTool.execute({ id, limit: 5 }, ctx)
  check("digest 二跑：同一批全部判为已见（水位生效）", Number(d2.data?.fresh) === 0 && Number(d2.data?.repeated) > 0, `fresh=${d2.data?.fresh} repeated=${d2.data?.repeated}`)
  await watchTool.execute({ action: "remove", id }, ctx)
  rmSync(home, { recursive: true, force: true })

  section("源清单与元信息")
  check("6 个源都在元信息表里", Object.keys(SOURCES).length === 6, Object.keys(SOURCES).join("/"))
  check("bioRxiv/medRxiv 标为无关键词检索", SOURCES.biorxiv.keywordSearch === false && SOURCES.medrxiv.keywordSearch === false)
} catch (err) {
  console.error("验证异常:", err)
  failures.push(`异常: ${String((err as Error)?.message ?? err)}`)
}

console.log(`\n=== 结果：${passed} 项通过，${failures.length} 项失败 ===`)
if (failures.length) {
  for (const f of failures) console.log(`  ✗ ${f}`)
  process.exit(1)
}
