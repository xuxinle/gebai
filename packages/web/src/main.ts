import { uuid } from "./uuid"
import { blockNativeContextMenu } from "./native-menu"
import type { ContentBlock, QueuedPrompt, SessionInfo, SubAgentInfo, TodoItem } from "@gebai/sdk"
import "./css/base.css"
// 微框架基础件样式（在 base 之后、面板样式之前：面板可覆盖控件外观）
import "./css/fw.css"
import "./css/chat.css"
import "./css/composer.css"
import "./css/persona-panel.css"
import "./css/overlays.css"
import "./css/wheel.css"
import "./css/groups.css"
import "./css/files-split.css"
// 嵌入（iframe）外观裁剪：data-embed-* 属性由 embed-bridge 按 URL 参数落位（样式本身不参与打包顺序约定，
// 放最后使它的 layout 覆盖优先于各主题的 --header-h/--sidebar-w 回写）
import "./css/embed.css"
import { restoreToken, bindAuth, showLogin, syncTokenCookie, tryExternalAuth } from "./auth"
import { bindApprovalSkip, applyApprovalSkip, syncApprovalSkipForRunning } from "./approval-skip"
import { autosize, bindComposer, bindInputBehavior, recordInput, syncSendButton, takeInterruptNext } from "./composer"
import { bindAgentMention, setMentionCandidates } from "./agent-mention"
import { bindSettings } from "./settings"
import { bindWheel } from "./wheel"
import { bindShortcutSheet } from "./shortcut-sheet"
import { bindTodoPop } from "./todo-pop"
import { bindPersonaPop } from "./persona-pop"
import { bindTasks } from "./tasks"
import { bindGroups, setGroupSessionOpener, syncGroupJoinCodes } from "./groups"
import { bindSubSessions } from "./subsessions"
import { bindFilesSplit } from "./files-split"
import { bindSidebarResize } from "./sidebar-resize"
import { loadLocalEnv } from "./env-local"
import { applyWebConfig, awaitCustomBoot, urlPromptAllowed } from "./boot-config"
import { runUrlPromptFromLocation } from "./url-prompt"
import { bindThemePop, initTheme } from "./theme"
import { initThemeFx } from "./theme-fx"
import { initCnyCat } from "./cny-cat"
import { initLowPower } from "./low-power"
import { installScrollProbe, isScrollProbeEnabled } from "./scroll-probe"
import { initTurnTimer } from "./turn-timer"
import { initTokenRate, noteTpsFrame } from "./token-rate"
import { initFileDisplay } from "./file-display"
import { installMainKeys } from "./keymap-main"
import { initFxPanels } from "./fx-panels"
import { initCompactMode } from "./compact-mode"
import { attachRunningIfNeeded, bindSessionActions, enterDraftView, enterSessionView, exportSessionJson, hideEmptyState, loadMessages, markSessionRunning, maybeAutoTitle, refreshSessions, setRuntimeInfo, showBudgetAlert, updateSessionCtx } from "./sessions"
import { appendMsg, appendServerUserMessage, bindMessagesSessions, clearInteractionCards, forgetUserMessageEcho, noteUserMessageEcho, releaseMsgAttachments, renderMsgAttachments, sealSegment } from "./messages"
import { destroyPane, reapIdlePanes } from "./msg-panes"
import { createSessionWithDraftModel, initModelPicker } from "./model-picker"
import { createSubmitQueue } from "./submit-queue"
import { sendPending } from "./attachments"
import { loadToolCardMeta } from "./tool-cards"
import { noteMerge } from "./subsessions"
import { lockToBottom, refreshJumpBottom, scrollIfSticky } from "./jump-bottom"
import { bindMsgNav } from "./msg-nav"
import { applyQueued, applyQueuedUpdate } from "./queue"
import { client, composer, exportBtn, getCurrentSession, input, isDraftView, lastSessionId, pendingFiles, runs, setConn, setCurrentSession, setMaxCtxTokens, setSubAgentNames, speakerPrefix } from "./state"
import { onApprovalRequest, onTodoUpdate, onChoiceRequest, onEnvRequest, onInteractionSettled, onDrawRender, onCaptureRequest, onToolCall, onToolResult, onMessageCompact, touchRunActivity } from "./events"
import { consumeTaskStream } from "./stream"
import { bindTooltips, showNoticeDialog, toast } from "./ui"
// 副作用导入（勿删）：attach.ts 向 sessions.ts 注册运行中会话附加钩子（setRunningAttach）——
// 模块无具名导出，不导入则钩子恒为 null，刷新后运行中会话不恢复（在途流不续接/待决卡片不重建、任务超时）
import "./attach"
// 回前台/定时自检：手机后台冻结时 WS 看着仍 OPEN、事件却攒在浏览器里（详见 attach.ts）
import { bindConnectionVerify, verifyConnection } from "./attach"
import { clearApprovals } from "./approvals"
import { BOOT_REST_TIMEOUT_MS, bindBootRetry, bootStatus, withTimeout } from "./boot-guard"
import { bindEmbedBridge, forwardEmbedEvent, postEmbedState, relayHostCall } from "./embed-bridge"

// 二开前端脚本（custom/web/，产物根 gebai.config.js 与 gebai.custom.js）：配置模块加载即应用——先于任何
// 模块级/初始化期读取 localStorage 的代码；初始化脚本的异步引导在 init 首行等待（awaitCustomBoot）
applyWebConfig()

/** 纯附图消息（无正文）的默认提示词（与服务端落盘正文同一字符串，刷新前后一致）。 */
const DEFAULT_ATTACH_PROMPT = "请查看我发送的附件并处理。"

/* ---------- 会话导出（轮盘按钮）：导出 JSON 往返文件 ---------- */
// 轮盘「导出」= 导出 JSON（可再导入的往返格式，与右键菜单「导出会话」同格式）；
// 人读版 Markdown 导出仍在会话行右键菜单（「导出 Markdown」）
exportBtn.onclick = async () => {
  const cur = getCurrentSession()
  if (!cur) return
  try {
    await exportSessionJson(cur.id)
  } catch (err) {
    setConn(`导出失败: ${(err as Error).message}`, false)
  }
}

