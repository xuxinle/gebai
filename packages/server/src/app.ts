/** Hono 应用工厂：全局中间件（CORS/鉴权）+ 各域路由装配（routes/ 目录，处理器按域拆分）+ AppDeps。
 *  域路由文件契约见 routes/context.ts（register{Domain}Routes）；装配顺序有意义——sessions 先于
 *  session-files（共享 /sessions/:id 白名单中间件），static 最后（`/` 与 assets 通配兜底）。 */
import { Hono } from "hono"
import type { Context } from "hono"
import type { AuthService, AuthUser } from "./auth"
import type { ExternalAuthProvider } from "./external-auth"
import type { SessionStore } from "./core/session/store"
import type { UsageStore } from "./core/usage/store"
import type { EnvManager } from "./core/session/env"
import type { Sandbox } from "./core/security/sandbox"
import type { ToolRegistry } from "./core/base/registry"
import type { AgentEngine } from "./core/engine/engine"
import type { EventBus } from "./core/base/event-bus"
import type { SubAgentManager } from "./core/agents/subagents"
import type { WebhookManager } from "./webhooks"
import type { ServerConfig } from "./core/base/config"
import { loginRequiredOf } from "./core/base/config"
import { BOOT_ID } from "./core/base/boot-id"
import { assertRouteTable, describeRouter } from "./core/base/route-guard"
import type { RouteCtx } from "./routes/context"
import { registerAuthRoutes } from "./routes/auth"
import { registerPersonaRoutes } from "./routes/persona"
import { registerUserRoutes } from "./routes/users"
import { registerSessionRoutes } from "./routes/sessions"
import { registerUsageRoutes } from "./routes/usage"
import { registerSessionFileRoutes } from "./routes/session-files"
import { registerGroupRoutes } from "./routes/groups"
import { registerToolRoutes } from "./routes/tools"
import { registerTaskRoutes } from "./routes/tasks"
import { registerTodoRoutes } from "./routes/todos"
import { registerPrefsRoutes } from "./routes/prefs"
import { registerFeedbackRoutes, registerWebhookRoutes } from "./routes/misc"
import { registerDocsRoutes } from "./routes/docs"
import { registerStaticRoutes } from "./routes/static"
import { originAllowed } from "./core/base/origin"
import { credentialContext, defaultCredentialSources, resolveCredential, type CredentialSource } from "./credential-sources"
import { registerRootRoutes } from "./routes/roots"
import { registerFsRoutes } from "./routes/fs"
import { registerGitRoutes } from "./routes/git"
import { registerTerminalRoutes } from "./routes/terminal"
import { registerLspRoutes } from "./routes/lsp"
import { registerTtsRoutes } from "./routes/tts"
import { registerTriageRoutes } from "./routes/triage"
import { registerAppRoutes } from "./routes/apps"

