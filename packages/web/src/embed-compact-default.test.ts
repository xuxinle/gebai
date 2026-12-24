import { afterAll, afterEach, describe, expect, test } from "bun:test"
import { getCompactModeSetting, setCompactFallback } from "./compact-mode"

/**
 * 嵌入态默认简略模式的**优先级**契约。
 *
 * 优先级从高到低：用户显式选择（localStorage） > 服务端全局默认（`GEBAI_UI_COMPACT`） >
 * 嵌入态默认（`gb_compact`，缺省开） > 关闭。
 *
 * 锁这条是因为「默认值」最容易写错成「强制值」：嵌入场景默认简略是为了少些噪声，但用户/部署方
 * 显式说过要完整模式时，嵌入默认不得翻回去。
 */
const g = globalThis as Record<string, unknown>
const doc = (g.document ??= {}) as Record<string, unknown>
doc.documentElement ??= { dataset: {} }
const root = doc.documentElement as Record<string, unknown>
root.dataset ??= {}
if (typeof doc.dispatchEvent !== "function") doc.dispatchEvent = () => true
if (typeof doc.addEventListener !== "function") doc.addEventListener = () => {}
if (!("localStorage" in g)) {
  const map = new Map<string, string>()
  g.localStorage = {
    getItem: (k: string) => map.get(k) ?? null,
    setItem: (k: string, v: string) => void map.set(k, String(v)),
    removeItem: (k: string) => void map.delete(k),
    clear: () => map.clear(),
    key: (i: number) => [...map.keys()][i] ?? null,
    get length() {
      return map.size
    },
  } as Storage
}
if (!("window" in g) || !g.window) g.window = g

const INJECTED = "__GEBAI_UI_COMPACT__"
const store = g.localStorage as Storage

function reset(): void {
  store.removeItem("gebai.ui.compact")
  delete g[INJECTED]
  setCompactFallback(null)
}

afterEach(reset)
afterAll(reset)

describe("嵌入态默认简略模式的优先级", () => {
  test("未设置嵌入默认：保持关闭（非嵌入场景行为不变）", () => {
    expect(getCompactModeSetting()).toBe("off")
  })

  test("嵌入默认 on：未做任何显式选择时生效", () => {
    setCompactFallback("on")
    expect(getCompactModeSetting()).toBe("on")
  })

  test("用户显式 off 压过嵌入默认（嵌入默认只是默认值，不是强制值）", () => {
    setCompactFallback("on")
    store.setItem("gebai.ui.compact", "off")
    expect(getCompactModeSetting()).toBe("off")
  })

  test("用户显式 on 与服务端全局默认都比嵌入默认优先（不冲突时也成立）", () => {
    setCompactFallback("on")
    store.setItem("gebai.ui.compact", "on")
    expect(getCompactModeSetting()).toBe("on")
    store.removeItem("gebai.ui.compact")
    g[INJECTED] = true
    expect(getCompactModeSetting()).toBe("on")
  })

  test("服务端全局默认 off（未注入）时不额外翻转：嵌入默认仍生效", () => {
    setCompactFallback("on")
    g[INJECTED] = false
    expect(getCompactModeSetting()).toBe("on")
  })

  test("清除嵌入默认（非嵌入页面）后回到关闭", () => {
    setCompactFallback("on")
    expect(getCompactModeSetting()).toBe("on")
    setCompactFallback(null)
    expect(getCompactModeSetting()).toBe("off")
  })
})
