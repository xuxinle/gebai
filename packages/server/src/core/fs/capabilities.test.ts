/**
 * 能力位计算（`core/fs/capabilities.ts`）：必须与各路由的闸门**同口径同顺序**。
 * 错法都很隐蔽：多给一分 → 前端渲染出点击就 403 的入口；少给一分 → 本地模式凭空少功能。
 */
import { describe, expect, test } from "bun:test"
import { computeCapabilities, type CapabilityInput } from "./capabilities"

const base: CapabilityInput = {
  sandboxed: false,
  terminalEnabled: true,
  terminalAvailable: true,
  fsWritable: true,
  lspEnabled: true,
  lspAvailable: true,
}

const caps = (over: Partial<CapabilityInput> = {}) => computeCapabilities({ ...base, ...over })

describe("服务模式（沙箱非豁免用户）", () => {
  test("终端与语言服务器都不可用，且各带原因；任意路径根也不可用", () => {
    const c = caps({ sandboxed: true })
    expect(c.localFs).toBe(false)
    expect(c.terminal.enabled).toBe(false)
    expect(c.lsp.enabled).toBe(false)
    expect(c.terminal.reason).toContain("沙箱")
    expect(c.lsp.reason).toContain("沙箱")
  })

  test("沙箱判定优先于开关：即使开关都打开也只因沙箱拒绝", () => {
    const c = caps({ sandboxed: true, terminalEnabled: true, lspEnabled: true, fsWritable: true })
    expect(c.terminal.reason).toContain("沙箱")
    expect(c.lsp.reason).toContain("沙箱")
  })
})

describe("本地模式", () => {
  test("默认全部可用（本地形态不该少任何入口）", () => {
    const c = caps()
    expect(c).toEqual({ localFs: true, terminal: { enabled: true }, lsp: { enabled: true } })
  })

  test("GEBAI_TERMINAL=false → 只关终端，不动 LSP 与任意路径", () => {
    const c = caps({ terminalEnabled: false })
    expect(c.terminal.enabled).toBe(false)
    expect(c.terminal.reason).toContain("GEBAI_TERMINAL")
    expect(c.lsp.enabled).toBe(true)
    expect(c.localFs).toBe(true)
  })

  test("终端服务未注入 → 同样按不可用（配置开着也没用）", () => {
    expect(caps({ terminalAvailable: false }).terminal.enabled).toBe(false)
    expect(caps({ lspAvailable: false }).lsp.enabled).toBe(false)
  })

  test("只读工作区（GEBAI_FS_WRITE=false）→ 终端不可用（与路由 READ_ONLY 拒绝同口径）", () => {
    const c = caps({ fsWritable: false })
    expect(c.terminal.enabled).toBe(false)
    expect(c.terminal.reason).toContain("只读")
    // 只读不影响 LSP（它不落盘）与任意路径根（读还能用）
    expect(c.lsp.enabled).toBe(true)
    expect(c.localFs).toBe(true)
  })

  test("GEBAI_LSP=false → 只关 LSP", () => {
    const c = caps({ lspEnabled: false })
    expect(c.lsp.enabled).toBe(false)
    expect(c.terminal.enabled).toBe(true)
  })
})

describe("两侧不漂移：不可用必定带原因", () => {
  test("四种不可用组合都给出非空 reason（前端诊断与开关帮助文案直接用）", () => {
    const cases: Array<Partial<CapabilityInput>> = [
      { sandboxed: true },
      { terminalEnabled: false },
      { terminalAvailable: false },
      { fsWritable: false },
    ]
    for (const c of cases) expect(caps(c).terminal.reason?.length ?? 0).toBeGreaterThan(0)
    expect(caps({ lspEnabled: false }).lsp.reason?.length ?? 0).toBeGreaterThan(0)
  })
})
