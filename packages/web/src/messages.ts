import { uuid } from "./uuid"
import type { AttachmentRef, ContentBlock, Message } from "@gebai/sdk"
import {
  ROLE_NAME,
  client,
  el,
  filesPreview,
  formatTime,
  getCurrentSession,
  input,
  focusInput,
  approvalsEl,
  pendingTools,
  pendingToolsKey,
  refreshMedia,
  runs,
  todoState,
  type SubSessionState,
} from "./state"
import { blockText, markdownBlock } from "./markdown"
import { renderCodeCard, renderFileCard } from "./file-card"
import { askUserBubble, choiceAnswerBlock, choiceBubble, displayToolName, envRequestBubble, fileBlockAsLink, isBlockOnly, planBubble, planResultHead, renderToolArgsDone, shortToolName, todoBubble, toolBubbleFor, toolHead, toolOutput } from "./tool-cards"
import { fileLinkChip } from "./file-link"
import { openImageViewer, renderDiagram } from "./diagram"
import { renderDiffBlock } from "./diff"
import { renderHtmlBlock } from "./html-view"
import { lockToBottom, scrollIfSticky } from "./jump-bottom"
import { createStickyFollow, type StickyFollowHandle } from "./sticky-follow"
import { activePane, appendPaneMessage, destroyPane, paneOf, type MsgPane } from "./msg-panes"
import { autosize } from "./composer"
import { confirmDialog, copyText, tip, toast } from "./ui"
import { speak } from "./voice"
import { rememberTaskLabels } from "./task-labels"
import { makeCardFoldable, readCardFoldState, type CardFoldInit } from "./card-fold"
import { isCompactHiddenMessage, isCompactMode, isContentTool, isHiddenCompactTool, isInteractionRecord, stripThinkBlocks } from "./compact-mode"

/**
 * 消息渲染目标（pane）：默认挂到当前活动会话的容器；后台会话的事件渲染期间由
 * `withPane` 临时指向它自己的容器——这样 appendMsg / appendToolResult 内部所有
 * 挂载点（尾部活动区、滚动跟进）自动跟随，不必给每个调用点加参数。
 */
let renderPane: MsgPane | null = null

/** 在指定会话容器的作用域内执行渲染（后台会话的 DOM 维护路径）。 */
export function withPane<T>(pane: MsgPane | null, fn: () => T): T {
  const prev = renderPane
  renderPane = pane
  try {
    return fn()
  } finally {
    renderPane = prev
  }
}

/** 「新尾部节点挂上了」的钩子（目前只有简略模式的正在执行气泡用）：
 *  它常驻容器末尾，而新消息走 `appendTail` 追加到容器末尾——会把它挤到前面。
 *  这里不直接引 compact-status（会形成 messages ⇄ compact-status 环），只开一个回老口，
 *  由 compact-status 自注册。 */
let tailMountedHook: (() => void) | null = null
/** 登记尾部挂载钩子（传 null 注销）。 */
export function onTailMounted(fn: (() => void) | null): void {
  tailMountedHook = fn
}

/** 消息节点的挂载：parent（子容器）> batchFrag（批量回放）> 渲染目标 pane 的尾部活动区。
 *  `pane` 显式指定时优先于模块级渲染目标（异步渲染路径用：定时器回调时同步作用域已失效）。
 *  返回是否挂到了**活动** pane 的尾部区（决定要不要做滚动跟进）。 */
function mountMsg(wrapper: HTMLElement, parent?: HTMLElement, pane?: MsgPane | null, msg?: Message): boolean {
  if (parent) {
    parent.appendChild(wrapper)
    return false
  }
  if (batchFrag) {
    // 批量回放（历史块）：这些消息已在 pane 的完整清单里（`setPaneMessages` 全量写入），
    // 不再逐条追加——否则同一份历史会在清单里重复一遍
    batchFrag.appendChild(wrapper)
    return false
  }
  const target = pane ?? renderPane ?? activePane()
  if (!target) return false
  target.virtualizer.appendTail(wrapper)
  // 尾部活动区 = **运行期新增**消息：同步进 pane 的完整消息清单（导航段表的数据源）。
  // 这是“切回会话后导航列不再丢段”的关键一环：以前运行期新增只挂 DOM，切回时按历史快照
  // 重建段表就把它们丢了。
  if (msg) appendPaneMessage(target.sessionId, msg)
  // 尾部新节点可能把这个常驻末尾的浮层挤到前面：挂完立即回调更正顺序
  tailMountedHook?.()
  return target === activePane()
}

/** 消息附件（用户附图消息）：path 为服务端会话内引用（历史/已上传），blob 为本地上传前的原文件。 */
export type MsgAttachment = { path?: string; name: string; mime?: string; size?: number; blob?: Blob }

/** 附件预览容器的对象 URL（重渲染/移除时回收，避免 blob 常驻内存）。 */
const attachObjectUrls = new WeakMap<HTMLElement, string[]>()

/**
 * 渲染消息附件预览（`.msg-attach` 容器）：**发送即上屏与历史渲染共用同一入口**——
 * 附图消息不必等到上传完成或页面刷新才看得见内容。
 *
 * - 带 `path`（服务端会话内引用）→ 与历史渲染同构（图片内联可全屏查看 / 其余走文件卡）；
 * - 只有 `blob`（本地上传中）→ 图片用对象 URL 直显（标记上传中，完成后整体换成服务端引用），
 *   其余类型给文件名 chip（无预览可谈，避免多留一份对象 URL）。
 * 重渲染只清空该容器：消息正文与其它内容块不受影响。
 */
export function renderMsgAttachments(wrapper: HTMLElement, sessionId: string, atts: MsgAttachment[]): void {
  const body = wrapper.querySelector<HTMLElement>(".msg-body")
  if (!body) return
  let box = body.querySelector<HTMLElement>(".msg-attach")
  if (!box) {
    box = el("div", "msg-attach")
    body.appendChild(box)
  }
  for (const url of attachObjectUrls.get(box) ?? []) URL.revokeObjectURL(url)
  attachObjectUrls.delete(box)
  box.textContent = ""
  const localUrls: string[] = []
  for (const a of atts) {
    if (a.path) {
      renderBlock(box, { type: a.mime?.startsWith("image/") ? "image" : "file", path: a.path, name: a.name, mime: a.mime }, sessionId)
      continue
    }
    const isImage = !!a.mime?.startsWith("image/") && !!a.blob
    const url = isImage && typeof URL.createObjectURL === "function" ? URL.createObjectURL(a.blob!) : ""
    if (!url) {
      box.appendChild(el("div", "msg-attach-file", `📎 ${a.name}`))
      continue
    }
    localUrls.push(url)
    const img = document.createElement("img")
    img.src = url
    img.alt = a.name
    img.className = "block-img uploading"
    img.onclick = () => openImageViewer(url, a.name)
    tip(img, "上传中…")
    box.appendChild(img)
  }
  if (localUrls.length) attachObjectUrls.set(box, localUrls)
  if (!box.childNodes.length) box.remove()
}

/** 回收该消息附件容器内的对象 URL（消息被撤回/丢弃前调用，不让 blob 留在 URL store 里）。 */
export function releaseMsgAttachments(wrapper: HTMLElement): void {
  const box = wrapper.querySelector<HTMLElement>(".msg-attach")
  if (!box) return
  for (const url of attachObjectUrls.get(box) ?? []) URL.revokeObjectURL(url)
  attachObjectUrls.delete(box)
}

/** 渲染一组内容块：连续的 diagram 块收进 `.diagram-row` 横排展示（节省纵向空间），其余块逐个渲染。
 *  `asLink` 命中的 file 块收敛为文件链接 chip（「文件展示方式」设置的弹窗查看分支；判定见 tool-cards
 *  的 fileBlockAsLink——脚本桥透传的产物按块上的来源工具名判定，桥内调用文件工具与直接调用表现一致）。 */
export function renderBlocks(container: HTMLElement, blocks: ContentBlock[], sessionId: string, asLink?: (b: ContentBlock) => boolean) {
  let row: HTMLElement | null = null
  for (const b of blocks) {
    if (b.type === "diagram") {
      if (!row) {
        row = el("div", "diagram-row")
        container.appendChild(row)
      }
      void renderDiagram(row, b)
    } else {
      row = null
      if (b.type === "file" && asLink?.(b)) {
        container.appendChild(fileLinkChip({ sessionId, name: b.name || b.path, path: b.path }))
        continue
      }
      renderBlock(container, b, sessionId)
    }
  }
}

