/**
 * 主题面板（header 🎨 下拉）——主题引擎见 `theme-core.ts`。
 *
 * 引擎与面板分离的原因：主界面与文件工作台是两个独立入口（`/` 与 `/files`），
 * 但主题是**用户级偏好**、必须完全一致，所以解析/生效逻辑只有一份（theme-core），
 * 本模块只负责把它渲染成界面，并**原样转出**引擎的全部导出（既有调用点无需改动）。
 */

import { input, isCoarsePointer, themeBtn, themePop } from "./state"
import { tip } from "./ui"
import { nextScopeId, popKeyScope, pushKeyScope } from "./keymap"
import { THEMES, setTheme, themeOptionSetsOf, type ThemeOptionSet } from "./theme-core"

export * from "./theme-core"

/* ---------- 主题面板（header 🎨 下拉） ---------- */

function syncThemePop() {
  const active = document.documentElement.dataset.theme
  for (const opt of themePop.querySelectorAll<HTMLButtonElement>(".theme-opt")) {
    opt.classList.toggle("active", opt.dataset.themeId === active)
  }
  // 二次选择：每个维度各自问自己的 resolve（维度声明里带着选中态的真值源，
  // 不在面板里硬编码「哪个主题有哪些选项」）
  for (const btn of themePop.querySelectorAll<HTMLButtonElement>(".theme-opt-sub [data-opt-value]")) {
    const setId = btn.dataset.optSet
    const dim = setId ? renderedOptionSets.get(setId) : undefined
    if (!dim) continue
    btn.classList.toggle("active", btn.dataset.optValue === dim.resolve())
  }
}

/** 本次渲染的维度声明（setId → 声明），供 syncThemePop 回查选中态。 */
const renderedOptionSets = new Map<string, ThemeOptionSet>()

/**
 * 把一个「二次选择维度」渲染成一行小色块（`ThemeOptionSet`，见 theme-core）。
 *
 * 通用点：面板不知道哪个主题有哪种二次选择——主题表自己声 `options`（维度 id），这里只按声明渲染；
 * 新增带二次选择的主题（内置或二开）只需在表里加维度 id 并注册，面板代码不用动。
 *
 * **点击 = 选这一项 + 切到该主题**：色块是属于该主题的一项子选择，点它的意图就是「我要这个主题的这个形态」；
 * 若只改选项不切主题（旧行为），用户在「默认」下的黑白里点一下，界面毫无变化（主题还停在别的主题），
 * 看起来就像没反应。切主题由调用方传入（`applyTheme`），维度声明本身只管自己的值。
 */
function renderOptionSet(dim: ThemeOptionSet, applyTheme: () => Promise<void>): HTMLElement {
  renderedOptionSets.set(dim.id, dim)
  const row = document.createElement("div")
  row.className = "theme-opt-sub"
  row.dataset.optSet = dim.id
  // 先选选项、再切主题：选项值同步生效，主题切换异步（拉 CSS、跑切换动画）不阻塞勾选反馈
  const choose = (value: string | null) => {
    dim.set(value)
    void applyTheme().then(syncThemePop)
  }
  for (const s of dim.items) {
    const b = document.createElement("button")
    b.type = "button"
    b.className = "accent-opt"
    b.dataset.optSet = dim.id
    b.dataset.optValue = s.id
    b.setAttribute("aria-label", `${dim.label}：${s.label}`)
    tip(b, s.desc ? `${s.label} · ${s.desc}` : s.label)
    b.style.setProperty("--swatch", s.swatch)
    b.onclick = (e) => {
      e.stopPropagation() // 不冒泡到列表项（那会走另一套“切主题 + 关面板”路径，重复触发）
      choose(s.id)
    }
    row.appendChild(b)
  }
  const reset = document.createElement("button")
  reset.type = "button"
  reset.className = "accent-reset"
  tip(reset, dim.resetTip)
  reset.textContent = "↺"
  reset.onclick = (e) => {
    e.stopPropagation()
    choose(null)
  }
  row.appendChild(reset)
  return row
}

