/** 网络监听与 WS 运行时：Bun.serve（fetch 升级 + websocket 生命周期）+ 连接上下文/背压 sink/
 *  按序串行化。组合装配见 compose.ts；自原单文件 index.ts 的监听段拆分，行为不变。 */
import type { ServerWebSocket } from "bun"
import type { AuthUser } from "../auth"
import { SERVICE_USER, type AppDeps } from "../app"
import { handleWsMessage, type WsConn, type WsSink } from "../ws"
import { WsLanes } from "../ws-lanes"
import { WsStateService } from "../ws-state"
import { originAllowed } from "../core/base/origin"
import { loginRequiredOf } from "../core/base/config"
import type { Composed } from "./compose"
import { log } from "@gebai/sdk/node"
import { xiangqiController } from "@gebai/agents"
import { releaseHostAgents } from "../ws-handlers/host"

/** 每个 WS 连接的事件总线退订函数（以连接为键，避免与 ws.data 的 user 字段互相覆盖）。 */
const wsSubs = new WeakMap<object, () => void>()
/** 每个 WS 连接的发送 sink（同连接复用同一对象：终端订阅以它为键退订）。 */
const wsSinks = new WeakMap<object, WsSink>()
/** 每个 WS 连接的连接上下文（open/message 共享同一实例，保证用户变更回调一致）。 */
const wsConns = new WeakMap<object, WsConn>()
/** 每个 WS 连接的消息队列调度器（按领域拆 lane：同 lane 保序、跨 lane 并发，见 ws-lanes.ts）。
 *  替代原先的「每条连接一条 promise 链」——单链虽保证了认证顺序，但把终端按键、LSP 编辑、
 *  会话读盘全排在一个队里，表现为「点哪都没反应，过一会儿一起出来」。 */
const wsLanes = new WeakMap<object, WsLanes>()

/** 单连接发送缓冲上限（字节）：Bun WebSocket 发送缓冲超限说明客户端消费速度远低于
 *  推送速率（慢客户端/高频流式），继续发送缓冲无界增长——断开让其走自动重连 + seq 重放收敛。 */
const WS_MAX_BUFFERED = 16 * 1024 * 1024

/** 构造带背压保护的发送 sink：超限断开连接（客户端自动重连后按事件 seq 重放补偿）。 */
export function makeWsSink(ws: ServerWebSocket<unknown>): WsSink {
  return {
    send: (data: string) => {
      if (ws.readyState !== WebSocket.OPEN) return
      const buffered = (ws as unknown as { getBufferedAmount?: () => number }).getBufferedAmount?.() ?? 0
      if (buffered > WS_MAX_BUFFERED) {
        log.warn("[ws] 慢客户端发送缓冲超限（16MB），断开连接——客户端将自动重连并按 seq 重放")
        ws.close()
        return
      }
      ws.send(data)
    },
  }
}

/**
 * 连接级 sink（带背压保护）：同一连接内多次分发复用同一对象——终端输出订阅以 sink 为键，
 * 连接关闭时才能精确退订（每次 makeWsSink 新建对象的话，退订就找不到订阅者了）。
 */
function sinkOf(ws: ServerWebSocket<unknown>): WsSink {
  let sink = wsSinks.get(ws)
  if (!sink) {
    sink = makeWsSink(ws)
    wsSinks.set(ws, sink)
  }
  return sink
}

/**
 * 构建 WS 连接上下文：连接级用户 + 连接级当前会话。
 * 当前会话为「连接覆盖值 ?? 每用户持久化状态」（WsStateService.connState）——
 * 重连/重启后自动恢复，连接级显式切换（session.switch）优先。
 */
export function makeWsConn(ws: ServerWebSocket<unknown>, d: AppDeps, state: WsStateService | undefined): WsConn {
  const existing = wsConns.get(ws)
  if (existing) return existing
  const get = (): AuthUser =>
    // 本地模式免登录直接给 admin；设了访问口令时与账密模式同源，取连接上已认证的用户（未认证为 SERVICE_USER 占位）。
    d.config.auth === "local" && !loginRequiredOf(d.config)
      ? d.auth.defaultUser()
      : ((ws.data as { user?: AuthUser } | undefined)?.user) || SERVICE_USER
  const userChangeCbs = new Set<() => void>()
  const conn: WsConn = {
    get,
    set: (u: AuthUser) => {
      ws.data = { ...((ws.data as object) || {}), user: u }
      for (const cb of userChangeCbs) cb()
    },
    onUserChange: (cb: () => void) => {
      userChangeCbs.add(cb)
      return () => {
        userChangeCbs.delete(cb)
      }
    },
    getCurrent: () => {
      const local = (ws.data as { currentSessionId?: string } | undefined)?.currentSessionId
      if (local !== undefined) return local
      return state?.connState.getCurrent(get().id)
    },
    setCurrent: (id: string | undefined) => {
      if (id === undefined) {
        const data = ws.data as { currentSessionId?: string } | undefined
        if (data && "currentSessionId" in data) {
          const { currentSessionId: _drop, ...rest } = data
          ws.data = rest
        }
      } else {
        ws.data = { ...((ws.data as object) || {}), currentSessionId: id }
      }
      state?.connState.setCurrent(get().id, id)
    },
  }
  wsConns.set(ws, conn)
  return conn
}

