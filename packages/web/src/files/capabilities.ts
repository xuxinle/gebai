/**
 * 文件工作台的**能力位**（纯逻辑，可单测）：把服务端 `/api/v1/roots` 的 `capabilities` 归一成
 * 一组「这个入口该不该出现」的判据。
 *
 * 为什么必须先判再渲染，而不是渲染出来让人点了看报错：
 * 服务模式（沙箱非豁免用户，即 server 形态下的全部用户）里，**终端与语言服务器是硬拒绝**——
 * 它们等同「拉起任意子进程」，与「只能在授权根内读写」完全不是一个量级的风险面，服务端一律 403。
 * 而前端原先的做法是照常渲染入口：活动栏挂着终端按钮、`Ctrl+\`` 挂着键位、点开只看到一句
 * 「沙箱模式下不开放终端」。用户看到的是「一排能点、点开就是错的按钮」——
 * 不能用就**别展示**，这是可用性问题而不是文案问题。
 *
 * 三条设计约定：
 *  1. **服务端是权威**：能力位由服务端给（它才知道当前用户是否沙箱豁免、开关是否打开）；
 *     前端不自己推「服务模式 = 没有终端」——本地模式设了口令同样要登录，但那仍是本地形态（豁免沙箱）。
 *  2. **旧服务端不炸**：`capabilities` 缺省时按「全部可用」处理（等价于改造前的行为），
 *     不因为字段缺失就把终端/LSP 藏掉。
 *  3. **隐藏而不是置灰**（本次的明确取舍）：置灰留下的是「这里有个东西你用不了」的持续噪音，
 *     而能力位表达的是「这套部署里根本没有这个能力」——用户没有可执行的动作，留着只是误导。
 *     开关型的**写操作**（Git 写/远程）同此口径：整组按钮不出现，而不是灰一排。
 */
import type { CapabilityState, RootsResponse, WorkbenchCapabilities } from "./api"

/** 能力位归一：缺省（旧服务端 / 请求失败）时全部按可用处理。 */
export function resolveCapabilities(roots: Pick<RootsResponse, "capabilities"> | null | undefined): WorkbenchCapabilities {
  const c = roots?.capabilities
  if (!c) return { localFs: true, terminal: { enabled: true }, lsp: { enabled: true } }
  return {
    // localFs 直接决定「能不能用任意绝对路径根」：缺字段时按 true（旧服务端行为）。
    localFs: c.localFs !== false,
    terminal: normalizeState(c.terminal, true),
    lsp: normalizeState(c.lsp, true),
  }
}

function normalizeState(v: CapabilityState | undefined, fallback: boolean): CapabilityState {
  if (!v || typeof v !== "object") return { enabled: fallback }
  return { enabled: v.enabled !== false, reason: v.reason || undefined }
}

/** 终端面板可用（活动栏按钮、Ctrl+`、底部工具窗视图都在此判据之后）。 */
export function canUseTerminal(caps: WorkbenchCapabilities): boolean {
  return caps.terminal.enabled
}

/** 语言服务器可用：不可用时**连清单都不请求**（否则服务端每次都回 403，日志里一串红）。 */
export function canUseLsp(caps: WorkbenchCapabilities): boolean {
  return caps.lsp.enabled
}

/** 任意路径根（「打开任意文件夹…」/ 工作区外跳转）可用：服务模式只认已授权根。 */
export function canOpenArbitraryPath(caps: WorkbenchCapabilities): boolean {
  return caps.localFs
}

/**
 * 工作区外文件跳转（语言服务器「转到定义」落到 `/usr/include/...` 这类库文件）是否给：
 * 与任意路径根同一判据——沙箱里根本打不开（服务端 `abs:` 根一律 403），提前不给入口，
 * 而不是让人点一次、弹一句「沙箱模式下不开放工作区外文件」。
 */
export function canOpenOutsideWorkspace(caps: WorkbenchCapabilities): boolean {
  return caps.localFs
}

/* ------------------------------ Git 侧 ------------------------------ */

/** Git 相关能力的输入（来自 `/roots` 的四个布尔）。 */
export interface GitCapsInput {
  gitEnabled: boolean
  gitWrite: boolean
  gitRemote: boolean
  /** 工作区整体可写（GEBAI_FS_WRITE） */
  writable: boolean
}

export function gitCapsOf(roots: Pick<RootsResponse, "gitEnabled" | "gitWrite" | "gitRemote" | "writable"> | null | undefined): GitCapsInput {
  return {
    // 缺字段（旧服务端 / 根清单还没到）一律按**可用**：与 `resolveCapabilities` 同一口径——
    // 「未知 ≠ 不可用」，否则首屏会先画一个没有 Git 入口的空壳，数据到达后再弹回来。
    gitEnabled: roots?.gitEnabled !== false,
    gitWrite: roots?.gitWrite !== false,
    gitRemote: roots?.gitRemote !== false,
    writable: roots?.writable !== false,
  }
}

/**
 * Git 工具窗 / 变更面板的入口是否出现：**服务端压根没有 Git 能力**时两者都不该存在
 * （此时摆出来只会得到「Git 能力未启用」的 503 占位）。
 */
export function gitUiAvailable(g: GitCapsInput): boolean {
  return g.gitEnabled
}

/** 写操作按钮（暂存/丢弃/提交/新建·删除分支/合并…）是否出现：FS 可写 **且** Git 写开启。 */
export function gitWriteAvailable(g: GitCapsInput): boolean {
  return g.gitEnabled && g.gitWrite && g.writable
}

/** 远程动作按钮组（抓取/拉取/同步/推送）与远程栏入口是否出现。 */
export function gitRemoteAvailable(g: GitCapsInput): boolean {
  return g.gitEnabled && g.gitRemote && g.writable
}

/**
 * 启动时该显示哪个底部视图：记忆里是终端但终端不可用 → 回退到 Git（否则开局就是一块“不可用”的空白底栏）。
 * `remembered` 为 null（从未记过）时按 Git。
 */
export function dockViewOf(remembered: "git" | "terminal" | null, caps: WorkbenchCapabilities): "git" | "terminal" {
  if (remembered === "terminal" && canUseTerminal(caps)) return "terminal"
  return "git"
}
