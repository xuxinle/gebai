import { GebaiClient, appPath } from "@gebai/sdk"
import type { SessionInfo, TodoItem } from "@gebai/sdk"
import type { ModelErrorNotice } from "./model-error"

/* ---------- 客户端与 DOM 引用 ---------- */

export const client = new GebaiClient({ baseUrl: "" })

/** 桌面 WebView（launcher）形态标记：launcher 初始化脚本注入 window.__GEBAI_DESKTOP__（浏览器形态无此标记）。 */
export const isDesktopApp = !!(window as { __GEBAI_DESKTOP__?: boolean }).__GEBAI_DESKTOP__

/**
 * 主指针是否为粗指针（触屏/触控笔设备）。触屏没有 hover 语义，一切依赖悬浮才能展开或
 * 才能显形的交互都得另给点击路径（见 theme.ts 主题面板、wheel-core.ts 轮盘）——
 * 触摸也会产生 pointerenter，但手指抬起紧跟 pointerleave，会让「刚展开就定时收起」。
 */
export function isCoarsePointer(): boolean {
  try {
    return typeof window.matchMedia === "function" && window.matchMedia("(pointer: coarse)").matches === true
  } catch {
    return false
  }
}

export const msgEl = document.getElementById("messages")!
/** 会话消息视图宿主（`#messages`）：本身不滚动，子容器 `.messages` 才是滚动区（见 msg-panes）。 */
export const msgHost = msgEl
export const sessionList = document.getElementById("session-list")!
export const composer = document.getElementById("composer") as HTMLFormElement
export const input = document.getElementById("input") as HTMLTextAreaElement
export const connEl = document.getElementById("conn")!
export const approvalsEl = document.getElementById("approvals")!
export const queueEl = document.getElementById("queue")!
export const newSessionBtn = document.getElementById("new-session") as HTMLButtonElement
export const sidebarToggle = document.getElementById("sidebar-toggle")!
export const aside = document.getElementById("sessions")!
/** 会话抽屉遮罩（窄屏抽屉展开时的点击收起区，样式见 base.css） */
export const sidebarBackdropEl = document.getElementById("sidebar-backdrop")!
export const attachBtn = document.getElementById("attach-btn") as HTMLButtonElement
export const fileInput = document.getElementById("file-input") as HTMLInputElement
export const attachmentsEl = document.getElementById("attachments")!
export const sendBtn = document.getElementById("send") as HTMLButtonElement
export const themeBtn = document.getElementById("theme-btn")!
export const themePop = document.getElementById("theme-pop")!
export const jumpBottom = document.getElementById("jump-bottom")!
export const msgNav = document.getElementById("msg-nav")!
export const exportBtn = document.getElementById("export-btn")!
export const settingsBtn = document.getElementById("settings-btn")!
export const logoutBtn = document.getElementById("logout-btn")!
export const loginOverlay = document.getElementById("login-overlay")!
export const loginForm = document.getElementById("login-form") as HTMLFormElement
export const loginUser = document.getElementById("login-user") as HTMLInputElement
export const loginPass = document.getElementById("login-pass") as HTMLInputElement
export const loginPass2 = document.getElementById("login-pass2") as HTMLInputElement
export const loginToggle = document.getElementById("login-toggle") as HTMLButtonElement
export const loginSubmit = document.querySelector<HTMLButtonElement>("#login-form .login-submit")!
export const loginErr = document.getElementById("login-err")!
export const settingsOverlay = document.getElementById("settings-overlay")!
export const settingsTabs = document.getElementById("settings-tabs")!
export const settingsBody = document.getElementById("settings-body")!
export const settingsFoot = document.getElementById("settings-foot")!
export const turnTimerEl = document.getElementById("turn-timer")!
export const tokenRateEl = document.getElementById("token-rate")!

/* ---------- 可变状态（跨模块共享） ---------- */

export let currentSession: SessionInfo | null = null
/** 草稿态（空白页、会话未创建）：点击「新会话」进入，首条消息发送时才真正创建会话；
 *  该标志阻止迟到的服务端快照把草稿页覆盖回服务端记忆的当前会话。 */
