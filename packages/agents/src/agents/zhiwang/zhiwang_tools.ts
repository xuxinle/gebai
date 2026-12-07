/**
 * 织网的**实验闭环工具组**：把"起应用 → 训一段 → 读曲线与指标 → 结论"收成几次调用。
 *
 * ## 为什么需要自有工具（霜天那套已经够操控界面）
 *
 * `shuangtian_*` 能 `invoke` 任何动作、能 `get` 任何属性，但对织网而言**每一次实验都是同一串固定动作**：
 *
 * | 固定动作 | 手工做法（走 shuangtian_invoke/get） |
 * |---|---|
 * | 训 N 步并看结果 | `invoke step <n>` → `get` 读 loss/accuracy → 自己判断差别是否有意义 |
 * | 跑一次对比实验 | `reset` → `learner X` → `step N` → 记 loss → 再来一遍 y → 手抄进表格 |
 * | 看某条边学成了什么 | `get curves`（30~200 条边全量）→ 自己在 JSON 里找最弯的 → 再 `set inspect_edge` |
 * | 判断"到底学会了没" | 得知道 `loss` 是整库口径、`accuracy` 是符号口径、而 temporal-xor 上两者会打架 |
 *
 * 这些不是"操控界面"，是**实验方法论**——它属于织网这个模型，不属于通用霜天代理。
 *
 * ## 关键设计：所有工具都经控制面（`#zhiwang`），不另开旁路
 *
 * 训练状态的真值在应用的进程里（`#zhiwang` 的 hooks 是唯一实现处）。工具只发 `get`/`invoke`，
 * 不自己算模型——否则"工具说的"与"屏幕上看到的"会分家，而那正是这类实验工具最贵的失败方式。
 */

import { readdirSync } from "node:fs"
import { join } from "node:path"
import type { Tool, ToolContext } from "@gebai/sdk"
import { schema } from "@gebai/sdk/node"
import {
  AGENT_HANDSHAKE,
  ControlError,
  call_once,
  control_app_name,
  resolve_target,
  type ControlTarget,
} from "../shuangtian/shuangtian_client"

/** 织网控制面的元素 id（与应用内 `main.cpp` 的 `set_id("zhiwang")` 必须一致）。 */
export const ZHIWANG_ELEMENT = "zhiwang"

/** 运行期控制文件目录（与霜天子代理同一约定，源在 `shuangtian_tools.ts`）。 */
const RUNTIME_DIR = ".shuangtian"

interface ControlInfo {
  port: number
  pid: number
  token?: string
}

function runtimeDir(ctx: ToolContext): string {
  return ctx.resolvePath(RUNTIME_DIR)
}

async function readControlFile(path: string): Promise<ControlInfo | null> {
  try {
    const raw = (await Bun.file(path).json()) as { port?: unknown; pid?: unknown; token?: unknown }
    const port = Number(raw.port ?? 0)
    if (!Number.isFinite(port) || port <= 0) return null
    return {
      port,
      pid: Number(raw.pid ?? 0),
      token: typeof raw.token === "string" ? raw.token : undefined,
    }
  } catch {
    return null
  }
}

/**
 * 解析控制目标：显式 `target` > 环境变量 `ZHIW​ANG_TARGET` > 运行期目录里唯一的 zhiwang 实例。
 *
 * 只认 `zhiwang-control.json` / `*-control.json` 中 `app === "zhiwang"` 的那一个：
 * 会话里同时开着别的霜天应用（gbcode / gallery）是常态，猜错会连到另一个应用上，
 * 报出来的错误全是"未找到元素 zhiwang"——比"没找到实例"难查得多。
 */
export async function resolveZhiwangTarget(
  ctx: ToolContext,
  args: Record<string, unknown>,
): Promise<ControlTarget> {
  const explicit = String(args.target ?? "").trim() || String(ctx.env.ZHIWANG_TARGET ?? "").trim()
  if (explicit) return resolve_target(explicit)

  const dir = runtimeDir(ctx)
  let files: string[] = []
  try {
    files = readdirSync(dir)
      .filter((name) => name.endsWith("-control.json"))
      .map((name) => join(dir, name))
      .sort()
  } catch {
    files = []
  }
  const alive: Array<{ file: string; info: ControlInfo }> = []
  for (const file of files) {
    if (control_app_name(file) !== "zhiwang") continue
    const info = await readControlFile(file)
    if (info) alive.push({ file, info })
  }
  if (alive.length === 1) return resolve_target(alive[0].file)
  if (alive.length === 0) {
    throw new ControlError(
      "not_found",
      "没找到在跑的织网实例：先 shuangtian_run(action=start, target=zhiwang)，" +
        `或用 target 指定控制文件 / "host:port"（运行期目录：${dir}）`,
    )
  }
  throw new ControlError(
    "ambiguous",
    `有 ${alive.length} 个织网实例（${alive.map((item) => item.file).join("、")}）：请用 target 指定一个`,
  )
}

interface ControlOutcome {
  ok: boolean
  text: string
  data?: unknown
}

