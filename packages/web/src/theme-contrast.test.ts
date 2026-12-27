import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"
import { BUILTIN_THEMES } from "./theme-core"
import { contrastRatio, luminance } from "./diagram-theme"

/**
 * 内置主题的可读性契约：**弱文字色（--text-faint）对各层背景 ≥ 4.5:1**（WCAG AA 正文线）。
 *
 * 为什么单列一条：主题是「审美域」，色值本身不该被锁死；但 `--text-faint` 是时间戳、
 * 输入框占位符、主题面板副标题、代码注释这些**要读的小字**的颜色，一旦低于 AA 线，
 * 不是「风格淡雅」而是「看不清」——而且改色不会报错，只有打开页面看一眼才知道。
 * 实测过的现状：10 套主题里 7 套低于 4.5（最低的 ink 2.37、synthwave/matrix 2.4）。
 *
 * 量法：把主题根的 `--bg`/`--bg-elev`/`--bg-elev-2` 当作**实际呈现的底色**——
 * 半透明令牌（acrylic 的 rgba）按主题声明的 body 底色合成为不透明等效色再算，
 * 与浏览器里 getComputedStyle 的合成口径一致。
 *
 * 只守阈值，不锁色值：主题想怎么调色随你，只要不低于可读线。
 */

const THEMES_DIR = join(import.meta.dirname, "themes")

/** 读一个主题 CSS 里「根令牌块」的声明（第一个 `[data-theme="<id>"] { … }`）。 */
function rootBlock(id: string): Record<string, string> {
  const css = readFileSync(join(THEMES_DIR, `${id}.css`), "utf8")
  const m = new RegExp(`\\[data-theme="${id}"\\]\\s*\\{([\\s\\S]*?)\\n\\}`).exec(css)
  expect(m, `${id}.css 缺令牌定义块`).not.toBeNull()
  const out: Record<string, string> = {}
  for (const mm of m![1]!.matchAll(/(--[a-z0-9-]+)\s*:\s*([^;]+);/g)) out[mm[1]!] = mm[2]!.trim()
  return out
}

/** #rgb / #rrggbb / rgba() → [r,g,b,a]。 */
function parseColor(s: string): [number, number, number, number] | null {
  const t = s.trim()
  const m = /^rgba?\(([^)]+)\)$/.exec(t)
  if (m) {
    const p = m[1]!.split(",").map((x) => parseFloat(x))
    if (p.some((v) => Number.isNaN(v))) return null
    return [p[0]!, p[1]!, p[2]!, p[3] ?? 1]
  }
  const h = t.replace(/^#/, "")
  const full = h.length === 3 ? h.replace(/./g, (c) => c + c) : h
  if (!/^[0-9a-fA-F]{6}$/.test(full)) return null
  return [parseInt(full.slice(0, 2), 16), parseInt(full.slice(2, 4), 16), parseInt(full.slice(4, 6), 16), 1]
}

function toHex([r, g, b]: number[]): string {
  return `#${[r, g, b].map((v) => Math.max(0, Math.min(255, Math.round(v!))).toString(16).padStart(2, "0")).join("")}`
}

/** 半透明前景按底层合成（不透明等效色）。 */
function over(fg: [number, number, number, number], bg: [number, number, number]): [number, number, number] {
  return [fg[0] * fg[3] + bg[0] * (1 - fg[3]), fg[1] * fg[3] + bg[1] * (1 - fg[3]), fg[2] * fg[3] + bg[2] * (1 - fg[3])]
}

/** 主题的 body 底色（仅当 --bg 等令牌是半透明时才需要：拿 body 的 background-color 做合成底）。
 *  解析不出（body 用了渐变 / 变量 / 没声明 background-color）时返回 null，调用方按“不透明”处理。 */
function bodyBgOf(id: string): [number, number, number] | null {
  const css = readFileSync(join(THEMES_DIR, `${id}.css`), "utf8")
  const m = new RegExp(`\\[data-theme="${id}"\\] body\\s*\\{[^}]*background-color:\\s*([^;]+);`).exec(css)
  const c = m ? parseColor(m[1]!) : null
  return c ? [c[0], c[1], c[2]] : null
}

/** 主题在各层底色上的实际呈现：--bg / --bg-elev / --bg-elev-2（半透明按 body 底合成）。 */
function surfacesOf(id: string): Array<[string, [number, number, number]]> {
  const block = rootBlock(id)
  const body = bodyBgOf(id) ?? ([0, 0, 0] as [number, number, number])
  const out: Array<[string, [number, number, number]]> = []
  for (const token of ["--bg", "--bg-elev", "--bg-elev-2"]) {
    const raw = block[token]
    if (!raw) continue
    const c = parseColor(raw)
    if (!c) continue
    out.push([token, c[3] < 1 ? over(c, body) : [c[0], c[1], c[2]]])
  }
  return out
}

