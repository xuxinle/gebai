/**
 * 追踪状态存储：`{GEBAI_HOME}/data/research/`——主题清单 + 已见论文的**水位**。
 *
 * ## 为什么要落盘一份"已见过什么"
 *
 * 前沿追踪的核心动作是 **digest（增量）**：每次只看「自上次以来新出现的」。
 * 没有水位，模型每次都得重新判断"哪条是新的"——它只能靠上下文里的历史列表比对，
 * 而上下文会被压缩、会话会换、任务会由定时器在无人时触发。所以水位必须是**文件**，
 * 不是模型记忆。
 *
 * ## 两个文件，各司其职
 *
 * - `watches.json`：追踪主题（关键词 / 源 / 频率 / 上次运行时间）——**人可编辑**、
 *   也是定时任务读的配置面。
 * - `seen/{watchId}.json`：该主题已见过的论文 id 集合（带首次见到的时间）。
 *   单独成文件是为了让 `watches.json` 保持小而稳定（人改它不会被几千条 id 淹没）。
 *
 * 写操作一律 `原子写`（临时文件 + rename）：定时任务与人工操作可能同时触发，
 * 半写文件会让下次读取直接解析失败——那等于把追踪链条断掉。
 */
import { existsSync } from "node:fs"
import { mkdir, readFile, rename, writeFile } from "node:fs/promises"
import { dirname, join } from "node:path"
import { dataSubdir } from "@gebai/sdk/node"
import type { Paper } from "./sources"

/** 一个追踪主题。 */
export interface Watch {
  id: string
  /** 人可读名字（也用于 digest 标题）。 */
  name: string
  /** 检索查询（各源按自己的语法解释）。 */
  query: string
  /** 关注的源（缺省全部）。 */
  sources: string[]
  /** 期望的检查节奏（cron 描述或自然语言；仅记录，供定时任务与提示词参考）。 */
  cadence?: string
  /** 附加过滤词（论文标题/摘要须含其中任一个才算命中；空则不过滤）。 */
  mustInclude?: string[]
  /** 排除词（命中即丢弃，如 "survey" 过滤掉综述）。 */
  exclude?: string[]
  createdAt: string
  updatedAt: string
  /** 上次执行 digest 的时间（RFC3339）。 */
  lastRunAt?: string
  /** 上次执行拿到的论文数（诊断用）。 */
  lastCount?: number
}

/** 一个主题的水位：已见过的论文（id → 首次见到的时间）。 */
export interface SeenState {
  watchId: string
  updatedAt: string
  /** id → ISO 时间（只存 id 与时间，不存正文——正文由源侧随时可取）。 */
  seen: Record<string, string>
}

/** 已见 id 的保留上限（超出丢最旧的）：防止文件随年月无界增长。 */
export const SEEN_LIMIT = 10_000

/** 研究数据根（`{GEBAI_HOME}/data/research`）。 */
export function researchDir(home: string): string {
  return dataSubdir(home, "research")
}

function watchesPath(home: string): string {
  return join(researchDir(home), "watches.json")
}

function seenPath(home: string, watchId: string): string {
  return join(researchDir(home), "seen", `${safeId(watchId)}.json`)
}

/** 主题 id 的安全形式（文件名）：ASCII 部分转 slug；**名字里带非 ASCII 字符时追加内容哈希后缀**。
 *
 * 为何要哈希后缀：只做 slug 会把中文整段抹掉——「RAG 前沿」与「RAG 综述」会同时变成 `rag`，
 * 第二个保存直接覆盖第一个（同一个主题「名字变了但查询还是旧的」这种最难查的错）。
 * 哈希取原名（稳定：同名必同 id；含非 ASCII 时才加，纯英文名保持可读）。 */
export function safeId(id: string): string {
  const src = String(id).trim()
  const slug = src
    .toLowerCase()
    .replace(/[^a-z0-9_-]+/g, "-")
    .replace(/^-+|-+$/g, "")
  let h = 5381
  for (let i = 0; i < src.length; i++) h = ((h << 5) + h + src.charCodeAt(i)) >>> 0
  const hash = h.toString(36)
  // 纯 ASCII 且 slug 非空：可读优先（rag / rag-2 这种）
  if (slug && /^[\x20-\x7e]*$/.test(src)) return slug
  return slug ? `${slug}-${hash}` : `w${hash}`
}

