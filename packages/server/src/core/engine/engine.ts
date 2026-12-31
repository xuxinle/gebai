import type { AttachmentInput, AttachmentRef, DiagramFormat, Message, MessageLike, SubSessionArchive, SubSessionEntry, TodoItem } from "@gebai/sdk"
import { LLMConfigError, parseExtraParams, salvageWriteArgs, type LLMChunk, type LLMProvider, type LLMUsage } from "../llm/llm"
import { VISION_MAX_IMAGE_BYTES, VISION_MIME_SET } from "@gebai/agents"
import { resizeForVision, resizeNote } from "@gebai/agents"
import type { ToolRegistry } from "../base/registry"
import type { SessionStore } from "../session/store"
import { estimateCharsTokens, estimateCtxTokens, isEngineNote, applyContextEdits } from "../session/store"
import type { EnvManager } from "../session/env"
import type { Sandbox } from "../security/sandbox"
import type { EventBus } from "../base/event-bus"
import type { ServerConfig } from "../base/config"
import type { SubAgentManager } from "../agents/subagents"
import type { ToolContext, ToolResult, Tool, PresetProject, ChoiceResult, ChoiceOption, ChoicePlan, InteractionMode, OutputMode, SessionData, DynamicToolDef, SubAgentDef, ToolResultImage, SessionRunOptions } from "../base/types"
import { projectMatches } from "@gebai/sdk"
import { ToolRegistry as BaseToolRegistry } from "../base/registry"
import { normalizeToolArgs, tolerantToolName } from "../base/tool-args"
import { agentListTool, agentLoadTool, subSessionRunTool, subSessionMergeTool, bgTaskTool, createGlobalTools, isGlobalToolExcluded, isConfigGatedToolDisabled, toolSchemasTool, PAGE_CAPTURE_HTML_LIMIT, truncate, TRUNCATE_THRESHOLD, spillLongUserInput, walkDirFiles, todoSnapshot } from "../tools"
import { jsTool, makeDynamicTool } from "../exec/js-tool"
import { ShTaskRunner } from "../exec/sh-tasks"
import { SubSessionRegistry, type SubSessionHandle, type SubSessionSpec, type SubSessionArchiveHolder, type SubSessionFinishOptions, SUBSESSION_MERGE_MAX_CHARS, SUBSESSION_MERGE_SUMMARY_SKIP_CHARS, subSessionFinishGraceMs, subSessionNoticeHead, requestSubSessionFinish } from "../session/subsessions"
import { BackgroundJobRegistry, type BgJobStore } from "../session/jobs"
import { RESERVED_PROJECT_TMP } from "../tools/projects"
import { polishModelOf } from "../tools/persona-outbound-shape"
import { basenameName, uniqueUploadName, resolveInSandbox, sessionPath } from "../base/paths"
import { dirname, isAbsolute, join, relative, resolve, sep } from "node:path"
import { isToolBlockedInSafeMode, safeModeRestrictionMsg, stripApprovalFlags } from "../security/safety"
import { runInToolFetchScope } from "../support/fetch-scope"
import { agentNoteHead } from "../support/agent-note"
import { createHash } from "node:crypto"
import { ContextCompressor, outputReserveTokens, estimateSchemasTokens, estimateMessageLikeTokens, type SummarizeCachePrefix } from "./compressor"
import { log } from "@gebai/sdk/node"
import { clearRunMarker, writeRunMarker } from "../session/run-marker"
import { BUDGET_ENV, evaluateBudget, parseBudgetRules } from "../usage/store"
import type { UsageRecordInput } from "../usage/types"
import { shTaskStatus } from "../exec/sh-tasks"
import {
  APPROVAL_TIMEOUT,
  CAPTURE_TIMEOUT,
  HOST_CALL_TIMEOUT,
  type ApprovalVerdict,
  decideApproval,
  decideCaptureResult,
  decideChoice,
  decideDrawResult,
  decideEnvResult,
  decideHostCallResult,
  startInteractionAlive,
  markSettled,
  notifyInteractionSettled,
  type InteractionVerdict,
  waitForCapture,
  waitForChoice,
  waitForDraw,
  waitForEnv,
  waitForHostCall,
  type CaptureResult,
  type DrawResult,
  type HostCallResult,
  type StreamSnapshot,
  type TaskState,
} from "./interactions"
import {
  agentDescription as agentDescriptionFn,
  allPresetProjects as allPresetProjectsFn,
  buildAgentSection as buildAgentSectionFn,
  buildPresetNote as buildPresetNoteFn,
  buildSystemPrompt as buildSystemPromptFn,
  buildWorkspaceSection as buildWorkspaceSectionFn,
  withBuiltinProjects as withBuiltinProjectsFn,
  type PromptDeps,
} from "./prompt"

/** 参数解析失败回传的模型原始片段上限：片段只用于让模型定位自己写错的位置（首个语法破绽），
 *  全量回吐会让一次失败吃掉上千字符上下文（且下一轮模型会重写整段）。 */
const ARGS_ERROR_CLIP = 300

/**
 * 多人会话的消息前缀：`【角色·名称】正文`（角色缺省时只写名称）。
 *
 * 为何前缀写进消息正文而不是只挂字段：模型看到的是消息内容，字段到不了它眼前——
 * 前缀是模型区分“谁在说”的**唯一渠道**；落盘保留同样文本，历史回放与会话压缩后也不丢发言归属。
 * 前缀只加在最前面（开头空行一并去掉），不碰正文其余部分。
 */
export function prefixSpeaker(text: string, speaker: { name: string; role?: string }): string {
  const name = speaker.name.trim()
  if (!name) return text
  const role = (speaker.role ?? "").trim()
  const head = role ? `【${role}·${name}】` : `【${name}】`
  const body = text.replace(/^\s+/, "")
  return `${head}${body}`
}
function clipArgsError(s: string | undefined): string {
  const t = (s ?? "").replace(/\s+/g, " ").trim()
  if (!t) return "（无）"
  return t.length > ARGS_ERROR_CLIP ? `${t.slice(0, ARGS_ERROR_CLIP)}…（共 ${t.length} 字符）` : t
}

/** 文件内容指纹（fileGuard 防陈旧覆盖）：BOM 无关（去 \uFEFF 前缀后哈希——read 登记去 BOM 正文、
 *  write 比对原文，边界归一后一致），sha256 十六进制前 16 位（非加密用途，防撞足够）。 */
function fingerprint(content: string): string {
  const body = content.startsWith("\uFEFF") ? content.slice(1) : content
  return createHash("sha256").update(body).digest("hex").slice(0, 16)
}

/** 交接标记前缀（原会话标题）：上下文已交接给新会话，本会话只读留档。
 *  与子会话合并标记同属「引擎写的标注」：列表里一眼看出这个会话的上下文已流动到另一个会话，
 *  不必点进去读消息才明白。 */
const HANDOFF_MARK = "【已交接】"

/** 工具调用轮次上限：不限制（超长任务不截停）。失控防线独立存在：重复检测终止（MAX_REPEAT_STALLS）、
 *  用户取消、上下文压缩、模型自然收尾；rounds 仅作计数回传（toolRounds）。 */
const MAX_TOOL_ROUNDS = Number.POSITIVE_INFINITY
/** 待办续做：主循环完成后仍有未完成待办（pending/in_progress）时，追加提醒消息继续完成的轮次上限。
 *  1 轮：提醒「一事一议」——注入一次即足够唤醒模型去处理待办，反复提醒只是打扰（模型未续做
 *  即视为已决策收尾；若需更强催办可调高，防复述提示需 ≥2 轮才生效）。 */
const MAX_TODO_CONTINUE = 1
/** 收尾验证提醒轮次上限：改了代码文件但全程未跑测试/检查的任务，结束时最多注入一次提醒（防反复打扰）。 */
const MAX_VERIFY_NUDGE = 1
/** 收尾验证提醒——代码文件判定（write/edit 命中这些扩展名的 path 才计入；md/txt 等文档不触发；
 *  **会话工作区（session tmp/）内的文件另行排除**——见 inSessionTmp：那是临时产物/测试夹具，非代码改动）。 */
const VERIFY_CODE_FILE_RE = /\.(ts|tsx|js|jsx|mjs|cjs|py|go|rs|java|kt|kts|c|h|cpp|hpp|cc|cs|rb|php|swift|scala|vue|svelte|dart|lua|sh|bash|sql)$/i
/** 收尾验证提醒——测试/检查类命令判定（sh/py 的 command 文本匹配；宽匹配宁漏勿紧：误判已验证只少一次提醒）。
 *  口径四类：① 主流测试 runner 与类型检查/lint 工具；② 通用构建入口（make/cmake/ninja/cargo build/
 *  msbuild 等——编译型语言的构建即全量类型检查）；③ 自研工具链 `st`（霜天的 build/test/lint/check
 *  子命令——漏判时全程跑过 `st test` 的任务收尾仍被误报「尚未运行任何测试」）；④ 任意 ×test/×check/
 *  ×verify/×lint 形态的命令与脚本名（工程自研验证脚本 run_checks.py / verify_all.sh；分隔符或扩展名
 *  限定，`latest` 这类字面包含不误命中）。 */
const VERIFY_CMD_RE = /\b(?:bun test|bun run|npm test|npm run|yarn test|yarn run|pnpm test|pnpm run|npx|pytest|vitest|jest|ctest|go test|go vet|cargo (?:test|build|check|clippy)|deno (?:test|lint)|gradle(?:w)?\s+\S*(?:test|check)|mvn (?:test|verify)|dotnet test|phpunit|mix test|busted|tsc|typecheck|type-check|eslint|biome check|ruff|mypy|flake8|clang-tidy|cppcheck|make|cmake|meson|ninja|zig (?:build|test)|bazel|buck2|msbuild|xcodebuild|lint)\b|\bst(?:\.exe)?(?=\s+(?:build|test|lint|check|run\s+\S*(?:test|check|lint|verify)))|\b\w+[-_](?:tests?|checks?|lint|verify)\b|\b(?:verify|test|check|lint)[-_]\w+\.(?:sh|py|js|mjs|ts|lua)\b/i
/** 收尾验证提醒——验证类工具判定：**名称后缀**（不能取「最后一段短名」——`self_optimize_run_tests` 的短名是
 *  `tests`，按短名相等判定会漏，实测导致 5 次误报提醒；后缀口径让命名空间形态与全局同名工具一视同仁；
 *  后缀不止 `run_tests`——`st_check`/`xxx_verify` 等自研工具链探针同样以名表达验证语义）。 */
const VERIFY_TOOL_RE = /(^|_)(run_tests|run_test|tests?|verify|checks?|lint)$/
/** 收尾验证提醒——js 编排脚本的**命令调用点**（脚本内真去执行命令/子进程，而非仅仅提及关键词；
 *  `tools.call("sh", …)` 动态名形态同样是执行点）。 */
const JS_EXEC_MARK_RE = /\b(?:sh|py|bg_task|tools\.\w+)\s*\(|["']?command["']?\s*:/
/** 收尾验证提醒——写类工具的拒绝形态（守卫/安全模式拦截未落盘，不计入修改文件）。 */
const MOD_REJECTED_RE = /^(write|edit|patch) 拒绝|安全模式|受限模式/
/** 重复检测滚动窗口：记录最近 N 次工具调用签名（工具名+参数 JSON），窗口尾部连续相同签名达到阈值判定为无效重复。 */
const MAX_REPEAT_WINDOW = 8
/** 重复检测命中阈值：相同签名（工具+参数）在窗口尾部连续出现第 MAX_REPEAT_HITS 次（其间无任何其他调用）时中断该次执行并注入引导提示。 */
const MAX_REPEAT_HITS = 3
/** 重复中断上限：中断次数超过该值即终止工具循环（模型持续重复时防止无效空转）。 */
const MAX_REPEAT_STALLS = 2
/** 同批工具并行执行上限（DESIGN「同批工具并行执行」）：单次模型响应返回的多个工具调用并行执行，
 *  此为并发护栏（进程/文件句柄等资源保护），超出按调用顺序排队；需严格串行的操作由模型用 js 脚本编排。 */
const MAX_PARALLEL_TOOLS = 8
/** 工具执行超时兜底（毫秒）：脚本类工具由 sandbox 自身 timeoutMs 先杀进程并返回超时结果（py/js 默认 5 分钟；
 *  sh 走同步回退路径时为其同步等待窗口，默认 60 秒）；此兜底覆盖不响应超时的工具（如网络请求挂起）。
 *  超时不结束任务——结果作为「执行超时」返回给模型继续。 */
const TOOL_TIMEOUT_MS = 9 * 60 * 1000
/** 用户中断（停止按钮）后等待工具自身收尾的宽限期（毫秒）：工具侧的中断处理（`Sandbox.exec` 杀进程树、
 *  js/py 桥杀子进程）在取消信号到达的同一轮内返回其**真实中断结果**（`[interrupted by user]` / `[interrupted]`
 *  标记 + 中断前已产生的输出）——宽限期内等它并把这份返回并入工具结果（部分输出不丢失）；
 *  宽限内不返回（不响应取消信号的挂起工具，如网络请求）则以统一中断标记即时收口，取消等待不被拖慢。 */
const TOOL_ABORT_GRACE_MS = 300
/** 长工具执行心跳间隔（毫秒）：执行期间定期发布 event.tool.alive，供前端空闲看门狗（60s 无数据取消任务）刷新活跃——
 * 阻塞类工具（sh/py 跑构建/测试等）执行期间无其他事件，不心跳会被前端误判挂起取消（工具自身超时未及生效）。 */
const TOOL_HEARTBEAT_MS = 25_000
const SUBAGENT_DEPTH = 3
/** 模型接口异常/空响应的重试次数与退避基数（指数退避，DESIGN「常量参考」）。 */
const LLM_RETRY_COUNT = 2
const LLM_RETRY_BACKOFF_MS = 800
/** 上下文压缩触发（输出预留驱动）：窗口剩余（cap - 已用 input tokens）不足以支撑一次回复（输出预留）
 *  时触发——不用窗口百分比（如 90%）：真正约束是「留给输出的空间」，而输出上限由模型与配置决定
 *  （GEBAI_LLM_MAX_OUTPUT_TOKENS），并非窗口的固定比例。预留口径见 compressor.outputReserveTokens。 */
function lacksOutputRoom(cap: number, reserve: number, inputTokens?: number): boolean {
  return cap > 0 && reserve > 0 && inputTokens !== undefined && cap - inputTokens < reserve
}
/** 附件图片内联上限（与 vision 子代理 analyze 一致）：超出不内联，降级为文本说明。 */
const ATTACHMENT_INLINE_LIMIT = VISION_MAX_IMAGE_BYTES
/** 历史图片内联窗口：仅最近 N 条含图片的用户消息内联进上下文，更早的降级为文本说明
 *  （图片永久占据上下文且不受压缩保护，长会话会被历史图片占死窗口）。 */
const INLINE_IMAGE_RECENT = 3
/** 单次子会话运行可预加载的子Agent 数量上限（防异常/恶意调用拼装超大提示词）。 */
const MAX_AGENTS_PER_RUN = 5
/** LLM 流式调用读空闲超时（毫秒）：SSE 建立后超过该时长无任何 chunk 判定接口假死，中止本次调用
 *  （无产出走重试，有产出上抛为任务错误，不再无限挂起）。 */
const LLM_IDLE_TIMEOUT_MS = 120_000
/** 输出速率（tok/s）可计量的最短生成窗口（毫秒）：窗口 = 首个输出 chunk 到末个输出 chunk，
 *  短于此值说明接口一次性返回整段（非流式），除不出解码速度，不推送速率帧。 */
const MIN_TPS_WINDOW_MS = 50
/** 生成中速率帧推送节流（毫秒）：一次模型调用内按此周期上报服务端口径速率（前端只展示不估算），
 *  长回答不再只在调用结束时才有一个数（断线重放也因周期远大于增量合并窗口而不增压力）。 */
const TPS_PUSH_INTERVAL_MS = 1000
/** 生成中速率帧的最小窗口（毫秒）：刚起步的几十毫秒窗口算出的值全是噪声，不够就不报。 */
const TPS_MIN_GEN_MS = 300

/** 速率换算（tokens ÷ 毫秒窗口 → tokens/秒，保留一位小数）。 */
function rateOf(tokens: number, ms: number): number {
  return ms > 0 ? Math.round((tokens / ms) * 10_000) / 10 : 0
}

function attachmentSizeText(n: number): string {
  if (n >= 1024 * 1024) return `${(n / 1024 / 1024).toFixed(1)}MB`
  if (n >= 1024) return `${Math.ceil(n / 1024)}KB`
  return `${n}B`
}

/** 附件文本说明（模型可见：路径/MIME/大小；图片另附视觉子代理指引）。 */
function attachmentNote(ref: { name: string; path: string; mime: string; size: number }, isImage: boolean): string {
  const vision = isImage ? "。如需查看图片内容，请调用 vision_analyze（vision 子代理，装载 vision 后 image 参数传该路径）" : ""
  return `[用户附件${isImage ? "图片" : "文件"}: ${ref.name}（${ref.mime}，${attachmentSizeText(ref.size)}，会话路径 ${ref.path}）${vision}]`
}

/** 工具结果图片块降级文本（read 等读取的图片未内联时：接口拒绝图片/溢出护栏降级）。 */
function toolImageNote(b: { path?: unknown; name?: unknown; mime?: unknown }): string {
  return `[图片文件 ${String(b.name ?? b.path ?? "")}（${String(b.mime ?? "")}）未内联：模型接口不支持图片内容。可用 vision_analyze 查看（vision 子代理，image 参数传 ${String(b.path ?? "")}）]`
}

/** 粗略估算消息 token 数（CJK 感知，见 store.estimateCharsTokens；图片块按张常量，不按 base64 长度）。
 *  仅用于估算「真实 usage 基线之外尚未发送的增量」与无 usage 真值时的兜底（全量）。 */
function estimateTokens(msgs: MessageLike[]): number {
  let tokens = 0
  for (const m of msgs) tokens += estimateMessageLikeTokens(m)
  return tokens
}

/** 任务级 GEBAI_LLM_EXTRA_PARAMS 解析：非法 JSON 静默忽略（不阻塞任务），仅记录控制台提示。 */
function parseExtraParamsSafe(raw: string | undefined): Record<string, unknown> {
  try {
    return parseExtraParams(raw)
  } catch (err) {
    log.warn(`[gebai] 忽略无效的 GEBAI_LLM_EXTRA_PARAMS: ${(err as Error).message}`)
    return {}
  }
}

/** 解析工具审批要求（DESIGN「工具审批」）：布尔静态声明，或函数按调用参数动态判定
 *  （js 等编排工具据此实现「内部调用覆盖审批」）；函数异常按需审批处理（fail-safe）。 */
async function toolRequiresApproval(tool: Tool, args: Record<string, unknown>, ctx: ToolContext): Promise<boolean> {
  const ra = tool.requiresApproval
  if (typeof ra !== "function") return !!ra
  try {
    return !!(await ra(args ?? {}, ctx))
  } catch {
    return true
  }
}

/** 必填参数缺失校验（模型漏传参数的防御，两循环共用）：schema `required` 声明的键在调用参数中
 *  缺失/null 时返回缺失清单——工具不执行、回传明确错误引导模型补参重试。缺失参数若直接进工具会被
 *  `String(undefined)` 成字面量 "undefined" 落进路径解析，报出与真实原因无关的 ENOENT（如
 *  edit 漏传 path → `tmp\undefined`），模型无法从报错定位到「少传了参数」。 */
function missingRequiredArgs(tool: Tool, args: Record<string, unknown>): string[] {
  const required = (tool.parameters as { required?: string[] }).required ?? []
  return required.filter((k) => args[k] === undefined || args[k] === null)
}

/** 必填参数缺失的错误文案（作为工具结果回传，模型下一轮自纠）。 */
function missingArgsMsg(name: string, missing: string[]): string {
  return `工具 ${name} 缺少必填参数: ${missing.join("、")}——本次调用未执行，请补齐参数后重试（各参数含义见工具描述）。`
}

/** 工具调用容错（模型误差自适应，两循环共用）：工具名与参数键归一到蛇形契约——
 *  tolerantToolName 把分隔符/驼峰偏差（agent.run/agentRun）归一蛇形；参数键按已解析工具的 schema
 *  做指纹归一（oldString→old_string）。在 assistant(toolCalls) 落盘/入上下文前执行，历史记录、事件
 *  推送与实际执行同用规范名；未知名（无 schema 可依）只归一名、参数原样，门控阶段照常报未知工具。 */
function normalizeToolCalls(registry: Pick<ToolRegistry, "resolve">, toolCalls: Array<{ name: string; arguments: Record<string, unknown> }>): void {
  for (const tc of toolCalls) {
    const fixed = tolerantToolName(tc.name)
    if (fixed !== tc.name) tc.name = fixed
    const rt = registry.resolve(tc.name)
    if (rt && tc.arguments && typeof tc.arguments === "object") tc.arguments = normalizeToolArgs(rt.tool, tc.arguments)
  }
}

/** 工具调用签名（重复检测滚动窗口的记录单元）：工具名 + 参数 JSON。 */
function toolCallSignature(name: string, toolArguments: Record<string, unknown>): string {
  return `${name}:${JSON.stringify(toolArguments ?? {})}`
}

function sleep(ms: number, signal?: AbortSignal | null): Promise<void> {
  if (signal?.aborted) return Promise.reject(new DOMException("Aborted", "AbortError"))
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      signal?.removeEventListener("abort", onAbort)
      resolve()
    }, ms)
    const onAbort = () => {
      clearTimeout(timer)
      reject(new DOMException("Aborted", "AbortError"))
    }
    signal?.addEventListener("abort", onAbort, { once: true })
  })
}


/** 用户中断（停止按钮取消任务）的工具返回统一标记：与 `Sandbox.exec` 的中断标记同形（DESIGN「中断与取消」），
 *  模型与用户据此把「用户中断」与执行超时、引擎错误等其他终止原因区分开。 */
const USER_INTERRUPT_MARK = "[interrupted by user]"

/** 已执行时长文案（毫秒 → 「（已执行 12.3 秒）」，分钟级写「2 分 5 秒」）：中断返回带上它，
 *  模型与用户据此知道这次调用在执行了多久的位置被停（无执行起点的调用不传，不写该段）。 */
function elapsedNote(elapsedMs?: number): string {
  if (elapsedMs === undefined) return ""
  const s = elapsedMs / 1000
  const text = s < 60 ? `${s.toFixed(1)} 秒` : `${Math.floor(s / 60)} 分 ${Math.round(s % 60)} 秒`
  return `（已执行 ${text}）`
}

/** 被用户中断、未及执行的工具调用结果（保持 assistant/tool 配对完整）。 */
function userInterruptedSkippedMsg(name: string): string {
  return `${USER_INTERRUPT_MARK} 工具 ${name} 已被用户取消（任务已停止）：本次调用未执行。`
}

/** 被用户中断、执行中被终止且未取得工具返回的结果（工具未在宽限期内交回自身的中断结果）。
 *  elapsedMs 为该调用被中断时已执行的时间（无执行起点的调用——未及启动、审批等待中被取消——不传）。 */
function userInterruptedMsg(name: string, elapsedMs?: number): string {
  return `${USER_INTERRUPT_MARK} 工具 ${name} 已被用户取消（任务已停止）：执行被用户中断${elapsedNote(elapsedMs)}，未取得工具返回。`
}

/** 被用户中断的工具自身交回了内容：保留其真实返回（中断前已产生的输出 + 工具侧中断标记）作为工具结果。 */
function interruptedToolResult(name: string, r: ToolResult, elapsedMs?: number): ToolResult {
  const output = r.output ?? ""
  return output.trim()
    ? { ...r, output: `${USER_INTERRUPT_MARK} 工具 ${name} 已被用户取消（任务已停止）：执行被用户中断${elapsedNote(elapsedMs)}，以下为该工具中断时返回的内容（可能不完整）：\n${output}` }
    : { ...r, output: userInterruptedMsg(name, elapsedMs) }
}

/** 被用户中断的工具在中断时报错：保留其报错文本（js/py 等把中断前的输出带进报错信息，丢弃会丢失部分结果）。 */
function userInterruptedErrorMsg(name: string, message: string, elapsedMs?: number): string {
  return `${USER_INTERRUPT_MARK} 工具 ${name} 已被用户取消（任务已停止）：执行被用户中断${elapsedNote(elapsedMs)}，工具报错如下（其中可能含中断前的输出）：\n${message}`
}

export interface AgentEngineOptions {
  provider: LLMProvider
  /** 任务级主模型 Provider 解析：env 配置 GEBAI_LLM_* 时返回重建的 Provider（覆盖启动配置）；
   *  无覆盖返回 undefined（调用方沿用 opts.provider 实例）。 */
  resolveProvider?: (env: Record<string, string>) => LLMProvider | undefined
  /** 子会话模型路由解析（DESIGN「子会话运行」多路接口）：按名（GEBAI_LLM_ROUTES 路由名或
   *  字面模型名）返回独立 Provider；未注入或名字为空返回 undefined（子会话沿用任务级 Provider）。 */
  resolveModelProvider?: (env: Record<string, string>, name: string) => LLMProvider | undefined
  registry: ToolRegistry
  store: SessionStore
  env: EnvManager
  sandbox: Sandbox
  events: EventBus
  config: ServerConfig
  subAgents: SubAgentManager
  /** 对外动作渠道注册表（act/observe 工具用）：进程级服务，启动时装配一次。
   *  未注入时 act/observe 返回明确的装配说明（不假装成功，也不抛栈）。 */
  channels?: import("@gebai/channels").ChannelRegistry
  /** 人格出站治理依赖（相期卡工具/授权卡推送，act 的 feishu 发送前审核用）：
   *  compose 装配时注入；未注入时审核环节如实拒绝（不静默放行）。 */
  personaOutboundDeps?: import("../tools/persona-outbound-review").OutboundGateDeps
  /** 模型接口异常/空响应的重试退避基数（毫秒，缺省 800；测试注入小值加速重试用例）。 */
  retryBackoffMs?: number
  /** 统一任务调度器（GEBAI_TASKS_ENABLED=true 时注入，task_* 工具经 ToolContext 绑定）。 */
  tasks?: import("../schedule/tasks").TaskManager
  /** 多人会话（群）存储：群会话的用户消息前缀与系统提示词注记、事件受众均从它取。
   *  未注入时所有会话按普通单人会话处理（单机/单测不受影响）。 */
  groups?: import("../session/groups").GroupStore
  /** page_capture 等待前端捕获回传的超时（毫秒，默认 30 秒；测试可注入短超时）。 */
  captureTimeoutMs?: number
  /** 工具执行超时兜底（毫秒，默认 9 分钟；测试可注入短超时验证超时返回给模型）。 */
  toolTimeoutMs?: number
  /** 用户中断后等待工具自身中止返回的宽限期（毫秒，默认 300；测试可注入以验证真实返回并入与兜底收口）。 */
  cancelGraceMs?: number
  /** 长工具执行心跳间隔（毫秒，默认 25s；测试可注入短间隔验证心跳事件发布）。 */
  heartbeatMs?: number
  /** LLM 流式调用读空闲超时（毫秒，默认 120s；测试可注入短超时验证假死中止）。 */
  llmIdleTimeoutMs?: number
  /** 认证模式（"server"=服务模式多用户隔离）。无交互通道（REST）的审批策略按此分级：本地模式保持「自动通过」，
   * 服务模式下需审批工具一律拒绝执行（防普通用户经 REST 免审批执行 sh/py 等敏感工具）。 */
  authMode?: "local" | "server"
  /**
   * 按工具名强制审批（宿主注入；返回 true = 这个工具必须问人）。
   *
   * 为何需要它：`autoApprove` 是**会话级**开关，只能“全审”或“全免”。
   * 人格会话需要的是“整体不弹卡，但 `sh` / `file.delete` 这类必须问人”——
   * 那是一个**工具级**的结论，只能由宿主（它知道自己是哪种会话）来回答。
   *
   * 优先级：高于所有免审判定（`GEBAI_APPROVAL_SKIP` / 无交互自动通过），
   * 仅低于请求级 `deny`（那个是“什么都别执行”）。
   */
  forceApprovalFor?: (sessionId: string, toolName: string) => boolean | Promise<boolean>
  /** 任务收尾回调（完成/取消/出错都会调，在运行态释放之后）：供会话输入队列在任务结束后派发下一条排队输入。
   *  必须晚于 `tasks.delete`——否则回调里判定的「会话空闲」还是假（队列 drain 会空转）。 */
  onTaskSettled?: (ev: { sessionId: string; user: string; outcome: "done" | "error" | "cancelled" }) => void
  /** 用量记账器（DESIGN「用量计量与会话统计」）：未注入时引擎不计账也不推 `event.session.usage`
   *  （单测/嵌入形态按需省略，功能不受影响）。 */
  usage?: import("../usage/store").UsageStore
  /** 预算规则（缺省从 `GEBAI_USAGE_BUDGET` 解析；注入时优先——测试与多租户部署按需覆盖）。 */
  budgetRules?: import("../usage/types").BudgetRule[]
}

/** 单个运行中会话的运行态概要（WS 快照 runtime 值）：待决交互的形状与 session.attach 的 pending 一致
 *  （前端用同一套渲染分派），后台任务/子会话仅带概要字段（详情仍以工具输出为准）。 */
export interface RuntimeSessionInfo {
  startedAt: number
  pending: Array<Record<string, unknown>>
  /** 在途工具调用数（已发出尚未产出结果的调用）。 */
  toolCalls: number
  bgTasks: Array<{ id: string; status: string; detail: string }>
  subRuns: Array<{ runId: string; name: string; status: string }>
}

export class AgentEngine {
  private tasks = new Map<string, TaskState>()

  /** 任务级「收尾验证提醒」数据（DESIGN「收尾验证提醒」）：sessionId → { 修改的代码文件, 是否已运行测试/检查类命令 }。
   *  run() 开始置位、runToolInterruptible 收集（write/edit 成功改代码文件、sh/py 执行测试/检查命令）、
   *  任务结束清理——与待办续做同机制的兜底：模型改了代码却全程没跑验证时注入一次提醒。 */
  private taskMods = new Map<string, { files: Set<string>; verified: boolean }>()

  /** 已向模型提示过的「辅助模块陈旧」条目（`{agent}\0{note}`）：每条只提示一次。
   *  进程内该子Agent 的辅助模块不会再有第二种状态（要么旧要么重启后新），所以一次足够；
   *  反复提示只会污染每次工具结果。 */
  private hotReloadNotesSurfaced = new Set<string>()

  /** 预算规则（构造时从 opts 或 `GEBAI_USAGE_BUDGET` 解析一次）：空数组 = 不设预算，不告警不阻断。 */
  private budgetRules: import("../usage/types").BudgetRule[]

  /** 会话级已读文件追踪（fileGuard 防误覆盖/防陈旧覆盖，DESIGN「write 防误覆盖守卫」）：sessionId → (已读绝对路径 →
   *  读取/写入时内容指纹)。read/edit/write 成功后登记（含指纹），write/edit 写前按「未读 → 防盲写、
   *  指纹漂移 → 防陈旧覆盖」两档拦截（并行分支/主线/脚本命令/外部编辑改动均会漂移指纹）；
   *  继承上下文的子会话独立快照（runSubSession 拷贝本表——子会话已读基线 = fork 点父会话可见内容，互不串扰）；
   *  会话删除经 forgetSession 释放（进程内无界增长防护）。 */
  private readFiles = new Map<string, Map<string, string | null>>()
  /** 单会话已读登记上限（防长会话无界增长；超出整表重置——守卫降级为「需重读」，保护语义不破坏）。 */
  private static readonly READ_TRACK_CAP = 2000

  /** 会话级运行时定义工具（js defineTool，DESIGN「js 脚本工具」运行时工具定义）：sessionId → (工具名 → {Tool, 定义})。
   *  定义随会话 chat.json 落盘（SessionData.dynamicTools）、run() 水合恢复，随会话删除释放；
   *  模型可见性经 sessionRegistry 覆盖层并入；执行用 Tool、持久化用 def（execute 源码序列化）。 */
  private dynamicTools = new Map<string, Map<string, { tool: Tool; def: DynamicToolDef }>>()

  /** 会话归属是否为人格会话（`SessionData.persona`）。用于在 schema 层没收拟人专属工具（driver_* / worker_*），
   *  与 `PERSONA_ONLY_TOOLS` 配套：普通会话既看不到也调不到。prefetching 是防抖：同一会话只读一次盘。 */
  private personaSessionCache = new Map<string, boolean>()
  /** 预取中的读盘 promise（同一会话只发一次；异步调用方 / 用例可 await 它拿到权威值）。 */
  private personaSessionPrefetch = new Map<string, Promise<void>>()
  /** 单会话动态工具上限（防注册风暴；重启水合同限）。 */
  private static readonly DYNAMIC_TOOLS_CAP = 50

  /** 会话级 sh 异步后台任务服务（会话 tmp/sh-tasks/ 落盘，跨调用/跨重启可见）：user:sessionId → runner。 */
  private shTaskServices = new Map<string, ShTaskRunner>()

