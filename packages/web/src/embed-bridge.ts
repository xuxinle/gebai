/**
 * 嵌入（iframe）桥：把宿主窗口的命令翻译成歌白的既有操作，把歌白的事件推给宿主。
 *
 * 设计取向与文件工作台的分屏桥一致——**只桥必要的事**，且一律走应用既有链路（发送走与输入框
 * 回车同一条提交串行化、停止走 `cancelTask`、作答走审批/选择/填值各自的决策接口，并用同一套
 * 撕卡逻辑收敛界面），不另开一套旁路语义。
 *
 * 安全边界见 `embed-core.ts` 的 `isOriginAllowed`：只认父窗口 `window.parent`，且来源在允许表内
 * （缺省只认同源父页面）。回发 origin 取自实际收到消息的 `e.origin`，从不用 `*`——嵌在宿主页面里
 * 时 `*` 等于把会话内容广播给任何监听方。
 *
 * 子代理转发：宿主可注册一个歌白子代理（服务端落成真正的子代理定义），模型调用其工具时服务端经
 * `event.host.call` 下发到这里，本模块转成 `gebai:host-call` 给宿主，宿主执行完回传结果，再经 SDK 的
 * `submitHostResult` 回给引擎——agent 由此能操作宿主窗口本身（改宿主界面、读宿主状态）。
 */
import { client, getCurrentSession, input, isDraftView, runs, setCurrentSession } from "./state"
import { loadLocalEnv, mergeEnv, saveLocalEnv } from "./env-local"
import { autosize, syncSendButton } from "./composer"
import { toast } from "./ui"
import { isTheme, setTheme } from "./theme-core"
import { applyCompactMode, getCompactModeSetting, setCompactFallback, setCompactModeSetting } from "./compact-mode"
import { enterSessionView, loadMessages, refreshSessions, setSidebarVisible } from "./sessions"
import { createSessionWithDraftModel } from "./model-picker"
import { settleApproval } from "./approvals"
import { settleInteractionCard } from "./messages"
import {
  EMBED_COMMANDS,
  EMBED_MSG,
  embedChromeAttrs,
  isOriginAllowed,
  parseCommandMessage,
  parseEmbedOptions,
  parseHostResultMessage,
  shouldForwardEvent,
  type EmbedOptions,
} from "./embed-core"

/** 命令执行结果：`ok=false` 时 error 原样回给宿主（宿主界面据此提示，不吞错）。 */
type CmdResult = { ok: true; result?: unknown } | { ok: false; error: string }

/** 桥需要的应用侧能力（由 main.ts 注入，避免本模块反向依赖启动流程）。 */
export interface EmbedBridgeDeps {
  /** 发送一条提示词（与输入框发送同一条链路）。 */
  send(text: string): Promise<{ ok: boolean; sessionId?: string; error?: string }>
  /** 停止当前会话任务。 */
  stop(): Promise<void>
  /** 提交审批决策。 */
  decideApproval(sessionId: string, toolCallId: string, approve: boolean): Promise<void>
  /** 提交选择决策。 */
  decideChoice(sessionId: string, choiceId: string, selection: string | string[] | null): Promise<void>
  /** 提交环境变量填值。 */
  decideEnv(sessionId: string, envId: string, value: string | null): Promise<void>
  /** 注册宿主子代理（服务端建真子代理定义）。 */
  registerHostAgent(spec: Record<string, unknown>): Promise<unknown>
  unregisterHostAgent(name: string): Promise<void>
}

/** 宿主工具调用在本地待回传表的留存时长（毫秒）：服务端有等待超时，这里只防本地表无界堆积。 */
const HOST_CALL_TTL_MS = 60_000

let deps: EmbedBridgeDeps | null = null
let options: EmbedOptions | null = null
/** 桥是否已挂上消息监听（幂等）。 */
let bound = false
/** 宿主窗口（iframe 的父窗口；非嵌入态为 null）。 */
let hostWindow: Window | null = null
/** 回发 origin（取自实际收到命令的 `e.origin`；握手前可能为空——此时等宿主第一条消息）。 */
let hostOrigin = ""
/** 待回传的宿主工具调用：callId → 清理定时器。 */
const pendingHostCalls = new Map<string, ReturnType<typeof setTimeout>>()

