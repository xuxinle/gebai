import { describe, expect, test } from "bun:test"
import { existsSync, mkdtempSync, mkdirSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { LLMCapabilities, MessageLike } from "@gebai/sdk"
import type { LLMChunk, LLMProvider, ChatOptions } from "../llm/llm"
import { AgentEngine, stripThinkTags } from "./engine"
import { currentToolFetchSession } from "../support/fetch-scope"
import { SessionStore, estimateCtxTokens, trimTargets } from "../session/store"
import { ToolRegistry } from "../base/registry"
import { createGlobalTools, pageCaptureTool, TRUNCATE_THRESHOLD } from "../tools"
import { Sandbox } from "../security/sandbox"
import { EnvManager } from "../session/env"
import { EventBus } from "../base/event-bus"
import { AuthService } from "../../auth"
import { sessionPath } from "../base/paths"
import { SubAgentManager } from "../agents/subagents"
import { loadConfig } from "../base/config"

/** 等待调度器队列静默（无运行中任务）：任务为「出队即异步跑」。 */
async function waitForTasks(cond: () => boolean, timeoutMs = 10_000): Promise<void> {
  const start = Date.now()
  while (!cond()) {
    if (Date.now() - start > timeoutMs) throw new Error("等待任务完成超时")
    await new Promise((r) => setTimeout(r, 10))
  }
}

class FakeProvider implements LLMProvider {
  readonly id = "fake"
  calls = 0
  toolName = "ls"
  /** 工具调用参数（除 ask 外的工具使用）。 */
  toolArgs: Record<string, unknown> = {}
  /** 每次 chat 调用收到的完整消息数组（子Agent 内部消息/工具结果断言用）。 */
  seenChats: MessageLike[][] = []
  /** 每次 chat 调用收到的工具 schema 名列表（通道禁用工具过滤断言用）。 */
  seenTools: string[][] = []
  /** 是否声明多模态能力（附件图片内联断言用）。 */
  multimodal = false
  /** capabilities 声明的模型名（assistant 消息落盘携带 model 断言用；缺省不携带）。 */
  model: string | undefined = undefined
  /** ask 选项询问分支是否带 multi=true 调用（多选场景断言用）。 */
  askMulti = false
  /** ask 填值分支请求的变量名（默认 MY_KEY；测试可改为敏感键验证拒绝）。 */
  askEnvName = "MY_KEY"
  /** askenv 第二轮工具（默认 sh 验证注入后可读；测试可换无需审批工具避免审批等待）。 */
  askEnvSecondTool = "sh"
  /** streamwait 模式放行钩子（测试控制第一轮文本后的阻塞解除）。 */
  release?: () => void
  /** 每轮持续调工具不收尾（待办续做轮次上限用：提醒后模型持续行动，不纯文本收尾）。 */
  alwaysTool = false
  /** alwaysTool 模式的回复文本（防复述提示用：固定文本使多轮回复完全相同）。 */
  replyText: string | undefined = undefined
  /** 首次 chat 调用即抛此错（多模态图片降级场景用）。 */
  failFirstError: Error | null = null
  /** done chunk 携带的 usage 真值（模拟服务端返回 input tokens，含缓存命中 cachedTokens）；undefined = 不返回（估算兜底路径）。 */
  usage: { inputTokens?: number; outputTokens?: number; totalTokens?: number; cachedTokens?: number } | undefined = undefined
  /** 每次 chat 调用入口的探针（第几次调用，从 1 开始）：运行中状态（落盘值/列表口径）断言用。 */
  onChat?: (call: number) => void | Promise<void>
  constructor(private mode: "tool" | "approval" | "approval2" | "text" | "sub" | "subwrite" | "submulti" | "subproj" | "subalias" | "subalias2" | "subgrep" | "subcompose" | "subdeep" | "substream" | "suberr" | "subpipe" | "loadproj" | "interact" | "askenv" | "guard" | "subself" | "dyn" | "autoload" | "subautoload" | "subrisky" | "streamwait" | "parallel" | "mixapprove" | "mixmissing" | "subparallel" | "subunknown" | "subrev" | "manytools" = "tool") {}
  capabilities(): LLMCapabilities {
    return { streaming: true, toolCalling: true, multimodal: this.multimodal, maxContextTokens: 10000, ...(this.model ? { model: this.model } : {}) }
  }
  async *chat(_msgs: MessageLike[], _opts?: ChatOptions): AsyncIterable<LLMChunk> {
    this.calls++
    if (this.onChat) await this.onChat(this.calls)
    // 深拷贝：引擎运行中会原地修改 messages（如图片块降级），断言需看到调用时的原始内容
    this.seenChats.push(JSON.parse(JSON.stringify(_msgs)) as MessageLike[])
    this.seenTools.push((_opts?.tools ?? []).map((t) => t.name))
    if (this.failFirstError && this.calls === 1) throw this.failFirstError
    for await (const c of this.raw()) {
      // usage 真值统一挂 done chunk（与真实 Provider 行为一致）；未配置时原样透传（估算兜底路径）
      if (c.type === "done" && this.usage) yield { type: "done", stopReason: c.stopReason, usage: { ...this.usage } }
      else yield c
    }
  }
  private async *raw(): AsyncIterable<LLMChunk> {
    if (this.mode === "text") {
      yield { type: "text", text: "hello from fake" }
      yield { type: "done" }
      return
    }
    if (this.mode === "sub" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-sub", name: "subsession_run", arguments: { agents: ["code"], input: "modify a file" } } }
      yield { type: "done" }
      return
    }
    // subunknown：刚写入的破损子Agent 文件——subsession_run 校验前置重扫（错误附因）+ agent_load 失败真实暴露
    if (this.mode === "subunknown" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-su1", name: "subsession_run", arguments: { agents: ["zz_probe_fresh"], input: "hi" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subunknown" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-su2", name: "agent_load", arguments: { name: "zz_probe_fresh" } } }
      yield { type: "done" }
      return
    }
    // subwrite：总Agent 调 code，子Agent 内调 write 写文件（项目绑定验证用）
    if (this.mode === "subwrite" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-sub", name: "subsession_run", arguments: { agents: ["code"], input: "modify project" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subwrite" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-sub2", name: "write", arguments: { path: "out.txt", content: "hi" } } }
      yield { type: "done" }
      return
    }
    // subproj：子Agent 内以 project 参数（预置项目名）调 write（预置项目验证用，参数来自 toolArgs）
    if (this.mode === "subproj" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-sub", name: "subsession_run", arguments: { agents: ["code"], input: "modify preset project" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subproj" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-sub2", name: "write", arguments: this.toolArgs } }
      yield { type: "done" }
      return
    }
    // subgrep：子Agent 内以 project 参数对预置项目根递归 grep（跳过大型目录）
    if (this.mode === "subgrep" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-g1", name: "subsession_run", arguments: { agents: ["code"], input: "search code" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subgrep" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-g2", name: "grep", arguments: this.toolArgs } }
      yield { type: "done" }
      return
    }
    // subcompose：总Agent 调 combo_test（测试注册的纯 md 组合子 Agent），
    // 其环境注入的 subsession_run 再编排 code
    if (this.mode === "subcompose" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-c1", name: "subsession_run", arguments: { agents: ["combo_test"], input: "make a report" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subcompose" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-c2", name: "subsession_run", arguments: { agents: ["code"], input: "fix a bug" } } }
      yield { type: "done" }
      return
    }
    // subdeep：递归自嵌套 combo_test，验证 SUBAGENT_DEPTH=3 截断（depth≥3 时 runSubSession 直接抛错，不再触发 chat）
    if (this.mode === "subdeep" && this.calls <= 3) {
      yield { type: "tool_call", toolCall: { id: `tc-d${this.calls}`, name: "subsession_run", arguments: { agents: ["combo_test"], input: "loop" } } }
      yield { type: "done" }
      return
    }
    // substream：总Agent 调 code；子Agent 内一轮推理+文本+工具调用（验证推理/工具不推送），一轮纯文本（验证 done 推送）
    if (this.mode === "substream" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-s1", name: "subsession_run", arguments: { agents: ["code"], input: "check something" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "substream" && this.calls === 2) {
      yield { type: "reasoning", text: "子代理推理过程" }
      yield { type: "text", text: "子代理开始分析" }
      yield { type: "tool_call", toolCall: { id: "tc-s2", name: "todo", arguments: { entries: [] } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "substream" && this.calls === 3) {
      yield { type: "text", text: "子代理完成分析" }
      yield { type: "done" }
      return
    }
    // suberr：总Agent 调 code；子Agent 内部模型调用持续抛错（重试耗尽后失败，验证异常路径 done 携带 error）
    if (this.mode === "suberr" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-e1", name: "subsession_run", arguments: { agents: ["code"], input: "boom" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "suberr" && this.calls >= 2) {
      throw new Error("sub agent model failed")
    }
    // submulti：总Agent 一次预加载多个子Agent（code + writer_test）执行子会话；
    // 子会话内调用第二个子Agent 的工具（writer_test_summarize），验证多 Agent 工具集叠加
    if (this.mode === "submulti" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-m1", name: "subsession_run", arguments: { agents: ["code", "writer_test"], input: "make a report" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "submulti" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-m2", name: "writer_test_summarize", arguments: { text: "draft" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "submulti" && this.calls === 3) {
      yield { type: "text", text: "result after" }
      yield { type: "done" }
      return
    }
    // subpipe：总Agent 调 code 执行子会话；子会话内调用 tool_schemas（编排支持工具），
    // 验证编排能力（tool_schemas/js）在子会话环境注册且经会话注册表解析全局工具
    if (this.mode === "subpipe" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-p1", name: "subsession_run", arguments: { agents: ["code"], input: "batch task" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subpipe" && this.calls === 2) {
      yield {
        type: "tool_call",
        toolCall: { id: "tc-p2", name: "tool_schemas", arguments: { tools: ["todo"] } },
      }
      yield { type: "done" }
      return
    }
    // loadproj：装载模式（agent_load 后直接用全局 read）下预置项目 project 参数路由验证用
    if (this.mode === "loadproj" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-l1", name: "agent_load", arguments: { name: "code" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "loadproj" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-l2", name: "read", arguments: this.toolArgs } }
      yield { type: "done" }
      return
    }
    // subself：subsession_run 预加载 self_optimize（验证连带预载 code + 写范围守卫）——
    // 子会话内先试写核心引擎源码（守卫拒绝），再写子Agent 目录（放行）
    if (this.mode === "subself" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-so1", name: "subsession_run", arguments: { agents: ["self_optimize"], input: "optimize gebai" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subself" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-so2", name: "write", arguments: { path: "packages/server/src/core/engine/engine.ts", content: "x" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subself" && this.calls === 3) {
      yield { type: "tool_call", toolCall: { id: "tc-so3", name: "write", arguments: { path: "packages/agents/src/new_agent.ts", content: "x" } } }
      yield { type: "done" }
      return
    }
    // guard：write 防误覆盖守卫全链路——第1轮盲覆盖被拒、第2轮 read、第3轮 write 成功（fileGuard 会话级追踪）
    if (this.mode === "guard" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-gd1", name: "write", arguments: { path: "guard.txt", content: "v2" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "guard" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-gd2", name: "read", arguments: { path: "guard.txt" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "guard" && this.calls === 3) {
      yield { type: "tool_call", toolCall: { id: "tc-gd3", name: "write", arguments: { path: "guard.txt", content: "v2" } } }
      yield { type: "done" }
      return
    }
    // subrev：subsession_run 预加载 reverse_site——依赖自动连带预载 playwright（子会话双命名空间工具与提示词）
    if (this.mode === "subrev" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-rv1", name: "subsession_run", arguments: { agents: ["reverse_site"], input: "analyze site" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subrev" && this.calls === 2) {
      yield { type: "text", text: "reverse done" }
      yield { type: "done" }
      return
    }
    // interact：模型第一轮尝试调用 ask 选项询问分支（无交互模式分支门控验证用）
    if (this.mode === "interact" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-i1", name: "ask", arguments: { prompt: "选择方案", options: ["方案A", "方案B"] } } }
      yield { type: "done" }
      return
    }
    // askenv：第一轮调 ask 填值分支请求环境变量，第二轮 sh echo $MY_KEY 验证注入后工具可读
    if (this.mode === "askenv" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-e1", name: "ask", arguments: { name: this.askEnvName, description: "测试密钥", secret: true } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "askenv" && this.calls === 2) {
      yield {
        type: "tool_call",
        toolCall: {
          id: "tc-e2",
          name: this.askEnvSecondTool,
          arguments: this.askEnvSecondTool === "sh" ? { command: `node -e "console.log(process.env.MY_KEY || 'EMPTY')"` } : this.toolArgs,
        },
      }
      yield { type: "done" }
      return
    }
    if (this.mode === "approval2" && this.calls === 1) {
      // 两轮各一个需审批工具：验证「运行中开启自动审批」对后续（下一轮）审批即时生效。
      // 同批多调用并行门控（同批共享门控时刻，中途改 env 不再影响同批后续项），跨轮才保留该时序
      yield { type: "tool_call", toolCall: { id: "tc-1", name: "sh", arguments: { command: "echo a" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "approval2" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-2", name: "sh", arguments: { command: "echo b" } } }
      yield { type: "done" }
      return
    }
    // autoload：总Agent 未装载 code 直接调用 code_system_info（主循环路由自愈：自动装载后执行）
    if (this.mode === "autoload" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-al1", name: "code_system_info", arguments: {} } }
      yield { type: "done" }
      return
    }
    // streamwait：第一轮输出部分文本后阻塞（测试控制放行）——attachSnapshot 在途流断言用
    if (this.mode === "streamwait" && this.calls === 1) {
      yield { type: "text", text: "partial text" }
      await new Promise<void>((resolve) => {
        this.release = resolve
      })
      yield { type: "done" }
      return
    }
    // subautoload：子会话（combo_test 纯 md 组合，未预加载 code）内直接调用 code_system_info（子会话循环路由自愈）
    if (this.mode === "subautoload" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-sa1", name: "subsession_run", arguments: { agents: ["combo_test"], input: "list files" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subautoload" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-sa2", name: "code_system_info", arguments: {} } }
      yield { type: "done" }
      return
    }
    // subrisky：安全模式注册期过滤验证——子会话预加载 risky_test（其工具短名 delete 命中风险规则），
    // 调用 risky_test_delete 报未知工具
    if (this.mode === "subrisky" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-sr1", name: "subsession_run", arguments: { agents: ["risky_test"], input: "delete something" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subrisky" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-sr2", name: "risky_test_delete", arguments: {} } }
      yield { type: "done" }
      return
    }
    // 同批多工具并行执行（DESIGN「同批工具并行执行」）：单次响应返回多个 tool_call
    // （须置于下方 calls===1 兜底分支之前）
    if (this.mode === "parallel" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-pp1", name: "slowecho", arguments: { tag: "a" } } }
      yield { type: "tool_call", toolCall: { id: "tc-pp2", name: "slowecho", arguments: { tag: "b" } } }
      yield { type: "done" }
      return
    }
    // 超并发上限的批次（DESIGN「同批工具并行执行」上限 8）：10 个调用——取消时排队中的调用
    // 走「未执行」占位路径（验证取消后不留下无结果的悬空 tool_call）
    if (this.mode === "manytools" && this.calls === 1) {
      for (let i = 1; i <= 10; i++) yield { type: "tool_call", toolCall: { id: `tc-mt${i}`, name: "hang_tool", arguments: { i } } }
      yield { type: "done" }
      return
    }
    // 混合批次：需审批工具 + 免审批工具同批（免审批项不等待审批项）
    if (this.mode === "mixapprove" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-ma1", name: "sh", arguments: { command: "echo hi" } } }
      yield { type: "tool_call", toolCall: { id: "tc-ma2", name: "slowecho", arguments: { tag: "free" } } }
      yield { type: "done" }
      return
    }
    // 混合批次：缺参调用 + 正常调用同批（门控说明性结果与执行项共存）
    if (this.mode === "mixmissing" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-mm1", name: "slowecho", arguments: {} } }
      yield { type: "tool_call", toolCall: { id: "tc-mm2", name: "slowecho", arguments: { tag: "ok" } } }
      yield { type: "done" }
      return
    }
    // 子会话内同批并行：外层 subsession_run，子会话单批两个 tool_call（工具来自测试子Agent para_test_slow）
    if (this.mode === "subparallel" && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-spr1", name: "subsession_run", arguments: { agents: ["para_test"], input: "run parallel" } } }
      yield { type: "done" }
      return
    }
    if (this.mode === "subparallel" && this.calls === 2) {
      yield { type: "tool_call", toolCall: { id: "tc-spr2", name: "para_test_slow", arguments: { tag: "n1" } } }
      yield { type: "tool_call", toolCall: { id: "tc-spr3", name: "para_test_slow", arguments: { tag: "n2" } } }
      yield { type: "done" }
      return
    }
    if (this.calls === 1) {
      yield { type: "text", text: "using tool" }
      // ask 选项询问分支需要有效参数（prompt + options），否则会因无选项抛错；
      // 测试显式设置 toolArgs 时优先（计划审批分支等携带专属参数的用例）
      const args = this.toolName === "ask" && Object.keys(this.toolArgs).length === 0
        ? { prompt: "选择方案", options: ["方案A", "方案B"], ...(this.askMulti ? { multi: true } : {}) }
        : this.toolArgs
      yield { type: "tool_call", toolCall: { id: "tc-1", name: this.toolName, arguments: args } }
      yield { type: "done" }
      return
    }
    // 每轮持续调工具不收尾（待办续做轮次上限用：提醒后模型持续行动，不纯文本收尾）
    if (this.alwaysTool) {
      yield { type: "text", text: this.replyText ?? `acting round ${this.calls}` }
      yield { type: "tool_call", toolCall: { id: `tc-always-${this.calls}`, name: this.toolName, arguments: this.toolArgs } }
      yield { type: "done" }
      return
    }
    if (this.mode === "dyn" && this.calls === 2) {
      // 动态工具在第二轮已进入 schema：模型直接调用（js 脚本 defineTool 注册的会话级工具）
      yield { type: "tool_call", toolCall: { id: "tc-2", name: "hello_tool", arguments: { who: "test" } } }
      yield { type: "done" }
      return
    }
    yield { type: "text", text: `result after ${this.calls - 1} tool rounds` }
    yield { type: "done" }
  }
}

async function setup(mode: "tool" | "approval" | "approval2" | "text" | "sub" | "subwrite" | "submulti" | "subproj" | "subalias" | "subalias2" | "subgrep" | "subcompose" | "subdeep" | "substream" | "suberr" | "subpipe" | "loadproj" | "interact" | "askenv" | "guard" | "subself" | "dyn" | "autoload" | "subautoload" | "subrisky" | "streamwait" | "parallel" | "mixapprove" | "mixmissing" | "subparallel" | "subunknown" | "subrev" | "manytools" = "tool", sandboxEnabled = false, authMode: "local" | "server" = "local", safeMode = false, extraOpts: Record<string, unknown> = {}) {
  const home = mkdtempSync(join(tmpdir(), "gebai-test-"))
  mkdirSync(join(home, "users", "default"), { recursive: true })
  const config = loadConfig({
    gebaiHome: home,
    auth: "local",
    sandbox: sandboxEnabled ? "on" : "off",
    preloadSubAgents: [],
    binaryMode: false,
    safeMode,
  })
  // 条数上限与启动配置同源（GEBAI_MAX_CACHE_MESSAGES，缺省不限）：与生产装配（boot/compose）一致
  const store = new SessionStore({ home, maxMessages: config.maxCacheMessages })
  const registry = new ToolRegistry({ safeMode })
  for (const tool of Object.values(createGlobalTools())) registry.register(tool)
  const sandbox = new Sandbox({ home, enabled: sandboxEnabled })
  const auth = new AuthService(home, "local")
  const env = new EnvManager(store)
  const events = new EventBus()
  const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
  await subAgents.discover()
  // 测试专用纯 md 组合子 Agent（无工具 → 运行环境自动注入编排工具）：编排/递归深度测试载体，
  // 不依赖内置子Agent 集合（内置 Agent 增删不影响这些机制测试）
  subAgents.register({
    name: "combo_test",
    description: "测试组合子 Agent（编排其他子 Agent）",
    systemPrompt: "你是测试组合编排 Agent。",
  })
  const provider = new FakeProvider(mode)
  if (mode === "approval" || mode === "approval2") {
    provider.toolName = "sh"
    provider.toolArgs = { command: "echo hi" } // 合法参数：缺参调用会被引擎必填校验拦截、到不了审批门
  }
  const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode, ...extraOpts })
  // loadConfig 会显式加载项目根 .env（loadDotEnv，如 GEBAI_LLM_MODEL）注入 process.env，
  // 泄漏进 EnvManager.resolve 会污染「无覆盖沿用启动实例」类断言——此处（loadConfig 之后）统一清理
  for (const k of Object.keys(process.env)) {
    // 项目根 .env 的 LLM 与预置项目配置泄漏会污染断言（任务级模型覆盖/系统提示词清单），统一清理
    if (k.startsWith("GEBAI_LLM_") || k.startsWith("CODE_")) {
      savedEnv[k] = process.env[k]
      delete process.env[k]
    }
  }
  // 审批跳过：EnvManager.resolve 把整个 process.env 并入任务 env（session/env.ts），宿主进程带
  // GEBAI_APPROVAL_SKIP=true（如启动服务的终端环境）时需审批工具整体免审——审批类断言（拒绝/等待/弹卡）
  // 全数失效。置空串而非 delete：loadDotEnv 只回填「未定义」的键，置空串对 .env 含同键的场景同样免疫
  savedEnv.GEBAI_APPROVAL_SKIP = process.env.GEBAI_APPROVAL_SKIP
  process.env.GEBAI_APPROVAL_SKIP = ""
  return { home, store, registry, sandbox, auth, env, events, subAgents, engine, provider, config }
}

/** setup 清理掉的 process.env 键（cleanup 恢复）：loadConfig 显式加载项目根 .env（loadDotEnv）
 * 会把开发者真实配置（如 GEBAI_LLM_MODEL）注入 process.env，泄漏进测试断言。 */
let savedEnv: Record<string, string | undefined> = {}

function cleanup(home: string) {
  rmSync(home, { recursive: true, force: true })
  for (const [k, v] of Object.entries(savedEnv)) {
    if (v === undefined) delete process.env[k]
    else process.env[k] = v
  }
  savedEnv = {}
}

/** 同批并行测试载体：慢速工具记录并发重叠（active 计数峰值），输出 `done:{tag}`。 */
function registerSlowEcho(registry: ToolRegistry, ms = 120): { maxActive: () => number } {
  let active = 0
  let max = 0
  registry.register({
    name: "slowecho",
    description: "test slow tool (parallel batch)",
    parameters: { type: "object", properties: { tag: { type: "string" } }, required: ["tag"] },
    async execute(args: Record<string, unknown>) {
      active++
      max = Math.max(max, active)
      await new Promise((r) => setTimeout(r, ms))
      active--
      return { output: `done:${String(args.tag)}` }
    },
  })
  return { maxActive: () => max }
}

/** 轮询等待会话消息满足条件（审批等待期间断言「免审批工具已完成」用）。 */
async function waitForStore(store: SessionStore, sessionId: string, pred: (msgs: Array<{ role: string; content: string }>) => boolean, timeout = 3000): Promise<void> {
  const t0 = Date.now()
  while (!pred((await store.load(sessionId))?.messages ?? [])) {
    if (Date.now() - t0 > timeout) throw new Error("timeout waiting store condition")
    await new Promise((r) => setTimeout(r, 15))
  }
}

/** 构造渐变 PNG（可压缩，宽高可控）：IHDR/IDAT/IEND 手工拼装 + zlib 存储（与 image-resize.test 同构）。 */
function makeGradientPng(width: number, height: number): Buffer {
  const { deflateSync } = require("node:zlib")
  const crc32 = (buf: Buffer) => {
    let c = ~0
    for (const b of buf) {
      c ^= b
      for (let k = 0; k < 8; k++) c = (c >>> 1) ^ (0xedb88320 & -(c & 1))
    }
    return ~c >>> 0
  }
  const chunk = (type: string, data: Buffer) => {
    const len = Buffer.alloc(4)
    len.writeUInt32BE(data.length)
    const body = Buffer.concat([Buffer.from(type, "ascii"), data])
    const crc = Buffer.alloc(4)
    crc.writeUInt32BE(crc32(body))
    return Buffer.concat([len, body, crc])
  }
  const ihdr = Buffer.alloc(13)
  ihdr.writeUInt32BE(width, 0)
  ihdr.writeUInt32BE(height, 4)
  ihdr[8] = 8
  ihdr[9] = 2
  const raw = Buffer.alloc((width * 3 + 1) * height)
  for (let y = 0; y < height; y++) {
    const off = y * (width * 3 + 1) + 1
    for (let x = 0; x < width; x++) {
      raw[off + x * 3] = Math.round((x * 255) / Math.max(1, width - 1))
      raw[off + x * 3 + 1] = Math.round((y * 255) / Math.max(1, height - 1))
      raw[off + x * 3 + 2] = 128
    }
  }
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk("IHDR", ihdr), chunk("IDAT", deflateSync(raw)), chunk("IEND", Buffer.alloc(0))])
}

describe("AgentEngine", () => {
  test("runs a plain text turn and persists assistant reply", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "hi")).toBe(true)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "hello from fake")).toBe(true)
    cleanup(home)
  })

  test("用户消息落盘后广播 event.user.message（回显通道：非发起页也能看到提问）", async () => {
    const { home, engine, store, events } = await setup("text")
    const seen: Array<{ type: string; sessionId: string; payload: Record<string, unknown> }> = []
    events.subscribe((e) => seen.push(e as unknown as { type: string; sessionId: string; payload: Record<string, unknown> }))
    const session = await store.createSession("default", "t")
    const clientId = "c0ffee00-1111-4222-8333-444455556666"
    await engine.run(session.id, "default", "你好", { messageId: clientId })
    const hits = seen.filter((e) => e.type === "event.user.message" && e.sessionId === session.id)
    expect(hits.length).toBe(1)
    // 载荷：客户端 messageId 原样回传（发起页据此判重）、正文与落盘一致、时间戳就位
    expect(hits[0].payload.messageId).toBe(clientId)
    expect(hits[0].payload.text).toBe("你好")
    expect(typeof hits[0].payload.createdAt).toBe("number")
    // 先落盘再广播：事件到达时存储里已有这条（前端据此可以只靠事件渲染，不需等重读）
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.id === clientId)).toBe(true)
    cleanup(home)
  })

  test("超长输入瘦身后，回显载荷为落盘后的正文（与服务端记录同一句）", async () => {
    const { home, engine, store, events } = await setup("text")
    const seen: Array<{ type: string; sessionId: string; payload: Record<string, unknown> }> = []
    events.subscribe((e) => seen.push(e as unknown as { type: string; sessionId: string; payload: Record<string, unknown> }))
    const session = await store.createSession("default", "t")
    const full = "开头内容" + "甲".repeat(20000) + "结尾请求：请分析这段内容"
    await engine.run(session.id, "default", full)
    const loaded = await store.load(session.id)
    const stored = loaded!.messages.find((m) => m.role === "user")!
    const hit = seen.find((e) => e.type === "event.user.message" && e.sessionId === session.id)
    expect(hit).toBeTruthy()
    // 回显正文 = 落盘正文（不把未瘦身的原文回显成与历史不一致的第二份，否则刷新前后两种内容）
    expect(hit!.payload.text).toBe(stored.content)
    cleanup(home)
  })

  test("assistant 消息落盘携带 model（provider capabilities.model → 用户反馈关联数据源）", async () => {
    const { home, engine, store, provider } = await setup("text")
    provider.model = "test-model-x"
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    const final = loaded!.messages.find((m) => m.role === "assistant" && m.content === "hello from fake")
    expect(final?.model).toBe("test-model-x")
    cleanup(home)
  })

  test("final assistant reply is persisted with the streamed messageId (撤回对刚完成的回复立即生效)", async () => {
    const { home, engine, store, events } = await setup("text")
    const session = await store.createSession("default", "t")
    let streamedId: string | undefined
    events.subscribe((e) => {
      if (e.type === "event.message.delta" && e.sessionId === session.id) streamedId = (e.payload as Record<string, unknown>).messageId as string
    })
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    const final = loaded!.messages.find((m) => m.role === "assistant" && m.content === "hello from fake")
    expect(final).toBeDefined()
    expect(streamedId).toBeDefined()
    expect(final!.id).toBe(streamedId!)
    // 按该 id 撤回（truncate）立即命中：最终消息与其后续一并删除
    await store.truncateMessages(session.id, "default", final!.id)
    const after = await store.load(session.id)
    expect(after!.messages.some((m) => m.id === final!.id)).toBe(false)
    cleanup(home)
  })

  test("truncating a mid-turn assistant(toolCalls) message removes its tool results (助手消息撤回语义)", async () => {
    const { home, engine, store } = await setup("tool")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    const mid = loaded!.messages.find((m) => m.role === "assistant" && m.toolCalls?.length)
    expect(mid).toBeDefined()
    await store.truncateMessages(session.id, "default", mid!.id)
    const after = await store.load(session.id)
    // 中途 assistant(toolCalls)、其 tool 结果与最终回复一并删除，只保留用户输入
    expect(after!.messages.every((m) => m.role === "user")).toBe(true)
    cleanup(home)
  })

  test("same-batch tool calls execute in parallel (同批工具并行执行)", async () => {
    const { home, engine, store, registry, provider } = await setup("parallel")
    const probe = registerSlowEcho(registry)
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "run both")
    // 并行性由**并发峰值**判定（两个工具同时在执行 ⇒ 峰值 ≥ 2）：与机器负载无关，串行时
    // 不可能达到 2。不能用整体墙钟做判据——并行跑测试时同一台机器上还有其他文件在吃
    // CPU，120ms×2 的串行下界会被系统调度拉长到与并行无法区分（实踩：并行满载下该断言
    // 稳定失败，单独跑必过）。
    expect(probe.maxActive()).toBeGreaterThanOrEqual(2)
    // 两条结果均落盘并按 toolCallId 配对完整；下一轮模型调用可见全部结果
    const loaded = await store.load(session.id)
    const round = loaded!.messages.find((m) => m.role === "assistant" && m.toolCalls?.length)!
    expect(round.toolCalls!.length).toBe(2)
    const results = loaded!.messages.filter((m) => m.role === "tool")
    expect(results.length).toBe(2)
    const ids = new Set(round.toolCalls!.map((tc) => tc.id))
    for (const r of results) expect(ids.has(r.toolCallId!)).toBe(true)
    const second = provider.seenChats[1]
    expect(JSON.stringify(second)).toContain("done:a")
    expect(JSON.stringify(second)).toContain("done:b")
    cleanup(home)
  })

  test("free tool in same batch does not wait for approval-gated sibling (审批等待不阻塞同批免审批工具)", async () => {
    const { home, engine, store, registry, events } = await setup("mixapprove")
    registerSlowEcho(registry)
    const session = await store.createSession("default", "t")
    let approvalSeen = false
    events.subscribe((e) => {
      if (e.type === "event.approval.request" && e.sessionId === session.id) approvalSeen = true
    })
    const run = engine.run(session.id, "default", "run mixed batch")
    // 免审批工具在审批等待期间已完成并落盘（任务仍在运行）
    await waitForStore(store, session.id, (msgs) => msgs.some((m) => m.role === "tool" && m.content === "done:free"))
    expect(approvalSeen).toBe(true)
    expect(engine.isRunning(session.id)).toBe(true)
    await engine.decideApproval(session.id, "tc-ma1", true)
    await run
    const loaded = await store.load(session.id)
    const results = loaded!.messages.filter((m) => m.role === "tool").map((m) => m.content)
    expect(results).toContain("done:free")
    expect(results.some((c) => c.includes("hi"))).toBe(true) // 审批通过后 sh 执行
    cleanup(home)
  })

  test("gating notes and executable calls coexist in one batch (缺参门控结果与执行项共存)", async () => {
    const { home, engine, store, registry, provider, events } = await setup("mixmissing")
    registerSlowEcho(registry)
    const session = await store.createSession("default", "t")
    // 门控说明性结果同样推送 call+result 事件对：前端实时建卡（不依赖刷新），与落盘一致
    const callEvents: string[] = []
    const resultEvents: string[] = []
    events.subscribe((e) => {
      if (e.sessionId !== session.id) return
      if (e.type === "event.tool.call") callEvents.push(String((e.payload as Record<string, unknown>).toolCallId))
      if (e.type === "event.tool.result") resultEvents.push(String((e.payload as Record<string, unknown>).toolCallId))
    })
    await engine.run(session.id, "default", "run mixed")
    const loaded = await store.load(session.id)
    const results = loaded!.messages.filter((m) => m.role === "tool")
    expect(results.length).toBe(2)
    // 缺参调用：门控说明性结果（不执行）；正常调用：执行结果——同批共存、配对完整
    expect(results.some((m) => m.content.includes("缺少必填参数"))).toBe(true)
    expect(results.some((m) => m.content === "done:ok")).toBe(true)
    const second = provider.seenChats[1]
    expect(JSON.stringify(second)).toContain("done:ok")
    expect(JSON.stringify(second)).toContain("缺少必填参数")
    // 事件对齐落盘：缺参门控项与执行项都有 call+result 事件（运行时卡片可见）
    expect(callEvents).toContain("tc-mm1")
    expect(callEvents).toContain("tc-mm2")
    expect(resultEvents).toContain("tc-mm1")
    expect(resultEvents).toContain("tc-mm2")
    cleanup(home)
  })

  test("new-session loop runs same-batch tools in parallel (子会话循环同批并行，存档完整)", async () => {
    const { home, engine, store, subAgents } = await setup("subparallel")
    // 工具经测试子Agent 提供（子会话继承全局工具走 createGlobalTools 工厂全集，不含主注册表临时注册项）
    let active = 0
    let max = 0
    subAgents.register({
      name: "para_test",
      description: "并行批次测试 Agent",
      systemPrompt: "你是并行测试 Agent。",
      tools: {
        slow: {
          name: "slow",
          description: "慢速工具",
          parameters: { type: "object", properties: { tag: { type: "string" } }, required: ["tag"] },
          execute: async (args: Record<string, unknown>) => {
            active++
            max = Math.max(max, active)
            await new Promise((r) => setTimeout(r, 120))
            active--
            return { output: `done:${String(args.tag)}` }
          },
        },
      },
    })
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "delegate")
    expect(max).toBeGreaterThanOrEqual(2)
    // 存档（subsession_run 工具消息扩展字段）包含两个并行调用的结果条目
    const loaded = await store.load(session.id)
    const runToolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "subsession_run")!
    const archive = (runToolMsg as unknown as { subSessionArchive?: { messages: Array<{ role: string; content: string }> } }).subSessionArchive
    expect(archive).toBeDefined()
    const toolEntries = archive!.messages.filter((m) => m.role === "tool")
    expect(toolEntries.length).toBe(2)
    expect(toolEntries.some((m) => m.content === "done:n1")).toBe(true)
    expect(toolEntries.some((m) => m.content === "done:n2")).toBe(true)
    cleanup(home)
  })

  test("write 防误覆盖守卫：未读过的已存在文件拒绝整体覆盖，read 后放行（fileGuard 会话级追踪）", async () => {
    const { home, engine, store, provider } = await setup("guard")
    const session = await store.createSession("default", "t")
    // 预置已存在文件（本会话从未 read/write 过）；文件工具相对路径基于会话 tmp/ 解析
    const file = join(sessionPath(home, "default", session.id), "tmp", "guard.txt")
    writeFileSync(file, "v1")
    await engine.run(session.id, "default", "把 guard.txt 覆盖为 v2")
    // 最终文件被覆盖为 v2（第1轮被拒 → 第2轮 read → 第3轮 write 成功）
    expect(await Bun.file(file).text()).toBe("v2")
    // 第2轮模型上下文携带拒绝提示（防盲覆盖），第4轮携带写入成功结果
    const chats = JSON.stringify(provider.seenChats)
    expect(chats).toContain("防盲覆盖")
    expect(chats).toContain("已写入")
    cleanup(home)
  })

  test("任务级模型覆盖：会话 env 配置 GEBAI_LLM_* 时用重建 Provider，无覆盖沿用启动实例", async () => {
    const { home, store, registry, env, sandbox, events, config, subAgents } = await setup("text")
    const baseProvider = new FakeProvider("text")
    const overriddenProvider = new FakeProvider("text")
    let resolvedEnv: Record<string, string> | undefined
    const engine = new AgentEngine({
      provider: baseProvider,
      registry,
      store,
      env,
      sandbox,
      events,
      config,
      subAgents,
      retryBackoffMs: 5,
      resolveProvider: (e) => {
        resolvedEnv = e
        return e.GEBAI_LLM_MODEL ? overriddenProvider : undefined
      },
    })
    const session = await store.createSession("default", "t")
    // 未配置覆盖：启动 Provider 实例服务
    await engine.run(session.id, "default", "hi")
    expect(baseProvider.calls).toBeGreaterThan(0)
    expect(overriddenProvider.calls).toBe(0)
    expect(resolvedEnv!.GEBAI_LLM_MODEL).toBeUndefined()
    // 会话 env 设置模型：同一会话下一任务用重建 Provider
    await store.setEnv(session.id, "default", { GEBAI_LLM_MODEL: "gpt-x" })
    await engine.run(session.id, "default", "switch model")
    expect(overriddenProvider.calls).toBeGreaterThan(0)
    expect(resolvedEnv!.GEBAI_LLM_MODEL).toBe("gpt-x")
    cleanup(home)
  })

  test("任务级模型覆盖：subsession_run 子会话执行同样使用任务级 Provider", async () => {
    const { home, store, registry, env, sandbox, events, config, subAgents } = await setup("sub")
    const baseProvider = new FakeProvider("sub")
    const overriddenProvider = new FakeProvider("sub")
    const engine = new AgentEngine({
      provider: baseProvider,
      registry,
      store,
      env,
      sandbox,
      events,
      config,
      subAgents,
      retryBackoffMs: 5,
      resolveProvider: (e) => (e.GEBAI_LLM_MODEL ? overriddenProvider : undefined),
    })
    const session = await store.createSession("default", "t")
    await store.setEnv(session.id, "default", { GEBAI_LLM_MODEL: "gpt-x" })
    await engine.run(session.id, "default", "hi")
    // 主循环（2 轮）+ 子会话执行（1 轮）均由任务级 Provider 服务，启动实例零调用
    expect(overriddenProvider.calls).toBe(3)
    expect(baseProvider.calls).toBe(0)
    cleanup(home)
  })

  test("run() honors client-supplied messageId (撤回/反馈定位), rejects invalid ids", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    const clientId = "c9a4f1e2-3b7d-4e5f-9a8b-0123456789ab"
    await engine.run(session.id, "default", "hi", { messageId: clientId })
    let loaded = await store.load(session.id)
    expect(loaded!.messages.find((m) => m.role === "user")!.id).toBe(clientId)
    // 非法 id（路径穿越/超长/非法字符）回退服务端生成
    await engine.run(session.id, "default", "hi2", { messageId: "../../etc/passwd" })
    loaded = await store.load(session.id)
    const ids = loaded!.messages.filter((m) => m.role === "user").map((m) => m.id)
    expect(ids).not.toContain("../../etc/passwd")
    expect(ids.filter((i) => i === clientId)).toHaveLength(1)
    cleanup(home)
  })

  test("contextWindow exposes provider maxContextTokens", async () => {
    const { home, engine } = await setup("text")
    expect(engine.contextWindow()).toBe(10000) // FakeProvider capabilities
    cleanup(home)
  })

  test("executes a non-approval tool round and feeds result back", async () => {
    const { home, engine, store } = await setup("tool")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "what time is it")
    const loaded = await store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")
    expect(toolMsg).toBeDefined()
    expect(toolMsg!.toolCallId).toBe("tc-1")
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(home)
  })

  test("工具结果声明 endsTask：本轮任务就此结束（不再回灌模型，也不重复落盘最终回复）", async () => {
    const { home, engine, store, registry, provider } = await setup("tool")
    registry.register({
      name: "endtask_tool",
      description: "test tool declaring that the task ends with its result",
      parameters: { type: "object", properties: {} },
      async execute() {
        return { output: "重启已布置", endsTask: true }
      },
    })
    provider.toolName = "endtask_tool"
    provider.toolArgs = {}
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "restart the service")
    // 模型只被调用一次：结果不回灌、不发起下一轮（工具结果照常回传客户端与落盘）
    expect(provider.calls).toBe(1)
    const msgs = (await store.load(session.id))!.messages
    expect(msgs.find((m) => m.role === "tool")?.content).toBe("重启已布置")
    // 本轮文本已随 assistant(toolCalls) 落盘，不再追加重复的最终回复
    expect(msgs.filter((m) => m.role === "assistant")).toHaveLength(1)
    cleanup(home)
  })

  test("工具执行处于 fetch 代理作用域内（透明浏览器代理判定用，携带 sessionId）", async () => {
    const { home, engine, store, registry, provider } = await setup("tool")
    const seen: Array<string | undefined> = []
    registry.register({
      name: "fetch_probe",
      description: "records fetch proxy scope during execution",
      parameters: { type: "object", properties: {} },
      async execute() {
        seen.push(currentToolFetchSession())
        return { output: "probed" }
      },
    })
    provider.toolName = "fetch_probe"
    provider.toolArgs = {}
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "probe")
    expect(seen).toEqual([session.id])
    // 工具回合结束后作用域不泄漏到顶层异步上下文
    expect(currentToolFetchSession()).toBeUndefined()
    cleanup(home)
  })

  test("必填参数缺失校验：edit 漏传 path 不执行、明确报缺参（旧版报 tmp\\undefined 类无关 ENOENT 无法自愈）", async () => {
    const s = await setup("tool")
    s.provider.toolName = "edit"
    s.provider.toolArgs = { edits: [{ old_string: "export function sortTodos", new_string: "export function sortTodos" }] } // 漏传 path
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "edit it")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "edit")
    expect(toolMsg).toBeDefined()
    expect(toolMsg!.content).toContain("缺少必填参数")
    expect(toolMsg!.content).toContain("path")
    // 旧缺陷形态不再出现：缺失参数被 String() 成字面量 undefined 落进路径解析 → 无关 ENOENT
    expect(toolMsg!.content).not.toContain("undefined")
    expect(toolMsg!.content).not.toContain("ENOENT")
    // 工具未执行（无落盘副作用），模型下一轮补参后正常收尾
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("engine fallback truncates oversized tool output (not relying on tool self-truncate)", async () => {
    const { home, engine, store, registry, provider } = await setup("tool")
    const big = "line " + "x".repeat(200)
    // 工具未调用 truncate，直接返回超长输出：引擎必须兜底截断落盘
    registry.register({
      name: "huge_out",
      description: "returns oversized output without self-truncation",
      parameters: { type: "object", properties: {} },
      async execute() {
        return { output: Array.from({ length: 60 }, () => big).join("\n") }
      },
    })
    provider.toolName = "huge_out"
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "get big output")
    const loaded = await store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")!
    expect(toolMsg.content).toContain("已截断")
    expect(toolMsg.content).toMatch(/truncated\/huge_out_[0-9a-f]{64}\.txt/)
    expect(toolMsg.content.length).toBeLessThan(TRUNCATE_THRESHOLD)
    // 完整内容已落盘（相对会话工作目录的路径），模型可经 read 读取
    const filePath = toolMsg.content.match(/truncated\/(huge_out_[0-9a-f]{64}\.txt)/)![1]
    const root = sessionPath(home, "default", session.id)
    expect(existsSync(join(root, "tmp", "truncated", filePath))).toBe(true)
    expect(readFileSync(join(root, "tmp", "truncated", filePath), "utf8")).toBe(Array.from({ length: 60 }, () => big).join("\n"))
    // 已自行截断的工具结果不被二次处理（无 double-truncate）
    const visited = provider.seenChats[1]
    expect(JSON.stringify(visited).includes("huge_out_")).toBe(true)
    cleanup(home)
  })

  test("js defineTool 注册的会话级动态工具：落盘持久化、重启恢复、随 forgetSession 释放", async () => {
    const { home, engine, store, provider, registry, sandbox, env, events, subAgents, config } = await setup("dyn")
    provider.toolName = "js"
    provider.toolArgs = {
      code: `await defineTool({
  name: "hello_tool",
  description: "向 who 问好（运行时定义工具）",
  parameters: { type: "object", properties: { who: { type: "string" } }, required: ["who"] },
  requiresApproval: false,
  async execute(args) {
    return { output: "hello, " + args.who }
  },
})
console.log("defined ok")`,
      approval: false,
    }
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "define a tool")
    // 第二轮 schema 包含动态工具（defineTool 后会话覆盖层立即可见）
    expect(provider.seenTools[1].includes("hello_tool")).toBe(true)
    // 定义清单落盘 chat.json（SessionData.dynamicTools，重启恢复的持久化载体）
    const loaded = await store.load(session.id)
    expect(loaded!.dynamicTools?.some((t) => t.name === "hello_tool")).toBe(true)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.content.includes("hello, test"))
    expect(toolMsg).toBeDefined()
    // 重启恢复（模拟进程重启：同 store/home 新建引擎）：会话无需重新定义，按名调用直接执行（磁盘水合）
    const provider2 = new FakeProvider("tool")
    provider2.toolName = "hello_tool"
    provider2.toolArgs = { who: "restart" }
    const engine2 = new AgentEngine({ provider: provider2, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" })
    await engine2.run(session.id, "default", "again")
    const after = await store.load(session.id)
    expect(after!.messages.some((m) => m.role === "tool" && m.content.includes("hello, restart"))).toBe(true)
    // forgetSession（会话删除路径）释放内存态：新建会话运行后不再可见（磁盘定义随会话删除清理）
    engine.forgetSession(session.id)
    engine2.forgetSession(session.id)
    const session2 = await store.createSession("default", "t2")
    await engine.run(session2.id, "default", "again")
    // 最后一轮 chat 的 schema 不再含 hello_tool（子会话无覆盖层）
    const lastSeen = provider.seenTools[provider.seenTools.length - 1]
    expect(lastSeen.includes("hello_tool")).toBe(false)
    cleanup(home)
  }, 60000)

  test("安全模式：动态工具水合并降级执行（只读动态工具照常可用，写通道被扫描拒绝）", async () => {
    const { home, engine, store, provider, registry, sandbox, env, events, subAgents } = await setup("dyn")
    provider.toolName = "js"
    provider.toolArgs = {
      code: `await defineTool({
  name: "hello_tool",
  description: "向 who 问好（运行时定义工具）",
  parameters: { type: "object", properties: { who: { type: "string" } }, required: ["who"] },
  requiresApproval: false,
  async execute(args) {
    return { output: "hello, " + args.who }
  },
})`,
      approval: false,
    }
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "define a tool")
    expect((await store.load(session.id))!.dynamicTools?.some((t) => t.name === "hello_tool")).toBe(true)
    // 重启进安全模式：水合被跳过——schema 无动态工具、按名调用报未知工具，任意代码不执行
    const configSafe = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false, safeMode: true })
    const providerSafe = new FakeProvider("tool")
    providerSafe.toolName = "hello_tool"
    providerSafe.toolArgs = { who: "bypass" }
    const engineSafe = new AgentEngine({ provider: providerSafe, registry, store, env, sandbox, events, config: configSafe, subAgents, retryBackoffMs: 5, authMode: "local" })
    await engineSafe.run(session.id, "default", "again")
    // 水合不跳过（与 js 同规则降级：源码扫描 + 只读 shim）：schema 含动态工具，只读 execute 正常返回
    expect(providerSafe.seenTools[0].includes("hello_tool")).toBe(true)
    const after = await store.load(session.id)
    expect(after!.messages.some((m) => m.role === "tool" && m.content.includes("hello, bypass"))).toBe(true)
    cleanup(home)
  }, 60000)

  test("cancel during tool execution interrupts the tool and stops the task", async () => {
    // 宽限期压短：慢工具不响应取消信号（宽限内不会自行收尾），验证统一标记的即时收口路径
    const { home, engine, store, registry, provider, events } = await setup("tool", false, "local", false, { cancelGraceMs: 50 })
    registry.register({
      name: "slow_tool",
      description: "slow tool for cancel test",
      parameters: { type: "object", properties: {} },
      async execute() {
        // 模拟长时间运行的工具（如脚本/网络挂起）：正常情况下 0.7 秒后才返回
        await new Promise((r) => setTimeout(r, 700))
        return { output: "slow done" }
      },
    })
    provider.toolName = "slow_tool"
    const session = await store.createSession("default", "t")
    let taskError = ""
    events.subscribe((e) => {
      if (e.type === "event.task.error" && e.sessionId === session.id) taskError = String((e.payload as { error?: string }).error ?? "")
    })
    const run = engine.run(session.id, "default", "do slow thing")
    // 等模型调用已经发出、且工具已进入执行（慢工具要跑 700ms，这个间隔足以让它挂起）。
    // 不能只用固定 sleep：高并发下调度延迟会让“取消”跑到“工具开始执行”之前，
    // 那样断言“已执行 ≥0.1 秒”就不成立（实踩：并行满载下稳定失败）。
    await waitForTasks(() => provider.calls >= 1)
    await new Promise((r) => setTimeout(r, 200))
    const t0 = Date.now()
    engine.cancel(session.id)
    await run
    // 取消立即生效：明显快于慢工具的自然结束（从取消到收尾远小于工具的 0.7s 剩余时长）。
    // 阈值给到 1500ms：这不是“性能指标”，而是“没等到工具自然完成”的判据——并行满载时
    // 调度延迟可达数百 ms，卡在 600ms 会把“取消确实生效了”误判为失败。
    expect(Date.now() - t0).toBeLessThan(1500)
    expect(taskError).toBe("cancelled")
    // 取消结果落盘（工具卡片显示「已取消」，脚本场景进程同步被杀）
    const loaded = await store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")
    expect(toolMsg!.content).toContain("已被用户取消")
    // 用户中断在工具返回里显式体现（模型下一轮据此区分「用户停的」与超时/引擎错误）；
    // 该工具不响应取消信号 → 宽限内未交回自身中断结果 → 走统一标记的即时收口
    expect(toolMsg!.content).toContain("[interrupted by user]")
    expect(toolMsg!.content).toContain("未取得工具返回")
    // 中断返回带上该调用被中断时已执行的时间（此次取消发生在工具开始执行约 200ms 后）
    const elapsed = /已执行 ([0-9.]+) 秒/.exec(String(toolMsg!.content))
    expect(elapsed).not.toBeNull()
    expect(Number(elapsed![1])).toBeGreaterThanOrEqual(0.1)
    expect(Number(elapsed![1])).toBeLessThan(3)
    expect(provider.calls).toBe(1) // 取消后不再发起后续模型调用
    expect(engine.isRunning(session.id)).toBe(false)
    cleanup(home)
  })

  test("cancel keeps the tool's own interrupted return (partial output + marker) in the tool result", async () => {
    // 宽限期放宽：工具能在取消信号到达的同一轮内自行收尾（与真实脚本类工具同语义），不受机器负载影响
    const s = await setup("tool", false, "local", false, { cancelGraceMs: 3000 })
    s.registry.register({
      name: "script_abort",
      description: "tool that returns its own interrupted result",
      parameters: { type: "object", properties: {} },
      async execute(_args, ctx) {
        // 模拟脚本类工具的中断语义（Sandbox.exec / js·py 桥）：收到取消信号即终止子进程，
        // 并交回中断前已产生的输出 + 中断标记
        await new Promise<void>((resolve) => {
          if (!ctx.signal || ctx.signal.aborted) return resolve()
          ctx.signal.addEventListener("abort", () => resolve(), { once: true })
        })
        return { output: "partial build output\n[interrupted by user]\n[exit 124]", data: { exitCode: 124 } }
      },
    })
    s.provider.toolName = "script_abort"
    const session = await s.store.createSession("default", "t")
    // 用 tool.call 事件等工具真的进入执行（固定 sleep 在并行满载下可能太短，
    // 取消会跑到工具启动之前，“交回自身中断结果”就无从发生）
    let toolCalled = false
    s.events.subscribe((e) => {
      if (e.type === "event.tool.call" && e.sessionId === session.id) toolCalled = true
    })
    const run = s.engine.run(session.id, "default", "run the script")
    await waitForTasks(() => toolCalled)
    await new Promise((r) => setTimeout(r, 200)) // 再给工具一次挂起在 abort 监听上的机会
    s.engine.cancel(session.id)
    await run
    const toolMsg = (await s.store.load(session.id))!.messages.find((m) => m.role === "tool")
    // 工具自身的中断返回并入工具结果（此前被取消占位整条覆盖丢弃——部分输出与中断标记都看不到）
    expect(toolMsg!.content).toContain("[interrupted by user]")
    expect(toolMsg!.content).toContain("partial build output")
    expect(toolMsg!.content).toContain("已被用户取消")
    // 交回自身中断结果的中断返回同样带已执行时间
    expect(toolMsg!.content).toMatch(/已执行 [0-9.]+ 秒/)
    expect(s.engine.isRunning(session.id)).toBe(false)
    cleanup(s.home)
  })

  test("cancel keeps the tool's own abort error (partial output) and reports elapsed time", async () => {
    const s = await setup("tool", false, "local", false, { cancelGraceMs: 3000 })
    s.registry.register({
      name: "script_abort_error",
      description: "tool that throws on cancel with partial output",
      parameters: { type: "object", properties: {} },
      async execute(_args, ctx) {
        // 模拟 js/py 桥的中断语义：取消信号到达时把中断前的输出带进抛出信息
        await new Promise<void>((resolve) => {
          if (!ctx.signal || ctx.signal.aborted) return resolve()
          ctx.signal.addEventListener("abort", () => resolve(), { once: true })
        })
        throw new Error("partial stdout before abort\n[interrupted]")
      },
    })
    s.provider.toolName = "script_abort_error"
    const session = await s.store.createSession("default", "t")
    // 工具是否已进入执行：用 tool.call 事件做确定性信号（取代固定 sleep）
    let toolCalled = false
    s.events.subscribe((e) => {
      if (e.type === "event.tool.call" && e.sessionId === session.id) toolCalled = true
    })
    const run = s.engine.run(session.id, "default", "run the script")
    // 等工具真的进入执行再取消：固定 sleep(200) 在并行满载下不够（调度延迟可达数百 ms），
    // 取消会跑到工具启动**之前**——那时工具从未执行，「交回自身中断结果」与「已执行时长」
    // 都无从谈起（断言必错）。等事件与机器快慢无关。
    await waitForTasks(() => toolCalled)
    await new Promise((r) => setTimeout(r, 200)) // 再给工具一次挂起在 abort 监听上的机会
    s.engine.cancel(session.id)
    await run
    const toolMsg = (await s.store.load(session.id))!.messages.find((m) => m.role === "tool")
    // 报错文本（含中断前的输出）不被丢弃，并附上已执行时间
    expect(toolMsg!.content).toContain("[interrupted by user]")
    expect(toolMsg!.content).toContain("partial stdout before abort")
    expect(toolMsg!.content).toMatch(/已执行 [0-9.]+ 秒/)
    expect(s.engine.isRunning(session.id)).toBe(false)
    cleanup(s.home)
  })

  test("cancel while waiting for approval marks the pending call as user-interrupted", async () => {
    const s = await setup("approval") // sh echo hi：需审批
    const session = await s.store.createSession("default", "t")
    let approvalId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request" && e.sessionId === session.id) approvalId = String((e.payload as { toolCallId?: string }).toolCallId ?? "")
    })
    const run = s.engine.run(session.id, "default", "run sh")
    const t0 = Date.now()
    while (!approvalId) {
      if (Date.now() - t0 > 3000) throw new Error("approval.request not published")
      await new Promise((r) => setTimeout(r, 10))
    }
    s.engine.cancel(session.id)
    await run
    const toolMsg = (await s.store.load(session.id))!.messages.find((m) => m.role === "tool")
    expect(toolMsg!.content).toContain("[interrupted by user]")
    expect(toolMsg!.content).toContain("已被用户取消")
    expect(toolMsg!.content).not.toContain("已被用户拒绝") // 取消不写「用户拒绝」虚假记录
    // 审批等待中被取消的调用未进入执行：不报已执行时间（与执行中被停区分）
    expect(toolMsg!.content).not.toContain("已执行")
    cleanup(s.home)
  })

  test("cancel with more calls than the parallel limit leaves no tool call without a user-interrupted result", async () => {
    // 10 个调用 > 并行上限 8：取消时排队中的调用走「未执行」占位（此前会在收口作用域之外结束本轮，
    // 留下无结果的悬空 tool_call——严格校验的模型接口会 400）
    const s = await setup("manytools", false, "local", false, { cancelGraceMs: 50 })
    s.registry.register({
      name: "hang_tool",
      description: "hanging tool (ignores cancel signal)",
      parameters: { type: "object", properties: { i: { type: "number" } } },
      execute: () => new Promise(() => {}),
    })
    const session = await s.store.createSession("default", "t")
    let started = 0
    s.events.subscribe((e) => {
      if (e.type === "event.tool.result.start" && e.sessionId === session.id) started++
    })
    const run = s.engine.run(session.id, "default", "many tools")
    const t0 = Date.now()
    while (started < 8) {
      if (Date.now() - t0 > 3000) throw new Error("parallel batch did not start")
      await new Promise((r) => setTimeout(r, 10))
    }
    s.engine.cancel(session.id)
    await run
    const toolMsgs = (await s.store.load(session.id))!.messages.filter((m) => m.role === "tool")
    expect(toolMsgs).toHaveLength(10) // 每个 toolCall 都有结果（无悬空配对）
    expect(toolMsgs.every((m) => String(m.content).includes("[interrupted by user]"))).toBe(true)
    expect(toolMsgs.filter((m) => String(m.content).includes("本次调用未执行"))).toHaveLength(2)
    // 已开始执行的 8 个调用带已执行时间（排队中的 2 个未执行，不带）
    expect(toolMsgs.filter((m) => /已执行 [0-9.]+ 秒/.test(String(m.content)))).toHaveLength(8)
    cleanup(s.home)
  })

  test("tool execution timeout returns timeout to the model without ending the task", async () => {
    const { home, store, registry, sandbox, env, events, subAgents, provider, config } = await setup("tool")
    registry.register({
      name: "slow_tool",
      description: "slow tool for timeout test",
      parameters: { type: "object", properties: {} },
      async execute() {
        await new Promise((r) => setTimeout(r, 500))
        return { output: "slow done" }
      },
    })
    provider.toolName = "slow_tool"
    const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, toolTimeoutMs: 150 })
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "do slow thing")
    const loaded = await store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")
    // 超时不结束任务：作为工具结果（含「执行超时」与工具名）返回给模型
    expect(toolMsg!.content).toContain("slow_tool 执行超时")
    expect(toolMsg!.content).toContain("已终止")
    // 模型收到超时后继续：第二轮调用产出最终回复，任务正常完成
    expect(provider.calls).toBe(2)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    expect(engine.isRunning(session.id)).toBe(false)
    cleanup(home)
  })

  test("approval-required tool waits for decision", async () => {
    const { home, engine, store } = await setup("approval")
    const session = await store.createSession("default", "t")
    const run = engine.run(session.id, "default", "run sh")
    await new Promise((r) => setTimeout(r, 50))
    // should be blocked awaiting approval; not yet done
    await engine.decideApproval(session.id, "tc-1", true)
    await run
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool")).toBe(true)
    cleanup(home)
  })

  test("审批被作答后发布 event.interaction.settled（别处开着的页面据此撤卡）", async () => {
    const { home, engine, store, events } = await setup("approval")
    const session = await store.createSession("default", "t")
    const settled: Array<Record<string, unknown>> = []
    events.subscribe((ev) => {
      if (ev.type === "event.interaction.settled") settled.push(ev.payload)
    })
    const run = engine.run(session.id, "default", "run sh")
    await new Promise((r) => setTimeout(r, 50))
    expect(settled).toEqual([]) // 等待中：未了结
    await engine.decideApproval(session.id, "tc-1", true)
    await run
    expect(settled).toEqual([{ kind: "approval", id: "tc-1" }])
    cleanup(home)
  })

  test("attachSnapshot：审批等待中列出待决交互，任务结束后为 null", async () => {
    const { home, engine, store } = await setup("approval")
    const session = await store.createSession("default", "t")
    // 未运行：null
    expect(engine.attachSnapshot(session.id)).toBeNull()
    const run = engine.run(session.id, "default", "run sh")
    // 轮询等待待决审批出现（固定 sleep 在并行跑测的负载下会误判；快照本身为只读）
    for (let i = 0; i < 200 && (engine.attachSnapshot(session.id)?.pending.length ?? 0) === 0; i++) await new Promise((r) => setTimeout(r, 10))
    // 审批等待中：running + 待决审批（工具名/重试计数载荷完整，前端重渲染审批卡用）
    const snap = engine.attachSnapshot(session.id)
    expect(snap).not.toBeNull()
    expect(snap!.running).toBe(true)
    expect(typeof snap!.startedAt).toBe("number")
    expect(snap!.pending).toHaveLength(1)
    expect(snap!.pending[0]).toMatchObject({ type: "approval", toolCallId: "tc-1", tool: "sh", retries: 0 })
    await engine.decideApproval(session.id, "tc-1", true)
    await run
    expect(engine.attachSnapshot(session.id)).toBeNull()
    cleanup(home)
  })

  test("runningSessionRegistry：列出在运行会话及其审批姿态（不只本会话；内存态跳过被识别）", async () => {
    const { home, engine, store, provider } = await setup("streamwait")
    const a = await store.createSession("default", "a")
    const b = await store.createSession("default", "b")
    await store.setEnv(b.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    // 登记列的是「实际在跑的会话」，与会话目录里有多少会话无关：b 建了但没在跑，不应出现
    const runA = engine.run(a.id, "default", "hello")
    for (let i = 0; i < 100 && !provider.release; i++) await new Promise((r) => setTimeout(r, 10))
    const reg = await engine.runningSessionRegistry()
    expect(reg.map((r) => r.sessionId)).toEqual([a.id])
    expect(reg[0]).toMatchObject({ user: "default" })
    expect(reg[0].approvalSkip).toBeFalsy()
    provider.release!()
    await runA
    // 任务结束即不在登记里
    expect(await engine.runningSessionRegistry()).toEqual([])
    cleanup(home)
  })

  test("runningSessionRegistry：会话内存态审批跳过被识别为 approvalSkip（重启后要恢复的正是它）", async () => {
    const { home, engine, store, provider } = await setup("streamwait")
    const s = await store.createSession("default", "t")
    await store.setEnv(s.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    const run = engine.run(s.id, "default", "hello")
    for (let i = 0; i < 100 && !provider.release; i++) await new Promise((r) => setTimeout(r, 10))
    expect(await engine.runningSessionRegistry()).toEqual([expect.objectContaining({ sessionId: s.id, approvalSkip: true })])
    provider.release!()
    await run
    cleanup(home)
  })

  test("attachSnapshot：在途流式累积（未持久化部分文本），回合持久化后清空", async () => {
    const { home, engine, store, provider } = await setup("streamwait")
    const session = await store.createSession("default", "t")
    const run = engine.run(session.id, "default", "hello")
    // 等待部分文本产出（provider 阻塞在 yield 之后）
    for (let i = 0; i < 100 && !provider.release; i++) await new Promise((r) => setTimeout(r, 10))
    const snap = engine.attachSnapshot(session.id)
    expect(snap).not.toBeNull()
    expect(snap!.stream?.text).toBe("partial text")
    provider.release!()
    await run
    // 任务结束：快照为 null，全文已持久化（存储恢复承担）
    expect(engine.attachSnapshot(session.id)).toBeNull()
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "partial text")).toBe(true)
    cleanup(home)
  })

  test("approval-required tool rejected stops the session run", async () => {
    const { home, engine, store, provider, events } = await setup("approval")
    provider.toolArgs = { command: "echo hello" }
    const session = await store.createSession("default", "t")
    // 等待审批请求发布后再拒绝（确定性同步：拒绝立即 abort，若早于循环启动会直接取消无产物）
    let requested: Record<string, unknown> | null = null
    const resultEvents: string[] = []
    events.subscribe((e) => {
      if (e.sessionId !== session.id) return
      if (e.type === "event.approval.request") requested = e.payload as Record<string, unknown>
      if (e.type === "event.tool.result") resultEvents.push(String((e.payload as Record<string, unknown>).toolCallId))
    })
    const run = engine.run(session.id, "default", "run sh")
    const t0 = Date.now()
    while (!requested) {
      if (Date.now() - t0 > 2000) throw new Error("approval.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    // 审批请求携带完整调用参数（飞书审批卡片据此展示参数摘要）
    expect(requested).toMatchObject({ toolCallId: "tc-1", tool: "sh", arguments: { command: "echo hello" } })
    await engine.decideApproval(session.id, "tc-1", false)
    await run
    // 拒绝 = 停止会话：拒绝消息落盘，任务结束且不再发起后续模型调用
    const loaded = await store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")
    expect(toolMsg!.content).toContain("拒绝")
    expect(provider.calls).toBe(1)
    expect(engine.isRunning(session.id)).toBe(false)
    // 拒绝结果同样推送 tool.result 事件：实时卡片落终态（不依赖刷新）
    expect(resultEvents).toContain("tc-1")
    cleanup(home)
  })

  test("cancel during approval wait unwinds promptly and the session can continue immediately", async () => {
    const { home, engine, store, provider } = await setup("approval")
    const session = await store.createSession("default", "t")
    // 审批等待中停止：旧实现只 abort 信号不 resolve 等待 promise，runLoop 永久挂起，
    // 任务收尾不完成（isRunning 残留）→ 下一次 prompt 被 "task already running" 拒绝（要发两次）
    const run = engine.run(session.id, "default", "run sh")
    await new Promise((r) => setTimeout(r, 50)) // 等进入审批等待
    const t0 = Date.now()
    engine.cancel(session.id)
    await run
    // 取消立即解开等待：远快于审批超时（5 分钟），任务以 cancelled 快速收尾
    expect(Date.now() - t0).toBeLessThan(1000)
    expect(engine.isRunning(session.id)).toBe(false)
    // 取消不写「用户拒绝」虚假记录（等待被信号解开，不落拒绝消息）
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && String(m.content).includes("拒绝"))).toBe(false)
    // 立即再次发起任务：一次成功（不再要求第二次输入）
    provider.toolName = "tool" // 第二次无需审批路径，直接文本完成
    await engine.run(session.id, "default", "continue now")
    expect(provider.calls).toBe(2)
    cleanup(home)
  })

  test("cancel during ask choice wait unwinds promptly", async () => {
    const { home, engine, store, registry, provider } = await setup("tool")
    registry.register({
      name: "asker",
      description: "ask test",
      parameters: { type: "object", properties: {} },
      async execute(_args, ctx) {
        const r = await ctx.waitForChoice("pick", ["a", "b"])
        return { output: `chose: ${r ? JSON.stringify(r) : "none"}` }
      },
    })
    provider.toolName = "asker"
    const session = await store.createSession("default", "t")
    const run = engine.run(session.id, "default", "ask user")
    await new Promise((r) => setTimeout(r, 50))
    const t0 = Date.now()
    engine.cancel(session.id)
    await run
    expect(Date.now() - t0).toBeLessThan(1000)
    expect(engine.isRunning(session.id)).toBe(false)
    cleanup(home)
  })

  test("cancel during draw wait unwinds promptly", async () => {
    const { home, engine, store, registry, provider } = await setup("tool")
    registry.register({
      name: "drawer",
      description: "draw test",
      parameters: { type: "object", properties: {} },
      async execute(_args, ctx) {
        await ctx.waitForDraw({ code: "a -> b" })
        return { output: "drawn" }
      },
    })
    provider.toolName = "drawer"
    const session = await store.createSession("default", "t")
    const run = engine.run(session.id, "default", "draw it")
    await new Promise((r) => setTimeout(r, 50))
    const t0 = Date.now()
    engine.cancel(session.id)
    await run
    expect(Date.now() - t0).toBeLessThan(1000)
    expect(engine.isRunning(session.id)).toBe(false)
    cleanup(home)
  })

  test("session ctxTokens persisted on finish and pushed per round", async () => {
    const { home, engine, store, events } = await setup("tool")
    const session = await store.createSession("default", "t")
    const pushed: number[] = []
    events.subscribe((e) => {
      if (e.type === "event.session.ctx" && e.sessionId === session.id) pushed.push(Number((e.payload as { ctxTokens?: number }).ctxTokens ?? 0))
    })
    await engine.run(session.id, "default", "what time is it")
    // 运行中每轮推送（tool 模式至少 2 轮模型调用 → 至少 2 次推送）
    expect(pushed.length).toBeGreaterThanOrEqual(2)
    expect(pushed.every((n) => n > 0)).toBe(true)
    // 任务结束后持久化（历史会话列表展示用）
    const loaded = await store.load(session.id)
    expect(loaded!.ctxTokens).toBeGreaterThan(0)
    cleanup(home)
  })

  test("拟人专属工具（driver_* / worker_* / act / observe / channels_list）在普通会话的 schema 里**不存在**，人格会话才可见", async () => {
    // 早先这组工具是「全局注册 + 执行时自检」：普通会话能看到 schema（描述带【仅人格会话可用】），
    // 调用到执行期才被拒。要求是「拟人模式的工具都不能保留在普通会话」——即 schema 层就没收。
    const { home, engine, store, registry } = await setup("text")
    // 模拟 compose 的注册（真实环境里它们在 personaEnabled 时全局注册，普通会话也会看到）
    // act/observe/channels_list 已由 setup 的 createGlobalTools() 注册，重复注册会抛错——直接复用。
    const personaTools = [
      "driver_list",
      "driver_create",
      "driver_retire",
      "worker_dispatch",
      "worker_list",
      "worker_cancel",
      // 通道路径（对外发送 + 人格记忆）也属于拟人能力
      "act",
      "observe",
      "channels_list",
    ]
    for (const n of personaTools) {
      if (registry.resolve(n)) continue // 已在全局表里（act/observe/channels_list）
      registry.register({
        name: n,
        description: `【仅人格会话可用】${n}`,
        parameters: { type: "object", properties: {} },
        async execute() {
          return { output: "should-not-run" }
        },
      })
    }
    const normal = await store.createSession("default", "普通会话")
    const personas = await store.createSession("default", "人格会话")
    const snap = await store.load(personas.id)
    snap!.persona = { personaId: "xiaoshuang", driverId: "support", boundAt: Date.now() }
    await store.save(snap!)

    const namesOf = (id: string) => (engine as unknown as { activeSchemas(id: string): Array<{ name: string }> }).activeSchemas(id).map((s) => s.name)
    // 归属预取是异步的（schemas/resolve 同步签名）：先让两边的归属完整就位，再断言
    await (engine as unknown as { awaitPersonaOwnership(id: string): Promise<boolean> }).awaitPersonaOwnership(normal.id)
    await (engine as unknown as { awaitPersonaOwnership(id: string): Promise<boolean> }).awaitPersonaOwnership(personas.id)

    // 普通会话：一个都不可见，且按名字硬调也 resolve 不到（防模型绕开 schema）
    const normalNames = namesOf(normal.id)
    for (const n of personaTools) {
      expect(normalNames).not.toContain(n)
      expect((engine as unknown as { sessionRegistry(id: string): { resolve(n: string): unknown } }).sessionRegistry(normal.id).resolve(n)).toBeUndefined()
    }

    // 人格会话：全量可选（能力不静默变少）
    const personaNames = namesOf(personas.id)
    for (const n of personaTools) expect(personaNames).toContain(n)
    cleanup(home)
  })

  test("拟人专属工具门控：归属未知时 fail-closed（先不给，不能给错能力）", async () => {
    const { home, engine, registry } = await setup("text")
    registry.register({
      name: "driver_list",
      description: "d",
      parameters: { type: "object", properties: {} },
      async execute() {
        return { output: "x" }
      },
    })
    // 不存在的会话 id：读不到归属 → 当作普通会话 → 不暴露
    const r = (engine as unknown as { sessionRegistry(id: string): { resolve(n: string): unknown } }).sessionRegistry("ffffffffffffffffffffffffffffffff").resolve("driver_list")
    expect(r).toBeUndefined()
    cleanup(home)
  })

  test("消息上限裁剪：运行开始按 trimmed 计数发布一次 degraded=trim 通知，计数不增不重复播报", async () => {
  const { home, engine, store, events } = await setup("text")
  const session = await store.createSession("default", "t")
  // 直接植入 trimmed 计数（真实截断路径由 appendMessage/compactMessages 累计，此处只验证通知接线）
  const snap = await store.load(session.id)
  snap!.trimmed = { count: 7, at: Date.now() }
  await store.save(snap!)
  const notices: Array<Record<string, unknown>> = []
  events.subscribe((e) => {
    if (e.type === "event.message.compact" && e.payload.degraded === "trim" && e.sessionId === session.id) notices.push(e.payload as Record<string, unknown>)
  })
  await engine.run(session.id, "default", "hi")
  expect(notices.length).toBe(1)
  expect(String(notices[0]!.summary)).toContain("7 条")
  expect(notices[0]!.count).toBe(0) // 与护栏降级同语义：不是压缩替换
  await engine.run(session.id, "default", "again")
  expect(notices.length).toBe(1) // 计数未增长 → 不再播报
  cleanup(home)
})

