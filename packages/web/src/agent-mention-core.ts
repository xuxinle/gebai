/**
 * 输入框 `@` 引用子Agent 的纯逻辑（无 DOM、无网络，可单测）。
 * DOM 绑定与画在同名 `agent-mention.ts`。
 */

/** 候选条目：一行的全部展示信息（名称是唯一事实，描述与装载态只用于辅助辨认）。 */
export interface MentionCandidate {
  name: string
  description: string
  /** 已装载到进程/会话（列表里给出弱标记，用户据以判断「引用它是否需要再装载」）。 */
  loaded: boolean
}

/** 正在输入的 @ 片段：`@` 的位置、光标位置与其间的查询词。 */
export interface MentionSpan {
  /** `@` 的下标。 */
  start: number
  /** 光标位置（片段终点，不含）。 */
  end: number
  /** `@` 与光标之间的字符（不含 `@`）。 */
  query: string
}

/** 片段内允许的字符：字母（含中文，用户会用用途关键词搜）、数字与下划线。
 *  标点与空白一律终止片段——`@co,` 里的逗号、`@co-x` 里的连字符不属于查询词。 */
const NAME_CHAR = /[\p{L}\p{N}_]/u

/** 候选行数上限（超出部分靠继续输入收窄，而不是让弹窗长到盖住会话区）。 */
export const MENTION_LIMIT = 50

/**
 * 从光标往前找一个**仍可继续输入**的 @ 片段。
 *
 * 判据三条：`@` 前面是空白或行首（`a@b` 这类邮箱/代码片段不算引用）、`@` 与光标之间
 * 只有名称字符、中间没有空白（敲了空格就说明这段引用已经写完）。
 */
export function detectMention(text: string, caret: number): MentionSpan | null {
  const pos = Math.max(0, Math.min(Math.trunc(caret), text.length))
  let i = pos - 1
  while (i >= 0 && NAME_CHAR.test(text[i]!)) i--
  if (i < 0 || text[i] !== "@") return null
  if (i > 0 && !/\s/.test(text[i - 1]!)) return null
  return { start: i, end: pos, query: text.slice(i + 1, pos) }
}

/** 一处已完成的引用：起止下标（`[start, end)`）与引用的子Agent 名。 */
export interface MentionRef {
  start: number
  end: number
  name: string
}

/**
 * 扫出文本里**已成句**的 `@name` 引用（输入框内高亮用）。
 *
 * 与 `detectMention` 的区别：那里看的是「光标处正在敲的片段」（可能还没写完），这里看的是
 * 「整段文本里已经写完的引用」——`.name` 必须是**清单里真实存在**的子Agent 名（逐字全等，
 * 大小写敏感）。这一条同时担两个责任：① 只给真引用上高亮，`@某人`、邮箱、代码片段不会被染色；
 * ② 名称按长度从长到短匹配，`@code` 不会把 `@coding_devops` 的前缀吞掉。
 *
 * 判据与 `detectMention` 同源：`@` 处于行首或空白之后，名字后面紧跟行尾、空白或标点
 * （标点也算结束，用户常写 `@code，帮我看下`——中文标点后不应该整段失效）。
 */
export function scanMentions(text: string, names: readonly string[]): MentionRef[] {
  if (!text || !names.length) return []
  // 最长优先：短名是长名的前缀时（code / coding_devops）不能让短名先吃
  const sorted = [...new Set(names)].sort((a, b) => b.length - a.length)
  const out: MentionRef[] = []
  let i = 0
  while (i < text.length) {
    const at = text.indexOf("@", i)
    if (at < 0) break
    // `@` 必须在行首或空白之后（与 detectMention 同一条判据）
    if (at > 0 && !/\s/.test(text[at - 1]!)) {
      i = at + 1
      continue
    }
    const rest = text.slice(at + 1)
    const hit = sorted.find((n) => rest.startsWith(n) && !NAME_CHAR.test(rest[n.length] ?? ""))
    if (!hit) {
      i = at + 1
      continue
    }
    out.push({ start: at, end: at + 1 + hit.length, name: hit })
    i = at + 1 + hit.length
  }
  return out
}

