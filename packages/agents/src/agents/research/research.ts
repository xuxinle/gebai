/**
 * 观澜（research）子代理：追踪最前沿的研究。
 *
 * ## 为什么单独一个子代理
 *
 * 前沿追踪与「搜一下」是两件事：
 *
 * | 只是查资料 | 前沿追踪 |
 * |---|---|
 * | web_search 一次就够 | 要**多源**（预印本看当日新稿、正式库看权威出版、医学要看 PubMed） |
 * | 看过就完了 | 要**增量**：上次看到哪，这次只报新的——水位必须落盘 |
 * | 给链接 | 给**判断**：哪几篇真推进了问题 |
 *
 * 前两条落到工具里（多源并发 + 归一、`digest` 的持久化水位），第三条落到提示词里
 * （研究.md 的「判断纪律」）。
 *
 * ## 与 web_search 的分工
 *
 * `web_search`（全局工具，DeepSeek 搜索服务）打的是通用网页；本子代理打的是**学术接口**
 * （结构化元数据 + 摘要 + DOI + 被引），两者互补：学术源拿不到时回落到 web_search 找网页版。
 */
import type { SubAgentDef, ToolSet } from "@gebai/sdk"
import { researchTools } from "./tools"

// 系统提示词独立 md 维护（目录形式约定：`{dir}/{dir}.md`）。
// `.replace(/\r\n/g, "\n")`：bun 的 `with { type: "text" }` 在 Windows 上会把 \n 转成 \r\n，
// 提示词里凭空多出几百个 \r（日志看不见但进了模型上下文）。
import systemPromptRaw from "./research.md" with { type: "text" }

export const name = "research"

export const description =
  "观澜（学术研究）：追踪最前沿的研究——多源并发检索（arXiv/OpenAlex/Crossref/PubMed/bioRxiv/medRxiv）→ 归一去重 → " +
  "给「这批里真正的新东西是什么」的判断。research_search 开放式摸底（各源命中与被引数、开放获取链接）、" +
  "research_paper 取单篇完整摘要、research_watch 固化长期追踪主题（关键词/源/过滤词/节奏）、" +
  "research_digest **增量**追踪（水位落 {GEBAI_HOME}/data/research/，跨会话与定时任务有效，只报上次以来新出现的）、" +
  "research_brief 落 markdown 简报。适用于「这个方向最近有什么新进展」「帮我盯着这个领域」「这几篇值不值得读」「写份周报」。" +
  "输入：研究主题/关键词，或已有的追踪主题名。"

export const systemPrompt = String(systemPromptRaw).replace(/\r\n/g, "\n")

export const tools = researchTools as unknown as ToolSet

/** 全部只读（检索）+ 只写自己的产物目录（主题/水位/简报）——检索类免审批是硬要求：
 *  前沿追踪常由定时任务无人唤醒，卡审批等于追踪链条断掉。 */
export const requiresApproval: Record<string, boolean> = {
  research_search: false,
  research_paper: false,
  research_watch: false,
  research_digest: false,
  research_brief: false,
}

export const preload = false

export const envVars = [
  {
    name: "RESEARCH_MAILTO",
    description: "联系邮箱（Crossref/OpenAlex 的 polite pool，显著降低 429 限流；建议配）",
  },
  {
    name: "RESEARCH_OPENALEX_KEY",
    description: "OpenAlex API key（免费申请，独立日额度；不配则共享 IP 额度，容易被同网段的人挤掉）",
  },
]

export const def: SubAgentDef = {
  name,
  description,
  systemPrompt,
  tools,
  requiresApproval,
  preload,
  envVars,
}
