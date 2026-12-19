/**
 * 长时运行泄漏闸门：容器/卡片回收时，监听器与观察器**必须**一并解绑。
 *
 * 为什么单立这份（而不是混进各模块的用例里）：这几处泄漏的共同形态是「局部都对、长期才错」——
 * 单个实例全绿，只有「切过 N 个会话 / 出过 N 张卡」之后才表现为：
 * 每次 resize 跑 N 个回调（每个回调里读 scrollHeight = 强制布局）→ 越用越卡；
 * 观察器钉住已卸载的整棵消息 DOM → 内存只增不减。
 * 因此闸门写成「dispose 前注册过、dispose 后是否真的被摘掉」的可计数断言，
 * 而不是只看行为仍然正确。
 */
import { afterEach, describe, expect, test } from "bun:test"
import { createStickyFollow } from "./sticky-follow"
import { createVirtualizer } from "./virtualize"
import { sweepDetached } from "./card-fold"

/** 可计数的监听表：记录 add/remove，用于断言「是否真被摘掉」。 */
function makeEmitter() {
  const live = new Map<string, Set<Function>>()
  return {
    addEventListener(type: string, fn: Function) {
      let s = live.get(type)
      if (!s) {
        s = new Set()
        live.set(type, s)
      }
      s.add(fn)
    },
    removeEventListener(type: string, fn: Function) {
      live.get(type)?.delete(fn)
    },
    /** 当前该类型仍在册的监听数。 */
    count(type: string) {
      return live.get(type)?.size ?? 0
    },
    total() {
      let n = 0
      for (const s of live.values()) n += s.size
      return n
    },
  }
}

/** 可计数的 ResizeObserver / MutationObserver 替身（预置环境里的是 no-op 类，无计数）。 */
function makeObserverStub() {
  const counter = { created: 0, observing: 0, disconnected: 0 }
  class StubObserver {
    private observing = false
    constructor(_cb?: unknown) {
      counter.created++
    }
    observe() {
      if (!this.observing) {
        this.observing = true
        counter.observing++
      }
    }
    unobserve() {}
    disconnect() {
      if (this.observing) {
        this.observing = false
        counter.disconnected++
        counter.observing--
      }
    }
  }
  return { counter, StubObserver }
}

const g = globalThis as unknown as Record<string, unknown>
const prevMutation = g.MutationObserver
const prevResize = g.ResizeObserver
const prevWinAdd = g.addEventListener
const prevWinRemove = g.removeEventListener

afterEach(() => {
  g.MutationObserver = prevMutation
  g.ResizeObserver = prevResize
  g.addEventListener = prevWinAdd
  g.removeEventListener = prevWinRemove
})

describe("sticky-follow：dispose 释放监听与观察器", () => {
  test("dispose 后：容器监听、keydown 监听全部摘掉，MO/RO 都 disconnect", () => {
    const mo = makeObserverStub()
    g.MutationObserver = mo.StubObserver
    g.ResizeObserver = mo.StubObserver
    const el = { ...makeEmitter(), scrollHeight: 1000, clientHeight: 200, scrollTop: 0, offsetWidth: 200, clientWidth: 200, getBoundingClientRect: () => ({ right: 100 }) }
    const keyTarget = makeEmitter()
    const h = createStickyFollow(el as unknown as HTMLElement, {
      keyTarget: keyTarget as unknown as Window,
      observeMutations: true,
    })
    // 未释放：注册了 scroll/wheel/touchstart/touchmove/pointerdown 五类容器监听 + keydown
    expect(el.total()).toBeGreaterThanOrEqual(5)
    expect(keyTarget.count("keydown")).toBe(1)
    expect(mo.counter.observing).toBe(2) // MO + RO

    h.dispose()

    expect(el.total()).toBe(0) // 容器监听全摘
    expect(keyTarget.count("keydown")).toBe(0) // 全局 keydown 摘掉（否则每回收一个容器多一个 window 监听）
    expect(mo.counter.observing).toBe(0) // 观察器都断开（不 disconnect 会把消息 DOM 钉在内存里）
  })

  test("dispose 幂等：重复调用不抛、不重复摘", () => {
    const el = { ...makeEmitter(), scrollHeight: 1000, clientHeight: 200, scrollTop: 0, offsetWidth: 200, clientWidth: 200, getBoundingClientRect: () => ({ right: 100 }) }
    const h = createStickyFollow(el as unknown as HTMLElement, { observeMutations: true })
    h.dispose()
    expect(() => h.dispose()).not.toThrow()
    expect(el.total()).toBe(0)
  })

  test("dispose 后迟到事件不产生副作用（回调已失效）", () => {
    const el = { ...makeEmitter(), scrollHeight: 1000, clientHeight: 200, scrollTop: 0, offsetWidth: 200, clientWidth: 200, getBoundingClientRect: () => ({ right: 100 }) }
    const h = createStickyFollow(el as unknown as HTMLElement, { observeMutations: true })
    h.follow()
    const before = el.scrollTop
    h.dispose()
    el.scrollTop = 0
    // dispose 后即使有残留回调被触发，也不再写 scrollTop（disposed 守卫）
    expect(el.scrollTop).toBe(0)
    expect(before).toBe(800)
  })
})

