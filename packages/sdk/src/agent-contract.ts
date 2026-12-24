/**
 * 子代理契约层（引擎 ↔ 子代理的标准接口，双方向唯一耦合点）。
 * - 引擎实现 ToolContext 注入、消费 SubAgentDef/Tool 定义；
 * - 子代理包只 import 本文件（+ 本包其余契约/工具），零引擎内部依赖——编译期可验证解耦。
 * 类型形状与引擎侧（server core/base/types.ts）保持结构兼容：本文件为契约源，
 * server 侧以 re-export 过渡，最终子代理全部改从 @gebai/sdk 引用。
 */
import type {
  AttachmentRef,
  ContentBlock,
  FileEntry,
  SubSessionArchive,
  TodoItem,
  ToolSchema,
} from "./types"
import type { TaskService } from "./task-types"

export type { TaskNotifyChannel, TaskNotifyInput, Task, TaskCreateInput, TaskUpdateInput, TaskService, TaskKind, TaskRunner, TaskQueueView, TaskRunHandle, TaskFileEntry, IdleWindow } from "./task-types"

export interface ToolResult {
  output: string
  /** 结构化输出（DESIGN「工具双输出」）：供 js 编排引用/映射（工具函数返回值的 data 字段），不进模型上下文（模型只见 output 文本）。
   *  与 output 相互独立——output 面向模型分析，data 面向编排消费；无结构化语义的工具可省略。 */
  data?: unknown
  blocks?: ContentBlock[]
  /** 多模态图片（read 等工具读取图片文件，DESIGN「多模态支持」）：引擎在主模型声明多模态时内联进
   *  工具结果消息（统一 image 块，模型直接可见）；非多模态不内联（output 文本自带视觉子代理指引）。
   *  轻量引用随工具消息落盘（Message.images），历史重建按需重读；不进事件推送与 UI 块（UI 走 blocks）。 */
  images?: ToolResultImage[]
  truncated?: boolean
  filePath?: string
  /** 子会话运行（subsession_run）工具返回：运行完整存档（扩展字段落盘到工具调用记录，历史回放渲染用）。 */
  subSessionArchive?: SubSessionArchive
  /** 任务终结声明（如 restart_server）：本结果落盘后引擎结束任务循环——不再把结果回灌模型、不发起下一轮
   *  模型调用（待办续做/收尾验证提醒等续轮同样跳过）。供「执行即终结本进程/本任务」类工具使用，
   *  使其不必为注定不会执行的后续动作生成内容；后续工作由外部机制（如重启续跑）接续。 */
  endsTask?: boolean
}

/** 工具结果携带的多模态图片：`path` 为解析后绝对路径（引擎按需读取内联、落盘引用），`display` 为
 *  模型可见的原始参数路径（降级文本说明用），`data` 为 base64（工具已读取时直传，缺省引擎按 path 读取）。 */
export interface ToolResultImage {
  path: string
  display?: string
  mime: string
  data?: string
}

/** 预置项目（来自 {AGENT_NAME_UPPER}_PROJECTS 环境变量的 JSON 数组项）。 */
export interface PresetProject {
  name: string
  path: string
  description?: string
  /** 寻址别名（可选）：project 参数传别名同 name 寻址到本项目（内置「歌白」自带 `gebai`）。 */
  aliases?: string[]
}

/** 项目是否以给定名寻址（name 精确或 aliases 含之）——引擎按名解析与文件工作台 proj: 根共用。 */
export function projectMatches(p: PresetProject, name: string): boolean {
  return p.name === name || (p.aliases ?? []).includes(name)
}

/**
 * ask 选项询问分支的选项：纯文本（`string`）或复杂选项（`{ title, description? }`，UI 按标题+说明展示，提交值取 title）。
 */
export type ChoiceOption = string | { title: string; description?: string }

