/**
 * 引擎侧类型入口：契约类型（Tool/ToolContext/SubAgentDef 等）以 @gebai/sdk 为单一来源，
 * 本文件 re-export 保持引擎内部既有引用路径稳定（迁移期兼容）；server 专有类型（ToolCallRecord/
 * SessionData/EventSink + 引擎服务注入字段）保留于此。
 * ToolContext 中引用引擎服务（shTasks/subSessions/renderDiagram/waitForCapture）的
 * 可选字段为引擎增强面——在契约基础类型上交叉扩展（EngineToolContext），子代理只见契约字段。
 */
import type { Tool as ContractTool, ToolContext as ContractToolContext, DynamicToolDef as ContractDynamicToolDef } from "@gebai/sdk"

export type {
  ToolResult,
  ToolResultImage,
  PresetProject,
  ChoiceOption,
  ChoicePlan,
  ChoiceResult,
  InteractionMode,
  OutputMode,
  ToolSet,
  EnvCatalogVar,
  SubAgentDef,
} from "@gebai/sdk"

/** 引擎增强的 ToolContext：在契约基础上注入引擎服务（sh 异步任务/子会话运行/后端图表渲染/会话管控）。
 *  全部可选——子代理与测试桩只依赖契约字段即可运行。 */
export type ToolContext = ContractToolContext & {
  /** sh 异步后台任务服务（引擎按会话注入，会话 tmp/sh-tasks/ 落盘）。 */
  shTasks?: import("../exec/sh-tasks").ShTaskService
  /** 子会话运行服务（subsession_run 工具；sync/async 同径，引擎按上下文注入父子视图）。 */
  subSessions?: import("../session/subsessions").SubSessionService
  /** 通用后台任务视图（BG_task 的 j 前缀；引擎按会话注入——工具可启动/查询/取消本会话的异步任务）。 */
  bgJobs?: import("../session/jobs").BackgroundJobRegistry
  /** 会话管控服务（session 工具，DESIGN「会话管控」）：跨会话控制平面（create/list/status/send/stop/delete）。
 *  结构化服务视图（store/engine 双柄 + 脱管 run），工具层不直接引用引擎内部类型；
 *  子代理上下文缺省不注入（子代理不见引擎服务）。会话 env 为内存态（store.setEnv，零落盘）。 */
  sessions?: SessionControlService
  /** 上下文编辑服务（context 工具，DESIGN「上下文编辑」）：模型整理自己的上下文并派生新会话续跑。
   *  编辑作用于**本次运行的上下文副本**（不写会话记录），改完由 handoff 派生成新会话——原会话一字不改。
   *  工具层只经本契约消费，不碰引擎内部类型。 */
  contextEdit?: ContextEditService
  /** 对外动作渠道注册表（act/observe 工具用，与子Agent/事件源同款「丢文件即注册」）。
   *  进程级服务（渠道连接不该每会话一份），引擎与工具层共用同一实例。
   *  未装配时 act/observe 返回明确的装配说明（不假装成功，也不抛栈）。 */
  channels?: import("@gebai/channels").ChannelRegistry
  /** 人格出站治理依赖（act 的 feishu 发送审核：相期 card_ask 工具 + 授权卡推送）。
   *  compose 装配时注入；未注入时人格审核环节如实拒绝（fail-closed）。 */
  personaOutboundDeps?: import("../tools/persona-outbound-review").OutboundGateDeps
  /** 人格出站润色用的模型（`GEBAI_PERSONA_<ID>_OUTBOUND=polish` 时 act 用它改措辞）。
   *  引擎按当前任务的 provider 注入（与主对话同一个模型，不在工具层自建）。 */
  polishModel?: import("../tools/persona-outbound-shape").PolishModel
  /** 子会话向父会话合入/拉取（subsession_merge 工具；仅异步子会话运行上下文注入）。 */
  subSessionMerge?: (content?: string) => Promise<string>
  /** 后端渲染图表源码为 PNG 字节（show 图表分支 render=backend 时用）。 */
  renderDiagram?: (code: string, opts?: { format?: import("@gebai/sdk").DiagramFormat; background?: string; maxWidth?: number; maxHeight?: number }) => Promise<Uint8Array>
  /** 运行时工具定义注册（js 脚本 defineTool 用）。`overwrite: true` 时允许覆盖本会话已注册的
   *  **同名动态工具**（全局工具/子Agent 命名空间占用名仍拒绝）；返回 overwritten 表示本次为覆盖。 */
  defineDynamicTool?: (def: ContractDynamicToolDef, opts?: { overwrite?: boolean }) => Promise<{ overwritten?: boolean } | void>
  /** 运行时工具注销（js 脚本 undefineTool 用）：仅可注销本会话/本次运行内 defineTool 注册的动态工具。 */
  undefineDynamicTool?: (name: string) => Promise<void>
}

