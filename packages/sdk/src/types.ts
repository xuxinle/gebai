import type { IdleWindow } from "./task-types"

export interface AttachmentRef {
  path: string
  mime: string
  name: string
  size: number
}

export interface AttachmentInput {
  name: string
  mime?: string
  path?: string
  data?: Uint8Array
}

export interface AttachmentInfo {
  id: string
  name: string
  mime: string
  size: number
  path: string
}

export interface ToolCall {
  id: string
  name: string
  arguments: Record<string, unknown>
}

/** 行级 diff 结果（`diff` 内容块）：按顺序排列，每行标注差异类型。 */
export interface DiffLine {
  kind: "equal" | "add" | "del"
  text: string
}

/** 图表语言（show 图表分支四格式）：plantuml=UML 严谨建模 / mermaid=通用流程图时序图 / d2=美观架构图 / echarts=数据图表（JSON option）。 */
export type DiagramFormat = "plantuml" | "mermaid" | "d2" | "echarts"

/**
 * Rich content blocks embedded in messages, rendered by the UI.
 * `image`/`file`/`code`（`path` 可选，文件直显时携带）`path` values are logical paths relative to the session tmp/ dir,
 * or absolute paths (project files, e.g. read via code sub-agent) resolved by `files/preview`.
 * `file` 块可带 `via`（来源工具全名）：脚本桥（js/py）透传内层工具产物时写入，前端「文件展示方式」
 * 据此判定产物卡形态——桥内调用的文件工具与直接调用表现一致（不因多包一层脚本而失去收敛）。
 */
export type ContentBlock =
  | { type: "text"; text: string }
  | { type: "code"; text: string; language?: string; path?: string; name?: string }
  | { type: "image"; path: string; name?: string; mime?: string }
  | { type: "file"; path: string; name: string; mime?: string; via?: string }
  | { type: "diagram"; format: DiagramFormat; code: string; name?: string; version?: number }
  | { type: "diff"; oldText: string; newText: string; language?: string; name?: string; oldName?: string; newName?: string; lines: DiffLine[] }
  | { type: "html"; html: string; name?: string; width?: number; height?: number }