/** 排队输入的排队条展示（服务端队列镜像）：快照与 event.queue.update 都走同一入口。 */

/**
 * 提交串行化（单飞 + 尾随合并）：草稿页首条消息要 await 建会话，而建会话结果回来前当前会话仍是空——
 * 这段空窗里到达的第二次提交会走同一条建会话分支，同一条提示词于是落进两个新会话。重复来源都是
 * 正常输入形态：按住回车的键盘自动重复、软键盘发送键、连点发送按钮。见 submit-queue.ts。
 *
 * **串行位只覆盖「受理」**：取舍当前会话要不要建、取内容、清输入、入队或发起任务，到此结束；
 * 任务流本身交给 `runTaskStream` 脱离 await 运行。这里若把整轮回答 await 进来，串行位会在回答结束前
 * 一直独占——期间到达的 Enter 只被记成一次尾随合并（运行中排队失效、输入框内容原样留着），
 * Ctrl+Enter 的中断标记也压在闭包里没人消费（中断插入完全无效）。
 */
const submitOnce = createSubmitQueue(async () => {
  const interrupt = takeInterruptNext() // Ctrl+Enter：中断插入（运行中取消当前循环后立即执行）
  const cur = getCurrentSession()
  const text = input.value.trim()
  if (!text && pendingFiles.length === 0) return
  let sessionId: string
  if (cur) {
    sessionId = cur.id
  } else {
    // 草稿态（空白页）：首条消息发送时才创建会话（新会话懒创建，避免落盘空会话堆积）；
    // 创建即带上草稿页选中的模型配置（无选择时按清单默认）
    let s
    try {
      s = await createSessionWithDraftModel()
    } catch (err) {
      setConn(`创建会话失败: ${(err as Error).message}`, false)
      return
    }
    setCurrentSession(s)
    sessionId = s.id
    // 消息视图先就位：本次这条命令的上屏目标是「当前会话的活动容器」，草稿页上还没有任何容器——
    // 不先建出来，下面 appendMsg 会挂到空目标而静默丢弃（消息已落盘但页面看不见，刷新才出现）
    enterSessionView(sessionId)
    void refreshSessions() // 列表即时出现新会话（不阻塞发送）
  }
  // 自动审批开关同步会话 env：草稿首条消息创建的会话不经过 loadMessages（applyApprovalSkip 的既有同步点），
  // 每次任务启动前幂等补齐——WS 同连接按序处理，env 写入先于任务请求落地（服务端进程重启丢内存 env 时同样恢复）
  void applyApprovalSkip(sessionId)
  input.value = ""
  autosize()
  syncSendButton()
  hideEmptyState()
  // 发送即锁定粘底：用户此前滚走阅读历史时，新消息自动恢复跟随滚动到底
  lockToBottom()
  // 用户消息 id 客户端生成并随请求携带（服务端采用同一 id 持久化），
  // 撤回（truncate 按 id 精确匹配）与反馈定位才能对「当前会话刚发的消息」生效
  const msgId = uuid()
  /** 本条用户消息的 DOM（发送被拒时撤回幻影消息用；仅文本消息有元素）。 */
  let userMsgEl: HTMLElement | null = null
  // 运行中：本条不进消息流，交服务端队列排队（排队条呈现）——当前任务结束后服务端自动按序执行；
  // Ctrl+Enter（interrupt）插队首并取消当前循环，其收尾后立即执行。附件仍在此刻上传（入队时
  // 就落会话 tmp/，执行时直用引用）。
  // 除本地 runs 外还要看服务端快照 running：本页未接管的并行任务（其他标签页/飞书桥接/定时任务）
  // 在跑时，直发会拿到 already_running → 刚上屏的幻影消息被撕掉、内容退回输入框（“消息闪一下就没了”）。
  if (runs.has(sessionId) || client.getSnapshot().running.includes(sessionId)) {
    const attachments = await sendPending(sessionId)
    // 纯附件消息补默认提示词，避免空 prompt 交给 LLM
    const prompt = text || (attachments.length ? DEFAULT_ATTACH_PROMPT : "")
    if (!prompt) return
    try {
      await client.enqueuePrompt(sessionId, prompt, { attachments, messageId: msgId, ...(interrupt ? { queueFront: true } : {}) })
      recordInput(sessionId, prompt)
    } catch (err) {
      // 入队失败（会话已删/队列已满/连接不可用）：内容放回输入框——静默丢弃等于撤掉用户写的话
      if (!input.value.trim()) {
        input.value = prompt
        autosize()
        syncSendButton()
      }
      toast(`排队失败：${(err as Error).message}（内容已放回输入框）`, "error")
    }
    return
  }
  // 用户消息立刻上屏（含本地上传前的附件原文件预览）：等上传结果回流再渲染会让附图消息“先发后消失”，
  // 纯附件消息则完全不可见（历史回填只在刷新/切回时发生）。上传完成后原地换成服务端会话内引用。
  // 上屏包 try/catch：输入区已清空，此处抛错（渲染/附件预览异常）会让调用方（void submitOnce）
  // 变成未处理拒绝——输入没了、消息没发出去、界面无任何痕迹。
  const localFiles = pendingFiles.map((f) => ({ name: f.name, mime: f.mime, size: f.size, blob: f.blob }))
  // 纯附件消息的正文与服务端落盘一致（同一默认提示词），否则刷新前后同一条消息两种正文；
  // 多人会话再拼上发言前缀（与服务端落盘文本同一口径——发送时就上屏带前缀的文本）
  const rawText = text || (localFiles.length ? DEFAULT_ATTACH_PROMPT : "")
  const shownText = rawText ? speakerPrefix() + rawText : ""
  if (shownText || localFiles.length) {
    try {
      userMsgEl = appendMsg({ id: msgId, role: "user", content: shownText, createdAt: Date.now() })
      if (localFiles.length) renderMsgAttachments(userMsgEl, sessionId, localFiles)
      // 进回显缓冲：上屏后、落盘前若发生一次历史重载（切会话/自检收尾/断线重同步），
      // 容器被重置而快照里还没有这条——靠缓冲补回，否则这条就从界面上消失
      noteUserMessageEcho(sessionId, { id: msgId, content: shownText, createdAt: Date.now() })
    } catch (err) {
      // 上屏失败不得静默丢输入：内容放回输入框（用户可重试），并如实告警
      userMsgEl = null
      if (!input.value.trim()) {
        input.value = text
        autosize()
        syncSendButton()
      }
      toast(`消息上屏失败：${(err as Error).message}（内容已放回输入框）`, "error")
      return
    }
  }
  if (text) recordInput(sessionId, text)
  // 用户消息上屏后再落底一次：发送即滚动到底立即可见（不依赖观察器 rAF 时序；此前滚走阅读历史时同样恢复跟随）
  lockToBottom()
  refreshJumpBottom()
  const attachments = await sendPending(sessionId)
  // 上传完成：本地预览换为服务端引用（同容器原地重渲染，不重建消息；历史渲染走同一入口）——
  // 上传全部失败时也重渲染（清掉不可送达的本地预览，不留一个“看起来已发出”的幻影）
  if (userMsgEl && localFiles.length) {
    renderMsgAttachments(userMsgEl, sessionId, attachments)
    scrollIfSticky() // 图片解码后高度变化：跟随中保持贴底
  }
  // 纯附件消息补默认提示词，避免空 prompt 交给 LLM
  const prompt = text || (attachments.length ? DEFAULT_ATTACH_PROMPT : "")
  if (!prompt) {
    // 无可发送内容（如纯附件消息的附件全部上传失败）：撤回幻影消息，不留在消息流里
    if (userMsgEl) {
      releaseMsgAttachments(userMsgEl)
      userMsgEl.remove()
    }
    return
  }
  // 发送即自动命名（不等首答完成）：长任务运行期间侧栏/标题栏即可见会话标题
  void maybeAutoTitle(sessionId)
  // env：浏览器本地环境变量（localStorage），随请求临时注入，仅本次任务生效
  // 直接发送：`queue: false` 保留「幻影消息撤回 + 内容回输入框」的既有语义（本页已自行判定空闲，
  // 服务端却说在跑 = 本页漏了运行态，runTaskStream 的 already_running 分支会补齐；静默代性入队会与该分支打架）
  // 受理段到此结束：任务流不在这里 await（见 runTaskStream 的说明），串行位随即释放
  runTaskStream({ sessionId, msgId, text, prompt, attachments, userMsgEl })
})

