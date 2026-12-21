import { afterEach, describe, expect, test } from "bun:test"
import {
  BUILTIN_THEMES,
  THEMES,
  THEME_ID_RE,
  getThemeOptionSet,
  isBuiltinTheme,
  isTheme,
  isThemeIdShape,
  registerCustomThemes,
  registerThemeOptionSet,
  themeOptionSetsOf,
} from "./theme-core"

/** 每个用例收尾都把注册过的主题清掉：THEMES 是模块级共享表，残留会串到其他用例。 */
const registered: string[] = []
function reg(entries: unknown): string[] {
  const ids = registerCustomThemes(entries as unknown[])
  registered.push(...ids)
  return ids
}
afterEach(() => {
  // 重建主题表 = 内置表内容（位置与元数据都还原），并清空登记簿
  THEMES.splice(0, THEMES.length, ...BUILTIN_THEMES.map((t) => ({ ...t })))
  registered.length = 0
})

describe("主题 id 形态（拼进 CSS 路径前的安全边界）", () => {
  test("合法：小写字母/数字开头，其后小写字母、数字、连字符", () => {
    for (const id of ["byd-ai", "a", "theme2", "a-b-c", "x".repeat(32)]) expect(isThemeIdShape(id)).toBe(true)
  })

  test("非法：空串、大写、下划线、点、斜杠、空格、超长、非字符串", () => {
    for (const id of ["", "Byd", "byd_ai", "byd.ai", "a/b", "../escape", "a b", "-lead", "x".repeat(33)]) {
      expect(THEME_ID_RE.test(id)).toBe(false)
      expect(isThemeIdShape(id)).toBe(false)
    }
    for (const v of [undefined, null, 1, {}, []]) expect(isThemeIdShape(v)).toBe(false)
  })
})

describe("内置主题表", () => {
  test("出厂 10 套，id 全合法且互不重复", () => {
    expect(BUILTIN_THEMES.length).toBe(10)
    const ids = BUILTIN_THEMES.map((t) => t.id)
    expect(new Set(ids).size).toBe(ids.length)
    for (const id of ids) expect(isThemeIdShape(id), `${id} 应为合法形态`).toBe(true)
  })

  test("默认主题 acrylic 不归属任何分组（面板里独立显示于顶部）", () => {
    expect(BUILTIN_THEMES[0]!.id).toBe("acrylic")
    expect(BUILTIN_THEMES[0]!.group).toBeUndefined()
  })

  test("生效主题表初值即内置表（同序同内容）", () => {
    expect(THEMES.map((t) => t.id)).toEqual(BUILTIN_THEMES.map((t) => t.id))
  })
})