  /** 子会话运行句柄（进程内，引擎级共享：runId → handle；DESIGN「子会话运行」）：一个注册表覆盖
   *  「执行新会话」与「并行分支」两种形态，sync/async 同径（同步=启动后等待、异步=后台）。
   *  运行存活与本进程绑定（重启即中断，不落盘恢复）；SubSessionRegistry 为按视角过滤的薄视图。 */
  private subSessionStore = new Map<string, SubSessionHandle>()

  /**
   * 通用后台任务句柄（进程内，引擎级共享；DESIGN「后台任务」第三类）：与子会话同一分层方式——
   * 进程级 store + 按会话过滤的薄视图（`BackgroundJobRegistry`）。服务重启即消失；
   * 权威进度在被调方自己落盘的产物（如 triage 的 job.json）。
   */
  private bgJobStore: BgJobStore = new Map()

  /**
   * 供非会话通道（REST 接口等）使用的后台任务视图：`scope` 为会话 id 或调用方自定义作用域
   * （REST 侧传 `api:<user>`，与任何会话隔离，避免跨用户/跨通道看到对方运行记录）。
   */
  backgroundJobs(scope: string): BackgroundJobRegistry {
    return new BackgroundJobRegistry(this.bgJobStore, scope)
  }

  /** 父会话合并队列（DESIGN「子会话运行」）：sessionId → 待合入父上下文的子会话报告消息（继承上下文形态）。
   *  子会话完成/阶段性合入时入队；runLoop 在工具批处理边界排空（tool 结果之后追加，保持 tool_calls 配对完整，
   *  父会话下轮模型调用即见）；任务结束（run finally）冲刷落盘（异步子会话结果不因任务收尾丢失）。 */
  private parentMerges = new Map<string, Message[]>()

  /** 消息上限截断的已通知条数（会话 → 累计被丢弃数）：条数增长才再通知一次（见 notifyTrim）。 */
  private trimNotified = new Map<string, number>()

  /** 上下文压缩器（压缩/溢出恢复，自本类拆分；见 compressor.ts）。 */
  private compressor: ContextCompressor
  /** 系统提示词构建依赖包（项目解析等引擎方法注入；见 prompt.ts）。 */
  private promptDeps: PromptDeps
  /** 事件发布适配（interactions 自由函数用）。 */
  private publishFn = (sessionId: string, type: string, payload: Record<string, unknown>) => this.publish(sessionId, type, payload)

  constructor(private opts: AgentEngineOptions) {
    this.compressor = new ContextCompressor({
      store: opts.store,
      env: opts.env,
      getDefaultProvider: () => opts.provider,
      resolveProvider: opts.resolveProvider ? (env) => opts.resolveProvider?.(env) : undefined,
      idleTimeoutMs: opts.llmIdleTimeoutMs ?? LLM_IDLE_TIMEOUT_MS,
      isTaskRunning: (id) => this.tasks.has(id),
      taskSignal: (id) => this.tasks.get(id)?.controller.signal,
      publish: this.publishFn,
      loadHistory: (id, user, inlineMultimodal, upToIndex) => this.loadHistory(id, user, inlineMultimodal, upToIndex),
      callModel: (provider, messages, schemas, signal, onChunk, extraParams, sessionId) =>
        this.callModel(provider, messages, schemas, signal, onChunk, extraParams, sessionId),
      readEnv: (name) => process.env[name],
      usage: opts.usage,
      recordUsage: (input, usage) => this.recordUsage(input, usage),
    })
    this.budgetRules = opts.budgetRules ?? parseBudgetRules(process.env[BUDGET_ENV])
    this.promptDeps = {
      config: opts.config,
      sandbox: opts.sandbox,
      subAgents: opts.subAgents,
      channelNote: (id) => this.tasks.get(id)?.channelNote,
      groupNote: (id) => this.opts.groups?.noteFor(id, this.tasks.get(id)?.user),
      resolveSubAgentProject: (user, env, name) => this.resolveSubAgentProject(user, env, name),
      presetProjectsFor: (user, env, name) => this.presetProjectsFor(user, env, name),
      loadProjectAgentsMd: (projectRoot) => this.loadProjectAgentsMd(projectRoot),
      workspaceSection: (id, u) => this.buildWorkspaceSection(id, u),
    }
  }

  /** 后挂统一任务调度器（生产接线：engine 先构造、TaskManager 后建经 attach 回填——task_* 工具的
   *  ToolContext 绑定读 opts.tasks，不回填则 GEBAI_TASKS_ENABLED=true 下工具仍恒报「能力未启用」）。 */
  setTasks(tasks: import("../schedule/tasks").TaskManager): void {
    this.opts.tasks = tasks
  }

  isRunning(sessionId: string): boolean {
    return this.tasks.has(sessionId)
  }

  /** 会话所用的模型配置名（记账的 `byModel` 维度）：取任务 env 里指名的清单条目，
   *  未指名时按启动缺省（记作 `default`）。 */
  private modelLabelOf(env: Record<string, string> | undefined): string {
    const name = env?.GEBAI_LLM_CONFIG?.trim()
    return name && name.length <= 64 ? name : "default"
  }

  /** 用量记账（DESIGN「用量计量与会话统计」）：一次模型调用成功后记一笔，并推送累计值。
   *  未注入 usage 记账器时整段跳过（引擎不因统计而持有额外依赖）。 */
  private async recordUsage(input: UsageRecordInput, usage?: LLMUsage): Promise<void> {
    const store = this.opts.usage
    if (!store) return
    try {
      const totals = await store.record(input, usage)
      // 累计值推送：前端按会话展示「本次会话累计消耗」，与瞬时上下文占用（event.session.ctx）分开
      this.publish(input.sessionId, "event.session.usage", {
        input: totals.input,
        output: totals.output,
        cached: totals.cached,
        calls: totals.calls,
        ...(usage?.inputTokens !== undefined ? { lastInput: usage.inputTokens, lastOutput: usage.outputTokens ?? 0 } : {}),
      })
      await this.checkBudget(input.sessionId, input.user, totals)
    } catch {
      /* 记账失败不影响任务执行：统计是观测面，不得反过来阻断主流程 */
    }
  }

  /** 预算评估与告警（DESIGN「用量计量与会话统计」·预算）：超阈推 `event.usage.budget`。
   *  缺省只告警；`action: "block"` 的规则在 run 入口拒绝新任务（见 `run` 的预算闸门）。 */
  private async checkBudget(sessionId: string, user: string, totals: import("../usage/types").SessionUsage): Promise<void> {
    if (!this.budgetRules.length) return
    const status = await evaluateBudget({
      rules: this.budgetRules,
      sessionUsage: totals,
      sessionId,
      user,
      // `user:` / `global` 两个 scope 要的是**该用户全部会话之和** / **全站之和**，不是当前会话。
      // 以前直接传 `toTotals(totals)`（当前会话），于是这两个 scope 实际只是「换了个名字的会话级」：
      // 用户开 10 个会话各烧 50 万也不会告警；`block` 更可绕过（新会话累计为 0 → 永不超限）。
      userUsage: () => this.opts.usage!.userTotals({ user }),
      globalUsage: () => this.opts.usage!.userTotals({}),
      pricing: this.opts.usage?.pricingTable(),
      sessionModel: this.modelLabelOf(await this.opts.env.resolve(sessionId, user).catch(() => ({}))),
    })
    if (status.warnings.length || status.blocked.length) {
      this.publish(sessionId, "event.usage.budget", {
        warnings: status.warnings.map((w) => ({ scope: w.scope, metric: w.metric, limit: w.limit, used: w.used })),
        blocked: status.blocked.map((b) => ({ scope: b.scope, metric: b.metric, limit: b.limit, used: b.used })),
      })
    }
  }

  /** 预算闸门（run 入口）：`action: "block"` 的规则已超阈时拒绝执行并给出说明。
   *  只检查**显式配置**的阻断规则——未配预算等于不限制。 */
  async budgetBlockReason(sessionId: string, user: string): Promise<string | undefined> {
    if (!this.budgetRules.length) return
    const blocked = this.budgetRules.filter((r) => r.action === "block")
    if (!blocked.length) return
    const usage = this.opts.store.usageOf(sessionId) ?? this.opts.usage?.liveUsage(sessionId)
    const status = await evaluateBudget({
      rules: blocked,
      sessionUsage: usage,
      sessionId,
      user,
      // 同 `checkBudget`：`user:` / `global` 必须对真实的用户/全站总量，否则阻断可被新会话绕过
      userUsage: () => this.opts.usage!.userTotals({ user }),
      globalUsage: () => this.opts.usage!.userTotals({}),
      pricing: this.opts.usage?.pricingTable(),
      sessionModel: this.modelLabelOf(await this.opts.env.resolve(sessionId, user).catch(() => ({}))),
    })
    const hit = status.blocked[0]
    if (!hit) return
    const unit = hit.metric === "cost" ? "（金额）" : " tokens"
    // 文案按 scope 区分：`session:` 才是“这个会话”，`user:`/`global` 是“你这个账号 / 全站”——
    // 一律写“会话用量已达上限”会让被阻断的人找不到原因（债不在这个会话上）。
    const where = hit.scope.startsWith("session:") ? "本会话用量" : hit.scope.startsWith("user:") ? "你的账号用量" : "全站用量"
    const advice = hit.scope.startsWith("session:") ? "或新开会话后再试" : "（需管理员调整预算配置）"
    return `${where}已达预算上限（${hit.scope}：${hit.used}${unit} / 上限 ${hit.limit}${unit}）。请调整 GEBAI_USAGE_BUDGET 预算配置${advice}。`
  }

  /** 服务端是否忙碌（全局聚合：任一会话任务/子会话运行进行中即为真）。 */
  busy(): boolean {
    if (this.tasks.size > 0) return true
    for (const h of this.subSessionStore.values()) if (h.status === "running") return true
    return false
  }

  /** 指定用户是否有运行中的会话任务（闲时任务调度的「用户优先」判定：用户在对话时不抢资源）。 */
  busyUser(user: string): boolean {
    for (const task of this.tasks.values()) if (task.user === user) return true
    return false
  }

  /**
   * 全部在运行会话的登记快照（restart_server 重启前拍快照用）：会话/用户/角色/会话级审批跳过姿态。
   *
   * 为何要列「全部」而不只当前会话：重启清空的是**整个进程**的会话内存态 env，而在跑的会话可能
   * 来自定时任务/飞书桥接/其他标签页——它们没有本页可以重新同步的时机，只能靠重启前的这份快照恢复。
   * 审批姿态的判定只看**显式开的跳过**（任务级 env 快照 / 会话内存态 env / 请求级 auto）：既然用户
   * 已同意本次任务不弹审批，重启后续跑不应反而弹；而「无交互通道默认自动通过」不算——那是通道语义。
   */
  async runningSessionRegistry(): Promise<Array<{ sessionId: string; user: string; role?: string; approvalSkip?: boolean; startedAt?: number }>> {
    const out: Array<{ sessionId: string; user: string; role?: string; approvalSkip?: boolean; startedAt?: number }> = []
    for (const [sessionId, task] of this.tasks) {
      // 只认**显式开的审批跳过**（请求级 auto / 任务 env / 会话内存态 env）——不能用 isApprovalSkipped：
      // 它把「无交互通道默认自动通过」也算作跳过，而那只是通道语义、不是用户对该会话的选择；
      // 据此写回会话 env 会让用户下次在 Web UI 里发消息时意外地不再弹审批。
      const approvalSkip = task.approvalPolicy === "auto" || task.env.GEBAI_APPROVAL_SKIP === "true" || (await this.opts.store.getEnv(sessionId, task.user)).GEBAI_APPROVAL_SKIP === "true"
      out.push({ sessionId, user: task.user, ...(task.role ? { role: task.role } : {}), ...(approvalSkip ? { approvalSkip: true } : {}), startedAt: task.startedAt })
    }
    return out
  }

  /** 运行中会话附加快照（session.attach，DESIGN「运行中会话恢复」）：页面刷新/切换后前端据此恢复——
   *  在途流式累积（未持久化的部分文本/推理）+ 待决交互清单（审批/选择/填值/画图/捕获——事件已推送过、
   *  新页面收不到，凭此重渲染卡片继续作答）。未运行返回 null。 */
  attachSnapshot(sessionId: string): { running: true; startedAt: number; stream?: StreamSnapshot; pending: Array<Record<string, unknown>>; tools: Array<Record<string, unknown>> } | null {
    const task = this.tasks.get(sessionId)
    if (!task) return null
    const pending: Array<Record<string, unknown>> = []
    for (const [toolCallId, a] of task.approvals) {
      pending.push({ type: "approval", toolCallId, tool: a.tool, retries: task.retries.get(toolCallId) ?? 0 })
    }
    for (const [choiceId, c] of task.choices) {
      pending.push({ type: "choice", choiceId, prompt: c.prompt, options: c.options, multi: c.multi, ...(c.plan ? { plan: c.plan } : {}) })
    }
    for (const [envId, e] of task.envRequests) {
      pending.push({ type: "env", envId, name: e.name, description: e.description, secret: e.secret })
    }
    for (const [renderId, d] of task.draws) {
      pending.push({ type: "draw", renderId, code: d.render.code, name: d.render.name, format: d.render.format })
    }
    for (const [captureId, c] of task.captures) {
      pending.push({ type: "capture", captureId, fullPage: c.opts.fullPage, delay: c.opts.delayMs })
    }
    for (const [callId, w] of task.hostCalls) {
      pending.push({ type: "host", callId, agent: w.call.agent, tool: w.call.tool, ...(w.call.arguments ? { arguments: w.call.arguments } : {}) })
    }
    return { running: true, startedAt: task.startedAt, stream: task.stream, pending, tools: [...task.activeTools].map(([toolCallId, t]) => ({ toolCallId, name: t.name, ...(t.arguments ? { arguments: t.arguments } : {}), ...(t.subSessionId ? { subSessionId: t.subSessionId } : {}) })) }
  }

  // ---- 交互等待与决策（实现见 interactions.ts；等待状态在本类 tasks 的 TaskState 上）----
  async decideApproval(sessionId: string, toolCallId: string, approve: boolean): Promise<InteractionVerdict> {
    return decideApproval(this.tasks.get(sessionId), toolCallId, approve)
  }

  async decideChoice(sessionId: string, choiceId: string, selection: string | string[] | null): Promise<InteractionVerdict> {
    return decideChoice(this.tasks.get(sessionId), choiceId, selection)
  }

  async decideDrawResult(sessionId: string, renderId: string, result: DrawResult): Promise<InteractionVerdict> {
    return decideDrawResult(this.tasks.get(sessionId), renderId, result)
  }

  async decideCaptureResult(sessionId: string, captureId: string, result: CaptureResult): Promise<InteractionVerdict> {
    return decideCaptureResult(this.tasks.get(sessionId), captureId, result, PAGE_CAPTURE_HTML_LIMIT, VISION_MAX_IMAGE_BYTES)
  }

  async decideEnvResult(sessionId: string, envId: string, value: string | null): Promise<InteractionVerdict> {
    return decideEnvResult(this.tasks.get(sessionId), envId, value, (name) => this.isEnvNameAllowed(name))
  }

  /** 提交宿主子代理工具调用的执行结果（WS `host.result`）：解开该次调用的等待。 */
  async decideHostCallResult(sessionId: string, callId: string, result: HostCallResult): Promise<InteractionVerdict> {
    return decideHostCallResult(this.tasks.get(sessionId), callId, result)
  }

  /** 转交一次子代理工具调用给宿主页面并等结果（宿主子代理的工具 execute 走这里）。 */
  private async waitForHostCall(
    sessionId: string,
    call: { agent: string; tool: string; arguments?: Record<string, unknown> },
    signal?: AbortSignal,
  ): Promise<HostCallResult | null> {
    const task = this.tasks.get(sessionId)
    // 任务已结束（异步分支晚于主线完成）：无人可回传，按「宿主未响应」返回，不抛错中断整个工具批
    if (!task) return null
    return waitForHostCall(sessionId, task, this.publishFn, call, HOST_CALL_TIMEOUT, signal)
  }

  private async waitForDraw(sessionId: string, render: { code: string; name?: string; format?: DiagramFormat }, signal?: AbortSignal): Promise<DrawResult | null> {
    return waitForDraw(sessionId, this.tasks.get(sessionId)!, this.publishFn, render, signal)
  }

  private async waitForCapture(sessionId: string, opts: { fullPage?: boolean; delayMs?: number } = {}, signal?: AbortSignal): Promise<CaptureResult | null> {
    return waitForCapture(sessionId, this.tasks.get(sessionId)!, this.publishFn, this.opts.captureTimeoutMs ?? CAPTURE_TIMEOUT, opts, signal)
  }

  private async waitForChoice(sessionId: string, prompt: string, options: ChoiceOption[], multi?: boolean, signal?: AbortSignal, plan?: ChoicePlan): Promise<ChoiceResult> {
    return waitForChoice(sessionId, this.tasks.get(sessionId)!, this.publishFn, prompt, options, multi, signal, plan)
  }

  private async waitForEnv(sessionId: string, name: string, description: string, secret: boolean, signal?: AbortSignal): Promise<boolean> {
    return waitForEnv(sessionId, this.tasks.get(sessionId)!, this.publishFn, (n) => this.isEnvNameAllowed(n), name, description, secret, signal)
  }

  // ---- 上下文压缩/溢出恢复（实现见 compressor.ts）----
  async compactSession(
    sessionId: string,
    user: string,
    scope?: "all" | { from: number; to: number },
    provider?: import("../llm/llm").LLMProvider,
    opts: { internal?: boolean; cachePrefix?: SummarizeCachePrefix } = {},
  ): Promise<{ compacted: number; summary: string }> {
    // 调用方（任务内压缩）已传前缀则直接用——那个 system 提示词才是主循环实际发送的；
    // 手动/外部入口未传时现算一份（system 提示词 + 当前工具 schema）：
    // 摘要调用与主循环同前缀，服务端前缀缓存可命中（见 compressor.summarize 的缓存路径）
    let cachePrefix = opts.cachePrefix
    if (!cachePrefix) {
      const env = await this.opts.env.resolve(sessionId, user)
      cachePrefix = {
        systemPrompt: this.buildSystemPrompt(sessionId, user, env),
        tools: this.activeSchemas(sessionId),
      }
    }
    const res = await this.compressor.compactSession(sessionId, user, scope, provider, { ...opts, cachePrefix })
    // 压缩后即时刷新展示口径（不等下一轮模型调用）：压缩清除了真值基线，而展示值此前只在
    // 任务结束时才写——不在这里补一脚，圆环与列表会继续显示「压缩前」的旧数（观感：压缩了
    // 但百分比没掉）；值取压缩后消息估算 + 工具 schema 段（与主循环推送同口径）
    if (res.compacted > 0) {
      const snap = await this.opts.store.load(sessionId, user).catch(() => null)
      const tokens = (snap ? estimateCtxTokens(snap.messages) : 0) + estimateSchemasTokens(cachePrefix.tools)
      if (tokens > 0) {
        this.publish(sessionId, "event.session.ctx", { ctxTokens: tokens })
        await this.opts.store.updateCtxStats(sessionId, user, { ctxTokens: tokens, ctxCachedTokens: undefined }).catch(() => {})
      }
    }
    return res
  }

  private async summarizeSubSessionReport(content: string, env: Record<string, string>, owner?: { sessionId: string; user: string }): Promise<string | undefined> {
    return this.compressor.summarizeSubSessionReport(content, env, owner)
  }

  private async callModelWithOverflowRecovery(
    sessionId: string,
    user: string,
    provider: import("../llm/llm").LLMProvider,
    messages: MessageLike[],
    schemas: Array<{ name: string; description: string; parameters: Record<string, unknown> }>,
    systemPrompt: string,
    signal: AbortSignal,
    extraParams: Record<string, unknown> | undefined,
    ctxUsage: { ctxInputTokens?: number; ctxCachedTokens?: number; ctxCountedLen: number },
    onChunk?: (chunk: LLMChunk) => void,
  ): Promise<{ text: string; toolCalls: Array<{ id: string; name: string; arguments: Record<string, unknown>; argsError?: string; raw?: string }>; usage?: LLMUsage; stopReason?: string }> {
    return this.compressor.callModelWithOverflowRecovery(sessionId, user, provider, messages, schemas, systemPrompt, signal, extraParams, ctxUsage, onChunk)
  }

  private async makeContextRoom(
    sessionId: string,
    user: string,
    provider: import("../llm/llm").LLMProvider,
    messages: MessageLike[],
    systemPrompt: string,
    ctx: { ctxInputTokens?: number; ctxCachedTokens?: number; ctxCountedLen: number },
    tools?: Array<{ name: string; description: string; parameters: Record<string, unknown> }>,
  ): Promise<boolean> {
    return this.compressor.makeContextRoom(sessionId, user, provider, messages, systemPrompt, ctx, tools)
  }

  private degradeProtectedMessages(sessionId: string, user: string): Promise<boolean> {
    return this.compressor.degradeProtectedMessages(sessionId, user)
  }

  /** 系统提示词构建（实现见 prompt.ts）。 */
  private buildSystemPrompt(sessionId: string, user: string, env: Record<string, string>): string {
    return buildSystemPromptFn(this.promptDeps, sessionId, user, env)
  }

  /** 会话工作目录段（独立 system 消息，由 loadHistory 置于主提示词之后——见 DESIGN「前缀缓存稳定性」）：
   *  与主提示词分开是因为它含会话 ID、每会话必然唯一，混在一起会让所有会话的前缀在第 200 字节内分叉。 */
  private buildWorkspaceSection(sessionId: string, user: string): string {
    return buildWorkspaceSectionFn(this.promptDeps, sessionId, user)
  }

  /**
   * 文件工作台所需的项目清单（DESIGN「文件工作台」）：**与模型 project 参数同一份解析逻辑**——
   *  工作台看到的项目即模型能用项目名寻址的项目（两处真相合一，避免 UI 与工具行为漂移）。
   */
  workbenchProjects(user: string, env: Record<string, string>): PresetProject[] {
    return this.allPresetProjects(user, env)
  }

  private allPresetProjects(user: string, env: Record<string, string>): PresetProject[] {
    return allPresetProjectsFn(this.promptDeps, user, env)
  }

  private buildPresetNote(agentName: string, projectRoot: string | undefined, presetProjects: PresetProject[]): string {
    return buildPresetNoteFn(agentName, projectRoot, presetProjects)
  }

  private agentDescription(d: { name: string; description: string; tools?: string[] }, user: string, env: Record<string, string>): string {
    return agentDescriptionFn(this.promptDeps, d, user, env)
  }

  private async buildAgentSection(def: SubAgentDef, user: string, env: Record<string, string>, sessionId: string): Promise<string> {
    return buildAgentSectionFn(this.promptDeps, def, user, env, sessionId)
  }

  /** 会话删除时释放其运行态（已读文件追踪/动态工具/后台任务服务/异步运行句柄/装载者引用）；幂等，供 REST/WS 删除会话入口调用。 */
  forgetSession(sessionId: string): void {
    this.readFiles.delete(sessionId)
    this.dynamicTools.delete(sessionId)
    // 会话级装载者引用解引用（owner 引用计数）：引用归零的注销工具注册——
    // 不释放则 ownersByAgent 随会话累积（长运行服务无界增长）；子会话共享标记与全局装载不受影响
    this.opts.subAgents.releaseOwner(sessionId)
    for (const key of this.shTaskServices.keys()) {
      if (key.endsWith(`:${sessionId}`)) this.shTaskServices.delete(key)
    }
    // 子会话运行（DESIGN「子会话运行」）：运行中的先终止（孤儿运行无消费者、句柄含全量存档，滞留即泄漏），
    // 该会话全部句柄移除（终态记录 prune 只在同会话新运行结束时触发，删除场景须显式清理）；
    // 合并队列一并丢弃（目标会话已不存在）
    for (const [runId, h] of this.subSessionStore) {
      if (h.sessionId !== sessionId) continue
      if (h.status === "running") h.controller.abort(new Error("会话已删除"))
      this.subSessionStore.delete(runId)
    }
    this.parentMerges.delete(sessionId)
  }

  /** 对本会话可见的子Agent 名集合（装载工具会话可见性，DESIGN「装载工具会话可见性」）：每次取用现算
   *  （任务中途装载下一轮 schema/解析即时生效）。本会话装载或全局装载（启动预载/admin 全局装载），
   *  其他会话的装载不扩散。 */
  private sessionVisibleAgents(sessionId: string): Set<string> {
    const visible = new Set<string>()
    for (const d of this.opts.subAgents.list()) {
      if (this.opts.subAgents.visibleTo(d.name, sessionId)) visible.add(d.name)
    }
    return visible
  }

  /** 主循环同批工具 schema（过滤本会话被禁用的工具）：模型调用、摘要缓存前缀与上下文估算口径
 *  （event.session.ctx 推送、无 usage 真值时的持久化兜底）共用同一份，保证各处口径一致。 */
private activeSchemas(sessionId: string) {
  const registry = this.sessionRegistry(sessionId)
  return registry.schemas().filter((s) => !this.isToolDisabled(sessionId, s.name, registry.resolve(s.name)?.tool))
}

  /** 消息上限截断的用户可见通知：模型侧已有 loadHistory 注入的 [历史裁剪] 提示，但 UI 此前无声——
   *  长会话里静默截断容易被误认为「压缩没生效/上下文下不去」。累计丢弃条数较上次通知增长时发一次
   *  event.message.compact（degraded: "trim"，count=0 同护栏降级语义：不是压缩替换）。 */
  private notifyTrim(sessionId: string, count: number | undefined): void {
    const n = count ?? 0
    const prev = this.trimNotified.get(sessionId) ?? 0
    if (n <= prev) return
    this.trimNotified.set(sessionId, n)
    this.publish(sessionId, "event.message.compact", {
      sessionId,
      count: 0,
      degraded: "trim",
      summary: `会话消息条数达到上限：本次按批移除最早的 ${n - prev} 条非保护消息（累计 ${n} 条；被移除消息原文不再保留）——每批一次裁到低水位，需再积累一批消息才会再次裁剪，避免反复改写上下文前缀。需要保留完整历史请及时归档或压缩会话。`,
    })
  }

  /** 会话注册表视图（全局注册表 + 本会话动态工具覆盖层 + 装载工具会话可见性过滤）：runLoop/buildContext 经此解析。
   *  {agent}_* 工具仅对本会话可见（其他会话装载不扩散，全局装载/启动预载对所有会话可见）；
   *  动态工具定义后同任务后续轮次 schema 立即可见、脚本内可直接按名调用。 */
  /**
   * 拟人模式的会话专属工具（driver_* / worker_*）——**普通会话一律不可见**。
   *
   * 这组工具按设计只服务人格会话（「一个人格能同时办多件事」「分区可重建」），
   * 早先的做法是「全局注册 + 执行时自检」，并在描述里加【仅人格会话可用】前缀。
   * 那个取舍被推翻了：**能力面比描述更强**——模型看得到就会试探着调，普通会话因此
   * 多出一整套它根本用不了的工具（撑上下文、带错方向），而“用不了”只是执行期才报错。
   * 同一个洞的另一面更严重：`act(as_user:true)` 这类**以用户本人名义对外发言**的能力
   * 根本没被这一层挡住（只拦人格会话），普通会话可以直接冒名发飞书。
   *
   * 后来进一步抰开：**通道路径也是拟人能力**。`act`/`observe` 的写面就是「把话说出去」
   * （飞书/工单）与「写人格式长期记忆」（`local:memory` → `data/persona/`），它并不该是
   * 普通对话顺手能做的事。普通会话的产物与落盘需求走 write/read（会话工作区）即可。
   *
   * 所以改成**按会话归属在 schema 层就没收**：普通会话既看不到也调不到（resolve 同样返回
   * undefined，防模型按名字硬调），人格会话则照旧全量可用。
   */
  private static readonly PERSONA_ONLY_TOOLS = new Set([
    // 人格自组织与派活（只在人格会话里有意义）
    "driver_list",
    "driver_create",
    "driver_retire",
    "worker_dispatch",
    "worker_list",
    "worker_cancel",
    // 对外动作面（通道路径）：act/observe 是**拟人能力**——把话说出去（飞书/工单）、
    // 读写人格式的长期记忆（local:memory 落在 data/persona/ 下）。普通会话的产物与落盘走
    // write/read（会话工作区），对外发送不该是一个普通对话顺手能做的事。
    "act",
    "observe",
    "channels_list",
  ])

  /** 本会话是否为**人格会话**（`SessionData.persona` 占用即为是）。
   *  缓存按会话 id 存：同一会话的归属不会变（人格会话由人格侧建并落盘），
   *  而 schemas/resolve 在同一次模型调用的前缀构建里会被调用多次，不该每次都读盘。 */
  private personaSessionOf(sessionId: string): boolean {
    const cached = this.personaSessionCache.get(sessionId)
    if (cached !== undefined) return cached
    // 首次问到：先当作普通会话（fail-closed：宁可少给能力，不给错能力），并异步预取真值；
    // 同一会话只发一次读盘（schemas/resolve 在同一次前缀构建里会被多次调用）。
    if (!this.personaSessionPrefetch.has(sessionId)) {
      const p = this.opts.store
        .load(sessionId)
        .then((s) => {
          // 只写未命中的值：run() 已经权威设定过就不覆盖（两者同源，但避免竞态窗口里的抖动）
          if (!this.personaSessionCache.has(sessionId)) this.personaSessionCache.set(sessionId, !!s?.persona?.personaId)
        })
        .catch(() => {
          this.personaSessionCache.set(sessionId, false)
        })
        .finally(() => this.personaSessionPrefetch.delete(sessionId))
      this.personaSessionPrefetch.set(sessionId, p)
    }
    return false
  }

  /** 等本会话归属预取完成（异步调用点用；run() 已在开头权威设定，一般无需调）。 */
  async awaitPersonaOwnership(sessionId: string): Promise<boolean> {
    // 必须先 kick 一次：预取只在 personaSessionOf 首次被问到时才发起，
    // 直接 await 一个空表会拿到 undefined —— 人格会话被误判为普通会话。
    this.personaSessionOf(sessionId)
    await this.personaSessionPrefetch.get(sessionId)?.catch(() => {})
    return this.personaSessionCache.get(sessionId) ?? false
  }

  /** 从拟人专属工具集里剔除本会话不该见的（普通会话 → 全剔；人格会话 → 原样）。 */
  private filterPersonaTools<T extends { name: string }>(sessionId: string, list: T[]): T[] {
    if (this.personaSessionOf(sessionId)) return list
    return list.filter((t) => !AgentEngine.PERSONA_ONLY_TOOLS.has(t.name))
  }

  /** 配置门控工具的判定源（任务级 env，含会话选中的模型配置）。
   *  无在跑任务时（外部入口现算摘要/预览用的 schema、REST 查工具面）回落到**进程 env**——
   *  启动清单第一条就是默认配置，与真实任务无覆盖时的解析结果一致；否则在这种入口上
   *  门控工具会因“没有任务 env”而被误删。 */
  private gateEnvFor(sessionId: string): Record<string, string> {
    return this.tasks.get(sessionId)?.env ?? (process.env as Record<string, string>)
  }

  private sessionRegistry(sessionId: string): Pick<ToolRegistry, "schemas" | "resolve" | "getAgentNames"> {
    const base = this.opts.registry
    const self = this
    return {
      /** schema 排序（**前缀缓存契约**，见 DESIGN「前缀缓存稳定性」）：全局工具在前（按名）→ 本会话可见的
       *  子Agent 工具按名 → 本会话动态工具（defineTool）按定义先后排最后。
       *  Why：tools 段是请求前缀的一部分（多数服务商的前缀缓存含 tools），而子Agent 工具名是 `{agent}_*`、
       *  按字母序会插进全局工具中间（如 code_* 落在 bg_task 之后），装载一个子Agent 即令其后所有 schema 后移、
       *  tools 段大面积重算；分组后装载只追加尾部，全局工具段逐字节不变。动态工具同理不插队（定义一个新工具
       *  不应改写已有工具 schema 的相对次序）。注册表内部顺序不受影响（PATCH /api/v1/tools、管理视图照旧）。 */
      schemas: (enabledOnly = true) => {
        const visible = self.sessionVisibleAgents(sessionId)
        // 门控判定源：任务级 env（含会话选中的模型配置）；无任务（如外部入口算摘要前缀）时回落到进程 env
        const gateEnv = self.gateEnvFor(sessionId)
        const dyn = [...(self.dynamicTools.get(sessionId)?.values() ?? [])].map(({ tool }) => ({
          name: tool.name,
          description: tool.description,
          parameters: tool.parameters as unknown as Record<string, unknown>,
        }))
        const globals: typeof dyn = []
        const agentTools: typeof dyn = []
        for (const rt of base.list(enabledOnly)) {
          if (rt.agent && !visible.has(rt.agent)) continue // 其他会话装载的子Agent 工具：本会话不可见（未装载时路由自愈接管）
          // 配置门控（DESIGN「配置门控工具」）：任务配置不具备该能力时连 schema 也不给（如未配搜索服务的 web_search）
          if (!rt.agent && isConfigGatedToolDisabled(rt.name, gateEnv)) continue
          const entry = { name: rt.name, description: rt.tool.description, parameters: rt.tool.parameters as unknown as Record<string, unknown> }
          ;(rt.agent ? agentTools : globals).push(entry)
        }
        return this.filterPersonaTools(sessionId, [...globals, ...agentTools, ...dyn])
      },
      resolve: (name: string) => {
        const dyn = self.dynamicTools.get(sessionId)?.get(name.replace(/[-.:]/g, "_"))
        if (dyn) return { name: dyn.tool.name, tool: dyn.tool, enabled: true }
        const rt = base.resolve(name)
        if (!rt) return undefined
        if (rt.agent && !self.sessionVisibleAgents(sessionId).has(rt.agent)) return undefined // 本会话未装载：交路由自愈按需装载
        // 拟人专属工具：普通会话解析不到（不能只靠 schema 过滤——模型可按名字硬调）
        if (AgentEngine.PERSONA_ONLY_TOOLS.has(rt.name) && !self.personaSessionOf(sessionId)) return undefined
        // 配置门控工具：未配置能力时解析不到（防模型按名硬调后白跑一个往返）
        if (!rt.agent && isConfigGatedToolDisabled(rt.name, self.gateEnvFor(sessionId))) return undefined
        return { name: rt.name, tool: rt.tool, agent: rt.agent, enabled: rt.enabled }
      },
      getAgentNames: () => [...self.sessionVisibleAgents(sessionId)],
    }
  }

