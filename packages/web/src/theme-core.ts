/**
 * 主题引擎（核心）：多套 UI 风格的定义 / 解析 / 按需加载 / 持久化 / 生效。
 *
 * 与 `theme.ts` 的分工：本模块**刻意不依赖任何界面模块**（不 import ./state 之类），
 * 因此主界面（`/`）与文件工作台（独立入口 `/files`）可以共用同一套主题逻辑。
 * 主题是**用户级偏好**（localStorage `gebai.ui.style`），两个页面必须完全一致——
 * 否则从主界面切到工作台会换一套配色；`theme.ts` 只在其上叠加「🎨 主题面板」界面。
 *
 * 风格优先级（高 → 低）：
 *   1. 用户本次会话手动选择（setTheme）
 *   2. URL 参数 `?gb_style=<id>`（宿主 / iframe 注入，如业务系统嵌入）
 *   3. 用户级持久化（localStorage `gebai.ui.style`）
 *   4. 全局默认（服务端注入 `window.__GEBAI_UI_STYLE__`，来自 `GEBAI_UI_STYLE`）
 *   5. 内置默认 `acrylic`
 *
 * **主题表可扩展**：`THEMES` 是运行时可变的注册表（内置 10 套在前，二开域主题经
 * `registerCustomThemes` 追加），因此「界面里能选的主题」与「`GEBAI_UI_STYLE` 能指定的主题」
 * 不必是同一份硬编码清单——部署方在二开域声明主题即可用环境变量设为全局默认。
 *
 * **文件工作台（`/files`）不读 URL 上的主题参数**（`initTheme({ urlPrefs: false })`）：它靠
 * localStorage 与主界面共享同一份用户级偏好（另加跨标签页 `storage` 同步），URL 上既不带、
 * 也不覆盖主题——否则一个带旧参数的链接就能把两页拆成两套配色。宿主定制仍可用 `?gb_vars`（主界面）。
 *
 * 主题切换走 View Transitions API（Chrome 111+ / Edge / Safari 18+ / Firefox 128+），
 * 在不支持时回退为渐变覆盖层扫描动画，保证"丝滑"观感。
 *
 * 自定义品牌化覆盖：URL 参数 `?gb_vars=--accent:%236366f1,--radius-md:8px`
 * 以逗号分隔的 `--变量:值` 列表，设置到根元素内联样式（优先级最高）。
 *
 * 强调色由各主题自行定义（主题视觉灵魂的一部分），不提供通用覆盖。
 */

import { appPath } from "@gebai/sdk"
import { luminance, normalizeColor } from "./diagram-theme"

/** 主题条目：面板上的一行（色块 + 名称 + 说明），`group` 决定归入哪个分组标题下。 */
export interface ThemeEntry {
  id: string
  label: string
  desc?: string
  swatch: string
  /** 分组标题（同名连续条目归一组）；不填则该主题独立成项、不带分组标题。 */
  group?: string
  /**
   * 该主题的**二次选择维度**（如默认主题的黑白、人民币主题的面额）——填 `ThemeOptionSet.id`，
   * 维度定义经 `registerThemeOptionSet` 注册（面板渲染时按 id 查表）。
   * 为何不直接嵌对象：维度声明依赖 `CNY_SCHEMES` / `ACRYLIC_LT_MODES` 与各 setter，
   * 它们都声明在主题表之后（主题表必须最前：THEMES / isTheme 的初始化就要用它），
   * 直接引用会撞 TDZ。存 id 就不需要指针，注册在模块末尾补上。
   * 未注册的 id 在面板里直接跳过（不报错）。
   */
  options?: readonly string[]
  /**
   * 该主题的**变体**（亮/暗等同一主题的不同明暗档）——内联定义，不需要预先注册。
   *
   * 与 `options` 的分工：`options` 引用内置维度（acrylic 黑白 / cny 面额，它们各自带历史
   * 持久化键与 URL 参数）；`variants` 是二开主题自带的档位声明，取值与应用由框架统一负责
   * （键 `gebai.ui.variant.<主题 id>`、根元素 `data-variant`），二开配置里写一份就行。
   *
   * 第一项为默认档（也可用 `defaultVariant` 指定）。未声明即无档位：面板不渲染该行、
   * 根元素不带 `data-variant`。
   */
  variants?: readonly ThemeVariant[]
  /** 默认变体 id（缺省取 `variants[0].id`；不在 variants 内则视为未设置）。 */
  defaultVariant?: string
}

/** 主题变体（同一主题的明暗档等）：面板上一行色块，点一下即切该档并切到本主题。 */
export interface ThemeVariant {
  id: string
  label: string
  desc?: string
  swatch: string
}