describe("内置主题可读性：--text-faint 对各层底色 ≥ 4.5:1", () => {
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const block = rootBlock(t.id)
      const faint = parseColor(block["--text-faint"] ?? "")
      expect(faint, `${t.id} 缺 --text-faint 或无法解析`).not.toBeNull()
      expect(faint![3], `${t.id} 的 --text-faint 应为不透明色（它直接画在小字上）`).toBe(1)
      const faintHex = toHex([faint![0], faint![1], faint![2]])
      for (const [token, bg] of surfacesOf(t.id)) {
        const bgHex = toHex(bg)
        const ratio = contrastRatio(faintHex, bgHex)
        expect(ratio, `${t.id} 的 --text-faint(${faintHex}) 压在 ${token}(${bgHex}) 上只有 ${ratio.toFixed(2)}:1`).toBeGreaterThanOrEqual(4.5)
      }
    })
  }
})

describe("内置主题可读性：--text-faint 不得亮于 --text-muted、--text（层级不颠倒）", () => {
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const block = rootBlock(t.id)
      const faint = parseColor(block["--text-faint"]!)!
      const muted = parseColor(block["--text-muted"]!)!
      const text = parseColor(block["--text"]!)!
      const fgLum = (c: [number, number, number, number]) => luminance(toHex([c[0], c[1], c[2]]))
      const faintLum = fgLum(faint)
      const mutedLum = fgLum(muted)
      const textLum = fgLum(text)
      const bg = surfacesOf(t.id)[0]![1]
      const bgLum = luminance(toHex(bg))
      // 浅底主题亮度次序是 text < muted < faint，深底主题相反——都表示「faint 离底色最近」
      const towardBg = (v: number) => Math.abs(v - bgLum)
      expect(towardBg(faintLum), `${t.id}: --text-faint 不应比 --text-muted 离底色更远`).toBeLessThanOrEqual(towardBg(mutedLum) + 0.02)
      expect(towardBg(mutedLum), `${t.id}: --text-muted 不应比 --text 离底色更远`).toBeLessThanOrEqual(towardBg(textLum) + 0.02)
    })
  }
})

describe("内置主题可读性：--on-accent（accent 色块上的文字）对 --accent 底色 ≥ 4.5:1", () => {
  /** accent 色块上的字真实出现在发送/新建按钮 hover、勾选框、徽章、主按钮上
   *  （实测过的缺陷：acrylic 的 --on-accent 是白色，压在 #8b9aff 上只有 2.57:1；
   *   aether 根本没定义 --on-accent → 回落 :root 白色，2.43:1）。*/
  test("内置主题的 --on-accent 对 --accent 底色达 AA（或未定义时回落白色也要达标）", () => {
    for (const t of BUILTIN_THEMES) {
      const block = rootBlock(t.id)
      const accent = parseColor(block["--accent"] ?? "")
      expect(accent, `${t.id} 缺 --accent`).not.toBeNull()
      const onAccent = parseColor(block["--on-accent"] ?? "#ffffff")!
      const accentHex = toHex([accent![0], accent![1], accent![2]])
      const onHex = toHex([onAccent[0], onAccent[1], onAccent[2]])
      const ratio = contrastRatio(onHex, accentHex)
      expect(ratio, `${t.id}: --on-accent(${onHex}) 压在 --accent(${accentHex}) 上只有 ${ratio.toFixed(2)}:1`).toBeGreaterThanOrEqual(4.5)
    }
  })
})

describe("内置主题可读性：--accent-text（主色当文字）对各层底色 ≥ 4.5:1", () => {
  /** 为何单独一个令牌：`--accent` 同时用于填充/描边与文字，两者对明度的要求相反——
   *  当文字压在底色上要够对比（≥ 4.5），而 `--on-accent` 的浅色文字压在主色块上又要求主色够暗。
   *  实测秦汉/人民币下这两个要求的取值空间是**空集**，调单一色值无解，所以拆出 `--accent-text`。
   *  未声明的主题回退到 `--accent`（像素级零变化），只有不达标的主题才自己声明。 */
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const block = rootBlock(t.id)
      // 未声明时按 base.css 的回退语义取 --accent
      const raw = block["--accent-text"] ?? block["--accent"]
      const c = parseColor(raw ?? "")
      expect(c, `${t.id} 缺 --accent-text 与 --accent`).not.toBeNull()
      const hex = toHex([c![0], c![1], c![2]])
      for (const [token, bg] of surfacesOf(t.id)) {
        const ratio = contrastRatio(hex, toHex(bg))
        expect(ratio, `${t.id} 的 --accent-text(${hex}) 压在 ${token}(${toHex(bg)}) 上只有 ${ratio.toFixed(2)}:1`).toBeGreaterThanOrEqual(4.5)
      }
    })
  }
})

