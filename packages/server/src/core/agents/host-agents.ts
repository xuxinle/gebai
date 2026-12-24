/**
 * 宿主子代理（iframe 嵌入场景）：把**嵌入方页面**注册的子代理落成歌白的真子代理——与内置/二开/
 * 客卿子代理同一套机制（工具注册进 `{agent}_` 命名空间、提示词写入会话记录、`agent_load` 可装载），
 * 唯一区别是工具的执行**不在歌白进程内**：模型调用 `{agent}_{tool}` 时，引擎把调用转发给注册它的
 * 宿主页面（`event.host.call`），宿主执行完回传结果。于是 agent 能直接操作宿主窗口本身
 * （读宿主界面状态、改宿主界面、触发宿主业务动作）。
 *
 * ## 为什么是「子代理」而不是「一批工具」
 * 子代理是歌白的能力单元：它有系统提示词（告诉模型这组能力该怎么用、宿主窗口是什么）、有命名空间
 * （`host_*` 前缀下的一组工具，装载/卸载是整包）、有描述（未装载时出现在可选清单里，模型按需装载）。
 * 逐工具注册会把这些语义全部丢掉——模型看到几个孤立工具，不知道它们属于同一个宿主界面。
 *
 * ## 边界
 * - 宿主工具**默认需审批**：执行权在宿主页面，但批准权在用户（宿主可逐工具声明 `approval: false`
 *   关闭——由部署方对自己页面的安全性负责）。
 * - 名字与已有子代理冲突时**拒绝**，不覆盖内置/二开/客卿（宿主页面无权替换歌白自身能力）。
 * - 注册是**会话级**的：宿主页面只知道它嵌的那一个页面/会话；其它会话看不到该子代理。
 * - 生命周期绑宿主连接：宿主断开/换页面时由 WS 连接清理注销（见 `releaseHostAgents`）。
 */
import type { SubAgentDef, Tool, ToolSet } from "@gebai/sdk"

/** 宿主子代理可注册的工具声明（`execute` 由宿主提供，歌白只转发调用）。 */
export interface HostToolSpec {
  name: string
  description: string
  /** JSON Schema（对象形态）。缺省按无参工具。 */
  parameters?: Record<string, unknown>
  /** 是否需用户审批（缺省 true：执行权在宿主页面，批准权留给用户）。 */
  approval?: boolean
  /** 中文显示名（工具卡片上的运行中短标签）。 */
  label?: string
}

/** 宿主注册载荷（`agent.register` 命令 / WS `host_agent.register`）。 */
export interface HostAgentSpec {
  name: string
  description: string
  systemPrompt?: string
  tools?: HostToolSpec[]
}

/** 子代理名上限（与内置一致：`[a-z0-9_]`，≤40 字符）。 */
export const HOST_AGENT_NAME_RE = /^[a-z][a-z0-9_]{0,39}$/
/** 工具短名上限（注册后形如 `{agent}_{tool}`，须给前缀留出位置）。 */
export const HOST_TOOL_NAME_RE = /^[a-z][a-z0-9_]{0,39}$/
/** 单宿主子代理的工具数上限：转发调用是跨窗口往返，过宽的接口只会让模型乱试。 */
export const HOST_AGENT_MAX_TOOLS = 24
/** 描述/提示词长度上限（各自独立，防止把整个宿主文档塞进歌白提示词）。 */
export const HOST_AGENT_DESC_MAX = 2000
export const HOST_AGENT_PROMPT_MAX = 8000

/** 校验失败即抛错：调用方（WS/桥）把 message 原样回给宿主，宿主界面据此提示。 */
function assertSpec(raw: unknown): HostAgentSpec {
  if (typeof raw !== "object" || raw === null || Array.isArray(raw)) throw new Error("宿主子代理定义须为对象")
  const o = raw as Record<string, unknown>
  const name = typeof o.name === "string" ? o.name.trim() : ""
  if (!HOST_AGENT_NAME_RE.test(name)) throw new Error(`子代理名非法: ${name || "(空)"}（须匹配 [a-z][a-z0-9_]{0,39}）`)
  const description = typeof o.description === "string" ? o.description.trim() : ""
  if (!description) throw new Error("description 不能为空（模型据此判断何时装载）")
  if (description.length > HOST_AGENT_DESC_MAX) throw new Error(`description 超长（>${HOST_AGENT_DESC_MAX} 字符）`)
  const systemPrompt = typeof o.systemPrompt === "string" ? o.systemPrompt.trim() : ""
  if (systemPrompt.length > HOST_AGENT_PROMPT_MAX) throw new Error(`systemPrompt 超长（>${HOST_AGENT_PROMPT_MAX} 字符）`)
  const rawTools = o.tools
  if (rawTools !== undefined && !Array.isArray(rawTools)) throw new Error("tools 须为数组")
  const tools: HostToolSpec[] = []
  for (const item of (rawTools ?? []) as unknown[]) {
    if (typeof item !== "object" || item === null || Array.isArray(item)) throw new Error("tools 每项须为对象")
    const t = item as Record<string, unknown>
    const toolName = typeof t.name === "string" ? t.name.trim() : ""
    if (!HOST_TOOL_NAME_RE.test(toolName)) throw new Error(`工具名非法: ${toolName || "(空)"}（须匹配 [a-z][a-z0-9_]{0,39}）`)
    if (!/^[a-z]/.test(toolName)) throw new Error(`工具名须小写字母开头: ${toolName}`)
    const toolDesc = typeof t.description === "string" ? t.description.trim() : ""
    if (!toolDesc) throw new Error(`工具 ${toolName} 缺 description`)
    // 参数 schema 只接受对象形态：数组/字符串等形状会让模型的调用参数与转发参数对不上
    if (t.parameters !== undefined && (typeof t.parameters !== "object" || t.parameters === null || Array.isArray(t.parameters))) {
      throw new Error(`工具 ${toolName} 的 parameters 须为 JSON Schema 对象`)
    }
    if (tools.some((x) => x.name === toolName)) throw new Error(`工具名重复: ${toolName}`)
    tools.push({
      name: toolName,
      description: toolDesc,
      ...(t.parameters ? { parameters: t.parameters as Record<string, unknown> } : {}),
      ...(t.approval === false ? { approval: false } : {}),
      ...(typeof t.label === "string" && t.label.trim() ? { label: t.label.trim() } : {}),
    })
  }
  if (tools.length > HOST_AGENT_MAX_TOOLS) throw new Error(`工具数超上限（${HOST_AGENT_MAX_TOOLS}）`)
  return { name, description, ...(systemPrompt ? { systemPrompt } : {}), tools }
}

