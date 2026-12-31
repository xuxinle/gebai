import { mkdir, writeFile, readFile, rm, readdir, stat, unlink, rename } from "node:fs/promises"
import { join, resolve, sep, isAbsolute, relative, dirname } from "node:path"
import type { FileEntry, Message, SessionImportData, SessionInfo, TodoItem } from "@gebai/sdk"
import { applyMessage, avgFirstReplySec, emptyStats, recomputeStats, type SessionStats } from "../usage/session-stats"
import { assertNoSymlinkEscape, isValidSessionId, resolveInSandbox, sessionPath, walkDir, walkFiles, registerGroupSessionDir } from "../base/paths"
import { log } from "@gebai/sdk/node"
import { randomUUID } from "node:crypto"

/** 会话消息持久化上限（条）的缺省值：**不限**。
 *  
 *  **为何按条数裁剪本身就是降智源**：模型的推理质量建立在「上下文与训练时的形态一致」之上——
 *  训练语料里的对话/工具轨迹是**语义完整、首尾相接**的连续序列（任务背景 → 逐步尝试 → 结论）；
 *  而按条数切分与语义无关：它只知道「从第 N 条开始丢」，不知道那一条是任务的开头、某个尝试的中间，
 *  还是结论之前的最后一步。于是送进模型的上下文变成「一段无开头的近期消息 + 一句『历史已被裁剪』」，
 *  既缺任务背景、也缺待办与约束的来处——模型只能拿这截残段去猜全局，表现为重复试错、忘记用户
 *  要求、自相矛盾（“严重降智”）。而 token 水位压缩会把丢掉的段写成摘要，**先化简再剔除**，
 *  保留任务目标与结论的连贯性；错差不只是「丢多少」，而是「丢掉后剩下的是不是一段能读的话」。
 *  因此缺省不再按条数裁剪：上下文收敛只认 token 水位口径（见 DESIGN「上下文保护」）。
 *  需要存储安全网的部署可显式配置（`GEBAI_MAX_CACHE_MESSAGES` → `SessionStoreOptions.maxMessages`），
 *  解析口径见 `resolveMaxCacheMessages`。 */
export const DEFAULT_MAX_CACHE_MESSAGES = Number.POSITIVE_INFINITY
/** 上限配置解析（`GEBAI_MAX_CACHE_MESSAGES` 与 `SessionStoreOptions.maxMessages` 同口径）：
 *  off/inf/infinity/unlimited/∞/-1/0/负数/非法 → 不限（`DEFAULT_MAX_CACHE_MESSAGES`）；
 *  正整数 n → 上限 n 条。**少于 2 条按不限处理**——否则任何会话一来就被裁空。 */
export function resolveMaxCacheMessages(raw?: string | number | null): number {
  if (raw === undefined || raw === null) return DEFAULT_MAX_CACHE_MESSAGES
  if (typeof raw === "number") return Number.isFinite(raw) && raw >= 2 ? Math.floor(raw) : DEFAULT_MAX_CACHE_MESSAGES
  const v = raw.trim().toLowerCase()
  if (!v || v === "off" || v === "inf" || v === "infinite" || v === "infinity" || v === "∞" || v === "unlimited" || v === "-1") return DEFAULT_MAX_CACHE_MESSAGES
  const n = Number(v)
  return Number.isFinite(n) && n >= 2 ? Math.floor(n) : DEFAULT_MAX_CACHE_MESSAGES
}
/** 有限上限下的裁剪阈值：低水位 = 上限的 90%（**一次裁到低水位**而非逐条挤出——裁剪会改写送模型的历史前缀，
 *  服务端前缀缓存自改动点起全失效，逐条裁剪等于每条新消息都改一次前缀），`batch` 即单批腾出的余量。 */
export function trimTargets(maxMessages: number): { low: number; batch: number } {
  const low = Math.floor(maxMessages * 0.9)
  return { low, batch: maxMessages - low }
}
const MAX_CACHE_SESSIONS = 10
/** 会话 env 内存缓存上限（LRU）：仅活跃会话驻留，防长生命周期进程无界增长。 */
const MAX_ENV_CACHE_SESSIONS = 256

export interface SessionStoreOptions {
  home: string
  /** 群会话访问判定（多人会话）：返回非 null = 该会话是群会话且此用户是其成员（带回请求者的群内身份）；
   *  null = 非群会话或非成员。未注入时所有会话按普通用户会话处理（单机/测试不受影响）。 */
  groupAccess?: (sessionId: string, userId: string) => { groupId: string; groupName: string; memberName: string; role: string } | null
  /** 会话消息条数上限（纯存储安全网）：缺省不限（见 `DEFAULT_MAX_CACHE_MESSAGES`）；
   *  显式给值后超限按批裁剪到低水位（`trimTargets`），丢最早的非保护消息。启动期由
   *  `GEBAI_MAX_CACHE_MESSAGES` 解析后传入（`resolveMaxCacheMessages` 同口径）。 */
  maxMessages?: number
}

export interface SessionFile {
  session: SessionData
  env: Record<string, string>
}

export interface SessionData {
  id: string
  name: string
  userId: string
  messages: Message[]
  todos: TodoItem[]
  createdAt: number
  updatedAt: number
  /** 会话已装载子Agent 名单（chat.json 持久化）：恢复历史会话时据此重新注册工具；
   *  未定义 = 新会话/旧格式，首次运行按启动预载名单（GEBAI_PRELOAD_SUB_AGENTS）初始化。 */
  loadedSubAgents?: string[]
  /** 上下文 token 估算（chars/4）：任务结束时持久化，会话列表展示用（单位 k）。
   *  有 usage 真值时 = 最近一次调用的真实 input tokens + 未发送增量估算。 */
  ctxTokens?: number
  /** 最近一次模型调用的真实 input tokens（服务端 usage 真值，含 system 提示词与工具 schema）：
   *  跨 run 上下文压缩判定基线；未定义 = 无真值（老会话/接口不返回 usage/压缩后锚点失效），压缩判定与显示走估算兜底。 */
  ctxInputTokens?: number
  /** 同一次调用的提示词缓存命中 tokens（ctxInputTokens 的一部分，接口返回 cached_tokens/cache_read 才有值）：
   *  纯展示口径（前端上下文圆环悬浮命中率），随 usage 基线同点位建立/清除。 */
  ctxCachedTokens?: number
  /** 建立 ctxInputTokens 基线那次调用已覆盖的历史消息条数（loadHistory 坐标）：下次 run 以
   *  history.slice(ctxAtMessage) 估算基线之后的增量（下一次真实调用会用真值接管并重建基线）。 */
  ctxAtMessage?: number
  /** 会话级运行时定义工具清单（js defineTool 注册，chat.json 持久化、重启恢复）：序列化定义。 */
  dynamicTools?: import("../base/types").DynamicToolDef[]
  /** 会话置顶标记（chat.json 持久化）：置顶会话在列表置顶分组置前展示；
   *  未定义 = 未置顶（旧格式天然兼容）。置顶/取消不刷新 updatedAt（元数据操作不动排序基线）。 */
  pinned?: boolean
  /** 会话选中的模型配置名（`GEBAI_LLM_MODELS` 条目的 name；chat.json 持久化）。
   *  未定义 = 未选（用清单默认配置，即第一条）；名字在清单里已不存在时同样回落默认。
   *  切换不刷新 updatedAt（配置操作不动排序基线）。 */
  modelConfig?: string
  /** 累计用量（DESIGN「用量计量与会话统计」）：token 消耗按模型/用途分解，跨 run 累加。
   *  未定义 = 从未产生过可计量的调用（旧会话天然兼容）；近实时值另由 meta.json 快照承担。 */
  usage?: import("../usage/types").SessionUsage
  /** 交互统计（DESIGN「用量计量与会话统计」·交互面）：提问/轮次/首响应/子Agent 分布/项目使用，
   *  随写入增量累计，使运营看板无需回读会话正文。未定义 = 旧会话（首次访问时由正文重算）。 */
  stats?: import("../usage/session-stats").SessionStats
  /** 超限截断累计（chat.json 持久化）：因消息条数上限（`GEBAI_MAX_CACHE_MESSAGES`，缺省不限）被丢弃的历史消息条数与
   *  最近一次时间戳。丢弃只针对最早的非保护消息（用户输入/系统提示词/存档原位保留，见 isProtectedMessage）。
   *  loadHistory 据此在历史最前注入「历史裁剪」提示——模型于是知道更早内容已不在上下文中，
   *  而不是把「历史从中间开始」当作完整历史（截断本身不生成摘要，是上下文保护的最后一道兜底）。 */
  trimmed?: { count: number; at: number }
  /**
   * 人格会话绑定（chat.json 持久化）：该会话是谁的哪个分身。
   *
   * **为何挂在会话自身而不是外部索引**：
   * - 会话本身就是唯一真相源——重启、迁移、导入导出都不会丢；删除会话时映射
   *   随之消失，不会留下指向不存在的会话的“幽灵索引”（外部索引最难维护的就是这点）。
   * - 与 `loadedSubAgents` / `dynamicTools` / `pinned` 同款“可选字段”做派：旧格式天然兼容。
   *
   * 未定义 = 普通会话（不论是历史遗留还是新建）。
   */
  persona?: {
    /** 人格 id（对应 `PersonaDef.id`）。 */
    personaId: string
    /** 该人格下的 driver id（一个 driver 一个常驻会话；声明 sessionKeyOf 后一键一会话）。 */
    driverId: string
    /** 会话路由键（多会话形态；缺省 = 单会话，与旧记录天然兼容）。 */
    sessionKey?: string
    /** 绑定建立时间（ms）：同键有多个会话时取最早的（见 `SessionResolver`）。 */
    boundAt: number
  }
  /**
   * 多人会话（群）归属（chat.json 持久化）：本会话属于哪个群。
   * 群会话不属于任何用户（`userId` = 群主，仅作“谁建的”留念与内部排序），**访问权只看群成员资格**。
   * 未定义 = 普通用户会话（旧数据天然兼容）。
   */
  group?: { groupId: string; name: string }
}

/** 会话公开信息（列表/详情接口统一序列化，REST 与 WS 共用）。
 *  ctxTokens 兜底顺序：持久化真值 → 列表缓存的兜底值（meta.json 落盘，免列表重解析正文）→ 按消息即时估算。 */
export function toSessionInfo(s: SessionData): SessionInfo {
  const fallback = (s as SessionData & { ctxTokensFallback?: number }).ctxTokensFallback
  return {
    id: s.id,
    name: s.name,
    userId: s.userId,
    createdAt: s.createdAt,
    updatedAt: s.updatedAt,
    ctxTokens: s.ctxTokens ?? fallback ?? (s.messages?.length ? estimateCtxTokens(s.messages) : undefined),
    ctxCachedTokens: s.ctxCachedTokens,
    pinned: s.pinned ?? false,
    ...(s.modelConfig ? { modelConfig: s.modelConfig } : {}),
    ...statsSummaryOf(s),
    // 群会话（多人会话）：id/名称 + 请求者在群内的身份（名称与角色不在列表层推断）
    ...(s.group ? { group: { id: s.group.groupId, name: s.group.name, memberName: "", role: "" } } : {}),
  }
}

/**
 * 列表/详情共用的用量与交互摘要（DESIGN「用量计量与会话统计」）。
 *
 * 只透出**标量与少量计数**（不把 `days`/`agents` 字典整包塞进列表项）：会话列表会被频繁轮询，
 * 每项几十条字典内容会让载荷随会话数与活跃 Agent 数双双膨胀。细分维度走专门的统计接口。
 */
