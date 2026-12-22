/** 上下文编辑全局工具（context）——模型主动整理自己的上下文，整理完立即派生新会话接着跑。
 *
 * 基本操作三个：**删减**（delete）、**替换**（replace）、**插入**（insert）。没有"查看"操作——
 * 模型自己就在上下文里，要看内容直接读自己收到的消息即可，再提供一个读取工具只是让上下文多一份副本。
 *
 * 为何整理完要换新会话（而不是就地改）：上下文一变，服务端 KV 前缀缓存自改动点起全失效，就地改等于
 * 在已失效的老前缀上反复全价重发；而用整理好的上下文派生一个新会话，从头建一次缓存后就能持续命中。
 * 所以本工具编辑的是**本次运行的上下文副本**，改完自动派生新会话继续执行，**原会话一字不改**
 * （历史与附件原样留档、标题加标记前缀）。
 *
 * **可代代新生**：派生会话里同样注入本服务，长任务可以「整理 → 派生 → 再整理 → 再派生」一路接下去。
 *
 * 定位在**全局扁平串**上做：模型眼里的会话是一整条文本，它并不知道消息边界在哪里；要求匹配限定在
 * 单条消息内，等于要它先猜引擎的内部分段——跨两条消息引用一句连续内容会被判「找不到」，而那段内容
 * 在它眼里明明是连续的。匹配默认要求唯一命中，命中多处时如实报错并列候选——猜错会静默删掉正确内容，
 * 这正是最不该静默的动作。
 */
import type { Tool, ContextHandoffResult } from "../base/types"
import { truncate } from "../support/truncate"
import { schema, type GlobalToolEntry } from "./shared"
import type { ContextEditOp } from "../session/store"

/** 操作清单解析：接受数组或单个对象（模型常把单操作写成对象）；非法项在此抛错，不做静默跳过。 */
function normalizeOps(raw: unknown): ContextEditOp[] {
  const list = Array.isArray(raw) ? raw : raw === undefined || raw === null ? [] : [raw]
  if (!list.length) throw new Error("需要至少一个操作（ops 数组）。")
  const out: ContextEditOp[] = []
  for (let i = 0; i < list.length; i++) {
    const e = list[i]
    if (!e || typeof e !== "object" || Array.isArray(e)) throw new Error(`ops[${i}] 不是对象：${JSON.stringify(e)}`)
    const o = e as Record<string, unknown>
    const op = String(o.op ?? "")
    if (op === "delete" || op === "replace") {
      const head = typeof o.head === "string" ? o.head : ""
      const tail = typeof o.tail === "string" ? o.tail : ""
      const match = typeof o.match === "string" ? o.match : ""
      if (!match && !(head && tail)) {
        throw new Error(`ops[${i}]（${op}）缺定位：给 match（要改的文本片段），或用 head+tail 指定「从…到…」的整段（长段删除推荐后者）。`)
      }
      const scope = o.scope === "message" ? ("message" as const) : o.scope === "text" || o.scope === undefined ? ("text" as const) : null
      if (!scope) throw new Error(`ops[${i}].scope 只能是 text（正文片段，缺省）或 message（整条消息）。`)
      const occurrence = o.occurrence === undefined ? undefined : Number(o.occurrence)
      if (occurrence !== undefined && (!Number.isFinite(occurrence) || occurrence < 1)) throw new Error(`ops[${i}].occurrence 须为正整数（第几处命中）。`)
      const locate = match ? { match } : { head, tail }
      if (op === "replace") {
        if (typeof o.with !== "string") throw new Error(`ops[${i}]（replace）缺 with：替换成的新文本（可为空串＝删除）。`)
        out.push({ op, ...locate, with: o.with, scope, ...(occurrence !== undefined ? { occurrence } : {}), ...(o.all === true ? { all: true } : {}) })
      } else {
        out.push({ op, ...locate, scope, ...(occurrence !== undefined ? { occurrence } : {}), ...(o.all === true ? { all: true } : {}) })
      }
      continue
    }
    if (op === "insert") {
      if (typeof o.text !== "string" || !o.text.trim()) throw new Error(`ops[${i}]（insert）缺 text：要插入的正文。`)
      const position = o.position === "before" ? ("before" as const) : o.position === undefined || o.position === "after" ? ("after" as const) : null
      if (!position) throw new Error(`ops[${i}].position 只能是 before 或 after。`)
      const role = o.role === undefined || o.role === "user" ? ("user" as const) : o.role === "assistant" ? ("assistant" as const) : null
      if (!role) throw new Error(`ops[${i}].role 只能是 user（缺省）或 assistant。`)
      out.push({ op, text: o.text, position, role, ...(typeof o.anchor === "string" && o.anchor ? { anchor: o.anchor } : {}) })
      continue
    }
    throw new Error(`ops[${i}].op 未知：${op || "(空)"}——可用 delete / replace / insert。`)
  }
  return out
}