let draftView = false
/** 是否处于草稿态（当前无会话的空白页）。 */
export function isDraftView(): boolean {
  return draftView
}
/** 记住当前浏览的会话：刷新页面后恢复。 */
const SESSION_KEY = "gebai.ui.session"
export function setCurrentSession(s: SessionInfo | null): void {
  currentSession = s
  draftView = s === null
  syncConnThinking() // 信号灯随视图切换：当前会话运行中才闪烁（后台会话不打扰）
  // 会话视图切换联动（gebai:session-view）：标题栏随件（单轮计时等，main.ts 监听）跟随当前会话
  document.dispatchEvent(new CustomEvent("gebai:session-view"))
  if (s) {
    try {
      localStorage.setItem(SESSION_KEY, s.id)
    } catch {
      /* 存储不可用（隐私模式/配额满）时静默忽略，不中断会话切换 */
    }
  } else {
    // 草稿态（进入空白页/登出）清除记忆的会话：刷新后保持空白草稿页，而非跳回进入草稿前的旧会话
    try {
      localStorage.removeItem(SESSION_KEY)
    } catch {
      /* 同上：存储不可用静默忽略 */
    }
  }
}
/** 上次浏览的会话 id（刷新恢复用；会话可能已删除，调用方需回退）。 */
export function lastSessionId(): string | null {
  return localStorage.getItem(SESSION_KEY)
}
/** 当前会话 getter（跨模块读取；避免直接引用可变 let）。 */
export function getCurrentSession(): SessionInfo | null {
  return currentSession
}

export let pendingFiles: Array<{ name: string; mime: string; size: number; blob: Blob }> = []
export function setPendingFiles(files: Array<{ name: string; mime: string; size: number; blob: Blob }>): void {
  pendingFiles = files
}

/* ---------- 会话草稿与附件（多会话并行：切换会话保存/恢复，防 A 的草稿/附件串到 B） ---------- */

/** 各会话输入框草稿（切换时保存/恢复）。 */
const drafts = new Map<string, string>()
export function saveDraft(sessionId: string): void {
  drafts.set(sessionId, input.value)
}
export function getDraft(sessionId: string): string | undefined {
  return drafts.get(sessionId)
}
export function clearDraft(sessionId: string): void {
  drafts.delete(sessionId)
}

/** 各会话待发送附件（切换时保存/恢复）；pendingFiles 保持「当前会话附件」语义。 */
export const pendingFilesBySession = new Map<string, Array<{ name: string; mime: string; size: number; blob: Blob }>>()

/** 会话删除时释放会话级状态（草稿与附件 Blob）：不释放则附件 Blob 被 Map 永久持住（大图/视频）。 */
export function forgetSessionState(sessionId: string): void {
  drafts.delete(sessionId)
  pendingFilesBySession.delete(sessionId)
}

export let emptyState: HTMLElement | null = null
export function setEmptyState(e: HTMLElement | null): void {
  emptyState = e
}
/** 空状态元素 getter。 */
export function getEmptyState(): HTMLElement | null {
  return emptyState
}

/** 子会话运行的在途状态（subsession_run）：过程渲染进观察面板（subsessions.ts），消息流只留一行入口。 */
export interface SubSessionState {
  runId: string
  /** 预加载进子会话的子Agent 列表。 */
  agents: string[]
  input: string
  /** 子会话标识：入口行与面板标题「🌿 子会话 · name(model)」用。 */
  subsession?: { name: string; model?: string }
  /** 观察面板内的过程区（推理/工具卡/回复追加到这里；常驻 DOM，切换选中不销毁）。 */
  body: HTMLElement
  /** 当前流式文本累积（本轮）。 */
  acc: string
  /** 当前文本气泡（容器内惰性创建）。 */
  el: HTMLElement | null
  messageId: string
  reasoningAcc: string
  reasoningEl: HTMLElement | null
  /** 低性能模式流式渲染节流定时器。 */
  renderTimer?: ReturnType<typeof setTimeout>
}