/** 选择请求携带的计划审批载荷（ask 计划分支）：前端选择卡内嵌计划全文，审批时直接可见。 */
export interface ChoicePlan {
  title: string
  content: string
  /** 计划文档逻辑路径（会话工作目录 plans/ 下）。 */
  path: string
}

/**
 * ask 选择结果：
 * - `{ kind: "option"; value }`：单选（点选选项或输入的自定义文本）
 * - `{ kind: "multi"; values }`：多选（用户勾选的选项集合，可能含自定义文本）
 * - `{ kind: "refuse" }`：用户拒绝回答
 * - `null`：超时未作答
 */
export type ChoiceResult = { kind: "option"; value: string } | { kind: "multi"; values: string[] } | { kind: "refuse" } | null

/** 引擎交互模式（DESIGN「交互模式」）：none=无交互、multi_turn=多轮交互、realtime=实时交互。
 *  工具按最低可用模式声明（Tool.interaction，缺省 none 即全模式可用）；高于当前模式声明的工具被自动禁用。 */
export type InteractionMode = "none" | "multi_turn" | "realtime"

/** 输出方式（请求层配置）：final_only=仅最终响应、streaming=流式输出。 */
export type OutputMode = "final_only" | "streaming"

/** 会话级已读文件追踪契约（防误覆盖/防陈旧覆盖；引擎按会话注入，继承上下文的子会话 fork 独立快照）。 */
export interface FileGuardContext {
  /** 登记已读与读取时内容指纹（写入成功后同登记——写后内容即已掌握）；content 缺省仅登记已读（不参与陈旧比对）。 */
  markRead(absPath: string, content?: string): void
  hasRead(absPath: string): boolean
  /** 内容自本会话最后登记以来是否被改动（未登记或无指纹返回 false）：写入前以当前内容比对，命中即陈旧。 */
  staleSinceRead(absPath: string, currentContent: string): boolean
}

/** 引擎注入的工具运行上下文（子代理工具唯一执行环境契约）。
 *  服务型字段（tasks 等）以本契约定义的最小接口形态注入——引擎实现方结构兼容即可，子代理不 import 引擎内部模块。 */
