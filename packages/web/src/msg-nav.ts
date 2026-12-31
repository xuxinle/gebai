import { msgEl, msgNav } from "./state"
import { activePane, onPaneActivate, onPaneMessages, paneMessages } from "./msg-panes"
import { buildNavSegs } from "./msg-nav-core"

/** 段的数据契约（定义在 msg-nav-core：pane 侧也要用，不能反向 import 本模块）。 */
export type { MsgNavSeg } from "./msg-nav-core"
/**
 * 导航几何的容器访问器：消息列按会话分成独立滚动容器（msg-panes），所有几何量
 * （scrollHeight / clientHeight / scrollTop / 屏幕坐标）都应以**当前活动容器**为准。
 * 无活动 pane（草稿页）时回退到宿主（其 scrollHeight 为 0，导航自动隐藏）。
 */
function scrollEl(): HTMLElement {
  return activePane()?.container ?? msgEl
}
import { stopFollowing } from "./jump-bottom"
import { createPressGesture } from "./press-gesture"

/* ---------- 会话内消息导航 ----------
 * 右侧窄导航列：每条用户消息一个短横线，等间距集中展示在导航列中部（不按消息实际距离分布），
 * 静止态固定 1px 细线（任何 DPR/缩放下渲染厚度恒定，不出现 2/3px 交替），活动/悬停加粗变亮（hover 3px）。
 * 悬停：在导航条左侧浮出消息预览气泡（截断文本）。
 * 点击：滚动到对应消息（按下未拖动 = 明确点击，位移超阈值才进入拖动，防右缘扫过误触即跳）；
 * 按住拖动可"搓"过消息列（接管指针连续跳转）。
 * 短横线命中带上的滚轮转发给消息列（msg-nav 不在 #messages 滚动链上，默认滚轮无滚动目标）。
 *
 * 段表是**数据驱动**的：段由「当前 pane 的完整消息清单」建立（未渲染块里的消息同样有段），
 * 位置经注入的 locator 解析（已挂载消息取实时几何、未渲染块按窗口化高度表估算），
 * 跳转由注入的 jumper 执行（窗口化按需挂载目标块后精确落位）。
 *
 * ## 段表的归属：一个入口、一条订阅（别再在各切换点手写重建）
 *
 * 段表以前是**模块级单实例**，而「重建它」的调用散在 `loadMessages` / `activatePaneFast` /
 * `enterDraftView` 各处，且重建用的数据源是 `pane.chunks.msgs`（上一次历史快照）——运行期
 * 新增的消息不进那份快照，于是「切回会话 = 用旧快照覆盖段表」= 快照之后发的消息从导航列消失，
 * 只能靠刷新页面（重读历史）恢复。用户看到的就是「右侧地图不及时更新」。
 *
 * 现在只有一个入口 `syncMsgNav()`，它**只读 pane 的完整清单**（`pane.navMsgs`，历史与运行期
 * 新增合成同一份），计两个触发点：
 *  ① `onPaneActivate`——切到某会话（含草稿页置空）；
 *  ② `onPaneMessages`——活动会话的清单变了（发送上屏 / 事件回显 / 历史重建）。
 * 段表从“谁最后写谁赢”变成“派生自单一事实源”，新增切换路径不必再记得补一次调用。
 *
 * ## 高亮判定：滚动是输入，不是可以跳过的东西
 *
 * 高亮以前用「段数 + 视口中心屏幕坐标 + scrollHeight」做签名跳过——而这三个量**都不随滚动变化**
 * （视口中心是容器在页面上的坐标，不是内容位置），于是块全部挂载时高亮一滚动就冻结。
 * 现在判定只看「段表 + 滚动位置 + 消息几何」；性能靠「结果没变就不写 DOM」保（写 class 才是成本），
 * 不再靠「输入没变就跳过探测」——那等于把正确性优化掉了。
 * 设计参考 DESIGN.md「Web UI · 聊天页」。 */

const NAV_PAD = 10 // 与 chat-wrap 顶/底的留白
const SEG_H = 2 // 布局间距基准（短横线静止高 1px，间距按 2px 高度计算预留）
const SEG_GAP = 16 // 固定垂直间距：短横线紧凑聚在一起展示（间距宽松）
const TOOLTIP_MAX = 6 // 预览气泡最多展示行数
/** 按下后位移超过该值才进入拖动搓动（小于视为点击）：短横线 ::before 扩展命中区连成竖带，
 *  指针扫过右缘时轻触即跳 + 立即 pointer capture 会劫持后续拖动（「一碰就跳顶、滚轮失灵」的放大器）。 */
const DRAG_SLOP = 6

