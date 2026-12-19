import type { ContentBlock, DiagramFormat } from "@gebai/sdk"
import { appPath } from "@gebai/sdk"
import DOMPurify from "dompurify"
import { el } from "./state"
import { copyText, desktopDownloadHint, toast, tip } from "./ui"
import { popKeyScope, pushEscScope } from "./keymap"
import { isLowPower } from "./low-power"
import { injectPlantUmlLayout } from "./plantuml-layout"
import {
  type DiagramPalette,
  currentPalette,
  FALLBACK_BG,
  fallbackBackgroundCss,
  enforceReadableText,
  fixMermaidBrightNodes,
  hasExplicitColors,
  injectEchartsDark,
  mermaidThemeVariables,
  plantumlSkinparams,
  remapD2Svg,
  remapPlantUmlSvg,
} from "./diagram-theme"

/* ---------- 图表渲染：四种图表语言本地引擎（PlantUML @plantuml/core / Mermaid mermaid / D2 @terrastruct/d2 / ECharts echarts）
 *  配色策略：① 亮色主题或**源码含显式颜色**（classDef/style/节点 #Color/backgroundColor 等，我们协调不了）
 *  → 引擎默认渲染 + 白底（引擎默认色本身是浅底深字，必然可读）；② 其余暗色主题注入 UI 主题色板。
 *  判定见 shouldUseTheme；主题切换时已挂载的图表重绘（见 mountDiagramThemeSync）。 ---------- */

/** 当前色板（null=亮色主题，引擎默认渲染）。 */
function palette(): DiagramPalette | null {
  return currentPalette()
}

/** 是否对该源码注入主题色：仅当主题为暗色**且**源码无显式颜色时才注入。
 *  有显式颜色时回退引擎默认 + 白底——用户/模型自己配了色就不抢控，避免「注入的浅字 + 用户浅底」打架。 */
function shouldUseTheme(format: DiagramFormat, code: string): DiagramPalette | null {
  if (hasExplicitColors(format, code)) return null
  return palette()
}

/** 图表语言 → 产物文件扩展名（与 show 图表分支落盘约定一致）。 */
export const DIAGRAM_EXT_FOR: Record<DiagramFormat, string> = { plantuml: "puml", mermaid: "mmd", d2: "d2", echarts: "echarts" }
/** 图表语言展示名（源码查看器/导出用）。 */
export const DIAGRAM_LABEL: Record<DiagramFormat, string> = { plantuml: "PlantUML", mermaid: "Mermaid", d2: "D2", echarts: "ECharts" }

/** 引擎使用痕迹（localStorage，用户级、跨会话保留）：空闲预热只针对真正用过的引擎，
 *  无图表使用史的会话首屏不下载任何引擎（单引擎数 MB）。 */
const ENGINE_USE_KEY = "gebai.diagram.engines"

/** 读取已用过的引擎集合（localStorage 不可用时返回空集 → 不预热）。 */
function usedEngines(): Set<string> {
  try {
    return new Set((localStorage.getItem(ENGINE_USE_KEY) ?? "").split(",").filter(Boolean))
  } catch {
    return new Set()
  }
}

/** 记录一次实际渲染用到的引擎。 */
function markEngineUsed(format: DiagramFormat): void {
  try {
    const used = usedEngines()
    if (used.has(format)) return
    used.add(format)
    localStorage.setItem(ENGINE_USE_KEY, [...used].join(","))
  } catch {
    /* 隐私模式等场景忽略 */
  }
}

/** 各类图块的 end 指令（与 @start 对应；服务端已补全，此处兜底编辑态源码）。 */
const START_END: Record<string, string> = {
  uml: "@enduml",
  mindmap: "@endmindmap",
  wbs: "@endwbs",
  gantt: "@endgantt",
  salt: "@endsalt",
  json: "@endjson",
  yaml: "@endyaml",
}

/** 原样数据块（内容必须是严格 JSON/YAML）：只补全缺失的 end 指令，不注入布局。 */
const RAW_DATA_BLOCKS = ["json", "yaml"]

/** 源码规范化（兜底）：无 @start 指令时自动补全 @startuml/@enduml，并注入布局默认参数（防图表杂乱）。
 *  配色：亮色主题由引擎默认主题决定；暗色主题在首行后注入 skinparam 暗色集（用户自定义 skinparam 原样保留、
 *  后写的优先级高可覆盖注入值）。 */
function normalizePlantUmlCode(code: string, p: DiagramPalette | null): string {
  const m = code.match(/@start(\w*)/)
  const injectDark = (src: string): string => {
    if (!p) return src
    // 注在 @start 行之后（首行即生效；不磁已有 skinparam/!theme——后写的胜出，用户显式配置优先）
    const lines = src.split("\n")
    lines.splice(1, 0, ...plantumlSkinparams(p))
    return lines.join("\n")
  }
  if (!m) return injectDark(injectPlantUmlLayout(`@startuml\n${code.trimEnd()}\n@enduml`))
  const end = START_END[m[1]]
  const closed = end && !code.includes(end) ? `${code.trimEnd()}\n${end}` : code
  const base = RAW_DATA_BLOCKS.includes(m[1]) ? closed : injectPlantUmlLayout(closed)
  return injectDark(base)
}

/** 渲染缓存条目上限（各引擎共用同一口径）：超出按 LRU 淘汰最旧（内存不随运行时长单调增长）。
 *  渲染结果是 SVG 全文，而图表源码每张都不同（模型几乎不会重画一模一样的图）——
 *  无上限时这张 Map 只增不减。保留最近用过的 120 条（热门图就在最近几条里）。 */
export const SVG_CACHE_MAX = 120
const svgCache = new Map<string, Promise<string>>()

/** 写入有界缓存：新键插入后超限则淘汰最旧条目（Map 迭代序即插入序；命中时重插实现 LRU）。
 * 导出供单测直接锁死「有界」这件契约（不靠改常量反复试）。 */
export function cacheSet(cache: Map<string, Promise<string>>, key: string, value: Promise<string>, max = SVG_CACHE_MAX): void {
  cache.delete(key) // 命中重插：把它挪到最新位（LRU）
  cache.set(key, value)
  while (cache.size > max) {
    const oldest = cache.keys().next().value
    if (oldest === undefined) break
    cache.delete(oldest)
  }
}

/** 读缓存并刷新其“新近度”（命中重插）。没有则返回 undefined。 */
export function cacheGet(cache: Map<string, Promise<string>>, key: string): Promise<string> | undefined {
  const v = cache.get(key)
  if (v !== undefined) {
    cache.delete(key)
    cache.set(key, v)
  }
  return v
}

/** @plantuml/core 渲染 API（TeaVM 编译的官方 PlantUML 引擎，本地渲染无网络请求）。 */
type PlantUmlApi = {
  renderToString: (lines: string[], onSuccess: (svg: string) => void, onError: (msg: string) => void) => void
}

let plantUmlPromise: Promise<PlantUmlApi> | null = null

/** 加载本地渲染引擎：先注入 viz-global.js（Graphviz 布局，classic script），再动态加载 plantuml.js。失败/挂起可重试。 */
function loadPlantUml(): Promise<PlantUmlApi> {
  if (!plantUmlPromise) {
    plantUmlPromise = (async () => {
      await withTimeout(loadVizGlobal(), 8000, "本地渲染引擎加载超时（viz-global.js）")
      const mod: any = await withTimeout(import(/* @vite-ignore */ appPath("/vendor/plantuml.js")), 10000, "本地渲染引擎加载超时（plantuml.js）")
      if (typeof mod.renderToString !== "function") throw new Error("本地 PlantUML 引擎加载失败")
      return mod as PlantUmlApi
    })().catch((err) => {
      plantUmlPromise = null // 失败重置，允许下次重试
      throw err
    })
  }
  return plantUmlPromise
}

/** 带超时的 Promise（挂起时抛错而非永久等待）。 */
function withTimeout<T>(p: Promise<T>, ms: number, msg: string): Promise<T> {
  return new Promise<T>((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error(msg)), ms)
    p.then(
      (v) => {
        clearTimeout(timer)
        resolve(v)
      },
      (e) => {
        clearTimeout(timer)
        reject(e)
      },
    )
  })
}

