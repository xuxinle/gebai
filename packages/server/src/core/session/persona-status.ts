/**
 * 拟人模式运行态快照：把**散在各处的事实**汇成一份可读视图。
 *
 * ## 为什么必须在服务端聚合，而不是让前端自己拼
 *
 * 「它到底在不在干活」这个问题横跨五个来源：
 *
 * | 事实 | 在哪 | 只看它会漏掉什么 |
 * |---|---|---|
 * | 有哪些人格/分身 | `PersonaCatalog`（定义 + 动态 driver） | 定义存在 ≠ 有会话 ↔ 跑过 |
 * | 在跑什么/排了多少 | `PersonaRuntime.allStates()`（调度器） | 调度器惰性创建——没事件就没条目 |
 * | 事件从哪儿来 | `EventSourceManager.state()` | 源未启动时计数器全是 0，看起来像「没收到」 |
 * | 渠道入站计数 | `ChannelInputBridge.allStats()` | unrouted 持续涨 = 订阅配错，而不是渠道坏了 |
 * | 出站凭据可用性 | `PersonaCredentials.status()` | 没凭据时人格「不回消息」而日志全绿 |
 *
 * 分散到前端拼，必然出现「一处判对、另一处漏判」，而且每加一个来源就要改前端。
 * 这里统一算好：**路由与界面都只读这一个形状**。
 *
 * ## 刻意不返回的东西
 *
 * - 令牌明文（只给「可用/不可用 + 到期时刻」）
 * - 事件正文（快照是运维视图；正文属会话记录，且有隐私面）
 */

import type { PersonaRuntime, PersonaCatalog, EventSourceManager, PersonaCredentials, DriverRegistry } from "@gebai/persona"
import type { InputCounters } from "@gebai/channels"
import type { WorkerTaskBook, WorkerTaskRecord as WorkerTaskRecordView } from "./worker-tools"

/** 单个分身的运行态（定义 + 调度 + 会话）。 */
export interface PersonaDriverView {
  id: string
  focus: string
  subscriptions: string[]
  /** static=写在人格定义里（权威）；dynamic=模型自己开的。 */
  origin: "static" | "dynamic"
  /** 动态创建的理由（审计线索）。 */
  reason?: string
  maxConcurrent?: number
  /**
   * 该分身声明的定时任务（`DriverDef.schedules`）。
   *
   * 为何要在面板里看得到：定时任务的失败形态是**静默**的（订阅没盖、源没通电、
   * 表达式永不触发），而它们都不报错。没有这一行，「配了定时但没动静」只能靠等。
   */
  schedules?: Array<{ id: string; cron: string; description?: string; timezone?: string; misfire?: "skip" | "run" }>
  /** 是否已有调度器条目（= 至少发生过一次投递/被显式上线）。 */
  active: boolean
  running: number
  queued: number
  accepted: number
  deduped: number
  overflowed: number
  failed: number
  /** 该分身的常驻会话（未解析时为 null）。 */
  sessionId: string | null
  /** 该会话此刻是否真的在跑任务（引擎视角，比调度计数更可信）。 */
  sessionRunning: boolean
  /**
   * 该分身的出站目标（来自 `GEBAI_PERSONA_<ID>` 数组里的 channels/chats）。
   *
   * 为何要露出来：“它能发到哪个群”是部署方最常搞错的一项（尤其实例名引用），
   * 而错误形态是**静默**的——模型不去发那个群，就永远没报错。
   */
  outputs?: Array<{ channel: string; address: string; label?: string; default?: boolean }>
  /** 会话映射规则条数（0 = 一个常驻上下文）。 */
  sessionMapRules?: number
}

export interface PersonaView {
  id: string
  name: string
  role: string
  description?: string
  drivers: PersonaDriverView[]
}

export interface PersonaSourceView {
  name: string
  channel: string
  description: string
  enabled: boolean
  started: boolean
  error?: string
  stats: { emitted: number; accepted: number; unattended: number; duplicate: number; overflow: number; unavailable: number }
}