/** 统一调用入口：连不上/协议错都折成可读文本，不抛到工具层。 */
async function ctl(
  ctx: ToolContext,
  args: Record<string, unknown>,
  method: string,
  params: Record<string, unknown> = {},
  timeout_ms = 30_000,
): Promise<ControlOutcome> {
  try {
    const target = await resolveZhiwangTarget(ctx, args)
    await call_once(target, "hello", { agent: AGENT_HANDSHAKE }, 8000)
    const result = (await call_once(target, method, params, timeout_ms)) as {
      ok: boolean
      result?: unknown
      error?: { code: string; message: string }
    }
    if (!result.ok) {
      const code = (result.error?.code ?? "internal") as ConstructorParameters<typeof ControlError>[0]
      throw new ControlError(code, `${method} 失败: ${result.error?.message ?? "未知错误"}`)
    }
    return { ok: true, text: JSON.stringify(result.result ?? {}, null, 2), data: result.result }
  } catch (error) {
    const message = error instanceof ControlError ? `${error.code}: ${error.message}` : String(error)
    return { ok: false, text: `织网控制通道调用失败（${method}）：${message}` }
  }
}

/** 读控制面全部属性（`get` 的 `props` 表；值一律字符串）。 */
async function readProps(
  ctx: ToolContext,
  args: Record<string, unknown>,
): Promise<{ ok: boolean; props: Record<string, string>; text: string }> {
  const got = await ctl(ctx, args, "get", { id: ZHIWANG_ELEMENT })
  if (!got.ok) return { ok: false, props: {}, text: got.text }
  const props = (got.data as { props?: Record<string, string> } | undefined)?.props ?? {}
  return { ok: true, props, text: got.text }
}

/**
 * 发动作并**检查 handled**。
 *
 * 为什么必须检查：`invoke` 的 `ok=true` 只代表"元素找到了、命令到了"，
 * 动作到底有没有发生看 `handled`（回包顶层还会带 `error` 说明原因）。
 * 只看 `ok` 就会把"动作名拼错"读成"已执行"——这类静默失败在实验里代价最高
 * （你以为换了算法，其实还在梯度下降，然后拿这个结论去解释损失曲线）。
 */
async function act(
  ctx: ToolContext,
  args: Record<string, unknown>,
  action: string,
  argument?: string,
): Promise<{ ok: boolean; text: string }> {
  const params: Record<string, unknown> = { id: ZHIWANG_ELEMENT, action }
  if (argument !== undefined) params.argument = argument
  const outcome = await ctl(ctx, args, "invoke", params)
  if (!outcome.ok) return { ok: false, text: outcome.text }
  const result = outcome.data as { handled?: boolean; error?: string } | undefined
  if (result?.handled === false) {
    return { ok: false, text: `动作 ${action} 未执行：${result.error ?? "组件没接这个动作"}` }
  }
  return { ok: true, text: outcome.text }
}

/** 当前模型的一句话摘要（工具输出首行都用它，便于横向比较多次实验）。 */
function summaryLine(props: Record<string, string>): string {
  const get = (key: string, fallback = "-"): string => props[key] ?? fallback
  return (
    `任务 ${get("task")} · 算法 ${get("learner_label")} · 步 ${get("step")} · ` +
    `loss ${get("loss")} · 准确率 ${get("accuracy")} · ` +
    `节点 ${get("nodes")}/边 ${get("edges")}（回边 ${get("recurrent")}）· ` +
    `展开 ${get("unroll")} · ${get("paused") === "true" ? "已暂停" : "训练中"}`
  )
}

// ============================================================ observe

/**
 * 现状快照：一次调用回答"这台网络现在什么样"。
 *
 * 为什么不直接让调用方 `shuangtian_get(id="zhiwang")`：那个回包有 20+ 个属性、
 * 其中 `params` 是 380 个浮点的长串（在上下文里纯属噪声）。这里按"第一次读它时
 * 真正要回答的问题"重排：拓扑、训练进度、算法、以及**读数口径**。
 */
export const observeTool: Tool = {
  name: "observe",
  safeMode: true,
  description:
    "读织网现状（一次调用拿到全部关键量）：任务/算法/步数/整库损失/准确率/拓扑（层宽、节点、边、回边）"
    + "/展开步数/曲线控制点数/参数个数/是否暂停。首行是一句话摘要，后面是逐项明细与**读数口径说明**。"
    + "不含参数向量（那有 380 个数，读 `params` 请用 load_params）。",
  parameters: schema(
    {
      target: { type: "string", description: '控制文件路径或 "host:port"（缺省自动发现唯一的 zhiwang 实例）' },
    },
    [],
  ),
  async execute(args, ctx) {
    const read = await readProps(ctx, args)
    if (!read.ok) return { output: read.text }
    const p = read.props
    const lines = [
      summaryLine(p),
      "",
      `任务        ${p.task}（${p.task_title}）`,
      `算法        ${p.learner} = ${p.learner_label}`,
      `步数        ${p.step}`,
      `损失        ${p.loss}   ← 整库平均平方误差（与 evaluate 同一公式）`,
      `准确率      ${p.accuracy}   ← 输出符号 vs 目标符号，按序列计`,
      `拓扑        ${p.shape}（层宽）· ${p.nodes} 节点 / ${p.edges} 边 / ${p.recurrent} 条回边 · ${p.layers} 层`,
      `展开步数    ${p.unroll}   ← 环能承载的记忆长度`,
      `曲线控制点  每条曲线 ${p.knots} 个控制点 · 参数共 ${p.params_count} 个`,
      `学习率      ${p.learning_rate}${p.learner === "gradient" ? "" : "（对无梯度算法无效）"}`,
      `探索步幅    ${p.sigma}${p.learner === "gradient" ? "（对无梯度算法无效）" : ""}`,
      `状态        ${p.paused === "true" ? "已暂停（不会自己训练）" : "训练中（主循环每帧推进）"}`,
      `最近动作    ${p.last_action || "(无)"}${p.last_error ? ` · 上一次失败：${p.last_error}` : ""}`,
    ]
    return { output: lines.join("\n"), data: p }
  },
}

