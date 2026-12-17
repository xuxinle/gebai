/**
 * 输入框 `@` 引用子Agent 的 DOM 层行为（`agent-mention.ts`）：
 * 弹窗跟随片段显隐、选中/高亮、鼠标点击与键盘移动、提交后的文本与收尾。
 *
 * DOM 用**注入的替身**（`__setMentionDomForTest`）而不是替换全局 `document`：本文件若替换全局，
 * 同进程其他测试文件在 import 期就已绑定的模块单例仍指向旧节点，两个来源的元素混在一次操作里
 * （表现为「单文件全过、全量按文件顺序报错」）。替身带真实语义：classList 增删查、父子关系与
 * remove、dataset、事件监听与派发——基线桩的 classList 是 no-op、remove 也不从父节点摘除，
 * 用它测「选中高亮」「收起后弹窗消失」只能测出桩自己的行为。
 */
import { afterAll, beforeEach, describe, expect, test } from "bun:test"

interface MockEl {
  tagName: string
  nodeType: number
  id: string
  className: string
  dataset: Record<string, string>
  style: Record<string, string>
  children: MockEl[]
  childNodes: MockEl[]
  parentNode: MockEl | null
  classList: { add(c: string): void; remove(c: string): void; toggle(c: string, force?: boolean): boolean; contains(c: string): boolean }
  textContent: string
  value: string
  disabled: boolean
  selectionStart: number
  offsetLeft: number
  offsetTop: number
  offsetWidth: number
  offsetHeight: number
  append(...nodes: Array<MockEl | string>): void
  appendChild(n: MockEl): MockEl
  insertBefore(n: MockEl, ref: MockEl | null): MockEl
  prepend(...nodes: Array<MockEl | string>): void
  replaceChildren(...nodes: MockEl[]): void
  remove(): void
  contains(n: unknown): boolean
  setAttribute(k: string, v: string): void
  getAttribute(k: string): string | null
  getBoundingClientRect(): { top: number; left: number; right: number; bottom: number; width: number; height: number }
  focus(): void
  blur(): void
  setSelectionRange(a: number, b: number): void
  scrollIntoView(): void
  addEventListener(type: string, cb: (e: unknown) => void): void
  removeEventListener(type: string, cb: (e: unknown) => void): void
  dispatchEvent(ev: { type: string }): boolean
  focusCount: number
}

