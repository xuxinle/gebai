/**
 * Web UI 嵌入（iframe）核心：URL 参数解析、外观裁剪、与宿主窗口的消息契约。
 *
 * 本文件只放**纯逻辑**（不碰 DOM、不发消息），桥接实现在 `embed-bridge.ts`——契约边界能单测，
 * 协议演进不会悄悄破坏宿主集成。
 *
 * ## URL 参数
 * - `gb_embed=1`：声明「本页面被嵌入」。只影响握手（向父窗口发 `gebai:ready`）与默认外观。
 * - `gb_chrome=none`：隐藏标题栏（连带标题栏高度轨一起归零，消息区不留空条）；`full`（缺省）保留。
 * - `gb_sidebar=none`：收起会话侧栏；`full`（缺省）保留。
 * - `gb_embed_origin=<origin>[,<origin>…]`：允许下发命令的宿主 origin 白名单；`*` 表示任意来源。
 *   **缺省只认同源父窗口**——跨源嵌入必须由部署方显式声明，因为一旦放开，宿主页面就能代替
 *   用户点审批、发提示词（歌白的命令面就是用户的操作面）。
 * - `gb_compact=on|off`：嵌入态是否默认简略模式。**缺省开**（嵌入窗口通常不宽、宿主已承载业务
 *   信息，工具调用与推理过程是噪声）；`full`/`off` 保留完整模式。该默认值优先级最低——
 *   用户在歌白里手动切过就按用户的选择来。
 *
 * ## 消息契约
 * 宿主 → 歌白（必须带 `type`/`id`）：
 * - `{ type: "gebai:command", id, cmd, args? }` → 歌白回 `{ type: "gebai:reply", id, ok, result?|error? }`
 * - `{ type: "gebai:host-result", id, ok, output?, data?, error? }`：宿主执行完子代理工具调用后的回传
 * 歌白 → 宿主：
 * - `{ type: "gebai:ready", capabilities, state }`：握手（页面就绪、可用命令清单）
 * - `{ type: "gebai:reply", id, ok, result?, error? }`
 * - `{ type: "gebai:state", state }`：当前会话与运行态变化
 * - `{ type: "gebai:event", event }`：任务/消息/交互事件（见 `EMBED_EVENT_PREFIXES`）
 * - `{ type: "gebai:host-call", id, agent, tool, args }`：宿主注册的子代理要执行工具，等宿主回传
 * - `{ type: "gebai:chrome", header, sidebar }`：外观状态（宿主可据此同步自己的布局）
 * - `{ type: "gebai:host-agent", name, ok, result?|error? }`：宿主子代理注册结果
 *   （草稿态先登记、建出会话后补注册的那次也走这里——宿主否则不知道什么时候完成）
 */

/** 歌白 → 宿主 的消息类型。 */
export const EMBED_MSG = {
  ready: "gebai:ready",
  reply: "gebai:reply",
  state: "gebai:state",
  event: "gebai:event",
  hostCall: "gebai:host-call",
  chrome: "gebai:chrome",
  /** 宿主子代理注册结果（尤其是草稿态登记后的补注册，宿主不知道它何时完成）。 */
  hostAgent: "gebai:host-agent",
} as const

/** 宿主 → 歌白 的消息类型（与上面区分开，桥接只收这两种）。 */
export const HOST_MSG = {
  command: "gebai:command",
  hostResult: "gebai:host-result",
} as const

/** 转发给宿主的引擎事件（前缀匹配，payload 原样透传）：任务生命周期、消息、交互请求与了结、通知。 */
export const EMBED_EVENT_PREFIXES = [
  "event.task.",
  "event.user.message",
  "event.message.done",
  "event.approval.request",
  "event.choice.request",
  "event.env.request",
  "event.interaction.settled",
  "event.notice",
] as const

/** 可用命令清单（`gebai:ready` 与 `gebai:reply` 的能力面一致；宿主据此做能力探测）。 */
export const EMBED_COMMANDS = [
  "state.get",
  "session.list",
  "session.open",
  "session.new",
  "prompt",
  "stop",
  "composer.set",
  "approval.decide",
  "choice.decide",
  "env.decide",
  /** 宿主向当前会话注入环境变量（如 TRAIN_SYSTEM_TOKEN：跟着登录用户走，不落在部署环境里）。 */
  "env.set",
  "chrome",
  "theme",
  "agent.register",
  "agent.unregister",
] as const

export type EmbedCommand = (typeof EMBED_COMMANDS)[number]

export interface EmbedOptions {
  /** 声明的嵌入态（`gb_embed=1` 或显式给了外观/来源参数）。 */
  enabled: boolean
  /** 标题栏是否可见。 */
  header: boolean
  /** 会话侧栏是否可见。 */
  sidebar: boolean
  /** 嵌入态是否默认简略模式（`gb_compact=full|off` 可关）。 */
  compact: boolean
  /** 允许下发命令的 origin 列表；含 `"*"` 表示任意来源。 */
  allowedOrigins: string[]
  /** 是否由部署方显式声明过来源（false = 走「只认同源父窗口」缺省）。 */
  originsExplicit: boolean
}

function isOff(v: string | null): boolean {
  if (v === null) return false
  const s = v.trim().toLowerCase()
  return s === "none" || s === "0" || s === "off" || s === "false" || s === "hidden"
}