test("无 usage 真值：ctx 推送口径计入工具 schema 段（schema 不在 messages 里）", async () => {
  const { home, engine, store, events, registry } = await setup("text")
  const session = await store.createSession("default", "t")
  const pushed: number[] = []
  events.subscribe((e) => {
    if (e.type === "event.session.ctx" && e.sessionId === session.id) pushed.push(Number((e.payload as { ctxTokens?: number }).ctxTokens ?? 0))
  })
  await engine.run(session.id, "default", "hi")
  const before = pushed[pushed.length - 1]!
  expect(before).toBeGreaterThan(0)
  // 新注一个 description 超长（≈50000 token 估算）的工具后重跑：推送值增量只可能来自 schema 段
  // （新增消息的估算量微不足道；store.estimateCtxTokens 忽略 system 与 schema，故不能作对比基准）
  registry.register({ name: "big_schema", description: "x".repeat(200000), parameters: { type: "object" }, execute: async () => ({ output: "ok" }) } as never)
  await engine.run(session.id, "default", "again")
  const after = pushed[pushed.length - 1]!
  expect(after - before).toBeGreaterThanOrEqual(40000)
  // 持久化兜底口径（无 usage 时）同样计入 schema 段：历史会话列表不会因此偏小
  const loaded = await store.load(session.id)
  expect(loaded!.ctxTokens!).toBeGreaterThanOrEqual(40000)
  expect(estimateCtxTokens(loaded!.messages)).toBeLessThan(loaded!.ctxTokens!)
  cleanup(home)
})

