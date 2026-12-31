import { readdir, unlink } from "node:fs/promises"
import { join } from "node:path"
import type { SessionStore } from "./store"
import type { EnvVarSource } from "@gebai/sdk"
import { MODEL_CONFIG_ENV } from "../llm/llm"

/** 敏感判定按「完整结尾单词」匹配（`(^|_)WORD$`），同时覆盖后缀与前缀/裸名形态：
 *  如 GEBAI_ADMIN_PASSWORD_HASH（_HASH 结尾，管理员口令哈希）、AWS_ACCESS_KEY_ID（_KEY_ID）、
 *  TOKEN/SECRET/PASSWORD 等裸名与 SECRET_* 前缀式命名均不再漏判。 */
const SENSITIVE_RE =
  /(^|_)(PASSWORD|PASSWD|PASSPHRASE|SECRET|SECRETS|TOKEN|TOKENS|KEY|KEYS|KEY_ID|CREDENTIAL|CREDENTIALS|CRED|AUTH|PAT|HASH|APIKEY|DSN|CONNECTION_STRING|DATABASE_URL)$/i

/** 只凭 `KEY` 结尾就判敏感会**误伤模型凭据**（`GEBAI_LLM_API_KEY` 被剔除后脚本里
 *  `openai`/`anthropic` 等 SDK 读不到 key，自建脚本调用模型全线失败）——模型接入信息
 *  本就要下发给应用代码使用，因此显式豁免。豁免只影响「是否从脚本环境剔除」，
 *  不影响对外展示时的掩码（对外掩码仍由 `isSensitive` 决定）。 */
const RUNTIME_DELIVERED = new Set([
  "GEBAI_LLM_API_KEY",
  "GEBAI_VISION_API_KEY",
  "OPENAI_API_KEY",
])

/** 名字看不出敏感、值内却含密钥的结构化配置（整串脱敏）。 */
const SENSITIVE_WHOLE = new Set(["GEBAI_LLM_MODELS"])

export function isSensitive(name: string): boolean {
  return SENSITIVE_WHOLE.has(name) || SENSITIVE_RE.test(name)
}

/** 是否应从**脚本子进程环境**剔除：敏感，且不属于运行期必须下发的模型凭据。 */
export function isSensitiveForScript(name: string): boolean {
  return isSensitive(name) && !RUNTIME_DELIVERED.has(name.toUpperCase())
}

export function mask(value: string): string {
  if (!value) return ""
  if (value.length <= 6) return "***"
  return `${value.slice(0, 2)}****${value.slice(-2)}`
}

/** 环境变量记录脱敏（写入/返回路径共用）：敏感键值替换为掩码，其余原样。 */
export function maskEnv(env: Record<string, string>): Record<string, string> {
  const out: Record<string, string> = {}
  for (const [k, v] of Object.entries(env)) out[k] = isSensitive(k) ? mask(v) : v
  return out
}

/** 环境变量批量写入校验：必须为对象、值仅允许 string|null、名称仅标识符形式且拒绝 __proto__；返回错误消息或 null。 */
export function validateEnvVars(vars: unknown): string | null {
  if (typeof vars !== "object" || vars === null || Array.isArray(vars)) return "请求体必须是对象"
  for (const [k, v] of Object.entries(vars)) {
    if (k === "__proto__" || !/^[A-Za-z_][A-Za-z0-9_]*$/.test(k) || (v !== null && typeof v !== "string")) {
      return `环境变量名非法: ${k}`
    }
  }
  return null
}

/**
 * 浏览器本地 env 注入过滤（宽容模式，prompt 临时注入通道专用）：
 * 丢弃不支持/非法的变量、保留其余继续执行——前端 localStorage 可能残留旧版目录外键
 * （如 ask 填值分支存过的目录外变量），拒绝整个任务会阻断正常使用；
 * 显式管理通道（session.env.set 等）走严格校验（validateEnvVars）。
 * 过滤规则：非 string 值/null、非法标识符名（含 __proto__）。
 */