/** 会话运行状态：切走会话后 SSE 流继续累积，切回时恢复渲染 */
export interface RunState {
  sessionId: string
  acc: string
  el: HTMLElement | null
  reasoningAcc: string
  reasoningEl: HTMLElement | null
  /** 本轮 assistant 消息的真实 id（delta 事件携带；用于反馈/操作绑定）。 */
  messageId: string
  /** 流活跃时间（毫秒）：流式 chunk 与交互等待事件（选择/填值/画图/捕获）到达时刷新，
   *  空闲超时兜底按此判定——等待用户回应的挂起不算无数据，防误杀。 */
  lastActivity: number
  /** 历史重载中（日志缺口后的重同步）：重载会清空消息容器，此间正文只累积不渲染，
   *  重载完成后由 rehydrateRunView 重建在途气泡。 */
  reloading?: boolean
  /** 空闲超时兜底已触发（150s 无数据主动中止）：收尾时据此给出显式提示而非静默结束。 */
  idleTimedOut?: boolean
  /** 本次“流”只是排队受理（本轮未发起任务）：收尾时不收敛运行态/不抹容器，也在会话列表里
   *  不当作任务结束（那一轮仍在跑）。 */
  queuedOnly?: boolean
  /** 流中断控制器：空闲超时兜底中断挂起的 SSE（防止运行态/信号灯残留）。 */
  abort: AbortController
  /** 低性能模式流式渲染节流定时器（跨 chunk 合并渲染，未排期时为 undefined）。 */
  renderTimer?: ReturnType<typeof setTimeout>
  /** 当前文本段来源（主循环/子会话运行）：来源切换时封段换行，避免新会话输出一直追加成同一条。 */
  lastTextKind?: "main" | "sub"
  /** 当前文本段所属消息 id（新会话新一轮回复时封段）。 */
  lastTextMsgId?: string
  /** 新会话 run 折叠容器：runId → 状态（subsession_run 执行过程，结束后折叠保留在 DOM）。 */
  subSessions?: Map<string, SubSessionState>
  /** 模型服务异常记录（event.model.error）：消息流内常驻，不随恢复输出/任务结束消失。 */
  modelError?: ModelErrorNotice
  /** 单轮计时开始时刻（consumeTaskStream 入口记录）。 */
  startedAt: number
  /** 单轮计时 interval（驱动标题栏计时刷新，任务收尾随 finally 清理）。 */
  timerInterval?: ReturnType<typeof setInterval>
}

/** 正在流式运行中的会话（多会话后台运行）。 */
export const runs = new Map<string, RunState>()

/** 工具调用配对：会话隔离 key（toolCallId 由 LLM 生成，不保证跨会话唯一）→ 已渲染的调用卡片
 * （tool.result 到达后在同一卡片追加结果；name/argsText 供切回时重建卡片 DOM 引用；runId 区分子Agent 容器内调用；
 * ask 选项询问/计划审批分支等待期不渲染消息流卡片——askArgs/planArgs 携带参数，结果到达时落记录卡/计划卡，
 * wrapper/body 为空；等待期交互与计划全文由审批容器选择卡片承载，避免上下两张同款卡片重复）。 */
export const pendingTools = new Map<
  string,
  {
    wrapper?: HTMLElement
    body?: HTMLElement
    session: string
    kind: "tool" | "todo" | "ask_choice" | "ask_plan"
    name?: string
    argsText?: string
    runId?: string
    askArgs?: { prompt: string; options: Array<string | Record<string, unknown>>; multi: boolean }
    planArgs?: { title?: unknown; steps?: unknown; content?: unknown }
  }
>()

/** 工具调用配对 key：`{sessionId}:{runId}:{toolCallId}`，跨会话不串台；runId 区分主循环与子Agent 容器内调用。 */
export function pendingToolsKey(sessionId: string, toolCallId: string, runId?: string): string {
  return `${sessionId}:${runId ?? ""}:${toolCallId}`
}

/** 任务结束清理：移除该会话全部工具调用配对（结果已落盘历史，残留配对只占内存）。 */
export function clearPendingTools(sessionId: string): void {
  for (const [key, entry] of pendingTools) {
    if (entry.session === sessionId) pendingTools.delete(key)
  }
}

