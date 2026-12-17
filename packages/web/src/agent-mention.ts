/**
 * 输入框 `@` 引用子Agent：弹出候选清单 → 鼠标点击或键盘 ↑/↓ 选择 → 插入 `@name `。
 *
 * 交互约定：
 * - 只在**可继续输入**的 `@` 片段上弹出（`@` 处于行首或空白之后，且光标与 `@` 之间只有名称字符）；
 *   敲了空格或把光标移开即收起——弹窗的存在完全跟随光标处的片段，不做一个需要手动关闭的浮层。
 * - 候选行里**名称命中片段高亮**（粗体 + 下划线，与整行选中态分开表达），当前选中行整行高亮；
 *   键盘移动只改选中行（不重建 DOM，避免鼠标悬停与键盘选中互相抢）。
 * - 鼠标：`pointerdown` 即提交（先 `preventDefault` 保住输入框焦点，否则失焦先收起了弹窗、点击落空）；
 *   悬停放上去只移动选中行。
 * - 键盘：↑/↓ 环绕移动、Enter/Tab 提交、Esc 收起；输入法组合态下的 Enter 是选词确认，不提交。
 *
 * 插入结果只是 `@name ` 文本（`agent-mention-core.ts` 的 `insertMention`）——子Agent 清单本来就在
 * 总Agent 系统提示词里，模型看得到这段引用，由它决定装载还是派子会话。
 */
import type { SubAgentInfo } from "@gebai/sdk"
import { client, composer, el, input } from "./state"
import { detectMention, filterMentions, insertMention, moveMentionIndex, pushRecent, scanMentions, RECENT_LIMIT, type MentionCandidate, type MentionSpan } from "./agent-mention-core"

/* ---------- DOM 接缝 ---------- */

/** 本模块用到的 DOM 面：输入框、宿主容器、建元素（测试注入替身时不必替换全局 document）。 */
export interface MentionDom {
  input: HTMLTextAreaElement
  composer: HTMLElement
  create: typeof el
}

let domOverride: MentionDom | null = null

function dom(): MentionDom {
  return domOverride ?? { input, composer, create: el }
}

/* ---------- 状态 ---------- */

/** 候选清单（启动时由 `setMentionCandidates` 灌入；之后按 `STALE_MS` 惰性刷新）。 */
let candidates: MentionCandidate[] = []
/** 上次从服务端取清单的时刻（0 = 从未取过）。 */
let fetchedAt = 0
/** 刷新在途（打开弹窗时触发，不阻塞本次渲染）。 */
let refreshing = false
const STALE_MS = 30_000

/** 最近使用过的子Agent 名（新→旧）：候选排序偏好，存浏览器本地，跨会话/刷新保留。 */
const RECENT_KEY = "gebai.ui.mentionRecent"
let recent: string[] = loadRecent()

function loadRecent(): string[] {
  try {
    const raw = localStorage.getItem(RECENT_KEY)
    if (!raw) return []
    const parsed: unknown = JSON.parse(raw)
    if (!Array.isArray(parsed)) return []
    return parsed.filter((s): s is string => typeof s === "string" && !!s).slice(0, RECENT_LIMIT)
  } catch {
    return [] // 存储不可用（隐私模式/坏数据）：排序偏好降级为「全按清单原序」
  }
}

function saveRecent(): void {
  try {
    localStorage.setItem(RECENT_KEY, JSON.stringify(recent))
  } catch {
    /* 配额满/隐私模式：本会话内仍生效，只是不持久化 */
  }
}

/** 候选行宽上限（再宽描述就会被拉成一条长线，反而不易扫读）。 */
const MENTION_MAX_W = 460

/** 弹窗与其中的候选行（收起时一并丢弃，不常驻 DOM）。 */
let popup: HTMLElement | null = null
let rows: HTMLElement[] = []
/** 当前渲染的候选（`rows[i]` 与之一一对应）。 */
let shown: MentionCandidate[] = []
/** 当前光标处的 @ 片段（收起时置 null）。 */
let span: MentionSpan | null = null
/** 选中行下标（-1 = 无选中，键盘首次按键时落在首/末项）。 */
let active = -1