/** 草稿态收到的宿主子代理注册（子代理名 → 宿主载荷）：建出会话后补注册（见下 `flushDeferredHostAgents`）。 */
const pendingHostAgents = new Map<string, Record<string, unknown>>()
/** 补注册并发守卫：session-view 与发送路径几乎同时触发，不加守卫会把同一条载荷注册两次。 */
let flushingHostAgents = false

/** 当前生效的嵌入选项（未嵌入时为 null）。 */
export function embedOptions(): EmbedOptions | null {
  return options
}

/** 把外观选项落到根元素（幂等；运行时切换外观也走这里）。
 *
 * 侧栏除了写根元素属性（`data-embed-sidebar` 只管 `--sidebar-w`）外，还必须调
 * `setSidebarVisible` 落到真实机制上：窄屏（≤860px）侧栏是 `position:fixed` 的滑出抽屉，
 * 开关靠 `.open` 类而非网格列宽。嵌入面板通常只有几百像素宽（必然窄屏），
 * 只写属性等于什么都没做——宿主侧表现为「点了没用」。
 */
export function applyEmbedChrome(opts: EmbedOptions): void {
  const attrs = embedChromeAttrs(opts)
  const root = document.documentElement
  if (attrs.header) root.dataset.embedHeader = attrs.header
  else delete root.dataset.embedHeader
  if (attrs.sidebar) root.dataset.embedSidebar = attrs.sidebar
  else delete root.dataset.embedSidebar
  if (opts.enabled) setSidebarVisible(opts.sidebar)
  // 简略模式默认值（优先级最低）：只设默认，用户显式选择与全局默认都压过它；
  // 设完必须重应用一次——否则根元素标记还停在早先的值（表现：gb_compact=full 也进简略模式）
  setCompactFallback(opts.enabled && opts.compact ? "on" : null)
  applyCompactMode()
}

/** 当前会话与运行态（宿主展示用；字段保持稳定，宿主不必跟随内部结构变化）。 */
function stateSnapshot() {
  const cur = getCurrentSession()
  return {
    sessionId: cur?.id ?? null,
    name: cur?.name ?? "",
    draft: isDraftView(),
    running: cur ? runs.has(cur.id) : false,
  }
}

/** 向宿主发消息（统一出口：窗口与 origin 都取自握手结果，避免各处各自猜）。 */
function post(message: Record<string, unknown>): void {
  if (!hostWindow || !hostOrigin) return
  try {
    hostWindow.postMessage(message, hostOrigin)
  } catch {
    /* 宿主窗口已销毁（iframe 被移除）：静默忽略——桥是旁路，不影响歌白自身运行 */
  }
}

function reply(id: string, payload: { ok: boolean; result?: unknown; error?: string }): void {
  post({ type: EMBED_MSG.reply, id, ...payload })
}

/** 运行态变化广播（会话切换/任务开始结束时调；幂等，宿主按需渲染）。 */
export function postEmbedState(): void {
  if (!hostWindow) return
  post({ type: EMBED_MSG.state, state: stateSnapshot() })
}

/**
 * 补注册草稿态登记过的宿主子代理（当前会话就位时调，幂等）：
 * 宿主常在 iframe 一加载就注册能力，而那一刻往往还没有会话（新会话懒创建）——不补注册的话，
 * 用户发出的第一条消息里模型根本看不到那组工具，第一次对话就无法操作宿主界面。
 * 注册失败不抛：能力缺失属于宿主侧问题，控制台留一条警告、不影响对话（下一轮再注册即可）。
 */