function makeEl(tag = "div"): MockEl {
  const classes = new Set<string>()
  const listeners = new Map<string, Array<(e: unknown) => void>>()
  const attrs = new Map<string, string>()
  const children: MockEl[] = []
  const self = {
    tagName: tag.toUpperCase(),
    nodeType: 1,
    id: "",
    className: "",
    dataset: {},
    style: {},
    children,
    childNodes: children,
    parentNode: null as MockEl | null,
    textContent: "",
    value: "",
    disabled: false,
    selectionStart: 0,
    offsetLeft: 6,
    offsetTop: 6,
    offsetWidth: 300,
    offsetHeight: 36,
    focusCount: 0,
    classList: {
      add: (c: string) => void classes.add(c),
      remove: (c: string) => void classes.delete(c),
      toggle: (c: string, force?: boolean) => {
        const on = force ?? !classes.has(c)
        if (on) classes.add(c)
        else classes.delete(c)
        return on
      },
      contains: (c: string) => classes.has(c),
    },
    append(...nodes: Array<MockEl | string>) {
      for (const n of nodes) {
        if (typeof n === "string") {
          // 真实 DOM 会把字符串包成文本节点：桩也落成子节点，否则「逐段内容」读不到裸文本
          const t = makeEl("#text")
          t.nodeType = 3
          t.textContent = n
          t.parentNode = self
          children.push(t)
          continue
        }
        n.parentNode = self
        children.push(n)
      }
    },
    appendChild(n: MockEl) {
      n.parentNode = self
      children.push(n)
      return n
    },
    insertBefore(n: MockEl, ref: MockEl | null) {
      n.parentNode = self
      const i = ref ? children.indexOf(ref) : -1
      if (i >= 0) children.splice(i, 0, n)
      else children.push(n)
      return n
    },
    prepend(...nodes: Array<MockEl | string>) {
      for (const n of [...nodes].reverse()) {
        if (typeof n === "string") continue
        n.parentNode = self
        children.unshift(n)
      }
    },
    replaceChildren(...nodes: MockEl[]) {
      for (const c of children) c.parentNode = null
      children.length = 0
      for (const n of nodes) {
        n.parentNode = self
        children.push(n)
      }
    },
    remove() {
      const p = self.parentNode
      if (!p) return
      const i = p.children.indexOf(self)
      if (i >= 0) p.children.splice(i, 1)
      self.parentNode = null
    },
    contains(n: unknown) {
      let cur = n as MockEl | null
      while (cur) {
        if (cur === self) return true
        cur = cur.parentNode
      }
      return false
    },
    setAttribute: (k: string, v: string) => void attrs.set(k, String(v)),
    getAttribute: (k: string) => attrs.get(k) ?? null,
    getBoundingClientRect: () => ({ top: 100, left: 40, right: 340, bottom: 136, width: 300, height: 36 }),
    focus() {
      self.focusCount += 1
    },
    blur() {},
    setSelectionRange(a: number, _b: number) {
      self.selectionStart = a
    },
    scrollIntoView() {},
    addEventListener(type: string, cb: (e: unknown) => void) {
      listeners.set(type, [...(listeners.get(type) ?? []), cb])
    },
    removeEventListener(type: string, cb: (e: unknown) => void) {
      listeners.set(type, (listeners.get(type) ?? []).filter((f) => f !== cb))
    },
    dispatchEvent(ev: { type: string }) {
      for (const cb of listeners.get(ev.type) ?? []) cb(ev)
      return true
    },
  }
  return self as unknown as MockEl
}

const { bindAgentMention, handleMentionKeydown, syncMentionHighlight, __resetAgentMentionForTest, __getMentionRecentForTest, __setMentionCandidatesForTest, __setMentionDomForTest, __setMentionRecentForTest } = await import("./agent-mention")

const box = makeEl("textarea")
const host = makeEl("form")

/** 与 `state.ts` 的 `el(tag, cls?, text?)` 同签名（测试替身的建元素入口）。 */
function createEl(tag: string, cls?: string, text?: string): MockEl {
  const node = makeEl(tag)
  if (cls) node.className = cls
  if (text !== undefined) node.textContent = text
  return node
}

/** 输入框的父层（镜像层的 offsetParent，同真实布局里的 .composer-row）。 */
const row = makeEl("div")
row.className = "composer-row"
row.appendChild(box as unknown as MockEl)

const LIST = [
  { name: "explore", description: "只读代码探索", loaded: false },
  { name: "code", description: "代码编写与源码分析", loaded: true },
  { name: "wps", description: "Word/PPT 文档", loaded: false },
]

/** 模拟一次输入：写入文本与光标落点后派发 input（真实输入框即如此驱动）。 */
function type(text: string, caret = text.length): void {
  box.value = text
  box.setSelectionRange(caret, caret)
  box.dispatchEvent({ type: "input" })
}

function popup(): MockEl | null {
  return host.children.find((c) => c.className === "agent-mention") ?? null
}

function rows(): MockEl[] {
  return popup()?.children ?? []
}

function rowNames(): string[] {
  return rows().map((r) => r.dataset.name ?? "")
}

/** 当前选中行名（classList 语义真实：选中态就是 .active 类）。 */
function activeName(): string {
  return rows().find((r) => r.classList.contains("active"))?.dataset.name ?? ""
}

/** 键盘事件桩（只带分发逻辑读取的字段，并记录是否被拦截）。 */
function key(k: string, extra: { isComposing?: boolean } = {}): KeyboardEvent & { prevented: boolean; stopped: boolean } {
  const ev = {
    key: k,
    isComposing: false,
    prevented: false,
    stopped: false,
    preventDefault() {
      ev.prevented = true
    },
    stopPropagation() {
      ev.stopped = true
    },
    ...extra,
  }
  return ev as unknown as KeyboardEvent & { prevented: boolean; stopped: boolean }
}