export function renderBlock(container: HTMLElement, b: ContentBlock, sessionId: string) {
  switch (b.type) {
    case "text":
      container.appendChild(blockText(b.text))
      break
    case "code":
      // 文件内容卡：markdown 渲染 md（含缺 language 时按 name/path 推断）、其余语法高亮；path 附带时提供复制/原文件/下载工具栏
      renderCodeCard(container, b, sessionId)
      break
    case "image": {
      const img = document.createElement("img")
      // files/preview 统一取数：产物块路径可能是会话相对路径或项目绝对路径（read 项目文件）
      const src = filesPreview(sessionId, b.path)
      img.src = src
      img.alt = b.name || "image"
      img.className = "block-img"
      // 点击进入全屏查看器（缩放/平移/复制/下载）：show 图表分支 render=backend 产出的 PNG 与普通图片块同样可全屏查看
      img.onclick = () => openImageViewer(src, b.name || "image")
      tip(img, "点击查看大图")
      // 图片异步加载改变高度：粘底则跟随滚动到底（jump-bottom.ts 委托捕获阶段 load 统一处理，含 markdown 内嵌图片）
      container.appendChild(img)
      // 媒体元素的缓存键是 URL：本页先为该 URL 探一次源，命中的旧位图就会被换掉（详见 state.ts refreshMedia）
      refreshMedia(img, src)
      break
    }
    case "file":
      // 文件内容卡：按 mime/扩展分派（图片内联/PDF iframe/沙箱 html/md 渲染/文本高亮/二进制占位），
      // 内容进入视口后按需加载；工具栏统一复制/原文件/下载
      renderFileCard(container, b, sessionId)
      break
    case "diagram":
      void renderDiagram(container, b)
      break
    case "diff":
      renderDiffBlock(container, b)
      break
    case "html":
      renderHtmlBlock(container, b)
      break
  }
}

/** 解析工具调用卡片文本 `→ name {args}`，返回 null 表示普通内容。 */
const ICON_COPY = `<svg viewBox="0 0 24 24" width="14" height="14" aria-hidden="true"><path d="M16 1H4a2 2 0 0 0-2 2v14h2V3h12V1zm3 4H8a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h11a2 2 0 0 0 2-2V7a2 2 0 0 0-2-2zm0 16H8V7h11v14z" fill="currentColor"/></svg>`
const ICON_REVOKE = `<svg viewBox="0 0 24 24" width="14" height="14" aria-hidden="true"><path d="M12 5V1L7 6l5 5V7a6 6 0 1 1-6 6H4a8 8 0 1 0 8-8z" fill="currentColor"/></svg>`
const ICON_THUMBS_UP = `<svg viewBox="0 0 24 24" width="14" height="14" aria-hidden="true"><path d="M1 21h4V9H1v12zM23 10c0-1.1-.9-2-2-2h-6.31l.95-4.57.03-.32c0-.41-.17-.79-.44-1.06L14.17 1 7.59 7.59C7.22 7.95 7 8.45 7 9v10c0 1.1.9 2 2 2h9c.83 0 1.54-.5 1.84-1.22l3.02-7.05c.09-.23.14-.47.14-.73v-2z" fill="currentColor"/></svg>`
const ICON_THUMBS_DOWN = `<svg viewBox="0 0 24 24" width="14" height="14" aria-hidden="true"><path d="M15 3H6c-.83 0-1.54.5-1.84 1.22l-3.02 7.05c-.09.23-.14.47-.14.73v2c0 1.1.9 2 2 2h6.31l-.95 4.57-.03.32c0 .41.17.79.44 1.06L9.83 23l6.59-6.59c.36-.36.58-.86.58-1.41V5c0-1.1-.9-2-2-2zm4 0v12h4V3h-4z" fill="currentColor"/></svg>`
/** 朗读图标：喇叭（线性描边 + 声波弧线，随按钮文字颜色；播放中由 .voice-playing 着色）。 */
const ICON_SPEAK = `<svg viewBox="0 0 24 24" width="14" height="14" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M11 5 6 9H3v6h3l5 4V5z"/><path d="M15.5 8.5a5 5 0 0 1 0 7"/><path d="M18.5 5.5a9 9 0 0 1 0 13"/></svg>`
/** 推理块图标：大脑（线性描边，随 summary 文字颜色，样式见 chat.css .reasoning summary svg）。 */
const ICON_REASONING = `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M9.5 2A2.5 2.5 0 0 1 12 4.5v15a2.5 2.5 0 0 1-4.96.44 2.5 2.5 0 0 1-2.96-3.08 3 3 0 0 1-.34-5.58 2.5 2.5 0 0 1 1.32-4.24 2.5 2.5 0 0 1 1.98-3A2.5 2.5 0 0 1 9.5 2Z"/><path d="M14.5 2A2.5 2.5 0 0 0 12 4.5v15a2.5 2.5 0 0 0 4.96.44 2.5 2.5 0 0 0 2.96-3.08 3 3 0 0 0 .34-5.58 2.5 2.5 0 0 0-1.32-4.24 2.5 2.5 0 0 0-1.98-3A2.5 2.5 0 0 0 14.5 2Z"/></svg>`

/** 点赞/点踩原因标签（DESIGN「用户反馈」：附可选原因标签；单选、可反选）。 */
const FB_LABELS: Record<"thumbs_up" | "thumbs_down", string[]> = {
  thumbs_up: ["优秀", "有用", "完整"],
  thumbs_down: ["错误", "不完整", "不符合预期"],
}

/** 当前打开的反馈弹层（同一时刻至多一个：再次打开先关旧的）。 */
let fbPopover: HTMLElement | null = null
function closeFeedbackPopover() {
  fbPopover?.remove()
  fbPopover = null
}

/** 打开质量反馈弹层（👍/👎 → 原因标签 + 补充说明 → 提交）：写入用户反馈存储，设置面板「反馈」页可见。
 *  提交成功后禁用该消息的 👍/👎 防重复提交。 */
function openFeedbackPopover(type: "thumbs_up" | "thumbs_down", host: HTMLElement, msg: Pick<Message, "id">, buttons: HTMLElement[]) {
  closeFeedbackPopover()
  const pop = el("div", "fb-popover")
  pop.addEventListener("click", (e) => e.stopPropagation()) // 弹层内点击不冒泡到外部关闭
  const labels = el("div", "fb-labels")
  let selected = ""
  for (const label of FB_LABELS[type]) {
    const chip = el("button", "fb-chip", label)
    chip.onclick = () => {
      selected = selected === label ? "" : label
      for (const c of labels.querySelectorAll(".fb-chip")) {
        c.classList[(c as HTMLElement).textContent === selected ? "add" : "remove"]("selected")
      }
    }
    labels.appendChild(chip)
  }
  const text = el("textarea", "fb-text") as HTMLTextAreaElement
  text.rows = 2
  text.placeholder = "补充说明（可选）"
  const row = el("div", "fb-row")
  const cancel = el("button", "fb-cancel", "取消")
  cancel.onclick = closeFeedbackPopover
  const submit = el("button", "fb-submit", type === "thumbs_up" ? "👍 提交" : "👎 提交")
  submit.onclick = () => {
    const cur = getCurrentSession()
    if (!cur || !msg.id) return closeFeedbackPopover()
    for (const b of buttons) {
      ;(b as HTMLButtonElement).disabled = true
      b.classList.add("done")
    }
    tip(buttons[0], "已反馈，谢谢")
    closeFeedbackPopover()
    void client
      .submitFeedback({
        messageId: msg.id,
        sessionId: cur.id,
        type,
        ...(selected ? { label: selected } : {}),
        ...(text.value.trim() ? { text: text.value.trim() } : {}),
      })
      .catch(() => {
        // 失败恢复可重试
        for (const b of buttons) {
          ;(b as HTMLButtonElement).disabled = false
          b.classList.remove("done")
        }
        tip(buttons[0], type === "thumbs_up" ? "反馈：回答有用" : "反馈：回答不佳")
      })
  }
  row.append(cancel, submit)
  pop.append(labels, text, row)
  host.appendChild(pop)
  fbPopover = pop
  // 点击弹层外部关闭（延后绑定，避开本次打开按钮的点击冒泡）
  setTimeout(() => document.addEventListener("click", closeFeedbackPopover, { once: true }), 0)
}

/** 消息称谓行操作按钮组：复制（全部消息）/ 朗读（助手回复）/ 撤回（用户与助手消息）/ 反馈（助手消息）。
 *  悬浮于消息上显示（JS 控制 .show），不占空间、不遮盖内容。noRevoke 抑制撤回按钮（新会话容器内
 *  回放消息/本地收尾说明气泡等非持久化消息，撤回按 id 找不到落点）；noSpeak 抑制朗读（引擎自律
 *  提醒/压缩通知这类系统文案，不是助手回复）。 */