/** 会话待办状态（event.todo.update 维护，渲染待办卡片用）。 */
export const todoState = new Map<string, TodoItem[]>()
/** attach 恢复进行中的会话集合（防重入，attach.ts 用）。 */
export const attaching = new Set<string>()

/** 已自动命名过的会话（避免重复改名）。 */
export const autoNamed = new Set<string>()

/** 已注册的子Agent 名（工具名解析用：`{agent}_{tool}` → agent + 短名）。 */
let subAgentNames: string[] = []
export function setSubAgentNames(names: string[]): void {
  subAgentNames = [...names].sort((a, b) => b.length - a.length) // 最长前缀优先
}
export function getSubAgentNames(): string[] {
  return subAgentNames
}

/* ---------- 基础工具函数 ---------- */

/** 断开/异常文案（置圆环悬浮首行展示；#conn 铺满圆环仅作状态载体，不挂 data-tip——
 *  否则断开态其 tip 会遮蔽整个圆环区域的上下文数值悬浮）。 */
let connMsg: string | null = null

export function setConn(text: string, ok = true) {
  // 信号灯居于上下文圆环圆心：正常仅圆点（空闲隐藏/思考闪烁，CSS 渲染）；
  // 断开/异常：红点常亮，原因并入圆环悬浮（整个圆环区域均为悬浮区）
  connEl.textContent = ""
  connEl.classList.toggle("bad", !ok)
  connMsg = ok ? null : text
  renderHeaderCtx()
}

/** 思考信号：仅当前会话运行（流式生成）中信号灯闪烁——后台会话运行的信号不打扰当前视图，
 *  切换会话经 setCurrentSession 联动刷新；运行结束恢复常亮。 */
export function syncConnThinking() {
  const thinking = currentSession !== null && runs.has(currentSession.id)
  connEl.classList.toggle("thinking", thinking)
  // 全屏特效据此降频（theme-fx 读该属性）：运行中流式渲染与特效争抢同一帧预算
  const root = typeof document !== "undefined" ? document.documentElement : null
  if (root?.dataset) {
    if (thinking) root.dataset.fxBusy = "on"
    else delete root.dataset.fxBusy
  }
  syncCtxSignal()
}

/** 文件预览取数（会话相对 tmp/ 路径与项目绝对路径统一入口，DESIGN「文件链接弹窗查看」）：
 *  相对路径以会话 tmp/ 为根；绝对路径按用户隔离边界解析（沙箱用户限本用户数据目录内）。download=true 附件形式返回。 */
export function filesPreview(sessionId: string, path: string, download = false): string {
  return appPath(`/api/v1/sessions/${sessionId}/files/preview?path=${encodeURIComponent(path)}${download ? "&download=1" : ""}`)
}

/**
 * 媒体元素的缓存刷新：`<img>`/`<video>`/`<audio>` 的缓存键是 **URL**，命中同一 URL 时浏览器不回源，
 * 也不理会响应头的 `Cache-Control`（实测：响应带 `no-store` 仍复用旧位图，重设同一个 src 也不发请求）。
 * 于是「同名文件被改写/重渲后界面还是旧图」与 HTTP 缓存策略无关，**只有换 URL 这一条路**。
 *
 * 做法：`src` 同步设上（元素进 DOM 即可用，不延迟首帧），并在挂载后核一次内容标识：
 * - 标识未变（`ETag` 相同）→ 浏览器缓存的就是最新内容，**什么都不做**（不重取、不闪）；
 * - 标识变了 → 给元素换一个带一次性标记的 URL 重取。
 *
 * 标识用 ETag 而不是状态码：`fetch(…, {cache:"no-cache"})` 在 304 时会按规范**返回 200**（把缓存
 * 副本包成新响应），状态码分不出「变了」与「没变」。用 `no-store` 拿服务端当下的 ETag 做比较才准；
 * 取到响应头后立即取消 body，大文件不会被完整下载两遍。
 */