/** 派出去的活（快照里的概览；结论正文属 driver 会话，不在这里重复）。 */
export interface PersonaWorkerView {
  runId: string
  personaId: string
  driverId: string
  status: string
  label?: string
  /** 任务摘要（前 60 字，够辨认即可）。 */
  task: string
  startedAt: number
  elapsedMs: number
}

/** 运行态快照（`GET /api/v1/persona/state` 的形状）。 */
export interface PersonaStateSnapshot {
  enabled: boolean
  generatedAt: number
  personas: PersonaView[]
  sources: PersonaSourceView[]
  /** 事件源加载/启动失败（`{name: reason}`）。 */
  sourceErrors: Record<string, string>
  /** 渠道入站计数（按渠道名）。 */
  channelInput: Record<string, InputCounters>
  /**
   * 渠道自身的启停状态（含**启动失败原因**）。
   *
   * 为何要进这份快照：渠道启动失败（如与已启用的会话机器人同 AppID 而互踢）时，
   * 错误只落在 `channels_list` 工具输出与启动日志里——模型看得见、**人看不见**。
   * 而“人格不回话”的第一嫌疑就是“渠道没起来”，面板必须自己能回答。
   *
   * `undefined` = 该宿主未注入渠道注册表（不是错误，只是不可观测）。
   */
  channelState?: Array<{
    name: string
    description: string
    enabled: boolean
    started: boolean
    /** 启动/加载失败原因（有值 = 该渠道不可用）。 */
    error?: string
    /** 是否已建立入站长连接。 */
    listening?: boolean
  }>
  /** 派出去的活（最近的在前，最多 20 条）。 */
  workers: PersonaWorkerView[]
  /** 出站凭据（不含令牌明文）。 */
  credentials: { ready: boolean; state: string; message: string; remainingMs?: number; needsAuth: boolean } | null
  /**
   * 记忆（册府）观测。
   *
   * 为何要能看到它：自动学习是**静默的**——它不写在聊天里。
   * 没有这个段，可观测性就是零：
   * - 用户不知道它到底学没学（“不写”与“写了但错了”看起来一样）
   * - 待确认条目一直积着没人处理，知识库慢慢变成一湖未审核的推断
   *
   * `null` = 该部署未接册府（不是错误）。
   *
   * `running:false` 是一个**常见且正常**的状态：探测是只读的（不拉起进程），
   * 而册府只在真用到时才被工具懒启动。所以面板要说「没在跑」而不是“读不到”，
   * 更不能把未启动当成空库（计数此时是“没问过”，不是 0）。
   */
  memory?: {
    /** 册府此刻是否在跑（控制通道可达）。false = 本次探测没有启动任何进程。 */
    running: boolean
    /** 库文件路径：运行中取桥函数回报的权威值，未运行取配置推导值（不保证存在）。 */
    dbPath: string
    /** 只有 running=true 才带（未运行时“没问过”）。 */
    stats?: {
      /** 词条总数 / 册数。 */
      entries: number
      categories: number
      /** 置信度分布。 */
      verified: number
      inferred: number
      stale: number
      /** 待人确认的条数（自动学习的产物堆在这里）。 */
      needsReview: number
    }
  } | null
  /** 汇总计数（一眼看全貌）。 */
  totals: { drivers: number; activeDrivers: number; running: number; queued: number; failed: number; workersRunning: number }
}

export interface PersonaStatusDeps {
  catalog: PersonaCatalog
  runtime: PersonaRuntime
  drivers: DriverRegistry
  sources?: EventSourceManager | null
  credentials?: PersonaCredentials | null
  /** 派活账本（未注入时不展示 worker 段）。 */
  workers?: WorkerTaskBook | null
  channelInput?: () => Record<string, InputCounters>
  /** 渠道注册表状态（未注入时不展示渠道段）。 */
  channelState?: () => Array<{
    name: string
    description: string
    enabled: boolean
    started: boolean
    error?: string
    listening?: boolean
  }>
  /**
   * 册府统计**只读探测**（未接册府时不传）。
   *
   * 契约带 `running` 而不是只给计数：探测方（控制器）刻意不拉起进程，
   * 所以“没在跑”是个合法结果，必须能表达。“已经跑着”则顺手带回计数。
   */
  memoryProbe?: () => Promise<{
    running: boolean
    dbPath: string
    stats?: { entries: number; categories: number; verified: number; inferred: number; stale: number; needs_review: number; db_path: string }
  } | null>
  /** 会话是否在跑（引擎 `isRunning`）：比调度器计数更早/更准地反映「正在干活」。 */
  sessionRunning: (sessionId: string) => boolean
}