function addMetaActions(meta: HTMLElement, wrapper: HTMLElement, bubble: HTMLElement, msg: Pick<Message, "role" | "content" | "id">, opts: { noRevoke?: boolean; noSpeak?: boolean } = {}) {
  if (meta.querySelector(".msg-actions")) return
  const actions = el("div", "msg-actions")
  const copyBtn = el("button", "msg-act", "")
  tip(copyBtn, "复制")
  copyBtn.innerHTML = ICON_COPY
  copyBtn.onclick = async () => {
    const content = msg.role === "assistant" && msg.content ? msg.content : bubble.textContent?.trim() ?? ""
    if (!content) return
    try {
      await copyText(content)
      copyBtn.classList.add("done")
      setTimeout(() => copyBtn.classList.remove("done"), 1600)
    } catch {
      /* 忽略 */
    }
  }
  actions.appendChild(copyBtn)

  if (msg.role === "assistant" && msg.id && !opts.noSpeak) {
    // 朗读：文本交服务端离线合成后本机播放（再点同一条 = 停止；全局单实例不叠音）
    const speakBtn = el("button", "msg-act", "")
    tip(speakBtn, "朗读")
    speakBtn.innerHTML = ICON_SPEAK
    speakBtn.onclick = () => {
      const content = (msg.content || bubble.textContent || "").trim()
      if (!content) return
      void speak(content, speakBtn)
    }
    actions.appendChild(speakBtn)

    // 质量反馈：👍/👎 打开弹层提交（原因标签+补充说明，写入用户反馈，设置面板「反馈」页可见）；无稳定消息 id 时（异常流）不渲染
    const fbUp = el("button", "msg-act", "")
    tip(fbUp, "反馈：回答有用")
    fbUp.innerHTML = ICON_THUMBS_UP
    fbUp.onclick = () => openFeedbackPopover("thumbs_up", actions, msg, [fbUp, fbDown])
    const fbDown = el("button", "msg-act", "")
    tip(fbDown, "反馈：回答不佳")
    fbDown.innerHTML = ICON_THUMBS_DOWN
    fbDown.onclick = () => openFeedbackPopover("thumbs_down", actions, msg, [fbUp, fbDown])
    actions.append(fbUp, fbDown)
  }

  if ((msg.role === "user" || msg.role === "assistant") && !opts.noRevoke) {
    const isUser = msg.role === "user"
    const revokeBtn = el("button", "msg-act", "")
    tip(revokeBtn, isUser ? "撤回该消息及其后续" : "撤回该回复及其后续")
    revokeBtn.innerHTML = ICON_REVOKE
    revokeBtn.onclick = async () => {
      const cur = getCurrentSession()
      if (!cur || !msg.id) return
      // 运行中任务持有自己的上下文并继续追加消息，中途截断会产生交错历史（服务端同样 409 拒绝）
      if (runs.has(cur.id)) {
        toast("任务运行中，暂不能撤回；请先停止或等待任务完成", "error")
        return
      }
      const text = isUser ? "撤回这条消息及其后续内容？" : "撤回这条助手消息及其后续内容？撤回后可输入新的指导修正。"
      if (!(await confirmDialog({ title: "撤回消息", text }))) return
      try {
        await client.truncateSession(cur.id, msg.id)
        // 回显缓冲随之作废（该条及其后续）：服务端已删，缓冲里留着它，紧接着的 loadMessages 会
        // 把它补回容器——现象就是「后端已撤回、界面还在显示」，刷新（内存态缓冲清空）才消失
        forgetUserMessageEcho(cur.id, msg.id)
        // 确认期间用户可能已切到其他会话：视图/输入框只操作原会话，不打断当前浏览
        if (getCurrentSession()?.id !== cur.id) {
          // 但该会话的容器此刻已与存储不一致（撤回的段落还在 DOM 与块表里），而它被 LRU 缓存着，
          // 下次切回走快速路径（纯显隐、不重拉）——旧内容会原样复现。销毁它，切回时全量重建。
          destroyPane(cur.id)
          return
        }
        await loadMessages(cur.id)
        if (isUser && msg.content) {
          // 回滚：将该用户消息内容填充到输入框，便于重新编辑/发送
          input.value = msg.content
          autosize()
        }
        // 助手消息撤回不回填内容：聚焦输入框直接输入修正指导
        focusInput()
      } catch (err) {
        // 撤回失败（消息 id 不匹配/服务端拒绝等）：明确提示，避免静默失败
        toast(`撤回失败: ${(err as Error).message}`, "error")
      }
    }
    actions.appendChild(revokeBtn)
  }

  // 输入（用户消息）按钮组在称谓行左侧；输出（助手/工具消息）在右侧
  if (msg.role === "user") meta.prepend(actions)
  else meta.appendChild(actions)
  const show = () => actions.classList.add("show")
  const hide = () => actions.classList.remove("show")
  wrapper.addEventListener("mouseenter", show)
  wrapper.addEventListener("mouseleave", hide)
  actions.addEventListener("mouseenter", show)
  actions.addEventListener("mouseleave", hide)
}
/** 供 main 组装（流式完成后绑定操作按钮）。 */
export { addMetaActions }

/** 批量渲染容器：loadMessages 批量挂载历史消息用（DocumentFragment 一次 append，避免逐条触发滚动/重排）。
 *  target 传入时使用调用方自己的 fragment（分片补齐历史：由调用方控制前插位置与滚动补偿）。 */
let batchFrag: DocumentFragment | null = null
export function beginMsgBatch(target?: DocumentFragment): void {
  if (batchFrag) flushMsgBatch() // 并发切换会话时防御：先落盘上一个未完成的批次
  batchFrag = target ?? document.createDocumentFragment()
}
/** 取出当前批次 fragment（不挂载），插入位置由调用方决定；无活跃批次返回 null。 */
export function takeMsgBatch(): DocumentFragment | null {
  const frag = batchFrag
  batchFrag = null
  return frag
}
export function flushMsgBatch(): void {
  const frag = batchFrag
  batchFrag = null
  if (frag) {
    const pane = renderPane ?? activePane()
    if (pane) {
      pane.virtualizer.appendTail(frag)
      if (pane === activePane()) scrollIfSticky()
    }
  }
}

/** 引擎软性提醒内容前缀（存量数据无 engineNote 标记时的兜底：标记上线前落盘的提醒为 assistant 形态）。 */
const ENGINE_NOTE_RE = /^【(待办提醒|验证提醒)】/

/* * 引擎提示展示名（engineNote → 称谓）：todo/verify 为引擎自律提醒，task 为任务结果写回，
 *  subsession 为子会话报告合入，interrupted 为服务进程中断的任务终止说明；
 *  cron 为存量数据（任务统一前落盘的定时任务写回）保留映射。 */
const ENGINE_NOTE_NAME: Record<string, string> = { todo: "引擎提示", verify: "引擎提示", task: "任务", cron: "定时任务", subsession: "子会话合入", interrupted: "任务中断", context: "上下文注记" }

/**
 * 引擎提示类型判定（与服务端 `store.isEngineNote` 同口径）：**字段标记优先**，存量数据
 * （标记上线前的 **assistant 形态**提醒）按内容前缀兜底（前缀仅对 assistant 生效，
 * 否则用户手打「【待办提醒】…」这类文本会被误判）。返回 undefined = 用户/模型的真实消息。
 */
export function engineNoteOf(m: { role?: string; engineNote?: string; content?: string }): string | undefined {
  if (m.engineNote) return m.engineNote
  if (m.role === "assistant" && ENGINE_NOTE_RE.test(typeof m.content === "string" ? m.content : "")) return "todo"
  return undefined
}

/** 引擎提示展示名（engineNote → 通知条称谓，与服务端各注入点一一对应）。 */
function engineNoteName(kind: string): string {
  return ENGINE_NOTE_NAME[kind] ?? "引擎提示"
}

/** 是否为引擎提示消息（展示时与用户输入/助手回复区分）。 */
export function isEngineNoteMsg(m: { role?: string; engineNote?: string; content?: string }): boolean {
  return engineNoteOf(m) !== undefined
}