export const contextTool: Tool = {
  name: "context",
  label: "整理上下文中",
  description:
    "整理自己的会话上下文（模型主动控制，不是查询工具——你看不到自己的上下文，因为你就在其中，要指认什么直接引用你收到的原文）：delete 删减、replace 替换、insert 插入。**整理完立即派生新会话接着跑**：编辑只作用于本次运行的上下文副本，改完自动建一个继承该副本的新会话并从那里继续执行，**原会话一字不改**（历史与附件原样留档、标题加「已交接」标记）。这样做的原因是上下文一变提示词缓存就失效，用整理好的上下文另起一个会话能从干净缓存持续命中；派生会话里本工具依然可用，长任务可以一代代接下去。\n\n**把要做的改动全部写进同一个 ops 数组**（同批只付一次上下文处理代价）；同批内各操作均按**原文坐标**定位（前面的删改不会让你后面写的匹配位置错位），相互重叠时自动靠接。**定位在整个会话文本上做**：可编辑消息按出现顺序拼成一整条文本（段间一个换行），match/anchor 就是这条文本里的原样子串，**可跨消息边界**。**删/换一大段内容（如几百字符的工具输出）时用 head+tail 给首尾各一小段**，中间不必抄写——整段抄进参数既费 token，也容易撞上你单次输出的长度上限（实测真实模型就这样被截断过）。定位默认要求唯一命中（命中多处会报错并列候选，换成更长的匹配文本或 occurrence），**任一操作定位失败则整批一字不改**并一次性列出所有问题。scope=text（缺省）按字符切；scope=message 删/改命中所在的整条消息。系统提示词（主提示词/子Agent 装载提示词/压缩摘要）与子会话存档不属于会话文本、不可编辑。",
  parameters: schema(
    {
      ops: {
        type: "array",
        description: "操作清单：**本轮要做的改动全部写在这里**（每个操作多一个就多省一次缓存失效）。全部定位成功才改数据，任一失败则整批一字不改。可省略（仅做 handoff 时）",
        items: {
          type: "object",
          properties: {
            op: { type: "string", enum: ["delete", "replace", "insert"], description: "delete 删减 / replace 替换 / insert 插入" },
            match: { type: "string", description: "delete/replace：定位文本（整个会话文本里的原样子串，可跨消息边界；越长越不容易撞多处）。**要删的是一大段（如几百字符的工具输出）时不要整段抄进来**——用 head+tail 给首尾各一小段即可" },
            head: { type: "string", description: "delete/replace：与 tail 配对使用的起始片段（替代 match）——定位「从这里……到那里」的整段，中间内容不必抄写（长段删除用这个，避免参数过长被输出上限截断）" },
            tail: { type: "string", description: "delete/replace：与 head 配对的结束片段（含在删除范围内）" },
            with: { type: "string", description: "replace：替换成的新文本（空串＝删除该片段）" },
            scope: { type: "string", enum: ["text", "message"], description: "delete/replace 的粒度：text（缺省）=按字符切匹配到的片段（跨消息命中时逐段落刀）；message=命中所在的**整条消息**（改写整条正文/整条移除）" },
            occurrence: { type: "number", description: "命中多处时改第几处（1 起始）；不传且命中不唯一则报错" },
            all: { type: "boolean", description: "处理全部命中（缺省 false：只处理唯一命中，多处即报错）" },
            anchor: { type: "string", description: "insert：定位文本（同样可跨消息边界），新消息插到命中起点所在消息的前/后；省略则追加到末尾（position=before 时插到最前）" },
            position: { type: "string", enum: ["before", "after"], description: "insert：插在 anchor 所在消息的前面还是后面（缺省 after）" },
            text: { type: "string", description: "insert：要插入的正文" },
            role: { type: "string", enum: ["user", "assistant"], description: "insert：插入消息的角色（缺省 user——作为给你的新指令/背景注记）" },
          },
          required: ["op"],
        },
      },
      instructions: {
        type: "string",
        description: "交给新会话的开工指令——写清「现在做到哪、接下来做什么」（作为新会话的首条用户消息）；省略则用标准续跑指令",
      },
    },
    ["ops"],
  ),
  outputSchema: schema({
    changed: { type: "number", description: "实际改写的消息条数（含被移除的）" },
    removed: { type: "number", description: "被移除的消息条数" },
    messages: { type: "number", description: "改动后会话消息总数（含系统提示词类消息）" },
    handoff: { type: "object", description: "交接结果（未交接时缺省）：{sessionId, name, messages, started}" },
  }),
  // 参数里就是被删/被替换的原文，不能随历史重发给模型（否则删掉的内容又从参数里回来了）
  replayArgs: "omit",
  card: { titleParams: [], args: "none" },
  async execute(args, ctx) {
    const svc = ctx.contextEdit
    if (!svc) {
      return { output: "本上下文未注入上下文编辑服务（子代理契约上下文不可用；请在主会话/子会话运行上下文直接调用）。" }
    }
    const rawOps = args.ops === undefined || args.ops === null ? [] : args.ops
    const hasOps = Array.isArray(rawOps) ? rawOps.length > 0 : true
    // 只有主会话态能派生（子会话运行没有独立会话可交）——不能派生时只能就地编辑
    const canHandoff = !!svc.handoff
    if (!hasOps && !canHandoff) return { output: "没有要做的事：给出 ops（要删减/替换/插入的内容）。" }
    if (!hasOps && canHandoff) return { output: "没有要做的事：给出 ops（本次要做的全部改动）。" }

    let ops: ContextEditOp[] = []
    try {
      ops = normalizeOps(rawOps)
    } catch (err) {
      return { output: `参数非法：${err instanceof Error ? err.message : String(err)}（本次未修改任何内容）` }
    }
    // 单批上限抬到 100：多写几个操作到同一次调用里才是推荐做法——每调一次就多付一次上下文处理，
    // 分多次改是把本可一次付的代价付多轮
    if (ops.length > 100) return { output: `一次最多 100 个操作（本次 ${ops.length} 个）。` }

    let result: { changed: number; removed: number; total: number; applied: string[] }
    try {
      // 编辑的是**本次运行的上下文副本**（不写会话记录）：原会话一字不改
      result = await svc.edit(ops)
    } catch (err) {
      // 定位失败（找不到/命中多处）是模型可自行修正的输入问题：如实回传原因与候选，不抛栈。
      // 本次**一字未改**，修正后把全部操作放回同一批重试（逐个试错会多付往返）
      return { output: `上下文编辑未执行：${err instanceof Error ? err.message : String(err)}` }
    }

    const parts: string[] = []
    if (result.changed > 0) {
      parts.push(`上下文已整理：改写 ${result.changed} 条（移除 ${result.removed} 条），整理后 ${result.total} 条。`)
      if (result.applied.length) parts.push(result.applied.map((a) => `- ${a}`).join("\n"))
    } else {
      // 没有实际改动就没有必要搬家：就地返回，不动会话
      parts.push("无实际改动（操作未命中任何可编辑内容），未派生新会话。")
      const out = await truncate(parts.join("\n"), "context", ctx)
      return { ...out, data: { changed: 0, removed: 0, messages: result.total } }
    }

    if (!canHandoff) {
      // 子会话运行：上下文就在本次运行的内存里，改完直接对后续轮次生效（无需派生）
      parts.push("本次运行内的上下文已更新，后续轮次即按改后内容继续。")
      const out = await truncate(parts.join("\n"), "context", ctx)
      return { ...out, data: { changed: result.changed, removed: result.removed, messages: result.total } }
    }

    // 整理完立即派生新会话接着跑：原会话一字不改（标题加标记），新会话用整理好的上下文从头建缓存
    let handoff: ContextHandoffResult | undefined
    try {
      handoff = await svc.handoff!(typeof args.instructions === "string" ? args.instructions : undefined)
      parts.push(
        `已派生新会话「${handoff.name}」（${handoff.sessionId}，${handoff.messages} 条消息）` +
          (handoff.started ? "并继续执行" : "（自动启动失败，用 session 工具 send 触发）") +
          "。\n" +
          (handoff.originalIntact
            ? `原会话（${ctx.sessionId}）一字未改，标题已加「已交接」标记，作为只读留档；不必再往里追加消息。`
            : `原会话（${ctx.sessionId}）保留留档。`),
      )
    } catch (err) {
      parts.push(`派生新会话失败：${err instanceof Error ? err.message : String(err)}——上下文副本已整理，但尚未接续执行。`)
    }

    const out = await truncate(parts.join("\n"), "context", ctx)
    // 交接成功即**终止本会话的这轮任务**（endsTask）：新一代已经在跑了，本会话继续干就是两个会话
    // 并发写同一批文件（实测就是同一文件被两边交替改写、互相覆盖）。原会话此后是只读留档——
    // 「已交接」不只是一个前缀标记，而是「这一代的工作到此为止」。
    const ended = !!handoff?.started
    return {
      ...(ended ? { ...out, endsTask: true } : out),
      data: { changed: result.changed, removed: result.removed, messages: result.total, ...(handoff ? { handoff } : {}) },
    }
  },
}

export const globalTools: GlobalToolEntry[] = [{ name: "context", tool: contextTool }]