/** 输入框内的已引用片段高亮层（镜像 div，懒创建）。 */
let mirror: HTMLElement | null = null

/* ---------- 输入框内引用高亮 ---------- */

/**
 * 在输入框背后铺一层**逐字同构**的镜像文本，只给已引用片段加底色。
 *
 * 为什么必须用镜像：`<textarea>` 只接受纯文本，无法给其中一段上色。所以镜像层与输入框共用
 * 同一套字体/行高/内边距/换行规则（由 CSS `.composer-highlight` 强制），文字颜色透明、只显底色；
 * 输入框自身背景透明并压在它上面。两层字符位置逐字重合，高亮落在哪个字上就是用户看到的那个字。
 *
 * 只在真有引用时才显示镜像（无引用时直接隐藏）——它存在价值只在染色，平时多一层绘制毫无收益。
 * 末尾补一个 `\n`：文本以换行结尾时镜像需要这一行占位，否则末尾空行的行高与输入框对不上。
 */
function paintHighlight(): void {
  const { input: box, create } = dom()
  const names = candidates.map((c) => c.name)
  const refs = scanMentions(box.value, names)
  if (!refs.length) {
    mirror?.remove()
    mirror = null
    return
  }
  if (!mirror) {
    mirror = create("div", "composer-highlight")
    mirror.id = "composer-highlight"
    mirror.setAttribute("aria-hidden", "true")
    // 插在输入框**之前**（同层先后决定绘制顺序：输入框带 position/z-index，压在镜像之上）
    box.parentNode?.insertBefore(mirror, box)
  }
  sizeHighlight()
  mirror.replaceChildren()
  const text = box.value
  let at = 0
  for (const r of refs) {
    if (r.start > at) mirror.append(text.slice(at, r.start))
    mirror.append(create("mark", "mention-chip", text.slice(r.start, r.end)))
    at = r.end
  }
  if (at < text.length) mirror.append(text.slice(at))
  // 末尾换行占位（不加就与输入框差一行）
  if (text.endsWith("\n")) mirror.append("\n")
}

/* ---------- 候选清单 ---------- */

/** 灌入候选清单（启动时的 `listSubAgents` 结果；子Agent 定义可热加载，故允许重复调用覆盖）。 */
export function setMentionCandidates(list: Array<Pick<SubAgentInfo, "name" | "description" | "loaded">>): void {
  candidates = list.map((a) => ({ name: a.name, description: a.description, loaded: !!a.loaded }))
  fetchedAt = Date.now()
  if (popup) refresh()
}

/** 清单过期即惰性刷新（打开弹窗时触发，不阻塞本次渲染）。 */
function ensureCandidates(): void {
  const stale = Date.now() - fetchedAt > STALE_MS
  if (refreshing || (!stale && candidates.length)) return
  refreshing = true
  void client
    .listSubAgents()
    .then((list) => setMentionCandidates(list))
    .catch(() => {
      /* 取不到清单（离线/权限）：保留已有候选，弹窗按现有内容工作 */
    })
    .finally(() => {
      refreshing = false
    })
}

/* ---------- 弹窗渲染 ---------- */

function close(): void {
  popup?.remove()
  popup = null
  rows = []
  shown = []
  span = null
  active = -1
}

/** 按光标处片段重建弹窗（无片段/无候选即收起）。 */
function refresh(): void {
  const { input: box } = dom()
  const s = detectMention(box.value, box.selectionStart ?? box.value.length)
  if (!s || box.disabled) return close()
  span = s
  shown = filterMentions(candidates, s.query, undefined, recent)
  active = shown.length ? 0 : -1
  render()
}

/** 名称里命中片段的部分高亮（大小写不敏感，只标首个命中）。 */
function nameNode(name: string, query: string): HTMLElement {
  const { create } = dom()
  const box = create("span", "am-name")
  const q = query.toLowerCase()
  const i = q ? name.toLowerCase().indexOf(q) : -1
  if (i < 0) {
    box.textContent = name
    return box
  }
  box.append(name.slice(0, i), create("b", "am-hit", name.slice(i, i + q.length)), name.slice(i + q.length))
  return box
}

