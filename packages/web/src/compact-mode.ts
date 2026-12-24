/**
 * 简略模式：消息流只留**正式助手消息与用户交互内容**，折叠中间执行过程——
 * 工具调用/结果卡、推理（思考）块、子会话入口行、子Agent 装载提示。
 *
 * 保留（都不属于「中间过程」）：
 * - 用户输入消息（`role=user`）与引擎提示通知条（待办提醒/验证提醒/任务结果/子会话合入/任务中断/
 *   上下文注记——是给用户看的事件，不是执行细节）；
 * - 助手正文（`role=assistant`；推理块不渲染，正文照常）；
 * - 问答记录卡与计划卡（`ask` 工具的落卡：用户自己做的决策，属交互内容）；
 * - 上下文压缩通知、模型异常记录。
 * 执行过程仍可查：子会话观察面板（标题栏「子会话」按钮）、待办面板、以及切回完整模式。
 *
 * 为何是**渲染期跳过**而不是 CSS 隐藏：消息列是窗口化的（`virtualize.ts`）——被 `display:none`
 * 的元素实测高度为 0，块高/估高/spacer 与实际布局脱节，滚动条长度与滚动锚点全错。渲染期跳过
 * 则块表本身只含会显示的消息，窗口化算术不受影响；代价是切换模式要重建会话视图（与
 * 「文件展示方式」同构：变更后重载当前会话 + 回收闲置容器）。
 *
 * 设置来源（后者覆盖前者）：默认关闭 → **嵌入态默认**（iframe 嵌入时默认简略，见 `setCompactFallback`）
 * → 服务端全局默认（`GEBAI_UI_COMPACT` 注入 `window.__GEBAI_UI_COMPACT__`）→ 浏览器本地显式选择
 * （localStorage `gebai.ui.compact`；`on`/`off` 两种都落盘——用户显式关闭要能压过上面两层默认值）。
 * 生效标记：根元素 `data-compact-mode="on"`。
 *
 * 为何嵌入默认要单独一层而不是并入 `GEBAI_UI_COMPACT`：部署方常同一份构建既供整页使用又供嵌入——
 * 嵌入式默认简略只是“这个场景下噪声少”，不是全局产品决策；而且它在运行时可变（`gb_compact` 参数 /
 * `chrome` 命令），全局变量做不到。
 */

export type CompactSetting = "on" | "off"

const KEY = "gebai.ui.compact"
/** 服务端注入的全局默认（`GEBAI_UI_COMPACT` → 入口 HTML 的 window 变量）。 */
const GLOBAL_KEY = "__GEBAI_UI_COMPACT__"

/** 用户显式存储值（未设置返回 null；其它值一律忽略）。 */
function storedSetting(): CompactSetting | null {
  try {
    const v = localStorage.getItem(KEY)
    if (v === "on" || v === "off") return v
  } catch {
    /* 隐私模式等场景忽略 */
  }
  return null
}

/** 服务端全局默认（未注入 / 非 true 一律视为关闭）。 */
export function globalCompactDefault(): boolean {
  try {
    return (window as unknown as Record<string, unknown>)[GLOBAL_KEY] === true
  } catch {
    return false
  }
}

/** 嵌入态兜底默认（iframe 嵌入时默认简略）：设置后作为**最底层**默认值——用户显式选择与服务端
 *  全局默认都比它高，所以部署方仍能用 `GEBAI_UI_COMPACT` 或用户在面板里的选择改写它。 */
let embedFallback: CompactSetting | null = null

/** 设置/清除嵌入态默认（`embed-bridge` 按 URL 参数调一次；清除传 null）。
 *  只改默认值，不直接应用——应用由 `initCompactMode`/`applyCompactMode` 统一做。 */
export function setCompactFallback(v: CompactSetting | null): void {
  embedFallback = v
}

/** 当前设置：用户显式选择 > 服务端全局默认 > 嵌入态默认 > 关闭。 */
export function getCompactModeSetting(): CompactSetting {
  return storedSetting() ?? (globalCompactDefault() ? "on" : (embedFallback ?? "off"))
}

/** 当前是否处于简略模式（渲染路径的热判据，读内存态存储，无缓存）。 */
export function isCompactMode(): boolean {
  return getCompactModeSetting() === "on"
}

/** 应用当前设置：根元素 data-compact-mode 标记；值变化时派发事件（设置面板等刷新显示）。 */
export function applyCompactMode(): void {
  const on = isCompactMode()
  const el = document.documentElement
  const prev = el.dataset.compactMode
  const next = on ? "on" : undefined
  if (next) el.dataset.compactMode = next
  else delete el.dataset.compactMode
  if (prev !== next) document.dispatchEvent(new CustomEvent("gebai:compact-mode-change", { detail: { compact: on } }))
}