export interface Message {
  id: string
  role: "user" | "assistant" | "tool" | "system"
  content: string
  /** 推理内容（reasoning_content/thinking）独立字段：assistant 消息持久化时写入，content 保持纯正文；
   *  回放给 LLM 时（loadHistory）不携带——推理绝不进模型上下文；UI 历史渲染为折叠推理卡。 */
  reasoning?: string
  /** 生成该回复的模型名（assistant 消息落盘时由 provider capabilities 携带；仅存储/UI 展示用——
   *  loadHistory 回放不携带给模型，用户反馈（FeedbackInfo.model）据此自动关联）。 */
  model?: string
  blocks?: ContentBlock[]
  attachments?: AttachmentRef[]
  toolCalls?: ToolCall[]
  toolCallId?: string
  name?: string
  /** 工具消息：多模态图片引用（read 等工具读取的图片文件，`ToolResult.images` 落盘形态）：`path` 为
   *  解析后绝对路径、`display` 为模型可见的原始参数路径。loadHistory 在主模型声明多模态且处于最近
   *  内联窗口时按 `path` 重读 base64 内联进上下文（统一 image 块）；非多模态/超出窗口降级为文本说明。 */
  images?: Array<{ path: string; display?: string; mime: string }>
  /** 工具消息：调用参数（历史会话重载时用于渲染卡片，与实时一致） */
  arguments?: Record<string, unknown>
  /** 子Agent 装载提示词消息标记（role=system）：装载（agent_load/启动预载/WS sub_agent.load）时写入会话记录，
   *  内容为子Agent 完整系统提示词；loadHistory 时按 system 角色透传进模型上下文，UI 渲染为简短装载提示。 */
  loadedAgent?: string
  /** 引擎软性提示标记，用于与用户自己的消息/真实工具调用**区分展示**（弱化通知条或带标记的工具卡）。
   * 取值：`todo` 待办续做注入（**模拟 todo 查询工具调用对**的 tool 消息携带——引擎合成的调用，非模型真实发起；
   * 存量数据为 user 形态提醒消息），`verify` 收尾验证提醒（user）、`task` 任务结果写回（user）、
   * `subsession` 子会话报告合入（user）、`interrupted` 服务进程中断说明（user，启动时补写）、
   * `context` 模型经 context 工具插入的注记（user，模型自己写进上下文的背景/指令，不是用户发言）。
   * user 形态标记的根本原因：思考类模型（DeepSeek thinking 等）**不接受以 assistant 结尾的请求**（视为前缀续写、
   * 要求回传 `reasoning_content` → 400），而这类系统合成的消息注入位置往往就是模型下一次调用的前一条；
   * 待办续做的模拟工具对尾消息是 tool 结果，天然避开该约束，标记仅作留痕与展示区分。
   * 标记之前落盘的存量提醒为 assistant 形态，按内容前缀「【待办提醒】/【验证提醒】」兜底识别
 *  （前缀兜底限定 assistant 角色）。 */
  engineNote?: "todo" | "verify" | "task" | "subsession" | "interrupted" | "context"
  /**
   * 「只进了上下文、没有触发执行」的消息标记（role=user）。
   *
   * 场景：飞书群里人格自己以用户名义发出的消息回灌——必须记下（它得知道群里
   * 此刻有自己这段话），却不能拿它再跑一轮。这类消息**照常进模型上下文**
   * （loadHistory 不跳过它），只是不触发执行。
   *
   * 为何不复用 `engineNote`：那个字段是**系统合成的软性提醒**（待办/验证/任务写回），
   * UI 会弱化成通知条、压缩逻辑会特殊对待。而这类消息就是群里的真实发言，
   * 应该按普通消息展示，只是它的来历需要标注。两者语义不同，不能合用一个字段。
   */
  contextOnly?: { kind: "self" | "owner" | "other"; reason?: string }
  /**
   * 多人会话（群）里的说话人身份（role=user 消息携带）：群内名称与角色。
   *
   * 与 `parentId`/account userId 的区别：这是**群内的脸**（同一个账号在不同群里可以是不同名字/角色），
   * 落盘随消息保存——历史回放、模型上下文前缀、UI 气泡均以它为准，不靠当前群成员表反推
   * （成员随时可改自己的群内名称，旧消息应保持当时的发言身份）。
   */
  speaker?: { name: string; role: string; userId: string }
  /** 上下文压缩产生的摘要消息标记（role=system），UI 渲染为压缩通知 */
  compacted?: boolean
  /** 压缩摘要消息：被压缩的原始区间描述（条数/时间范围） */
  summary?: string
  /** 子会话运行过程消息标记（DESIGN「子会话运行」）：完整存档但【不进入主 LLM 上下文】（loadHistory 跳过），前端按 runId 分组折叠渲染。 */
  subSession?: boolean
  /** 子会话运行标识：同一次子会话运行过程的消息共享（前端回放按此分组）。 */
  subSessionId?: string
  /** 子会话运行元信息（仅该 run 首条消息携带）：折叠容器标题用（预加载子Agent 名与输入）。 */
  subSessionMeta?: { agents: string[]; input: string }
  /**
   * 子会话运行完整存档（subsession_run 工具调用记录的扩展字段）：该次运行的全部内容
   * （输入/每轮回复/推理/工具调用与结果），历史会话回放据此渲染折叠容器。
   */
  subSessionArchive?: SubSessionArchive
  /** 子会话报告合入标记（**role=user + engineNote:"subsession"**，DESIGN「子会话运行」）：子会话最终报告/
   *  阶段性成果合入父会话上下文的消息携带；与用户消息同角色可避开思考类模型的尾 assistant 约束、并随用户消息
   *  受上下文保护；随消息落盘，loadHistory 按普通 user 消息进上下文（内容自带子会话头行），UI 按 engineNote
   *  渲染子会话合入通知条，subSessionArchive 字段携带运行过程存档供回放。 */
  subSessionMerged?: { runId: string; name: string; model?: string }
  /** 旧版（agent_call 时代）字段：兼容历史会话回放，新数据不再写入。 */
  subAgent?: boolean
  /** 旧版（agent_call 时代）字段：兼容历史会话回放，新数据不再写入。 */
  subAgentRunId?: string
  /** 旧版（agent_call 时代）字段：兼容历史会话回放，新数据不再写入。 */
  subAgentMeta?: { agent: string; input: string }
  /** 旧版（agent_call 时代）字段：兼容历史会话回放，新数据不再写入。 */
  subAgentRun?: LegacySubAgentRunArchive
  createdAt: number
}