/**
 * 组装快照。
 *
 * 会话 id 取自 `runtime.bindings()`（driverKey → sessionId 的已知映射）：
 * 未解析过会话的 driver 显示 `null`——那正是「它还没接过任何事件」的可见信号，
 * 不该编一个 id 出来。
 */
export async function collectPersonaState(deps: PersonaStatusDeps): Promise<PersonaStateSnapshot> {
  const sessions = new Map<string, string>()
  for (const b of driverSessions(deps.runtime)) sessions.set(`${b.personaId}/${b.driverId}`, b.sessionId)

  const personas: PersonaView[] = deps.catalog.all().map((p) => {
    const st = new Map(deps.runtime.personaStates(p.id).map((s) => [s.driverId, s]))
    const drivers: PersonaDriverView[] = deps.catalog.drivers(p.id).map((d) => {
      const rec = deps.drivers.get(p.id, d.id)
      const s = st.get(d.id)
      const sessionId = sessions.get(`${p.id}/${d.id}`) ?? null
      return {
        id: d.id,
        focus: d.focus,
        subscriptions: [...d.subscriptions],
        origin: rec?.origin ?? "static",
        ...(rec?.reason ? { reason: rec.reason } : {}),
        ...(d.maxConcurrent !== undefined ? { maxConcurrent: d.maxConcurrent } : {}),
        ...(d.outputs?.length
          ? {
              outputs: d.outputs.map((o) => ({
                channel: o.channel,
                address: o.address,
                ...(o.label ? { label: o.label } : {}),
                ...(o.default ? { default: true } : {}),
              })),
            }
          : {}),
        ...(d.sessionMap?.length ? { sessionMapRules: d.sessionMap.length } : {}),
        ...(d.schedules?.length
          ? {
              schedules: d.schedules.map((s) => ({
                id: s.id,
                cron: s.cron,
                ...(s.description ? { description: s.description } : {}),
                ...(s.timezone ? { timezone: s.timezone } : {}),
                ...(s.misfire ? { misfire: s.misfire } : {}),
              })),
            }
          : {}),
        active: s !== undefined,
        running: s?.runningSessions ?? 0,
        queued: s?.queued ?? 0,
        accepted: s?.accepted ?? 0,
        deduped: s?.deduped ?? 0,
        overflowed: s?.overflowed ?? 0,
        failed: s?.failed ?? 0,
        sessionId,
        sessionRunning: sessionId ? safeCall(() => deps.sessionRunning(sessionId), false) : false,
      }
    })
    return {
      id: p.id,
      name: p.name,
      role: p.role,
      ...(p.description ? { description: p.description } : {}),
      drivers,
    }
  })

  const sources: PersonaSourceView[] = (deps.sources?.state() ?? []).map((s) => ({
    name: s.name,
    channel: s.channel,
    description: s.description,
    enabled: s.enabled,
    started: s.started,
    ...(s.error ? { error: s.error } : {}),
    stats: s.stats,
  }))

  let credentials: PersonaStateSnapshot["credentials"] = null
  if (deps.credentials) {
    try {
      const c = await deps.credentials.status()
      credentials = {
        ready: c.ready,
        state: c.state,
        message: c.message,
        ...(c.remainingMs !== undefined ? { remainingMs: c.remainingMs } : {}),
        needsAuth: c.needsAuth,
      }
    } catch (err) {
      // 拿不到状态本身也是信息：如实说「不可用」，不要显示成 ready
      credentials = { ready: false, state: "error", message: String((err as Error)?.message || err), needsAuth: false }
    }
  }

  const allDrivers = personas.flatMap((p) => p.drivers)

  // 派出去的活：账本里是**全部会话**的，快照只给最近的 20 条概览
  // （这是部署者看的面，不是 driver 的 worker_list——后者按会话隔离）
  const workers: PersonaWorkerView[] = []
  if (deps.workers) {
    try {
      const all = collectWorkers(deps.workers)
      for (const w of all.slice(0, 20)) {
        workers.push({
          runId: w.runId,
          personaId: w.personaId,
          driverId: w.driverId,
          status: w.status,
          ...(w.label ? { label: w.label } : {}),
          task: w.task.slice(0, 60),
          startedAt: w.startedAt,
          elapsedMs: Date.now() - w.startedAt,
        })
      }
    } catch {
      /* 账本不可读不影响其余快照 */
    }
  }

  return {
    enabled: true,
    generatedAt: Date.now(),
    personas,
    sources,
    sourceErrors: deps.sources?.loadErrors() ?? {},
    channelInput: deps.channelInput?.() ?? {},
    // 渠道启停与失败原因：与 channelInput（计数）互补——那个说“收到了多少”，
    // 这个说“到底起没起来”。渠道撞车/缺凭据时只有它能给出原因。
    channelState: deps.channelState ? safeCall(() => deps.channelState!(), []) : undefined,
    workers,
    credentials,
    // 册府：只读探测（不拉起进程），失败就当未接——不能因为它拖垮整个状态快照
    memory: await (async () => {
      if (!deps.memoryProbe) return null
      try {
        const p = await deps.memoryProbe()
        if (!p) return null
        const s = p.stats
        return {
          running: p.running,
          dbPath: s?.db_path || p.dbPath,
          ...(s
            ? {
                stats: {
                  entries: s.entries,
                  categories: s.categories,
                  verified: s.verified,
                  inferred: s.inferred,
                  stale: s.stale,
                  needsReview: s.needs_review,
                },
              }
            : {}),
        }
      } catch {
        return null
      }
    })(),
    totals: {
      drivers: allDrivers.length,
      activeDrivers: allDrivers.filter((d) => d.active).length,
      running: allDrivers.filter((d) => d.sessionRunning).length,
      queued: allDrivers.reduce((n, d) => n + d.queued, 0),
      failed: allDrivers.reduce((n, d) => n + d.failed, 0),
      workersRunning: workers.filter((w) => w.status === "running").length,
    },
  }
}