/** 从名字自动生成 id（显式给 id 时用给的）。 */
export function makeWatchId(name: string, existing: string[] = []): string {
  const base = safeId(name)
  if (!existing.includes(base)) return base
  for (let i = 2; i < 1000; i++) {
    const candidate = `${base}-${i}`
    if (!existing.includes(candidate)) return candidate
  }
  return `${base}-${Date.now().toString(36)}`
}

/** 原子写：先写 .tmp 再 rename（同名 rename 在 Windows/POSIX 都是替换语义）。 */
async function atomicWrite(path: string, content: string): Promise<void> {
  await mkdir(dirname(path), { recursive: true })
  const tmp = `${path}.${process.pid}.${Date.now()}.tmp`
  await writeFile(tmp, content, "utf8")
  await rename(tmp, path)
}

const now = (): string => new Date().toISOString()

/** 读主题清单（文件缺失/损坏 → 空表，不抛：追踪状态坏掉不该让工具整个不可用）。 */
export async function loadWatches(home: string): Promise<Watch[]> {
  const path = watchesPath(home)
  if (!existsSync(path)) return []
  try {
    const raw = JSON.parse(await readFile(path, "utf8")) as unknown
    const list = Array.isArray(raw) ? raw : (raw as { watches?: unknown })?.watches
    if (!Array.isArray(list)) return []
    return list.filter((w): w is Watch => !!w && typeof w === "object" && typeof (w as Watch).id === "string" && typeof (w as Watch).name === "string")
  } catch {
    return []
  }
}

export async function saveWatches(home: string, watches: Watch[]): Promise<void> {
  await atomicWrite(watchesPath(home), `${JSON.stringify({ version: 1, watches }, null, 2)}\n`)
}

/** 新增或更新主题（同名 id 覆盖并保留 createdAt/水位）。
 *  **无显式 id 时先按名字找已有主题**：名字相同就该是同一个主题（否则第二次保存会因
 *  makeWatchId 避重而生成 `-2`，变成两个主题各有一份水位——「改了查询却还是旧结果」）。 */
export async function upsertWatch(
  home: string,
  input: Omit<Watch, "id" | "createdAt" | "updatedAt" | "sources"> & { id?: string; sources?: string[] },
): Promise<Watch> {
  const watches = await loadWatches(home)
  const name = input.name.trim()
  const byName = name ? watches.find((w) => w.name === name) : undefined
  const id = input.id?.trim() ? safeId(input.id) : (byName?.id ?? makeWatchId(name || input.query, watches.map((w) => w.id)))
  const prev = watches.find((w) => w.id === id)
  const entry: Watch = {
    ...prev,
    id,
    name: input.name.trim() || id,
    query: input.query.trim(),
    sources: input.sources?.length ? input.sources : prev?.sources ?? [],
    ...(input.cadence !== undefined ? { cadence: input.cadence } : prev?.cadence !== undefined ? { cadence: prev.cadence } : {}),
    ...(input.mustInclude?.length ? { mustInclude: input.mustInclude } : prev?.mustInclude ? { mustInclude: prev.mustInclude } : {}),
    ...(input.exclude?.length ? { exclude: input.exclude } : prev?.exclude ? { exclude: prev.exclude } : {}),
    createdAt: prev?.createdAt ?? now(),
    updatedAt: now(),
  }
  const next = prev ? watches.map((w) => (w.id === id ? entry : w)) : [...watches, entry]
  await saveWatches(home, next)
  return entry
}

/** 删除主题（连同水位文件）。返回是否真的删掉了。 */
export async function removeWatch(home: string, id: string): Promise<boolean> {
  const watches = await loadWatches(home)
  const key = safeId(id)
  const next = watches.filter((w) => w.id !== key && w.name !== id)
  if (next.length === watches.length) return false
  await saveWatches(home, next)
  const path = seenPath(home, key)
  if (existsSync(path)) {
    const { rm } = await import("node:fs/promises")
    await rm(path, { force: true })
  }
  return true
}