/** 启动监听（compose 之后）：Bun.serve + WS 生命周期 + 退出钩子；返回 server 实例。 */
export function serveComposed(c: Composed): ReturnType<typeof Bun.serve> {
  const { config, deps, app, state, devReload, devReloadClients, launchXiangqi } = c
  const server = Bun.serve<unknown>({
    hostname: config.host,
    port: config.port,
    idleTimeout: 240,
    fetch: (req, srv) => {
      const url = new URL(req.url)
      // 跨站来源防护（本地/桌面免登录形态）：WebSocket 不受同源策略约束，恶意网页可直接连
      // ws://127.0.0.1:* 以 admin 身份建会话执行命令。浏览器发起的 WS 必带 Origin。
      // 豁免与判定统一在 wsOriginAllowed（与 REST 的 CORS 中间件同规则，两处口径必须一致）。
      const verdict = originAllowed({
        origin: req.headers.get("origin"),
        host: req.headers.get("host") ?? url.host,
        // 反代改写 Host 时按转发主机认（仅信任代理头时，见 core/base/origin）
        forwardedHost: config.trustProxy ? req.headers.get("x-forwarded-host") : null,
        auth: config.auth,
        corsOrigins: config.corsOrigins,
      })
      if (!verdict.ok) {
        return new Response(verdict.reason === "cross-origin" ? "cross-origin ws rejected" : "invalid origin", { status: 403 })
      }
      if (url.pathname === "/ws" && srv.upgrade(req, { data: {} })) return
      // 相期桌面窗口（WS 客户端）连主服务端口（不是独立 7717）：
      // 方案 B——窗口连 3000，服务常在则窗口随时能连（不再依赖控制器懒监听时机）。
      // 升级后用 data 标记，websocket 生命周期里按标记桥到相期控制器（见 acceptPeer）。
      if (url.pathname === "/xiangqi" && srv.upgrade(req, { data: { xiangqiPeer: true } })) return
      // 开发热刷新通道（仅 --reload 模式注册）：页面经此接收 reload 广播
      if (config.devReload && url.pathname === "/__gebai_hot" && srv.upgrade(req, { data: { hot: true } })) return
      return app.fetch(req, srv)
    },
    websocket: {
      open(ws) {
        // 相期窗口连接：交给控制器（新连接取代旧的，卡片整批重推）
        if ((ws.data as { xiangqiPeer?: boolean } | undefined)?.xiangqiPeer) {
          xiangqiController().acceptPeer(ws as unknown as Parameters<ReturnType<typeof xiangqiController>["acceptPeer"]>[0])
          // 这条日志是「窗口真的连上了」的唯一服务端凭据：PID 只证明进程起来了，
          // 而握手/路径/端口任一错都会让进程活着但永远不连（窗口上显示「未连接」）。
          log.info("[gebai] 相期窗口已连上（/xiangqi）")
          return
        }
        // 热刷新通道连接（无消息语义，仅接收广播）；主 /ws 通道逻辑见下
        if ((ws.data as { hot?: boolean } | undefined)?.hot) {
          devReloadClients.add(ws)
          return
        }
        // 连接级事件推送：订阅该用户的事件日志（在线推送 = 日志条目实时投递，带 seq）。
        // 退订函数存于 WeakMap，避免被 auth.login 的 ws.data 覆盖而泄漏订阅。
        // 发送统一走背压保护 sink（慢客户端超限断开，见 makeWsSink）
        const conn = makeWsConn(ws, deps, state)
        const sink = sinkOf(ws)
        let unsub = state.subscribe(conn.get().id, (entry) => sink.send(JSON.stringify(entry)))
        // 用户变更（auth.login/logout）：事件订阅重绑到新用户
        conn.onUserChange?.(() => {
          unsub()
          unsub = state.subscribe(conn.get().id, (entry) => sink.send(JSON.stringify(entry)))
        })
        wsSubs.set(ws, () => unsub())
        // 免登录形态：建连即推送状态快照（需登录形态在 auth.login 后推送，避免把快照漏给未认证连接）
        if (!loginRequiredOf(config)) {
          void state.pushSnapshot(sink, conn).catch(() => {})
        }
      },
      async message(ws, raw) {
        // 相期窗口消息：转发给控制器（answer 等多条协议）
        if ((ws.data as { xiangqiPeer?: boolean } | undefined)?.xiangqiPeer) {
          xiangqiController().peerMessage(raw)
          return
        }
        let msg: { type: string; payload?: Record<string, unknown>; id?: string }
        try {
          msg = JSON.parse(raw as string)
        } catch {
          makeWsSink(ws).send(JSON.stringify({ type: "error", ok: false, error: "bad json" }))
          return
        }
        const conn = makeWsConn(ws, deps, state)
        // 按领域拆队列（ws-lanes.ts）：同 lane 严格保序、跨 lane 真并发。
        // 认证顺序由 auth lane + auth 屏障保证——「刚登录就发的请求」仍能看到已登录身份；
        // 而终端按键/ LSP 编辑这类高频小消息不再阻塞会话读盘与快照拉取。
        let lanes = wsLanes.get(ws)
        if (!lanes) {
          lanes = new WsLanes()
          wsLanes.set(ws, lanes)
        }
        await lanes.submit(
          msg.type,
          () => handleWsMessage(deps, sinkOf(ws), msg, conn),
          // 队列深度超限：该 lane 已积压（消费者跟不上），直接告诉客户端这条没被受理，
          // 而不是让它无休止堆积把内存与延迟一起拖垮
          () => sinkOf(ws).send(JSON.stringify({ type: msg.type, id: msg.id, ok: false, error: "queue_full: 该通道消息积压过多，请稍后重试" })),
        )
      },
      // 心跳钩子：相期窗口空闲时不发应用消息，只靠每 30 秒一次的 WS ping 保活。
      //
      // ## 为何必须接这两个回调（缺了就是一次真实故障）
      //
      // 控制器的存活判据是「90 秒内有过往来」。窗口侧每 30 秒发 ping、Bun 自动回 pong，
      // 但若不把这两个事件告诉控制器，服务端看到的就是**一片死寂**：
      // 90 秒后把活连接判死 → 卡片全走文件降级 → 用户窗口上一张卡也不弹。
      // 而窗口那边因为收到了 pong，图标一直是绿的——两边认知分裂，用户无从判断。
      //
      // 只对相期连接生效：其他通道（/ws、热刷新）各有自己的活性语义，不共用这套判据。
      ping(ws) {
        if ((ws.data as { xiangqiPeer?: boolean } | undefined)?.xiangqiPeer) xiangqiController().peerActivity()
      },
      pong(ws) {
        if ((ws.data as { xiangqiPeer?: boolean } | undefined)?.xiangqiPeer) xiangqiController().peerActivity()
      },
      close(ws) {
        // 相期窗口断开：通知控制器（清 peer，卡片仍在 live，重连后重推）
        if ((ws.data as { xiangqiPeer?: boolean } | undefined)?.xiangqiPeer) {
          xiangqiController().peerClosed()
          log.info("[gebai] 相期窗口已断开（重开后卡片会重推）")
          return
        }
        wsSubs.get(ws)?.()
        wsSubs.delete(ws)
        devReloadClients.delete(ws)
        // 终端输出订阅退订：会话本身保留（由空闲回收或用户显式关闭终结），仅断开推送
        const sink = wsSinks.get(ws)
        if (sink) {
          deps.terminalPty?.detach(sink)
          deps.lsp?.detach(sink)
        }
        wsSinks.delete(ws)
        // 宿主子代理（iframe 嵌入）：页面/连接消失后它的执行通道也没了——注销它注册的子代理，
        // 否则模型会调到一个永远没人执行的工具（等满超时才失败）。免登录形态下才有占位用户，
        // 这里用与建连时同一套用户解析（makeWsConn 内置缓存，重入安全）。
        const conn = wsConns.get(ws)
        if (conn) {
          void releaseHostAgents(conn, deps, conn.get().id).catch((err: unknown) => {
            log.warn(`[host-agent] 连接断开清理失败: ${String((err as Error).message || err)}`)
          })
        }
      },
    },
  })

  // 实际监听端口以 Bun.serve 结果为准（port=0 时为 OS 分配的空闲端口，桌面形态用）
  console.log(
    `[gebai] listening on http://${server.hostname}:${server.port} (GEBAI_HOME=${config.gebaiHome}, auth=${config.auth}, sandbox=${c.sandbox.enabled}${config.devReload ? ", dev-reload" : ""})`,
  )
  // 相期窗口在监听建立后拉起（方案 B：窗口连主服务端口的 /xiangqi）——
  // 先有 WS 可连，窗口一起就能立即建立连接；失败只记日志不阻断。
  // 端口必顶 `server.port`（不是 config.port）：`port=0` 时真实端口由 OS 分配。
  try {
    void launchXiangqi(server.port ?? config.port).catch((err: unknown) =>
      log.warn(`[gebai] 拉起相期窗口异常：${String((err as Error).message || err)}`),
    )
  } catch (err) {
    log.warn(`[gebai] 拉起相期窗口异常：${String((err as Error).message || err)}`)
  }
  // 飞书机器人长连接在监听建立后异步启动：通道握手（网络）不阻塞服务可用；失败只记日志不退出
  // （GEBAI_FEISHU_BOT_ENABLED 的凭证缺失在 compose 启动期已抛错）
  if (c.feishuBot) {
    void c.feishuBot.start().catch((err) => log.error(`[feishu-bot] 启动失败（服务继续运行）: ${String((err as Error).message || err)}`))
  }
  // 进程退出时终止 vite build --watch 子进程（防孤儿）
  process.on("exit", () => devReload?.stop())
  // PTY 驱动预热（首次编译 exe 约 1s）：后台执行，用户首次打开终端时不必等编译
  void deps.terminalPty?.warmup()
  return server
}