export function statsSummaryOf(s: SessionData): {
  usage?: { input: number; output: number; cached: number; calls: number }
  stat?: { asks: number; turns: number; avgFirstReplySec: number | null; topAgents: string[] }
} {
  const out: {
    usage?: { input: number; output: number; cached: number; calls: number }
    stat?: { asks: number; turns: number; avgFirstReplySec: number | null; topAgents: string[] }
  } = {}
  // 正文为真相源；列表轻量形态（meta.json → metaToSession）把快照放在 *Fallback 字段上，同口径兜底。
  // 两者都要看：
  // 详情路径（store.load 读正文）→ usage/stats；列表路径（metaToSession）→ usageFallback/statsFallback
  const withFallback = s as SessionData & { usageFallback?: SessionData["usage"]; statsFallback?: SessionStats }
  const u = s.usage ?? withFallback.usageFallback
  if (u && u.calls > 0) out.usage = { input: u.input, output: u.output, cached: u.cached, calls: u.calls }
  const st = s.stats ?? withFallback.statsFallback
  if (st) {
    out.stat = {
      asks: st.asks,
      turns: st.turns,
      avgFirstReplySec: avgFirstReplySec(st),
      topAgents: Object.entries(st.agents ?? {})
        .sort((a, b) => b[1] - a[1] || a[0].localeCompare(b[0]))
        .slice(0, 3)
        .map(([name]) => name),
    }
  }
  return out
}

/** 会话列表轻量元信息文件名（与 chat.json 同目录）。 */
const META_FILE = "meta.json"

/**
 * 会话元信息（meta.json）：会话列表接口只消费标题/时间/置顶/上下文用量，若每次都解析 chat.json 全文，
 * 列表开销将与历史体量正相关（数十个会话可达数十 MB），会话越多越慢。本文件是**可重建的缓存**，
 * 不是真相源——chat.json 始终为准。`source` 记录生成本文件时的 chat.json 指纹（size + mtimeMs）：
 * 不一致即视为陈旧（外部编辑/旧版本写入/中途崩溃），回退读正文并刷新，保证永不因缓存过期展示错数据。
 */
interface SessionMeta {
  id: string
  name: string
  userId: string
  createdAt: number
  updatedAt: number
  pinned?: boolean
  /** 会话选中的模型配置名（列表项悬浮/切换时展示；与 chat.json 同值）。 */
  modelConfig?: string
  /** 列表展示值：真实 usage 真值优先，无真值时为按消息估算的兜底值（与 toSessionInfo 同口径） */
  ctxTokensFallback?: number
  /** 同一次调用的提示词缓存命中 tokens（纯展示口径，列表圆环悬浮命中率） */
  ctxCachedTokens?: number
  messageCount: number
  /** 累计用量快照（DESIGN「用量计量与会话统计」）：会话列表与统计接口只读本文件即可拿到合计，
   *  不必解析 chat.json 正文。可重建——正文里的 `SessionData.usage` 为准。 */
  usage?: import("../usage/types").SessionUsage
  /** 交互统计快照（含按日分桶与子Agent/项目分布）：运营看板的时间序列与维度分布即由此聚合。 */
  stats?: import("../usage/session-stats").SessionStats
  source: { size: number; mtimeMs: number }
}

/** 会话正文指纹（meta 陈旧判定依据）。 */
type SourceStamp = { size: number; mtimeMs: number }

/** 由会话对象构建元信息（ctxTokensFallback 口径与 toSessionInfo 一致：真值优先，否则按消息估算）。 */
function toSessionMeta(s: SessionData, source: SourceStamp): SessionMeta {
  return {
    id: s.id,
    name: s.name,
    userId: s.userId,
    createdAt: s.createdAt,
    updatedAt: s.updatedAt,
    pinned: s.pinned,
    ...(s.modelConfig ? { modelConfig: s.modelConfig } : {}),
    ctxTokensFallback: s.ctxTokens ?? (s.messages?.length ? estimateCtxTokens(s.messages) : undefined),
    ctxCachedTokens: s.ctxCachedTokens,
    messageCount: s.messages?.length ?? 0,
    ...(s.usage ? { usage: s.usage } : {}),
    ...(s.stats ? { stats: s.stats } : {}),
    source,
  }
}

/** 元信息 → 列表用轻量会话对象：messages/todos 为空数组（列表消费方只用元信息，正文由 load 提供）。
 *  用量与统计放在 **\*Fallback 字段**上（与 ctxTokensFallback 同款命名）：它们是 meta 快照，
 *  而 `usage`/`stats` 在 SessionData 上是「正文里的真相」——两者混用同名会让调用方无法分辨
 *  「这是落盘的真实值还是一份可能陈旧的快照」，也让 statsSummaryOf 的兜底永远不生效。 */
function metaToSession(m: SessionMeta): SessionData & { ctxTokensFallback?: number; usageFallback?: SessionData["usage"]; statsFallback?: SessionStats } {
  return {
    id: m.id,
    name: m.name,
    userId: m.userId,
    messages: [],
    todos: [],
    createdAt: m.createdAt,
    updatedAt: m.updatedAt,
    pinned: m.pinned,
    ...(m.modelConfig ? { modelConfig: m.modelConfig } : {}),
    ctxCachedTokens: m.ctxCachedTokens,
    ctxTokensFallback: m.ctxTokensFallback,
    ...(m.usage ? { usageFallback: m.usage } : {}),
    ...(m.stats ? { statsFallback: m.stats } : {}),
  }
}

/** CJK 字符判定（统一表意文字/假名/谚文/全角符号区段；charCode 范围判断比正则逐字符快）。 */
function isCjkChar(ch: string): boolean {
  const c = ch.charCodeAt(0)
  return (
    (c >= 0x3000 && c <= 0x303f) ||
    (c >= 0x3040 && c <= 0x30ff) ||
    (c >= 0x3400 && c <= 0x4dbf) ||
    (c >= 0x4e00 && c <= 0x9fff) ||
    (c >= 0xf900 && c <= 0xfaff) ||
    (c >= 0xff00 && c <= 0xffef)
  )
}

/** 文本 token 估算（CJK 感知）：CJK 字符约 1 token/字，其余（含 ASCII）约 4 字符/token。
 *  中文场景下 chars/4 会系统性低估 2~4 倍，导致压缩阈值触发过晚、真实窗口提前打满。
 *  引擎（增量估算）与会话列表展示（estimateCtxTokens）共用同一口径。 */
export function estimateCharsTokens(text: string): number {
  let cjk = 0
  let other = 0
  for (const ch of text) {
    if (isCjkChar(ch)) cjk++
    else other++
  }
  return Math.ceil(cjk + other / 4)
}

/**
 * 上下文 token 估算（CJK 感知，会话列表展示兜底口径，单位 k）：忽略 system 角色（system 为运行时拼装、
 * 不随会话持久化，统一口径避免显示值在运行结束前后回跳）。仅在无 usage 真值（老会话/接口不返回 usage）时
 * 由 toSessionInfo/任务结束持久化使用；有真值时的口径见 engine（真实 input tokens + 未发送增量估算）。
 */
export function estimateCtxTokens(msgs: Array<{ role?: string; content?: unknown; toolCalls?: Array<{ name?: string; arguments?: unknown }>; subSession?: boolean; subAgent?: boolean }>): number {
  let tokens = 0
  for (const m of msgs) {
    if (m.role === "system") continue
    // 子会话运行过程消息不进父 LLM 上下文：不计入上下文占用（会话列表展示口径与引擎一致；subAgent 为旧版兼容）
    if (m.subSession || m.subAgent) continue
    tokens += estimateCharsTokens(Array.isArray(m.content) ? JSON.stringify(m.content) : String(m.content ?? ""))
    if (m.toolCalls) {
      for (const tc of m.toolCalls) tokens += estimateCharsTokens((tc.name ?? "") + JSON.stringify(tc.arguments ?? {}))
    }
  }
  return tokens
}

/**
 * 上下文保护消息（**超限截断与溢出护栏**口径：不做无摘要的静默丢弃）：系统提示词（含 loadedAgent 装载
 * 提示词/compacted 摘要/旧格式 system）与用户输入、子会话运行存档（subSession/subSessionArchive/subAgent/subAgentRun）
 * ——超限截断（`trimToCacheLimit`）不丢弃它们、配对修复不把它们当孤儿；区间夹带时原位保留。
 * 注：**压缩（有摘要的移除）另有一套口径**（`isCompressibleMessage`）：压缩只保系统提示词，
 * 用户输入随区间被摘要替换并完全移除（摘要承载其要点，**原文不再保留**——压缩会改写会话记录）。
 */
export function isProtectedMessage(m: { role?: string; subSession?: boolean; subSessionArchive?: unknown; subAgent?: boolean; subAgentRun?: unknown }): boolean {
  if (m.role === "user" || m.role === "system") return true
  return !!(m.subSession || m.subSessionArchive || m.subAgent || m.subAgentRun)
}

/**
 * 上下文压缩的可压缩判定（压缩区间选取与摘要输入的口径）：**只有系统提示词不可压缩**。
 * - 系统提示词（角色 system：主 system 段消息、子Agent 装载提示词、压缩摘要自身）压缩时原位保留
 *   （DESIGN「上下文保护」原则：系统提示词不要压缩）；
 * - 其余消息（用户输入、assistant、tool、引擎注入的提醒）进入压缩区间后由 LLM 摘要替换并**完全移除**
 *   （近消息由滑动窗口原样保留；远消息原消息不再残留于上下文，也不再残留于会话记录——摘要是其在
 *   会话中留下的唯一形态，模型与 UI 都只看得到摘要）；
 * - 子会话运行存档（subSession/subSessionArchive/subAgent/subAgentRun）本就不进父上下文，压缩不动它们（仅存档）。
 */
export function isCompressibleMessage(m: { role?: string; subSession?: boolean; subSessionArchive?: unknown; subAgent?: boolean; subAgentRun?: unknown }): boolean {
  if (m.role === "system") return false
  return !(m.subSession || m.subSessionArchive || m.subAgent || m.subAgentRun)
}

/** 引擎软性提醒内容前缀（存量数据无 engineNote 标记时的兜底识别：标记上线前落盘的提醒为 assistant 形态）。 */
const ENGINE_NOTE_RE = /^【(待办提醒|验证提醒)】/

/**
 * 引擎软性提醒判定（待办续做 `todo`／收尾验证提醒 `verify`）：消息**已是 user 角色**（与用户输入同角色，
 * 随用户消息一起受上下文保护），此处只用于把「引擎写的提示」与「用户自己发的输入」区分开——
 * UI 展示形态（弱化通知条而非用户气泡）、压缩护栏的「本次任务输入」定位。
 * **字段标记优先**；存量数据（标记上线前落盘的 **assistant 形态**提醒）按内容前缀兜底——
 * 前缀兜底限定 assistant 角色，否则用户手打「【待办提醒】…」这类文本会被误判。
 */
export function isEngineNote(m: { role?: string; engineNote?: string; content?: unknown }): boolean {
  if (m.engineNote) return true
  return m.role === "assistant" && ENGINE_NOTE_RE.test(typeof m.content === "string" ? m.content : "")
}

/** 上下文编辑操作（模型对自己上下文的删减/替换/插入，文本匹配定位）：
 *  - `delete` / `replace`：`scope` 决定粒度——`text`（缺省）改消息正文里的匹配片段，`message` 改写/移除整条消息；
 *  - `insert`：以 `anchor` 文本定位，在其消息前/后插入一条新消息。
 *  匹配默认要求**唯一命中**（不唯一即报错并列候选，不做「猜你想改哪一条」）；`occurrence` 指定第 n 处、
 *  `all` 处理全部命中。定位是文本子串匹配——模型看不到消息 id，能可靠指认的只有它刚读过的文字。 */
export type ContextEditOp =
  | ({ op: "delete"; scope?: "text" | "message"; occurrence?: number; all?: boolean } & ContextLocator)
  | ({ op: "replace"; with: string; scope?: "text" | "message"; occurrence?: number; all?: boolean } & ContextLocator)
  | { op: "insert"; anchor?: string; position?: "before" | "after"; text: string; role?: "user" | "assistant" }

/** 定位方式（delete/replace 二选一）：
 *  - `match`：原样子串（短片段用它）；
 *  - `head`+`tail`：**区间定位**——从 head 起到 tail 止（含）的整段。要删几百字符的工具输出时用它：
 *    整段抄进参数既费 token，又容易撞上模型单次输出的上限被截断（实测真实模型就踩过）。 */