/**
 * 按查询词筛候选：名称前缀命中 > 名称包含命中 > 描述包含命中；**同档内按最近使用排序**
 * （`recent` 为「最近使用过的名字」，越靠前越新；未用过的保持清单原序垫后）。
 *
 * 为什么档位优先于最近使用：搜 `@co` 时把一个只靠描述命中的旧条目顶到 `code` 前面，是在跟用户
 * 刚敲的字符较劲；而空查询（刚敲 `@`）时全部同档，纯粹就是最近使用排序——那正是最常用的场景。
 */
export function filterMentions(list: MentionCandidate[], query: string, limit = MENTION_LIMIT, recent: readonly string[] = []): MentionCandidate[] {
  const q = query.trim().toLowerCase()
  const scored: Array<{ c: MentionCandidate; rank: number }> = []
  for (const c of list) {
    if (!q) {
      scored.push({ c, rank: 0 })
      continue
    }
    const name = c.name.toLowerCase()
    const rank = name.startsWith(q) ? 0 : name.includes(q) ? 1 : c.description.toLowerCase().includes(q) ? 2 : -1
    if (rank >= 0) scored.push({ c, rank })
  }
  const seen = new Map<string, number>()
  recent.forEach((n, i) => {
    if (!seen.has(n)) seen.set(n, i)
  })
  scored.sort((a, b) => {
    if (a.rank !== b.rank) return a.rank - b.rank
    const ra = seen.get(a.c.name)
    const rb = seen.get(b.c.name)
    // 未用过的垫在同档末尾（不能用 `?? Infinity` 相减：两个 Infinity 会得 NaN 把排序搞乱）
    if (ra !== undefined && rb !== undefined) return ra - rb
    if (ra !== undefined) return -1
    if (rb !== undefined) return 1
    return 0 // 都没用过：保持清单原序（Array.prototype.sort 稳定）
  })
  return scored.slice(0, limit).map((s) => s.c)
}

/** 最近使用记录的长度上限（超出尾部丢弃；记录只是排序偏好，不必无界增长）。 */
export const RECENT_LIMIT = 30

/**
 * 记一次使用：把名字移到最近列表头部（已存在则先移除再去重），返回新数组、不原地改。
 * 空名字与超限一律在尾部截断——存储里可能留着已被删除的子Agent 名，读取侧不必清理。
 */
export function pushRecent(recent: readonly string[], name: string, limit = RECENT_LIMIT): string[] {
  const n = String(name ?? "").trim()
  if (!n) return [...recent]
  return [n, ...recent.filter((r) => r !== n)].slice(0, limit)
}

/**
 * 移动选中项（↑/↓ 环绕）：`index` 为 -1（无选中）时，向后移动落在首项、向前移动落在末项——
 * 首次按键就该给出一格明确的落点，而不是停在「没有选中」。
 */
export function moveMentionIndex(index: number, delta: number, count: number): number {
  if (count <= 0) return -1
  if (index < 0 || index >= count) return delta > 0 ? 0 : count - 1
  return (index + delta + count) % count
}

/** 把 @ 片段替换成选中的引用：插入结果与新的光标位置。 */
export interface MentionInsert {
  text: string
  caret: number
}

/**
 * 用 `@name ` 替换片段（末尾补一个空格便于接着写字）。
 *
 * 片段之后已经有空白（如用户先把空格敲了）就不再补，光标跳过那一格空白——否则光标恰好停在
 * `@name` 末尾，输入框重新解析又是一个可继续输入的片段，弹窗立刻又弹回来。
 */
export function insertMention(text: string, span: MentionSpan, name: string): MentionInsert {
  const token = `@${name}`
  const head = text.slice(0, span.start)
  const tail = text.slice(span.end)
  const existing = tail ? /^\s/.test(tail) : false
  const sep = existing ? "" : " "
  const skip = existing ? 1 : 0
  return { text: `${head}${token}${sep}${tail}`, caret: head.length + token.length + sep.length + skip }
}
