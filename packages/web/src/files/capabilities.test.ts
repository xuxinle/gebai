/**
 * 工作台能力位（`files/capabilities.ts`）：**入口该不该出现**的判据。
 *
 * 这些规则的错法都很隐蔽：多显示一个入口 → 用户点开看到一句 403；少显示一个 → 本地模式凭空少功能。
 * 两种都不会报错，只能靠把判据钉死。
 */
import { describe, expect, test } from "bun:test"
import {
  canOpenArbitraryPath,
  canOpenOutsideWorkspace,
  canUseLsp,
  canUseTerminal,
  dockViewOf,
  gitCapsOf,
  gitRemoteAvailable,
  gitUiAvailable,
  gitWriteAvailable,
  resolveCapabilities,
} from "./capabilities"
import type { RootsResponse } from "./api"

const roots = (over: Partial<RootsResponse> = {}): RootsResponse => ({
  enabled: true,
  writable: true,
  gitEnabled: true,
  gitWrite: true,
  gitRemote: true,
  sandboxed: false,
  showHidden: true,
  maxRead: 1,
  maxWrite: 1,
  maxUpload: 1,
  roots: [],
  ...over,
})

describe("resolveCapabilities：缺省按可用处理（旧服务端不炸）", () => {
  test("完全没有 capabilities 字段 → 终端 / LSP / 任意路径都可用", () => {
    const c = resolveCapabilities(roots())
    expect(canUseTerminal(c)).toBe(true)
    expect(canUseLsp(c)).toBe(true)
    expect(canOpenArbitraryPath(c)).toBe(true)
  })

  test("请求失败（null）同样按可用处理", () => {
    const c = resolveCapabilities(null)
    expect(canUseTerminal(c)).toBe(true)
  })

  test("服务端明确回 enabled:false → 不可用，并保留原因", () => {
    const c = resolveCapabilities(
      roots({
        capabilities: {
          localFs: false,
          terminal: { enabled: false, reason: "服务模式下不开放终端" },
          lsp: { enabled: false, reason: "服务模式下不开放语言服务器" },
        },
      }),
    )
    expect(canUseTerminal(c)).toBe(false)
    expect(canUseLsp(c)).toBe(false)
    expect(c.terminal.reason).toContain("终端")
    expect(canOpenArbitraryPath(c)).toBe(false)
    expect(canOpenOutsideWorkspace(c)).toBe(false)
  })

  test("单项缺字段各自独立回落（一项关闭不影响另一项）", () => {
    const c = resolveCapabilities(roots({ capabilities: { localFs: false } as never }))
    expect(canUseTerminal(c)).toBe(true) // 没给的项按可用
    expect(canUseLsp(c)).toBe(true)
    expect(canOpenArbitraryPath(c)).toBe(false) // 明确给了 false
  })
})

describe("Git 侧能力", () => {
  test("Git 未启用 → 工具窗与变更面板整体不出现（写/远程自然也都没有）", () => {
    const g = gitCapsOf(roots({ gitEnabled: false }))
    expect(gitUiAvailable(g)).toBe(false)
    expect(gitWriteAvailable(g)).toBe(false)
    expect(gitRemoteAvailable(g)).toBe(false)
  })

  test("写开关关闭 → 写按钮消失，但只读浏览（日志/差异）仍在", () => {
    const g = gitCapsOf(roots({ gitWrite: false }))
    expect(gitUiAvailable(g)).toBe(true)
    expect(gitWriteAvailable(g)).toBe(false)
    expect(gitRemoteAvailable(g)).toBe(true) // 只关写不动远程（推/拉是另一开关）
  })

  test("远程开关关闭 → 远程动作按钮组消失，本地写仍在", () => {
    const g = gitCapsOf(roots({ gitRemote: false }))
    expect(gitRemoteAvailable(g)).toBe(false)
    expect(gitWriteAvailable(g)).toBe(true)
  })

  test("工作区只读（GEBAI_FS_WRITE=false）→ 写与远程都不可用（落盘必然失败）", () => {
    const g = gitCapsOf(roots({ writable: false }))
    expect(gitWriteAvailable(g)).toBe(false)
    expect(gitRemoteAvailable(g)).toBe(false)
    expect(gitUiAvailable(g)).toBe(true)
  })

  test("缺省/空输入按**可用**（首屏根清单未到时先不藏入口，避免闪烁）", () => {
    const g = gitCapsOf(null)
    expect(gitUiAvailable(g)).toBe(true)
    expect(gitWriteAvailable(g)).toBe(true)
    expect(gitRemoteAvailable(g)).toBe(true)
  })

  test("只读时四个布尔的正交组合（哪些入口该没、哪些该留）", () => {
    // 回归：这组判据以前在 `main.ts` 里另有一份内联实现（`writable && gitWrite` 写了两遍），
    // 两个来源迟早会漂。这里把「哪组开关下哪些入口存在」钉住：
    //  · 只读（gitWrite=false）→ 写按钮段灭，但**远程**仍可（推/拉是另一开关）
    //  · 远程关（gitRemote=false）→ 远程动作段灭，但**本地写**仍在
    //  · 工作区只读（writable=false）→ 写与远程都灭（落盘必然失败）
    const readonly = gitCapsOf({ gitEnabled: true, gitWrite: false, gitRemote: true, writable: true })
    expect(gitWriteAvailable(readonly)).toBe(false)
    expect(gitRemoteAvailable(readonly)).toBe(true)

    const noRemote = gitCapsOf({ gitEnabled: true, gitWrite: true, gitRemote: false, writable: true })
    expect(gitWriteAvailable(noRemote)).toBe(true)
    expect(gitRemoteAvailable(noRemote)).toBe(false)

    const fsReadonly = gitCapsOf({ gitEnabled: true, gitWrite: true, gitRemote: true, writable: false })
    expect(gitWriteAvailable(fsReadonly)).toBe(false)
    expect(gitRemoteAvailable(fsReadonly)).toBe(false)
    // 只读浏览（工具窗/日志/差异）在任何一组下都仍在
    expect(gitUiAvailable(fsReadonly)).toBe(true)
  })
})

describe("dockViewOf：记忆里的终端不可用时回退 Git", () => {
  const off = resolveCapabilities(roots({ capabilities: { localFs: false, terminal: { enabled: false }, lsp: { enabled: false } } }))
  const on = resolveCapabilities(roots())

  test("终端可用 → 按记忆", () => {
    expect(dockViewOf("terminal", on)).toBe("terminal")
    expect(dockViewOf("git", on)).toBe("git")
    expect(dockViewOf(null, on)).toBe("git")
  })

  test("终端不可用 → 恒回 Git（否则开局就是一块不可用空底栏）", () => {
    expect(dockViewOf("terminal", off)).toBe("git")
    expect(dockViewOf(null, off)).toBe("git")
  })
})