export type ContextLocator = { match: string; head?: never; tail?: never } | { head: string; tail: string; match?: never }

/** 上下文编辑结果：改动后的消息表 + 逐条操作结果（供工具输出，模型据此确认自己改了什么）。 */
export interface ContextEditResult {
  messages: Message[]
  applied: string[]
  /** 实际被改写的消息条数（含被移除的）。 */
  changed: number
  /** 被移除的消息条数（delete 与「正文被清空后移除」合计）。 */
  removed: number
}

/** 上下文编辑可处理的消息形态（Message 与 provider 层 MessageLike 均可赋入）：编辑只碰正文与识别标记，
 *  两条路径（主循环改会话记录 / 子会话改内存数组）共用同一实现，不各自维护一套切片逻辑。 */
export interface EditableMessage {
  role: "user" | "assistant" | "tool" | "system"
  content: string | Array<Record<string, unknown>>
  name?: string
  toolCalls?: Array<{ id: string; name: string; arguments?: unknown }>
  subSession?: boolean
  subSessionArchive?: unknown
  subAgent?: boolean
  subAgentRun?: unknown
}

/** 上下文编辑的可编辑判定与正文抽取：系统提示词（主 system 段/装载提示词/压缩摘要）与子会话存档
 *  不是此刻的对话内容（前者不可改写、后者本就不进上下文），一律不参与文本匹配。 */
function editableTextOf(m: EditableMessage): string | null {
  if (m.role === "system" || m.subSession || m.subSessionArchive || m.subAgent || m.subAgentRun) return null
  return typeof m.content === "string" ? m.content : null
}

/** 上下文扁平文本视图（**模型视角**）：把可编辑消息按序拼成**一整条文本**，匹配与切除都在这个全局串上做。
 *
 * 为何不逐条消息匹配：模型看到的是一整条会话文本，它并不知道消息边界在哪。要求匹配限定在单条消息内，
 * 等于要它先猜引擎的内部分段——跨两条消息引用一句连续内容（提问尾句接回答开头、工具输出接后续分析）
 * 会被判「找不到」，而那段内容在它眼里明明是连续的。
 *
 * 段间以单个 `\n` 相接（模型在两条消息之间看到的是一次续行）；匹配可以跨过它：删除/替换跨段时
 * 按各消息的覆盖区间分别落刀，**替换文本只落在起始那一段**。
 *
 * 不可编辑消息（系统提示词/子会话存档）与空正文消息不进扁平串（没内容可匹配）；跨过它们的匹配会
 * 跨过对应的不可见间隙——两侧文字被改，中间那条消息原样保留。 */
const FLAT_SEP = "\n"

interface FlatSegment {
  /** 全局起点（含） */
  start: number
  /** 全局终点（不含） */
  end: number
  /** messages 下标 */
  index: number
}

interface FlatView {
  text: string
  segments: FlatSegment[]
}

function buildFlatView(messages: EditableMessage[]): FlatView {
  const segments: FlatSegment[] = []
  let text = ""
  for (let i = 0; i < messages.length; i++) {
    const t = editableTextOf(messages[i])
    if (t === null || !t) continue
    if (segments.length) text += FLAT_SEP
    const start = text.length
    text += t
    segments.push({ start, end: text.length, index: i })
  }
  return { text, segments }
}

/** 命中点（全局串起点）。 */
interface FlatHit {
  start: number
  /** 跨过的消息条数（>1 = 跨消息命中）。 */
  messages: number
}

/** 收集全部命中（在扁平串上做子串查找，允许跨消息边界）。 */
function collectFlatHits(view: FlatView, match: string): FlatHit[] {
  const hits: FlatHit[] = []
  if (!match || !view.text) return hits
  let at = view.text.indexOf(match)
  while (at !== -1) {
    const end = at + match.length
    let touched = 0
    for (const seg of view.segments) if (seg.end > at && seg.start < end) touched++
    hits.push({ start: at, messages: Math.max(1, touched) })
    at = view.text.indexOf(match, at + match.length)
  }
  return hits
}

/** 命中位置÷→ 所在消息下标（取命中起点所在段；纯分隔符位置落到其后一段）。 */
function messageAt(view: FlatView, gpos: number): number {
  for (const seg of view.segments) if (gpos >= seg.start && gpos < seg.end) return seg.index
  for (const seg of view.segments) if (seg.start >= gpos) return seg.index
  return view.segments.length ? view.segments[view.segments.length - 1].index : -1
}

/** 命中候选摘要（报错时给模型看「你到底指的是哪一处」：角色 + 命中点前后文）。 */
function describeHit(view: FlatView, messages: EditableMessage[], hit: FlatHit, match: string, ordinal: number): string {
  const idx = messageAt(view, hit.start)
  const m = messages[idx]
  const from = Math.max(0, hit.start - 30)
  const snippet = view.text.slice(from, Math.min(view.text.length, hit.start + match.length + 30)).replace(/\s+/g, " ")
  const name = m?.name ? `/${m.name}` : ""
  const span = hit.messages > 1 ? `跨 ${hit.messages} 条` : ""
  return `  ${ordinal}) ${m?.role ?? "?"}${name}${span ? `（${span}）` : ""}：…${from > 0 ? "…" : ""}${snippet}…`
}

/**
 * 把一处全局区间落刀到各消息：按与各段的交集切片，**替换文本只落在起始那一段**。
 * 区间完全落在分隔符（不覆盖任何正文字段）时，替换文本接在区间之后的下一段开头。
 */
function spliceFlatSpan(
  messages: EditableMessage[],
  view: FlatView,
  span: { start: number; len: number },
  replacement: string,
  changedIdx: Set<number>,
): void {
  const end = span.start + span.len
  // 用显式标记而不用 `replacement` 的真假：删除的替换文本就是空串，空串是 falsy——
  // 拿它当「已放置」标记会在删除时永远进回退分支，把改动多落到一条无关消息上
  let placed = false
  for (const seg of view.segments) {
    if (seg.end <= span.start || seg.start >= end) continue
    const m = messages[seg.index]
    const text = String(m.content ?? "")
    const localStart = Math.max(span.start, seg.start) - seg.start
    const localEnd = Math.min(end, seg.end) - seg.start
    const next = text.slice(0, localStart) + (placed ? "" : replacement) + text.slice(localEnd)
    // 内容真的变了才算改动：替换成完全相同的文本（replace 的 with 等于原文）不应被计为改写——
    // 否则一次「无效编辑」会被当成有改动，进而派生出一个内容毫无变化的空会话
    if (next !== text) changedIdx.add(seg.index)
    m.content = next
    placed = true
  }
  if (!placed) {
    // 纯分隔符区间（或位于末尾）：替换文本接到其后最近的一段开头；无后续段则接到末段末尾
    const next = view.segments.find((s) => s.start >= end)
    const target = next ?? [...view.segments].reverse().find((s) => s.end <= span.start)
    if (target && replacement) {
      const m = messages[target.index]
      const text = String(m.content ?? "")
      const changed = next ? replacement + text : text + replacement
      if (changed !== text) changedIdx.add(target.index)
      m.content = changed
    }
  }
}

/**
 * 上下文编辑的纯函数实现（不碰存储）：在传入的消息数组上应用一串删减/替换/插入操作。
 *
 * **编辑作用于模型的当前上下文副本**（主循环里是内存快照，不写会话记录；子会话运行就是它自己的上下文）。
 * 改完后由调用方决定这份上下文去哪（见 `context` 工具的 handoff）。
 *
 * 定位在**全局扁平串**上做（见 buildFlatView）：模型眼里的会话是一整条文本，匹配可以跨消息边界。
 *
 * **原子且不以失败浪费往返**：先把操作规划完（同批内发生位置重叠的互相靠接），全部定位成功才动数据；
 * 任一操作失败则输入一字不改，并在错误里一次性列出**所有**失败项——每次失败的往返也是一次全量重发，
 * 错误信息必须能让模型在下一次调用里全部改对。
 *
 * 同一批里的多个操作只在起始时建一次扁平视图（同批按原文坐标规划）——多个操作写在一次调用里就只
 * 失效一次前缀缓存，这正是把它做成 `ops` 数组而非单操作的缘由。
 */