/** 指针事件桩（监听器会调 preventDefault 保焦点）。 */
function pointer(kind: string): { type: string; prevented: boolean; preventDefault(): void } {
  const ev = { type: kind, prevented: false, preventDefault: () => void (ev.prevented = true) }
  return ev
}

beforeEach(() => {
  __resetAgentMentionForTest()
  __setMentionDomForTest({ input: box as unknown as HTMLTextAreaElement, composer: host as unknown as HTMLElement, create: createEl as never })
  __setMentionCandidatesForTest(LIST)
  bindAgentMention()
  type("", 0)
})

afterAll(() => {
  __resetAgentMentionForTest()
  __setMentionDomForTest(null)
})

describe("弹窗显隐", () => {
  test("敲 @ 即弹出全量候选，首项默认选中", () => {
    type("@", 1)
    expect(rowNames()).toEqual(["explore", "code", "wps"])
    expect(activeName()).toBe("explore")
  })

  test("按查询词收窄候选（名称前缀 + 描述命中）", () => {
    type("@co", 3)
    expect(rowNames()).toEqual(["code"])
    type("@ex", 3)
    expect(rowNames()).toEqual(["explore"])
  })

  test("描述命中也能搜到（用户常只记得用途）", () => {
    type("@文档", 3)
    expect(rowNames()).toEqual(["wps"])
  })

  test("@ 后敲空格即收起（片段已写完）", () => {
    type("@co", 3)
    expect(popup()).not.toBeNull()
    type("@co ", 4)
    expect(popup()).toBeNull()
  })

  test("无命中时收起（不留空浮层）", () => {
    type("@zzz", 4)
    expect(popup()).toBeNull()
  })

  test("行内文字后的 @（邮箱/代码片段）不弹", () => {
    type("a@co", 4)
    expect(popup()).toBeNull()
  })

  test("名称命中片段高亮，已装载的子Agent 带标记", () => {
    type("@co", 3)
    const row = rows()[0]!
    const name = row.children[0]!
    // 名称 `code` 中命中查询的 `co` 用 .am-hit 标出（与整行选中态区分）
    const hit = name.children.find((c) => c.className === "am-hit")
    expect(hit).toBeDefined()
    expect(hit!.textContent).toBe("co")
    const tag = row.children[row.children.length - 1]!
    expect(tag.className).toBe("am-tag")
    expect(tag.textContent).toBe("已装载")
  })
})

describe("键盘选择", () => {
  test("↓ / ↑ 移动选中项并环绕，不插入文本", () => {
    type("@", 1)
    expect(activeName()).toBe("explore")
    const down = key("ArrowDown")
    expect(handleMentionKeydown(down)).toBe(true)
    expect(down.prevented).toBe(true)
    expect(activeName()).toBe("code")
    handleMentionKeydown(key("ArrowDown"))
    expect(activeName()).toBe("wps")
    handleMentionKeydown(key("ArrowDown")) // 末项再向下回到首项
    expect(activeName()).toBe("explore")
    handleMentionKeydown(key("ArrowUp")) // 首项向上到末项
    expect(activeName()).toBe("wps")
    expect(box.value).toBe("@")
  })

  test("Enter 提交选中项：替换片段为 @name，光标落在其后，焦点回到输入框", () => {
    type("帮我用 @co 写函数", 7)
    expect(activeName()).toBe("code")
    expect(handleMentionKeydown(key("Enter"))).toBe(true)
    expect(box.value).toBe("帮我用 @code 写函数")
    expect(box.selectionStart).toBe("帮我用 @code ".length)
    expect(popup()).toBeNull()
    expect(box.focusCount).toBeGreaterThan(0)
  })

  test("Tab 与 Enter 同义", () => {
    type("@wp", 3)
    handleMentionKeydown(key("Tab"))
    expect(box.value).toBe("@wps ")
    expect(popup()).toBeNull()
  })

  test("Esc 只收起弹窗，不改输入内容", () => {
    type("@co", 3)
    const esc = key("Escape")
    expect(handleMentionKeydown(esc)).toBe(true)
    expect(esc.prevented).toBe(true)
    expect(popup()).toBeNull()
    expect(box.value).toBe("@co")
  })

  test("未展开时一律不接管（回车照常发送）", () => {
    type("普通文字", 4)
    expect(handleMentionKeydown(key("Enter"))).toBe(false)
    expect(handleMentionKeydown(key("ArrowUp"))).toBe(false)
  })

  test("输入法组合态的按键不接管（Enter 属于选词确认）", () => {
    type("@co", 3)
    expect(handleMentionKeydown(key("Enter", { isComposing: true }))).toBe(false)
    expect(handleMentionKeydown(key("ArrowDown", { isComposing: true }))).toBe(false)
    expect(popup()).not.toBeNull()
    expect(box.value).toBe("@co")
  })
})

