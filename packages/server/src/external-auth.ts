import { createHmac, timingSafeEqual } from "node:crypto"
import type { ServerConfig } from "./core/base/config"

/**
 * 外部身份扩展点：网站（同源部署）把本地登录态作为用户身份兑换歌白令牌，免二次登录。
 * 验证器可插拔：配置 `GEBAI_EXTERNAL_AUTH_SECRET`（HMAC 验签）或 `GEBAI_EXTERNAL_AUTH_URL`（HTTP 回调），
 * 两者互斥（同设启动报错）。验证通过返回外部用户名，失败返回 null（统一 401，不泄露原因）。
 */

export interface ExternalCredential {
  /** 外部用户名（业务系统账号）。 */
  username: string
  /** 外部凭证（HMAC: "{exp}.{sig}"；回调: 业务系统自己的登录 token）。 */
  credential: string
}

export interface ExternalAuthProvider {
  readonly kind: "hmac" | "callback"
  /** 验证凭证并返回外部用户名（回调可覆盖）；失败/异常一律 null。 */
  verify(c: ExternalCredential): Promise<string | null>
}

/** 外部凭证有效窗口：签发时间距今超过该时长拒绝（防重放）。 */
const CREDENTIAL_TTL_MS = 10 * 60 * 1000
const CALLBACK_TIMEOUT_MS = 5000

/** 已消费凭证缓存（一次性消费防重放）：键为凭证摘要，容量上限淘汰最旧；条目随窗口过期惰性清理。 */
const consumedCredentials = new Map<string, number>()
const CONSUMED_CACHE_MAX = 10_000

/** HMAC 共享密钥验证器：credential = "{exp}.{sig}"，sig = HMAC-SHA256(secret, "{username}.{exp}")。
 *  凭证一次性消费（签名本身无 nonce，窃取的凭证在有效窗口内原本可反复兑换）。 */
export class HmacExternalAuth implements ExternalAuthProvider {
  readonly kind = "hmac" as const
  constructor(private secret: string) {}

  async verify(c: ExternalCredential): Promise<string | null> {
    const [expStr, sig] = c.credential.split(".")
    const exp = Number(expStr)
    if (!Number.isFinite(exp) || !sig) return null
    if (exp < Date.now() - CREDENTIAL_TTL_MS || exp > Date.now() + CREDENTIAL_TTL_MS) return null
    const expected = createHmac("sha256", this.secret).update(`${c.username}.${exp}`).digest("hex")
    const a = Buffer.from(sig)
    const b = Buffer.from(expected)
    if (a.length !== b.length || !timingSafeEqual(a, b)) return null
    // 一次性消费：同一凭证窗口内重复兑换拒绝（摘要为键，缓存不落地明文凭证）
    const digest = createHmac("sha256", this.secret).update(`${c.username}:${c.credential}`).digest("hex")
    if (consumedCredentials.has(digest)) return null
    if (consumedCredentials.size >= CONSUMED_CACHE_MAX) {
      const oldest = consumedCredentials.keys().next().value
      if (oldest !== undefined) consumedCredentials.delete(oldest)
    }
    consumedCredentials.set(digest, Date.now() + CREDENTIAL_TTL_MS)
    return c.username
  }
}

/** 可注入的 fetch 实现（标准签名，测试替身友好）。 */
export type FetchLike = (url: string, init?: RequestInit) => Promise<Response>

/** 缺省放行的回环主机名（本地调试）。 */
const LOOPBACK_HOSTS = new Set(["localhost", "127.0.0.1", "::1"])

/**
 * 明文 http 回调是否被显式放行。
 *
 * 缺省只放行回环地址；内网回调必须由部署方显式承担信任：
 * - `private`：放行 RFC1918 私有网段（10/8、172.16/12、192.168/16）与 IPv6 ULA（fc00::/7）；
 * - 逗号分隔的主机名/IP（可带端口）精确放行；
 * - 两者可组合，如 `private,10.1.2.3:8080`。
 *
 * 为何不能默认放开：明文 http 回调可被中间人伪造 `{ok:true}` 响应，完全接管任意用户。
 */