/** 已上传的附件引用（与 `client.sendPrompt` 的 attachments 入参同形）。 */
type UploadedAttachment = { name: string; mime: string; path: string }

/**
 * 发起任务流并渲染（**不占提交串行位**）。
 *
 * 为什么不在提交闭包里 await：`consumeTaskStream` 要到整轮回答结束（可能几分钟）才收尾，而串行位在
 * await 期间一直独占——那段时间里到达的 Enter 只会被记成一次尾随合并（运行中排队失效），Ctrl+Enter 的
 * 中断插入标记也压在闭包里没人消费（表现就是「回车与 Ctrl+Enter 都没反应」）。受理段（建会话、取内容、
 * 清输入、入队或发起）此时已全部落定，流的收尾与运行态登记由 `consumeTaskStream` 自己负责——它在被调用
 * 的同一拍里就写入 `runs`，所以紧随其后的提交读到的运行态是准的（运行中 → 入队 / 中断插入）。
 */
function runTaskStream(p: { sessionId: string; msgId: string; text: string; prompt: string; attachments: UploadedAttachment[]; userMsgEl: HTMLElement | null }): void {
  const { sessionId, msgId, text, prompt, attachments } = p
  const userMsgEl = p.userMsgEl
  const stream = consumeTaskStream(sessionId, (run) => client.sendPrompt(sessionId, prompt, { attachments, env: loadLocalEnv(), messageId: msgId, signal: run.abort.signal, queue: false }))
  void stream.catch((err: unknown) => {
    // 本页不知情的并行任务（其他标签页/飞书桥接/定时任务）在跑：本条输入服务端未受理——
    // 撤回幻影消息（已上屏但从未进存储/模型）、把内容放回输入框，并附加该会话的运行态（页面此前不知道它在跑）
    if ((err as Error & { code?: string }).code === "already_running") {
      if (userMsgEl) {
        releaseMsgAttachments(userMsgEl)
        userMsgEl.remove()
      }
      if (!input.value.trim()) {
        input.value = text
        autosize()
      }
      toast("该会话已有任务在运行，本条消息未发送（内容已放回输入框）。")
      attachRunningIfNeeded(sessionId)
      return
    }
    // 其余异常已由 consumeTaskStream 渲染成错误气泡；这里只兜住 reject 本身，不再变成未处理拒绝
    console.error("[gebai] 任务流异常：", err)
  })
}

composer.addEventListener("submit", (e) => {
  e.preventDefault()
  void submitOnce()
})


/* ---------- 初始化 ---------- */

/** 预算告警去抖指纹（`event.usage.budget`）：同一份告警一轮内重复推送时只提示一次。 */
let lastBudgetAlertFp = ""

/** 隐藏启动动画画面（init 完成/失败兜底调用）：淡出后移除。 */
let splashHidden = false
function hideSplash(): void {
  if (splashHidden) return
  splashHidden = true
  const splash = document.getElementById("gb-splash")
  if (!splash) return
  splash.classList.add("gb-splash-done")
  window.setTimeout(() => splash.remove(), 400)
}

/**
 * 宿主驱动的发送（iframe 嵌入的 `prompt` 命令）：与用户在输入框回车**同一条受理链路**——
 * 临时把文本放进输入框、走 `submitOnce`（串行化/建会话/排队/上屏/任务流全都不用重写），
 * 随后把用户原有草稿放回。做法看着笨，但能让宿主发送与手打发送永远保持一字不差。
 */