export function appendMsg(msg: Message, stream = false, parent?: HTMLElement, pane?: MsgPane | null): HTMLElement {
  // 简略模式：中间执行过程（工具卡 / 子Agent 装载提示 / 旧版子会话过程消息）不在**消息流**里渲染也不挂载——
  // 返回游离空壳，调用方对 wrapper/body 的后续写入（追加输出、改头部）落在游离节点上而无害；
  // 窗口化块表与 spacer 也不受这些不存在的块污染（消息列可见条数已在加载期按同一判据收窄）。
  // **内容展示型工具不隐**（show/ask 及服务端声明 card.args="block" 的工具）：它们的产出就是给用户看的
  // 内容块（图表/图片/预览），隐掉等于让用户丢掉本来想看的东西。
  // `parent` 非空 = 渲染进**子会话过程区**（观察面板，用户主动打开“查看过程”才看得到）：那是显式
  // 要看清执行过程的地方，不受简略模式影响——否则面板里只剩对话、没有工具调用了。
  if (!parent && isCompactMode() && isCompactHiddenMessage(msg, !!msg.name && isBlockOnly(msg.name))) {
    return el("div", `msg ${msg.role}`)
  }
  // 引擎提示（待办续做/收尾验证/任务结果写回/子会话合入，role=user + engineNote）：与用户自己发的输入  // 同角色落盘，但展示形态区分——弱化通知条（非右对齐用户气泡，不提供撤回）；
  // 存量数据（标记上线前的 assistant 形态提醒）按内容前缀兜底识别
  const noteKind = msg.role === "user" || msg.role === "assistant" ? engineNoteOf(msg) : undefined
  // 内容展示型工具标记：它们的产出是给用户看的东西（show 的内容块 / ask 的问答与计划记录），
  // 简略模式的 CSS 兜底据此放行（见 chat.css 的 `:not(.content-tool)`）。
  // `ask` 另加 `interaction-card`：它是用户的**决策记录**，既要在简略模式里保留，也要参与
  // 交互卡片自己的样式与收起逻辑（与审批容器里的交互卡同一语义）。
  const contentTool = msg.role === "tool" && (isContentTool(msg.name) || (!!msg.name && isBlockOnly(msg.name)))
  const interactionCard = msg.role === "tool" && isInteractionRecord(msg.name)
  const wrapper = el(
    "div",
    `msg ${noteKind ? "engine-note" : msg.role}${stream ? " streaming" : ""}` +
      `${contentTool ? " content-tool" : ""}${interactionCard ? " interaction-card" : ""}`,
  )
  // 消息 id 落到 DOM：窗口化下导航段用它在已挂载块内精确落位（子会话容器内的消息同样带上）
  if (msg.id) wrapper.dataset.msgId = msg.id
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  const displayNote = noteKind ? engineNoteName(noteKind) : undefined
  meta.append(el("span", "msg-name", displayNote ?? ROLE_NAME[msg.role] ?? msg.role), el("span", "msg-time", formatTime(msg.createdAt)))
  body.appendChild(meta)

  // 子Agent 装载提示词消息（role=system + loadedAgent）：渲染为简短装载提示，不占正文（全文在会话记录存档）
  if (msg.role === "system" && msg.loadedAgent) {
    const bubble = el("div", "bubble load-notice")
    bubble.appendChild(el("div", "load-title", `📦 已装载子Agent：${msg.loadedAgent}`))
    body.appendChild(bubble)
    wrapper.append(body)
    if (!mountMsg(wrapper, parent, pane, msg)) return wrapper
    scrollIfSticky()
    return wrapper
  }

  // 上下文压缩摘要消息（role=system + compacted）：渲染为灰底压缩通知，不占正文
  if (msg.role === "system" && msg.compacted) {
    const bubble = el("div", "bubble compact-notice")
    bubble.appendChild(el("div", "compact-title", "🗜️ 上下文已压缩"))
    if (msg.summary) bubble.appendChild(el("div", "compact-meta", msg.summary))
    bubble.appendChild(el("div", "compact-summary", msg.content))
    body.appendChild(bubble)
    wrapper.append(body)
    if (!mountMsg(wrapper, parent, pane, msg)) return wrapper
    scrollIfSticky()
    return wrapper
  }

  // 工具消息：实时（无 name，content 为 `→/✓` 标记文本）走 toolBubble；历史（带 name/arguments）走结构化卡片；
  // card.args="block" 工具消息不显示工具卡片，只渲染内容块；无内容块（渲染失败/能力受限）时以输出文本兜底
  const isBlockOnlyMsg = msg.role === "tool" && !!msg.name && isBlockOnly(msg.name)
  let bubble: HTMLElement | null
  if (msg.role === "tool") {
    bubble = isBlockOnlyMsg ? null : toolBubbleFor(msg, msg.content)
    if (isBlockOnlyMsg && msg.content && !msg.blocks?.length) {
      bubble = el("div", "bubble")
      bubble.appendChild(toolOutput(msg.content))
    }
  } else {
    bubble = el("div", noteKind ? "bubble engine-notice" : "bubble")
  }
  if ((msg.content || msg.reasoning) && msg.role !== "tool") {
    bubble!.appendChild(
      // 子会话合入（报告/阶段性成果）按 markdown 渲染：内容本就是模型产出的 markdown
      // （标题、列表、表格、代码块），按纯文本展示会把结构全压平；其余引擎提示仍为纯文本
      noteKind === "subsession"
        ? markdownBlock(msg.content)
        : noteKind
          ? blockText(msg.content)
          : msg.role === "assistant"
            ? assistantBody(msg)
            : blockText(msg.content),
    )
  }
  // 合入通知附「查看过程」：直接打开观察面板并选中来源运行（报告全文与执行过程都在那里）
  if (noteKind === "subsession" && msg.subSessionMerged?.runId) {
    const sess = getCurrentSession()?.id ?? ""
    const runId = msg.subSessionMerged.runId
    const jump = el("button", "subsession-merge-open", "查看子会话过程 ›")
    jump.type = "button"
    jump.onclick = () => document.dispatchEvent(new CustomEvent("gebai:open-subsession", { detail: { sessionId: sess, runId } }))
    bubble!.appendChild(jump)
  }
  // assistant 流式消息需要空 bubble 占位
  const hasBody = (msg.role === "assistant" && stream) || (bubble?.childNodes.length ?? 0) > 0 || msg.blocks?.length || msg.attachments?.length
  if (hasBody && bubble) body.appendChild(bubble)

  // 头部行复制按钮（hover 显示，不占气泡空间）；助手消息复制 markdown 源文；
  // 容器内消息（子Agent 执行过程回放，id 为本地生成）与引擎提示不提供撤回
  if (!stream && bubble) addMetaActions(meta, wrapper, bubble, msg, { noRevoke: !!parent || noteKind !== undefined, noSpeak: noteKind !== undefined })

  const cur = getCurrentSession()
  // 弹窗查看模式下文件工具产物 file 块收敛为文件链接 chip（其余块照常；参数区与输出不受影响）
  renderBlocks(body, msg.blocks ?? [], cur?.id || "", (b) => fileBlockAsLink(msg.name, b))

  wrapper.append(body)
  // 附件预览（用户附图消息）：与发送即上屏的本地预览同一入口，上传完成后原地替换为服务端引用
  renderMsgAttachments(wrapper, cur?.id || "", msg.attachments ?? [])
  // 容器内消息（子Agent 执行过程）：容器整体作为一个导航段/滚动单位，内部消息不单独处理；
  // parent 优先于 batchFrag（回放批量挂载时容器内消息直接进容器，容器本身已在 batchFrag 中）
  if (mountMsg(wrapper, parent, pane, msg)) scrollIfSticky()
  return wrapper
}

/** 压缩/降级/裁剪通知标题：`degraded` 存在 = 不是普通压缩替换（见 DESIGN「上下文保护」）——
 *  "trim" = 消息条数上限截断（丢弃最早的几条历史）、其余值 = 溢出护栏降级（历史图片降级为路径说明 /
 *  最旧用户消息裁剪为占位）；两者对用户是不同事件（「上下文变短了」vs「历史被动了」），标题按语义区分；
 *  具体后果由服务端 summary 承载，不复刻到标题（单源去重）。 */
export function compactNoticeTitle(count: number, degraded?: string, userMessages?: number): string {
  if (degraded === "trim") return "历史消息条数超限裁剪"
  if (degraded === "context") return "模型编辑了上下文"
  if (degraded) return "上下文溢出护栏"
  // 用户输入被摘要替换是「我的提问怎么不见了」的直接解释：条数已知时写进标题，不留悬念
  return userMessages && userMessages > 0 ? `已压缩 ${count} 条历史消息（含 ${userMessages} 条你的输入）` : `已压缩 ${count} 条历史消息`
}

/**
 * 用户消息回显（`event.user.message`）：把一条**已落盘**的用户消息渲染进该会话自己的消息流。
 *
 * 为何必须有本入口：用户消息没有 delta/正文事件，本页输入框发送时靠乐观上屏，其余来源
 * （其他标签页、飞书桥接、定时任务、`session` 工具注入、重启续跑、排队项在他处派发）没有任何
 * 回显通道——回答在流、提问却不存在，刷新才出现。
 *
 * 幂等：本页乐观上屏的那条已带 `data-msg-id`（= 同一 messageId），命中即跳过；
 * 落点是该会话自己的容器（后台会话照常渲染，不侵当前视图）。
 */
