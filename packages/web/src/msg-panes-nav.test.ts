/**
 * 会话容器的**完整消息清单**（`msg-panes.ts` 的 navMsgs）：导航段表的唯一数据源。
 *
 * 这组用例钉住「切回会话后导航列不再丢段」的数据侧：
 *  - 历史重建走 `setPaneMessages`（全量替换）；
 *  - 运行期新增走 `appendPaneMessage`（追加，幂等）；
 *  - 两者合成同一份清单，段表从它派生 —— 所以「切回」不会再拿旧历史快照覆盖掉运行期新增。
 */
import { afterEach, describe, expect, test } from "bun:test"
import { appendPaneMessage, clearPaneMessages, destroyPane, ensurePane, onPaneMessages, paneMessages, setPaneMessages } from "./msg-panes"
import { buildNavSegs } from "./msg-nav-core"

/** 造一条消息（只填判据用得上的字段）。 */
const msg = (id: string, createdAt = 0) => ({ id, role: "user" as const, content: `问题 ${id}`, createdAt })

afterEach(() => {
  // 用例之间不留容器（destroyPane 会释放虚拟化/粘底实例并从注册表摘除）
  for (const id of ["s1", "s2", "s3"]) destroyPane(id)
})

describe("完整消息清单：历史 + 运行期新增合成同一份", () => {
  test("无容器时读清单得空（消息还没上屏到任何地方）", () => {
    expect(paneMessages("s1")).toEqual([])
  })

  test("历史重建全量替换（含顺序）", () => {
    ensurePane("s1")
    setPaneMessages("s1", [msg("a"), msg("b")] as never)
    expect(paneMessages("s1").map((m) => m.id)).toEqual(["a", "b"])
    setPaneMessages("s1", [msg("c")] as never)
    expect(paneMessages("s1").map((m) => m.id)).toEqual(["c"])
  })

  test("运行期新增追加到清单尾部 —— 切回会话时它仍在（这就是不再丢段的原因）", () => {
    ensurePane("s1")
    setPaneMessages("s1", [msg("a")] as never)
    expect(appendPaneMessage("s1", msg("b") as never)).toBe(true)
    expect(paneMessages("s1").map((m) => m.id)).toEqual(["a", "b"])
    // 段表跟着多一段
    expect(buildNavSegs(paneMessages("s1")).map((s) => s.key)).toEqual(["a", "b"])
  })

  test("同 id 追加是幂等的（回显/重渲染不会让段表长出一条重复段）", () => {
    ensurePane("s1")
    setPaneMessages("s1", [msg("a")] as never)
    appendPaneMessage("s1", msg("a") as never) // 同内容 → 无变更
    appendPaneMessage("s1", msg("a") as never)
    expect(paneMessages("s1")).toHaveLength(1)
    expect(buildNavSegs(paneMessages("s1"))).toHaveLength(1)
  })

  test("同 id 但内容变了 → 原地更新（流式/回显补全），不新增段", () => {
    ensurePane("s1")
    setPaneMessages("s1", [{ ...msg("a"), content: "" }] as never)
    expect(appendPaneMessage("s1", { ...msg("a"), content: "补全后的正文" } as never)).toBe(true)
    const list = paneMessages("s1")
    expect(list).toHaveLength(1)
    expect(list[0].content).toBe("补全后的正文")
  })

  test("无容器时追加是静默空操作（不凭空造容器）", () => {
    expect(appendPaneMessage("nope", msg("x") as never)).toBe(false)
    expect(paneMessages("nope")).toEqual([])
  })

  test("无 id 的消息不进清单（段的 key 依赖它）", () => {
    ensurePane("s1")
    expect(appendPaneMessage("s1", { role: "user", content: "无 id" } as never)).toBe(false)
    expect(paneMessages("s1")).toEqual([])
  })

  test("清单按会话隔离（A 的追加不会串进 B）", () => {
    ensurePane("s1")
    ensurePane("s2")
    setPaneMessages("s1", [msg("a")] as never)
    setPaneMessages("s2", [msg("b")] as never)
    appendPaneMessage("s1", msg("a2") as never)
    expect(paneMessages("s1").map((m) => m.id)).toEqual(["a", "a2"])
    expect(paneMessages("s2").map((m) => m.id)).toEqual(["b"])
  })

  test("取到的清单是副本（外部改动不会污染内部状态）", () => {
    ensurePane("s1")
    setPaneMessages("s1", [msg("a")] as never)
    paneMessages("s1").push(msg("hacked") as never)
    expect(paneMessages("s1").map((m) => m.id)).toEqual(["a"])
  })

  test("清空清单（容器重置）", () => {
    ensurePane("s1")
    setPaneMessages("s1", [msg("a")] as never)
    clearPaneMessages("s1")
    expect(paneMessages("s1")).toEqual([])
  })
})

describe("清单变更通知（导航列的唯一触发之一）", () => {
  test("全量替换、追加、清空都通知；无实际变化不通知（流式增量不白刷段表）", () => {
    ensurePane("s1")
    const hits: string[] = []
    const off = onPaneMessages((sid) => hits.push(sid))
    try {
      setPaneMessages("s1", [msg("a")] as never)
      appendPaneMessage("s1", msg("b") as never)
      appendPaneMessage("s1", msg("b") as never) // 同内容：不通知
      clearPaneMessages("s1")
      expect(hits).toEqual(["s1", "s1", "s1"])
    } finally {
      off()
    }
  })

  test("退订后不再收到通知", () => {
    ensurePane("s1")
    let n = 0
    const off = onPaneMessages(() => n++)
    off()
    setPaneMessages("s1", [msg("a")] as never)
    expect(n).toBe(0)
  })
})