let vizReady: Promise<void> | null = null

/** viz-global.js（Viz.js/Graphviz）必须以 classic script 注入全局，供 plantuml.js 使用。 */
function loadVizGlobal(): Promise<void> {
  if (!vizReady) {
    vizReady = loadVendorScript(appPath("/vendor/viz-global.js"), "本地渲染引擎加载失败（viz-global.js）").catch((err) => {
      vizReady = null // 失败重置，允许下次重试
      throw err
    })
  }
  return vizReady
}

/** classic script 注入 public/vendor/ 静态脚本（稳定文件名，无内容 hash——重建后 URL 不变，动态加载资源 404 从根上消除）。 */
function loadVendorScript(url: string, errMsg: string): Promise<void> {
  return new Promise<void>((resolve, reject) => {
    const script = document.createElement("script")
    script.src = url
    script.onload = () => resolve()
    script.onerror = () => {
      script.remove()
      reject(new Error(errMsg))
    }
    document.head.appendChild(script)
  })
}

/** 动态导入 vendor 静态模块：失败（瞬时网络错误等）带时间戳缓存穿透重试一次。 */
async function importVendor(url: string): Promise<Record<string, unknown>> {
  try {
    return (await import(/* @vite-ignore */ url)) as Record<string, unknown>
  } catch {
    return (await import(/* @vite-ignore */ `${url}?t=${Date.now()}`)) as Record<string, unknown>
  }
}

/** 渲染 PlantUML 源码为 SVG；失败时抛出带原因的错误（供回传给模型）。 */
export async function renderPlantUmlSvg(code: string): Promise<string> {
  const p = shouldUseTheme("plantuml", code)
  const full = normalizePlantUmlCode(code, p)
  const key = (p?.key ?? "light") + "\u0000" + full
  let q = cacheGet(svgCache, key)
  if (!q) {
    q = renderLocal(full, p)
    cacheSet(svgCache, key, q)
  }
  try {
    return await q
  } catch (err) {
    svgCache.delete(key) // 失败不缓存，允许重试
    throw err
  }
}

/** 渲染串行队列：@plantuml/core 的 renderToString 不支持并发（并发调用会互相覆盖状态导致回调丢失），必须一次渲染一个。 */
let renderQueue: Promise<unknown> = Promise.resolve()
function enqueueRender<T>(task: () => Promise<T>): Promise<T> {
  const run = renderQueue.then(task, task)
  renderQueue = run.catch(() => {}) // 单个失败不阻塞后续
  return run
}

async function renderLocal(full: string, pal: DiagramPalette | null): Promise<string> {
  const api = await loadPlantUml()
  const svg = await enqueueRender(() =>
    withTimeout(
      new Promise<string>((resolve, reject) => {
        api.renderToString(full.split("\n"), resolve, (msg) => reject(new Error(`PlantUML 渲染错误：${msg}`)))
      }),
      20000,
      "PlantUML 渲染超时（图表过大或引擎繁忙）",
    ),
  )
  // TeaVM 引擎对语法错误/不支持的图型（ditaa/salt/nwdiag 等）不回调 onError，而是输出含错误文本的 SVG：显式检测并提取
  // （错误页特征文本：Syntax Error / Parse error / Fatal parsing error / not supported / 错误统计 / 调试横幅 From textarea）
  if (/Syntax Error|Parse error|Fatal parsing error|not supported|Some diagram description contains errors|From textarea/i.test(svg)) {
    const lines = svg.match(/<text[^>]*>([^<]*)<\/text>/g)?.map((t) => t.replace(/<[^>]+>/g, "").trim()).filter(Boolean) ?? []
    const detail = lines.find((l) => /error|line \d|not supported/i.test(l)) ?? lines[lines.length - 1] ?? "请检查源码"
    throw new Error(`PlantUML 渲染错误：${detail.slice(0, 160)}`)
  }
  // PlantUML 支持 <html>/<img> 嵌入（creole），渲染结果可能携带任意 HTML：注入 DOM 前净化（移除 script/事件属性等）
  const clean = DOMPurify.sanitize(svg, { USE_PROFILES: { svg: true, svgFilters: true } })
  if (!clean) throw new Error("PlantUML 渲染结果安全校验失败")
  // 暗色：skinparam 注入覆盖不到的残留（生命线虚线/圆点图标/JSON-YAML 独立渲染器/默认黑字）在此兜底重映射
  return enforceReadableText(pal ? remapPlantUmlSvg(clean, pal) : clean)
}

/* ---------- Mermaid 渲染：mermaid npm 包本地引擎（SVG 输出），主题按当前 UI 明暗初始化 ---------- */

/** 根 <svg> 显式化逻辑尺寸（width/height 属性取自 viewBox）：mermaid（width="100%" + 内联 max-width）与 d2（无宽高属性）
 *  的 SVG 在查看器的 flex 容器内解析为 0×0（CSS width:auto 依赖容器宽度，与内容宽度循环引用），显式化后查看器测量/缩放与 PNG 导出正常。 */
function explicitSvgSize(svg: string): string {
  const m = svg.match(/<svg([^>]*)>/)
  if (!m) return svg
  const attrs = m[1]
  const vb = attrs.match(/viewBox="([\d.eE+-]+)\s+([\d.eE+-]+)\s+([\d.eE+-]+)\s+([\d.eE+-]+)"/)
  if (!vb) return svg
  const w = Number(vb[3])
  const h = Number(vb[4])
  if (!(w > 0) || !(h > 0)) return svg
  const rest = attrs.replace(/\s+(?:width|height)="[^"]*"/g, "").replace(/\sviewBox="[^"]*"/, "")
  return `<svg viewBox="${vb[1]} ${vb[2]} ${vb[3]} ${vb[4]}" width="${w}" height="${h}"${rest}>${svg.slice(m[0].length)}`
}

type MermaidApi = { initialize: (cfg: Record<string, unknown>) => void; render: (id: string, code: string) => Promise<{ svg: string }> }

let mermaidLoadPromise: Promise<MermaidApi> | null = null

/** 加载 mermaid 本地渲染引擎（vendor/mermaid.js 自包含 UMD，classic script 注入 globalThis.mermaid；
 *  懒加载，失败/挂起可重试；模块体积大，慢机器加载可超 15s，超时放宽至 30s）。 */
function loadMermaid(): Promise<MermaidApi> {
  if (!mermaidLoadPromise) {
    mermaidLoadPromise = (async () => {
      await withTimeout(loadVendorScript(appPath("/vendor/mermaid.js"), "本地渲染引擎加载失败（mermaid.js）"), 30000, "本地渲染引擎加载超时（mermaid.js）")
      const m = (globalThis as { mermaid?: MermaidApi }).mermaid
      if (typeof m?.render !== "function") throw new Error("本地 Mermaid 引擎加载失败")
      return m
    })().catch((err) => {
      mermaidLoadPromise = null
      throw err
    })
  }
  return mermaidLoadPromise
}

/** 已初始化的 mermaid 主题键（mermaid 主题为全局状态；主题切换时重新 initialize）。 */
let mermaidInitedKey: string | null = null

/** 初始化 mermaid 引擎：亮色主题用引擎默认亮色主题；暗色主题用 dark + themeVariables 注入
 *  （源码内 classDef/init 等显式配置优先级高于 themeVariables，不被覆盖）。 */
async function ensureMermaidTheme(p: DiagramPalette | null): Promise<MermaidApi> {
  const m = await loadMermaid()
  const key = p?.key ?? "light"
  if (mermaidInitedKey !== key) {
    m.initialize({
      startOnLoad: false,
      theme: p ? "dark" : "default",
      ...(p ? { themeVariables: mermaidThemeVariables(p) } : {}),
      securityLevel: "strict",
      // 渲染失败默认在 document.body 遗留「错误图标」容器（Syntax error in text，无法关闭）：
      // 抑制内置错误渲染（渲染期临时元素一并清理），错误仅经 Promise 拒绝抛出，
      // 由调用方统一处理（缩略图占位/查看器回退/回传模型修正源码）
      suppressErrorRendering: true,
      // 纯 SVG 文本标签：htmlLabels=true 时标签渲染为 <span>/<div> 等 HTML 元素，
      // 会被注入 DOM 前的 DOMPurify SVG 净化剥离，导致「有框无文字」
      htmlLabels: false,
    })
    mermaidInitedKey = key
  }
  return m
}