const mediaEtag = new Map<string, string>()
/** 媒体 ETag 缓存上限（LRU）：键是 URL，会话越长/媒体越多越大——无上限时只增不减。 */
export const MEDIA_ETAG_MAX = 400
function rememberMediaEtag(url: string, tag: string): void {
  mediaEtag.delete(url) // 命中重插：把它挪到最新位（LRU）
  mediaEtag.set(url, tag)
  while (mediaEtag.size > MEDIA_ETAG_MAX) {
    const oldest = mediaEtag.keys().next().value
    if (oldest === undefined) break
    mediaEtag.delete(oldest)
  }
}
export function refreshMedia(el: HTMLImageElement | HTMLVideoElement | HTMLAudioElement, url: string): void {
  el.src = url
  const known = mediaEtag.get(url)
  if (known === undefined) {
    // 首次见到：首加载本来就会回源，顺手记下当下的内容标识，供后续比较
    void fetchEtag(url).then((tag) => {
      if (tag) rememberMediaEtag(url, tag)
    })
    return
  }
  void fetchEtag(url).then((tag) => {
    if (!tag || tag === known) return
    rememberMediaEtag(url, tag)
    // 内容真的变了：只能换 URL（媒体缓存不认响应头）
    el.src = `${url}${url.includes("?") ? "&" : "?"}_t=${Date.now()}`
  })
}

/** 取一个 URL 当下的内容标识（`ETag`）：不等 body，取到响应头即取消。失败返 null。 */
async function fetchEtag(url: string): Promise<string | null> {
  try {
    const r = await fetch(url, { cache: "no-store" })
    const tag = r.headers.get("etag")
    // no-store 会真的把 body 下来，这里不需要：立即取消，避免大图/视频占带宽
    if (r.body) void r.body.cancel().catch(() => {})
    return tag
  } catch {
    return null
  }
}

export const ROLE_NAME: Record<string, string> = { user: "我", assistant: "歌白", tool: "工具" }

export function formatTime(ts: number): string {
  if (!ts) return ""
  const d = new Date(ts)
  const now = new Date()
  const pad = (n: number) => String(n).padStart(2, "0")
  const hm = `${pad(d.getHours())}:${pad(d.getMinutes())}`
  const sameDay = d.toDateString() === now.toDateString()
  if (sameDay) return hm
  const yesterday = new Date(now.getTime() - 86400000)
  if (d.toDateString() === yesterday.toDateString()) return `昨天 ${hm}`
  if (d.getFullYear() === now.getFullYear()) return `${d.getMonth() + 1}月${d.getDate()}日`
  return `${d.getFullYear()}/${d.getMonth() + 1}/${d.getDate()}`
}

export function el<K extends keyof HTMLElementTagNameMap>(tag: K, cls?: string, text?: string): HTMLElementTagNameMap[K] {
  const node = document.createElement(tag)
  if (cls) node.className = cls
  if (text !== undefined) node.textContent = text
  return node
}

/** 聚焦输入框并把光标置于末尾（各交互时机自动调用）。 */
export function focusInput() {
  input.focus()
  input.setSelectionRange(input.value.length, input.value.length)
}

const headerTitleEl = document.getElementById("header-title")
/** 上下文占比容器：信号灯闪烁分级（data-dur → --conn-blink）的变量挂载点（SVG 圆点继承）。 */
export const headerCtxEl = document.getElementById("header-ctx")

/** 浏览器 tab 标题：服务端注入的全局定制（GEBAI_TITLE → window.__GEBAI_TITLE__），缺省「歌白」；
 *  不拼接会话名；标题栏居中会话标题跟随当前会话。 */
const BRAND_TITLE = ((window as { __GEBAI_TITLE__?: string }).__GEBAI_TITLE__ || "歌白").trim() || "歌白"

/** 空白页标语：服务端注入的全局定制（GEBAI_SLOGAN → window.__GEBAI_SLOGAN__），缺省「歌未竟 东方白」；
 *  空白值视为未定制（与 config 侧 trim-空-undefined 同口径）。 */