export interface AppDeps {
  config: ServerConfig
  store: SessionStore
  env: EnvManager
  sandbox: Sandbox
  registry: ToolRegistry
  engine: AgentEngine
  auth: AuthService
  events: EventBus
  subAgents: SubAgentManager
  webhooks: WebhookManager
  /** 会话输入队列（服务端权威：任务运行期间的输入在此排队，收尾后自动按序执行）。 */
  inputQueue: import("./core/session/input-queue").SessionInputQueue
  /** 多人会话（群）存储：群会话不属于任何用户，单独目录体系与成员表（见 core/session/groups.ts）。 */
  groups?: import("./core/session/groups").GroupStore
  /** 用量记账器（DESIGN「用量计量与会话统计」）：统计接口的数据源；未注入时统计端点返回 503。 */
  usage?: UsageStore
  /** 统一任务调度器（GEBAI_TASKS_ENABLED=false 时不启动，为 null——REST 返回能力未启用）。 */
  tasks?: import("./core/schedule/tasks").TaskManager | null
  /** 用户级待办管理器（GEBAI_IDLE_TODO_ENABLED=false 时不启动，为 null——REST 返回 503）。 */
  todos?: import("./core/schedule/todos").UserTodoManager | null
  /** 用户级偏好（users/{user}/prefs.json：默认闲时时段等，**后端为真值**）。 */
  prefs?: import("./core/schedule/prefs").UserPrefsManager
  /** 外部身份验证器（GEBAI_EXTERNAL_AUTH_* 配置；未配置为 null）。 */
  externalAuth: ExternalAuthProvider | null
  /**
   * 凭证来源链（服务模式鉴权入口；DESIGN「凭证来源扩展点」）。
   * 缺省为 bearer → basic → cookie `gebai.auth.token`（见 defaultCredentialSources）；
   * 部署方可经 GEBAI_CREDENTIAL_SOURCES 或 custom/auth/ 定制。
   */
  credentialSources?: readonly CredentialSource[]
  /** WS 状态服务（MVC 模型层：事件日志/连接状态/快照）；由 startServer 注入。 */
  state?: import("./ws-state").WsStateService
  /** 拟人模式飞书凭据（未启用时为 null；控制授权流程与状态查询）。 */
  personaCredentials?: import("@gebai/persona").PersonaCredentials | null
  /** 拟人模式运行态快照源（未启用时为 undefined——端点 404，与 credentials 同一开关语义）。 */
  personaState?: (() => Promise<import("./core/session/persona-status").PersonaStateSnapshot>) | undefined
  /** 拟人事件源手动启停（诊断用；未启用时 undefined）。 */
  personaSourceControl?: { start(name: string): Promise<boolean>; stop(name: string): Promise<boolean> } | undefined
  /** 人格定时任务的启停与手动运行（未启用拟人时 undefined → 端点 404）。 */
  personaScheduleControl?: import("./routes/persona").ScheduleControlApi | undefined
  /**
   * 拟人装配失败的原因（undefined = 未失败）。
   *
   * 为什么要暴露：装配失败已被隔离成「服务照常启动」，代价是日志以外**看不到任何异常**——
   * 用户只知道「人格不回消息」。把真实原因接到状态接口，才不用去翻启动日志猜。
   */
  personaSetupError?: string | undefined
  /** 把授权卡推到相期（令牌请求主通路）；未启用拟人/相期不可用时 undefined。 */
  personaPushAuthCard?: (() => Promise<{ ok: boolean; delivered: boolean; url?: string; error?: string }>) | undefined
  /**
   * 渠道启停状态（**不依赖拟人是否启用**）。
   *
   * 为何分开注入：`personaState` 未配人格时为空，而渠道是独立一层——
   * “渠道因为撞车没起来”与“人格没配”是两回事，不能一起消失。
   */
  channelState?: (() => Array<{ name: string; description: string; started: boolean; error?: string; listening?: boolean; dir?: "in" | "out"; canListen?: boolean }>) | undefined
  /** 启停单个渠道实例的**监听**（只影响收消息；不落盘）。 */
  channelListenControl?: ((name: string, want: boolean) => Promise<{ ok: boolean; reason?: string }>) | undefined
  /** 文件工作台：写操作审计（组合根注入；缺省不审计）。 */
  fsAudit?: import("./core/fs/audit").FsAudit
  /** 文件工作台：Git 服务（组合根注入；缺省时 git 端点返回 503「Git 能力未启用」）。 */
  git?: import("./core/git/service").GitService
  /** 文件工作台：终端服务（组合根注入；缺省时终端端点 404「终端能力未启用」）。 */
  terminal?: import("./core/exec/term-session").TerminalService
  /** 文件工作台：终端 PTY 服务（Windows ConPTY；缺省或不可用时终端降级为管道式会话）。 */
  terminalPty?: import("./core/exec/pty-session").PtySessionService
  /** 文件工作台：语言服务器（LSP）服务（组合根注入；缺省或本机无可用服务器时前端静默降级）。 */
  lsp?: import("./core/lsp/service").LspService
  /** 可用模型配置清单（`GEBAI_LLM_MODELS` 已解析的条目，不含密钥——对外只暴露摘要）：
   *  前端模型选择器与会话切换的权威清单；未注入时为空（未配置清单 → 只用启动配置，选择器不出现）。 */
  modelConfigs?: () => import("./core/llm/llm").ModelConfigEntry[]
  /** 托管应用文件来源（DESIGN「托管应用」；GEBAI_APPS=false 时不注入 → `/apps` 与应用后端路由全不注册）。 */
  apps?: import("./core/apps/sources").AppsStore
  /** 托管应用后端加载器（后端起开关判定见 core/apps/backend.ts；未注入或未启用时接口返 503）。 */
  appBackend?: import("./core/apps/backend").AppBackendLoader
}