/** 子会话运行存档条目：执行过程消息（user/assistant/tool 全量内容）。 */
export interface SubSessionEntry {
  role: "user" | "assistant" | "tool"
  name?: string
  content: string
  /** 推理内容独立字段（同 Message.reasoning 语义）：assistant 条目持久化时写入，回放展示不回流模型。 */
  reasoning?: string
  toolCalls?: ToolCall[]
  toolCallId?: string
  arguments?: Record<string, unknown>
  blocks?: ContentBlock[]
  /** 嵌套子会话（子会话内再派生子会话）的存档递归携带。 */
  subSessionArchive?: SubSessionArchive
}

/** 子会话运行完整存档（subsession_run 工具记录扩展字段，见 Message.subSessionArchive）。 */
export interface SubSessionArchive {
  runId: string
  /** 预加载进子会话的子Agent 列表（完整系统提示词与工具进入子会话上下文；空数组=不加载）。 */
  agents: string[]
  input: string
  /** 最终返回文本（容器折叠后摘要展示；异常/取消为空串）。 */
  output: string
  messages: SubSessionEntry[]
  /** 子会话标识（名称与模型路由）：前端容器标题「子会话「名」（模型）」用。 */
  subsession?: { name: string; model?: string }
}

/** 旧版（agent_call 时代）子Agent run 存档：结构同 SubSessionArchive 但 agent 为单值，仅历史会话兼容回放。 */
export interface LegacySubAgentRunEntry {
  role: "user" | "assistant" | "tool"
  name?: string
  content: string
  toolCalls?: ToolCall[]
  toolCallId?: string
  arguments?: Record<string, unknown>
  blocks?: ContentBlock[]
  subAgentRun?: LegacySubAgentRunArchive
}

/** 旧版（agent_call 时代）子Agent run 完整存档（仅历史会话兼容回放，见 Message.subAgentRun）。 */
export interface LegacySubAgentRunArchive {
  runId: string
  agent: string
  input: string
  output: string
  messages: LegacySubAgentRunEntry[]
}

export interface ChatChunk {
  kind: "text" | "reasoning" | "tool_call" | "tool_result" | "approval" | "done" | "error" | "reset" | "resume" | "subsession_start" | "subsession_done" | "model_error" | "queued"
  messageId?: string
  /** queued：本条已进入服务端排队队列（当前任务仍在跑）——本轮不产生输出，也不上屏气泡，
   *  真正执行时另起一次任务流（`event.queue.dequeued` 携用户消息上屏）。 */
  queueItem?: QueuedPrompt
  /** 事件来自子会话运行过程（subsession_run 派生子会话；主回复/主工具不带此标记）。 */
  subSession?: boolean
  /** 子会话运行标识：同一次子会话运行的过程事件共享（前端按此分组渲染）。 */
  subSessionId?: string
  /** 子会话运行元信息：subsession_start 携带 agents/input，subsession_done 携带 agents/output（前端折叠容器标题用）；
   *  subsession 为子会话名与模型路由（未指定缺省）。 */
  subSessionMeta?: { agents: string[]; input?: string; output?: string; subsession?: string; model?: string }
  text?: string
  toolCall?: ToolCall
  /** resume chunk 的扩展：true 表示本次 reset 源于日志缺口（overrun）——缺口期间的结构化事件
   *  （工具卡/子会话容器/待决交互）都拿不到了，前端应重读消息列表并重建待决交互卡。 */
  reloadHistory?: boolean
  approval?: { toolCallId: string; retries: number; tool: string }
  output?: string
  blocks?: ContentBlock[]
  error?: string
  /** model_error：即将进行的重试序号（第几次重试）与总次数（引擎自动重试中的瞬时异常提示）。 */
  retry?: number
  maxRetry?: number
}