function render(): void {
  if (!span || !shown.length) return close()
  const { create, composer: host } = dom()
  if (!popup) {
    popup = create("div", "agent-mention")
    popup.id = "agent-mention"
    popup.setAttribute("role", "listbox")
    popup.setAttribute("aria-label", "引用子Agent")
    // 保住输入框焦点：失焦会先收起弹窗，点击就落空了
    popup.addEventListener("pointerdown", (e) => e.preventDefault())
    host.appendChild(popup)
  }
  popup.replaceChildren()
  const query = span.query
  rows = shown.map((c, i) => {
    const row = create("div", "am-opt")
    row.setAttribute("role", "option")
    row.dataset.name = c.name
    row.append(nameNode(c.name, query), create("span", "am-desc", c.description))
    if (c.loaded) row.appendChild(create("span", "am-tag", "已装载"))
    row.addEventListener("pointerdown", (e) => {
      e.preventDefault()
      accept(i)
    })
    row.addEventListener("pointerenter", () => setActive(i))
    popup!.appendChild(row)
    return row
  })
  position()
  paintActive()
}

/** 选中态：只改 class 与 aria，键盘移动不重建 DOM。 */
function paintActive(): void {
  rows.forEach((row, i) => {
    const on = i === active
    row.classList.toggle("active", on)
    row.setAttribute("aria-selected", String(on))
    if (on) row.scrollIntoView?.({ block: "nearest" })
  })
}

function setActive(i: number): void {
  if (i === active) return
  active = i
  paintActive()
}

/**
 * 贴在输入框正上方（`#composer` 为定位祖先，弹窗绝对定位不参与其 flex 布局）。
 *
 * 宽与左缘都按输入框的**实测几何**算，不用百分比：绝对定位的百分比宽相对包含块
 * （`#composer` 的 padding box）算，而输入框还嵌着一层 `.composer-row` 的内边距与两侧按钮——
 * 百分比算出来的宽度会比输入框宽一截，窄屏上右边直接顶出视口。
 */
function position(): void {
  if (!popup) return
  const { input: box, composer: host } = dom()
  const r = box.getBoundingClientRect()
  const c = host.getBoundingClientRect()
  popup.style.left = `${Math.max(0, Math.round(r.left - c.left))}px`
  popup.style.width = `${Math.max(160, Math.min(Math.round(r.width), MENTION_MAX_W))}px`
  popup.style.bottom = `${Math.max(0, Math.round(c.bottom - r.top + 8))}px`
}

/* ---------- 选择与提交 ---------- */

function move(delta: number): void {
  if (!shown.length) return
  setActive(moveMentionIndex(active, delta, shown.length))
}

/**
 * 把高亮层对齐到输入框的实测盒子（宽高随多行自增高、随窄屏字号档变化）。
 *
 * 字体与内边距在 CSS 里用 `em`（相对本层 font-size）表述、并与 `#input` 的末级写字号同步，
 * 所以任何字号档下两层都逐字重合——实测验证：高亮块宽与 canvas 量出的同文本宽相差 0px。
 */
function sizeHighlight(): void {
  if (!mirror) return
  const { input: box } = dom()
  // offsetLeft/Top/Width/Height 正是相对 offsetParent（= position: relative 的 .composer-row）的量，
  // 与镜像的绝对定位同一坐标系
  mirror.style.left = `${box.offsetLeft}px`
  mirror.style.top = `${box.offsetTop}px`
  mirror.style.width = `${box.offsetWidth}px`
  mirror.style.height = `${box.offsetHeight}px`
}