export type AppEnv = { Variables: { deps: AppDeps; user: AuthUser } }

/**
 * 未登录占位身份：仅用于「未认证请求」的上下文兜底与公开端点（登录/健康检查等）的身份占位，
 * 不作为任何认证结果——服务模式接口统一走账号密码登录（Bearer 令牌），无独立服务令牌。
 */
export const SERVICE_USER: AuthUser = {
  id: "service",
  username: "api-service",
  role: "admin",
  disabled: false,
  createdAt: 0,
  salt: "",
  hash: "",
}

async function resolveUser(d: AppDeps, c: Context): Promise<AuthUser | null> {
  // 免登录只在「本地模式且未设访问口令」时成立：有口令就走凭证链（Bearer/Basic/cookie）验证，
  // 与账密模式同一条链路——凭证取值与校验分离见 credential-sources.ts。
  if (d.config.auth === "local" && !loginRequiredOf(d.config)) return d.auth.defaultUser()
  // 凭证来源链（DESIGN「凭证来源扩展点」）：Bearer / Basic / cookie 为内置缺省，
  // 部署方可经 GEBAI_CREDENTIAL_SOURCES 或 custom/auth/ 增删——见 credential-sources.ts。
  // 取值与校验分离：来源只取凭证，身份一律经 authorize/verifyCredentials/userByName 校验。
  return resolveCredential(
    d.credentialSources ?? defaultCredentialSources(),
    credentialContext({
      method: c.req.method,
      header: (name) => c.req.header(name),
      auth: d.auth,
    }),
  )
}