/** 二次选择维度：一组互斥的单选项（点一下即生效，不改主题本身）。 */
export interface ThemeOptionSet {
  /** 维度 id（仅用于区分，不参与持久化键——持久化由 `set`/`resolve` 自己决定）。 */
  id: string
  /** 维度名（只用在对候选项无障碍名称的补全与测试识别）。 */
  label: string
  /** 候选项：`swatch` 为色块背景（渐变串或色值），`label`/`desc` 进悬浮提示。 */
  items: readonly { id: string; label: string; desc?: string; swatch: string }[]
  /** 当前选中的项 id（未选择时返回默认项 id）。 */
  resolve: () => string
  /** 选中项（null = 重置为默认）。 */
  set: (id: string | null) => void
  /** 重置按钮的悬浮提示。 */
  resetTip: string
}

/**
 * 主题 id 的合法形态：小写字母/数字开头，其后小写字母、数字、连字符，最长 32 字符。
 *
 * 不只是命名风格——**主题 id 会拼进按需加载的 CSS 路径**（`themes/<id>.css`）并被服务端
 * `GEBAI_UI_STYLE` 白名单接收，放宽后 `.`/`/` 就能穿越到别的资源。二开主题注册时按此校验，
 * 服务端对非内置 id 用同一形态判断，两处口径一致。
 */
export const THEME_ID_RE = /^[a-z0-9][a-z0-9-]{0,31}$/

export function isThemeIdShape(v: unknown): v is string {
  return typeof v === "string" && THEME_ID_RE.test(v)
}

/** 内置风格表（随二进制分发，不可增删）。二开域主题追加在其后，见 `registerCustomThemes`。 */
export const BUILTIN_THEMES: readonly ThemeEntry[] = [
  { id: "acrylic", label: "默认", swatch: "#0c0c0e", options: ["acrylic-lt"] }, // 不归属任何分组，独立显示于列表顶部
  { id: "matrix", label: "矩阵", desc: "终端绿", swatch: "#00ff41", group: "科技风" },
  { id: "tokyo-night", label: "东京夜", desc: "紫蓝夜空", swatch: "#7aa2f7", group: "科技风" },
  { id: "cyberpunk", label: "赛博", desc: "霓虹朋克", swatch: "#ff2d78", group: "科技风" },
  { id: "synthwave", label: "浪潮", desc: "霓虹日落", swatch: "#ff6ec7", group: "科技风" },
  { id: "aether", label: "以太", desc: "光之玻璃", swatch: "linear-gradient(135deg, #06b6d4, #8b5cf6, #ec4899)", group: "氛围风" },
  { id: "aurora", label: "极光", desc: "青绿紫", swatch: "#2dd4bf", group: "氛围风" },
  { id: "ink", label: "水墨", desc: "宣纸墨韵", swatch: "linear-gradient(135deg, #f6f1e7, #cfc6b2)", group: "氛围风" },
  { id: "cny", label: "人民币", desc: "中国红", swatch: "linear-gradient(135deg, #d92d3a, #e8a33d)", group: "特色", options: ["cny-scheme"] },
  { id: "qinhan", label: "秦汉", desc: "玄朱鎏金", swatch: "linear-gradient(135deg, #171009, #b2452f 55%, #d0a13f)", group: "特色" },
]

/* 主题的二次选择维度注册表（`ThemeEntry.options` 存 id，这里存定义）。
 *
 * 为何是注册表而不是把对象直接塞进主题表：维度声明依赖 `CNY_SCHEMES` / `ACRYLIC_LT_MODES` 与
 * 各 setter，它们都声明在主题表**之后**（主题表必须最前：`THEMES`/`isTheme` 初始化就要用它）。
 * 存 id → 消除前向引用，注册在模块末尾补上（见文件末的 registerThemeOptionSet 调用）。
 * 二开主题在 `registerCustomThemes` 里同样可以引用已注册的维度。 */
const optionSets = new Map<string, ThemeOptionSet>()

/** 注册一个二次选择维度（按 id 幂等覆盖：后注册的覆盖前一个，便于二开重定义）。 */
export function registerThemeOptionSet(set: ThemeOptionSet): void {
  optionSets.set(set.id, set)
}

/** 按 id 取维度声明（未注册返回 undefined，面板渲染时跳过）。 */
export function getThemeOptionSet(id: string): ThemeOptionSet | undefined {
  return optionSets.get(id)
}

/** 某主题实际可用的二次选择维度（声明了但未注册的 id 会被滤掉）。 */
export function themeOptionSetsOf(entry: ThemeEntry): ThemeOptionSet[] {
  const out: ThemeOptionSet[] = []
  for (const id of entry.options ?? []) {
    const s = optionSets.get(id)
    if (s) out.push(s)
  }
  return out
}

/** 默认主题的二次选择：黑白。 */
export const ACRYLIC_LT_OPTION: ThemeOptionSet = {
  id: "acrylic-lt",
  label: "黑白",
  get items() {
    return ACRYLIC_LT_MODES.map((m) => ({ id: m.id as string, label: m.label, desc: m.desc, swatch: m.swatch }))
  },
  resolve: () => resolveAcrylicLt() ?? "dark",
  set: (id) => setAcrylicLt(id as AcrylicLtId | null),
  resetTip: "重置为默认暗色",
}

