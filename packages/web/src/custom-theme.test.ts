import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"
import { BUILTIN_THEMES, THEMES, THEME_ID_RE, registerCustomThemes } from "./theme-core"

/**
 * 二开域主题的**跨层一致性**契约。
 *
 * 这里守的不是某个函数行为，而是三处必须同口径、却在代码上互不相邻的约定——它们任一处漂移
 * 都不报错，只表现为「配了没生效」或「样式放了但页面还是老配色」：
 *
 * 1. `custom/web/themes/<id>.css` 的选择器 `[data-theme="<id>"]` 必须与 `gebai.config.js` 里声明的
 *    id 一致（不一致时主题名在面板里可选、CSS 也加载了，但一个令牌都不命中——页面回落到 :root
 *    深色兜底，看着像「主题写坏了」）；
 * 2. 声明的 id 必须过 `THEME_ID_RE`（否则 `registerCustomThemes` 静默丢弃，注册表里没有它）；
 * 3. 服务端 `routes/static.ts` 的 id 形态正则必须与前端 `THEME_ID_RE` 同口径——放宽/收紧任何一侧，
 *    `GEBAI_UI_STYLE` 能设的主题与面板能选的主题就会分叉。
 */

const CUSTOM_WEB = join(import.meta.dirname, "..", "..", "..", "custom", "web")
const SERVER_STATIC = join(import.meta.dirname, "..", "..", "server", "src", "routes", "static.ts")

/** 读二开配置文件里的 themes 声明（配置文件是给浏览器跑的普通脚本，这里按文本解析出 `themes` 数组）。
 *
 * 文件不存在 = 本仓未启用任何二开主题，返回空——这是**框架基线状态**（custom/ 出厂只有示例模板，
 * 生效文件由部署方复制启用），下面的校验按「无待校验项」处理，不把基线当成缺陷。
 */
function declaredThemes(): Array<{ id: string; variants: string[] }> {
  let src: string
  try {
    src = readFileSync(join(CUSTOM_WEB, "gebai.config.js"), "utf8")
  } catch {
    return []
  }
  const m = /themes\s*:\s*\[([\s\S]*?)\n\s*\]\s*,?\s*\n\}/.exec(src)
  if (!m) return []
  /* 按主题条目切段，再取各自的 variants：切分点必须限定在**主题层级**的 `id:`（缩进 ≤ 6 空格），
     否则变体条目的 id（缩进更浅的写法也算）会被当成主题 id，后续就去找 light.css/dark.css。 */
  const body = m[1]!
  const out: Array<{ id: string; variants: string[] }> = []
  const starts: Array<{ id: string; at: number }> = []
  for (const hit of body.matchAll(/\{\s*\n(\s*)id\s*:\s*["']([^"']+)["']/g)) {
    if ((hit[1] ?? "").length > 6) continue // 变体条目：更深一层
    starts.push({ id: hit[2]!, at: hit.index! })
  }
  for (let i = 0; i < starts.length; i++) {
    const chunk = body.slice(starts[i]!.at, starts[i + 1]?.at ?? body.length)
    const vm = /variants\s*:\s*\[([\s\S]*?)\]/.exec(chunk)
    const variants = vm ? [...vm[1]!.matchAll(/id\s*:\s*["']([^"']+)["']/g)].map((x) => x[1]!) : []
    out.push({ id: starts[i]!.id, variants })
  }
  return out
}

describe("二开域主题：样式与声明一致", () => {
  test("gebai.config.js 声明的每个主题都有对应的 themes/<id>.css", () => {
    const declared = declaredThemes()
    if (declared.length === 0) return // 未启用二开主题（框架基线）：无待校验项
    for (const { id } of declared) {
      const css = join(CUSTOM_WEB, "themes", `${id}.css`)
      expect(() => readFileSync(css, "utf8"), `${id} 缺样式文件 themes/${id}.css`).not.toThrow()
    }
  })

  test("声明的 id 全部通过形态校验（否则注册时会被静默丢弃）", () => {
    for (const { id } of declaredThemes()) expect(THEME_ID_RE.test(id), `${id} 不是合法主题 id`).toBe(true)
  })

  test("主题 CSS 的选择器与声明的 id 一致（否则令牌一个都不命中）", () => {
    for (const { id } of declaredThemes()) {
      const css = readFileSync(join(CUSTOM_WEB, "themes", `${id}.css`), "utf8")
      expect(css, `${id}.css 里没有 [data-theme="${id}"] 规则`).toContain(`[data-theme="${id}"]`)
    }
  })

  test("主题 CSS 覆盖了必需令牌（缺一个就有组件用 :root 深色兜底值）", () => {
    // 与 packages/web/src/themes/ 任一内置主题的变量块同口径：这些令牌被全局样式直接引用，
    // 漏写不会报错——该处就退回 :root（深色）的兜底值，在浅色主题上一眼可见（如浅色主题里
    // 出现深色输入框）。只查「有没有定义」，不锁具体色值（那是主题的审美域）。
    const REQUIRED = [
      "--bg", "--bg-elev", "--bg-elev-2", "--bg-hover", "--bg-active", "--bg-inset",
      "--border", "--border-strong",
      "--text", "--text-muted", "--text-faint",
      "--accent", "--accent-hover", "--accent-soft", "--on-accent",
      "--success", "--danger", "--warning", "--tool",
      "--user-grad", "--nav-active",
      "--radius-sm", "--radius-md", "--radius-lg", "--radius-msg",
      "--shadow-sm", "--shadow-md", "--shadow-pop",
      "--font-ui", "--font-mono", "--font-size", "--transition",
    ]
    for (const { id } of declaredThemes()) {
      const css = readFileSync(join(CUSTOM_WEB, "themes", `${id}.css`), "utf8")
      // 只看令牌定义块（第一个 [data-theme="id"] { … }）：组件级规则里同名的 var() 引用不算定义
      const start = css.indexOf(`[data-theme="${id}"] {`)
      expect(start, `${id}.css 缺令牌定义块`).toBeGreaterThanOrEqual(0)
      const block = css.slice(start, css.indexOf("}", start))
      for (const token of REQUIRED) expect(block, `${id} 缺令牌 ${token}`).toContain(`${token}:`)
    }
  })
})