/** 手动设置（设置面板「外观」/ 轮盘快捷按钮）：显式落盘（on/off 都存，能压过服务端默认）+ 立即生效。 */
export function setCompactModeSetting(v: CompactSetting): void {
  try {
    localStorage.setItem(KEY, v)
  } catch {
    /* 存储不可用（隐私模式/配额满）时静默忽略，与主题/低性能模式等模块一致 */
  }
  applyCompactMode()
}

/** 模式变更监听器（由 `compact-status` 注册，避免两个模块互相 import 形成环）。 */
const changeHooks: Array<() => void> = []

/** 登记一个「模式变了」回调（目前只有简化模式的「正在做什么」浮层用它）。 */
export function onCompactModeChange(fn: () => void): void {
  changeHooks.push(fn)
}

/** 初始化：应用当前设置 + 把轮盘开关接线 + 跟随跨标签页修改。 */
export function initCompactMode(): void {
  applyCompactMode()
  bindCompactToggle()
  window.addEventListener("storage", (e) => {
    if (e.key !== KEY) return
    // 另一标签改了设置：storage 事件不触发本标签的 apply 副作用，这里补一次（标记 + 按钮态 + 变更事件）
    applyCompactMode()
  })
}

/* ---------- 标题栏轮盘开关（随手可切，不只藏在设置面板） ---------- */

/** 轮盘开关按钮（index.html 的 `#compact-toggle`，由 wheel.ts 移入轮盘）；缺该元素时为 null。
 *  文件工作台等不渲染轮盘的页面、以及降级环境（无 DOM 查询能力）一律返回 null，不抛错。 */
function toggleBtn(): HTMLButtonElement | null {
  if (typeof document?.getElementById !== "function") return null
  return document.getElementById("compact-toggle") as HTMLButtonElement | null
}

/** 同步按钮态与提示文案（开/关两种说法都给出怎么切回去）。 */
export function syncCompactToggle(): void {
  const btn = toggleBtn()
  if (!btn) return
  const on = isCompactMode()
  btn.classList.toggle("active", on)
  btn.dataset.tip = on ? "简略模式已开启：只显示正文与交互（点击切回完整）" : "简略模式：折叠工具调用与思考过程，只留正文与交互"
}

/** 接线轮盘开关：点击即切（一并显式落盘）。设置面板那边走同一个 `setCompactModeSetting`。 */
export function bindCompactToggle(): void {
  const btn = toggleBtn()
  syncCompactToggle()
  if (!btn) return
  btn.onclick = () => {
    setCompactModeSetting(isCompactMode() ? "off" : "on")
    syncCompactToggle()
  }
  // 设置面板内的切换与跨标签同步也会改值：变更事件到达时刷新按钮态（幂等）。
  // 订阅失败不能把整个启动带下水（按钮已能用，仅少一层反馈）。
  try {
    document.addEventListener("gebai:compact-mode-change", syncCompactToggle)
    document.addEventListener("gebai:compact-mode-change", () => {
      for (const fn of changeHooks) fn()
    })
  } catch {
    /* 无事件通道的环境（降级页面/测试桩）：按钮仍然可点 */
  }
}

/* ---------- 渲染可见性判据（纯函数，无 DOM） ---------- */

/** 判据所需的消息字段（`Message` 的子集，历史消息与实时消息共用）。
 *  `engineNote` 只用于判据说明与测试，不参与隐藏判定（引擎提示一律保留）。 */
export interface CompactMessageLike {
  role?: string
  name?: string
  content?: string
  blocks?: unknown[]
  attachments?: unknown[]
  reasoning?: string
  loadedAgent?: string
  engineNote?: string
  compacted?: boolean
  subSession?: boolean
  subAgent?: boolean
  subSessionArchive?: unknown
  subAgentRun?: unknown
  subSessionMerged?: unknown
}

/**
 * 工具短名：去掉子Agent 命名空间前缀（`{agent}_{tool}` → `{tool}`）。
 *
 * 本模块不引 `tool-cards` 的 `shortToolName`（后者依赖 state/DOM，纯判据要能脱离浏览器单测），
 * 取末段即可——这里只用于识别 `ask`（引擎唯一的交互工具，子Agent 不提供同名工具）。
 */
function shortName(name: string): string {
  const i = name.lastIndexOf("_")
  return i >= 0 ? name.slice(i + 1) : name
}

/** 交互记录卡判定（`ask` 工具的落卡：选项询问记录 / 计划审批记录）——用户决策内容，简略模式保留。 */
export function isInteractionRecord(name?: string): boolean {
  return !!name && shortName(name) === "ask"
}

