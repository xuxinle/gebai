/** `context` 工具的运行时开关（`GEBAI_CONTEXT_TOOL`，默认关闭）与配套的提示词引导段。
 *
 * 两者必须**同源同步**：工具没注册却提示「你可以用 context」会让模型调用一个不存在的工具；
 * 反之工具注册了却不给场景引导，模型基本想不到用它（这正是加这个开关的由来）。
 */
import { describe, expect, test } from "bun:test"
import { createGlobalTools, createAllGlobalTools, isContextToolEnabled } from "."

describe("isContextToolEnabled：取值判定", () => {
  test("未设置 → 关闭（默认不开启）", () => {
    expect(isContextToolEnabled({})).toBe(false)
    expect(isContextToolEnabled({ GEBAI_CONTEXT_TOOL: "" })).toBe(false)
  })

  test("on/true/1/yes 开启，大小写与空白不敏感", () => {
    for (const v of ["on", "ON", " On ", "true", "TRUE", "1", "yes", "YES"]) {
      expect(isContextToolEnabled({ GEBAI_CONTEXT_TOOL: v })).toBe(true)
    }
  })

  test("其余取值一律关闭（含拼写错误，不猜测意图）", () => {
    for (const v of ["off", "false", "0", "no", "enable", "opened", "2"]) {
      expect(isContextToolEnabled({ GEBAI_CONTEXT_TOOL: v })).toBe(false)
    }
  })
})

describe("工具表注册门控", () => {
  test("默认不注册 context（其余全局工具照常）", () => {
    const tools = createGlobalTools({})
    expect("context" in tools).toBe(false)
    expect("read" in tools).toBe(true)
    expect("sh" in tools).toBe(true)
    expect("subsession_run" in tools).toBe(true)
  })

  test("开启后注册 context，且只多这一个", () => {
    const off = createGlobalTools({})
    const on = createGlobalTools({ GEBAI_CONTEXT_TOOL: "on" })
    expect("context" in on).toBe(true)
    expect(Object.keys(on).length).toBe(Object.keys(off).length + 1)
    expect(Object.keys(on).filter((k) => !(k in off))).toEqual(["context"])
  })

  test("全量表始终含 context（构建脚本校验清单用，不受运行时开关影响）", () => {
    expect("context" in createAllGlobalTools()).toBe(true)
  })

  test("缺省读 process.env：与启动级配置同惯例", () => {
    const saved = process.env.GEBAI_CONTEXT_TOOL
    try {
      delete process.env.GEBAI_CONTEXT_TOOL
      expect("context" in createGlobalTools()).toBe(false)
      process.env.GEBAI_CONTEXT_TOOL = "on"
      expect("context" in createGlobalTools()).toBe(true)
    } finally {
      if (saved === undefined) delete process.env.GEBAI_CONTEXT_TOOL
      else process.env.GEBAI_CONTEXT_TOOL = saved
    }
  })
})