/**
 * 账本全量视图（防呆：测试替身可能没有 `listByDriver`/`all`）。
 *
 * 为何按会话逐个拉而不是直接读 Map：账本的公开面就是「按 driver 会话查」（模型侧用法）。
 * 部署面板需要全量，但为它单独开一个遍历接口不值得——账本有界（keep 50）。
 */
function collectWorkers(book: WorkerTaskBook): WorkerTaskRecordView[] {
  const seen = new Map<string, WorkerTaskRecordView>()
  const probe = book as unknown as { all?: () => WorkerTaskRecordView[] }
  if (typeof probe.all === "function") {
    for (const w of probe.all()) seen.set(w.runId, w)
  } else {
    // 替身只实现 listByDriver：无法枚举会话时退化为空（快照里 worker 段为空，其余照常）
    void book
  }
  return [...seen.values()].sort((a, b) => b.startedAt - a.startedAt)
}

/** `runtime.bindings()` 防呆（测试注入的替身可能没有这个方法）。 */
function driverSessions(runtime: PersonaRuntime): Array<{ personaId: string; driverId: string; sessionId: string }> {
  const fn = (runtime as { bindings?: () => Array<{ personaId: string; driverId: string; sessionId: string }> }).bindings
  if (typeof fn !== "function") return []
  try {
    return fn.call(runtime)
  } catch {
    return []
  }
}

function safeCall<T>(fn: () => T, fallback: T): T {
  try {
    return fn()
  } catch {
    return fallback
  }
}