export function appendServerUserMessage(
  sessionId: string,
  msg: { id: string; content: string; attachments?: MsgAttachment[]; createdAt: number },
): HTMLElement | null {
  // 回显缓冲：上屏之前就记上——loadMessages 重置容器时靠它把「刚上屏但本次快照里还没有」的
  // 用户消息补回来（否则那次重载就是它从界面上消失的唯一时机）
  noteUserMessageEcho(sessionId, msg)
  return renderUserMessage(sessionId, msg)
}

/** 渲染一条用户消息到该会话自己的消息流（不碰回显缓冲；幂等判重）。 */
function renderUserMessage(
  sessionId: string,
  msg: { id: string; content: string; attachments?: MsgAttachment[]; createdAt: number },
): HTMLElement | null {
  // 落点三态（与 events.ts 的 paneForRender 同口径）：有容器 → 它自己；当前会话无容器 → 默认路径；
  // 其余（已切走且无容器）→ 不渲染（切回时由 loadMessages 从历史重建，不得往当前视图里写）
  const own = paneOf(sessionId)
  const target = own ?? (getCurrentSession()?.id === sessionId ? null : undefined)
  if (target === undefined) return null
  // 幂等：该会话容器已挂载同 id 消息（乐观上屏的那条 / dequeued 已渲染的那条）即跳过
  if (own && hasMsgNode(own.container, msg.id)) return null
  return withPane(target, () =>
    appendMsg(
      { id: msg.id, role: "user", content: msg.content, attachments: toAttachmentRefs(msg.attachments), createdAt: msg.createdAt },
      false,
      undefined,
      target,
    ),
  )
}

/** 回显载荷（事件/缓冲）的附件 → 消息渲染所需的服务端引用（无 path 的本地预览不进历史消息）。 */
function toAttachmentRefs(list?: MsgAttachment[]): AttachmentRef[] | undefined {
  const refs = (list ?? []).filter((a): a is MsgAttachment & { path: string } => !!a.path).map((a) => ({ path: a.path, name: a.name, mime: a.mime ?? "application/octet-stream", size: a.size ?? 0 }))
  return refs.length ? refs : undefined
}

/** 容器内是否已有该消息节点（按 `data-msg-id` 递归比对）：不依赖 `querySelector`
 *  （测试替身下选择器为不聚合的桩，按子节点树走两边都成立）。 */
function hasMsgNode(root: Element | null | undefined, id: string): boolean {
  if (!root || !id) return false
  const walk = (node: Element): boolean => {
    const ds = (node as unknown as { dataset?: Record<string, string> }).dataset
    if (ds?.msgId === id) return true
    for (const child of Array.from(node.children ?? [])) if (walk(child)) return true
    return false
  }
  return walk(root)
}

/** 回显缓冲有效期（毫秒）：仅覆盖「历史重载进行中」这一小段窗口，过期即丢。 */
const USER_ECHO_TTL_MS = 60_000
/** 每会话缓冲上限（条）：只为补回重载窗口内的消息，无需长期保存。 */
const USER_ECHO_MAX = 20

/** 刚回显的用户消息（sessionId → 待补回消息，新→旧）。 */
const userEchoBuffer = new Map<string, Array<{ id: string; content: string; attachments?: MsgAttachment[]; createdAt: number; at: number }>>()

/** 记录一条已回显的用户消息（loadMessages 重置容器后据此补回）。 */
export function noteUserMessageEcho(
  sessionId: string,
  msg: { id: string; content: string; attachments?: MsgAttachment[]; createdAt: number },
): void {
  if (!msg.id) return
  const list = (userEchoBuffer.get(sessionId) ?? []).filter((x) => x.id !== msg.id)
  list.unshift({ ...msg, at: Date.now() })
  userEchoBuffer.set(sessionId, list.slice(0, USER_ECHO_MAX))
  pruneEchoBuffer()
}

/** 缓冲回收：会话数超限时扫一遗过期条目（缓冲区只为覆盖重载窗口，长期驻留无意义）。 */
function pruneEchoBuffer(): void {
  if (userEchoBuffer.size <= 32) return
  const now = Date.now()
  for (const [sid, list] of userEchoBuffer) {
    if (!list.some((m) => now - m.at <= USER_ECHO_TTL_MS)) userEchoBuffer.delete(sid)
  }
}

/**
 * 剔除回显缓冲里「该消息及其后续（更新）的条目」——撤回（truncate 按 id 删到尾）后必须同步剔除。
 *
 * 为何必须有：缓冲的职责是「历史重载后补回刚上屏、但本次快照里还没有的用户消息」，而撤回之后
 * 那条消息**在服务端真的已不存在**，却仍在缓冲里——紧随其后的 `loadMessages` 重置容器再读历史，
 * `replayUserMessageEcho` 会把它当「快照还没跟上」重新挂回容器。用户看到的就是「后端已撤回、
 * 界面上还在」（刷新才消失，因为缓冲是内存态）。
 *
 * 语义与 truncate 一致：删该 id **及其后（更晚）**的条目——缓冲按「新→旧」排列，所以命中位置的
 * 后面（索引更大）才是更早的消息；更晚的都在索引更小那一侧，一并剔除。只按 id 命中，
 * 不用时间比较（客户端与服务端时钟不保证同源，错杀或漏杀都会重现同一现象）。
 */
export function forgetUserMessageEcho(sessionId: string, msgId: string): void {
  const list = userEchoBuffer.get(sessionId)
  if (!list?.length || !msgId) return
  const idx = list.findIndex((m) => m.id === msgId)
  // 不在缓冲里（已过期/非本页上屏/根本未回显）：无事可做——缓冲里没有的条目本就无法被补回
  if (idx === -1) return
  const kept = list.slice(idx + 1)
  if (kept.length) userEchoBuffer.set(sessionId, kept)
  else userEchoBuffer.delete(sessionId)
}

/**
 * 重载后补回回显缓冲里尚未进历史的消息（`present` = 本次读到的消息 id 集）。
 *
 * 为何需要：`loadMessages` 会重置容器（`msgWindow.reset` → `replaceChildren`），而它读到的快照
 * 可能早于「重载进行中刚回显的那条消息」落盘——不补则这条被清掉后再无入口（它已不在缓冲区之外的
 * 任何地方），用户能观察到的就是「消息发了、转一圈就没了」。
 */
export function replayUserMessageEcho(sessionId: string, present: Set<string>): void {
  const list = userEchoBuffer.get(sessionId)
  if (!list?.length) return
  const now = Date.now()
  // 已进历史（本次快照读到了）与已过期的条目都从缓冲中移除：它们的补回职责已终止，
  // 留着只会在后续重载时反复重挂
  const pending = list.filter((m) => now - m.at <= USER_ECHO_TTL_MS && !present.has(m.id))
  if (!pending.length) {
    userEchoBuffer.delete(sessionId)
    return
  }
  userEchoBuffer.set(sessionId, pending)
  // 按 createdAt 升序补挂（反序遍历：缓冲是新→旧，补挂必须从旧到新）
  for (const m of [...pending].reverse()) {
    renderUserMessage(sessionId, { id: m.id, content: m.content, attachments: m.attachments, createdAt: m.createdAt })
  }
}

/** 实时压缩通知气泡（event.message.compact 推送时渲染，不持久化）。 */
export function appendCompactNotice(title: string, summary: string) {
  const wrapper = el("div", "msg system")
  const body = el("div", "msg-body")
  const bubble = el("div", "bubble compact-notice")
  bubble.appendChild(el("div", "compact-title", `🗜️ ${title}`))
  if (summary) bubble.appendChild(el("div", "compact-summary", summary))
  body.appendChild(bubble)
  wrapper.appendChild(body)
  if (mountMsg(wrapper)) scrollIfSticky()
}

/** 冲刷节流窗口内未上屏的流式内容（封段前调用）：作废排期并把累积文本/推理同步渲染进气泡，
 *  与 main.ts renderStreamText 同构；不含滚动副作用（封段后紧跟工具卡片追加/容器折叠，滚动无意义）。 */
function flushStreamRender(s: { renderTimer?: ReturnType<typeof setTimeout>; el: HTMLElement | null; reasoningEl: HTMLElement | null; acc: string; reasoningAcc: string }): void {
  clearTimeout(s.renderTimer)
  s.renderTimer = undefined
  if (s.reasoningEl?.isConnected) {
    const rb = s.reasoningEl.querySelector<HTMLElement>(".reasoning-body")
    if (rb) {
      rb.textContent = ""
      if (s.reasoningAcc.trim()) rb.appendChild(markdownBlock(s.reasoningAcc.trim()))
    }
  }
  if (!s.acc || !s.el?.isConnected) return
  const bubble = s.el.querySelector<HTMLElement>(".msg-body .bubble")
  if (!bubble) return
  let textWrap = bubble.querySelector<HTMLElement>(".msg-text")
  if (!textWrap) {
    textWrap = el("div", "msg-text")
    bubble.appendChild(textWrap)
  }
  textWrap.innerHTML = ""
  textWrap.appendChild(assistantContent(s.acc))
}