describe("内置主题可读性：语义色（--danger/--warning/--success）当文字用也需 ≥ 4.5:1", () => {
  /** 这些色同样既用于填充又用于文字：错误提示、警告行、成功态摘要里的文字都是小字，
   *  跟 `--text-faint` 一样需要守住 AA 线；主题若把某个语义色压得过淡，也是「看不清」而非「风格淡雅」。 */
  for (const t of BUILTIN_THEMES) {
    test(`${t.id}（${t.label}）`, () => {
      const block = rootBlock(t.id)
      for (const token of ["--danger", "--warning", "--success"]) {
        const raw = block[token]
        if (!raw) continue // 主题未覆盖时用 :root 默认值，不在本断言范围
        const c = parseColor(raw)
        if (!c) continue
        const hex = toHex([c[0], c[1], c[2]])
        for (const [bgToken, bg] of surfacesOf(t.id)) {
          const ratio = contrastRatio(hex, toHex(bg))
          expect(ratio, `${t.id} 的 ${token}(${hex}) 压在 ${bgToken}(${toHex(bg)}) 上只有 ${ratio.toFixed(2)}:1`).toBeGreaterThanOrEqual(4.5)
        }
      }
    })
  }
})

describe("空状态标语的对比度契约：不靠降不透明度，「淡」由主题的淡色承担", () => {
  test("composer.css 里 .es-slogan 不再声明 opacity（降不透明度会让任何主题的标语跌破 3:1）", () => {
    const css = readFileSync(join(import.meta.dirname, "css", "composer.css"), "utf8")
    const m = /\.empty-state \.es-slogan\s*\{([^}]*)\}/.exec(css)
    expect(m, "composer.css 缺 .empty-state .es-slogan 规则").not.toBeNull()
    expect(m![1], ".es-slogan 不应再靠 opacity 压淡（它会吃掉对比度）").not.toMatch(/\bopacity\s*:/)
    expect(m![1]).toContain("var(--text-faint)")
  })

  test("acrylic 的两档标语都是渐变文字（有明暗层次，且两端都守在可读线以上）", () => {
    const css = readFileSync(join(THEMES_DIR, "acrylic.css"), "utf8")
    const blocks = [...css.matchAll(/\[data-theme="acrylic"\](\[data-acrylic-lt="light"\])?\s+\.empty-state \.es-slogan\s*\{([^}]*)\}/g)]
    expect(blocks.length, "acrylic.css 应各有一条暗色/亮色标语规则").toBe(2)
    for (const [, isLight, body] of blocks) {
      expect(body).toContain("background-clip: text")
      const stops = [...body!.matchAll(/#[0-9a-fA-F]{6}/g)].map((x) => x[0])
      expect(stops.length, "标语应是多段渐变").toBeGreaterThanOrEqual(2)
      // 底色：暗档近黑；亮档取浅色 body（#e8e8ee）
      const bg = isLight ? "#f8f8fb" : "#0d0d11"
      for (const s of stops) {
        expect(contrastRatio(s, bg), `标语停靠色 ${s} 对底色 ${bg} 低于可读线`).toBeGreaterThanOrEqual(4.5)
      }
    }
  })

  test("acrylic 的标语光晕锤定 .es-slogan::before（不挂 .empty-state::before），且尺寸用 em + 视口封顶", () => {
    /**
     * 光晕挂在 .empty-state（视口高的 flex 盒）上用百分比定位，会随视口高大跨度偏移：
     * 实测 3840×2160 时光心比文字中心高 114px、1280×900 高 13px；
     * 且固定 720px 宽在手机上折行时会横向溢出。故：锤定到 .es-slogan、尺寸用 em 并加 vw 封顶。
     */
    const css = readFileSync(join(THEMES_DIR, "acrylic.css"), "utf8")
    const es = /\[data-theme="acrylic"\] \.empty-state::before\s*\{([^}]*)\}/.exec(css)
    expect(es, "光晕不得再挂 .empty-state::before（会随视口高偏移）").toBeNull()
    const m = /\[data-theme="acrylic"\] \.empty-state \.es-slogan::before\s*\{([^}]*)\}/.exec(css)
    expect(m, "acrylic 缺 .empty-state .es-slogan::before（标语光晕）规则").not.toBeNull()
    const body = m![1]!
    expect(body, "光晕宽度应用 em（跟标语字号）").toMatch(/width:\s*min\([^)]*em/)
    expect(body, "光晕宽度需带视口封顶（窄屏折行时不横向溢出）").toMatch(/width:\s*min\([^)]*vw/)
    expect(body, "光晕需带 z-index: -1（落在文字之后）").toMatch(/z-index:\s*-1/)
    // isolation：z-index: -1 的子层需父层建立层叠上下文，否则会跑到空状态背景之下
    expect(css, ".empty-state 需 isolation: isolate（给光晕 z-index:-1 建层叠上下文）").toMatch(/\[data-theme="acrylic"\] \.empty-state\s*\{[^}]*isolation:\s*isolate/)
  })
})