/** 人民币主题的二次选择：面额配色。 */
export const CNY_SCHEME_OPTION: ThemeOptionSet = {
  id: "cny-scheme",
  label: "面额",
  get items() {
    return CNY_SCHEMES.map((m) => ({ id: m.id as string, label: m.label, desc: m.desc, swatch: m.grad }))
  },
  resolve: () => resolveCnyScheme() ?? "100",
  set: (id) => setCnyScheme(id as CnySchemeId | null),
  resetTip: "重置为默认 100 元红",
}

/** 生效主题表（内置 + 已注册的二开主题）。**就地替换数组内容**，让模块级 `THEMES` 引用保持有效。
 *
 * 为什么不是 `const THEMES = [...]` 常量表：主题表既被界面（面板渲染、`isTheme` 校验）读，
 * 也被 `desktopThemeInfo` / 特效引擎之类按 id 查表——二开新增主题若要求「改常量表 + 重新构建」，
 * 二开域就名不副实（迁移 custom/ 到新仓库不该需要改上游源码）。
 */
export const THEMES: ThemeEntry[] = [...BUILTIN_THEMES]

/** 内置主题 id 的字面量联合（`acrylic` | `matrix` | …）。二开主题见 {@link ThemeId}。 */
export type BuiltinThemeId = (typeof BUILTIN_THEMES)[number]["id"]

/** 主题 id：内置字面量，或运行期注册的二开主题 id（此时类型上只能给 `string`）。 */
export type ThemeId = BuiltinThemeId | (string & {})

/** 已注册的二开主题（id → 条目）：`isTheme` 判定与面板渲染都以合并后的 THEMES 为准。 */
const customThemes = new Map<string, ThemeEntry>()

/**
 * 变体声明归一：逐项取 id/label/swatch 三个必填串字段（desc 可选），其余丢弃。
 *
 * id 同样按主题 id 形态收口：它会拼进 `localStorage` 键与根元素 `data-variant` 属性值，
 * 放宽后任何等号/空白都能把持久化键写成别的东西。非法项直接丢，不报错——
 * 配置写错不该让整个主题失效（还有其它档位可用）。
 */
function normalizeVariants(raw: unknown): ThemeVariant[] {
  if (!Array.isArray(raw)) return []
  const out: ThemeVariant[] = []
  const seen = new Set<string>()
  for (const item of raw) {
    if (typeof item !== "object" || item === null || Array.isArray(item)) continue
    const o = item as Record<string, unknown>
    const str = (v: unknown): string => (typeof v === "string" ? v.trim() : "")
    const id = str(o.id)
    const label = str(o.label)
    const swatch = str(o.swatch)
    if (!isThemeIdShape(id) || !label || !swatch || seen.has(id)) continue
    seen.add(id)
    const v: ThemeVariant = { id, label, swatch }
    const desc = str(o.desc)
    if (desc) v.desc = desc
    out.push(v)
  }
  return out
}

/** 主题的默认变体 id（无变体返回 null）：`defaultVariant` 合法则用它，否则取第一项。 */
export function defaultVariantOf(entry: ThemeEntry): string | null {
  const list = entry.variants
  if (!list?.length) return null
  const dv = entry.defaultVariant
  return dv && list.some((v) => v.id === dv) ? dv : list[0]!.id
}

/** 主题变体的持久化键（按主题分别存：亮/暗是同一主题的两档，不能被别的主题覆盖）。 */
function variantKey(themeId: string): string {
  return `gebai.ui.variant.${themeId}`
}

/** 当前主题的变体在内存里的手动覆盖（按主题 id；`"reset"` = 用户显式重置）。 */
const variantOverrides = new Map<string, string | "reset">()

/** 按 id 取主题条目（含二开）；未注册返回 undefined。 */
export function themeEntry(id: string): ThemeEntry | undefined {
  return THEMES.find((t) => t.id === id)
}

/**
 * 解析某主题的生效变体：会话手动选择 → 用户持久化 → 主题声明的默认档。
 *
 * **不提供 URL 参数入口**：歧义大（一个 `gb_variant` 到底给哪个主题的？）且主题面板与
 * 本地存储已经覆盖了真实的定制场景（宿主预置统一口径走 `gebai.config.js` 的 `storage`）。
 */
export function resolveVariant(themeId: string): string | null {
  const entry = themeEntry(themeId)
  if (!entry?.variants?.length) return null
  const dv = defaultVariantOf(entry)
  const ov = variantOverrides.get(themeId)
  if (ov === "reset") return dv
  if (ov && entry.variants.some((v) => v.id === ov)) return ov
  try {
    const saved = localStorage.getItem(variantKey(themeId))
    if (saved && entry.variants.some((v) => v.id === saved)) return saved
  } catch {
    /* 隐私模式等场景忽略 */
  }
  return dv
}