/** 封存文本段通用逻辑：冲刷未上屏的节流窗口内容、移除流式光标、补操作按钮、折叠推理块、清空累积（主循环与新会话容器共用）。
 *
 * **补按钮是本函数的关键职责**：一轮回复含工具调用时，文本被切成多段（工具调用处 `sealSegment`），
 * 而整轮结束的收尾只给**最后一段**（`run.el`）挂按钮——已经被封存、`el` 置 null 的中间段
 * 就永远没有复制/朗读/点赞/撤回，只有刷新页面走历史回放（`appendMsg` 的 `!stream` 分支）才补上。
 * 在封段处补上：段一旦定型就补，与历史回放同形态。 */
function sealTextState(s: { renderTimer?: ReturnType<typeof setTimeout>; el: HTMLElement | null; reasoningEl: HTMLElement | null; acc: string; reasoningAcc: string }): void {
  // 节流排期待触发 = acc/reasoningAcc 存在未上屏增量：先同步冲刷最后一帧再清零，
  // 否则封段前最后一个节流窗口（120ms）内的内容永久丢失——快速模型整轮回复可全部
  // 落在一个窗口内，气泡残留空白（子会话运行过程「只见结果不见过程」的主因）
  if (s.renderTimer) flushStreamRender(s)
  // 无条件移除流式光标：工具执行期间即使正文为空（只有推理/无内容）也不应持续闪烁；
  // 工具调用后若继续输出，文本/推理分支会惰性重建 streaming 气泡
  if (s.el?.isConnected) s.el.classList.remove("streaming")
  // 这一段定型了：补上操作按钮（详见上方说明——整轮收尾只给最后一段补，中间段漏在这里）
  if (s.el?.isConnected && typeof s.el.querySelector === "function") {
    const bubble = s.el.querySelector<HTMLElement>(".msg-body .bubble")
    const meta = s.el.querySelector<HTMLElement>(".msg-meta")
    // 空段（只有推理、无正文）不补：没有可复制/朗读的内容，与历史回放的空消息一致
    if (bubble && meta && s.acc.trim()) {
      addMetaActions(meta, s.el, bubble, { role: "assistant", content: s.acc, id: s.el.dataset?.msgId ?? "" })
    }
  }
  // 推理结束于工具调用处：先折叠再丢弃引用——正文为空时流结束兜底折叠依赖 el，
  // 而封段后 el 为 null，推理块若不在此折叠将残留展开态
  if (s.reasoningEl?.isConnected && (s.reasoningEl as HTMLDetailsElement).open) (s.reasoningEl as HTMLDetailsElement).open = false
  s.acc = ""
  s.el = null
  s.reasoningAcc = ""
  s.reasoningEl = null
}

/** 封存当前文本段：工具调用开始处截断，后续文本另起一段（content 分开展示）。 */
export function sealSegment(sessionId: string) {
  const run = runs.get(sessionId)
  if (!run) return
  sealTextState(run)
}

/** 封存新会话 run 内当前文本段：新会话内工具调用处截断（与主循环 sealSegment 同构）。 */
export function sealSessionSegment(sub: SubSessionState): void {
  sealTextState(sub)
}

/** 子会话过程区的文本段封存（工具卡/交互卡插入前调用）：按 run 的在途状态截断当前文本段。
 *  在途状态缺失（切走后重建、历史回放）时无段可封——过程区里的历史消息各自成卡。 */
export function sealRunSegment(sessionId: string, runId: string): void {
  const sub = runs.get(sessionId)?.subSessions?.get(runId)
  if (sub) sealSessionSegment(sub)
}

/** 块级工具结果（show/diff 等 card.args="block" 工具）封段：工具结果卡片追加前封存当前文本段
 *  （含子会话过程区），使图表等块卡片独立展示、画图后的输出另起新卡片——防输出继续追加到图上方同一张卡片。 */
export function sealBlockResultSegment(sessionId: string, runId?: string): void {
  if (runId) {
    const sub = runs.get(sessionId)?.subSessions?.get(runId)
    if (sub) sealSessionSegment(sub) // 容器缺失（切走场景）：无段可封
    return
  }
  sealSegment(sessionId)
}

/**
 * 子会话单行入口（消息流中替代原折叠容器）：`🌿 子会话 · 名（模型）· ⚙ 子Agent` + 状态摘要 + 「查看过程 ›」。
 *
 * 过程不进消息流：一次运行是「推理 + 工具卡 + 多轮回复」，展开后数屏长，插在流里会把父会话
 * 自己的叙述顶散、并发多个 run 时几条流互相交错。入口只占一行，点击打开右侧「子会话」观察面板
 * （subsessions.ts）看全过程与报告。入口行是**纯展示 + 跳转**，不持有过程 DOM，因此窗口化
 * 卸载/重建、历史回放都可以反复创建。
 *
 * `pane` 显式给出入口行的宿主容器（后台会话传它自己的容器）：缺省时挂到当前活动容器——
 * 非当前会话的入口行落到别人容器里，就会出现「切走后仍看到上个会话的子会话」。
 */
export function subSessionEntry(opts: { sessionId: string; runId: string; name?: string; model?: string; agents?: string[]; state?: string; status?: "running" | "done" }, parent?: HTMLElement, pane?: MsgPane | null): HTMLElement {
  const btn = document.createElement("button")
  btn.type = "button"
  btn.className = "subsession-entry"
  btn.dataset.subsessionEntry = ""
  btn.dataset.runId = opts.runId
  btn.dataset.sessionId = opts.sessionId
  btn.dataset.state = opts.status ?? "running"
  const agents = opts.agents ?? []
  const label = [
    "🌿 子会话",
    opts.name ? `· ${opts.name}${opts.model ? `（${opts.model}）` : ""}` : "",
    agents.length ? `· ⚙ ${agents.join(" + ")}` : "",
  ]
    .filter(Boolean)
    .join(" ")
  btn.append(el("span", "subsession-entry-name", label), el("span", "subsession-entry-state", opts.state ?? "运行中"), el("span", "subsession-entry-open", "查看过程 ›"))
  btn.onclick = () => {
    document.dispatchEvent(new CustomEvent("gebai:open-subsession", { detail: { sessionId: opts.sessionId, runId: opts.runId } }))
  }
  // 简略模式：入口行是执行过程，不上屏；但下面「登记观察面板」的通知照常发——
  // 面板状态（运行中/完成/角标）与入口行是否存在无关，不看过程也要能看到标题栏的子会话入口
  if (!isCompactMode()) {
    if (parent) parent.appendChild(btn)
    else if (batchFrag) batchFrag.appendChild(btn)
    else {
      const target = pane ?? renderPane ?? activePane()
      target?.virtualizer.appendTail(btn)
    }
  }
  // 通知观察面板按记录补一次状态（记录可能先于入口创建，如历史回放）
  document.dispatchEvent(new CustomEvent("gebai:subsession-entry", { detail: { sessionId: opts.sessionId, runId: opts.runId } }))
  // 滚动跟进只在入口行落进当前视图时才有意义（后台容器没人看；简略模式无入口行）
  const host = pane ?? renderPane ?? activePane()
  if (!isCompactMode() && !batchFrag && !parent && host === activePane()) scrollIfSticky()
  return btn
}

/** 子会话过程区粘底滚动：内容追加后若用户未在过程区内上翻则跟随滚动到底（与主聊天区粘底语义一致）。 */

/** 过程区贴底判定阈值（距底部 < 8px 视为贴底）。 */
const SESSION_STICKY_THRESHOLD = 8

/** 过程区跟随核心（subsessions.ts 建过程区时绑定，机制见 sticky-follow.ts 的意图驱动跟随）。 */
const sessionFollowers = new WeakMap<HTMLElement, StickyFollowHandle>()

export function scrollSessionSticky(body: HTMLElement): void {
  sessionFollowers.get(body)?.contentChanged()
}

export function bindSessionScroll(body: HTMLElement): void {
  if (!sessionFollowers.has(body)) {
    sessionFollowers.set(body, createStickyFollow(body, { threshold: SESSION_STICKY_THRESHOLD, keepFrames: 120 }))
  }
}

