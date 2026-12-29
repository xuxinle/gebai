/**
 * 会话列表（侧栏）宽度可拖：右缘拖条 + 双击复位 + 键盘微调，宽度按用户记忆（localStorage）。
 *
 * ## 为什么是"拖条"而不是"可拖的整栏"
 * 侧栏是 `#app` 网格的第一列（`grid-template-columns: var(--sidebar-w) 1fr`），宽度只有一个真相：
 * CSS 变量 `--sidebar-w`。所以拖动的全部工作就是**改写这一个变量**——不做内联 width、不碰网格定义，
 * 折叠（`.sidebar-collapsed`）、窄屏抽屉（`min(var(--sidebar-w), 78vw)`）、嵌入裁剪
 * （`data-embed-sidebar="none"` 归零）都自动跟着变。
 *
 * ## 三条边界
 * - **窄屏（≤860px）不提供拖动**：那时侧栏是滑出抽屉（固定定位、宽度取 `78vw` 上限），
 *   拖条在触屏上还会和"滑动手势"抢事件，收益为零。
 * - **嵌入态不写内联变量**：`data-embed-sidebar="none"` 靠样式表把 `--sidebar-w` 归零，
 *   内联变量会盖过它（特异性最高）——嵌入方要求收起侧栏时必须真的收起。
 * - **窗口变窄时重新夹取、但不改用户记忆**：夹取后的宽度只是当下的"可用值"，
 *   记忆里保留用户拖出的原始宽度，窗口变宽后自动还原。
 */

import {
  clampSidebarWidth,
  normalizeSidebarWidth,
  sidebarWidthByKey,
  sidebarWidthFromPointer,
  SIDEBAR_MAX_W,
  SIDEBAR_MIN_W,
  SIDEBAR_W_KEY,
} from "./sidebar-resize-core"

/** 窄屏断点（与 `base.css` 的 `@media (max-width: 860px)` 同值：那一档侧栏是滑出抽屉）。 */
const NARROW_QUERY = "(max-width: 860px)"

/** 宽度变量的宿主：`:root`（base.css 的 `--sidebar-w` 定义在 `:root`，内联覆盖它）。 */
function readPreferred(): number | null {
  try {
    return normalizeSidebarWidth(localStorage.getItem(SIDEBAR_W_KEY))
  } catch {
    return null // 隐私模式/存储禁用：退回缺省宽度
  }
}

function writePreferred(w: number | null): void {
  try {
    if (w === null) localStorage.removeItem(SIDEBAR_W_KEY)
    else localStorage.setItem(SIDEBAR_W_KEY, String(w))
  } catch {
    /* 存不下就只在本次会话内生效 */
  }
}

export function bindSidebarResize(): void {
  const aside = document.getElementById("sessions")
  const resizer = document.getElementById("sidebar-resizer")
  if (!aside || !resizer) return
  const root = document.documentElement
  const narrow = () => window.matchMedia(NARROW_QUERY).matches
  /** 用户记忆的宽度（null = 没拖过，用 CSS 缺省 264px）。 */
  let preferred = readPreferred()
  /** 本次按下是否处于拖动中（pointerup/pointercancel/blur 都要收尾，见 onUp）。 */
  let dragging = false

  const appliedWidth = (): number =>
    preferred === null ? Math.round(aside.getBoundingClientRect().width) : clampSidebarWidth(preferred, window.innerWidth)

  const syncAria = (): void => {
    resizer.setAttribute("aria-valuenow", String(appliedWidth()))
    resizer.setAttribute("aria-valuemin", String(SIDEBAR_MIN_W))
    resizer.setAttribute("aria-valuemax", String(SIDEBAR_MAX_W))
  }

  /** 把"用户记忆的宽度"落到 CSS 变量上。
   *  - 窄屏（滑出抽屉）**不写**：抽屉宽度由 CSS 取 `min(--sidebar-w, 78vw)`，
   *    用户的宽屏记忆（可能 200px）会把抽屉压成一条——记忆留着，回到宽屏自动还原；
   *  - 嵌入态收起侧栏（`data-embed-sidebar="none"`）照写：embed.css 的归零声明带 `!important`，
   *    优先级高于内联变量，嵌入方要求收起时就一定收起，不需要本模块分叉。 */
  const apply = (): void => {
    if (preferred === null || narrow()) root.style.removeProperty("--sidebar-w")
    else root.style.setProperty("--sidebar-w", `${clampSidebarWidth(preferred, window.innerWidth)}px`)
    syncAria()
  }

  const setPreferred = (w: number): void => {
    preferred = clampSidebarWidth(w, window.innerWidth)
    apply()
  }

  /*
   * 拖动收尾必须挂在**三处**：拖条自身的 pointerup/pointercancel（正常路径）、window 的捕获阶段
   * （指针被别的元素捕获或在窗口外松开时拖条收不到）、window 的 blur（Alt+Tab 切走时不会有 pointerup）。
   * 不齐就会出现"粘住"：手松开了，侧栏还跟着鼠标走。
   */
  const onUp = (): void => {
    if (!dragging) return
    dragging = false
    resizer.classList.remove("dragging")
    document.body.classList.remove("sidebar-resizing")
    writePreferred(preferred)
  }

  resizer.addEventListener("pointerdown", (e) => {
    if (narrow() || e.button !== 0) return
    e.preventDefault()
    dragging = true
    resizer.classList.add("dragging")
    document.body.classList.add("sidebar-resizing")
    // 指针捕获让拖动期间的 move/up 全落到拖条上（指针移出拖条、跑到会话区上也不会丢）；
    // 不支持或 pointerId 已失效时忽略——window 上的捕获阶段监听仍是收尾兜底
    try {
      resizer.setPointerCapture(e.pointerId)
    } catch {
      /* 合成事件/已失效指针：按未捕获处理 */
    }
  })
  resizer.addEventListener("pointermove", (e) => {
    if (!dragging) return
    // 侧栏贴窗口左缘，但主题可能给它留外边距（如 cny 的 `margin: 6px 0 6px 6px`），故按左缘换算
    setPreferred(sidebarWidthFromPointer(e.clientX, aside.getBoundingClientRect().left))
  })
  resizer.addEventListener("pointerup", onUp)
  resizer.addEventListener("pointercancel", onUp)
  window.addEventListener("pointerup", onUp, true)
  window.addEventListener("blur", onUp)

  // 双击：忘掉记忆、回到 CSS 缺省宽度（与分屏分隔条同一套手势，见 files-split.ts）
  resizer.addEventListener("dblclick", () => {
    preferred = null
    writePreferred(null)
    apply()
  })

  // 键盘：拖条可聚焦（role=separator），←/→ 微调一步；Home 回到缺省
  resizer.addEventListener("keydown", (e) => {
    if (narrow()) return
    if (e.key === "Home") {
      e.preventDefault()
      preferred = null
      writePreferred(null)
      apply()
      return
    }
    const next = sidebarWidthByKey(appliedWidth(), e.key)
    if (next === null) return
    e.preventDefault()
    setPreferred(next)
    writePreferred(preferred)
  })

  // 窗口尺寸变化：宽↔窄切换要重算（窄屏撤掉内联宽度让抽屉回到 78vw 上限，回宽屏再还原记忆）
  window.addEventListener("resize", apply)

  apply()
}
