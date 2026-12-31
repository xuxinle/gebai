import { randomBytes, scrypt as scryptCb, timingSafeEqual, createHmac, createHash } from "node:crypto"
import { promisify } from "node:util"
import { mkdir, readFile, writeFile } from "node:fs/promises"
import { dirname, join } from "node:path"
import type { UserInfo, UserPatch } from "@gebai/sdk"
import { hardenPath, mkdirPrivate } from "./core/security/modes"

const scrypt = promisify(scryptCb) as (password: string | Buffer, salt: string | Buffer, keylen: number) => Promise<Buffer>

const TOKEN_TTL = 7 * 24 * 3600 * 1000
/** 登录失败锁定：连续失败次数与锁定时长（防在线爆破）。 */
const AUTH_MAX_FAILS = 5
const AUTH_LOCK_MS = 60 * 1000
/** 登录失败记录条目上限（防匿名 Basic/登录请求以随机用户名无界填充内存）。 */
const AUTH_MAX_FAIL_ENTRIES = 10000

/** Windows 保留设备名（作为目录名会产生异常行为），拒绝注册。 */
const RESERVED_USERNAMES = new Set([
  "con", "prn", "aux", "nul",
  "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
  "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
])

/**
 * 用户名规范化与校验（注册/建户/外部身份兑换统一入口）：
 * - 小写折叠：用户名同时是数据目录名（users/{user}/），Windows 文件系统不区分大小写，
 *   折叠后 `Alice` 与 `alice` 不再形成两个注册表键共享同一物理目录（env/feedback 串写）
 * - 格式白名单：`[a-z0-9][a-z0-9_-]*`，1-32 字符——拒绝 `..`、`.`、路径分隔符与控制字符
 *   （防用户数据目录穿越到 home 根），拒绝 Windows 保留设备名
 */
export function normalizeUsername(raw: string): string {
  const name = String(raw ?? "").trim().toLowerCase()
  if (!name || name.length > 32 || name === "." || name === ".." || !/^[a-z0-9][a-z0-9_-]*$/.test(name)) {
    throw new Error("用户名非法（1-32 字符，小写字母/数字开头，可含 _ 与 -，不含路径分隔符）")
  }
  if (RESERVED_USERNAMES.has(name)) throw new Error("用户名为系统保留名，请更换")
  return name
}

export interface AuthUser extends UserInfo {
  salt: string
  hash: string
}

export class AuthService {
  private registryPath: string
  private tokensPath: string
  private tokenSecret = randomBytes(32).toString("hex")
  private tokens = new Map<string, { userId: string; exp: number }>()
  private tokensLoaded = false
  private loginFails = new Map<string, { count: number; until: number }>()
  /** 本地模式访问口令（salt:hash，只存进程内存）：来自启动参数 GEBAI_ADMIN_PASSWORD_HASH。
   *  不落注册表——本地模式的数据面（users/）保持与「无口令」时完全一致，删掉环境变量即回到免登录。 */
  private localAccessHash?: { salt: string; hash: string }

  constructor(
    private home: string,
    private mode: "local" | "server",
  ) {
    this.registryPath = join(home, "users", "registry.json")
    // 令牌持久化（重启不掉线）：内存 Map 为权威态，签发/撤销/过期清理时落盘
    this.tokensPath = join(home, "auth-tokens.json")
  }

  /** 本地模式默认用户：admin（特权用户，无登录、不受任何权限限制）。 */
  defaultUser(): AuthUser {
    return { id: "admin", username: "admin", role: "admin", disabled: false, createdAt: Date.now(), salt: "", hash: "" }
  }

  private async readRegistry(): Promise<Record<string, AuthUser>> {
    // 本地模式无注册表：唯一的账号是 defaultUser() 的 admin。
    // 若设置了访问口令，把 admin 条目**即时合成**出来（口令来自进程内存，不落盘）——
    // 这样 login/verifyCredentials/authorize/userByName 的全部校验逻辑对两种模式同源，
    // 不必在每条路径上再分叉一遍「本地要怎么查用户」。
    if (this.mode === "local") {
      const h = this.localAccessHash
      if (!h) return {}
      const admin = this.defaultUser()
      admin.salt = h.salt
      admin.hash = h.hash
      return { admin }
    }
    try {
      return JSON.parse(await readFile(this.registryPath, "utf8")) as Record<string, AuthUser>
    } catch {
      return {}
    }
  }