export interface AgentEvent {
  type: string
  sessionId: string
  payload: Record<string, unknown>
  timestamp: number
  /** 服务端每用户事件日志序号（断线重连后按 seq 重放补偿；旧服务端不携带）。 */
  seq?: number
}

/** 会话排队输入（服务端队列的对外形态：`event.queue.*`、`state.snapshot.queues`
 *  与 `session.queue.*` 应答共用）。任务运行期间提交的输入在服务端排队，
 *  当前任务收尾（完成/取消/出错）后按序自动执行；**前端只读展示**，不改写队列真相。 */
export interface QueuedPrompt {
  id: string
  sessionId: string
  text: string
  /** 入队时已上传会话 tmp/ 的附件引用（执行时直接使用）。 */
  attachments: AttachmentRef[]
  /** 入队时预生成的用户消息 id：执行时按同一 id 落盘，撤回/反馈定位因此可用。 */
  messageId: string
  createdAt: number
}

/** WS 状态快照（state.snapshot payload）：重连/登录后客户端模型收敛基线。 */
export interface WsSnapshot {
  currentSessionId: string | null
  sessions: SessionInfo[]
  running: string[]
  /** 各会话排队输入（会话 id → 条目，按执行顺序）；无排队会话不出现在这里。 */
  queues?: Record<string, QueuedPrompt[]>
  lastSeq: number
  /** 模型上下文窗口（token）：0=未知/未配置，标题栏上下文占比显示用。 */
  maxContextTokens?: number
  /** 运行态明细（会话 id → 待决交互/后台任务/子会话概要；键集与 running 同源）：会话列表标出
   *  运行中会话与等待中的交互，不必逐个附加就能看出后台会话的处境。 */
  runtime?: Record<string, RuntimeSessionInfo>
}

/** 单个运行中会话的运行态概要（`state.snapshot` 的 runtime 值）：待决交互与 `session.attach` 的 pending
 *  同形（前端同一套渲染分派）；后台任务/子会话仅概要字段，详情以工具输出与 bg_task 为准。 */
export interface RuntimeSessionInfo {
  startedAt: number
  pending: PendingInteraction[]
  /** 在途工具调用数（已发出尚未产出结果的调用）。 */
  toolCalls?: number
  bgTasks: Array<{ id: string; status: string; detail: string }>
  subRuns: Array<{ runId: string; name: string; status: string }>
}

/** 计划审批选择请求携带的计划载荷（ask 计划分支，`event.choice.request` / attach 快照）：
 *  前端选择卡内嵌计划全文——审批时直接可见，不依赖消息流位置与滚动状态。 */
export interface ChoicePlanPayload {
  title: string
  content: string
  /** 计划文档逻辑路径（会话工作目录 plans/ 下）。 */
  path: string
}

/** 运行中会话的待决交互（session.attach 快照项）：事件已推送过、新页面收不到，前端凭此重渲染卡片继续作答。 */
export type PendingInteraction =
  | { type: "approval"; toolCallId: string; tool: string; retries: number }
  | { type: "choice"; choiceId: string; prompt: string; options: Array<string | Record<string, unknown>>; multi: boolean; plan?: ChoicePlanPayload }
  | { type: "env"; envId: string; name: string; description: string; secret: boolean }
  | { type: "draw"; renderId: string; code: string; name?: string; format?: string }
  | { type: "capture"; captureId: string; fullPage: boolean; delay: number }
  /** 宿主子代理工具调用（iframe 嵌入）：等待嵌入方页面执行后回传。 */
  | { type: "host"; callId: string; agent: string; tool: string; arguments?: Record<string, unknown> }