export async function flushDeferredHostAgents(): Promise<void> {
  if (!deps || flushingHostAgents || !getCurrentSession() || pendingHostAgents.size === 0) return
  flushingHostAgents = true
  try {
    for (const [name, spec] of [...pendingHostAgents]) {
      try {
        const res = await deps.registerHostAgent(spec)
        pendingHostAgents.delete(name)
        post({ type: EMBED_MSG.hostAgent, name, ok: true, result: res })
      } catch (err) {
        pendingHostAgents.delete(name)
        console.warn(`[gebai] 延迟注册宿主子代理 ${name} 失败：`, err)
        post({ type: EMBED_MSG.hostAgent, name, ok: false, error: (err as Error).message || String(err) })
      }
    }
  } finally {
    flushingHostAgents = false
  }
}

function asString(v: unknown): string {
  return typeof v === "string" ? v : ""
}

/** 会话 id 解析：命令可省略（默认当前会话）。 */
function resolveSessionId(args: Record<string, unknown>): string | null {
  const explicit = asString(args.sessionId).trim()
  return explicit || getCurrentSession()?.id || null
}

async function openSession(sessionId: string): Promise<void> {
  const list = await client.listSessions()
  const info = list.find((s) => s.id === sessionId)
  if (!info) throw new Error(`会话不存在: ${sessionId}`)
  // 必须先改「当前会话」再加载：`enterSessionView` 只把容器摆到台前（读数 getCurrentSession），
  // 不改当前会话——漏了这行，后续 `prompt`/`stop`/宿主工具注册都仍绑定旧会话
  // （表现：宿主新建会话后发送，消息落到原会话里，刷新才看得出）。与会话列表点击
  // （sessions.ts 的 selectSession）同一套：setCurrentSession → enterSessionView → loadMessages。
  setCurrentSession(info)
  enterSessionView(info.id)
  await loadMessages(info.id)
  void refreshSessions()
}