export function applyContextEdits<T extends EditableMessage>(messages: T[], ops: ContextEditOp[]): {
  messages: T[]
  applied: string[]
  changed: number
  removed: number
  /** 新增的消息（insert 产生，调用方需持久化的就靠它——它们不在原数组里）。 */
  inserted: T[]
} {
  const applied: string[] = []
  const inserted: T[] = []
  if (!ops.length) return { messages, applied, changed: 0, removed: 0, inserted }
  // 同批全部操作按**起始快照**的扁平串定位（后一个操作不受前一个的位移影响：模型写 ops 时看的是原文）
  const view = buildFlatView(messages)
  const changedIdx = new Set<number>()

  /** 按 occurrence/all 选中命中；不满足唯一性时抛错。 */
  const selectHits = (hits: FlatHit[], match: string, occurrence?: number, all?: boolean): FlatHit[] => {
    if (all) return hits
    if (occurrence !== undefined) {
      const n = Math.floor(occurrence)
      if (!Number.isFinite(n) || n < 1 || n > hits.length) {
        throw new Error(`occurrence=${occurrence} 超出命中数（共 ${hits.length} 处）。命中位置：\n${hits.map((h, i) => describeHit(view, messages, h, match, i + 1)).join("\n")}`)
      }
      return [hits[n - 1]]
    }
    if (hits.length !== 1) {
      throw new Error(
        `「${match.length > 60 ? `${match.slice(0, 60)}…` : match}」命中 ${hits.length} 处：\n` +
          hits.slice(0, 8).map((h, i) => describeHit(view, messages, h, match, i + 1)).join("\n") +
          (hits.length > 8 ? `\n  …（共 ${hits.length} 处）` : "") +
          "\n请给更长的唯一定位文本，或用 occurrence 指定第几处（all=true 处理全部）。",
      )
    }
    return hits
  }

  /** 正文级改写计划（同一批内按起始坐标录制、重叠时靠接，最后统一应用）。 */
  interface SpanEdit {
    start: number
    len: number
    replacement: string
  }
  interface PlannedInsert {
    /** 插在哪条消息的前面（messages.length = 末尾）；同位置按 batch 顺序排列 */
    at: number
    seq: number
    message: T
    desc: string
  }
  const edits: SpanEdit[] = []
  const inserts: PlannedInsert[] = []
  const wholeMsgDelete = new Set<number>()
  const wholeMsgReplace = new Map<number, string>()

  // ── 第一遍：定位并规划（只读，不改数据）──
  // 失败不回中断：把全部有问题的操作收集起来一次性报出——每次失败的往返都是一次缓存全失效，
  // 错误信息必须能让模型在下一次调用里全部改对。成功定位的操作在失败时同样不执行（宁单不动）。
  const failures: string[] = []
  const guard = <R>(fn: () => R): R | undefined => {
    try {
      return fn()
    } catch (err) {
      failures.push(err instanceof Error ? err.message : String(err))
      return undefined
    }
  }
  for (let i = 0; i < ops.length; i++) {
    const op = ops[i]
    if (op.op === "insert") {
      const text = String(op.text ?? "")
      if (!text.trim()) {
        failures.push(`ops[${i}]（insert）text 不能为空。`)
        continue
      }
      const role = op.role === "assistant" ? "assistant" : "user"
      const anchor = String(op.anchor ?? "")
      let at = messages.length
      if (anchor) {
        const hit = guard(() => selectHits(collectFlatHits(view, anchor), anchor)[0])
        if (!hit) continue
        const anchorIdx = messageAt(view, hit.start)
        at = op.position === "before" ? anchorIdx : anchorIdx + 1
      } else if (op.position === "before") {
        at = 0
      }
      const message = {
        id: randomUUID().replace(/-/g, ""),
        role,
        content: text,
        // 引擎注记标记（role=user + engineNote）：这不是用户亲口说的话，UI 渲染为弱化注记条而非用户气泡，
        // 压缩护栏的「本次任务输入」定位也不会把这条注记误当成真输入
        ...(role === "user" ? { engineNote: "context" as const } : {}),
        createdAt: Date.now(),
      } as unknown as T
      inserts.push({
        at,
        seq: i,
        message,
        // 确认只报「插了什么、插在哪」而不复述插入正文全文：工具结果也会进上下文，
        // 在这里回显一份只会让同一段内容在窗口里白占两份
        desc:
          `插入${role === "user" ? "" : "（assistant）"}消息 ${text.length} 字符` +
          (anchor ? `（${op.position === "before" ? "前" : "后"}置于匹配「${anchor.length > 30 ? `${anchor.slice(0, 30)}…` : anchor}」所在消息）` : "（末尾）"),
      })
      continue
    }

    // 定位：match（原样子串）或 head+tail（区间：从 head 起到 tail 止，含 tail）
    const isSpan = typeof (op as { head?: string }).head === "string" && typeof (op as { tail?: string }).tail === "string"
    const head = isSpan ? String((op as { head: string }).head) : ""
    const tail = isSpan ? String((op as { tail: string }).tail) : ""
    const match = isSpan ? "" : String((op as { match?: string }).match ?? "")
    if (!isSpan && !match) {
      failures.push(`ops[${i}]（${op.op}）缺定位：给 match，或用 head+tail 指定区间。`)
      continue
    }
    if (isSpan && (!head || !tail)) {
      failures.push(`ops[${i}]（${op.op}）head/tail 都要非空（区间从 head 起到 tail 止）。`)
      continue
    }
    // 区间定位：找 head 的首次出现，再在其后找 tail → 区间 = [headStart, tailEnd)
    let spanStart = -1
    let spanLen = 0
    if (isSpan) {
      const headAt = collectFlatHits(view, head)
      const tailAt = collectFlatHits(view, tail)
      if (!headAt.length) {
        failures.push(`ops[${i}] 找不到起始片段「${head.length > 40 ? `${head.slice(0, 40)}…` : head}」`)
        continue
      }
      if (!tailAt.length) {
        failures.push(`ops[${i}] 找不到结束片段「${tail.length > 40 ? `${tail.slice(0, 40)}…` : tail}」`)
        continue
      }
      // 取「head 起点之后最近的一个 tail」；没有则用最后一个 tail（tail 在 head 之前属用法错误）
      const h = headAt[0].start
      const after = tailAt.map((t) => t.start).filter((s) => s >= h + head.length)
      if (!after.length) {
        failures.push(`ops[${i}] 结束片段「${tail.slice(0, 30)}…」出现在起始片段之前——区间应是「从 head 到它后面的 tail」。`)
        continue
      }
      const tStart = after[0]
      spanStart = h
      spanLen = tStart + tail.length - h
    }
    const hits = isSpan ? [] : collectFlatHits(view, match)
    if (!isSpan && !hits.length) {
      failures.push(
        `ops[${i}] 找不到「${match.length > 60 ? `${match.slice(0, 60)}…` : match}」` +
          "（匹配在整个会话文本上做子串查找；可跨消息边界，系统提示词与子会话存档不参与）",
      )
      continue
    }
    // 区间定位命中唯一（head 首次 + 其后首个 tail），不需要 occurrence/all
    if (isSpan && op.all !== true && op.occurrence !== undefined && Math.floor(op.occurrence) !== 1) {
      failures.push(`ops[${i}] 区间定位（head+tail）只取首处，不支持 occurrence`);
      continue
    }

    if (op.scope === "message") {
      // 整条粒度：命中涉及的每一条消息各算一处候选（区间定位按整段覆盖算）
      const perMsg: Array<{ hit: FlatHit; idx: number }> = []
      const seen = new Set<number>()
      const spans: FlatHit[] = isSpan ? [{ start: spanStart, messages: 1 }] : hits
      for (const h of spans) {
        const len = isSpan ? spanLen : match.length
        const end = h.start + len
        for (const seg of view.segments) {
          if (seg.end <= h.start || seg.start >= end) continue
          if (seen.has(seg.index)) continue
          seen.add(seg.index)
          perMsg.push({ hit: { start: Math.max(h.start, seg.start), messages: 1 }, idx: seg.index })
        }
      }
      const picked = guard(() => selectHits(perMsg.map((p) => p.hit), match, op.occurrence, op.all))
      if (!picked) continue
      let appliedNow = 0
      for (const p of picked) {
        const target = perMsg.find((x) => x.hit.start === p.start)
        if (!target) continue
        if (op.op === "delete") wholeMsgDelete.add(target.idx)
        else wholeMsgReplace.set(target.idx, op.with)
        appliedNow++
      }
      applied.push(op.op === "delete" ? `删除整条消息 ${appliedNow} 条` : `替换整条消息正文 ${appliedNow} 条`)
      continue
    }

    // 正文粒度：计划全局区间（区间定位只有一处，match 定位按 occurrence/all 选）
    const picked: FlatHit[] = isSpan ? [{ start: spanStart, messages: 1 }] : (guard(() => selectHits(hits, match, op.occurrence, op.all)) ?? [])
    if (!isSpan && !picked.length) continue
    for (const h of picked) {
      edits.push({ start: h.start, len: isSpan ? spanLen : match.length, replacement: op.op === "replace" ? op.with : "" })
    }
    const crossed = picked.filter((h) => h.messages > 1).length
    const unit = isSpan ? spanLen : match.length
    applied.push(
      // 确认不回显被删/被替换的**内容**：工具结果同样进上下文，复述一遍等于把刚删掉的文本又放回窗口
      (op.op === "replace"
        ? `替换正文片段 ${picked.length} 处（${unit} → ${op.with.length} 字符）`
        : `删除正文片段 ${picked.length} 处（${unit} 字符/处${isSpan ? "，按首尾区间" : ""}）`) + (crossed ? "，跨消息边界" : ""),
    )
  }

  // 有任何失败：一字不改（输入数组零动），把所有问题一次报出
  if (failures.length) {
    throw new Error(
      (failures.length === 1 ? failures[0] : `${failures.length} 个操作未能执行，本次一字未改：\n${failures.map((f) => `- ${f}`).join("\n")}`) +
        "\n（批内全部操作要么全做要么全不做——分段小改会多次失效前缀缓存）",
    )
  }

  // ── 第二遍：应用（到这里已全部定位成功，不会中途失败）──
  // 区间重叠时靠接：后一个与前一个相交则从它末尾起算，替换文本依次拼接（绝不出现「以删掉的位置为基准」）
  const merged: SpanEdit[] = []
  for (const e of edits.sort((a, b) => a.start - b.start || a.len - b.len)) {
    const last = merged[merged.length - 1]
    if (last && e.start < last.start + last.len) {
      const lastEnd = last.start + last.len
      const eEnd = e.start + e.len
      last.replacement += e.replacement
      last.len = Math.max(lastEnd, eEnd) - last.start
    } else {
      merged.push({ ...e })
    }
  }
  // 从后往前应用，避免前面的改写移动后面的坐标
  for (const e of [...merged].sort((a, b) => b.start - a.start)) {
    spliceFlatSpan(messages, view, e, e.replacement, changedIdx)
  }

  // 整条消息的删除/改写（在正文改写之后按原下标处理；正文已被改写的照旧整条覆盖/移除）
  const doomed = new Set<T>()
  for (const idx of wholeMsgDelete) {
    const m = messages[idx]
    if (!m) continue
    doomed.add(m)
  }
  for (const [idx, withText] of wholeMsgReplace) {
    const m = messages[idx]
    if (!m || doomed.has(m)) continue
    m.content = withText
    changedIdx.add(idx)
  }

  // 插入：按位置从后往前插（同位置按原顺序）
  for (const p of [...inserts].sort((a, b) => b.at - a.at || b.seq - a.seq)) {
    messages.splice(p.at, 0, p.message)
    inserted.push(p.message)
    applied.push(p.desc)
  }

  // 本次编辑**删空**的消息一并移除（空正文进模型请求毫无意义）。只认本次改过的下标——
  // assistant(toolCalls) 的正文本来就为空（内容在 toolCalls 里），凭「正文为空」泛删会把工具调用删光。
  // 带 toolCalls 的消息即使正文空也不在此移除（它承载调用记录，清掉会产生孤儿配对）
  for (const i of changedIdx) {
    const m = messages[i]
    if (!m || doomed.has(m) || m.toolCalls?.length) continue
    if (typeof m.content === "string" && !m.content.trim() && editableTextOf(m) !== null) doomed.add(m)
  }
  const next = doomed.size ? messages.filter((m) => !doomed.has(m)) : messages
  return { messages: next, applied, changed: changedIdx.size + doomed.size, removed: doomed.size, inserted }
}

/** repairToolPairing 的结构化入参（Message 与 provider 层 MessageLike 均可赋入）。 */
export interface PairingRepairMessage {
  id?: string
  role: "user" | "assistant" | "tool" | "system"
  content?: unknown
  name?: string
  toolCallId?: string
  toolCalls?: Array<{ id: string; name: string; arguments?: unknown }>
  createdAt?: number
  subSession?: boolean
  subSessionArchive?: unknown
  subAgent?: boolean
  subAgentRun?: unknown
}

/**
 * assistant(toolCalls)/tool 配对完整性修复（上下文保护的兜底）：历史因任务取消中断、压缩/截断边界或
 * 旧版本缺陷产生「孤儿 tool 结果」（发起 assistant 已被删）或「未应答 toolCalls」（tool 结果缺失）时，
 * 严格校验的 LLM 接口（OpenAI 要求 tool 消息跟随对应 tool_calls、Anthropic 要求每个 tool_use 有
 * tool_result）会拒绝整个请求——会话自此每次运行都被 400 卡死，本函数使历史自愈：
 * - 孤儿 tool 消息：受保护的（subsession_run 存档等）补一条最小 assistant(toolCalls) 桩保持配对可见，普通的丢弃；
 * - 中途出现未应答 toolCalls（其后已有后续消息）时补占位 tool 结果；
 * - 尾部未应答 toolCalls **只在 flushTail 时补占位**（llm 序列化前调用——发送时刻不可能存在在途批次）；
 *   存储/装载路径不 flush 尾部——正常执行流 assistant(toolCalls) 先落盘、结果随后到达，提前 flush 会
 *   让真实结果落盘时反被判孤儿丢弃。
 * 不重排顺序、不改动已配对消息。
 */
export function repairToolPairing<T extends PairingRepairMessage>(messages: T[], opts: { flushTail?: boolean } = {}): T[] {
  const out: T[] = []
  const pending = new Map<string, string>() // 未应答 toolCallId → 工具名
  const lastTs = () => (out.length && typeof out[out.length - 1].createdAt === "number" ? (out[out.length - 1].createdAt as number) : Date.now())
  const flush = () => {
    for (const [id, name] of pending) {
      out.push({
        id: randomUUID().replace(/-/g, ""),
        role: "tool",
        content: "（占位结果：该工具调用无结果记录——会话中断或历史边界调整丢失，已自动补齐以保持消息配对）",
        toolCallId: id,
        name,
        createdAt: lastTs(),
      } as T)
    }
    pending.clear()
  }
  for (const m of messages) {
    if (m.role === "tool") {
      if (m.toolCallId && pending.has(m.toolCallId)) {
        pending.delete(m.toolCallId)
        out.push(m)
      } else if (isProtectedMessage(m) && m.toolCallId) {
        // 受保护 tool（subsession_run 存档）：补最小 assistant 桩而非丢弃——存档内容保持可见
        out.push({
          id: randomUUID().replace(/-/g, ""),
          role: "assistant",
          content: "",
          toolCalls: [{ id: m.toolCallId, name: m.name ?? "tool", arguments: {} }],
          createdAt: typeof m.createdAt === "number" ? m.createdAt : lastTs(),
        } as T)
        out.push(m)
      }
      // 普通孤儿 tool：丢弃（无发起 assistant 的结果会被接口拒绝，对模型亦无意义）
      continue
    }
    flush()
    out.push(m)
    if (m.role === "assistant" && m.toolCalls?.length) {
      for (const tc of m.toolCalls) pending.set(tc.id, tc.name)
    }
  }
  if (opts.flushTail) flush()
  return out
}