  private async writeRegistry(reg: Record<string, AuthUser>): Promise<void> {
    // 口令哈希（salt+hash 可离线爆破）：目录 0700、文件 0600，且进程 umask 已经（服务模式）收为 0077
    mkdirPrivate(join(this.home, "users"))
    await writeFile(this.registryPath, JSON.stringify(reg, null, 2))
    hardenPath(this.registryPath, "file")
  }

  private async hashPassword(password: string, salt: string): Promise<string> {
    return (await scrypt(password, salt, 64)).toString("hex")
  }

  private async verifyPassword(password: string, salt: string, expected: string): Promise<boolean> {
    const actual = Buffer.from(await this.hashPassword(password, salt), "hex")
    const exp = Buffer.from(expected, "hex")
    if (actual.length !== exp.length) return false
    return timingSafeEqual(actual, exp)
  }

  /** 令牌表惰性加载（进程重启后恢复已签发令牌，用户不掉线）。 */
  private async ensureTokensLoaded(): Promise<void> {
    if (this.tokensLoaded) return
    this.tokensLoaded = true
    try {
      const raw = JSON.parse(await readFile(this.tokensPath, "utf8")) as Record<string, { userId?: string; exp?: number }>
      for (const [tok, v] of Object.entries(raw)) {
        if (v && typeof v.userId === "string" && typeof v.exp === "number") this.tokens.set(tok, { userId: v.userId, exp: v.exp })
      }
    } catch {
      /* 首次运行/文件损坏：空表 */
    }
  }

  private async saveTokens(): Promise<void> {
    const now = Date.now()
    // 顺带清理已过期令牌（持久化文件不无限增长）
    for (const [tok, v] of this.tokens) {
      if (v.exp < now) this.tokens.delete(tok)
    }
    try {
      await mkdir(dirname(this.tokensPath), { recursive: true })
      await writeFile(this.tokensPath, JSON.stringify(Object.fromEntries(this.tokens), null, 2))
      // 令牌是明文 bearer（持有即身份，7 天有效）：文件必须 0600，不能留默认 0644 给同机其它主体
      hardenPath(this.tokensPath, "file")
    } catch {
      /* 写失败静默：令牌仍存内存，仅重启丢失 */
    }
  }

  private async sign(userId: string): Promise<string> {
    const payload = `${userId}.${Date.now() + TOKEN_TTL}`
    const sig = createHmac("sha256", this.tokenSecret).update(payload).digest("hex")
    const token = `${Buffer.from(payload).toString("base64url")}.${sig}`
    this.tokens.set(token, { userId, exp: Date.now() + TOKEN_TTL })
    await this.saveTokens()
    return token
  }

  /**
   * 凭据直验（HTTP Basic 认证用）：与 login 相同的密码校验与登录限流，但不签发令牌（单次请求场景，避免令牌堆积）。
   * 失败/禁用/锁定期一律返回 null（统一 401，不泄露原因）。
   */
  async verifyCredentials(username: string, password: string): Promise<AuthUser | null> {
    await this.ensureTokensLoaded()
    const fail = this.loginFails.get(username)
    if (fail && fail.until > Date.now()) return null // 锁定期内直接拒绝（不泄露原因）
    const reg = await this.readRegistry()
    const user = reg[username]
    if (!user) {
      // 恒时：用户名不存在也执行一次等成本 scrypt（防用户名枚举时序侧信道——存在用户才会走慢路径）
      await this.hashPassword(password, randomBytes(16).toString("hex"))
      this.recordLoginFail(username)
      return null
    }
    if (user.disabled || !(await this.verifyPassword(password, user.salt, user.hash))) {
      this.recordLoginFail(username)
      return null
    }
    this.loginFails.delete(username)
    return user
  }

  /** 登录失败计数（含锁定期过期条目清理与容量上限，防随机用户名无界填充）。 */
  private recordLoginFail(username: string): void {
    const f = this.loginFails.get(username)
    // 仅清理「已进入锁定期且已过期」的条目（until=0 表示未锁定，不能删——否则计数永远到不了锁定阈值）
    if (f && f.until > 0 && f.until <= Date.now()) this.loginFails.delete(username)
    const cur = this.loginFails.get(username) || { count: 0, until: 0 }
    cur.count++
    if (cur.count >= AUTH_MAX_FAILS) {
      cur.until = Date.now() + AUTH_LOCK_MS
      cur.count = 0
    }
    // 容量上限：超限时先清已过期条目；仍满则按插入序淘汰最旧条目（Map 迭代序=插入序），
    // 保证任何用户名（含真实目标账号）的失败都能计数——被攻击账号不可能因 Map 满而失去锁定保护
    if (this.loginFails.size >= AUTH_MAX_FAIL_ENTRIES) {
      for (const [k, v] of this.loginFails) {
        if (v.until > 0 && v.until <= Date.now()) this.loginFails.delete(k)
      }
      if (this.loginFails.size >= AUTH_MAX_FAIL_ENTRIES) {
        const oldest = this.loginFails.keys().next().value
        if (oldest !== undefined) this.loginFails.delete(oldest)
      }
    }
    this.loginFails.set(username, cur)
  }