/** 运行中会话附加快照（session.attach，DESIGN「运行中会话恢复」）：页面刷新/切换后恢复用。 */
export interface AttachSnapshot {
  running: boolean
  /** 任务开始时刻（前端单轮计时器起点恢复用）。 */
  startedAt?: number
  /** 在途 assistant 回合的累积文本/推理（尚未持久化——刷新后从存储恢复不了的部分）。 */
  stream?: { messageId: string; text: string; reasoning: string; subSession?: boolean; subSessionId?: string }
  /** 待决交互清单（审批/选择/填值/画图/捕获/宿主工具调用）。 */
  pending: PendingInteraction[]
  /** 在途工具调用（已发出、尚未产出结果）：刷新/重连后重建「等待中的工具卡」——与实时事件同一渲染入口，
   *  结果到达时按 toolCallId 配对填充（不重建则卡片随页面丢失，只能等结果到达时突兀出现）。 */
  tools?: Array<{ toolCallId: string; name: string; arguments?: Record<string, unknown>; subSessionId?: string }>
  /** 快照反映到的事件日志 seq（attach 流据此过滤已含入快照的事件并重放缺口）。 */
  lastSeq?: number
}

export interface SessionInfo {
  id: string
  name: string
  userId: string
  createdAt: number
  updatedAt: number
  /** 上下文 token 估算（chars/4，会话列表展示用，单位 k）。 */
  ctxTokens?: number
  /** 同一次调用的提示词缓存命中 tokens（ctxTokens 真值基线的一部分，接口返回缓存字段才有值；
   *  上下文圆环悬浮命中率展示用，运行中随 event.session.ctx 实时更新）。 */
  ctxCachedTokens?: number
  /** 会话置顶标记（置顶会话列表置前展示；置顶/取消不刷新 updatedAt。可选：旧服务端不返回）。 */
  pinned?: boolean
  /** 会话选中的模型配置名（`GEBAI_LLM_MODELS` 条目的 name；空/缺省 = 列表默认配置）。
   *  切换不刷新 updatedAt（配置操作不动排序基线）。 */
  modelConfig?: string
  /** 多人会话（群）归属：非群会话缺省。`memberName/role` 是**当前列表请求者**在群内的身份
   *  （会话列表按人渲染——“我”在各群里叫什么都不一样）。 */
  group?: { id: string; name: string; memberName: string; role: string }
  /** 会话累计用量（DESIGN「用量计量与会话统计」）：token 消耗按模型/用途累计后的标量摘要。
   *  未定义 = 从未产生可计量的调用（旧会话天然缺省）。细分维度走 `GET /api/v1/usage/*`。 */
  usage?: { input: number; output: number; cached: number; calls: number }
  /** 会话交互统计摘要（提问/轮次/平均首响/常用子Agent）：运营看板与会话列表的轻量口径，
   *  使「提问量/轮次/首响应」不必回读会话正文。 */
  stat?: { asks: number; turns: number; avgFirstReplySec: number | null; topAgents: string[] }
}

/** 一条可用模型配置的公开概要（`GET /api/v1/models`）：不含密钥，仅用于前端选择与展示。 */
export interface ModelConfigSummary {
  /** 配置名（会话保存的就是它）。 */
  name: string
  /** 模型名。 */
  model: string
  /** 接口类型。 */
  apiKind: string
  /** 接口地址。 */
  apiBase: string
  /** 上下文窗口（token）：标题栏占比按它算，切换配置即换分母。 */
  maxContextTokens?: number
  /** 主模型是否声明多模态能力。 */
  multimodal: boolean
  /** 独立视觉（多模态）模型的模型名；无独立视觉模型时缺省。 */
  visionModel?: string
  /** 该配置声明了网络搜索服务（地址/密钥不外发，只给能力标记）。 */
  hasSearch?: boolean
}