/** 提交选中项：替换片段为 `@name ` 并把光标放到其后。 */
function accept(index: number): void {
  if (!span || index < 0 || index >= shown.length) return
  const { input: box } = dom()
  const name = shown[index]!.name
  const ins = insertMention(box.value, span, name)
  // 最近使用只记**真提交**（键盘/鼠标选定）——不记「只悬停过」的，否则箭头扫一遍就把排序带偏
  recent = pushRecent(recent, name)
  saveRecent()
  close()
  box.value = ins.text
  box.focus()
  box.setSelectionRange(ins.caret, ins.caret)
  // 交由输入框自己的 input 监听收尾（自动高度 + 发送按钮形态），不反向 import composer 造成循环依赖
  box.dispatchEvent(new Event("input", { bubbles: true }))
}

/**
 * 键位接管（由 composer.ts 的输入框 keydown 在处理 Enter/↑↓ 之前调用）：
 * 返回 true 表示已消费该键，调用方不得再按发送/历史导航处理。
 */
export function handleMentionKeydown(e: KeyboardEvent): boolean {
  if (!popup) return false
  if (e.isComposing) return false // 输入法组合态：按键属于候选词，不属于我们
  switch (e.key) {
    case "ArrowDown":
      move(1)
      break
    case "ArrowUp":
      move(-1)
      break
    case "Enter":
    case "Tab":
      accept(active)
      break
    case "Escape":
      close()
      break
    default:
      return false
  }
  e.preventDefault()
  e.stopPropagation()
  return true
}

/* ---------- 绑定 ---------- */

let bound = false

/** 绑定输入框与全局监听（幂等：重复调用只装一次）。 */
export function bindAgentMention(): void {
  if (bound) return
  bound = true
  const { input: box } = dom()
  box.addEventListener("input", () => {
    ensureCandidates()
    refresh()
    paintHighlight()
  })
  // 光标移开（点击他处/方向键/鼠标选段）后片段不再成立：按新光标重算，收不收由片段决定
  box.addEventListener("click", refresh)
  box.addEventListener("blur", close)
  // 弹窗是输入框的从属浮层：点页面别处收起（不做跟随重定位，避免残留在错位处）；
  // 视口尺寸变化（软键盘弹起/窗口拖动）只重新量一次位置——此时片段仍成立，收起反而打断输入
  document.addEventListener("pointerdown", (e) => {
    const t = e.target as Node | null
    if (popup && t && !popup.contains(t) && t !== box) close()
  }, true)
  window.addEventListener("resize", position)
  window.visualViewport?.addEventListener("resize", position)
  paintHighlight()
}

/**
 * 输入框文本被**模块外**改写后重画高亮。
 *
 * 高亮层的数据源是输入框的当前文本，而赋值 `.value` 不会触发 `input` 事件：草稿恢复、历史导航、
 * 待办/快捷胶囊填入、附件发送失败回填等路径都是直接赋值。没有这个出口，那些路径下已经写好的
 * `@name` 就带着旧高亮（或没高亮）——表现为「高亮漏了、要再敲一下键盘才回来」。
 * 本模块不自建轮询：由这些入口在改完值后调它（与 `autosize`/`syncSendButton` 同一处收尾）。
 */
export function syncMentionHighlight(): void {
  paintHighlight()
}

/* ---------- 测试接缝 ---------- */

/** 注入 DOM 替身（不替换全局 document，避免污染同进程其他测试文件已固化的模块单例）。 */
export function __setMentionDomForTest(next: MentionDom | null): void {
  domOverride = next
}

/** 重置模块状态（bun test 单进程共享模块缓存）。 */
export function __resetAgentMentionForTest(): void {
  close()
  mirror?.remove()
  mirror = null
  candidates = []
  fetchedAt = 0
  refreshing = false
  recent = []
  try {
    localStorage.removeItem(RECENT_KEY)
  } catch {
    /* 存储不可用：无需清理 */
  }
}

/** 注入候选清单（不触网）。 */
export function __setMentionCandidatesForTest(list: MentionCandidate[]): void {
  candidates = [...list]
  fetchedAt = Date.now()
}

/** 注入最近使用记录（不触存储；顺序：新→旧）。 */
export function __setMentionRecentForTest(names: string[]): void {
  recent = [...names].slice(0, RECENT_LIMIT)
}

/** 读当前最近使用记录（断言记录行为用）。 */
export function __getMentionRecentForTest(): string[] {
  return [...recent]
}