  async login(username: string, password: string): Promise<string | null> {
    const user = await this.verifyCredentials(username, password)
    return user ? this.sign(user.id) : null
  }

  /**
   * 开放注册（服务模式）：注册用户**恒为普通角色**（admin 唯一入口是启动参数 GEBAI_ADMIN_PASSWORD_HASH，
   * 不可经注册创建/提权）。
   * - open 模式（默认）：注册即登录（返回令牌，enabled）
   * - approval 模式：注册用户置 disabled+pending（待 admin 审批，不可登录，不签发令牌）
   * 用户名经 normalizeUsername 规范化（小写折叠 + 白名单，见该函数注释）。
   */
  async register(username: string, password: string, mode: "open" | "approval" = "open"): Promise<{ user: AuthUser; token: string | null; pending: boolean }> {
    const name = normalizeUsername(username)
    if (!password) throw new Error("密码不能为空")
    const pending = mode === "approval"
    const user = await this.createUserEntry(name, password, "user", { disabled: pending, pending })
    return { user, token: pending ? null : await this.sign(user.id), pending }
  }

  /**
   * 外部身份兑换：验证通过的外部用户名 → GEBAI 用户令牌。
   * autocreate=true 时不存在的外部用户自动创建（普通角色、随机密码不可密码登录）；false 时仅允许已存在用户。
   * 失败/禁用/白名单外一律返回 null（统一 401，不泄露原因）；连续失败触发与登录一致的锁定（防回调模式被无限触发）。
   */
  async exchangeExternal(username: string, provider: { verify(c: { username: string; credential: string }): Promise<string | null> }, credential: string, autocreate: boolean): Promise<string | null> {
    await this.ensureTokensLoaded()
    const fail = this.loginFails.get(username)
    if (fail && fail.until > Date.now()) return null // 锁定期内直接拒绝（不泄露原因）
    let name = ""
    try {
      name = normalizeUsername((await provider.verify({ username, credential })) ?? "")
    } catch {
      name = ""
    }
    if (!name) {
      this.recordLoginFail(username)
      return null
    }
    this.loginFails.delete(username)
    const reg = await this.readRegistry()
    let user = reg[name]
    // 外部命名空间与本地特权账号无隔离：外部系统同名 admin 的用户兑换会直接继承本地 admin 角色
    // （注册表条目原样复用）。外部身份通道禁止命中本地 admin——admin 唯一入口是启动参数口令。
    if (user?.role === "admin") return null
    if (!user && autocreate) {
      try {
        user = await this.createUserEntry(name, randomBytes(32).toString("hex"), "user")
      } catch {
        user = (await this.readRegistry())[name] // 并发创建竞态：已存在则复用
      }
    }
    if (!user || user.disabled) return null
    return this.sign(user.id)
  }

  async logout(token: string): Promise<void> {
    await this.ensureTokensLoaded()
    this.tokens.delete(token)
    await this.saveTokens()
  }

  async authorize(token: string): Promise<AuthUser | null> {
    await this.ensureTokensLoaded()
    const t = this.tokens.get(token)
    if (!t) return null
    if (t.exp < Date.now()) {
      this.tokens.delete(token)
      void this.saveTokens()
      return null
    }
    const reg = await this.readRegistry()
    for (const u of Object.values(reg)) {
      if (u.id === t.userId && !u.disabled) return u
    }
    return null
  }