// ============================================================ train

/**
 * 训练：推进 N 步并回读结果。
 *
 * 与 `invoke step` 的区别只有两点，但两点都很贵：
 * ① **先暂停**（训练中的主循环会同时跑，步数读数会漂移，实验不可复现）；
 * ② **回读整库指标并给出"该看哪个数"**（temporal-xor 上 loss 与 accuracy 会打架，见提示词）。
 */
export const trainTool: Tool = {
  name: "train",
  safeMode: true,
  description:
    "推进训练 N 步并回读结果（整库损失 + 准确率 + 拓扑）。`paused=true`（默认）会**先暂停主循环**再步进——"
    + "否则后台每帧也在训练，步数与损失读数不可复现。`learner` 可在步进前切换算法"
    + "（gradient/evolution/annealing/random，切换时从当前参数继续）。`reset=true` 先重建网络与任务。",
  parameters: schema(
    {
      steps: { type: "number", description: "推进步数（缺省 100；无梯度模式下 1 步 = 生成一批候选并评估）" },
      learner: { type: "string", description: "步进前切换算法（缺省不切）" },
      reset: { type: "boolean", description: "true = 先重建网络与任务（从头再来，不用重启进程）" },
      paused: { type: "boolean", description: "是否先暂停主循环（缺省 true）" },
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const steps = Math.max(1, Math.min(200_000, Number(args.steps ?? 100) || 100))
    const paused = args.paused === undefined ? true : Boolean(args.paused)
    const log: string[] = []

    if (args.reset === true) {
      const done = await act(ctx, args, "reset")
      if (!done.ok) return { output: done.text }
      log.push("已重置网络与任务")
    }
    if (paused) {
      const done = await act(ctx, args, "pause")
      if (!done.ok) return { output: done.text }
      log.push("已暂停主循环")
    }
    if (typeof args.learner === "string" && args.learner.trim()) {
      const done = await act(ctx, args, "learner", args.learner.trim())
      if (!done.ok) return { output: done.text }
      log.push(`已切算法 → ${args.learner.trim()}`)
    }

    const before = await readProps(ctx, args)
    if (!before.ok) return { output: before.text }

    // 基线必须**真测一次**：step 0 时 `loss` 属性还是 0（从未前向过），
    // 直接拿它当基线会让首轮实验显示“loss 从 0 升到 0.64”——看上去像训练把模型弄差了，
    // 实际是“基线根本没量过”。`evaluate` 不给参数就是纯前向，不会改网络也不会碰学习器。
    await act(ctx, args, "evaluate")
    const measured = await readProps(ctx, args)
    const baseline = measured.ok && measured.props.eval_loss !== "none"
      ? Number(measured.props.eval_loss)
      : Number(before.props.loss ?? 0)

    const stepDone = await act(ctx, args, "step", String(steps))
    if (!stepDone.ok) return { output: stepDone.text }

    const after = await readProps(ctx, args)
    if (!after.ok) return { output: after.text }
    const p = after.props
    const lossBefore = baseline
    const lossAfter = Number(p.loss ?? 0)
    const delta = lossAfter - lossBefore
    const arrow = delta < -1e-6 ? "↓ 降" : delta > 1e-6 ? "↑ 升" : "= 没动"

    const lines = [
      summaryLine(p),
      "",
      ...log.map((line) => `· ${line}`),
      `步进        ${steps} 步（${before.props.step} → ${p.step}）`,
      `损失        ${lossBefore.toFixed(6)} → ${lossAfter.toFixed(6)}（${arrow} ${delta >= 0 ? "+" : ""}${delta.toFixed(6)}）`,
      `准确率      ${before.props.accuracy} → ${p.accuracy}`,
      `拓扑        ${p.shape} · ${p.nodes} 节点 / ${p.edges} 边（回边 ${p.recurrent}）`,
      "",
      "读数口径：loss 是**整库**平均平方误差；accuracy 是**输出符号**判对的比例。",
      "  · loss 不降而 accuracy 不涨 → 这一档算法/超参没推动它（换算法或调步幅，别加步数硬耗）。",
      "  · temporal-xor 上两者会打架：输出恒为 0 时 loss 卡在 0.64 而 accuracy 能到 0.5（一半序列目标就是负）。",
      "    判据以 **loss 明显下降**为准，accuracy 只作旁证。",
    ]
    return { output: lines.join("\n"), data: { before: before.props, after: p } }
  },
}

// ============================================================ experiment

/** 一次对比的原始记录。 */
interface TrialRecord {
  learner: string
  steps: number
  sigma?: number
  lr?: number
  loss: number
  accuracy: number
  step: number
  elapsed_ms: number
}

/**
 * 对比实验：同一任务/同一结构上跑若干算法，回一张表。
 *
 * ## 为什么值得一个专门工具
 *
 * 织网的存在理由之一就是"梯度 vs 无梯度谁更强"这个问题（README §6 如实记着
 * 无梯度三种算法都还没到 100%）。回答它需要**同起点、同步数、同超参**地跑多轮，
 * 而手工做这件事每次都要 reset → 切算法 → 步进 → 抄数 → 再来一遍；
 * 抄错一格，结论就反了。
 */
export const compareTool: Tool = {
  name: "compare",
  safeMode: true,
  description:
    "对比实验：在**同一起点**（先 reset）上依次跑多个算法，每轮跑同样步数，回一张"
    + "「算法 / 步数 / 损失 / 准确率 / 耗时」表，并按损失排序给出最好的一档。"
    + "用于回答「梯度 vs 无梯度谁更好」「哪个步幅合适」。`learners` 缺省 = 全部四档。",
  parameters: schema(
    {
      learners: {
        type: "array",
        description: '要比较的算法（缺省 ["gradient","evolution","annealing","random"]）',
        items: { type: "string" },
      },
      steps: { type: "number", description: "每个算法跑的步数（缺省 300）" },
      sigma: { type: "number", description: "无梯度算法的探索步幅（缺省不设，用各算法默认）" },
      lr: { type: "number", description: "梯度下降的学习率（缺省不设）" },
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const steps = Math.max(1, Math.min(100_000, Number(args.steps ?? 300) || 300))
    const raw = Array.isArray(args.learners) ? (args.learners as unknown[]) : null
    const learners = (raw && raw.length > 0 ? raw.map((item) => String(item)) : [
      "gradient",
      "evolution",
      "annealing",
      "random",
    ]).filter((name) => name.trim().length > 0)

    const records: TrialRecord[] = []
    const failures: string[] = []
    for (const learner of learners) {
      // 每一轮都从**同一起点**开始：不 reset 的话后一个算法接的是前一个的结果，
      // 表里的差就不是"算法差别"而是"先后顺序差别"。
      const resetDone = await act(ctx, args, "reset")
      if (!resetDone.ok) return { output: resetDone.text }
      const pauseDone = await act(ctx, args, "pause")
      if (!pauseDone.ok) return { output: pauseDone.text }
      const learnerDone = await act(ctx, args, "learner", learner)
      if (!learnerDone.ok) {
        failures.push(`${learner}: ${learnerDone.text}`)
        continue
      }
      if (typeof args.sigma === "number" && learner !== "gradient") {
        await act(ctx, args, "sigma", String(args.sigma))
      }
      if (typeof args.lr === "number" && learner === "gradient") {
        await act(ctx, args, "lr", String(args.lr))
      }
      const started = Date.now()
      const stepDone = await act(ctx, args, "step", String(steps))
      const elapsed = Date.now() - started
      if (!stepDone.ok) {
        failures.push(`${learner}: ${stepDone.text}`)
        continue
      }
      const read = await readProps(ctx, args)
      if (!read.ok) return { output: read.text }
      records.push({
        learner,
        steps,
        sigma: typeof args.sigma === "number" ? args.sigma : undefined,
        lr: typeof args.lr === "number" ? args.lr : undefined,
        loss: Number(read.props.loss ?? 0),
        accuracy: Number(read.props.accuracy ?? 0),
        step: Number(read.props.step ?? 0),
        elapsed_ms: elapsed,
      })
    }

    if (records.length === 0) {
      return { output: `一轮都没跑成：\n${failures.map((line) => `  · ${line}`).join("\n")}` }
    }

    const sorted = [...records].sort((a, b) => a.loss - b.loss)
    const lines = [
      `对比实验：每个算法 ${steps} 步，同一起点（每轮先 reset）`,
      "",
      "算法        损失       准确率   步数   耗时ms",
      ...sorted.map(
        (r) =>
          `${r.learner.padEnd(11)} ${r.loss.toFixed(6).padStart(9)}  ` +
          `${(r.accuracy * 100).toFixed(1).padStart(6)}%  ${String(r.step).padStart(5)}  ${String(r.elapsed_ms).padStart(7)}`,
      ),
      "",
      `最好的一档：${sorted[0].learner}（loss ${sorted[0].loss.toFixed(6)}）`,
      "注意（实测）：织网里三个无梯度学习器的随机数发生器在**构造时按固定种子播种**，",
      "  而 `reset()` 不重新播种——所以同一组参数重复跑 `compare`，结果会**逐位相同**（确定性）。",
      "  · 这不是缺陷：可复现的实验本来就是好事，也是能说“这个数就是这个数”的前提。",
      "  · 但它意味着“多跑几次看排序稳不稳”**对这三个算法无效**：那只能验证确定性。",
      "    要知道排序是不是偶然，得改步数/改 `sigma`/先 `reset` 再让梯度走一段作为不同起点。",
      "  · 一次之差在 0.05 以内基本当作同档。",
    ]
    if (failures.length > 0) {
      lines.push("", "失败项：", ...failures.map((line) => `  · ${line}`))
    }
    return { output: lines.join("\n"), data: records }
  },
}

// ============================================================ edges

/** `curves` 属性里的一条边（只列本工具用到的字段）。 */
interface EdgeCurve {
  from: number
  to: number
  bend: number
  recurrent: boolean
  knots?: number[]
  samples?: number[]
  at_neg1?: number
  at_0?: number
  at_pos1?: number
}

/**
 * 看边：列出最弯的几条边，或直接画出某条的 f(x)。
 *
 * ## 为什么这是织网最核心的读法
 *
 * 这个模型的非线性**不在层里，而在每条边自己的曲线上**。所以"网络学到了什么"
 * 只能从"边把输入弯成了什么形状"读出来——这正是界面上选中边时右下角画的那张图。
 * 工具做的是同一件事，只是能**按弯曲度排序**（界面要一条条点）。
 */
export const edgesTool: Tool = {
  name: "edges",
  safeMode: true,
  description:
    "读边上的弯曲曲线——织网的核心读法（非线性在边上，不在层里）。"
    + "不给 `edge` = 按**弯曲度**降序列出最弯的 N 条（含回边标记）；给 `edge` = 画出那条边的完整 f(x)"
    + "（控制点、17 点采样、f(-1)/f(0)/f(+1)）。弯曲度 0 = 直通（线性），越大越像在做判断/门限。",
  parameters: schema(
    {
      edge: { type: "number", description: "指定边下标（给了就画这一条）" },
      limit: { type: "number", description: "列表模式返回几条（缺省 8）" },
      recurrent_only: { type: "boolean", description: "true = 只看回边（承载记忆的那些）" },
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const read = await readProps(ctx, args)
    if (!read.ok) return { output: read.text }
    const p = read.props
    const curvesRaw = p.curves
    if (!curvesRaw) {
      return { output: "控制面没回 curves（应用可能不是织网，或版本过旧未含控制面）" }
    }
    let parsed: { edge_list?: EdgeCurve[]; node_list?: Array<{ label?: string }> } = {}
    try {
      parsed = JSON.parse(curvesRaw) as typeof parsed
    } catch {
      return { output: `curves 解析失败（${curvesRaw.length} 字符）——应用与工具版本可能不匹配` }
    }
    const list = parsed.edge_list ?? []
    if (list.length === 0) return { output: "网络里没有边" }
    const label = (index: number): string => parsed.node_list?.[index]?.label ?? `#${index}`

    if (typeof args.edge === "number") {
      const index = Math.trunc(args.edge)
      if (index < 0 || index >= list.length) {
        return { output: `边下标越界：${index}（共 ${list.length} 条，下标 0~${list.length - 1}）` }
      }
      // 先让控制面选中它：这样取回的曲线与界面上高亮的那条**同源**，
      // 而不是工具自己从全量里挑出来（挑错了没人发现）。
      const selected = await ctl(ctx, args, "set", { id: ZHIWANG_ELEMENT, props: { inspect_edge: String(index) } })
      const rejected = (selected.data as { rejected?: unknown } | undefined)?.rejected
      const viaCurve = rejected ? null : await readProps(ctx, args)
      const curveText = viaCurve?.ok ? viaCurve.props.curve : undefined
      let curve: EdgeCurve | null = null
      if (curveText && curveText !== "none") {
        try {
          curve = JSON.parse(curveText) as EdgeCurve
        } catch {
          curve = null
        }
      }
      const edge = curve ?? list[index]
      const samples = (edge.samples ?? []).map((value) => value.toFixed(3))
      const lines = [
        `边 ${edge.from}（${label(edge.from)}）→ ${edge.to}（${label(edge.to)}）${edge.recurrent ? "  ★回边（承载记忆）" : ""}`,
        `弯曲度 ${Number(edge.bend).toFixed(4)}（0 = 直通）`,
        `f(-1) = ${(edge.at_neg1 ?? 0).toFixed(4)}   f(0) = ${(edge.at_0 ?? 0).toFixed(4)}   f(+1) = ${(edge.at_pos1 ?? 0).toFixed(4)}`,
        `采样 x=-1→+1：${samples.join(" ")}`,
      ]
      if (edge.knots && edge.knots.length > 0) {
        lines.push(`控制点（${edge.knots.length} 个，就是参数）：${edge.knots.map((v) => v.toFixed(3)).join(" ")}`)
      }
      lines.push(
        "",
        "怎么读：采样点与屏幕右下角那条曲线是同一份 f(x)。",
        "  · 一条直线 = 这条边只做加权，没做判断；S 形/台阶 = 它在当门限用。",
        "  · 回边（紫色）的形状决定'上一步的状态怎么影响这一步'——记忆就长在这里。",
      )
      return { output: lines.join("\n"), data: edge }
    }

    const limit = Math.max(1, Math.min(list.length, Number(args.limit ?? 8) || 8))
    const recurrentOnly = args.recurrent_only === true
    const ranked = list
      .map((edge, index) => ({ index, edge }))
      .filter((item) => !recurrentOnly || item.edge.recurrent)
      .sort((a, b) => Number(b.edge.bend) - Number(a.edge.bend))
      .slice(0, limit)

    const lines = [
      summaryLine(p),
      "",
      recurrentOnly ? `最弯的 ${ranked.length} 条回边：` : `最弯的 ${ranked.length} 条边（共 ${list.length} 条）：`,
      "下标  边            弯曲度   回边",
      ...ranked.map(
        (item) =>
          `${String(item.index).padStart(4)}  ${`${label(item.edge.from)}→${label(item.edge.to)}`.padEnd(12)}  ` +
          `${Number(item.edge.bend).toFixed(4).padStart(6)}  ${item.edge.recurrent ? "★" : " "}`,
      ),
      "",
      "看图：edges {edge: <下标>} 会画出那条边的 f(x)（同时在界面上选中它）。",
    ]
    return { output: lines.join("\n"), data: ranked }
  },
}

// ============================================================ load_params

/**
 * 参数向量的读/写（无梯度搜索的外部接口）。
 *
 * ## 这个工具为什么存在
 *
 * 织网的参数面是一个**纯黑箱函数**（`learners.hpp` 就是靠它在搜索）。把这条通道
 * 开放给脚本之后，外部可以自己写搜索策略：读参数 → 改一批 → `evaluate` 看损失
 * → 决定收不收。这是"AI 自己改进学习算法"的入口，而不是绕过界面。
 */
export const paramsTool: Tool = {
  name: "params",
  safeMode: false,
  description:
    "读写参数向量（无梯度搜索的外部接口）。`mode=get`（缺省）返回当前全部参数（JSON 数组，长度 = params_count）；"
    + "`mode=set` 写回（必须先用 get 读、再原样改，长度不符会**整体拒绝**——结构变了旧参数就作废）；"
    + "`mode=evaluate` 只做前向评估、**不改网络**（给了 params 就先写入再评估）。"
    + "用于「外部自己跑搜索策略」或「验证某个参数向量到底有多好」。"
    + "⚠ 参数不是逐个对应某个神经元——顺序是：先所有边的控制点、再所有节点的激活控制点 + 偏置。"
    + "要按结构定位请用 `layout`。",
  parameters: schema(
    {
      mode: { type: "string", enum: ["get", "set", "evaluate"], description: "get / set / evaluate（缺省 get）" },
      params: { type: "array", description: "参数数组（set 必填；evaluate 可选=先写入再评估）", items: { type: "number" } },
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const mode = String(args.mode ?? "get")
    const raw = args.params
    const values = Array.isArray(raw) ? raw.map((item) => Number(item)) : null

    if (mode === "get") {
      const read = await readProps(ctx, args)
      if (!read.ok) return { output: read.text }
      const paramsText = read.props.params ?? "[]"
      let parsed: number[] = []
      try {
        parsed = JSON.parse(paramsText) as number[]
      } catch {
        return { output: `params 解析失败：${paramsText.slice(0, 200)}` }
      }
      return {
        output:
          `${summaryLine(read.props)}\n\n参数 ${parsed.length} 个（期望 ${read.props.params_count} 个）：\n` +
          JSON.stringify(parsed),
        data: { params: parsed, params_count: Number(read.props.params_count ?? 0) },
      }
    }

    if (!values) return { output: `mode=${mode} 需要 params 数组` }
    if (values.some((item) => !Number.isFinite(item))) {
      return { output: "params 里有非数字项" }
    }

    if (mode === "set") {
      const written = await ctl(ctx, args, "set", {
        id: ZHIWANG_ELEMENT,
        props: { params: JSON.stringify(values) },
      })
      if (!written.ok) return { output: written.text }
      const result = written.data as { changed?: string[]; rejected?: Array<{ name: string; reason: string }> }
      if (result.rejected && result.rejected.length > 0) {
        const read = await readProps(ctx, args)
        const why = read.ok && read.props.last_error ? read.props.last_error : JSON.stringify(result.rejected)
        return { output: `参数被拒（整体未写入）：${why}` }
      }
      const read = await readProps(ctx, args)
      if (!read.ok) return { output: read.text }
      return {
        output: `已写入 ${values.length} 个参数。\n${summaryLine(read.props)}\n\n（记得用 evaluate 或 train 看它到底好不好）`,
        data: read.props,
      }
    }

    // evaluate
    const done = await act(ctx, args, "evaluate", JSON.stringify(values))
    if (!done.ok) return { output: done.text }
    const read = await readProps(ctx, args)
    if (!read.ok) return { output: read.text }
    return {
      output:
        `评估结果：loss = ${read.props.eval_loss}\n` +
        `${summaryLine(read.props)}\n\n` +
        "（evaluate 只做前向：不碰梯度、不更新学习器的最好解。它衡量的是**这个参数向量有多好**。）",
      data: { eval_loss: Number(read.props.eval_loss ?? NaN), props: read.props },
    }
  },
}

// ============================================================ layout

/**
 * 参数 ↔ 结构的对照表：告诉调用方"第 k 个参数是哪个节点/哪条边的第几个控制点"。
 *
 * 没有它，`params` 就是 380 个无意义的浮点数。有了它，才能做"只调某条边的形状"
 * 这类有结构的搜索——而那正是这个模型最值得被外部优化的地方。
 */
export const layoutTool: Tool = {
  name: "layout",
  safeMode: true,
  description:
    "参数向量的结构对照表：说明第几个参数属于哪条边（边的 from→to）或哪个节点（激活曲线/偏置），"
    + "并给出每个段的偏移与长度。配合 `params` 使用，才能做「只改某条边」「只改偏置」这类有结构的操作。"
    + "顺序规则：先所有边（每条 knots 个控制点），再所有节点（节点激活曲线 knots 个 + 1 个偏置）。",
  parameters: schema(
    {
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const read = await readProps(ctx, args)
    if (!read.ok) return { output: read.text }
    const p = read.props
    const knots = Number(p.knots ?? 9)
    let parsed: {
      edge_list?: Array<{ from: number; to: number; recurrent: boolean }>
      node_list?: Array<{ label?: string; layer?: number; input?: boolean; output?: boolean }>
    } = {}
    try {
      parsed = JSON.parse(p.topology ?? "{}") as typeof parsed
    } catch {
      return { output: "topology 解析失败" }
    }
    const edges = parsed.edge_list ?? []
    const nodes = parsed.node_list ?? []

    const lines = [
      summaryLine(p),
      "",
      `参数顺序（共 ${p.params_count} 个）：`,
      `  ① 边：${edges.length} 条 × ${knots} 个控制点 = ${edges.length * knots}`,
      `  ② 节点：${nodes.length} 个 ×（${knots} 个激活点 + 1 个偏置）= ${nodes.length * (knots + 1)}`,
      "",
      "边段（下标 = 参数向量里的起始位置）：",
    ]
    let cursor = 0
    for (let index = 0; index < edges.length; index++) {
      const edge = edges[index]
      const from = nodes[edge.from]?.label ?? `#${edge.from}`
      const to = nodes[edge.to]?.label ?? `#${edge.to}`
      lines.push(`  [${String(cursor).padStart(4)}] edge ${String(index).padStart(3)}  ${from}→${to}${edge.recurrent ? " ★回边" : ""}`)
      cursor += knots
    }
    lines.push("", "节点段：")
    for (const node of nodes) {
      const tag = node.input ? "（输入）" : node.output ? "（输出）" : ""
      lines.push(
        `  [${String(cursor).padStart(4)}] node ${String(node.label ?? "?").padEnd(6)} 层 ${node.layer}${tag} —— ` +
          `激活 ${cursor}~${cursor + knots - 1}，偏置 ${cursor + knots}`,
      )
      cursor += knots + 1
    }
    lines.push("", `合计 ${cursor} 个（应与 params_count=${p.params_count} 一致）`)
    return { output: lines.join("\n"), data: { knots, edges: edges.length, nodes: nodes.length, total: cursor } }
  },
}

// ============================================================ perturb

/**
 * 有结构的扰动：只改指定的一段，然后评估——**外部搜索策略的最小原语**。
 *
 * 为什么不做成"随机搜索"整个工具：搜索策略是实验对象，不该被工具写死。
 * 织网自己已经内置了进化/退火/随机三种（`learners.hpp`）；这里要提供的是
 * "按结构定位后改一段"这个原语，让调用方能试**别的**策略
 * （例如"只抖动回边曲线"——那正好是记忆的载体）。
 */
export const perturbTool: Tool = {
  name: "perturb",
  safeMode: false,
  description:
    "有结构的扰动实验：只改参数向量里指定的一段（某条边的全部控制点 / 某个节点的偏置 / 整个向量），"
    + "幅度 ±scale，然后立刻评估并回损失。可重复 `trials` 次取最好/最差，用于「这条边到底重不重要」"
    + "「只动回边能不能改进」这类有结构的问题。默认**不留改动**（评估完恢复原参数）。",
  parameters: schema(
    {
      edge: { type: "number", description: "只动这条边的控制点（与 node 二选一；都不给 = 整个向量）" },
      node: { type: "number", description: "只动这个节点的激活曲线" },
      bias: { type: "number", description: "只动这个节点的偏置" },
      scale: { type: "number", description: "扰动幅度（均匀分布 ±scale，缺省 0.1）" },
      trials: { type: "number", description: "试几次（缺省 8）" },
      keep_best: { type: "boolean", description: "true = 把最好的那次留下（缺省 false，恢复原样）" },
      target: { type: "string", description: "控制文件路径或 host:port" },
    },
    [],
  ),
  async execute(args, ctx) {
    const read = await readProps(ctx, args)
    if (!read.ok) return { output: read.text }
    const p = read.props
    const knots = Number(p.knots ?? 9)
    let edges: Array<{ from: number; to: number; recurrent: boolean }> = []
    let nodes: Array<{ label?: string }> = []
    try {
      const topo = JSON.parse(p.topology ?? "{}") as {
        edge_list?: typeof edges
        node_list?: typeof nodes
      }
      edges = topo.edge_list ?? []
      nodes = topo.node_list ?? []
    } catch {
      return { output: "topology 解析失败" }
    }
    let base: number[] = []
    try {
      base = JSON.parse(p.params ?? "[]") as number[]
    } catch {
      return { output: "params 解析失败" }
    }
    if (base.length === 0) return { output: "读不到参数向量" }

    // 定位要动的下标区间
    let range: [number, number] = [0, base.length - 1]
    let label = "整个向量"
    if (typeof args.edge === "number") {
      const index = Math.trunc(args.edge)
      if (index < 0 || index >= edges.length) {
        return { output: `边下标越界：${index}（共 ${edges.length} 条）` }
      }
      range = [index * knots, index * knots + knots - 1]
      const edge = edges[index]
      label = `边 ${index}（${nodes[edge.from]?.label ?? edge.from}→${nodes[edge.to]?.label ?? edge.to}）${edge.recurrent ? " ★回边" : ""} 的控制点`
    } else if (typeof args.node === "number" || typeof args.bias === "number") {
      const nodeIndex = Math.trunc(Number(args.node ?? args.bias))
      if (nodeIndex < 0 || nodeIndex >= nodes.length) {
        return { output: `节点下标越界：${nodeIndex}（共 ${nodes.length} 个）` }
      }
      const activationStart = edges.length * knots
      const base0 = activationStart + nodeIndex * (knots + 1)
      if (typeof args.bias === "number") {
        range = [base0 + knots, base0 + knots]
        label = `节点 ${nodes[nodeIndex]?.label ?? nodeIndex} 的偏置`
      } else {
        range = [base0, base0 + knots - 1]
        label = `节点 ${nodes[nodeIndex]?.label ?? nodeIndex} 的激活曲线`
      }
    }

    const scale = Math.max(1e-4, Number(args.scale ?? 0.1) || 0.1)
    const trials = Math.max(1, Math.min(500, Number(args.trials ?? 8) || 8))
    const results: Array<{ trial: number; loss: number; candidate: number[] }> = []

    for (let trial = 0; trial < trials; trial++) {
      const candidate = [...base]
      for (let i = range[0]; i <= range[1]; i++) {
        candidate[i] += (Math.random() * 2 - 1) * scale
      }
      const evaluated = await act(ctx, args, "evaluate", JSON.stringify(candidate))
      if (!evaluated.ok) return { output: evaluated.text }
      const after = await readProps(ctx, args)
      if (!after.ok) return { output: after.text }
      results.push({ trial, loss: Number(after.props.eval_loss ?? NaN), candidate })
    }

    // 基线：把原参数写回并评估（同时把网络恢复成原样——
    // “做完实验模型却变了”是最不可接受的副作用）。
    const baseline = await act(ctx, args, "evaluate", JSON.stringify(base))
    if (!baseline.ok) return { output: baseline.text }
    const baseRead = await readProps(ctx, args)
    const baseLoss = Number(baseRead.ok ? baseRead.props.eval_loss : NaN)

    const valid = results.filter((item) => Number.isFinite(item.loss))
    if (valid.length === 0) return { output: "所有试点都评估失败（eval_loss 读不到）" }
    const best = valid.reduce((acc, item) => (item.loss < acc.loss ? item : acc), valid[0])
    const worst = valid.reduce((acc, item) => (item.loss > acc.loss ? item : acc), valid[0])
    const improved = valid.filter((item) => item.loss < baseLoss - 1e-6).length

    // **饱和诊断**（实测踩过）：所有试点的 loss 完全相同时，最可能是这一段
    // 当前卡在激活曲线的**夹取平台上**（曲线定义域外夹到端点值，斜率恒 0）。
    // 实现在 `GraphNet::forward`：`act_i(Σ f + b_i)`——偏置被吞进曲线的饱和段里，
    // 往更饱和的方向推**一个数值都不会变**，往另一方向才会动。
    // 不提示这一条，调用方会把"这段参数没用"当成结论，而真相是"只能单向改"。
    const spread = worst.loss - best.loss
    const saturated = spread <= 1e-9
    const direction = saturated
      ? await (async () => {
          // 单向探测：把同一段往正、往负各推一个大步，看哪边动
          const probe = async (sign: number): Promise<number | null> => {
            const candidate = [...base]
            for (let i = range[0]; i <= range[1]; i++) candidate[i] += sign * scale * 5
            const done = await act(ctx, args, "evaluate", JSON.stringify(candidate))
            if (!done.ok) return null
            const after = await readProps(ctx, args)
            return after.ok ? Number(after.props.eval_loss ?? NaN) : null
          }
          const positive = await probe(1)
          const negative = await probe(-1)
          await act(ctx, args, "evaluate", JSON.stringify(base))
          if (positive === null || negative === null) return "探测失败"
          const posMoves = Math.abs(positive - baseLoss) > 1e-6
          const negMoves = Math.abs(negative - baseLoss) > 1e-6
          if (posMoves && !negMoves) return `只有**正向**（+${(scale * 5).toFixed(2)}）能拉动损失（+${(positive - baseLoss).toFixed(6)}），负向完全不动`
          if (negMoves && !posMoves) return `只有**负向**（-${(scale * 5).toFixed(2)}）能拉动损失（${(negative - baseLoss).toFixed(6)}），正向完全不动`
          if (posMoves && negMoves) return "两个方向都能拉动"
          return "两个方向都拉不动（幅度不够或这一段确实无效）"
        })()
      : ""

    let kept = false
    if (args.keep_best === true && best.loss < baseLoss - 1e-6) {
      const written = await ctl(ctx, args, "set", {
        id: ZHIWANG_ELEMENT,
        props: { params: JSON.stringify(best.candidate) },
      })
      const rejected = (written.data as { rejected?: unknown } | undefined)?.rejected
      kept = written.ok && !rejected
    }

    const lines = [
      `扰动实验：${label}`,
      `幅度 ±${scale} · ${trials} 次 · 只动这一段，其余参数不动`,
      "",
      `基线 loss     ${baseLoss.toFixed(6)}`,
      `最好          ${best.loss.toFixed(6)}（第 ${best.trial + 1} 次，${best.loss < baseLoss - 1e-6 ? "有改进" : "没超过基线"}）`,
      `最差          ${worst.loss.toFixed(6)}`,
      `改进次数      ${improved} / ${valid.length}`,
      "",
      saturated
        ? `⚠ 这 ${valid.length} 次的 loss **完全相同**——典型原因是这一段卡在激活曲线的饱和段（域外夹取，斜率 0）。\n` +
          `  单向探测：${direction}。\n` +
          `  结论：不是"这段没用"，是"只能单向改"；要做搜索就得先把它拉出饱和区。`
        : improved === 0
          ? "结论：动这一段一次都没变好 → 它在这个方向上已到局部最优，或这一段对结果没影响（可试更大 scale 验证）。"
          : `结论：这一段确实影响结果（${improved}/${valid.length} 次改进），值得把它当搜索目标。`,
      kept
        ? `\n已把最好那次（loss ${best.loss.toFixed(6)}）写回网络。`
        : "\n参数已恢复成基线（本工具不做副作用；要保留改进用 params mode=set 自己写回）。",
    ]
    return {
      output: lines.join("\n"),
      data: {
        label,
        scale,
        trials,
        baseline: baseLoss,
        best: { trial: best.trial, loss: best.loss },
        worst: { trial: worst.trial, loss: worst.loss },
        improved,
        saturated,
        direction: saturated ? direction : undefined,
        kept,
        results: results.map((item) => ({ trial: item.trial, loss: item.loss })),
      },
    }
  },
}

export const zhiwangTools = {
  observe: observeTool,
  train: trainTool,
  compare: compareTool,
  edges: edgesTool,
  params: paramsTool,
  layout: layoutTool,
  perturb: perturbTool,
}

/** 写类/计算类工具需审批；读类免审（与霜天同一姿态）。 */
export const zhiwangApprovals: Record<string, boolean> = {
  observe: false,
  layout: false,
  edges: false,
  train: true,
  compare: true,
  params: true,
  perturb: true,
}

export type { ControlOutcome, TrialRecord }
