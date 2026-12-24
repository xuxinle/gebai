import type {
  AgentEvent,
  AttachmentInfo,
  AttachmentInput,
  AttachSnapshot,
  ChatChunk,
  ContentBlock,
  EnvVarSource,
  FeedbackFilter,
  FeedbackInfo,
  FeedbackInput,
  FileEntry,
  GroupInfo,
  ModelConfigSummary,
  SessionDetail,
  SessionImportData,
  SessionInfo,
  SubAgentInfo,
  TodoItem,
  ToolInfo,
  UserInfo,
  UserPatch,
  UserTodo,
  WebhookInfo,
  WsSnapshot,
  RuntimeSessionInfo,
  QueuedPrompt,
} from "./types"
import type { IdleWindow, Task, TaskCreateInput, TaskFileEntry, TaskKind, TaskQueueState, TaskQueueView, TaskRunHandle, TaskRunRecord, TaskUpdateInput } from "./task-types"
import type { UserPrefs } from "./prefs-types"
import { appPath, docLocation, resolveWsUrl } from "./app-base"
import { requestHeaders } from "./auth-contract"

/** WS 地址解析（页面基准语义见 app-base）。 */
export { resolveWsUrl }

/**
 * 快照运行态明细的归一一（推送与主动请求两条路径共用）。
 *
 * 一个字段只能在这里出现一次：快照是前端模型的收敛基线，哪里少重建一个字段，消费方就永远拿不到它
 * （历史缺陷：`runtime` 在两条重建路径里都被丢掉 → 会话列表角标收不到服务端的运行态）。
 * 未携带即 `{}`：runtime 的键集与 `running` 同源，没带着就等于“现在没有会话在跑”，不得残留上一份。
 */
function parseRuntime(raw: unknown): Record<string, RuntimeSessionInfo> {
  if (!raw || typeof raw !== "object" || Array.isArray(raw)) return {}
  const out: Record<string, RuntimeSessionInfo> = {}
  for (const [id, v] of Object.entries(raw as Record<string, unknown>)) {
    if (!v || typeof v !== "object") continue
    out[id] = v as RuntimeSessionInfo
  }
  return out
}

/** 快照排队输入归一（会话 id → 条目）：未携带即空（与 runtime 同理，不残留上一份）。 */
function parseQueues(raw: unknown): Record<string, QueuedPrompt[]> {
  if (!raw || typeof raw !== "object" || Array.isArray(raw)) return {}
  const out: Record<string, QueuedPrompt[]> = {}
  for (const [id, v] of Object.entries(raw as Record<string, unknown>)) {
    if (!Array.isArray(v)) continue
    out[id] = v.filter((x): x is QueuedPrompt => !!x && typeof x === "object") as QueuedPrompt[]
  }
  return out
}

export interface GebaiClientOptions {
  baseUrl: string
  token?: string
  /** WS 建连超时（毫秒），默认 8000。 */
  connectTimeoutMs?: number
  /** WS 心跳间隔（毫秒），默认 5000；周期 ping 保活，低于代理常见闲置断连阈值。 */
  heartbeatIntervalMs?: number
  /** 心跳应答（pong）超时（毫秒），默认 10000；超时判定死连（半开 TCP），主动断开触发自动重连。 */
  heartbeatTimeoutMs?: number
  /** 任务受理后的宽限窗口（毫秒），默认 15000：窗口内不据快照判定任务已结束（排除「prompt 已受理、
   *  引擎尚未登记运行态」的起跑竞态）。测试可调小。 */
  acceptSettleMs?: number
  /** REST 请求超时（毫秒），默认 15000：默认的 fetch **没有超时**——弱网/代理挂起时会永远挂着，
   *  调用方永远等不到 resolve 也等不到 reject（实测「有 TCP 无响应」形态 20s 仍未返回）。 */
  requestTimeoutMs?: number
}

/** WS 建连超时（毫秒）：服务不可达/代理挂起时快速失败，避免初始化永久等待。 */
const CONNECT_TIMEOUT = 8000
/** WS 心跳间隔（毫秒）：低于常见代理闲置断开阈值，pong 未归判定死连。 */
const HEARTBEAT_INTERVAL_MS = 2_000
/**
 * 心跳应答（pong）超时（毫秒）：代理静默掐断连接时快速感知并触发重连。
 *
 * 这组取值（2s/5s）的两端都是实测出来的：
 * - 判死延迟**实测 6.5s**（三跑一致；上一拍已发出、等着 pong，下一拍超时即判死）——
 *   原 5s/10s 为 14.9s，半死链路期间界面要谎报「已连接」将近 15 秒；
 * - **误杀边界是 RTT ≥ timeout，与 interval 无关**：`sendHeartbeat` 在
 *   `heartbeatPending` 时直接返回，每拍 ping 用自己的超时计时，而不是「两拍之间必须回来」。
 *   所以把 interval 调小不会降低 RTT 容忍度（实测 5900ms 往返在 2s/5s 与 5s/10s 下
 *   都长时间稳定不断）。
 *
 * 代价是心跳频率：2s 一拍 = 30 条/分钟（原 12 条）。流式输出期间服务端每拍都要走一趟
 * 请求-应答，单条只几十字节；若部署在极窄上行链路上可上调 interval 而不影响判死速度。
 */
const HEARTBEAT_TIMEOUT_MS = 5_000
/** WS 意外断开后的自动重连退避（毫秒）：1s → 2s → 4s … 上限 30s。 */
const RECONNECT_BASE_MS = 1000
const RECONNECT_MAX_MS = 30_000
/** 请求应答超时（毫秒）：应答未归视为请求失败（心跳有独立超时）。 */
const REQUEST_TIMEOUT_MS = 60_000
/** REST 请求超时（毫秒）：默认 fetch 无超时，弱网/代理挂起会永久悬挂，必须显式给上限。 */
const REST_TIMEOUT_MS = 15_000
/** 任务受理后的宽限窗口（毫秒）：受理后引擎登记运行态前的短暂窗口不据快照判定任务已结束。 */
const ACCEPT_SETTLE_MS = 15_000

interface WsMessage {
  type: string
  payload?: Record<string, unknown>
  id?: string
  ok?: boolean
  error?: string
  /** 服务端推送事件的每用户日志序号（断线重连后按 seq 重放补偿）。 */
  seq?: number
}

/** 发送消息的回调注册（send() 选项）：应答到达自动分派到对应回调。 */
export interface SendHandlers {
  /** 成功应答（ok:true）：payload 为应答数据。 */
  onOk?: (payload: Record<string, unknown>, reply: WsMessage) => void
  /** 错误应答（ok:false）/ 传输失败 / 超时。 */
  onError?: (error: Error) => void
  /** 应答超时（毫秒），默认 60s。 */
  timeoutMs?: number
  /** 离线排队：连接不可用时排队等待自动重连后发送（默认 false：自动建连后立即发送）。 */
  queueOffline?: boolean
}

interface OutboxItem {
  id: string
  type: string
  payload?: Record<string, unknown>
  handlers: SendHandlers
  timer: ReturnType<typeof setTimeout> | null
}

interface PendingEntry {
  resolve: (m: WsMessage) => void
  reject: (e: Error) => void
  timer?: ReturnType<typeof setTimeout>
}

export class GebaiClient {
  private baseUrl: string
  private token?: string
  private ws?: WebSocket
  private connectPromise: Promise<void> | null = null
  /** 建连共享 promise 的 reject（onclose 无 onopen/onerror 极端路径 settle 用）。 */
  private connectReject: ((e: Error) => void) | undefined
  private connectTimeoutMs: number
  private eventHandlers: Array<(event: AgentEvent) => void> = []
  private statusHandlers: Array<(status: "connected" | "disconnected") => void> = []
  private snapshotHandlers: Array<(snapshot: WsSnapshot) => void> = []
  private pending = new Map<string, PendingEntry>()
  private outbox: OutboxItem[] = []
  private seq = 0
  /** 主动关闭（登录/登出/换令牌）：不自动重连。 */
  private manualClose = false
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null
  private reconnectDelay = RECONNECT_BASE_MS
  private connected = false
  private heartbeatIntervalMs: number
  private heartbeatTimeoutMs: number
  /** 任务受理后的宽限窗口（毫秒）：受理后引擎登记运行态前的短暂窗口不据快照判定任务已结束。 */
  private acceptSettleMs: number
  /** REST 请求超时（毫秒）：默认 fetch 无超时，弱网下会永久悬挂。 */
  private requestTimeoutMs: number
  private heartbeatTimer: ReturnType<typeof setInterval> | null = null
  /** 当前心跳是否已发出等待 pong（超时未归判定死连）。 */
  private heartbeatPending = false
  /** 状态快照（MVC 模型）：state.snapshot 推送/请求维护，sendPrompt 恢复流程依赖。 */
  private snapshot: WsSnapshot = { currentSessionId: null, sessions: [], running: [], lastSeq: 0, maxContextTokens: 0 }
  /** 已处理的最大事件 seq（断线重连后按 seq 重放补偿）。 */
  private lastSeq = 0

  constructor(opts: GebaiClientOptions) {
    this.baseUrl = opts.baseUrl.replace(/\/+$/, "")
    this.token = opts.token
    this.connectTimeoutMs = opts.connectTimeoutMs ?? CONNECT_TIMEOUT
    this.heartbeatIntervalMs = opts.heartbeatIntervalMs ?? HEARTBEAT_INTERVAL_MS
    this.heartbeatTimeoutMs = opts.heartbeatTimeoutMs ?? HEARTBEAT_TIMEOUT_MS
    this.acceptSettleMs = opts.acceptSettleMs ?? ACCEPT_SETTLE_MS
    this.requestTimeoutMs = opts.requestTimeoutMs ?? REST_TIMEOUT_MS
  }

  login(username: string, password: string): Promise<void> {
    return this.post<{ token: string }>("/api/v1/auth/login", { username, password }).then((r) => {
      this.token = r.token
      this.closeWs()
    })
  }

  /**
   * 注册（仅服务模式开放）：注册用户恒为普通角色（admin 唯一入口是服务端启动参数哈希，不可注册创建）。
   * - open 模式（默认）：注册即登录（自动持有令牌）
   * - approval 模式（GEBAI_SIGNUP_MODE=approval）：返回 { pending: true }，用户待 admin 审批（不可登录，不签发令牌）
   * 失败抛 HTTP 错误（400 用户名非法/已存在）。
   */
  async register(username: string, password: string): Promise<{ user: UserInfo; pending: boolean }> {
    const r = await this.post<{ token?: string; user: UserInfo; pending: boolean }>("/api/v1/auth/register", { username, password })
    if (r.token) {
      this.token = r.token
      this.closeWs()
    }
    return { user: r.user, pending: r.pending }
  }

  /** 当前登录用户信息（服务模式；本地模式为 admin 用户）。 */
  getCurrentUser(): Promise<UserInfo> {
    return this.get<UserInfo>("/api/v1/auth/me")
  }

