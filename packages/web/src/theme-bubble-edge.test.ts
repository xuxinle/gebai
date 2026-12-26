import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"
import { BUILTIN_THEMES } from "./theme-core"

/**
 * 主题气泡/输入条的**边框**契约（两条，都对应肉眼可见的缺陷）。
 *
 * 一、渐变底 + 边框必须声明 `background-origin: border-box`：
 *  CSS 里渐变默认按 **padding-box** 定位（尺寸 = 内边距盒），但背景区是 **border-box**（含边框带），
 *  于是背景在 border 带上被「拉伸重采样」——圆角两端各露出一段异色色带（渐变端点色被拉成直条，
 *  视觉上像左右各贴了一条错色的边）。实测 4 套主题中招（aether/aurora/cny/qinhan），
 *  修后左右边带与内侧的色差从 Δ320/333 → Δ46/35（Δ=|ΔR|+|ΔG|+|ΔB|，4× 截图采样）。
 *
 * 二、`border` 不得与同色 `inset 环`（`inset 0 0 0 Npx`）叠在同一条圆角弧上：
 *  两者各画一条 1px 线，中间隔着一条暗缝，拐角处显「双层描边」（聚焦态的输入条最明显：
 *  3px 外环 + 1px inset 环 + 1px border 三道线）。
 *
 * 只守形态（有没有声明、是否同色叠层），不锁具体色值——色值是主题的审美域。
 */

const THEMES_DIR = join(import.meta.dirname, "themes")

/** 读主题 CSS 里某选择器的规则体（同名多次出现时按顺序合并，与浏览器的级联方向一致）。 */
function rulesOf(css: string, selector: string): string[] {
  const out: string[] = []
  const needle = selector
  let idx = 0
  while ((idx = css.indexOf(needle, idx)) >= 0) {
    const brace = css.indexOf("{", idx)
    if (brace < 0) break
    const end = css.indexOf("}", brace)
    if (end < 0) break
    // 只取「选择器列表末尾正好是这个选择器」（或其前后有空白/逗号）
    const head = css.slice(idx, brace)
    if (/(^|,)\s*$/.test(head.trim()) || head.trim() === needle || head.trim().startsWith(needle)) {
      out.push(css.slice(brace + 1, end))
    }
    idx = brace + 1
  }
  return out
}

/** `--user-grad` 等令牌在各主题根块里的值（用来判断 `background: var(--user-grad)` 是不是渐变）。 */
function rootTokens(css: string, id: string): Record<string, string> {
  const m = new RegExp(`\\[data-theme="${id}"\\]\\s*\\{([\\s\\S]*?)\\n\\}`).exec(css)
  const out: Record<string, string> = {}
  if (!m) return out
  for (const mm of m[1]!.matchAll(/(--[a-z0-9-]+)\s*:\s*([^;]+);/g)) out[mm[1]!] = mm[2]!.trim()
  return out
}

/** 该规则体是否用了渐变背景（`linear-gradient(...)` 或引用了渐变型令牌）。 */
function usesGradient(body: string, tokens: Record<string, string>): boolean {
  if (/gradient\(/.test(body)) return true
  for (const m of body.matchAll(/var\((--[a-z0-9-]+)\)/g)) {
    const v = tokens[m[1]!]
    if (v && /gradient\(/.test(v)) return true
  }
  return false
}

const GRADIENT_SELECTORS = [".msg.user .bubble", "#send"] as const

describe("主题边框契约一：渐变气泡/按钮必须声明 background-origin: border-box", () => {
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const css = readFileSync(join(THEMES_DIR, `${t.id}.css`), "utf8")
      const tokens = rootTokens(css, t.id)
      for (const sel of GRADIENT_SELECTORS) {
        for (const body of rulesOf(css, `[data-theme="${t.id}"] ${sel}`)) {
          if (!usesGradient(body, tokens)) continue // 纯色底不涉及重采样
          if (!/\bborder\s*:\s*[^;]*\d/.test(body)) continue // 无边框则背景区就是填充区
          expect(
            /background-origin\s*:\s*border-box/.test(body),
            `${t.id} 的 ${sel} 用了渐变 + 边框却没声明 background-origin: border-box` +
              `（渐变会按 padding-box 定位却铺满 border-box，圆角两端露出异色边）`,
          ).toBe(true)
        }
      }
    })
  }
})

describe("主题边框契约二：输入条聚焦态不叠「边框 + inset 环」（同弧双线）", () => {
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const css = readFileSync(join(THEMES_DIR, `${t.id}.css`), "utf8")
      for (const body of rulesOf(css, `[data-theme="${t.id}"] .composer-row:focus-within`)) {
        const shadow = /box-shadow\s*:\s*([^;]+);/.exec(body)?.[1] ?? ""
        // 环 = `0 0 0 Npx`（含 inset 或外扩）；只有 border 那一条轮廓才该是硬线
        expect(
          /inset\s+0\s+0\s+0\s+[1-9]/.test(shadow),
          `${t.id} 的 .composer-row:focus-within 在 box-shadow 里叠了 inset 环：` +
            `与 1px border 在同一条圆角弧上各画一条线，拐角处显双层描边`,
        ).toBe(false)
      }
    })
  }
})