/** 会话从存储移除的原因（`SessionStore.markRemoved`）：删除（用户主动/清理）与 GC 归档（进回收站）。 */
export type RemovalReason = "deleted" | "archived"

export class SessionStore {
  private cache = new Map<string, SessionData>()
  private envCache = new Map<string, Record<string, string>>()
  /** 按用户索引的会话路径缓存（listSessions 填充；load 的归属回退仅能命中本用户的列表）。 */
  private indexedPathsByUser = new Map<string, string[]>()
  /** 会话 id → 所有者 user id（无 user 上下文的归属查询用，如 webhook 事件过滤）。 */
  private owners = new Map<string, string>()
  /** 会话 id → 移除原因（删除 / GC 归档）：`save()` 拒绝为已移除会话落盘——
   *  移除后仍持有旧 `SessionData` 的调用方（运行中任务收尾/压缩/任务结果写回 等直接 save 路径）
   *  不会把已删/已归档会话连同数据整体重建；新建会话（新 id 不复用）、回收站恢复与主动重建
   *  （`recreateSession`——确定性会话 id 的通道在会话消失后重新开始）会清除该标记。 */
  private removed = new Map<string, RemovalReason>()
  /** 群会话归属（会话 id → { 群 id, 群名 }）：文件系统映射在 paths.registerGroupSessionDir，
   *  这里额外保留一份内存索引（列表/事件受众元信息）——两者自同一来源装配，不各自推断。 */
  private groupOf = new Map<string, { groupId: string; name: string }>()

  constructor(private opts: SessionStoreOptions) {}

  /** 本实例的消息条数上限（条；`Infinity` = 不限）：写路径裁剪与导入截断共用一个值。 */
  private get maxMessages(): number {
    return this.opts.maxMessages ?? DEFAULT_MAX_CACHE_MESSAGES
  }

  private async ensureDir(p: string) {
    await mkdir(p, { recursive: true })
  }

  private dir(user: string, id: string) {
    // 防御纵深：即使调用方漏校验，sessionPath 的格式白名单也会拒绝穿越串
    return sessionPath(this.opts.home, user, id)
  }

  /** 群会话归属（非群会话/未加载返回 null）。 */
  groupOfSession(sessionId: string): { groupId: string; name: string } | null {
    const local = this.groupOf.get(sessionId)
    if (local) return local
    return this.cache.get(sessionId)?.group ?? null
  }

  /** 登记群会话归属（群存储创建/加载时调用）：同时保证后续 load 不再按用户目录找它。 */
  registerGroupSession(sessionId: string, group: { groupId: string; name: string }): void {
    this.groupOf.set(sessionId, group)
    const idx = this.cache.get(sessionId)
    if (idx) idx.group = group
  }

  /** 注销群会话归属（解散群）。 */
  unregisterGroupSession(sessionId: string): void {
    this.groupOf.delete(sessionId)
    this.removed.delete(sessionId)
    this.evict(sessionId)
  }

  /** 群会话的文件定位键：群会话不属于任何用户，目录拼接待定串只用会话 id（会话映射已覆写定位）。
   *  这里仍返回群 id——`sessionPath` 命中群映射后首参不参与拼接，语义上“归属的是群而非人”也更直白。 */
  private ownerKeyOf(session: { userId: string; id: string; group?: { groupId: string } }): string {
    return session.group ? session.group.groupId : session.userId
  }

  async createSession(userId: string, name?: string): Promise<SessionData> {
    const id = randomUUID().replace(/-/g, "")
    const now = Date.now()
    const session: SessionData = {
      id,
      name: name || "新会话",
      userId,
      messages: [],
      todos: [],
      createdAt: now,
      updatedAt: now,
    }
    const dir = this.dir(userId, id)
    await this.ensureDir(join(dir, "tmp"))
    await this.save(session)
    return session
  }

  /**
   * 建群会话（多人会话）：正文落在 `{GEBAI_HOME}/groups/{groupId}/`，不属于任何用户。
   * `userId` 记群主（chat.json 的 userId 仅作来源信息，访问权由群成员资格裁定）。
   */
  async createGroupSession(groupId: string, owner: string, name: string): Promise<SessionData> {
    const id = randomUUID().replace(/-/g, "")
    const now = Date.now()
    const session: SessionData = {
      id,
      name: name || "多人会话",
      userId: owner,
      messages: [],
      todos: [],
      createdAt: now,
      updatedAt: now,
      group: { groupId, name: name || "多人会话" },
    }
    this.registerGroupSession(id, session.group!)
    // 目录映射必须**先于首次落盘**：chat.json 的落点由 sessionPath 根据该映射裁定，
    // 晚一步就会写进 users/{群主}/sessions/ 分片（本应在 groups/{groupId}/ 下）
    registerGroupSessionDir(this.opts.home, groupId, id)
    await this.ensureDir(join(this.dir(groupId, id), "tmp"))
    await this.save(session)
    return session
  }

  /* ---------- 会话导入（导出文件 → 新会话；见 DESIGN「会话管理·会话导入/导出」） ---------- */

  /** 导入校验的会话名长度上限（与 UI 重命名 maxLength=80 对齐）。 */
  static readonly IMPORT_NAME_MAX = 80

  /** 导入载荷 → 会话数据（校验 + 规范化；不落盘）。
   *  只收 name/createdAt/updatedAt/pinned/messages/todos/loadedSubAgents——id/userId/ctx 统计不收：
   *  id 由服务端新分配（跨实例不冲突，也不给「指名注入某会话 id」开口子）、导入者成为 owner、
   *  ctx 用量由 toSessionInfo 按消息重新估算（导出侧本就不携带）。非法载荷执 error（WS reject / REST 400）。
   *  `maxMessages` = 导入侧条数上限（与 store 实例同一值；不限时传 `DEFAULT_MAX_CACHE_MESSAGES`）。 */
  static parseImport(userId: string, data: unknown, maxMessages: number = DEFAULT_MAX_CACHE_MESSAGES): SessionData {
    if (typeof data !== "object" || data === null) throw new Error("session payload must be an object")
    const d = data as Partial<SessionImportData> & Record<string, unknown>
    const name = typeof d.name === "string" ? d.name.trim().slice(0, SessionStore.IMPORT_NAME_MAX) : ""
    if (!name) throw new Error("session name required")
    const now = Date.now()
    if (d.messages !== undefined && !Array.isArray(d.messages)) throw new Error("messages must be an array")
    const all = (d.messages ?? []) as Message[]
    // 超上限保留末尾（最新消息更有价值，与 append 裁剪丢头部同向）；不限时原样全收
    const messages = Number.isFinite(maxMessages) ? all.slice(-Math.max(2, Math.floor(maxMessages))) : all
    for (const m of messages) {
      if (m && typeof m === "object" && typeof m.role === "string" && m.role !== "user" && m.role !== "assistant" && m.role !== "tool" && m.role !== "system") {
        throw new Error(`invalid message role: ${String(m.role)}`)
      }
    }
    if (d.todos !== undefined && !Array.isArray(d.todos)) throw new Error("todos must be an array")
    const todoStatuses = new Set(["pending", "in_progress", "completed", "failed", "cancelled"])
    const todos = ((d.todos ?? []) as TodoItem[]).filter((t) => t && typeof t === "object" && typeof t.title === "string" && !!t.title.trim()).map((t, i) => ({
      ...t,
      id: typeof t.id === "string" && t.id ? t.id.slice(0, 64) : `imported-${i + 1}`,
      status: (t.status && todoStatuses.has(t.status) ? t.status : "pending") as TodoItem["status"],
    }))
    if (d.loadedSubAgents !== undefined && !Array.isArray(d.loadedSubAgents)) throw new Error("loadedSubAgents must be an array")
    const loadedSubAgents = ((d.loadedSubAgents ?? []) as unknown[]).filter((x): x is string => typeof x === "string" && !!x)
    // 导入时间与导出侧字段约定：createdAt/updatedAt 不晚于当前时间（手改文件给未来值会打乱列表排序）
    const ts = (v: unknown): number => (typeof v === "number" && Number.isFinite(v) && v > 0 ? Math.min(Math.floor(v), now) : now)
    const createdAt = ts(d.createdAt)
    return {
      id: randomUUID().replace(/-/g, ""),
      name,
      userId,
      messages,
      todos,
      ...(loadedSubAgents.length ? { loadedSubAgents } : {}),
      ...(d.pinned === true ? { pinned: true } : {}),
      createdAt,
      updatedAt: Math.max(createdAt, ts(d.updatedAt)),
    }
  }

  /** 导入会话（校验 → 新 id → 落盘）：返回新建会话；重名不合并（每次导入都是新会话）。 */
  async importSession(userId: string, data: unknown): Promise<SessionData> {
    const session = SessionStore.parseImport(userId, data, this.maxMessages)
    const dir = this.dir(userId, session.id)
    await this.ensureDir(join(dir, "tmp"))
    await this.save(session, { touch: false }) // 导入不动排序基线（保留导出侧时间，列表按原时间归组）
    return session
  }

  /**
   * 从现有会话派生一个新会话（上下文交接，DESIGN「上下文交接」）：新 id、同样归属、消息全量拷贝。
   *
   * 为何需要：上下文一旦被改写（模型删改上下文、压缩、护栏降级），服务端前缀缓存自改动点起全失效，
   * 老会话之后的每一轮都在无缓存状态下重发整段历史。把**改好的上下文**交接给一个新会话，
   * 新会话从头建立一次缓存后就能持续命中；老会话原样留档（历史与附件都在，只读）。
   *
   * 不搬的东西：usage 基线（`ctxInputTokens`/`ctxAtMessage` 是老会话的锚点，对新会话无意义）、
   * 截断计数（已写进消息文本的提示不动）。吐带：`loadedSubAgents`（否则新会话看不到已装载的子Agent）、
   * `dynamicTools`（js defineTool 定义）、`todos`（未完成的事要继续）。
   */
  async deriveSession(
    sessionId: string,
    userId: string,
    opts: { name?: string; messages?: Message[] } = {},
  ): Promise<SessionData> {
    const src = await this.load(sessionId, userId)
    if (!src) throw new Error(`session not found: ${sessionId}`)
    const now = Date.now()
    const name = (opts.name ?? "").trim().slice(0, SessionStore.IMPORT_NAME_MAX) || `${src.name}（续）`.slice(0, SessionStore.IMPORT_NAME_MAX)
    const created: SessionData = {
      id: randomUUID().replace(/-/g, ""),
      name,
      userId,
      // 消息拷贝一份（与源会话不共享对象：两边各自落盘，后续编辑互不影响）
      messages: (opts.messages ?? src.messages).map((m) => ({ ...m })),
      todos: src.todos.map((t) => ({ ...t })),
      createdAt: now,
      updatedAt: now,
      ...(src.loadedSubAgents?.length ? { loadedSubAgents: [...src.loadedSubAgents] } : {}),
      ...(src.dynamicTools?.length ? { dynamicTools: src.dynamicTools.map((t) => ({ ...t })) } : {}),
      ...(src.pinned ? { pinned: true } : {}),
    }
    const dir = this.dir(userId, created.id)
    await this.ensureDir(join(dir, "tmp"))
    await this.save(created, { touch: false })
    return created
  }