const commands: Record<string, (args: Record<string, unknown>) => Promise<CmdResult>> = {
  "state.get": async () => ({ ok: true, result: stateSnapshot() }),

  "session.list": async () => {
    const list = await client.listSessions()
    return { ok: true, result: list.map((s) => ({ id: s.id, name: s.name, updatedAt: s.updatedAt })) }
  },

  "session.open": async (args) => {
    const id = asString(args.sessionId).trim()
    if (!id) return { ok: false, error: "sessionId required" }
    await openSession(id)
    return { ok: true, result: stateSnapshot() }
  },

  "session.new": async (args) => {
    const s = await createSessionWithDraftModel()
    const name = asString(args.name).trim()
    if (name) await client.renameSession(s.id, name).catch(() => {})
    await openSession(s.id)
    return { ok: true, result: stateSnapshot() }
  },

  prompt: async (args) => {
    const text = asString(args.text)
    if (!text.trim()) return { ok: false, error: "text required" }
    // 指定了会话就先切过去：发送链路绑定当前会话（切与发在同一条 await 链上，宿主连发也不会串会话）
    const target = asString(args.sessionId).trim()
    if (target && target !== getCurrentSession()?.id) await openSession(target)
    const sent = await deps!.send(text)
    if (!sent.ok) return { ok: false, error: sent.error || "发送失败" }
    // 草稿首条消息建出会话后立即补注册（不依赖 session-view 事件的时序：发送路径上同步做一次）
    await flushDeferredHostAgents()
    return { ok: true, result: { sessionId: sent.sessionId ?? getCurrentSession()?.id ?? null } }
  },

  stop: async (args) => {
    const target = asString(args.sessionId).trim()
    if (target && target !== getCurrentSession()?.id) {
      await client.cancelTask(target)
      return { ok: true }
    }
    await deps!.stop()
    return { ok: true }
  },

  "composer.set": async (args) => {
    input.value = asString(args.text)
    input.dispatchEvent(new Event("input", { bubbles: true }))
    autosize()
    syncSendButton()
    if (args.focus === true) input.focus()
    return { ok: true }
  },

  "approval.decide": async (args) => {
    const sessionId = resolveSessionId(args)
    const toolCallId = asString(args.toolCallId).trim()
    if (!sessionId || !toolCallId) return { ok: false, error: "sessionId and toolCallId required" }
    if (typeof args.approve !== "boolean") return { ok: false, error: "approve (boolean) required" }
    await deps!.decideApproval(sessionId, toolCallId, args.approve)
    // 决策已送达：页面上那张卡随之失效（宿主点名作回答时，界面不能留一张点了才知道失效的死卡）
    settleApproval(sessionId, toolCallId)
    return { ok: true }
  },

  "choice.decide": async (args) => {
    const sessionId = resolveSessionId(args)
    const choiceId = asString(args.choiceId).trim()
    if (!sessionId || !choiceId) return { ok: false, error: "sessionId and choiceId required" }
    const raw = args.selection
    let selection: string | string[] | null = null
    if (raw !== null && raw !== undefined) {
      if (Array.isArray(raw)) selection = raw.map(String)
      else if (typeof raw === "string") selection = raw
      else return { ok: false, error: "selection must be string, string[] or null" }
    }
    await deps!.decideChoice(sessionId, choiceId, selection)
    settleInteractionCard(sessionId, choiceId)
    return { ok: true }
  },

  "env.decide": async (args) => {
    const sessionId = resolveSessionId(args)
    const envId = asString(args.envId).trim()
    if (!sessionId || !envId) return { ok: false, error: "sessionId and envId required" }
    const value = args.value === null || args.value === undefined ? null : String(args.value)
    await deps!.decideEnv(sessionId, envId, value)
    settleInteractionCard(sessionId, envId)
    return { ok: true }
  },

  /**
   * 宿主向歌白写**用户级环境变量**（如平台访问凭证）。
   *
   * 为何不用 `session.env.set`：会话 env 在服务端纯内存、重启即空，且每个新会话要重推一次
   * （草稿态首条消息建会话后立即发送，很容易先发后注，那一轮任务读不到）。
   * `gebai.ui.env` 是本浏览器本地的用户环境变量：对所有会话生效、刷新仍在、不落服务端盘，
   * 发送时由 `loadLocalEnv()` 随请求临时注入——正好是“用户级持久化”的语义。
   *
   * 跨源也能用：宿主不碰 iframe 的 localStorage，只发命令，由歌白自己写。
   *
   * `vars` 为 { KEY: value | null }，null 表示删除该键。
   */
  "env.set": async (args) => {
    const raw = args.vars
    if (typeof raw !== "object" || raw === null || Array.isArray(raw)) {
      return { ok: false, error: "vars 须为对象：{ KEY: value | null }" }
    }
    const next = mergeEnv(loadLocalEnv(), raw as Record<string, unknown>)
    saveLocalEnv(next.next)
    return { ok: true, result: { keys: Object.keys(next.next), removed: next.removed } }
  },

  chrome: async (args) => {
    if (!options) return { ok: false, error: "未启用嵌入（缺 gb_embed 或 gb_chrome/gb_sidebar 参数）" }
    if (args.header === undefined && args.sidebar === undefined && args.compact === undefined) {
      return { ok: false, error: "header/sidebar/compact 至少给一项" }
    }
    if (args.header !== undefined) options.header = args.header !== false
    if (args.sidebar !== undefined) options.sidebar = args.sidebar !== false
    if (args.compact !== undefined) options.compact = args.compact !== false
    applyEmbedChrome(options)
    // 运行期切换简略模式：宿主显式要求时直接落盘（与用户在面板里选择同等语义）——
    // 否则改完 options 后仍被旧的显式选择压着，看上去“命令生效了但界面没变”
    if (args.compact !== undefined && getCompactModeSetting() !== (options.compact ? "on" : "off")) {
      setCompactModeSetting(options.compact ? "on" : "off")
    }
    const chrome = { header: options.header, sidebar: options.sidebar, compact: options.compact }
    post({ type: EMBED_MSG.chrome, ...chrome })
    return { ok: true, result: chrome }
  },

  theme: async (args) => {
    const id = asString(args.id).trim()
    if (!isTheme(id)) return { ok: false, error: `未知主题: ${id || "(空)"}` }
    // 与用户在面板里点选同一条路径（落盘 + 生效）：宿主切主题后刷新仍保留
    await setTheme(id)
    return { ok: true, result: { theme: id } }
  },

  "agent.register": async (args) => {
    const spec = typeof args.agent === "object" && args.agent !== null ? (args.agent as Record<string, unknown>) : args
    const name = asString((spec as Record<string, unknown>).name).trim()
    if (!name) return { ok: false, error: "agent.name required" }
    // 草稿态（尚无会话）：注册必须绑会话（能力属于某个会话而非全局），此时先记住载荷，
    // 首条消息建出会话后自动补注册——宿主在 iframe 一打开就能注册，不必等用户先发一条消息。
    if (!getCurrentSession()) {
      pendingHostAgents.set(name, spec)
      return { ok: true, result: { name, deferred: true, loaded: false, tools: [], note: "当前无会话（草稿页）：已登记，首条消息建出会话后自动注册" } }
    }
    try {
      const res = await deps!.registerHostAgent(spec)
      pendingHostAgents.delete(name)
      return { ok: true, result: res }
    } catch (err) {
      return { ok: false, error: (err as Error).message || String(err) }
    }
  },

  "agent.unregister": async (args) => {
    const name = asString(args.name).trim()
    if (!name) return { ok: false, error: "name required" }
    pendingHostAgents.delete(name)
    try {
      await deps!.unregisterHostAgent(name)
      return { ok: true }
    } catch (err) {
      return { ok: false, error: (err as Error).message || String(err) }
    }
  },
}

