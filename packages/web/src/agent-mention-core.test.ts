import { describe, expect, test } from "bun:test"
import { detectMention, filterMentions, insertMention, moveMentionIndex, pushRecent, scanMentions, RECENT_LIMIT, type MentionCandidate } from "./agent-mention-core"

function cand(name: string, description = "") {
  return { name, description, loaded: false } satisfies MentionCandidate
}

describe("detectMention：光标处的 @ 片段", () => {
  test("行首 @ 与连续名称字符", () => {
    expect(detectMention("@co", 3)).toEqual({ start: 0, end: 3, query: "co" })
  })

  test("空白之后的 @ 才算引用（行内/句首均可）", () => {
    expect(detectMention("帮我用 @pla", 8)).toEqual({ start: 4, end: 8, query: "pla" })
    expect(detectMention("第一行\n@code", 9)).toEqual({ start: 4, end: 9, query: "code" })
  })

  test("孤立 @（刚敲下去）给出空查询", () => {
    expect(detectMention("@", 1)).toEqual({ start: 0, end: 1, query: "" })
  })

  test("紧跟文字后面的 @ 不算（邮箱/代码片段）", () => {
    expect(detectMention("a@co", 4)).toBeNull()
  })

  test("敲了空格即片段结束", () => {
    expect(detectMention("@code ", 6)).toBeNull()
    expect(detectMention("@code 后面", 8)).toBeNull()
  })

  test("只认光标之前：光标在 @ 前不命中", () => {
    expect(detectMention("@code", 0)).toBeNull()
  })

  test("光标在片段中间时按光标前的内容截断", () => {
    expect(detectMention("@code 后续", 3)).toEqual({ start: 0, end: 3, query: "co" })
  })

  test("越界光标夹取到文本范围", () => {
    expect(detectMention("@co", 99)).toEqual({ start: 0, end: 3, query: "co" })
    expect(detectMention("@co", -5)).toBeNull()
  })

  test("名称字符之外的符号截断片段（不把括号算进查询词）", () => {
    expect(detectMention("(@co", 4)).toBeNull() // `@` 前是括号，不是空白
    expect(detectMention("@co-x", 3)).toEqual({ start: 0, end: 3, query: "co" })
    expect(detectMention("@co-x", 5)).toBeNull() // 光标越过 `-`：中间不是名称字符
  })
})

describe("filterMentions：候选筛选与排序", () => {
  const list = [cand("self_optimize", "优化歌白自身"), cand("code", "代码编写与源码分析"), cand("explore", "只读代码探索"), cand("wps", "Word/Excel/PPT 文档")]

  test("空查询原序全量返回（不打乱清单自身顺序）", () => {
    expect(filterMentions(list, "").map((c) => c.name)).toEqual(["self_optimize", "code", "explore", "wps"])
  })

  test("名称前缀命中优先于名称包含命中，再其次描述命中", () => {
    expect(filterMentions(list, "co").map((c) => c.name)).toEqual(["code"])
    const l2 = [cand("alpha", "x"), cand("beta_alpha", "y"), cand("gamma", "alpha 在描述里")]
    expect(filterMentions(l2, "alpha").map((c) => c.name)).toEqual(["alpha", "beta_alpha", "gamma"])
  })

  test("大小写不敏感", () => {
    expect(filterMentions(list, "WPS").map((c) => c.name)).toEqual(["wps"])
    expect(filterMentions([cand("CodeX", "大写名")], "code").map((c) => c.name)).toEqual(["CodeX"])
  })

  test("描述命中也能搜到（用户常只记得用途）", () => {
    expect(filterMentions(list, "文档").map((c) => c.name)).toEqual(["wps"])
  })

  test("无命中返回空数组（弹窗据此收起）", () => {
    expect(filterMentions(list, "zzz")).toEqual([])
  })

  test("上限截断仍在同档内按原序", () => {
    const many = Array.from({ length: 80 }, (_, i) => cand(`a${i}`))
    expect(filterMentions(many, "", 10)).toHaveLength(10)
    expect(filterMentions(many, "", 10)[9]!.name).toBe("a9")
  })

  test("查询词首尾空白不影响命中", () => {
    expect(filterMentions(list, "  code  ").map((c) => c.name)).toEqual(["code"])
  })
})