/** 按 id 或名字找主题（模型两种都可能传）。 */
export async function findWatch(home: string, ref: string): Promise<Watch | undefined> {
  const watches = await loadWatches(home)
  const key = safeId(ref)
  return watches.find((w) => w.id === key) ?? watches.find((w) => w.name === ref.trim()) ?? watches.find((w) => w.id === ref.trim())
}

export async function loadSeen(home: string, watchId: string): Promise<SeenState> {
  const path = seenPath(home, watchId)
  if (!existsSync(path)) return { watchId: safeId(watchId), updatedAt: "", seen: {} }
  try {
    const raw = JSON.parse(await readFile(path, "utf8")) as Partial<SeenState>
    return { watchId: safeId(watchId), updatedAt: raw.updatedAt ?? "", seen: raw.seen && typeof raw.seen === "object" ? raw.seen : {} }
  } catch {
    // 损坏当作空水位：宁可把旧论文再报一次（人一眼能看出重复），也不要静默永远漏报
    return { watchId: safeId(watchId), updatedAt: "", seen: {} }
  }
}

/** 写入水位（超上限时按时间丢最旧的，保留最近 SEEN_LIMIT 条）。 */
export async function saveSeen(home: string, state: SeenState): Promise<SeenState> {
  const entries = Object.entries(state.seen)
  const seen =
    entries.length <= SEEN_LIMIT
      ? state.seen
      : Object.fromEntries(
          entries
            .sort((a, b) => (b[1] || "").localeCompare(a[1] || ""))
            .slice(0, SEEN_LIMIT)
            .map(([k, v]) => [k, v]),
        )
  const next: SeenState = { watchId: safeId(state.watchId), updatedAt: now(), seen }
  await atomicWrite(seenPath(home, state.watchId), `${JSON.stringify(next, null, 2)}\n`)
  return next
}

/**
 * 增量筛选：把 `papers` 分成「新的」与「见过的」，并把新的记进水位。
 * `mark=false` 时只看不记账（预览模式：先说清楚有多少新的，再决定要不要记账）。
 */
export async function splitNew(
  home: string,
  watchId: string,
  papers: Paper[],
  opts: { mark?: boolean } = {},
): Promise<{ fresh: Paper[]; repeated: number; total: number }> {
  const state = await loadSeen(home, watchId)
  const fresh: Paper[] = []
  let repeated = 0
  for (const p of papers) {
    if (state.seen[p.id]) {
      repeated += 1
      continue
    }
    fresh.push(p)
  }
  if (opts.mark !== false && fresh.length) {
    const stamp = now()
    for (const p of fresh) state.seen[p.id] = stamp
    await saveSeen(home, state)
  }
  return { fresh, repeated, total: papers.length }
}

/** 记下本次执行时间与条数（写回主题条目，供「上次运行」判断与提示词参考）。 */
export async function touchWatch(home: string, watchId: string, count: number): Promise<void> {
  const watches = await loadWatches(home)
  const key = safeId(watchId)
  const idx = watches.findIndex((w) => w.id === key)
  if (idx < 0) return
  watches[idx] = { ...watches[idx], lastRunAt: now(), lastCount: count }
  await saveWatches(home, watches)
}

/** 关键词过滤（mustInclude 任一命中即留；exclude 任一命中即丢）——纯函数，测试友好。 */
export function applyFilters<T extends { title: string; abstract: string }>(papers: T[], filters: { mustInclude?: string[]; exclude?: string[] }): T[] {
  const lower = (s: string) => s.toLowerCase()
  const inc = (filters.mustInclude ?? []).map(lower).filter(Boolean)
  const exc = (filters.exclude ?? []).map(lower).filter(Boolean)
  return papers.filter((p) => {
    const hay = lower(`${p.title} ${p.abstract}`)
    if (exc.some((t) => hay.includes(t))) return false
    if (inc.length && !inc.some((t) => hay.includes(t))) return false
    return true
  })
}
