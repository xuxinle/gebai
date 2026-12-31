/**
 * 文件工作台的**能力位**（服务端权威判定）：这项工作台上「终端 / 语言服务器 / 任意路径根」到底能不能用。
 *
 * 为什么要有它（而不是让前端按 `auth === "server"` 猜）：
 * 终端与语言服务器在**沙箱非豁免用户**下都是硬拒绝——二者都等同「拉起任意子进程」，
 * 与「只能在授权根内读写」完全不是一个量级的风险面。而判定「是否沙箱豁免」只在服务端有
 * （`sandbox.enforcedFor`：看运行形态 + 用户是否豁免 + GEBAI_SANDBOX 开关）。前端若按形态推，
 * 会把「本地模式 + 访问口令」误判成服务模式（那种部署仍需登录，但跑在操作者本人机器上，
 * 终端照常可用）。
 *
 * 前端拿到能力位后的口径是**不渲染入口**，不是置灰：置灰表达「现在不行」（缺上游、工作区脏），
 * 不渲染表达「这里根本没有」（沙箱不开放、开关关闭）——两者混用会让用户分不清
 * 「我该做什么」与「这功能在这个部署上不存在」。
 */

/** 单项能力的可用性；不可用时**必须带原因**（前端不展示，原因只用于诊断与开关键帮助文案）。 */
export interface CapabilityState {
  enabled: boolean
  reason?: string
}

/** 工作台能力位（`GET /api/v1/roots` 的 `capabilities`）。 */
export interface WorkbenchCapabilities {
  /** 任意路径根（`abs:`）/ 工作区外文件是否可用：服务模式只认已授权根，故恒 false。 */
  localFs: boolean
  terminal: CapabilityState
  lsp: CapabilityState
}

/** 判定输入（只取需要的那几项，便于单测直接构造）。 */
export interface CapabilityInput {
  /** 该用户是否受沙箱约束（`sandbox.enforcedFor(user.id)`） */
  sandboxed: boolean
  /** GEBAI_TERMINAL 开关 */
  terminalEnabled: boolean
  /** 终端服务是否注入（未注入视为不可用） */
  terminalAvailable: boolean
  /** GEBAI_FS_WRITE（只读环境下不允许执行命令，与终端路由的 READ_ONLY 拒绝同口径） */
  fsWritable: boolean
  /** GEBAI_LSP 开关 */
  lspEnabled: boolean
  /** LSP 服务是否注入 */
  lspAvailable: boolean
}

/** 能力位计算（纯函数）：与各路由的闸门**同口径同顺序**，避免「前端说有、后端 403」。 */
export function computeCapabilities(i: CapabilityInput): WorkbenchCapabilities {
  return {
    localFs: !i.sandboxed,
    terminal: (() => {
      // 顺序与 routes/terminal.ts 的 gate 一致：沙箱 → 开关/服务 → 只读
      if (i.sandboxed) return { enabled: false, reason: "沙箱模式下不开放终端（终端等同任意命令执行）" }
      if (!i.terminalEnabled || !i.terminalAvailable) return { enabled: false, reason: "终端未启用（GEBAI_TERMINAL=false）" }
      if (!i.fsWritable) return { enabled: false, reason: "只读模式（GEBAI_FS_WRITE=false）下不允许执行命令" }
      return { enabled: true }
    })(),
    lsp: (() => {
      if (i.sandboxed) return { enabled: false, reason: "沙箱模式下不开放语言服务器（等同拉起常驻子进程）" }
      if (!i.lspEnabled || !i.lspAvailable) return { enabled: false, reason: "语言服务器未启用（GEBAI_LSP=false）" }
      return { enabled: true }
    })(),
  }
}