describe("filterMentions：最近使用排序", () => {
  const list = [cand("a_one", "第一个"), cand("b_two", "第二个"), cand("c_three", "第三个"), cand("d_four", "第四个")]
  const names = (l: ReturnType<typeof cand>[], q: string, recent: string[]) => filterMentions(l, q, undefined, recent).map((c) => c.name)

  test("空查询（刚敲 @）：最近使用在前、新→旧，未用过的保持原序垫后", () => {
    expect(names(list, "", ["c_three", "a_one"])).toEqual(["c_three", "a_one", "b_two", "d_four"])
  })

  test("无使用记录时完全按清单原序（升级前的行为不变）", () => {
    expect(names(list, "", [])).toEqual(["a_one", "b_two", "c_three", "d_four"])
  })

  test("有查询词时：档位优先于最近使用（不让旧条目顶掉刚敲字符的前缀命中）", () => {
    // `b_two` 最近常用，但 `a_one` 是名称前缀命中 → 前缀命中仍在前
    expect(names(list, "a_", ["b_two"])).toEqual(["a_one"])
    const l2 = [cand("code", "写代码"), cand("coding_x", "另一个"), cand("old_tool", "code 相关但旧")]
    // old_tool 只靠描述命中（rank 2），即便最近常用也排在前缀命中之后
    expect(filterMentions(l2, "co", undefined, ["old_tool"]).map((c) => c.name)).toEqual(["code", "coding_x", "old_tool"])
  })

  test("同档内按最近使用重排（都是名称包含命中时，最近用过的在前）", () => {
    const l2 = [cand("x_code", "甲"), cand("y_code", "乙")]
    expect(filterMentions(l2, "code", undefined, ["y_code"]).map((c) => c.name)).toEqual(["y_code", "x_code"])
  })

  test("最近列表里有已不存在的名字：忽略它，不影响其余排序", () => {
    expect(names(list, "", ["gone_agent", "c_three"])).toEqual(["c_three", "a_one", "b_two", "d_four"])
  })

  test("上限截断发生在排序之后（最近使用的那条不会被截掉）", () => {
    const many = Array.from({ length: 80 }, (_, i) => cand(`a${i}`))
    const top = filterMentions(many, "", 3, ["a70"]).map((c) => c.name)
    expect(top).toEqual(["a70", "a0", "a1"])
  })

  test("重复名字只取最靠前的那次位置", () => {
    expect(names(list, "", ["b_two", "b_two", "a_one"])).toEqual(["b_two", "a_one", "c_three", "d_four"])
  })
})

describe("pushRecent：记录一次使用", () => {
  test("新名字放头部", () => {
    expect(pushRecent(["b", "c"], "a")).toEqual(["a", "b", "c"])
  })

  test("已存在则移到头部（去重，不留旧位置）", () => {
    expect(pushRecent(["a", "b", "c"], "c")).toEqual(["c", "a", "b"])
  })

  test("超限从尾部丢弃", () => {
    const many = Array.from({ length: RECENT_LIMIT }, (_, i) => `n${i}`)
    const next = pushRecent(many, "new")
    expect(next).toHaveLength(RECENT_LIMIT)
    expect(next[0]).toBe("new")
    expect(next).not.toContain(`n${RECENT_LIMIT - 1}`)
  })

  test("空名字/纯空白不记录", () => {
    expect(pushRecent(["a"], "")).toEqual(["a"])
    expect(pushRecent(["a"], "   ")).toEqual(["a"])
  })

  test("不原地修改入参（调用方可能持有旧数组）", () => {
    const old = ["a", "b"]
    pushRecent(old, "c")
    expect(old).toEqual(["a", "b"])
  })
})

describe("moveMentionIndex：↑/↓ 环绕", () => {
  test("首次向下落在首项、首次向上落在末项", () => {
    expect(moveMentionIndex(-1, 1, 3)).toBe(0)
    expect(moveMentionIndex(-1, -1, 3)).toBe(2)
  })

  test("两端环绕", () => {
    expect(moveMentionIndex(2, 1, 3)).toBe(0)
    expect(moveMentionIndex(0, -1, 3)).toBe(2)
  })

  test("空清单无选中", () => {
    expect(moveMentionIndex(0, 1, 0)).toBe(-1)
    expect(moveMentionIndex(-1, -1, 0)).toBe(-1)
  })

  test("下标越界（清单被筛选变短）回到端点", () => {
    expect(moveMentionIndex(9, 1, 3)).toBe(0)
    expect(moveMentionIndex(9, -1, 3)).toBe(2)
  })
})