  /**
   * 外部身份兑换（同源集成扩展点）：网站把本地登录态换为歌白令牌，免二次登录。
   * credential 格式取决于服务端验证器：HMAC 为 "{exp}.{sig}"，回调为业务系统自己的登录 token。
   */
  exchangeExternalUser(username: string, credential: string): Promise<UserInfo> {
    return this.post<{ token: string; user: UserInfo }>("/api/v1/auth/exchange", { username, credential }).then((r) => {
      this.token = r.token
      this.closeWs()
      return r.user
    })
  }

  /** 外部身份扩展点探测：{ enabled, storageKey?, autocreate }（未启用时 enabled=false）。 */
  getExternalAuthConfig(): Promise<{ enabled: boolean; storageKey?: string | null; autocreate?: boolean }> {
    return this.get<{ enabled: boolean; storageKey?: string | null; autocreate?: boolean }>("/api/v1/auth/external-config")
  }

  /**
    * 注册策略探测：{ mode, builtinAllowed, localAccess }（服务模式；本地 mode=null 且 builtinAllowed=false——本地本就不开放注册）。
 * builtinAllowed=false（GEBAI_SIGNUP_SOURCE=custom）时内置登录页不展示「注册账号」入口，
 * 注册只能由二开前端代码发起（直调 /api/v1/auth/register 并携带 X-GEBAI-Signup-Source: custom 头）。
 * 注意：内置 register() 不携带该头——它是被限制方；二开代码直调 REST 时自行带头。
 * localAccess=true：本地模式已设访问口令——登录页改为单口令输入（用户名固定 admin，无注册）。
 */
getSignupConfig(): Promise<{ mode: "open" | "approval" | null; builtinAllowed: boolean; localAccess?: boolean }> {
  return this.get<{ mode: "open" | "approval" | null; builtinAllowed: boolean; localAccess?: boolean }>("/api/v1/auth/signup-config")
}

  /** 环境变量配置目录（前端面板白名单）：按全局/子Agent 分组，含变量作用说明；不含启动级/安全敏感变量。 */
  getEnvCatalog(): Promise<{ groups: Array<{ group: string; label: string; vars: Array<{ name: string; description: string }> }> }> {
    return this.get("/api/v1/env/catalog")
  }

  async logout(): Promise<void> {
    await this.post<{ ok: boolean }>("/api/v1/auth/logout", {})
    this.token = undefined
    this.closeWs()
  }

  setToken(token: string): void {
    this.token = token
    this.closeWs()
  }

  /** 当前令牌（UI 登录态持久化用）。 */
  getToken(): string | undefined {
    return this.token
  }

  /**
   * 核对连接与运行态真相（页面回前台/定时自检用）。
   *
   * 为何需要：手机后台（系统冻结页面、浏览器挂起定时器）回来时，WS 对象往往仍是
   * `readyState === OPEN`、也没有 `close` 事件——但后台期间攒住的事件没消化、心跳早已
   * 过期，界面显示「已连接」而内容不更新（半死连接）；反过来服务端任务也可能在离线
   * 期间跑完，本地却还在等。单看本地标志位无法识别这类情况，只能主动向服务端核对。
   *
   * 只收敛不改语义：拿到快照就更新模型；心跳超期则先探一拍（不通则断连触发重连）；
   * 事件 seq 落后则拉一次增量。任一环节不可达就如实把连接标记为断开（由退避重连接管），
   * 不在此处凭空猜测。
   *
   * 返回 { running, missed, heartbeatOk }：running 为服务端运行中的会话 id（权威清单），
   * missed 为本地尚未消化的事件数（>0 说明事件积压/漏消费），heartbeatOk=false 表示连接已判死。
   */
  async verify(): Promise<{ running: string[]; missed: number; heartbeatOk: boolean }> {
    if (!this.connected || this.manualClose) {
      // 未连接：不自检做无用往返，但要**推进重连**——否则断网期间每拍自检都是空转，
      // 网络恢复后还得干等最长 30s 的退避到点
      this.hurryReconnect()
      return { running: [], missed: 0, heartbeatOk: false }
    }
    // 心跳超期（典型：页面被冻结，定时器停摆）：WS 对象看着是 OPEN，但链路实际已静默。
    // 先主动探一拍：通了说明只是定时器被节流；不通则判死并断开（onclose → 退避重连）。
    const heartbeatStale = this.heartbeatPending || !this.heartbeatAlive()
    if (heartbeatStale) {
      const ok = await this.pingOnce()
      if (!ok) {
        this.ws?.close()
        return { running: [], missed: 0, heartbeatOk: false }
      }
    }
    try {
      // 超时口径跟心跳走：默认 60s 的 RPC 超时会让一次挂住的快照吃掉后面 6 拍自检
      // （自检周期 10s）——弱网下“看着在自检、实际形同没有”
      const snap = await this.requestSnapshot(this.heartbeatTimeoutMs)
      // 快照基线之后的增量事件（后台期间攒住/漏消费的）补拉一次
      const r = await this.syncEvents(this.lastSeq, this.heartbeatTimeoutMs)
      if (!r.overrun) {
        for (const ev of r.events) this.dispatchEvent(ev)
      }
      this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
      return { running: snap.running, missed: r.events.length, heartbeatOk: true }
    } catch {
      // 核对失败：连接实际不可用。如实标断（退避重连接管），不把失败当成「没在跑」
      if (!this.isConnected()) return { running: [], missed: 0, heartbeatOk: false }
      return { running: [], missed: 0, heartbeatOk: false }
    }
  }

  /** 心跳是否仍新鲜（最近一拍已在心跳超时窗口内成功归来）。 */
  private heartbeatAlive(): boolean {
    return !!this.ws && this.ws.readyState === WebSocket.OPEN && !this.heartbeatPending
  }

  /** 打一拍心跳并等待结果（自检用）：成功 true，超时/失败 false。 */
  private pingOnce(): Promise<boolean> {
    return new Promise<boolean>((resolve) => {
      let done = false
      const finish = (ok: boolean) => {
        if (done) return
        done = true
        resolve(ok)
      }
      this.send("ping", {}, { timeoutMs: this.heartbeatTimeoutMs, onOk: () => finish(true), onError: () => finish(false) })
    })
  }

  /** WS 连接是否处于可用状态（UI 状态展示/SSE 兜底判定用）。 */
  isConnected(): boolean {
    return this.connected
  }

  /** 是否处于「会自动恢复」的断开态（未被主动关闭）：启动画面据此决定是揭幕还是留在离线态。 */
  canReconnect(): boolean {
    return !this.manualClose
  }

  /**
   * 主动判死当前连接并进入自动重连退避。
   *
   * 为何需要它：浏览器发出 `offline` 时，WS 对象往往仍是 `OPEN`、心跳定时器也照跑，
   * 不会自己触发 `onclose`——这种「半死连接」只能靠主动断开把状态机推到退避重连；
   * 否则界面会持续谎报「已连接」，还得等心跳超时（默认 10s）才被采到。
   *
   * **与 `closeWs()` 的区别**：那个把 `manualClose = true`（登录/登出/换令牌，不再重连）；
   * 这里必须保留重连意图——网络恢复后要靠退避重连接回。
   *
   * 幂等：未连接时无操作。
   */
  dropConnection(): void {
    if (!this.ws && !this.connected) return
    this.stopHeartbeat()
    // 不置 manualClose：让 onclose 走自动重连退避
    try {
      this.ws?.close()
    } catch {
      /* 已关闭 */
    }
    // 不等 onclose（某些环境关闭是异步的）：立即如实上报断开，界面不谎报
    this.setConnected("disconnected")
  }

  /** 订阅连接状态变化（"connected"/"disconnected"）；返回退订函数。 */
  onStatusChange(handler: (status: "connected" | "disconnected") => void): () => void {
    this.statusHandlers.push(handler)
    return () => {
      const i = this.statusHandlers.indexOf(handler)
      if (i >= 0) this.statusHandlers.splice(i, 1)
    }
  }

  private setConnected(status: "connected" | "disconnected"): void {
    this.connected = status === "connected"
    for (const h of this.statusHandlers) h(status)
  }

