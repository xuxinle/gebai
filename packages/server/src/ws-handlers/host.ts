/** WS 宿主子代理域（iframe 嵌入）：嵌入方页面注册/注销自己的子代理、回传宿主工具的执行结果。
 *
 * 与 `sub_agent.*` 的分工：那条路装载的是**歌白自己发现的**子代理（内置/二开/客卿），注册权在
 * 部署方与模型；本域注册的是**宿主页面运行时贡献**的能力单元，注册权在嵌入方页面——因此校验更严
 * （同名禁覆盖、名字/描述/工具 schema 全部校验、数量封顶）且生命周期绑连接（断开即注销）。
 */
import type { WsHandler } from "./context"
import { isValidSessionId } from "../core/base/paths"
import { normalizeHostAgent, validateHostAgentSpec } from "../core/agents/host-agents"
import { log } from "@gebai/sdk/node"

/** 连接 → { 子代理名 → 会话 id }：宿主断开时按此精确注销（只动自己注册的那几个）。 */
const connHostAgents = new WeakMap<object, Map<string, string>>()

function trackHostAgent(conn: object, name: string, sessionId: string): void {
  let m = connHostAgents.get(conn)
  if (!m) {
    m = new Map()
    connHostAgents.set(conn, m)
  }
  m.set(name, sessionId)
}

function untrackHostAgent(conn: object, name: string): void {
  connHostAgents.get(conn)?.delete(name)
}

/**
 * 连接断开时注销该连接注册的全部宿主子代理（serve.ts 的 close 钩子调用）：
 * 宿主的执行通道随页面消失，子代理留着只会让模型调到一个永远没人执行的工具。
 */
export async function releaseHostAgents(
  conn: object,
  d: { engine: { unloadAgentFromSession(sessionId: string, user: string, name: string): Promise<void> }; subAgents: { unregisterHostAgent(name: string): boolean } },
  user: string,
): Promise<void> {
  const m = connHostAgents.get(conn)
  if (!m) return
  connHostAgents.delete(conn)
  for (const [name, sessionId] of m) {
    await d.engine.unloadAgentFromSession(sessionId, user, name).catch((err: unknown) => {
      log.warn(`[host-agent] 连接断开时注销 ${name} 失败: ${(err as Error).message}`)
    })
    // 定义层兜底（会话记录清理失败也不残留可见定义）
    d.subAgents.unregisterHostAgent(name)
  }
}

export const hostHandlers: Record<string, WsHandler> = {
  "host_agent.register": async ({ d, user, p, conn, reply }) => {
    const sessionId = String(p.id ?? "")
    if (!isValidSessionId(sessionId)) return reply(false, undefined, `invalid session id: ${sessionId}`)
    const s = await d.store.load(sessionId, user.id)
    if (!s) return reply(false, undefined, "session not found")
    let spec
    try {
      spec = validateHostAgentSpec(p.agent)
    } catch (err) {
      // 校验错误原样回给宿主页面：宿主开发者按提示改自己的清单即可，不必来问服务端
      return reply(false, undefined, (err as Error).message)
    }
    try {
      // 构造（工具 execute 走 ctx.waitForHostCall，引擎按任务注入，不需要在这里绑会话）
      const def = normalizeHostAgent(spec)
      const { replaced } = d.subAgents.registerHostAgent(def)
      // 装载进该会话：工具注册 + 提示词写入会话记录（刷新/重启后仍可用）
      const added = await d.engine.loadAgentToSession(sessionId, user.id, spec.name)
      trackHostAgent(conn, spec.name, sessionId)
      return reply(true, { name: spec.name, replaced, loaded: added.includes(spec.name) || d.subAgents.isLoaded(spec.name), tools: (spec.tools ?? []).map((t) => `${spec.name}_${t.name}`) })
    } catch (err) {
      return reply(false, undefined, (err as Error).message || String(err))
    }
  },

  "host_agent.unregister": async ({ d, user, p, conn, reply }) => {
    const sessionId = String(p.id ?? "")
    const name = String(p.name ?? "")
    if (!isValidSessionId(sessionId)) return reply(false, undefined, `invalid session id: ${sessionId}`)
    if (!name) return reply(false, undefined, "name required")
    const s = await d.store.load(sessionId, user.id)
    if (!s) return reply(false, undefined, "session not found")
    await d.engine.unloadAgentFromSession(sessionId, user.id, name).catch(() => {})
    d.subAgents.unregisterHostAgent(name)
    untrackHostAgent(conn, name)
    return reply(true)
  },

  "host.result": async ({ d, user, p, reply }) => {
    // 宿主回传工具执行结果（宿主子代理工具阻塞等待的就是这个）
    const sessionId = String(p.id ?? "")
    if (!isValidSessionId(sessionId)) return reply(false, undefined, `invalid session id: ${sessionId}`)
    const s = await d.store.load(sessionId, user.id)
    if (!s) return reply(false, undefined, "session not found")
    const verdict = await d.engine.decideHostCallResult(sessionId, String(p.callId ?? ""), {
      ok: p.ok === true,
      ...(p.output !== undefined ? { output: String(p.output) } : {}),
      ...(p.data !== undefined ? { data: p.data } : {}),
      ...(p.error !== undefined ? { error: String(p.error) } : {}),
    })
    if (verdict === "expired") return reply(false, { code: "expired" }, "该宿主调用已失效（超时、任务已结束或已回传过）")
    return reply(true)
  },
}