/**
 * 把变体写到根元素的 `data-variant`（主题 CSS 用 `[data-theme="<id>"][data-variant="dark"]` 选择）。
 *
 * 值带主题 id 前缀（`<themeId>:<variantId>`）：切换主题时上一主题的 `data-variant` 必须失效，
 * 而两者共用一个属性——值里带主题 id 就能让旧值自然对不上，不依赖清除时机。
 */
export function applyVariant(themeId: string, variantId: string | null): void {
  const el = document.documentElement
  if (variantId) el.dataset.variant = `${themeId}:${variantId}`
  else delete el.dataset.variant
}

/** 当前根元素上的变体是否属于该主题（CSS 之外偶尔要问「现在是不是暗档」时用）。 */
export function currentVariantOf(themeId: string): string | null {
  const raw = document.documentElement.dataset.variant
  if (!raw) return null
  const sep = raw.indexOf(":")
  if (sep < 0) return null
  return raw.slice(0, sep) === themeId ? raw.slice(sep + 1) : null
}

/** 用户手动切换某主题的变体：立即生效 + 持久化；传 null 表示显式重置为声明的默认档。 */
export function setVariant(themeId: string, variantId: string | null): void {
  const entry = themeEntry(themeId)
  if (!entry?.variants?.length) return
  const valid = variantId && entry.variants.some((v) => v.id === variantId) ? variantId : null
  variantOverrides.set(themeId, valid ?? "reset")
  try {
    if (valid) localStorage.setItem(variantKey(themeId), valid)
    else localStorage.removeItem(variantKey(themeId))
  } catch {
    /* ignore */
  }
  // 只有当该主题正在生效时才动根元素：给非当前主题设档位不应改变当前观感
  if (document.documentElement.dataset.theme === themeId) {
    applyVariant(themeId, valid ?? defaultVariantOf(entry))
    notifyThemeChange()
  }
}

/**
 * 注册二开域主题（幂等）：同 id 覆盖已有条目（含内置同名——二开域覆盖语义），位置保持首次出现处。
 *
 * **只登记元数据**，不加载 CSS：主题样式按 id 从产物根 `themes/<id>.css` 按需取（内置主题在
 * 构建期由 vite 打进 `assets/`，二开主题由同一 vite 插件把 `custom/web/themes/*.css` 复制到产物根
 * `themes/`），因此注册是纯同步、零网络请求的动作，可在页面初始化最早期调用。
 *
 * 非法 id 与残缺条目一律丢弃（返回实际注册的 id 列表）——二开配置写错不该让页面不可用；
 * 这条约束也是「主题 id 会拼进 CSS 路径」的安全边界。
 */
export function registerCustomThemes(entries: readonly unknown[] | undefined | null): string[] {
  if (!entries || !Array.isArray(entries)) return []
  const added: string[] = []
  for (const raw of entries) {
    if (typeof raw !== "object" || raw === null) continue
    const o = raw as Record<string, unknown>
    const id = typeof o.id === "string" ? o.id.trim() : ""
    const label = typeof o.label === "string" ? o.label.trim() : ""
    const swatch = typeof o.swatch === "string" ? o.swatch.trim() : ""
    if (!isThemeIdShape(id) || !label || !swatch) continue
    const entry: ThemeEntry = { id, label, swatch }
    if (typeof o.desc === "string" && o.desc.trim()) entry.desc = o.desc.trim()
    if (typeof o.group === "string" && o.group.trim()) entry.group = o.group.trim()
    // 二次选择维度（维度 id 列表）：二开主题同样可用已注册的维度（如复现黑白/面额）
    if (Array.isArray(o.options)) {
      const ids = o.options.filter((x): x is string => typeof x === "string" && !!x.trim()).map((x) => x.trim())
      if (ids.length) entry.options = ids
    }
    // 变体档位（亮/暗等）：内联定义，无需预先注册（二开配置是纯浏览器脚本，无法调注册 API）
    const variants = normalizeVariants(o.variants)
    if (variants.length) {
      entry.variants = variants
      const dv = typeof o.defaultVariant === "string" ? o.defaultVariant.trim() : ""
      if (dv && variants.some((v) => v.id === dv)) entry.defaultVariant = dv
    }
    customThemes.set(id, entry)
    const at = THEMES.findIndex((t) => t.id === id)
    if (at >= 0) THEMES[at] = entry
    else THEMES.push(entry)
    added.push(id)
  }
  return added
}

/** 是否为内置主题（内置表里有这一项；二开主题即便与内置同名也算覆盖后的二开条目）。 */
export function isBuiltinTheme(id: string): boolean {
  return BUILTIN_THEMES.some((t) => t.id === id)
}