/** 会话详情（`session.get` / REST GET /sessions/:id 返回）。
 *  todos/loadedSubAgents 为服务端实际落盘字段（chat.json）——UI 导入/导出与其余消费方按可选处理（旧数据/裁剪形态可能缺省）。 */
export interface SessionDetail extends SessionInfo {
  messages: Message[]
  /** 会话级待办清单（agent 任务跟踪；引擎运行中维护，落盘随会话保存）。 */
  todos?: TodoItem[]
  /** 已装载子Agent 名单（恢复历史会话时据此重新注册工具，见 DESIGN「会话管理」）。 */
  loadedSubAgents?: string[]
}

/**
 * 多人会话（群）对外视图（WS `group.*` 应答 / REST 同源）：不含口令哈希。
 * 邀请码对外可见——它就是发给别人的凭据；口令只回传“有没有设”。
 */
export interface GroupInfo {
  id: string
  name: string
  /** 群会话 id（进会话就用它）。 */
  sessionId: string
  /** 群主账号 id。 */
  owner: string
  joinCode: string
  hasPasscode: boolean
  memberCount: number
  /** 当前用户在群内的身份（非成员/匿名请求时缺省）。 */
  me?: { name: string; role: string; userId: string; username: string }
  members: Array<{ userId: string; username: string; name: string; role: string; joinedAt: number; owner: boolean }>
  createdAt: number
  updatedAt: number
}

/** 会话导入载荷（`session.import` / REST POST /sessions/import 请求体；导出文件的单会话条目同构）。
 *  不携带 id/userId/ctx 统计：导入时分配新 id、导入者成为 owner、上下文用量重新估算——避免跨实例 id 冲突。 */
export interface SessionImportData {
  name: string
  createdAt?: number
  updatedAt?: number
  pinned?: boolean
  messages?: Message[]
  todos?: TodoItem[]
  loadedSubAgents?: string[]
}

/** 会话导出文件（单/批量统一「批量包」格式：单个 = sessions 数组一项）。见 session-io.ts `SESSION_EXPORT_FORMAT`。 */
export interface SessionsExportFile {
  format: "gebai-sessions"
  version: 1
  exportedAt: number
  sessions: SessionImportData[]
}

export interface TodoItem {
  id: string
  title: string
  status: "pending" | "in_progress" | "completed" | "failed" | "cancelled"
  priority?: "low" | "medium" | "high"
  progress?: number
  etaMin?: number
  dependencies?: string[]
  note?: string
}

/** 用户级待办（DESIGN「用户级待办」）：用户自己的清单条目，与会话级 TodoItem（agent 自己
 *  维护的任务跟踪）无关。待办可随时手动执行（统一入队）；仅当标记 idle（闲时自动执行）时才
 *  绑定一个闲时任务，由空闲调度按清单顺序串行推进（一次执行即终：成功勾选完成，失败关闭 idle）。 */
export interface UserTodo {
  id: string
  /** 待办内容（执行时同时作为提示词）。 */
  text: string
  done: boolean
  /** 是否闲时自动执行（开启后由服务端空闲时自动执行；执行一次即终，失败时服务端关闭本开关）。 */
  idle: boolean
  /** 闲时执行时间段（开启闲时时生效；缺省=不限时段）。服务端会把它同步到绑定的闲时任务。 */
  idleWindow?: IdleWindow
  createdAt: number
  updatedAt: number
  /** 绑定的闲时任务 id（开启闲时自动执行时生成，关闭即删除）。 */
  idleTaskId?: string
  /** 执行状态：pending 排队 / running 执行中 / done 已成功 / failed 已失败停执行（重新开启 idle 继续）。 */
  idleState?: "pending" | "running" | "done" | "failed"
  /** 已尝试执行次数。 */
  idleAttempts?: number
  /** 最近一次执行失败原因。 */
  idleError?: string
  /** 最近一次执行时间。 */
  idleRunAt?: number
  /** 最近一次执行所在会话（完整过程与结果在此回看）。 */
  idleSessionId?: string
  /** 最近一次执行结果摘要。 */
  idleResult?: string
}