  /** 注册会话级动态工具（js defineTool RPC → ToolContext.defineDynamicTool）：校验命名/重名/命名空间
   *  碰撞与安全模式后并入覆盖层，并随会话 chat.json 落盘（重启恢复）。
   *  overwrite=true（脚本 `defineTool({ ..., overwrite: true })`）：仅允许覆盖本会话**已注册的同名动态
   *  工具**——全局工具与子Agent 命名空间占用名仍拒绝；返回 overwritten 供脚本侧回报。 */
  private async registerDynamicTool(sessionId: string, user: string, def: DynamicToolDef, overwrite = false): Promise<{ overwritten: boolean }> {
    // 安全模式：动态工具与 js 同规则降级（makeDynamicTool.execute 源码静态扫描 + 子进程只读 shim），允许注册
    const tool = makeDynamicTool(def)
    const view = this.sessionRegistry(sessionId)
    const existing = this.dynamicTools.get(sessionId)
    const replacing = existing?.has(tool.name) === true
    if (view.resolve(tool.name) && !(overwrite && replacing)) {
      throw new Error(
        overwrite
          ? `工具名已存在: ${tool.name}（overwrite 仅可覆盖本会话 defineTool 注册的动态工具；全局工具/子Agent 工具占用名不可覆盖）`
          : `工具名已存在: ${tool.name}（与现有工具/已定义工具冲突，请换名；要覆盖同名动态工具传 overwrite: true）`,
      )
    }
    for (const agent of view.getAgentNames()) {
      if (tool.name.startsWith(`${agent}_`)) throw new Error(`工具名 ${tool.name} 与子Agent 命名空间冲突（${agent}_ 前缀保留）`)
    }
    let m = existing
    if (!m) {
      m = new Map()
      this.dynamicTools.set(sessionId, m)
    }
    // 容量上限只对新增生效（覆盖是原地替换，不占新位）
    if (!replacing && m.size >= AgentEngine.DYNAMIC_TOOLS_CAP) throw new Error(`本会话动态工具数量超上限（${AgentEngine.DYNAMIC_TOOLS_CAP}）`)
    // 持久化用定义（makeDynamicTool 校验/归一化后的形态）：parameters 取归一化 schema，源码去首尾空白；
    // requiresApproval 始终显式写布尔（默认 true 语义下省略键会被水合回 true，显式 false 定义必须保真）
    const persisted: DynamicToolDef = {
      name: tool.name,
      description: def.description.trim(),
      parameters: tool.parameters as unknown as Record<string, unknown>,
      source: def.source.trim(),
      requiresApproval: tool.requiresApproval === true,
    }
    m.set(tool.name, { tool, def: persisted })
    // 落盘 chat.json（store 缓存与 runLoop 消息追加同一引用，单任务/会话串行无并发写冲突）
    const session = await this.opts.store.load(sessionId, user)
    if (!session) throw new Error(`会话不存在: ${sessionId}`)
    session.dynamicTools = [...m.values()].map((x) => x.def)
    await this.opts.store.save(session)
    return { overwritten: replacing }
  }

  /** 注销会话级动态工具（js undefineTool RPC → ToolContext.undefineDynamicTool）：从覆盖层摘除并同步
   *  chat.json（重启后不再水合）。**仅**可注销本会话 defineTool 注册的动态工具——名字不在覆盖层即报错，
   *  绝不回落删除全局工具/子Agent 工具。 */
  private async unregisterDynamicTool(sessionId: string, user: string, name: string): Promise<void> {
    const m = this.dynamicTools.get(sessionId)
    if (!m?.has(name)) throw new Error(`动态工具不存在: ${name}（仅可注销本会话 defineTool 注册的工具）`)
    m.delete(name)
    if (!m.size) this.dynamicTools.delete(sessionId)
    const session = await this.opts.store.load(sessionId, user)
    if (!session) throw new Error(`会话不存在: ${sessionId}`)
    session.dynamicTools = [...(this.dynamicTools.get(sessionId)?.values() ?? [])].map((x) => x.def)
    await this.opts.store.save(session)
  }

  /** run() 水合会话级动态工具（重启恢复）：按 chat.json 持久化定义重建 Tool 并入覆盖层。
   *  防御：损坏定义/与全局工具重名跳过（手工编辑等），水合数量受 DYNAMIC_TOOLS_CAP 限制；
   *  安全模式（GEBAI_SAFE_MODE）不水合——动态工具 execute 为任意代码，与只读承诺冲突（绕过通道）。 */
  private async hydrateDynamicTools(sessionId: string, session: SessionData): Promise<void> {
    const defs = session.dynamicTools
    if (!defs?.length) return
    const m = this.dynamicTools.get(sessionId) ?? new Map<string, { tool: Tool; def: DynamicToolDef }>()
    for (const d of defs.slice(0, AgentEngine.DYNAMIC_TOOLS_CAP)) {
      if (m.has(d.name) || this.opts.registry.resolve(d.name)) continue
      try {
        m.set(d.name, { tool: makeDynamicTool(d), def: d })
      } catch {
        /* 损坏定义（手工编辑等）：跳过，不阻塞会话 */
      }
    }
    if (m.size) this.dynamicTools.set(sessionId, m)
  }

  /** 取（或建）会话的 fileGuard：标记/查询本会话已读文件与内容指纹（BOM 无关——指纹在边界统一归一）。
 *  子会话继承上下文形态传入 fork 快照副本（与父会话/兄弟子会话隔离）。 */
  private fileGuardFor(tracked: Map<string, string | null>): NonNullable<ToolContext["fileGuard"]> {
    return {
      markRead(absPath: string, content?: string) {
        if (tracked.size >= AgentEngine.READ_TRACK_CAP) tracked.clear()
        tracked.set(absPath, content === undefined ? null : fingerprint(content))
      },
      hasRead(absPath: string) {
        return tracked.has(absPath)
      },
      staleSinceRead(absPath: string, currentContent: string) {
        const fp = tracked.get(absPath)
        return fp !== undefined && fp !== null && fp !== fingerprint(currentContent)
      },
    }
  }

  /** 装载模式写范围守卫：按**调用时点**的会话装载名单（loadedSubAgents）收集各子Agent 声明的
   *  SubAgentDef.writeGuard 并依次校验——任务中途 agent_load 装载（如 self_optimize）后立即生效；
   *  任一守卫返回非空即拒绝。无声明守卫的子Agent 不产生开销（快速返回 null）。 */
  private async sessionWriteGuard(sessionId: string, user: string, env: Record<string, string>, absPaths: string[]): Promise<string | null> {
    const names = (await this.opts.store.load(sessionId, user))?.loadedSubAgents ?? []
    for (const n of names) {
      const g = this.opts.subAgents.def(n)?.writeGuard
      if (!g) continue
      const msg = g(env, absPaths)
      if (msg) return msg
    }
    return null
  }

  /** 子会话预加载模式写范围守卫：预加载子Agent 名单静态已知，静态组合各 SubAgentDef.writeGuard。 */
  private defsWriteGuard(agentNames: string[], env: Record<string, string>): ToolContext["writeGuard"] {
    const guards = agentNames
      .map((n) => this.opts.subAgents.def(n)?.writeGuard)
      .filter((g): g is NonNullable<import("../base/types").SubAgentDef["writeGuard"]> => !!g)
    if (!guards.length) return () => null
    return (absPaths) => {
      for (const g of guards) {
        const msg = g(env, absPaths)
        if (msg) return msg
      }
      return null
    }
  }

  /** 模型上下文窗口（token）：0 表示未知/未配置；前端用于上下文占比显示（context 使用比例）。 */
  contextWindow(): number {
    return this.opts.provider.capabilities().maxContextTokens || 0
  }

  /** 用户可访问的进行中会话（WS 状态快照 running 列表用）。 */
  async runningIds(userId: string): Promise<string[]> {
    const out: string[] = []
    for (const id of this.tasks.keys()) {
      const s = await this.opts.store.load(id, userId)
      if (s) out.push(id)
    }
    return out
  }

  /** 运行态明细（WS 快照 runtime）：每个运行中会话的待决交互 + 后台命令任务 + 子会话运行概要。
   *  前端据此把「哪个会话在跑/在等谁」标进会话列表——不必逐个附加就能看出后台会话的处境。 */
  async runtimeOf(userId: string): Promise<Record<string, RuntimeSessionInfo>> {
    const out: Record<string, RuntimeSessionInfo> = {}
    for (const id of await this.runningIds(userId)) {
      const snap = this.attachSnapshot(id)
      if (!snap) continue
      const shTasks = await this.shTaskServiceFor(userId, id)
        .list()
        .catch(() => [])
      out[id] = {
        startedAt: snap.startedAt,
        pending: snap.pending,
        toolCalls: snap.tools.length,
        bgTasks: shTasks.map((t) => ({ id: t.id, status: shTaskStatus(t), detail: t.command })),
        subRuns: [...this.subSessionStore.values()]
          .filter((h) => h.sessionId === id && h.status === "running")
          .map((h) => ({ runId: h.runId, name: h.name, status: h.status })),
      }
    }
    return out
  }

  cancel(sessionId: string): void {
    const task = this.tasks.get(sessionId)
    if (task) {
      task.cancelled = true // 用户停止标记：审批消费处据此短路（不写「用户拒绝」虚假记录）
      task.controller.abort()
      // 统一解开所有挂起等待（审批/选择/画图/捕获）：仅 abort 信号不会中断 await 中的 promise，
      // 不 resolve 会导致 runLoop 永久挂起、任务收尾不完成（isRunning 残留），
      // 下一次 prompt 被 "task already running" 拒绝——表现为「中断后要发两次才能继续」
      for (const a of task.approvals.values()) {
        clearTimeout(a.timer)
        a.resolve("timeout") // 取消解开等待（消费处由 cancelled 标记短路，不落盘）
      }
      task.approvals.clear()
      for (const ch of task.choices.values()) {
        clearTimeout(ch.timer)
        ch.resolve(null)
      }
      task.choices.clear()
      for (const d of task.draws.values()) {
        clearTimeout(d.timer)
        d.resolve(null)
      }
      task.draws.clear()
      for (const c of task.captures.values()) {
        clearTimeout(c.timer)
        c.resolve({ html: "", error: "cancelled" })
      }
      task.captures.clear()
      task.pendingCaptures.clear()
      task.pendingDecisions.clear()
      task.pendingChoices.clear()
      task.pendingDraws.clear()
      task.envRequests.clear()
      task.pendingEnvRequests.clear()
    }
  }

  /**
   * 快速结束本会话全部运行中子会话（软终止，DESIGN「子会话运行」快速结束）：注入收敛指令让子会话按提示词停止
   * 扩展性工作、基于已有信息给出结论并自然结束（报告照常产出/合入），宽限逾期由注册表强制终止。
   * 返回本次触发（收敛指令注入）的 runId 列表；已在收尾/已结束的不重复触发。
   */
  finishSubSessions(sessionId: string, opts: SubSessionFinishOptions = {}): string[] {
    const out: string[] = []
    for (const h of this.subSessionStore.values()) {
      if (h.sessionId !== sessionId) continue
      if (requestSubSessionFinish(h, opts)) out.push(h.runId)
    }
    return out
  }

  /**
   * 超时收尾（windDown，DESIGN「子会话运行」快速结束）：会话任务因超时须终止前，先让运行中的子会话「快速结束」——
   * 注入收敛指令并等宽限期，让模型按提示词给出结论（产出报告，而非硬杀后只剩过程存档）；宽限到期或子会话全部
   * 结束后再取消会话任务。取消必然发生（等待不无限挂起）；无运行中子会话时与 `cancel` 等价。
   * 等待期间父任务若再派生新子会话，不再开第二轮宽限——取消时由父任务停止传播一并终止。
   */
  async windDown(sessionId: string, opts: { reason: string; graceMs?: number }): Promise<void> {
    const graceMs = subSessionFinishGraceMs(opts.graceMs)
    const runIds = this.finishSubSessions(sessionId, { reason: opts.reason, graceMs })
    if (runIds.length) {
      const pending = runIds.map((id) => this.subSessionStore.get(id)).filter((h): h is SubSessionHandle => !!h)
      // 兜底计时器（宽限 + 收尾余量）：注册表宽限到期即强制终止且其 done 随后 settle，
      // 此计时器只防个别运行异常不 settle 把取消无限拖住
      await Promise.race([
        Promise.all(pending.map((h) => h.done.catch(() => {}))),
        new Promise<void>((resolve) => setTimeout(resolve, graceMs + 5000)),
      ])
    }
    this.cancel(sessionId)
  }

  /** 提交用户选择（ask 选项询问分支等待的选择）；null 表示拒绝，string 为单选（选项/自定义文本），string[] 为多选。 */

  /** 提交前端渲染结果（show 图表分支等待的渲染回传）。 */


  /** 提交前端页面捕获结果（page_capture 工具等待的捕获回传）。 */

  /**
   * 请求前端捕获当前页面并阻塞等待结果（page_capture 工具）。
   * 发布 event.capture.request（含 captureId），前端捕获渲染后 DOM html 与截图后经
   * decideCaptureResult 回传；30 秒超时返回 null（前端离线或捕获超时）。
   */
  /** 自动审批实时判定：任务 env 快照（含浏览器本地注入）或会话内存态 env 任一为 true 即跳过审批——会话运行中开启自动审批即时生效（关闭需下次任务；会话 env 不落盘，重启后由前端重新同步）。
   *
   * `toolName` 是新增的可选维度：宿主可以装一个**按工具名强制审批**的钩子（人格会话的
   * 「默认全部不审批，只有名单里的工具要弹窗」就是靠它）。它优先于所有免审判断，
   * 但**仅在“能问人”的通道上生效**——详见下节。
   *
   * ## 三层顺序（顺序本身就是语义）
   *
   * ```
   * ① 请求级 deny      → 什么都别执行（最高优先）
   * ② 按工具名强制审批  → 仅当通道能问人时生效
   * ③ 其余免审来源      → 请求级 auto / 无交互通道 / 会话 env
   * ```
   *
   * **②为何必须先于 ③**：人格会话的“整体不弹卡”就是经 `engine.run({ autoApprove: true })`
   * 传入的，它落地成 `approvalPolicy: "auto"`。若先判 `auto` 并返回 true，钩子永远轮不到
   * 执行——**整个人格名单静默失效**（名单里的 sh / file.delete 被直接执行，日志里一个字都没有）。
   *
   * **②为何又要限定“能问人”**：审批的前提是有人能点头。接口请求（REST 的
   * `interactionMode: none`，还有飞书机器人等单向通道）没有审批能力——在那里把名单工具
   * 拦下来，结果是白等 5 分钟再回一句拒绝，等于把这个工具在接口上打成不可用。
   * 所以“这个工具必须问人”只在**真能问到人**的通道上才是更强的约束；问不到人的时候，
   * 它退回普通免审流程（本地模式直接执行；服务模式仍有下方的无交互硬门槛兜底）。
   */
  private async isApprovalSkipped(
    sessionId: string,
    user: string,
    env: Record<string, string>,
    toolName?: string,
  ): Promise<boolean> {
    const task = this.tasks.get(sessionId)
    // ① 请求级 deny 最优先：显式“什么都别执行”（配合下方无交互硬门槛直接拒绝）
    if (task?.approvalPolicy === "deny") return false
    // ② 【按工具名强制审批】仅当通道能问人时生效：无人可批时拦下来只会变成“等超时后拒绝”
    const canAskUser = task?.interactionMode !== "none"
    if (canAskUser && toolName && (await this.opts.forceApprovalFor?.(sessionId, toolName)) === true) return false
    // ③ 请求级审批策略（REST prompt/chat 的 autoApprove）：auto 显式自动通过（含服务模式——调用方
    // 即用户本人，等价其自设 GEBAI_APPROVAL_SKIP）
    if (task?.approvalPolicy === "auto") return true
    // 无交互模式（REST 等单次请求通道）：单用户本地模式无人可询问，需审批工具自动通过；
    // 多用户隔离模式下不允许自动通过——普通用户不得经 REST 免审批执行敏感工具（见审批点拒绝逻辑）
    if (task?.interactionMode === "none" && this.opts.authMode !== "server") return true
    if (env.GEBAI_APPROVAL_SKIP === "true") return true
    const sessionEnv = await this.opts.store.getEnv(sessionId, user)
    return sessionEnv.GEBAI_APPROVAL_SKIP === "true"
  }

  /** 无交互通道硬门槛生效判定（需审批工具直接拒绝，不进入等待）：服务模式默认开启（普通用户免审批防线）；
   *  请求级 autoApprove=false 显式收紧（本地模式同样拒绝——单次调用通道无人可审批，不空等超时）。 */
  private noInteractionHardGate(sessionId: string): boolean {
    if (this.tasks.get(sessionId)?.approvalPolicy === "deny") return true
    return this.opts.authMode === "server"
  }

  /** 无交互通道下的需审批工具：不进入等待（无人可审批），直接返回拒绝文案。触发来源两态——
   *  服务模式默认防线（防普通用户经 REST 免审批执行敏感工具）与请求级 autoApprove=false 显式收紧。 */
  private noInteractionDenied(toolName: string): string {
    return `工具调用 ${toolName} 需要审批，但当前通道为无交互模式，无法向用户确认，已拒绝执行。请调整方案，改用无需审批的操作；如确需执行可在请求中传 autoApprove=true（由调用方担保审批），或经 Web UI（WS 通道）交互执行。`
  }


  /** ask 填值分支可设置的变量名校验：标识符格式 + 拒绝 __proto__（原型污染）+ 多用户模式拒绝审批跳过键
   * （GEBAI_APPROVAL_SKIP 是模型驱动的第四通道，不得自设——用户本人经前端开关/env 接口/飞书命令设置，
   * 防提示词注入诱导模型请求开启审批跳过；本地/单用户模式不受限）。 */
  private isEnvNameAllowed(name: string): boolean {
    if (name === "__proto__" || !/^[A-Za-z_][A-Za-z0-9_]*$/.test(name)) return false
    if (name === "GEBAI_APPROVAL_SKIP" && this.opts.authMode === "server") return false
    return true
  }

  /** 提交用户填写的环境变量值（ask 填值分支等待的请求回传）：非空值写入任务 env（ctx 同引用，工具后续读取立即生效）。 */


  private publish(sessionId: string, type: string, payload: Record<string, unknown>) {
    this.trackActiveTool(sessionId, type, payload)
    this.opts.events.publish({ type, sessionId, payload, timestamp: Date.now() })
  }

  /** 在途工具调用清单维护（单点拦截事件发布）：调用发出即记、结果产出即删。
   *  「等待中的工具卡」在刷新/重连后的重建依赖这份清单（详见 attachSnapshot）。 */
  private trackActiveTool(sessionId: string, type: string, payload: Record<string, unknown>): void {
    const task = this.tasks.get(sessionId)
    if (!task) return
    if (type === "event.tool.call") {
      const toolCallId = String(payload.toolCallId ?? "")
      if (!toolCallId) return
      task.activeTools.set(toolCallId, {
        name: String(payload.name ?? ""),
        ...(payload.arguments ? { arguments: payload.arguments as Record<string, unknown> } : {}),
        ...(payload.subSessionId ? { subSessionId: String(payload.subSessionId) } : {}),
      })
      return
    }
    if (type === "event.tool.result") {
      const toolCallId = String(payload.toolCallId ?? "")
      if (toolCallId) task.activeTools.delete(toolCallId)
    }
  }

    /** 在途流式快照累积（attach 用）：delta/reasoning 发布点同步更新（messageId 变化开启新快照）；
   *  消息持久化点经 clearStream 清空（已持久化部分由存储恢复）。
   *  subSession 标记（子会话运行过程）在父任务快照流式期间不写入——异步子会话与父任务真正并行
   *  （同步子会话运行期间父任务在等工具、不流式，无此交错）：按 messageId 开新快照会互相整体替换，
   *  attach 恢复可能把后台运行文本渲染进父任务气泡；后台进度已有 event 推送（subSessionId 路由），
   *  快照仅为 attach 兜底，父任务流式期间以父任务为准。 */
  private noteStream(sessionId: string, patch: { messageId?: string; text?: string; reasoning?: string; subSession?: boolean; subSessionId?: string }): void {
    const task = this.tasks.get(sessionId)
    if (!task) return
    if (patch.subSession && task.stream && !task.stream.subSession) return
    if (patch.messageId !== undefined && patch.messageId !== task.stream?.messageId) {
      task.stream = { messageId: patch.messageId, text: "", reasoning: "", subSession: patch.subSession, subSessionId: patch.subSessionId }
    }
    if (!task.stream) return
    if (patch.text !== undefined) task.stream.text += patch.text
    if (patch.reasoning !== undefined) task.stream.reasoning = patch.reasoning
  }

  /** 在途流式快照清空（消息已持久化，刷新恢复改由存储承担）。subSessionId 指定时只清属于该运行的
   *  子会话快照（子会话循环轮末用——异步子会话不误清正在流式的父任务快照）；缺省无条件清（主循环）。 */
  private clearStream(sessionId: string, subSessionId?: string): void {
    const task = this.tasks.get(sessionId)
    if (!task?.stream) return
    if (subSessionId !== undefined && (!task.stream.subSession || task.stream.subSessionId !== subSessionId)) return
    task.stream = undefined
  }