export type ToolContext = {
  user: string
  /** 发起任务用户的角色（admin/user；公共资源权限判定用，如公共资源仅管理员可写）。 */
  userRole?: string
  /** 认证模式（local=本地模式单用户 / server=服务模式多用户隔离；公共资源权限判定用）。 */
  authMode?: "local" | "server"
  sessionId: string
  workdir: string
  /** 会话工作区绝对路径（引擎恒定注入，不随项目绑定变化——workdir 在子会话绑定项目根时是项目根，
   *  保留项目名 tmp（DESIGN「项目机制」）恒指本路径）。可选：测试桩未注入时回退 workdir。 */
  sessionWorkdir?: string
  /** 会话隔离根（引擎在服务模式下注入）：会话目录绝对路径——脚本与路径解析的边界。
   *  服务模式（多用户/多会话）下一切相对路径基准、project 参数解析、脚本 cwd 均限定在此目录内；
   *  未注入（本地模式/测试桩）时不做会话内约束。 */
  sessionRoot?: string
  /** 脚本子进程环境覆盖（引擎在服务模式下注入）：HOME/TEMP/XDG_* 等指向会话内目录，
   *  防脚本把配置/缓存/临时文件写到宿主共享位置（跨用户、跨会话相互可见可覆盖）。 */
  scriptEnv?: Record<string, string>
  /** 子Agent 项目绑定根（{AGENT_NAME_UPPER}_PROJECT 解析结果，未绑定为空）：受限模式下未传 project 时允许在绑定根内操作。 */
  boundProjectRoot?: string
  /** GEBAI_HOME（截断文件/产物落盘基准，避免依赖进程 cwd）。 */
  home: string
  env: Record<string, string>
  sandboxed: boolean
  /** 当前任务交互模式（引擎按任务注入）：show 等合并型工具按分支校验通道能力（如 HTML 预览仅 realtime）。
   *  可选：测试桩/无引擎环境不注入时不做分支门控（保持全通道行为）。 */
  interactionMode?: InteractionMode
  /** 当前任务主模型的多模态能力（引擎按任务 Provider 注入）：read 等工具据此决定图片文件的处理形态
   *  （多模态=内联进上下文，非多模态=返回说明 + 视觉子代理指引）。可选：测试桩/无引擎环境未注入时按 false。 */
  multimodal?: boolean
  resolvePath: (p: string) => string
  readFile: (p: string) => Promise<string>
  /** 读取二进制文件原始字节（vision 等工具用，路径同样经 resolvePath/沙箱约束）。 */
  readBinaryFile: (p: string) => Promise<Uint8Array>
  writeFile: (p: string, content: string) => Promise<void>
  /** 写入二进制文件原始字节（draw 后端渲染 PNG 落盘等，路径同样经 resolvePath/沙箱约束）。 */
  writeBinaryFile?: (p: string, data: Uint8Array) => Promise<void>
  /** 流式读取二进制文件（大文件分块，避免整文件驻留内存）：未实现时回退 readBinaryFile 整文件读取。 */
  readBinaryStream?: (p: string) => AsyncIterable<Uint8Array>
  /** 流式写入二进制文件（大文件分块落盘）：未实现时回退 writeBinaryFile 整文件写入。 */
  writeBinaryStream?: (p: string, chunks: AsyncIterable<Uint8Array>) => Promise<void>
  listFiles: (p?: string) => Promise<FileEntry[]>
  /** 列出单层目录内容（ls 工具用）。 */
  listDir: (p: string) => Promise<FileEntry[]>
  /** 删除文件/目录（file 工具 delete 动作用）。 */
  deleteFile: (p: string) => Promise<void>
  /** 移动/重命名文件（file 工具 move/rename 动作用）。 */
  moveFile: (from: string, to: string) => Promise<void>
  runCommand: (cmd: string, opts?: { shell?: string; workdir?: string; env?: Record<string, string>; timeoutMs?: number; input?: string; signal?: AbortSignal }) => Promise<{ stdout: string; stderr: string; code: number }>
  uploadAttachment: (ref: AttachmentRef) => Promise<string>
  publish: (type: string, payload: Record<string, unknown>) => void
  /** 任务取消信号（引擎按任务注入）：长时工具（js 脚本子进程等）监听中止并终止子进程。可选：测试桩不注入时不响应取消。 */
  signal?: AbortSignal
  /** 会话上下文注入（js 脚本工具用）：当前会话最近消息快照（文本抽取、条数/长度截断）。
   *  可选：测试桩/无引擎环境不注入时脚本侧 ctx.messages 为空数组。 */
  recentMessages?: () => Array<{ role: string; name?: string; content: string }>
  /** 安全模式（GEBAI_SAFE_MODE=true 启动时加载）：js 等工具内直接执行工具的工具需按同规则拦截。 */
  safeMode?: boolean
  /** 脚本桥语言链（脚本桥分发层注入，仅 js/py 桥内部使用）：**已进入**的脚本桥语言，按调用顺序追加
   *  （`["py","js"]` = 顶层 py 桥内调用 js 桥）。用途：
   *  ① 同类桥不可重入——目标是 js/py 且该语言已在链中时分发层拒绝（防嵌套 RPC 子进程失控）；
   *  ② js 的 execute 见链中含 js 即拒（纵深防御，工具内部直调桥也拦得住）；
   *  ③ py 的门控——链中含 py（重入）时不注入工具桥，改纯脚本执行。
   *  另一种语言首次进入时放行（一节混合编排：py→js / js→py 均合法）。
   *  可选：测试桩/无桥环境不注入时按空链处理。 */
  bridgeLangs?: string[]
  /** 会话级已读文件追踪（防误覆盖/防陈旧覆盖）。可选：测试桩/无引擎环境不注入时相关守卫自动放行。 */
  fileGuard?: FileGuardContext
  /** 写范围守卫（子Agent 声明、引擎按「会话已装载/子会话预加载的子Agent」注入）：文件写类工具
   *  （write/edit/file（rename/move/delete））写入前以**解析后的绝对路径**调用，
   *  返回非空字符串 = 拒绝写入（作为工具结果返回引导模型调整，不抛错）。可选：未注入时不限制。 */
  writeGuard?: (absPaths: string[]) => string | null | Promise<string | null>
  /** 预置项目注册表（{AGENT_NAME_UPPER}_PROJECTS 环境变量解析，子Agent 运行环境注入）。 */
  projects: PresetProject[]
  /** 按预置项目名解析项目根（绝对路径，已按沙箱规则约束）；未知项目名抛错。 */
  resolveProjectPath: (name: string) => string
  getTodos: () => Promise<TodoItem[]>
  setTodos: (todos: TodoItem[]) => Promise<void>
  registry: {
    schemas(enabledOnly?: boolean): Array<{ name: string; description: string; parameters: Record<string, unknown> }>
    resolve(name: string): { name: string; tool: Tool } | undefined
    getAgentNames(): string[]
  }
  listSubAgentDefs: () => Array<{ name: string; description: string; preload: boolean; loaded: boolean; tools?: string[] }>
  /** 装载子Agent 能力模块（agent_load 工具）：其工具并入当前工具集、能力描述注入系统提示词；不创建新上下文、无独立执行（DESIGN「装载 vs 子会话运行」）。 */
  loadSubAgent: (name: string) => Promise<void>
  /** 该子Agent 的**热加载局限提示**（辅助模块在本进程运行期间被改过 → 可能「新入口 + 旧辅助」，
   *  需重启进程才确定生效）；无则 null。
   *
   * 为什么需要：改完子Agent 立即自测是开发循环的高频动作，而只有**入口文件**能热重载
   *（辅助模块被 import 后进程内无法失效）。宿主不把这件事说出来，调用方就会把
    *「新工具报未知工具」「旧行为回放」「子会话看不到新增的 .md 章节」误读成「文件没写对」，
 * 然后反复改文件排查。三条出口共用本契约：未知工具报错 / `agent_load` 返回 / `subsession_run` 返回。
 * 可选：不支持该信息的宿主可省（工具侧按 null 处理）。 */
  subAgentHotReloadNote?: (name: string) => string | null
  /** 向用户提出选择并阻塞等待选择结果（ask 选项询问分支用）；multi=true 多选；超时返回 null。
   *  plan 为计划审批分支附加载荷。 */
  waitForChoice: (prompt: string, options: ChoiceOption[], multi?: boolean, plan?: ChoicePlan) => Promise<ChoiceResult>
  /**
   * 请求用户设置环境变量并阻塞等待（ask 填值分支用）：发布 event.env.request 给前端弹窗填值，
   * 用户提交后值写入任务 env 返回 true；拒绝/超时返回 false。
   */
  waitForEnv: (name: string, description?: string, secret?: boolean) => Promise<boolean>
  /**
   * 前端渲染图表并等待渲染结果（show 图表分支用）：发布 event.draw.render（含源码与图表语言 format）给前端，
   * 前端渲染成功后回传结果本方法才返回；渲染错误回传 error；超时（5 秒）返回 null。
   */
  waitForDraw: (render: { code: string; name?: string; format?: import("./types").DiagramFormat }) => Promise<{ ok: boolean; error?: string } | null>
  /**
   * 请求前端捕获当前页面并等待结果（page_capture 工具用）：发布 event.capture.request 给前端，
   * 前端回传渲染后 DOM html 与可选截图（imageBase64）；前端离线/超时返回 null。
   * 可选：测试桩/无引擎环境未注入时工具返回不可用说明。
   */
  waitForCapture?: (opts?: { fullPage?: boolean; delayMs?: number }) => Promise<{ html: string; imageBase64?: string; error?: string } | null>
  /**
   * 把一次子代理工具调用转发给注册它的宿主页面并等待执行结果（iframe 嵌入的宿主子代理用）：
   * 发布 `event.host.call`、等宿主经 `host.result` 回传；宿主不在线/超时返回 null。
   * 可选：测试桩/无引擎环境未注入时，宿主子代理工具返回不可用说明。
   */
  waitForHostCall?: (call: { agent: string; tool: string; arguments?: Record<string, unknown> }) => Promise<{ ok: boolean; output?: string; data?: unknown; error?: string } | null>
  /**
    * 统一任务（task_* 工具用，按当前用户绑定——用户级资源与会话解耦；服务端未启用任务能力时为空）。
 */
tasks?: TaskService
  /**
   * 重启前登记用：当前**全部**在运行会话（不只本会话——定时任务/飞书桥接/其他标签页同样在跑）
   * 及其会话级审批姿态。restart_server 据此拍快照，新服务启动后逐个恢复会话内存态 env。
   * 可选：测试桩/无引擎环境未注入时不登记。
   */
  runningSessions?: () => Promise<Array<{ sessionId: string; user: string; role?: string; approvalSkip?: boolean; startedAt?: number }>>
}