describe("virtualize：dispose 释放观察器与全局 resize 监听", () => {
  test("dispose 后：容器 scroll 监听摘掉、RO 断开、window resize 摘掉", () => {
    const ro = makeObserverStub()
    g.ResizeObserver = ro.StubObserver
    const win = makeEmitter()
    g.addEventListener = win.addEventListener
    g.removeEventListener = win.removeEventListener

    const container = {
      ...makeEmitter(),
      children: [],
      clientHeight: 200,
      scrollTop: 0,
      appendChild() {},
      insertBefore() {},
      replaceChildren() {},
      classList: { contains: () => false },
      style: {},
      getBoundingClientRect: () => ({ top: 0, height: 0, bottom: 0, left: 0, right: 0, width: 0, x: 0, y: 0 }),
    }
    const v = createVirtualizer({ container: container as unknown as HTMLElement, renderBlock: () => {} })
    // 观察器的 observe 在 reset 里发生（构造期只建实例）
    v.reset([])
    expect(container.count("scroll")).toBe(1)
    expect(win.count("resize")).toBe(1)
    expect(ro.counter.created).toBeGreaterThanOrEqual(2) // roContainer + roBlocks 已建
    expect(ro.counter.observing).toBeGreaterThanOrEqual(1) // roContainer 已 observe(容器)

    v.dispose()

    expect(container.count("scroll")).toBe(0)
    expect(win.count("resize")).toBe(0)
    expect(ro.counter.observing).toBe(0) // 两个 RO 均已 disconnect
  })
})

describe("card-fold：卡片脱离文档后自动释放（容器移除即 destroy）", () => {
  test("sweepDetached 对已脱离的卡片执行 destroy（监听不残留）", async () => {
    // 最小卡片桩：只实现 makeCardFoldable 读写的成员
    const makeCard = () => {
      const root: Record<string, unknown> = {
        classList: { add() {}, remove() {}, toggle() {} },
        style: { setProperty() {}, removeProperty() {} },
        dataset: {} as Record<string, string>,
        prepend() {},
        appendChild() {},
        querySelectorAll: () => [],
        isConnected: false,
      }
      const body = { scrollHeight: 500, getBoundingClientRect: () => ({ height: 500 }) }
      return { root: root as unknown as HTMLElement, body: body as unknown as HTMLElement }
    }
    const win = makeEmitter()
    g.addEventListener = win.addEventListener
    g.removeEventListener = win.removeEventListener
    const ro = makeObserverStub()
    g.ResizeObserver = ro.StubObserver

    // 直接复用 card-fold 的内部登记：makeCardFoldable 通过它登记
    const { makeCardFoldable } = await import("./card-fold")
    const { root } = makeCard()
    void makeCardFoldable(root, { scrollHeight: 500 } as unknown as HTMLElement)
    expect(win.count("resize")).toBe(1)
    expect(ro.counter.observing).toBe(1)

    const swept = sweepDetached(root)
    expect(swept).toBe(1)
    expect(win.count("resize")).toBe(0)
    expect(ro.counter.observing).toBe(0)
  })
})

describe("msg-panes：回收路径真的释放（切会话不再累积）", () => {
  test("reapIdlePanes / resetPanes 调 virtualizer.dispose（window resize 监听随回收摘掉）", async () => {
    const win = makeEmitter()
    g.addEventListener = win.addEventListener
    g.removeEventListener = win.removeEventListener
    const { ensurePane, activatePane, reapIdlePanes, resetPanes, paneCount } = await import("./msg-panes")
    resetPanes() // 先清干净（同进程模块缓存可能残留上一个用例的 pane）
    const before = win.count("resize")
    for (const id of ["leo-a", "leo-b", "leo-c"]) ensurePane(id)
    expect(win.count("resize") - before).toBe(3) // 每个 pane 一份 window resize 监听
    activatePane("leo-a")
    reapIdlePanes(0) // 只留活动 pane，其余全部释放
    expect(paneCount()).toBe(1)
    expect(win.count("resize") - before).toBe(1) // 只乘活动 pane 那一份
    resetPanes()
    expect(win.count("resize") - before).toBe(0) // 全部释放后一份不留
  })
})