  /** 主动关闭当前 WS（登录/登出/换令牌）：取消重连定时器，不触发自动重连。 */
  private closeWs(): void {
    this.manualClose = true
    this.stopHeartbeat()
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer)
      this.reconnectTimer = null
    }
    this.ws?.close()
    this.setConnected("disconnected")
  }

  /** 启动心跳（连接建立后）：周期发送 ping，pong 超时判定死连主动断开（触发自动重连）。 */
  private startHeartbeat(): void {
    this.stopHeartbeat()
    this.heartbeatTimer = setInterval(() => this.sendHeartbeat(), this.heartbeatIntervalMs)
  }

  private stopHeartbeat(): void {
    if (this.heartbeatTimer) {
      clearInterval(this.heartbeatTimer)
      this.heartbeatTimer = null
    }
    this.heartbeatPending = false
  }

  /**
   * 发送一拍心跳：复用请求-应答机制（send() 注册回调，服务端回 `{type:"ping", id, ok:true}`）。
   * pong 未归（onError：应答错误/超时/断线）判定死连（代理静默掐断/半开 TCP）：
   * 主动 close 触发 onclose → 自动重连。
   */
  private sendHeartbeat(): void {
    const ws = this.ws
    if (!ws || ws.readyState !== WebSocket.OPEN || this.manualClose) return
    // 上一拍 pong 未归：跳拍。每拍 ping 用自己的 `timeoutMs` 计时（下面的 send），
    // 下一拍的间隔到达并不参与判死——所以「判死阈值」恒等于 heartbeatTimeoutMs，
    // **误杀边界是 RTT ≥ timeout，与 interval 无关**（实测：5900ms 往返在 2s/5s 与 5s/10s
    // 下都长时间稳定；此前这里的推断是「interval < timeout 会被间隔误杀」，已实测否定）。
    // 跳拍是为了不在超时前堆叠请求：一拍未归时再发只会多一个必超时的请求。
    if (this.heartbeatPending) return
    this.heartbeatPending = true
    this.send(
      "ping",
      {},
      {
        timeoutMs: this.heartbeatTimeoutMs,
        onOk: () => {
          this.heartbeatPending = false
        },
        onError: () => {
          // pong 超时未归：判定死连，主动断开 → onclose → 自动重连
          this.heartbeatPending = false
          ws.close()
        },
      },
    )
  }

  /** 意外断开后的自动重连（指数退避）。 */
  private scheduleReconnect(): void {
    if (this.manualClose || this.reconnectTimer) return
    const delay = this.reconnectDelay
    this.reconnectDelay = Math.min(this.reconnectDelay * 2, RECONNECT_MAX_MS)
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null
      this.connect()
        .then(() => {
          this.reconnectDelay = RECONNECT_BASE_MS
        })
        .catch(() => {
          /* 失败由下一次 onclose 的退避重连覆盖；若建连失败未触发 close，直接再试 */
          this.scheduleReconnect()
        })
    }, delay)
  }

  /**
   * 立即重连（打断退避等待）：网络恢复（`online`）或自检发现链路不可用时调用。
   *
   * 为何必须有：退避呈指数增长，最长 30s 一次尝试。移动网络/WiFi 切走再切回时，
   * “网回来了”与“下一拍退避到点”完全无关——不打断就只能干等，用户看到的就是
   * 「网回来了但界面还卡着」。实测：62s 断网期间重连间隔为 1/2/4/8/16/30s，
   * 恢复瞬间正在等的那一拍最长 30s。
   *
   * 语义：同时**复位退避序列**（新一轮断网从 1s 起重试，不背负上一轮的 30s）。
   * 已连接、或已主动关闭（登录/登出/换令牌）时无操作；在途建连由 connect 内部共享。
   */
  hurryReconnect(): void {
    if (this.manualClose) return
    if (this.ws?.readyState === WebSocket.OPEN) return
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer)
      this.reconnectTimer = null
    }
    this.reconnectDelay = RECONNECT_BASE_MS
    void this.connect().catch(() => {
      /* 失败由 onclose/下一拍退避接住 */
    })
  }

  async connect(): Promise<void> {
    if (this.ws?.readyState === WebSocket.OPEN) return
    // 显式 connect（登录/初始化等）= 期望建立连接：复位主动关闭标记，
    // 此后连接意外断开将触发自动重连
    this.manualClose = false
    // 并发调用共享同一连接尝试：等待实际 open/error/超时，避免各自短路造成虚假成功与忙等
    if (this.connectPromise) return this.connectPromise
    // 显式 baseUrl 用于跨源/Node 集成；缺省按页面基准解析（同源部署，含反代子路径前缀）
    const url = resolveWsUrl(this.baseUrl, docLocation())
    this.connectPromise = new Promise<void>((resolve, reject) => {
        this.connectReject = reject
      const ws = new WebSocket(url)
      // 连接超时保护：服务不可达（代理挂起等）时避免页面永久卡在初始化
      const timer = setTimeout(() => {
        ws.close()
        finish(new Error("WS connect timeout"))
      }, this.connectTimeoutMs)
      const finish = (err?: Error) => {
        clearTimeout(timer)
        // 仅清理属于本次连接的共享状态：旧连接的迟到回调（this.ws 已被新连接覆盖）不会误伤
        if (this.ws === ws) {
          this.connectPromise = null
          if (err) this.ws = undefined
        }
        if (err) {
          // 建连失败（服务未起/网络未就绪/握手被拒）：同样走退避自动重连。
          // 不在此调度，就只剩“下次 onclose”这一条路——而本分支已把 this.ws 置空，
          // 随之到来的 onclose 因「不是当前连接」直接返回，重连永不启动：页面打开时
          // 服务端还没就绪、或网络刚断，界面就永久停在断开态，只能手动刷新。
          if (!this.manualClose) {
            this.setConnected("disconnected")
            this.scheduleReconnect()
          }
          reject(err)
        } else resolve()
      }
      ws.onopen = () => {
        this.setConnected("connected")
        // 认证与离线队列按序上线：先发送令牌/Key 认证（服务端顺序处理消息，
        // 此后排队的请求即带用户上下文），再冲刷离线排队的消息
        this.authenticate()
        this.flushOutbox()
        this.startHeartbeat()
        finish()
      }
      ws.onerror = () => finish(new Error("WS connect failed"))
      ws.onmessage = (m) => this.handleMessage(m)
      // 运行期断开（正常 close frame 不触发 onerror）：失败在途请求并清空连接状态以便重连
      ws.onclose = () => {
        if (this.ws !== ws) return // 旧连接的迟到 close：新连接的在途请求不受影响
        // 建连期单独触发 close（无 onopen/onerror 的极端路径）：settle 共享 promise，否则等待方永久挂起
        this.connectPromise = null
        this.connectReject?.(new Error("WS closed"))
        this.connectReject = undefined
        // 在途请求统一失败并清超时 timer（不清会悬挂触发第二次 onError——误导性的「WS 请求超时」）
        for (const { reject, timer } of this.pending.values()) {
          if (timer) clearTimeout(timer)
          reject(new Error("WS closed"))
        }
        this.pending.clear()
        this.ws = undefined
        this.stopHeartbeat()
        this.setConnected("disconnected")
        // 意外断开自动重连（指数退避）；主动关闭（登录/登出/换令牌）不重连
        if (!this.manualClose) this.scheduleReconnect()
      }
      this.ws = ws
    })
    return this.connectPromise
  }

  onEvent(handler: (event: AgentEvent) => void): () => void {
    this.eventHandlers.push(handler)
    return () => {
      const i = this.eventHandlers.indexOf(handler)
      if (i >= 0) this.eventHandlers.splice(i, 1)
    }
  }

  /** 订阅状态快照（连接建立/登录/重连后推送，含当前会话/会话列表/运行中会话/事件基线 seq）。 */
  onSnapshot(handler: (snapshot: WsSnapshot) => void): () => void {
    this.snapshotHandlers.push(handler)
    handler(this.snapshot)
    return () => {
      const i = this.snapshotHandlers.indexOf(handler)
      if (i >= 0) this.snapshotHandlers.splice(i, 1)
    }
  }

  /** 最近一次状态快照（MVC 模型只读视图）。 */
  getSnapshot(): WsSnapshot {
    return this.snapshot
  }

  private handleMessage(m: MessageEvent) {
    // 防御性解析：畸形/非预期消息静默跳过，不中断事件流处理
    let data: unknown
    try {
      data = JSON.parse(m.data as string)
    } catch {
      return
    }
    if (typeof data !== "object" || data === null) return
    const msg = data as WsMessage
    // 服务端推送的状态快照（id 为空）：更新模型并通知订阅者
    if (msg.type === "state.snapshot" && msg.id == null) {
      this.applySnapshot(msg.payload || {})
      return
    }
    if (typeof msg.id === "string" && this.pending.has(msg.id)) {
      const { resolve, reject, timer } = this.pending.get(msg.id)!
      this.pending.delete(msg.id)
      if (timer) clearTimeout(timer)
      if (msg.ok === false) {
        // 错误码透传（协议级判定依据，如补发幂等识别 already_running——不再依赖错误文案正则）
        const err = new Error(msg.error || "WS error") as Error & { code?: string }
        err.code = typeof msg.payload?.code === "string" ? msg.payload.code : undefined
        reject(err)
      } else resolve(msg)
      return
    }
    if (typeof msg.type === "string" && msg.type.startsWith("event.")) {
      const event: AgentEvent = {
        type: msg.type,
        sessionId: (msg.payload?.sessionId as string) || "",
        payload: msg.payload || {},
        timestamp: Date.now(),
      }
      if (typeof msg.seq === "number") event.seq = msg.seq
      this.dispatchEvent(event)
    }
  }

  /**
   * 事件分发（在线推送与断线重放共用）：更新 seq/运行态模型基线后通知全部订阅者。
   * 断线补偿的重放事件同样经此分发——离线期间的审批/选择/工具事件全局订阅者（前端卡片渲染）
   * 也能看到，而非只进 sendPrompt 的 chunk 通道（否则重连后审批卡不出现、任务卡死至超时）。
   */
  private dispatchEvent(event: AgentEvent): void {
    if (typeof event.seq === "number") {
      // seq 去重：并发 sendPrompt 恢复（多会话同时流式输出时断线重连）会各自重放同一批用户级事件，
      // 已分发过的 seq 直接跳过（chunk 重复拼接/卡片双份渲染）；seq 单调，旧 seq 同样视为已见
      if (event.seq <= this.lastSeq) return
      this.lastSeq = event.seq
      if (event.seq > this.snapshot.lastSeq) this.snapshot.lastSeq = event.seq
    }
    // 模型增量：运行中会话集合随任务事件更新（快照 running 的实时延续）
    if (event.type === "event.task.done" || event.type === "event.task.error") {
      this.snapshot.running = this.snapshot.running.filter((id) => id !== event.sessionId)
    }
    for (const h of this.eventHandlers) h(event)
  }

  private applySnapshot(payload: Record<string, unknown>): void {
    const sessions = Array.isArray(payload.sessions) ? (payload.sessions as SessionInfo[]) : []
    const running = Array.isArray(payload.running) ? payload.running.map(String) : []
    const lastSeq = Number(payload.lastSeq ?? this.lastSeq)
    // 非数字防护：对齐 lastSeq 的 Number.isFinite 处理，防 NaN 直通标题栏显示
    const maxCtx = Number(payload.maxContextTokens ?? 0)
    this.snapshot = {
      currentSessionId: payload.currentSessionId != null ? String(payload.currentSessionId) : null,
      sessions,
      running,
      // 各会话排队输入（真值在服务端）：未携带即「没在排队」，不残留上一份
      queues: parseQueues(payload.queues),
      // 快照基线不倒退：事件可能先于快照到达（lastSeq 只增不减）
      lastSeq: Math.max(Number.isFinite(lastSeq) ? lastSeq : 0, this.lastSeq),
      // 模型上下文窗口（0=未知）：标题栏上下文占比显示用，重建快照时不得丢弃
      maxContextTokens: Number.isFinite(maxCtx) ? maxCtx : 0,
      // 运行态明细（待决交互/在途工具/后台任务/子会话）：会话列表角标的事实源。
      // 与 running 同源（键集即 running）——未携带即“当前没在跑”，不得残留上一份
      runtime: parseRuntime(payload.runtime),
    }
    this.lastSeq = this.snapshot.lastSeq
    for (const h of this.snapshotHandlers) h(this.snapshot)
  }

  /** 请求当前状态快照（主动收敛模型，幂等）。timeoutMs 缺省用 RPC 默认（自检传更短的心跳口径）。 */
  private requestSnapshot(timeoutMs?: number): Promise<WsSnapshot> {
    return this.requestWithTimeout<Partial<WsSnapshot>>("state.snapshot", {}, timeoutMs).then((p) => {
      // 直接交给 applySnapshot 归一：两条快照路径（推送/主动请求）共用同一套字段处理，
      // 不再各手写一份——分头手写就是“某个字段在一侧被丢掉”的温床
      this.applySnapshot(p as unknown as Record<string, unknown>)
      return this.snapshot
    })
  }

  /**
   * 发送消息并注册应答回调（WebSocket RPC 复用入口）：
   * 应答（ok/error）到达自动分派到 onOk/onError；返回取消函数（取消后不再回调）。
   * queueOffline 时连接不可用则排队，连接恢复（含自动重连）后按序发送。
   */
  send(type: string, payload?: Record<string, unknown>, handlers: SendHandlers = {}): () => void {
    let cancelled = false
    const timeoutMs = handlers.timeoutMs ?? REQUEST_TIMEOUT_MS
    const fail = (err: Error) => {
      if (!cancelled) handlers.onError?.(err)
    }
    const deliver = (ws: WebSocket, id: string): void => {
      const entry: PendingEntry = {
        resolve: (m) => {
          if (!cancelled) handlers.onOk?.(m.payload ?? {}, m)
        },
        reject: (e) => {
          if (!cancelled) handlers.onError?.(e)
        },
      }
      if (timeoutMs > 0) {
        entry.timer = setTimeout(() => {
          this.pending.delete(id)
          fail(new Error(`WS 请求超时: ${type}`))
        }, timeoutMs)
      }
      this.pending.set(id, entry)
      ws.send(JSON.stringify({ type, payload, id }))
    }
    let id: string | undefined
    if (this.ws?.readyState === WebSocket.OPEN) {
      id = `r${++this.seq}`
      deliver(this.ws, id)
    } else if (handlers.queueOffline) {
      id = `q${++this.seq}`
      const item: OutboxItem = { id, type, payload, handlers, timer: null }
      if (timeoutMs > 0) {
        item.timer = setTimeout(() => {
          const i = this.outbox.indexOf(item)
          if (i >= 0) this.outbox.splice(i, 1)
          fail(new Error(`WS 请求超时: ${type}`))
        }, timeoutMs)
      }
      this.outbox.push(item)
      // 尝试建连：失败保持排队（等下一次连接/重连冲刷），不回调错误
      void this.connect().catch(() => {})
    } else {
      // 默认：自动建连后发送（连接失败 → onError）
      void this.connect()
        .then(() => {
          if (!this.ws || this.ws.readyState !== WebSocket.OPEN) throw new Error("WS closed")
          id = `r${++this.seq}`
          deliver(this.ws!, id)
        })
        .catch((e) => fail(e))
    }
    return () => {
      cancelled = true
      if (id) {
        const p = this.pending.get(id)
        if (p?.timer) clearTimeout(p.timer)
        this.pending.delete(id)
        const i = this.outbox.findIndex((o) => o.id === id)
        if (i >= 0) {
          const item = this.outbox[i]
          if (item.timer) clearTimeout(item.timer)
          this.outbox.splice(i, 1)
        }
      }
    }
  }

  /** Promise 版 RPC（send() 的封装）：应答 payload 即结果，错误应答/超时/断线 → reject。 */
  request<T>(type: string, payload?: Record<string, unknown>): Promise<T> {
    return new Promise<T>((resolve, reject) => {
      this.send(type, payload, {
        onOk: (p) => resolve(p as T),
        onError: reject,
      })
    })
  }

  /**
   * **幂等读** RPC（可安全重试）：断线/超时自动重试一次。
   *
   * 为何需要：连接抖动时 `onclose` 会将在途请求一律 reject（不重试就无法知道服务端到底处理没），
   * 弱网下表现就是「切个会话列表空了」「打开会话报错」——而这些读操作本身幂等，重试代价为零。
   * 只用于**读**：写操作重试有重复副作用，不得走这里。
   * 重试前先推进重连（断线场景），避免在白等一次超时。
   */
  private async requestRead<T>(type: string, payload?: Record<string, unknown>): Promise<T> {
    try {
      return await this.request<T>(type, payload)
    } catch (e) {
      if (!this.retriable(e)) throw e
      this.hurryReconnect()
      return this.request<T>(type, payload)
    }
  }

  /** 错误是否值得重试：传输层断裂/超时、或连接未就绪；协议错（unauthorized/invalid…）与业务错不重试。 */
  private retriable(e: unknown): boolean {
    if (!this.autoReconnecting()) return false
    const err = e as Error & { code?: string }
    if (err.code) return false // 服务端业务错误码（already_running/expired 等）——重试无意义
    const msg = String(err.message ?? "")
    if (msg.startsWith("HTTP ")) return false // REST 层错误
    return /WS (closed|connect|请求超时)|aborted/i.test(msg)
  }

  /** 同 request，但可指定应答超时（超时 = 断线等价处理，调用方自行决定是否重试）。 */
  private requestWithTimeout<T>(type: string, payload: Record<string, unknown> | undefined, timeoutMs?: number): Promise<T> {
    return new Promise<T>((resolve, reject) => {
      this.send(type, payload, {
        ...(timeoutMs === undefined ? {} : { timeoutMs }),
        onOk: (p) => resolve(p as T),
        onError: reject,
      })
    })
  }

  /** 断线补偿：按 seq 请求重放离线期间错过的日志事件；返回 null 表示缺口（走全量重同步）。 */
  private async syncEvents(lastSeq: number, timeoutMs?: number): Promise<{ events: AgentEvent[]; overrun: boolean; lastSeq: number }> {
    const r = await this.requestWithTimeout<{ events: unknown; overrun?: boolean; lastSeq?: number }>("sync.request", { lastSeq }, timeoutMs)
    const entries = (Array.isArray(r.events) ? r.events : []) as Array<{ type: string; sessionId: string; payload: Record<string, unknown>; seq: number }>
    return {
      events: entries.map((e) => ({ type: e.type, sessionId: e.sessionId, payload: e.payload, seq: e.seq, timestamp: Date.now() })),
      overrun: r.overrun === true || !Array.isArray(r.events),
      lastSeq: Number(r.lastSeq ?? this.lastSeq),
    }
  }

  /**
   * 连接建立后的自动认证：WS 连接无法携带 Header，重连后服务端用户上下文丢失——
   * 已持有令牌时自动发送 auth.login（token 形式）恢复用户身份，
   * 此后排队的请求即带用户上下文（服务模式断线重连不再掉回未登录态）。
   */
  private authenticate(): void {
    if (this.token) this.send("auth.login", { token: this.token }, { onError: () => {} })
  }

  /** 冲刷离线队列：按入队顺序发送（认证消息已先行，服务端顺序处理）。 */
  private flushOutbox(): void {
    while (this.outbox.length) {
      const item = this.outbox.shift()!
      if (!this.ws || this.ws.readyState !== WebSocket.OPEN) {
        // 冲刷期间连接又断开：放回队首，等下次重连再发
        this.outbox.unshift(item)
        return
      }
      if (item.timer) clearTimeout(item.timer)
      const id = `r${++this.seq}`
      const entry: PendingEntry = {
        resolve: (m) => item.handlers.onOk?.(m.payload ?? {}, m),
        reject: (e) => item.handlers.onError?.(e),
      }
      const t = item.handlers.timeoutMs ?? REQUEST_TIMEOUT_MS
      if (t > 0) {
        entry.timer = setTimeout(() => {
          this.pending.delete(id)
          item.handlers.onError?.(new Error(`WS 请求超时: ${item.type}`))
        }, t)
      }
      this.pending.set(id, entry)
      this.ws.send(JSON.stringify({ type: item.type, payload: item.payload, id }))
    }
  }

  private headers(): Record<string, string> {
    // 凭证头经契约构造（DESIGN「凭证契约」）：默认 `Authorization: Bearer <token>`；
    // 部署方（custom/web 脚本）可给 window.__GEBAI_AUTH__ 赋值整体替换携带方式。
    // 客户端自身不落盘（仅内存令牌）——持久化与通道选择由凭证契约与调用方决定。
    return { "Content-Type": "application/json", ...requestHeaders(this.token ?? null) }
  }

  /** REST 地址：显式 baseUrl 优先，缺省按页面基准解析（子路径部署无需配置）。 */
  private apiUrl(path: string): string {
    return this.baseUrl ? `${this.baseUrl}${path}` : appPath(path)
  }

  /**
   * 统一的 REST 请求入口：**强制带超时**。
   *
   * 为何不能直接 `fetch`：默认 fetch 没有超时，弱网/代理挂起（TCP 通、服务端不应答）时会永久悬挂
   * ——调用方既拿不到 resolve 也拿不到 reject，UI 就“永远转圈”（实测该形态 20s 仍未返回）。
   * 超时只中止本次请求，不影响其他在途请求。
   */
  private async rest(path: string, init?: RequestInit & { timeoutMs?: number }): Promise<Response> {
    const { timeoutMs, ...rest } = init ?? {}
    const ms = timeoutMs ?? this.requestTimeoutMs
    // AbortSignal.timeout 在无该 API 的宿主（旧 WebView）下降级为不限制（功能不丢，只是少一道保护）
    const signal = ms > 0 && typeof AbortSignal !== "undefined" && typeof AbortSignal.timeout === "function" ? AbortSignal.timeout(ms) : undefined
    return fetch(this.apiUrl(path), { ...rest, signal })
  }

  private async post<T>(path: string, body: unknown): Promise<T> {
    const res = await this.rest(path, {
      method: "POST",
      headers: this.headers(),
      body: JSON.stringify(body),
    })
    if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
    return res.json() as Promise<T>
  }

  private async get<T>(path: string): Promise<T> {
    const res = await this.rest(path, { headers: this.headers() })
    if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
    return res.json() as Promise<T>
  }

  private async del<T>(path: string): Promise<T> {
    const res = await this.rest(path, { method: "DELETE", headers: this.headers() })
    if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
    return res.json() as Promise<T>
  }

  // ---- Sessions ----
  listSessions(): Promise<SessionInfo[]> {
    return this.requestRead<{ sessions: SessionInfo[] }>("session.list").then((r) => r.sessions)
  }
  createSession(name?: string): Promise<SessionInfo> {
    return this.request<{ session: SessionInfo }>("session.create", name ? { name } : {}).then((r) => r.session)
  }
  /** 导入会话（WS `session.import`）：按导出载荷新建会话（新 id、导入者为 owner）；服务端校验不过时 reject。 */
  importSession(session: SessionImportData): Promise<SessionInfo> {
    return this.request<{ session: SessionInfo }>("session.import", { session }).then((r) => r.session)
  }
  getSession(id: string): Promise<SessionDetail> {
    return this.requestRead<{ session: SessionDetail }>("session.get", { id }).then((r) => r.session)
  }
  deleteSession(id: string): Promise<void> {
    return this.request<void>("session.delete", { id })
  }
  /** 撤回消息：删除该消息及其后的所有消息（REST 截断接口）。 */
  truncateSession(id: string, beforeMsgId: string): Promise<void> {
    return this.post(`/api/v1/sessions/${id}/truncate`, { before: beforeMsgId }).then(() => undefined)
  }
  renameSession(id: string, name: string): Promise<void> {
    return this.request<void>("session.rename", { id, name })
  }
  /** 置顶/取消置顶会话（元数据操作，不刷新 updatedAt）。 */
  pinSession(id: string, pinned: boolean): Promise<void> {
    return this.request<void>("session.pin", { id, pinned })
  }
  /** 切换会话使用的模型配置（`GEBAI_LLM_MODELS` 条目名；null/空串 = 回落清单默认配置）。 */
  setSessionModelConfig(id: string, name: string | null): Promise<void> {
    return this.request<void>("session.model_config.set", { id, name })
  }
  /** 可用模型配置清单（不含密钥）：模型选择器与「当前用的是哪一个」展示用。 */
  listModelConfigs(): Promise<ModelConfigSummary[]> {
    return this.get<{ configs: ModelConfigSummary[] }>("/api/v1/models").then((r) => r.configs)
  }
  switchSession(id: string): Promise<void> {
    return this.request<void>("session.switch", { id })
  }
  /** 获取连接级当前会话（WS session.current；未设置返回 null）。 */
  getCurrentSession(): Promise<SessionInfo | null> {
    return this.request<{ session: SessionInfo | null }>("session.current").then((r) => r.session)
  }

  getSessionEnv(sessionId: string): Promise<EnvVarSource[]> {
    return this.request<{ env: EnvVarSource[] }>("session.env.get", { id: sessionId }).then((r) => r.env)
  }
  setSessionEnv(sessionId: string, vars: Record<string, string | null>): Promise<void> {
    return this.request<void>("session.env.set", { id: sessionId, vars })
  }

  compactSession(sessionId: string, scope?: "all" | { from: number; to: number }): Promise<void> {
    return this.request<void>("session.compact", { id: sessionId, scope })
  }

  cancelTask(sessionId: string): Promise<void> {
    return this.request<void>("session.cancel", { id: sessionId })
  }
  /** 会话排队输入清单（断线重连/进入会话时对齐；快照 state.snapshot.queues 已带全量）。 */
  listQueuedPrompts(sessionId: string): Promise<QueuedPrompt[]> {
    return this.request<{ items: QueuedPrompt[] }>("session.queue.list", { id: sessionId }).then((r) => r.items ?? [])
  }
  /**
   * 把一条输入**入队**（当前任务仍在跑时排队等它结束，收尾后自动按序执行）。
   * 与 `sendPrompt` 的区别：这里不做事流——入队不产生事件，本条真正执行时另起一次任务流
   * （`event.task.start` / 快照 `running`），所以只返回入队结果。
   * queueFront：中断插入（插队首并取消当前任务，其收尾后立即执行）。
   */
  enqueuePrompt(
    sessionId: string,
    prompt: string,
    opts: { attachments?: Array<{ name: string; mime: string; path: string; size?: number }>; messageId?: string; queueFront?: boolean } = {},
  ): Promise<{ item?: QueuedPrompt; position?: number }> {
    // 入队不做事流：答复里的 item/position 即队列视图；正文与附件在这条真正执行时经
    // event.queue.dequeued + 任务流呈现
    return this.request<{ item?: QueuedPrompt; position?: number }>("session.prompt", {
      id: sessionId,
      prompt,
      attachments: opts.attachments,
      messageId: opts.messageId,
      queue: true,
      ...(opts.queueFront ? { queueFront: true } : {}),
    })
  }
  /** 编辑未执行的排队输入（返回编辑后的队列）。 */
  editQueuedPrompt(sessionId: string, itemId: string, text: string): Promise<QueuedPrompt[]> {
    return this.request<{ items: QueuedPrompt[] }>("session.queue.edit", { id: sessionId, itemId, text }).then((r) => r.items ?? [])
  }
  /** 撤回（移除）未执行的排队输入（返回移除后的队列）。 */
  removeQueuedPrompt(sessionId: string, itemId: string): Promise<QueuedPrompt[]> {
    return this.request<{ items: QueuedPrompt[] }>("session.queue.remove", { id: sessionId, itemId }).then((r) => r.items ?? [])
  }
  /** 立即执行（排队条 ⚡）：条目置队首并中断当前任务，其收尾后立即执行该条。 */
  runQueuedPrompt(sessionId: string, itemId: string): Promise<QueuedPrompt[]> {
    return this.request<{ items: QueuedPrompt[] }>("session.queue.run", { id: sessionId, itemId }).then((r) => r.items ?? [])
  }

  // ---- 多人会话（群）----
  /** 我参与的群列表（WS `group.list`）。 */
  listGroups(): Promise<GroupInfo[]> {
    return this.requestRead<{ groups: GroupInfo[] }>("group.list").then((r) => r.groups ?? [])
  }
  /** 创建群（创建者即群主，按提交的群内名称/角色入群；passcode 可选）。返回群视图与群会话信息。 */
  createGroup(opts: { name: string; passcode?: string; memberName: string; memberRole?: string }): Promise<{ group: GroupInfo; session: SessionInfo | null }> {
    return this.request<{ group: GroupInfo; session: SessionInfo | null }>("group.create", opts)
  }
  /** 加入群（邀请码 + 可选口令 + 群内名称/角色）：已是成员时按新身份改写。 */
  joinGroup(opts: { joinCode: string; passcode?: string; memberName: string; memberRole?: string }): Promise<{ group: GroupInfo; session: SessionInfo | null }> {
    return this.request<{ group: GroupInfo; session: SessionInfo | null }>("group.join", opts)
  }
  getGroup(id: string): Promise<GroupInfo> {
    return this.requestRead<{ group: GroupInfo }>("group.get", { id }).then((r) => r.group)
  }
  /** 改自己在群内的名称/角色（只影响本群）。 */
  setGroupProfile(id: string, memberName: string, memberRole: string): Promise<GroupInfo> {
    return this.request<{ group: GroupInfo }>("group.set_profile", { id, memberName, memberRole }).then((r) => r.group)
  }
  /** 群主：改群名（会话标题同步）。 */
  renameGroup(id: string, name: string): Promise<GroupInfo> {
    return this.request<{ group: GroupInfo }>("group.rename", { id, name }).then((r) => r.group)
  }
  /** 群主：设置/清除进入口令（null/空串 = 取消）。 */
  setGroupPasscode(id: string, passcode: string | null): Promise<GroupInfo> {
    return this.request<{ group: GroupInfo }>("group.set_passcode", { id, passcode }).then((r) => r.group)
  }
  /** 退出群（群主需先转让或解散）。 */
  leaveGroup(id: string): Promise<void> {
    return this.request<void>("group.leave", { id })
  }
  /** 解散群（群主）：群目录整体删除，会话本体随之消失。 */
  dissolveGroup(id: string): Promise<{ sessionId: string }> {
    return this.request<{ sessionId: string }>("group.dissolve", { id })
  }
  decideApproval(sessionId: string, toolCallId: string, approve: boolean): Promise<void> {
    return this.request<void>("approval.decide", { id: sessionId, toolCallId, approve })
  }
  /** 提交用户选择（ask 选项询问分支阻塞等待的选择）；字符串为单选，数组为多选，null 表示拒绝回答。 */
  decideChoice(sessionId: string, choiceId: string, selection: string | string[] | null): Promise<void> {
    const payload = selection == null ? { choiceId, refuse: true } : Array.isArray(selection) ? { choiceId, options: selection } : { choiceId, option: selection }
    return this.request<void>("choice.decide", { id: sessionId, ...payload })
  }
  /** 提交用户填写的环境变量值（ask 填值分支阻塞等待）；value 为 null 表示拒绝提供。 */
  decideEnv(sessionId: string, envId: string, value: string | null): Promise<void> {
    return this.request<void>("env.decide", { id: sessionId, envId, value })
  }
  /** 提交前端渲染结果（show 图表分支阻塞等待的渲染回传）。 */
  submitDrawResult(sessionId: string, renderId: string, ok: boolean, error?: string): Promise<void> {
    return this.request<void>("draw.result", { id: sessionId, renderId, ok, error })
  }
  /** 提交前端页面捕获结果（page_capture 工具阻塞等待的捕获回传）：html + 截图 base64（png，data URL 或裸 base64）。 */
  submitCaptureResult(sessionId: string, captureId: string, result: { html: string; imageBase64?: string; error?: string }): Promise<void> {
    return this.request<void>("capture.result", { id: sessionId, captureId, ...result })
  }
  /**
   * 注册宿主子代理（iframe 嵌入）：把嵌入方页面贡献的能力单元落成歌白的真子代理并装载进该会话。
   * 同名内置/二开/客卿子代理会被拒绝；同来源重复注册视为更新（工具 execute 换成新的）。
   */
  registerHostAgent(
    sessionId: string,
    agent: { name: string; description: string; systemPrompt?: string; tools?: Array<{ name: string; description: string; parameters?: Record<string, unknown>; approval?: boolean; label?: string }> },
  ): Promise<{ name: string; replaced: boolean; loaded: boolean; tools: string[] }> {
    return this.request("host_agent.register", { id: sessionId, agent })
  }
  /** 注销宿主子代理（页面卸载/主动收回能力时调用）。 */
  unregisterHostAgent(sessionId: string, name: string): Promise<void> {
    return this.request<void>("host_agent.unregister", { id: sessionId, name })
  }
  /** 回传宿主子代理工具的执行结果（`event.host.call` 到达后由宿主执行完调这里）。 */
  submitHostResult(sessionId: string, callId: string, result: { ok: boolean; output?: string; data?: unknown; error?: string }): Promise<void> {
    return this.request<void>("host.result", { id: sessionId, callId, ...result })
  }
  submitFeedback(feedback: FeedbackInput): Promise<void> {
    return this.request<void>("feedback.submit", { feedback })
  }
  listFeedback(filter?: FeedbackFilter): Promise<FeedbackInfo[]> {
    return this.request<{ feedback: FeedbackInfo[] }>("feedback.list", { filter }).then((r) => r.feedback)
  }

  // ---- Webhooks（REST） ----
  listWebhooks(): Promise<WebhookInfo[]> {
    return this.get<WebhookInfo[]>("/api/v1/webhooks")
  }
  registerWebhook(input: { url: string; events?: string[]; secret?: string }): Promise<WebhookInfo> {
    return this.post<WebhookInfo>("/api/v1/webhooks", input)
  }
  deleteWebhook(id: string): Promise<void> {
    return this.del(`/api/v1/webhooks/${id}`).then(() => undefined)
  }

  listUsers(): Promise<UserInfo[]> {
    return this.requestRead<{ users: UserInfo[] }>("user.list").then((r) => r.users)
  }
  createUser(username: string, password: string, role?: "user" | "admin"): Promise<UserInfo> {
    return this.request<UserInfo>("user.create", { username, password, role })
  }
  updateUser(id: string, patch: UserPatch): Promise<UserInfo> {
    return this.request<UserInfo>("user.update", { id, patch })
  }
  deleteUser(id: string): Promise<void> {
    return this.request<void>("user.delete", { id })
  }

  listSubAgents(): Promise<SubAgentInfo[]> {
    return this.requestRead<{ subAgents: SubAgentInfo[] }>("sub_agent.list").then((r) => r.subAgents)
  }
  /** 装载子Agent：sessionId 传入时装载到该会话（注册工具 + 提示词消息写入会话记录）；缺省仅全局注册工具。 */
  loadSubAgent(name: string, sessionId?: string): Promise<void> {
    return this.request<void>("sub_agent.load", { name, ...(sessionId ? { sessionId } : {}) })
  }
  /** 卸载子Agent：sessionId 传入时同步清理该会话内已持久化的装载提示词与记录；缺省仅注销全局工具注册。 */
  unloadSubAgent(name: string, sessionId?: string): Promise<void> {
    return this.request<void>("sub_agent.unload", { name, ...(sessionId ? { sessionId } : {}) })
  }
  /** 从回收站（GC 归档，保留期 7 天）恢复会话；归属用户或 admin 可操作。 */
  restoreSession(id: string): Promise<void> {
    return this.request<void>("session.restore", { id })
  }

  listTodos(sessionId: string): Promise<TodoItem[]> {
    return this.requestRead<{ todos: TodoItem[] }>("session.todo.get", { id: sessionId }).then((r) => r.todos)
  }

  // ---- 用户级待办（待办弹窗，REST /api/v1/todos；与会话级 TodoItem 无关） ----
  /** 用户待办清单（数组顺序即清单顺序）。 */
  listUserTodos(): Promise<UserTodo[]> {
    return this.get<UserTodo[]>("/api/v1/todos")
  }
  /** 新增待办（idle=true 表示闲时自动执行：服务端空闲时按清单顺序执行一次；失败关闭该标记）。
   *  idleWindow 指定闲时执行时间段（缺省继承用户默认时段）。 */
  createUserTodo(input: { text: string; idle?: boolean; idleWindow?: IdleWindow }): Promise<UserTodo> {
    return this.post<UserTodo>("/api/v1/todos", input)
  }
  /** 修改待办（文本/完成/闲时标记/执行时间段；开启闲时即重置状态，下次队列空闲执行一次）。
   *  `idleWindow: null` 清除时段（回到不限），不传则不改动。 */
  updateUserTodo(id: string, patch: { text?: string; done?: boolean; idle?: boolean; idleWindow?: IdleWindow | null }): Promise<UserTodo> {
    return this.rest(`/api/v1/todos/${id}`, {
      method: "PATCH",
      headers: this.headers(),
      body: JSON.stringify(patch),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
      return (await res.json()) as UserTodo
    })
  }
  deleteUserTodo(id: string): Promise<void> {
    return this.del<void>(`/api/v1/todos/${id}`)
  }
  /** 拖动排序：按给定 id 顺序重排清单（返回新顺序的清单）。 */
  reorderUserTodos(ids: string[]): Promise<UserTodo[]> {
    return this.rest("/api/v1/todos", {
      method: "PATCH",
      headers: this.headers(),
      body: JSON.stringify({ ids }),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
      return (await res.json()) as UserTodo[]
    })
  }
  /** 立即执行待办：**入队**跑一次（不新建会话、不占额外语义；返回队列位置供提示）。 */
  runUserTodo(id: string, opts?: { front?: boolean }): Promise<{ todo: UserTodo; queued: boolean; position?: number; reason?: string }> {
    return this.post<{ todo: UserTodo; queued: boolean; position?: number; reason?: string }>(`/api/v1/todos/${id}/run`, opts ?? {})
  }

  // ---- 用户级偏好（REST /api/v1/prefs；**后端为真值**，跨设备一致） ----
  /** 读用户级偏好（默认闲时执行时间段等）。 */
  getUserPrefs(): Promise<UserPrefs> {
    return this.get<UserPrefs>("/api/v1/prefs")
  }
  /** 更新用户级偏好（浅合并；`idleWindow: null` 清除默认时段）。 */
  updateUserPrefs(patch: { idleWindow?: IdleWindow | null }): Promise<UserPrefs> {
    return this.rest("/api/v1/prefs", {
      method: "PATCH",
      headers: this.headers(),
      body: JSON.stringify(patch),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
      return (await res.json()) as UserPrefs
    })
  }

  // ---- 统一任务（定时/普通/闲时，REST /api/v1/tasks） ----
  /** 任务清单（可按类别/运行态过滤；返回顺序即清单顺序）。 */
  listTasks(query?: { kind?: TaskKind; state?: TaskQueueState }): Promise<Task[]> {
    const params = new URLSearchParams()
    if (query?.kind) params.set("kind", query.kind)
    if (query?.state) params.set("state", query.state)
    const qs = params.toString()
    return this.get<Task[]>(`/api/v1/tasks${qs ? `?${qs}` : ""}`)
  }
  getTask(id: string): Promise<Task> {
    return this.get<Task>(`/api/v1/tasks/${id}`)
  }
  /** 新建任务（kind=scheduled 需 schedule；kind=manual 缺省创建即入队，front=true 插队）。 */
  createTask(input: TaskCreateInput): Promise<Task> {
    return this.post<Task>("/api/v1/tasks", input)
  }
  updateTask(id: string, patch: TaskUpdateInput): Promise<Task> {
    return this.rest(`/api/v1/tasks/${id}`, {
      method: "PATCH",
      headers: this.headers(),
      body: JSON.stringify(patch),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
      return (await res.json()) as Task
    })
  }
  deleteTask(id: string): Promise<void> {
    return this.del<void>(`/api/v1/tasks/${id}`)
  }
  /** 手动执行：入队（front=true 置顶）。 */
  runTask(id: string, opts?: { front?: boolean }): Promise<TaskRunHandle> {
    return this.post<TaskRunHandle>(`/api/v1/tasks/${id}/run`, opts ?? {})
  }
  /** 把排队中的任务置顶。 */
  frontTask(id: string): Promise<TaskRunHandle> {
    return this.post<TaskRunHandle>(`/api/v1/tasks/${id}/front`, {})
  }
  /** 出队（取消排队中的任务，不终止运行中的）。 */
  dequeueTask(id: string): Promise<void> {
    return this.del<void>(`/api/v1/tasks/${id}/queue`)
  }
  /** 终止运行中的任务。 */
  stopTask(id: string): Promise<void> {
    return this.post<void>(`/api/v1/tasks/${id}/stop`, {})
  }
  /** 队列视图（额度/排队顺序/运行中）。 */
  taskQueue(): Promise<TaskQueueView> {
    return this.get<TaskQueueView>("/api/v1/tasks/queue")
  }
  /** 执行记录（新→旧；存于 task-runs/{taskId}/{时间}.json）。 */
  taskRuns(id: string, limit?: number): Promise<TaskRunRecord[]> {
    return this.get<TaskRunRecord[]>(`/api/v1/tasks/${id}/runs${limit === undefined ? "" : `?limit=${limit}`}`)
  }
  listTaskFiles(id: string): Promise<TaskFileEntry[]> {
    return this.get<TaskFileEntry[]>(`/api/v1/tasks/${id}/files`)
  }
  readTaskFile(id: string, path: string): Promise<{ path: string; content: string }> {
    return this.get<{ path: string; content: string }>(`/api/v1/tasks/${id}/files/content?path=${encodeURIComponent(path)}`)
  }
  writeTaskFile(id: string, path: string, content: string): Promise<TaskFileEntry> {
    return this.rest(`/api/v1/tasks/${id}/files/content`, {
      method: "PUT",
      headers: this.headers(),
      body: JSON.stringify({ path, content }),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
      return (await res.json()) as TaskFileEntry
    })
  }
  deleteTaskFile(id: string, path: string): Promise<void> {
    return this.del<void>(`/api/v1/tasks/${id}/files?path=${encodeURIComponent(path)}`)
  }
  listTools(): Promise<ToolInfo[]> {
    return this.requestRead<{ tools: ToolInfo[] }>("session.tool.get", {}).then((r) => r.tools)
  }
  /** 工具启停（REST PATCH /api/v1/tools）。 */
  setToolEnabled(name: string, enabled: boolean): Promise<void> {
    return this.rest("/api/v1/tools", {
      method: "PATCH",
      headers: this.headers(),
      body: JSON.stringify({ name, enabled }),
    }).then(async (res) => {
      if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
    })
  }

  listSessionFiles(sessionId: string): Promise<FileEntry[]> {
    return this.requestRead<{ files: FileEntry[] }>("session.files.list", { id: sessionId }).then((r) => r.files)
  }
  async readSessionFile(sessionId: string, path: string): Promise<string> {
    const q = new URLSearchParams({ path })
    return this.get<string>(`/api/v1/sessions/${sessionId}/files/content?${q}`)
  }
  async downloadSessionFile(sessionId: string, path: string): Promise<Blob | Uint8Array> {
    const q = new URLSearchParams({ path })
    const res = await this.rest(`/api/v1/sessions/${sessionId}/files/download?${q}`, {
      headers: this.headers(),
    })
    if (!res.ok) throw new Error(`HTTP ${res.status}`)
    const buf = new Uint8Array(await res.arrayBuffer())
    return typeof Blob !== "undefined" ? new Blob([buf]) : buf
  }

  /** 多选打包下载：返回 zip 归档字节（REST POST /files/download）。 */
  async downloadFilesZip(sessionId: string, paths: string[]): Promise<Blob | Uint8Array> {
    const res = await this.rest(`/api/v1/sessions/${sessionId}/files/download`, {
      method: "POST",
      headers: this.headers(),
      body: JSON.stringify({ paths }),
    })
    if (!res.ok) throw new Error(`HTTP ${res.status}: ${await res.text()}`)
    const buf = new Uint8Array(await res.arrayBuffer())
    return typeof Blob !== "undefined" ? new Blob([buf]) : buf
  }

  async uploadAttachment(sessionId: string, file: Blob | Uint8Array, name: string): Promise<AttachmentInfo> {
    const form = new FormData()
    let part: Blob
    if (file instanceof Blob) {
      part = file
    } else {
      const copy = new Uint8Array(file.byteLength)
      copy.set(file)
      part = new Blob([copy.buffer])
    }
    form.append("file", part, name)
    const res = await this.rest(`/api/v1/sessions/${sessionId}/attachments`, {
      method: "POST",
      headers: requestHeaders(this.token ?? null),
      body: form,
    })
    if (!res.ok) throw new Error(`HTTP ${res.status}`)
    return res.json() as Promise<AttachmentInfo>
  }

  /** 是否会自动重连（主动关闭（登录/登出/换令牌）为 false）。 */
  private autoReconnecting(): boolean {
    return !this.manualClose
  }

  /**
   * 单 HTTP 一站式对话（REST `/api/v1/chat`，DESIGN「REST HTTP（同步通道）」）：一次请求完成
   * 「建会话（sessionId 缺省自动创建，name 可选命名）→ 执行任务 → 返回最终回复」，无需 WS 连接，
   * 适合服务端/脚本等同步集成场景；返回 sessionId 供后续请求续聊（多轮上下文延续）。
   * autoApprove：审批姿态显式控制——true 需审批工具自动通过（含服务模式）、false 无交互通道下
   * 直接拒绝（不空等超时）、缺省通道默认姿态（本地自动通过/服务模式拒绝）。
   * env：浏览器本地环境变量，随请求临时注入，服务端不持久化。同步阻塞至任务完成。
   */
  chat(
    prompt: string,
    opts: { sessionId?: string; name?: string; autoApprove?: boolean; env?: Record<string, string | null>; messageId?: string } = {},
  ): Promise<{ sessionId: string; message: { id: string; content: string; createdAt: number } | null; error?: string }> {
    return this.post("/api/v1/chat", { prompt, ...opts })
  }

  /**
   * 发送消息（WebSocket 通道）。任务经 WS `session.prompt` 发起，流式输出由 WS 事件推送
   * （event.message.delta/reasoning、event.tool.call/result、event.approval.request、
   * event.task.done/error）转换为 ChatChunk 迭代返回。
   * env：浏览器本地环境变量，随请求临时注入，服务端不持久化。
   * messageId：客户端生成的消息 id（撤回/反馈定位用）；不传由服务端生成。
   * signal：中止时结束迭代（调用方应同时 cancelTask 停止服务端任务）。
   * queue：会话正在运行时的姿态（默认 true = 排队等当前任务结束，与 Web UI 排队发送同语义）；
   *   `queue: false` 时拒绝并报 `already_running`（调用方自行处理）；`queueFront: true` = 中断插入
   *   （插队首并取消当前任务，其收尾后立即执行）。排队受理时迭代立即以 "done" 结束（本条尚未产生事件），
   *   真正的执行经新一次任务流（event.task.start）/ 快照呈现。
   *
   * 断线恢复（状态一致性）：WS 断开时迭代**挂起**（不抛错），等待自动重连后按
   * 事件 seq 向服务端请求重放离线期间错过的日志事件（sync.request），事件流无缝
   * 续上；任务未确认接收时先以状态快照判定（运行中 → 恢复，已跑完 → 从存储合成
   * 收尾，未开始 → 补发）；日志缺口（缓冲溢出）走全量重同步（resume 重置 + 存储内容）。
   */
  async *sendPrompt(
    sessionId: string,
    prompt: string,
    opts?: { attachments?: AttachmentInput[]; env?: Record<string, string>; messageId?: string; signal?: AbortSignal; interactionMode?: "none" | "multi_turn" | "realtime"; stream?: boolean; queue?: boolean; queueFront?: boolean },
  ): AsyncIterable<ChatChunk> {
    const queue: ChatChunk[] = []
    const waiters: Array<() => void> = []
    let finished = false
    let fail: Error | null = null
    let suspended = false
    let resuming = false
    let resyncing = false
    let held: AgentEvent[] = []
    let accepted = false
    let promptSent = false
    /** 任务受理时刻：核对「服务端是否仍在运行」的宽限窗口基准（排除受理后引擎尚未登记运行态的起跑竞态）。 */
    let acceptedAt = 0
    /** 受理后的宽限窗口（毫秒）：窗口内不据快照判定任务已结束（客户端选项可调，测试用短窗口）。 */
    const settleMs = this.acceptSettleMs
    const wake = () => waiters.shift()?.()
    const push = (c: ChatChunk | null) => {
      if (!c) return
      queue.push(c)
      wake()
    }
    const markRunning = () => {
      if (!this.snapshot.running.includes(sessionId)) this.snapshot.running.push(sessionId)
    }
    const processEvent = (ev: AgentEvent) => {
      if (ev.sessionId !== sessionId) return
      if (resyncing) {
        held.push(ev)
        return
      }
      push(wsEventToChunk(ev))
      if (ev.type === "event.task.done" || ev.type === "event.task.error") {
        finished = true
        wake()
      }
    }
    const unsub = this.onEvent(processEvent)
    // WS 断开：挂起等待自动重连（不会自动重连的关闭 → 流中断报错）
    const statusUnsub = this.onStatusChange((status) => {
      if (status === "disconnected") {
        if (!this.autoReconnecting()) {
          fail = new Error("WS 连接已关闭，流式输出中断")
          wake()
          return
        }
        suspended = true
      } else if (status === "connected" && suspended) {
        suspended = false
        void resume()
      }
    })
    const onAbort = () => {
      fail = new Error("aborted")
      wake()
    }
    if (opts?.signal?.aborted) onAbort()
    else opts?.signal?.addEventListener("abort", onAbort, { once: true })

    const sendPromptReq = async (resend = false): Promise<void> => {
      promptSent = true
      try {
        const reply = await this.request<{ queued?: boolean; item?: QueuedPrompt; position?: number } | undefined>("session.prompt", {
          id: sessionId,
          prompt,
          attachments: opts?.attachments?.map((a) => ({ ...a, data: a.data ? Array.from(a.data) : undefined })),
          env: opts?.env,
          messageId: opts?.messageId,
          interactionMode: opts?.interactionMode,
          stream: opts?.stream,
          ...(opts?.queue === false ? { queue: false } : {}),
          ...(opts?.queueFront ? { queue: true, queueFront: true } : {}),
        })
        // 排队受理：本条不发起任务（当前任务仍在跑），事件属于“先前那一轮”，不得记到本迭代上——
        // 以 queued + done 收尾：调用方据此知道「已排队、不是马上跑」，而队列条目由
        // event.queue.update / 快照展示；执行时另起一条任务流
        if (reply?.queued === true) {
          accepted = true
          acceptedAt = Date.now()
          push({ kind: "queued", queueItem: reply.item })
          push({ kind: "done" })
          finished = true
          wake()
          return
        }
        accepted = true
        acceptedAt = Date.now()
        markRunning()
      } catch (e) {
        // 任务已在运行（重连补发/并发）：以协议错误码判定（不再依赖服务端错误文案正则——跨包隐式契约，
        // 改文案即静默破坏恢复）。仅**补发**时视为已接受（原请求已被服务端受理、确认帧丢失）；
        // 首次发送遇已有任务则如实上抛——另一处的任务在跑，本次输入未被受理，静默当作已接受
        // 会让用户消息凭空消失（前端已上屏、模型从未看到）
        if ((e as Error & { code?: string }).code === "already_running") {
          if (!resend) throw e
          accepted = true
          acceptedAt = Date.now()
          return
        }
        throw e
      }
    }

    /** 本轮用户消息在存储消息中的下标（-1=未落盘/找不到）：本轮内容区间的起点。 */
    const turnStart = (msgs: Array<{ role?: string; id?: string; content?: unknown }>): number => {
      const msgId = opts?.messageId
      return msgId
        ? msgs.findIndex((m) => m.role === "user" && m.id === msgId)
        : msgs.findLastIndex((m) => m.role === "user" && m.content === prompt)
    }

    /** 快任务在离线期间跑完：从存储合成最终内容（resume 重置后重建，不重复渲染）。 */
    const finishOffline = async (): Promise<boolean> => {
      const session = await this.request<{ session: SessionDetail }>("session.get", { id: sessionId })
      const msgs = session?.session?.messages ?? []
      const idx = turnStart(msgs)
      if (idx < 0) return false
      const after = msgs.slice(idx + 1)
      if (!after.length) return false // 无后续消息：任务从未开始
      push({ kind: "resume" })
      const last = after.filter((m) => m.role === "assistant" && m.content).at(-1)
      if (last) push({ kind: "text", text: last.content, messageId: last.id })
      else {
        // 无助手正文：本轮在产出前被打断（服务进程中断后由服务端启动时补写了中断说明）或只留下引擎提示——
        // 把说明作为本轮内容展示，不留「问了没回、界面空白」的悬念
        const note = after.filter((m) => m.role === "user" && m.engineNote).at(-1)
        if (note) push({ kind: "text", text: String(note.content ?? ""), messageId: note.id })
      }
      push({ kind: "done" })
      finished = true
      wake()
      // 本路径不经 syncEvents：后台收敛 seq 基线（防下次断线恢复重复重放旧区间）
      void this.syncEvents(this.lastSeq).then((r) => {
        this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
      }).catch(() => {})
      return true
    }

    /** 日志缺口（overrun）：全量重同步——resume 重置后按**本轮区间**恢复已持久化内容，继续实时流。
     *  标记 reloadHistory：缺口期间的结构化事件（工具卡/子会话容器/待决交互）已丢失且不可重放，
     *  前端据此重读消息列表并重建待决交互卡（否则卡片永不出现、任务干等到超时）。 */
    const resyncOverrun = async (): Promise<void> => {
      const session = await this.request<{ session: SessionDetail }>("session.get", { id: sessionId })
      const msgs = session?.session?.messages ?? []
      push({ kind: "resume", reloadHistory: true })
      // 只取本轮（当前用户消息之后）的内容：不过滤会把上一轮回答当成本轮在途文本回填（内容重复/错乱）
      const idx = turnStart(msgs)
      const last = idx >= 0 ? msgs.slice(idx + 1).filter((m) => m.role === "assistant" && m.content).at(-1) : undefined
      if (last) push({ kind: "text", text: last.content, messageId: last.id })
      if (!this.snapshot.running.includes(sessionId)) {
        push({ kind: "done" })
        finished = true
        wake()
      }
    }

    /** 重连恢复：判定任务状态 → 补发/合成收尾 → 按 seq 重放离线事件。 */
    const resume = async (): Promise<void> => {
      if (resuming || finished) return
      resuming = true
      try {
        // 1) 任务未确认接收：以状态快照判定（运行中 → 恢复；已跑完 → 合成收尾；未开始 → 补发）
        if (!accepted) {
          const snap = await this.requestSnapshot()
          if (snap.running.includes(sessionId)) {
            accepted = true
            acceptedAt = Date.now()
            markRunning()
          } else if (promptSent && (await finishOffline())) {
            return
          }
        }
        if (!accepted) {
          await sendPromptReq(true) // 补发（原请求在断线时丢失；仅在补发路径容忍 already_running）
        } else if (promptSent && !finished && Date.now() - acceptedAt > settleMs) {
          // 已受理的任务：核对服务端是否仍在运行——不在运行说明任务已经结束（离线期间跑完、被别处取消，
          // 或服务进程中断后在启动时补了中断说明）。无此核对时，服务端已无该任务而前端仍显示运行中，
          // 要等空闲看门狗超时才收场
          const snap = await this.requestSnapshot()
          if (!snap.running.includes(sessionId)) {
            if (await finishOffline()) return
            // 服务端已无此任务、存储里也没有任何产出（落盘前被取消/进程中断）：合成收尾并如实说明
            push({ kind: "resume" })
            push({ kind: "text", text: "该任务已结束（服务端已无运行中的任务），但没有留下任何输出——任务可能在产出前被取消，或服务进程曾被中断。", messageId: "" })
            push({ kind: "done" })
            finished = true
            wake()
            return
          }
        }
        // 2) 同步：重放离线期间错过的日志事件；缺口（overrun）走全量重同步
        resyncing = true
        const r = await this.syncEvents(this.lastSeq)
        resyncing = false
        const live = held
        held = []
        if (r.overrun) {
          // overrun 分支不分发日志事件（全量重同步）：直接收敛基线，防下次恢复重复判定缺口
          this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
          await resyncOverrun()
          if (!finished) {
            for (const ev of live) processEvent(ev) // 重放范围外的新事件继续
          }
          return
        }
        // 重放事件经 dispatchEvent 分发：sendPrompt 的 chunk 通道与全局 onEvent 订阅者
        // （前端审批/选择/工具卡片渲染）都收到——离线期间的交互卡片重连后可恢复
        for (const ev of r.events) this.dispatchEvent(ev)
        // 分发后收敛 seq 基线：缺口后方「无新事件」窗口内 lastSeq 停留在断线前的滞后值，
        // 下次断线恢复会重复重放旧区间（含旧 task.done 截断新任务流）；并发 resume 的重复
        // 事件也由 dispatchEvent 的 seq 去重过滤（重放事件已在此前分发推进过 lastSeq）
        this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
        if (finished) return
        // 重放应答窗口内到达的实时事件全部补入 chunk 通道：与重放重叠的部分已被 seq 去重
        // （dispatchEvent 先于此且 lastSeq 已被实时到达推进），不由此补上会丢该窗口内的文本
        for (const ev of live) processEvent(ev)
      } catch (e) {
        // 恢复过程中连接再次断开：挂起等待下一次重连
        if (this.autoReconnecting() && !this.isConnected()) {
          suspended = true
          return
        }
        fail = new Error(String((e as Error).message || e))
        wake()
      } finally {
        resuming = false
      }
    }

    try {
      await this.connect()
      // 首次请求：断线时请求失败不立即报错，转入挂起等待重连恢复
      await sendPromptReq().catch((e) => {
        if (!this.autoReconnecting() || this.isConnected()) throw e
        suspended = true
      })
      for (;;) {
        if (queue.length) {
          const c = queue.shift()!
          yield c
          if (c.kind === "done" || c.kind === "error") return
          continue
        }
        if (finished) return
        // 失败仅在任务未完成时抛出（done/error 已入队则正常结束）
        if (fail) throw fail
        await new Promise<void>((resolve) => waiters.push(resolve))
      }
    } finally {
      unsub()
      statusUnsub()
      opts?.signal?.removeEventListener("abort", onAbort)
    }
  }

  /** 运行中会话附加快照（session.attach，DESIGN「运行中会话恢复」）：running=false 表示未运行。 */
  attachSession(sessionId: string): Promise<AttachSnapshot> {
    return this.request<AttachSnapshot>("session.attach", { id: sessionId })
  }

  /**
   * 附加到运行中会话的实时流（页面刷新/切换恢复，DESIGN「运行中会话恢复」）：
   * 与 sendPrompt 同构的 ChatChunk 迭代（text/reasoning/session_start/done/error），但不发起任务——
   * 订阅就位后请求 attach 快照（在途文本/推理作为种子 chunk 先行，快照反映到其 lastSeq 为止），
   * 按 seq 重放快照之后的事件（与断线恢复同一套机制），此后实时续流直到任务结束。
   * WS 断开时挂起，重连后重新附加（resume 重置渲染态 + 新快照重播种，防内容重复）；
   * 任务已在附加前结束（running=false，附加竞态）时立即结束迭代（视图由存储恢复兜底）。
   * signal：中止时结束迭代（调用方应同时 cancelTask 停止服务端任务）。
   */
  async *attachStream(sessionId: string, opts?: { signal?: AbortSignal }): AsyncIterable<ChatChunk> {
    const queue: ChatChunk[] = []
    const waiters: Array<() => void> = []
    let finished = false
    let fail: Error | null = null
    let suspended = false
    let resuming = false
    let held: AgentEvent[] = []
    let attached = false // 首次附加完成标记（重附先发 resume 重置渲染态）
    const wake = () => waiters.shift()?.()
    const push = (c: ChatChunk | null) => {
      if (!c) return
      queue.push(c)
      wake()
    }
    const processEvent = (ev: AgentEvent) => {
      if (ev.sessionId !== sessionId) return
      if (resuming) {
        held.push(ev)
        return
      }
      push(wsEventToChunk(ev))
      if (ev.type === "event.task.done" || ev.type === "event.task.error") {
        finished = true
        wake()
      }
    }
    const unsub = this.onEvent(processEvent)
    const statusUnsub = this.onStatusChange((status) => {
      if (status === "disconnected") {
        if (!this.autoReconnecting()) {
          fail = new Error("WS 连接已关闭，附加流中断")
          wake()
          return
        }
        suspended = true
      } else if (status === "connected" && suspended) {
        suspended = false
        void resume()
      }
    })
    const onAbort = () => {
      fail = new Error("aborted")
      wake()
    }
    if (opts?.signal?.aborted) onAbort()
    else opts?.signal?.addEventListener("abort", onAbort, { once: true })

    /** 附加/重附：快照（在途文本种子）→ seq 缺口重放 → 实时续流。 */
    const resume = async (): Promise<void> => {
      if (resuming || finished) return
      resuming = true
      try {
        const snap = await this.attachSession(sessionId)
        if (!snap.running) {
          // 任务已在离线期间结束（或本轮在附加前刚好收尾）：从存储补回本轮内容。
          // 重附时上面已发过 resume（前端据其清空在途累积），此处不补则整段回答从界面上消失
          // ——存储里有、页面空白，只能刷新才见（与 sendPrompt 的 finishOffline 同一兜底，
          // 此前附加路径缺这一环）。
          if (attached) push({ kind: "resume", reloadHistory: true })
          finished = true
          wake()
          return
        }
        if (attached) push({ kind: "resume" })
        attached = true
        // 种子 chunk：在途推理先于正文（渲染顺序：推理块 prepend 于正文气泡）；subSession 标记路由到子会话容器
        const sub = snap.stream?.subSession === true ? { subSession: true as const } : {}
        const runId = snap.stream?.subSessionId ? { subSessionId: snap.stream.subSessionId } : {}
        if (snap.stream?.reasoning) push({ kind: "reasoning", text: snap.stream.reasoning, ...sub, ...runId })
        if (snap.stream?.text) push({ kind: "text", text: snap.stream.text, messageId: snap.stream.messageId, ...sub, ...runId })
        // 快照之后（订阅/请求期间到达）的事件按 seq 重放补入
        const r = await this.syncEvents(Number(snap.lastSeq ?? 0))
        const live = held
        held = []
        if (r.overrun) {
          // 日志缺口（离线过久，缓冲溢出）：缺口期间的结构化事件不可重放，但任务仍在跑——
          // 不能就此结束附加（界面会停在进行到一半的旧内容上，而服务端还在推进）。
          // 改为全量重同步：重读消息列表（已落盘部分）+ 重新播种在途文本，随后继续实时续流。
          this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
          push({ kind: "resume", reloadHistory: true })
          if (snap.stream?.reasoning) push({ kind: "reasoning", text: snap.stream.reasoning, ...sub, ...runId })
          if (snap.stream?.text) push({ kind: "text", text: snap.stream.text, messageId: snap.stream.messageId, ...sub, ...runId })
          for (const ev of live) processEvent(ev)
          return
        }
        for (const ev of r.events) this.dispatchEvent(ev)
        this.lastSeq = Math.max(this.lastSeq, r.lastSeq)
        if (finished) return
        // 订阅期间到达的全部补入 chunk 通道：与重放重叠的部分已被 seq 去重（dispatchEvent 先于此），
        // 不由此补上会丢文本（重放应答窗口内到达的 delta 既不在重放推送里、也被 drain 条件丢弃）
        for (const ev of live) processEvent(ev)
      } catch (e) {
        // 恢复过程中连接再次断开：挂起等待下一次重连
        if (this.autoReconnecting() && !this.isConnected()) {
          suspended = true
          return
        }
        fail = new Error(String((e as Error).message || e))
        wake()
      } finally {
        resuming = false
      }
    }

    try {
      await this.connect()
      await resume()
      for (;;) {
        if (queue.length) {
          const c = queue.shift()!
          yield c
          if (c.kind === "done" || c.kind === "error") return
          continue
        }
        if (finished) return
        if (fail) throw fail
        await new Promise<void>((resolve) => waiters.push(resolve))
      }
    } finally {
      unsub()
      statusUnsub()
      opts?.signal?.removeEventListener("abort", onAbort)
    }
  }
}