/** 导航段：`key` 为消息 id（跳转精确落位与去重依据）。定义在 `msg-nav-core`（数据契约，
 *  pane 侧也要用），本模块只重导出以保持既有 import 路径不变。 */

/** 段的位置解析（屏幕坐标，与视口中心比较；null = 位置不可知，跳过该段）。 */
type SegLocator = (key: string) => number | null
/** 段跳转（窗口化按需挂载 + 精确落位）。 */
type SegJumper = (key: string) => void

/** 按压周期内的 pointerId（手势状态机回调里接管/释放 capture 用）。 */
let pressId = -1

const gesture = createPressGesture({
  slop: DRAG_SLOP,
  onDragStart() {
    if (pressId >= 0) {
      try { msgNav.setPointerCapture(pressId) } catch { /* 已失活 */ }
    }
    msgNav.classList.add("dragging")
  },
  onDrag(p) {
    const idx = idxFromClientY(p.y)
    if (idx >= 0) jumpToIdx(idx)
  },
  onClick(p) {
    // 明确点击：命中带内按 Y 比例定位目标条（等距布局下比例最近 = 点击的那条）
    const idx = idxFromClientY(p.y)
    if (idx >= 0) jumpToIdx(idx)
  },
})

function onPointerDown(e: PointerEvent) {
  if (!segs.length) return
  pressId = e.pointerId
  gesture.down({ x: e.clientX, y: e.clientY })
  e.preventDefault()
}

function onPointerMove(e: PointerEvent) {
  gesture.move({ x: e.clientX, y: e.clientY })
}

function onPointerUp(e: PointerEvent) {
  if (gesture.isDragging()) {
    try { msgNav.releasePointerCapture(e.pointerId) } catch { /* 已被释放 */ }
    msgNav.classList.remove("dragging")
  }
  pressId = -1
  gesture.up({ x: e.clientX, y: e.clientY })
}

/** 系统取消手势（窗口失焦/触控打断）：只清理状态，不触发点击跳转。 */
function onPointerCancel(e: PointerEvent) {
  if (gesture.isDragging()) {
    try { msgNav.releasePointerCapture(e.pointerId) } catch { /* 已被释放 */ }
    msgNav.classList.remove("dragging")
  }
  pressId = -1
  gesture.cancel()
}

interface Seg {
  bar: HTMLElement
  key: string
  text: string
}

let segs: Seg[] = []
let locator: SegLocator | null = null
let jumper: SegJumper | null = null
let tooltip: HTMLElement | null = null
let rafPending = false
let activeIdx = -1 // 当前位置高亮的短横线索引（-1 = 无）
/** 上次已写盘的布局签名（段数 + 可用高度 + 可滚动）：不变时跳过 n 次 style 写。
 *  短横线位置只由这三个量决定（等距紧凑排列，与消息实际高度无关）——
 *  流式期间 MutationObserver 每批变更都会调到这里，不跳过就是每 120ms 写上百次 style。
 *  【保留理由】这条闸门的输入确实决定了输出（短横线位置与消息高度/highlight 无关），
 *  与下面被删掉的高亮签不是一回事。 */
let lastLayoutKey = ""
/** 段表当前的“数据签名”（段 key 序列）：清单变了才重建 DOM，内容没变就只重排位置。 */
let lastSegsKey = ""

function makeTooltip(): HTMLElement {
  const tip = document.createElement("div")
  tip.className = "msg-nav-tip"
  tip.hidden = true
  document.body.appendChild(tip)
  return tip
}

function makeBar(): HTMLElement {
  const bar = document.createElement("div")
  bar.className = "msg-nav-seg user"
  bar.dataset.role = "user"
  bar.tabIndex = 0
  return bar
}

/**
 * **段表的唯一入口**：按当前 pane 的完整消息清单重建导航段。
 *
 * 幂等且便宜（清单没变就什么也不做）：所有需要“刷新导航列”的地方都调它，不必关心
 * 现在是不是已经是对的——数据源自单一，重复调不会出错。
 *
 * 为什么是「清单 → 全量对比」而不是「就地追加一段」：导航段的顺序与归属完全由清单决定，
 * 全量对比（只比 key 序列）让“插入/删除/回退/重排”都自动正确，而就地追加只能处理“末尾多一条”。
 * 重建成本只在 key 序列真的变化时发生（发一条消息 = 一次），与流式刷新的频次无关。
 */