/** 会话级运行时定义工具（js defineTool）的持久化形态（契约类型同形，引擎侧引用别名）。 */
export type DynamicToolDef = ContractDynamicToolDef

/** 会话管控服务视图（ToolContext.sessions，session 工具消费）：store 双柄 + 脱管执行入口。
 *  引擎侧实现（buildContext 注入）结构兼容即可；字段签名与 SessionStore/AgentEngine 公开面一致。 */
export interface SessionControlService {
  store: {
    createSession(userId: string, name?: string): Promise<SessionData>
    setEnv(sessionId: string, userId: string, vars: Record<string, string | null>): Promise<Record<string, string>>
    listSessionInfos(userId: string): Promise<Array<{ id: string; name?: string; updatedAt: number; createdAt: number }>>
    load(id: string, user?: string): Promise<SessionData | null>
    delete(id: string, userId: string): Promise<void>
  }
  engine: {
    isRunning(sessionId: string): boolean
    cancel(sessionId: string): void
    windDown(sessionId: string, opts: { reason: string; graceMs?: number }): Promise<void>
    runtimeOf(user: string): Promise<Record<string, import("../engine/engine").RuntimeSessionInfo>>
    runningIds(user: string): Promise<string[]>
    /** **真实模型上下文窗口**（token，0 = 未知）：子Agent 用它当“离截断多远”的真实分母。
     *  为何必须从引擎取、不能写死：窗口由 provider 能力决定（`.env` 的 `GEBAI_LLM_MAX_CONTEXT`），
     *  写死一个数会在配置改小时**静默说错话**——那是“一个数字两个源”的同型缺陷。 */
    contextWindow?(): number
  }
  /** 触发目标会话执行（session 工具 send）：引擎 run 的脱管调用面——注入用户消息并驱动一轮。
   *  目标会话忙时抛错（同会话并发 run 竞态保护，引擎 tasks.has 检查）。
   *  opts 透传引擎 run 的任务级选项（本工具用 autoApprove 定本轮审批姿态、interactionMode 定通道能力）。 */
  run: (sessionId: string, user: string, prompt: string, opts?: SessionRunOptions) => Promise<void>
}

/** 上下文编辑的服务视图（ToolContext.contextEdit，context 工具消费）：
 *  - `edit` 编辑**本次运行的上下文副本**（内存）并返回逐条结果——**不写会话记录**：上下文一变，
 *    服务端 KV 前缀缓存就从改动点起全失效，就地改用在已失效的老前缀上反复全价重发；
 *  - `handoff` 把编辑后的副本派生成**新会话**并从那里继续执行，原会话一字不改（历史与附件原样留档、
 *    标题加标记前缀）。新会话用整理好的上下文从头建一次缓存，之后持续命中。
 *
 *  **可代代新生**：派生会话里同样注入本服务（同一套上下文副本 + handoff），所以长任务可以
 *  「整理 → 派生 → 再整理 → 再派生」一路接下去，每一代都从干净缓存起步。
 *  仅会话态注入 `handoff`（子会话运行没有独立会话可交）。 */
export interface ContextEditService {
  edit: (ops: import("../session/store").ContextEditOp[]) => Promise<ContextEditSummary>
  handoff?: (instructions?: string) => Promise<ContextHandoffResult>
}

/** 上下文编辑的结果摘要（工具只消费这四个计数与逐条说明——它不需要也不应该再拿一份消息全文）。 */
export interface ContextEditSummary {
  applied: string[]
  /** 实际被改写的消息条数（含被移除的）。 */
  changed: number
  /** 被移除的消息条数。 */
  removed: number
  /** 改动后上下文的消息总数（含系统提示词类）。 */
  total: number
}