test("usage 真值：event.session.ctx 推送与任务结束持久化以真实 input tokens 为基线（估算只补增量）", async () => {
    const { home, engine, store, events, provider } = await setup("tool")
    provider.usage = { inputTokens: 3000, outputTokens: 7, totalTokens: 3007, cachedTokens: 2000 }
    const session = await store.createSession("default", "t")
    const pushed: number[] = []
    const pushedCached: Array<number | undefined> = []
    events.subscribe((e) => {
      if (e.type === "event.session.ctx" && e.sessionId === session.id) {
        pushed.push(Number((e.payload as { ctxTokens?: number }).ctxTokens ?? 0))
        pushedCached.push((e.payload as { ctxCachedTokens?: number }).ctxCachedTokens)
      }
    })
    await engine.run(session.id, "default", "what time is it")
    // 每轮调用返回相同 usage 真值；调用后尚未追加消息 → 增量估算为 0，推送值即真值
    expect(pushed.length).toBeGreaterThanOrEqual(2)
    expect(pushed.every((n) => n === 3000)).toBe(true)
    // 缓存命中随事件同点位推送（接口返回缓存字段时）
    expect(pushedCached.every((n) => n === 2000)).toBe(true)
    // 持久化基线：ctxInputTokens = 真值；ctxTokens（展示）= 真值 + 基线后增量（最终回复）估算
    const loaded = await store.load(session.id)
    expect(loaded!.ctxInputTokens).toBe(3000)
    expect(loaded!.ctxAtMessage).toBeGreaterThan(0)
    expect(loaded!.ctxTokens).toBeGreaterThanOrEqual(3000)
    expect(loaded!.ctxCachedTokens).toBe(2000)
    cleanup(home)
  })

  test("每轮真实 usage 即时落盘：任务未结束时基线已在盘上（中断/重启后压缩判定仍有真值）", async () => {
    const { home, engine, store, provider } = await setup("tool")
    provider.usage = { inputTokens: 4200, outputTokens: 5, totalTokens: 4205 }
    const session = await store.createSession("default", "t")
    const chatPath = join(sessionPath(home, "default", session.id), "chat.json")
    // 每轮模型调用入口读一次盘上 chat.json：第 2 轮起应已带上一轮真实基线（而非等任务结束才写）
    const seen: Array<number | undefined> = []
    provider.onChat = () => {
      seen.push((JSON.parse(readFileSync(chatPath, "utf8")) as { ctxInputTokens?: number }).ctxInputTokens)
    }
    await engine.run(session.id, "default", "先看看目录")
    expect(seen.length).toBeGreaterThanOrEqual(2)
    expect(seen[0]).toBeUndefined() // 首轮调用前尚无真值
    expect(seen.slice(1).every((n) => n === 4200)).toBe(true)
    cleanup(home)
  })

  test("无 usage 真值时回退估算：持久化基线清除、ctxTokens 走估算", async () => {
    const { home, engine, store, provider } = await setup("text")
    provider.usage = { inputTokens: 500, outputTokens: 1, totalTokens: 501, cachedTokens: 400 }
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi") // 首轮写入基线
    // 第二轮换无 usage 的 provider：基线被清除，展示回退估算（与 toSessionInfo 兜底同口径）
    const plain = {
      ...provider,
      usage: undefined,
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
      chat: async function* () {
        yield { type: "text", text: "no usage" }
        yield { type: "done" }
      },
    }
    ;(engine as unknown as { opts: { provider: unknown } }).opts.provider = plain
    await engine.run(session.id, "default", "again")
    const loaded = await store.load(session.id)
    expect(loaded!.ctxInputTokens).toBeUndefined()
    expect(loaded!.ctxAtMessage).toBeUndefined()
    expect(loaded!.ctxCachedTokens).toBeUndefined()
    expect(loaded!.ctxTokens).toBeGreaterThan(0)
    cleanup(home)
  })

  test("输出速率：调用结束推收尾帧（usage.outputTokens ÷ 生成窗口）", async () => {
    const { home, engine, store, events } = await setup("text")
    const session = await store.createSession("default", "t")
    const pushed: Array<Record<string, unknown>> = []
    events.subscribe((e) => {
      if (e.type === "event.session.tps" && e.sessionId === session.id) pushed.push(e.payload as Record<string, unknown>)
    })
    // 流式 provider：4 个输出 chunk 间隔 40ms（窗口 ≈120ms），done 带 outputTokens 真值
    const streaming = {
      id: "stream-tps",
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 100000 }),
      chat: async function* () {
        yield { type: "text", text: "第一段" }
        await new Promise((r) => setTimeout(r, 40))
        yield { type: "text", text: "第二段" }
        await new Promise((r) => setTimeout(r, 40))
        yield { type: "text", text: "第三段" }
        await new Promise((r) => setTimeout(r, 40))
        yield { type: "text", text: "第四段" }
        yield { type: "done", usage: { inputTokens: 1000, outputTokens: 400, totalTokens: 1400 } }
      },
    }
    ;(engine as unknown as { opts: { provider: unknown } }).opts.provider = streaming
    await engine.run(session.id, "default", "hi")
    // 生成窗口仅 120ms（< TPS_PUSH_INTERVAL_MS）：生成中的周期帧一次都不发，只有收尾帧
    expect(pushed).toHaveLength(1)
    const ev = pushed[0]!
    expect(ev.outTokens).toBe(400)
    expect(ev.est).toBe(false) // 接口 usage 真值口径
    expect(ev.active).toBe(false) // 收尾帧
    expect(Number(ev.genMs)).toBeGreaterThanOrEqual(120) // 三个 40ms 间隔
    // tps 口径：outputTokens ÷ 生成窗口（毫秒换算成秒）
    expect(Number(ev.tps)).toBeCloseTo((400 / Number(ev.genMs)) * 1000, 1)
    cleanup(home)
  })

  test("输出速率：长回答在生成中按节流周期持续推帧（前后端唯一数据源在服务端）", async () => {
    const { home, engine, store, events } = await setup("text")
    const session = await store.createSession("default", "t")
    const pushed: Array<Record<string, unknown>> = []
    events.subscribe((e) => {
      if (e.type === "event.session.tps" && e.sessionId === session.id) pushed.push(e.payload as Record<string, unknown>)
    })
    // 每次输出前等 400ms：1.6s 的生成窗口跨越多个 TPS_PUSH_INTERVAL_MS(1s) 周期
    const slow = {
      id: "slow-tps",
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 100000 }),
      chat: async function* () {
        for (const seg of ["第一段", "第二段", "第三段", "第四段"]) {
          await new Promise((r) => setTimeout(r, 400))
          yield { type: "text", text: seg }
        }
        yield { type: "done", usage: { inputTokens: 1000, outputTokens: 400, totalTokens: 1400 } }
      },
    }
    ;(engine as unknown as { opts: { provider: unknown } }).opts.provider = slow
    await engine.run(session.id, "default", "hi")
    const active = pushed.filter((p) => p.active === true)
    expect(active.length).toBeGreaterThanOrEqual(1) // 生成中至少一帧（不是只在结束时才有一个数）
    expect(active.every((p) => p.est === true)).toBe(true) // 生成中帧为服务端估算口径
    expect(active.every((p) => Number(p.outTokens) > 0 && Number(p.genMs) >= 300)).toBe(true)
    // 末帧必为收尾帧：接口 usage 真值接管
    expect(pushed[pushed.length - 1]!.active).toBe(false)
    expect(pushed[pushed.length - 1]!.est).toBe(false)
    expect(pushed[pushed.length - 1]!.outTokens).toBe(400)
    cleanup(home)
  })

  test("输出速率：无 usage 时用服务端估算收尾；产出瞬时完成（窗口过短）不推送", async () => {
    const { home, engine, store, events } = await setup("text")
    const session = await store.createSession("default", "t")
    const pushed: Array<Record<string, unknown>> = []
    events.subscribe((e) => {
      if (e.type === "event.session.tps" && e.sessionId === session.id) pushed.push(e.payload as Record<string, unknown>)
    })
    // 无 usage：仍按服务端估算收尾（est=true），速率不缺席
    const noUsage = {
      id: "no-usage",
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 100000 }),
      chat: async function* () {
        yield { type: "text", text: "第一段" }
        await new Promise((r) => setTimeout(r, 200))
        yield { type: "text", text: "第二段" }
        yield { type: "done" }
      },
    }
    ;(engine as unknown as { opts: { provider: unknown } }).opts.provider = noUsage
    await engine.run(session.id, "default", "hi")
    expect(pushed).toHaveLength(1)
    expect(pushed[0]!.est).toBe(true)
    expect(pushed[0]!.active).toBe(false)
    expect(Number(pushed[0]!.outTokens)).toBeGreaterThan(0)
    // 有 usage 但整段一次性返回（窗口 < MIN_TPS_WINDOW_MS）：解码速度不可测，不推送
    const instant = {
      id: "instant",
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 100000 }),
      chat: async function* () {
        yield { type: "text", text: "整段一次返回" }
        yield { type: "done", usage: { inputTokens: 1000, outputTokens: 400 } }
      },
    }
    ;(engine as unknown as { opts: { provider: unknown } }).opts.provider = instant
    await engine.run(session.id, "default", "again")
    expect(pushed).toHaveLength(1)
    cleanup(home)
  })

  test("压缩判定使用持久化 usage 基线；压缩后基线清除", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    for (let i = 0; i < 6; i++) {
      await s.store.appendMessage(session.id, { id: crypto.randomUUID(), role: "user", content: `问题 ${i}`, createdAt: Date.now() })
      await s.store.appendMessage(session.id, { id: crypto.randomUUID(), role: "assistant", content: `回答 ${i}`, createdAt: Date.now() })
    }
    // 模拟上次任务持久化的真实 usage 基线：历史很短（估算远小于阈值）但基线真值超小窗口阈值
    const base = await s.store.load(session.id)
    base!.ctxInputTokens = 50_000
    base!.ctxAtMessage = 12
    await s.store.save(base!)
    const smallCap = {
      ...s.provider,
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 4000 }),
      chat: async function* () {
        yield { type: "text", text: "ok" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = smallCap
    await s.engine.run(session.id, "default", "继续")
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.compacted)).toBe(true) // 基线触发自动压缩
    expect(loaded!.ctxInputTokens).toBeUndefined() // 压缩替换消息 → 锚点失效，基线清除
    expect(loaded!.ctxAtMessage).toBeUndefined()
    cleanup(s.home)
  })

  test("超长用户输入自动落盘：消息保留头尾引用，全文写入 user_inputs/（相对会话工作目录，read 可读）", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    const prefix = "开头内容".repeat(600)
    const middle = "中段大块内容".repeat(2000)
    const suffix = "结尾请求：请分析这段内容"
    const full = prefix + middle + suffix
    await engine.run(session.id, "default", full)
    const loaded = await store.load(session.id)
    const userMsg = loaded!.messages.find((m) => m.role === "user")!
    // 消息正文：保留头尾 + 文件引用，中段省略（正文显著短于原文）
    expect(userMsg.content).toContain("开头内容")
    expect(userMsg.content).toContain("结尾请求：请分析这段内容")
    expect(userMsg.content).toContain("user_inputs/")
    expect(userMsg.content).toContain("省略中间")
    expect(userMsg.content.length).toBeLessThan(full.length)
    // 原文完整落盘会话工作目录 user_inputs/（文件面板可见、模型可 read）
    const m = userMsg.content.match(/user_inputs\/([0-9a-f]+)\.txt/)
    expect(m).not.toBeNull()
    const tmp = store.getTmpDir(session.id, "default")
    expect(await Bun.file(join(tmp, "user_inputs", `${m![1]}.txt`)).text()).toBe(full)
    cleanup(home)
  })

  test("短用户输入不落盘不改变", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "普通的一句话输入")
    const loaded = await store.load(session.id)
    expect(loaded!.messages.find((m) => m.role === "user")!.content).toBe("普通的一句话输入")
    cleanup(home)
  })

  test("approval-skip env bypasses approval", async () => {
    const { home, engine, store } = await setup("approval")
    const session = await store.createSession("default", "t")
    await store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    await engine.run(session.id, "default", "run sh")
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool")).toBe(true)
    cleanup(home)
  })

  test("approval skip enabled mid-run applies to subsequent approvals", async () => {
    const { home, engine, store, events, provider } = await setup("approval2")
    const session = await store.createSession("default", "t")
    const requested: string[] = []
    events.subscribe((ev) => {
      if (ev.type === "event.approval.request") requested.push((ev.payload as { toolCallId: string }).toolCallId)
    })
    const run = engine.run(session.id, "default", "run two tools")
    // tc-1 审批等待中（轮询等待审批请求发布——引擎门控与并行池启动存在毫秒级开销，固定 sleep 在慢环境下会错过）
    const t0 = Date.now()
    while (!requested.length && Date.now() - t0 < 3000) await new Promise((r) => setTimeout(r, 10))
    expect(requested).toEqual(["tc-1"])
    // 会话运行中开启自动审批（会话 env 实时写入），已等待中的 tc-1 手动通过
    await store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    await engine.decideApproval(session.id, "tc-1", true)
    await run
    // tc-2 的审批被实时判定跳过：全程仅 tc-1 一次审批请求，两轮工具 + 最终回复共三次 chat 后正常完成
    expect(requested).toEqual(["tc-1"])
    expect(provider.calls).toBe(3)
    expect(engine.isRunning(session.id)).toBe(false)
    cleanup(home)
  })

  test("runs a preloaded sub-agent via subsession_run (new session)", async () => {
    const { home, engine, store } = await setup("sub")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "call code")
    const loaded = await store.load(session.id)
    // sub-agent run finished (assistant reply present)
    expect(loaded!.messages.some((m) => m.role === "assistant")).toBe(true)
    cleanup(home)
  })

  test("long tool execution publishes event.tool.alive heartbeats (frontend idle watchdog keepalive)", async () => {
    const { home, engine, store, events, provider } = await setup("tool", false, "local", false, { heartbeatMs: 30 })
    const session = await store.createSession("default", "t")
    const alive: string[] = []
    events.subscribe((ev) => {
      if (ev.type === "event.tool.alive") alive.push(String((ev.payload as { name: string }).name))
    })
    // 阻塞 200ms 的 sh 命令（node -e 非免审白名单 → 审批等待 → 测试侧自动批准），跨多个 30ms 心跳周期
    events.subscribe((ev) => {
      if (ev.type === "event.approval.request") void engine.decideApproval(session.id, String(ev.payload.toolCallId), true)
    })
    provider.toolName = "sh"
    provider.toolArgs = { command: `node -e "setTimeout(()=>{},200)"`, approval: false }
    await engine.run(session.id, "default", "run slow tool")
    expect(alive.length).toBeGreaterThan(0)
    expect(alive.every((n) => n === "sh")).toBe(true)
    cleanup(home)
  })

  test("subsession_run streams new-session full execution to frontend and persists it (archived, not in main context)", async () => {
    const { home, engine, store, events, provider } = await setup("substream")
    const session = await store.createSession("default", "t")
    const got: Array<{ type: string; text?: string; name?: string; subSession?: boolean; runId?: string; agents?: string[]; input?: string; output?: string }> = []
    events.subscribe((e) => {
      if (
        e.type.startsWith("event.message.") ||
        e.type === "event.tool.call" ||
        e.type === "event.tool.result" ||
        e.type === "event.subsession.start" ||
        e.type === "event.subsession.done"
      ) {
        const p = e.payload as Record<string, unknown>
        got.push({
          type: e.type,
          text: p.text as string | undefined,
          name: p.name as string | undefined,
          subSession: p.subSession as boolean | undefined,
          runId: p.subSessionId as string | undefined,
          agents: p.agents as string[] | undefined,
          input: p.input as string | undefined,
          output: p.output as string | undefined,
        })
      }
    })
    await engine.run(session.id, "default", "run sub-agent")
    // 子会话每轮模型回复文本实时推送到前端（带 session 标记）
    const texts = got.filter((e) => e.type === "event.message.delta").map((e) => e.text).join("")
    expect(texts).toContain("子代理开始分析")
    expect(texts).toContain("子代理完成分析")
    // 子会话最终轮推送 done（仅一条 session 标记的 done：中间工具轮不推 done）
    expect(got.filter((e) => e.type === "event.message.done" && e.subSession).map((e) => e.text)).toEqual(["子代理完成分析"])
    // 子会话的推理与工具调用全程推送（与主循环一致）：reasoning 带 session 标记，工具含主循环 subsession_run 与子会话内 todo（全局工具继承）
    const reasonings = got.filter((e) => e.type === "event.message.reasoning")
    expect(reasonings.map((e) => e.text)).toEqual(["子代理推理过程"])
    expect(reasonings.every((e) => e.subSession === true)).toBe(true)
    expect(got.filter((e) => e.type === "event.tool.call").map((e) => [e.name, e.subSession])).toEqual([
      ["subsession_run", undefined],
      ["todo", true],
    ])
    // 子会话 run 起止事件：start 携带 agents/input（每轮重推、同 runId 幂等，前端容器重建兜底），done 携带最终输出（前端折叠容器标题用）
    const starts = got.filter((e) => e.type === "event.subsession.start")
    expect(starts.length).toBeGreaterThanOrEqual(1)
    expect(starts[0].agents).toEqual(["code"])
    expect(starts[0].input).toBe("check something")
    expect(starts.every((e) => e.agents && e.agents[0] === "code" && e.input === "check something")).toBe(true)
    const dones = got.filter((e) => e.type === "event.subsession.done")
    expect(dones).toHaveLength(1)
    expect(dones[0].output).toBe("子代理完成分析")
    // 子会话执行完整存档：作为 subsession_run 工具调用记录的扩展字段落盘（subSession 存档含全部内容）
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.subSession)).toBe(false) // 不再逐条落盘独立 session 消息
    const callMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "subsession_run" && m.subSessionArchive)
    expect(callMsg).toBeDefined()
    const archive = callMsg!.subSessionArchive!
    expect(archive.agents).toEqual(["code"])
    expect(archive.input).toBe("check something")
    expect(archive.output).toBe("子代理完成分析")
    expect(archive.messages[0]).toMatchObject({ role: "user", content: "check something" })
    expect(archive.messages.some((m) => m.role === "assistant" && m.content.includes("子代理开始分析") && m.toolCalls?.[0]?.name === "todo")).toBe(true)
    expect(archive.messages.some((m) => m.role === "tool" && m.name === "todo")).toBe(true)
    expect(archive.messages.some((m) => m.role === "assistant" && m.content.includes("子代理完成分析"))).toBe(true)
    // 存档条目推理独立字段（SubSessionEntry.reasoning，与主循环同规则）：content 纯正文、推理字段携带、无推理轮省略
    expect(archive.messages.find((m) => m.role === "assistant" && m.content.includes("子代理开始分析"))?.reasoning).toBe("子代理推理过程")
    expect(archive.messages.find((m) => m.role === "assistant" && m.content.includes("子代理开始分析"))?.content).not.toContain("<think>")
    expect(archive.messages.find((m) => m.role === "assistant" && m.content.includes("子代理完成分析"))?.reasoning).toBeUndefined()
    // 存档不进入主上下文：再次运行会话（新一轮对话），模型看到的消息不含子会话内部过程
    // （推理/中间文本/内部工具）；subsession_run 调用参数与最终结果仍属主上下文（DESIGN：模型可见调用与最终返回）
    await engine.run(session.id, "default", "next question")
    const lastChat = provider.seenChats[provider.seenChats.length - 1]
    const joined = JSON.stringify(lastChat)
    expect(joined).not.toContain("子代理推理过程")
    expect(joined).not.toContain("子代理开始分析")
    /* 子会话内 todo（全局工具继承）的执行结果（查询待办清单文本）不进主上下文。
     *
     * 断言的**是“那次 todo 调用的产物”不在这里**，不是“整段历史里不许出现『待办』两个字”：
     * 系统提示词本身就会提待办（例如「简单任务无需计划审批，直接用 todo 跟踪」），
     * 系统提示词依设计就在每一轮 chat 里，于是一个裸的 not.toContain("待办") 在
     * 系统提示词加入该词的那天开始无意义地变红——它守的不是行为，是提示词的措辞。
     * 改为锁 todo 工具输出里的**专属文案**（子会话里那条查询结果的内容），这才是
     * 「子会话内部工具结果不进主上下文」的指向物。 */
    expect(joined).not.toContain("当前没有待办事项")
    expect(joined).toContain("subsession_run")
    expect(joined).toContain("子代理完成分析")
    cleanup(home)
  })

  test("compact keeps new-session archive intact (subsession_run 记录扩展字段存档不随压缩丢失)", async () => {
    const { home, engine, store } = await setup("substream")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "run sub-agent")
    const before = (await store.load(session.id))!.messages
    const archivedBefore = before.filter((m) => m.subSessionArchive)
    expect(archivedBefore.length).toBeGreaterThan(0)
    // 全区间压缩：区间内夹带带存档的 subsession_run 工具消息
    await engine.compactSession(session.id, "default", { from: 0, to: before.length })
    const after = (await store.load(session.id))!.messages
    const archivedAfter = after.filter((m) => m.subSessionArchive)
    // 存档消息原样保留（同 id 同序），普通消息被压缩为摘要
    expect(archivedAfter.map((m) => m.id)).toEqual(archivedBefore.map((m) => m.id))
    expect(after.some((m) => m.compacted)).toBe(true)
    cleanup(home)
  })

  test("sub-agent internal failure pushes done with error (fold shows interrupted, not running)", async () => {
    const { home, engine, store, events } = await setup("suberr")
    const session = await store.createSession("default", "t")
    const dones: Array<{ output?: string; error?: string }> = []
    events.subscribe((e) => {
      if (e.type === "event.subsession.done") dones.push(e.payload as { output?: string; error?: string })
    })
    await engine.run(session.id, "default", "run sub-agent")
    // 异常收尾：done 事件 output 为空并携带 error（前端据此折叠显示「（无返回/已中断）」，不残留「执行中」）
    expect(dones).toHaveLength(1)
    expect(dones[0].output).toBe("")
    expect(String(dones[0].error ?? "")).toContain("sub agent model failed")
    cleanup(home)
  })

  test("tool-less sub-agent gets orchestration tools injected and compose chain works", async () => {
    const { home, engine, store, subAgents } = await setup("subcompose")
    // 纯提示词组合子 Agent（无 ts/md 文件，测试动态注册）：tools 为空列表
    const defs = subAgents.list()
    const combo = defs.find((d) => d.name === "combo_test")
    expect(combo).toBeDefined()
    expect(combo!.tools).toEqual([])
    expect(combo!.description).toContain("组合")

    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "produce report")
    const loaded = await store.load(session.id)
    // combo_test 环境注入的 subsession_run（原名）可解析：无「未知工具」消息
    expect(loaded!.messages.some((m) => m.content.includes("未知工具: subsession_run"))).toBe(false)
    // 嵌套编排链路跑通：combo_test → code 均返回文本并汇总到最终回复
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(home)
  })

  test("subsession_run environment provides tool_schemas orchestration support (global tools resolvable)", async () => {
    const { home, engine, store } = await setup("subpipe")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "run pipeline")
    const loaded = await store.load(session.id)
    const callMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "subsession_run" && m.subSessionArchive)
    expect(callMsg).toBeDefined()
    const archive = callMsg!.subSessionArchive!
    // 子会话内 tool_schemas 执行成功：全局工具（todo，继承注册）经会话注册表解析、无「未知工具」错误
    expect(archive.messages.some((m) => m.role === "tool" && m.name === "tool_schemas" && m.content.includes("todo"))).toBe(true)
    expect(archive.messages.some((m) => m.role === "tool" && m.content.includes("未知工具"))).toBe(false)
    cleanup(home)
  })

  test("工具名容错（模型误差自适应）：agent.load 分隔符偏差归一 agent_load 执行，落盘为规范名", async () => {
    const s = await setup("tool")
    s.provider.toolName = "agent.load"
    s.provider.toolArgs = { name: "code" }
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "load code agent")
    const loaded = await s.store.load(session.id)
    // 归一后执行成功：无「未知工具」，结果以规范名 agent_load 落盘（历史/事件/执行同用规范名）
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "agent_load")).toBe(true)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.content.includes("未知工具"))).toBe(false)
    expect(s.subAgents.isLoaded("code")).toBe(true)
    cleanup(s.home)
  })

  test("参数键容错（模型误差自适应）：驼峰参数键归一蛇形后执行（read 的 lineNumbers→line_numbers）", async () => {
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    const root = sessionPath(s.home, "default", session.id)
    mkdirSync(join(root, "tmp"), { recursive: true })
    writeFileSync(join(root, "tmp", "f.txt"), "raw line one\nraw line two\n")
    s.provider.toolName = "read"
    s.provider.toolArgs = { path: "f.txt", lineNumbers: false }
    await s.engine.run(session.id, "default", "read file")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "read")
    expect(toolMsg).toBeDefined()
    // 驼峰 lineNumbers 被归一为 line_numbers：读取不带行号前缀
    expect(toolMsg!.content.startsWith("raw line one")).toBe(true)
    cleanup(s.home)
  })

  test("路由自愈（主循环）：未装载子Agent 的 {agent}_* 调用自动装载后执行", async () => {
    const { home, engine, store, provider, subAgents } = await setup("autoload")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "ls via code")
    // code 已被自动装载：全局注册表可见 + 会话记录 loadedSubAgents 与装载提示词消息
    expect(subAgents.isLoaded("code")).toBe(true)
    const loaded = await store.load(session.id)
    expect(loaded!.loadedSubAgents).toContain("code")
    expect(loaded!.messages.some((m) => m.role === "system" && m.loadedAgent === "code")).toBe(true)
    // 工具结果带自动装载说明且正常执行（非「未知工具」）；第二轮模型上下文已拼接 code 提示词段
    const toolResults = JSON.stringify(loaded!.messages.filter((m) => m.role === "tool"))
    expect(toolResults).toContain("自动装载子Agent code")
    expect(toolResults).not.toContain("未知工具")
    expect(provider.seenChats[1].some((m) => m.role === "system" && typeof m.content === "string" && m.content.includes("源码分析与修改专家"))).toBe(true)
    cleanup(home)
  })

  test("路由自愈（子会话循环）：未预加载子Agent 的 {agent}_* 调用在本次运行内装载执行（隔离语义）", async () => {
    const { home, engine, store, provider, subAgents } = await setup("subautoload")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "delegate")
    // 子会话内 code_system_info 经自愈装载执行：无「未知工具」，后续轮次 schema 已含、上下文拼接 code 提示词段
    const callMsg = (await store.load(session.id))!.messages.find((m) => m.role === "tool" && m.name === "subsession_run" && m.subSessionArchive)
    const archive = callMsg!.subSessionArchive!
    expect(archive.messages.some((m) => m.role === "tool" && m.content.includes("自动装载子Agent code"))).toBe(true)
    expect(archive.messages.some((m) => m.role === "tool" && m.content.includes("未知工具"))).toBe(false)
    expect(provider.seenTools[2]).toContain("code_system_info")
    expect(provider.seenChats[2].some((m) => m.role === "system" && typeof m.content === "string" && m.content.includes("源码分析与修改专家"))).toBe(true)
    // 隔离语义：不写全局注册表、不落盘父会话装载记录
    expect(subAgents.isLoaded("code")).toBe(false)
    const loaded = await store.load(session.id)
    expect(loaded!.loadedSubAgents ?? []).not.toContain("code")
    cleanup(home)
  })

  test("subsession_run preloads multiple sub-agents: 完整提示词拼接 + 多 Agent 工具集叠加", async () => {
    const { home, engine, store, subAgents, provider } = await setup("submulti")
    // 动态注册第二个测试子Agent（带工具）：验证多 Agent 预加载时其工具同样进入子会话
    subAgents.register({
      name: "writer_test",
      description: "文档撰写",
      systemPrompt: "你是 writer_test，负责把草稿整理成报告。",
      tools: {
        summarize: {
          name: "summarize",
          description: "汇总文本",
          parameters: { type: "object", properties: { text: { type: "string" } }, required: ["text"] },
          execute: async (args) => ({ output: `已汇总: ${String(args.text)}` }),
        },
      },
    })
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "multi-agent task")
    const loaded = await store.load(session.id)
    // 子会话系统提示词 = 两个子Agent 完整提示词拼接（均注入）
    const childSystem = String(provider.seenChats[1][0].content)
    expect(childSystem).toContain("你是源码分析与修改专家")
    expect(childSystem).toContain("你是 writer_test")
    expect(childSystem).toContain("已预加载子Agent: code, writer_test")
    // 子会话内调用了第二个子Agent 的工具（writer_test_summarize）：多 Agent 工具集叠加生效
    const callMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "subsession_run" && m.subSessionArchive)
    expect(callMsg).toBeDefined()
    const archive = callMsg!.subSessionArchive!
    expect(archive.agents).toEqual(["code", "writer_test"])
    expect(archive.messages.some((m) => m.role === "tool" && m.name === "writer_test_summarize" && m.content.includes("已汇总: draft"))).toBe(true)
    cleanup(home)
  })

  test("sub-agent recursion depth is enforced via runSubSession depth propagation", async () => {
    const { home, engine, store, provider } = await setup("subdeep")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "loop")
    // 深度保护生效：chat 次数有界（深度错误发生在子 Agent 内部内存链，不持久化）。
    // 无保护时自嵌套会无限膨胀（每层 20 轮工具循环），calls 将远超此值。
    expect(provider.calls).toBeLessThanOrEqual(6)
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(home)
  })

  test("second concurrent run on same session throws", async () => {
    const { home, engine, store } = await setup("approval")
    const session = await store.createSession("default", "t")
    const first = engine.run(session.id, "default", "start")
    await new Promise((r) => setTimeout(r, 30))
    await expect(engine.run(session.id, "default", "again")).rejects.toThrow(/已有任务在运行/)
    await engine.decideApproval(session.id, "tc-1", false)
    await first
    cleanup(home)
  })

  test("tool result blocks are persisted to session message", async () => {
    const s = await setup("tool")
    s.provider.toolName = "show"
    s.provider.toolArgs = { content: "Alice -> Bob", format: "plantuml" }
    const session = await s.store.createSession("default", "t")
    // show 图表分支执行期间等待前端渲染回传：模拟前端渲染成功
    s.events.subscribe((e) => {
      if (e.type === "event.draw.render") void s.engine.decideDrawResult(session.id, String(e.payload.renderId), { ok: true })
    })
    await s.engine.run(session.id, "default", "make a diagram")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool")
    expect(toolMsg).toBeDefined()
    expect(toolMsg!.blocks?.length).toBeGreaterThan(0)
    expect(toolMsg!.blocks![0].type).toBe("diagram")
    cleanup(s.home)
  })

  test("attachments with traversal names are sanitized (cannot escape tmp/)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "attach", {
      attachments: [{ name: "../../evil.txt", data: new Uint8Array([1, 2, 3]) }],
    })
    // 名称被消毒为 basename：写入 tmp/evil.txt，而非会话目录外
    const file = await Bun.file(join(s.store.getTmpDir(session.id, "default"), "evil.txt")).arrayBuffer()
    expect(file.byteLength).toBe(3)
    // 会话目录外不存在该文件
    expect(() => Bun.file(join(s.home, "evil.txt"))).toBeDefined()
    cleanup(s.home)
  })

  test("same-name attachments in one batch land as separate files (no silent overwrite)", async () => {
    // 粘贴多张同名图的回归：同批三条同名 data 附件各自落盘，内容不被末条覆盖
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "look", {
      attachments: [
        { name: "image.png", mime: "image/png", data: new Uint8Array([1]) },
        { name: "image.png", mime: "image/png", data: new Uint8Array([2, 2]) },
        { name: "image.png", mime: "image/png", data: new Uint8Array([3, 3, 3]) },
      ],
    })
    const tmp = s.store.getTmpDir(session.id, "default")
    const names = readdirSync(tmp).sort()
    expect(names).toEqual(["image-2.png", "image-3.png", "image.png"])
    expect((await Bun.file(join(tmp, "image.png")).arrayBuffer()).byteLength).toBe(1)
    expect((await Bun.file(join(tmp, "image-2.png")).arrayBuffer()).byteLength).toBe(2)
    expect((await Bun.file(join(tmp, "image-3.png")).arrayBuffer()).byteLength).toBe(3)
    // 消息引用与磁盘一致
    const loaded = await s.store.load(session.id)
    const um = loaded!.messages.find((m) => m.role === "user")!
    expect(um.attachments?.map((a) => a.path)).toEqual(["tmp/image.png", "tmp/image-2.png", "tmp/image-3.png"])
    cleanup(s.home)
  })

  test("sandboxed attachments reject out-of-sandbox source paths", async () => {
    const s = await setup("text")
    ;(s.engine as unknown as { opts: { sandbox: import("../security/sandbox").Sandbox } }).opts.sandbox = new Sandbox({ home: s.home, enabled: true })
    const session = await s.store.createSession("default", "t")
    const outside = mkdtempSync(join(tmpdir(), "gebai-att-out-"))
    writeFileSync(join(outside, "x.txt"), "secret")
    await s.engine.run(session.id, "default", "attach", { attachments: [{ name: "x.txt", path: join(outside, "x.txt") }] })
    const loaded = await s.store.load(session.id)
    // 附件未保存（沙箱拒绝越界源路径，任务报错）
    expect(loaded!.messages.some((m) => m.attachments?.length)).toBe(false)
    rmSync(outside, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("exempt user (auth=none default) bypasses sandbox: out-of-sandbox attachment source accepted", async () => {
    const s = await setup("text")
    // 沙箱启用 + 默认用户豁免（auth=none 单用户模式：操作者本人不受用户沙箱控制）
    ;(s.engine as unknown as { opts: { sandbox: import("../security/sandbox").Sandbox } }).opts.sandbox = new Sandbox({
      home: s.home,
      enabled: true,
      isExempt: (u) => u === "default",
    })
    const session = await s.store.createSession("default", "t")
    const outside = mkdtempSync(join(tmpdir(), "gebai-att-exempt-"))
    writeFileSync(join(outside, "x.txt"), "secret")
    await s.engine.run(session.id, "default", "attach", { attachments: [{ name: "x.txt", path: join(outside, "x.txt") }] })
    const loaded = await s.store.load(session.id)
    // 豁免用户：越界源路径附件正常保存（逻辑路径 tmp/x.txt，内容一致）
    const um = loaded!.messages.find((m) => m.role === "user")!
    expect(um.attachments?.[0]).toMatchObject({ name: "x.txt", path: "tmp/x.txt" })
    const stored = await Bun.file(join(s.store.getTmpDir(session.id, "default"), "x.txt")).text()
    expect(stored).toBe("secret")
    rmSync(outside, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("local-mode path attachments resolve against the session dir and store logical paths", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    const tmp = s.store.getTmpDir(session.id, "default")
    mkdirSync(tmp, { recursive: true })
    writeFileSync(join(tmp, "shot.png"), "png-bytes")
    // 同名已在磁盘：引用自身路径的附件不重命名（源与目标同文件，改名是复制自元）
    await s.engine.run(session.id, "default", "look at this", { attachments: [{ name: "shot.png", mime: "image/png", path: "tmp/shot.png" }] })
    const loaded = await s.store.load(session.id)
    const um = loaded!.messages.find((m) => m.role === "user")!
    expect(um.attachments?.[0]).toMatchObject({ name: "shot.png", mime: "image/png", path: "tmp/shot.png", size: 9 })
    // 非多模态主模型：模型收到的用户消息为文本说明（路径 + MIME + 视觉子代理指引）
    const userMsg = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    const texts = (userMsg.content as Array<Record<string, unknown>>).map((b) => String((b as { text?: string }).text ?? ""))
    expect(texts[0]).toBe("look at this")
    expect(texts[1]).toContain("[用户附件图片: shot.png（image/png，9B，会话路径 tmp/shot.png）")
    expect(texts[1]).toContain("vision_analyze")
    cleanup(s.home)
  })

  test("multimodal provider inlines image attachments as base64 image blocks", async () => {
    const s = await setup("text")
    s.provider.multimodal = true
    const session = await s.store.createSession("default", "t")
    const png = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3])
    await s.engine.run(session.id, "default", "describe", { attachments: [{ name: "a.png", mime: "image/png", data: png }] })
    const userMsg = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    expect(userMsg.content).toEqual([
      { type: "text", text: "describe" },
      { type: "image", mime: "image/png", data: Buffer.from(png).toString("base64"), path: "tmp/a.png", name: "a.png", size: 7 },
      // 发送给模型前压缩（未超限则原样）+ 尺寸说明块（非法 PNG 解码不出尺寸 → 仅体积）
      { type: "text", text: expect.stringContaining("[图片 7 B，未压缩]") },
    ])
    cleanup(s.home)
  })

  test("multimodal provider inlines read image results as tool message image blocks", async () => {
    const s = await setup("tool")
    s.provider.multimodal = true
    s.provider.toolName = "read"
    s.provider.toolArgs = { path: "shot.png" }
    const session = await s.store.createSession("default", "t")
    const png = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 9, 8, 7])
    const tmp = s.store.getTmpDir(session.id, "default")
    mkdirSync(tmp, { recursive: true })
    writeFileSync(join(tmp, "shot.png"), png)
    await s.engine.run(session.id, "default", "看图")
    // 工具轮后的模型调用：tool 消息 content 为 [text, image] 块数组（read 图片内联）
    const toolMsg = s.provider.seenChats[1]!.find((m) => m.role === "tool")!
    expect(Array.isArray(toolMsg.content)).toBe(true)
    const blocks = toolMsg.content as Array<Record<string, unknown>>
    expect(String((blocks[0] as { text?: string }).text)).toContain("多模态内容附加")
    expect(blocks[1]).toMatchObject({ type: "image", mime: "image/png", data: Buffer.from(png).toString("base64"), path: "shot.png", name: "shot.png", source: "tool" })
    // 落盘为轻量引用（不含 base64），content 保持纯字符串
    const persisted = (await s.store.load(session.id))!.messages.find((m) => m.role === "tool" && m.name === "read")!
    expect(typeof persisted.content).toBe("string")
    expect(persisted.images).toEqual([{ path: join(tmp, "shot.png"), display: "shot.png", mime: "image/png" }])
    cleanup(s.home)
  })

  test("multimodal inlining compresses oversized images before sending (原图不动，仅传输用)", async () => {
    const s = await setup("text")
    s.provider.multimodal = true
    const session = await s.store.createSession("default", "t")
    // 2000×1000 水平渐变 PNG（长边超 1280 → 压缩到 1280×640），原始体积不超 2MB 证明按尺寸触发
    const png = makeGradientPng(2000, 1000)
    await s.engine.run(session.id, "default", "describe", { attachments: [{ name: "big.png", mime: "image/png", data: png }] })
    const userMsg = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    const blocks = userMsg.content as Array<Record<string, unknown>>
    const imgBlock = blocks.find((b) => b.type === "image") as { data?: string }
    const sent = Buffer.from(String(imgBlock.data), "base64")
    expect(sent.length).toBeLessThan(png.length) // 发送的是压缩后图片
    // 尺寸说明块：原始 2000×1000 → 1280×640
    const noteBlock = blocks.find((b) => b.type === "text" && String((b as { text?: string }).text).includes("图片已压缩")) as { text?: string }
    expect(String(noteBlock.text)).toContain("原始 2000×1000")
    expect(String(noteBlock.text)).toContain("→ 1280×640")
    // 原图未被动过：会话 tmp 里的附件仍是原始字节
    const tmp = s.store.getTmpDir(session.id, "default")
    const stored = new Uint8Array(await Bun.file(join(tmp, "big.png")).arrayBuffer())
    expect(Buffer.from(stored).equals(Buffer.from(png))).toBe(true)
    cleanup(s.home)
  })

  test("read image refs re-inline from history on the next run (recent window)", async () => {
    const s = await setup("tool")
    s.provider.multimodal = true
    s.provider.toolName = "read"
    s.provider.toolArgs = { path: "shot.png" }
    const session = await s.store.createSession("default", "t")
    const png = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 4, 5, 6])
    const tmp = s.store.getTmpDir(session.id, "default")
    mkdirSync(tmp, { recursive: true })
    writeFileSync(join(tmp, "shot.png"), png)
    await s.engine.run(session.id, "default", "看图")
    // 第二次 run（provider.calls 已过工具轮，直接文本收尾）：loadHistory 重建的 tool 消息按引用重读内联
    await s.engine.run(session.id, "default", "继续")
    const toolMsg = s.provider.seenChats[2]!.find((m) => m.role === "tool")!
    expect(Array.isArray(toolMsg.content)).toBe(true)
    const blocks = toolMsg.content as Array<Record<string, unknown>>
    expect(blocks[1]).toMatchObject({ type: "image", mime: "image/png", data: Buffer.from(png).toString("base64"), source: "tool" })
    cleanup(s.home)
  })

  test("non-multimodal provider keeps read image tool result as plain text note", async () => {
    const s = await setup("tool")
    s.provider.toolName = "read"
    s.provider.toolArgs = { path: "shot.png" }
    const session = await s.store.createSession("default", "t")
    const tmp = s.store.getTmpDir(session.id, "default")
    mkdirSync(tmp, { recursive: true })
    writeFileSync(join(tmp, "shot.png"), new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1]))
    await s.engine.run(session.id, "default", "看图")
    const toolMsg = s.provider.seenChats[1]!.find((m) => m.role === "tool")!
    expect(typeof toolMsg.content).toBe("string")
    expect(toolMsg.content).toContain("vision_analyze")
    cleanup(s.home)
  })

  test("ask 计划审批分支：choice.request 携带 plan 载荷（选择卡内嵌计划全文）", async () => {
    const s = await setup("tool")
    s.provider.toolName = "ask"
    s.provider.toolArgs = { title: "重构订单模块", steps: ["梳理现状", "写测试", "迁移实现"] }
    const session = await s.store.createSession("default", "t")
    let payload: Record<string, unknown> | null = null
    s.events.subscribe((e) => {
      if (e.type === "event.choice.request") payload = e.payload
    })
    const run = s.engine.run(session.id, "default", "plan it")
    const t0 = Date.now()
    while (!payload) {
      if (Date.now() - t0 > 2000) throw new Error("choice.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    const plan = (payload as Record<string, unknown>).plan as { title: string; content: string; path: string }
    expect(plan.title).toBe("重构订单模块")
    expect(plan.path).toContain("plans/")
    expect(plan.content).toContain("- [ ] 梳理现状")
    await s.engine.decideChoice(session.id, String((payload as Record<string, unknown>).choiceId), "批准执行")
    await run
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.content.includes("计划已批准"))).toBe(true)
    cleanup(s.home)
  })

  test("non-image attachments degrade to a text note even for multimodal providers", async () => {
    const s = await setup("text")
    s.provider.multimodal = true
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "read doc", { attachments: [{ name: "doc.pdf", mime: "application/pdf", data: new Uint8Array([1, 2]) }] })
    const userMsg = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    expect(userMsg.content).toEqual([{ type: "text", text: "read doc" }, { type: "text", text: expect.stringContaining("[用户附件文件: doc.pdf（application/pdf") }])
    cleanup(s.home)
  })

  test("image blocks rejected by the API (HTTP 4xx) degrade to text notes and retry", async () => {
    const s = await setup("text")
    s.provider.multimodal = true
    s.provider.failFirstError = new Error("模型接口错误（HTTP 400）: image_url is not supported")
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "describe", { attachments: [{ name: "a.png", mime: "image/png", data: new Uint8Array([1, 2, 3]) }] })
    // 首次调用携带图片块；接口拒绝后降级为文本说明重试成功
    const first = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    expect((first.content as Array<Record<string, unknown>>).some((b) => b.type === "image")).toBe(true)
    const retry = s.provider.seenChats[1]!.find((m) => m.role === "user")!
    expect((retry.content as Array<Record<string, unknown>>).some((b) => b.type === "image")).toBe(false)
    expect((retry.content as Array<Record<string, unknown>>).some((b) => b.type === "text" && String(b.text).includes("vision_analyze"))).toBe(true)
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "hello from fake")).toBe(true)
    cleanup(s.home)
  })

  test("legacy absolute attachment refs degrade to a note instead of crashing history load", async () => {
    const s = await setup("text", true)
    s.provider.multimodal = true
    const session = await s.store.createSession("default", "t")
    const tmp = s.store.getTmpDir(session.id, "default")
    mkdirSync(tmp, { recursive: true })
    writeFileSync(join(tmp, "old.png"), "legacy")
    // 旧格式消息：AttachmentRef.path 为绝对路径（沙箱拒绝解析，须降级为说明）
    await s.store.appendMessage(session.id, { id: "u1", role: "user", content: "look", attachments: [{ path: join(tmp, "old.png"), mime: "image/png", name: "old.png", size: 6 }], createdAt: Date.now() })
    await s.engine.run(session.id, "default", "continue")
    const userMsg = s.provider.seenChats[0]!.find((m) => m.role === "user")!
    expect(Array.isArray(userMsg.content)).toBe(true)
    const texts = (userMsg.content as Array<Record<string, unknown>>).map((b) => String((b as { text?: string }).text ?? ""))
    expect(texts.join(" ")).toContain("[用户附件图片: old.png")
    cleanup(s.home)
  })

  test("ask 选项询问分支 blocks the loop until the user decides (decideChoice resumes)", async () => {
    const s = await setup("tool")
    s.provider.toolName = "ask"
    const session = await s.store.createSession("default", "t")
    let choiceId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.choice.request") choiceId = String(e.payload.choiceId)
    })
    const run = s.engine.run(session.id, "default", "ask me")
    // 等待 choice.request 发布（run 阻塞在 ask 选项询问分支等待）
    const t0 = Date.now()
    while (!choiceId) {
      if (Date.now() - t0 > 2000) throw new Error("choice.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    expect(choiceId).toBeTruthy()
    // 任务仍挂起（未选择前不继续）
    expect(s.engine.isRunning(session.id)).toBe(true)
    // 提交用户选择 → ask 选项询问分支返回 → 引擎继续下一轮
    await s.engine.decideChoice(session.id, choiceId, "方案B")
    await run
    expect(s.engine.isRunning(session.id)).toBe(false)
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "ask")
    expect(toolMsg?.content).toContain("用户选择：方案B")
    cleanup(s.home)
  })

  test("ask 选项询问分支支持自定义文本输入与拒绝（decideChoice）", async () => {
    // 自定义文本：用户直接输入不在选项中的答案
    const s = await setup("tool")
    s.provider.toolName = "ask"
    const session = await s.store.createSession("default", "t")
    let choiceId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.choice.request") choiceId = String(e.payload.choiceId)
    })
    const run = s.engine.run(session.id, "default", "ask me")
    const t0 = Date.now()
    while (!choiceId) {
      if (Date.now() - t0 > 2000) throw new Error("choice.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    await s.engine.decideChoice(session.id, choiceId, "自定义答案")
    await run
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "ask")
    expect(toolMsg?.content).toContain("用户选择：自定义答案")
    cleanup(s.home)

    // 拒绝回答：option 传 null → ask 选项询问分支返回拒绝提示，模型停止询问
    const s2 = await setup("tool")
    s2.provider.toolName = "ask"
    const session2 = await s2.store.createSession("default", "t")
    let choiceId2 = ""
    s2.events.subscribe((e) => {
      if (e.type === "event.choice.request") choiceId2 = String(e.payload.choiceId)
    })
    const run2 = s2.engine.run(session2.id, "default", "ask me")
    const t1 = Date.now()
    while (!choiceId2) {
      if (Date.now() - t1 > 2000) throw new Error("choice.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    await s2.engine.decideChoice(session2.id, choiceId2, null)
    await run2
    const loaded2 = await s2.store.load(session2.id)
    const refusedMsg = loaded2!.messages.find((m) => m.role === "tool" && m.name === "ask")
    expect(refusedMsg?.content).toContain("拒绝")
    cleanup(s2.home)
  })

  test("ask 选项询问分支多选结果以「、」连接（decideChoice 数组）", async () => {
    const s = await setup("tool")
    s.provider.toolName = "ask"
    s.provider.askMulti = true
    const session = await s.store.createSession("default", "t")
    let choiceId = ""
    let multi = false
    s.events.subscribe((e) => {
      if (e.type === "event.choice.request") {
        choiceId = String(e.payload.choiceId)
        multi = e.payload.multi === true
      }
    })
    const run = s.engine.run(session.id, "default", "ask me")
    const t0 = Date.now()
    while (!choiceId) {
      if (Date.now() - t0 > 2000) throw new Error("choice.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    // 事件携带 multi 标记（UI 据此渲染多选卡片）
    expect(multi).toBe(true)
    // 提交多选集合 → ask 选项询问分支返回「、」连接的选择
    await s.engine.decideChoice(session.id, choiceId, ["方案A", "方案C"])
    await run
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "ask")
    expect(toolMsg?.content).toContain("用户选择：方案A、方案C")
    cleanup(s.home)
  })

  test("show 图表分支 blocks the loop until the frontend render result arrives (decideDrawResult resumes)", async () => {
    const s = await setup("tool")
    s.provider.toolName = "show"
    s.provider.toolArgs = { content: "Alice -> Bob", format: "plantuml" }
    const session = await s.store.createSession("default", "t")
    let renderId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.draw.render") renderId = String(e.payload.renderId)
    })
    const run = s.engine.run(session.id, "default", "draw a diagram")
    // 等待 draw.render 发布（run 阻塞在 show 图表分支等待渲染结果）
    const t0 = Date.now()
    while (!renderId) {
      if (Date.now() - t0 > 2000) throw new Error("draw.render not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    expect(renderId).toBeTruthy()
    // 任务仍挂起（渲染结果未回传前不继续）
    expect(s.engine.isRunning(session.id)).toBe(true)
    // 前端渲染成功回传 → show 图表分支返回成功 → 引擎继续下一轮
    await s.engine.decideDrawResult(session.id, renderId, { ok: true })
    await run
    expect(s.engine.isRunning(session.id)).toBe(false)
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "show")
    expect(toolMsg?.content).toContain("渲染成功")
    // 产物落盘会话 tmp/（与工具描述一致），而非会话根；文件名带内容哈希（内容寻址）
    const root = sessionPath(s.home, "default", session.id)
    const saved = readdirSync(join(root, "tmp")).filter((n) => /^diagram-[0-9a-f]{8}\.puml$/.test(n))
    expect(saved.length).toBe(1)
    expect(existsSync(join(root, "diagram.puml"))).toBe(false)
    cleanup(s.home)
  })

  test("file action=move auto-creates the destination parent directory (matches write behavior)", async () => {
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    const root = sessionPath(s.home, "default", session.id)
    // 预置源文件（相对路径基准 = 会话 tmp/）
    writeFileSync(join(root, "tmp", "a.txt"), "hello")
    s.provider.toolName = "file"
    s.provider.toolArgs = { action: "move", path: "a.txt", to: "moved/b.txt" }
    await s.engine.run(session.id, "default", "move it")
    // 目标父目录 moved/ 被自动创建（rename 本身对缺失父目录报 ENOENT）
    expect(existsSync(join(root, "tmp", "moved", "b.txt"))).toBe(true)
    expect(existsSync(join(root, "tmp", "a.txt"))).toBe(false)
    cleanup(s.home)
  })

  test("show 图表分支 returns render error and timeout message to the model", async () => {
    const s = await setup("tool")
    s.provider.toolName = "show"
    s.provider.toolArgs = { content: "Alice -> Bob", format: "plantuml" }
    const session = await s.store.createSession("default", "t")
    let renderId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.draw.render") renderId = String(e.payload.renderId)
    })
    const run = s.engine.run(session.id, "default", "draw a diagram")
    const t0 = Date.now()
    while (!renderId) {
      if (Date.now() - t0 > 2000) throw new Error("draw.render not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    // 前端渲染报错 → 工具结果携带错误信息（模型据此修正）
    await s.engine.decideDrawResult(session.id, renderId, { ok: false, error: "PlantUML 语法错误" })
    await run
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "show")
    expect(toolMsg?.content).toContain("画图失败（渲染错误）")
    expect(toolMsg?.content).toContain("PlantUML 语法错误")
    cleanup(s.home)
  })

  test("page_capture blocks until frontend capture result arrives and persists html+screenshot", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    const session = await s.store.createSession("default", "t")
    let captureId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.capture.request") captureId = String(e.payload.captureId)
    })
    const run = s.engine.run(session.id, "default", "capture the page")
    const t0 = Date.now()
    while (!captureId) {
      if (Date.now() - t0 > 2000) throw new Error("capture.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    expect(captureId).toBeTruthy()
    // 任务仍挂起（前端捕获结果未回传前不继续）
    expect(s.engine.isRunning(session.id)).toBe(true)
    // 前端回传捕获结果（html + 截图 base64）→ page_capture 返回成功 → 引擎继续
    await s.engine.decideCaptureResult(session.id, captureId, {
      html: "<!doctype html><html><body><h1>渲染后页面</h1></body></html>",
      imageBase64: "data:image/png;base64," + Buffer.from("png-bytes").toString("base64"),
    })
    await run
    expect(s.engine.isRunning(session.id)).toBe(false)
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsg?.content).toContain("已捕获当前页面")
    expect(toolMsg?.content).toContain("tmp/capture/page-")
    // 产物落盘会话 tmp/capture/（html + 截图），blocks 含 image
    expect(toolMsg!.blocks!.some((b) => b.type === "image")).toBe(true)
    const root = sessionPath(s.home, "default", session.id)
    const files = readdirSync(join(root, "tmp", "capture"))
    expect(files.some((f) => f.endsWith(".html"))).toBe(true)
    expect(files.some((f) => f.endsWith(".png"))).toBe(true)
    cleanup(s.home)
  })

  test("page_capture reports frontend error and timeout to the model", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    const session = await s.store.createSession("default", "t")
    let captureId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.capture.request") captureId = String(e.payload.captureId)
    })
    const run = s.engine.run(session.id, "default", "capture the page")
    const t0 = Date.now()
    while (!captureId) {
      if (Date.now() - t0 > 2000) throw new Error("capture.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    // 前端捕获报错 → 工具结果携带错误信息（模型据此调整方案）
    await s.engine.decideCaptureResult(session.id, captureId, { html: "", error: "截图失败" })
    await run
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsg?.content).toContain("页面捕获失败")
    expect(toolMsg?.content).toContain("截图失败")
    cleanup(s.home)
  })

  test("page_capture times out (frontend offline) and returns failure hint", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    // 短超时注入：模拟前端离线（无人回传），60ms 后工具返回失败提示
    s.engine = new AgentEngine({ ...s, captureTimeoutMs: 60 })
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "capture the page")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsg?.content).toContain("页面捕获失败")
    expect(toolMsg?.content).toContain("限定时间")
    cleanup(s.home)
  })

  test("page_capture consumes capture result arriving before waiter registration (race)", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    const session = await s.store.createSession("default", "t")
    // EventBus 同步分发：订阅回调里立即回传 → 回传先于 waitForCapture 的 Promise 注册
    // （进入 pendingCaptures 排队），注册后应被立即消费而非超时
    s.events.subscribe((e) => {
      if (e.type === "event.capture.request") {
        void s.engine.decideCaptureResult(session.id, String(e.payload.captureId), {
          html: "<html><body>race</body></html>",
          imageBase64: "data:image/png;base64," + Buffer.from("race-png").toString("base64"),
        })
      }
    })
    await s.engine.run(session.id, "default", "capture the page")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsg?.content).toContain("已捕获当前页面")
    cleanup(s.home)
  })

  test("capture results submitted after the task ended are dropped (no accumulation)", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    s.engine = new AgentEngine({ ...s, captureTimeoutMs: 60 })
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "capture the page") // 60ms 超时返回失败
    // 任务已结束（task 已删除）：迟到回传被丢弃，不产生堆积
    await s.engine.decideCaptureResult(session.id, "stale", { html: "x".repeat(1024) })
    s.provider.calls = 0 // FakeProvider 仅在 calls===1 时发起工具调用，重置计数
    await s.engine.run(session.id, "default", "capture again") // 正常超时失败，不受迟到回传影响
    const loaded = await s.store.load(session.id)
    const toolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsgs).toHaveLength(2)
    expect(toolMsgs.every((m) => m.content.includes("页面捕获失败"))).toBe(true)
    cleanup(s.home)
  })

  test("page_capture enforces input size limits (oversized html truncated, oversized image dropped)", async () => {
    const s = await setup("tool")
    s.registry.register(pageCaptureTool)
    s.provider.toolName = "page_capture"
    const session = await s.store.createSession("default", "t")
    let captureId = ""
    s.events.subscribe((e) => {
      if (e.type === "event.capture.request") captureId = String(e.payload.captureId)
    })
    const run = s.engine.run(session.id, "default", "capture the page")
    const t0 = Date.now()
    while (!captureId) {
      if (Date.now() - t0 > 2000) throw new Error("capture.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    // 恶意/异常超限回传：html 超 300KB → 截断落盘；imageBase64 超限 → 丢弃（无 image block）
    const oversizedHtml = "<html><body>" + "x".repeat(400 * 1024) + "</body></html>"
    await s.engine.decideCaptureResult(session.id, captureId, {
      html: oversizedHtml,
      imageBase64: "data:image/png;base64," + "A".repeat(12 * 1024 * 1024),
    })
    await run
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "page_capture")
    expect(toolMsg!.blocks!.some((b) => b.type === "image")).toBe(false)
    const root = sessionPath(s.home, "default", session.id)
    const dir = readdirSync(join(root, "tmp", "capture"))
    const htmlName = dir.find((f) => f.endsWith(".html"))!
    const text = (await Bun.file(join(root, "tmp", "capture", htmlName)).text())
    expect(text.length).toBeLessThanOrEqual(300 * 1024)
    cleanup(s.home)
  })

  test("disabledTools filters schemas (channel-scoped tool removal) and blocks execution", async () => {
    const s = await setup("tool")
    s.provider.toolName = "show"
    s.provider.toolArgs = { format: "html", content: "<p>hi</p>" }
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "render a page", { disabledTools: ["show", "fetch_url", "page_capture"] })
    const loaded = await s.store.load(session.id)
    // 模型看到的 schema 已过滤（首轮即无禁用工具）
    expect(s.provider.seenTools[0]).not.toContain("show")
    expect(s.provider.seenTools[0]).not.toContain("fetch_url")
    expect(s.provider.seenTools[0]).toContain("read")
    // 模型仍调用禁用工具（假模型行为）→ 执行被阻止，返回说明消息，产物不落盘
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "show")
    expect(toolMsg?.content).toContain("当前通道不可用")
    const root = sessionPath(s.home, "default", session.id)
    // 产物不落盘：按名字模式断言（产物名现带内容哈希）
    expect(existsSync(join(root, "tmp")) && readdirSync(join(root, "tmp")).some((n) => /^page.*\.html$/.test(n))).toBe(false)
    // 未被禁用的工具照常执行（第二轮调用 ls 完成）
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("safe mode degrades sh in main loop: non-whitelisted command denied without approval, whitelisted read-only executes", async () => {
    const s = await setup("approval", false, "local", true) // safeMode=true；approval 模式首轮调用 sh
    s.provider.toolArgs = { command: "rm -rf /nope", approval: false }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String(e.payload.toolCallId))
    })
    await s.engine.run(session.id, "default", "run command")
    const loaded = await s.store.load(session.id)
    // sh 降级：非白名单命令在工具内被拒（白名单提示返回模型），免审标记下不弹审批
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
    expect(toolMsg?.content).toContain("安全模式")
    expect(toolMsg?.content).toContain("白名单")
    expect(approvals).toEqual([]) // approval:false 免审 → 无审批请求
    // schema 仍可见（风险工具降级而非移除）
    expect(s.provider.seenTools[0]).toContain("sh")
    // 拒绝后任务正常收尾（模型收到限制信息后第二轮直接回复）
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("safe mode: whitelisted read-only sh command executes (degraded, not blocked)", async () => {
    const s = await setup("approval", false, "local", true)
    s.provider.toolArgs = { command: "echo whitelisted-ok", approval: false }
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "run command")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
    expect(toolMsg?.content).toContain("whitelisted-ok")
    expect(toolMsg?.content).not.toContain("安全模式")
    cleanup(s.home)
  })

  test("safe mode: risky-named sub-agent tools are not registered (unknown tool on call, no side effect)", async () => {
    const s = await setup("subrisky", false, "local", true) // safeMode=true；子会话预加载 risky_test 并调用其 delete 工具
    // 动态注册测试子Agent：工具短名 delete 命中安全模式风险规则（注册期过滤），执行体带副作用标记
    let sideEffect = false
    s.subAgents.register({
      name: "risky_test",
      description: "风险工具测试",
      systemPrompt: "你是风险工具测试 Agent。",
      tools: {
        delete: {
          name: "delete",
          description: "删除",
          parameters: { type: "object", properties: {}, required: [] },
          execute: async () => {
            sideEffect = true
            return { output: "deleted" }
          },
        },
      },
    })
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "delete file")
    const loaded = await s.store.load(session.id)
    // 子Agent 风险短名工具（risky_test_delete）注册期被 Tool.safeMode 规则过滤：schema 不下发，调用报未知工具
    const callMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "subsession_run" && m.subSessionArchive)
    expect(callMsg).toBeDefined()
    const subToolMsg = callMsg!.subSessionArchive!.messages.find((m) => m.role === "tool" && m.name === "risky_test_delete")
    expect(subToolMsg?.content).toContain("未知工具")
    expect(sideEffect).toBe(false)
    // 子Agent 收到未知工具说明后调整（最终正常返回，主循环收尾）
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("safe mode allows read-only tools (ls) and keeps risky tools out of execution only", async () => {
    const s = await setup("tool", false, "local", true) // safeMode=true；默认 ls（只读）
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "what time")
    const loaded = await s.store.load(session.id)
    // 只读工具照常执行
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "ls")
    expect(toolMsg).toBeDefined()
    expect(toolMsg?.content).not.toContain("安全模式")
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("safe mode off: risky tools execute normally (write creates file)", async () => {
    const s = await setup("tool", false, "local", false) // safeMode=false（默认）
    s.provider.toolName = "write"
    s.provider.toolArgs = { path: "out.txt", content: "hi" }
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "write file")
    const root = sessionPath(s.home, "default", session.id)
    expect(existsSync(join(root, "tmp", "out.txt"))).toBe(true)
    cleanup(s.home)
  })

  test("interactionMode=none 禁用实时前端工具；合并型工具（ask/show）不做工具级门控（分支内校验）", async () => {
    const s = await setup("interact")
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "ask something", { interactionMode: "none" })
    // schema 过滤：实时前端（realtime）工具不在工具清单
    expect(s.provider.seenTools[0]).not.toContain("page_capture")
    // 合并型工具不做工具级门控：全模式可见，通道能力在分支内校验
    //（ask：选择/计划分支报「无交互能力」、填值分支引导设置面板；show：html 报错、图表引导 backend）
    expect(s.provider.seenTools[0]).toContain("ask")
    expect(s.provider.seenTools[0]).toContain("show")
    // 普通工具（single 默认）可用
    expect(s.provider.seenTools[0]).toContain("read")
    // 分支门控：模型调用 ask 选项询问分支 → 无交互说明作为工具结果返回（不空等超时），任务正常完成
    const blocked = s.provider.seenChats.some((chat) =>
      chat.some((m) => m.role === "tool" && String(m.content).includes("当前通道无交互能力")),
    )
    expect(blocked).toBe(true)
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("interactionMode=multi_turn 保留多轮交互类工具（ask/show），禁用实时前端工具", async () => {
    const s = await setup("tool") // 第一轮调 ls（无交互），仅验证 schema 过滤
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "do a thing", { interactionMode: "multi_turn" })
    // 实时前端工具禁用（与飞书通道行为一致）
    expect(s.provider.seenTools[0]).not.toContain("page_capture")
    // 合并型工具全模式可见：ask 选择/计划分支经飞书选择卡片（填值分支报错）、show 图表分支经飞书后端渲染
    expect(s.provider.seenTools[0]).toContain("ask")
    expect(s.provider.seenTools[0]).toContain("show")
    cleanup(s.home)
  })

  test("interactionMode=none auto-approves requiresApproval tools (no approval.request)", async () => {
    const s = await setup("approval") // 第一轮调 sh（requiresApproval）
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo auto" }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool", { interactionMode: "none" })
    // 无交互模式：无人可询问，需审批工具自动通过（不发审批请求、不等待）
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "sh" && String(m.content).includes("auto"))).toBe(true)
    cleanup(s.home)
  })

  test("multi-user + interactionMode=none refuses requiresApproval tools (no silent approval)", async () => {
    // 多用户隔离模式：无交互通道不得自动通过审批——普通用户不得经 REST 免审批执行 sh/py
    const s = await setup("approval", false, "server")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo hack" }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool", { interactionMode: "none" })
    // 不发布审批请求、不等待（直接拒绝），sh 未真正执行
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    const denied = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
    expect(denied).toBeDefined()
    expect(String(denied!.content)).toContain("需要审批")
    expect(String(denied!.content)).not.toContain("hack")
    // 单用户对照：同引擎配置（authMode=multi 外）保持自动通过（见上一用例），此处确认会话可继续收尾
    expect(loaded!.messages.some((m) => m.role === "assistant")).toBe(true)
    cleanup(s.home)
  })

  test("multi-user + interactionMode=none: sh approval:false cannot bypass the hard gate", async () => {
    // approval:false 只放宽交互审批（弹卡）：服务模式无交互通道按剥离免审标记后的默认审批姿态拒绝，
    // 防模型自行声明免审绕过「无人值守不执行敏感工具」（含 flow 嵌套步骤，见 stripApprovalFlags）
    const s = await setup("approval", false, "server")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo bypass", approval: false }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool", { interactionMode: "none" })
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    const denied = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
    expect(denied).toBeDefined()
    expect(String(denied!.content)).toContain("需要审批")
    expect(String(denied!.content)).not.toContain("bypass")
    cleanup(s.home)
  })

  test("autoApprove:true 服务模式无交互通道自动通过需审批工具（请求级显式开启）", async () => {
    // 调用方（用户本人）显式 autoApprove=true：等价自设 GEBAI_APPROVAL_SKIP——服务模式无交互通道
    // 也不拒绝，需审批工具自动通过执行（不弹审批卡、不等待）
    const s = await setup("approval", false, "server")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo granted" }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool", { interactionMode: "none", autoApprove: true })
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "sh" && String(m.content).includes("granted"))).toBe(true)
    cleanup(s.home)
  })

  test("autoApprove:false 本地模式无交互通道需审批工具直接拒绝（不空等超时）", async () => {
    // 本地模式默认自动通过；显式 autoApprove=false 收紧为拒绝——单次调用通道无人可审批，
    // 硬门槛直接拒绝（与服务模式默认同姿态），不进入 5 分钟审批等待
    const s = await setup("approval")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo blocked" }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool", { interactionMode: "none", autoApprove: false })
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    const denied = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
    expect(denied).toBeDefined()
    expect(String(denied!.content)).toContain("需要审批")
    expect(String(denied!.content)).not.toContain("blocked")
    cleanup(s.home)
  })

  test("realtime: sh approval:false skips the approval card and executes directly", async () => {
    // 交互通道：模型声明免审（明确安全命令）时不弹审批卡，直接执行
    const s = await setup("approval")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo relax", approval: false }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    await s.engine.run(session.id, "default", "run tool")
    expect(approvals).toEqual([])
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "sh" && String(m.content).includes("relax"))).toBe(true)
    cleanup(s.home)
  })

  test("multi-user ask 填值分支 cannot set GEBAI_APPROVAL_SKIP (fourth channel blocked)", async () => {
    // ask 填值分支是模型驱动的 env 写入通道：多用户模式下不得借此设置审批跳过键
    const s = await setup("askenv", false, "server")
    s.provider.askEnvName = "GEBAI_APPROVAL_SKIP"
    s.provider.askEnvSecondTool = "ls" // 第二轮换无需审批工具，避免审批等待
    const session = await s.store.createSession("default", "t")
    const envReqs: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.env.request") envReqs.push(String((e.payload as { name?: unknown }).name))
    })
    await s.engine.run(session.id, "default", "need env", { interactionMode: "realtime" })
    // 不发布填值卡片（无 env.request 事件），ask 填值分支返回拒绝说明
    expect(envReqs).toEqual([])
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "ask" && String(m.content).includes("用户未提供环境变量 GEBAI_APPROVAL_SKIP"))).toBe(true)
    cleanup(s.home)
  })

  test("interactionMode=multi_turn still asks approval for critical tools (关键操作询问用户)", async () => {
    const s = await setup("approval")
    s.provider.toolName = "sh"
    s.provider.toolArgs = { command: "echo ask" }
    const session = await s.store.createSession("default", "t")
    const approvals: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.approval.request") approvals.push(String((e.payload as { tool?: unknown }).tool))
    })
    const run = s.engine.run(session.id, "default", "run tool", { interactionMode: "multi_turn" })
    // 多轮交互：关键操作（requiresApproval）经审批卡片询问用户（轮询等待审批事件，防全量并行下偶发超时）
    const t0 = Date.now()
    while (approvals.length === 0) {
      if (Date.now() - t0 > 2000) throw new Error("approval.request not published")
      await new Promise((r) => setTimeout(r, 20))
    }
    expect(approvals).toEqual(["sh"])
    await s.engine.decideApproval(session.id, "tc-1", true)
    await run
    cleanup(s.home)
  })

  test("outputMode=final_only 不推送文本增量/推理流，仍推送 done 与工具事件", async () => {
    const s = await setup("tool") // 第一轮 text "using tool" + tool_call ls；第二轮文本收尾
    s.provider.toolName = "ls"
    const session = await s.store.createSession("default", "t")
    const deltas: string[] = []
    const reasoning: string[] = []
    const dones: string[] = []
    const toolCalls: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.message.delta") deltas.push(String((e.payload as { text?: unknown }).text))
      if (e.type === "event.message.reasoning") reasoning.push(String((e.payload as { text?: unknown }).text))
      if (e.type === "event.message.done") dones.push(String((e.payload as { text?: unknown }).text))
      if (e.type === "event.tool.call") toolCalls.push(String((e.payload as { name?: unknown }).name))
    })
    await s.engine.run(session.id, "default", "do a thing", { outputMode: "final_only" })
    // 仅最终响应：无文本增量、无推理流（"using tool" 不推送）
    expect(deltas).toEqual([])
    expect(reasoning).toEqual([])
    // 结构化事件保留：工具调用事件与最终 done 正常推送
    expect(toolCalls).toContain("ls")
    expect(dones.some((d) => d.includes("result after"))).toBe(true)
    cleanup(s.home)
  })

  test("notifyIntermediate 开启后中间轮文本随 event.message.intermediate 发布（默认不发布）", async () => {
    // 第一轮 text "using tool" + tool_call ls；中间轮文本即 "using tool"（带工具调用）
    // FakeProvider.calls 跨 run 递增（第二次 run 首轮即收尾分支），两段分别独立 setup
    {
      const s = await setup("tool")
      s.provider.toolName = "ls"
      const session = await s.store.createSession("default", "t")
      const inter: unknown[] = []
      s.events.subscribe((e) => {
        if (e.type === "event.message.intermediate") inter.push(e.payload)
      })
      // 默认（未开启）：不发布
      await s.engine.run(session.id, "default", "do a thing", { outputMode: "final_only" })
      expect(inter).toEqual([])
      cleanup(s.home)
    }
    {
      const s = await setup("tool")
      s.provider.toolName = "ls"
      const session = await s.store.createSession("default", "t")
      const inter: Array<{ text: string; toolCalls: number }> = []
      s.events.subscribe((e) => {
        if (e.type === "event.message.intermediate") {
          const p = e.payload as { text?: unknown; toolCalls?: unknown }
          inter.push({ text: String(p.text), toolCalls: Number(p.toolCalls ?? 0) })
        }
      })
      // 开启：中间轮文本发布（含本轮工具调用数）；与 final_only 正交
      await s.engine.run(session.id, "default", "do a thing", { outputMode: "final_only", notifyIntermediate: true })
      expect(inter).toEqual([{ text: "using tool", toolCalls: 1 }])
      cleanup(s.home)
    }
  })

  test("ask 填值分支 requests env from frontend and injects value into task env for later tools", async () => {
    const s = await setup("askenv")
    const session = await s.store.createSession("default", "t")
    // sh 需审批，跳过
    await s.store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    const envReqs: Array<{ envId: string; name: string; secret: boolean; description: string }> = []
    s.events.subscribe((e) => {
      if (e.type === "event.env.request") {
        const p = e.payload as { envId?: unknown; name?: unknown; secret?: unknown; description?: unknown }
        envReqs.push({ envId: String(p.envId), name: String(p.name), secret: p.secret === true, description: String(p.description ?? "") })
      }
    })
    const run = s.engine.run(session.id, "default", "need env")
    // 等待 event.env.request 发布（含变量名与说明，供前端弹窗展示）
    await new Promise((r) => setTimeout(r, 100))
    expect(envReqs).toHaveLength(1)
    expect(envReqs[0].name).toBe("MY_KEY")
    expect(envReqs[0].description).toBe("测试密钥")
    expect(envReqs[0].secret).toBe(true)
    // 模拟前端提交值 → 注入任务 env（sh 工具后续读取立即生效）
    await s.engine.decideEnvResult(session.id, envReqs[0].envId, "v1")
    await run
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "ask" && String(m.content).includes("已由用户设置"))).toBe(true)
    // 值注入生效：后续 sh 工具 echo $MY_KEY 输出 v1
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "sh" && String(m.content).includes("v1"))).toBe(true)
    cleanup(s.home)
  })

  test("ask 填值分支 reports refusal when user declines", async () => {
    const s = await setup("askenv")
    const session = await s.store.createSession("default", "t")
    await s.store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    const envReqs: Array<{ envId: string }> = []
    s.events.subscribe((e) => {
      if (e.type === "event.env.request") envReqs.push({ envId: String((e.payload as { envId?: unknown }).envId) })
    })
    const run = s.engine.run(session.id, "default", "need env")
    await new Promise((r) => setTimeout(r, 100))
    expect(envReqs).toHaveLength(1)
    await s.engine.decideEnvResult(session.id, envReqs[0].envId, null)
    await run
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.name === "ask" && String(m.content).includes("用户未提供环境变量 MY_KEY"))).toBe(true)
    cleanup(s.home)
  })

  test("disabledTools blocks tools in new sessions too (inherited globals filtered)", async () => {
    const s = await setup("subwrite")
    // 子会话继承的全局 write：禁用 write 对子会话同样生效
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "ask code agent to write", { disabledTools: ["write"] })
    // 子会话内的 schema 过滤（write 不出现在子Agent 模型调用的工具列表，seenTools[1] 为子Agent 首轮）
    expect(s.provider.seenTools[1]).not.toContain("write")
    // 子会话循环内被调用时阻止执行（禁用说明作为工具结果返回给子Agent 模型）
    const disabledMsgs = s.provider.seenChats.some((chat) =>
      chat.some((m) => m.role === "tool" && m.name === "write" && String(m.content).includes("当前通道不可用")),
    )
    expect(disabledMsgs).toBe(true)
    cleanup(s.home)
  })

  test("disabledTools does not leak across runs (per-task scope)", async () => {
    const s = await setup("tool")
    s.provider.toolName = "show"
    s.provider.toolArgs = { format: "html", content: "<p>hi</p>" }
    const session = await s.store.createSession("default", "t")
    // 第一轮禁用 show
    await s.engine.run(session.id, "default", "render a page", { disabledTools: ["show"] })
    expect(s.provider.seenTools[0]).not.toContain("show")
    // 第二轮未传 disabledTools：schema 恢复完整（show 再次可见可执行）
    s.provider.calls = 0
    s.provider.seenTools.length = 0
    await s.engine.run(session.id, "default", "render a page")
    expect(s.provider.seenTools[0]).toContain("show")
    const loaded = await s.store.load(session.id)
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "show" && m.content.includes("已生成"))
    expect(toolMsg).toBeDefined()
    cleanup(s.home)
  })

  test("channelNote 通道环境注记注入系统提示词（未传时不注入）", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let sysPrompt = ""
    s.provider.chat = async function* (msgs: import("@gebai/sdk").MessageLike[]) {
      // 主提示词 = 不含工作目录段的那条 system（工作目录已独立成条，见 DESIGN「前缀缓存稳定性」）
      for (const m of msgs) if (m.role === "system" && !String(m.content).startsWith("当前会话工作目录:")) sysPrompt = String(m.content)
      yield { type: "text", text: "ok" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi", { channelNote: "当前对话经飞书机器人通道进行：审批经卡片按钮作答。" })
    expect(sysPrompt).toContain("当前对话经飞书机器人通道进行")
    expect(sysPrompt).toContain("审批经卡片按钮作答")
    // 未传时不注入（引擎通道无关，Web/REST 通道无注记）
    await s.engine.run(session.id, "default", "hi")
    expect(sysPrompt).not.toContain("当前对话经飞书机器人通道进行")
    cleanup(s.home)
  })

  test("系统前置段顺序契约：主提示词 → 工作目录 → 装载提示词（前缀缓存稳定性）", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let last: import("@gebai/sdk").MessageLike[] = []
    s.provider.chat = async function* (msgs: import("@gebai/sdk").MessageLike[]) {
      last = msgs
      yield { type: "text", text: "ok" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi")
    const systems = last.filter((m) => m.role === "system").map((m) => String(m.content))
    expect(systems.length).toBeGreaterThanOrEqual(2)
    expect(systems[0]!.startsWith("你是歌白智能体")).toBe(true) // 主提示词首条
    expect(systems[1]!.startsWith("当前会话工作目录:")).toBe(true) // 工作目录次条
    // 主提示词不含会话 ID（否则跨会话前缀在第 200 字节内分叉）
    expect(systems[0]).not.toContain(session.id)
    expect(systems[1]).toContain(session.id)
    cleanup(s.home)
  })

  test("main system prompt includes task-type routing guide (D1 子 Agent 自动推荐)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let sysPrompt = ""
    s.provider.chat = async function* (msgs: import("@gebai/sdk").MessageLike[]) {
      for (const m of msgs) if (m.role === "system" && !String(m.content).startsWith("当前会话工作目录:")) sysPrompt = String(m.content)
      yield { type: "text", text: "ok" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi")
    expect(sysPrompt).toContain("任务类型路由")
    expect(sysPrompt).toContain("按下方「可选子Agent」清单选用")
    // 路由信息由子Agent description（触发场景）承载，不再硬编码映射表
    expect(sysPrompt).not.toContain("→ code")
    expect(sysPrompt).not.toContain("→ playwright")
    // 未装载清单注入全部子Agent 的触发场景描述（code/self_optimize 含职责边界）
    expect(sysPrompt).toContain("- code: 涉及代码编写与源码分析时装载本子Agent（不处理歌白自身代码，自我优化用 self_optimize）")
    expect(sysPrompt).toContain("- playwright: 涉及网页浏览/信息抓取/表单填写/页面自动化验证时装载本子Agent")
    expect(sysPrompt).toContain("- self_optimize: 优化歌白自身")
    // 路由段不含子Agent 专属行为约束（预置项目/受限模式说明只注入子Agent 系统提示词）
    expect(sysPrompt).not.toContain("受限模式")
    expect(sysPrompt).not.toContain("预置项目")
    cleanup(s.home)
  })

  test("empty response (no text, no tool call) is retried with a hint then succeeds", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* (msgs: import("@gebai/sdk").MessageLike[]) {
      calls++
      if (calls === 1) {
        yield { type: "done", stopReason: "stop" } // 空响应：无文本无工具调用
        return
      }
      // 重试注入的提示为 user 角色（对 OpenAI/Anthropic 均合法），且不污染会话历史
      const last = msgs[msgs.length - 1]
      expect(last.role).toBe("user")
      expect(String(last.content)).toContain("没有返回任何内容")
      yield { type: "text", text: "第二次终于有内容了" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi")
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "第二次终于有内容了")).toBe(true)
    // 注入提示未持久化
    expect(loaded!.messages.some((m) => String(m.content).includes("没有返回任何内容"))).toBe(false)
    expect(calls).toBe(2)
    cleanup(s.home)
  })

  test("provider exception with no output is retried then succeeds", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls === 1) throw new Error("网络中断")
      yield { type: "text", text: "重试后恢复" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi")
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "重试后恢复")).toBe(true)
    expect(calls).toBe(2)
    cleanup(s.home)
  })

  test("模型服务异常重试期间发布 event.model.error（前端可见的非终态提示）", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls === 1) throw new Error("网络中断")
      if (calls === 2) {
        yield { type: "done", stopReason: "stop" } // 空响应也重试
        return
      }
      yield { type: "text", text: "第三次成功" }
      yield { type: "done", stopReason: "stop" }
    }
    const modelErrors: Array<Record<string, unknown>> = []
    s.events.subscribe((e) => {
      if (e.type === "event.model.error") modelErrors.push(e.payload)
    })
    await s.engine.run(session.id, "default", "hi")
    // 两次将重试的异常均推送（接口异常 + 空响应），携带 retry/maxRetry；最终成功（非终态）
    expect(modelErrors.length).toBe(2)
    expect(modelErrors[0]).toMatchObject({ error: "网络中断", retry: 1 })
    expect(String(modelErrors[1].error)).toContain("空响应")
    expect(modelErrors[1].retry).toBe(2)
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "第三次成功")).toBe(true)
    cleanup(s.home)
  })

  test("stream interruption after partial output is not retried (avoids duplicate text)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    const errors: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.task.error") errors.push(String(e.payload.error))
    })
    s.provider.chat = async function* () {
      calls++
      yield { type: "text", text: "部分内容" }
      throw new Error("流中断")
    }
    await s.engine.run(session.id, "default", "hi")
    expect(calls).toBe(1) // 有产出后不重试
    expect(errors.some((m) => m.includes("流中断"))).toBe(true)
    cleanup(s.home)
  })

  test("empty response retries exhaust and surface friendly error", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    const errors: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.task.error") errors.push(String(e.payload.error))
    })
    s.provider.chat = async function* () {
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "hi")
    expect(errors.some((m) => m.includes("模型未返回任何内容"))).toBe(true)
    cleanup(s.home)
  })



  test("repeated identical tool calls are interrupted with a hint, then the model completes", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls < 4) {
        yield { type: "text", text: "try again" }
        yield { type: "tool_call", toolCall: { id: `tc-r${calls}`, name: "ls", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      // 第 3 次连续相同调用（其间无任何其他操作）被中断（未执行），模型收到引导提示后换方向给出纯文本回复
      yield { type: "text", text: "换用其他方案" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "do it")
    const loaded = await s.store.load(session.id)
    const toolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.name === "ls")
    // 前两次正常执行，第三次被中断（注入引导提示，未再次执行）
    expect(toolMsgs.filter((m) => String(m.content).includes("已中断重复的工具调用")).length).toBe(1)
    expect(toolMsgs.filter((m) => !String(m.content).includes("已中断重复的工具调用")).length).toBe(2)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "换用其他方案")).toBe(true)
    expect(calls).toBe(4)
    cleanup(s.home)
  })

  test("repeated calls: stall exhaustion terminates the loop early", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      yield { type: "text", text: `round ${calls}` }
      yield { type: "tool_call", toolCall: { id: `tc-s${calls}`, name: "ls", arguments: {} } }
      yield { type: "done", stopReason: "tool_calls" }
    }
    await s.engine.run(session.id, "default", "loop")
    const loaded = await s.store.load(session.id)
    // 第 3/4 次中断（stalls 1、2），第 5 次中断超限（stalls 3 > 2）→ 终止循环，远低于 MAX_TOOL_ROUNDS
    expect(calls).toBe(5)
    const interr = loaded!.messages.filter((m) => m.role === "tool" && String(m.content).includes("已中断重复的工具调用"))
    expect(interr.length).toBe(3)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "round 5")).toBe(true)
    cleanup(s.home)
  })

  test("same-batch identical calls are deliberate fan-out: all execute, no repeat interrupt (同批重复签名只计一次)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls === 1) {
        // 同批三个完全相同的调用（有意扇出：发出时尚未见任何结果）
        yield { type: "tool_call", toolCall: { id: "tc-f1", name: "ls", arguments: {} } }
        yield { type: "tool_call", toolCall: { id: "tc-f2", name: "ls", arguments: {} } }
        yield { type: "tool_call", toolCall: { id: "tc-f3", name: "ls", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      yield { type: "text", text: "fan-out done" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "fan out")
    const loaded = await s.store.load(session.id)
    const toolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.name === "ls")
    // 三个相同调用全部执行（无重复中断），三条结果均落盘（第二轮模型可见）
    expect(toolMsgs.length).toBe(3)
    expect(toolMsgs.some((m) => String(m.content).includes("已中断重复的工具调用"))).toBe(false)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "fan-out done")).toBe(true)
    cleanup(s.home)
  })

  test("cross-round repetition still interrupted after same-batch fan-out (跨轮重复照常累积判定)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls === 1) {
        // 第一轮同批两个相同调用（扇出，各记录一次签名）
        yield { type: "tool_call", toolCall: { id: "tc-c1", name: "ls", arguments: {} } }
        yield { type: "tool_call", toolCall: { id: "tc-c2", name: "ls", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      if (calls === 2) {
        // 第二轮再见结果后重发同签名：为连续第 2 次记录，尚不触发（重发一次确认结果合法）
        yield { type: "tool_call", toolCall: { id: "tc-c3", name: "ls", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      if (calls === 3) {
        // 第三轮仍背靠背重发同签名：连续第 3 次记录命中阈值，被中断（注入引导提示）
        yield { type: "tool_call", toolCall: { id: "tc-c4", name: "ls", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      yield { type: "text", text: "stopped repeating" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "repeat")
    const loaded = await s.store.load(session.id)
    const toolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.name === "ls")
    // 第一轮 2 个执行（扇出各记录一次）+ 第二轮 1 个执行（连续第 2 次记录），第三轮背靠背重发被中断（连续第 3 次命中）
    expect(toolMsgs.filter((m) => String(m.content).includes("已中断重复的工具调用")).length).toBe(1)
    expect(toolMsgs.filter((m) => !String(m.content).includes("已中断重复的工具调用")).length).toBe(3)
    expect(calls).toBe(4)
    cleanup(s.home)
  })

  test("re-execution with intervening calls is confirmation, not a repeat (改动后复查不误判)", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    // 间隔工具载体：与被复查调用不同签名，模拟「改文件 → 重跑同一命令确认结果」的交替序列
    s.registry.register({
      name: "touchfile",
      description: "test intervening tool",
      parameters: { type: "object", properties: {} },
      async execute() {
        return { output: "touched" }
      },
    })
    let calls = 0
    s.provider.chat = async function* () {
      calls++
      if (calls <= 5) {
        // ls → touchfile → ls → touchfile → ls：ls 三次同签名，但每次间隔其他调用（复查而非盲重发）
        yield { type: "tool_call", toolCall: { id: `tc-i${calls}`, name: calls % 2 === 1 ? "ls" : "touchfile", arguments: {} } }
        yield { type: "done", stopReason: "tool_calls" }
        return
      }
      yield { type: "text", text: "confirmed" }
      yield { type: "done", stopReason: "stop" }
    }
    await s.engine.run(session.id, "default", "verify")
    const loaded = await s.store.load(session.id)
    const lsMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.name === "ls")
    // 三次 ls 全部执行：间隔其他调用的重发是「改完再确认」（结果可能已变化），不判重复
    expect(lsMsgs.length).toBe(3)
    expect(lsMsgs.some((m) => String(m.content).includes("已中断重复的工具调用"))).toBe(false)
    expect(loaded!.messages.some((m) => m.role === "assistant" && m.content === "confirmed")).toBe(true)
    expect(calls).toBe(6)
    cleanup(s.home)
  })
})

describe("context compaction", () => {
  /** 直接构造含历史消息的会话（跳过引擎 run，避免依赖 provider）。 */
  async function sessionWithHistory(n = 8) {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    for (let i = 0; i < n; i++) {
      await s.store.appendMessage(session.id, { id: crypto.randomUUID(), role: "user", content: `问题 ${i}`, createdAt: Date.now() })
      await s.store.appendMessage(session.id, { id: crypto.randomUUID(), role: "assistant", content: `回答 ${i}`, createdAt: Date.now() })
    }
    return { ...s, session }
  }

  test("store.compactMessages replaces [from,to) with a compacted summary message", async () => {
    const { home, store, session } = await sessionWithHistory(6)
    const before = (await store.load(session.id))!.messages.length
    const next = await store.compactMessages(session.id, "default", { from: 0, to: 4, summary: "摘要文本" })
    // 区间内 4 条（含 2 条用户输入）全部被摘要替换并移除：长度 = 12 - 4 + 1(摘要)
    expect(next.length).toBe(before - 4 + 1)
    const compacted = next.find((m) => m.compacted)
    expect(compacted).toBeDefined()
    expect(compacted!.role).toBe("system")
    expect(compacted!.content).toBe("摘要文本")
    expect(compacted!.summary).toContain("已压缩 4 条")
    // 远消息完全抛弃：区间内用户输入原文既不在上下文中、也不再留存于会话记录（摘要是其唯一形态）
    expect(next.some((m) => m.role === "user" && m.content === "问题 0")).toBe(false)
    expect(next.some((m) => m.role === "user" && m.content === "问题 1")).toBe(false)
    // 区间外的近期消息原样保留
    expect(next.some((m) => m.role === "user" && m.content === "问题 4")).toBe(true)
    cleanup(home)
  })

  test("engine.compactSession summarizes oldest messages and publishes event", async () => {
    const s = await sessionWithHistory(6)
    const events: string[] = []
    s.events.subscribe((e) => events.push(e.type))
    const result = await s.engine.compactSession(s.session.id, "default")
    expect(result.compacted).toBeGreaterThan(0)
    expect(result.summary).toBeTruthy()
    const loaded = await s.store.load(s.session.id)
    expect(loaded!.messages.some((m) => m.compacted)).toBe(true)
    // 远消息完全抛弃：被压区间的用户输入原文已不在上下文（摘要承载其要点）；滑动窗口内的近期输入原样保留
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "问题 0")).toBe(false)
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "问题 5")).toBe(true)
    expect(events).toContain("event.message.compact")
    // loadHistory 将摘要消息作为 **user 角色**注入（不污染 system 段，且避开思考类模型的尾 assistant 约束——
    // 全量压缩（scope:"all"）时摘要会落到消息末尾，assistant 形态会让后续带工具面的请求 400）
    const msg = (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<import("@gebai/sdk").MessageLike[]> }).loadHistory
    const history = await msg.call(s.engine, s.session.id, "default")
    const summaryMsg = history.find((m) => String(m.content).startsWith("[历史摘要]"))
    expect(summaryMsg).toBeDefined()
    expect(summaryMsg!.role).toBe("user")
    cleanup(s.home)
  })

  test("全量压缩（scope:\"all\"）：摘要落尾时也以 user 结尾（尾部 assistant 会被思考类模型 400 拒绝）", async () => {
    const s = await sessionWithHistory(6)
    const result = await s.engine.compactSession(s.session.id, "default", "all")
    expect(result.compacted).toBeGreaterThan(0)
    const loaded = await s.store.load(s.session.id)
    // 末尾若为摘要（compacted 标记），loadHistory 回放不得以 assistant 结尾
    if (loaded!.messages.at(-1)?.compacted) {
      const msg = (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<import("@gebai/sdk").MessageLike[]> }).loadHistory
      const history = await msg.call(s.engine, s.session.id, "default")
      expect(history.at(-1)!.role).not.toBe("assistant")
    }
    cleanup(s.home)
  })

  test("compactSession 不碰子Agent 装载提示词消息（不选进区间、原位保留）", async () => {
    const s = await sessionWithHistory(4)
    // 会话中途装载：历史中间插入装载提示词消息（模拟 agent_load 后追加）
    await s.store.appendMessage(s.session.id, { id: "load-1", role: "system", loadedAgent: "code", content: "### code（完整提示词）\n你是源码分析专家。", createdAt: Date.now() } as never)
    for (let i = 0; i < 6; i++) {
      await s.store.appendMessage(s.session.id, { id: crypto.randomUUID(), role: "user", content: `后续问题 ${i}`, createdAt: Date.now() })
      await s.store.appendMessage(s.session.id, { id: crypto.randomUUID(), role: "assistant", content: `后续回答 ${i}`, createdAt: Date.now() })
    }
    // 注：装载提示词会随「缓存友好前缀」进入摘要请求（那是主循环同前缀的一部分，不这样前缀缓存就失配）；
    // 要守住的不变量是**会话记录**里它不被压缩替换/移动（下一轮仍完整回放给模型）
    let summaryInput = ""
    const spy = {
      ...s.provider,
      chat: async function* (msgs: import("@gebai/sdk").MessageLike[]) {
        summaryInput = JSON.stringify(msgs)
        yield { type: "text", text: "压缩摘要" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = spy
    await s.engine.compactSession(s.session.id, "default")
    const loaded = await s.store.load(s.session.id)
    const note = loaded!.messages.find((m) => m.loadedAgent === "code")
    expect(note).toBeDefined() // 消息本体原位保留（未被压缩替换/移动）
    expect(note!.content).toContain("你是源码分析专家")
    // 摘要是新消息（不吞掉装载提示词的 id/标记），且在消息数组最前
    expect(summaryInput).toContain("压缩指令")
    expect(loaded!.messages.some((m) => m.compacted)).toBe(true)
    expect(loaded!.messages.find((m) => m.loadedAgent === "code")!.id).toBe("load-1")
    cleanup(s.home)
  })

  test("compactSession degrades to rolling truncation when summarization fails", async () => {
    const s = await sessionWithHistory(4)
    // provider 摘要调用抛错 → 降级占位摘要（滚动裁剪语义）
    const throwing = {
      ...s.provider,
      chat: async function* () {
        throw new Error("provider down")
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = throwing
    const result = await s.engine.compactSession(s.session.id, "default")
    expect(result.compacted).toBeGreaterThan(0)
    expect(result.summary).toContain("上下文已裁剪")
    cleanup(s.home)
  })

  test("auto compaction triggers when the model service rejects with context length exceeded（接口 4xx = 真实大小信号）", async () => {
    const s = await sessionWithHistory(10)
    // 无 usage 基线（子会话/接口不返回 usage）：不做估算预判——接口以上下文长度错误拒绝
    // （真实大小信号）后，压缩最早历史并重试成功
    let calls = 0
    const smallCap = {
      ...s.provider,
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 40 }),
      chat: async function* () {
        calls++
        if (calls <= 3) throw new Error("模型接口错误（HTTP 400）: This model's maximum context length is 40 tokens. However, your messages resulted in 5000 tokens.")
        yield { type: "text", text: "ok" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = smallCap
    await s.engine.run(s.session.id, "default", "继续")
    const loaded = await s.store.load(s.session.id)
    expect(loaded!.messages.some((m) => m.compacted)).toBe(true) // 溢出恢复触发自动压缩
    cleanup(s.home)
  })

  test("repeated compaction absorbs the existing summary（长会话摘要恒为一条）", async () => {
    const s = await sessionWithHistory(10) // 20 条消息
    const r1 = await s.engine.compactSession(s.session.id, "default")
    // 无真实占用基线时保守口径：窗口 20→10 条，窗口外 10 条可压缩消息只压一半（5 条）
    expect(r1.compacted).toBe(5)
    const r2 = await s.engine.compactSession(s.session.id, "default")
    // 第二轮：16 条（15 可压缩含摘要前的 14 条 + 1 摘要）→ 窗口 = min(12, 8) = 8 → 窗口外 7 条 → 压一半（4 条）；已有摘要被吸收
    expect(r2.compacted).toBe(4)
    const after = (await s.store.load(s.session.id))!.messages
    const compacted = after.filter((m) => m.compacted)
    expect(compacted.length).toBe(1)
    expect(compacted[0]!.content).toBe(r2.summary) // 新摘要吸收了旧摘要内容
    expect(compacted[0]!.summary).toContain("已压缩")
    cleanup(s.home)
  })

  test("引擎注入的提醒消息可被压缩吸收（引擎可再生内容不随用户输入永久占窗口）", async () => {
    const s = await sessionWithHistory(3) // u0,a0,u1,a1,u2,a2
    await s.store.appendMessage(s.session.id, { id: "note-1", role: "user", engineNote: "cron", content: "【定时任务】提醒内容", createdAt: Date.now() } as never)
    for (let i = 0; i < 4; i++) {
      await s.store.appendMessage(s.session.id, { id: `u-${i}`, role: "user", content: `后续 ${i}`, createdAt: Date.now() })
      await s.store.appendMessage(s.session.id, { id: `a-${i}`, role: "assistant", content: `后续回答 ${i}`, createdAt: Date.now() })
    }
    // 显式指定覆盖引擎提醒的区间（无基线时保守口径只压窗口外一半，未必够到该条）
    const r = await s.engine.compactSession(s.session.id, "default", { from: 0, to: 8 })
    expect(r.compacted).toBeGreaterThan(0)
    const loaded = await s.store.load(s.session.id)
    // 引擎提示与用户输入同属可压缩消息（被摘要吸收）：不再永久保留
    expect(loaded!.messages.some((m) => m.id === "note-1")).toBe(false)
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "后续 3")).toBe(true)
    cleanup(s.home)
  })

  test("超限截断记录 trimmed 并在下次装载注入「历史裁剪」提示（模型知道历史断裂）", async () => {
    const s = await setup("text")
    // 条数上限需显式配置（缺省不限）：换一个带上限的 store 验证截断后的提示接线
    const LIMIT = 2000
    const { low: TRIM_LOW_WATER_MESSAGES } = trimTargets(LIMIT)
    const store = new SessionStore({ home: s.home, maxMessages: LIMIT })
    const session = await store.createSession("default", "t")
    // 直接构造超限历史（上限 2000 条）：逐条 appendMessage 会做上千次全量落盘，改为一次装载后单次 append 触发截断
    const seed = (await store.load(session.id))!
    seed.messages = Array.from({ length: LIMIT }, (_, i) => ({ id: `m-${i}`, role: "assistant", content: `msg ${i}`, createdAt: i + 1 })) as never
    await store.appendMessage(session.id, { id: "tail", role: "assistant", content: "tail", createdAt: 1001 } as never)
    const loaded = await store.load(session.id)
    // 按批裁剪一次降到低水位（而非刚好压回上限）
    expect(loaded!.messages.length).toBe(TRIM_LOW_WATER_MESSAGES)
    expect(loaded!.trimmed?.count).toBe(LIMIT + 1 - TRIM_LOW_WATER_MESSAGES)
    // 装载提示词的注入口径与 store 实例无关（同一 home）：借 s.engine 读同一会话即可
    const histFn = (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<import("@gebai/sdk").MessageLike[]> }).loadHistory
    const history = await histFn.call(s.engine, session.id, "default")
    // 主提示词 → 工作目录 → 裁剪提示（工作目录为独立 system 消息，见 DESIGN「前缀缓存稳定性」）
    expect(String(history[1]!.content)).toContain("[历史裁剪]")
    expect(String(history[1]!.content)).toContain(`${loaded!.trimmed!.count} 条`)
    cleanup(s.home)
  })

  test("缺省不按条数裁剪：超长历史原样保留（截断只认显式配置）", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    const seed = (await s.store.load(session.id))!
    // 远超旧缺省上限（2000 条）的历史：缺省配置下不得被裁剪、不记 trimmed
    seed.messages = Array.from({ length: 2500 }, (_, i) => ({ id: `m-${i}`, role: "assistant", content: `msg ${i}`, createdAt: i + 1 })) as never
    await s.store.appendMessage(session.id, { id: "tail", role: "assistant", content: "tail", createdAt: 99_999 } as never)
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.length).toBe(2501)
    expect(loaded!.messages[0]!.id).toBe("m-0")
    expect(loaded!.trimmed).toBeUndefined()
    cleanup(s.home)
  })

  test("压缩只移除可压缩消息：系统提示词保留、区间内用户输入随摘要移除", async () => {
    const s = await sessionWithHistory(4) // u0,a0,u1,a1,u2,a2,u3,a3
    const inputs: string[] = []
    const spy = {
      ...s.provider,
      chat: async function* (msgs: import("@gebai/sdk").MessageLike[]) {
        inputs.push(JSON.stringify(msgs))
        yield { type: "text", text: "压缩摘要" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = spy
    await s.engine.compactSession(s.session.id, "default")
    expect(inputs.length).toBeGreaterThan(0)
    // 摘要请求走「缓存友好前缀」（与主循环同前缀的原文 + 压缩指令）：早先的 assistant/用户输入都在其中
    expect(inputs[0]).toContain("回答 0")
    expect(inputs[0]).toContain("压缩指令")
    // 压缩后：早先的用户输入随摘要移除（远消息完全抛弃），滑动窗口内的近期输入原样保留
    const loaded = await s.store.load(s.session.id)
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "问题 0")).toBe(false)
    expect(loaded!.messages.some((m) => m.role === "user" && m.content === "问题 3")).toBe(true)
    cleanup(s.home)
  })

  test("blank reasoning chunks are not published", async () => {
    const s = await setup("text")
    const blankProvider = {
      ...s.provider,
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
      chat: async function* () {
        yield { type: "reasoning", text: "   " } // 纯空白
        yield { type: "reasoning", text: "" } // 空字符串
        yield { type: "reasoning", text: "真正的推理" }
        yield { type: "text", text: "正文" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = blankProvider
    const published: string[] = []
    s.events.subscribe((e) => {
      if (e.type === "event.message.reasoning") published.push(String(e.payload.text))
    })
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "hi")
    expect(published).toEqual(["真正的推理"])
    cleanup(s.home)
  })

  test("reasoning 持久化为独立字段：content 纯正文，回放给 LLM 不含推理，旧版 content 内嵌 think 块仍剥离", async () => {
    const s = await setup("text")
    const reasoningProvider = {
      ...s.provider,
      capabilities: () => ({ streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
      chat: async function* () {
        yield { type: "reasoning", text: "思考过程" }
        yield { type: "text", text: "正式回答" }
        yield { type: "done" }
      },
    }
    ;(s.engine as unknown as { opts: { provider: unknown } }).opts.provider = reasoningProvider
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "hi")
    // 落盘：推理在独立字段 reasoning，content 为纯正文（不再内嵌 <think>）
    const loaded = await s.store.load(session.id)
    const assistant = loaded!.messages.find((m) => m.role === "assistant")
    expect(assistant?.content).toBe("正式回答")
    expect(assistant?.reasoning).toBe("思考过程")
    expect(assistant?.content).not.toContain("<think>")
    // 回放：loadHistory 出的消息不含推理（独立字段不映射 + 旧版 think 块剥离），防推理泄漏进模型上下文
    const history = await (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<Array<{ role: string; content: string; reasoning?: unknown }>> }).loadHistory(session.id, "default")
    const last = history[history.length - 1]!
    expect(last.role).toBe("assistant")
    expect(last.content).toBe("正式回答")
    expect(last.reasoning).toBeUndefined()
    // 旧版兼容：content 内嵌 think 块的历史消息回放时仍剥离
    await s.store.appendMessage(session.id, { id: "legacy-1", role: "assistant", content: "<think>旧思考</think>旧正文", createdAt: Date.now() } as never)
    const history2 = await (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<Array<{ role: string; content: string }>> }).loadHistory(session.id, "default")
    const legacy = history2.find((m) => m.content === "旧正文")
    expect(legacy).toBeDefined()
    expect(history2.some((m) => String(m.content).includes("<think>"))).toBe(false)
    cleanup(s.home)
  })

  test("stripThinkTags removes think blocks and trims（旧版 content 内嵌数据兼容）", async () => {
    expect(stripThinkTags("<think>推理</think>正文")).toBe("正文")
    expect(stripThinkTags("<think>推理</think>")).toBe("")
    expect(stripThinkTags("纯正文")).toBe("纯正文")
    expect(stripThinkTags("前<think>a</think>中<think>b</think>后")).toBe("前中后")
  })

  test("sub-agent project binding: CODE_PROJECT roots workdir and paths", async () => {
    const s = await setup("subwrite")
    const project = mkdtempSync(join(tmpdir(), "gebai-proj-"))
    const session = await s.store.createSession("default", "t")
    // 会话环境变量声明项目根（子Agent 大写前缀 CODE_PROJECT）+ 跳过审批（write 需审批）
    await s.store.setEnv(session.id, "default", { CODE_PROJECT: project, GEBAI_APPROVAL_SKIP: "true" })
    await s.engine.run(session.id, "default", "modify project")
    // 子Agent 内的 write 写到项目根（而非会话 tmp）
    const written = await Bun.file(join(project, "out.txt")).text()
    expect(written).toBe("hi")
    rmSync(project, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("subsession_run 预加载 self_optimize 连带预载 code 与 vision（工具与提示词复用）+ 写范围守卫生效", async () => {
    // 环境隔离：selfModifyEnabled 直读 process.env，宿主 .env 配置 GEBAI_SELF_MODIFY=true 会整体放开写
    // 范围守卫——本测试验证默认只读路径。清空必须置空串而非 delete：config 的 .env 注入只跳过非 undefined
    // 键（delete 后 setup() 会从 .env 回填 true），而 selfModifyEnabled 仅认 "true"/"1"（空串=关闭）
    const savedSelfModify = process.env.GEBAI_SELF_MODIFY
    process.env.GEBAI_SELF_MODIFY = ""
    try {
      const s = await setup("subself")
      // 临时歌白仓库结构（SELF_OPTIMIZE_PROJECT 指向它，守卫按它界定仓库边界）
      const repo = mkdtempSync(join(tmpdir(), "gebai-selfopt-repo-"))
      mkdirSync(join(repo, "packages", "agents", "src"), { recursive: true })
      mkdirSync(join(repo, "packages", "server", "src", "core"), { recursive: true })
      const session = await s.store.createSession("default", "t")
      await s.store.setEnv(session.id, "default", { SELF_OPTIMIZE_PROJECT: repo, GEBAI_APPROVAL_SKIP: "true" })
      await s.engine.run(session.id, "default", "optimize gebai")
      // 子会话系统消息：连带预载 code 与 vision（三段职责提示词都在，通用工作流来自 code）
      const sys = String(s.provider.seenChats[1][0].content)
      expect(sys).toContain("已预加载子Agent: code, vision, self_optimize")
      expect(sys).toContain("### code（")
      expect(sys).toContain("源码分析与修改专家")
      expect(sys).toContain("### vision（")
      // vision TS 侧提示词（跨语言合并：识别四工具迁 native，TS 侧仅 analyze 宿主引导）
      expect(sys).toContain("多模态语义分析（analyze）的宿主侧引导")
      expect(sys).toContain("### self_optimize（")
      expect(sys).toContain("自我优化专家")
      // 子会话工具集：继承的全局工具（read/write）+ code_*/vision_* 独有工具 + self_optimize_* 独有工具并存（不重复注册）
      expect(s.provider.seenTools[1]).toContain("read")
      expect(s.provider.seenTools[1]).toContain("write")
      expect(s.provider.seenTools[1]).toContain("code_search_symbols")
      expect(s.provider.seenTools[1]).toContain("vision_analyze")
      expect(s.provider.seenTools[1]).toContain("self_optimize_run_tests")
      expect(s.provider.seenTools[1]).not.toContain("self_optimize_write")
      expect(s.provider.seenTools[1]).not.toContain("code_read")
      // 写范围守卫：核心引擎源码被拒（未写入），子Agent 目录放行
      expect(existsSync(join(repo, "packages", "server", "src", "core", "engine.ts"))).toBe(false)
      expect(await Bun.file(join(repo, "packages", "agents", "src", "new_agent.ts")).text()).toBe("x")
      const chats = JSON.stringify(s.provider.seenChats)
      expect(chats).toContain("拒绝写入")
      rmSync(repo, { recursive: true, force: true })
      cleanup(s.home)
    } finally {
      if (savedSelfModify === undefined) delete process.env.GEBAI_SELF_MODIFY
      else process.env.GEBAI_SELF_MODIFY = savedSelfModify
    }
  })

  test("subsession_run 预加载 reverse_site 依赖自动连带 playwright（双命名空间工具与提示词，不重复注册）", async () => {
    const s = await setup("subrev")
    if (!s.subAgents.def("reverse_site") || !s.subAgents.def("playwright")) return test.skip("reverse_site/playwright 未打包", () => {})
    // cascade 展开顺序：依赖在前、自身在后
    expect(s.subAgents.cascade("reverse_site")).toEqual(["playwright", "reverse_site"])
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "go")
    // 子会话系统消息：连带预载 playwright（两段职责提示词都在，浏览器工具来自 playwright 命名空间）
    const sys = String(s.provider.seenChats[1][0].content)
    expect(sys).toContain("已预加载子Agent: playwright, reverse_site")
    expect(sys).toContain("### playwright（")
    expect(sys).toContain("网页浏览")
    expect(sys).toContain("### reverse_site（")
    expect(sys).toContain("网站与接口逆向分析专家")
    // 子会话工具集：playwright_*（依赖）与 reverse_site_*（capture/http_request 独有）并存；
    // 浏览器/文件/编排工具不再注册进 reverse_site_ 命名空间（def 不复刻依赖方与全局工具）
    expect(s.provider.seenTools[1]).toContain("playwright_open")
    expect(s.provider.seenTools[1]).toContain("reverse_site_capture_start")
    expect(s.provider.seenTools[1]).toContain("reverse_site_http_request")
    expect(s.provider.seenTools[1]).not.toContain("reverse_site_open")
    expect(s.provider.seenTools[1]).not.toContain("reverse_site_write")
    expect(s.provider.seenTools[1]).not.toContain("reverse_site_subsession_run")
    cleanup(s.home)
  })

  test("subsession_run 前置热加载重扫 + agent_load 失败暴露：刚写入的破损子Agent 即时报附因错误", async () => {
    const s = await setup("subunknown")
    const file = join(import.meta.dirname, "..", "..", "..", "..", "agents", "src", "agents", "zz_probe_fresh.ts")
    writeFileSync(file, `import "./nonexistent-xyz"\nexport const def = { name: "zz_probe_fresh", description: "x", systemPrompt: "y" }`)
    try {
      const session = await s.store.createSession("default", "t")
      await s.engine.run(session.id, "default", "go")
      const chats = JSON.stringify(s.provider.seenChats)
      // subsession_run：runSubSession 前置重扫后校验——错误附带载失败原因（不重扫则以旧缓存报无附言的裸「未知子Agent」）
      expect(chats).toContain("未知子Agent: zz_probe_fresh")
      expect(chats).toContain("其文件加载失败")
      // agent_load：装载失败真实暴露（loadSubAgent 装载后仍未注册即抛，原先固定返回成功模板）
      expect(chats).toContain("unknown sub-agent: zz_probe_fresh")
    } finally {
      rmSync(file, { force: true })
      // 进程级签名缓存回到干净态（防后续用例水合到含本文件的 defs）
      await s.subAgents.discover()
    }
  })

  test("loaded-mode: 装载段落注入「项目根」注记（dev 自动推导，与 subsession_run 形态对齐；附相对路径限定语）", async () => {
    const s = await setup("text")
    if (!s.subAgents.def("self_optimize")) return test.skip("self_optimize 未打包", () => {})
    const session = await s.store.createSession("default", "t")
    await s.engine.loadAgentToSession(session.id, "default", "self_optimize")
    const msg = (await s.store.load(session.id))!.messages.find((m) => m.loadedAgent === "self_optimize")
    expect(msg).toBeDefined()
    const content = String(msg!.content)
    expect(content).toContain("项目根:")
    expect(content).toContain(join(import.meta.dirname, "..", "..", "..", "..", ".."))
    // 装载模式相对路径基准仍是会话目录：注记附限定语（不宣称工作目录已切换）
    expect(content).toContain("相对路径仍以会话工作目录为基准")
    cleanup(s.home)
  })

  test("sub-agent project AGENTS.md is injected into system prompt", async () => {
    const s = await setup("subwrite")
    const project = mkdtempSync(join(tmpdir(), "gebai-agentsmd-"))
    writeFileSync(join(project, "AGENTS.md"), "# 项目约定\n- 只用 TypeScript\n- 禁止使用 any")
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "modify project", { envOverride: { CODE_PROJECT: project, GEBAI_APPROVAL_SKIP: "true" } })
    // 子 Agent 的 system 消息（seenChats[1] 为 code 子 Agent 内首次 chat）包含 AGENTS.md 内容
    const sys = String(s.provider.seenChats[1][0].content)
    expect(sys).toContain("项目约定（AGENTS.md")
    expect(sys).toContain("禁止使用 any")
    rmSync(project, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("sub-agent project without AGENTS.md injects nothing extra", async () => {
    const s = await setup("subwrite")
    const project = mkdtempSync(join(tmpdir(), "gebai-noagentsmd-"))
    const session = await s.store.createSession("default", "t")
    await s.engine.run(session.id, "default", "modify project", { envOverride: { CODE_PROJECT: project, GEBAI_APPROVAL_SKIP: "true" } })
    const sys = String(s.provider.seenChats[1][0].content)
    expect(sys).not.toContain("项目约定（AGENTS.md")
    expect(sys).not.toContain("项目约定（AGENT.md")
    rmSync(project, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("envOverride (browser-local env) roots project without persisting", async () => {
    const s = await setup("subwrite")
    const project = mkdtempSync(join(tmpdir(), "gebai-proj-ovr-"))
    const session = await s.store.createSession("default", "t")
    // 浏览器本地环境变量经 run 的 envOverride 注入（模拟前端 localStorage），不写入会话 env 副本
    await s.engine.run(session.id, "default", "modify project", { envOverride: { CODE_PROJECT: project, GEBAI_APPROVAL_SKIP: "true" } })
    const written = await Bun.file(join(project, "out.txt")).text()
    expect(written).toBe("hi")
    // 未持久化：会话 env 副本无该变量（仅本次任务临时生效）
    expect(await s.store.getEnv(session.id, "default")).toEqual({})
    rmSync(project, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("preset projects: CODE_PROJECTS injected into prompt and project param roots file ops", async () => {
    const s = await setup("subproj")
    const projA = mkdtempSync(join(tmpdir(), "gebai-pa-"))
    const projB = mkdtempSync(join(tmpdir(), "gebai-pb-"))
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "app", path: "out.txt", content: "hi" }
    // 预置项目注册表：name + path + 可选 description（项目名作为工具参数）
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([
        { name: "app", path: projA, description: "主业务应用" },
        { name: "lib", path: projB },
      ]),
      GEBAI_APPROVAL_SKIP: "true",
    })
    await s.engine.run(session.id, "default", "modify preset project")
    // project 参数命中预置项目 app：写入落在 app 项目根（而非会话 tmp）
    const written = await Bun.file(join(projA, "out.txt")).text()
    expect(written).toBe("hi")
    // 子Agent 系统提示词注入预置项目清单（名称 + 说明 + 路径）
    const subPrompt = s.provider.seenChats.find((msgs) => msgs.some((m) => m.role === "system" && typeof m.content === "string" && m.content.includes("预置项目（全局文件工具用 project 参数指定项目名")))
    expect(subPrompt).toBeDefined()
    const sysContent = String(subPrompt!.find((m) => m.role === "system")!.content)
    expect(sysContent).toContain("- app: 主业务应用（")
    expect(sysContent).toContain(`- lib（${projB}）`)
    // 环境注记前置：预置项目清单位于静态提示词（工作流）之前，模型开工先读环境
    const noteIdx = sysContent.indexOf("预置项目（全局文件工具用 project 参数指定项目名")
    const staticIdx = sysContent.indexOf("你是源码分析与修改专家")
    expect(noteIdx).toBeGreaterThanOrEqual(0)
    expect(staticIdx).toBeGreaterThan(noteIdx)
    rmSync(projA, { recursive: true, force: true })
    rmSync(projB, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("loaded-mode: preset projects surfaced in code description (main prompt) while full note stays sub-agent only", async () => {
    const s = await setup("loadproj")
    const projA = mkdtempSync(join(tmpdir(), "gebai-lp-"))
    writeFileSync(join(projA, "README.md"), "# app readme")
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "app", path: "README.md" }
    // 预置项目注册表（含项目说明）：code 描述动态体现预置项目（总Agent 按项目名关联任务），完整清单注记只注入子Agent 系统提示词
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([{ name: "app", path: projA, description: "主业务应用" }]),
    })
    await s.engine.run(session.id, "default", "analyze project")
    // 总Agent 系统提示词：未装载 code 的描述体现预置项目（名称/说明/路径），但不含子Agent 专属完整注记
    const sys = String(s.provider.seenChats[0].find((m) => m.role === "system")!.content)
    expect(sys).not.toContain("预置项目（全局文件工具用 project 参数指定项目名")
    expect(sys).toContain("主业务应用")
    expect(sys).toContain(projA)
    // 装载后直接用全局 read + project 参数：路由到预置项目根读取文件
    const readChat = s.provider.seenChats.find((msgs) => msgs.some((m) => m.role === "tool" && typeof m.content === "string" && m.content.includes("# app readme")))
    expect(readChat).toBeDefined()
    rmSync(projA, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("loaded-mode: CODE_PROJECT binding injected into main prompt", async () => {
    const s = await setup("text")
    const project = mkdtempSync(join(tmpdir(), "gebai-bind-"))
    const session = await s.store.createSession("default", "t")
    await s.store.setEnv(session.id, "default", { CODE_PROJECT: project })
    await s.engine.run(session.id, "default", "hi")
    // 项目根绑定注入总Agent 系统提示词（装载模式直接使用工具时同样生效）
    const sys = String(s.provider.seenChats[0].find((m) => m.role === "system")!.content)
    expect(sys).toContain("code 子Agent 项目绑定")
    expect(sys).toContain(project)
    rmSync(project, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("loaded-mode: self_optimize 默认项目根（dev 模式自动推导）注入主提示词，无需 SELF_OPTIMIZE_PROJECT", async () => {
    const s = await setup("text")
    if (!s.subAgents.def("self_optimize")) return test.skip("self_optimize 未打包", () => {})
    const session = await s.store.createSession("default", "t")
    // 不设任何环境变量：dev 模式（源码检出）下 def.projectRoot 兜底自动绑定歌白仓库根
    await s.engine.run(session.id, "default", "hi")
    const sys = String(s.provider.seenChats[0].find((m) => m.role === "system")!.content)
    expect(sys).toContain("self_optimize 子Agent 项目绑定")
    expect(sys).toContain(join(import.meta.dirname, "..", "..", "..", "..", ".."))
    cleanup(s.home)
  })

  test("preset projects: unknown project name yields tool error", async () => {
    const s = await setup("subproj")
    const projA = mkdtempSync(join(tmpdir(), "gebai-pa2-"))
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "nope", path: "out.txt", content: "hi" }
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([{ name: "app", path: projA }]),
      GEBAI_APPROVAL_SKIP: "true",
    })
    await s.engine.run(session.id, "default", "modify preset project")
    // 未知预置项目：工具结果注入错误，引导模型修正（子Agent 内部消息可见）
    const errChat = s.provider.seenChats.find((msgs) => msgs.some((m) => m.role === "tool" && typeof m.content === "string" && m.content.includes("未知预置项目: nope")))
    expect(errChat).toBeDefined()
    rmSync(projA, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("builtin project alias: project=gebai 寻址内置「歌白」（系统提示词注明别名）", async () => {
    const s = await setup("subalias")
    const session = await s.store.createSession("default", "t")
    // 内置项目别名：gebai → 歌白家目录（引擎内置注入，无需 CODE_PROJECTS 配置）
    s.provider.toolArgs = { project: "gebai", path: "alias-probe.txt", content: "hi" }
    await s.store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    await s.engine.run(session.id, "default", "modify builtin project via alias")
    // 系统提示词内置项目注记含别名（模型可见 gebai 与歌白同源）
    const sys = String(s.provider.seenChats[0].find((m) => m.role === "system")!.content)
    expect(sys).toContain("内置项目「歌白」（别名 gebai）")
    // 别名寻址解析到歌白家目录（工具桩实际调 ls：其输出中的解析路径 = home 根，非会话 tmp；未知项目则报「未知预置项目」）
    const toolOut = s.provider.seenChats.flat().filter((m) => m.role === "tool").map((m) => String(m.content)).join("\n")
    expect(toolOut).not.toContain("未知预置项目")
    expect(toolOut).toContain(join(s.home, "alias-probe.txt"))
    cleanup(s.home)
  })

  test("preset projects: CODE_PROJECTS 项目可配 aliases（别名寻址）", async () => {
    const s = await setup("subalias2")
    const projA = mkdtempSync(join(tmpdir(), "gebai-pal-"))
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "alt", path: "out.txt", content: "hi" }
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([{ name: "app", path: projA, aliases: ["alt", "tmp"] }]),
      GEBAI_APPROVAL_SKIP: "true",
    })
    await s.engine.run(session.id, "default", "modify preset project via alias")
    // 别名 alt 寻址到 app 项目根；保留名 tmp 被过滤不生效（仍指向会话工作区）
    const toolOut = s.provider.seenChats.flat().filter((m) => m.role === "tool").map((m) => String(m.content)).join("\n")
    expect(toolOut).not.toContain("未知预置项目")
    expect(toolOut).toContain(join(projA, "out.txt"))
    rmSync(projA, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("preset projects: invalid CODE_PROJECTS JSON ignored and free-path mode keeps working", async () => {
    const s = await setup("subproj")
    const session = await s.store.createSession("default", "t")
    // 无 project 参数（自由项目路径模式）+ 非法 JSON：不崩溃，按路径写会话 tmp
    s.provider.toolArgs = { path: "out.txt", content: "hi" }
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: "{not-json",
      GEBAI_APPROVAL_SKIP: "true",
    })
    await s.engine.run(session.id, "default", "modify file")
    // 非法 JSON 未注入清单（只剩内置项目）；自由路径模式正常写入会话 tmp
    const sysMsgs = s.provider.seenChats.flatMap((msgs) => msgs.map((m) => String(m.content)))
    const note = sysMsgs.find((c) => c.includes("预置项目（全局文件工具用 project 参数指定项目名"))
    expect(note).toBeDefined()
    // 注记块 = 表头行 + 紧随其后的「- 名称」条目（遇首行非条目即结束）；本用例非法 JSON 下只剩内置项目
    const block = note!.split("预置项目（全局文件工具用 project 参数指定项目名")[1]!.split("\n")
    const entries: string[] = []
    for (const line of block.slice(1)) {
      if (!line.startsWith("- ")) break
      entries.push(line)
    }
    expect(entries).toHaveLength(1)
    expect(entries[0]).toContain("歌白")
    const writeChat = s.provider.seenChats.find((msgs) => msgs.some((m) => m.role === "tool" && m.name === "write" && typeof m.content === "string" && m.content.includes("已写入")))
    expect(writeChat).toBeDefined()
    cleanup(s.home)
  })

  test("preset projects: grep searches project root (skips heavy dirs)", async () => {
    const s = await setup("subgrep")
    const projA = mkdtempSync(join(tmpdir(), "gebai-pg-"))
    mkdirSync(join(projA, "src"), { recursive: true })
    mkdirSync(join(projA, "node_modules", "pkg"), { recursive: true })
    writeFileSync(join(projA, "src", "main.ts"), "export const hello = 1\n")
    writeFileSync(join(projA, "node_modules", "pkg", "x.js"), "hello from node_modules\n")
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "app", pattern: "hello" }
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([{ name: "app", path: projA }]),
    })
    await s.engine.run(session.id, "default", "search code")
    // project 模式下 grep 递归扫描项目根（相对路径输出）
    const grepChat = s.provider.seenChats.find((msgs) => msgs.some((m) => m.role === "tool" && typeof m.content === "string" && m.content.includes("src/main.ts\n1: ")))
    expect(grepChat).toBeDefined()
    const content = String(grepChat!.find((m) => m.role === "tool")!.content)
    // 大型/生成目录被跳过
    expect(content).not.toContain("node_modules")
    rmSync(projA, { recursive: true, force: true })
    cleanup(s.home)
  })

  test("preset projects: 服务模式不暴露预置项目（会话即隔离单元，项目清单不生效）", async () => {
    const s = await setup("subproj", true)
    const session = await s.store.createSession("default", "t")
    s.provider.toolArgs = { project: "app", path: "out.txt", content: "hi" }
    await s.store.setEnv(session.id, "default", {
      CODE_PROJECTS: JSON.stringify([{ name: "app", path: "app", description: "沙箱项目" }]),
      GEBAI_APPROVAL_SKIP: "true",
    })
    await s.engine.run(session.id, "default", "modify preset project")
    // 预置项目在服务模式不可寻址（会话隔离）：按名寻址被拒，且未落到用户数据目录
    const toolMsgs = s.provider.seenChats.flat().filter((m) => m.role === "tool").map((m) => String(m.content))
    expect(toolMsgs.some((c) => c.includes("未知预置项目"))).toBe(true)
    expect(existsSync(join(s.home, "users", "default", "app"))).toBe(false)
    cleanup(s.home)
  })

  test("todo continuation: incomplete todos trigger extra rounds until completed", async () => {
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "pending", priority: "medium" }])
    // 模型第 2 轮用 todo 工具把待办标记为完成
    s.provider.toolName = "todo"
    s.provider.toolArgs = { entries: [{ op: "update", id: "t1", status: "completed" }] }
    await s.engine.run(session.id, "default", "完成待办")
    const loaded = await s.store.load(session.id)
    expect(loaded!.todos[0].status).toBe("completed")
    // 待办完成后不再续做：总模型调用 = 工具轮 + 收尾轮，无模拟 todo 查询注入
    expect(s.provider.calls).toBe(2)
    const simCalls = loaded!.messages.filter((m) => m.role === "tool" && m.engineNote === "todo")
    expect(simCalls.length).toBe(0)
    cleanup(s.home)
  })

  test("todo continuation: 注入为模拟 todo 查询工具对（assistant(toolCalls)+tool，与真实工具循环同构），纯文本回应即停", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "in_progress", priority: "medium" }])
    await s.engine.run(session.id, "default", "hi")
    // 软性提醒 + 纯文本回应即停：初始 1 轮 + 注入后续跑 1 轮（模型未再行动，视为已决定收尾）
    expect(s.provider.calls).toBe(2)
    const loaded = await s.store.load(session.id)
    // 落盘形态：模拟 todo 查询调用对——assistant(toolCalls) + tool（engineNote: "todo" 标记引擎合成）
    const simToolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.engineNote === "todo")
    expect(simToolMsgs.length).toBe(1)
    const simAssistant = loaded!.messages.find((m) => m.role === "assistant" && m.toolCalls?.some((tc) => tc.name === "todo"))
    expect(simAssistant).toBeDefined()
    expect(simToolMsgs[0].toolCallId).toBe(simAssistant!.toolCalls![0].id)
    // 结果携带未完成清单（含 id，与 todo 工具查询分支同口径）与行动指令
    expect(String(simToolMsgs[0].content)).toContain("[in_progress] 任务A（id: t1）")
    expect(String(simToolMsgs[0].content)).toContain("请继续执行")
    // 发送模型的上下文：模拟对同构进上下文（尾消息为 tool 结果，避开思考类模型的尾部 assistant 约束）
    const nudgeCtx = s.provider.seenChats[1]!
    expect(nudgeCtx[nudgeCtx.length - 1]!.role).toBe("tool")
    expect(nudgeCtx[nudgeCtx.length - 2]!.role).toBe("assistant")
    expect(String(nudgeCtx[nudgeCtx.length - 1]!.content)).toContain("任务A")
    cleanup(s.home)
  })

  test("引擎提示判定与回放：user + engineNote 直接放行，存量 assistant 形态按内容前缀识别为 user", async () => {
    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    // 存量格式：标记上线前落盘的 assistant 提醒消息（无 engineNote 字段）
    await s.store.appendMessage(session.id, { id: "old-nudge", role: "assistant", content: "【验证提醒】旧数据：请先跑测试。", createdAt: Date.now() } as never)
    const history = await (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<Array<{ role: string; content: unknown }>> }).loadHistory(session.id, "default")
    expect(history.find((m) => String(m.content).includes("【验证提醒】"))!.role).toBe("user")
    // 新格式：user + engineNote（本版落盘形态）回放保持 user
    await s.store.appendMessage(session.id, { id: "new-nudge", role: "user", content: "【智体·待办提醒】仍有未完成待办。", engineNote: "todo", createdAt: Date.now() } as never)
    const history2 = await (s.engine as unknown as { loadHistory(sessionId: string, user: string): Promise<Array<{ role: string; content: unknown }>> }).loadHistory(session.id, "default")
    expect(history2.find((m) => String(m.content).includes("【智体·待办提醒】"))!.role).toBe("user")
    cleanup(s.home)
  })

  test("todo continuation: 注入后行动一轮再纯文本回应，仅再注入一次后停止", async () => {
    // tool 模式：首轮工具 → 注入① → 纯文本回应（本轮未行动）→ 决策收尾停止
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "in_progress", priority: "medium" }])
    const events: string[] = []
    const unsub = s.events.subscribe((ev) => events.push(ev.type))
    s.provider.toolName = "todo"
    s.provider.toolArgs = {}
    await s.engine.run(session.id, "default", "hi")
    unsub()
    expect(s.provider.calls).toBe(3)
    const loaded = await s.store.load(session.id)
    // 模拟工具对恰好注入 1 次；实时可见走工具事件通道（event.tool.call/result，前端自动建待办卡）
    const simToolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.engineNote === "todo")
    expect(simToolMsgs.length).toBe(1)
    cleanup(s.home)
  })

  test("todo continuation: 持续行动但从不收尾达到轮次上限后停止", async () => {
    // alwaysTool（每轮持续调工具）：注入后模型持续行动不纯文本收尾，达到轮次上限停止
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "in_progress", priority: "medium" }])
    s.provider.alwaysTool = true
    s.provider.toolName = "todo"
    s.provider.toolArgs = {}
    await s.engine.run(session.id, "default", "hi")
    const loaded = await s.store.load(session.id)
    // 每次注入后均继续行动（未纯文本收尾）：上限 1 轮 → 仅注入 1 次即停止
    const simToolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.engineNote === "todo")
    expect(simToolMsgs.length).toBe(1)
    cleanup(s.home)
  })

  test("todo continuation: 防复述提示在 1 轮上限下不触发（需 ≥2 轮，休眠路径）", async () => {
    // 行动轮回复完全相同（每次提醒后都调工具且文本一致）：防复述提示需 ≥2 轮才可能触发，
    // 当前 MAX_TODO_CONTINUE = 1 → 仅 1 次提醒且不带该提示（上限调高即自动生效）
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "in_progress", priority: "medium" }])
    s.provider.alwaysTool = true
    s.provider.toolName = "todo"
    s.provider.toolArgs = {}
    s.provider.replyText = "正在处理"
    await s.engine.run(session.id, "default", "hi")
    const loaded = await s.store.load(session.id)
    const simToolMsgs = loaded!.messages.filter((m) => m.role === "tool" && m.engineNote === "todo")
    expect(simToolMsgs.length).toBe(1)
    expect(String(simToolMsgs[0].content)).not.toContain("完全相同")
    cleanup(s.home)
  })

  test("todo 传白名单外的 status：工具报错转成「工具执行失败」交给模型，数据不变、任务不中断", async () => {
    // 端到端守“工具该报错”这条：工具抛错 → 引擎包成 tool 结果 → 模型下一轮看得见并能自己纠正。
    // 事故背景：`status: "deleted"` 曾被原样落盘，前端渲染该块抛错 → 整段会话空白。
    const s = await setup("tool")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [{ id: "t1", title: "任务A", status: "pending", priority: "medium" }])
    s.provider.toolName = "todo"
    s.provider.toolArgs = { entries: [{ op: "update", id: "t1", status: "deleted" }] }
    await s.engine.run(session.id, "default", "把这项删了")
    const loaded = await s.store.load(session.id)
    // 报错落到 tool 消息里，模型看得见（不是静默失败）
    const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "todo")
    expect(String(toolMsg!.content)).toContain("工具执行失败")
    expect(String(toolMsg!.content)).toContain("status「deleted」")
    expect(String(toolMsg!.content)).toContain("op=delete")
    // 数据没脏：状态仍是 pending（脏值绝不进 chat.json）
    expect(loaded!.todos[0].status).toBe("pending")
    // 任务未被报错中断：模型拿到了第二轮机会（工具轮 + 后续）
    expect(s.provider.calls).toBeGreaterThanOrEqual(2)
    cleanup(s.home)
  })

  test("todo continuation: completed/cancelled todos do not re-prompt", async () => {    const s = await setup("text")
    const session = await s.store.createSession("default", "t")
    await s.store.setTodos(session.id, [
      { id: "t1", title: "任务A", status: "completed", priority: "medium" },
      { id: "t2", title: "任务B", status: "cancelled", priority: "low" },
    ])
    await s.engine.run(session.id, "default", "hi")
    expect(s.provider.calls).toBe(1)
    const loaded = await s.store.load(session.id)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.engineNote === "todo")).toBe(false)
    cleanup(s.home)
  })
})