/** 人民币主题面额配色（第五套人民币纸币主色），仅主题为 cny 时生效；null = 默认 100 元红 */
export const CNY_SCHEMES = [
  { id: "100", label: "100 元", desc: "中国红", base: "#d92d3a", grad: "linear-gradient(135deg, #9f1239, #d92d3a 55%, #e8a33d)" },
  { id: "50", label: "50 元", desc: "翠绿", base: "#2f9e5d", grad: "linear-gradient(135deg, #14532d, #2f9e5d 55%, #e0c34c)" },
  { id: "20", label: "20 元", desc: "赭棕", base: "#be6e1c", grad: "linear-gradient(135deg, #78350f, #be6e1c 55%, #e8b44a)" },
  { id: "10", label: "10 元", desc: "蓝黑", base: "#2d54af", grad: "linear-gradient(135deg, #172554, #2d54af 55%, #d8c36a)" },
  { id: "5", label: "5 元", desc: "绛紫", base: "#7c4ad6", grad: "linear-gradient(135deg, #4c1d95, #7c4ad6 55%, #e0c34c)" },
  { id: "1", label: "1 元", desc: "橄榄绿", base: "#5f803c", grad: "linear-gradient(135deg, #365314, #5f803c 55%, #e0c34c)" },
] as const

export type CnySchemeId = (typeof CNY_SCHEMES)[number]["id"]

/** 默认主题（acrylic）黑白切换（根元素 data-acrylic-lt），仅主题为 acrylic 时生效；null = 暗（默认） */
export const ACRYLIC_LT_MODES = [
  { id: "dark", label: "暗", desc: "黑色（默认）", swatch: "linear-gradient(135deg, #0c0c0e, #26262e)" },
  { id: "light", label: "亮", desc: "白色", swatch: "linear-gradient(135deg, #f4f4f8, #c6c6d0)" },
] as const

export type AcrylicLtId = (typeof ACRYLIC_LT_MODES)[number]["id"]

const STYLE_KEY = "gebai.ui.style"
const SCHEME_KEY = "gebai.ui.cnyScheme"
const ACRYLIC_LT_KEY = "gebai.ui.acrylicLt"
const GLOBAL_KEY = "__GEBAI_UI_STYLE__"
/** 二开主题样式目录（产物根相对）：`custom/web/themes/*.css` 由 vite 插件带到该目录。 */
const CUSTOM_THEME_DIR = "themes"

/* ---------- 桌面宿主（gebai-desktop）主题联动 ---------- */

/**
 * 各主题给桌面窗框（标题栏/窗口底色）的建议色。
 *
 * 取自各主题 CSS 的 `--bg`（去掉透明度：窗框不能半透明——背后没有可毛玻璃的内容，
 * 半透明只会露出桌面）。亮度归入明暗两档：宿主据此同步框架主题（文字/按钮前景色），
 * 保证标题栏文字与底色的对比度。
 */
const DESKTOP_FRAME_COLORS: Record<string, string> = {
  acrylic: "#0c0c0f", // 亮色模式另有覆盖（见 desktopThemeInfo）
  matrix: "#000000",
  "tokyo-night": "#1a1b26",
  cyberpunk: "#0a0a14",
  synthwave: "#1a0a2e",
  aether: "#06060e",
  aurora: "#050a14",
  ink: "#f5f0e6", // 宣纸米白（亮色档）
  cny: "#150d10",
  qinhan: "#171009",
}

/** 读当前主题令牌 `--bg` 的实测值（二开主题不在静态表里，按实际生效令牌推断）。 */
function currentBgHex(): string | null {
  try {
    const raw = getComputedStyle(document.documentElement).getPropertyValue("--bg")
    return normalizeColor(raw)
  } catch {
    return null
  }
}

/**
 * 当前生效主题 → 桌面宿主需要的全部信息（窗框色 + 明暗档）。
 * 导出供测试与宿主侧协议文档引用。
 */
export function desktopThemeInfo(): { theme: ThemeId; frameColor: string; light: boolean } {
  const theme = resolveTheme()
  if (!isBuiltinTheme(theme)) {
    // 二开主题：静态表里没有它，按主题 CSS 已生效的 --bg 实测值推断（半透明 --bg 按黑底合成；
    // 需要精确窗框色就用不透明 --bg 书写主题，比亚迪 AI 平台等亮色主题即如此）。
    // 带变体的主题（亮/暗档）切换后重测即得新值——这也是它优于静态色表的地方。
    const bg = currentBgHex()
    return { theme, frameColor: bg ?? "#0c0c0f", light: bg ? luminance(bg) >= 0.5 : false }
  }
  let frameColor = DESKTOP_FRAME_COLORS[theme] ?? "#0c0c0f"
  let light = theme === "ink"
  if (theme === "acrylic") {
    // 黑白切换只作用于默认主题（data-acrylic-lt；null = 暗色默认）。
    light = resolveAcrylicLt() === "light"
    if (light) frameColor = "#fafafa" // 亮色亚克力 --bg：rgba(250,250,252,0.9) 去透明
  }
  return { theme, frameColor, light }
}

/**
 * 把主题信息发给桌面宿主（WebView2 `postMessage`）。
 *
 * 只在桌面形态（宿主注入的 `window.__GEBAI_DESKTOP__`）且浏览器环境提供
 * `chrome.webview`（WebView2 的宿主消息通道）时发送——普通浏览器里调它是 no-op，
 * 与现有“桌面形态标记”同一探测口径，不新增配置。
 */