  /**
   * 访问口令哈希引导（GEBAI_ADMIN_PASSWORD_HASH，格式 `salt:hash` 均 hex）。两种形态下的语义：
   * - **服务模式**：admin 用户不存在则创建（role=admin），存在则覆盖哈希并启用（disabled=false）——
   *   启动参数是权威配置，每次启动重置；未设置则把已存在的 admin 标记为禁用。
   * - **本地模式**：只把口令存入进程内存（`localAccessHash`），**不碰注册表也不建用户**——
   *   本地模式的数据面不因“多了一道门”而变；未设置即回到原本的免登录形态。
   * 非法格式（salt 非 16 字节 hex / hash 非 64 字节 hex）抛错，启动即失败（两种形态同口径）。
   */
  async applyAdminHash(hash: string | undefined): Promise<void> {
    if (hash && !/^[0-9a-f]{32}:[0-9a-f]{128}$/.test(hash)) {
      throw new Error("GEBAI_ADMIN_PASSWORD_HASH 格式非法：应为 `salt:hash`（均为 hex，salt 16 字节、hash 64 字节，与注册表 scrypt 哈希一致）；可用 `bun run --cwd packages/server hash-password` 生成")
    }
    if (this.mode === "local") {
      this.localAccessHash = hash ? { salt: hash.split(":")[0], hash: hash.split(":")[1] } : undefined
      return
    }
    const reg = await this.readRegistry()
    const admin = reg["admin"]
    if (!hash) {
      if (admin && !admin.disabled) {
        admin.disabled = true
        await this.writeRegistry(reg)
      }
      return
    }
    const [salt, h] = hash.split(":")
    if (admin) {
      admin.salt = salt
      admin.hash = h
      admin.role = "admin"
      admin.disabled = false
    } else {
      reg["admin"] = {
        id: createHash("sha256").update(`admin${salt}`).digest("hex").slice(0, 16),
        username: "admin",
        role: "admin",
        disabled: false,
        createdAt: Date.now(),
        salt,
        hash: h,
      }
    }
    await this.writeRegistry(reg)
  }

  async listUsers(): Promise<AuthUser[]> {
    const reg = await this.readRegistry()
    return Object.values(reg).sort((a, b) => a.createdAt - b.createdAt)
  }

  /**
   * 按用户名取**已启用**用户（用户名型凭证来源的映射入口，见 credential-sources.ts）。
   * 用户名经 normalizeUsername 规范化（与注册/登录同一口径）；未命中、已禁用、待审批一律 null——
   * 凭证来源只能「引用」已存在的账号，不得凭空构造身份或绕过 disabled/pending。
   */
  /** 本地模式是否已设访问口令（= 本实例需要登录）。 */
  accessRequired(): boolean {
    return this.mode === "server" || !!this.localAccessHash
  }

  async userByName(username: string): Promise<AuthUser | null> {
    let name: string
    try {
      name = normalizeUsername(username)
    } catch {
      return null
    }
    const user = (await this.readRegistry())[name]
    if (!user || user.disabled || user.pending) return null
    return user
  }

  async createUser(username: string, password: string, role: "user" | "admin" = "user", init?: { disabled?: boolean; pending?: boolean }): Promise<AuthUser> {
    return this.createUserEntry(normalizeUsername(username), password, role, init)
  }

  /** 建户实现（注册/管理员创建/外部身份共用）：统一经 normalizeUsername 校验后写注册表。 */
  private async createUserEntry(name: string, password: string, role: "user" | "admin", init?: { disabled?: boolean; pending?: boolean }): Promise<AuthUser> {
    const reg = await this.readRegistry()
    if (reg[name]) throw new Error(`user exists: ${name}`)
    const salt = randomBytes(16).toString("hex")
    const user: AuthUser = {
      id: createHash("sha256").update(name + salt).digest("hex").slice(0, 16),
      username: name,
      role,
      disabled: init?.disabled ?? false,
      pending: init?.pending,
      createdAt: Date.now(),
      salt,
      hash: await this.hashPassword(password, salt),
    }
    reg[name] = user
    await this.writeRegistry(reg)
    return user
  }

  async updateUser(id: string, patch: UserPatch): Promise<AuthUser> {
    const reg = await this.readRegistry()
    const user = Object.values(reg).find((u) => u.id === id)
    if (!user) throw new Error(`user not found: ${id}`)
    if (patch.password) {
      user.salt = randomBytes(16).toString("hex")
      user.hash = await this.hashPassword(patch.password, user.salt)
    }
    if (patch.role) user.role = patch.role
    if (patch.disabled !== undefined) user.disabled = patch.disabled
    if (patch.pending !== undefined) user.pending = patch.pending
    reg[user.username] = user
    await this.writeRegistry(reg)
    return user
  }

  async deleteUser(id: string): Promise<void> {
    const reg = await this.readRegistry()
    for (const [name, u] of Object.entries(reg)) {
      if (u.id === id) {
        delete reg[name]
        await this.writeRegistry(reg)
        return
      }
    }
    throw new Error(`user not found: ${id}`)
  }

  strip(user: AuthUser): UserInfo {
    return { id: user.id, username: user.username, role: user.role, disabled: user.disabled, pending: user.pending, createdAt: user.createdAt }
  }
}