  async load(id: string, user?: string): Promise<SessionData | null> {
    if (!isValidSessionId(id)) return null // 格式白名单：穿越串/畸形 id 一律视为不存在
    // 群会话：**访问权只看群成员资格**（不是会话目录所属人）——非成员一律视为不存在（不泄露存在性）
    const g = this.groupOfSession(id)
    if (g) {
      if (!user) return null // 无用户上下文：群会话不可匿名装载（ownerOf 也不回群主）
      if (!this.opts.groupAccess?.(id, user)) return null
      const cachedG = this.cache.get(id)
      if (cachedG) {
        this.touchCache(cachedG)
        return cachedG
      }
      const dir = this.dir(g.groupId, id)
      const s = await this.readFileByPath(join(dir, "chat.json"))
      if (s) {
        s.group = g
        this.touchCache(s)
      }
      return s
    }
    const cached = this.cache.get(id)
    if (cached) {
      // 缓存命中仍须校验归属：session id 可能被跨用户猜中/引用，
      // 按 id 直接返回会形成跨用户读取与实时事件泄漏。
      // 旧版无 userId 会话在 load 时已按查找目录补全归属（见下），缓存内必有归属
      // 命中刷新位置（LRU）：运行中会话不因其他会话活跃而被挤出（挤出后无 user 的
      // appendMessage/getTodos 装载失败会中断运行中任务）
      if (!user || cached.userId === user) {
        this.touchCache(cached)
        return cached
      }
      return null
    }
    if (user) {
      // Deterministic path lookup when the owning user is known (sharded by id hash).
      const direct = join(sessionPath(this.opts.home, user, id), "chat.json")
      const s = await this.readFileByPath(direct)
      if (s) {
        // 归属校验与缓存分支一致：路径命中但 chat.json 内 userId 属于他人时拒绝
        // （正常会话的 userId 即所在目录用户；不一致仅可能因目录被手工移动/复制）
        if (s.userId && s.userId !== user) return null
        // 旧版会话缺 userId 字段：所在目录即归属，读时补全（防缓存/索引跨用户命中旧数据）
        if (!s.userId) s.userId = user
        this.touchCache(s)
        return s
      }
      // Fallback: index populated by a prior listSessions(user) —— 仅搜索该用户自己的索引，
      // 避免「跨用户索引命中无 userId 的旧版会话」导致会话泄漏
      const viaIndex = await this.readFileByPath(this.findByList(id, this.indexedPathsByUser.get(user) ?? []))
      if (viaIndex && (!viaIndex.userId || viaIndex.userId === user)) {
        if (!viaIndex.userId) viaIndex.userId = user
        this.touchCache(viaIndex)
        return viaIndex
      }
    }
    return null
  }

  private findByList(id: string, index: string[]): string | null {
    // resolved from listSessions paths cache
    const tail = `${id}${sep}chat.json`
    for (const p of index) {
      if (p.endsWith(tail)) return p
    }
    return null
  }

  async listSessions(userId: string): Promise<SessionData[]> {
    const base = join(this.opts.home, "users", userId, "sessions")
    const out: SessionData[] = []
    const index: string[] = []
    await walkDir(base, 3, async (p) => {
      if (!p.endsWith("chat.json")) return
      try {
        const session = JSON.parse(await readFile(p, "utf8")) as SessionData
        if (session.id && !session.group && (session.userId === userId || !session.userId)) {
          out.push(session)
          index.push(p)
        }
      } catch {
        /* skip corrupt */
      }
    })
    this.indexedPathsByUser.set(userId, index)
    // 群会话（多人会话）：目录不在用户下，只列本用户参与的群
    for (const [sid, g] of this.groupOf) {
      if (!this.opts.groupAccess?.(sid, userId)) continue
      const s = await this.load(sid, userId)
      if (s) out.push(s)
      else log.warn(`[store] 群会话正文缺失：${g.groupId}`)
    }
    // 置顶优先，组内按更新时间倒序
    return out.sort((a, b) => Number(b.pinned ?? false) - Number(a.pinned ?? false) || b.updatedAt - a.updatedAt)
  }

  /**
   * 会话列表（元信息）：列表消费方（UI 列表/快照/目录选择/机器人命令）只需标题与时间，
   * 本方法优先读 meta.json（小文件），仅在缓存缺失/陈旧时回退解析 chat.json 并就地刷行缓存——
   * 避免为拿元信息而解析全部会话正文（会话越长越多，列表开销越大）。
   */
  async listSessionInfos(userId: string): Promise<SessionInfo[]> {
    const base = join(this.opts.home, "users", userId, "sessions")
    const out: Array<{ info: SessionInfo; pinned: boolean; updatedAt: number }> = []
    const index: string[] = []
    // **并发**：state.snapshot 每 3s 一次（自检），而会话多时逐会话串行 stat+readFile 是真支出
    // （实测 109 个会话：串行 63ms、并发 2.9ms）。这里按 chat.json 清单并发读（并发上限靠
    // 文件系统与 Promise.all 自然节流；单会话失败不拖全场——逐个 try/catch，与串行版语义一致）。
    const chats = (await walkFiles(base, 3)).filter((p) => p.endsWith("chat.json"))
    const rows = await Promise.all(
      chats.map(async (p) => {
        const dir = dirname(p)
        try {
          const st = await stat(p)
          const meta = await this.readMeta(join(dir, META_FILE), st)
          if (meta && meta.id && (meta.userId === userId || !meta.userId)) {
            // 群会话正文不会出现在用户目录下，此处不会命中群会话；防御性排除（手工移动目录的情形）
            if (!this.groupOfSession(meta.id)) {
              return { hit: true as const, path: p, info: toSessionInfo(metaToSession(meta)), pinned: meta.pinned === true, updatedAt: meta.updatedAt }
            }
          }
          // 元信息缺失/陈旧（存量会话、外部编辑、旧版本写入）：回退读正文并建立缓存
          const session = JSON.parse(await readFile(p, "utf8")) as SessionData
          if (session.id && !session.group && (session.userId === userId || !session.userId)) {
            await this.writeMeta(session, dir, { size: st.size, mtimeMs: st.mtimeMs })
            return { hit: true as const, path: p, info: toSessionInfo(session), pinned: session.pinned === true, updatedAt: session.updatedAt }
          }
          return null
        } catch {
          /* skip corrupt */
          return null
        }
      }),
    )
    for (const r of rows) {
      if (!r || !r.hit) continue
      out.push({ info: r.info, pinned: r.pinned, updatedAt: r.updatedAt })
      index.push(r.path)
    }
    this.indexedPathsByUser.set(userId, index)
    // 群会话（多人会话）：不属于任何用户，只列本用户参与的群；元信息带群归属与群内身份（前端据此渲染标识）
    for (const [sid, g] of this.groupOf) {
      const access = this.opts.groupAccess?.(sid, userId)
      if (!access) continue
      const s = await this.load(sid, userId)
      if (!s) continue
      out.push({
        info: { ...toSessionInfo(s), group: { id: g.groupId, name: g.name, memberName: access.memberName, role: access.role } },
        pinned: s.pinned === true,
        updatedAt: s.updatedAt,
      })
      // 群会话不进用户路径索引（load 的群分支不经索引）
    }
    // 置顶优先，组内按更新时间倒序
    out.sort((a, b) => Number(b.pinned) - Number(a.pinned) || b.updatedAt - a.updatedAt)
    return out.map((x) => x.info)
  }

  /** 读取元信息；文件缺失/损坏/与正文指纹不符（陈旧）时返回 null，由调用方回退读正文。 */
  private async readMeta(path: string, st: SourceStamp): Promise<SessionMeta | null> {
    try {
      const meta = JSON.parse(await readFile(path, "utf8")) as SessionMeta
      if (!meta.id || !meta.source) return null
      if (meta.source.size !== st.size || meta.source.mtimeMs !== st.mtimeMs) return null
      return meta
    } catch {
      return null
    }
  }

  /** 原子写元信息（tmp + rename）；失败静默——缓存缺失只影响下次列表速度，功能不受影响。 */
  private async writeMeta(session: SessionData, dir: string, source: SourceStamp): Promise<void> {
    const target = join(dir, META_FILE)
    const body = JSON.stringify(toSessionMeta(session, source))
    try {
      await writeFile(`${target}.tmp`, body)
      await rename(`${target}.tmp`, target)
    } catch {
      try {
        await writeFile(target, body)
      } catch {
        /* 目录不可写等情况：列表下次仍回退读正文 */
      }
    }
  }

  /**
   * 会话归属查询（无 user 上下文的调用方使用，如 webhook 事件过滤）：命中内存缓存
   * 或最近加载/创建记录；未命中返回 null（表示归属未知，调用方按未过滤处理）。
   */
  ownerOf(sessionId: string): string | null {
    // 群会话**没有单一所有人**：返回群主会把事件只投给一个人（其余成员永远收不到流）——
    // 受众由 groups.audienceOf 给出，此处如实返回 null（调用方据此走广播/受众路由）。
    if (this.groupOfSession(sessionId)) return null
    const cached = this.cache.get(sessionId)
    if (cached?.userId) return cached.userId
    return this.owners.get(sessionId) ?? null
  }

  private async readFileByPath(p: string | null): Promise<SessionData | null> {
    if (!p) return null
    try {
      const raw = await readFile(p, "utf8")
      const s = JSON.parse(raw) as SessionData
      // 旧版本/中断产生的历史配对缺陷在装载时自愈（下次 save 落盘），否则会话将无法继续请求模型
      s.messages = repairToolPairing(s.messages)
      return s
    } catch {
      return null
    }
  }

  /** touch: false 跳过 updatedAt 刷新（置顶等元数据操作专用——不动排序基线，旧会话置顶不跳组）。
   *
   *  已移除会话（删除 / GC 归档）**拒绝落盘**：移除后仍持有旧 `SessionData` 的调用方（运行中任务收尾、
   *  上下文压缩、任务结果写回 等直接 save 路径）会把已删/已归档会话连同数据整体重建——会话已从列表/磁盘
   *  消失，写入应当报错而非静默复活。引用为“已死”是编程错误，按 fail-closed 报出（与 appendMessage
   *  的 session not found 同口径）。新建会话（新 id 不复用）、回收站恢复（clearRemoved）与主动重建
   *  （`recreateSession`——调用方显式声明）不受影响。 */
  async save(session: SessionData, opts: { touch?: boolean } = {}): Promise<void> {
    const reason = this.removed.get(session.id)
    if (reason) throw new Error(`session ${reason}: ${session.id}（已从存储移除，不再落盘）`)
    if (opts.touch !== false) session.updatedAt = Date.now()
    const dir = this.dir(this.ownerKeyOf(session), session.id)
    await this.ensureDir(dir)
    // 原子写（tmp + rename）：每条消息都全量重写 chat.json，进程崩溃/断电/磁盘满中断在写入中途
    // 会留下截断 JSON——装载侧 parse 失败被静默吞掉（会话「消失」且无法自愈）。先写临时文件、
    // rename 原子替换（Bun/libuv 在 Windows 上等价 MoveFileExW REPLACE_EXISTING），最坏情况
    // 只残留无害的 .tmp 文件
    const target = join(dir, "chat.json")
    const tmpPath = `${target}.tmp`
    const body = JSON.stringify(session, null, 2)
    await writeFile(tmpPath, body)
    try {
      await rename(tmpPath, target)
    } catch {
      // Windows 上目标正被并发读取（readFile 句柄未关）时 MoveFileEx 替换失败（EPERM）：
      // 回退直接覆写（原子性降级为最佳努力）——rename 竞态不应中断整个任务
      await writeFile(target, body)
    }
    this.touchCache(session)
    // 同步刷新列表元信息（列表接口据此免读正文）：指纹取刚写入的 chat.json——写入竞态只会
    // 让 meta 偏旧（下次列表回退读正文并刷新），不会展示错误数据
    try {
      const st = await stat(target)
      await this.writeMeta(session, dir, { size: st.size, mtimeMs: st.mtimeMs })
    } catch {
      /* 元信息写失败：列表回退读正文，功能不受影响 */
    }
  }