/**
 * 简略模式开关的取值（与外观参数**语义不同**，不能共用 `isOff`）：
 * 外观参数的缺省是「保留」，所以 `full` = 保留；而简略模式的缺省是「开」，所以 `full` = **完整模式** = 关。
 * 两边都用同一个词表示“不要裁剪”，因此在各自方向上要分别解析。
 */
function isCompactOff(v: string): boolean {
  const s = v.trim().toLowerCase()
  return s === "full" || isOff(s)
}

/** origin 归一：留 scheme://host:port（`URL.origin` 口径），非法值丢弃。 */
export function normalizeOrigin(raw: string): string | null {
  const s = raw.trim()
  if (!s) return null
  if (s === "*") return "*"
  try {
    return new URL(s).origin
  } catch {
    return null
  }
}

/**
 * 解析嵌入参数（`search` 为 `location.search`，可带可不带 `?`）。
 *
 * 开关语义与 `theme-core` 的 URL 偏好一致：显式 `none/0/off/false/hidden` 视为关闭，
 * 其余非空值（`1`/`full`/……）视为开启——外部链接常由业务系统拼装，不做严格枚举更耐用。
 */
export function parseEmbedOptions(search: string): EmbedOptions {
  const params = new URLSearchParams(search.startsWith("?") ? search.slice(1) : search)
  const embedRaw = params.get("gb_embed")
  const chromeRaw = params.get("gb_chrome")
  const sidebarRaw = params.get("gb_sidebar")
  const compactRaw = params.get("gb_compact")
  const originRaw = params.get("gb_embed_origin")
  const originsExplicit = originRaw !== null && originRaw.trim() !== ""
  const allowedOrigins: string[] = []
  if (originsExplicit) {
    for (const part of originRaw.split(",")) {
      const o = normalizeOrigin(part)
      if (o && !allowedOrigins.includes(o)) allowedOrigins.push(o)
    }
  }
  // 嵌入手柄：显式给了任一外观/来源参数即视为嵌入（宿主拼链接时不必记得再加 gb_embed=1）
  const enabled = (embedRaw !== null && !isOff(embedRaw)) || chromeRaw !== null || sidebarRaw !== null || originsExplicit
  return {
    enabled,
    // 外观缺省：嵌入态默认隐藏标题栏（宿主页面本来就有自己的标题），显式 full 才保留
    header: chromeRaw === null ? !enabled : !isOff(chromeRaw),
    sidebar: sidebarRaw === null ? true : !isOff(sidebarRaw),
    // 简略模式缺省：嵌入态默认开（窗口通常不宽、宿主已承载业务信息），显式 full/off 才关
    compact: compactRaw === null ? true : !isCompactOff(compactRaw),
    allowedOrigins: allowedOrigins.length ? allowedOrigins : [],
    originsExplicit: originsExplicit && allowedOrigins.length > 0,
  }
}

/** 来源是否被允许：白名单命中，或（未显式声明的缺省下）与页面同源。 */
export function isOriginAllowed(origin: string, opts: Pick<EmbedOptions, "allowedOrigins" | "originsExplicit">, selfOrigin: string): boolean {
  if (opts.allowedOrigins.includes("*")) return true
  if (opts.allowedOrigins.includes(origin)) return true
  if (opts.originsExplicit) return false
  return origin === selfOrigin
}

export interface EmbedCommandMessage {
  id: string
  cmd: string
  args: Record<string, unknown>
}

/** 解析宿主命令帧；形状不合法返回 null（不猜、不静默改语义）。 */
export function parseCommandMessage(data: unknown): EmbedCommandMessage | null {
  if (typeof data !== "object" || data === null) return null
  const o = data as Record<string, unknown>
  if (o.type !== HOST_MSG.command) return null
  const id = typeof o.id === "string" ? o.id.trim() : ""
  const cmd = typeof o.cmd === "string" ? o.cmd.trim() : ""
  if (!id || !cmd) return null
  const args = typeof o.args === "object" && o.args !== null && !Array.isArray(o.args) ? (o.args as Record<string, unknown>) : {}
  return { id, cmd, args }
}

export interface HostResultMessage {
  id: string
  ok: boolean
  output?: string
  data?: unknown
  error?: string
}

/** 解析宿主的子代理工具回传帧；形状不合法返回 null。 */
export function parseHostResultMessage(data: unknown): HostResultMessage | null {
  if (typeof data !== "object" || data === null) return null
  const o = data as Record<string, unknown>
  if (o.type !== HOST_MSG.hostResult) return null
  const id = typeof o.id === "string" ? o.id.trim() : ""
  if (!id) return null
  const out: HostResultMessage = { id, ok: o.ok === true }
  if (typeof o.output === "string") out.output = o.output
  if (o.data !== undefined) out.data = o.data
  if (typeof o.error === "string" && o.error) out.error = o.error
  return out
}

/** 事件是否该转发给宿主（前缀命中表）。 */
export function shouldForwardEvent(type: string): boolean {
  for (const p of EMBED_EVENT_PREFIXES) {
    if (p.endsWith(".") ? type.startsWith(p) : type === p) return true
  }
  return false
}

/** 外观落位：根元素 dataset 即 CSS 的开关（`data-embed-header` / `data-embed-sidebar`）。 */
export function embedChromeAttrs(opts: Pick<EmbedOptions, "enabled" | "header" | "sidebar">): { header: string | null; sidebar: string | null } {
  if (!opts.enabled) return { header: null, sidebar: null }
  return { header: opts.header ? null : "none", sidebar: opts.sidebar ? null : "none" }
}
