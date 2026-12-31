/**
 * 消息导航列的两条硬不变量（流式热路径 + 切会话正确性）。
 *
 * ## 背景一：布局重排的闸门（必须保留）
 *
 * msg-nav 的 MutationObserver 监听容器 `characterData`，流式输出每次改文本（节流 120ms）都会触发
 * `updateMsgNav`。修前它每次都对**全部**导航段逐个写 `style.top`。这道闸门要留着：短横线的位置
 * 只由「段数 + 可用高度 + 可滚动」决定（等距紧凑排列，与消息实际高度无关），输入没变则结果必同。
 *
 * ## 背景二：高亮那道闸门必须删掉（它把正确性优化掉了）
 *
 * 修前高亮用「段数 + 视口中心屏幕坐标 + scrollHeight」做跳过签名——**这三个量都不随滚动变化**
 * （视口中心是容器在页面上的位置，不是内容位置）。于是「块全部挂载、scrollHeight 恒定」时
 * 一滚动签名就不变，高亮冻结在某个段上不动。真实浏览器实测：视口压到 300px、scrollHeight 恒 594，
 * 滚动位置从顶到底扫过，高亮一直停在第 2 段（正确值应为 2 → 1 → 0）。
 *
 * 本文件钉住：布局闸门必须在；高亮闸门必须在**且其输入必须含滚动位置**。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const src = () => readFileSync(join(import.meta.dirname, "msg-nav.ts"), "utf8")

/**
 * 剥掉注释后的源码：源码扫描类断言必须只看**代码**。
 *
 * 教训：本文件里那些 `not.toContain("chunks.msgs")` 类断言会被“解释根因的注释”误命中
 * （注释里正好写到了旧写法）——于是断言永远失败、或者反过来把注释当成回退证据。
 * 先剥注释再断言，两种误判都不会发生。
 */
const code = (s: string): string =>
  s
    .replace(/\/\*[\s\S]*?\*\//g, "") // 块注释
    .replace(/(^|[^:])\/\/[^\n]*/g, "$1") // 行注释（避开 http:// 这类）

describe("消息导航列：布局重排的闸门（流式期间每 120ms 一次）", () => {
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
})

describe("消息导航列：高亮必须跟随滚动", () => {
  test("高亮判定里不得出现跨帧跳过签名（lastActiveKey 已删除）", () => {
    const s = src()
    // 根因：视口中心屏幕坐标 + scrollHeight 都不随滚动变化 → 签名恒定 → 高亮冻结。
    // 这条断言钉住「不许把这套早退加回来」。
    expect(s).not.toContain("lastActiveKey")
    const at = s.indexOf("function updateActiveSeg(")
    expect(at).toBeGreaterThan(-1)
    const body = s.slice(at, at + 1600)
    // 探测本身必须存在（按视口中心比较每段顶部）
    expect(body).toContain("topOf(")
    expect(body).toContain("center")
    // 唯一允许的早退是「没有段」
    expect(body.indexOf("=== lastActiveKey")).toBe(-1)
  })

  test("写 DOM 那一层仍有「同一个索引不重复写」的成本闸门", () => {
    const s = src()
    const at = s.indexOf("function setActive(")
    expect(at).toBeGreaterThan(-1)
    const body = s.slice(at, at + 400)
    // 探测很轻、写 class 才贵：以「结果没变就不写」替代「输入没变就不探测」
    expect(body).toContain("if (idx === activeIdx) return")
  })
})

describe("消息导航列：段表只由 pane 清单派生（切会话不许丢掉运行期新增）", () => {
  test("存在唯一入口 syncMsgNav，且它读 pane 的完整清单", () => {
    const s = src()
    expect(s).toContain("export function syncMsgNav(")
    const at = s.indexOf("export function syncMsgNav(")
    const body = code(s.slice(at, at + 1600))
    // 数据源必须是 pane 的完整清单（navMsgs 的对外读取口），不是 chunks.msgs（上次历史快照）
    expect(body).toContain("paneMessages(")
    expect(body).not.toContain("chunks.msgs")
    expect(body).toContain("buildNavSegs")
  })

  test("两个触发点都在（切会话 / 清单变化），且观察器不再从 DOM 反推段表", () => {
    const s = src()
    expect(s).toContain("onPaneActivate(")
    expect(s).toContain("onPaneMessages(")
    // 旧实现用 DOM 反推（isTopUserMsg / previewOfNode）——它无法分辨「用户输入」与
    // 「子会话过程区里的 user 消息」，且让段表有了第二个数据源。这两个函数必须消失。
    expect(s).not.toContain("isTopUserMsg")
    expect(s).not.toContain("previewOfNode")
  })

  test("段表不许有第二写入点（setMsgNavSegs / appendMsgNavSeg 已删除）", () => {
    const s = src()
    expect(s).not.toContain("export function setMsgNavSegs(")
    expect(s).not.toContain("export function appendMsgNavSeg(")
  })

  test("换会话/清空段表时签名必须重置（否则把上个会话的签名当本次已写）", () => {
    const s = src()
    for (const fn of ["syncMsgNav", "clearMsgNav"]) {
      const at = s.indexOf(`export function ${fn}(`)
      expect(at).toBeGreaterThan(-1)
      const body = s.slice(at, at + (fn === "syncMsgNav" ? 1600 : 400))
      // 两者都要维护 lastSegsKey / lastLayoutKey：前者决定「要不要重建 DOM」，后者决定「要不要写位置」
      expect(body).toMatch(/lastSegsKey\s*=|lastLayoutKey\s*=/)
    }
  })

  test("切回会话的重建走 buildMsgNav()，不得再按旧历史快照传参", () => {
    const s = readFileSync(join(import.meta.dirname, "sessions.ts"), "utf8")
    const at = s.indexOf("async function activatePaneFast(")
    expect(at).toBeGreaterThan(-1)
    const fn = code(s.slice(at, at + 3000))
    expect(fn).toContain("buildMsgNav()")
    // 根因：buildMsgNav(t.msgs) 用上次历史快照覆盖段表 → 快照之后发的消息从导航列消失
    expect(fn).not.toContain("buildMsgNav(t.msgs)")
    expect(fn).not.toContain("chunks.msgs")
  })
})
