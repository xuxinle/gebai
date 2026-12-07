import type { SubAgentDef, Tool } from "@gebai/sdk"
// 系统提示词独立 md 维护（目录形式约定：`{dir}/{dir}.md`，见 AGENTS.md「如何新增子 Agent」）。
import systemPromptBase from "./zhiwang.md" with { type: "text" }
import { zhiwangApprovals, zhiwangTools } from "./zhiwang_tools"

/**
 * 织网（Zhiwang）：驱动霜天的动态神经模型实验室 `zhiwang` 做实验。
 *
 * ## 为什么单独一个子代理（而不是让 shuangtian 顺便干）
 *
 * 织网的**失败模式全部是"读数读反"**，而不是报错：
 *
 * | 现象 | 实际含义 |
 * |---|---|
 * | `accuracy 50% / loss 0.64` | 什么都没学到（输出恒为 0，而一半序列目标就是负的） |
 * | 训练中读步数 | 主循环每帧都在推进，读到的数下一秒就变了——不可复现 |
 * | `grow` 之后 loss 变了 | 缺陷（新边曲线恒零，函数必须逐位不变） |
 * | 无梯度卡在 0.64 | 不是"算法弱"，是**逐点抖动**把搜索吸到平凡解（变异必须按段） |
 *
 * 这些判据属于这个模型（弯曲标量图 + 环 + 无梯度搜索），塞进通用霜天代理会让它
 * 每遇织网就按 MLP 的直觉重新猜一遍。所以：
 *
 * - **模型知识**在提示词里（三条读法、两个数的口径、算法实测结论）；
 * - **实验动作**在自有工具里（`observe`/`train`/`compare`/`edges`/`params`/`layout`/`perturb`）；
 * - **看与操控**仍走霜天全套（`shuangtian_*`，依赖连带装载）。
 *
 * 自有工具全部经控制面 `#zhiwang` 发 `get`/`invoke`，**不自己算模型**：
 * 训练状态的真值在应用进程里，另算一份必然与屏幕分家。
 */
export const name = "zhiwang"

export const description =
  "织网（Zhiwang）：驱动霜天的**动态神经模型实验室** `zhiwang` 做实验——" +
  "这是一个不用张量的网络（节点=标量、边=一维弯曲函数、允许有环、学习走无梯度搜索）。" +
  "能训一段看结果、同起点对比四种算法、按弯曲度找边并画出它的 f(x)、读写参数向量、" +
  "做有结构的扰动实验、改拓扑（加节点/剪零边/展开步数/换任务），并截图核验网络图。" +
  "适用于「这个网络学到什么了」「梯度 vs 无梯度差多少」「改结构会不会崩」「帮我跑一组实验」。 " +
  "输入：实验目标（想验证什么 / 想调到什么程度）。 " +
  "内含霜天子代理的全套工具（`shuangtian_*`）+ 七个实验工具（`zhiwang_*`）。"

// ## 为何要 `.replace(/\r\n/g, "\n")`（实测）
//
// bun 的 `with { type: "text" }` 在 Windows 上会把 `\n` 转成 `\r\n`，提示词里凭空
// 多出几百个 `\r`（日志看不见但进了模型上下文），且与 md 源码不再逐字一致。
export const systemPrompt = systemPromptBase.replace(/\r\n/g, "\n")

export const tools: Record<string, Tool> = { ...zhiwangTools }
export const preload = false

// 依赖只有 `shuangtian`（构建/启动/截图/相机）；自有工具名不带 `shuangtian_` 前缀，
// 两者不构成前缀冲突（registry 禁「子Agent 名互为前缀」）。
export const def: SubAgentDef = {
  name,
  description,
  systemPrompt,
  tools,
  requiresApproval: zhiwangApprovals,
  preload,
  dependencies: ["shuangtian"],
}

export const envVars = [
  {
    name: "ZHIWANG_TARGET",
    description:
      '默认控制目标：`host:port`、纯端口或控制文件路径。缺省自动发现会话目录 .shuangtian/ 下唯一存活的 zhiwang 实例。',
  },
]