describe("二开域主题：注册后进入主题表", () => {
  test("出厂声明能在运行时成功注册（面板可选 + 可被 GEBAI_UI_STYLE 指定）", () => {
    const declared = declaredThemes()
    const ids = registerCustomThemes(declared.map((d) => ({ ...d, label: "x", swatch: "#000" })))
    expect(ids).toEqual(declared.map((d) => d.id))
    for (const id of ids) expect(THEMES.some((t) => t.id === id), `${id} 未进入主题表`).toBe(true)
    // 收尾：主题表是模块级共享状态，还原成内置表，避免串到其他用例
    THEMES.splice(0, THEMES.length, ...BUILTIN_THEMES.map((t) => ({ ...t })))
  })
})

describe("二开域主题：前后端 id 形态同口径", () => {
  test("服务端 UI_STYLE_ID_RE 与前端 THEME_ID_RE 完全相同", () => {
    const src = readFileSync(SERVER_STATIC, "utf8")
    const m = /const UI_STYLE_ID_RE = (\/[^\n]*?\/[a-z]*)/.exec(src)
    expect(m, "服务端未找到 UI_STYLE_ID_RE（改名时同步此测试）").not.toBeNull()
    const serverRe = new RegExp(m![1]!.slice(1, m![1]!.lastIndexOf("/")), m![1]!.slice(m![1]!.lastIndexOf("/") + 1))
    // 两侧对同一批样本给出一致判定（含注入形态）
    const samples = [
      "byd-ai", "a", "theme2", "x".repeat(32),
      "", "Byd", "byd_ai", "byd.ai", "../escape", "a/b", "a b", "-lead", "x".repeat(33), "</script>",
    ]
    for (const s of samples) {
      expect(serverRe.test(s), `形态判定分叉：${JSON.stringify(s)}`).toBe(THEME_ID_RE.test(s))
    }
  })
})

describe("二开域主题：变档（亮/暗）声明与样式一致", () => {
  test("声明的每个变体在主题 CSS 里都有对应的 data-variant 选择器", () => {
    for (const { id, variants } of declaredThemes()) {
      if (variants.length === 0) continue
      const css = readFileSync(join(CUSTOM_WEB, "themes", `${id}.css`), "utf8")
      for (const v of variants) {
        // 变体值带主题 id 前缀（`<themeId>:<variant>`），CSS 选择器必须同形——
        // 写成只匹配档位名（[data-variant="dark"]）会命中别的主题，写成裸档位也匹配不上实际属性值。
        expect(css, `${id}.css 缺 [data-variant="${id}:${v}"] 规则`).toContain(`[data-variant="${id}:${v}"]`)
      }
    }
  })

  test("非默认档必须重定义 --bg（否则两档观感相同，切了像没反应）", () => {
    for (const { id, variants } of declaredThemes()) {
      if (variants.length <= 1) continue
      const css = readFileSync(join(CUSTOM_WEB, "themes", `${id}.css`), "utf8")
      // 默认档用主题基态令牌块；其余每一档都要自带 --bg，形成独立的明暗底
      for (const v of variants.slice(1)) {
        const at = css.indexOf(`[data-theme="${id}"][data-variant="${id}:${v}"] {`)
        expect(at, `${id} 的 ${v} 档缺令牌块`).toBeGreaterThanOrEqual(0)
        const block = css.slice(at, css.indexOf("}", at))
        for (const token of ["--bg", "--bg-elev", "--text", "--border", "--accent"]) {
          expect(block, `${id} 的 ${v} 档缺令牌 ${token}`).toContain(`${token}:`)
        }
      }
    }
  })
})
