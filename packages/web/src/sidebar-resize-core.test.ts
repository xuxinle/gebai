import { describe, expect, test } from "bun:test"
import {
  clampSidebarWidth,
  normalizeSidebarWidth,
  sidebarWidthByKey,
  sidebarWidthFromPointer,
  SIDEBAR_DEFAULT_W,
  SIDEBAR_KEY_STEP,
  SIDEBAR_MAX_W,
  SIDEBAR_MIN_MAIN,
  SIDEBAR_MIN_W,
} from "./sidebar-resize-core"

/** 会话列表宽度调节的纯逻辑单测（无 DOM，与 sidebar-resize.ts 的宿主实现分离）。 */

describe("clampSidebarWidth（宽度夹取）", () => {
  test("常规区间原样（四舍五入）", () => {
    expect(clampSidebarWidth(320, 1440)).toBe(320)
    expect(clampSidebarWidth(320.4, 1440)).toBe(320)
    expect(clampSidebarWidth(320.6, 1440)).toBe(321)
  })

  test("低于最小宽度抬到 SIDEBAR_MIN_W", () => {
    expect(clampSidebarWidth(120, 1440)).toBe(SIDEBAR_MIN_W)
    expect(clampSidebarWidth(0, 1440)).toBe(SIDEBAR_MIN_W)
    expect(clampSidebarWidth(-50, 1440)).toBe(SIDEBAR_MIN_W)
  })

  test("高于最大宽度压回 SIDEBAR_MAX_W", () => {
    expect(clampSidebarWidth(9999, 2560)).toBe(SIDEBAR_MAX_W)
  })

  test("窗口不宽时按「会话区至少 SIDEBAR_MIN_MAIN」收紧", () => {
    const win = SIDEBAR_MIN_MAIN + 300
    expect(clampSidebarWidth(9999, win)).toBe(300)
    expect(clampSidebarWidth(9999, win)).toBe(win - SIDEBAR_MIN_MAIN)
  })

  test("窗口过窄：以最小宽度为准（不给出不可用的侧栏）", () => {
    expect(clampSidebarWidth(400, 600)).toBe(SIDEBAR_MIN_W)
    expect(clampSidebarWidth(400, 0)).toBe(SIDEBAR_MIN_W)
  })
})

describe("sidebarWidthFromPointer（指针换算）", () => {
  test("宽度 = 指针 x − 侧栏左缘", () => {
    expect(sidebarWidthFromPointer(500, 0)).toBe(500)
    expect(sidebarWidthFromPointer(500, 20)).toBe(480)
    expect(sidebarWidthFromPointer(120, 20)).toBe(100)
  })
})

describe("normalizeSidebarWidth（持久化值归一化）", () => {
  test("有限正数认（串也认，四舍五入）", () => {
    expect(normalizeSidebarWidth(280)).toBe(280)
    expect(normalizeSidebarWidth(280.6)).toBe(281)
    expect(normalizeSidebarWidth("320")).toBe(320)
    expect(normalizeSidebarWidth(" 320.5 ")).toBe(321)
  })

  test("脏值一律返回 null（表示「用缺省」，不是「用 0」）", () => {
    for (const raw of [undefined, null, "", "abc", "auto", 0, -1, Number.NaN, Number.POSITIVE_INFINITY, {}, [], true]) {
      expect(normalizeSidebarWidth(raw)).toBeNull()
    }
  })

  test("缺省值本身就在合法区间内", () => {
    expect(clampSidebarWidth(SIDEBAR_DEFAULT_W, 1280)).toBe(SIDEBAR_DEFAULT_W)
  })
})

describe("sidebarWidthByKey（键盘调节）", () => {
  test("左右方向键各走一步，其余键不响应", () => {
    expect(sidebarWidthByKey(300, "ArrowLeft")).toBe(300 - SIDEBAR_KEY_STEP)
    expect(sidebarWidthByKey(300, "ArrowRight")).toBe(300 + SIDEBAR_KEY_STEP)
    for (const k of ["ArrowUp", "ArrowDown", "Enter", "a", " "]) expect(sidebarWidthByKey(300, k)).toBeNull()
  })
})