export function filterEnvInjection(env: Record<string, string | null>): Record<string, string> {
  const out: Record<string, string> = {}
  for (const [k, v] of Object.entries(env)) {
    if (v === null || typeof v !== "string") continue
    if (k === "__proto__" || !/^[A-Za-z_][A-Za-z0-9_]*$/.test(k)) continue
    out[k] = v
  }
  return out
}

/** 一次性清理历史用户级 env.json（users/{user}/env.json，旧版三层结构遗留）：用户环境变量现仅存
 *  浏览器本地（服务端零留存），启动时移除存量文件；失败静默（不存在/权限异常不阻塞启动）。 */
export async function cleanupLegacyUserEnv(home: string): Promise<void> {
  let users
  try {
    users = await readdir(join(home, "users"), { withFileTypes: true })
  } catch {
    return
  }
  for (const u of users) {
    if (!u.isDirectory()) continue
    try {
      await unlink(join(home, "users", u.name, "env.json"))
    } catch {
      /* 不存在（常态） */
    }
  }
}

export class EnvManager {
  constructor(private store: SessionStore) {}

  /** 任务 env 解析：进程全局 env（.env/系统注入）+ 会话内存态 env（运行中经 env 接口/飞书命令设置，不落盘）。
   *  用户环境变量只存浏览器本地（localStorage），随 prompt 注入为任务级 envOverride（覆盖以上两层）。
   *  会话选中的模型配置（chat.json 持久化的 `modelConfig`）以 `GEBAI_LLM_CONFIG` 形态并入：后续每次
   *  运行（对话/定时任务/飞书桥接/子会话继承）都按它解析 Provider。优先级：**会话选择 < 显式环境变量**
   *  ——会话选择是“这个会话默认用哪份”，显式注入的键（会话 env / 前端本地 / 子会话自定义）是“这一次用另一份”。 */
  async resolve(sessionId: string, user: string): Promise<Record<string, string>> {
    const out: Record<string, string> = {}
    for (const [k, v] of Object.entries(process.env)) if (v !== undefined) out[k] = v
    const chosen = await this.store.load(sessionId, user).catch(() => null)
    if (chosen?.modelConfig) out[MODEL_CONFIG_ENV] = chosen.modelConfig
    Object.assign(out, await this.store.getEnv(sessionId, user))
    return out
  }

  async describe(sessionId: string, user: string): Promise<EnvVarSource[]> {
    // 来源两层：进程环境（global，含 .env）+ 会话内存态（session，本进程生命周期内设置，重启即空）
    const globalEnv = process.env
    const sessionEnv = await this.store.getEnv(sessionId, user)
    const names = new Set([...Object.keys(globalEnv), ...Object.keys(sessionEnv)])
    const out: EnvVarSource[] = []
    for (const name of names) {
      const sensitive = isSensitive(name)
      if (sessionEnv[name] !== undefined) {
        out.push({ name, value: sensitive ? mask(sessionEnv[name]) : sessionEnv[name], source: "session", sensitive })
      } else if (globalEnv[name] !== undefined) {
        out.push({ name, value: sensitive ? mask(globalEnv[name]) : globalEnv[name], source: "global", sensitive })
      }
    }
    return out.sort((a, b) => a.name.localeCompare(b.name))
  }
}

/**
 * 构建期内置环境变量默认值应用（`env-embedded.generated.ts` 烘焙的模型配置）：
 * 仅填充目标环境中**未设置或为空串**的键——优先级：前端/任务级 env > 运行时环境变量 > 内置默认。
 * 返回实际填充的变量名（供调用方按需统计；值一律不落日志）。
 */
export function applyEmbeddedEnvDefaults(
  embedded: Record<string, string>,
  target: Record<string, string | undefined> = process.env,
): string[] {
  const applied: string[] = []
  for (const [k, v] of Object.entries(embedded)) {
    if (!k || v === undefined) continue
    if (target[k] === undefined || target[k] === "") {
      target[k] = v
      applied.push(k)
    }
  }
  return applied
}