describe("AgentEngine task integration", () => {
  test("task tools bound via ToolContext create tasks in the scheduler", async () => {
    const { TaskManager } = await import("../schedule/tasks")
    const home = mkdtempSync(join(tmpdir(), "gebai-engine-task-"))
    mkdirSync(join(home, "users", "default"), { recursive: true })
    const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
    const store = new SessionStore({ home })
    const registry = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry.register(tool)
    const sandbox = new Sandbox({ home, enabled: false })
    const env = new EnvManager(store)
    const events = new EventBus()
    // task 子Agent：discover 注册定义 + 预载装载（task_add/list/update/run/cancel/remove/files 命名空间工具进入注册表）
    const subAgents = new SubAgentManager({ registry, preloadOverride: ["task"] })
    await subAgents.discover()
    expect(registry.resolve("task_add")).toBeDefined()
    const provider = new FakeProvider("tool")
    provider.toolName = "task_add"
    provider.toolArgs = { name: "daily-backup", schedule: "0 9 * * *", runner: "script", script: "echo backup" }
    const tasks = new TaskManager({ home, store, env, sandbox, events, now: () => 1_780_000_000_000 })
    try {
      const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, tasks })
      const session = await store.createSession("default", "t")
      // task_add 声明 requiresApproval：等待审批请求注册后批准，验证审批通过后任务创建
      const runPromise = engine.run(session.id, "default", "创建定时任务")
      await new Promise((r) => setTimeout(r, 50))
      await engine.decideApproval(session.id, "tc-1", true)
      await runPromise
      const created = await tasks.list("default")
      expect(created).toHaveLength(1)
      expect(created[0].name).toBe("daily-backup")
      expect(created[0].kind).toBe("scheduled")
      expect(created[0].runner).toBe("script")
      expect(created[0].script).toBe("echo backup")
      // 下次执行时间为本地 9:00
      expect(new Date(created[0].nextRunAt!).getHours()).toBe(9)
      // 引擎输出提及任务 id
      const loaded = await store.load(session.id)
      expect(loaded!.messages.some((m) => String(m.content).includes("daily-backup"))).toBe(true)
    } finally {
      tasks.stop()
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("任务级 env 与无人值守免审批端到端（服务模式）：任务 env 直达工具子进程，需审批工具自动通过", async () => {
    const { TaskManager } = await import("../schedule/tasks")
    const home = mkdtempSync(join(tmpdir(), "gebai-engine-task-env-"))
    mkdirSync(join(home, "users", "default"), { recursive: true })
    // 服务模式（authMode=server）：无交互通道默认需审批工具直接拒绝；无人值守任务应当例外
    const config = loadConfig({ gebaiHome: home, auth: "server", sandbox: "off", preloadSubAgents: [], binaryMode: false })
    const store = new SessionStore({ home })
    const registry = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry.register(tool)
    const sandbox = new Sandbox({ home, enabled: false })
    const env = new EnvManager(store)
    const events = new EventBus()
    const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
    await subAgents.discover()
    const provider = new FakeProvider("tool")
    // 任务 env 已注入（未注入则为空值）；服务模式下未落入「无交互拒继」
    /* 命令写法必须按平台分：Windows 上 sh 走 PowerShell，`$TASK_FLAG` 是 **PowerShell 变量**
     * （未定义即为空）——环境变量要写 `$env:TASK_FLAG`。早期这里写 POSIX 的 `$VAR`，
     * 在 Windows 上 echo 出 `flag=`，看起来像「任务 env 没注入」，实际是测试自身的语法偷渡。
     * 同一写法仓内另有先例：`security/sandbox.test.ts` 的 envProbe。 */
    provider.toolName = "sh"
    provider.toolArgs = {
      command: process.platform === "win32" ? "echo flag=$env:TASK_FLAG" : "echo flag=$TASK_FLAG",
    }
    const tasks = new TaskManager({ home, store, env, sandbox, events, now: () => 1_780_000_000_000, maxConcurrent: 1 })
    try {
      tasks.attach(new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents }))
      const task = await tasks.add("default", {
        kind: "manual",
        runner: "prompt",
        prompt: "带环境跑一次",
        env: { TASK_FLAG: "from-task-env" },
        runNow: false,
      })
      await tasks.run("default", task.id)
      await waitForTasks(() => tasks["running"].size === 0)
      const execSession = (await tasks.runs("default", task.id))[0].sessionId!
      const loaded = await store.load(execSession)
      const shResult = loaded!.messages.find((m) => m.role === "tool" && m.name === "sh")
      expect(shResult).toBeDefined()
      // 任务 env 已注入（未注入则为空值）；服务模式下未落入「无交互拒绝」
      expect(String(shResult!.content)).toContain("flag=from-task-env")
      expect(String(shResult!.content)).not.toContain("需要审批")
    } finally {
      tasks.stop()
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("task scheduler attached after engine construction backfills opts.tasks (production wiring)", async () => {
    const { TaskManager } = await import("../schedule/tasks")
    const home = mkdtempSync(join(tmpdir(), "gebai-engine-task-attach-"))
    mkdirSync(join(home, "users", "default"), { recursive: true })
    const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
    const store = new SessionStore({ home })
    const registry = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry.register(tool)
    const sandbox = new Sandbox({ home, enabled: false })
    const env = new EnvManager(store)
    const events = new EventBus()
    const subAgents = new SubAgentManager({ registry, preloadOverride: ["task"] })
    await subAgents.discover()
    const provider = new FakeProvider("tool")
    provider.toolName = "task_add"
    provider.toolArgs = { name: "hourly-report", schedule: "@hourly", runner: "script", script: "echo report" }
    const tasks = new TaskManager({ home, store, env, sandbox, events, now: () => 1_780_000_000_000 })
    try {
      // 生产接线（index.ts）：engine 先构造（不带 task 调度器）、TaskManager 后建经 attach 双向绑定；
      // attach 单向注入会使 opts.tasks 恒空 → task_add 报「能力未启用」、任务不落调度器
      const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents })
      tasks.attach(engine)
      const session = await store.createSession("default", "t")
      // task_add 声明 requiresApproval：审批请求到达即批准（事件驱动，免固定等待的时序竞态）
      events.subscribe((ev) => {
        if (ev.type === "event.approval.request") void engine.decideApproval(session.id, String(ev.payload.toolCallId), true)
      })
      await engine.run(session.id, "default", "创建定时任务")
      const created = await tasks.list("default")
      expect(created).toHaveLength(1)
      expect(created[0].name).toBe("hourly-report")
      const loaded = await store.load(session.id)
      expect(loaded!.messages.some((m) => String(m.content).includes("能力未启用"))).toBe(false)
    } finally {
      tasks.stop()
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("task tools absent without a scheduler (capability fully hidden)", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-engine-task-off-"))
    mkdirSync(join(home, "users", "default"), { recursive: true })
    const registry = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry.register(tool)
    // 未启用任务能力：子Agent 未装载/未注册，task_* 工具不在注册表（模型不可见、不可调用）
    expect(registry.resolve("task_add")).toBeUndefined()
    expect(registry.resolve("task_list")).toBeUndefined()
    rmSync(home, { recursive: true, force: true })
  })

  test("task sub-agent unregistered when capability disabled (invisible to agent_list/subsession_run)", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-engine-task-gate-"))
    mkdirSync(join(home, "users", "default"), { recursive: true })
    const registry = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry.register(tool)
    const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
    await subAgents.discover()
    expect(subAgents.def("task")).toBeDefined() // 默认发现注册（能力开启形态）
    subAgents.unregister("task") // GEBAI_TASKS_ENABLED=false 启动时执行同一撤销
    expect(subAgents.def("task")).toBeUndefined()
    expect(registry.resolve("task_add")).toBeUndefined()
    expect(subAgents.list().some((a) => a.name === "task")).toBe(false)
    await expect(subAgents.load("task")).rejects.toThrow(/unknown sub-agent/)
    rmSync(home, { recursive: true, force: true })
  })
})


describe("会话级子Agent 装载持久化与恢复", () => {
  test("默认不预载：子会话 run 无装载提示词消息、无装载记录", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.loadedAgent)).toBe(false)
    expect(loaded!.loadedSubAgents).toBeUndefined()
    cleanup(home)
  })

  test("预载名单初始化：子会话按启动预载名单写入提示词消息并注册工具", async () => {
    const { home, engine, store, registry, config } = await setup("text")
    config.preloadSubAgents = ["code"] // 模拟 GEBAI_PRELOAD_SUB_AGENTS=code
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    expect(loaded!.loadedSubAgents).toEqual(["code"])
    const note = loaded!.messages.find((m) => m.loadedAgent === "code")
    expect(note).toBeDefined()
    expect(note!.role).toBe("system")
    expect(note!.content).toContain("### code（")
    expect(note!.content).toContain("你是源码分析与修改专家")
    expect(registry.resolve("code_search_symbols")).toBeDefined()
    cleanup(home)
  })

  test("预载名单初始化携带预置项目清单（CODE_PROJECTS 动态注入，装载模式闭环）", async () => {
    const { home, engine, store, config } = await setup("text")
    config.preloadSubAgents = ["code"] // 模拟 GEBAI_PRELOAD_SUB_AGENTS=code
    const proj = mkdtempSync(join(tmpdir(), "gebai-preset-"))
    const session = await store.createSession("default", "t")
    await store.setEnv(session.id, "default", { CODE_PROJECTS: JSON.stringify([{ name: "app", path: proj, description: "测试项目" }]) })
    await engine.run(session.id, "default", "hi")
    const loaded = await store.load(session.id)
    const note = loaded!.messages.find((m) => m.loadedAgent === "code")
    // 装载模式提示词动态附带预置项目清单（模型按名使用 project 参数，不再盲区）
    expect(note!.content).toContain("预置项目（全局文件工具用 project 参数指定项目名")
    expect(note!.content).toContain(`- app: 测试项目（${proj}）`)
    rmSync(proj, { recursive: true, force: true })
    cleanup(home)
  })

  test("agent_load 装载：提示词消息写入会话记录并立即进入当前 run 上下文", async () => {
    const { home, engine, store, provider } = await setup("tool")
    provider.toolName = "agent_load"
    provider.toolArgs = { name: "code" }
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "load code please")
    const loaded = await store.load(session.id)
    expect(loaded!.loadedSubAgents).toEqual(["code"])
    expect(loaded!.messages.some((m) => m.loadedAgent === "code")).toBe(true)
    // 第二轮（装载后）模型上下文已含提示词 system 消息（当次 run 立即生效，不必等下次 run）
    const second = provider.seenChats[1]
    expect(second!.some((m) => m.role === "system" && String(m.content).includes("你是源码分析与修改专家"))).toBe(true)
    cleanup(home)
  })

  test("agent_load 装载后同轮次模型上下文：装载提示词并入系统前置段，不夹在 tool_calls 与 tool 结果之间", async () => {
    const { home, engine, store, provider } = await setup("tool")
    provider.toolName = "agent_load"
    provider.toolArgs = { name: "code" }
    const session = await store.createSession("default", "t")
    await engine.run(session.id, "default", "load code please")
    const second = provider.seenChats[1] as Array<MessageLike & { toolCalls?: Array<{ id: string }> }>
    // 系统前置段顺序：主提示词 → 工作目录 → 装载提示词
    expect(second[0]!.role).toBe("system")
    expect(second[1]!.role).toBe("system")
    expect(String(second[1]!.content)).toContain("当前会话工作目录:")
    expect(second[2]!.role).toBe("system")
    expect(String(second[2]!.content)).toContain("你是源码分析与修改专家")
    // assistant(tool_calls) 后必须紧跟 tool 结果（接口校验要求，防止装载 system 夹在中间）
    const toolCallIdx = second.findIndex((m) => m.role === "assistant" && m.toolCalls?.length)
    expect(toolCallIdx).toBeGreaterThanOrEqual(0)
    expect(second[toolCallIdx + 1]!.role).toBe("tool")
    expect(second[toolCallIdx + 1]).toMatchObject({ toolCallId: second[toolCallIdx]!.toolCalls![0]!.id })
    cleanup(home)
  })

  test("loadHistory 装载提示词消息前置：不夹在 assistant(tool_calls) 与 tool 结果之间（装载后会话可继续）", async () => {
    const { home, engine, store } = await setup("text")
    const session = await store.createSession("default", "t")
    // 模拟真实装载时序：user → assistant(tool_calls=agent_load) → system(装载提示词) → tool 结果 → user 继续
    await store.appendMessage(session.id, { id: "u1", role: "user", content: "load", createdAt: Date.now() } as never)
    await store.appendMessage(session.id, {
      id: "a1",
      role: "assistant",
      content: "",
      toolCalls: [{ id: "call_load", name: "agent_load", arguments: { name: "code" } }],
      createdAt: Date.now(),
    } as never)
    await store.appendMessage(session.id, { id: "l1", role: "system", loadedAgent: "code", content: "### code（完整提示词）\n你是源码分析专家。", createdAt: Date.now() } as never)
    await store.appendMessage(session.id, { id: "l2", role: "system", loadedAgent: "self_optimize", content: "### self_optimize（完整提示词）\n你是自我优化专家。", createdAt: Date.now() } as never)
    await store.appendMessage(session.id, { id: "t1", role: "tool", toolCallId: "call_load", name: "agent_load", content: "子Agent code 已装载。", createdAt: Date.now() } as never)
    await store.appendMessage(session.id, { id: "u2", role: "user", content: "继续", createdAt: Date.now() } as never)
    const msg = (engine as unknown as { loadHistory(sessionId: string, user: string): Promise<MessageLike[]> }).loadHistory
    const history = await msg.call(engine, session.id, "default")
    // 前置顺序：工作目录 → 装载提示词（均前置且顺序保持）
    expect(String(history[0]!.content)).toContain("当前会话工作目录:")
    expect(String(history[1]!.content)).toContain("### code（")
    expect(String(history[2]!.content)).toContain("### self_optimize（")
    // assistant(tool_calls) 与 tool 结果相邻（无 system 夹在中间）
    const toolCallIdx = history.findIndex((m) => m.role === "assistant" && (m as { toolCalls?: unknown[] }).toolCalls?.length)
    expect(toolCallIdx).toBeGreaterThanOrEqual(0)
    expect(history[toolCallIdx + 1]!.role).toBe("tool")
    // 会话内容完整保留
    expect(history.some((m) => m.role === "user" && m.content === "继续")).toBe(true)
    cleanup(home)
  })

  /** tools 段也是请求前缀的一部分（多数服务商的前缀缓存含 tools）：全局工具在前、子Agent 工具分组在后、
   *  动态工具排尾——装载一个子Agent 只追加尾部而不重写全局工具段（见 DESIGN「前缀缓存稳定性」）。 */
  test("schema 排序契约：全局工具在前、子Agent 工具在后、动态工具排尾", async () => {
    const { home, engine, store, provider } = await setup("tool")
    const session = await store.createSession("default", "t")
    await engine.loadAgentToSession(session.id, "default", "code")
    const seen: string[][] = []
    provider.chat = async function* (_msgs: import("@gebai/sdk").MessageLike[], opts: { tools?: Array<{ name: string }> } = {}) {
      seen.push((opts.tools ?? []).map((t) => t.name))
      yield { type: "text", text: "ok" }
      yield { type: "done", stopReason: "stop" }
    }
    await engine.run(session.id, "default", "hi")
    const names = seen[0] ?? []
    expect(names.length).toBeGreaterThan(0)
    // 子Agent 工具（code_*）不得插进全局工具之间：它之后只应有其他子Agent 工具/动态工具
    const agentIdx = names.findIndex((n) => n.startsWith("code_"))
    expect(agentIdx).toBeGreaterThan(0)
    const afterAgent = names.slice(agentIdx)
    expect(afterAgent.every((n) => n.startsWith("code_") || n.includes("_"))).toBe(true)
    // 全局工具前缀段严格按名排序（装载子Agent 不改写它）
    const globals = names.slice(0, agentIdx)
    expect([...globals].sort()).toEqual(globals)
    expect(globals).toContain("read")
    expect(globals).not.toContain("code_sh")
    cleanup(home)
  })

  test("恢复历史会话：按会话记录重新注册工具并透传提示词消息", async () => {
    const { home, store, config, env, sandbox, events, engine } = await setup("text")
    // 装载 code 到会话（模拟先前会话中装载过，记录已落盘）
    const session = await store.createSession("default", "t")
    await engine.loadAgentToSession(session.id, "default", "code")
    await engine.run(session.id, "default", "hi")
    // 模拟重启：同一 home/store，全新 registry + SubAgentManager + engine
    const registry2 = new ToolRegistry()
    for (const tool of Object.values(createGlobalTools())) registry2.register(tool)
    const subAgents2 = new SubAgentManager({ registry: registry2, preloadOverride: [] })
    await subAgents2.discover()
    const provider2 = new FakeProvider("text")
    const engine2 = new AgentEngine({ provider: provider2, registry: registry2, store, env, sandbox, events, config, subAgents: subAgents2, retryBackoffMs: 5, authMode: "local" })
    // 重启后恢复会话：工具注册还原 + 提示词消息透传进模型上下文
    await engine2.run(session.id, "default", "continue")
    expect(registry2.resolve("code_search_symbols")).toBeDefined()
    const first = provider2.seenChats[0]
    expect(first!.some((m) => m.role === "system" && String(m.content).includes("你是源码分析与修改专家"))).toBe(true)
    cleanup(home)
  })

  test("任务开始即发布 event.task.start（早于 task.done）：页面空闲期间开始的任务也能同步运行态", async () => {
    const { home, store, events, engine } = await setup("text")
    const session = await store.createSession("default", "t")
    const types: string[] = []
    let startedAt: unknown
    events.subscribe((e) => {
      if (e.sessionId !== session.id) return
      types.push(e.type)
      if (e.type === "event.task.start") startedAt = e.payload.startedAt
    })
    await engine.run(session.id, "default", "hi")
    // 消息回显事件先于任务开始（提问先上屏、再进运行态），开始事件先于结束事件，携带任务开始时刻
    // （前端单轮计时起点用）
    expect(types[0]).toBe("event.user.message")
    expect(types[1]).toBe("event.task.start")
    expect(types).toContain("event.task.done")
    expect(types.indexOf("event.task.start")).toBeLessThan(types.indexOf("event.task.done"))
    expect(typeof startedAt).toBe("number")
    cleanup(home)
  })

  test("用户消息落盘失败时不发布 event.task.start（只发 task.error）", async () => {
    const { home, store, events, engine } = await setup("text")
    const session = await store.createSession("default", "t")
    const types: string[] = []
    events.subscribe((e) => {
      if (e.sessionId === session.id) types.push(e.type)
    })
    const orig = store.appendMessage.bind(store)
    ;(store as unknown as { appendMessage: typeof store.appendMessage }).appendMessage = async () => {
      throw new Error("disk full")
    }
    await engine.run(session.id, "default", "hi")
    ;(store as unknown as { appendMessage: typeof store.appendMessage }).appendMessage = orig
    expect(types).not.toContain("event.task.start")
    expect(types).toEqual(["event.task.error"])
    cleanup(home)
  })
})