describe("registerCustomThemes（二开域主题注册）", () => {
  test("登记后出现在主题表末尾，isTheme 认可、isBuiltinTheme 仍为假", () => {
    expect(reg([{ id: "byd-ai", label: "比亚迪 AI 平台", desc: "浅色工作台", swatch: "#1677ff", group: "二开" }])).toEqual([
      "byd-ai",
    ])
    const entry = THEMES.find((t) => t.id === "byd-ai")
    expect(entry).toEqual({ id: "byd-ai", label: "比亚迪 AI 平台", desc: "浅色工作台", swatch: "#1677ff", group: "二开" })
    expect(THEMES[THEMES.length - 1]!.id).toBe("byd-ai")
    expect(isTheme("byd-ai")).toBe(true)
    expect(isBuiltinTheme("byd-ai")).toBe(false)
  })

  test("非法 id / 缺 label / 缺 swatch 一律丢弃（不抛错）", () => {
    expect(
      reg([
        { id: "Bad Id", label: "x", swatch: "#000" },
        { id: "../escape", label: "x", swatch: "#000" },
        { id: "no-label", swatch: "#000" },
        { id: "no-swatch", label: "x" },
        { id: "ok-one", label: "ok", swatch: "#000" },
      ]),
    ).toEqual(["ok-one"])
    expect(THEMES.filter((t) => t.id === "Bad Id" || t.id === "no-label").length).toBe(0)
  })

  test("空 desc/group 不入条目（面板据此不渲染说明/分组标题）", () => {
    reg([{ id: "plain", label: "朴素", swatch: "#111", desc: "   ", group: "" }])
    expect(THEMES.find((t) => t.id === "plain")).toEqual({ id: "plain", label: "朴素", swatch: "#111" })
  })

  test("非数组入参（undefined/null/对象/字符串）返回空、主题表不变", () => {
    const before = THEMES.map((t) => t.id)
    for (const raw of [undefined, null, "x", 42, { id: "a", label: "b", swatch: "#000" }]) {
      expect(registerCustomThemes(raw as never)).toEqual([])
    }
    expect(THEMES.map((t) => t.id)).toEqual(before)
  })

  test("重复注册同 id 为覆盖语义，位置保持首次出现处（面板顺序不跳）", () => {
    reg([{ id: "dup", label: "先", swatch: "#111" }])
    reg([{ id: "second", label: "后", swatch: "#222" }])
    reg([{ id: "dup", label: "改", swatch: "#333", group: "二开" }])
    const idx = THEMES.findIndex((t) => t.id === "dup")
    expect(THEMES.filter((t) => t.id === "dup").length).toBe(1)
    expect(THEMES[idx]).toMatchObject({ label: "改", swatch: "#333", group: "二开" })
    expect(THEMES.findIndex((t) => t.id === "second")).toBeGreaterThan(idx)
  })

  test("与内置主题同名 → 覆盖内置条目（二开覆盖语义），但该 id 仍算内置（走内置 CSS 路径）", () => {
    reg([{ id: "matrix", label: "矩阵（二开）", swatch: "#0f0" }])
    expect(THEMES.filter((t) => t.id === "matrix").length).toBe(1)
    expect(THEMES.find((t) => t.id === "matrix")!.label).toBe("矩阵（二开）")
    expect(isBuiltinTheme("matrix")).toBe(true)
  })
})

describe("主题的二次选择维度（黑白 / 面额 …）", () => {
  test("内置主题靠 options 声明维度 id，能解析到已注册的维度", () => {
    // 默认主题声明了黑白、人民币声明了面额
    expect(THEMES.find((t) => t.id === "acrylic")!.options).toEqual(["acrylic-lt"])
    expect(THEMES.find((t) => t.id === "cny")!.options).toEqual(["cny-scheme"])
    const lt = getThemeOptionSet("acrylic-lt")!
    expect(lt.label).toBe("黑白")
    expect(lt.items.map((i) => i.id)).toEqual(["dark", "light"])
    const cny = getThemeOptionSet("cny-scheme")!
    expect(cny.items.map((i) => i.id)).toEqual(["100", "50", "20", "10", "5", "1"])
    // 未声明 options 的主题没有二次选择
    expect(themeOptionSetsOf(THEMES.find((t) => t.id === "matrix")!)).toEqual([])
  })

  test("声明了未注册的维度 id：渲染时跳过而不是报错（二开可能拼错）", () => {
    reg([{ id: "withopt", label: "带选项", swatch: "#123", options: ["not-registered"] }])
    const entry = THEMES.find((t) => t.id === "withopt")!
    expect(themeOptionSetsOf(entry)).toEqual([])
  })

  test("二开主题可复用已注册维度；registerThemeOptionSet 同 id 为覆盖语义", () => {
    const custom = { id: "my-opt", label: "自定义", items: [{ id: "a", label: "A", swatch: "#111" }], resolve: () => "a", set: () => {}, resetTip: "重置" }
    registerThemeOptionSet(custom)
    reg([{ id: "c2", label: "C2", swatch: "#222", options: ["my-opt"] }])
    expect(themeOptionSetsOf(THEMES.find((t) => t.id === "c2")!).map((s) => s.id)).toEqual(["my-opt"])
    // 同 id 覆盖：后面注册的生效
    const replaced = { ...custom, label: "改过" }
    registerThemeOptionSet(replaced)
    expect(getThemeOptionSet("my-opt")!.label).toBe("改过")
  })

  test("resolve 返回当前选中值（未选时给默认项 id）", () => {
    // 黑白的 resolve：未选择 → dark（默认暗色）；面额：未选择 → 100
    expect(getThemeOptionSet("acrylic-lt")!.resolve()).toBe("dark")
    expect(getThemeOptionSet("cny-scheme")!.resolve()).toBe("100")
  })
})