function renderThemePop() {
  themePop.innerHTML = ""
  renderedOptionSets.clear()

  // 主题分组（无 group 的主题为独立项：不归属任何分组、无分组标题）
  let lastGroup: string | null = null
  for (const t of THEMES) {
    const g = t.group ?? null
    if (g !== lastGroup) {
      lastGroup = g
      if (g) {
        const label = document.createElement("div")
        label.className = "theme-section-label"
        label.textContent = g
        themePop.appendChild(label)
      }
    }
    /* 带二次选择的主题包一层壳：外层是列表项壳，内层是选项按钮，二次选择的小色块也在壳里——
     * 归属明确（它属于这一项）且不额外占行（不再悬在列表上方自成一行）。
     * 有无二次选择完全由主题表声明的 `options`（维度 id 列表）决定，不在这里枚举主题 id。 */
    const dims = themeOptionSetsOf(t)
    const shell = dims.length ? document.createElement("div") : null
    if (shell) {
      shell.className = "theme-opt-shell"
      themePop.appendChild(shell)
    }
    const opt = document.createElement("button")
    opt.type = "button"
    opt.className = "theme-opt"
    opt.dataset.themeId = t.id
    const swatch = document.createElement("span")
    swatch.className = "swatch"
    swatch.style.background = t.swatch
    // 名称与说明同行（.t-text 是一行 flex）：说明单独成行时每项多 16px，整表会顶出视口
    const labels = document.createElement("span")
    labels.className = "t-text"
    labels.append(Object.assign(document.createElement("span"), { className: "t-label", textContent: t.label }))
    if (t.desc) labels.append(Object.assign(document.createElement("span"), { className: "t-desc", textContent: t.desc }))
    opt.append(swatch, labels)
    opt.onclick = async () => {
      await setTheme(t.id)
      themePop.hidden = true
      themeBtn.setAttribute("aria-expanded", "false")
      input?.focus()
    }
    if (shell) {
      shell.appendChild(opt)
      // 二次选择的点击顺带切到本主题（用户点色块的意图 = 「要这个主题的这个形态」）
      for (const dim of dims) shell.appendChild(renderOptionSet(dim, () => setTheme(t.id)))
    } else {
      themePop.appendChild(opt)
    }
  }
  syncThemePop()
}

/* 悬浮交互延迟：入口 hover 短延迟展开（扫过轮盘扇区不误弹，同轮盘可调回 0），
   离开入口/面板 250ms 后收起（入口 → 面板间移动空隙不误关，与轮盘 CLOSE_DELAY 一致） */
const POP_OPEN_DELAY = 120
const POP_CLOSE_DELAY = 250