export function syncMsgNav(): void {
  const pane = activePane()
  if (!pane) {
    clearMsgNav()
    return
  }
  // 读 pane 的完整清单（历史 + 运行期新增，见 msg-panes.ts 的 navMsgs）——
  // 不能用 pane.chunks.msgs：那只是上一次历史快照，不含运行期新增（切回时会丢段）
  const next = buildNavSegs(paneMessages(pane.sessionId))
  const key = next.map((s) => s.key).join("\u0000")
  if (key === lastSegsKey && segs.length === next.length) {
    // 清单没变（流式日志高频调到这里）：不重建 DOM，但仍要重排位置 + 重算高亮
    updateMsgNav()
    return
  }
  lastSegsKey = key
  segs = next.map((item) => ({ bar: makeBar(), key: item.key, text: item.text }))
  msgNav.innerHTML = ""
  for (const seg of segs) msgNav.appendChild(seg.bar)
  activeIdx = -1
  lastLayoutKey = "" // 新建的 bar 无 style.top：强制写一轮
  hideTooltip()
  updateMsgNav()
}

/** 段位置解析器（会话装配）：key → 屏幕坐标；用于高亮定位与点击跳转起点。 */
export function setMsgNavLocator(fn: SegLocator): void {
  locator = fn
}

/** 段跳转器（会话装配）：由会话侧执行「按需挂载 + 精确落位」。 */
export function setMsgNavJumper(fn: SegJumper): void {
  jumper = fn
}

export function clearMsgNav() {
  segs = []
  activeIdx = -1
  lastLayoutKey = ""
  lastSegsKey = ""
  msgNav.innerHTML = ""
  msgNav.hidden = true
  hideTooltip()
}

/** 重新计算所有短横线的位置（消息增删 / 容器尺寸变化后调用）。 */
export function updateMsgNav() {
  if (rafPending) return
  rafPending = true
  requestAnimationFrame(() => {
    rafPending = false
    runUpdate()
  })
}

function runUpdate() {
  const el = scrollEl()
  if (!segs.length || !el.scrollHeight) {
    msgNav.hidden = true
    updateActiveSeg()
    return
  }
  const total = el.scrollHeight
  // 滚动区高度 < 视口：没有可滚动空间，导航无意义
  const scrollable = total - el.clientHeight > 1
  msgNav.hidden = !scrollable
  if (msgNav.hidden) return
  const navH = msgNav.clientHeight - NAV_PAD * 2
  if (navH <= 0) return

  const n = segs.length
  const layoutKey = `${n}|${navH}|${scrollable ? 1 : 0}`
  if (layoutKey !== lastLayoutKey) {
    lastLayoutKey = layoutKey
    // 固定垂直间距紧凑排列：短横线按固定步长聚在一起，整体在导航列垂直居中；
    // 仅当条数过多超出可用高度时压缩间距，避免溢出
    const gap = Math.max(2, Math.min(SEG_GAP, (navH - n * SEG_H) / Math.max(1, n - 1)))
    const step = SEG_H + gap
    const blockH = n * step - gap
    const startTop = NAV_PAD + (navH - blockH) / 2
    for (let i = 0; i < n; i++) {
      segs[i].bar.style.top = `${Math.round(startTop + i * step)}px`
    }
  }
  updateActiveSeg() // 消息增删 / 初次定位时同步当前位置高亮
}

/* ---------- 当前位置高亮（滚动跟随） ---------- */

function setActive(idx: number) {
  if (idx === activeIdx) return
  if (activeIdx >= 0) segs[activeIdx]?.bar.classList.remove("active")
  activeIdx = idx
  if (idx >= 0) segs[idx]?.bar.classList.add("active")
}

/** 段顶部屏幕坐标（不可知返回 null）。 */
function topOf(i: number): number | null {
  const seg = segs[i]
  if (!seg || !locator) return null
  const top = locator(seg.key)
  return top === null || !Number.isFinite(top) ? null : top
}

/** 找到视口中心所在的用户消息，高亮其短横线。
 * 区域划分：每条用户消息的管辖区间 = [该输入顶部, 下一条输入顶部)，输入之后的整段输出归属该输入。
 * 消息顶部沿文档顺序单调 → 从上次位置向两侧探测即可（位置不可知的段跳过）。
 *
 * **滚动是输入**：这里不再用「段数+视口中心+scrollHeight」做跳过的签名——那三个量都不随
 * 滚动变化（视口中心是容器在页面上的坐标，不是内容位置），块全部挂载时高亮一滚动就冻结。
 * 探测本身很轻（每段一次 locator 调用，分段搜索摊到 O(log n) 量级），真正的成本是写 DOM，
 * 那一层已经由 `setActive` 的「同一个索引不重复写」兜住了。 */