export function createApp(deps: AppDeps): Hono<AppEnv> {
  const app = new Hono<AppEnv>()
  const d = deps
  // CORS（GEBAI_CORS_ORIGINS，缺省 * 允许所有来源）：浏览器跨源接入 REST API 用；
  // WS 通道不受 CORS 约束（WebSocket 不执行同源策略，靠 token 鉴权）。
  // 手写中间件而非 hono/cors：cors 包会重建响应体，导致 Bun.file 自动推断的
  // content-type 丢失（files/content 二进制下载损坏）；c.header() 原地追加头不影响响应。
  const corsOrigins = (d.config.corsOrigins ?? []).length ? d.config.corsOrigins : ["*"]
  app.use("/api/*", async (c: Context<AppEnv>, next) => {
    const reqOrigin = c.req.header("origin") ?? ""
    // 本地/桌面免登录形态的跨站防护：CORS * + 免鉴权 = 任意网页可跨源读写全部 API（等效 RCE）。
    // 浏览器跨源请求必带 Origin——服务模式有令牌鉴权豁免；显式配置 GEBAI_CORS_ORIGINS 视为
    // 有意开放（按配置放行），仅缺省 * 且本地模式时要求 Origin 与 Host 同源（非浏览器无 Origin 不受限）。
    // 判定与 WS 升级同一函数（core/base/origin）：反代改写 Host 时，在信任代理头（GEBAI_TRUST_PROXY）下
    // 额外按 X-Forwarded-Host 认主。
    if (reqOrigin) {
      const verdict = originAllowed({
        origin: reqOrigin,
        host: c.req.header("host") ?? "",
        forwardedHost: d.config.trustProxy ? (c.req.header("x-forwarded-host") ?? null) : null,
        auth: d.config.auth,
        corsOrigins,
      })
      if (!verdict.ok) return c.json({ error: verdict.reason === "invalid-origin" ? "invalid origin" : "cross-origin rejected" }, 403)
    }
    const allow = corsOrigins.includes("*") ? "*" : corsOrigins.includes(reqOrigin) ? reqOrigin : corsOrigins[0]
    c.header("Access-Control-Allow-Origin", allow)
    c.header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS")
    c.header("Access-Control-Allow-Headers", "Content-Type, Authorization")
    c.header("Access-Control-Max-Age", "86400")
    c.header("Vary", "Origin")
    if (c.req.method === "OPTIONS") return new Response(null, { status: 204 })
    await next()
  })
  app.use(async (c: Context<AppEnv>, next) => {
    c.set("deps", deps)
    const user = await resolveUser(deps, c)
    if (!user && loginRequiredOf(deps.config)) {
      // 公开端点豁免鉴权：登录/注册/登出（服务模式首登无令牌）、健康检查（探活/负载均衡探测）
      if (
        c.req.path === "/api/v1/auth/login" ||
        c.req.path === "/api/v1/auth/register" ||
        c.req.path === "/api/v1/auth/logout" ||
        c.req.path === "/api/v1/auth/exchange" ||
        c.req.path === "/api/v1/auth/external-config" ||
        c.req.path === "/api/v1/auth/signup-config" ||
        c.req.path === "/api/v1/oauth/feishu/callback" ||
        c.req.path === "/api/v1/persona/feishu/callback" || // 拟人授权回调：state 一次性凭证防重放（同上），且授权往往在另一台设备（手机飞书）完成——不带登录令牌
        c.req.path === "/api/health" ||
        c.req.path === "/api/docs" // OpenAPI 文档：公开（无敏感信息），便于集成方调试
      ) {
        c.set("user", SERVICE_USER)
        return next()
      }
      // Web UI 静态资源（非 /api/* 路径：`/`、`/assets/*`、favicon 等）免鉴权——
      // 未登录也须能加载页面，前端随后经 API 401 触发登录页（修复服务模式访问 / 直接 401 无法出登录页）
      if (!c.req.path.startsWith("/api/")) {
        c.set("user", SERVICE_USER)
        return next()
      }
      c.set("user", SERVICE_USER)
      return c.json({ error: "unauthorized" }, 401)
    }
    c.set("user", user ?? SERVICE_USER)
    await next()
  })

  const userOf = (c: Context): AuthUser => (c as Context<AppEnv>).var.user

  /** 多用户模式管理员校验：非管理员返回 403（auth=none 时默认用户即 admin，不拦截）。 */
  const requireAdmin = (c: Context): Response | null => {
    const user = userOf(c)
    if (d.config.auth === "server" && user.role !== "admin") {
      return c.json({ error: "admin only" }, 403)
    }
    return null
  }

  const rc: RouteCtx = { app, d, userOf, requireAdmin }

  // Health（boot=进程启动标识：Web 页面据此在服务重启后自动重新加载，见 core/base/boot-id.ts）
  // router=实际生效的 Hono 路由器（排查「某端点为何 404」的第一线索：SmartRouter 会静默降级，
  // 而不同路由器支持的路由写法不同：见 core/base/route-guard.ts）
  app.get("/api/health", (c) => c.json({ ok: true, ts: Date.now(), boot: BOOT_ID, ...describeRouter(app) }))

  // 各域路由（装配顺序：sessions 的 :id 白名单中间件须先于 session-files 注册）
  registerAuthRoutes(rc)
  // 拟人模式凭据路由（状态/授权/回调/撤销）：未启用时端点返回 404，不影响其他功能
  registerPersonaRoutes(app, {
    credentials: d.personaCredentials ?? null,
    publish: (type, payload) => d.events.publish({ type, sessionId: "", payload, timestamp: Date.now() }),
    publicBase: () => {
      const base = (process.env.GEBAI_PUBLIC_URL ?? "").replace(/\/+$/, "")
      return base || `http://localhost:${d.config.port}`
    },
      ...(d.personaState ? { state: d.personaState } : {}),
  ...(d.personaSourceControl ? { sourceControl: d.personaSourceControl } : {}),
  ...(d.personaScheduleControl ? { scheduleControl: d.personaScheduleControl } : {}),
    ...(d.personaSetupError ? { setupError: d.personaSetupError } : {}),
    ...(d.personaPushAuthCard ? { pushAuthCard: d.personaPushAuthCard } : {}),
    // 渠道状态**不受拟人开关影响**：没配人格时面板也要能看见渠道起没起来
    ...(d.channelState ? { channelState: d.channelState } : {}),
    ...(d.channelListenControl ? { channelListenControl: d.channelListenControl } : {}),
    // 写面（授权发起/兑换/撤销、源启停）是部署级操作：服务模式下仅 admin
    requireAdmin: rc.requireAdmin,
  })
  registerUserRoutes(rc)
  // 多人会话（群）：群档案/成员/口语（会话本体仍走 /sessions，访问权由群成员资格裁定）
  registerGroupRoutes(rc)
  registerSessionRoutes(rc)
  // 用量与会话统计（DESIGN「用量计量与会话统计」）：聚合/明细/导出/预算；注册在 sessions 之后
  // （会话级明细复用 /sessions/:id 白名单中间件的语义由本域自行校验）
  registerUsageRoutes(rc)
  registerSessionFileRoutes(rc)
  registerToolRoutes(rc)
  registerTaskRoutes(rc)
  registerTodoRoutes(rc)
  registerPrefsRoutes(rc)
  registerFeedbackRoutes(rc)
  registerWebhookRoutes(rc)
  // 文件工作台（DESIGN「文件工作台」）：根清单 / 文件操作 / Git。注册在 static 之前——
  // `/files` 页面本身由 static 担住，`/api/v1/{roots,fs,git}` 与页面路径无冲突
  registerRootRoutes(rc)
  registerFsRoutes(rc)
  registerGitRoutes(rc)
  // 终端（DESIGN「文件工作台·终端」）：持久 shell 会话与增量读取，注册位置同相邻的 roots/fs/git 域
  registerTerminalRoutes(rc)
  // 语言服务器（DESIGN「文件工作台·语言服务器」）：本机可用服务器清单；交互走 WS（ws-handlers/lsp.ts）
  registerLspRoutes(rc)
  // 语音朗读（DESIGN「语音合成」）：助手回复的 TTS 接口
registerTtsRoutes(rc)
// 两级研判（DESIGN「大小模型协同」）：批量数据入口——小模型粗筛 + 大模型引擎精审兜底
registerTriageRoutes(rc)
  registerDocsRoutes(rc)
  // 托管应用（DESIGN「托管应用」）：`/apps` 索引页 + `/apps/{id}/*` 静态产物 + `/api/apps/{id}/*` 后端模块。
  // 注册位置在 static 之前：`/apps` 一级前缀不与 Web UI 的 `/`、`/assets`、`/files` 重叠；
  // 但必须在 static 的通配中间件之前，否则请求会先落到“构建产物兜底”（404）。
  if (d.config.appsEnabled !== false) registerAppRoutes(rc)
  registerStaticRoutes(rc)

  // 路由表自检（装配末尾，全部路由已注册）：把「注册成功但永远匹配不上」的路由
  // 在启动期就变成一条明确错误，而不是等用户点按钮得到一句「未知错误」。
  // 断言失败 = 启动失败（宁可起不来，也不要带着一个静默 404 的端点对外服务）。
  assertRouteTable(app)

  return app
}
