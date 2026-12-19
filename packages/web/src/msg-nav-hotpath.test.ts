/**
 * 消息导航列的热路径守卫（长会话/长流式下的「越用越卡」）。
 *
 * 背景：msg-nav 的 MutationObserver 监听容器 `characterData`，流式输出每次改文本（节流 120ms）
 * 都会触发 `updateMsgNav`。修前它每次都对**全部**导航段逐个写 `style.top`，再在
 * `updateActiveSeg` 里对若干候选段各做一次 `querySelector('[data-msg-id=…]')` ——
 * 长会话里用户消息上百条时就是每 120ms 上百次样式写 + 上百次 DOM 查询。
 *
 * 修法：两处都可证明「输入没变则结果必同」的重复计算——
 * - 布局签名（段数 + 可用高度 + 可滚动）不变 → 跳过整轮 style 写；
 * - 高亮签名（段数 + 视口中心 + 滚动高度）不变 → 跳过整轮探测。
 * 以源码扫描钉住这两道闸门不被回退掉。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const src = () => readFileSync(join(import.meta.dirname, "msg-nav.ts"), "utf8")

describe("消息导航列：重复计算必须有闸门（流式期间每 120ms 一次）", () => {
  test("布局签名不变时跳过 n 次 style.top 写", () => {
    const s = src()
    const at = s.indexOf("function runUpdate(")
    expect(at).toBeGreaterThan(-1)
    const body = s.slice(at, at + 2000)
    expect(body).toContain("layoutKey")
    expect(body).toContain("lastLayoutKey")
    // style.top 的循环必须在签名比较之内（否则签名白加）
    const guard = body.indexOf("if (layoutKey !== lastLayoutKey)")
    const loop = body.indexOf("bar.style.top")
    expect(guard).toBeGreaterThan(-1)
    expect(loop).toBeGreaterThan(guard)
  })

  test("高亮签名不变时跳过探测（探测含 querySelector DOM 查询）", () => {
    const s = src()
    const at = s.indexOf("function updateActiveSeg(")
    expect(at).toBeGreaterThan(-1)
    const body = s.slice(at, at + 1600)
    expect(body).toContain("lastActiveKey")
    expect(body.indexOf("if (key === lastActiveKey")).toBeGreaterThan(-1)
    // 早退必须在 topOf 探测之前
    expect(body.indexOf("key === lastActiveKey")).toBeLessThan(body.indexOf("topOf("))
  })

  test("换会话/清空导航段时签名必须重置（否则把上个会话的签名当成本次已写）", () => {
    const s = src()
    for (const fn of ["setMsgNavSegs", "clearMsgNav"]) {
      const at = s.indexOf(`export function ${fn}(`)
      expect(at).toBeGreaterThan(-1)
      const body = s.slice(at, at + 600)
      expect(body).toContain("lastLayoutKey = \"\"")
      expect(body).toContain("lastActiveKey = \"\"")
    }
  })
})