export const BRAND_SLOGAN = ((window as { __GEBAI_SLOGAN__?: string }).__GEBAI_SLOGAN__ || "歌未竟 东方白").trim() || "歌未竟 东方白"

/** 隐藏空白页标语（服务端 `GEBAI_HIDE_SLOGAN` 注入 `window.__GEBAI_HIDE_SLOGAN__=true`）：
 *  开启时空状态不渲染标语元素；与 `BRAND_SLOGAN` 文本定制相互独立。 */
export const HIDE_SLOGAN = (window as { __GEBAI_HIDE_SLOGAN__?: boolean }).__GEBAI_HIDE_SLOGAN__ === true

/** 隐藏空白页快捷方式（服务端 `GEBAI_HIDE_SHORTCUTS` 注入 `window.__GEBAI_HIDE_SHORTCUTS__=true`）：
 *  开启时空状态不渲染快捷按钮区（内置快捷、用户快捷与「＋ 添加」均不显示）。 */
export const HIDE_SHORTCUTS = (window as { __GEBAI_HIDE_SHORTCUTS__?: boolean }).__GEBAI_HIDE_SHORTCUTS__ === true

export function updateTitle() {
  document.title = BRAND_TITLE
  if (headerTitleEl) headerTitleEl.textContent = currentSession ? currentSession.name : ""
  renderGroupIdentity()
  renderHeaderCtx()
}

/**
 * 多人会话身份条（标题栏下方）：当前会话是群时显示「我以什么身份发言」+ 邀请码。
 *
 * 为何要一直看得见：群里的发言按「角色·名称」署名，一不留神就会以为自己在用账号名说话；
 * 邀请码放在这里则是为了“随手拉人”——拉人最高频的时刻就是聊到一半想把第三个人叫进来。
 */
function renderGroupIdentity(): void {
  const host = document.getElementById("group-identity")
  if (!host) return
  const g = currentSession?.group
  if (!g) {
    host.hidden = true
    host.textContent = ""
    return
  }
  host.hidden = false
  host.textContent = ""
  const who = g.memberName ? `${g.role || "成员"}·${g.memberName}` : "（未设群内身份）"
  host.append(el("span", "gi-who", `多人会话「${g.name}」· 我是 ${who}`))
  host.append(el("span", "gi-code", `邀请码 ${groupJoinCodeHint()}`))
  const copy = el("button", "", "复制邀请码") as HTMLButtonElement
  copy.type = "button"
  copy.addEventListener("click", async () => {
    const code = groupJoinCodeHint()
    if (!code) return
    try {
      await navigator.clipboard.writeText(code)
    } catch {
      /* 非安全上下文：静默（用户可手抄屏幕上的码） */
    }
  })
  host.append(copy)
}

/** 邀请码缓存（会话列表不携带邀请码：那是群存储的事实；由群列表拉取后回填）。 */
const groupCodes = new Map<string, string>()

/**
 * 当前会话的发言前缀（`【角色·名称】`）：多人会话里服务端会把每个用户消息标上说话人，
 * 本地乐观上屏必须用同一文本——否则同一条消息发送时一种正文、刷新后又变成另一种。
 * 非群会话/未设身份返回空串。
 */
export function speakerPrefix(): string {
  const g = currentSession?.group
  if (!g || !g.memberName) return ""
  return g.role ? `【${g.role}·${g.memberName}】` : `【${g.memberName}】`
}

/** 记一个群的邀请码（groups.ts 拉取列表后调用）。 */
export function noteGroupJoinCode(groupId: string, code: string): void {
  groupCodes.set(groupId, code)
}

function groupJoinCodeHint(): string {
  const g = currentSession?.group
  if (!g) return ""
  return groupCodes.get(g.id) ?? "（在「多人会话」面板查看）"
}

/** 复制文本到剪贴板（非安全上下文 http/file 回退 execCommand）；返回是否成功（会话右键菜单「复制会话 ID」等用）。 */
export async function copyTextToClipboard(text: string): Promise<boolean> {
  try {
    await navigator.clipboard.writeText(text)
    return true
  } catch {
    const ta = document.createElement("textarea")
    ta.value = text
    ta.style.position = "fixed"
    ta.style.opacity = "0"
    document.body.appendChild(ta)
    ta.select()
    let ok = false
    try {
      ok = document.execCommand("copy")
    } catch {
      ok = false
    }
    ta.remove()
    return ok
  }
}