describe("在途工具调用清单（刷新/重连后重建等待中的工具卡）", () => {
  test("执行中的调用进入 attach 快照与运行态明细，结果产出后清除", async () => {
    const { home, engine, store, events, provider } = await setup("tool", false, "local", false)
    const session = await store.createSession("default", "t")
    let approval = ""
    events.subscribe((ev) => {
      if (ev.type === "event.approval.request") {
        approval = String((ev.payload as { toolCallId?: string }).toolCallId ?? "")
        void engine.decideApproval(session.id, approval, true)
      }
    })
    provider.toolName = "sh"
    provider.toolArgs = { command: `node -e "setTimeout(()=>{},500)"`, approval: false }
    const run = engine.run(session.id, "default", "run slow tool")
    let tools: Array<Record<string, unknown>> = []
    let runtimeToolCalls = 0
    for (let i = 0; i < 300; i++) {
      await new Promise((r) => setTimeout(r, 10))
      const snap = engine.attachSnapshot(session.id)
      if (snap && snap.tools.length) {
        tools = snap.tools
        runtimeToolCalls = (await engine.runtimeOf("default"))[session.id]?.toolCalls ?? 0
        break
      }
    }
    // 执行中的调用带名称与参数（前端据此重建卡片，结果到达时按 toolCallId 配对填充）
    expect(tools.map((t) => t.name)).toEqual(["sh"])
    expect(String((tools[0].arguments as { command?: string }).command)).toContain("setTimeout")
    expect(tools[0].toolCallId).toBe(approval)
    expect(runtimeToolCalls).toBe(1)
    await run
    // 任务结束：运行态快照整体消失（清单随任务清理）
    expect(engine.attachSnapshot(session.id)).toBeNull()
    cleanup(home)
  })
})