/** 交接结果（工具只报「交给谁、原会话怎样」）。 */
export interface ContextHandoffResult {
  sessionId: string
  name: string
  /** 新会话消息条数（交接后的上下文规模）。 */
  messages: number
  /** 是否已触发新会话执行（自动启动失败时只建会话）。 */
  started: boolean
  /** 原会话是否一字未改（历史与附件原样留档）。 */
  originalIntact: boolean
}

/** 脱管运行的任务级选项（session 工具 send → 引擎 run 的透传面，语义同 AgentEngine.run 同名参数）：
 *  autoApprove=true 需审批工具自动通过 / false 无交互通道下直接拒绝 / 缺省通道默认姿态；
 *  interactionMode 缺省 realtime（工具声明的交互等级高于此值时被禁用）。 */
export interface SessionRunOptions {
  autoApprove?: boolean
  interactionMode?: "none" | "multi_turn" | "realtime"
  outputMode?: "final_only" | "streaming"
  envOverride?: Record<string, string>
}

/** 引擎侧 Tool：契约 Tool 的 execute/requiresApproval 换用引擎增强 ToolContext（shTasks/subSessions 等服务
 *  注入字段，全部可选）。增强字段均为可选——契约工具（execute 接收契约 ctx）经函数参数逆变仍可
 *  赋值给本类型，子代理按契约实现、引擎侧实现按本类型，两者在同一注册表共存。 */
export interface Tool extends Omit<ContractTool, "execute" | "requiresApproval"> {
  requiresApproval?: boolean | ((args: Record<string, unknown>, ctx: ToolContext) => boolean | Promise<boolean>)
  execute: (args: Record<string, unknown>, ctx: ToolContext) => Promise<import("@gebai/sdk").ToolResult>
}

export interface ToolCallRecord {
  id: string
  name: string
  arguments: Record<string, unknown>
  approvalRequired: boolean
  status: "pending" | "approved" | "rejected" | "running" | "done" | "error"
  result?: string
  error?: string
  retries: number
}

export interface SessionData {
  id: string
  name: string
  userId: string
  messages: Array<import("@gebai/sdk").Message>
  todos: import("@gebai/sdk").TodoItem[]
  createdAt: number
  updatedAt: number
  /** 会话已装载子Agent 名单（chat.json 持久化）：恢复历史会话时据此重新注册工具；
   *  未定义 = 新会话/旧格式，首次运行按启动预载名单（GEBAI_PRELOAD_SUB_AGENTS）初始化。 */
  loadedSubAgents?: string[]
  /** 上下文 token 估算（chars/4）：任务结束时持久化，会话列表展示用（单位 k）。
   *  有 usage 真值时 = 最近一次调用的真实 input tokens + 未发送增量估算。 */
  ctxTokens?: number
  /** 最近一次模型调用的真实 input tokens（服务端 usage 真值，含 system 提示词与工具 schema）：
   *  跨 run 上下文压缩判定基线；未定义 = 无真值（老会话/接口不返回 usage/压缩后锚点失效），走估算兜底。 */
  ctxInputTokens?: number
  /** 建立 ctxInputTokens 基线那次调用已覆盖的历史消息条数（loadHistory 坐标）：下次 run 以
   *  history.slice(ctxAtMessage) 估算基线之后的增量（下一次真实调用会用真值接管并重建基线）。 */
  ctxAtMessage?: number
  /** 会话级运行时定义工具清单（js defineTool 注册，chat.json 持久化、重启恢复）：序列化定义。 */
  /** 会话级运行时定义工具清单（js defineTool 注册，chat.json 持久化、重启恢复）：序列化定义。 */
  dynamicTools?: DynamicToolDef[]
  /** 超限截断累计（chat.json 持久化）：因消息上限被丢弃的历史消息条数与最近一次时间戳
   *  （丢弃只针对最早的非保护消息，用户输入/系统提示词原位保留）。
   *  loadHistory 据此在历史最前注入「历史裁剪」提示——模型于是知道更早内容已不在上下文中。 */
  trimmed?: { count: number; at: number }
}

export interface EventSink {
  publish(event: import("@gebai/sdk").AgentEvent): void
}