export function isInsecureCallbackAllowed(url: URL, allowHttp: string | undefined): boolean {
  if (LOOPBACK_HOSTS.has(url.hostname)) return true
  const spec = (allowHttp ?? "").trim()
  if (!spec) return false
  const host = url.hostname.toLowerCase()
  const hostWithPort = url.port ? `${host}:${url.port}` : host
  for (const raw of spec.split(",")) {
    const item = raw.trim().toLowerCase()
    if (!item) continue
    if (item === "private") {
      if (isPrivateHost(host)) return true
    } else if (item === host || item === hostWithPort) {
      return true
    }
  }
  return false
}

/** RFC1918 私有网段 + IPv6 唯一本地地址（ULA, fc00::/7）。 */
function isPrivateHost(host: string): boolean {
  const h = host.replace(/^\[|\]$/g, "")
  if (h === "::1") return true
  if (h.includes(":")) return /^f[cd][0-9a-f]{2}:/i.test(h)
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(h)
  if (!m) return false
  const a = Number(m[1])
  const b = Number(m[2])
  if (a === 10) return true
  if (a === 172 && b >= 16 && b <= 31) return true
  return a === 192 && b === 168
}

/** HTTP 回调验证器：把凭证转交业务系统自行校验（可复用其现有鉴权逻辑）。
 *
 * 两种协议：
 * - `json`（缺省）：POST `{username, credential}`，响应 2xx + `{"ok":true,"username":"可选"}`。
 *   适合专为歌白写的验证口。
 * - `userinfo`（配了 `GEBAI_EXTERNAL_AUTH_NAME_PATH` 即启用）：带 `Authorization: Bearer <credential>`
 *   发 GET，从业务系统自己的 user-info 响应里按声明的路径取身份——**已有**身份接口直接当验证口用。
 *
 * 核心不假定任何业务字段名（`userNo`/`accountKey`/`sub`/嵌在 `data` 下……差异极大，写死一定会漏），
 * 只要求部署方声明「从哪里取用户名」一件事；取不到即拒绝，这同时也就是成功判定——
 * 业务系统不会对无效凭证给出真实用户名，故无需另配成功条件。
 */
export type CallbackProtocol = "json" | "userinfo"

export interface UserinfoDialect {
  /** 从哪里取用户名（点分路径，按序取首个非空）。必填：不配则无从取身份。
   *  支持嵌套与数组下标：`data.userNo`、`result.identity.staffId`、`items.0.no`。 */
  namePath: string[]
  /** 凭证放到哪个头，缺省 `Authorization: Bearer <credential>`。 */
  authHeader?: string
  /** 请求方法，缺省 GET。 */
  httpMethod?: "GET" | "POST"
}

/** 按点分路径从对象里取值（对象/数组均可，遇缺不报错）。 */
export function readByPath(root: unknown, path: string): unknown {
  let cur: unknown = root
  for (const seg of path.split(".")) {
    if (cur == null) return undefined
    if (Array.isArray(cur)) {
      const i = Number(seg)
      if (!Number.isInteger(i)) return undefined
      cur = cur[i]
      continue
    }
    if (typeof cur !== "object") return undefined
    cur = (cur as Record<string, unknown>)[seg]
  }
  return cur
}

export class CallbackExternalAuth implements ExternalAuthProvider {
  readonly kind = "callback" as const
  constructor(
    private url: string,
    private fetchImpl: FetchLike = fetch,
    allowHttp?: string,
    private protocol: CallbackProtocol = "json",
    // 缺省空表：namePath 只在 userinfo 协议下被读取（json 路径不碰它），
    // 而两个参数总是成对传入（见 createExternalAuthProvider）
    private dialect: UserinfoDialect = { namePath: [] },
  ) {
    // 强制 HTTPS：明文 http 回调可被中间人伪造 {ok:true} 响应完全接管用户。
    // 内网部署需由部署方以 GEBAI_EXTERNAL_AUTH_ALLOW_HTTP 显式承担该风险（见 isInsecureCallbackAllowed）。
    const u = new URL(url)
    if (u.protocol !== "https:" && !isInsecureCallbackAllowed(u, allowHttp)) {
      const hint =
        u.protocol === "http:"
          ? `（内网 http 回调需显式配置 GEBAI_EXTERNAL_AUTH_ALLOW_HTTP=private 或列出该主机）`
          : ""
      throw new Error(`GEBAI_EXTERNAL_AUTH_URL 必须为 https: ${u.protocol}//${u.hostname}${hint}`)
    }
  }