/**
 * WS 事件 → ChatChunk 转换（sendPrompt 内部使用；导出便于单测）。
 * 字段对齐原 SSE toChatChunk 契约（SDK/前端消费 ChatChunk）。
 */
export function wsEventToChunk(ev: AgentEvent): ChatChunk | null {
  const p = ev.payload
  // 子会话运行过程事件透传标记：reasoning/工具/审批事件与主循环共用，前端据此识别渲染到子会话容器
  const sub = p.subSession === true ? { subSession: true as const } : {}
  const runId = typeof p.subSessionId === "string" ? { subSessionId: p.subSessionId } : {}
  switch (ev.type) {
    case "event.subsession.start":
      return {
        kind: "subsession_start",
        subSession: true,
        subSessionId: String(p.runId ?? ""),
        subSessionMeta: {
          agents: Array.isArray(p.agents) ? p.agents.map(String) : [],
          input: String(p.input ?? ""),
          ...(typeof p.subsession === "string" && p.subsession ? { subsession: p.subsession } : {}),
          ...(typeof p.model === "string" && p.model ? { model: p.model } : {}),
        },
      }
    case "event.subsession.done":
      return {
        kind: "subsession_done",
        subSession: true,
        subSessionId: String(p.runId ?? ""),
        // 异常/取消路径：output 为空时携带 error 说明（前端折叠容器显示中断原因）
        subSessionMeta: {
          agents: Array.isArray(p.agents) ? p.agents.map(String) : [],
          output: String((p.output as string) || (p.error ? `（已中断: ${String(p.error)}）` : "")),
          ...(typeof p.subsession === "string" && p.subsession ? { subsession: p.subsession } : {}),
        },
      }
    case "event.message.delta": {
      const chunk: ChatChunk = { kind: "text", text: String(p.text ?? ""), messageId: p.messageId as string | undefined }
      // 子会话运行过程标记透传（前端据此分段显示子会话输出）
      if (p.subSession === true) chunk.subSession = true
      if (typeof p.subSessionId === "string") chunk.subSessionId = p.subSessionId
      return chunk
    }
    case "event.message.reasoning":
      return { kind: "reasoning", text: String(p.text ?? ""), ...sub, ...runId }
    case "event.tool.call":
      return {
        kind: "tool_call",
        toolCall: { id: String(p.toolCallId ?? ""), name: String(p.name ?? ""), arguments: (p.arguments as Record<string, unknown>) || {} },
        ...sub,
        ...runId,
      }
    case "event.tool.result":
      return {
        kind: "tool_result",
        toolCall: { id: String(p.toolCallId ?? ""), name: String(p.name ?? ""), arguments: {} },
        output: String(p.output ?? ""),
        blocks: (p.blocks as ContentBlock[] | undefined) ?? undefined,
        ...sub,
        ...runId,
      }
    case "event.approval.request":
      return { kind: "approval", approval: { toolCallId: String(p.toolCallId ?? ""), retries: Number(p.retries ?? 0), tool: String(p.tool ?? "") }, ...sub, ...runId }
    case "event.task.done":
      return { kind: "done" }
    case "event.task.error":
      return { kind: "error", error: String(p.error ?? "unknown error") }
    case "event.model.error":
      // 模型服务异常（引擎将自动重试）：非终态瞬时提示，任务继续
      return {
        kind: "model_error",
        error: String(p.error ?? "模型服务异常"),
        retry: typeof p.retry === "number" ? p.retry : undefined,
        maxRetry: typeof p.maxRetry === "number" ? p.maxRetry : undefined,
      }
    default:
      return null
  }
}

