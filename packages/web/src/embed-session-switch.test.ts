/**
 * 嵌入桥的会话切换契约守卫（源码结构断言，不需浏览器）。
 *
 * 锁的是一个真实缺陷：`openSession` 曾经只调 `enterSessionView`（把容器摆到台前）而漏了
 * `setCurrentSession`（改「当前会话」本身）。两个函数看着都在「切会话」，职责却不同：
 * - `setCurrentSession` 才写 `currentSession`，后续 `prompt`/`stop`/`resumeSessionId`/宿主工具注册
 *   全都读它；
 * - `enterSessionView` 只切视图显隐，读的是 `getCurrentSession()`。
 * 漏掉的现场表现很隐蔽：新建会话在服务端确实建出来了，但当前会话还是旧的，宿主发消息落到**原会话**里，
 * 刷新才看得出错位。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const src = readFileSync(join(import.meta.dir, "embed-bridge.ts"), "utf8")

/** 取一个函数体（按花括号配对，取首个 `export function`/`function` 定义）。 */
function fnBody(name: string, kind: "async function" | "function" = "async function"): string {
  const at = src.indexOf(`${kind} ${name}(`)
  if (at < 0) return ""
  const start = src.indexOf("{", src.indexOf(")", at))
  let depth = 0
  for (let i = start; i < src.length; i++) {
    if (src[i] === "{") depth++
    else if (src[i] === "}") {
      depth--
      if (depth === 0) return src.slice(start, i + 1)
    }
  }
  return ""
}

describe("嵌入桥会话切换（setCurrentSession 与 enterSessionView 缺一不可）", () => {
  const body = fnBody("openSession")

  test("openSession 确实改当前会话（不是只切视图）", () => {
    expect(body).toContain("setCurrentSession(")
  })

  test("顺序：先 setCurrentSession 再 enterSessionView → loadMessages", () => {
    const setAt = body.indexOf("setCurrentSession(")
    const viewAt = body.indexOf("enterSessionView(")
    const loadAt = body.indexOf("loadMessages(")
    expect(setAt).toBeGreaterThan(-1)
    expect(viewAt).toBeGreaterThan(setAt)
    expect(loadAt).toBeGreaterThan(viewAt)
  })

  test("setCurrentSession 用的是查到的会话信息（不是 id 字符串）", () => {
    // currentSession 是可空对象（读 name/ctxTokens/modelConfig），传 id 会让下游读属性全成 undefined
    expect(body).toMatch(/setCurrentSession\(\s*info\s*\)/)
  })

  test("session.new / session.open / prompt 三条命令都经 openSession 切会话", () => {
    for (const key of ['"session.open"', '"session.new"']) {
      const at = src.indexOf(`${key}: async`)
      expect(at).toBeGreaterThan(-1)
      const seg = src.slice(at, at + 400)
      expect(seg).toContain("openSession(")
    }
    // prompt：指定了别的会话就先切过去（保证发送链路绑定目标会话）
    const promptAt = src.indexOf("prompt: async")
    expect(src.slice(promptAt, promptAt + 500)).toContain("openSession(")
  })
})