async function sendEmbedPrompt(text: string): Promise<{ ok: boolean; sessionId?: string; error?: string }> {
  const saved = input.value
  const savedFiles = pendingFiles.length
  if (savedFiles > 0) {
    // 附件属于用户正在编辑的草稿：宿主发文字时不带它们（也不清它们）
    return { ok: false, error: "输入框里有待发送的附件，请先处理（这属于用户草稿，宿主发送不会带上）" }
  }
  try {
    input.value = text
    autosize()
    syncSendButton()
    await submitOnce()
    const sid = getCurrentSession()?.id
    // 受理即成功：任务流本身脱离 await 运行（见 createSubmitQueue 的契约），宿主靠事件跟进度
    return { ok: true, ...(sid ? { sessionId: sid } : {}) }
  } catch (err) {
    return { ok: false, error: (err as Error).message || String(err) }
  } finally {
    if (saved.trim() && !input.value.trim()) {
      input.value = saved
      autosize()
      syncSendButton()
    }
  }
}

/** 宿主驱动的停止（iframe 嵌入的 `stop` 命令）：与点停止按钮同一条调用。 */
async function stopEmbedTask(): Promise<void> {
  const cur = getCurrentSession()
  if (!cur) return
  await client.cancelTask(cur.id).catch((err: unknown) => {
    toast(`停止未送达：${(err as Error).message || "连接不可用"}`)
  })
}

/**
 * 发送外部链接携带的提示词（URL 参数 gb_prompt 自动运行的发送端）：与输入框发送同一条链路
 * （用户消息上屏 → 自动命名 → sendPrompt 任务流），只是文本不来自输入框；任务已在跑时排队。
 */
async function sendUrlPrompt(sessionId: string, text: string): Promise<void> {
  const msgId = uuid()
  try {
    appendMsg({ id: msgId, role: "user", content: text, createdAt: Date.now() })
    recordInput(sessionId, text)
    void maybeAutoTitle(sessionId)
    lockToBottom()
    await consumeTaskStream(sessionId, (run) => client.sendPrompt(sessionId, text, { env: loadLocalEnv(), messageId: msgId, signal: run.abort.signal }))
  } catch (err) {
    toast(`提示词发送失败：${(err as Error).message}`)
  }
}