function updateActiveSeg() {
  if (!segs.length) {
    setActive(-1)
    return
  }
  // 屏幕坐标（与段定位同一坐标系）
  const el = scrollEl()
  const center = el.getBoundingClientRect().top + el.clientHeight / 2
  let best = activeIdx >= 0 && activeIdx < segs.length ? activeIdx : 0
  let guard = 0
  while (best < segs.length - 1 && guard++ < 2000) {
    const next = topOf(best + 1)
    if (next === null || next > center) break
    best++
  }
  guard = 0
  while (best > 0 && guard++ < 2000) {
    const cur = topOf(best)
    if (cur !== null && cur <= center) break
    best--
  }
  setActive(best)
}

let activeRaf = false
function scheduleActiveUpdate() {
  if (activeRaf) return
  activeRaf = true
  requestAnimationFrame(() => {
    activeRaf = false
    updateActiveSeg()
  })
}

function showTooltip(seg: Seg) {
  if (!tooltip) tooltip = makeTooltip()
  tooltip.innerHTML = ""
  tooltip.append(Object.assign(document.createElement("div"), { className: "mn-text", textContent: seg.text }))
  tooltip.style.setProperty("-webkit-line-clamp", String(TOOLTIP_MAX))
  tooltip.hidden = false
  // 离屏预布局：先放到视口外并强制布局，确保首次测量拿到真实尺寸。
  // 长内容（含换行/-webkit-box 截断）在刚显示的同一帧测量可能得到未就绪宽度，
  // 导致卡片以 0 宽定位、右缘溢出视口（"贴右边界"），随后才被 pointermove 校正。
  tooltip.style.left = "-9999px"
  void tooltip.offsetHeight
  positionTooltip(seg.bar)
}

function positionTooltip(anchor: HTMLElement) {
  if (!tooltip || tooltip.hidden) return
  // 同步测量定位：getBoundingClientRect 强制布局，内容刚填充/刚显示时尺寸即准确；
  // 不用 rAF 延迟——否则切换短横线时卡片会先停留在旧位置（已换新内容）再瞬移到新位置，
  // 长卡片尺寸差大时产生明显"滑动"感
  const a = anchor.getBoundingClientRect()
  const r = tooltip.getBoundingClientRect()
  const x = Math.max(8, a.left - r.width - 12)
  const y = Math.max(8, Math.min(a.top + a.height / 2 - r.height / 2, window.innerHeight - r.height - 8))
  tooltip.style.left = `${x}px`
  tooltip.style.top = `${y}px`
}

function hideTooltip() {
  if (tooltip) tooltip.hidden = true
}

/** 跳转到第 idx 条消息（解除粘底跟随后交给会话侧落位）。 */
function jumpToIdx(idx: number) {
  const seg = segs[idx]
  if (!seg || !jumper) return
  stopFollowing() // 用户导航：解除粘底跟随，落位过程不被跟随循环拽回底部
  jumper(seg.key)
}

/** 根据指针 Y 坐标找最近的短横线（拖动 / 直接点击导航条空白处时用）。 */
function idxFromClientY(clientY: number): number {
  const rect = msgNav.getBoundingClientRect()
  if (!segs.length) return -1
  const navH = rect.height
  const ratio = Math.min(1, Math.max(0, (clientY - rect.top) / navH))
  // 找到与比例最接近的短横线中点位置
  let best = 0
  let bestDist = Infinity
  for (let i = 0; i < segs.length; i++) {
    const c = parseFloat(segs[i].bar.style.top || "0") + segs[i].bar.offsetHeight / 2
    const dist = Math.abs(c / navH - ratio)
    if (dist < bestDist) {
      bestDist = dist
      best = i
    }
  }
  return best
}

function onScroll() {
  // 条位置由消息位置决定、滚动不变，无需重排；仅跟随当前位置高亮
  scheduleActiveUpdate()
}