export interface Tool {
  name: string
  description: string
  /** 中文显示名（给人看的短标签，如「读取中」「命令执行中」）。
   *  用于**简略模式的运行中指示**等只放一个词的位置——那里不能摆参数或英文标识符。
   *  缺省时前端回退到工具名；子Agent 工具不声明也不影响使用。 */
  label?: string
  parameters: ToolSchema
  /** 是否需审批：布尔静态声明，或函数按调用参数动态判定（js 等编排工具据此实现「一次审批覆盖内部全部调用」，
   *  引擎在审批点解析两种形态；函数异常按需审批处理）。 */
  requiresApproval?: boolean | ((args: Record<string, unknown>, ctx: ToolContext) => boolean | Promise<boolean>)
  /** 结构化输出（ToolResult.data）的 JSON Schema：经 tool_schemas 工具批量暴露给模型，供编排前理解输出结构。 */
  outputSchema?: ToolSchema
  /** 最低可用交互模式（缺省 none=全模式可用）：realtime=仅实时前端（如 page_capture）、
   *  multi_turn=至少多轮交互（飞书已有按钮/后端渲染适配）。当前模式低于声明时工具被禁用（schema 过滤 + 执行阻止）。
   *  合并型工具（如 show）不做工具级门控，按 ctx.interactionMode 在分支内校验通道能力。 */
  interaction?: Exclude<InteractionMode, "none">
  /** 卡片展示元数据（注册时声明，前端按声明渲染卡片，不硬编码工具名）。 */
  card?: {
    titleParams?: string[]
    args?: "json" | "kv" | "none" | "code" | "edits" | "block"
    codeField?: string
    codeLang?: string
    /** 路径参数名（文件卡声明）：「弹窗查看」模式下该工具产物 file 块收敛为文件链接。 */
    file?: string
    /** 任务 id 参数名（后台任务工具声明）：其值为任务 id（如 bg_task 的 id）——前端据此在参数区单独给出该任务
     *  的身份块（身份描述 + id），使等待中与完成态的卡片不止一个无信息量的 id。 */
    taskIdParam?: string
  }
  /** 运行时定义工具标记（js 脚本 defineTool 注册）：js/动态工具子进程内禁止再调用（防递归嵌套子进程），
   *  RPC 分发层按本标记拦截。内置/子Agent 工具无此标记。 */
  runtimeDefined?: boolean
  /** 历史回放时的参数脱敏（缺省不脱敏：“omit”= 回放进模型上下文时把参数**值**换为占位，仅保留参数名）。
   *  给「参数本身就是被测内容」的工具用：典型是 context（参数里是被删/被替换的原文）——参数随历史
   *  一同重发给模型，不脱敏等于把刚删掉的内容又放回上下文（模型看到的现象是「删了还在」）。
   *  只影响模型上下文（loadHistory），会话记录与 UI 卡片仍保留真实参数。 */
  replayArgs?: "omit"
  /** 安全模式可用性自主声明（子Agent 工具用；全局风险工具不使用本字段——它们内置降级为只读/限范围形态）：
   *  true = 作者判定安全模式下可提供（即使短名风险如 xxx_sh，须自行保证实现只读或在体内按 ctx.safeMode 校验）；
   *  false = 作者判定安全模式下不提供（即使名字无风险命中，如内部会写文件/外发请求的工具）；
   *  未声明 = 按短名风险规则默认（isRiskyToolName 命中则安全模式下不注册）。 */
  safeMode?: boolean
  execute: (args: Record<string, unknown>, ctx: ToolContext) => Promise<ToolResult>
}