describe("insertMention：替换片段为 @name", () => {
  test("前缀与后缀都保留，后面已有空白则不重复补空格", () => {
    const text = "帮我用 @co 写个函数"
    const span = detectMention(text, 7)! // 光标落在 @co 之后
    const r = insertMention(text, span, "code")
    expect(r.text).toBe("帮我用 @code 写个函数")
    expect(r.caret).toBe("帮我用 @code ".length)
  })

  test("片段在结尾时不重复补空格", () => {
    const r = insertMention("看看 @ex", { start: 3, end: 6, query: "ex" }, "explore")
    expect(r.text).toBe("看看 @explore ")
    expect(r.caret).toBe(12)
  })

  test("后面已有空白则不再补", () => {
    const r = insertMention("@co 继续", { start: 0, end: 3, query: "co" }, "code")
    expect(r.text).toBe("@code 继续")
    expect(r.caret).toBe(6)
  })

  test("替换整个文本（只敲了引用）", () => {
    const r = insertMention("@w", { start: 0, end: 2, query: "w" }, "wps")
    expect(r.text).toBe("@wps ")
    expect(r.caret).toBe(5)
  })

  test("插入结果再解析即不再是片段（末尾空格终结，不会二次弹窗）", () => {
    const r = insertMention("@co", { start: 0, end: 3, query: "co" }, "code")
    expect(detectMention(r.text, r.caret)).toBeNull()
  })

  test("后面已有空白时光标跳过那一格（不自造片段）", () => {
    const r = insertMention("@co 继续", { start: 0, end: 3, query: "co" }, "code")
    expect(detectMention(r.text, r.caret)).toBeNull()
  })
})

describe("scanMentions：输入框内已引用的片段（高亮用）", () => {
  const NAMES = ["code", "coding_devops", "train_nexus", "wps", "self_optimize"]

  test("行首与空白后的 @name 都识别，给出起止下标与名字", () => {
    expect(scanMentions("@code 帮我看下", NAMES)).toEqual([{ start: 0, end: 5, name: "code" }])
    expect(scanMentions("用 @wps 导出", NAMES)).toEqual([{ start: 2, end: 6, name: "wps" }])
  })

  test("一句里的多个引用全部识别", () => {
    expect(scanMentions("@code 和 @wps 都看下", NAMES).map((r) => r.name)).toEqual(["code", "wps"])
  })

  test("只认真实存在的子Agent 名（@某人/邮箱/代码片段不会被染色）", () => {
    expect(scanMentions("@张三 你看下", NAMES)).toEqual([])
    expect(scanMentions("a@code", NAMES)).toEqual([]) // `@` 前不是空白
    expect(scanMentions("@codenow", NAMES)).toEqual([]) // 名字后面还跟着名称字符，不是完整引用
  })

  test("长名优先：@coding_devops 不被 @code 前缀吃掉", () => {
    expect(scanMentions("@coding_devops 看一下", NAMES)).toEqual([{ start: 0, end: 14, name: "coding_devops" }])
    // 两个都在时各自命中
    expect(scanMentions("@coding_devops 与 @code", NAMES).map((r) => r.name)).toEqual(["coding_devops", "code"])
  })

  test("名字后紧跟标点也算完成（用户常写「@code，帮我看下」）", () => {
    expect(scanMentions("@code，帮我看下", NAMES).map((r) => r.name)).toEqual(["code"])
    expect(scanMentions("@wps。", NAMES).map((r) => r.name)).toEqual(["wps"])
  })

  test("多行文本里的引用逐行识别", () => {
    const text = "@code\n第一行\n@wps 第二行"
    // 下标：`@code` 0..5，换行+第一行+换行 = 7 字 → `@wps` 在 10..14
    expect(scanMentions(text, NAMES)).toEqual([
      { start: 0, end: 5, name: "code" },
      { start: 10, end: 14, name: "wps" },
    ])
  })

  test("大小写敏感：@Code 不是 @code（清单里的名字都是小写）", () => {
    expect(scanMentions("@Code 帮我看下", NAMES)).toEqual([])
  })

  test("空文本/空清单不产结果（不报错）", () => {
    expect(scanMentions("", NAMES)).toEqual([])
    expect(scanMentions("@code", [])).toEqual([])
  })

  test("孤立 @ 与不完整引用不产结果", () => {
    expect(scanMentions("@", NAMES)).toEqual([])
    expect(scanMentions("@co", NAMES)).toEqual([])
  })

  test("名字重复出现都识别（各段独立高亮）", () => {
    expect(scanMentions("@code 然后再 @code", NAMES).map((r) => r.start)).toEqual([0, 10])
  })
})