function notifyDesktopHost(): void {
  if (!(window as unknown as Record<string, unknown>).__GEBAI_DESKTOP__) return
  const wv = (window as unknown as { chrome?: { webview?: { postMessage(text: string): void } } })
    .chrome?.webview
  if (!wv) return
  try {
    wv.postMessage(JSON.stringify({ gebaiDesktop: true, type: "theme", ...desktopThemeInfo() }))
  } catch {
    /* 宿主通道异常不影响网页自身 */
  }
}

let userOverride: ThemeId | null = null
/** 三态：CnySchemeId=已选；"reset"=用户显式重置（覆盖 URL 参数）；null=从未选择 */
let userCnyScheme: CnySchemeId | "reset" | null = null
/** 默认主题黑白切换，同样三态 */
let userAcrylicLt: AcrylicLtId | "reset" | null = null
let themeLink: HTMLLinkElement | null = null
let transitionTimer: number | null = null
/** 是否允许 URL 参数参与偏好解析（`initTheme` 设定；`/files` 传 false——主题只认 localStorage） */
let urlPrefsEnabled = true
/** 跨标签页同步只绑一次（两个入口各调一次 initTheme 也只会绑一个监听器） */
let storageBound = false

export function isTheme(v: unknown): v is ThemeId {
  return typeof v === "string" && (THEMES as readonly { id: string }[]).some((t) => t.id === v)
}
export function isCnyScheme(v: unknown): v is CnySchemeId {
  return typeof v === "string" && (CNY_SCHEMES as readonly { id: string }[]).some((s) => s.id === v)
}
export function isAcrylicLt(v: unknown): v is AcrylicLtId {
  return typeof v === "string" && (ACRYLIC_LT_MODES as readonly { id: string }[]).some((s) => s.id === v)
}

/**
 * 主题样式地址：内置主题由 vite 构建期解析成 `assets/<id>-<hash>.css`（内容 hash 命名，长缓存）；
 * 二开主题是产物根的 `themes/<id>.css`（由二开 vite 插件从 `custom/web/themes/` 复制，不带 hash——
 * 不进 `/assets/` 免长缓存，改完刷新即生效）。按 id 取：注册表里有的主题必然有对应样式来源。
 */
function themeCssUrl(id: ThemeId): string {
  if (!isBuiltinTheme(id)) return appPath(`/${CUSTOM_THEME_DIR}/${id}.css`)
  return new URL(`./themes/${id}.css`, import.meta.url).href
}

/** 待结算的主题加载 promise：连续快速切主题时先结算上一个，避免旧 link 被移除后其
 * load 事件永不触发导致该次 applyTheme 永久挂起。 */
let pendingThemeResolve: (() => void) | null = null

function loadCss(href: string): Promise<void> {
  if (themeLink) {
    themeLink.remove()
    themeLink = null
  }
  pendingThemeResolve?.() // 上一个加载已被本次替换：先结算
  pendingThemeResolve = null
  return new Promise((resolve) => {
    const link = document.createElement("link")
    link.id = "gb-theme-css"
    link.rel = "stylesheet"
    link.href = href
    const settle = () => {
      if (pendingThemeResolve === settle) pendingThemeResolve = null
      resolve()
    }
    pendingThemeResolve = settle
    link.addEventListener("load", settle, { once: true })
    link.addEventListener("error", settle, { once: true }) // 加载失败静默回退到 :root 兜底
    document.head.appendChild(link)
    themeLink = link
  })
}

/** 解析 URL 参数 `?gb_vars=--a:%23fff,--b:8px`，注入根元素内联样式（品牌化覆盖）。 */
export function applyCustomVars(raw: string | null): void {
  const style = document.documentElement.style
  if (!raw) return
  for (const part of raw.split(",")) {
    const m = part.match(/^(\s*--[\w-]+)\s*:\s*(.*)$/)
    if (m) style.setProperty(m[1].trim(), m[2].trim())
  }
}

export function resolveTheme(): ThemeId {
  if (userOverride) return userOverride
  const fromUrl = urlPrefsEnabled ? new URLSearchParams(location.search).get("gb_style") : null
  if (fromUrl && isTheme(fromUrl)) return fromUrl
  const saved = localStorage.getItem(STYLE_KEY)
  if (saved && isTheme(saved)) return saved
  const global = (window as unknown as Record<string, unknown>)[GLOBAL_KEY]
  if (global && isTheme(global)) return global
  return "acrylic"
}

/** 解析人民币主题面额配色：会话手动选择 → URL 参数 `?gb_cny=<id>` → 用户持久化 → null（100 元默认）；显式重置（"reset"）跳过 URL 参数 */
export function resolveCnyScheme(): CnySchemeId | null {
  if (userCnyScheme === "reset") return null
  if (userCnyScheme) return userCnyScheme
  const fromUrl = urlPrefsEnabled ? new URLSearchParams(location.search).get("gb_cny") : null
  if (fromUrl && isCnyScheme(fromUrl)) return fromUrl
  const saved = localStorage.getItem(SCHEME_KEY)
  if (saved && isCnyScheme(saved)) return saved
  return null
}