/** 转交一次子代理工具调用给宿主执行（`event.host.call` 到达时调）。 */
export function relayHostCall(ev: { callId: string; agent: string; tool: string; args?: Record<string, unknown> }): void {
  const callId = String(ev.callId ?? "")
  if (!hostWindow || !callId) return
  const timer = setTimeout(() => pendingHostCalls.delete(callId), HOST_CALL_TTL_MS)
  pendingHostCalls.set(callId, timer)
  post({ type: EMBED_MSG.hostCall, id: callId, agent: ev.agent, tool: ev.tool, args: ev.args ?? {} })
}

function takeHostCall(callId: string): void {
  const timer = pendingHostCalls.get(callId)
  if (timer) clearTimeout(timer)
  pendingHostCalls.delete(callId)
}

async function onMessage(e: MessageEvent): Promise<void> {
  if (!bound || !hostWindow || e.source !== hostWindow) return
  if (!options || !isOriginAllowed(e.origin, options, location.origin)) return
  // 握手前收到的第一条合法消息即确定回发 origin（跨源 iframe 下无法在页面内预先读到父页 origin）
  if (!hostOrigin) {
    hostOrigin = e.origin
    sendReady()
  }

  const hostResult = parseHostResultMessage(e.data)
  if (hostResult) {
    takeHostCall(hostResult.id)
    const sessionId = getCurrentSession()?.id
    if (!sessionId) return
    try {
      await client.submitHostResult(sessionId, hostResult.id, {
        ok: hostResult.ok,
        ...(hostResult.output !== undefined ? { output: hostResult.output } : {}),
        ...(hostResult.data !== undefined ? { data: hostResult.data } : {}),
        ...(hostResult.error !== undefined ? { error: hostResult.error } : {}),
      })
    } catch (err) {
      // 「已失效」是**正常的幂等语义**，不是失败：同一 callId 二次回传（面板开关使 iframe 重建、
      // 新旧桥短暂共存）时，服务端正确判 expired。用户的工具调用其实早就成功了，
      // 此时弹错误只会让人以为操作失败——静默忽略即可。
      const msg = (err as Error).message || String(err)
      if (/已失效|expired/i.test(msg)) {
        console.debug(`[gebai] 宿主结果重复回传（已忽略）：${msg}`)
        return
      }
      toast(`宿主工具结果回传失败：${msg}`, "error")
    }
    return
  }

  const msg = parseCommandMessage(e.data)
  if (!msg) return
  const run = commands[msg.cmd]
  if (!run) {
    reply(msg.id, { ok: false, error: `未知命令: ${msg.cmd}（可用: ${EMBED_COMMANDS.join(", ")}）` })
    return
  }
  try {
    const res = await run(msg.args)
    reply(msg.id, res.ok ? { ok: true, result: res.result } : { ok: false, error: res.error })
  } catch (err) {
    reply(msg.id, { ok: false, error: (err as Error).message || String(err) })
  }
}

