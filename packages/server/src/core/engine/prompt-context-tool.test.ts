/** 提示词引导段与 `context` 工具开关同源同步（GEBAI_CONTEXT_TOOL）。
 *
 * 两件必须成立的事：
 *  ① 关闭时不出现任何 context 引导（否则模型会去调一个不存在的工具）；
 *  ② 开启时引导必须在（否则模型想不到用它——这正是开关的配套价值）。
 */
import { describe, expect, test } from "bun:test"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { buildSystemPrompt, PROMPT_SECTION_KEYS } from "./prompt"
import { loadConfig } from "../base/config"
import { Sandbox } from "../security/sandbox"

/** 最小 PromptDeps（只填 buildSystemPrompt 会真正读取的字段）。 */
const depsFor = (home: string) => {
  const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
  return {
    config,
    sandbox: new Sandbox({ home, enabled: false }),
    subAgents: { list: () => [], systemPromptInjection: () => "" },
    channelNote: () => "",
    resolveSubAgentProject: () => undefined,
    presetProjectsFor: () => [],
    loadProjectAgentsMd: async () => "",
  } as never
}

describe("提示词：context 工具引导段随开关同步", () => {
  test("段键已注册（可被 GEBAI_PROMPT_DISABLE 单独裁掉）", () => {
    expect(PROMPT_SECTION_KEYS).toContain("context_tool")
  })

  test("关闭时不出现在系统提示词里", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-prompt-ctx-"))
    try {
      const deps = depsFor(home)
      const prompt = buildSystemPrompt(deps, "sid", "user", {})
      expect(prompt).not.toContain("上下文整理（context 工具已开启）")
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("开启时出现，且给出的是场景判断而非参数复述", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-prompt-ctx-"))
    try {
      const deps = depsFor(home)
      const prompt = buildSystemPrompt(deps, "sid", "user", { GEBAI_CONTEXT_TOOL: "on" })
      expect(prompt).toContain("上下文整理（context 工具已开启）")
      // 场景信号（模型缺的是判断力，不是参数说明）
      expect(prompt).toContain("废料")
      expect(prompt).toContain("走错路")
      // 关键用法纪律也带上：批量 + head/tail + 派生后续跑
      expect(prompt).toContain("head+tail")
      expect(prompt).toContain("ops")
      expect(prompt).toContain("派生新会话")
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("开关取值与工具门控同源（off/未设置都不注入）", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-prompt-ctx-"))
    try {
      const deps = depsFor(home)
      for (const v of ["off", "false", "0", ""]) {
        expect(buildSystemPrompt(deps, "sid", "user", { GEBAI_CONTEXT_TOOL: v })).not.toContain("context 工具已开启")
      }
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })
})