  /**
   * 上下文用量落盘（每轮真值到达时调用）：只更新内存会话字段 + 原子重写 meta.json（小文件），
   * **不重写 chat.json**——会话列表 / 状态快照 / 页面刷新读到的因此与
   * `event.session.ctx` 实时推送同口径；否则这些读取面只能拿到「上次任务结束时写入的值」，
   * 运行中刷新会在陈旧值与实时真值之间来回跳（30% / 60% 交替）。
   *
   * `ctxInputTokens`/`ctxAtMessage` 给出时同步建立真实 usage 基线（**每轮真值即时落盘，不只任务
   * 结束**；随后任何一次 save（如本轮 assistant/tool 消息落盘）都会把它写进 chat.json）：任务
   * 中断/进程重启后，下一次 run 的压缩判定与列表展示仍以真值为准而非估算。未给出（压缩/护栏
   * 降级已清除基线）时不动基线，沿用调用方设置的清除态。
   *
   * chat.json 的 source 指纹（size/mtimeMs）原样沿用：meta 新鲜度判定不受影响（正文未变，
   * 指纹本就该保持）；下一次 save() 会按新正文重新写入两端。
   */
  async updateCtxStats(
    sessionId: string,
    userId: string,
    stats: { ctxTokens: number; ctxCachedTokens?: number; ctxInputTokens?: number; ctxAtMessage?: number },
  ): Promise<void> {
    const session = this.cache.get(sessionId)
    // 归属判定：普通会话仅本人；群会话任一成员（ctx 统计是会话级事实，与哪个成员触发无关）
    if (!session || (session.group ? !this.opts.groupAccess?.(sessionId, userId) : session.userId !== userId)) return
    if (this.removed.has(sessionId)) return
    session.ctxTokens = stats.ctxTokens
    session.ctxCachedTokens = stats.ctxCachedTokens
    if (stats.ctxInputTokens !== undefined) {
      session.ctxInputTokens = stats.ctxInputTokens
      session.ctxAtMessage = stats.ctxAtMessage
    }
    const dir = this.dir(session.userId, session.id)
    try {
      const st = await stat(join(dir, "chat.json"))
      await this.writeMeta(session, dir, { size: st.size, mtimeMs: st.mtimeMs })
    } catch {
      /* 元信息写失败：列表回退读正文（值略旧），功能不受影响 */
    }
  }

  /**
   * 累计用量落盘（DESIGN「用量计量与会话统计」）：只更新内存会话对象 + 原子重写 meta.json，
   * **不重写 chat.json**——理由与 `updateCtxStats` 相同：每轮调用都会记账，重写几十 MB 的正文
   * 是纯浪费；正文里的 `usage` 由随后任意一次常规 save 自然带上（与本方法同值），meta 则立刻可读。
   *
   * `stats` 给出时一并写交互统计快照（引擎在消息落盘后补实时首响样本时用）。
   */
  async updateUsage(
    sessionId: string,
    userId: string,
    usage: SessionData["usage"],
    stats?: SessionStats,
  ): Promise<void> {
    const session = this.cache.get(sessionId)
    if (!session || (session.group ? !this.opts.groupAccess?.(sessionId, userId) : session.userId !== userId)) return
    if (this.removed.has(sessionId)) return
    if (usage) session.usage = usage
    if (stats) session.stats = stats
    const dir = this.dir(session.userId, session.id)
    try {
      const st = await stat(join(dir, "chat.json"))
      await this.writeMeta(session, dir, { size: st.size, mtimeMs: st.mtimeMs })
    } catch {
      /* 元信息写失败：列表回退读正文（值略旧），功能不受影响 */
    }
  }

  /** 会话累计用量（内存优先：含尚未落盘的近期记账）。 */
  usageOf(sessionId: string): SessionData["usage"] | undefined {
    return this.cache.get(sessionId)?.usage
  }

  /**
   * 超限截断（顺序保留、按批执行；**仅在显式配置了条数上限时生效**，缺省不限则恒为空操作）：
   * 受保护消息（isProtectedMessage：系统提示词/用户输入/压缩摘要/子会话运行存档）原位保留，从最早的其他消息
   * （assistant/tool）开始丢弃直到长度降到**低水位**（`trimTargets().low`，而非「刚好压回上限」）——裁剪会
   * 改写送模型的历史前缀（服务端前缀缓存失效），按批裁剪把前缀变化摊薄到每积累 `trimTargets().batch`
   * 条消息一次，逐条挤出则等于每条新消息都改一次前缀。不重排消息顺序（append 语义装载的提示词消息保持
   * 在末尾，前端渲染与缓存引用顺序稳定），避免压缩摘要（受保护）被当普通历史丢弃而让压缩成果静默作废、
   * 避免装载提示词（会话恢复关键记录）与用户输入丢失。受保护消息本身使长度高于低水位时按原样保留
   *（软上限，用户输入与系统提示词不改变优先）。丢弃按 tool_call 配对原子执行——assistant(toolCalls) 被丢弃时
   * 连带其后紧邻的 tool 结果（拆散配对会产生孤儿 tool 消息，严格校验的 LLM 接口会拒绝整个请求），
   * 实际保留条数可略低于低水位（配对完整性优先）。
   *
   * 返回 { messages, dropped }：dropped 为本次**实际移除**的消息条数（含配对连带丢弃的 tool 结果）——
   * 调用方累计进 `SessionData.trimmed`，由 loadHistory 注入「历史裁剪」提示（模型据此知道更早内容已不在
   * 上下文中，而不是无声断裂）。
   */
  private trimToCacheLimit(messages: Message[]): { messages: Message[]; dropped: number } {
    const max = this.maxMessages
    if (!Number.isFinite(max) || messages.length <= max) return { messages, dropped: 0 }
    // 目标：把长度降到低水位（一次腾出 batch 条余量）——可丢消息不足时实际移除少于目标 (软上限)
    const goal = messages.length - trimTargets(max).low
    const out: Message[] = []
    let removed = 0
    for (let i = 0; i < messages.length; i++) {
      const m = messages[i]
      if (isProtectedMessage(m) || removed >= goal) {
        out.push(m)
        continue
      }
      removed++
      if (m.role === "assistant" && m.toolCalls?.length) {
        // 配对原子性：连带丢弃其后紧邻的 tool 结果，连带丢弃数同样计入移除数（否则下次裁剪会提前触发）
        while (i + 1 < messages.length && messages[i + 1].role === "tool" && !isProtectedMessage(messages[i + 1])) {
          i++
          removed++
        }
      }
    }
    return { messages: out, dropped: removed }
  }

  /** 超限截断丢弃记录的累计（chat.json 持久化 `trimmed`）：loadHistory 据此注入裁剪提示。 */
  private recordTrim(session: SessionData, dropped: number): void {
    if (dropped <= 0) return
    session.trimmed = { count: (session.trimmed?.count ?? 0) + dropped, at: Date.now() }
  }

  /** userId 可选：任务流程内的持久化调用传归属用户，缓存被挤出后仍可从磁盘确定性装载（LRU 双保险）。 */
  async appendMessage(sessionId: string, msg: Message, userId?: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    session.messages.push(msg)
    const trimmed = this.trimToCacheLimit(session.messages)
    session.messages = trimmed.messages
    this.recordTrim(session, trimmed.dropped)
    if (trimmed.dropped > 0) {
      // 裁剪改写了历史（丢掉最早一批消息）：增量口径无法"减去"已移除部分的贡献，重算一次
      session.stats = recomputeStats(session.messages)
    } else {
      this.accumulateStats(session, msg)
    }
    await this.save(session)
  }

  /** 交互统计增量累计（DESIGN「用量计量与会话统计」·交互面）：把一条新消息并入 `session.stats`。
   *  装载提示词消息（`loadedAgent`）先登记装载事实——同一条消息触发的工具调用即可正确归属到该子Agent。 */
  private accumulateStats(session: SessionData, msg: Message): void {
    const stats = (session.stats ??= emptyStats())
    const loaded = new Set<string>(session.loadedSubAgents ?? [])
    for (const m of session.messages) if (m.loadedAgent) loaded.add(m.loadedAgent)
    applyMessage(stats, msg, loaded)
  }

  /** 由正文重算交互统计（旧会话首次访问 / 截断 / 压缩后调用）：这些操作本来就要读全文，
   *  顺带重算一次是零边际成本且永远正确的做法。 */
  refreshStats(session: SessionData): SessionStats {
    session.stats = recomputeStats(session.messages)
    return session.stats
  }

  /** 截断会话消息：删除 beforeMsgId 及之后的所有消息（撤回该消息及其后续，用户/助手消息均可）。
   *  后缀删除不破坏 assistant(toolCalls)/tool 配对（工具结果恒在其发起消息之后，随之一并删除）。 */
  async truncateMessages(sessionId: string, userId: string, beforeMsgId: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    const idx = session.messages.findIndex((m) => m.id === beforeMsgId)
    if (idx === -1) throw new Error(`message not found: ${beforeMsgId}`)
    session.messages = session.messages.slice(0, idx)
    // 真实 usage 基线的索引锚点随删除错位（与压缩同因）：清除基线回退估算，下次真实调用重建
    session.ctxInputTokens = undefined
    session.ctxCachedTokens = undefined
    session.ctxAtMessage = undefined
    session.ctxTokens = estimateCtxTokens(session.messages)
    // 统计随消息前缀重算（后缀删除后总量与首响样本都要跟着变）
    this.refreshStats(session)
    await this.save(session)
  }