  async run(
    sessionId: string,
    user: string,
    prompt: string,
    opts: {
      attachments?: AttachmentInput[]
      envOverride?: Record<string, string>
      messageId?: string
      disabledTools?: string[]
      interactionMode?: InteractionMode
      outputMode?: OutputMode
      /** 发起任务用户的角色（admin/user；公共资源权限判定用，如公共资源仅管理员可写）。 */
      role?: string
      /** 通道环境注记（通道无关，注入系统提示词——飞书桥接等外部通道告知模型对话宿主/渲染/能力边界）。 */
      channelNote?: string
      /** 请求级审批策略（REST prompt/autoApprove 映射）：true 需审批工具自动通过（含服务模式——
       *  调用方即用户本人，等价其自设 GEBAI_APPROVAL_SKIP）；false 无交互通道下需审批工具直接拒绝
       *  （本地模式同样生效，不空等超时）；缺省 = 通道默认姿态。 */
      autoApprove?: boolean
      /** 中间轮文本过程推送（飞书通道 GEBAI_FEISHU_BOT_NOTIFY_ASSISTANT）：开启后带工具调用的中间轮
       *  文本（模型的过程陈述/阶段结论）随 event.message.intermediate 发布——仅最终回复通道也可感知
       *  助手过程（未开启时中间轮文本只随 assistant(toolCalls) 消息落盘，不单独推送）。 */
      notifyIntermediate?: boolean
    } = {},
  ): Promise<void> {
    if (this.tasks.has(sessionId)) throw new Error(`会话 ${sessionId} 已有任务在运行`)
    /** 任务收尾结局（供 onTaskSettled 告知：完成/取消/出错）。 */
    let outcome: "done" | "error" | "cancelled" = "done"
    // 同步占位（TOCTOU 防护）：检查与注册之间存在多个 await，并发请求（WS 重复帧/REST 与 WS 双通道）
    // 会双双通过检查导致同会话双任务——消息交错持久化、tasks 注册互相覆盖、先结束任务的 finally
    // 删掉后者的注册（isRunning 归假而任务仍在跑）。先注册再异步校验，准备失败同步回滚。
    const controller = new AbortController()
    const task: TaskState = { controller, startedAt: Date.now(), user, settled: new Set(), activeTools: new Map(), approvals: new Map(), pendingDecisions: new Map(), retries: new Map(), choices: new Map(), pendingChoices: new Map(), draws: new Map(), pendingDraws: new Map(), captures: new Map(), pendingCaptures: new Map(), hostCalls: new Map(), pendingHostCalls: new Map(), disabledTools: opts.disabledTools ?? [], interactionMode: opts.interactionMode ?? "realtime", outputMode: opts.outputMode ?? "streaming", role: opts.role, channelNote: opts.channelNote, env: {}, envRequests: new Map(), pendingEnvRequests: new Map(), ...(opts.autoApprove === undefined ? {} : { approvalPolicy: opts.autoApprove ? ("auto" as const) : ("deny" as const) }), ...(opts.notifyIntermediate ? { notifyIntermediate: true } : {}) }
    this.tasks.set(sessionId, task)
    // 收尾验证提醒数据（本任务范围）：修改的代码文件 + 是否运行过测试/检查类命令（runToolInterruptible 收集）
    this.taskMods.set(sessionId, { files: new Set(), verified: false })
    // 子Agent 热加载检查（目录签名变化即重扫）：每个新任务以最新定义构建系统提示词与路由
    await this.opts.subAgents.refreshIfChanged().catch(() => {})
    // 会话工作目录保证存在（纯命令会话无附件/写文件时 tmp/ 从未创建，sh/py/js/ls 相对路径全体 ENOENT）
    const { mkdir } = await import("node:fs/promises")
    await mkdir(this.opts.sandbox.workdir(user, sessionId), { recursive: true }).catch(() => {})
    try {
      const session = await this.opts.store.load(sessionId, user)
      if (!session) throw new Error(`会话不存在: ${sessionId}`)
      // 预算闸门（DESIGN「用量计量与会话统计」·预算）：配置了 `action: "block"` 的规则且已超阈时
      // 在动手前拒绝——在任务跑完才拒绝等于让它白烧一次；缺省不配预算即不限制。
      const blocked = await this.budgetBlockReason(sessionId, user).catch(() => undefined)
      if (blocked) throw new Error(blocked)
      // 用量记账基线对齐（内存累计优先：进程内更新的值比磁盘新，避免回退成落盘前的旧值）
      this.opts.usage?.seed(sessionId, session.usage)
      // 交互统计兜底（DESIGN「用量计量与会话统计」·交互面）：旧会话尚无统计时按正文重算一次并落盘，
      // 使运营看板对存量数据同样可用（正文此刻已在内存，零额外 IO）。
      if (!session.stats) {
        this.opts.store.refreshStats(session)
        await this.opts.store.save(session).catch(() => {})
      }
      // 会话归属**权威设定**（拟人专属工具的 schema 门控依据）：run() 已正规读盘，
      // 这一轮的工具表必须用真值，不能麦异步预取的缺省 false——否则
      // 人格会话首轮就看不到 driver_* / worker_*（能力静默变少）。
      this.personaSessionCache.set(sessionId, !!session.persona?.personaId)
      // 会话级子Agent 装载保障（DESIGN「装载 vs 子会话运行」）：新会话按启动预载名单初始化
      // （工具注册 + 提示词 system 消息写入会话记录），恢复历史会话时按会话记录重新注册工具并补齐提示词消息
      await this.ensureSessionAgents(session)
      // 会话级动态工具水合（重启恢复）：js defineTool 注册的定义随 chat.json 落盘，run() 时重建
      await this.hydrateDynamicTools(sessionId, session)
    } catch (err) {
      this.tasks.delete(sessionId)
      this.taskMods.delete(sessionId)
      throw err
    }

    try {
      const attachmentRefs = await this.saveAttachments(sessionId, user, opts.attachments || [])
      // 客户端携带的会话消息 id（撤回/反馈定位用）：合法才采用，否则服务端生成
      // （防非法 id 注入存储：仅限 8-64 位字母/数字/`-`/`_`，UUID 形式即满足）
      const messageId = opts.messageId && /^[A-Za-z0-9_-]{8,64}$/.test(opts.messageId) ? opts.messageId : crypto.randomUUID()
      // 超长用户输入落盘（DESIGN「上下文保护」预防策略）：全文写入会话 tmp/user_inputs/（原文不丢），
      // 消息正文保留头尾 + 文件引用，避免大段粘贴撑爆上下文；未超阈值原样不变
      const userContent = await spillLongUserInput(prompt, this.opts.store.getTmpDir(sessionId, user))
      // 多人会话：用户消息自动拼接「角色·名称」前缀（群内身份，不是账号名）——
      // 落盘与回显都用带前缀的文本：模型看到谁在说话，UI 也直接展示为发言气泡
      const speaker = this.opts.groups?.speakerOf(sessionId, user) ?? null
      if (speaker) userContent.content = prefixSpeaker(userContent.content, speaker)
      const userCreatedAt = Date.now()
      await this.opts.store.appendMessage(sessionId, {
        id: messageId,
        role: "user",
        content: userContent.content,
        attachments: attachmentRefs,
        ...(speaker ? { speaker: { name: speaker.name, role: speaker.role, userId: user } } : {}),
        createdAt: userCreatedAt,
      }, user)
      // 用户消息实时事件（回显通道）：本条已落盘，向所有连接广播——发起页乐观上屏的那条按
      // messageId 判重，其余来源（其他标签页/飞书桥接/定时任务/`session` 工具注入/重启续跑/
      // 排队项在他处派发后回到前台）由此回显。此前用户消息没有任何实时事件，非本页发起的
      // 输入只能靠刷新重读历史才可见——用户看到的是「回答出现了，我的提问却不在」。
      this.publish(sessionId, "event.user.message", {
        sessionId,
        messageId,
        text: userContent.content,
        ...(attachmentRefs?.length ? { attachments: attachmentRefs } : {}),
        ...(speaker ? { speaker: { name: speaker.name, role: speaker.role, userId: user } } : {}),
        createdAt: userCreatedAt,
      })
      // 任务开始事件（DESIGN「运行中会话恢复」）：任务并非总由本页发起——重启续跑/飞书桥接/定时任务/
      // 其他标签页都会在页面空闲时开始运行。无此事件时前端只能在本页发起或进入会话那一刻探测到
      // 运行态，之后开始的任务（典型：重启后页面已刷新、续跑才启动）会一直显示为空闲（无信号灯/
      // 停止按钮/单轮计时）。页面收到后按需附加恢复，与本页发起的运行态同构。
      this.publish(sessionId, "event.task.start", { sessionId, startedAt: task.startedAt })
      // 在途标记（服务中断留痕）：任务期间存在、收尾删除（见 finally）——残留标记 = 上一进程死在任务中途，
      // 启动时据此对中断的会话补写说明（见 boot/compose）
      writeRunMarker(this.opts.store.getSessionDir(sessionId, user), {
        sessionId,
        user,
        startedAt: task.startedAt,
        prompt: prompt.slice(0, 200),
        pid: process.pid,
      })
    } catch (err) {
      this.publish(sessionId, "event.task.error", { error: String((err as Error).message || err) })
      this.tasks.delete(sessionId)
      this.taskMods.delete(sessionId)
      // 准备失败同样是「任务已结束」：通知排队输入继续（否则队列永等一个不会收尾的任务）
      try {
        this.opts.onTaskSettled?.({ sessionId, user, outcome: "error" })
      } catch {
        /* 回调异常不得影响任务收尾 */
      }
      return
    }

    try {
      // 浏览器本地环境变量（前端 localStorage）经 prompt 请求临时注入，仅本次任务生效，不持久化
      const env = { ...(await this.opts.env.resolve(sessionId, user)), ...(opts.envOverride || {}) }
      // 任务级 env 引用：ask 填值后原地更新（ctx.env 同一引用，工具后续读取立即生效）
      this.tasks.get(sessionId)!.env = env
      // 任务级主模型：env 配置 GEBAI_LLM_* 时重建 Provider（无覆盖时沿用启动实例）
      const taskProvider = this.opts.resolveProvider?.(env) ?? this.opts.provider
      const systemPrompt = this.buildSystemPrompt(sessionId, user, env)
      let history = await this.loadHistory(sessionId, user, taskProvider.capabilities().multimodal)
      // 自动压缩（DESIGN「上下文保护」）：**窗口剩余不够一次回复**（上水位 = 窗口 - 输出预留）时先压缩最早历史，
      // 保证最新上下文完整、压缩过程对进行中的任务透明（水位与摘要均用任务级模型）。
      // 压缩目标为**下水位**（窗口 × COMPACT_TARGET_RATIO，缺省 20%；GEBAI_COMPACT_TARGET_RATIO 可调）——
      // 压到目标即停，近消息由滑动窗口原样保留。
      // 占用口径：只认模型服务返回的真实 input tokens——上次任务最后一次调用持久化的 usage
      // 基线（session.ctxInputTokens，含 system 与工具 schema）。基线本身已超阈值即先压缩
      // （本次调用只会更大）；无基线（新会话/接口不返回 usage/压缩后锚点失效）不做估算预判，
      // 由本次调用返回的真实 usage（中途压缩）与接口上下文溢出恢复兜底，避免估算误判
      const cap = taskProvider.capabilities().maxContextTokens
      const reserve = outputReserveTokens(cap, taskProvider.capabilities().maxOutputTokens)
      {
        // 迭代压缩：单次压缩可能不够（压缩后基线清除——摘要替换消息使锚点失效，循环随基线退出）；
        // 压缩无效（无可压缩内容，如历史几乎全是用户输入/系统提示词）时启用硬护栏——
        // 受保护消息让路（历史图片降级为文本说明、最旧用户消息裁剪为占位），
        // 保证长会话存在可收敛的溢出兜底，而非等模型接口报错后任务失败
        let snap = await this.opts.store.load(sessionId, user)
        this.notifyTrim(sessionId, snap?.trimmed?.count)
        let baseline = snap?.ctxInputTokens
        const overThreshold = () => lacksOutputRoom(cap, reserve, baseline)
        // 摘要请求与主循环同前缀（system 提示词 + 同一段历史 + 同批工具）：服务端前缀缓存命中，
        // “压缩前把历史重发一遍”因此不再以全价计费（见 compressor 的缓存路径）
        const preCheckTools = this.activeSchemas(sessionId)
        for (let guard = 0; guard < 4 && overThreshold(); guard++) {
          const before = history.length
          await this.compactSession(sessionId, user, undefined, taskProvider, { internal: true, cachePrefix: { systemPrompt, tools: preCheckTools } })
          history = await this.loadHistory(sessionId, user, taskProvider.capabilities().multimodal)
          snap = await this.opts.store.load(sessionId, user)
          baseline = snap?.ctxInputTokens
          if (history.length >= before) {
            // 压缩无效（仅剩受保护消息）：硬护栏降级受保护消息（图片降级不丢原文；最旧用户消息裁剪为占位）
            const degraded = await this.degradeProtectedMessages(sessionId, user)
            if (!degraded) break
            history = await this.loadHistory(sessionId, user, taskProvider.capabilities().multimodal)
            snap = await this.opts.store.load(sessionId, user)
            baseline = snap?.ctxInputTokens
          }
        }
      }
      const messages: MessageLike[] = [{ role: "system", content: systemPrompt }, ...history]

      // 待办续做：每轮会话完成（模型给出最终回复）后检查待办，pending/in_progress 未完成则注入
      // **模拟 todo 查询工具调用对**（assistant(toolCalls)→tool，与真实工具循环同构，DESIGN「待办续做」）
      // 继续会话，直至全部完成或达到续做轮次上限。软性提醒：仅陈述未完成事实与行动建议，继续执行还是
      // 直接收尾由模型自行决策；尾消息是 tool 结果，天然避开思考类模型的尾部 assistant 约束；
      // 模型对注入的回应为纯文本（未执行任何工具）视为已决定收尾，不再注入
      let continueRound = 0
      let verifyRound = 0
      let finalText = ""
      let lastFinalText = ""
      let res: Awaited<ReturnType<AgentEngine["runLoop"]>> | undefined
      for (;;) {
        res = await this.runLoop({
          sessionId,
          user,
          messages,
          systemPrompt,
          registry: this.sessionRegistry(sessionId),
          signal: controller.signal,
          env,
          provider: taskProvider,
          // 任务级额外模型接口参数：浏览器本地注入 GEBAI_LLM_EXTRA_PARAMS 时覆盖 Provider 级配置（非法 JSON 忽略）
          extraParams: parseExtraParamsSafe(env.GEBAI_LLM_EXTRA_PARAMS),
          persist: (msg) => this.opts.store.appendMessage(sessionId, msg, user),
        })
        finalText = res.text
        // 任务终结声明（res.endsTask，如 restart_server）：本轮文本已随 assistant(toolCalls) 落盘，
        // 不再作为最终回复重复落盘
        if (finalText && !res.endsTask) {
          await this.opts.store.appendMessage(sessionId, {
            // 最终轮的流式 messageId（撤回/反馈定位对刚完成的回复立即生效）；无最终轮（重复终止等循环中途退出）时生成
            id: res.lastMessageId ?? crypto.randomUUID(),
            role: "assistant",
            content: finalText,
            reasoning: res.reasoning.trim() ? res.reasoning.trim() : undefined,
            model: taskProvider.capabilities().model,
            createdAt: Date.now(),
          }, user)
          this.clearStream(sessionId) // 最终回复已持久化，在途快照清空
          // 父会话进展广播（互相感知，DESIGN「子会话运行」）：异步子会话运行中父会话每轮最终回复
          // 通知各子会话（同步 fan-out 期间父会话阻塞在 subsession_run 工具内，无此交错）——子会话据此感知父会话决策
          if ([...this.subSessionStore.values()].some((h) => h.sessionId === sessionId && h.status === "running")) {
            this.relayToSubSessions(sessionId, undefined, `【父会话进展】父会话回复:\n${subSessionNoticeHead(finalText)}`)
          }
        }
        // 任务终结声明同样跳过待办续做/收尾验证提醒：模型不会再有下一轮调用（续跑由外部机制接续）
        if (controller.signal.aborted || res.endsTask) break

        const todos = await this.opts.store.getTodos(sessionId, user)
        const pending = todos.filter((t) => t.status === "pending" || t.status === "in_progress")
        if (!pending.length) {
          // 收尾验证提醒（DESIGN「收尾验证提醒」，与待办续做同机制）：任务修改了代码文件但全程未运行
          // 任何测试/检查类命令——注入一次提醒让模型先验证再收尾（或说明不适用原因），上限 MAX_VERIFY_NUDGE 轮
          const mods = this.taskMods.get(sessionId)
          if (mods && mods.files.size > 0 && !mods.verified && verifyRound < MAX_VERIFY_NUDGE) {
            const list = [...mods.files].slice(0, 5).map((f) => `- ${f}`).join("\n")
            const more = mods.files.size > 5 ? `\n…（共 ${mods.files.size} 个文件）` : ""
            const verifyMsg = `${agentNoteHead("收尾验证", true)}\n本任务修改了 ${mods.files.size} 个代码文件，但未识别到针对这些改动的验证（测试/类型检查/lint）：\n${list}${more}\n请先运行与改动相关的测试或检查（项目自带的验证命令优先——如 bun test 指定相关测试文件、bun run typecheck / lint、make / cmake、pytest、go test、cargo test、st test / st lint 等；在子会话/脚本内跑过同样算）确认无回归后再给出最终回复；若你确已运行过验证，请指明具体命令与结果；若改动确不影响代码行为（生成产物/临时脚本等），请在回复中简要说明。`
            // 提醒落盘即 **user 角色**（与用户输入同角色、同受上下文保护）：思考类模型不接受以 assistant 结尾的
            // 请求（前缀续写）；engineNote 标记供 UI 区分展示（弱化「引擎提示」通知条，非用户气泡）
            messages.push({ role: "assistant", content: finalText })
            messages.push({ role: "user", content: verifyMsg })
            const verifyMsgId = crypto.randomUUID()
            await this.opts.store.appendMessage(sessionId, {
              id: verifyMsgId,
              role: "user",
              content: verifyMsg,
              engineNote: "verify",
              createdAt: Date.now(),
            }, user)
            this.publish(sessionId, "event.verify.nudge", { messageId: verifyMsgId, text: verifyMsg, sessionId })
            verifyRound++
            continue
          }
          break
        }
        if (continueRound >= MAX_TODO_CONTINUE) break
        // 模型对上一次提醒的回应为纯文本（未执行任何工具）：视为已决定收尾，不再打扰；
        // 仅对提醒后的回应判定（初始回复未见过提醒，首次提醒仍注入）
        if (continueRound > 0 && res && res.toolRounds === 0) break

        // 文本重复检测：回复与上上轮完全相同 → 结果尾部附防复述提示（避免待办续做空转复述，DESIGN「重复检测」）。
        // 注：需 ≥2 轮才可能触发（lastFinalText 于首次注入后才有值）——当前 MAX_TODO_CONTINUE = 1
        // 下为**休眠路径**（保留：上限调高即自动生效，逻辑本身与轮次无关）
        const repeated = finalText !== "" && finalText === lastFinalText
        // 待办续做注入 = **模拟一次 todo 查询工具调用对**（DESIGN「待办续做」）：与真实工具循环同构的
        // assistant(toolCalls)→tool 消息对——模型下一轮看到的历史是「自己刚查过待办、结果还有未完成项」，
        // 自然的行为链而非外部催办。尾消息是 tool 结果，天然避开思考类模型的尾部 assistant 约束；
        // 行动指令附在结果尾部（保命令性）；引擎合成的事实由 tool 消息的 engineNote: "todo" 标记留痕
        // （isEngineNote 字段优先命中，UI/审计可区分；assistant(toolCalls) 本身不可带 engineNote——
        // loadHistory 会把带标记的 assistant 转 user 丢掉 toolCalls，破坏配对）
        const simCallId = `todo-cont-${crypto.randomUUID()}`
        const toolOutput = `查询待办：\n${todoSnapshot(todos)}\n以上待办仍未完成：请继续执行，或确认其已无需处理后收尾。${repeated ? "\n注意：你上一次的回复与上上一次完全相同，请勿复述。" : ""}`
        messages.push({ role: "assistant", content: finalText })
        messages.push({ role: "assistant", content: "", toolCalls: [{ id: simCallId, name: "todo", arguments: { entries: [] } }] })
        messages.push({ role: "tool", content: toolOutput, toolCallId: simCallId, name: "todo" })
        await this.opts.store.appendMessage(sessionId, {
          id: crypto.randomUUID(),
          role: "assistant",
          content: "",
          toolCalls: [{ id: simCallId, name: "todo", arguments: { entries: [] } }],
          createdAt: Date.now(),
        }, user)
        await this.opts.store.appendMessage(sessionId, {
          id: simCallId,
          role: "tool",
          content: toolOutput,
          toolCallId: simCallId,
          name: "todo",
          arguments: { entries: [] },
          engineNote: "todo",
          createdAt: Date.now(),
        }, user)
        lastFinalText = finalText
        continueRound++
        // 实时可见：复用真实工具事件通道（前端自动建待办占位卡、结果到达刷新为清单，与真实 todo 调用零差异）
        this.publish(sessionId, "event.tool.call", { name: "todo", arguments: { entries: [] }, toolCallId: simCallId, sessionId })
        this.publish(sessionId, "event.tool.result", { name: "todo", toolCallId: simCallId, output: toolOutput, sessionId })
      }

      // 上下文大小与真实 usage 基线持久化（历史会话列表展示 + 下次 run 压缩判定基线）：
      // ctxInputTokens = 最近一次调用的真实 input tokens（含 system 与工具 schema）；ctxAtMessage = 那次调用
      // 已覆盖的历史消息条数（loadHistory 坐标，下次 run 以 history.slice 估算基线后的增量）；
      // ctxTokens（列表展示）= 真实基线 + 未发送增量估算；ctxCachedTokens（上下文悬浮命中率展示）= 同一
      // 次调用的提示词缓存命中（接口不返回缓存字段时 undefined）；无真值（接口不返回 usage）时估算兜底（与 toSessionInfo 同口径）
      if (finalText) messages.push({ role: "assistant", content: finalText }) // 最终回复也在基线之后，计入增量估算
      const saved = await this.opts.store.load(sessionId, user)
      if (saved && res) {
        if (res.ctxInputTokens !== undefined) {
          saved.ctxInputTokens = res.ctxInputTokens
          saved.ctxAtMessage = Math.max(0, res.ctxCountedLen - 1)
          saved.ctxTokens = res.ctxInputTokens + estimateTokens(messages.slice(res.ctxCountedLen))
          saved.ctxCachedTokens = res.ctxCachedTokens
        } else {
          saved.ctxInputTokens = undefined
          saved.ctxAtMessage = undefined
          saved.ctxTokens = estimateCtxTokens(saved.messages) + estimateSchemasTokens(this.activeSchemas(sessionId))
          saved.ctxCachedTokens = undefined
        }
        await this.opts.store.save(saved)
      }
      // 本次任务内发生的超限截断（appendMessage/compactMessages 落盘时记录）在此补一次用户可见通知
      this.notifyTrim(sessionId, saved?.trimmed?.count)
      this.publish(sessionId, "event.task.done", { sessionId })
    } catch (err) {
      const aborted = controller.signal.aborted
      this.publish(sessionId, "event.task.error", {
        error: aborted ? "cancelled" : String((err as Error).message || err),
      })
      outcome = aborted ? "cancelled" : "error"
    } finally {
      clearRunMarker(this.opts.store.getSessionDir(sessionId, user))
      for (const a of task.approvals.values()) clearTimeout(a.timer)
      for (const ch of task.choices.values()) clearTimeout(ch.timer)
      this.tasks.delete(sessionId)
      this.taskMods.delete(sessionId)
      // 父会话合并队列冲刷（仅落盘；上下文随任务结束，下次 run 经 loadHistory 进上下文）：置于 tasks.delete
      // 之后——其后完成的子会话经 mergeToParent 判定无任务直接落盘，无入队/漏排空竞态
      await this.drainParentMerges(sessionId, user).catch(() => {})
      // 任务收尾通知：会话输入队列据此派发下一条排队输入（服务模式/定时任务/飞书桥接同样受益——
      // 入队者不必是发起任务的那个连接）。必须在此处（tasks 已删、运行态已释放）调用。
      try {
        this.opts.onTaskSettled?.({ sessionId, user, outcome })
      } catch {
        /* 回调异常不得影响任务收尾 */
      }
    }
  }

  /** 任务级模型能力（多模态内联）作为参数传入：env 覆盖 GEBAI_LLM_MULTIMODAL 时按任务模型决定图片内联策略。
   *  upToIndex 为「只渲染 store 消息下标 < upToIndex 的前缀」（不传=全量）：供**缓存友好摘要请求**使用——
   *  返回的数组与主循环请求的前缀逐字节一致（同一 system 提示词 + 同一段历史 + 同样的图片内联决策），
   *  服务端前缀缓存（自动前缀缓存/上下文缓存）因此可命中：摘要调用不必以全价重发整段历史。
   *  图片内联窗口仍按**全量消息**计算（与主循环一致），否则前缀会与主循环请求失配。
   */
  /** 回放给模型的工具参数（Tool.replayArgs="omit" 的工具只保留参数名，值换占位）：
   *  context 这类工具的参数里就是被删/被替换的原文——原样随历史重发等于把删掉的内容放回上下文，
   *  模型看到的现象是「我删了它还在」。会话记录与 UI 卡片不受影响（只在本回放通道脱敏）。 */
  private replayArgsFor(name: string, args: Record<string, unknown> | undefined): Record<string, unknown> {
    const tool = this.opts.registry.resolve(name)?.tool
    if (!tool || tool.replayArgs !== "omit" || !args) return args ?? {}
    const out: Record<string, unknown> = {}
    for (const k of Object.keys(args)) out[k] = "（已省略）"
    return out
  }

  private async loadHistory(sessionId: string, user: string, inlineMultimodal = this.opts.provider.capabilities().multimodal, upToIndex?: number): Promise<MessageLike[]> {
    const session = await this.opts.store.load(sessionId, user)
    const out: MessageLike[] = []
    // 子Agent 装载提示词消息（loadedAgent 标记）：收集后统一置于历史最前（顺序保持）——
    // 装载发生在会话中途，若按原位透传会夹在 assistant(tool_calls) 与 tool 结果之间，
    // 接口校验失败（assistant tool_calls 后必须紧跟 tool 响应消息），装载后会话即无法继续
    const agentSystems: MessageLike[] = []
    // 历史图片内联窗口（从后往前数第几组图片）：超过窗口的降级为文本说明——
    // 图片永久占据上下文且不参与压缩，长会话会被历史图片占死窗口；
    // 用户附件图片与工具结果图片（read 读取的图片引用）同窗口计数
    let recentImageGroups = 0
    // 先确定哪些位置的图片允许内联（从最新往回数 INLINE_IMAGE_RECENT 组）
    const msgs = session?.messages ?? []
    const inlineAllowed = new Array<boolean>(msgs.length).fill(false)
    for (let i = msgs.length - 1; i >= 0; i--) {
      const m = msgs[i]
      const hasImages = (m.role === "user" && m.attachments?.some((a) => VISION_MIME_SET.has(a.mime))) || (m.role === "tool" && m.images?.length)
      if (!hasImages) continue
      if (recentImageGroups >= INLINE_IMAGE_RECENT) break
      inlineAllowed[i] = true
      recentImageGroups++
    }
    let idx = 0
    for (const m of msgs) {
      const allowInline = inlineAllowed[idx++]
      // 子Agent 执行过程消息：仅存档与前端回放，不进入父 LLM 上下文
      if (m.subAgent || m.subSession) continue
      // 缓存友好前缀（upToIndex 给定时）：只渲染边界内的历史；装载提示词仍全量收集——
      // 它们在全量渲染里统一置于最前，必须进前缀才能与主循环请求保持同前缀
      const inPrefix = upToIndex === undefined || idx - 1 < upToIndex
      if (m.role === "system") {
        if (m.loadedAgent && m.content) {
          agentSystems.push({ role: "system", content: m.content })
        } else if (m.compacted && m.content && inPrefix) {
          // 上下文压缩摘要：注入 **user 角色**（不混入 system 段，且避开思考类模型的尾 assistant 约束——
          // 全量压缩（scope:"all"）时摘要会落到消息末尾，assistant 形态会让后续请求 400）；
          // UI 渲染不受影响（按落盘 role=system + compacted 标记渲为压缩通知）
          out.push({ role: "user", content: `[历史摘要] ${m.content}` })
        }
        continue
      }
      if (m.role === "user") {
        if (!inPrefix) continue
        out.push({
          role: "user",
          content: m.attachments?.length ? await this.userAttachmentBlocks(sessionId, user, m.content, m.attachments, inlineMultimodal && allowInline) : m.content,
        })
      } else if (m.role === "assistant") {
        if (!inPrefix) continue
        // 推理独立字段（Message.reasoning）绝不进模型上下文——此处仅映射 content；
        // stripThinkTags 兼容旧版数据（推理曾内嵌 content 的 <think> 块），回放时一并剥离
        const content = stripThinkTags(m.content)
        // 存量兼容：标记上线前落盘的引擎提醒为 **assistant 形态**，回放改 user 角色——思考类模型（DeepSeek
        // thinking）不接受以 assistant 结尾的请求（视为前缀续写、要求回传 reasoning_content）
        if (m.role === "assistant" && isEngineNote(m)) {
          out.push({ role: "user", content })
          continue
        }
        if (m.toolCalls?.length) {
          out.push({
            role: "assistant",
            content,
            toolCalls: m.toolCalls.map((tc) => ({ id: tc.id, name: tc.name, arguments: this.replayArgsFor(tc.name, tc.arguments) })),
          })
        } else if (content) {
          out.push({ role: "assistant", content })
        }
      } else if (m.role === "tool") {
        if (!inPrefix) continue
        // 工具结果图片（read 等读取的图片引用，Message.images）：多模态且在最近内联窗口时按引用重读内联
        const imgBlocks = inlineMultimodal && allowInline && m.images?.length ? await this.toolImageBlocks(m.images) : []
        out.push({
          role: "tool",
          toolCallId: m.toolCallId,
          content: imgBlocks.length ? [{ type: "text", text: m.content }, ...imgBlocks] : m.content,
          name: m.name,
        })
      }
    }
    // 超限截断提示（会话曾因消息上限丢弃最早历史时注入）：模型据此知道更早内容已不在上下文中，
    // 而不是把「历史从中间开始」当作完整历史——截断本身不生成摘要（上下文保护只认 token 水位口径，
    // 本提示是最后一道兜底）；提示不落盘、不占会话消息条数（每次装载动态生成）
    const trimNote: MessageLike[] = session?.trimmed?.count
      ? [
          {
            role: "user",
            content: `[历史裁剪] 为控制会话长度，已从上下文中移除 ${session.trimmed.count} 条最早的非保护消息（用户输入与系统提示词原位保留；被移除消息的原文不再保留）。`,
          },
        ]
      : []
    // 会话工作目录段（独立 system 消息）：紧随主提示词之后、装载提示词之前——主提示词因此不含会话 ID
    // （同一用户多会话逐字节相同），前缀缓存跨会话可命中；压缩的「缓存友好前缀请求」经本方法渲染历史，
    // 故与主循环逐字节同前缀自动成立
    const workdirNote: MessageLike[] = this.promptDeps.workspaceSection
      ? [{ role: "system", content: this.promptDeps.workspaceSection(sessionId, user) }]
      : []
    return [...workdirNote, ...agentSystems, ...trimNote, ...out]
  }

  /**
   * 用户消息附件 → LLM 内容块（DESIGN「多模态支持」）：
   * - 图片附件且主模型声明多模态能力且 ≤8MB：压缩（原图不动，仅传输用）后 base64 内联为统一 `image` 块
   *   （携带 path/name/size 元数据，供接口拒绝图片时自动降级还原为文本说明），图片块后附尺寸说明 text 块
   *   （原始/压缩后尺寸与体积——模型感知精度与坐标缩放比）
   * - 其余（非图片/超限/文件缺失/模型无多模态能力）：文本说明（路径 + MIME + 大小 + 视觉子代理指引），
   *   由模型决定用 vision 子代理（vision_analyze）/read 等工具处理
   */
  private async userAttachmentBlocks(sessionId: string, user: string, prompt: string, refs: AttachmentRef[], inlineImages = this.opts.provider.capabilities().multimodal): Promise<Array<Record<string, unknown>>> {
    const blocks: Array<Record<string, unknown>> = [{ type: "text", text: prompt }]
    const inline = inlineImages
    for (const ref of refs) {
      const isImage = VISION_MIME_SET.has(ref.mime)
      if (inline && isImage && ref.size <= ATTACHMENT_INLINE_LIMIT) {
        try {
          const abs = this.opts.sandbox.resolvePath(user, sessionId, ref.path)
          const buf = await Bun.file(abs).arrayBuffer()
          if (buf.byteLength > 0 && buf.byteLength <= ATTACHMENT_INLINE_LIMIT) {
            // 发送给模型前才压缩（原图保留在会话 tmp/），尺寸说明随图片告知模型
            const rz = await resizeForVision(new Uint8Array(buf), ref.mime)
            blocks.push({ type: "image", mime: ref.mime, data: rz.buf.toString("base64"), path: ref.path, name: ref.name, size: ref.size })
            blocks.push({ type: "text", text: resizeNote(rz) })
            continue
          }
        } catch {
          // 文件缺失/沙箱拒绝（如历史绝对路径）：降级为文本说明
        }
      }
      blocks.push({ type: "text", text: attachmentNote(ref, isImage) })
    }
    return blocks
  }

  /** 将消息中的内联图片块降级为文本说明（返回是否发生降级）：附件块（source 缺省）与工具结果图片块
   *  （source="tool"，read 等读取的图片）分别用对应说明文案。 */
  private degradeImageBlocks(messages: MessageLike[]): boolean {
    let changed = false
    for (const m of messages) {
      if (!Array.isArray(m.content)) continue
      let next: Array<Record<string, unknown>> | undefined
      for (const b of m.content) {
        if (b.type !== "image" || typeof b.path !== "string" || typeof b.name !== "string" || typeof b.mime !== "string") continue
        next ??= [...m.content]
        next[m.content.indexOf(b)] =
          b.source === "tool"
            ? { type: "text", text: toolImageNote(b) }
            : { type: "text", text: attachmentNote({ path: b.path, name: b.name, mime: b.mime, size: Number(b.size ?? 0) }, true) }
        changed = true
      }
      if (next) m.content = next
    }
    return changed
  }

  /** 工具结果图片引用 → 统一 image 块（多模态内联，DESIGN「多模态支持」read 图片内联）：
   *  data 缺省时按绝对路径重读（历史重建的落盘引用形态）；读取失败/超限（8MB）跳过该图——
   *  工具结果文本自带说明兜底，不阻塞结果入上下文。块携带 source="tool" 供接口拒绝时降级为工具图片说明。 */
  private async toolImageBlocks(images: ToolResultImage[]): Promise<Array<Record<string, unknown>>> {
    const blocks: Array<Record<string, unknown>> = []
    for (const img of images) {
      try {
        let data = img.data
        let note = ""
        if (!data) {
          const buf = await Bun.file(img.path).arrayBuffer()
          if (buf.byteLength <= 0 || buf.byteLength > ATTACHMENT_INLINE_LIMIT) continue
          // 发送给模型前才压缩（原图不动，仅传输用），尺寸说明随图片告知模型
          const rz = await resizeForVision(new Uint8Array(buf), img.mime)
          data = rz.buf.toString("base64")
          note = resizeNote(rz)
        }
        const display = img.display ?? img.path
        blocks.push({ type: "image", mime: img.mime, data, path: display, name: basenameName(display) || display, source: "tool" })
        if (note) blocks.push({ type: "text", text: note })
      } catch {
        /* 文件缺失/不可读：跳过（文本说明兜底） */
      }
    }
    return blocks
  }


  /** 汇总所有已注册子Agent 的预置项目注册表（{AGENT_NAME_UPPER}_PROJECTS）：装载模式下总Agent 直接使用子Agent 工具时 project 参数路由用；同名去重（首个生效）。 */

  /**
   * 会话级子Agent 装载保障（每个 run 前跑，幂等）：恢复名单 = 会话记录（loadedSubAgents）∪ 装载提示词痕迹
   * ∪（仅当 loadedSubAgents 未定义——新会话/旧格式——才落到）启动预载名单 GEBAI_PRELOAD_SUB_AGENTS。
   * 重新注册进程内工具、补齐缺失的提示词消息与名单（**进程重启后的装载状态由此恢复**，无需模型重新 agent_load）；
   * 装载失败不中断任务（单个子Agent 失败跳过，仅告警）。
   */
  private async ensureSessionAgents(session: SessionData): Promise<void> {
    try {
      // env：装载提示词需动态拼接预置项目清单（{AGENT}_PROJECTS，与 runSubSession 的 presetNote 一致）
      const env = await this.opts.env.resolve(session.id, session.userId)
      // 恢复名单 = 会话记录 ∪ 装载提示词痕迹 ∪（仅新会话/旧格式才落到）预载名单：名单字段缺失但提示词消息
      // 仍在的老会话也必须重新注册工具，否则模型看得到提示词、调 {agent}_* 却报「未知工具」
      const traced = session.messages.filter((m) => m.role === "system" && m.loadedAgent).map((m) => m.loadedAgent!)
      const names = [...new Set([...(session.loadedSubAgents ?? this.opts.config.preloadSubAgents), ...traced])]
      const { dirty } = await this.loadAgentsForSession(session, names, env)
      if (dirty) await this.opts.store.save(session)
    } catch (err) {
      log.warn(`[engine] 会话子Agent 装载保障失败: ${(err as Error).message}`)
    }
  }

  /** 预置项目清单注记（子Agent 提示词开头动态追加：名称/说明/路径，供模型按名使用 project 参数）。 */


  /**
   * 装载子Agent 到会话：subAgents.load 只负责**进程级**注册（工具并入共享注册表 + 登记本会话 owner），
   * 会话级装载痕迹（提示词 system 消息 + loadedSubAgents 名单）**只以本会话记录为准**——子Agent 工具是进程级
   * 共享的，任一会话/全局装载过同名子Agent 时 load() 幂等跳过（返回空集）；若按该返回值判定「本会话是否已装载」，
   * 本会话既不会写提示词也不会记名单，重启后装载状态随之丢失。故改按 cascade 闭包（自身 + 依赖，依赖在前）
   * 逐个比对会话记录：本会话缺提示词的成员一律补写并计入 added。
   * 返回 { added: 本次新写痕迹的名字（供当前 run 注入提示词）, dirty: 会话记录是否变化（调用方据此落盘） }。
   */
  private async loadAgentsForSession(session: SessionData, names: string[], env: Record<string, string>): Promise<{ added: string[]; dirty: boolean }> {
    const added: string[] = []
    const before = session.loadedSubAgents?.join(",") ?? ""
    for (const name of names) {
      try {
        await this.opts.subAgents.load(name, session.id)
      } catch (err) {
        log.warn(`[engine] 装载子Agent ${name} 失败: ${(err as Error).message}`)
        continue
      }
      for (const n of this.opts.subAgents.cascade(name)) {
        if (session.messages.some((m) => m.loadedAgent === n)) continue // 提示词消息已持久化（幂等：重复装载/恢复场景）
        const def = this.opts.subAgents.def(n)
        if (!def) continue
        // 预置项目清单动态注入（装载模式闭环：模型按名使用 project 参数；与 runSubSession 的 presetNote 一致）；
        // 项目根注记与 subsession_run 形态（buildAgentSection）对齐——装载模式下相对路径基准仍是会话目录，
        // 注记附限定语防误导（不宣称工作目录已切换，访问项目用 project 参数或绝对路径）
        const projectRoot = this.resolveSubAgentProject(session.userId, env, n)
        const workNote = projectRoot
          ? `\n项目根: ${projectRoot}（访问项目用 project 参数传该根或绝对路径；相对路径仍以会话工作目录为基准）`
          : `\n工作目录: ${sessionPath(this.opts.config.gebaiHome, session.userId, session.id)}/tmp`
        const presetNote = this.buildPresetNote(n, projectRoot, this.presetProjectsFor(session.userId, env, n))
        session.messages.push({
          id: crypto.randomUUID().replace(/-/g, ""),
          role: "system",
          loadedAgent: n,
          content: `### ${n}（${def.description}）\n${workNote}${presetNote}${def.systemPrompt}`,
          createdAt: Date.now(),
        })
        added.push(n)
      }
    }
    // 名单归一：既有名单 ∪ 本次补写 ∪ 已有提示词痕迹——历史会话可能只有提示词消息而无名单字段（旧格式/旧缺陷），
    // 补齐后 ensureSessionAgents 才能据名单重新注册工具（会话恢复的单一来源）；仍为空则保持原值不动
    const trace = new Set<string>()
    for (const m of session.messages) if (m.loadedAgent) trace.add(m.loadedAgent)
    const merged = [...new Set([...(session.loadedSubAgents ?? []), ...added, ...trace])]
    if (merged.length) session.loadedSubAgents = merged
    return { added, dirty: added.length > 0 || (session.loadedSubAgents?.join(",") ?? "") !== before }
  }

  /**
   * 装载子Agent 到指定会话（WS sub_agent.load 带 sessionId 用）：注册工具 + 提示词 system 消息写入会话记录并落盘。
   * 返回本次实际装载集合；会话不存在抛错。
   */
  async loadAgentToSession(sessionId: string, user: string, name: string): Promise<string[]> {
    const session = await this.opts.store.load(sessionId, user)
    if (!session) throw new Error(`会话不存在: ${sessionId}`)
    const env = await this.opts.env.resolve(sessionId, user)
    const { added, dirty } = await this.loadAgentsForSession(session, [name], env)
    if (dirty) await this.opts.store.save(session)
    return added
  }

  /**
   * 从会话卸载子Agent（与 loadAgentToSession 对称）：移除该子Agent 的装载提示词消息
   * （卸载后提示词不再占用上下文）与 loadedSubAgents 记录（会话恢复时不再按记录重新装载），
   * 并注销其工具注册。**卸载到空保留 []**（区别于「新会话从未初始化」的 undefined）——否则
   * ensureSessionAgents 会把空名单当成未初始化，重启后按预载名单把刚卸载的子Agent 再装回来。
   * 会话不存在抛错。
   */
  async unloadAgentFromSession(sessionId: string, user: string, name: string): Promise<void> {
    const session = await this.opts.store.load(sessionId, user)
    if (!session) throw new Error(`会话不存在: ${sessionId}`)
    session.messages = session.messages.filter((m) => !(m.role === "system" && m.loadedAgent === name))
    if (session.loadedSubAgents) {
      session.loadedSubAgents = session.loadedSubAgents.filter((n) => n !== name)
    }
    await this.opts.store.save(session)
    // 按会话解引用：其他会话/全局仍装载同名子Agent 时工具注册保留（全局注册表被砍会导致
    // 其他会话的 resolve 失败、工具调用全部「未知工具」）
    this.opts.subAgents.unload(name, sessionId)
  }