async function init() {
  // 二开初始化脚本（gebai.custom.js）：等其本地存储初始化 / 注册登录完成再继续（超时兜底，见 boot-config）
  await awaitCustomBoot()
  bootStatus("正在连接…")
  // 离线态重试入口：启动期就已被这个钩子接住，不必等「init 抛错→整页定格」后才想到刷新
  bindBootRetry(() => {
    client.hurryReconnect()
    void verifyConnection()
  })
  blockNativeContextMenu() // 全局禁掉浏览器原生右键菜单（自绘菜单不受影响，见 native-menu.ts）
  // 嵌入（iframe）桥：解析 URL 参数、落外观（隐藏标题栏/侧栏）、挂宿主命令监听。
  // 放在主题与各模块绑定**之前**：外观属性先就位，避免首帧又显示一次标题栏；未嵌入时零行为
  bindEmbedBridge({
    send: sendEmbedPrompt,
    stop: stopEmbedTask,
    decideApproval: (sessionId, toolCallId, approve) => client.decideApproval(sessionId, toolCallId, approve),
    decideChoice: (sessionId, choiceId, selection) => client.decideChoice(sessionId, choiceId, selection),
    decideEnv: (sessionId, envId, value) => client.decideEnv(sessionId, envId, value),
    registerHostAgent: (spec) => {
      const cur = getCurrentSession()
      if (!cur) throw new Error("当前没有会话：先发一条消息或选一个会话，再注册宿主子代理")
      return client.registerHostAgent(cur.id, spec as never)
    },
    unregisterHostAgent: async (name) => {
      const cur = getCurrentSession()
      if (!cur) return
      await client.unregisterHostAgent(cur.id, name)
    },
  })
  initLowPower() // 先于主题：data-low-power 就位后再应用主题（避免切换动画）
  initFxPanels() // 特效面板形态（毛玻璃/实底）：根元素标记先于主题与特效挂载
  initCompactMode() // 简略模式：根元素标记 + 跨标签同步（消息渲染读内存态存储，无缓存）
  // 简略模式变更：消息是结构性的（工具卡/推理块根本不渲染），已渲染内容无法就地变形——
  // 重载当前会话，并释放其余闲置容器（reapIdlePanes(0) 只保留活动 pane 与运行中的，
  // 否则切回去还是旧形态），与「文件展示方式」同一口径
  document.addEventListener("gebai:compact-mode-change", () => {
    reapIdlePanes(0)
    const cur = getCurrentSession()
    if (cur) void loadMessages(cur.id)
  })
  initTurnTimer()
  initTokenRate() // 输出速率（tok/s）显示：标题栏常驻，生成中估算、usage 真值到达后实测（外观 tab 可关）
  initFileDisplay() // 文件展示方式（直显/弹窗）跨标签同步；变更时重载当前会话消息
  document.addEventListener("gebai:file-display-change", () => {
    // 渲染是结构性的（文件链接 chip ↔ 内联内容），切换后重载当前会话即时生效
    const cur = getCurrentSession()
    if (cur) void loadMessages(cur.id)
  })
  initTheme()
  initThemeFx() // 各主题画布环境特效（随主题切换/低功耗启停）
  if (isScrollProbeEnabled()) installScrollProbe() // 滚动诊断探针（按需开启，见 scroll-probe.ts）
  initCnyCat() // 招财猫（cny 主题专属，随主题切换挂载/卸载）
  bindTooltips() // 自定义 tooltip（[data-tip] 全局委托）先于面板绑定
  bindThemePop()
  bindApprovalSkip()
  bindWheel()
bindShortcutSheet() // 轮盘「快捷键」按钮 → 由键位表生成的快捷键一览
  bindTodoPop() // 轮盘「待办」按钮 → 可拖动待办弹窗（用户级待办 + 闲时任务）
  bindPersonaPop() // 轮盘「拟人」按钮 → 拟人运行态浮层（未启用时按钮自行隐起）
  bindTasks() // 轮盘「任务」按钮 → 任务管理抽屉（定时 / 普通 / 闲时任务与统一队列）
  bindGroups() // 轮盘「多人会话」按钮 → 群面板（我的群 / 创建 / 加入）
  // 群面板里的「进入会话」与会话列表点击同一条路径：载入消息 + 重绑随会话变化的 UI
  setGroupSessionOpener(async (s) => {
    setCurrentSession(s)
    await enterSessionView(s.id)
    await loadMessages(s.id)
    void syncGroupJoinCodes()
  })
  bindSubSessions() // 标题栏「子会话」按钮 → 子会话观察面板（消息流里只留一行入口）
  bindFilesSplit() // 文件工作台入口：主按钮 = 分屏并列，副按钮 = 全屏打开文件工作台（见 files-split.ts）
  bindSidebarResize() // 会话列表宽度可拖（右缘拖条 / 双击复位 / 键盘微调，见 sidebar-resize.ts）
  restoreToken()
  // 工具卡片元数据（titleParams/args 模式，须先于历史消息渲染就绪）与外部身份兑换（同源集成，本地无令牌
  // 且服务端启用时用 URL 参数/宿主 localStorage 的登录态兑换令牌）互不依赖：并行发起，缩短首屏初始化串行链。
  // 两者都走 REST——超时上限必备：默认 fetch 无超时，弱网下会永久挂住整个 init
  await Promise.all([
    withTimeout(loadToolCardMeta(), BOOT_REST_TIMEOUT_MS, "工具元数据").catch(() => {}),
    withTimeout(tryExternalAuth(), BOOT_REST_TIMEOUT_MS, "外部身份兑换").catch(() => false),
  ])
  // 登录态补写 cookie（原生资源请求凭证通道）：免登/外部兑换与 restoreToken 各自已同步一次，
  // 此处兜底「令牌由其他路径进入 client 而未经以上任一处」的情形；无令牌时 syncTokenCookie 直接
  // 返回——未登录页面**不得**清掉同 host 其他实例的 cookie（cookie 按 host 共享、不隔离端口）。
  syncTokenCookie(client.getToken() ?? "")
  bindSettings()
  bindAuth()
  bindComposer()
  bindInputBehavior()
  bindAgentMention() // 输入框 `@` 引用子Agent 候选弹窗（鼠标/键盘选择，见 agent-mention.ts）
  bindSessionActions()
  installMainKeys() // 键盘快捷键总表：接管 document keydown（键位族与守卫见 keymap.ts、docs/keyboard-shortcuts.md）
  bindMessagesSessions(loadMessages)
  bindMsgNav()
  // "跳到最新"按钮的滚动监听已由 jump-bottom.ts 内部绑定，无需重复
  // 先注册事件监听再建连：避免建连期间服务端推送的实时事件（审批/选择/待办等）丢失
  client.onEvent((ev) => {
    // 宿主转发（iframe 嵌入）：放进事件分发最前面——桥与界面渲染互相独立，不应受某个分支
    // 提前 return 影响（如“非当前会话直接返回”）。未嵌入时 forwardEmbedEvent 自己就是 no-op。
    // 必须同时传 sessionId：宿主的作答命令需要它（见 forwardEmbedEvent 注释）。
    forwardEmbedEvent(ev.type, ev.sessionId, ev.payload)
    if (ev.type === "event.approval.request") {
      onApprovalRequest({ sessionId: ev.sessionId, toolCallId: String(ev.payload.toolCallId ?? ""), tool: String(ev.payload.tool ?? "") })
    } else if (ev.type === "event.todo.update") {
      // 子会话的待办为运行内隔离清单（DESIGN「子会话运行」待办隔离）：不进父会话待办面板——
      // 卡片已在子会话折叠容器内由工具结果渲染，此处仅刷新父会话清单
      if (ev.payload.subSession !== true) onTodoUpdate({ sessionId: ev.sessionId, todos: (ev.payload.todos as TodoItem[]) ?? [] })
    } else if (ev.type === "event.choice.request") {
      onChoiceRequest({ sessionId: ev.sessionId, prompt: String(ev.payload.prompt ?? ""), options: (Array.isArray(ev.payload.options) ? ev.payload.options : []) as Array<string | Record<string, unknown>>, choiceId: String(ev.payload.choiceId ?? ""), multi: ev.payload.multi === true, plan: ev.payload.plan as { title?: unknown; content?: unknown; path?: unknown } | undefined })
    } else if (ev.type === "event.env.request") {
      onEnvRequest({ sessionId: ev.sessionId, envId: String(ev.payload.envId ?? ""), name: String(ev.payload.name ?? ""), description: String(ev.payload.description ?? ""), secret: ev.payload.secret === true })
    } else if (ev.type === "event.interaction.settled") {
      // 交互已在别处了结（另一页面/飞书/接口层作答，或超时、任务取消）：本页那张卡就地撤掉
      onInteractionSettled({ sessionId: ev.sessionId, kind: String(ev.payload.kind ?? ""), id: String(ev.payload.id ?? "") })
    } else if (ev.type === "event.draw.render") {
      onDrawRender({ sessionId: ev.sessionId, renderId: String(ev.payload.renderId ?? ""), code: String(ev.payload.code ?? ""), format: String(ev.payload.format ?? "") })
    } else if (ev.type === "event.capture.request") {
      onCaptureRequest({ sessionId: ev.sessionId, captureId: String(ev.payload.captureId ?? ""), fullPage: ev.payload.fullPage === true, delay: Number(ev.payload.delay ?? 0) })
    } else if (ev.type === "event.host.call") {
      // 宿主子代理工具调用（iframe 嵌入）：转给嵌入方页面执行，结果经 host.result 回引擎。
      // 未嵌入（无宿主窗口）时不转——服务端那边等满超时后向模型如实报“宿主未响应”。
      relayHostCall({
        callId: String(ev.payload.callId ?? ""),
        agent: String(ev.payload.agent ?? ""),
        tool: String(ev.payload.tool ?? ""),
        args: (ev.payload.arguments as Record<string, unknown> | undefined) ?? {},
      })
    } else if (ev.type === "event.tool.call") {
      onToolCall({ sessionId: ev.sessionId, toolCallId: String(ev.payload.toolCallId ?? ""), name: String(ev.payload.name ?? ""), arguments: ev.payload.arguments as Record<string, unknown> | undefined, subSessionId: ev.payload.subSessionId as string | undefined })
    } else if (ev.type === "event.tool.alive" || ev.type === "event.interaction.alive") {
      // 执行/交互等待心跳：长工具与等待用户作答期间都没有其他数据，据此刷新活跃，防空闲看门狗误取消
      touchRunActivity(ev.sessionId)
    } else if (ev.type === "event.tool.result") {
      onToolResult({ sessionId: ev.sessionId, toolCallId: String(ev.payload.toolCallId ?? ""), name: String(ev.payload.name ?? "tool"), output: String(ev.payload.output ?? ""), blocks: ev.payload.blocks as ContentBlock[] | undefined, subSessionId: ev.payload.subSessionId as string | undefined })
    } else if (ev.type === "event.message.compact") {
      onMessageCompact({
        sessionId: ev.sessionId,
        count: Number(ev.payload.count ?? 0),
        summary: String(ev.payload.summary ?? ""),
        degraded: ev.payload.degraded === undefined ? undefined : String(ev.payload.degraded),
        userMessages: ev.payload.userMessages === undefined ? undefined : Number(ev.payload.userMessages),
      })
    } else if (ev.type === "event.session.ctx") {
      // 运行中上下文大小实时更新（会话列表 k 显示）；缓存命中（接口返回时）随同更新（圆环悬浮展示）
      updateSessionCtx(ev.sessionId, Number(ev.payload.ctxTokens ?? 0), ev.payload.ctxCachedTokens === undefined ? undefined : Number(ev.payload.ctxCachedTokens))
    } else if (ev.type === "event.usage.budget") {
      // 用量超阈告警（DESIGN「用量计量与会话统计·预算」：`warn` 推 `event.usage.budget` 让前端提示）。
      // **不限当前会话**：预算是会话/用户/全局三级口径，切到别的会话也不能把「额度已超」藏起来
      // （否则告警只在正在看的那条线程里出现，用户换了会话就再也不知道自己已经烧完了）。
      // 去抖：同一份告警在一轮里会重复推（每轮调用评一次），按内容指纹只提示一次。
      const fp = JSON.stringify([ev.payload.warnings ?? [], ev.payload.blocked ?? []])
      if (fp !== lastBudgetAlertFp) {
        lastBudgetAlertFp = fp
        showBudgetAlert(ev.payload as Record<string, unknown>)
      }
    } else if (ev.type === "event.session.tps") {
      // 输出速率帧（生成中周期推送 + 调用结束收尾帧）：服务端为唯一口径，前端只展示
      const tps = Number(ev.payload.tps ?? 0)
      if (tps > 0) {
        noteTpsFrame(ev.sessionId, {
          tps,
          outTokens: Number(ev.payload.outTokens ?? 0),
          genMs: Number(ev.payload.genMs ?? 0),
          est: ev.payload.est !== false,
          active: ev.payload.active === true,
        })
      }
    } else if (ev.type === "event.subsession.merged") {
      // 子会话报告合入（DESIGN「子会话运行」）：消息落盘为 **user + engineNote: "subsession"**
      // （与其余引擎注入同口径——assistant 形态会被思考类模型 400 拒绝），此处实时渲染为
      // 「子会话合入」通知条（内容按 markdown 渲染，并附「查看子会话过程」直达观察面板）；
      // 合入内容同时记进面板的阶段合入记录（一个 run 可多次交出阶段性成果）
      noteMerge(ev.sessionId, String(ev.payload.runId ?? ""), String(ev.payload.text ?? ""))
      if (getCurrentSession()?.id !== ev.sessionId) return
      sealSegment(ev.sessionId) // 合并消息独立成段（不并入在途流式文本）
      appendMsg({
        id: String(ev.payload.messageId ?? uuid()),
        role: "user",
        engineNote: "subsession",
        content: String(ev.payload.text ?? ""),
        subSessionMerged: {
          runId: String(ev.payload.runId ?? ""),
          name: String(ev.payload.name ?? ""),
          ...(ev.payload.model ? { model: String(ev.payload.model) } : {}),
        },
        createdAt: Date.now(),
      })
      scrollIfSticky()
      refreshJumpBottom()
    } else if (ev.type === "event.notice") {
      // 主动通知弹窗（引擎侧 `notice` 工具 / 任务通知 / 演进简报走这条）：
      // 与 toast 的分工——toast 是**本页操作回馈**（短暂、可忽略），而 notice 是
      // **引擎主动告知的事**（可能很关键，比如「演进卡住 48h」），所以：
      //   · `level=error/warn` 用常驻浮层（需手动关），避免关键的告警自动消失就没人看到；
      //   · `level=info` 用自动消退提示；
      //   · 带 `body` 的（如简报）用**可展开弹窗**，而不是一行被截断的 toast。
      const rawLevel = String(ev.payload.level ?? "info")
      const level: "info" | "warn" | "error" = rawLevel === "warn" || rawLevel === "error" ? rawLevel : "info"
      const title = String(ev.payload.title ?? "")
      const body = ev.payload.body == null ? "" : String(ev.payload.body)
      if (body) showNoticeDialog({ title, body, level })
      // 无正文的短通知：落到 toast（`error` 常驻、其余自动消退）
      else toast(title, level === "error" ? "error" : "ok")
    } else if (ev.type === "event.verify.nudge") {
      // 收尾验证提醒实时可见（DESIGN「收尾验证提醒」）：消息落盘为 **user 角色 + engineNote 标记**
      // （与用户输入同角色，思考类模型不接受以 assistant 结尾的请求；标记供展示形态区分），
      // 此处按同款形态实时渲染（引擎提示通知条）；非当前会话由历史回放兜底。
      // 待办续做已改为模拟 todo 查询工具调用对，走 event.tool.call/result（前端自动建待办卡片），
      // 不再有独立通知条事件
      if (getCurrentSession()?.id !== ev.sessionId) return
      sealSegment(ev.sessionId)
      appendMsg({
        id: String(ev.payload.messageId ?? uuid()),
        role: "user",
        content: String(ev.payload.text ?? ""),
        engineNote: "verify",
        createdAt: Date.now(),
      })
      scrollIfSticky()
      refreshJumpBottom()
    } else if (ev.type === "event.task.start") {
      // 服务端开始运行（重启续跑/飞书桥接/定时任务/其他标签页发起）：本页未接管该会话时附加恢复运行态
      // （信号灯/停止按钮/单轮计时/在途流）——否则页面在空闲期间错过任务开始会一直显示为空闲
      markSessionRunning(ev.sessionId, true) // 会话列表角标：后台会话开始跑同样看得见
      if (getCurrentSession()?.id === ev.sessionId) attachRunningIfNeeded(ev.sessionId)
      postEmbedState()
    } else if (ev.type === "event.task.done" || ev.type === "event.task.error") {
      // 任务结束（完成/取消/失败）：列表角标即时收敛，不必等下一次快照
      markSessionRunning(ev.sessionId, false)
      // 该会话残留的交互卡（审批/选择/填值）随之失效——任务已结束，它们再也不可能被服务端消费。
      // 只清本会话：其他会话的待决交互与本任务无关
      clearApprovals(ev.sessionId)
      clearInteractionCards(ev.sessionId)
      // 运行态广播给宿主（iframe 嵌入）：宿主用自己的按钮显示/隐藏“停止”
      postEmbedState()
    } else if (ev.type === "event.session.truncated") {
      // 消息撤回（truncate）广播：另一页面/设备撤回了消息，本页不会自发重拉，旧段落会一直显示到刷新。
      // 本页自己撤回的那一条也已收到此事件（它自己已经重载过）——重载幂等（按存储重建），重复一次无副作用。
      forgetUserMessageEcho(ev.sessionId, String(ev.payload.before ?? ""))
      if (getCurrentSession()?.id === ev.sessionId) void loadMessages(ev.sessionId).catch(() => {})
      else destroyPane(ev.sessionId) // 后台会话的容器已与存储不一致，且切回走快速路径（不重拉）——丢弃它
    } else if (ev.type === "event.queue.update") {
      // 排队输入变化（入队/出队/编辑/撤回/置顶）：服务端权威，本页只重渲染排队条
      applyQueuedUpdate(ev.sessionId, (ev.payload.items as QueuedPrompt[]) ?? [])
    } else if (ev.type === "event.user.message") {
      // 用户消息回显（服务端落盘后广播）：本页乐观上屏的那条同 messageId 会被判重跳过，
      // 其余来源（其他标签页/飞书桥接/定时任务/`session` 工具注入/重启续跑/排队项在他处派发）
      // 由此首次可见——此前它们只能靠刷新重读历史才出现（“回答出现了，我的提问却不在”）。
      recordInput(ev.sessionId, String(ev.payload.text ?? ""))
      const rendered = appendServerUserMessage(ev.sessionId, {
        id: String(ev.payload.messageId ?? ""),
        content: String(ev.payload.text ?? ""),
        attachments: (ev.payload.attachments as Array<{ path: string; mime: string; name: string; size: number }>) ?? undefined,
        createdAt: Number(ev.payload.createdAt ?? Date.now()),
      })
      // 未上屏（会话已切走且无容器，或已有同 id 节点）同样要进回显缓冲：切回时的重载靠它补回
      if (rendered && getCurrentSession()?.id === ev.sessionId) {
        scrollIfSticky()
        refreshJumpBottom()
      }
    } else if (ev.type === "event.queue.dequeued") {
      // 排队项开始执行：用户消息上屏（与直接发送同形态，含附件引用）——执行时点而非入队时点，
      // 与任务流的先后一致；未连页面由历史回放兜底
      recordInput(ev.sessionId, String(ev.payload.text ?? ""))
      // 落点三态与 event.user.message 同口径：该会话有容器就渲进它自己的（后台会话同样可见），
      // 已切走且无容器则不渲染（切回由 loadMessages 从历史重建）——但无论哪一种都进回显缓冲，
      // 切回时那次重载靠它补回（重载会清空容器）
      const rendered = appendServerUserMessage(ev.sessionId, {
        id: String(ev.payload.messageId ?? uuid()),
        content: String(ev.payload.text ?? ""),
        attachments: (ev.payload.attachments as Array<{ path: string; mime: string; name: string; size: number }>) ?? undefined,
        createdAt: Number(ev.payload.createdAt ?? Date.now()),
      })
      if (rendered && getCurrentSession()?.id === ev.sessionId) {
        lockToBottom()
        refreshJumpBottom()
      }
    }
  })
  // 连接状态展示 + 自动重连（SDK 内置指数退避；WS 为唯一通道，断开时进行中的流
  // 由 sendPrompt 挂起等待重连恢复（事件日志重放），长断线由空闲超时兜底取消）
  let reconnects = 0
  client.onStatusChange((status) => {
    if (status === "connected") {
      setConn("已连接")
      reconnects = 0
      bootStatus("")
      // 启动期离线（首连失败）后终于连上：此刻才揭启动画面，并补齐启动时没能拉到的列表
      if (!splashHidden) {
        hideSplash()
        void refreshSessions().catch(() => {})
        const c = getCurrentSession()
        if (c && !runs.has(c.id)) void loadMessages(c.id).catch(() => {})
      }
    } else {
      reconnects += 1
      // 带次数：弱网下用户能看出「系统在努力」而不是「死住了」
      setConn(reconnects > 1 ? `已断开，正在重连（第 ${reconnects} 次）…` : "已断开，正在重连…", false)
      // 启动画面挂着时同步告知（否则用户只看到一个转圈的 Logo，看不出到底在干什么）
      if (!splashHidden) bootStatus(`连接中断，正在重连（第 ${reconnects} 次）…`, true)
    }
  })
  // 状态快照（建连/登录/重连后到达）：重连后模型收敛——静默刷新会话列表；
  // 当前会话缺失时恢复服务端当前会话（含 localStorage 记忆，供 init 对齐）
  client.onSnapshot((snap) => {
    // 草稿态（用户主动进入空白页）不被服务端记忆的当前会话覆盖
    if (!getCurrentSession() && !isDraftView() && snap.currentSessionId) {
      const s = snap.sessions.find((x) => x.id === snap.currentSessionId)
      if (s) {
        setCurrentSession(s)
        void loadMessages(s.id).catch(() => {})
      }
    }
    // 快照即「运行中会话」的服务端权威清单：刷新/重连时若当前会话正在运行而本页未接管，附加恢复——
    // 覆盖「刷新晚于任务开始」的时序（此时 task.start 已投递过，不随快照重放）
    const running = getCurrentSession()
    if (running && snap.running.includes(running.id)) attachRunningIfNeeded(running.id)
    // 自动审批：快照里**全部**在跑会话都要补齐跳过关卡（不只有当前会话）——服务重启丢的是整个进程的
    // 会话内存态 env，而定时任务/飞书桥接/其他标签页发起的会话没有「被打开」的时机去同步；
    // 当前会话可能不在快照里（本页刚建），一并传入（幂等）
    void syncApprovalSkipForRunning(snap.running, running?.id)
    // 模型上下文窗口：标题栏占比显示用（snapshot 与 session.list 均携带）
    setMaxCtxTokens(snap.maxContextTokens ?? 0)
    // 运行态明细基线（会话列表角标 + 待决交互可见性）：以服务端为准收敛本页的本地标记
    setRuntimeInfo(snap.runtime ?? {})
    // 排队输入（服务端权威）：刷新/重连后排队条从快照直接恢复，不必等 event.queue.update
    applyQueued(snap.queues)
    if (getCurrentSession() || isDraftView()) void refreshSessions(snap.sessions)
  })
  // connect 与 listSubAgents 并行（SDK 内共享同一连接尝试，listSubAgents 复用该连接）
  const connPromise = client.connect()
  const agentsPromise = client.listSubAgents().catch(() => [] as SubAgentInfo[])
  // 回前台 / pageshow / online / 定时自检：手机后台冻结时 WS 看着仍 OPEN、事件却攒在浏览器里，
  // 界面会停在旧内容且不报断连（详见 attach.ts 的 verifyConnection）。
  // **必须早于 await connect**：绑定成 connect 之后的语句，首次建连失败就再也走不到——
  // 自检与运行态收敛就此永久缺席，网络恢复后页面只能靠手动刷新
  bindConnectionVerify()
  // 首连失败不再终止初始化：转入离线态继续渲染骨架，由自检/退避重连把后续请求接回。
  // 初始化只做一次，无单独重试入口，一次建连失败就把整页丢掉（弱网下刷新必踩）
  await connPromise.catch((err) => {
    bootStatus(`暂时连不上服务端（${(err as Error).message}），正在自动重试…`)
  })
  if (client.isConnected()) setConn("已连接")
  else setConn("连接中…", false)
  // 缓存子Agent 名：工具全名（{agent}_{tool}）解析显示用；同一份清单兼任输入框 `@` 引用的候选来源
  const agentList = await agentsPromise
  setSubAgentNames(agentList.map((a) => a.name))
  setMentionCandidates(agentList)
  // 模型配置清单（标题栏下拉）：与会话列表并行拉取，不阻塞首屏渲染
  void initModelPicker()
  let sessions: SessionInfo[] = []
  try {
    sessions = await withTimeout(client.listSessions(), BOOT_REST_TIMEOUT_MS, "读取会话列表")
    // 恢复上次浏览的会话；没有本地保存或已删除则进入空白草稿页（首条消息发送时才创建，不产生空会话）
    const saved = lastSessionId()
    const target = saved ? sessions.find((s) => s.id === saved) : undefined
    if (target) setCurrentSession(target)
    else enterDraftView()
  } catch (err) {
    // 服务模式未登录 / 无权限：进入登录态。（连接类失败不当作未登录——弱网下把用户
    // 灰到登录页是因为登录本身就是一次受影响的往返，登录也会失败；只记在状态栏，
    // 由自检在连接恢复后重新拉列表）
    const msg = (err as Error).message || ""
    if (/unauthorized|HTTP 401|login required/i.test(msg)) {
      showLogin(msg)
      return
    }
    setConn(`会话列表读取失败（${msg}），连接恢复后自动重试`, false)
  }
  // 会话列表与当前会话消息并行加载（互不依赖；列表复用上面已拉取的结果，避免重复请求）
  const cur = getCurrentSession()
  await Promise.all([
    refreshSessions(sessions).catch(() => {}),
    cur ? withTimeout(loadMessages(cur.id), BOOT_REST_TIMEOUT_MS * 2, "加载会话").catch(() => {}) : Promise.resolve(),
  ])
  // 外部链接携带提示词（?gb_prompt=…）：首屏就绪后自动建会话并运行，随即把地址栏重定向为会话地址
  // ——刷新只打开该会话，不再重复创建会话、重复执行任务（关闭入口见配置文件 allowUrlPrompt）
  try {
    await runUrlPromptFromLocation(
      {
        findSession: (id) => sessions.find((s) => s.id === id),
        isRunning: (id) => runs.has(id),
        createSession: () => createSessionWithDraftModel(),
        openSession: async (s) => {
          const info = sessions.find((x) => x.id === s.id) ?? (s as SessionInfo)
          setCurrentSession(info)
          void refreshSessions()
          await loadMessages(info.id)
        },
        send: (s, text) => void sendUrlPrompt(s.id, text),
        redirect: (url) => history.replaceState(null, "", url),
        fallback: (text, reason) => {
          if (!input.value.trim()) {
            input.value = text
            autosize()
          }
          toast(reason)
        },
      },
      { allowed: urlPromptAllowed },
    )
  } catch {
    /* 自动运行异常不影响正常启动（提示词已在 fallback 中交给用户） */
  }
}

init()
  .catch((err) => {
    // 启动失败不是“没连上”：给出原因与可操作的重试，而不是一个永远隐藏启动画面的回调
    setConn(`初始化失败: ${(err as Error).message}`, false)
    bootStatus(`初始化失败：${(err as Error).message}`, true)
  })
  .finally(() => {
    // 离线态（首连没成）不揭启动画面：露出一个空白聊天页反而让人以为“已经好了”
    // （实际所有请求都会失败）。改为在启动画面里如实告知 + 给重试，连上后由状态回调揭幕。
    if (client.isConnected() || !client.canReconnect()) hideSplash()
  })
