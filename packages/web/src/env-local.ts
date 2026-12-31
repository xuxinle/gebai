/**
 * 浏览器本地环境变量（localStorage）：对本浏览器所有会话可用，
 * 发送消息时随 prompt 请求临时注入服务端（仅本次任务生效，不持久化到服务端、不落盘，
 * 防敏感配置在服务端泄露——密钥等只存在用户自己的浏览器）。
 *
 * 来源合并（后者覆盖前者）：二开配置预置（`custom/web/gebai.config.js` 的 env / envFromStorage，见 boot-config）
 * → 本浏览器面板设置（localStorage）。用户在面板里的选择始终为准。
 */
import { webConfigEnv } from "./boot-config"

const LOCAL_ENV_KEY = "gebai.ui.env"

export function loadLocalEnv(): Record<string, string> {
  let stored: Record<string, string> = {}
  try {
    const raw = localStorage.getItem(LOCAL_ENV_KEY)
    if (raw) {
      const parsed = JSON.parse(raw) as Record<string, string>
      if (typeof parsed === "object" && parsed !== null && !Array.isArray(parsed)) stored = parsed
    }
  } catch {
    /* 存储不可用：只保留配置文件预置 */
  }
  return { ...webConfigEnv(), ...stored }
}

export function saveLocalEnv(vars: Record<string, string>): void {
  try {
    localStorage.setItem(LOCAL_ENV_KEY, JSON.stringify(vars))
  } catch {
    /* 存储不可用（隐私模式/配额满）时静默忽略，与主题/审批跳过等模块一致 */
  }
}

/**
 * 合并一批环境变量改动（供宿主经嵌入协议下发，如平台访问凭证）。
 *
 * `null`/`undefined`/空串 = 删除该键（值为空对任何子代理都无意义，留着只会占位）；
 * 其余强转为字符串。返回合并后的完整表与被删除的键名（供回执核对）。
 */
export function mergeEnv(base: Record<string, string>, vars: Record<string, unknown>): {
  next: Record<string, string>
  removed: string[]
} {
  const next = { ...base }
  const removed: string[] = []
  for (const [k, v] of Object.entries(vars)) {
    if (v === null || v === undefined || v === "") {
      if (k in next) {
        delete next[k]
        removed.push(k)
      }
      continue
    }
    next[k] = String(v)
  }
  return { next, removed }
}

/** 环境变量目录分组（与 SDK getEnvCatalog 返回结构一致）。 */
export interface EnvCatalogGroup {
  group: string
  label: string
  vars: Array<{ name: string; description: string }>
}

/**
 * 过滤到目录白名单：只保留目录内变量（丢弃自定义/目录外变量）。
 * 前端保存与注入前均经此过滤——环境变量配置只支持目录项，不可自定义变量名。
 */
export function filterEnvToCatalog(env: Record<string, string>, groups: EnvCatalogGroup[]): Record<string, string> {
  const allowed = new Set<string>()
  for (const g of groups) {
    for (const v of g.vars) allowed.add(v.name)
  }
  const out: Record<string, string> = {}
  for (const [k, v] of Object.entries(env)) {
    if (allowed.has(k)) out[k] = v
  }
  return out
}