export type ToolSet = Record<string, Tool>

/** 子Agent 可配置环境变量项（前端环境变量面板白名单来源，变量名须以 `{AGENT_NAME_UPPER}_` 前缀）。 */
export interface EnvCatalogVar {
  name: string
  /** 变量作用说明（前端 tip 展示）。 */
  description: string
}

export interface SubAgentDef {
  name: string
  description: string
  systemPrompt: string
  /** 依赖的其他子Agent 名单（依赖自动装载）：装载/预加载/subsession_run 预执行本子Agent 时自动连带
   *  装载全部依赖（工具按各自 {agent}_ 命名空间注册、提示词一并注入，不重复定义）——子Agent 间
   *  复用能力走依赖声明而非把依赖方的工具展开进自己的 def。依赖缺失（被启停名单移除/构建裁剪）时
   *  跳过不阻断；循环依赖在装载时报错（cascade 展开检测）。如 reverse_site 依赖 playwright、
   *  self_optimize 依赖 code。 */
  dependencies?: string[]
  /** 子Agent 自有工具（注册为 {agent}_{tool}）。可省略：纯提示词子 Agent（简单/组合式），
   *  省略时子 Agent 运行环境自动注入编排工具（agent_list/agent_load/subsession_run）。 */
  tools?: ToolSet
  requiresApproval?: Record<string, boolean>
  preload?: boolean
  /** 子Agent 可配置环境变量声明（`{AGENT_NAME_UPPER}_*` 前缀）；汇总进环境变量目录（前端面板白名单）。 */
  envVars?: EnvCatalogVar[]
  /** 默认项目根兜底解析（`{AGENT_NAME_UPPER}_PROJECT` 环境变量未配置时生效）：返回绝对路径即视为项目
   *  绑定（提示词注入「项目根」注记、subsession_run 子会话以其为工作目录、加载项目 AGENTS.md——与显式
   *  绑定同语义，沙箱模式同规则拒绝）。 */
  projectRoot?: (env: Record<string, string>) => string | undefined
  /** 写范围守卫声明：会话装载本子Agent（或子会话预加载）后，本政策注入 ToolContext.writeGuard——
   *  文件写类工具写入前以解析后的绝对路径调用，返回非空字符串 = 拒绝写入。 */
  writeGuard?: (env: Record<string, string>, absPaths: string[]) => string | null
}

/** 会话级运行时定义工具（js defineTool）的持久化形态：execute 源码序列化保存，
 *  随会话 chat.json 落盘、重启恢复；子会话运行内定义的工具不落盘（仅本次运行注册表）。 */
export interface DynamicToolDef {
  name: string
  description: string
  parameters: Record<string, unknown>
  source: string
  requiresApproval?: boolean
}