/**
 * **内容展示型**工具（它们的存在目的就是把东西呈给用户看，不是执行过程）：
 * 简略模式必须保留，否则用户会丢掉**本来就想看的东西**。
 *
 * - `show`：图表/图片/HTML 预览的官方途径（服务端 `card: { args: "block" }`）；
 *   它在消息流里**不显示工具卡**、只渲染内容块，所以简略模式把它一并隐了就是“图表凭空消失”。
 * - `ask`：询问/计划审批的落卡（用户自己做的决策，见 isInteractionRecord）。
 *
 * 判定口径：**硬编码短名表**而不是读 `isBlockOnly(name)`——后者依赖启动时拉取的
 * 服务端工具元数据（`loadToolCardMeta`），拉取失败/旧服务端/离线时会退化成“都不是内容展示型”，
 * 让用户静默丢掉内容。这里宁可保守：内置内容展示工具恒保留，与元数据是否到位无关。
 * （子Agent 若声明 `card.args="block"` 而名字不在此表——目前只有 playwright_* 与图表类，
 * 前者是过程、后者归 `show`——由工具元数据补位，见 `isCompactHiddenTool` 的第二参。）
 */
export const CONTENT_TOOLS: ReadonlySet<string> = new Set(["show", "ask"])

/** 是否为内容展示型工具（其产出是给用户看的内容，简略模式保留）。 */
export function isContentTool(name?: string): boolean {
  return !!name && CONTENT_TOOLS.has(shortName(name))
}

/**
 * 工具消息在简略模式下是否隐藏。
 *
 * 保留两类：**内容展示型**（show/ask——用户要看的东西）与**声明了内容块的工具**
 * （`blockOnly`：调用方从工具元数据 `card.args==="block"` 算好传进来；子Agent 的
 * 展示类工具也能因此被保留）。其余工具卡（read/write/sh/grep… 执行过程）一律折叠。
 */
export function isHiddenCompactTool(name?: string, blockOnly = false): boolean {
  if (isContentTool(name)) return false
  if (blockOnly) return false
  return true
}

/**
 * 消息在简略模式下是否隐藏：
 * - 子会话过程消息（存量数据逐条落盘的 subSession/subAgent 形态）；
 * - **执行过程类**工具消息（内容展示型 show/ask 与声明了内容块的工具除外，见 isHiddenCompactTool）；
 * - 子Agent 装载提示（`role=system` + `loadedAgent`，每装载一次就是一条过程噪声）。
 *
 * 引擎提示（`engineNote`）与压缩通知**不隐藏**：它们是给用户看的事件与状态变化，不是执行细节。
 *
 * `blockOnly`：调用方（渲染/加载路径）从工具元数据算好的“这是内容块型工具”。
 */
export function isCompactHiddenMessage(m: CompactMessageLike, blockOnly = false): boolean {
  if (m.subSession || m.subAgent) return true
  if (m.role === "tool") return isHiddenCompactTool(m.name, blockOnly)
  if (m.role === "system" && m.loadedAgent) return true
  return false
}

/**
 * 简略模式下的历史可见性判据（`loadMessages` 的块表过滤口）：
 *
 * - **承载子会话登记载荷的消息必须留下**（过程消息 subSession/subAgent、工具记录上的存档
 *   subSessionArchive/subAgentRun、合入消息 subSessionMerged）：子会话观察面板的记录靠历史回放
 *   重建（列表/状态/阶段合入次数），这与「消息流里看不看得见」是两件事——从消息表里删掉它们，
 *   切回完整模式后刷新也再拼不回来。这些消息在渲染处本来就不上屏（只登记 + 行入口行），
 *   行入口行在简略模式下也不挂载，所以留下不产生多余可见内容。
 * - 内容展示型工具（show/ask 等）**必须留下**：它们就是给用户看的东西。
 * - 其余按 `isCompactHiddenMessage` 隐藏；正文为空（只有推理块）的消息也没有可看的内容。
 */
export function isCompactVisibleMessage(m: CompactMessageLike, blockOnly = false): boolean {
  if (m.subSession || m.subAgent || m.subSessionArchive || m.subAgentRun || m.subSessionMerged) return true
  if (isCompactHiddenMessage(m, blockOnly)) return false
  return !!(m.content || m.blocks?.length || m.attachments?.length)
}

/**
 * 去掉正文里内嵌的 `<think>…</think>` 片段（旧版数据与部分接口把推理混在 content 里）：
 * 简略模式下推理整体不展示，内嵌形态同样按推理处理。
 * 流式场景末尾常有**未闭合**的 `<think>`（推理还没写完就还在累积）：从它起整段丢掉——
 * 否则未闭合的标签会按普通文本渲染出来（闭包后下一帧才能被正则吃掉，用户会看到闪烁的思考内容）。
 */
export function stripThinkBlocks(content: string): string {
  if (!content.includes("<think>")) return content
  const closed = content.replace(/<think>[\s\S]*?<\/think>/g, "")
  const open = closed.indexOf("<think>")
  return (open >= 0 ? closed.slice(0, open) : closed).trim()
}