export function bindThemePop() {
  renderThemePop()
  let openTimer: number | null = null
  let closeTimer: number | null = null
  const cancelOpen = () => {
    if (openTimer) {
      clearTimeout(openTimer)
      openTimer = null
    }
  }
  const cancelClose = () => {
    if (closeTimer) {
      clearTimeout(closeTimer)
      closeTimer = null
    }
  }
  let popScope: string | null = null
  const closePop = () => {
    cancelOpen()
    cancelClose()
    if (popScope) {
      popKeyScope(popScope)
      popScope = null
    }
    themePop.hidden = true
    themeBtn.setAttribute("aria-expanded", "false")
  }
  const openPop = () => {
    cancelClose()
    if (!themePop.hidden) return
    renderThemePop() // 每次打开重渲染：人民币配色分组随当前主题显示/隐藏
    themePop.hidden = false
    themeBtn.setAttribute("aria-expanded", "true")
    positionPop()
    popScope = nextScopeId("main.themePop")
    pushKeyScope({
      id: popScope,
      bindings: [{ id: "main.themePop.esc", keys: "Esc", label: "收起主题面板", group: "main.overlay", run: () => closePop() }],
    })
  }
  // 面板跟随按钮弹出（按钮可能位于标题栏轮盘等右侧位置）：
  // 面板右缘对齐按钮右缘并钳制在视口内（左对齐会让 252px 面板右侧出界）；
  // 按钮下方空间足够则向下展开，否则向上展开
  /**
   * 面板定位。
   *
   * **锚点是标题栏底部，不是按钮矩形**：`theme-btn` 被轮盘（`wheel.ts`）收进扇区后，
   * 收起态它的 `getBoundingClientRect()` 是“缩到圆心外”的坐标（实测 top=730 / bottom=742，
   * 而视口只有 720）——拿它算就会得到 spaceBelow=−22、面板“向上展开”并卡在 211px 处，
   * 底部还会越视口 2px（算出的 maxHeight 用的是按钮 top，与面板真正的起点无关）。
   * 面板属于标题栏下拉，锚定 header 恒稳，与按钮此刻是否被轮盘隐藏无关。
   * 水平仍按按钮右缘对齐（它在轮盘里也指向标题栏右侧），钳制在视口内。
   */
  const positionPop = () => {
    const r = themeBtn.getBoundingClientRect()
    const w = themePop.offsetWidth
    const VIEW_PAD = 8
    // 水平：按钮右缘对齐（不可靠时回落到视口右侧）；垂直：从 header 底部向下展开
    const anchorRight = Number.isFinite(r.right) && r.right > 0 ? r.right : window.innerWidth - VIEW_PAD
    themePop.style.left = `${Math.max(VIEW_PAD, Math.min(anchorRight - w, window.innerWidth - w - VIEW_PAD))}px`
    themePop.style.right = "auto"
    const header = document.querySelector("header")
    const headerBottom = header ? header.getBoundingClientRect().bottom : 0
    const top = Math.max(VIEW_PAD, headerBottom + VIEW_PAD)
    themePop.style.top = `${top}px`
    themePop.style.bottom = "auto"
    // 高度上限同时受**视口底边**约束（不能用按钮矩形算：它可能已被轮盘隐藏、坐标为负值）
    themePop.style.maxHeight = `${Math.max(200, window.innerHeight - top - VIEW_PAD)}px`
  }
  const scheduleOpen = () => {
    if (isCoarsePointer()) return // 触屏走点按开合，hover 时序只在细指针下生效
    cancelClose()
    if (!themePop.hidden || openTimer) return
    openTimer = window.setTimeout(() => {
      openTimer = null
      openPop()
    }, POP_OPEN_DELAY)
  }
  const scheduleClose = () => {
    if (isCoarsePointer()) return
    cancelOpen()
    if (themePop.hidden || closeTimer) return
    closeTimer = window.setTimeout(() => {
      closeTimer = null
      closePop()
    }, POP_CLOSE_DELAY)
  }
  // 悬浮自动展开：入口/面板互为保持区，两者都离开才收起
  themeBtn.addEventListener("pointerenter", scheduleOpen)
  themeBtn.addEventListener("pointerleave", scheduleClose)
  themePop.addEventListener("pointerenter", cancelClose)
  themePop.addEventListener("pointerleave", scheduleClose)
  // 键盘可达：焦点进入入口即展开；焦点离开入口+面板之外收起
  themeBtn.addEventListener("focusin", openPop)
  themePop.addEventListener("focusin", cancelClose)
  const onfocusout = (e: FocusEvent) => {
    const to = e.relatedTarget as Node | null
    if (to && (themeBtn.contains(to) || themePop.contains(to))) return
    closePop()
  }
  themeBtn.addEventListener("focusout", onfocusout)
  themePop.addEventListener("focusout", onfocusout)
  // 点击：细指针下 hover 已展开，点击只补展开（不误关）；
  // 触屏没有 hover，入口**点一下展开、再点一下收起**——否则触摸后紧跟的 pointerleave
  // 会让面板展开 250ms 后又自己收起（表现为「手机上主题按钮点了没反应」）
  themeBtn.onclick = () => {
    if (isCoarsePointer()) {
      if (themePop.hidden) openPop()
      else closePop()
      return
    }
    openPop()
  }
  // 外点 / resize 收起（Esc 见 openPop 里的作用域绑定：只关最上层浮层）
  document.addEventListener("pointerdown", (e) => {
    if (!themePop.hidden && !themePop.contains(e.target as Node) && !themeBtn.contains(e.target as Node)) closePop()
  })
  window.addEventListener("resize", closePop)
}