  private buildContext(
    sessionId: string,
    user: string,
    env: Record<string, string>,
    signal: AbortSignal,
    opts?: { workdir?: string; resolveBase?: string; projects?: PresetProject[]; role?: string; messages?: MessageLike[]; registry?: Pick<ToolRegistry, "schemas" | "resolve" | "getAgentNames">; writeGuard?: ToolContext["writeGuard"]; registerDynamic?: (def: DynamicToolDef, opts?: { overwrite?: boolean }) => Promise<{ overwritten?: boolean } | void>; unregisterDynamic?: (name: string) => Promise<void>; loadIntoRegistry?: ToolRegistry; subSessionMerge?: (content?: string) => Promise<string>; fileGuardMap?: Map<string, string | null>; multimodal?: boolean; todoScope?: { get: () => Promise<TodoItem[]>; set: (t: TodoItem[]) => Promise<void> }; ownerRunId?: string; contextScope?: "run" | "session" },
    depth = 0,
  ): ToolContext {
    const store = this.opts.store
    const sandbox = this.opts.sandbox
    const self = this
    // 会话工作区（保留项目名 tmp 的解析目标）：恒定注入——workdir 可被项目绑定改写为项目根，tmp 不随之变化
    const sessionWorkdir = sandbox.workdir(user, sessionId)
    // 会话隔离根（服务模式）：会话目录——脚本 cwd/路径解析/脚本环境（HOME/TEMP/XDG）均限定于其内
    const sandboxed = sandbox.enforcedFor(user)
    const sessionRoot = sandbox.sessionDir(user, sessionId)
    /** 候选根夹取（服务模式）：项目绑定/子会话根不得把执行目录或解析基准带出会话——
     *  多用户部署下会话即隔离单元，跨会话即越界；越界时回退会话工作区。 */
    const clampToSession = (p?: string): string | undefined => {
      if (!p) return undefined
      if (!sandboxed) return p
      const rel = relative(sessionRoot, p)
      return rel === "" || (!rel.startsWith("..") && !isAbsolute(rel)) ? p : sessionWorkdir
    }
    const workdir = clampToSession(opts?.workdir) ?? sessionWorkdir
    const resolveRoot = clampToSession(opts?.resolveBase)
    const projects = opts?.projects ?? []
    // 子进程取消信号：任务取消统一生效（子Agent 不设独立超时，无额外信号源）
    const execSignal = signal
    // 已读追踪表：缺省按会话（主循环/subsession_run 新会话共用会话级表）；子会话运行传 fork 快照副本（隔离，防跨流串扰）
    let sessionReads = this.readFiles.get(sessionId)
    if (!sessionReads) {
      sessionReads = new Map()
      this.readFiles.set(sessionId, sessionReads)
    }
    const guardMap = opts?.fileGuardMap ?? sessionReads
    return {
      user,
      userRole: opts?.role,
      authMode: this.opts.authMode,
      sessionId,
      workdir,
      sessionWorkdir,
      sessionRoot,
      // 脚本子进程环境覆盖（服务模式）：HOME/TEMP/XDG 指向会话内目录（js/py 桥与 sh 子进程同口径）
      scriptEnv: sandbox.scriptEnv(user, sessionId),
      // 当前任务交互模式：show 等合并型工具按分支校验通道能力（HTML 预览仅 realtime 等）
      interactionMode: this.tasks.get(sessionId)?.interactionMode,
      boundProjectRoot: resolveRoot,
      home: this.opts.config.gebaiHome,
      env,
      sandboxed,
      // 任务级主模型多模态能力：read 等工具据此决定图片文件的处理形态（多模态=内联，非多模态=视觉子代理指引）
      multimodal: opts?.multimodal,
      // 任务取消信号：js 脚本工具等监听中止并终止子进程（sh/py 经 runCommand 默认注入 execSignal）
      signal,
      // 会话上下文快照（js 脚本工具 ctx.messages 注入源）：live messages 数组按需取值，
      // 文本抽取（内容块取 text 段）、跳过 system/空消息；条数/单条长度截断由 js-tool 侧负责
      recentMessages: opts?.messages
        ? () =>
            (opts!.messages ?? [])
              .filter((m) => m.role !== "system")
              .map((m) => ({
                role: m.role,
                ...(m.name ? { name: m.name } : {}),
                content: typeof m.content === "string" ? m.content : (m.content ?? []).map((b) => (typeof b?.text === "string" ? (b.text as string) : "")).filter(Boolean).join("\n"),
              }))
              .filter((m) => m.content.trim().length > 0)
        : undefined,
      safeMode: this.opts.config.safeMode,
      fileGuard: this.fileGuardFor(guardMap),
      // 写范围守卫：显式传入（新会话模式：预加载子Agent 名单静态已知）或按会话装载名单动态收集（装载模式）
      writeGuard: opts?.writeGuard ?? ((absPaths: string[]) => this.sessionWriteGuard(sessionId, user, env, absPaths)),
      resolvePath: (p) => {
        // 子Agent 项目绑定：路径以项目根为基准（沙箱约束用户限定项目内，豁免/本地模式放开）
        if (resolveRoot) return sandbox.enforcedFor(user) ? resolveInSandbox(resolveRoot, p) : resolve(resolveRoot, p)
        return sandbox.resolvePath(user, sessionId, p)
      },
          // node utf8 读取保留 UTF-8 BOM（Bun.file().text() 会剥离）——read 展示/edit 匹配在工具层统一
    // stripBom 去除；写入口径**不带 BOM**（write/edit 都清），故不需要补回逻辑（见 DESIGN「BOM 策略」）
      readFile: async (p) => {
        const { readFile } = await import("node:fs/promises")
        return readFile(p, "utf8")
      },
      readBinaryFile: async (p) => new Uint8Array(await Bun.file(p).arrayBuffer()),
      writeFile: async (p, content) => {
        const { mkdir, writeFile } = await import("node:fs/promises")
        const { dirname } = await import("node:path")
        await mkdir(dirname(p), { recursive: true })
        await writeFile(p, content)
      },
      writeBinaryFile: async (p, data) => {
        const { mkdir, writeFile } = await import("node:fs/promises")
        const { dirname } = await import("node:path")
        await mkdir(dirname(p), { recursive: true })
        await writeFile(p, data)
      },
      // 后端图表渲染（show 图表分支 render=backend，四语言）：惰性加载组合渲染器
      // （PlantUML TeaVM 引擎 / Mermaid + happy-dom / D2 WASM + @resvg/resvg-js），仅按需时加载，不拖慢启动/测试
      renderDiagram: async (code, opts) => {
        const { createDiagramRenderer } = await import("../support/diagram-render")
        return createDiagramRenderer().renderPng(code, { format: opts?.format, background: opts?.background, maxWidth: opts?.maxWidth, maxHeight: opts?.maxHeight })
      },
      // 文件清单基准与路径解析基准一致：绑定项目根（subsession_run 新会话 {AGENT}_PROJECT）时列出项目文件树
      // （search_symbols 等以 listFiles 为扫描清单的工具随项目根生效）；默认列出会话 tmp 子树
      listFiles: () => (resolveRoot ? walkDirFiles(resolveRoot) : store.listSessionFiles(sessionId, user)),
      listDir: async (p) => {
        const { readdir, stat } = await import("node:fs/promises")
        const entries = await readdir(p, { withFileTypes: true })
        const out: import("@gebai/sdk").FileEntry[] = []
        for (const e of entries) {
          const full = `${p}/${e.name}`
          if (e.isDirectory()) out.push({ path: e.name, size: 0, modifiedAt: 0, isDir: true })
          else {
            try {
              const st = await stat(full)
              out.push({ path: e.name, size: st.size, modifiedAt: st.mtimeMs, isDir: false })
            } catch {
              out.push({ path: e.name, size: 0, modifiedAt: 0, isDir: false })
            }
          }
        }
        return out
      },
      deleteFile: async (p) => {
        const { rm } = await import("node:fs/promises")
        await rm(p, { recursive: true, force: true })
      },
      moveFile: async (from, to) => {
        const { mkdir, rename } = await import("node:fs/promises")
        // 与 writeFile 一致：目标父目录不存在时自动创建（rename 对缺失父目录直接 ENOENT）
        await mkdir(dirname(to), { recursive: true })
        await rename(from, to)
      },
      runCommand: (cmd, o) => sandbox.exec(cmd, { cwd: o?.workdir ?? workdir, env: o?.env ?? env, timeoutMs: o?.timeoutMs, input: o?.input, signal: o?.signal ?? execSignal, user, sessionId }),
      // sh 异步后台任务服务（DESIGN「sh 异步执行」）：会话 tmp/sh-tasks/ 落盘，进程经 Sandbox.spawnBackground
      // 启动（同 exec 的 shell（Windows PowerShell）/环境脱敏/编码/进程组语义，输出合并写日志文件）
      shTasks: this.shTaskServiceFor(user, sessionId),
      uploadAttachment: async (ref) => ref.path,
      // 事件发布：todo 更新在子会话内附加 subSession 标记——前端不把它当作父会话清单更新（子会话待办卡片
      // 渲染在其折叠容器内，DESIGN「子会话运行」待办隔离）
      publish: (type, payload) =>
        self.publish(sessionId, type, opts?.ownerRunId && type === "event.todo.update" ? { ...payload, subSession: true, subSessionId: opts.ownerRunId } : payload),
      projects,
      resolveProjectPath: (name) => {
        const p = projects.find((x) => projectMatches(x, name))
        if (!p) throw new Error(`未知预置项目: ${name}`)
        return p.path
      },
      // 待办：父会话为会话级清单（随 chat.json 落盘）；子会话为运行内隔离清单（不落盘、不回流、不继承）
      getTodos: opts?.todoScope ? () => opts.todoScope!.get() : () => store.getTodos(sessionId, user),
      setTodos: opts?.todoScope ? (todos) => opts.todoScope!.set(todos) : (todos) => store.setTodos(sessionId, todos, user),
      // 对外动作渠道（act/observe 工具）：进程级单例，父子会话/子代理共用（渠道连接不该每会话一份）。
      // 未装配时为 undefined，工具层给出明确的装配说明而不是静默失败。
      ...(this.opts.channels ? { channels: this.opts.channels } : {}),
          // 人格出站治理依赖（act 的 feishu 发送审核用）：同 channels 为进程级注入。
    ...(this.opts.personaOutboundDeps ? { personaOutboundDeps: this.opts.personaOutboundDeps } : {}),
    // 人格出站润色模型（`GEBAI_PERSONA_<ID>_OUTBOUND=polish`）：用**当前任务的 provider**，
    // 不在工具层另建（否则模型配置会有两份，且任务级 envOverride 覆盖的那份被绕过）。
    polishModel: polishModelOf(this.opts.provider as never),
      // 会话管控服务（session 工具，DESIGN「会话管控」）：跨会话控制平面。store/engine 双柄注入公开面；
      // run 入口同 REST prompt 语义（脱管——不等待完成，会话事件循环自行驱动）。
      // 子会话/子代理上下文同注入（管控面不区分父子——只看目标会话与当前会话的自身保护，
      // 在工具层拒绝操作 ctx.sessionId 自身）。
      sessions: {
        store: {
          createSession: (userId: string, name?: string) => store.createSession(userId, name),
          setEnv: (id: string, userId: string, vars: Record<string, string | null>) => store.setEnv(id, userId, vars),
          listSessionInfos: (userId: string) => store.listSessionInfos(userId),
          load: (id: string, userId?: string) => store.load(id, userId ?? user),
          delete: (id: string, userId: string) => store.delete(id, userId),
        },
        engine: {
          isRunning: (id: string) => self.isRunning(id),
          cancel: (id: string) => self.cancel(id),
          windDown: (id: string, o: { reason: string; graceMs?: number }) => self.windDown(id, o),
          runtimeOf: (userId: string) => self.runtimeOf(userId),
          runningIds: (userId: string) => self.runningIds(userId),
          // **真实模型上下文窗口**（0 = 未知）：供子Agent 用真实分母报“离截断多远”。
          // 不能硬编码：`.env` 的 `GEBAI_LLM_MAX_CONTEXT` 改成 128000 时，写死的 512K 会静默说错话
          // （那就是把「一个数字两个量」换成「一个数字两个源」的同型错）。
          contextWindow: () => self.contextWindow(),
        },
        run: (id: string, userId: string, prompt: string, o?: SessionRunOptions) => self.run(id, userId, prompt, o),
      },
      // 上下文编辑（context 工具，DESIGN「上下文编辑」）：编辑的是**本次运行的上下文副本**，
      // 改完立刻派生成新会话去跑，**原会话一字不改**（历史与附件原样留档）。
      //
      // 为何不就地改原会话：上下文一变，服务端 KV 前缀缓存自改动点起全失效，之后的每一轮都在无缓存
      // 状态下重发整段历史；而派生新会话只用一份整理好的上下文从头建一次缓存，之后持续命中。
      // 仅当本上下文能拿到运行态消息数组时注入（opts.messages 可达）——拿不到就没有可编辑的副本。
      ...(opts?.messages
        ? {
            contextEdit: {
              edit: async (ops: import("../session/store").ContextEditOp[]) => {
                const r = applyContextEdits(opts.messages!, ops)
                // applyContextEdits 在有移除时返回新数组：原地回写，否则调用方持有的数组还是旧的
                if (r.messages !== opts.messages) opts.messages!.splice(0, opts.messages!.length, ...r.messages)
                return { applied: r.applied, changed: r.changed, removed: r.removed, total: opts.messages!.length }
              },
              handoff: async (instructions?: string) => {
                // 防重复交接（纵深防御）：本会话已被交接出去（标题带标记）时拒绝再派一代——
                // 上一代若没收敛住（如工具结果丢失导致原任务继续跑），会在这里把它拦住，
                // 避免「一代任务派生出两个后继」，变成多个会话并发写同一批文件。
                const already = await store.load(sessionId, user).catch(() => null)
                if (already?.name?.startsWith(HANDOFF_MARK)) {
                  throw new Error(`本会话已完成交接（${HANDOFF_MARK}${already.name.slice(HANDOFF_MARK.length)}）——原会话只读留档，请在新会话里继续工作。`)
                }
                // 用**编辑后的上下文副本**建新会话（不读 chat.json：原会话的改动一律不落盘）。
                // 交接说明不在这里写消息：新会话的开工指令由紧接着的 run() 落盘（run 恒把 prompt 追加为
                // 用户消息）——在这里再补一条会变成两条，且语义重复。
                const prompt = (instructions ?? "").trim() || "继续完成上一条任务：上下文已整理（这是同一任务的新会话，先前历史在你上面），直接接着做，不要重述已完成的部分。"
                const created = await store.deriveSession(sessionId, user, {
                  messages: opts.messages!.map((m) => ({ ...m }) as unknown as Message),
                })
                // 原会话标题加前缀标记（列表里一眼看出「已交接出去」）：只在尚无前缀时加一次，
                // 反复交接不叠积多个前缀
                const srcSession = await store.load(sessionId, user).catch(() => null)
                if (srcSession && !srcSession.name.startsWith(HANDOFF_MARK)) {
                  await store.rename(sessionId, `${HANDOFF_MARK}${srcSession.name}`.slice(0, 80), user).catch(() => {})
                }
                // 接管执行：新会话后台跑（不阻塞本任务收尾，否则两个 run 互相等待）。
                // **不禁用 context 工具**：派生会话照样能整理并再次派生（代代新生）——长任务每一代都从
                // 干净缓存起步，比在老前缀上硬撑便宜得多。
                //
                // 审批姿态**按本会话实际生效的免审结论继承**，不重推导：本会话的免审可能来自
                // 请求级 autoApprove、也可能来自会话 env `GEBAI_APPROVAL_SKIP=true`（UI 的免审开关、
                // 浏览器本地注入、REST/WS 的 env）——只认 `approvalPolicy === "auto"` 会把后一种漏掉，
                // 派生会话于是退回需审批姿态，表现为「新会话里工具执行不再自动审批」（实测缺陷）。
                //
                // env 用 buildContext 收到的 `env`（本次任务真实生效的那份）而不是 `prev.env`：
                // 新任务的 TaskState.env 要等 run() 早期几个 await 之后才赋值，交接时可能还没就绪。
                const prev = self.tasks.get(sessionId)
                const taskEnv = { ...env, ...(prev?.env ?? {}) }
                const autoApprove = await self.isApprovalSkipped(sessionId, user, taskEnv)
                // 免审姿态**落到新会话的会话 env**（不只是本次 run 的 envOverride）：新会话是全新会话，
                // 它自己的 env 里没有 `GEBAI_APPROVAL_SKIP`——只传 envOverride 的话，本代自动接管时免审，
                // 但用户之后在新会话里继续对话就又变回需审批（同一任务两套姿态，用户看到的是
                // 「交接后审批又回来了」）。会话 env 本就是会话级事实，交接时随会话一起走才对。
                if (autoApprove) {
                  await store.setEnv(created.id, user, { GEBAI_APPROVAL_SKIP: "true" }).catch(() => {})
                }
                let started = false
                try {
                  void self
                    .run(created.id, user, prompt, {
                      autoApprove,
                      interactionMode: prev?.interactionMode,
                      envOverride: taskEnv,
                      role: prev?.role,
                    })
                    .catch(() => {})
                  started = true
                } catch {
                  started = false
                }
                const fresh = await store.load(created.id, user)
                return { sessionId: created.id, name: created.name, messages: fresh?.messages.length ?? created.messages.length, started, originalIntact: true }
              },
            },
          }
        : {}),
      registry: {
        schemas: (enabledOnly = true) => (opts?.registry ?? self.opts.registry).schemas(enabledOnly),
        resolve: (name) => {
          const rt = (opts?.registry ?? self.opts.registry).resolve(name)
          return rt ? { name: rt.name, tool: rt.tool } : undefined
        },
        getAgentNames: () => (opts?.registry ?? self.opts.registry).getAgentNames(),
      },
      listSubAgentDefs: () =>
        self.opts.subAgents.list().map((d) => ({ name: d.name, description: self.agentDescription({ name: d.name, description: d.description, tools: d.tools }, user, env), preload: d.preload, loaded: d.loaded, tools: d.tools })),
      // 热加载局限提示：让 agent_load 的返回能直接说清「本次装载可能服务的是旧辅助模块」（见 sdk 契约注释）
      subAgentHotReloadNote: (name) => self.hotReloadNoteFor(name),
      loadSubAgent: async (name) => {
        // 装载子Agent 到当前会话：注册工具 + 提示词 system 消息写入会话记录并落盘；
        // 若当前 run 的 messages 可达，提示词消息同时并入系统前置段（紧跟主 system 提示词之后，
        // 装载后后续轮次立即生效，不必等下次 run；直接 push 到末尾会夹在 assistant(tool_calls)
        // 与 tool 结果之间导致接口校验失败）
        const session = await self.opts.store.load(sessionId, user)
        if (session) {
          const { added, dirty } = await self.loadAgentsForSession(session, [String(name)], env)
          if (dirty) {
            await self.opts.store.save(session)
            if (opts?.messages && added.length) {
              const newMsgs: MessageLike[] = []
              for (const n of added) {
                const msg = session.messages.find((m) => m.loadedAgent === n)
                if (msg) newMsgs.push({ role: "system", content: msg.content })
              }
              if (newMsgs.length) {
                let i = 0
                while (i < opts.messages.length && opts.messages[i].role === "system") i++
                opts.messages.splice(i, 0, ...newMsgs)
              }
            }
          }
        } else {
          // 子会话形态（临时上下文无持久化 SessionData）：仅全局注册工具（共享 owner 标记防引用表随每次子会话运行增长）
          await self.opts.subAgents.load(String(name), "subsession").catch(() => {})
        }
        // 子会话形态的双注册（DESIGN「子Agent 路由」）：ctx 处于 per-run 注册表环境（loadIntoRegistry 注入）时，
        // 工具须同时注册进本次运行注册表——仅注册进全局注册表对新会话循环不可见（reg.resolve 查不上），
        // 模型装载后立即调用会「未知工具」
        if (opts?.loadIntoRegistry) self.registerIntoRegistry(opts.loadIntoRegistry, String(name))
        // 装载结果外露（agent_load 工具的失败通道）：装载后仍未注册 = 未知名或其文件加载失败——
        // loadAgentsForSession 对单个失败是 warn+跳过（会话恢复容错语义），agent_load 语义需要真实失败
        // 原因（含 loadErrors 附因）；已装载（幂等重装）视为成功不抛
        if (!self.opts.subAgents.isLoaded(String(name))) throw new Error(self.opts.subAgents.unknownAgentError(String(name)))
      },
      // 通用后台任务（bg_task 的 j 前缀）：本视图绑定当前会话——工具在本上下文启动的异步任务
      // 只能被本会话看到/控制（跨会话不可见）；任务体在进程内跑，服务重启即消失（权威进度在产物）。
      bgJobs: new BackgroundJobRegistry(self.bgJobStore, sessionId),
      // 子会话运行服务（subsession_run 工具，DESIGN「子会话运行」）：一套注册表覆盖「执行新会话」（隔离
      // 上下文）与「并行分支」（继承上下文）两种形态；本视图绑定当前上下文（live messages 为 fork 源、当前
      // 工具面为 fork 工具面快照、当前深度为嵌套基准），子会话内可再派生子会话（进程树，深度上限 SUBAGENT_DEPTH）。
      // 句柄存引擎级共享表，本实例为按视角过滤的薄视图；父任务取消信号沿进程树下传（用户停止连带终止）。
      subSessions: opts?.messages
        ? new SubSessionRegistry({
            sessionId,
            store: self.subSessionStore,
            forkSource: opts.messages,
            parentSignal: signal,
            depth,
            ...(opts.ownerRunId ? { ownerRunId: opts.ownerRunId } : {}),
            // 启动校验前置热加载重扫（与 runSubSession 同规则）：新写/新修的子Agent 文件即时可见
            validate: async (spec) => {
              await self.opts.subAgents.refreshIfChanged().catch(() => {})
              return self.normalizeRunAgents(spec.agents, depth + 1)
            },
            // 子会话 env：按 spec 的 envMode 计算有效 env 再交给 runSubSession——env 同时决定子会话的
            // 工具可见环境与 **Provider 解析**（runSubSession 内 resolveProvider(env)），因此自定义项
            // （如 GEBAI_LLM_API_BASE / GEBAI_LLM_MODEL）能把子会话真正指向另一个端点或模型。
            // inherit（缺省）= 父任务 env + 自定义项；clear = 仅自定义项（命令子进程的 OS 基线仍由执行层合并，不受影响）。
            runner: (spec, runSignal, forkMessages, archiveHolder) =>
              self.runSubSession(
                sessionId,
                user,
                spec.envMode === "clear" ? { ...spec.env } : { ...env, ...spec.env },
                spec,
                runSignal,
                forkMessages,
                opts.registry ?? self.opts.registry,
                archiveHolder,
              ),
            // 报告合入父会话：继承上下文形态（fork）经此回调入合并队列/落盘（异步子会话晚于父任务结束时直接落盘）；
            // 隔离形态不经此路径（结果由工具返回值 / bg_task 交付）
            onDone: (handle) => self.mergeToParent(sessionId, user, env, handle, { final: true, content: handle.output ?? "" }),
          })
        : undefined,
      // 子会话与父会话双向同步（subsession_merge 工具，DESIGN「子会话运行」互相感知）：仅异步子会话运行上下文
      // 注入（runSubSession 绑定运行身份回调——传 content 先合入再统一返回父会话增量）；其余上下文未注入
      subSessionMerge: opts?.subSessionMerge,
      // 运行时工具定义/注销（js defineTool / undefineTool）：主会话 → 会话覆盖层（随会话落盘）；子会话运行 →
      // 本次运行注册表（随运行结束释放）。可选：未注入（无 registerDynamic/unregisterDynamic 来源）时
      // js 侧 defineTool / undefineTool 返回不可用错误
      defineDynamicTool: opts?.registerDynamic,
      undefineDynamicTool: opts?.unregisterDynamic,
      waitForChoice: (prompt, options, multi, plan) => self.waitForChoice(sessionId, prompt, options, multi, execSignal, plan),
      waitForEnv: (name, description, secret) => self.waitForEnv(sessionId, name, description ?? "", secret === true, execSignal),
      waitForDraw: (render) => self.waitForDraw(sessionId, render, execSignal),
      waitForCapture: (opts) => self.waitForCapture(sessionId, opts, execSignal),
      // 宿主子代理工具转发（iframe 嵌入）：宿主子代理的工具体只声明「要转给宿主什么」，
      // 具体转发（发事件、等回传）由引擎承担——子Agent 定义因此不含任何通道细节
      waitForHostCall: (call) => self.waitForHostCall(sessionId, call, execSignal),
      // 重启前在运行会话登记（restart_server 用）：列全部在跑会话而非只本会话——重置进程丢的是
      // 整个进程的会话内存态 env，定时任务/飞书桥接/其他标签页在跑的会话没有本页可重新同步
      runningSessions: () => self.runningSessionRegistry(),
      tasks: self.opts.tasks
        ? {
            add: (input, originSessionId) => self.opts.tasks!.add(user, input, originSessionId ?? sessionId),
            list: () => self.opts.tasks!.list(user),
            get: (id) => self.opts.tasks!.get(user, id),
            remove: (id) => self.opts.tasks!.remove(user, id),
            update: (id, patch) => self.opts.tasks!.update(user, id, patch),
            run: (id, runOpts) => self.opts.tasks!.run(user, id, runOpts),
            cancel: (id) => self.opts.tasks!.cancel(user, id),
            stop: (id) => self.opts.tasks!.stopRun(user, id),
            queue: async () => self.opts.tasks!.queueView(user),
            // 主动通知（task_notify）：id 缺省时由调度器按本会话反查正在运行的任务
            notify: (input, id) => self.opts.tasks!.notify(user, id, input, { sessionId }),
            runs: (id, limit) => self.opts.tasks!.runs(user, id, limit),
            files: (id) => self.opts.tasks!.files(user, id),
            readFile: (id, path) => self.opts.tasks!.readFile(user, id, path),
            writeFile: (id, path, content) => self.opts.tasks!.writeFile(user, id, path, content),
            deleteFile: (id, path) => self.opts.tasks!.deleteFile(user, id, path),
          }
        : undefined,
    }
  }

  /** 会话级 sh 后台任务服务（按 user:sessionId 复用；记录落盘会话 tmp/sh-tasks/，跨调用/跨重启可见）。 */
  private shTaskServiceFor(user: string, sessionId: string): ShTaskRunner {
    const key = `${user}:${sessionId}`
    let svc = this.shTaskServices.get(key)
    if (!svc) {
      const sandbox = this.opts.sandbox
      svc = new ShTaskRunner({
        dir: join(sandbox.workdir(user, sessionId), "sh-tasks"),
        spawner: (cmd, o) => sandbox.spawnBackground(cmd, { cwd: o.cwd, env: o.env, logPath: o.logPath, input: o.input, onChunk: o.onChunk, user, sessionId }),
      })
      this.shTaskServices.set(key, svc)
    }
    return svc
  }

  /** 工具名 → 子Agent 归属（最长 `{agent}_` 前缀匹配，路由自愈用）：无匹配返回 undefined。 */
  private subAgentForToolName(name: string): string | undefined {
    const candidates = this.opts.subAgents.list().map((d) => d.name).filter((a) => name.startsWith(`${a}_`))
    if (!candidates.length) return undefined
    return candidates.sort((a, b) => b.length - a.length)[0]
  }

  /** 热加载局限提示（若该子Agent 的辅助模块在本进程运行期间被改过）：可能是「新入口 + 旧辅助」。 */
  private hotReloadNoteFor(agent: string): string | null {
    for (const [name, note] of this.opts.subAgents.hotReloadWarnings()) {
      if (name === agent) return note
    }
    return null
  }

  /** 未知工具错误信息：命中某子Agent 命名空间时列出其可用工具全名（模型拼错工具名时的直接恢复路径）。
   *
   * 并在「该子Agent 的辅助模块在本进程运行期间被修改过」时附上热加载局限提示——这是开发循环里的
   * 高频场景（self_optimize 改完子Agent 定义立即自测）：新工具因进程内旧工具表而报「未知工具」，
   * 只说「可用工具：…（旧列表）」会被误读成「文件没写对/没注册上」，于是反复改文件排查。
   * 把真实原因写在这里，就地从「工具报错」直达「重启服务」。 */
  private unknownToolMsg(name: string): string {
    const agent = this.subAgentForToolName(name)
    if (!agent) return `未知工具: ${name}`
    const tools = Object.keys(this.opts.subAgents.def(agent)?.tools ?? {}).map((t) => `${agent}_${t}`)
    const reload = this.hotReloadNoteFor(agent)
    const suffix = reload ? `\n提示：${reload}` : ""
    return tools.length
      ? `未知工具: ${name}（${agent} 的可用工具: ${tools.join("、")}）${suffix}`
      : `未知工具: ${name}${suffix}`
  }

  /** 工具注册进指定注册表（幂等：任一工具已可解析则视为已注册；纯提示词子Agent 补注入编排工具；
   *  依赖级联同规则展开（cascade：依赖在前，reverse_site 连带 playwright、self_optimize 连带 code 等））。
   *  新会话循环内装载（路由自愈/显式 agent_load）用。 */
  private registerIntoRegistry(reg: ToolRegistry, name: string): void {
    for (const n of this.opts.subAgents.cascade(name)) {
      const def = this.opts.subAgents.def(n)
      if (!def) continue
      const keys = Object.keys(def.tools ?? {})
      if (!keys.length) {
        // 纯提示词子Agent：编排工具补注入（已注入则跳过——register 重名会抛错）
        if (!reg.resolve("agent_list")) {
          reg.register(agentListTool)
          reg.register(agentLoadTool)
          reg.register(subSessionRunTool)
        }
        continue
      }
      if (keys.some((k) => reg.resolve(`${n}_${k}`))) continue
      reg.registerSubAgentTools(n, def.tools ?? {}, def.requiresApproval)
    }
  }


  /** 新会话循环内的装载（路由自愈）：注册进本次运行注册表 + 提示词段落插入临时 messages 系统前置段 +
   *  预置项目并入 ctx.projects 引用数组——不写全局注册表、不落盘父会话记录（子会话运行隔离语义）。 */
  private async loadAgentIntoRun(
    reg: ToolRegistry,
    agent: string,
    messages: MessageLike[],
    user: string,
    env: Record<string, string>,
    sessionId: string,
    projects?: PresetProject[],
  ): Promise<void> {
    const def = this.opts.subAgents.def(agent)
    if (!def) return
    this.registerIntoRegistry(reg, agent)
    let i = 0
    while (i < messages.length && messages[i].role === "system") i++
    messages.splice(i, 0, { role: "system", content: await this.buildAgentSection(def, user, env, sessionId) })
    if (projects) {
      const seen = new Set(projects.map((p) => p.name))
      for (const p of this.presetProjectsFor(user, env, agent)) {
        if (!seen.has(p.name)) {
          seen.add(p.name)
          projects.push(p)
        }
      }
    }
  }