/** 推理块：assistant 消息内可折叠暗色「推理」卡片。流式推理过程中默认展开（推理内容实时可见），
 *  推理完成（正文开始/流结束）由 main.ts 自动折叠，用户仍可点 summary 手动展开。 */
export function reasoningBlock(): HTMLElement {
  const details = document.createElement("details")
  details.className = "reasoning"
  details.open = true
  const summary = el("summary", undefined, "推理")
  summary.insertAdjacentHTML("afterbegin", ICON_REASONING)
  details.append(summary, el("div", "reasoning-body"))
  return details
}

/** 渲染带独立推理字段的 assistant 消息：推理折叠卡（默认收起，内容 markdown 渲染）+ 纯正文 markdown。 */
export function assistantWithReasoning(reasoning: string, content: string): HTMLElement {
  const wrap = el("div")
  const think = document.createElement("details")
  think.className = "reasoning"
  const summary = el("summary", undefined, "推理")
  summary.insertAdjacentHTML("afterbegin", ICON_REASONING)
  const rb = el("div", "reasoning-body")
  rb.appendChild(markdownBlock(reasoning))
  think.append(summary, rb)
  wrap.appendChild(think)
  if (content) wrap.appendChild(markdownBlock(content))
  return wrap
}

/**
 * 历史助手消息正文的展示形态：
 *  简略模式（`compact-mode.ts`）：只留正文——独立推理字段整个不渲染，content 内嵌的 `<think>` 片段
 *  剔除后再按 markdown 渲染；
 *  完整模式：推理折叠卡 + 正文（见 assistantWithReasoning / assistantContent）。
 */
export function assistantBody(msg: Message): HTMLElement {
  const compact = isCompactMode()
  const content = compact ? stripThinkBlocks(msg.content ?? "") : msg.content ?? ""
  if (!compact && msg.reasoning) return assistantWithReasoning(msg.reasoning, content)
  return assistantContent(content)
}

/** 渲染 assistant 正文：`<think>…</think>` 片段抽为暗色「推理」卡片（默认收起，内容 markdown 渲染），其余按 markdown 渲染。
 *  新版数据推理在独立字段（Message.reasoning，走 assistantWithReasoning），本函数仅服务流式正文与旧版 content 内嵌 think 块。
 *  流式正文的**增量渲染**（stream-render.ts）用 markdownBlock / 本函数作回调：无 think 的文本按块边界
 *  切分、前缀常驻复用（不再逐帧重解析全文），含 think 的文本走本函数全量渲染。 */
export function assistantContent(content: string): HTMLElement {
  const re = /<think>([\s\S]*?)<\/think>/g
  if (!re.test(content)) return markdownBlock(content)
  re.lastIndex = 0
  const wrap = el("div")
  let last = 0
  let m: RegExpExecArray | null
  while ((m = re.exec(content))) {
    if (m.index > last) wrap.appendChild(markdownBlock(content.slice(last, m.index)))
    const think = document.createElement("details")
    think.className = "reasoning"
    const summary = el("summary", undefined, "推理")
    summary.insertAdjacentHTML("afterbegin", ICON_REASONING)
    const rb = el("div", "reasoning-body")
    rb.appendChild(markdownBlock(m[1].trim()))
    think.append(summary, rb)
    wrap.appendChild(think)
    last = m.index + m[0].length
  }
  if (last < content.length) wrap.appendChild(markdownBlock(content.slice(last)))
  return wrap
}

/** 工具结果追加：同一卡片内更新头部为完成态，并追加输出区块。sessionId 绑定配对 key（跨会话隔离）；
 *  runId 区分主循环与新会话容器内调用，parent 指定容器内消息的渲染目标。 */
export function appendToolResult(sessionId: string, toolCallId: string, name: string, output: string, blocks?: ContentBlock[], runId?: string, parent?: HTMLElement) {
  // 后台任务身份登记（任务结果文本里的 id → 身份）：先于任何渲染分支，随后到达的 bg_task 卡片参数区即可补上「在等什么」
  rememberTaskLabels(output)
  const entry = pendingTools.get(pendingToolsKey(sessionId, toolCallId, runId))
  if (entry) {
    if (entry.kind === "todo") {
      // todo 工具：占位卡替换为最新待办清单
      const bubble = entry.wrapper?.querySelector(".bubble")
      if (bubble) bubble.replaceWith(todoBubble(todoState.get(entry.session) ?? []))
      pendingTools.delete(pendingToolsKey(sessionId, toolCallId, runId))
      return
    }
    if (entry.kind === "ask_choice") {
      // ask 选项询问分支：结果到达时消息流落问答记录卡（等待期交互由审批容器选择卡片承载，消息流不重复预览问题）
      appendAskUserRecord(entry.askArgs ?? { prompt: "", options: [] }, output, runId ? parent : undefined)
      pendingTools.delete(pendingToolsKey(sessionId, toolCallId, runId))
      return
    }
    if (entry.kind === "ask_plan") {
      // ask 计划审批分支：等待期计划全文只在审批容器选择卡内展示（消息流不重复预览计划卡）；
      // 结果到达时落计划卡并更新头部为审批结果态、追加结果文本（与历史回放 toolCard 同构）
      let wrapper = entry.wrapper
      if (!wrapper) wrapper = appendPlanCard(entry.planArgs ?? { title: "" }, runId ? parent : undefined)
      const head = wrapper.querySelector(".tool-head")
      if (head) head.textContent = planResultHead(output)
      const bubble = wrapper.querySelector(".bubble")
      if (bubble && output) bubble.appendChild(choiceAnswerBlock(output))
      pendingTools.delete(pendingToolsKey(sessionId, toolCallId, runId))
      return
    }
    const head = entry.wrapper?.querySelector(".tool-head")
    if (head) {
      // 完成态：重建结构化头部（✓ 图标，保留标题后缀——titleParams 声明的参数不因完成而丢失）
      let argsObj: Record<string, unknown> | null = null
      if (entry.argsText) {
        try {
          argsObj = JSON.parse(entry.argsText) as Record<string, unknown>
        } catch {
          /* 非 JSON 参数：无标题后缀 */
        }
      }
      head.replaceWith(toolHead("done", name, argsObj))
    }
    const bubble = entry.wrapper?.querySelector(".bubble")
    // 超长参数收敛：执行/审批等待期完整直显，结果到达（完成态）收敛为折叠块（与历史回放同构；
    // subsession_run 专用参数块无 tool-args 标记，天然跳过）
    const argsEl = bubble?.querySelector<HTMLElement>(".tool-args")
    if (argsEl && entry.argsText) argsEl.replaceWith(renderToolArgsDone(name, entry.argsText) ?? argsEl)
    if (bubble && output) {
      // subsession_run：最终返回为 markdown 输出，直接渲染（与历史 toolCard 一致）
      if (shortToolName(name) === "subsession_run") bubble.appendChild(markdownBlock(output))
      else bubble.appendChild(toolOutput(output))
    }
    // 弹窗查看模式下文件工具产物 file 块收敛为文件链接 chip（其余块照常；参数区与输出不受影响）
    if (blocks?.length && entry.body) renderBlocks(entry.body, blocks, entry.session, (b) => fileBlockAsLink(name, b))
    pendingTools.delete(pendingToolsKey(sessionId, toolCallId, runId))
    return
  }
  // 无配对调用（如历史重载）：新建独立结果消息（容器内调用渲染到容器）
  appendMsg({ id: uuid(), role: "tool", content: `✓ ${displayToolName(name)}${output ? `\n${output}` : ""}`, blocks, createdAt: Date.now() }, false, parent)
}

/** ask 问答记录卡（结果到达 appendToolResult / 历史回放 toolCard 渲染）：问题 + 选项展示态 + 回答结果，
 *  像内容块一样在消息流开启新输出卡片；等待作答期间消息流不渲染问题预览（交互作答由审批容器选择卡片承载，
 *  与展示卡上下堆叠会被视为重复卡片）；parent 指定容器内渲染目标（子Agent 过程）。 */
export function appendAskUserRecord(args: { prompt: string; options: Array<string | Record<string, unknown>>; multi?: boolean }, output: string, parent?: HTMLElement): HTMLElement {
  // `interaction-card`：这是用户自己的决策记录（问了什么/选了哪个），简略模式必须保留——
  // 简略模式的 CSS 兜底按 `.interaction-card` 放行（见 chat.css `:not(.interaction-card)`）
  const wrapper = el("div", "msg tool interaction-card")
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  meta.append(el("span", "msg-name", "工具"), el("span", "msg-time", formatTime(Date.now())))
  body.appendChild(meta)
  body.appendChild(askUserBubble(args.prompt, args.options, args.multi === true, output))
  wrapper.appendChild(body)
  if (parent) parent.appendChild(wrapper)
  else if (mountMsg(wrapper)) scrollIfSticky()
  return wrapper
}

