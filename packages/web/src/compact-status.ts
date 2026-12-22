/**
 * 简略模式的「正在做什么」气泡（`#compact-status`）。
 *
 * 简略模式把中间执行过程全部折叠，但**正在执行**这一步必须还能看见——否则界面一片安静，
 * 用户无法判断它还在干活、在干什么、还是已经卡住。所以这里只给「当前这一刻」一个轻量指示：
 *
 * - 显示当前正在执行的工具（图标 + 工具名 + 关键参数），以及「正在思考」（模型推理中）；
 * - 完成即清空/推进到下一步，全部结束时整条消失；
 * - **历史消息一律不参与**：状态由运行期事件驱动（工具开始/结束、推理开始、运行结束），
 *   历史回放不触发这些事件，因此切回历史会话、刷新页面都不会残留指示。
 *
 * 为什么用独立浮层而不是往消息流里插一个「进行中」卡片：消息列是窗口化的
 * （`virtualize.ts`），插入的临时块会参与块高估算与 spacer 计算，完成时再移除会让
 * 滚动锚点跳动（这也是简略模式「渲染期跳过而非 CSS 隐藏」的同一条理由）。独立浮层
 * 挂在 `.chat-wrap` 内、消息流之外，出现与消失都不改变任何块高。
 */
import { el, getCurrentSession } from "./state"
import { isCompactMode, onCompactModeChange } from "./compact-mode"
import { onTailMounted } from "./messages"
import { toolLabelOf } from "./tool-cards"

/** 一次性活动：同一时刻只显示最近开始且尚未结束的那一步。 */
interface ActiveStep {
  id: string
  kind: "tool" | "reasoning"
  /** 中文动作词（如「读取中」「执行中」）——不回显任何参数内容。 */
  label: string
}

/** 每个会话的活动栈（并发工具调用时按开始顺序叠加，结束出栈）。 */
const stacks = new Map<string, ActiveStep[]>()
/** 每个会话「正在思考」标记（推理进行中，可能在工具之间反复出现）。 */
const thinking = new Set<string>()

function host(): HTMLElement | null {
  let node = document.getElementById("compact-status")
  if (node) return node
  node = el("div", "msg assistant compact-status")
  node.id = "compact-status"
  node.hidden = true
  node.setAttribute("role", "status")
  node.setAttribute("aria-live", "polite")
  const body = el("div", "msg-body")
  const bubble = el("div", "bubble")
  bubble.id = "compact-status-bubble"
  body.appendChild(bubble)
  node.appendChild(body)
  mount(node)
  return node
}

/**
 * 挂到消息流容器的**尾部活动区**（底部 spacer 之后），并且**始终保持在容器最后一个**。
 *
 * 这个位置有现成语义（见 `virtualize.ts` 顶部注释）：尾部活动区节点（新消息/在途流/工具卡/
 * 异常提示）**恒定挂载、不参与估高**，块只插在底部 spacer 之前。把状态气泡放在 spacer 之后
 * 就等于告诉窗口化「这是活动区，不是历史块」——它不会进块表、不会被卸载、也不影响
 * spacer 高度，出现与消失不扰动任何滚动锚点。
 *
 * **必须维持在最末**：新消息/流式气泡都是 `appendChild` 到容器末尾的，它们会把这个先建好的
 * 气泡挤到前面（实测：气泡停在 index 1、用户消息在它下面）。它表达「现在正在干什么」，
 * 就应该跟着最新内容一起在底部。
 *
 * **必须取可见的那个容器**：多会话各有一个 `.messages`，切走的会话容器是 `hidden` 的
 * （`display:none`）——挂到那上面就完全不显示（实测 rect 全 0）。
 */
function mount(node: HTMLElement): void {
  const scroller = visibleScroller()
  if (scroller) {
    // 直接追加到末尾（= 所有活动区节点之后）；不在末尾时才动 DOM，避免无谓重排
    if (scroller.lastElementChild !== node) scroller.appendChild(node)
    return
  }
  const wrap = document.querySelector<HTMLElement>(".chat-wrap")
  if (wrap && wrap.lastElementChild !== node) wrap.appendChild(node)
}

/** 当前可见的消息流容器（多会话各一份，切走的都是 hidden）。 */
function visibleScroller(): HTMLElement | null {
  const all = [...document.querySelectorAll<HTMLElement>("#messages > .messages")]
  return all.find((c) => c.offsetParent !== null || getComputedStyle(c).display !== "none") ?? all[0] ?? null
}

/** 渲染目标容器换了（切会话/重建）或位置被新消息挤到前面时，把它挪回底部。 */
function remount(node: HTMLElement): void {
  const scroller = visibleScroller()
  if (!scroller) return
  if (node.parentElement !== scroller || scroller.lastElementChild !== node) mount(node)
}

/** 当前会话 id（与消息渲染同一真相源）。 */
function currentId(): string {
  return getCurrentSession()?.id ?? ""
}

function stackOf(sessionId: string): ActiveStep[] {
  let s = stacks.get(sessionId)
  if (!s) {
    s = []
    stacks.set(sessionId, s)
  }
  return s
}