/** mermaid.render 需要唯一 id（DOM 内不重复）。 */
let mermaidSeq = 0

/** Mermaid 渲染缓存（源码+色板 → SVG；主题切换自然分键）。 */
const mermaidCache = new Map<string, Promise<string>>()

/** Mermaid 渲染串行队列：mermaid 主题是**引擎全局状态**（initialize 一次持续生效），
 *  并发渲染时后发起的图会改变前一张的主题（实测：回退图被邻图的 dark 主题覆盖成浅字白底不可读）。
 *  必须把「设置主题 + 渲染」作为原子段串行执行。 */
let mermaidQueue: Promise<unknown> = Promise.resolve()
function enqueueMermaid<T>(task: () => Promise<T>): Promise<T> {
  const run = mermaidQueue.then(task, task)
  mermaidQueue = run.catch(() => {}) // 单个失败不阻塞后续
  return run as Promise<T>
}

/** 渲染 Mermaid 源码为 SVG；语法错误抛错（供回传给模型）。 */
async function renderMermaidSvg(code: string): Promise<string> {
  const pal = shouldUseTheme("mermaid", code)
  const key = (pal?.key ?? "light") + "\u0000" + code
  let pending: Promise<string> | undefined = cacheGet(mermaidCache, key)
  if (!pending) {
    // 主题设置与 render 必须在同一串行段内（否则并发图互相覆盖主题）
    pending = enqueueMermaid<string>(async (): Promise<string> => {
      const m = await ensureMermaidTheme(pal)
      const id = `gebai-mmd-${++mermaidSeq}`
      const { svg } = await withTimeout(m.render(id, code), 20000, "Mermaid 渲染超时（图表过大或引擎繁忙）")
      // 亮底节点（用户 classDef/style 指定的浅色底）文字色修正（净化前，与主题文字色同一道防线）
      // 主题注入路径先按亮底节点修字色；回退路径直接进最终校验（两者都兜底残余不可读）
      const themed = pal ? enforceReadableText(fixMermaidBrightNodes(svg)) : enforceReadableText(svg)
      // 渲染结果可能携带任意 HTML：注入 DOM 前净化（securityLevel=strict 之外的双重防线）
      const clean = DOMPurify.sanitize(themed, { USE_PROFILES: { svg: true, svgFilters: true } })
      if (!clean) throw new Error("Mermaid 渲染结果安全校验失败")
      return explicitSvgSize(clean)
    })
    cacheSet(mermaidCache, key, pending)
  }
  try {
    return await pending
  } catch (err) {
    mermaidCache.delete(key) // 失败不缓存，允许重试
    throw err
  }
}

/* ---------- D2 渲染：@terrastruct/d2 官方 WASM 本地引擎（自包含单文件，零网络）；亮色用默认主题，暗色渲染后重映射 ---------- */

/** D2 主题 ID：0=Neutral Default（官方亮色默认主题；浏览器版仅内置亮色装饰主题，实测无暗色可用）。 */
const D2_THEME_LIGHT = 0

type D2Api = {
  compile: (input: string, options?: { themeID?: number; noXMLTag?: boolean }) => Promise<{ diagram: unknown; renderOptions?: { themeID?: number; noXMLTag?: boolean } }>
  render: (diagram: unknown, options?: { themeID?: number; noXMLTag?: boolean }) => Promise<string>
}

let d2LoadPromise: Promise<D2Api> | null = null

/** 加载 D2 本地渲染引擎（vendor/d2js/ 官方浏览器构建，8MB 自包含 WASM，懒加载；WASM 大，
 *  慢机器加载可超 15s，超时放宽至 30s；失败/挂起可重试）。 */
function loadD2(): Promise<D2Api> {
  if (!d2LoadPromise) {
    d2LoadPromise = withTimeout(
      importVendor(appPath("/vendor/d2js/index.js")).then((mod) => new (mod as { D2: new () => D2Api }).D2()),
      30000,
      "本地渲染引擎加载超时（@terrastruct/d2）",
    ).catch((err) => {
      d2LoadPromise = null
      throw err
    })
  }
  return d2LoadPromise
}

/** D2 渲染缓存（源码+色板 → SVG；主题切换自然分键）。 */
const d2Cache = new Map<string, Promise<string>>()

/** @terrastruct/d2 编译错误为 JSON 数组字符串（[{range,errmsg}]）：提取可读 errmsg，避免把原始 JSON 暴露给主页面/回传模型。 */
function formatD2Error(msg: string): string {
  if (msg.startsWith("[")) {
    try {
      const arr = JSON.parse(msg) as Array<{ errmsg?: string }>
      const lines = arr.map((e) => e.errmsg).filter((s): s is string => !!s)
      if (lines.length) return `D2 语法错误：${lines.join("；")}`
    } catch {
      /* 非 JSON 保持原样 */
    }
  }
  return msg
}

/** D2 渲染串行队列：@terrastruct/d2 浏览器构建为单 Worker，主线程共享 currentResolve/currentReject，
 *  并发调用互相覆盖导致前序调用挂起直到超时（多图同时渲染/渲染与 show 图表分支渲染并发时大量「编译超时」），必须一次一个。 */
let d2Queue: Promise<unknown> = Promise.resolve()
function enqueueD2<T>(task: () => Promise<T>): Promise<T> {
  const run = d2Queue.then(task, task)
  d2Queue = run.catch(() => {}) // 单个失败不阻塞后续
  return run
}

/** 渲染 D2 源码为 SVG：亮色用默认亮色主题；暗色在净化前重映射色表（用户 style 指定的颜色不在映射表内、不受影响）；
 *  编译错误抛错（可读信息，供回传给模型）。 */
async function renderD2Svg(code: string): Promise<string> {
  const pal = shouldUseTheme("d2", code)
  const key = (pal?.key ?? "light") + "\u0000" + code
  let p = cacheGet(d2Cache, key)
  if (!p) {
    p = enqueueD2(async () => {
      const d2 = await loadD2()
      const opts = { themeID: D2_THEME_LIGHT, noXMLTag: true }
      let compiled: { diagram: unknown; renderOptions?: { themeID?: number; noXMLTag?: boolean } }
      try {
        compiled = await withTimeout(d2.compile(code, opts), 20000, "D2 编译超时（图表过大或引擎繁忙）")
      } catch (err) {
        throw new Error(formatD2Error((err as Error).message))
      }
      const svg = await withTimeout(d2.render(compiled.diagram, compiled.renderOptions ?? opts), 20000, "D2 渲染超时（图表过大或引擎繁忙）")
      const themed = pal ? remapD2Svg(svg, pal) : enforceReadableText(svg)
      const clean = DOMPurify.sanitize(themed, { USE_PROFILES: { svg: true, svgFilters: true } })
      if (!clean) throw new Error("D2 渲染结果安全校验失败")
      return explicitSvgSize(clean)
    })
    cacheSet(d2Cache, key, p)
  }
  try {
    return await p
  } catch (err) {
    d2Cache.delete(key) // 失败不缓存，允许重试
    throw err
  }
}

/* ---------- ECharts 渲染：echarts 官方 UMD（vendor/echarts.js）SSR 模式直接输出 SVG 字符串，JSON option → SVG 纯计算 ---------- */

type EchartsChart = { setOption: (o: Record<string, unknown>) => void; renderToSVGString: () => string; dispose: () => void }
type EchartsApi = { init: (el: null, theme: null, opts: { renderer: "svg"; ssr: boolean; width: number; height: number }) => EchartsChart }

let echartsLoadPromise: Promise<EchartsApi> | null = null