/** 页面内能拿到的父页面来源：Chromium 的 `ancestorOrigins`，其余浏览器退回 referrer。 */
function detectParentOrigin(): string {
  try {
    const fromAncestors = location.ancestorOrigins?.[0]
    if (fromAncestors) return fromAncestors
  } catch {
    /* 非 Chromium：无该属性 */
  }
  try {
    if (document.referrer) return new URL(document.referrer).origin
  } catch {
    /* referrer 异常（策略剥离/畸形）：当作未知 */
  }
  return ""
}

function sendReady(): void {
  if (!options) return
  post({
    type: EMBED_MSG.ready,
    capabilities: [...EMBED_COMMANDS],
    state: stateSnapshot(),
    chrome: { header: options.header, sidebar: options.sidebar },
  })
}

/**
 * 绑定嵌入桥（`main.ts` 初始化期调用一次）：解析参数、落外观、挂消息监听、发握手。
 *
 * 不在 iframe 里时**完全不介入**（不挂监听、不改外观）——普通整页使用与之前逐字相同；
 * 仅有嵌入参数而无父窗口（宿主直接打开同一个 URL）时只落外观，不挂桥。
 */
export function bindEmbedBridge(bridgeDeps: EmbedBridgeDeps): void {
  deps = bridgeDeps
  options = parseEmbedOptions(location.search)
  const parent = window.parent !== window ? window.parent : null
  if (!parent) {
    applyEmbedChrome(options)
    return
  }
  const parentOrigin = detectParentOrigin()
  // 父页面来源已知且不在允许表内：不挂桥、不握手（不向未授权来源暴露会话状态）。
  // 来源未知（referrer 被剥离/同源 iframe 拿不到）时仍挂桥——每条消息的 e.origin 才是最终判定，
  // 此时回发 origin 也取自该消息（见 onMessage），不会发往未授权方。
  if (parentOrigin && !isOriginAllowed(parentOrigin, options, location.origin)) return
  hostWindow = parent
  if (parentOrigin) hostOrigin = parentOrigin
  applyEmbedChrome(options)
  if (bound) return
  bound = true
  window.addEventListener("message", (e) => void onMessage(e))
  // 会话视图切换（state.ts 的 setCurrentSession 派发）：宿主据此同步自己的会话标题/选中态；
  // 同时补注册草稿态登记过的宿主子代理（首条消息建出会话的那一刻就要让模型看到那组工具）
  document.addEventListener("gebai:session-view", () => {
    postEmbedState()
    void flushDeferredHostAgents()
  })
  sendReady()
}

/** 引擎事件转发（`main.ts` 的 client.onEvent 里调）：只转 `EMBED_EVENT_PREFIXES` 命中的类型。
 *
 * **必须带上 `sessionId`**：宿主要靠它才能对事件里的交互作答（`approval.decide` /
 * `choice.decide` / `env.decide` 的 `sessionId` 都可省略则取当前会话，但多会话并行时
 * 当前会话未必就是事件所属会话）——漏传会让宿主拿到 `undefined`，作答落到错误会话。 */
export function forwardEmbedEvent(type: string, sessionId: string, payload: Record<string, unknown>): void {
  if (!hostWindow || !shouldForwardEvent(type)) return
  post({ type: EMBED_MSG.event, event: { type, sessionId, payload } })
}