/** ask 计划卡片（消息流内展示计划全文，像选项询问分支一样开启新输出卡片；展示态，
 *  交互作答由审批容器选择卡片承载；结果到达后由 appendToolResult 更新头部并追加结果）。 */
export function appendPlanCard(args: { title?: unknown; steps?: unknown; content?: unknown }, parent?: HTMLElement): HTMLElement {
  // `interaction-card`：计划审批是用户的决策记录，简略模式保留（同 appendAskUserRecord）
  const wrapper = el("div", "msg tool interaction-card")
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  meta.append(el("span", "msg-name", "工具"), el("span", "msg-time", formatTime(Date.now())))
  body.appendChild(meta)
  body.appendChild(
    planBubble(String(args.title ?? ""), Array.isArray(args.steps) ? (args.steps as unknown[]).map(String) : [], args.content != null ? String(args.content) : undefined),
  )
  wrapper.appendChild(body)
  if (parent) parent.appendChild(wrapper)
  else if (mountMsg(wrapper)) scrollIfSticky()
  return wrapper
}

/** 待办卡片消息（todo 工具调用占位，结果到达后刷新为清单）。parent 指定容器内渲染目标（子Agent 过程）。 */
export function appendTodoCard(sessionId: string, parent?: HTMLElement): HTMLElement {
  const wrapper = el("div", "msg tool")
  // 简略模式：待办卡片是执行过程，消息流里不上屏（清单在标题栏「待办」面板）；子会话过程区不受影响
  if (!parent && isCompactMode() && isHiddenCompactTool("todo")) return wrapper
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  meta.append(el("span", "msg-name", "工具"), el("span", "msg-time", formatTime(Date.now())))
  body.appendChild(meta)
  const bubble = todoBubble(todoState.get(sessionId) ?? [])
  const head = bubble.querySelector(".tool-head")
  if (head) head.textContent = "📋 待办清单 · 更新中…"
  body.appendChild(bubble)
  addMetaActions(meta, wrapper, bubble, { role: "tool", content: "", id: "" })
  wrapper.appendChild(body)
  if (parent) parent.appendChild(wrapper)
  else if (mountMsg(wrapper)) scrollIfSticky()
  return wrapper
}

/** 选择卡片（event.choice.request 实时渲染，绑定 choiceId 提交决策；支持复杂选项与多选）。
 * 渲染到审批容器（独立于消息流）：切走隐藏、切回恢复，不随消息重载丢失；任务结束随审批一并清理。
 * 同一 choiceId 重复推送（断线重连事件重放）时替换旧卡，避免选择卡片重复堆叠。
 * plan（计划审批分支）：卡内顶部内嵌计划全文（限高滚动）——审批时直接可见，
 * 不依赖消息流的计划展示卡位置（用户可能正上翻阅读历史）与刷新后的历史重载。 */
export function renderChoiceCard(
  prompt: string,
  options: Array<string | Record<string, unknown>>,
  choiceId: string,
  sessionId: string,
  multi = false,
  plan?: { title: string; content: string; path: string },
) {
  // 同 reqId 重建（断线重连事件重放）继承折叠态与自定义高度——用户刚调好的高度不该被重放重置
  let foldInit: CardFoldInit = {}
  for (const old of approvalsEl.querySelectorAll<HTMLElement>(".interaction-card")) {
    if (old.dataset.reqId === choiceId) {
      foldInit = readCardFoldState(old)
      old.remove()
    }
  }
  const wrapper = el("div", "msg tool interaction-card")
  // 计划内嵌卡跟随内容区宽度（CSS .has-plan：.msg 的 width:fit-content 会按最短计划行收缩成窄条）
  const showPlan = !!(plan && (plan.content || plan.title))
  if (showPlan) wrapper.classList.add("has-plan")
  wrapper.dataset.session = sessionId
  wrapper.dataset.kind = "choice"
  wrapper.dataset.reqId = choiceId
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  meta.append(el("span", "msg-name", "工具"), el("span", "msg-time", formatTime(Date.now())))
  body.appendChild(meta)
  if (showPlan) {
    // 计划全文内嵌：复用消息流计划卡的渲染（标题 + Markdown 正文），限高滚动防长计划撑爆审批容器
    const planWrap = el("div", "choice-plan")
    planWrap.appendChild(planBubble(plan!.title, [], plan!.content))
    body.appendChild(planWrap)
  }
  const bubble = choiceBubble(prompt, options, choiceId, sessionId, multi)
  body.appendChild(bubble)
  wrapper.appendChild(body)
  // 先入文档再装折叠：卡片需要先完成布局，折叠控件才能按真实内容高度决定是否出现
  approvalsEl.appendChild(wrapper)
  applyInteractionVisibility()
  notifyPendingChange()
  makeCardFoldable(wrapper, body, foldInit)
  // 计划审批（服务端 plan 工具提示词前缀「请审核计划」）：计划全文已在卡内可见；消息流底部的
  // 展示卡可能仍在视口外（用户上翻阅读历史）——滚动到底把审批卡带进视野再作决策
  if (prompt.startsWith("请审核计划") && getCurrentSession()?.id === sessionId) lockToBottom()
}

/** 环境变量请求卡片（event.env.request 实时渲染，绑定 envId 提交用户填值）。渲染到审批容器（同选择卡片，
 *  同一 envId 重复推送替换旧卡防堆叠）。 */
export function renderEnvRequestCard(name: string, description: string, secret: boolean, envId: string, sessionId: string) {
  let foldInit: CardFoldInit = {}
  for (const old of approvalsEl.querySelectorAll<HTMLElement>(".interaction-card")) {
    if (old.dataset.reqId === envId) {
      foldInit = readCardFoldState(old)
      old.remove()
    }
  }
  const wrapper = el("div", "msg tool interaction-card")
  wrapper.dataset.session = sessionId
  wrapper.dataset.kind = "env"
  wrapper.dataset.reqId = envId
  const body = el("div", "msg-body")
  const meta = el("div", "msg-meta")
  meta.append(el("span", "msg-name", "工具"), el("span", "msg-time", formatTime(Date.now())))
  body.appendChild(meta)
  const bubble = envRequestBubble(name, description, secret, envId, sessionId)
  body.appendChild(bubble)
  wrapper.appendChild(body)
  approvalsEl.appendChild(wrapper)
  applyInteractionVisibility()
  notifyPendingChange()
  makeCardFoldable(wrapper, body, foldInit)
}

/** 待决卡片增减通知（与 approvals.ts 同口径，见 gebai:pending-change）。
 *  会话列表的运行角标据此从「运行中」变为「⌛ 等待你的输入」。 */
function notifyPendingChange(): void {
  document.dispatchEvent(new CustomEvent("gebai:pending-change"))
}

/** 交互卡片（选择/环境变量填值）随会话显示：仅当前会话的卡片可见，其余隐藏（切回恢复）。 */
export function applyInteractionVisibility(): void {
  const cur = getCurrentSession()
  for (const card of approvalsEl.querySelectorAll<HTMLElement>(".interaction-card")) {
    card.hidden = !cur || card.dataset.session !== cur.id
  }
}

/** 任务结束清理：移除该会话的交互卡片（选择/环境变量请求随任务终止失效）。 */
export function clearInteractionCards(sessionId: string): void {
  let removed = 0
  for (const card of approvalsEl.querySelectorAll<HTMLElement>(".interaction-card")) {
    if (card.dataset.session === sessionId) {
      card.remove()
      removed += 1
    }
  }
  if (removed) notifyPendingChange()
}

/** 单个交互卡已在别处了结（另一页面/飞书卡片作答，或等待超时、任务取消）：撕掉本页那张卡。
 *  同一会话可同时开在多个页面，而决策只送达一次——不撕则本页留着一张点了才知道失效的死卡。 */
export function settleInteractionCard(sessionId: string, reqId: string): void {
  const sid = CSS.escape(sessionId)
  const rid = CSS.escape(reqId)
  let removed = 0
  for (const card of approvalsEl.querySelectorAll<HTMLElement>(`.interaction-card[data-session="${sid}"][data-req-id="${rid}"]`)) {
    card.remove()
    removed += 1
  }
  if (removed) notifyPendingChange()
}

/** 工具输出：短内容放带框代码块，长内容折叠。与参数区块同框样式。 */
// 循环依赖兜底：addMetaActions 需要 loadMessages（sessions 模块），延迟注入
import type { LoadMessagesFn } from "./sessions"
let loadMessages: LoadMessagesFn = async () => {}
export function bindMessagesSessions(fn: LoadMessagesFn): void {
  loadMessages = fn
}