  async verify(c: ExternalCredential): Promise<string | null> {
    return this.protocol === "userinfo" ? this.verifyUserinfo(c) : this.verifyJson(c)
  }

  /** `json` 协议：POST {username, credential}，要求响应 {ok:true}。 */
  private async verifyJson(c: ExternalCredential): Promise<string | null> {
    try {
      const res = await this.fetchImpl(this.url, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ username: c.username, credential: c.credential }),
        signal: AbortSignal.timeout(CALLBACK_TIMEOUT_MS),
      })
      if (!res.ok) return null
      const body = (await res.json()) as { ok?: boolean; username?: string }
      if (!body || body.ok !== true) return null
      // 回调返回的用户名必须与请求一致：允许业务系统规范化（如去空白），
      // 但拒绝返回与请求不同的用户名——防止宽松回调被利用接管任意用户（如请求 alice 返回 admin）
      const name = body.username != null ? body.username.trim() : c.username.trim()
      if (!name) return null
      if (body.username != null && name !== c.username.trim()) return null
      return name
    } catch {
      return null
    }
  }

  /**
   * `userinfo` 协议：用凭据向业务系统的身份接口换取身份。
   *
   * 身份**完全取自业务系统响应**，返回值不看请求里的 username——调用方声称自己是谁不作数，
   * 业务系统凭令牌认出谁就是谁。
   *
   * 成功判定就是「取得到身份」：业务系统不会对无效凭据给出真实用户名（实测无效 token
   * 返回 data:null），故无需另配成功条件。取不到即拒绝。
   */
  private async verifyUserinfo(c: ExternalCredential): Promise<string | null> {
    const d = this.dialect
    try {
      const res = await this.fetchImpl(this.url, {
        method: d.httpMethod ?? "GET",
        // authHeader 里写 `<credential>` 则由该占位符替换，否则整体作为头发送
        // （默认 `Bearer <credential>`；换头名写 `X-Token: <credential>` 即可）
        headers: {
          Authorization: (d.authHeader ?? "Bearer <credential>").replace("<credential>", c.credential),
          Accept: "application/json",
        },
        signal: AbortSignal.timeout(CALLBACK_TIMEOUT_MS),
      })
      if (!res.ok) return null
      const body: unknown = await res.json()
      for (const path of d.namePath) {
        const v = readByPath(body, path)
        if (v == null) continue
        const name = String(v).trim()
        if (name) return name
      }
      return null
    } catch {
      return null
    }
  }
}

/** 按配置创建验证器；未配置返回 null。两者同设视为配置错误抛异常。 */
export function createExternalAuthProvider(config: ServerConfig): ExternalAuthProvider | null {
  const hasSecret = !!config.externalAuthSecret
  const hasUrl = !!config.externalAuthUrl
  if (hasSecret && hasUrl) {
    throw new Error("GEBAI_EXTERNAL_AUTH_SECRET 与 GEBAI_EXTERNAL_AUTH_URL 互斥，只能配置其一")
  }
  if (hasSecret) return new HmacExternalAuth(config.externalAuthSecret!)
  if (hasUrl) {
    // 协议不单设开关：声明了「从哪里取身份」就是 userinfo，否则维持原有的 json 回调
    const namePath = config.externalAuthNamePath
    return new CallbackExternalAuth(
      config.externalAuthUrl!,
      fetch,
      config.externalAuthAllowHttp,
      namePath ? "userinfo" : "json",
      { namePath: namePath ?? [], authHeader: config.externalAuthAuthHeader },
    )
  }
  return null
}