/** 重绘气泡：只反映**当前会话**的栈顶 + 思考态。
 *  形态与普通助手消息一致：左对齐、限宽、同一套气泡视觉（.msg.assistant > .msg-body > .bubble），
 *  只是内容换成了一个呼吸圆点 + 当前动作。 */
export function renderCompactStatus(): void {
  const node = host()
  if (!node) return
  remount(node)
  const sid = currentId()
  const stack = stacks.get(sid) ?? []
  const top = stack[stack.length - 1]
  const isThinking = thinking.has(sid)
  // 没有进行中的工具也没有思考：整条消失（运行结束、或切到空闲会话）
  if (!top && !isThinking) {
    node.hidden = true
    const b = document.getElementById("compact-status-bubble")
    if (b) b.textContent = ""
    return
  }
  node.hidden = false
  const bubble = document.getElementById("compact-status-bubble")
  if (!bubble) return
  bubble.textContent = ""
  const line = el("div", "cs-line")
  const dot = el("span", "cs-dot")
  const text = el("span", "cs-text")
  if (top) {
    // 只显示中文动作词（不带参数）：这个指示只回答「在干什么」，不承担内容展示
    text.textContent = top.label
    node.dataset.kind = top.kind
    bubble.dataset.kind = top.kind
  } else {
    text.textContent = "思考中"
    node.dataset.kind = "reasoning"
    bubble.dataset.kind = "reasoning"
  }
  line.append(dot, text)
  // 并发在跑多个工具时给出计数（让用户知道不是只有一个）
  if (stack.length > 1) line.appendChild(el("span", "cs-count", `+${stack.length - 1}`))
  bubble.appendChild(line)
}

// 尾部每挂一个新节点（新消息/流式气泡/工具卡）就把状态气泡挪回末尾：
// 它只表示「现在正在干什么」，必须跟着最新内容在底部（否则会被新消息挤到上面）。
// 走钩子注册而不是直接 import messages，避免两模块循环依赖。
onTailMounted(() => {
  const node = document.getElementById("compact-status")
  if (node) remount(node)
})

/** 工具开始执行（结果到达前一直显示）。`label` 为中文动作词（由调用方经 toolWord 算好）。 */
export function beginCompactTool(sessionId: string, toolCallId: string, label: string): void {
  if (!sessionId) return
  const stack = stackOf(sessionId)
  // 同一调用重复上报时先移除旧项（防重连/重放导致堆积）
  const at = stack.findIndex((s) => s.id === toolCallId)
  if (at >= 0) stack.splice(at, 1)
  stack.push({ id: toolCallId, kind: "tool", label })
  if (sessionId === currentId()) renderCompactStatus()
}

/** 工具结束（成功/失败都一样：这一步不再进行）。 */
export function endCompactTool(sessionId: string, toolCallId: string): void {
  if (!sessionId) return
  const stack = stacks.get(sessionId)
  if (!stack) return
  const at = stack.findIndex((s) => s.id === toolCallId)
  if (at >= 0) stack.splice(at, 1)
  if (sessionId === currentId()) renderCompactStatus()
}

/** 推理（思考）开始/结束。结束后若仍有工具在跑，气泡继续显示那个工具。 */
export function setCompactThinking(sessionId: string, on: boolean): void {
  if (!sessionId) return
  if (on) thinking.add(sessionId)
  else thinking.delete(sessionId)
  if (sessionId === currentId()) renderCompactStatus()
}

/** 整轮运行结束：清空该会话的全部进行中状态。 */
export function clearCompactStatus(sessionId: string): void {
  if (!sessionId) return
  stacks.delete(sessionId)
  thinking.delete(sessionId)
  if (sessionId === currentId()) renderCompactStatus()
}

/** 切换会话 / 模式切换时重绘（栈是会话级的，视图只显示当前会话那一条）。 */
export function syncCompactStatus(): void {
  // 非简略模式不显示该浮层（完整模式已有工具卡本身作为指示）
  if (!isCompactMode()) {
    const node = document.getElementById("compact-status")
    if (node) {
      node.hidden = true
      node.textContent = ""
    }
    return
  }
  renderCompactStatus()
}

// 模式切换时立即收敛：切回完整模式就收起（不用等下一次事件）
onCompactModeChange(syncCompactStatus)

/** 未登记工具的兜底词（子Agent 自带、临时新增、以及元数据未拉到的情形）。 */
const FALLBACK_WORD = "执行工具中"

/**
 * 工具名 → 气泡上显示的中文名称。
 *
 * **名称由工具自己声明**（服务端 `Tool.label`，经 `listTools` 下发），前端不再维护映射表——
 * 二开/子Agent 新工具只要声明 `label` 就能正确显示，不必改前端。
 *
 * 查找顺序：**先整名、后短名**——`web_search`/`bg_task` 这类自身带下划线的工具名要按整名命中；
 * 带子Agent 命名空间前缀的（`code_read`）则在构建元数据时已按全名登记，`toolLabelOf` 内置退短名。
 * 元数据未拉到（离线/启动失败）或工具未声明时给兜底词。
 */
export function toolWord(name?: string): string {
  const label = toolLabelOf(name)
  if (label) return label
  return FALLBACK_WORD
}