describe("鼠标选择", () => {
  test("pointerenter 只移动选中，pointerdown 才提交", () => {
    type("@", 1)
    const second = rows()[1]!
    second.dispatchEvent(pointer("pointerenter"))
    expect(activeName()).toBe("code")
    expect(box.value).toBe("@") // 悬停不提交、不改文本
    second.dispatchEvent(pointer("pointerdown"))
    expect(box.value).toBe("@code ")
    expect(popup()).toBeNull()
  })

  test("点未选中行直接按该行提交（不依赖先悬停）", () => {
    type("@", 1)
    rows()[2]!.dispatchEvent(pointer("pointerdown"))
    expect(box.value).toBe("@wps ")
    expect(popup()).toBeNull()
  })

  test("弹窗内的 pointerdown 被 preventDefault（保住输入框焦点，否则失焦先收起、点击落空）", () => {
    type("@co", 3)
    const ev = pointer("pointerdown")
    popup()!.dispatchEvent(ev)
    expect(ev.prevented).toBe(true)
  })
})

describe("最近使用排序", () => {
  test("敲 @ 时最近用过的排在最前（新→旧），其余保持原序", () => {
    __setMentionRecentForTest(["wps", "explore"])
    type("@", 1)
    expect(rowNames()).toEqual(["wps", "explore", "code"])
    expect(activeName()).toBe("wps") // 默认选中也是最近用的那条
  })

  test("提交一次后即变最前（下次敲 @ 首项变了）", () => {
    type("@", 1)
    expect(activeName()).toBe("explore")
    // 用键盘选到第三项（wps）并提交
    handleMentionKeydown(key("ArrowDown"))
    handleMentionKeydown(key("ArrowDown"))
    expect(activeName()).toBe("wps")
    handleMentionKeydown(key("Enter"))
    expect(__getMentionRecentForTest()).toEqual(["wps"])
    // 再敲一次 @：wps 已在首位
    type("@", 1)
    expect(rowNames()).toEqual(["wps", "explore", "code"])
  })

  test("多次提交形成新→旧顺序", () => {
    __setMentionRecentForTest([])
    type("@", 1)
    handleMentionKeydown(key("ArrowDown")) // code
    handleMentionKeydown(key("Enter"))
    type("@", 1)
    handleMentionKeydown(key("ArrowDown")) // code 已在首项？不：最近只有 code 在首，explore 退后
    // 上次提交了 code → 本次列表首项是 code；再向下选到 explore 以外的那条
    expect(rowNames()[0]).toBe("code")
  })

  test("只悬停不提交不记入最近使用", () => {
    type("@", 1)
    rows()[2]!.dispatchEvent(pointer("pointerenter"))
    expect(activeName()).toBe("wps")
    expect(__getMentionRecentForTest()).toEqual([])
  })

  test("鼠标点击提交同样记入", () => {
    type("@co", 3)
    rows()[0]!.dispatchEvent(pointer("pointerdown"))
    expect(box.value).toBe("@code ")
    expect(__getMentionRecentForTest()).toEqual(["code"])
  })

  test("同一名字重复用只保留一条且置顶", () => {
    __setMentionRecentForTest(["code", "wps"])
    type("@", 1)
    rows().find((r) => r.dataset.name === "code")!.dispatchEvent(pointer("pointerdown"))
    expect(__getMentionRecentForTest()).toEqual(["code", "wps"])
    type("@", 1)
    rows()[2]!.dispatchEvent(pointer("pointerdown")) // explore
    expect(__getMentionRecentForTest()).toEqual(["explore", "code", "wps"])
  })

  test("带查询词时档位优先：最近常用的旧条目不会顶掉名称前缀命中", () => {
    __setMentionRecentForTest(["wps"])
    type("@co", 3)
    // wps 不命中 "co"，不会出现在候选里
    expect(rowNames()).toEqual(["code"])
  })
})