function bindBars() {
  // 事件委托：每条短横线挂相同处理函数
  msgNav.addEventListener("pointerover", (e) => {
    const bar = (e.target as HTMLElement).closest(".msg-nav-seg")
    if (bar && msgNav.contains(bar)) {
      const seg = segs.find((s) => s.bar === bar)
      if (seg) showTooltip(seg)
    }
  })
  msgNav.addEventListener("pointerout", (e) => {
    const bar = (e.target as HTMLElement).closest(".msg-nav-seg")
    if (bar && msgNav.contains(bar)) hideTooltip()
  })
  msgNav.addEventListener("pointermove", (e) => {
    if (gesture.isDragging()) return
    const bar = (e.target as HTMLElement).closest(".msg-nav-seg")
    if (bar && msgNav.contains(bar)) positionTooltip(bar as HTMLElement)
  })
  // 键盘：↑/↓ 切换 focus 条，Enter 跳到当前 focus 条
  msgNav.addEventListener("keydown", (e) => {
    if (!segs.length) return
    const current = segs.findIndex((s) => s.bar === document.activeElement)
    if (e.key === "ArrowDown" || e.key === "ArrowRight") {
      e.preventDefault()
      // 焦点不在任何条上（current=-1）时定位到第一条（0），而非 Math.max(0,current)+1 跳过第一条
      const next = Math.min(segs.length - 1, (current < 0 ? -1 : current) + 1)
      segs[next].bar.focus()
      showTooltip(segs[next])
    } else if (e.key === "ArrowUp" || e.key === "ArrowLeft") {
      e.preventDefault()
      const next = Math.max(0, Math.max(0, current) - 1)
      segs[next].bar.focus()
      showTooltip(segs[next])
    } else if (e.key === "Home") {
      e.preventDefault()
      segs[0].bar.focus()
      showTooltip(segs[0])
    } else if (e.key === "End") {
      e.preventDefault()
      segs[segs.length - 1].bar.focus()
      showTooltip(segs[segs.length - 1])
    } else if (e.key === "Enter" || e.key === " ") {
      e.preventDefault()
      if (current >= 0) jumpToIdx(current)
    } else if (e.key === "Escape") {
      hideTooltip()
    }
  })
}

/** 初始化导航：滚动监听 + 拖动 + ResizeObserver 重算。 */
export function bindMsgNav() {
  msgNav.addEventListener("pointerdown", onPointerDown)
  msgNav.addEventListener("pointermove", onPointerMove)
  msgNav.addEventListener("pointerup", onPointerUp)
  msgNav.addEventListener("pointercancel", onPointerCancel)
  msgNav.addEventListener("scroll", onScroll) // 自带滚动条时同步活动条
  // 短横线命中带（::before 扩展成 40×18 连续竖带）悬停时滚轮转发给消息列：
  // msg-nav 是消息列的兄弟元素、不在其滚动链上，默认滚轮在此无任何滚动目标
  // （「滚轮失灵」根因）；上滚同步解除粘底跟随——与消息列自身 wheel 监听同语义，
  // 否则流式静默窗口会把手动落位归因为内部动作而拽回底部。
  msgNav.addEventListener(
    "wheel",
    (e) => {
      const ev = e as WheelEvent
      const el = scrollEl()
      let dy = ev.deltaY
      if (ev.deltaMode === 1) dy *= 16 // 行
      else if (ev.deltaMode === 2) dy *= el.clientHeight // 页
      if (!dy) return
      if (dy < 0) stopFollowing()
      el.scrollTop += dy
    },
    { passive: true },
  )
  // 容器尺寸 / 消息内容变化时重算位置（导航按钮自身尺寸与窗口缩放与会话无关，全局观察）
  const ro = typeof ResizeObserver !== "undefined" ? new ResizeObserver(() => updateMsgNav()) : null
  if (ro) ro.observe(msgNav)
  else window.addEventListener("resize", updateMsgNav)
  // 消息增删 / 流式内容更新 → **只重排位置**（不再从 DOM 反推段表）。
  // 段表的登记由 pane 的完整消息清单驱动（`onPaneMessages` → `syncMsgNav`）：DOM 计数器
  // 无法分辨“用户输入”与“子会话过程区里的 user 消息”，也不该成为数据源。
  const mo = new MutationObserver(() => updateMsgNav())
  // 滚动 / 尺寸 / 内容三类监听都是**容器级**的：按活动 pane 重绑（切会话即换容器）
  let bound: HTMLElement | null = null
  const bindContainer = (el: HTMLElement | null) => {
    if (bound === el || !el) return
    if (bound) {
      bound.removeEventListener("scroll", onScroll)
      ro?.unobserve(bound)
      mo.disconnect()
    }
    bound = el
    el.addEventListener("scroll", onScroll, { passive: true })
    ro?.observe(el)
    mo.observe(el, { childList: true, subtree: true, characterData: true })
  }
  bindContainer(scrollEl())
  // 段表的两个触发点（见文件头「段表的归属」）：
  //  ① 切到某会话（含草稿页置空）——清单换了一份；
  //  ② 活动会话的清单变了（发送上屏 / 事件回显 / 历史重建）——按新清单重建。
  onPaneActivate((pane) => {
    bindContainer(pane?.container ?? null)
    syncMsgNav()
  })
  onPaneMessages((sessionId) => {
    // 后台会话的清单变化与本导航列无关（导航只服务当前视图）
    if (activePane()?.sessionId !== sessionId) return
    syncMsgNav()
  })
  bindBars()
  syncMsgNav()
}