/** 解析默认主题黑白切换：会话手动选择 → URL 参数 `?gb_acrylic_lt=<id>` → 用户持久化 → null（暗，默认）；显式重置（"reset"）跳过 URL 参数 */
export function resolveAcrylicLt(): AcrylicLtId | null {
  if (userAcrylicLt === "reset") return null
  if (userAcrylicLt) return userAcrylicLt
  const fromUrl = urlPrefsEnabled ? new URLSearchParams(location.search).get("gb_acrylic_lt") : null
  if (fromUrl && isAcrylicLt(fromUrl)) return fromUrl
  const saved = localStorage.getItem(ACRYLIC_LT_KEY)
  if (saved && isAcrylicLt(saved)) return saved
  return null
}

/**
 * 应用主题：设置 data-theme + 按需加载主题 CSS。
 * 通过 View Transitions API 实现"丝滑"切换（不支持时回退为瞬时切换 + 扫描光动画）。
 */
export async function applyTheme(id: ThemeId): Promise<void> {
  document.documentElement.dataset.theme = id
  // 变体必须与主题一起落到位：只切主题不带变体的话，带变体的主题（如二开主题的亮/暗档）
  // 会落在无 `data-variant` 的基态，让「切回该主题应回到用户上次选的档」失效。
  applyVariant(id, resolveVariant(id))
  const url = themeCssUrl(id)
  const swap = async () => {
    await loadCss(url)
  }
  // View Transitions API
  const doc = document as Document & {
    startViewTransition?: (cb: () => Promise<void> | void) => { ready?: Promise<void>; finished: Promise<void> }
  }
  if (typeof doc.startViewTransition === "function") {
    const vt = doc.startViewTransition(swap)
    // `ready` 会在过渡被**跳过**时 reject，必须接住：
    // 分屏模式下（页面里有 iframe）Chrome 会跳过 View Transition，若不处理就是一个
    // 未捕获的 AbortError 打进控制台（用户看到的是主题照常切换、控制台一条红）。
    // 跳过只是没有动画，swap 仍会执行，主题照常生效。
    vt.ready?.catch(() => {})
    try {
      await vt.finished
    } catch {
      /* 切换失败/被跳过：静默回退（无动画，但主题已换） */
    }
  } else {
    // 兜底：扫描光动画
    playSweepFallback()
    await swap()
  }
  // 通知依赖主题的组件（如 Mermaid 图表重绘、Monaco 换色、分屏里的工作台）
  notifyThemeChange()
}

/** 兜底动画：极光扫描光从顶部到底部贯穿整个屏幕 */
function playSweepFallback() {
  if (transitionTimer) {
    clearTimeout(transitionTimer)
    document.getElementById("gb-theme-sweep")?.remove()
  }
  const sweep = document.createElement("div")
  sweep.id = "gb-theme-sweep"
  document.body.appendChild(sweep)
  // 强制重排以触发动画
  void sweep.offsetWidth
  transitionTimer = window.setTimeout(() => {
    sweep.remove()
    transitionTimer = null
  }, 650)
}

/** 用户手动切换主题：内存优先 + 持久化（用户级） + 丝滑过渡。 */
export async function setTheme(id: ThemeId): Promise<void> {
  userOverride = id
  try {
    localStorage.setItem(STYLE_KEY, id)
  } catch {
    /* 隐私模式等场景忽略 */
  }
  await applyTheme(id)
}

/**
 * 通知依赖主题的组件重新同步（Mermaid/Monaco 重绘、画布特效、分屏桥接…）。
 *
 * 凡是改变"生效主题"的操作都要发：改主题 id 固然要发，换人民币面额配色 / 默认主题黑白
 * **同样改变最终配色**——只发 applyTheme 的话，这些配色变化不会通知任何人
 * （表现：主界面把面额改成 50 元（翠绿），分屏里的工作台还是 100 元红）。
 * 倾听者一律只做"重新同步"，不读 detail，所以这里无需区分变化源。
 */
function notifyThemeChange(): void {
  document.dispatchEvent(new CustomEvent("gebai:theme-change", { detail: { theme: document.documentElement.dataset.theme } }))
  notifyDesktopHost()
}

/** 应用人民币面额配色：设置/移除根元素 data-cny-scheme（cny.css 中的配色变量块据此生效）。 */
export function applyCnyScheme(scheme: CnySchemeId | null): void {
  const el = document.documentElement
  if (scheme) el.dataset.cnyScheme = scheme
  else delete el.dataset.cnyScheme
}

/** 用户手动切换人民币面额配色：立即生效 + 持久化（不重载主题）；传 null 表示显式重置为默认 100 元红。 */
export function setCnyScheme(scheme: CnySchemeId | null): void {
  userCnyScheme = scheme ?? "reset"
  try {
    if (scheme) localStorage.setItem(SCHEME_KEY, scheme)
    else localStorage.removeItem(SCHEME_KEY)
  } catch {
    /* ignore */
  }
  applyCnyScheme(scheme)
  notifyThemeChange()
}