/** 加载 ECharts 本地渲染引擎（vendor/echarts.js 自包含 UMD，classic script 注入 globalThis.echarts，懒加载，失败/挂起可重试）。 */
function loadEcharts(): Promise<EchartsApi> {
  if (!echartsLoadPromise) {
    echartsLoadPromise = (async () => {
      await withTimeout(loadVendorScript(appPath("/vendor/echarts.js"), "本地渲染引擎加载失败（echarts.js）"), 15000, "本地渲染引擎加载超时（echarts.js）")
      const m = (globalThis as { echarts?: EchartsApi }).echarts
      if (typeof m?.init !== "function") throw new Error("本地 ECharts 引擎加载失败")
      return m
    })().catch((err) => {
      echartsLoadPromise = null
      throw err
    })
  }
  return echartsLoadPromise
}

/** JSON 宽松解析：严格 JSON 失败后剥掉注释与尾逗号重试（`//` 前带 `:`（URL）不剥）。 */
function lenientJsonParse(code: string): unknown {
  try {
    return JSON.parse(code)
  } catch {
    /* 降级宽松解析 */
  }
  const stripped = code
    .replace(/\/\*[\s\S]*?\*\//g, "")
    .replace(/(^|[^:"'\\\w])\/\/[^\n\r]*/g, "$1")
    .replace(/,(\s*[}\]])/g, "$1")
  return JSON.parse(stripped)
}

/* ---------- ECharts 标题/图例防重叠（与 packages/server/src/core/support/diagram-render.ts 同规则，改一处须同步另一处） ---------- */

/** 图例与标题/绘图区的纵向间距（px）。 */
const ECHARTS_LEGEND_GAP = 6

/** 文本宽度估算：全角（CJK/假名/谚文/CJK 标点/全角形式）≈ 1.0em，其余 ≈ 0.6em（与服务端 textWidthEstimate 同公式）。 */
function estimateTextWidth(text: string, fontSize: number): number {
  let width = 0
  for (const ch of text) {
    const cp = ch.codePointAt(0) ?? 0
    const fullWidth =
      (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7af) || (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0x3000 && cp <= 0x303f) || (cp >= 0xff00 && cp <= 0xffef)
    width += fullWidth ? fontSize : fontSize * 0.6
  }
  return width
}

/** 纵向定位 → 像素：数值原样、'top'→0、百分比按画布高；'middle'/'center'/'bottom' 等其余值返回 null。 */
function echartsTopPx(v: unknown, height: number): number | null {
  if (typeof v === "number" && Number.isFinite(v)) return v
  if (v === "top") return 0
  if (typeof v === "string" && /^-?[\d.]+%$/.test(v)) return (height * parseFloat(v)) / 100
  return null
}

/** 上下 padding 合计（echarts padding 格式：数值 | 数组 [上,右,下,左]，少于 4 位按 CSS 展开）。 */
function echartsPadV(v: unknown, dflt: number): number {
  if (typeof v === "number" && Number.isFinite(v)) return v * 2
  if (Array.isArray(v) && v.length) {
    const n = v.map((x) => (typeof x === "number" && Number.isFinite(x) ? x : 0))
    return n.length === 1 ? n[0] * 2 : n[0] + (n[2] ?? n[0])
  }
  return dflt * 2
}

/** 标题条目的纵向占带 [top, bottom]（echarts 6 默认：top=15、padding=5、主/副标题字号 18/12、itemGap=10，行高按字号 ×1.2
 *  估算，实测默认标题带 15–46.6）。不在顶部区域（middle/bottom、隐藏、无文本）返回 null。 */
function echartsTitleBand(t: Record<string, unknown>, height: number): [number, number] | null {
  if (t.show === false || (!t.text && !t.subtext)) return null
  const top = t.top === undefined ? 15 : echartsTopPx(t.top, height)
  if (top === null) return null
  const style = (t.textStyle ?? {}) as Record<string, unknown>
  const fs = typeof style.fontSize === "number" && Number.isFinite(style.fontSize) ? style.fontSize : 18
  const lh = typeof style.lineHeight === "number" && Number.isFinite(style.lineHeight) ? style.lineHeight : fs * 1.2
  let h = echartsPadV(t.padding, 5) + lh
  if (t.subtext) {
    const sub = (t.subtextStyle ?? {}) as Record<string, unknown>
    const sfs = typeof sub.fontSize === "number" && Number.isFinite(sub.fontSize) ? sub.fontSize : 12
    h += (typeof t.itemGap === "number" && Number.isFinite(t.itemGap) ? t.itemGap : 10) + sfs * 1.2
  }
  return [top, top + h]
}

/** 图例高度估算（px）：单行 ≈ 30（padding 10 + 行高 20）；条目总宽（图标 25 + 图标文本距 10 + 文本宽 + 项间距 8）超出画布宽
 *  按折行数每行加 28（行高 20 + 行距 8）；滚动型恒单行。条目名缺省取 series 名。 */
function echartsLegendHeight(lg: Record<string, unknown>, option: Record<string, unknown>, width: number): number {
  if (lg.type === "scroll") return 30
  let names: unknown[] = Array.isArray(lg.data) ? lg.data : []
  if (!names.length && Array.isArray(option.series)) names = option.series.map((s) => (s as Record<string, unknown> | null)?.name)
  const labels = names
    .map((d) => (typeof d === "string" ? d : ((d as Record<string, unknown> | null)?.name as unknown)))
    .filter((s): s is string => typeof s === "string" && !!s)
  if (!labels.length) return 30
  const style = (lg.textStyle ?? {}) as Record<string, unknown>
  const fs = typeof style.fontSize === "number" && Number.isFinite(style.fontSize) ? style.fontSize : 12
  const total = labels.reduce((a, s) => a + 25 + 10 + estimateTextWidth(s, fs) + 8, 0) + 20
  const rows = Math.max(1, Math.ceil(total / Math.max(1, width)))
  return 10 + 20 + (rows - 1) * 28
}

/**
 * 标题/图例防重叠：echarts 6 的 legend 默认在底部，但模型常按 v5 习惯显式写 `legend.top: 0/'top'/小数值`——
 * 置顶图例与顶部标题（默认占带 15–46.6）纵向冲突时必然压字。冲突时把图例下移到冲突标题底边之下；下移后图例
 * 底边越过 grid 顶边（默认 65）时联动下调未显式设置的 grid.top（显式 grid.top/height 不动）。
 * 不干预：图例 top 未设置（v6 默认底部）或非顶部区域（middle/bottom）、标题不在顶部、二者水平分居左右两侧、图例隐藏。
 */
function fixEchartsLegendOverlap(option: Record<string, unknown>, width: number, height: number): void {
  const objEntries = (v: unknown): Record<string, unknown>[] =>
    (Array.isArray(v) ? v : [v]).filter((t): t is Record<string, unknown> => !!t && typeof t === "object" && !Array.isArray(t))
  const titles = objEntries(option.title)
  const legends = objEntries(option.legend)
  if (!titles.length || !legends.length) return
  const side = (o: Record<string, unknown>): "left" | "right" | "mid" =>
    o.left === "left" || o.left === 0 ? "left" : o.left === "right" || (o.left === undefined && o.right !== undefined) ? "right" : "mid"
  let legendBottomMax: number | null = null
  for (const lg of legends) {
    if (lg.show === false) continue
    const lt = echartsTopPx(lg.top, height)
    if (lt === null) continue
    const lh = echartsLegendHeight(lg, option, width)
    const ls = side(lg)
    let below = 0
    for (const t of titles) {
      const band = echartsTitleBand(t, height)
      if (!band) continue
      const ts = side(t)
      if ((ts === "left" && ls === "right") || (ts === "right" && ls === "left")) continue
      if (band[0] < lt + lh && lt < band[1] + ECHARTS_LEGEND_GAP) below = Math.max(below, band[1])
    }
    if (!below) continue
    const newTop = Math.ceil(below) + ECHARTS_LEGEND_GAP
    lg.top = newTop
    legendBottomMax = Math.max(legendBottomMax ?? 0, newTop + lh)
  }
  if (legendBottomMax === null) return
  const g = option.grid
  if (g !== undefined && (typeof g !== "object" || g === null)) return
  const grid = (g ?? {}) as Record<string, unknown>
  if (grid.top === undefined && grid.height === undefined && grid.show !== false) {
    const need = Math.ceil(legendBottomMax + ECHARTS_LEGEND_GAP)
    if (need > 65) option.grid = { ...grid, top: need }
  }
}

/** 解析 ECharts 源码（JSON option 或 {"option":…,"width":…,"height":…} 信封）：注入 animation:false；暗色主题
 *  追加色板注入（backgroundColor/textStyle/色板/轴色，用户显式配置优先）；标题/图例防重叠修正。 */
function parseEchartsOption(code: string, pal: DiagramPalette | null): { option: Record<string, unknown>; width: number; height: number } {
  let obj: unknown
  try {
    obj = lenientJsonParse(code)
  } catch (err) {
    throw new Error(
      `ECharts 源码必须是合法 JSON（键名与字符串一律双引号；不支持单引号/裸键名/…省略号缩写；值禁止函数，格式化用字符串模板如 "{b}: {c}"）：${err instanceof Error ? err.message : String(err)}`,
    )
  }
  if (typeof obj !== "object" || obj === null || Array.isArray(obj)) throw new Error("ECharts 源码必须是 JSON 对象（option）")
  const record = obj as Record<string, unknown>
  let option = record
  let width = 960
  let height = 600
  if (typeof record.option === "object" && record.option !== null && !Array.isArray(record.option)) {
    option = record.option as Record<string, unknown>
    const clampSize = (v: unknown): number | undefined =>
      typeof v === "number" && Number.isFinite(v) ? Math.min(4000, Math.max(200, Math.round(v))) : undefined
    width = clampSize(record.width) ?? width
    height = clampSize(record.height) ?? height
  }
  const merged: Record<string, unknown> = { ...(pal ? injectEchartsDark(option, pal) : option), animation: false }
  fixEchartsLegendOverlap(merged, width, height)
  return { option: merged, width, height }
}

/** ECharts 渲染缓存（源码+色板 → SVG；主题切换自然分键）。 */
const echartsCache = new Map<string, Promise<string>>()

/** 渲染 ECharts JSON option 为 SVG（SSR 模式，零 DOM 挂载）；option 非法抛错（供回传模型修正）。 */
async function renderEchartsSvg(code: string): Promise<string> {
  const pal = shouldUseTheme("echarts", code)
  const key = (pal?.key ?? "light") + "\u0000" + code
  let p = cacheGet(echartsCache, key)
  if (!p) {
    p = (async () => {
      const echarts = await loadEcharts()
      const { option, width, height } = parseEchartsOption(code, pal)
      const chart = echarts.init(null, null, { renderer: "svg", ssr: true, width, height })
      try {
        chart.setOption(option)
        const svg = chart.renderToSVGString()
        // 输出含文本/图形等用户数据：注入 DOM 前净化（与其余图表引擎同一防线）
        const clean = DOMPurify.sanitize(enforceReadableText(svg), { USE_PROFILES: { svg: true, svgFilters: true } })
        if (!clean) throw new Error("ECharts 渲染结果安全校验失败")
        return clean
      } finally {
        chart.dispose()
      }
    })()
    cacheSet(echartsCache, key, p)
  }
  try {
    return await p
  } catch (err) {
    echartsCache.delete(key) // 失败不缓存，允许重试
    throw err
  }
}

/** 动态加载失败兜底（最后一层防线）：引擎已全部改为 public/vendor/ 稳定文件名静态伺服，
 *  重建后 URL 不变、hash 分块 404 已从根上消除；此处兜底理论上仅极端场景（vendor 文件缺失/网络异常）
 *  触发——整页刷新一次恢复。 */
let staleChunkReloaded = false
function handleStaleChunk(err: unknown): void {
  if (staleChunkReloaded) return
  if (typeof err === "object" && err !== null && /Failed to fetch dynamically imported module/.test(String((err as { message?: unknown }).message ?? ""))) {
    staleChunkReloaded = true
    setTimeout(() => location.reload(), 300)
  }
}

/** 按图表语言分派渲染（show 图表分支 event.draw.render 与内容块展示共用）；未知语言显式报错引导换通道，
 *  不静默回退 PlantUML——服务端新增图表语言而前端为旧版本时，回退会把源码当 PlantUML 渲染出误导性错误。 */
export function renderDiagramSvg(format: DiagramFormat, code: string): Promise<string> {
  markEngineUsed(format) // 使用痕迹：下次访问的空闲预热只针对用过的引擎
  let p: Promise<string>
  switch (format) {
    case "mermaid":
      p = renderMermaidSvg(code)
      break
    case "d2":
      p = renderD2Svg(code)
      break
    case "echarts":
      p = renderEchartsSvg(code)
      break
    case "plantuml":
      p = renderPlantUmlSvg(code)
      break
    default:
      p = Promise.reject(new Error(`前端暂不支持图表语言「${String(format)}」（前端版本较旧或语言未识别），请改用 render=backend 渲染`))
  }
  p.catch(handleStaleChunk)
  return p
}

function showFallback(canvas: HTMLElement, code: string, message: string): void {
  // pre 包在 .diagram-error 内（命中其 pre 规则：pre-wrap + 自身滚动），zoom overflow:hidden 时不被裁
  const box = el("div", "diagram-error", message)
  const pre = el("pre")
  pre.textContent = code
  box.appendChild(pre)
  canvas.appendChild(box)
}

/* ---------- 查看/下载源码与渲染图片 ---------- */

/** 工具栏图标（16px 线性 SVG，跟随 currentColor）。 */
const ICON_FIT = '<svg viewBox="0 0 16 16"><path d="M3 3h3.5M3 3v3.5M13 3H9.5M13 3v3.5M3 13h3.5M3 13V9.5M13 13H9.5M13 13V9.5"/></svg>'
const ICON_MINUS = '<svg viewBox="0 0 16 16"><path d="M3 8h10"/></svg>'
const ICON_PLUS = '<svg viewBox="0 0 16 16"><path d="M3 8h10M8 3v10"/></svg>'
const ICON_DOWNLOAD = '<svg viewBox="0 0 16 16"><path d="M8 2v8m0 0L4.5 6.5M8 10l3.5-3.5M3 13h10"/></svg>'
const ICON_COPY = '<svg viewBox="0 0 16 16"><rect x="4.5" y="4.5" width="8" height="8" rx="1.5"/><path d="M11.5 3.5h-6a1.5 1.5 0 0 0-1.5 1.5v6"/></svg>'
const ICON_SOURCE = '<svg viewBox="0 0 16 16"><path d="M6 3.5 2.5 8l3.5 4.5M10 3.5l3.5 4.5-3.5 4.5"/></svg>'

/** 图标按钮：SVG 图标 + title 提示。 */
function iconButton(title: string, icon: string): HTMLButtonElement {
  const btn = el("button")
  tip(btn, title)
  btn.innerHTML = icon
  return btn
}

/** 按钮成功反馈：图标变 ✓ + 高亮，1.5s 后恢复。 */
function flashButton(btn: HTMLButtonElement, label: string): void {
  const orig = btn.innerHTML
  const origTitle = btn.title
  btn.innerHTML = '<svg viewBox="0 0 16 16"><path d="M3 8.5l3.5 3.5L13 4.5"/></svg>'
  tip(btn, label)
  btn.classList.add("ok")
  setTimeout(() => {
    btn.innerHTML = orig
    tip(btn, origTitle)
    btn.classList.remove("ok")
  }, 1500)
}

/** 触发浏览器下载（Blob）。 */
function downloadBlob(blob: Blob, filename: string): void {
  const a = document.createElement("a")
  a.href = URL.createObjectURL(blob)
  a.download = filename
  desktopDownloadHint(filename)
  a.click()
  setTimeout(() => URL.revokeObjectURL(a.href), 1000)
}

function safeName(name: string): string {
  return (name || "diagram").replace(/\.[^.]+$/, "")
}

/** 下载图表源码（扩展名按图表语言）。 */
export function downloadDiagramSource(code: string, name: string, format: DiagramFormat): void {
  downloadBlob(new Blob([code], { type: "text/plain;charset=utf-8" }), `${safeName(name)}.${DIAGRAM_EXT_FOR[format]}`)
}

/** 将渲染出的 SVG 转为 PNG 并下载（本地绘制，无网络；3x 超采样输出高清图，低性能模式降为 1.5x 减少绘制开销；
 *  暗色主题先垫色板底色——SVG 透明区域落在白色画布上会呈现暗底鐢白，垫底后导出图与页面观感一致）。 */
export async function downloadPumlPng(svg: string, name: string, code = "", format: DiagramFormat = "plantuml"): Promise<void> {
  // 垫底与渲染一致：显式颜色回退时垫白（引擎默认浅底配色），否则垫暗色色板底（透明区不镂白）
  const bg = hasExplicitColors(format, code) ? FALLBACK_BG : currentPalette()?.bg
  const img = new Image()
  const svgUrl = URL.createObjectURL(new Blob([svg], { type: "image/svg+xml;charset=utf-8" }))
  try {
    await new Promise<void>((resolve, reject) => {
      img.onload = () => resolve()
      img.onerror = () => reject(new Error("SVG 加载失败"))
      img.src = svgUrl
    })
    const w = img.naturalWidth || 800
    const h = img.naturalHeight || 600
    // SVG 为矢量：按 3x 超采样绘制得到高清 PNG；超大图按 canvas 尺寸上限自动降倍率
    const SCALE = isLowPower() ? 1.5 : 3
    const MAX_DIM = 8192
    const scale = Math.min(SCALE, MAX_DIM / Math.max(w, h))
    const canvas = document.createElement("canvas")
    canvas.width = Math.max(1, Math.round(w * scale))
    canvas.height = Math.max(1, Math.round(h * scale))
    const ctx = canvas.getContext("2d")
    if (!ctx) throw new Error("canvas 不可用")
    if (bg) {
      ctx.fillStyle = bg
      ctx.fillRect(0, 0, w, h)
    }
    ctx.scale(scale, scale)
    ctx.drawImage(img, 0, 0, w, h)
    const png = canvas.toBlob ? await new Promise<Blob | null>((resolve) => canvas.toBlob(resolve, "image/png")) : null
    if (!png) throw new Error("PNG 编码失败")
    downloadBlob(png, `${safeName(name)}.png`)
  } finally {
    URL.revokeObjectURL(svgUrl)
  }
}

/** 将渲染出的 SVG 转为 PNG 复制到剪贴板（2x 超采样，本地绘制；低性能模式降为 1x；暗色主题垫色板底色，同 downloadPumlPng）。 */
async function copyPngToClipboard(svg: string, code = "", format: DiagramFormat = "plantuml"): Promise<void> {
  if (!navigator.clipboard?.write) throw new Error("当前环境不支持复制图片")
  const bg = hasExplicitColors(format, code) ? FALLBACK_BG : currentPalette()?.bg
  const img = new Image()
  const svgUrl = URL.createObjectURL(new Blob([svg], { type: "image/svg+xml;charset=utf-8" }))
  try {
    await new Promise<void>((resolve, reject) => {
      img.onload = () => resolve()
      img.onerror = () => reject(new Error("SVG 加载失败"))
      img.src = svgUrl
    })
    const w = img.naturalWidth || 800
    const h = img.naturalHeight || 600
    const SCALE = isLowPower() ? 1 : 2
    const MAX_DIM = 8192
    const scale = Math.min(SCALE, MAX_DIM / Math.max(w, h))
    const canvas = document.createElement("canvas")
    canvas.width = Math.max(1, Math.round(w * scale))
    canvas.height = Math.max(1, Math.round(h * scale))
    const ctx = canvas.getContext("2d")
    if (!ctx) throw new Error("canvas 不可用")
    if (bg) {
      ctx.fillStyle = bg
      ctx.fillRect(0, 0, w, h)
    }
    ctx.scale(scale, scale)
    ctx.drawImage(img, 0, 0, w, h)
    const png = await new Promise<Blob | null>((resolve) => canvas.toBlob(resolve, "image/png"))
    if (!png) throw new Error("PNG 编码失败")
    await navigator.clipboard.write([new ClipboardItem({ "image/png": png })])
  } finally {
    URL.revokeObjectURL(svgUrl)
  }
}

/** 源码查看弹窗（只读 + 复制 + 下载源码，扩展名按图表语言）。 */
function openSourceView(code: string, name: string, format: DiagramFormat): void {
  const overlay = el("div", "preview-overlay")
  const card = el("div", "preview-card")
  const head = el("div", "preview-head")
  head.append(el("span", "preview-title", `${DIAGRAM_LABEL[format]} 源码 · ${name}`))
  const closeBtn = el("button", "preview-close", "✕")
  tip(closeBtn, "关闭（Esc）")
  head.appendChild(closeBtn)
  const body = el("div", "preview-body")
  const editor = el("textarea", "diagram-editor")
  editor.value = code
  editor.readOnly = true
  editor.style.minHeight = "60vh"
  const actions = el("div", "diagram-toolbar")
  const copy = el("button", undefined, "复制")
  copy.onclick = async () => {
    try {
      await copyText(code)
      copy.textContent = "已复制 ✓"
      setTimeout(() => (copy.textContent = "复制"), 1500)
    } catch {
      toast("复制失败")
    }
  }
  const dl = el("button", undefined, `下载 .${DIAGRAM_EXT_FOR[format]}`)
  dl.onclick = () => downloadDiagramSource(code, name, format)
  actions.append(copy, dl)
  body.append(editor, actions)
  card.append(head, body)
  overlay.appendChild(card)
  document.body.appendChild(overlay)
  function close(): void {
    overlay.remove()
    popKeyScope(scopeId)
  }
  const scopeId = pushEscScope("main.diagramSource", "关闭图表源码弹窗", close)
  closeBtn.onclick = close
  overlay.onclick = (ev) => {
    if (ev.target === overlay) close()
  }
}

/** 下载当前图表的 PNG（渲染后）。 */
async function downloadCurrentPng(code: string, name: string, format: DiagramFormat): Promise<void> {
  try {
    const svg = await renderDiagramSvg(format, code)
    await downloadPumlPng(svg, name, code, format)
  } catch (err) {
    toast(`下载图片失败：${(err as Error).message}`)
  }
}

// 空闲预热本地渲染引擎（PlantUML 6.8MB + mermaid 3.4MB + echarts 1.1MB 懒加载）：避免首次 draw 调用时引擎加载吃掉 5 秒渲染窗口。
// 只预热**本机实际用过的**引擎（痕迹由 markEngineUsed 记录）：无图表使用史的会话首屏不下载任何引擎；
// D2（8MB WASM）加载开销大且架构图频率低，不预热；低性能模式跳过预热（引擎内存/加载开销大），首次渲染由消息流触发。
// 防御：测试环境可能存在缺 addEventListener 的 window 泄漏 stub（同 sticky-scroll 的 window 防护）
if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
  window.addEventListener(
    "load",
    () => {
      if (isLowPower()) return
      const used = usedEngines()
      if (!used.size) return
      const raf = window as { requestIdleCallback?: (cb: () => void, o?: { timeout: number }) => void }
      const schedule = raf.requestIdleCallback ? (cb: () => void) => raf.requestIdleCallback!(cb, { timeout: 3000 }) : (cb: () => void) => setTimeout(cb, 800)
      schedule(() => {
        const loaders = { plantuml: loadPlantUml, mermaid: loadMermaid, echarts: loadEcharts } as const
        for (const engine of Object.keys(loaders) as Array<keyof typeof loaders>) {
          if (used.has(engine)) void loaders[engine]().catch(() => {})
        }
      })
    },
    { once: true },
  )
}

/** 缩略图渲染：小尺寸展示（CSS 约束）。渲染失败不把错误细节暴露到主页面（仅占位提示，详情进查看器/控制台）。 */
async function renderThumbnail(canvas: HTMLElement, code: string, format: DiagramFormat): Promise<void> {
  try {
    const svg = await renderDiagramSvg(format, code)
    canvas.innerHTML = svg
  } catch (err) {
    console.error("diagram thumb failed:", err)
    canvas.appendChild(el("div", "diagram-error", "图表渲染失败，点击查看详情"))
  }
}

/* ---------- 主题切换重绘：图表配色跟随 UI 主题，已挂载的卡片在 gebai:theme-change 时重绘 ---------- */

/** 已挂载图表的重绘器集合（卡片卸载时自移除，见 redraw 的 else 分支）。 */
const mountedRedraws = new Set<() => void>()

/** 主题变化监听惰性安装（首张图表挂载时安装一次）。 */
let themeSyncBound = false
function bindThemeSyncOnce(): void {
  if (themeSyncBound) return
  themeSyncBound = true
  // 含人民币面额/亚克力亮暗切换（均派发同一事件）；通知不携带 detail，重绘时自行读当前色板
  document.addEventListener("gebai:theme-change", () => {
    for (const fn of [...mountedRedraws]) fn()
  })
}

/** 消息流内图表卡片：缩略图 + 文件名；悬浮时右下角显示复制/下载图标；点击缩略图/文件名进入全屏查看器。 */
export async function renderDiagram(container: HTMLElement, b: Extract<ContentBlock, { type: "diagram" }>) {
  const format = (b.format ?? "plantuml") as DiagramFormat
  const box = el("div", "diagram diagram-card")

  const thumb = el("div", "diagram-thumb")
  // 显式颜色回退时垫白底（引擎默认配色假定浅底；叠在暗色卡片上需白底才可读）
  if (hasExplicitColors(format, b.code)) thumb.style.cssText = fallbackBackgroundCss()
  tip(thumb, "点击查看大图")
  box.appendChild(thumb)

  const title = el("div", "diagram-title clickable", b.name || "图表")
  box.appendChild(title)

  // 悬浮操作：右下角复制/下载图标（点击不触发打开查看器）
  const hoverBar = el("div", "diagram-hover-bar")
  const copyBtn = iconButton("复制图片", ICON_COPY)
  const dlBtn = iconButton("下载图片", ICON_DOWNLOAD)
  hoverBar.append(copyBtn, dlBtn)
  box.appendChild(hoverBar)
  container.appendChild(box)

  let lastKey: string | null = null
  const render = async (code: string, themeAware = false) => {
    const key = (hasExplicitColors(format, code) ? "fallback" : currentPalette()?.key) ?? "light"
    if (themeAware && key === lastKey) return // 同色板不重绘（缓存命中零成本，但 DOM 重写也省）
    lastKey = key
    thumb.style.cssText = hasExplicitColors(format, code) ? fallbackBackgroundCss() : ""
    thumb.innerHTML = ""
    await renderThumbnail(thumb, code, format)
  }
  const open = () => openViewer(b.code, b.name || "图表", format)

  // 始终默认渲染缩略图（本地引擎懒加载 + 失败占位提示，不阻塞消息流）；渲染失败/成功均可点击进查看器
  thumb.onclick = open
  title.onclick = open
  await render(b.code)
  // 主题切换重绘：卡片仍在消息流内才重绘（已移除的卡片自移除重绘器；虚拟列表外的卡片由重新挂载自然渲染）
  bindThemeSyncOnce()
  const redraw = () => {
    if (thumb.isConnected) void render(b.code, true)
    else mountedRedraws.delete(redraw)
  }
  mountedRedraws.add(redraw)
  copyBtn.onclick = (e) => {
    e.stopPropagation()
    void (async () => {
      try {
        const svg = await renderDiagramSvg(format, b.code)
        await copyPngToClipboard(svg, b.code, format)
        flashButton(copyBtn, "已复制到剪贴板")
      } catch (err) {
        toast(`复制图片失败：${(err as Error).message}`)
      }
    })()
  }
  dlBtn.onclick = (e) => {
    e.stopPropagation()
    void downloadCurrentPng(b.code, b.name || "图表", format)
  }
}

/** 全屏查看器共享骨架：预览遮罩 + 单栏工具栏（缩放组 + 操作组 + 关闭），图表/图片查看器共用。 */
function viewerShell(name: string, actions: { copy: () => void; download: () => void; source?: () => void }) {
  const overlay = el("div", "preview-overlay")
  const card = el("div", "preview-card diagram-preview")
  const toolbar = el("div", "diagram-zoom-toolbar")
  const titleEl = el("span", "preview-title", name)
  const fit = iconButton("还原视图", ICON_FIT)
  const zoomOut = iconButton("缩小", ICON_MINUS)
  const zoomIn = iconButton("放大", ICON_PLUS)
  const copyBtn = iconButton("复制图片", ICON_COPY)
  const dlBtn = iconButton("下载图片", ICON_DOWNLOAD)
  const srcBtn = actions.source ? iconButton("查看源码", ICON_SOURCE) : null
  const closeBtn = el("button", "preview-close", "✕")
  tip(closeBtn, "关闭（Esc）")
  // 分组：缩放一组（放大/缩小/还原），操作一组（复制/下载/源码）
  const zoomGroup = el("div", "diagram-toolbar-group")
  zoomGroup.append(zoomIn, zoomOut, fit)
  const actionGroup = el("div", "diagram-toolbar-group")
  actionGroup.append(copyBtn, dlBtn)
  if (srcBtn) actionGroup.appendChild(srcBtn)
  toolbar.append(titleEl, zoomGroup, actionGroup, closeBtn)
  const body = el("div", "preview-body")
  const zoom = el("div", "diagram-zoom")
  body.appendChild(zoom)
  card.append(toolbar, body)
  overlay.appendChild(card)
  document.body.appendChild(overlay)

  const zoomCtl = bindViewerZoom(body, zoom)
  function close(): void {
    overlay.remove()
    zoomCtl.dispose()
    popKeyScope(scopeId)
  }
  const scopeId = pushEscScope("main.diagramViewer", "关闭图表查看器", close)
  closeBtn.onclick = close
  overlay.onclick = (ev) => {
    if (ev.target === overlay) close()
  }

  zoomIn.onclick = () => zoomCtl.centerZoom(1.25)
  zoomOut.onclick = () => zoomCtl.centerZoom(1 / 1.25)
  fit.onclick = zoomCtl.fitView
  copyBtn.onclick = () => void actions.copy()
  dlBtn.onclick = () => void actions.download()
  if (srcBtn) srcBtn.onclick = () => void actions.source!()

  return { body, zoom, close, zoomCtl, copyBtn }
}

/** 查看器画布缩放控制器：内容元素（svg/img）transform 视觉缩放 + zoom 容器撑开滚动区域；
 *  滚轮以光标为锚点缩放、鼠标拖拽平移、按钮以视口中心为锚点缩放。
 *  锚点经量测 zoom 盒实际屏幕位置推导（getBoundingClientRect）——flex 居中 margin/padding 下
 *  滚动几何原点与视口原点不重合，按 scrollLeft+视口偏移推锚点在「居中适应 → 溢出可滚动」
 *  过渡时会跳（指针下的内容点漂移），量测式任意阶段严格锚定。 */
function bindViewerZoom(body: HTMLElement, zoom: HTMLElement) {
  let scale = 1
  let baseW = 0 // 内容原始显示尺寸（缩放基准，不随 transform 变化）
  let baseH = 0
  let contentEl: Element | null = null

  /** 应用缩放：内容用 transform（视觉缩放），zoom 容器撑开滚动区域。 */
  const applyScale = (s: number) => {
    scale = Math.min(5, Math.max(0.2, s))
    if (!contentEl) return
    ;(contentEl as HTMLElement).style.transform = `scale(${scale})`
    zoom.style.width = `${baseW * scale}px`
    zoom.style.height = `${baseH * scale}px`
  }

  /** 视口坐标 (vx, vy) → 内容基准坐标（内容元素 transform-origin 0 0 铺满 zoom 盒，除以当前 scale）。 */
  const contentPoint = (vx: number, vy: number): [number, number] => {
    const zr = zoom.getBoundingClientRect()
    return [(vx - zr.left) / scale, (vy - zr.top) / scale]
  }

  /** 以内容基准坐标 (px, py) 为锚点缩放到 next：该点保持在视口 (vx, vy) 处。
   *  applyScale 后量测 zoom 盒新位置（flex 居中 margin 随溢出重新分布），锚点偏移转滚动量；
   *  无滚动余量的轴自然钳制（未溢出时保持居中）。 */
  const zoomAtPoint = (next: number, px: number, py: number, vx: number, vy: number) => {
    applyScale(next)
    const zr = zoom.getBoundingClientRect()
    body.scrollLeft = Math.max(0, Math.min(body.scrollWidth - body.clientWidth, body.scrollLeft + (zr.left + px * scale - vx)))
    body.scrollTop = Math.max(0, Math.min(body.scrollHeight - body.clientHeight, body.scrollTop + (zr.top + py * scale - vy)))
  }

  /** 按钮缩放：以视口中心为锚点。 */
  const centerZoom = (factor: number) => {
    const br = body.getBoundingClientRect()
    const vx = br.left + br.width / 2
    const vy = br.top + br.height / 2
    const [px, py] = contentPoint(vx, vy)
    zoomAtPoint(scale * factor, px, py, vx, vy)
  }

  /** 自动适应视口：初始状态放大到 125%（小图更清晰、不超屏），并居中显示。 */
  const fitView = () => {
    if (!contentEl || !baseW || !baseH) return
    const cw = body.clientWidth - 28 // 减去 padding
    const ch = body.clientHeight - 28
    scale = 1 // 重置基准后一次到位
    applyScale(Math.min(1.25, cw / baseW, ch / baseH))
    // 居中：图超出视口时让图中心落在视口中心；未超出时由 flex margin auto 居中
    body.scrollLeft = Math.max(0, (body.scrollWidth - body.clientWidth) / 2)
    body.scrollTop = Math.max(0, (body.scrollHeight - body.clientHeight) / 2)
  }

  /** 装载内容元素并固定原始尺寸（百分比宽度内容在 flex 容器内 getBoundingClientRect 可能解析为 0，尺寸由调用方给出）。 */
  const setContent = (found: Element, w: number, h: number) => {
    contentEl = found
    baseW = w
    baseH = h
    const st = (found as HTMLElement).style
    st.maxWidth = "none"
    st.width = `${w}px`
    st.height = `${h}px`
    st.transformOrigin = "0 0"
    st.transform = "scale(1)"
    zoom.style.width = `${w}px`
    zoom.style.height = `${h}px`
    // 空态占位 min-height 退场：显式定高后防止 240px 把小图区域撑出底部空白（图片不垂直居中）
    zoom.style.minHeight = "0px"
  }

  body.addEventListener(
    "wheel",
    (e) => {
      e.preventDefault()
      // 以光标位置为锚点缩放（量测式：任意缩放阶段指针下的内容点严格不动）
      const [px, py] = contentPoint(e.clientX, e.clientY)
      zoomAtPoint(scale * (e.deltaY < 0 ? 1.1 : 0.9), px, py, e.clientX, e.clientY)
    },
    { passive: false },
  )

  // 鼠标拖拽平移查看（抓取手势）
  let panning = false
  let panX = 0
  let panY = 0
  let panL = 0
  let panT = 0
  const onPanMove = (e: MouseEvent) => {
    if (!panning) return
    body.scrollLeft = panL - (e.clientX - panX)
    body.scrollTop = panT - (e.clientY - panY)
  }
  const onPanUp = () => {
    if (!panning) return
    panning = false
    body.classList.remove("panning")
  }
  body.addEventListener("mousedown", (e) => {
    if (e.button !== 0) return
    panning = true
    panX = e.clientX
    panY = e.clientY
    panL = body.scrollLeft
    panT = body.scrollTop
    body.classList.add("panning")
    e.preventDefault()
  })
  document.addEventListener("mousemove", onPanMove)
  document.addEventListener("mouseup", onPanUp)

  return {
    setContent,
    centerZoom,
    fitView,
    /** 关闭时解绑 document 级监听（body 上的监听随 overlay 移除一并销毁）。 */
    dispose: () => {
      document.removeEventListener("mousemove", onPanMove)
      document.removeEventListener("mouseup", onPanUp)
    },
  }
}

/** 图表全屏查看器：大图 + 单栏工具栏（标题/缩放/下载/源码/关闭），渲染失败显示错误与源码。 */
function openViewer(code: string, name: string, format: DiagramFormat) {
  const shell = viewerShell(name, {
    copy: () => {
      void (async () => {
        try {
          const svg = await renderDiagramSvg(format, code)
          await copyPngToClipboard(svg, code, format)
          flashButton(shell.copyBtn, "已复制到剪贴板")
        } catch (err) {
          toast(`复制图片失败：${(err as Error).message}`)
        }
      })()
    },
    download: () => void downloadCurrentPng(code, name, format),
    source: () => openSourceView(code, name, format),
  })
  /** 渲染代码到大图并初始化缩放。 */
  const renderCode = async (c: string) => {
    // 显式颜色回退：垫白底（引擎默认配色假定浅底；查看器背景是暗色卡片）
    shell.zoom.style.cssText = hasExplicitColors(format, c) ? fallbackBackgroundCss() : ""
    shell.zoom.innerHTML = ""
    shell.zoom.appendChild(el("div", "diagram-error", "渲染中…"))
    try {
      const svg = await renderDiagramSvg(format, c)
      shell.zoom.innerHTML = svg
    } catch (err) {
      shell.zoom.innerHTML = "" // 移除「渲染中…」占位
      showFallback(shell.zoom, c, `图表渲染失败（${(err as Error).message}），以下为源码`)
      return
    }
    const found = shell.zoom.querySelector("svg")
    if (found) {
      // 固定原始尺寸，缩放用 transform（保持光标/中心锚点）
      // 逻辑尺寸优先取 viewBox（无宽高属性/百分比宽度的 SVG 在 flex 容器内 getBoundingClientRect 可能解析为 0）
      const vb = (found as SVGSVGElement).viewBox?.baseVal
      const r = (found as SVGSVGElement).getBoundingClientRect()
      shell.zoomCtl.setContent(found, vb?.width && vb.width > 0 ? vb.width : r.width, vb?.height && vb.height > 0 ? vb.height : r.height)
    }
    shell.zoomCtl.fitView()
  }
  void renderCode(code)
  // 查看器开着时主题切换重绘（关闭随 overlay 移除，重绘器自动退场）
  bindThemeSyncOnce()
  const redraw = () => {
    if (shell.zoom.isConnected) void renderCode(code)
    else mountedRedraws.delete(redraw)
  }
  mountedRedraws.add(redraw)
}

/** 从同源图片 URL 复制到剪贴板（fetch 为 Blob 后按实际 MIME 写入）。 */
async function copyImageUrlToClipboard(url: string): Promise<void> {
  if (!navigator.clipboard?.write) throw new Error("当前环境不支持复制图片")
  const res = await fetch(url)
  if (!res.ok) throw new Error(`图片加载失败（HTTP ${res.status}）`)
  const blob = await res.blob()
  if (!blob.type.startsWith("image/")) throw new Error("图片资源不可用")
  await navigator.clipboard.write([new ClipboardItem({ [blob.type]: blob })])
}

/** 触发同源图片 URL 下载（download 属性仅对同源生效；会话 tmp/ 图片满足）。 */
function downloadImageUrl(url: string, filename: string): void {
  const a = document.createElement("a")
  a.href = url
  a.download = filename
  desktopDownloadHint(filename)
  a.click()
}

/** 图片全屏查看器（show 图表分支 render=backend 产出的 PNG 图片块等）：与图表查看器同骨架，
 *  图片直显 + 缩放/平移/复制/下载。 */
export function openImageViewer(url: string, name: string) {
  const shell = viewerShell(name, {
    copy: () => {
      void (async () => {
        try {
          await copyImageUrlToClipboard(url)
          flashButton(shell.copyBtn, "已复制到剪贴板")
        } catch (err) {
          toast(`复制图片失败：${(err as Error).message}`)
        }
      })()
    },
    download: () => downloadImageUrl(url, `${safeName(name)}.png`),
  })
  shell.zoom.appendChild(el("div", "diagram-error", "渲染中…"))
  const img = new Image()
  img.alt = name
  img.onload = () => {
    shell.zoom.innerHTML = ""
    shell.zoom.appendChild(img)
    shell.zoomCtl.setContent(img, img.naturalWidth || 800, img.naturalHeight || 600)
    shell.zoomCtl.fitView()
  }
  img.onerror = () => {
    shell.zoom.innerHTML = ""
    showFallback(shell.zoom, name, "图片加载失败")
  }
  img.src = url
}