  /**
   * 流式调用模型（健壮性包装）：
   * - 接口异常（网络/HTTP/流中断）且本轮尚无任何产出（无文本、无工具调用）→ 指数退避重试；
   *   已有产出后断流不重试（避免重复输出），直接上抛
   * - 正常结束但空响应（无文本且无工具调用，含「只思考未输出」）→ 注入提示消息重试（不持久化）
   * - 重试耗尽仍失败时抛出中文错误（含已重试次数）
   */
  private async callModel(
    provider: LLMProvider,
    messages: MessageLike[],
    schemas: Array<{ name: string; description: string; parameters: Record<string, unknown> }>,
    signal: AbortSignal,
    onChunk?: (chunk: LLMChunk) => void,
    extraParams?: Record<string, unknown>,
    sessionId?: string,
  ): Promise<{ text: string; toolCalls: Array<{ id: string; name: string; arguments: Record<string, unknown>; argsError?: string; raw?: string }>; usage?: LLMUsage; stopReason?: string }> {
    const toolCalls: Array<{ id: string; name: string; arguments: Record<string, unknown>; argsError?: string; raw?: string }> = []
    let text = ""
    let reasoningSeen = false
    let attempts = 0
    // 重试注入的提示（仅本次调用，不写入会话历史）：泄漏/空响应时引导模型重新输出
    let hint = ""
    // 多模态图片块已降级标记（DESIGN「能力探测」自动降级）：接口拒绝图片块后一次性降级为文本说明
    let degraded = false
    // 本次调用的 usage 真值（服务端不返回时保持 undefined → 调用方估算兜底）；每次尝试重制，仅最后一次成功尝试生效
    let usage: LLMUsage | undefined
    // 最后一次成功尝试的结束原因（length/max_tokens = 输出上限截断，argsError 处理区分引导）
    let stopReason: string | undefined
    // 输出速率计量：本次尝试的生成窗口 = 首个输出 chunk 到末个输出 chunk（不含首 token 等待），
    // 与接口 usage.outputTokens 相除得解码速度真值
    let firstOutAt = 0
    let lastOutAt = 0
    // 生成中速率帧（服务端估算，前端只展示不估算）：本窗口累计估算输出 tokens 与上次推送时刻
    let estTokens = 0
    let lastTpsPushAt = 0
    for (;;) {
      const msgs = hint ? [...messages, { role: "user" as const, content: hint }] : messages
      try {
        usage = undefined
        stopReason = undefined
        firstOutAt = 0
        lastOutAt = 0
        estTokens = 0
        lastTpsPushAt = 0
        for await (const chunk of this.chatWithIdleTimeout(provider, msgs, schemas, signal, extraParams)) {
          if (chunk.type === "text") text += chunk.text
          else if (chunk.type === "reasoning" && chunk.text?.trim()) reasoningSeen = true
          else if (chunk.type === "tool_call" && chunk.toolCall) toolCalls.push({ ...chunk.toolCall, argsError: chunk.toolArgsError })
          else if (chunk.type === "done" && chunk.stopReason) stopReason = chunk.stopReason
          // 输出 chunk（正文/推理/工具调用参数）都算生成产出，用于划出生成窗口
          if (chunk.type === "text" || chunk.type === "reasoning" || chunk.type === "tool_call") {
            const at = Date.now()
            if (!firstOutAt) firstOutAt = at
            lastOutAt = at
            // 生成中速率帧（节流）：服务端估算口径（CJK 感知字符折算，与 usage 真值同量级），
            // 窗口不足不报——数字在长回答全长期间持续刷新，而不是只在调用结束时才出现
            estTokens += estimateCharsTokens(chunk.type === "tool_call" ? JSON.stringify(chunk.toolCall?.arguments ?? {}) : (chunk.text ?? ""))
            if (sessionId && firstOutAt && at - lastTpsPushAt >= TPS_PUSH_INTERVAL_MS && at - firstOutAt >= TPS_MIN_GEN_MS) {
              lastTpsPushAt = at
              const genMs = at - firstOutAt
              this.publish(sessionId, "event.session.tps", { tps: rateOf(estTokens, genMs), outTokens: estTokens, genMs, est: true, active: true })
            }
          }
          if (chunk.usage) usage = chunk.usage
          onChunk?.(chunk)
        }
      } catch (err) {
        if (signal.aborted) throw err
        // 配置类错误（模型接口地址未配置）：重试无意义，直接失败并保留指引文案
        if (err instanceof LLMConfigError) throw err
        // 图片块被接口拒绝（HTTP 4xx，如模型实际不支持 image_url）：一次性降级为文本说明后重试，
        // 模型可改走 vision 子代理（vision_analyze 外挂视觉模型路径），实现「无多模态能力自动降级」
        if (
          !text && !toolCalls.length && !reasoningSeen && !degraded &&
          /^模型接口错误（HTTP 4\d\d）/.test((err as Error).message) &&
          this.degradeImageBlocks(messages)
        ) {
          degraded = true
          attempts++
          await sleep((this.opts.retryBackoffMs ?? LLM_RETRY_BACKOFF_MS) * 2 ** (attempts - 1), signal)
          continue
        }
        // 已有产出（文本/工具调用/推理，推理已推送到前端）：不重试，避免重复输出
        if (text || toolCalls.length || reasoningSeen) throw err
        if (attempts >= LLM_RETRY_COUNT) {
          throw new Error(`模型接口调用失败（已重试 ${attempts} 次）: ${(err as Error).message}`)
        }
        // 模型服务异常且将重试（DESIGN「模型服务异常可见」）：推送前端实时提示——
        // 重试退避期间任务无任何输出，用户无从得知模型服务已出错
        if (sessionId) this.publish(sessionId, "event.model.error", { error: (err as Error).message, retry: attempts + 1, maxRetry: LLM_RETRY_COUNT, sessionId })
        hint = "" // 普通接口异常：与内容无关，不注入提示
        attempts++
        await sleep((this.opts.retryBackoffMs ?? LLM_RETRY_BACKOFF_MS) * 2 ** (attempts - 1), signal)
        continue
      }
      // 正常结束但空响应（无文本且无工具调用，含「只思考未输出」）：注入提示重试；耗尽后抛错
      if (!text && !toolCalls.length) {
        if (signal.aborted) throw new Error("cancelled")
        if (attempts < LLM_RETRY_COUNT) {
          if (sessionId) this.publish(sessionId, "event.model.error", { error: "模型未返回任何内容（空响应）", retry: attempts + 1, maxRetry: LLM_RETRY_COUNT, sessionId })
          hint = "你上一轮没有返回任何内容。请直接给出回答，或调用工具继续，不要复述要求。"
          attempts++
          await sleep(this.opts.retryBackoffMs ?? LLM_RETRY_BACKOFF_MS, signal)
          continue
        }
        throw new Error(`模型未返回任何内容（已重试 ${attempts} 次）`)
      }
      // 调用结束的收尾速率帧（active=false，前端据此结束本轮生成态）：接口返回 output tokens
      // 时用真值（est=false），否则用服务端估算收尾（est=true）；窗口过短不推
      const genMs = lastOutAt - firstOutAt
      const finalTokens = usage?.outputTokens ?? estTokens
      if (sessionId && finalTokens > 0 && genMs >= MIN_TPS_WINDOW_MS) {
        this.publish(sessionId, "event.session.tps", { tps: rateOf(finalTokens, genMs), outTokens: finalTokens, genMs, est: usage?.outputTokens === undefined, active: false })
      }
      return { text, toolCalls, usage, stopReason }
    }
  }

  /**
   * 流式调用带读空闲超时（接口假死防护）：连续超过 opts.llmIdleTimeoutMs（默认 120s）
   * 未收到任何 chunk 即中止本次调用——SSE 建立后网关/上游挂起会无限挂起任务，
   * 此前无任何总超时机制。用 Promise.race 硬超时（不依赖 provider 响应 abort——
   * fetch 会响应 abort 释放连接，但实现异常的迭代器可能不响应，超时必须强制生效）。
   * 中止后按接口异常路径处理（无产出走重试，有产出上抛）。取消仍经 signal 传播。
   */
  private async *chatWithIdleTimeout(
    provider: LLMProvider,
    messages: MessageLike[],
    schemas: Array<{ name: string; description: string; parameters: Record<string, unknown> }>,
    signal: AbortSignal,
    extraParams?: Record<string, unknown>,
  ): AsyncGenerator<LLMChunk> {
    const idleMs = this.opts.llmIdleTimeoutMs ?? LLM_IDLE_TIMEOUT_MS
    const iter = provider.chat(messages, { tools: schemas, signal, extraParams })[Symbol.asyncIterator]()
    try {
      for (;;) {
        let timer: ReturnType<typeof setTimeout> | undefined
        const timedOut = new Promise<never>((_, reject) => {
          timer = setTimeout(() => reject(new Error(`模型接口读超时（${Math.round(idleMs / 1000)} 秒无数据），判定接口假死`)), idleMs)
        })
        const next = await Promise.race([iter.next(), timedOut])
        if (timer) clearTimeout(timer)
        if (next.done) return
        yield next.value
      }
    } finally {
      void iter.return?.().catch(() => {})
    }
  }

  /** 输出上限截断的结束原因（OpenAI `length` / Anthropic `max_tokens` / Responses incomplete 对齐为 `length`）。 */
  private isTruncatedStop(stopReason: string | undefined): boolean {
    return stopReason === "length" || stopReason === "max_tokens"
  }

  /** write 类工具判定（全局 write 与子Agent 命名空间 `{agent}_write`，同 schema 可抢救）。 */
  private isWriteToolName(name: string): boolean {
    return name === "write" || name.endsWith("_write")
  }

  /**
   * 截断参数抢救落盘（大文件生成防护，DESIGN「大文件分段写入」）：write 类工具参数 JSON 未完整
   * 生成（输出被截断/非法）时，容错解析原始前缀提取 path 与已生成 content，先把部分内容落盘并
   * 登记已读——失败轮次转化为进度，模型下一轮 append 续写剩余部分即可（无需重新生成全量）。
   * 目标文件已存在且本会话未读（防盲覆盖守卫同规则适用）或前缀提取/落盘失败时返回 null，走普通错误引导。
   */
  private async salvageWriteCall(
    ctx: Pick<ToolContext, "resolvePath" | "readFile" | "writeFile" | "fileGuard">,
    raw: string,
  ): Promise<string | null> {
    const salvaged = salvageWriteArgs(raw)
    if (!salvaged) return null
    let path: string
    try {
      path = ctx.resolvePath(salvaged.path)
    } catch {
      return null
    }
    let exists = true
    try {
      await ctx.readFile(path)
    } catch {
      exists = false
    }
    if (exists && ctx.fileGuard && !ctx.fileGuard.hasRead(path)) return null
    try {
      await ctx.writeFile(path, salvaged.content)
    } catch {
      return null
    }
    ctx.fileGuard?.markRead(path, salvaged.content)
    return `工具参数 JSON 未完整生成（本次输出疑似被截断）：已将已生成的前 ${salvaged.content.length} 字符写入 ${salvaged.path}。请用 write 的 append:true 模式续写剩余内容（从已写入内容之后继续，不要重复已写入部分）。`
  }

  /** 工具参数解析失败回传文案：截断（输出上限）与普通解析失败区分引导——截断场景重新整体输出只会再次截断，
   *  引导拆小操作/分段写入。 */
  private toolArgsErrorMsg(tc: { name: string; argsError?: string }, truncated: boolean): string {
    if (truncated) {
      return `工具参数 JSON 解析失败：本次模型输出达到输出上限被截断，重新整体输出仍会被截断。请把内容拆分为更小的多次操作（大文件用 write 分段写入：首段普通 write，后续段以 append:true 续写，每段约 200~300 行）。`
    }
    return `工具参数 JSON 解析失败：模型输出的参数不是合法 JSON。原始片段: ${clipArgsError(tc.argsError)}。请重新调用 ${tc.name} 并输出合法的 JSON 参数。`
  }

  private async runLoop(params: {
    sessionId: string
    user: string
    messages: MessageLike[]
    systemPrompt: string
    registry: Pick<ToolRegistry, "schemas" | "resolve" | "getAgentNames">
    signal: AbortSignal
    env: Record<string, string>
    provider: LLMProvider
    extraParams?: Record<string, unknown>
    persist: (msg: Message) => Promise<void>
  }): Promise<{ text: string; reasoning: string; lastMessageId?: string; ctxInputTokens?: number; ctxCachedTokens?: number; ctxCountedLen: number; toolRounds: number; endsTask: boolean }> {
    const { sessionId, user, messages, registry, signal, env, provider, extraParams, persist } = params
    let rounds = 0
    let lastText = ""
    let lastReasoning = ""
    // 上下文占用口径（真实 usage 为基准，估算只补未发送增量）：ctxInputTokens = 最近一次模型调用返回的
    // 真实 input tokens（含 system 与工具 schema）；ctxCountedLen = 那次调用时 messages 长度（已被真值覆盖的部分），
    // 其后的消息（增量）尚未发送，用 estimateTokens 估算补足——下一次真实调用会用真值接管；
    // 压缩重建消息后锚点失效（makeContextRoom 原地清除），真实值由下一次调用重新建立
    const ctxUsage: { ctxInputTokens?: number; ctxCachedTokens?: number; ctxCountedLen: number } = { ctxCountedLen: 0 }
    // 重复检测（DESIGN「重复检测」）：最近 MAX_REPEAT_WINDOW 次工具调用签名窗口，
    // 相同签名（工具+参数）在窗口尾部连续出现 ≥MAX_REPEAT_HITS 次（其间无任何其他调用——
    // 结果不会变化）判定为无效重复 → 中断该次执行并注入引导提示；
    // 连续中断超过 MAX_REPEAT_STALLS 次终止循环，避免无效空转
    const recentCalls: string[] = []
    let repeatStalls = 0
    // 任务终结声明（ToolResult.endsTask，如 restart_server）：本批结果落盘后结束任务循环——不再发起
    // 下一轮模型调用（同批任一工具声明即终结，本轮全部调用照常执行与落盘）
    let taskEnded = false
    // 最终轮（无 toolCalls）的 assistantMsgId：本轮消息不在此持久化（由 run() 收口落盘），
    // 回传给 run() 用同一 id 落盘——流式增量已按该 id 推送前端，撤回/反馈对刚完成的回复立即生效
    let lastMessageId: string | undefined
    const ctx = this.buildContext(sessionId, user, env, signal, { projects: this.allPresetProjects(user, env), role: this.tasks.get(sessionId)?.role, messages, registry, registerDynamic: (def, o) => this.registerDynamicTool(sessionId, user, def, o?.overwrite === true), unregisterDynamic: (name) => this.unregisterDynamicTool(sessionId, user, name), multimodal: provider.capabilities().multimodal }, 0)

    while (rounds < MAX_TOOL_ROUNDS) {
      if (signal.aborted) throw new Error("cancelled")
      const assistantMsgId = crypto.randomUUID()
      // 本轮推理全文累积（流式 publish 的同时落盘合并为 <think> 块，历史会话可见）
      let reasoningAcc = ""

      const schemas = this.activeSchemas(sessionId)
      // 模型调用（含上下文溢出恢复：接口 4xx 上下文长度错误 = 真实大小信号，压缩后重试）
      const call = await this.callModelWithOverflowRecovery(sessionId, user, provider, messages, schemas, params.systemPrompt, signal, extraParams, ctxUsage, (chunk) => {
        // 输出方式：仅最终响应（final_only）不推送文本增量与推理流，流式输出（streaming）正常推送
        if (chunk.type === "text") {
          this.noteStream(sessionId, { messageId: assistantMsgId, text: chunk.text })
          if (this.tasks.get(sessionId)?.outputMode === "streaming") this.publish(sessionId, "event.message.delta", { text: chunk.text, messageId: assistantMsgId, sessionId })
        } else if (chunk.type === "reasoning" && chunk.text?.trim()) {
          reasoningAcc += chunk.text
          this.noteStream(sessionId, { reasoning: reasoningAcc })
          if (this.tasks.get(sessionId)?.outputMode === "streaming") this.publish(sessionId, "event.message.reasoning", { text: chunk.text, sessionId })
        }
      })
      const { text, toolCalls, usage, stopReason } = call
      lastText = text
      lastReasoning = reasoningAcc
      // 用量记账（DESIGN「用量计量与会话统计」）：每轮成功调用记一笔（含工具轮——每轮都重发历史，
      // 输入 token 逐轮累加）。未返回 usage 时以估算量记「未测到」，统计可信度得以自证。
      void this.recordUsage(
        {
          sessionId,
          user,
          kind: "chat",
          model: this.modelLabelOf(env),
          modelId: provider.capabilities().model,
          round: rounds + 1,
          ...(stopReason ? { stopReason } : {}),
        },
        usage,
      )
      if (usage?.inputTokens !== undefined) {
        ctxUsage.ctxInputTokens = usage.inputTokens
        ctxUsage.ctxCachedTokens = usage.cachedTokens
        ctxUsage.ctxCountedLen = messages.length
      }
      // 上下文大小实时推送（前端会话列表展示，单位 k）：真实 usage 基准 + 未发送增量估算；
      // 无真值（压缩重建后基线锚点失效）时退回全量估算，并补上工具 schema 段估算（schema 不在 messages
      // 里却真实计入 input_tokens）——否则压缩后推送值系统性偏低、下一轮真值回来时数值跳变；
      // ctxCachedTokens = 同一次调用的提示词缓存命中（前端上下文圆环悬浮展示命中率，接口不返回时缺省）
      const ctxTokensNow =
        ctxUsage.ctxInputTokens !== undefined
          ? ctxUsage.ctxInputTokens + estimateTokens(messages.slice(ctxUsage.ctxCountedLen))
          : estimateTokens(messages) + estimateSchemasTokens(schemas)
      this.publish(sessionId, "event.session.ctx", {
        ctxTokens: ctxTokensNow,
        ...(ctxUsage.ctxInputTokens !== undefined ? { ctxCachedTokens: ctxUsage.ctxCachedTokens } : {}),
      })
      // 展示值 + 真实 usage 基线同步落盘（只重写 meta.json，不碰 chat.json）：会话列表 / 状态快照 /
      // 页面刷新与实时推送同口径——否则这些读取面只能拿到「上次任务结束时”的值，运行中刷新会在陈旧值
      // 与当前真值之间来回跳（同一会话两个数字轮流显示）。基线**每轮即落盘**（不只任务结束，
      // 随后任何一次落盘都会把它写进 chat.json）：任务中断/进程重启后，下一次 run 的压缩判定与展示
      // 仍以真值为准而非估算（多模态下估算偏差尤大）
      await this.opts.store
        .updateCtxStats(sessionId, user, {
          ctxTokens: ctxTokensNow,
          ctxCachedTokens: ctxUsage.ctxCachedTokens,
          ...(ctxUsage.ctxInputTokens !== undefined
            ? { ctxInputTokens: ctxUsage.ctxInputTokens, ctxAtMessage: Math.max(0, ctxUsage.ctxCountedLen - 1) }
            : {}),
        })
        .catch(() => {})
      if (!toolCalls.length) {
        this.publish(sessionId, "event.message.done", { text, messageId: assistantMsgId, sessionId })
        lastMessageId = assistantMsgId
        break
      }

      normalizeToolCalls(registry, toolCalls)
      // 中间轮文本过程推送（飞书通道 GEBAI_FEISHU_BOT_NOTIFY_ASSISTANT）：带工具调用的中间轮文本
      // （模型的过程陈述/阶段结论）在持久化后单独发布——与 outputMode 正交（final_only 通道也可订阅感知）。
      // 仅非空文本发布，避免空轮（纯工具调用无陈述）噪音
      if (text.trim() && this.tasks.get(sessionId)?.notifyIntermediate) {
        this.publish(sessionId, "event.message.intermediate", { text, messageId: assistantMsgId, toolCalls: toolCalls.length, sessionId })
      }
      await persist({
        id: assistantMsgId,
        role: "assistant",
        content: text,
        reasoning: reasoningAcc.trim() ? reasoningAcc.trim() : undefined,
        model: provider.capabilities().model,
        toolCalls: toolCalls.map((tc) => ({ id: tc.id, name: tc.name, arguments: tc.arguments })),
        createdAt: Date.now(),
      })
      messages.push({ role: "assistant", content: text, toolCalls })
      this.clearStream(sessionId) // 本轮文本已随 assistant(toolCalls) 持久化，在途快照清空

      // 任务中途上下文腾挪：本次调用返回的真实 input tokens 已致窗口剩余不足一次回复
      // （cap - input < reserve）时压缩最早历史。
      // 已持久化的 assistant 消息随 loadHistory 回到重建后的消息列表（同序），后续工具结果照常追加，
      // 会话语义不受影响；压缩无效时硬护栏降级受保护消息（历史图片降级/最旧用户消息裁剪，只改本次请求形态）
      const cap2 = provider.capabilities().maxContextTokens
      const reserve2 = outputReserveTokens(cap2, provider.capabilities().maxOutputTokens)
      const overTokens = lacksOutputRoom(cap2, reserve2, ctxUsage.ctxInputTokens)
      if (overTokens) {
        await this.makeContextRoom(sessionId, user, provider, messages, params.systemPrompt, ctxUsage, schemas)
      }

      // 重复判定后终止循环：本轮剩余工具调用跳过（保持 tool 消息序列完整），随后退出
      let stopped = false
      // assistant(toolCalls) 先于执行落盘：任何中断路径（取消/审批等待取消/异常）都必须为本轮全部
      // toolCalls 补齐 tool 结果（含占位说明），否则历史留下未应答 toolCalls——严格校验的 LLM 接口
      // （OpenAI tool_calls/tool 配对）会让该会话后续每次请求都被 400 拒绝
      const toolCallDone = new Set<string>()
      // 同批并行执行的结果按完成先后落盘：appendMessage（load→push→save 共享缓存会话对象）不容忍并发
      // 调用（save 交错可能以旧覆新），promise 链串行化每次落盘；顺序不影响接口合法性（配对按 toolCallId）
      let persistChain = Promise.resolve()
      const persistTool = async (tc: { id: string; name: string }, content: string, extra: Partial<Message> = {}, imageBlocks?: Array<Record<string, unknown>>) => {
        const write = persistChain.then(() => persist({ id: crypto.randomUUID(), role: "tool", content, toolCallId: tc.id, name: tc.name, createdAt: Date.now(), ...extra }))
        persistChain = write.catch(() => {})
        await write
        toolCallDone.add(tc.id)
        // 多模态工具结果（read 图片内联）：图片块随文本块并入 tool 消息内容数组（provider 序列化为对应形态）
        messages.push({ role: "tool", content: imageBlocks?.length ? [{ type: "text", text: content }, ...imageBlocks] : content, toolCallId: tc.id, name: tc.name })
      }
      const fillMissingToolResults = async (note: (tc: { id: string; name: string }) => string) => {
        for (const rest of toolCalls) {
          if (toolCallDone.has(rest.id)) continue
          try {
            const text = note(rest)
            await persistTool(rest, text)
            // 补写占位同样推送结果事件：实时卡片从「执行中」落为终态（无配对调用由前端兜底独立结果卡）
            this.publish(sessionId, "event.tool.result", { name: rest.name, toolCallId: rest.id, output: text, sessionId })
          } catch {
            /* 补写失败不掩盖原错误 */
          }
        }
      }
      // 门控说明性结果（不执行）同样推送 call+result 事件对：前端实时建卡，与落盘历史一致——
      // 否则该调用只在刷新后可见（历史有落盘、运行时无事件），并行批次下门控结果与执行结果混排时缺卡明显
      const persistGatedNote = async (tc: (typeof toolCalls)[number], note: string) => {
        this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id })
        await persistTool(tc, note)
        this.publish(sessionId, "event.tool.result", { name: tc.name, toolCallId: tc.id, output: note, sessionId })
      }
      try {
        if (signal.aborted) {
          // 取消路径：为尚未执行的调用补写终止记录后中止（保持 assistant/tool 配对完整；
          // 结果带用户中断标记——模型下一轮能区分「用户停的」与超时、引擎错误）
          await fillMissingToolResults((tc) => userInterruptedSkippedMsg(tc.name))
          throw new Error("cancelled")
        }
        // ── 门控阶段（按调用顺序串行）：重复检测/参数抢救/路由解析（含自动装载）/审批姿态等判定
        //    全部先行完成。说明性结果（缺参引导/未知工具/禁用/安全拦截/无交互拒绝）在此直接落盘；
        //    校验点在审批门之前（坏调用不打扰用户审批）。可执行项收集进入并行阶段
        const pending: Array<{ tc: (typeof toolCalls)[number]; rt: NonNullable<ReturnType<ToolRegistry["resolve"]>>; autoLoaded: string; approvalRequired: boolean }> = []
        // 同批重复签名只检测/记录一次（DESIGN「同批工具并行执行」）：同批并行发出相同调用是有意扇出
        // ——发出时尚未见任何结果，不存在「无视结果重试」；跨轮连续重发（其间无任何其他调用）照常累积判定
        const batchSignatures = new Set<string>()
        for (const tc of toolCalls) {
          if (stopped) {
            await persistGatedNote(tc, "任务已中止：模型持续重复相同工具调用。")
            continue
          }
          const signature = toolCallSignature(tc.name, tc.arguments)
          if (!batchSignatures.has(signature)) {
            batchSignatures.add(signature)
            if (this.repeatedCall(recentCalls, tc.name, tc.arguments)) {
              // 相同工具+参数连续第 MAX_REPEAT_HITS 次重发（其间无任何其他调用，结果不会变化）：
              // 中断执行，注入提示引导模型换方向
              repeatStalls++
              const note = `已中断重复的工具调用 ${tc.name}：参数与上一次完全相同，且其间没有任何其他操作，直接重发只会得到相同结果。若在等待外部状态变化（如服务启动/构建完成），请把等待与重试并入同一次调用（如脚本内轮询）；否则请分析原因、改用其他方法，或直接给出最终回答。`
              if (repeatStalls > MAX_REPEAT_STALLS) stopped = true
              await persistGatedNote(tc, note)
              continue
            }
          }
          // 工具参数不是合法 JSON（接口聚合失败/输出被截断）：不执行（以 {} 执行会做出错误行为）。
          // write 类工具先尝试抢救落盘已生成内容（失败轮次变进度，模型 append 续写）；未抢救走错误引导
          // （截断与普通解析失败区分文案）
          if (tc.argsError) {
            const salvaged = this.isWriteToolName(tc.name) ? await this.salvageWriteCall(ctx, typeof tc.raw === "string" ? tc.raw : "") : null
            await persistGatedNote(tc, salvaged ?? this.toolArgsErrorMsg(tc, this.isTruncatedStop(stopReason)))
            continue
          }
          let rt = registry.resolve(tc.name)
          let autoLoaded = ""
          if (!rt) {
            // 路由自愈（DESIGN「子Agent 路由」）：模型直接调用了未装载子Agent 的 {agent}_* 工具——
            // 按 agent_load 同路径自动装载（注册工具 + 提示词注入会话记录与当前上下文）后重解析执行，
            // 一次可恢复的调用不再以「未知工具」失败；仍不可解析（拼错工具名等）给出该子Agent 可用工具清单
            const agent = this.subAgentForToolName(tc.name)
            if (agent) {
              await ctx.loadSubAgent(agent).catch(() => {})
              rt = registry.resolve(tc.name)
              if (rt) autoLoaded = agent
            }
          }
          if (!rt) {
            await persistGatedNote(tc, this.unknownToolMsg(tc.name))
            continue
          }
          const missing = missingRequiredArgs(rt.tool, tc.arguments)
          if (missing.length) {
            // 必填参数缺失（模型漏传）：不执行，明确报缺什么参数（防缺失值进工具被解析成字面量 "undefined"）
            await persistGatedNote(tc, missingArgsMsg(rt.name, missing))
            continue
          }
          if (this.isToolDisabled(sessionId, rt.name, rt.tool)) {
            // 通道禁用工具（DESIGN「飞书机器人集成」）：模型不应调用，被调用时阻止执行并说明原因
            await persistGatedNote(tc, this.toolDisabledMsg(rt.name))
            continue
          }
          if (this.isRiskyInSafeMode(rt.name)) {
            // 安全模式（DESIGN「安全模式」）：风险工具（命令执行/写删文件/定时任务调度）不执行、不弹审批，
            // 直接返回限制信息给模型（模型仍可见 schema，可据此改用只读方案）
            await persistGatedNote(tc, safeModeRestrictionMsg(rt.name))
            continue
          }
          const requiresByArgs = await toolRequiresApproval(rt.tool, tc.arguments, ctx)
          const approvalSkipped = await this.isApprovalSkipped(sessionId, user, env, rt.name)
          // 无交互通道硬门槛（服务模式默认 / 请求级 autoApprove=false）：无人可审批，默认需审批的工具
          // 直接拒绝（防普通用户经 REST 免审批执行敏感工具）；approval:false 只放宽交互审批——硬门槛按
          // 剥离免审标记后的审批姿态解析（js 嵌套调用同规则），防模型自行声明免审绕过
          if (
            this.noInteractionHardGate(sessionId) && this.tasks.get(sessionId)?.interactionMode === "none" && !approvalSkipped &&
            (requiresByArgs || (await toolRequiresApproval(rt.tool, stripApprovalFlags(tc.arguments) as Record<string, unknown>, ctx)))
          ) {
            await persistGatedNote(tc, this.noInteractionDenied(rt.name))
            continue
          }
          pending.push({ tc, rt, autoLoaded, approvalRequired: requiresByArgs && !approvalSkipped })
        }
        // ── 执行阶段（同批工具并行执行，DESIGN「同批工具并行执行」）：每个调用独立走「审批等待 →
        //    执行 → 落盘 → 事件推送」，互不阻塞（免审批工具不等待同批审批项）；并发上限
        //    MAX_PARALLEL_TOOLS，超出按序排队。单个调用出错不中断其他调用（取消/异常由 firstError
        //    收口，池排空后统一补齐占位再上抛，与原串行语义一致）
        let firstError: unknown
        await runToolPool(pending, MAX_PARALLEL_TOOLS, async ({ tc, rt, autoLoaded, approvalRequired }) => {
          try {
            if (signal.aborted) {
              // 未及启动即取消：就地补写用户中断占位（不能只靠收口——取消也可在收口 try 之外结束本轮，
              // 那样这条 assistant toolCall 会留下无结果的悬空配对，严格校验的模型接口会 400）
              await persistGatedNote(tc, userInterruptedSkippedMsg(tc.name))
              return
            }
            if (approvalRequired) {
              const retries = this.tasks.get(sessionId)?.retries.get(tc.id) ?? 0
              this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id, requiresApproval: true })
              this.publish(sessionId, "event.approval.request", { toolCallId: tc.id, tool: tc.name, retries, arguments: tc.arguments })
              const verdict = await this.waitApproval(sessionId, tc.id, rt.name, signal)
              // 取消路径（用户停止，cancelled 标记）：等待被信号解开时立即中止，不写「用户拒绝」虚假记录；
              // 显式拒绝：落盘拒绝消息后由下一轮 abort/循环检查结束；超时：落盘超时提示，模型可继续调整
              if (signal.aborted && this.tasks.get(sessionId)?.cancelled) throw new Error("cancelled")
              if (verdict !== "approved") {
                this.tasks.get(sessionId)?.retries.set(tc.id, retries + 1)
                const denied =
                  verdict === "timeout"
                    ? `工具调用 ${tc.name} 审批等待超时（5 分钟未响应），已跳过该调用。请调整方案，或先向用户说明需要审批的操作。`
                    : `工具调用 ${tc.name} 已被用户拒绝。请调整方案后重试，或改用其他方法。`
                await persistTool(tc, denied)
                // 拒绝/超时同样推送结果事件：实时卡片落终态（tool.call 已随审批请求发出，卡片已存在）
                this.publish(sessionId, "event.tool.result", { name: tc.name, toolCallId: tc.id, output: denied, sessionId })
                return
              }
            } else {
              this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id })
            }

