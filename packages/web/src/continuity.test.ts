/** 后台会话连续性（前端断开不停任务 / 随时重连恢复状态）的链路守卫。
 *  这些接线分散在多个模块、彼此隐式依赖，缺一根都不会触发 typecheck/lint（表现为：任务被看门狗误杀、
 *  待决卡片不重建、界面谎报空闲），故以源码扫描钉住关键接线（与 attach.test.ts 同一约定）。 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const src = (file: string) => readFileSync(join(import.meta.dirname, file), "utf8")

describe("看门狗不得误杀后台任务", () => {
  test("断线期间、页面不可见期间、以及「等待用户作答」期间都不取消任务", () => {
    const s = src("stream.ts")
    expect(s).toContain("if (isPageHidden()) return")
    expect(s).toContain("if (!client.isConnected()) return")
    expect(s).toContain("if (hasPendingInteraction(sessionId)) return")
    // 取消只在「可见 + 已连接 + 无待决交互 + 有效空闲超时」时才发出
    const idle = s.slice(s.indexOf("const idleTimer = setInterval"), s.indexOf("const idleTimer = setInterval") + 900)
    expect(idle.indexOf("isPageHidden()")).toBeLessThan(idle.indexOf("client.cancelTask"))
    expect(idle.indexOf("!client.isConnected()")).toBeLessThan(idle.indexOf("client.cancelTask"))
    expect(idle.indexOf("hasPendingInteraction(sessionId)")).toBeLessThan(idle.indexOf("client.cancelTask"))
  })

  test("后台时长不计入空闲：看门狗按有效空闲（扣除隐藏时段）判定，不用墙钟间隔", () => {
    const s = src("stream.ts")
    const idle = s.slice(s.indexOf("const idleTimer = setInterval"), s.indexOf("const idleTimer = setInterval") + 900)
    expect(idle).toContain("effectiveIdleMs(run.lastActivity)")
    // 墙钟直接相减会把整段后台时间当成无数据挂起（手机切 App 即中招）
    expect(idle).not.toContain("Date.now() - run.lastActivity")
    // 隐藏时段登记必须绑定（否则 isPageHidden/effectiveIdleMs 永远是「从未隐藏」）
    expect(src("stream.ts")).toContain("initPageIdle()")
  })

  test("交互等待心跳与工具心跳同等刷新活跃时间（服务端等待期无其他数据）", () => {
    const s = src("main.ts")
    expect(s).toContain('ev.type === "event.tool.alive" || ev.type === "event.interaction.alive"')
  })

  test("附加失败退避重试（静默失败会让界面谎报空闲）", () => {
    const s = src("attach.ts")
    expect(s).toContain("scheduleAttachRetry")
    expect(/if \(!attached\) scheduleAttachRetry\(sessionId\)/.test(s)).toBe(true)
  })
})

describe("缺口（overrun）后的全量重同步闭环", () => {
  test("resume 携带 reloadHistory：重读消息列表 + 重建待决交互卡 + 重载期间暂停正文渲染", () => {
    const s = src("stream.ts")
    expect(s).toContain("chunk.reloadHistory")
    expect(s).toContain("await loadMessages(sessionId)")
    expect(s).toContain("await resyncPendingInteractions(sessionId)")
    expect(s).toContain("run.reloading = true")
    expect(s).toContain("rehydrateRunView(run, sessionId)")
    expect(s).toContain("if (run.reloading) return") // 重载期间只累积，由 rehydrateRunView 重建气泡
  })

  test("待决卡片重建与 attach 路径共用同一分派（不漏任何一类交互）", () => {
    const shared = src("pending-interactions.ts")
    for (const kind of ["approval", "choice", "env", "draw", "capture"]) {
      expect(shared).toContain(`\"${kind}\"`)
    }
    expect(src("attach.ts")).toContain('from "./pending-interactions"')
    expect(src("stream.ts")).toContain('from "./pending-interactions"')
  })

  test("在途工具卡重建：attach 快照的 tools 走实时事件同一渲染入口（结果到达即配对填充）", () => {
    const shared = src("pending-interactions.ts")
    expect(shared).toContain("export function renderPendingToolCalls")
    expect(shared).toContain("onToolCall({ sessionId, toolCallId: t.toolCallId")
    // 两条入口（attach 与缺口重同步）共用同一快照应用函数：重建在途卡 + 收敛待决卡片
    expect(shared).toContain("export function applyPendingSnapshot")
    expect(shared).toContain("renderPendingToolCalls(sessionId, snap?.tools)")
    expect(src("attach.ts")).toContain("applyPendingSnapshot(sessionId, snap, before)")
    expect(src("stream.ts")).toContain("resyncPendingInteractions(sessionId)")
  })
})

describe("运行态可见性与列表角标", () => {
  test("快照 runtime 进入前端状态并驱动列表角标", () => {
    expect(src("main.ts")).toContain("setRuntimeInfo(snap.runtime ?? {})")
    const s = src("sessions.ts")
    expect(s).toContain("export function setRuntimeInfo")
    expect(s).toContain("export function markSessionRunning")
    expect(s).toContain("session-run") // 行内角标元素
    expect(s).toContain("runMarkOf(s.id, waiting)") // 运行态变化触发列表重建（待决卡整批传入）
  })

  test("快照 runtime 以服务端为准重建（离线期间结束的任务不得赖着不走）", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("export function setRuntimeInfo")
    const body = s.slice(at, s.indexOf("export function markSessionRunning", at))
    // 先清后填：只有整体重建才能让“服务端已没在跑”的会话从角标上消失。
    // 若改成合并，离线期间结束的任务没有 task.done 可收，标记会永久残留。
    expect(body).toContain("runningSeen.clear()")
    // 本页已接管的在途流要补上：它是服务端事实的时序差（刚发 prompt 时引擎可能尚未登记），
    // 不补的话发送后的第一拍自检会把刚亮起的角标抹掉
    expect(body).toContain("for (const id of runs.keys()) runningSeen.add(id)")
  })

  test("任务开始/结束事件即时收敛角标（不必等下一次快照）", () => {
    const s = src("main.ts")
    expect(s).toContain("markSessionRunning(ev.sessionId, true)")
    expect(s).toContain("markSessionRunning(ev.sessionId, false)")
  })

  test("本页自己发起的任务也写角标（不能只靠服务端事件与快照）", () => {
    // 实测缺陷：本页发起的任务只在本地 runs 里，服务端 task.start 事件到达更晚或被视为
    // 已有运行态，列表角标一直不显示——刷新后才靠快照 runtime 补上（标记“刷新才没了”的反向现象）。
    const stream = src("stream.ts")
    const at = stream.indexOf("export async function consumeTaskStream")
    // 取到下一个顶层函数定义为止（不用固定长度：函数很长时会截掉末尾的结束标记）
    const nextFn = stream.indexOf("\nexport function ", at + 1)
    const body = stream.slice(at, nextFn > at ? nextFn : stream.length)
    expect(at).toBeGreaterThan(-1)
    // 开始运行与结束两侧都要标记，否则结束不移除
    expect(body).toContain("markSessionRunning(sessionId, true)")
    expect(body).toContain("markSessionRunning(sessionId, false)")
    // 导入不是循环依赖（sessions 不导入 stream）
    expect(src("sessions.ts")).not.toContain('from "./stream"')
  })

  test("本页会话等审批时角标为⌛：待决卡计数不看 hidden（背景会话也要算）", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("function collectLocalWaiting")
    expect(at).toBeGreaterThan(-1)
    const fn = s.slice(at, at + 500)
    // 非当前会话的卡会被 applyApprovalVisibility 置 hidden，但它仍在等用户作答——
    // 用 :not([hidden]) 会把背景会话全漏掉（多会话并行时恰恰最需要这个信号）。
    expect(fn).not.toContain(":not([hidden])")
    expect(fn).toContain('querySelectorAll<HTMLElement>(".approval, .interaction-card")')
    // 整批一次算成 Map（逐个按会话扫 DOM = 会话数 × 卡数）
    expect(fn).toContain("Map<string, number>")
    expect(fn).toContain(".get(sid)")
    // 本页接管着该会话时，waiting 一律取本地卡计数（不能再用快照 pending：它只在建连时推送，
    // 批完后不会更新 → 角标卡在 ⌛）。分流规则集中在 resolveWaitingCount，由 session-badge.test.ts 逐例钉住。
    const mark = s.slice(s.indexOf("function runMarkOf"), s.indexOf("function runMarkOf") + 1400)
    expect(mark).toContain('(localWaiting ?? collectLocalWaiting()).get(sessionId)')
    expect(mark).toContain("resolveWaitingCount({")
    expect(mark).toContain("pageOwned: runs.has(sessionId)")
    // 快照的 pending 只能作为「本页没接管」时的回落，不能无条件优先
    expect(mark).not.toContain("if (rt) return { waiting: rt.pending.length")
  })

  test("只改角标的刷新不发网络请求（刷新变慢的根因）", () => {
    const s = src("sessions.ts")
    // 运行态/待决卡只影响角标，会话清单没变——走本地重渲染，不得无参 refreshSessions
    // （无参 = client.listSessions() 一次网络往返，刷新首屏时多这一下就是明显的慢）。
    const markFn = s.slice(s.indexOf("export function markSessionRunning"), s.indexOf("export function markSessionRunning") + 900)
    expect(markFn).toContain("rerenderSessionList()")
    expect(markFn).not.toContain("void refreshSessions()")
    const pend = s.slice(s.indexOf('addEventListener("gebai:pending-change"'), s.indexOf('addEventListener("gebai:pending-change"') + 300)
    expect(pend).toContain("rerenderSessionList()")
    expect(pend).not.toContain("void refreshSessions()")
    // 本地重渲染不得推进 refreshSeq：否则会把在途的真实网络刷新用 seq 守卫挤掉
    const rr = s.slice(s.indexOf("function rerenderSessionList"), s.indexOf("function rerenderSessionList") + 400)
    expect(rr).not.toContain("refreshSeq")
  })

  test("待决卡增减要通知列表刷新（否则角标不跟着变）", () => {
    // 卡片增删发生在 approvals / messages / tool-cards，而列表在 sessions——它们已被 sessions 导入，
    // 不能反向导入，所以用事件解耦。两侧都要发，sessions 侧要听。
    expect(src("approvals.ts")).toContain('new CustomEvent("gebai:pending-change")')
    expect(src("messages.ts")).toContain('new CustomEvent("gebai:pending-change")')
    expect(src("tool-cards.ts")).toContain('new CustomEvent("gebai:pending-change")')
    expect(src("sessions.ts")).toContain('addEventListener("gebai:pending-change"')
    // 选择/填值卡在提交成功与失效后由 tool-cards 就地揭掉：揭卡必须走 dropCard（揭卡 = 不再等你作答，
    // 角标要回运行图标）——直接 .remove() 会绕过通知，角标停在 ⌛。
    const tc = src("tool-cards.ts")
    expect(tc).not.toContain('closest<HTMLElement>(".interaction-card")?.remove()')
    expect(tc).toContain('dropCard(bubble.closest(".interaction-card"))')
  })
})

describe("交互在别处了结：本页卡片随之撤掉", () => {
  test("服务端发布 event.interaction.settled，前端三类卡片各有撤卡入口", () => {
    // 服务端：审批/选择/填值的等待结束（作答/超时/取消）统一发布，引擎侧一个都不漏
    const srv = readFileSync(join(import.meta.dirname, "../../server/src/core/engine/interactions.ts"), "utf8")
    expect(srv).toContain('publish(sessionId, "event.interaction.settled"')
    const eng = readFileSync(join(import.meta.dirname, "../../server/src/core/engine/engine.ts"), "utf8")
    // 审批等待在引擎侧（五类交互里唯一不在 interactions.ts 的）
    expect(eng).toContain('notifyInteractionSettled(this.publishFn, sessionId, "approval", toolCallId)')
    // 前端：事件分派到撤卡，两类 DOM（审批 .approval、交互 .interaction-card）都有入口
    expect(src("main.ts")).toContain('ev.type === "event.interaction.settled"')
    expect(src("events.ts")).toContain("export function onInteractionSettled")
    expect(src("approvals.ts")).toContain("export function settleApproval")
    expect(src("messages.ts")).toContain("export function settleInteractionCard")
  })

  test("快照收敛：本页有、快照已无的卡就地摘掉（错过事件时的兵底）", () => {
    const shared = src("pending-interactions.ts")
    expect(shared).toContain("export function pendingCardKeys")
    expect(shared).toContain("export function applyPendingSnapshot")
    // 只在「取快照前就在页面上」的卡里摘（请求期间新到的卡不在底名单里，不得误摘）
    const fn = shared.slice(shared.indexOf("export function applyPendingSnapshot"), shared.indexOf("export function renderPendingToolCalls"))
    expect(fn).toContain("before")
    expect(fn).toContain("settleApproval(sessionId, id)")
    expect(fn).toContain("settleInteractionCard(sessionId, id)")
    // 拍底在 await 之前（顺序反了就会把请求期间新到的卡误摘）
    const at = src("attach.ts")
    expect(at.indexOf("pendingCardKeys(sessionId)")).toBeLessThan(at.indexOf("await client.attachSession(sessionId)"))
  })

  test("撤卡走既有通知路径（角标从「等你作答」收回）", () => {
    // 静默 .remove() 会绕过 gebai:pending-change，会话列表角标停在 ⌛（同 dropCard 的约束）
    const ap = src("approvals.ts")
    const settle = ap.slice(ap.indexOf("export function settleApproval"), ap.indexOf("export function addApproval"))
    expect(settle).toContain("notifyPendingChange()")
    expect(settle).toContain("syncLock()") // 当前会话的卡被撕后要解锁输入
    const msgs = src("messages.ts")
    const fn = msgs.slice(msgs.indexOf("export function settleInteractionCard"), msgs.indexOf("export function settleInteractionCard") + 700)
    expect(fn).toContain("notifyPendingChange()")
  })

  test("任务结束事件也收敛该会话残留卡片（它们再也不可能被服务端消费）", () => {
    const s = src("main.ts")
    const at = s.indexOf('ev.type === "event.task.done" || ev.type === "event.task.error"')
    const branch = s.slice(at, at + 600)
    expect(branch).toContain("clearApprovals(ev.sessionId)")
    expect(branch).toContain("clearInteractionCards(ev.sessionId)")
  })
})

describe("断线/失效期间的用户动作不静默丢", () => {
  test("审批提交失败保留卡片并提示；服务端判失效则撕卡说明", () => {
    const s = src("approvals.ts")
    expect(s).toContain("await client.decideApproval")
    expect(s).toContain('=== "expired"')
    expect(s).toContain("export function hasPendingInteraction")
  })

  test("选择/填值卡的失效与提交失败同样如实反馈", () => {
    const s = src("tool-cards.ts")
    expect(s).toContain("该询问已失效")
    expect(s).toContain("该填值请求已失效")
    expect(s).toContain("await client.decideEnv(sessionId, envId, null)") // 拒绝也要送到
  })

  test("停止未送达如实提示；已有任务在跑时不静默吞消息（撤回幻影消息 + 保住输入）", () => {
    expect(src("composer.ts")).toContain("停止未送达")
    const s = src("main.ts")
    expect(s).toContain('code === "already_running"')
    // 幻影消息必须被撕掉（先回收附件对象 URL 再移除元素，不然 blob 留在 URL store 里）
    const branch = s.slice(s.indexOf('code === "already_running"'), s.indexOf('code === "already_running"') + 600)
    expect(branch).toContain("releaseMsgAttachments(userMsgEl)")
    expect(branch).toContain("userMsgEl.remove()")
    expect(s).toContain("input.value = text") // 内容放回输入框
  })
})

describe("附图消息发送即上屏（不等上传回流）", () => {
  test("main.ts 先上屏（含本地附件预览）再上传，完成后原地换为服务端引用", () => {
    const s = src("main.ts")
    const onScreen = s.indexOf("renderMsgAttachments(userMsgEl, sessionId, localFiles)")
    // 直接发送路径的上传点（运行中分支另有一个 sendPending，取最后一次出现）
    const upload = s.lastIndexOf("await sendPending(sessionId)")
    const replace = s.indexOf("renderMsgAttachments(userMsgEl, sessionId, attachments)")
    expect(onScreen).toBeGreaterThan(-1)
    // 上屏必须在上传之前（反了则附图消息“先发后消失”、纯附图消息完全不可见）
    expect(onScreen).toBeLessThan(upload)
    // 上传完成后原地重渲染（不重建消息，历史渲染同一入口）
    expect(replace).toBeGreaterThan(upload)
    expect(s).toContain("releaseMsgAttachments") // 幻影消息撕掉前回收对象 URL
  })

  test("排队输入执行时的用户消息同样带附件引用渲染（服务端 dequeued 事件）", () => {
    const s = src("main.ts")
    const at = s.indexOf('ev.type === "event.queue.dequeued"')
    expect(at).toBeGreaterThan(-1)
    const branch = s.slice(at, at + 1200)
    // 执行即上屏：排队项真正开始执行时与直接发送同一形态渲染（含附件引用）
    expect(branch).toContain("attachments: (ev.payload.attachments")
    expect(branch).toContain("recordInput(")
    // 落点按会话归属（后台会话同样上屏；已切走无容器才交给历史重建）——不再只认当前会话
    expect(branch).toContain("appendServerUserMessage(ev.sessionId")
    expect(branch).not.toContain('if (getCurrentSession()?.id !== ev.sessionId) return')
  })
})

describe("用户消息回显（event.user.message）接线", () => {
  test("main.ts 处理该事件：幂等入口渲染 + 记输入历史", () => {
    const s = src("main.ts")
    const at = s.indexOf('ev.type === "event.user.message"')
    expect(at).toBeGreaterThan(-1)
    const branch = s.slice(at, at + 900)
    expect(branch).toContain("appendServerUserMessage(ev.sessionId")
    expect(branch).toContain("recordInput(")
    // 载荷字段：messageId（判重键）/ text / attachments / createdAt
    expect(branch).toContain("String(ev.payload.messageId ?? \"\")")
    expect(branch).toContain("ev.payload.attachments")
  })

  test("loadMessages 重置容器后补挂回显缓冲（重载窗口内的消息不被抹掉）", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("msgWindow.reset(chunkSeeds(bounds))")
    expect(at).toBeGreaterThan(-1)
    const after = s.slice(at, at + 900)
    // 补挂必须在重置之后、且以本次历史 id 集为判据（已进历史的不重复挂）
    expect(after).toContain("replayUserMessageEcho(")
    expect(after).toContain("new Set(")
  })

  test("撤回后必须作废回显缓冲（否则 loadMessages 把已删消息补回，刷新才消失）", () => {
    const s = src("messages.ts")
    const at = s.indexOf("await client.truncateSession(")
    expect(at).toBeGreaterThan(-1)
    const branch = s.slice(at, at + 700)
    // truncate 成功后、loadMessages 之前：缓冲条目必须按同一 id 作废（该条及其后续都已被服务端删）
    const forgetAt = branch.indexOf("forgetUserMessageEcho(")
    expect(forgetAt).toBeGreaterThan(-1)
    expect(branch.indexOf("await loadMessages(")).toBeGreaterThan(forgetAt)
    // 确认期间已切走的会话：容器与存储已不一致，而它会被 LRU 缓存（切回走纯显隐）——必须销毁重建
    expect(branch).toContain("destroyPane(cur.id)")
  })

  test("发送即上屏的那条也进回显缓冲（否则重载就是它消失的唯一时机）", () => {
    const s = src("main.ts")
    expect(s).toContain("noteUserMessageEcho(")
    // 上屏在 try 块内、记录紧随其后（异常时走回填输入框分支）
    const at = s.indexOf("userMsgEl = appendMsg(")
    expect(at).toBeGreaterThan(-1)
    expect(s.slice(at, at + 600)).toContain("noteUserMessageEcho(")
  })

  test("上屏抛错不得静默丢输入（回填输入框 + toast）", () => {
    const s = src("main.ts")
    const at = s.indexOf("userMsgEl = appendMsg(")
    const branch = s.slice(at, at + 900)
    expect(branch).toContain("catch")
    expect(branch).toContain("input.value = text")
    expect(branch).toContain("toast(")
  })

  test("直发前也看服务端快照 running（避免 already_running 撕掉幻影消息）", () => {
    const s = src("main.ts")
    expect(s).toContain("client.getSnapshot().running.includes(sessionId)")
    const at = s.indexOf("if (runs.has(sessionId) || client.getSnapshot().running.includes(sessionId))")
    expect(at).toBeGreaterThan(-1)
    // 该判据必须先于乐观上屏（否则消息闪一下就没了）
    expect(at).toBeLessThan(s.indexOf("userMsgEl = appendMsg("))
  })
})

describe("草稿页首条消息上屏（消息视图必须先于上屏就位）", () => {
  test("main.ts 创建会话后立即建并激活消息容器，才能容纳随后 appendMsg 的上屏", () => {
    const s = src("main.ts")
    // 草稿态首条消息：会话刚建出（createSessionWithDraftModel 内部建会话并写入草稿页选中的模型配置），
    // 页面上还没有任何消息容器
    const create = s.indexOf("s = await createSessionWithDraftModel()")
    const view = s.indexOf("enterSessionView(sessionId)")
    // 首个上屏点（渲染目标必须是当前会话的活动容器）
    const onScreen = s.indexOf("userMsgEl = appendMsg(")
    expect(create).toBeGreaterThan(-1)
    expect(view).toBeGreaterThan(create) // 会话已建出（要拿到它的 id）
    expect(onScreen).toBeGreaterThan(view) // 容器就位早于上屏：否则挂到空目标而静默丢弃
    // 已经过了 setCurrentSession(s)：就位操作按当前会话建容器，不依赖调用方再传一遍
    expect(s.indexOf("setCurrentSession(s)", create)).toBeLessThan(view)
  })

  test("enterSessionView 只动显隐与随会话 UI，不重建容器内容", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("export function enterSessionView")
    expect(at).toBeGreaterThan(-1)
    const fn = s.slice(at, s.indexOf("export async function loadMessages", at))
    expect(fn).toContain("activatePane(sessionId)")
    expect(fn).toContain("syncSessionScopedUi()")
    // 不得清空块表/重建窗口：已有历史或在途流的会话调它必须无副作用
    expect(fn).not.toContain("resetMsgWindow(")
    expect(fn).not.toContain("msgWindow.reset(")
  })
})

describe("后台会话 DOM 维护与无缝切换", () => {
  test("后台工具事件渲染到该会话自己的容器（不再直接丢弃）", () => {
    const s = src("events.ts")
    // 三态判定：有 pane 渲染、当前会话无 pane 也渲染、其余不渲染
    expect(s).toContain("paneForRender")
    expect(s).toContain("withPane(pane ?? null")
    // 旧行为（非当前会话一律 return）不得回归：非当前会话不再无条件丢弃
    for (const fn of ["onToolCall", "onToolResult"]) {
      const at = s.indexOf(`export function ${fn}`)
      const body = s.slice(at, at + 400)
      expect(body).not.toContain("if (ev.sessionId !== cur?.id) return")
    }
  })

  test("运行开始即建容器并标记运行态（后台也是）；结束降为可回收", () => {
    const s = src("stream.ts")
    expect(s).toContain("ensurePane(sessionId)")
    expect(s).toContain("setPaneRunning(sessionId, true)")
    expect(s).toContain("setPaneRunning(sessionId, false)")
    // 正文/推理渲染按「有无容器」而非「是否当前会话」判定（否则后台不建 DOM）
    expect(s).toContain("if (!paneOf(sessionId)) return")
  })

  test("切换会话走快速路径（纯显隐 + 块表/导航恢复 + 滚动位，不重拉消息）", () => {
    const s = src("sessions.ts")
    expect(s).toContain("activatePaneFast")
    const at = s.indexOf("async function activatePaneFast")
    // 函数体已变长（块表恢复/导航/刷新子会话等）：切片取到下一个函数定义为止，
    // 不用固定长度——否则新增几行就把后面的断言截掉（假阴性）
    const end = s.indexOf("/** 切换会话（列表委托分发", at)
    const fn = s.slice(at, end > at ? end : at + 3000)
    expect(fn).toContain("activatePane(sid)")
    expect(fn).not.toContain("loadMessages(") // 快速路径绝不重拉
    // 缓存页切回必须重立自己的导航段表（否则导航列停在上一个会话）
    // 注意：**不得**再按 pane 的历史快照传参（`buildMsgNav(t.msgs)`）——那份快照不含运行期新增
    // 的消息，用它重建会把切走前/切回前发的消息从导航列里抹掉（「只有刷新页面才恢复」）。
    // 段表现在只由 pane 的完整消息清单派生（buildMsgNav 无参，内部读 navMsgs）。
    expect(fn).toContain("buildMsgNav()")
    expect(fn).not.toContain("buildMsgNav(t.msgs)")
    // 切换入口：先试快速路径，不成才走常规加载
    const act = s.slice(s.indexOf("async function activateSession"), s.indexOf("async function activateSession") + 1600)
    expect(act).toContain("if (await activatePaneFast(sid))")
  })

  test("随会话变化的 UI 收在单一入口 syncSessionScopedUi（两条切换路径都走它）", () => {
    const s = src("sessions.ts")
    // 入口定义：清单里的每一项都必须在这个函数里（而不是散落各路径）
    const at = s.indexOf("function syncSessionScopedUi(")
    expect(at).toBeGreaterThan(-1)
    const end = s.indexOf("\nexport async function loadMessages", at)
    const hub = s.slice(at, end > at ? end : at + 1200)
    for (const item of [
      "syncActiveRow(", // 会话列表高亮
      "updateTitle(", // 标题
      "syncSendButton(", // 发送/停止
      "renderQueue(", // 排队条
      "applyApprovalVisibility(", // 待审批卡
      "applyInteractionVisibility(", // 待作答交互卡
      "updateMsgNav(", // 消息导航列
      "refreshSubSessions(", // 子会话按钮与面板
    ]) {
      expect(hub).toContain(item)
    }

    // 两条切换路径 + 草稿页都必须调入口
    const fast = s.slice(s.indexOf("async function activatePaneFast"), s.indexOf("/** 切换会话（列表委托分发"))
    expect(fast).toContain("syncSessionScopedUi()")
    const full = s.slice(s.indexOf("export async function loadMessages"), s.indexOf("export async function loadMessages") + 9000)
    expect(full).toContain("syncSessionScopedUi()")
    const draft = s.slice(s.indexOf("export function enterDraftView"), s.indexOf("export function enterDraftView") + 900)
    expect(draft).toContain("syncSessionScopedUi()")
  })

  test("空白页在无 pane 时挂到宿主（否则「歌未竟 东方白」不显示）", () => {
    const s = src("sessions.ts")
    // 消息列按会话分容器后，草稿页没有任何 pane；直接 appendTail 会被转发到空 pane 而丢弃
    const at = s.indexOf("function mountEmptyState")
    expect(at).toBeGreaterThan(-1)
    const fn = s.slice(at, at + 400)
    expect(fn).toContain("activePane()")
    expect(fn).toContain("msgEl.appendChild(node)") // 回退到宿主
    // 空状态必须单例复用：反复进出草稿页不能堆出多份
    expect(s).toContain("function emptyStateNode()")
    expect(s).toContain("if (emptyStateEl) return emptyStateEl")
    // 有内容的会话必须清掉宿主上的空白页（否则与 pane 并存）
    const hub = s.slice(s.indexOf("function syncSessionScopedUi("), s.indexOf("export async function loadMessages"))
    expect(hub).toContain("hideEmptyState()")
    // 判据取容器里有无消息，但必须排除 `#compact-status`（不读 chunks：快速路径下可能未就绪）。
    // 那个节点是简略模式的「正在做什么」气泡（`.msg.assistant.compact-status`），恒定存在且零高，
    // 拿裸 `.msg` 判空会把它当成有消息，把简略模式下空会话/草稿页的欢迎页错清掉
    // （现象：嵌入态面板中间一片空白——嵌入默认开简略模式）。
    // 也不能改用 `.vz-block`：那只包历史窗口块，实时消息直接挂在 pane 上。
    expect(hub).toContain('querySelector(".msg:not(.compact-status)")')
    expect(hub).not.toContain('querySelector(".msg")')
    // 标语文字走 BRAND_SLOGAN（服务端 GEBAI_SLOGAN → window.__GEBAI_SLOGAN__），不得写死默认串
    // （写死则环境变量自定义不生效，且两处默认文字会漂移）
    expect(s).toContain('el("div", "es-slogan", BRAND_SLOGAN)')
    expect(s).not.toContain('el("div", "es-slogan", "歌未竟 东方白")')
  })

  test("空白页标语与快捷按钮各自可隐藏（GEBAI_HIDE_SLOGAN / GEBAI_HIDE_SHORTCUTS，两个分开）", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("function emptyStateNode()")
    expect(at).toBeGreaterThan(-1)
    const fn = s.slice(at, at + 900)
    // 两个标志各自把住自己的那一块：隐藏时节点不建（主题 CSS 的装饰层随之消失）
    expect(fn).toContain("if (!HIDE_SLOGAN)")
    expect(fn).toContain('el("div", "es-slogan", BRAND_SLOGAN)')
    expect(fn).toContain("if (!HIDE_SHORTCUTS)")
    expect(fn).toContain('el("div", "es-suggestions")')
    // 标志只能来自 state 的注入常量（不得在读环境变量或本地存储）
    const st = src("state.ts")
    expect(st).toContain("__GEBAI_HIDE_SLOGAN__")
    expect(st).toContain("__GEBAI_HIDE_SHORTCUTS__")
  })

  test("简略模式的「正在做什么」气泡不得被当成消息（否则空会话欢迎页一片空白）", () => {
    // 嵌入态默认开简略模式（gb_compact 缺省 on），`#compact-status` 恒定存在于消息容器
    // 的尾部活动区，且与普通消息同形（`.msg.assistant > .msg-body > .bubble`）。
    // 任何拿 `.msg` 判「有没有消息」的地方都会把它算进去。
    const status = src("compact-status.ts")
    expect(status).toContain('el("div", "msg assistant compact-status")')
    // 因此判空必须排除它，但其余 `.msg`（含直接挂在 pane 上的实时消息）都要算作有内容
    const s = src("sessions.ts")
    const hub = s.slice(s.indexOf("function syncSessionScopedUi("), s.indexOf("export async function loadMessages"))
    expect(hub).toContain('querySelector(".msg:not(.compact-status)")')
  })

  test("随会话变化的 UI 不得在切换路径里散落手写（漏项根因）", () => {
    const s = src("sessions.ts")
    const fast = s.slice(s.indexOf("async function activatePaneFast"), s.indexOf("/** 切换会话（列表委托分发"))
    // 快速路径里除统一入口外不应再单独刷这些（各写一份就是漏项的根源）
    for (const item of ["syncSendButton()", "renderQueue()", "refreshSubSessions()", "syncActiveRow("]) {
      expect(fast.split(item).length - 1).toBe(0)
    }
  })

  test("切回会话定位前按意图取窗（贴底不看缓存页残留 scrollTop）", () => {
    const v = src("virtualize.ts")
    // 贴底时窗口从末尾往回取，不依赖当前 scrollTop（缓存页的 scrollTop 是上次离开的值）
    expect(v).toContain("function bottomRange(")
    const sync = v.slice(v.indexOf("function sync()"), v.indexOf("function sync()") + 1400)
    expect(sync).toContain("keepBottom ? bottomRange(viewportH)")

    const s = src("sessions.ts")
    const at = s.indexOf("async function activatePaneFast")
    const fn = s.slice(at, at + 2200)
    // 先声明「追最新」意图再 sync（sync 内部按意图取窗并钉底），且只定位一轮——
    // 反复写 scrollTop 就是切回时拧巴着抖的直接原因
    expect(fn).toContain("lockToBottom()")
    expect(fn.indexOf("lockToBottom()")).toBeLessThan(fn.indexOf("pane.virtualizer.sync()"))
    expect(fn.split("lockToBottom()").length - 1).toBe(1)
  })

  test("回收必须在切换之后（切前回收会把目标容器一并收掉，快速路径永不命中）", () => {
    const s = src("sessions.ts")
    const at = s.indexOf("async function activateSession")
    const act = s.slice(at, s.indexOf("/** 触屏长按判定阈值", at))
    const fast = act.indexOf("activatePaneFast(sid)")
    const reap = act.indexOf("reapIdlePanes()")
    expect(fast).toBeGreaterThan(-1)
    expect(reap).toBeGreaterThan(fast) // 首次回收只能出现在切换之后
    // 切前不得回收（旧缺陷：reap 在 setCurrentSession 之前，把目标容器也收掉）
    expect(act.slice(0, fast)).not.toContain("reapIdlePanes()")
  })

  test("已停止会话按 LRU 缓存（不是切走即释放）：来回切换不重拉", () => {
    const s = src("msg-panes.ts")
    expect(s).toContain("IDLE_PANE_CACHE")
    const fn = s.slice(s.indexOf("export function reapIdlePanes"), s.indexOf("export function reapIdlePanes") + 800)
    // 按 lastUsed 排序取最久未用的释放（LRU），而不是全部清掉
    expect(fn).toContain("lastUsed")
    expect(fn).toContain("slice(0, excess)")
  })

  test("隐藏容器保持窗口化（不因 clientHeight=0 退化为全量渲染）", () => {
    const s = src("virtualize.ts")
    // 视口高度走「最近可测值 + 兜底」，不能把 0 直接交给区间计算
    expect(s).toContain("function viewportHeight()")
    expect(s).toContain("FALLBACK_VIEWPORT_H")
    expect(s).toContain("lastViewportH")
    const sync = s.slice(s.indexOf("function sync()"), s.indexOf("function sync()") + 900)
    expect(sync).toContain("viewportHeight()")
    expect(sync).not.toContain("const viewportH = container.clientHeight") // 旧写法：隐藏即 0 → 全量
  })

  test("容器自带块表（缓存页切回靠它重建历史块，不靠全局单例）", () => {
    expect(src("msg-panes.ts")).toContain("chunks: PaneChunks | null")
    const s = src("sessions.ts")
    expect(s).toContain("function chunksOf(")
    expect(s).toContain("pane?.chunks")
  })

  test("非活动容器不得驱动全局「回到最新」按钮", () => {
    expect(src("sticky-scroll.ts")).toContain("isActive")
    expect(src("msg-panes.ts")).toContain("isActive: () =>")
  })

  test("几何单例按会话实例化：窗口化/粘底/导航都转发到活动 pane", () => {
    expect(src("msg-window.ts")).toContain("activePane()?.virtualizer")
    expect(src("jump-bottom.ts")).toContain("current?.sticky")
    expect(src("msg-nav.ts")).toContain("activePane()?.container ?? msgEl")
    // 导航的滚动/尺寸/内容三类监听必须可重绑（切会话即换容器）
    expect(src("msg-nav.ts")).toContain("onPaneActivate")
  })
})

describe("会话列表刷新不得回退数据", () => {
  test("角标刷新走本地重渲染：不发请求、不推进 refreshSeq（不挤掉在途刷新）", () => {
    const s = src("sessions.ts")
    const fn = s.slice(s.indexOf("export function markSessionRunning"), s.indexOf("export function markSessionRunning") + 900)
    // 运行态只改变角标：本地重渲染即可。两条历史约束同时要守：
    // ① 不发网络：无参 refreshSessions 会 listSessions（刷新首屏多一个往返 → 体感慢）
    // ② 不占 seq：preloaded 路径会 +1 refreshSeq，把在途的真实刷新（自动命名后的新名）
    //    用 seq 守卫挤掉，列表停在旧名。rerenderSessionList 两件都不做。
    expect(fn).toContain("rerenderSessionList()")
    expect(fn).not.toContain("void refreshSessions()")
    expect(fn).not.toContain("refreshSessions(lastSessions)")
  })

  test("自动命名 rename 后必发一次全量刷新（与任务结束刷新并发时 seq 守卫保最后完成者赢）", () => {
    const s = src("sessions.ts")
    const fn = s.slice(s.indexOf("export async function maybeAutoTitle"), s.indexOf("export async function maybeAutoTitle") + 1600)
    expect(fn).toContain("await client.renameSession(sessionId, title)")
    expect(fn.indexOf("await client.renameSession(sessionId, title)")).toBeLessThan(fn.indexOf("await refreshSessions()"))
  })
})
