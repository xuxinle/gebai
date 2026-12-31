/**
 * 消息导航列（右侧小地图）的**段判据与段表派生**：纯函数、无 DOM、无模块级状态。
 *
 * 为什么要单独一个模块：同一条判据以前存在**两份口径不同的实现**——
 *  - `sessions.ts` 的 `buildMsgNav`：按消息对象判（`role === "user"` 且非运行过程、非引擎提示、有 id）；
 *  - `msg-nav.ts` 的 `isTopUserMsg`：按 DOM class 判（`.msg.user` 且非 `.engine-note`）。
 * 两份口径天然会漂移（后者还漏了"子会话过程区里的 user 消息"这一类），而导航段的
 * 「内容对不对」与「运行期新增要不要补一段」恰好分别走这两份——漂移的表现就是导航列
 * 与当前会话脱钩。收敛到这里，两条路径共用一份判据。
 *
 * 判据本身（为什么是这几条）：
 *  - **只认用户自己的输入**：短横线是"我说过什么"的索引，输出由它归属的下一条输入代表，
 *    所以助手/工具/系统消息都不建段。
 *  - **排除引擎注入的 user 角色消息**（待办续做/收尾验证/任务结果写回/子会话合入/上下文注记）：
 *    它们与用户输入同角色落盘（思考类模型不接受以 assistant 结尾的请求），但**不是用户说的话**，
 *    建段会让导航列里混进"我并没有发过的输入"。`isEngineNoteMessage` 是这条的唯一判据。
 *  - **排除子会话执行过程消息**（`isRunMessageLike`）：它们渲染进折叠容器/观察面板，不在消息流里
 *    占位置，也就没有"滚动到它"的语义。
 *  - **必须有 id**：段的 key 就是消息 id（跳转落位与去重都按它），无 id 的本地壳节点不可能被定位。
 *
 * 提醒：判据放宽（比如把引擎提示也纳入段表）只需改这一个文件，但**同时要改它的单测**——
 * 那是这个口径唯一的守门处。
 */

/** 判据所需的消息字段（结构化最小集，便于纯测与跨模块复用）。 */
export interface NavMessageLike {
  id?: string
  role?: string
  content?: string
  /** 服务端标记的引擎注记种类（待办/验证/任务/子会话合入/中断说明/上下文注记）。 */
  engineNote?: string
  /** 子会话执行过程消息（新版）。 */
  subSession?: boolean
  /** 子会话执行过程消息（旧版存档）。 */
  subAgent?: boolean
}

/**
 * 一条导航段的数据（**数据契约**，渲染与几何都只认它）。
 *
 * 放在本模块而不是渲染器 `msg-nav.ts` 里：这份数据要挂在会话容器（pane）上，而 pane 模块
 * 不能反过来 import 渲染器（`msg-nav` 已经 import `msg-panes`，会成环）。
 */
export interface MsgNavSeg {
  /** 消息 id：跳转精确落位与去重依据。 */
  key: string
  /** 预览文本（压平的单行）。 */
  text: string
}

/** 引擎软性提醒的内容前缀（存量数据无 `engineNote` 标记时的兜底：标记上线前落盘的提醒为 assistant 形态）。 */
const LEGACY_ENGINE_NOTE_RE = /^【(待办提醒|验证提醒)】/

/**
 * 是否为引擎注入的提示消息（与用户自己的输入区分）。
 *
 * 与 `messages.ts` 的 `engineNoteOf` 同一口径——本模块刻意不 import 它：那个模块在 import 期
 * 就绑定真实 DOM（页面元素、监听器），纯判据不该被它拖进 DOM 依赖，否则段判据无法单测。
 */
export function isEngineNoteMessage(m: NavMessageLike | undefined): boolean {
  if (!m) return false
  if (m.engineNote) return true
  return m.role === "assistant" && LEGACY_ENGINE_NOTE_RE.test(typeof m.content === "string" ? m.content : "")
}

/** 是否为子会话执行过程消息（渲染进折叠容器/观察面板，不在消息流里占位置）。 */
export function isRunMessageLike(m: NavMessageLike | undefined): boolean {
  return !!m && (m.subSession === true || m.subAgent === true)
}

/**
 * 该消息是否占一条导航段（判据的唯一实现，见文件头）。
 *
 * 没有 id 的消息返回 false——段的 key 就是 id，缺 id 的节点无法被跳转/去重，
 * 放进段表只会在点击时静默无反应。
 */
export function isNavMessage(m: NavMessageLike | undefined): boolean {
  if (!m || !m.id) return false
  if (m.role !== "user") return false
  if (isRunMessageLike(m)) return false
  if (isEngineNoteMessage(m)) return false
  return true
}

/**
 * 从一份**完整消息清单**派生段表（判据与顺序的唯一实现）。
 *
 * 这是修掉「切回会话后段表归零」的关键：段表以前由 `pane.chunks.msgs`（上一次历史快照）派生，
 * 而运行期新增的消息只挂 DOM、从不进那份快照——于是切回时用旧快照重建，快照之后发的消息
 * 全部从导航列消失。现在段表**只由「当前 pane 的完整清单」派生**：历史与运行期新增在
 * pane 上合成同一份清单（见 `msg-panes.ts` 的 `pane.navMsgs`），谁都不用猜。
 *
 * 纯函数：给同一份清单必得同一份段表（幂等，可安全地反复重建）。
 */
export function buildNavSegs(msgs: ReadonlyArray<NavMessageLike> | null | undefined, maxText = 60): MsgNavSeg[] {
  if (!msgs?.length) return []
  const out: MsgNavSeg[] = []
  const seen = new Set<string>()
  for (const m of msgs) {
    if (!isNavMessage(m)) continue
    const key = m.id as string
    if (seen.has(key)) continue // 同一条消息被重复登记（回显/合批）只留一段
    seen.add(key)
    out.push({ key, text: navText(m.content ?? "", maxText) })
  }
  return out
}

/** 段文本（消息正文压平为单行预览，长度截断）：气泡里只放得下一行，长文截断即可。 */
export function navText(content: string, max = 60): string {
  const flat = (content ?? "")
    .replace(/```[\s\S]*?```/g, " ")
    .replace(/!?\[([^\]]*)\]\([^)]*\)/g, "$1")
    .replace(/[#*>`_~|]/g, " ")
    .replace(/\s+/g, " ")
    .trim()
  if (!flat) return "（无内容）"
  return flat.length > max ? `${flat.slice(0, max)}…` : flat
}