            this.publish(sessionId, "event.tool.result.start", { name: tc.name, toolCallId: tc.id })
            // 取消/超时统一收口：停止按钮中断执行（脚本进程同步被杀），超时作为结果返回模型不结束任务
            const result = await this.runToolInterruptible(rt.tool, tc.arguments, ctx, signal, rt.name, sessionId, tc.id)
            // ## 「辅助模块陈旧」提示的第四个出口：**正在用的**工具
            //
            // 另三个出口（未知工具报错 / agent_load / subsession_run）都要求“重新装载或拼错工具名”
            // 才拦得到。而开发循环里最常见的一幕是：工具一直好好的、正在用，此时在进程运行期间改了
            // 这个子Agent 的辅助模块（例如把某工具的路径解析修正了）——工具名没变、也不重载，
            // 于是永远不说话，调用方拿着**旧行为**去验证修复，得出“改了没用”的结论
            // （实测：visual_diff 路径修复磁盘与单测都对，真机一直报旧错，真因是进程内辅助模块未失效）。
            // 这里把事实挂到该子Agent 的**下一次工具结果**上，且每条只提示一次。
            const staleOwner = this.subAgentForToolName(rt.name)
            const staleNote = staleOwner ? this.hotReloadNoteFor(staleOwner) : null
            const staleKey = staleNote ? `${staleOwner}\u0000${staleNote}` : ""
            const stalePrefix =
              staleNote && staleKey && !this.hotReloadNotesSurfaced.has(staleKey) && !result.output.includes(staleNote)
                ? (this.hotReloadNotesSurfaced.add(staleKey), `⚠ ${staleNote}\n---\n`)
                : ""
            // 任务终结声明（ToolResult.endsTask，如 restart_server）：结果照常截断/落盘/推送，只是不再回灌模型
            if (result.endsTask) taskEnded = true
            // 兜底截断（不依赖工具自觉）：工具未自行截断的超长输出统一截断落盘，防上下文爆炸；
            // 结构化 data 与存档扩展字段原样保留（截断只作用于模型可见文本）
            const safe = !result.truncated && result.output.length > TRUNCATE_THRESHOLD
              ? { ...(await truncate(result.output, rt.name, ctx)), blocks: result.blocks, data: result.data, subSessionArchive: result.subSessionArchive, images: result.images, endsTask: result.endsTask }
              : result
            // 陈旧提示插在**截断之后**：它是护栏告警，不该因超长截断而被切掉
            const safeOutput = stalePrefix ? `${stalePrefix}${safe.output}` : safe.output
            // 多模态工具结果图片（read 等读取的图片）：主模型多模态时内联进 tool 消息；轻量引用
            // （path/display/mime，不含 base64）随消息落盘，loadHistory 历史重建按引用重读内联
            const imageBlocks = provider.capabilities().multimodal && safe.images?.length ? await this.toolImageBlocks(safe.images) : []
            const imageRefs = safe.images?.length ? { images: safe.images.map(({ path, display, mime }) => ({ path, ...(display ? { display } : {}), mime })) } : {}
            await persistTool(tc, autoLoaded ? `（引擎已自动装载子Agent ${autoLoaded}——其工具已并入当前工具集、提示词已注入上下文）\n${safeOutput}` : safeOutput, { blocks: safe.blocks, arguments: tc.arguments, subSessionArchive: safe.subSessionArchive, ...imageRefs }, imageBlocks)
            this.publish(sessionId, "event.tool.result", {
              name: tc.name,
              toolCallId: tc.id,
              truncated: !!safe.truncated,
              filePath: safe.filePath,
              output: safeOutput,
              blocks: safe.blocks,
              sessionId,
            })
          } catch (err) {
            if (firstError === undefined) firstError = err
          }
        })
        if (firstError !== undefined) throw firstError
      } catch (err) {
        // 中断兜底：为本轮缺失结果的 toolCalls 补占位（幂等——已写过的由 toolCallDone 跳过）；
        // 取消引发的收尾（含审批等待中被取消）同样带用户中断标记，非取消的异常沿用原文案
        await fillMissingToolResults((tc) => (signal.aborted ? userInterruptedMsg(tc.name) : "任务中断：该工具调用未执行完成。"))
        throw err
      }
              // 父会话合并排空（DESIGN「子会话运行」）：本轮工具结果落盘后追加已完成子会话的报告——
        // 位于 tool 消息之后（tool_calls 配对完整），父会话下轮模型调用即见合并内容
        await this.drainParentMerges(sessionId, user, persist, messages)
      rounds++
      if (stopped || taskEnded) break
    }
    return { text: lastText, reasoning: lastReasoning, lastMessageId, ctxInputTokens: ctxUsage.ctxInputTokens, ctxCachedTokens: ctxUsage.ctxCachedTokens, ctxCountedLen: ctxUsage.ctxCountedLen, toolRounds: rounds, endsTask: taskEnded }
  }

  /**
   * 重复调用检测（DESIGN「重复检测」）：将本次工具调用签名（工具名+参数 JSON）记入滚动窗口，
   * 窗口尾部连续出现相同签名 MAX_REPEAT_HITS-1 次（本次为连续第 MAX_REPEAT_HITS 次）时判定为重复。
   * 只计连续段——其间发生过任何其他调用（如改完文件后重跑同一命令复查结果）说明模型在响应结果，
   * 不判重复；纯背靠背重发（未做任何其他操作）结果不会变化，才判无效重复。
   * 调用方负责同批去重（同批重复签名只检测/记录一次——同批并行发出相同调用是有意扇出，见「同批工具并行执行」）。
   */
  private repeatedCall(window: string[], name: string, toolArguments: Record<string, unknown>): boolean {
    const sig = toolCallSignature(name, toolArguments)
    let run = 0
    for (let i = window.length - 1; i >= 0 && window[i] === sig; i--) run++
    window.push(sig)
    if (window.length > MAX_REPEAT_WINDOW) window.shift()
    return run >= MAX_REPEAT_HITS - 1
  }

  /**
   * 通道级工具禁用判定（如飞书桥接禁用依赖前端页面的工具）：
   * 禁用名匹配精确工具名，或匹配任意子Agent 命名空间下的同名工具（`{agent}_{tool}`）。
   * 交互模式：工具声明的最低可用模式（Tool.interaction）高于当前模式时同样禁用（schema 过滤 + 执行阻止）。
   */
  /**
   * 安全模式硬阻断判定（GEBAI_SAFE_MODE=true 启动时加载，DESIGN「安全模式」）：
   * 仅任务调度类（task_add/task_update/task_remove/task_run/task_cancel 及短名命中）无法降级被阻断；
   * sh/py/js/write 等风险工具在各自 execute 内降级（白名单/审计钩子/只读 shim/写范围），引擎不拦截。
   * 拦截语义与通道禁用不同：模型仍可见该工具 schema，调用时被阻止并返回限制信息（模型可据此调整方案）。
   */
  private isRiskyInSafeMode(name: string): boolean {
    if (!this.opts.config.safeMode) return false
    return isToolBlockedInSafeMode(name)
  }

  private isToolDisabled(sessionId: string, name: string, tool?: Tool): boolean {
    const task = this.tasks.get(sessionId)
    if (!task) return false
    if (task.disabledTools.some((d) => name === d || name.endsWith(`_${d}`))) return true
    if (tool?.interaction) {
      const level: Record<InteractionMode, number> = { none: 1, multi_turn: 2, realtime: 3 }
      if (level[tool.interaction] > level[task.interactionMode]) return true
    }
    return false
  }

  /** 工具禁用原因说明（isToolDisabled 为真时取消息）：通道禁用（含交互模式不足）。 */
  private toolDisabledMsg(name: string): string {
    return `工具 ${name} 在当前通道不可用（该工具需要前端页面配合，而当前会话来自飞书聊天），请改用其他方式。`
  }

  /**
   * 工具执行包装（取消/超时统一收口）：
   * - 任务取消（停止按钮）：立即打断执行（脚本类工具经 runCommand / ctx.signal 传递的任务信号同步杀进程，
   *   `Sandbox.exec` 的 signal 支持），并**把工具自身的中断返回并进工具结果**——工具侧的中断处理在取消信号
   *   到达的同一轮返回（`[interrupted by user]` / `[interrupted]` 标记 + 中断前已产生的输出），
   *   宽限期（cancelGraceMs）内到达即作为工具结果落盘（模型下一轮看得见被中断时的真实状态）；
   *   宽限内不返回的挂起工具以统一中断标记即时收口，取消等待不被拖慢；
   *   中断返回一律附上**该调用被中断时已执行的时间**（取消信号到达时刻计时，见 elapsedNote）
   * - 执行超时（TOOL_TIMEOUT_MS）：不结束任务，把「执行超时」作为工具结果返回给模型，
   *   由模型决定调整方案重试（脚本先由 sandbox 自身超时杀进程，此兜底覆盖挂起的非脚本工具）
   * - 工具异常：转为「工具执行失败」结果（与原有行为一致）
   */
  private runToolInterruptible(tool: Tool, args: Record<string, unknown>, ctx: ToolContext, signal: AbortSignal, name: string, sessionId: string, toolCallId: string): Promise<ToolResult> {
    if (signal.aborted) return Promise.resolve({ output: userInterruptedMsg(name) })
    return new Promise<ToolResult>((resolve) => {
      let done = false
      let cancelled = false
      /** 取消信号到达时该调用已执行的时间（毫秒）：中断返回带上它（宽限期后才交回的中断结果同样按此报告）。 */
      let cancelledElapsedMs = 0
      const startedAt = Date.now()
      let timer: ReturnType<typeof setTimeout>
      let graceTimer: ReturnType<typeof setTimeout> | undefined
      let onAbort: () => void
      // 长工具心跳：执行期间按 heartbeatMs 周期发布（快工具在首个周期前结束，不产生事件）——
      // 前端空闲看门狗据此刷新活跃，阻塞类工具（sh/py 长命令）不被误判挂起取消
      const hb = setInterval(() => {
        this.publish(sessionId, "event.tool.alive", { name, toolCallId })
      }, this.opts.heartbeatMs ?? TOOL_HEARTBEAT_MS)
      const finish = (r: ToolResult) => {
        if (done) return
        done = true
        clearTimeout(timer)
        if (graceTimer) clearTimeout(graceTimer)
        clearInterval(hb)
        signal.removeEventListener("abort", onAbort)
        resolve(r)
      }
      onAbort = () => {
        cancelled = true
        cancelledElapsedMs = Date.now() - startedAt
        clearTimeout(timer) // 取消后不再需要执行超时兜底
        graceTimer = setTimeout(() => finish({ output: userInterruptedMsg(name, cancelledElapsedMs) }), this.opts.cancelGraceMs ?? TOOL_ABORT_GRACE_MS)
      }
      timer = setTimeout(
        () => finish({ output: `工具 ${name} 执行超时（超过 ${Math.round((this.opts.toolTimeoutMs ?? TOOL_TIMEOUT_MS) / 1000)} 秒）已终止。请分析原因（死循环/等待外部资源等）后调整方案，或拆分为更小步骤重试。` }),
        this.opts.toolTimeoutMs ?? TOOL_TIMEOUT_MS,
      )
      signal.addEventListener("abort", onAbort, { once: true })
      // 注册与取消的竞态：登记监听器之前信号已 abort 时监听器不会被回调（abort 事件不回放），须主动收口
      if (signal.aborted) onAbort()
      // 工具执行进入 fetch 代理作用域（透明浏览器代理判定用，见 core/support/fetch-scope.ts）；
      // trackTaskMods 等后续处理留在作用域外
      runInToolFetchScope(sessionId, () => tool.execute(args, ctx)).then(
        (r) => {
          this.trackTaskMods(sessionId, name, args, r, ctx)
          finish(cancelled ? interruptedToolResult(name, r, cancelledElapsedMs) : r)
        },
        (err) =>
          finish({
            output: cancelled ? userInterruptedErrorMsg(name, (err as Error).message, cancelledElapsedMs) : `工具执行失败: ${(err as Error).message}`,
          }),
      )
    })
  }

  /**
   * 收尾验证提醒——会话工作区（session tmp/）文件判定：该目录内是模型的**临时产物与测试夹具**（为验证
   *  某能力随手写的脚本、导出的中间结果），不是需要回归验证的代码改动——计入会让「写夹具测工具」这类
   *  任务在收尾误报提醒（实测：测试 show 工具时写的 tmp/demo.py 被当成 1 个代码文件改动）。
   *  项目内代码（项目绑定子Agent 的相对路径按项目根解析）与绝对路径用户代码不受影响。
   *  路径解析失败（沙箱越界等）按「非会话文件」处理：保守计入，不因解析异常放过真实改动。
   */
  private inSessionTmp(ctx: ToolContext, rawPath: string): boolean {
    let abs: string
    let tmp: string
    try {
      abs = ctx.resolvePath(rawPath)
      tmp = join(sessionPath(ctx.home, ctx.user, ctx.sessionId), "tmp")
    } catch {
      return false
    }
    return abs === tmp || abs.startsWith(tmp + sep)
  }

  /** 收尾验证提醒数据收集：write/edit 成功修改代码文件（拒绝/安全模式拦截与 dryRun 不计）记入文件清单；
   *  验证判定覆盖三条通道——① sh/py 的 command 命中测试/检查关键词；② 验证类工具调用（名称后缀 `run_tests`，
   *  含命名空间形态 `self_optimize_run_tests`）；③ js 编排（脚本内以 sh/py/bg_task 执行验证命令）。
   *  写类工具取命名空间短名（code_write 与全局 write 同权）；**验证工具必须用后缀正则**（短名判定会漏）. */
  private trackTaskMods(sessionId: string, name: string, args: Record<string, unknown>, result: ToolResult, ctx: ToolContext): void {
    const mods = this.taskMods.get(sessionId)
    if (!mods) return
    const short = name.includes("_") ? name.slice(name.lastIndexOf("_") + 1) : name
    if (VERIFY_TOOL_RE.test(name)) {
      mods.verified = true
    } else if (short === "write" || short === "edit") {
      if (typeof args.path !== "string") return
      if (args.dry_run === true || args.dryRun === true || result.output.includes("预演")) return
      if (MOD_REJECTED_RE.test(result.output)) return
      // 会话工作区内的文件是临时产物/测试夹具（写的验证脚本、导出的中间结果），不算需要回归验证的代码改动
      if (VERIFY_CODE_FILE_RE.test(args.path) && !this.inSessionTmp(ctx, args.path)) mods.files.add(args.path)
    } else if (short === "sh" || short === "py") {
      if (VERIFY_CMD_RE.test(String(args.command ?? ""))) mods.verified = true
    } else if (short === "js") {
      // js 编排是主推的复杂流程通道（脚本内工具像内置函数直接调用）：脚本里真去跑验证命令也算已验证。
      // 但必须「命令调用点 + 验证关键词」同时出现——脚本里 grep/read 到 lint/typecheck 字样不算，
      // 否则搜关键词类任务会被误记为已验证，反向漏掉真该提醒的场景。
      const code = String(args.code ?? "")
      if (JS_EXEC_MARK_RE.test(code) && VERIFY_CMD_RE.test(code)) mods.verified = true
    }
  }

  /** subsession_run 预加载清单校验与规范化：去重、依赖级联展开（cascade：依赖在前，与装载模式
   *  SubAgentManager.load 的依赖自动装载同规则——reverse_site 连带 playwright、self_optimize 连带 code 等）、
   *  数量与深度上限、未知名检查。同步（runSubSession）与异步（SubSessionRegistry.start）启动共用——
   *  异步启动在登记句柄前同步校验，未知名等错误立即抛给模型。 */
  private normalizeRunAgents(agents: string[], depth: number): string[] {
    const requested = [...new Set(agents)]
    // 未知名检查针对用户给定名单（依赖展开会跳过缺失依赖——用户名单错字仍须报错而非静默丢失）
    for (const name of requested) {
      // 未知子Agent 附加载失败原因（有文件但 import 抛错/缺 def 导出时引导精确修复——self_optimize 自修复闭环）
      if (!this.opts.subAgents.def(name)) throw new Error(`未知子Agent: ${name}${this.opts.subAgents.loadError(name) ? `（其文件加载失败: ${this.opts.subAgents.loadError(name)}——修复该文件后即可执行）` : ""}`)
    }
    const out: string[] = []
    for (const name of requested) {
      for (const n of this.opts.subAgents.cascade(name)) if (!out.includes(n)) out.push(n)
    }
    if (out.length > MAX_AGENTS_PER_RUN) throw new Error(`子Agent 数量超限（${out.length} > ${MAX_AGENTS_PER_RUN}）`)
    if (depth >= SUBAGENT_DEPTH) throw new Error(`子Agent 递归深度超限: ${out.join(",")}`)
    return out
  }

  /** 子会话运行（subsession_run 工具，DESIGN「子会话运行」）：一套父子会话模型统一两种形态——
   *  **隔离上下文**（inheritContext=false，exec 语义）：全新消息历史（子Agent 完整系统提示词 + 全局提示词），
   *  工具面 = 全局工具（inheritGlobalTools）+ 各子Agent 独有工具（{agent}_ 命名空间）+ 内建编排；
   *  预加载名单为空时即「通用子会话」（全局工具 + 编排，无子Agent）。结果经返回值/bg_task 交付（隔离不破坏）。
   *  **继承上下文**（inheritContext=true，fork 语义）：父上下文消息历史快照 + 父系统提示词（+子会话附注）+
   *  父工具面快照（调用方注册表视图；子会话内装载子Agent 只进本子会话）；报告完成后经注册表 onDone 合入父会话。
   *  两种形态共通：运行内待办隔离清单、异步注入 subsession_merge（同步不注入）、事件带 subSession 标记。 */
  private async runSubSession(
    sessionId: string,
    user: string,
    env: Record<string, string>,
    spec: SubSessionSpec & { runId: string; depth: number },
    signal: AbortSignal,
    forkMessages: MessageLike[],
    host: Pick<ToolRegistry, "schemas" | "resolve" | "getAgentNames">,
    archiveHolder?: SubSessionArchiveHolder,
  ): Promise<{ output: string; archive: SubSessionArchive }> {
    const archive: SubSessionArchive = {
      runId: spec.runId,
      agents: spec.agents,
      input: spec.input,
      output: "",
      messages: [{ role: "user", content: spec.input }],
      subsession: { name: spec.name, ...(spec.model ? { model: spec.model } : {}) },
    }
    // 存档活引用交给注册表句柄：运行中（bg_task status/list）即可看到轮次/工具调用实时增长
    if (archiveHolder) archiveHolder.archive = archive
    // 本次运行私有工具注册表（子会话内装载子Agent 只进本子会话，不写父会话记录/全局注册表）；安全模式同规则
    const reg = new BaseToolRegistry({ safeMode: this.opts.config.safeMode })
    // 运行内待办清单（隔离，DESIGN「子会话运行」待办隔离）：子会话的 todo 工具读写本清单——
    // 不落盘、不回流父会话、不继承父会话待办；随运行结束释放
    const todos: TodoItem[] = []
    const todoScope = {
      get: async () => [...todos],
      set: async (next: TodoItem[]) => {
        todos.splice(0, todos.length, ...next)
      },
    }
    const defs = spec.agents.map((name) => this.opts.subAgents.def(name)!)
    // 预加载子Agent 的提示词段（每个子Agent 前加职责分隔头；继承形态追加在父系统提示词之后）
    const sections: string[] = []
    for (const def of defs) sections.push(await this.buildAgentSection(def, user, env, sessionId))
    let messages: MessageLike[]
    let ctxOpts: {
      workdir?: string
      resolveBase?: string
      projects?: PresetProject[]
      provider?: LLMProvider
      subSession: { name: string; model?: string }
      drainInbox?: () => string[]
      subSessionMergeApply?: (content?: string) => Promise<string>
      fileGuardMap?: Map<string, string | null>
      todoScope?: { get: () => Promise<TodoItem[]>; set: (t: TodoItem[]) => Promise<void> }
    }
    const modelNote = spec.model ? `，模型路由 ${spec.model}` : ""
    if (spec.inheritContext) {
      // ── fork：父上下文（消息历史 + 系统提示词 + 工具面）────────────────────────────────────
      // 工具面快照：父上下文注册表视图逐项注册（含已装载子Agent 与动态工具；禁用态工具不进快照）
      for (const s of host.schemas(false)) {
        const rt = host.resolve(s.name)
        if (rt && rt.enabled !== false) reg.register(rt.tool, rt.agent)
      }
      // 追加预加载子Agent（可选）：独有工具并入本子会话工具面（{agent}_ 命名空间；与父已装载者重名幂等跳过）
      for (const def of defs) {
        if (reg.getAgentNames().includes(def.name)) continue
        reg.registerSubAgentTools(def.name, def.tools ?? {}, def.requiresApproval)
      }
      // fork 快照补齐：父会话在 subsession_run 工具调用内派生子会话——快照尾部带尚未应答的
      // assistant(toolCalls)（本轮工具批处理进行中）。严格校验的接口（tool_calls 后必须紧跟 tool 响应）会 400，
      // 为悬空 toolCall 合成占位结果（紧随已有 tool 结果之后，配对完整）
      const fork = [...forkMessages]
      const lastToolCalls = [...fork].reverse().find((m) => m.role === "assistant" && m.toolCalls?.length)
      if (lastToolCalls?.toolCalls?.length) {
        const answered = new Set(fork.filter((m) => m.role === "tool").map((m) => m.toolCallId))
        for (const tc of lastToolCalls.toolCalls) {
          if (!answered.has(tc.id)) fork.push({ role: "tool", content: "（父会话已派生子会话，该工具调用结果不在本子会话上下文中）", toolCallId: tc.id, name: tc.name })
        }
      }
      // 系统提示词：父上下文同一系统提示词（fork 快照首条 system 消息，单源复用）+ 子会话附注 + 预加载子Agent 提示词段
      const addendum = `\n\n【并行子会话】你是父会话当前上下文派生的子会话「${spec.name}」${modelNote}，与其他子会话、父会话同时执行。请专注完成本子会话任务，可使用全部工具；其他子会话可能并行修改同一文件，写入前先读取最新内容。子会话内不要向用户提问（ask 类交互不适用子会话），需审批的工具照常走审批。${
        spec.async
          ? `协作感知（subsession_merge，双向）：传 content 即交出阶段性成果（立即合入父会话并广播其他子会话，本子会话继续执行，可多次）；不传即拉取父会话完整增量（父会话输入/回复、其他子会话合入全文）；两种用法都返回父会话新进展——合入通知（【子会话感知】/【父会话进展】）只是摘要，需要完整内容时就调 subsession_merge。`
          : `本子会话为同步运行（父会话正在等待结果）：阶段性发现直接写入最终报告即可，运行完成时报告自动合入父会话。`
      }收到进展后据此调整分工，避免重复工作或冲突。完成后直接输出最终报告（结论/产物/关键发现），报告将合入父会话——不要输出与子会话任务无关的内容。`
      const sysContent = (typeof fork[0]?.content === "string" ? fork[0].content : this.buildSystemPrompt(sessionId, user, env)) + addendum
      // 会话工作目录段：fork 快照自带（父主循环装配点的首条 system）；缺失时补一条——
      // 顺序固定为「主提示词 → 工作目录 → 装载提示词 → 历史」，与父会话逐字节同前缀
      const hasWorkspaceNote = fork.slice(1).some((m) => typeof m.content === "string" && m.content.startsWith("当前会话工作目录:"))
      const workspaceNote: MessageLike[] = hasWorkspaceNote || !this.promptDeps.workspaceSection ? [] : [{ role: "system", content: this.promptDeps.workspaceSection(sessionId, user) }]
      messages = [{ role: "system", content: `${sysContent}${sections.length ? `\n\n${sections.join("\n\n")}` : ""}` }, ...workspaceNote, ...fork.slice(1), { role: "user", content: spec.input }]
      // 已读追踪 fork 快照（防误覆盖/防陈旧覆盖的子会话隔离）：拷贝 fork 点父会话已读表——此后父会话/
      // 兄弟子会话的读写互不串扰（fork 后他人读过的文件不视为本子会话已读）
      const forkReads = new Map(this.readFiles.get(sessionId) ?? [])
      ctxOpts = {
        projects: this.allPresetProjects(user, env),
        subSession: archive.subsession!,
        fileGuardMap: forkReads,
        todoScope,
      }
    } else {
      // ── exec：隔离新上下文（子Agent 提示词 + 全局工具/全局提示词）──────────────────────────
      const inheritGlobals = spec.inheritGlobalTools !== false
      let orchestrationInjected = false
      for (const def of defs) {
        reg.registerSubAgentTools(def.name, def.tools ?? {}, def.requiresApproval)
        // 简化定义（无工具，含纯 md 定义）或未加载子Agent：注入编排工具（原名暴露，无 {agent}_ 前缀，仅注入一次）
        // ——支持组合式子 Agent 与通用子会话通过 agent_load/agent_list/subsession_run/bg_task 编排其他子会话
        if (!def.tools || Object.keys(def.tools).length === 0) {
          if (!orchestrationInjected) {
            reg.register(agentListTool)
            reg.register(agentLoadTool)
            reg.register(subSessionRunTool)
            reg.register(bgTaskTool)
            orchestrationInjected = true
          }
        }
      }
      if (!defs.length && !orchestrationInjected) {
        reg.register(agentListTool)
        reg.register(agentLoadTool)
        reg.register(subSessionRunTool)
        reg.register(bgTaskTool)
        orchestrationInjected = true
      }
      // 编排能力（与父会话主循环一致）：tool_schemas 批量查询工具输出结构、js 脚本动态编程
      // （构建期排除清单 GEBAI_BUILD_EXCLUDE_TOOLS 同规则生效）
      if (!isGlobalToolExcluded("tool_schemas")) reg.register(toolSchemasTool)
      if (!isGlobalToolExcluded("js")) reg.register(jsTool)
      // 全局工具继承（默认开启，DESIGN「子会话运行的上下文隔离」）：read/write/grep/sh 等全局工具（含
      // project 参数路由）一并注册——子会话与父会话工具面同构；已注册的名字跳过（{agent}_ 前缀名不冲突）
      if (inheritGlobals) {
        for (const tool of Object.values(createGlobalTools())) {
          // 配置门控工具（如未配搜索服务的 web_search）：子会话按自身 env 同样不给——工具面与父会话同构
          if (isConfigGatedToolDisabled(tool.name, env)) continue
          if (reg.resolve(tool.name)) continue
          reg.register(tool)
        }
      }
      // 项目绑定（隔离形态）：{AGENT_NAME_UPPER}_PROJECT 指定子Agent 的项目根——工作目录与路径解析以项目根为基准
      let baseProjectRoot: string | undefined
      const mergedPresets: PresetProject[] = []
      const seen = new Set<string>()
      for (const def of defs) {
        baseProjectRoot ??= this.resolveSubAgentProject(user, env, def.name)
        for (const p of this.presetProjectsFor(user, env, def.name)) {
          if (!seen.has(p.name)) {
            seen.add(p.name)
            mergedPresets.push(p)
          }
        }
      }
      const safeNote = this.opts.config.safeMode
        ? `\n安全模式已启用（风险能力降级而非禁用）：sh 仅允许只读命令白名单；py/js 为只读运行时（写文件/子进程/网络屏蔽，仅保留文件读取）；write/edit/file 限定用户目录内；任务调度（task_*）不可用；部分子Agent 风险工具未注册。`
        : ""
      const globalsNote = inheritGlobals
        ? `全局工具已继承进本会话（read/write/edit/ls/grep/glob/file/sh/py/fetch_url/todo/ask 等，与父会话同名同参——文件工具可用 project 参数路由项目，未传时相对路径以${baseProjectRoot ? "项目根" : "会话工作目录"}为基准）；预加载子Agent 只提供独有工具（以 {agent}_ 前缀调用）。`
        : `本会话未继承全局工具（inherit_global_tools=false）：仅预加载子Agent 的工具（以 {agent}_ 前缀调用）与内建编排（tool_schemas/js）。`
      const globalPromptPart = spec.inheritGlobalPrompt !== false
        ? `以下为总Agent 全局系统提示词（父会话行为约定与全局能力说明；路径基准与工具可用性以本会话上文为准）:\n${this.buildSystemPrompt(sessionId, user, env)}\n\n`
        : ""
      // 会话工作目录段：与父会话同口径（独立 system 消息，紧随本子会话首条 system 之后）
      const workspaceNote = this.promptDeps.workspaceSection ? `\n${this.promptDeps.workspaceSection(sessionId, user)}` : ""
      // 编排指引（js 优先）防重复注入：注入全局提示词时其编排段已含同款内容，开场白不再复述
      const orchestrationNote =
        spec.inheritGlobalPrompt !== false
          ? ""
          : "可预判的多步固定流程优先用 js 脚本动态编程一次执行（脚本内工具像内置函数一样直接 await read(params) 调用、ctx 注入会话上下文，可用 tool_schemas 批量查询工具输出结构，语法详见 js 工具描述）；纯系统操作也可编写脚本（sh/py）一次执行——避免大量单步工具调用浪费往返与词元。"
      messages = [
        {
          role: "system",
          content: `你正在一个子会话中执行任务（与父会话隔离，执行过程不进入父会话上下文；运行结束其结果交付父会话）。子会话「${spec.name}」${modelNote}${spec.agents.length ? `，已预加载子Agent: ${spec.agents.join(", ")}，其完整系统提示词如下` : "，未预加载子Agent"}。\n${globalsNote}${orchestrationNote ? `\n${orchestrationNote}` : ""}${safeNote}${workspaceNote}\n\n${globalPromptPart}${sections.join("\n\n")}`,
        },
        { role: "user", content: spec.input },
      ]
      ctxOpts = {
        workdir: baseProjectRoot ?? undefined,
        resolveBase: baseProjectRoot,
        projects: withBuiltinProjectsFn(this.promptDeps, user, mergedPresets),
        subSession: archive.subsession!,
        todoScope,
      }
    }
    // fork 点父会话水位（subsession_merge 增量拉取基准）：此刻存储尾部即 fork 快照的持久化等价
    // （父会话阻塞/并发推进均以本次快照为界，增量只含此后的新消息）
    if (spec.inheritContext) {
      const forkSession = await this.opts.store.load(sessionId, user)
      const forkHandle = this.subSessionStore.get(spec.runId)
      if (forkHandle) forkHandle.forkAt = forkSession?.messages.length ?? 0
    }
    // 模型路由（多路接口）：spec.model 命中路由走独立 Provider（未注入/未命中回落任务级）
    const taskProvider = this.opts.resolveProvider?.(env) ?? this.opts.provider
    const provider = spec.model ? (this.opts.resolveModelProvider?.(env, spec.model) ?? taskProvider) : taskProvider
    // 异步运行注入合并工具（subsession_merge，DESIGN「子会话运行」）：同步运行不注入——父会话正阻塞等待，
    // 阶段性合入既无收益又与最终交付重复（要求：同步不注入合并工具）
    const subSessionMergeApply = spec.async
      ? async (content?: string) => {
          if (content !== undefined) {
            const h = this.subSessionStore.get(spec.runId)
            if (h) await this.mergeToParent(sessionId, user, env, h, { final: false, content })
          }
          return await this.parentSnapshot(sessionId, user, spec.runId)
        }
      : undefined
    if (spec.async) reg.register(subSessionMergeTool)
    this.publish(sessionId, "event.subsession.start", { runId: spec.runId, agents: spec.agents, input: spec.input, depth: spec.depth, subsession: spec.name, ...(spec.model ? { model: spec.model } : {}), sessionId })
    try {
      const output = await this.runSubSessionLoop(sessionId, user, env, spec.agents, spec.input, messages, reg, signal, spec.depth, archive, {
        ...ctxOpts,
        provider,
        subSessionMergeApply,
        // 父会话通知收件箱（互相感知）：无关同步/异步——通知由父会话或其他子会话的合入触发
        drainInbox: () => {
          const h = this.subSessionStore.get(spec.runId)
          const out = h?.inbox ?? []
          if (h) h.inbox = []
          return out
        },
      })
      archive.output = output
      return { output, archive }
    } catch (err) {
      // 取消/异常：把「已跑到哪」的部分过程存档随错误携带（注册表落进句柄 → bg_task 终态回传，
      // 历史回放不丢过程；完整存档构造在循环内失败点前已更新 messages）
      const e = (err instanceof Error ? err : new Error(String(err))) as Error & { archive?: unknown }
      const partial = archive.messages.length ? archive : undefined
      if (partial) e.archive = partial
      this.publish(sessionId, "event.subsession.done", { runId: spec.runId, agents: spec.agents, output: "", error: String((err as Error).message || err), subsession: spec.name, sessionId })
      throw e
    }
  }

  /**
   * 子会话报告/阶段性成果合入父会话（DESIGN「子会话运行」）：最终合入（注册表 onDone）与阶段性合入
   * （subsession_merge 传 content）的统一实现——构造合并消息（role=user + engineNote="subsession"，内容头行
   * 自描述 + subSessionMerged 标记；最终合入携带完整过程存档 subSessionArchive，阶段性不带——子会话仍在执行、
   * 存档为活引用）入父会话上下文、推送 event.subsession.merged（前端实时渲染合并消息）、
   * 广播通知其他运行中子会话（互相感知）。
   * merge=summary（合入粒度）：超阈值报告先经任务级模型摘要（summarizeSubSessionReport）再合入——失败全文兜底；
   * 异步方法（摘要含模型调用），同步运行经注册表 done promise 等待合入完成（工具结果返回时合并消息必已入队）。
   */
  private async mergeToParent(sessionId: string, user: string, env: Record<string, string>, handle: SubSessionHandle, opts: { final: boolean; content: string }): Promise<void> {
    if (opts.final) handle.merged = true
    let raw = opts.content.trim() || "（子会话已完成，无最终文本输出）"
    // 摘要合入（merge=summary）：短报告不值得一次模型调用，原文合入；全文保留在过程存档/bg_task
    let summarized = false
    if (handle.merge === "summary" && raw.length > SUBSESSION_MERGE_SUMMARY_SKIP_CHARS) {
      const summary = await this.summarizeSubSessionReport(raw, env, { sessionId, user })
      if (summary && summary.length < raw.length) {
        raw = summary
        summarized = true
      }
    }
    // 长度保护（子会话输出无落盘兜底，纯父上下文保护）：超限保留头尾 + 省略说明
    const kind = opts.final ? "子会话报告" : "阶段性成果"
    const content =
      raw.length > SUBSESSION_MERGE_MAX_CHARS
        ? `${raw.slice(0, Math.floor(SUBSESSION_MERGE_MAX_CHARS * 0.7))}\n…（${kind}过长，中间省略约 ${raw.length - SUBSESSION_MERGE_MAX_CHARS} 字符）\n${raw.slice(-Math.floor(SUBSESSION_MERGE_MAX_CHARS * 0.3))}`
        : raw
    const header = opts.final ? (summarized ? "已合并（摘要合入）" : "已合并") : summarized ? "阶段性合入（摘要）" : "阶段性合入"
    const msg: Message = {
      id: crypto.randomUUID(),
      // 合并消息**落盘即 user + engineNote: "subsession"**（与其余引擎注入同一口径）：思考类模型不接受以
      // assistant 结尾的请求，而合入注入位置就在本轮 tool 结果之后（下一条即模型调用）——assistant
      // 形态会让父会话下一次调用 400（实测）；标记供前端渲染为「子会话合入」通知条（非用户气泡）。
      // subSessionMerged 保留来源标识（互相感知/父会话增量标注来源）+ 携带过程存档（UI 折叠容器）
      role: "user",
      engineNote: "subsession",
      content: `${agentNoteHead(`子会话「${handle.name}」${header}`)}\n${content}${summarized ? "\n（报告全文见子会话过程存档，bg_task wait 可取回）" : ""}`,
      createdAt: Date.now(),
      subSessionMerged: { runId: handle.runId, name: handle.name, ...(handle.model ? { model: handle.model } : {}) },
      ...(opts.final && handle.archive ? { subSessionArchive: handle.archive } : {}),
    }
    this.enqueueParentMerge(sessionId, user, msg)
    this.publish(sessionId, "event.subsession.merged", { messageId: msg.id, runId: handle.runId, name: handle.name, ...(handle.model ? { model: handle.model } : {}), text: msg.content, sessionId })
    const noticeLead = opts.final ? "已完成并合入父会话（最终报告）" : "阶段性合入父会话"
    this.relayToSubSessions(sessionId, handle.runId, `【子会话感知】子会话「${handle.name}」${noticeLead}:\n${subSessionNoticeHead(content)}`)
  }

  /** 合并消息入父会话（最终/阶段性共用）：父会话任务运行中入合并队列（runLoop 工具批处理边界排空），否则直接落盘。 */
  private enqueueParentMerge(sessionId: string, user: string, msg: Message): void {
    if (this.tasks.has(sessionId)) {
      const q = this.parentMerges.get(sessionId) ?? []
      q.push(msg)
      this.parentMerges.set(sessionId, q)
    } else {
      void this.opts.store.appendMessage(sessionId, msg, user).catch(() => {})
    }
  }

  /** 父会话通知广播（互相感知）：把通知压入本会话其他运行中子会话的收件箱（子会话执行循环轮首排空注入）。 */
  private relayToSubSessions(sessionId: string, exceptRunId: string | undefined, notice: string): void {
    for (const h of this.subSessionStore.values()) {
      if (h.sessionId !== sessionId || h.status !== "running" || h.runId === exceptRunId) continue
      ;(h.inbox ??= []).push(notice)
    }
  }

  /**
   * 父会话增量快照（subsession_merge 拉取返回体，DESIGN「子会话运行」互相感知）：返回父会话自 fork/上次同步
   * 以来的全部新消息——父会话用户输入/回复、其他子会话合入全文、父会话工具结果摘要。
   * 水位推进至当前存储尾部；合并队列中尚未落盘的合入一并回显并登记已投递 id（防其落盘后在下次增量中重复出现）；
   * 本子会话自己的合入跳过（内容自产，无需回显）。
   */
  private async parentSnapshot(sessionId: string, user: string, runId: string): Promise<string> {
    const h = this.subSessionStore.get(runId)
    if (!h || h.status !== "running") return "（子会话已结束，无法同步父会话）"
    const session = await this.opts.store.load(sessionId, user)
    const msgs = session?.messages ?? []
    const from = Math.min(h.syncedAt ?? h.forkAt ?? msgs.length, msgs.length)
    const delivered = (h.deliveredMergeIds ??= new Set<string>())
    const perMsg = 1200
    const head = (t: string, max: number) => {
      const flat = t.trim()
      return flat.length <= max ? flat : `${flat.slice(0, max)}\n…（该消息过长已截断）`
    }
    // 引擎提示（子会话合入/定时任务写回/提醒，role=user + engineNote）的来源标签：与前端展示名同口径
    const noteLabel = (m: { engineNote?: string; subSessionMerged?: { name: string } }) =>
      m.subSessionMerged?.name ? `合并·${m.subSessionMerged.name}` : m.engineNote === "task" ? "任务" : "引擎提示"
    const lines: string[] = []
    for (const m of msgs.slice(from)) {
      if (delivered.has(m.id)) continue
      if (m.subSessionMerged?.runId === runId) continue // 本子会话自己的合入：内容自产
      // 引擎提示不计为「父会话用户」（否则子会话报告/定时任务写回会冒充用户输入）
      if (isEngineNote(m)) lines.push(`【${noteLabel(m)}】${head(m.content, perMsg)}`)
      else if (m.role === "user") lines.push(`【父会话用户】${head(m.content, perMsg)}`)
      else if (m.role === "assistant") lines.push(`【父会话回复】${head(m.content, perMsg)}`)
      else if (m.role === "tool") lines.push(`【父会话工具·${m.name ?? "?"}】${head(m.content, 600)}`)
      // system（装载提示词/压缩摘要）：fork 后新增的装载提示词对子会话无操作意义，跳过
    }
    // 合并队列中未落盘的合入（同步 fan-out 期间其他子会话的合入在队列、落盘在工具批处理边界）
    for (const q of this.parentMerges.get(sessionId) ?? []) {
      if (delivered.has(q.id) || q.subSessionMerged?.runId === runId) continue
      delivered.add(q.id)
      lines.push(`【合并·${q.subSessionMerged?.name ?? "?"}】${head(q.content, perMsg)}`)
    }
    h.syncedAt = msgs.length
    return lines.length ? lines.join("\n\n") : "（父会话自 fork/上次同步以来暂无新消息）"
  }

  /** 父会话合并队列排空：把已完成子会话的合并消息追加进存储与当前任务上下文（位于本轮 tool 结果之后——
   *  assistant(toolCalls)→tool 配对完整，父会话下轮模型调用即见合并内容）。runLoop 工具批处理边界调用；
   *  任务收尾（run finally）仅落盘冲刷（上下文随任务结束，下次 run 经 loadHistory 进上下文）。 */
  private async drainParentMerges(sessionId: string, user: string, persist?: (msg: Message) => Promise<void>, messages?: MessageLike[]): Promise<void> {
    const q = this.parentMerges.get(sessionId)
    if (!q?.length) return
    this.parentMerges.delete(sessionId)
    for (const msg of q) {
      try {
        if (persist) await persist(msg)
        else await this.opts.store.appendMessage(sessionId, msg, user)
        // 进模型上下文与落盘同形（都是 user + engineNote）：注入位置就在本轮 tool 结果之后，
        // assistant 形态会让思考类模型判为前缀续写并 400（实测）
        messages?.push({ role: "user", content: msg.content })
      } catch {
        /* 落盘失败不阻断任务收尾（与中断补写同策略） */
      }
    }
  }

  /** 解析子Agent 项目根（{AGENT_NAME_UPPER}_PROJECT 环境变量，未配置时回落 SubAgentDef.projectRoot
   *  默认项目根——如 self_optimize 脚本调试模式自动推导歌白仓库根）：**服务模式下不生效**（会话即
   *  隔离单元，项目绑定会把执行根带出会话）；本地模式放开（沙箱未启用）。 */
  private resolveSubAgentProject(user: string, env: Record<string, string>, agentName: string): string | undefined {
    if (this.opts.sandbox.enforcedFor(user)) return undefined
    const key = `${agentName.toUpperCase().replace(/-/g, "_")}_PROJECT`
    const raw = env[key]?.trim()
    if (raw) return isAbsolute(raw) ? raw : resolve(process.cwd(), raw)
    const fallback = this.opts.subAgents.def(agentName)?.projectRoot?.(env)
    if (!fallback) return undefined
    return isAbsolute(fallback) ? fallback : resolve(process.cwd(), fallback)
  }

  /** 项目约定注入：项目根存在 AGENTS.md（兼容 AGENT.md 命名）时读取并注入系统提示词；不存在/不可读静默跳过，超长截断防上下文膨胀。 */
  private async loadProjectAgentsMd(root: string | undefined): Promise<string> {
    if (!root) return ""
    const { readFile } = await import("node:fs/promises")
    for (const file of ["AGENTS.md", "AGENT.md"]) {
      try {
        const content = (await readFile(join(root, file), "utf8")).trim()
        if (!content) continue
        const capped = content.length > 8000 ? `${content.slice(0, 8000)}\n…（${file} 过长已截断）` : content
        return `\n\n项目约定（${file}，编码/维护必须遵守）:\n${capped}`
      } catch {
        /* 文件不存在或不可读：跳过 */
      }
    }
    return ""
  }

    /** 解析子Agent 预置项目注册表（{AGENT_NAME_UPPER}_PROJECTS 环境变量，JSON 数组）：非法 JSON 静默忽略；同名去重（首个生效）。
   *  服务模式下不生效（会话隔离：项目清单不再作为可寻址根）。 */
  private presetProjectsFor(user: string, env: Record<string, string>, agentName: string): PresetProject[] {
    if (this.opts.sandbox.enforcedFor(user)) return []
    const key = `${agentName.toUpperCase().replace(/-/g, "_")}_PROJECTS`
    const raw = env[key]
    if (!raw) return []
    let list: unknown
    try {
      list = JSON.parse(raw)
    } catch {
      return []
    }
    if (!Array.isArray(list)) return []
    const out: PresetProject[] = []
    const seen = new Set<string>()
    for (const item of list) {
      if (!item || typeof item !== "object") continue
      const p = item as Record<string, unknown>
      const name = typeof p.name === "string" ? p.name.trim() : ""
      const path = typeof p.path === "string" ? p.path.trim() : ""
      if (!name || !path || seen.has(name)) continue
      // 别名同规则防占用（tmp）与去重；别名与项目名/其他别名冲突时先到先得（find 首个匹配生效）
      const aliases = Array.isArray(p.aliases) ? p.aliases.filter((a): a is string => typeof a === "string" && !!a.trim() && a.trim() !== RESERVED_PROJECT_TMP).map((a) => a.trim()) : []
      // 保留名冲突防呆（DESIGN「项目机制」）：启动校验覆盖进程环境变量，此处兜底前端注入的任务级 env
      if (name === RESERVED_PROJECT_TMP) throw new Error(`预置项目名 "${RESERVED_PROJECT_TMP}" 为保留名（会话工作区），请改名（${key} 配置项）`)
      // 项目路径：本地模式语义（绝对路径直用、相对按进程 cwd 解析）——服务模式在方法开头已返回空
      const root = isAbsolute(path) ? path : resolve(process.cwd(), path)
      seen.add(name)
      out.push({ name, path: root, description: typeof p.description === "string" && p.description.trim() ? p.description.trim() : undefined, aliases: aliases.length ? aliases : undefined })
    }
    return out
  }

  /** 子会话执行循环（subsession_run 派生运行，DESIGN「子会话运行」）：与主循环同构（审批/重复检测/
   *  轮次上限/流式推送/截断/事件推送），差异只在：不落盘会话消息而收集进存档、不设独立超时（中止靠父任务
   *  取消信号传播）、待办为运行内隔离清单。继承/隔离两种上下文形态由 runSubSession 组装好后进入本循环。 */
  private async runSubSessionLoop(
    sessionId: string,
    user: string,
    env: Record<string, string>,
    agents: string[],
    input: string,
    messages: MessageLike[],
    reg: ToolRegistry,
    signal: AbortSignal,
    depth: number,
    archive: SubSessionArchive,
    ctxOpts?: {
      workdir?: string
      resolveBase?: string
      projects?: PresetProject[]
      provider?: LLMProvider
      subSession?: { name: string; model?: string }
      drainInbox?: () => string[]
      subSessionMergeApply?: (content?: string) => Promise<string>
      fileGuardMap?: Map<string, string | null>
      todoScope?: { get: () => Promise<TodoItem[]>; set: (t: TodoItem[]) => Promise<void> }
    },
  ): Promise<string> {
    let rounds = 0
    let lastText = ""
    void agents
    void input
    // 重复检测（与主循环一致，DESIGN「重复检测」）：相同工具+参数连续重发（其间无其他调用）中断并注入引导提示，超限终止
    const recentCalls: string[] = []
    let repeatStalls = 0
    // 取消中止判定：子会话不设独立超时，中止仅由父任务取消传播（报「已取消」）
    const activeSignal = signal
    const abortReason = () => (activeSignal.reason instanceof Error ? activeSignal.reason.message : activeSignal.reason ? String(activeSignal.reason) : "cancelled")
    // 会话上下文注入：messages 透传 buildContext（js 脚本工具 ctx.messages 快照源）；
    // 运行时工具定义进本次运行注册表（随运行结束释放，不落盘、不外泄父会话）；
    // ownerRunId = 本次运行标识——本上下文内再派生子会话时作为其 parentRunId（进程树），同时标记待办隔离作用域
    // 任务级主模型：与父会话一致，env 配置 GEBAI_LLM_* 时重建 Provider（无覆盖沿用启动实例）；
    // 子会话（ctxOpts.provider）按模型路由解析的独立 Provider 优先——多路接口并行
    // （先于 ctx 解析：ctx.multimodal 按任务级 Provider 能力注入，read 等工具据此决定图片处理形态）
    const taskProvider = ctxOpts?.provider ?? this.opts.resolveProvider?.(env) ?? this.opts.provider
    const ctx = this.buildContext(
      sessionId,
      user,
      env,
      signal,
      {
        workdir: ctxOpts?.workdir,
        resolveBase: ctxOpts?.resolveBase,
        projects: ctxOpts?.projects,
        registry: reg,
        loadIntoRegistry: reg,
        role: this.tasks.get(sessionId)?.role,
        writeGuard: this.defsWriteGuard(agents, env),
        messages,
        fileGuardMap: ctxOpts?.fileGuardMap,
        subSessionMerge: ctxOpts?.subSessionMergeApply,
        todoScope: ctxOpts?.todoScope,
        ownerRunId: archive.runId,
        // 上下文编辑作用域：子会话运行无会话记录（上下文全在本次 run 的内存里），
        // context 工具直接对本轮消息数组应用——不落盘、不外泄父会话
        contextScope: "run",
        // 子会话运行内定义的工具只进本次运行注册表（随运行结束释放）：同名定义天然覆盖（reg.register 原地替换），
        // 不提供 unregisterDynamic（运行内注销语义不成立，js 侧 undefineTool 会返回环境不支持）
        registerDynamic: async (def) => {
          reg.register(makeDynamicTool(def))
        },
        multimodal: taskProvider.capabilities().multimodal,
      },
      depth,
    )
    // 任务级额外模型接口参数（浏览器本地注入 GEBAI_LLM_EXTRA_PARAMS）：非法 JSON 忽略
    const extraParams = parseExtraParamsSafe(env.GEBAI_LLM_EXTRA_PARAMS)
    // 存档收集（替代原逐条落盘）：执行过程消息追加进 archive.messages，最终由 subsession_run 扩展字段落盘
    const pushArchive = (entry: SubSessionEntry) => {
      archive.messages.push(entry)
      return Promise.resolve()
    }

    while (rounds < MAX_TOOL_ROUNDS) {
      if (activeSignal.aborted) throw new Error(abortReason())
      // 父会话通知注入（互相感知，DESIGN「子会话运行」）：其他子会话合入/父会话进展的通知
      // 在轮首排空注入——位于上一轮 tool 结果之后（tool_calls 配对完整），子会话下轮模型调用即见
      for (const notice of ctxOpts?.drainInbox?.() ?? []) {
        await pushArchive({ role: "user", content: notice })
        messages.push({ role: "user", content: notice })
      }
      // 每轮重推 start 事件（同 runId 幂等，前端容器已存在时忽略）：前端容器随消息重载丢失
      // （切走会话/断线重连）后，新一轮 delta 前可据此重建折叠容器；携子会话名与模型路由标识
      this.publish(sessionId, "event.subsession.start", { runId: archive.runId, agents, input, depth, ...(ctxOpts?.subSession ? { subsession: ctxOpts.subSession.name, ...(ctxOpts.subSession.model ? { model: ctxOpts.subSession.model } : {}) } : {}), sessionId })
      const assistantMsgId = crypto.randomUUID()
      // 执行过程：子会话的模型回复文本/推理实时推送到前端（与主循环同流显示，携 subSession 标记）
      let reasoningAcc = ""
      const { text, toolCalls, stopReason } = await this.callModel(taskProvider, messages, reg.schemas().filter((s) => !this.isToolDisabled(sessionId, s.name, reg.resolve(s.name)?.tool)), activeSignal, (chunk) => {
        if (chunk.type === "text") {
          // subSession 标记：区别于主循环推送，渠道层可据此识别「子会话运行过程」事件；
          // 仅最终响应（final_only）不推送子会话过程文本；异步子会话在发起任务结束后仍照常推送
          // （任务已不在 tasks 表，缺省视为 streaming——final_only 会话仅在任务存续期内可判定）
          this.noteStream(sessionId, { messageId: assistantMsgId, text: chunk.text, subSession: true, subSessionId: archive.runId })
          if ((this.tasks.get(sessionId)?.outputMode ?? "streaming") === "streaming") this.publish(sessionId, "event.message.delta", { text: chunk.text, messageId: assistantMsgId, subSession: true, subSessionId: archive.runId, sessionId })
        } else if (chunk.type === "reasoning" && chunk.text?.trim()) {
          reasoningAcc += chunk.text
          this.noteStream(sessionId, { reasoning: reasoningAcc })
          if ((this.tasks.get(sessionId)?.outputMode ?? "streaming") === "streaming") this.publish(sessionId, "event.message.reasoning", { text: chunk.text, subSession: true, subSessionId: archive.runId, messageId: assistantMsgId, sessionId })
        }
      }, extraParams, sessionId)
      lastText = text
      if (!toolCalls.length) {
        this.publish(sessionId, "event.message.done", { text, messageId: assistantMsgId, subSession: true, subSessionId: archive.runId, sessionId })
        // 子会话运行收尾：最终回复入存档（折叠容器回放展示）
        if (text) {
          await pushArchive({ role: "assistant", content: text, reasoning: reasoningAcc.trim() ? reasoningAcc.trim() : undefined })
        }
        this.clearStream(sessionId, archive.runId)
        this.publish(sessionId, "event.subsession.done", { runId: archive.runId, agents, output: text, ...(ctxOpts?.subSession ? { subsession: ctxOpts.subSession.name } : {}), sessionId })
        return text
      }

      normalizeToolCalls(reg, toolCalls)
      await pushArchive({ role: "assistant", content: text, reasoning: reasoningAcc.trim() ? reasoningAcc.trim() : undefined, toolCalls: toolCalls.map((tc) => ({ id: tc.id, name: tc.name, arguments: tc.arguments })) })
      messages.push({ role: "assistant", content: text, toolCalls })
      this.clearStream(sessionId, archive.runId) // 本轮文本已入存档，在途快照清空（只清本 run 的，不误清并行主任务快照）
      let stopped = false
      // 任务终结声明（与主循环同规则）：本批结果入存档后结束本运行的循环，不再发起下一轮模型调用
      let taskEnded = false
      // 门控阶段（按调用顺序串行，与主循环同构）：判定全部先行完成，说明性结果直接入存档；
      // 可执行项进入并行阶段（同批工具并行执行，DESIGN「同批工具并行执行」）
      // 同批重复签名只检测/记录一次（与主循环同因）：同批并行发出相同调用是有意扇出，跨轮连续重发（其间无其他调用）照常累积判定
      const batchSignatures = new Set<string>()
      const pending: Array<{ tc: (typeof toolCalls)[number]; rt: NonNullable<ReturnType<ToolRegistry["resolve"]>>; autoLoaded: string; approvalRequired: boolean }> = []
      // 门控说明性结果（不执行）同样推送 call+result 事件对（与主循环同因）：前端实时建卡，与存档回放一致
      const gatedNote = async (tc: (typeof toolCalls)[number], note: string) => {
        this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id, subSession: true, subSessionId: archive.runId })
        await pushArchive({ role: "tool", content: note, toolCallId: tc.id, name: tc.name })
        messages.push({ role: "tool", content: note, toolCallId: tc.id, name: tc.name })
        this.publish(sessionId, "event.tool.result", { name: tc.name, toolCallId: tc.id, output: note, subSession: true, subSessionId: archive.runId, sessionId })
      }
      for (const tc of toolCalls) {
        if (stopped) {
          await gatedNote(tc, "任务已中止：模型持续重复相同工具调用。")
          continue
        }
        const signature = toolCallSignature(tc.name, tc.arguments)
        if (!batchSignatures.has(signature)) {
          batchSignatures.add(signature)
          if (this.repeatedCall(recentCalls, tc.name, tc.arguments)) {
            repeatStalls++
            if (repeatStalls > MAX_REPEAT_STALLS) stopped = true
            await gatedNote(tc, `已中断重复的工具调用 ${tc.name}：参数与上一次完全相同，且其间没有任何其他操作，直接重发只会得到相同结果。若在等待外部状态变化（如服务启动/构建完成），请把等待与重试并入同一次调用（如脚本内轮询）；否则请分析原因、改用其他方法，或直接给出最终回答。`)
            continue
          }
        }
        // 工具参数不是合法 JSON：与主循环一致（截断先抢救落盘、未抢救区分引导），回传错误让模型修正（不执行）
        if (tc.argsError) {
          const salvaged = this.isWriteToolName(tc.name) ? await this.salvageWriteCall(ctx, typeof tc.raw === "string" ? tc.raw : "") : null
          await gatedNote(tc, salvaged ?? this.toolArgsErrorMsg(tc, this.isTruncatedStop(stopReason)))
          continue
        }
        let rt = reg.resolve(tc.name)
        let autoLoaded = ""
        if (!rt) {
          // 路由自愈（与主循环一致，DESIGN「子Agent 路由」）：子会话内的装载走本运行注册表 + 临时 messages
          // 插段（loadAgentIntoRun），不写全局注册表/父会话记录（子会话隔离语义）
          const agent = this.subAgentForToolName(tc.name)
          if (agent) {
            await this.loadAgentIntoRun(reg, agent, messages, user, env, sessionId, ctxOpts?.projects).catch(() => {})
            rt = reg.resolve(tc.name)
            if (rt) autoLoaded = agent
          }
        }
        if (!rt) {
          await gatedNote(tc, this.unknownToolMsg(tc.name))
          continue
        }
        const missing = missingRequiredArgs(rt.tool, tc.arguments)
        if (missing.length) {
          // 必填参数缺失（模型漏传，与主循环同规则）：不执行，明确报缺什么参数
          await gatedNote(tc, missingArgsMsg(rt.name, missing))
          continue
        }
        if (this.isToolDisabled(sessionId, rt.name, rt.tool)) {
          await gatedNote(tc, this.toolDisabledMsg(rt.name))
          continue
        }
        if (this.isRiskyInSafeMode(rt.name)) {
          // 安全模式：子Agent 内风险工具同样拦截（与主循环一致），返回限制信息供子Agent 调整方案
          await gatedNote(tc, safeModeRestrictionMsg(rt.name))
          continue
        }
        const requiresByArgs = await toolRequiresApproval(rt.tool, tc.arguments, ctx)
        const approvalSkipped = await this.isApprovalSkipped(sessionId, user, env, rt.name)
        // 与主循环一致：无交互通道硬门槛（服务模式默认 / 请求级 autoApprove=false）按默认审批姿态拒绝
        //（approval:false 免审标记剥离后解析，防绕过）
        if (
          this.noInteractionHardGate(sessionId) && this.tasks.get(sessionId)?.interactionMode === "none" && !approvalSkipped &&
          (requiresByArgs || (await toolRequiresApproval(rt.tool, stripApprovalFlags(tc.arguments) as Record<string, unknown>, ctx)))
        ) {
          await gatedNote(tc, this.noInteractionDenied(rt.name))
          continue
        }
        pending.push({ tc, rt, autoLoaded, approvalRequired: requiresByArgs && !approvalSkipped })
      }
      // 执行阶段（并行，与主循环同构）：审批等待 → 执行 → 存档 → 事件；存档条目按完成先后追加
      // （仅前端回放顺序，不进 LLM 上下文）；单个调用出错不中断其他调用，池排空后上抛首个错误
      let firstError: unknown
      await runToolPool(pending, MAX_PARALLEL_TOOLS, async ({ tc, rt, autoLoaded, approvalRequired }) => {
        try {
          if (activeSignal.aborted) throw new Error(abortReason())
          if (approvalRequired) {
            const retries = this.tasks.get(sessionId)?.retries.get(tc.id) ?? 0
            this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id, requiresApproval: true, subSession: true, subSessionId: archive.runId })
            this.publish(sessionId, "event.approval.request", { toolCallId: tc.id, tool: tc.name, retries, arguments: tc.arguments, subSession: true, subSessionId: archive.runId, sessionId })
            const verdict = await this.waitApproval(sessionId, tc.id, rt.name, activeSignal)
            // 子会话内：取消/超时信号解开等待后立即中止（存档随运行整体，取消由上层按已取消结果收尾）
            if (activeSignal.aborted) throw new Error(abortReason())
            if (verdict !== "approved") {
              this.tasks.get(sessionId)?.retries.set(tc.id, retries + 1)
              const denied = verdict === "timeout" ? `工具调用 ${rt.name} 审批等待超时，已跳过。` : `工具调用 ${rt.name} 已被用户拒绝。请调整方案。`
              await pushArchive({ role: "tool", content: denied, toolCallId: tc.id, name: tc.name })
              messages.push({ role: "tool", content: denied, toolCallId: tc.id, name: tc.name })
              // 拒绝/超时同样推送结果事件（与主循环同因）：实时卡片落终态
              this.publish(sessionId, "event.tool.result", { name: tc.name, toolCallId: tc.id, output: denied, subSession: true, subSessionId: archive.runId, sessionId })
              return
            }
          } else {
            this.publish(sessionId, "event.tool.call", { name: tc.name, arguments: tc.arguments, toolCallId: tc.id, subSession: true, subSessionId: archive.runId })
          }
          // 取消/超时统一收口：父任务停止均中断执行（脚本进程同步被杀），超时作为结果返回模型
          this.publish(sessionId, "event.tool.result.start", { name: tc.name, toolCallId: tc.id, subSession: true, subSessionId: archive.runId, sessionId })
          const result = await this.runToolInterruptible(rt.tool, tc.arguments, ctx, activeSignal, rt.name, sessionId, tc.id)
          if (result.endsTask) taskEnded = true
          // 兜底截断（与主循环一致）：超长工具输出统一截断，防存档膨胀；结构化 data 与存档扩展字段原样保留
          const safe = !result.truncated && result.output.length > TRUNCATE_THRESHOLD
            ? { ...(await truncate(result.output, rt.name, ctx)), blocks: result.blocks, data: result.data, subSessionArchive: result.subSessionArchive, images: result.images, endsTask: result.endsTask }
            : result
          // 嵌套子会话：运行的存档递归挂到工具消息上（历史回放嵌套容器）；不进父上下文，
          // provider 序列化只取已知字段，额外字段不会泄漏进 LLM 请求
          const nested = safe.subSessionArchive ? { subSessionArchive: safe.subSessionArchive } : {}
          const withNote = autoLoaded ? `（引擎已自动装载子Agent ${autoLoaded}——其工具已并入本次执行、提示词已注入上下文）\n${safe.output}` : safe.output
          // 多模态工具结果图片（read 等读取的图片）：主模型多模态时内联进本次运行的 tool 消息
          // （子会话运行为内存态，无落盘引用——随运行结束释放，不进存档/UI 走 blocks）
          const imageBlocks = taskProvider.capabilities().multimodal && safe.images?.length ? await this.toolImageBlocks(safe.images) : []
          await pushArchive({ role: "tool", content: withNote, blocks: safe.blocks, toolCallId: tc.id, name: tc.name, arguments: tc.arguments, ...nested })
          messages.push({ role: "tool", content: imageBlocks.length ? [{ type: "text", text: withNote }, ...imageBlocks] : withNote, toolCallId: tc.id, name: tc.name, ...nested })
          this.publish(sessionId, "event.tool.result", {
            name: tc.name,
            toolCallId: tc.id,
            truncated: !!safe.truncated,
            filePath: safe.filePath,
            output: safe.output,
            blocks: safe.blocks,
            subSession: true,
            subSessionId: archive.runId,
            sessionId,
          })
        } catch (err) {
          if (firstError === undefined) firstError = err
        }
      })
      if (firstError !== undefined) throw firstError
      rounds++
      if (stopped || taskEnded) break
    }
    // 循环上限退出（重复调用风暴终止）：同样推送 done 事件折叠容器
    this.publish(sessionId, "event.subsession.done", { runId: archive.runId, agents, output: lastText, ...(ctxOpts?.subSession ? { subsession: ctxOpts.subSession.name } : {}), sessionId })
    return lastText
  }

  private waitApproval(sessionId: string, toolCallId: string, tool: string, signal?: AbortSignal): Promise<ApprovalVerdict> {
    const task = this.tasks.get(sessionId)
    // 任务已结束（异步分支/后台运行晚于主线完成时触发审批）：无人可审批，按超时跳过——
    // 缺任务直接访问 task.approvals 会抛错使运行整体失败
    if (!task) return Promise.resolve("timeout")
    const pre = task.pendingDecisions.get(toolCallId)
    if (pre !== undefined) {
      task.pendingDecisions.delete(toolCallId)
      markSettled(task, toolCallId)
      notifyInteractionSettled(this.publishFn, sessionId, "approval", toolCallId)
      return Promise.resolve(pre ? "approved" : "rejected")
    }
    // 取消/超时信号：abort 立即以「timeout」解开等待（否则 await 永久挂起，任务收尾不完成；
    // 取消路径由消费处 cancelled 标记短路，不落盘）；卡已发布，同样要告知了结
    if (signal?.aborted) {
      notifyInteractionSettled(this.publishFn, sessionId, "approval", toolCallId)
      return Promise.resolve("timeout")
    }
    return new Promise<ApprovalVerdict>((resolve) => {
      let timer: ReturnType<typeof setTimeout>
      let onAbort: () => void
      const stopAlive = startInteractionAlive(sessionId, this.publishFn, "approval", toolCallId)
      const done = (v: ApprovalVerdict) => {
        clearTimeout(timer)
        stopAlive()
        signal?.removeEventListener("abort", onAbort)
        task.approvals.delete(toolCallId)
        markSettled(task, toolCallId)
        notifyInteractionSettled(this.publishFn, sessionId, "approval", toolCallId)
        resolve(v)
      }
      onAbort = () => done("timeout")
      timer = setTimeout(() => done("timeout"), APPROVAL_TIMEOUT)
      signal?.addEventListener("abort", onAbort, { once: true })
      task.approvals.set(toolCallId, { sessionId, toolCallId, tool, resolve: done, timer })
    })
  }

  private async saveAttachments(sessionId: string, user: string, attachments: AttachmentInput[]): Promise<AttachmentRef[] | undefined> {
    if (!attachments.length) return undefined
    const { writeFile, mkdir } = await import("node:fs/promises")
    const tmp = this.opts.store.getTmpDir(sessionId, user)
    const refs: Array<{ path: string; mime: string; name: string; size: number }> = []
    const usedNames = new Set<string>()
    for (const a of attachments) {
      // 名称消毒：仅取 basename，拒绝路径分隔符与穿越（防止 ../ 逃逸会话目录）
      let name = basenameName(a.name)
      if (!name) throw new Error(`附件名无效: ${a.name}`)
      await mkdir(tmp, { recursive: true })
      // 来源路径统一按沙箱规则基于会话根解析：沙箱启用时限定会话目录内（防任意文件读取）；
      // 本地模式基于会话根解析（绝对路径放行）——修复相对进程 CWD 解析导致附件读取失败的缺陷
      const src = a.path ? this.opts.sandbox.resolvePath(user, sessionId, a.path) : undefined
      // 源即目标（引用会话 tmp 内自身路径）且批内未占用：原位引用，不重命名不复制（改名=复制自身）
      if (!(src && resolve(src) === resolve(tmp, name) && !usedNames.has(name))) {
        // 重名去重：同批两个 data.csv 会在同一路径静默覆盖（前一个内容丢失）；追加序号区分，
        // 也避免覆盖会话 tmp 下既有同名文件（上一轮任务产物/已上传附件）
        name = uniqueUploadName(tmp, name, usedNames)
        if (a.data) {
          await writeFile(`${tmp}/${name}`, a.data)
        } else if (src) {
          const buf = await Bun.file(src).arrayBuffer()
          await writeFile(`${tmp}/${name}`, new Uint8Array(buf))
        }
      }
      usedNames.add(name)
      const size = (await Bun.file(`${tmp}/${name}`).size) ?? 0
      // 存储逻辑路径（相对会话根，如 tmp/foo.png，SDK 契约）：模型/工具/前端统一按此解析
      refs.push({ path: `tmp/${name}`, mime: a.mime || "application/octet-stream", name, size })
    }
    return refs
  }
}

/** 剥离 assistant 消息 content 中的 `<think>…</think>` 推理块：兼容旧版数据（推理曾内嵌 content，
 *  新版推理为独立字段 reasoning，content 已是纯正文）；历史回放给 LLM 时防推理泄漏进上下文。 */
export function stripThinkTags(content: string): string {
  return content.replace(/<think>[\s\S]*?<\/think>/g, "").trim()
}

/** 有界并行池（同批工具并行执行的并发护栏，DESIGN「同批工具并行执行」）：items 最多 limit 个同时执行，
 *  超出按序排队（worker 循环取件）。fn 必须自行捕获错误——单个失败不中断池（错误由调用方闭包收集）。 */
export async function runToolPool<T>(items: T[], limit: number, fn: (item: T) => Promise<void>): Promise<void> {
  let cursor = 0
  const workers: Promise<void>[] = []
  for (let w = 0; w < Math.min(Math.max(1, limit), items.length); w++) {
    workers.push(
      (async () => {
        while (cursor < items.length) {
          const item = items[cursor++]
          await fn(item)
        }
      })(),
    )
  }
  await Promise.all(workers)
}