/** 模型上下文窗口（token）：来自服务端快照/session.list（0=未知/未配置）。 */
let maxCtxTokens = 0
/** 会话级窗口覆盖（当前会话选中的模型配置声明的窗口，0=不覆盖）：不同配置的窗口可能差数倍，
 *  占比分母必须按实际生效的那一份算。与服务端默认值分开存——快照随时会重设默认值，
 *  写进同一个变量会让刚切好的分母被下一拍快照冲掉。 */
let sessionCtxWindow = 0
export function setMaxCtxTokens(v: number): void {
  maxCtxTokens = v
  renderHeaderCtx()
}
/** 设置/清除（0）当前会话的窗口覆盖（模型配置切换时由 model-picker 维护）。 */
export function setSessionCtxWindow(v: number): void {
  sessionCtxWindow = v
  renderHeaderCtx()
}

/**
 * 标题栏上下文占比显示：当前会话 ctxTokens / 模型窗口（SVG 圆环弧线），圆心为连接信号灯（#conn），
 * 具体数值 hover 经 data-tip 展示（整个圆环区域均为悬浮区，圆心信号灯不遮蔽；断开/异常时首行为
 * 断开原因）；切换会话时随 updateTitle 联动；运行中由 event.session.ctx 实时更新。
 * 弧线比例分级着色：<50% 主题色、50-80% 警告色、≥80% 危险色；pathLength=100 下 dashoffset 直接用 100-占比。
 */
export function renderHeaderCtx(): void {
  // ctx-fill 调用时解析（非模块级常量）：bun test 全仓单进程共享模块缓存，先加载本模块的
  // 测试文件以各自 mock 的 document 固化过模块级引用；真实 DOM 每轮更新查一次开销可忽略
  const ctxFillEl = document.querySelector<SVGCircleElement>("#header-ctx .ctx-fill")
  if (!headerCtxEl || !ctxFillEl) return
  const used = currentSession?.ctxTokens ?? 0
  const window = sessionCtxWindow || maxCtxTokens
  const hasCtx = used > 0 && window > 0
  const pct = hasCtx ? Math.min(100, Math.round((used / window) * 100)) : 0
  headerCtxEl.classList.toggle("no-ring", !hasCtx)
  ctxFillEl.style.strokeDashoffset = String(100 - pct)
  headerCtxEl.classList.toggle("warn", hasCtx && pct >= 50 && pct < 80)
  headerCtxEl.classList.toggle("danger", hasCtx && pct >= 80)
  if (connMsg || hasCtx) {
    // 缓存命中行（接口返回缓存字段才有值，0 也是有效测量）：cached 为同一次调用的提示词缓存命中，
    // used = 真值基线 + 基线后未发送增量估算，占比为近似口径
    const cached = currentSession?.ctxCachedTokens
    const lines: string[] = []
    if (connMsg) lines.push(connMsg) // 断开/异常原因置首（最紧要）
    if (hasCtx) {
      lines.push(`上下文 ${used.toLocaleString()} / ${window.toLocaleString()} tokens（${pct}%）`)
      if (cached !== undefined) lines.push(`缓存命中 ${cached.toLocaleString()} tokens（${Math.min(100, Math.round((cached / used) * 100))}%）`)
    }
    headerCtxEl.dataset.tip = lines.join("\n")
  } else delete headerCtxEl.dataset.tip
  syncCtxSignal()
}

/** 圆环容器可见性：有上下文数据出环；无数据时仅当圆心信号灯需要展示（思考闪烁/断开红点）才保留容器。 */
function syncCtxSignal(): void {
  if (!headerCtxEl) return
  const hasRing = !headerCtxEl.classList.contains("no-ring")
  const signal = connEl.classList.contains("thinking") || connEl.classList.contains("bad")
  headerCtxEl.hidden = !hasRing && !signal
}
