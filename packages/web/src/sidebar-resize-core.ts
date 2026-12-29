/**
 * 会话列表（侧栏）宽度调节的**纯逻辑**（零 DOM、零副作用）：宽度夹取、指针位置换算、持久化值归一化。
 *
 * 为什么单独一个文件：这几件事都是"算错了一眼看不出来"的量——拖分界拖反、夹取漏掉一边、
 * 持久化里的脏值（旧版本写入的其它字符串）导致刷新后侧栏突然宽/窄得离谱。抽成纯函数就能直接测
 * （见 sidebar-resize-core.test.ts），宿主实现（`sidebar-resize.ts`）只负责事件与样式落位。
 */

/** 缺省宽度（与 `css/base.css` 里 `--sidebar-w` 的兜底值同口径：JS 不写变量时就是它）。 */
export const SIDEBAR_DEFAULT_W = 264
/** 最小宽度：再窄搜索框与「置顶/今天」行就挤不下标题。 */
export const SIDEBAR_MIN_W = 200
/** 最大宽度：再宽列表就成了大半个屏幕，读消息要歪头。 */
export const SIDEBAR_MAX_W = 560
/** 会话区至少留出的宽度（侧栏不得把它挤没）。 */
export const SIDEBAR_MIN_MAIN = 520
/** 键盘调节（分隔条获得焦点后按方向键）的步长。 */
export const SIDEBAR_KEY_STEP = 16
/** 持久化键（用户级 UI 偏好，与 `gebai.ui.sidebarCollapsed` 同族）。 */
export const SIDEBAR_W_KEY = "gebai.ui.sidebarW"

/**
 * 把宽度夹进「不小于 SIDEBAR_MIN_W、不大于 SIDEBAR_MAX_W 且不侵占会话区 SIDEBAR_MIN_MAIN」的区间。
 * 窗口过窄（可分配空间不足最小宽度）时以最小宽度为准——宁可压到会话区，也不给出一个不可用的侧栏。
 */
export function clampSidebarWidth(w: number, windowWidth: number): number {
  const max = Math.max(SIDEBAR_MIN_W, Math.min(SIDEBAR_MAX_W, windowWidth - SIDEBAR_MIN_MAIN))
  return Math.round(Math.min(Math.max(w, SIDEBAR_MIN_W), max))
}

/** 拖分界时由指针位置算宽度：侧栏贴窗口左侧，宽度即「指针 x − 侧栏左缘」（不恒等于 x：主题给侧栏留了外边距）。 */
export function sidebarWidthFromPointer(clientX: number, asideLeft: number): number {
  return clientX - asideLeft
}

/**
 * 归一化持久化的宽度：只认有限正数；其余（null / 空串 / 脏值 / NaN / 负数）返回 null 表示"用缺省"。
 * 返回 null 而不是缺省值，是为了让调用方区分「用户拖过」与「从没拖过」——没拖过就不写内联变量。
 */
export function normalizeSidebarWidth(raw: unknown): number | null {
  const n = typeof raw === "number" ? raw : typeof raw === "string" ? Number.parseFloat(raw) : Number.NaN
  if (!Number.isFinite(n) || n <= 0) return null
  return Math.round(n)
}

/** 键盘调节：按方向键产生新宽度（左收右放），夹取交给 clampSidebarWidth。 */
export function sidebarWidthByKey(current: number, key: string): number | null {
  if (key === "ArrowLeft") return current - SIDEBAR_KEY_STEP
  if (key === "ArrowRight") return current + SIDEBAR_KEY_STEP
  return null
}