export interface FileEntry {
  path: string
  size: number
  modifiedAt: number
  isDir: boolean
}
export interface FeedbackInput {
  messageId: string
  sessionId: string
  type: "thumbs_up" | "thumbs_down" | "text" | "suggestion"
  text?: string
  label?: string
}

export interface FeedbackFilter {
  messageId?: string
  sessionId?: string
  type?: FeedbackInput["type"]
}

export interface FeedbackInfo extends FeedbackInput {
  id: string
  userId: string
  model?: string
  subAgent?: string
  createdAt: number
}

export interface WebhookInfo {
  id: string
  url: string
  /** 订阅的事件类型白名单；为空数组时订阅全部事件。 */
  events: string[]
  /** HMAC 签名密钥（服务端脱敏返回 ***）。 */
  secret?: string
  userId?: string
  createdAt: number
}

export interface UserInfo {
  id: string
  username: string
  role: "user" | "admin"
  disabled: boolean
  /** 注册待审批标记（GEBAI_SIGNUP_MODE=approval 时注册用户为 true，admin 批准后清除）。 */
  pending?: boolean
  createdAt: number
}

export interface UserPatch {
  password?: string
  role?: "user" | "admin"
  disabled?: boolean
  /** 待审批标记：admin 批准注册用户时置 false（同时 disabled=false 启用）。 */
  pending?: boolean
}

export interface ToolInfo {
  name: string
  description: string
  /** 中文显示名（工具自声明，如「读取中」）。缺省时前端回退到工具名。 */
  label?: string
  enabled: boolean
  group: "global" | string
  approvalRequired: boolean
  /** 卡片展示元数据（同服务端 Tool.card，前端渲染工具卡片用）。 */
  card?: {
    titleParams?: string[]
    args?: "json" | "kv" | "none" | "code" | "edits" | "block"
    codeField?: string
    codeLang?: string
    /** 路径参数名（文件卡声明）：「弹窗查看」模式下该工具产物 file 块收敛为文件链接。 */
    file?: string
    /** 任务 id 参数名（后台任务工具声明）：值指向后台任务，前端据此在参数区给出任务身份块（身份 + id）。 */
    taskIdParam?: string
  }
}

export interface SubAgentInfo {
  name: string
  description: string
  tools: string[]
  preload: boolean
  loaded: boolean
  bundled: boolean
}

export interface LLMCapabilities {
  streaming: boolean
  toolCalling: boolean
  multimodal: boolean
  maxContextTokens: number
  /** 单次响应输出 token 上限（maxOutputTokens 配置值；未配置/测试替身缺省）：
   *  上下文压缩的触发基准——窗口剩余必须足够支撑一次回复（见 DESIGN「上下文占用口径」）。 */
  maxOutputTokens?: number
  /** 模型名（ProviderConfig.model；assistant 消息落盘携带供反馈关联，测试替身可缺省）。 */
  model?: string
}

export interface ToolSchema {
  type: "object"
  properties: Record<string, unknown>
  required?: string[]
}

export interface EnvVarSource {
  name: string
  value: string
  source: "global" | "session"
  sensitive: boolean
}

export interface MessageLike {
  role: "system" | "user" | "assistant" | "tool"
  content: string | Array<Record<string, unknown>>
  name?: string
  toolCallId?: string
  toolCalls?: Array<{ id: string; name: string; arguments: Record<string, unknown> | string }>
  /** 嵌套子会话存档（仅服务端内存态挂载，provider 序列化忽略；不进主 LLM 上下文）。 */
  subSessionArchive?: SubSessionArchive
}