describe("位置", () => {
  test("宽与左缘按输入框实测矩形写入（不按包含块百分比，窄屏不顶出视口）", () => {
    type("@", 1)
    const p = popup()!
    expect(p.style.left).toBe("0px") // 输入框 left - host left = 0
    expect(p.style.width).toBe("300px") // = 输入框实测宽（小于上限 460）
    expect(p.style.bottom).toBe("44px") // host 底 - 输入框顶 + 8 = 136-100+8
  })
})

describe("输入框内的引用高亮（镜像层）", () => {
  /** 镜像层（插在输入框之前的同层 div）。 */
  function mirror(): MockEl | null {
    return row.children.find((c) => c.className === "composer-highlight") ?? null
  }
  /** 镜像层的逐段内容：[文本, 是否为引用片段]。 */
  function parts(): Array<[string, boolean]> {
    return (mirror()?.children ?? []).map((c) => [c.textContent, c.className === "mention-chip"])
  }

  test("没有引用时不创建镜像层（不多一层绘制）", () => {
    type("普通文字，没有引用", 8)
    expect(mirror()).toBeNull()
  })

  test("引用片段插入后即上高亮：镜像层只把 @name 包进 .mention-chip", () => {
    type("帮我用 @co", 7)
    handleMentionKeydown(key("Enter"))
    expect(box.value).toBe("帮我用 @code ")
    expect(parts()).toEqual([
      ["帮我用 ", false],
      ["@code", true],
      [" ", false],
    ])
  })

  test("镜像层必须插在输入框**之前**（同层绘制顺序：输入框压在上面）", () => {
    type("@code 看下", 9)
    const list = row.children
    expect(list.indexOf(mirror()!)).toBeLessThan(list.indexOf(box as unknown as MockEl))
  })

  test("引用被删掉后镜像层整体移除（不留残影）", () => {
    type("@code 看下", 9)
    expect(mirror()).not.toBeNull()
    type("看下", 2)
    expect(mirror()).toBeNull()
  })

  test("多个引用各自一段高亮，中间文字保持裸文本", () => {
    type("@code 和 @wps 都看下", 15)
    expect(parts()).toEqual([
      ["@code", true],
      [" 和 ", false],
      ["@wps", true],
      [" 都看下", false],
    ])
  })

  test("非真实子Agent 名不染色（@某人 / 邮箱 / 不完整引用）", () => {
    type("@张三 你看下", 7)
    expect(mirror()).toBeNull()
    type("a@code", 6)
    expect(mirror()).toBeNull()
  })

  test("镜像层盒子对齐输入框（宽高随自增高）", () => {
    type("@code 看下", 9)
    ;(box as unknown as MockEl).offsetHeight = 72 // 输入框换成两行高
    type("@code 看下\n第二行", 14)
    const m = mirror()!
    expect(m.style.left).toBe("6px")
    expect(m.style.top).toBe("6px")
    expect(m.style.width).toBe("300px")
    expect(m.style.height).toBe("72px")
  })

  test("syncMentionHighlight：模块外改写输入框后能手动补画", () => {
    // 模拟「草稿恢复 / 历史导航 / 待办填入」直接赋值 .value 且尚未发 input 的情况
    type("", 0)
    box.value = "@wps 导出"
    expect(mirror()).toBeNull()
    syncMentionHighlight()
    expect(parts()).toEqual([
      ["@wps", true],
      [" 导出", false],
    ])
  })
})