/** 宿主子代理的系统提示词：宿主没给提示词时用这段（它说明「这些工具由谁实现」这一关键事实）。 */
function defaultSystemPrompt(spec: HostAgentSpec): string {
  const list = (spec.tools ?? []).map((t) => `- ${spec.name}_${t.name}：${t.description}`).join("\n")
  return [
    `你是歌白中「${spec.name}」这组能力的执行侧，能力由嵌入歌白的宿主页面提供：工具调用会被转发到宿主页面执行，结果原样返回给你。`,
    `宿主页面就是用户正在使用的业务界面——它有自己的布局、数据与交互状态，你能通过下面的工具读到它的当前状态并操作它。`,
    list ? `可用工具：\n${list}` : "宿主页面暂未注册可用工具。",
    `要点：① 宿主工具的参数与返回值由宿主定义，不确定就先调用只读类工具探明结构，别猜字段；② 宿主工具默认需用户审批（执行权在宿主页面），审批被拒时不要重试同一调用，改为向用户说明；③ 操作宿主界面的动作要可解释——先说明要做什么再调工具，不要连续盲改。`,
  ].join("\n")
}

/** 转发执行器：引擎侧按「会话 + 子代理名 + 工具名 + 参数」转发给宿主并等待回传。 */
export type HostCallForwarder = (args: {
  sessionId: string
  agent: string
  tool: string
  args: Record<string, unknown>
}) => Promise<{ ok: boolean; output?: string; data?: unknown; error?: string } | null>

/**
 * 由宿主载荷构造子代理定义（工具 execute 即转发）。
 *
 * `forward` 省略时回落到 `ctx.waitForHostCall`（引擎按任务注入的转发通道）：调用方不必提前知道
 * 具体会话，转发目标随每次工具执行时的 `ctx.sessionId` 而定——正常路径都用这个。
 */
export function buildHostAgentDef(spec: HostAgentSpec, forward?: HostCallForwarder): SubAgentDef {
  const tools: ToolSet = {}
  const requiresApproval: Record<string, boolean> = {}
  for (const t of spec.tools ?? []) {
    requiresApproval[t.name] = t.approval !== false
    const tool: Tool = {
      name: t.name,
      description: t.description,
      ...(t.label ? { label: t.label } : {}),
      parameters: (t.parameters as never) ?? { type: "object", properties: {} },
      async execute(args, ctx) {
        const res = forward
          ? await forward({ sessionId: ctx.sessionId, agent: spec.name, tool: t.name, args })
          : await (ctx.waitForHostCall?.({ agent: spec.name, tool: t.name, arguments: args }) ?? Promise.resolve(null))
        if (!res) {
          // 宿主页面已不在（或超时未回传）：如实说明，别让模型以为调用「成功但没输出」
          return { output: `宿主页面未响应（页面可能已关闭或切换）：${spec.name}_${t.name} 未执行。` }
        }
        if (!res.ok) return { output: `宿主执行失败: ${res.error || "未知原因"}` }
        return {
          output: res.output ?? "（宿主未返回文本输出）",
          ...(res.data !== undefined ? { data: res.data } : {}),
        }
      },
    }
    tools[t.name] = tool
  }
  return {
    name: spec.name,
    description: spec.description,
    systemPrompt: spec.systemPrompt || defaultSystemPrompt(spec),
    tools,
    requiresApproval,
  }
}

/** 校验并构造（外部入口用：校验失败抛错，构造成功返回可注册的定义）。 */
export function normalizeHostAgent(raw: unknown, forward?: HostCallForwarder): SubAgentDef {
  return buildHostAgentDef(assertSpec(raw), forward)
}

/** 校验（不构造）：给只需要判断载荷合法性的入口用。 */
export function validateHostAgentSpec(raw: unknown): HostAgentSpec {
  return assertSpec(raw)
}