/** 应用默认主题黑白切换：设置/移除根元素 data-acrylic-lt（acrylic.css 亮色覆盖块据此生效）。 */
export function applyAcrylicLt(lt: AcrylicLtId | null): void {
  const el = document.documentElement
  if (lt) el.dataset.acrylicLt = lt
  else delete el.dataset.acrylicLt
}

/** 用户手动切换黑白：立即生效 + 持久化（不重载主题）；传 null 表示显式重置为默认暗色。 */
export function setAcrylicLt(lt: AcrylicLtId | null): void {
  userAcrylicLt = lt ?? "reset"
  try {
    if (lt) localStorage.setItem(ACRYLIC_LT_KEY, lt)
    else localStorage.removeItem(ACRYLIC_LT_KEY)
  } catch {
    /* ignore */
  }
  applyAcrylicLt(lt)
  notifyThemeChange()
}

/**
 * 初始化主题：入口调用一次即可（主界面与文件工作台**共用**同一实现）。
 * 一次性把用户级偏好全部落到位——data-theme、主题 CSS、人民币面额配色、默认主题黑白、品牌化变量。
 * 漏掉任何一项都会导致"从主界面进工作台换了一套配色"。
 */
export function initTheme(opts: { urlPrefs?: boolean } = {}): void {
  urlPrefsEnabled = opts.urlPrefs ?? true
  if (urlPrefsEnabled) applyCustomVars(new URLSearchParams(location.search).get("gb_vars"))
  applyCnyScheme(resolveCnyScheme())
  applyAcrylicLt(resolveAcrylicLt())
  // 变体由 applyTheme 连带落位（它需要知道当前主题 id），这里不重复
  void applyTheme(resolveTheme()).then(() => notifyDesktopHost())
  bindStorageSync()
}

/**
 * 跨标签页同步：主题是**用户级偏好**（localStorage），主界面改主题后，已打开的
 * 工作台标签页（以及反向）应即时跟随——否则「两页共享一套主题」在长开的标签页上名不副实，
 * 要等到刷新才变。只重放实际变化的项，避免无谓的 View Transition 与组件重绘。
 */
function bindStorageSync(): void {
  if (storageBound) return
  storageBound = true
  window.addEventListener("storage", (e) => {
    if (e.storageArea !== localStorage) return
    const all = e.key === null // localStorage.clear()
    if (all || e.key === STYLE_KEY) {
      userOverride = null // 持久化值即权威（本标签的手动选择被其他标签的显式选择取代）
      const next = resolveTheme()
      if (next !== document.documentElement.dataset.theme) void applyTheme(next)
    }
    if (all || e.key === SCHEME_KEY) {
      userCnyScheme = null
      const next = resolveCnyScheme()
      if (next !== (document.documentElement.dataset.cnyScheme ?? null)) {
        applyCnyScheme(next)
        notifyThemeChange()
      }
    }
    if (all || e.key === ACRYLIC_LT_KEY) {
      userAcrylicLt = null
      const next = resolveAcrylicLt()
      if (next !== (document.documentElement.dataset.acrylicLt ?? null)) {
        applyAcrylicLt(next)
        notifyThemeChange()
      }
    }
    // 变体（`gebai.ui.variant.<主题 id>`）：只重放当前生效主题的那一档——
    // 别的主题的档位变更与当前观感无关，不该触发重绘。
    const current = document.documentElement.dataset.theme ?? ""
    if (current && (all || e.key === variantKey(current))) {
      variantOverrides.delete(current)
      const next = resolveVariant(current)
      if (next !== currentVariantOf(current)) {
        applyVariant(current, next)
        notifyThemeChange()
      }
    }
  })
}

/* ---------- 内置主题的二次选择维度（注册在末尾：依赖上面的表与 setter） ---------- */

/** 默认主题的二次选择：黑白。 */
registerThemeOptionSet({
  id: "acrylic-lt",
  label: "黑白",
  get items() {
    return ACRYLIC_LT_MODES.map((m) => ({ id: m.id as string, label: m.label, desc: m.desc, swatch: m.swatch }))
  },
  resolve: () => resolveAcrylicLt() ?? "dark",
  set: (id) => setAcrylicLt(id as AcrylicLtId | null),
  resetTip: "重置为默认暗色",
})

/** 人民币主题的二次选择：面额配色。 */
registerThemeOptionSet({
  id: "cny-scheme",
  label: "面额",
  get items() {
    return CNY_SCHEMES.map((m) => ({ id: m.id as string, label: m.label, desc: m.desc, swatch: m.grad }))
  },
  resolve: () => resolveCnyScheme() ?? "100",
  set: (id) => setCnyScheme(id as CnySchemeId | null),
  resetTip: "重置为默认 100 元红",
})