  /**
    * 上下文压缩：将 [from, to) 区间内【可压缩】历史消息替换为一条摘要消息（DESIGN「上下文保护」）。
 * 可压缩口径（isCompressibleMessage）：**除系统提示词外全部**——近消息由滑动窗口排除在区间之外原样保留，
 * 区间内的用户输入/assistant/tool 消息被摘要替换并**完全移除**（摘要是其唯一留存形态）；
 * 区间内夹带的系统提示词消息（主 system 段/装载提示词）**原样保留**（不参与替换，原则：系统提示词不压缩）。
 * 摘要消息标记 compacted/summary，loadHistory 时作为 user 角色注入（不污染 system 段）。
 * 区间内无可压缩消息时不做任何改动（不创建摘要、不动 usage 基线）。
   * **摘要置于消息数组最前**（压缩原则：远的消息压缩后放到数组前面，不与近期原文交错；
   * 模型先读历史摘要再读近期原文，越旧的信息越靠前）；**既有摘要一并吸收**（absorbSummaries 默认开）——
   * 长会话反复压缩时摘要恒为一条（旧摘要内容由调用方纳入新摘要输入，信息不丢）。
   * 返回压缩后的消息列表。
   */
  async compactMessages(sessionId: string, userId: string, opts: { from: number; to: number; summary: string; absorbSummaries?: boolean }): Promise<Message[]> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    const messages = session.messages
    const start = Math.max(0, opts.from)
    const end = Math.min(messages.length, opts.to)
    if (start >= end) return messages
    const slice = messages.slice(start, end)
    // 系统提示词消息（角色 system：主 system 段/装载提示词/既有摘要）原位保留——系统提示词不压缩；
    // 其余消息（含用户输入）随区间被摘要替换并完全移除（**原文不再保留**：摘要即其唯一留存形态）
    const kept = slice.filter((m) => !isCompressibleMessage(m))
    const removed = slice.length - kept.length
    if (removed === 0) return messages
    const firstTs = messages[start]?.createdAt
    const lastTs = messages[end - 1]?.createdAt
    const compacted: Message = {
      id: randomUUID().replace(/-/g, ""),
      role: "system",
      content: opts.summary,
      compacted: true,
      summary: removed > 1 ? `已压缩 ${removed} 条历史消息（${firstTs} ~ ${lastTs}）` : "已压缩 1 条历史消息",
      createdAt: Date.now(),
    }
    // 摘要放数组最前；区间内保留的受保护消息紧随其后（原位），区间外消息顺序不变
    let next = [compacted, ...messages.slice(0, start), ...kept, ...messages.slice(end)]
    if (opts.absorbSummaries !== false) next = next.filter((m) => m === compacted || !m.compacted)
    // 区间边界可能切在 assistant(toolCalls)/tool 配对中间——压缩后立即修复配对完整性
    const trimmed = this.trimToCacheLimit(repairToolPairing(next))
    session.messages = trimmed.messages
    this.recordTrim(session, trimmed.dropped)
    // 消息被摘要替换后，真实 usage 基线的索引锚点（ctxAtMessage）错位：清除基线，
    // 压缩判定回退估算，直至下一次真实模型调用重建基线（DESIGN「上下文保护」）
    session.ctxInputTokens = undefined
    session.ctxCachedTokens = undefined
    session.ctxAtMessage = undefined
    // 展示值（ctxTokens）同样随真值失效：不清就等于长期展示「压缩前」的旧数（压缩后 UI 仍报
    // 压缩前的百分比）——与 truncateMessages 同口径重算为当前消息的估算值
    session.ctxTokens = estimateCtxTokens(session.messages)
    // 区间被摘要替换后消息条数与轮次都变了：统计由正文重算（压缩路径本就要读全文）
    this.refreshStats(session)
    await this.save(session)
    return session.messages
  }

  async getTodos(sessionId: string, userId?: string): Promise<TodoItem[]> {
    const session = await this.load(sessionId, userId)
    return session?.todos ?? []
  }

  async setTodos(sessionId: string, todos: TodoItem[], userId?: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    session.todos = todos
    await this.save(session)
  }

  async rename(sessionId: string, name: string, userId?: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    session.name = name
    await this.save(session)
  }

  /** 置顶/取消置顶（元数据操作）：不刷新 updatedAt，取消时清字段保持落盘干净。 */
  async setPinned(sessionId: string, pinned: boolean, userId?: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    session.pinned = pinned || undefined
    await this.save(session, { touch: false })
  }

  /** 会话模型配置切换（元数据操作）：name 为空/未给出则清除（回落清单默认配置）；
   *  不刷新 updatedAt（切模型不该把会话跳到列表顶部）。 */
  async setModelConfig(sessionId: string, name: string | undefined, userId?: string): Promise<void> {
    const session = await this.load(sessionId, userId)
    if (!session) throw new Error(`session not found: ${sessionId}`)
    session.modelConfig = name?.trim() || undefined
    await this.save(session, { touch: false })
  }

  /**
   * 删除会话：磁盘目录移除 + 缓存失效 + 置移除标记。
   * 失效必须发生在 load 之后——load 命中/回读都会把会话放回缓存（touchCache），
   * 先失效再读等于没失效：缓存残留会让已删会话仍可被 load 读到（REST GET/WS session.get
   * 返回已删数据，删除不生效），且后续任何 save()（运行中任务收尾、改待办等）会把目录重建、
   * 删掉的数据复活（与 GC 归档路径同理，evict 注释已就此告警）。
   */
  async delete(sessionId: string, userId?: string): Promise<void> {
    this.owners.delete(sessionId)
    const session = await this.load(sessionId, userId)
    if (!session) {
      // 未找到（不存在/归属未知）：仅失效缓存；**不置移除标记**——目录可能仍在磁盘
      //（如未传 userId 而会话未在缓存），置标记会让它后续无谓地拒绝落盘
      this.evict(sessionId)
      return
    }
    if (session.group) {
      // 群会话不能从会话列表里删掉：它是全群的共同上下文，不属于单个成员。
      // 要清空上下文请用截断/压缩，要彻底结束请走群解散（group.dissolve，仅群主）
      throw new Error("多人会话不能单独删除：请让群主解散该群（或改用截断/压缩清理上下文）")
    }
    await rm(this.dir(session.userId, sessionId), { recursive: true, force: true })
    this.markRemoved(sessionId, "deleted")
  }

  /** 以同一 id 主动重建会话（确定性会话 id 的通道在会话被删除 / GC 归档后重新开始，如飞书 chat_id →
   *  会话 id）：清除移除标记后落盘——`save()` 的 fail-closed 只针对「移除后仍持有旧 `SessionData` 的
   *  隐式落盘」（运行中任务收尾/压缩/任务结果写回），主动重建由调用方经本方法显式声明。
   *  clean: true 先删除旧目录（连同 tmp 附件），即「清空上下文重建」。 */
  async recreateSession(session: SessionData, opts: { clean?: boolean } = {}): Promise<void> {
    if (opts.clean) await rm(this.dir(this.ownerKeyOf(session), session.id), { recursive: true, force: true })
    this.clearRemoved(session.id)
    await this.save(session)
  }

  /**
   * 会话已从存储移除（删除 / GC 归档后调用）：失效缓存 + 置移除标记。
   * 移除标记使 `save()` 拒绝为该 id 落盘——移除后仍持有旧 `SessionData` 的调用方
   * （运行中任务收尾/压缩/任务结果写回 等直接 save 路径）不会把已删/已归档会话连同数据整体重建。
   */
  markRemoved(sessionId: string, reason: RemovalReason): void {
    this.evict(sessionId)
    this.removed.set(sessionId, reason)
  }

  /** 清除移除标记（回收站恢复会话后调用）：恢复的会话可正常读写（恢复的是新目录，无陈旧引用风险）。 */
  clearRemoved(sessionId: string): void {
    this.evict(sessionId)
    this.removed.delete(sessionId)
  }

  /** 群会话访问断言（按会话寻址的存储方法统一入口）：群会话只有成员可读写——
   *  报错而不是返回空：调用方（REST 文件接口/沙箱）本应先用会话访问权判定，
   *  到了这里才发现不是成员属于调用路径漏判，静默返回空会把越权写成“文件不存在”。 */
  private assertGroupAccess(sessionId: string, userId: string): void {
    if (!this.groupOfSession(sessionId)) return
    if (!this.opts.groupAccess?.(sessionId, userId)) throw new Error(`session not found: ${sessionId}`)
  }

  getTmpDir(sessionId: string, userId: string): string {
    this.assertGroupAccess(sessionId, userId)
    return join(this.dir(userId, sessionId), "tmp")
  }

  /** 失效会话缓存（GC 归档/外部移动会话目录后调用，防止缓存命中后 save() 重建目录）。 */
  evict(sessionId: string): void {
    this.cache.delete(sessionId)
    this.envCache.delete(sessionId)
  }

  /** 会话根目录（工具产物与附件统一以它为基准）。群会话只取 id（目录由群映射决定）。 */
  getSessionDir(sessionId: string, userId: string): string {
    this.assertGroupAccess(sessionId, userId)
    return this.dir(userId, sessionId)
  }

  /** 会话 tmp/ 子树文件列表（DESIGN「会话临时文件查看与下载」：文件操作严格限定在会话 tmp/ 内，
   *  chat.json/env.json/todo.json 等会话数据文件不暴露）；保留 `tmp/` 前缀与既有路径语义一致。 */
  async listSessionFiles(sessionId: string, userId: string): Promise<FileEntry[]> {
    this.assertGroupAccess(sessionId, userId)
    const root = join(this.dir(userId, sessionId), "tmp")
    const out: FileEntry[] = []
    await this.walkFiles(root, "tmp", out)
    return out
  }

  /** 文件接口路径解析：以会话 tmp/ 为根（仅所有者可访问，配合沙箱拒绝 ../、绝对路径、符号链接）；
   *  兼容 `tmp/` 前缀路径（旧附件/截断引用路径）。返回安全绝对路径。 */
  resolveSessionTmpFile(sessionId: string, userId: string, path: string, sandboxEnabled: boolean): string {
    this.assertGroupAccess(sessionId, userId)
    const tmp = join(this.dir(userId, sessionId), "tmp")
    const p = path.startsWith("tmp/") ? path.slice(4) : path
    if (sandboxEnabled) return resolveInSandbox(tmp, p)
    return resolve(tmp, p)
  }

  /** 文件预览路径解析（files/preview 接口，DESIGN「文件链接弹窗查看」）：相对路径（含 `tmp/` 前缀）
   *  与 resolveSessionTmpFile 同规则（会话 tmp/ 为根）；**绝对路径**（code 项目文件等）
   *  按用户隔离边界放行——沙箱用户仅允许本用户数据目录（users/{user}/，与文件工具 project 参数经
   *  resolveInSandbox(root=users/{user}) 的可达范围一致，含符号链接逃逸检查），非沙箱（本地模式操作者
   *  本人，与文件工具能力对齐）放开绝对路径。 */
  resolvePreviewFile(sessionId: string, userId: string, path: string, sandboxEnabled: boolean): string {
    // 群会话的文件面同样只看成员资格（会话目录与用户目录无关，不能靠路径拼接做隐性隔离）
    const group = this.groupOfSession(sessionId)
    this.assertGroupAccess(sessionId, userId)
    if (isAbsolute(path)) {
      const abs = resolve(path)
      if (!sandboxEnabled) return abs
      // 群会话的绝对路径产物只能落在本群目录内（群目录不属于任何用户，不能拿用户目录当边界）
      const userRoot = group ? join(this.opts.home, "groups", group.groupId) : join(this.opts.home, "users", userId)
      const rel = relative(userRoot, abs)
      if (!rel || rel.startsWith("..") || isAbsolute(rel)) throw new Error(`path outside ${group ? "group data" : "user data"}: ${path}`)
      assertNoSymlinkEscape(userRoot, abs, path)
      return abs
    }
    return this.resolveSessionTmpFile(sessionId, userId, path, sandboxEnabled)
  }

  private async walkFiles(dir: string, prefix: string, out: FileEntry[]) {
    let entries
    try {
      entries = await readdir(dir, { withFileTypes: true })
    } catch {
      return
    }
    for (const e of entries) {
      const full = join(dir, e.name)
      const rel = prefix ? `${prefix}/${e.name}` : e.name
      if (e.isDirectory()) {
        out.push({ path: rel, size: 0, modifiedAt: 0, isDir: true })
        await this.walkFiles(full, rel, out)
      } else {
        try {
          const st = await stat(full)
          out.push({ path: rel, size: st.size, modifiedAt: st.mtimeMs, isDir: false })
        } catch {
          /* ignore */
        }
      }
    }
  }

  /** 会话 env（**纯内存，零落盘**——用户环境变量只存浏览器本地，服务端不留存）：
   *  进程重启即空，前端每次加载会话时自行同步所需键（applyApprovalSkip）；
   *  首次触达惰性清理历史版本落盘的 env.json（迁移，删除失败忽略）。 */
  async getEnv(sessionId: string, userId: string): Promise<Record<string, string>> {
    const dir = this.dir(userId, sessionId)
    if (this.envCache.has(sessionId)) {
      // LRU：命中刷新位置，超限时淘汰最久未用（长生命周期进程防无界增长）
      const hit = this.envCache.get(sessionId)!
      this.envCache.delete(sessionId)
      this.envCache.set(sessionId, hit)
      return hit
    }
    if (this.envCache.size >= MAX_ENV_CACHE_SESSIONS) {
      const oldest = this.envCache.keys().next().value
      if (oldest !== undefined) this.envCache.delete(oldest)
    }
    this.envCache.set(sessionId, {})
    try {
      await unlink(join(dir, "env.json"))
    } catch {
      /* 不存在（常态）或已清理 */
    }
    return {}
  }

  async setEnv(sessionId: string, userId: string, vars: Record<string, string | null>): Promise<Record<string, string>> {
    const current = await this.getEnv(sessionId, userId)
    for (const [k, v] of Object.entries(vars)) {
      if (v === null) delete current[k]
      else current[k] = v
    }
    this.envCache.set(sessionId, current)
    return current
  }

  private touchCache(session: SessionData) {
    this.cache.delete(session.id)
    this.cache.set(session.id, session)
    if (session.userId) {
      this.owners.delete(session.id)
      this.owners.set(session.id, session.userId)
    }
    if (this.cache.size > MAX_CACHE_SESSIONS) {
      const first = this.cache.keys().next().value
      if (first !== undefined) this.cache.delete(first)
    }
    // 归属记录上限保护：防止无界增长（活动会话规模远小于上限，超限仅影响归属兜底命中率）
    if (this.owners.size > 10_000) this.owners.clear()
  }
}
