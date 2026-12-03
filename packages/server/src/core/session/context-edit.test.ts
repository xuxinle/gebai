/** 上下文编辑（context 工具 / applyContextEdits / deriveSession）：删减、替换、插入三个基本操作。
 *
 * 编辑只作用于**上下文副本**（不写会话记录），改完由引擎派生成新会话——本文件把这些语义钉住：
 * 定位的严格性（宁报错不猜）、同批操作按原文坐标定位（一次到位）、派生继承与「原会话一字不改」。
 */
import { describe, expect, test } from "bun:test"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { Message } from "@gebai/sdk"
import { SessionStore, applyContextEdits, type EditableMessage } from "./store"

/** 最小可编辑消息（applyContextEdits 的入参形态）。 */
function msg(role: EditableMessage["role"], content: string, extra: Partial<EditableMessage> = {}): EditableMessage {
  return { role, content, ...extra }
}

function withStore(fn: (store: SessionStore, user: string) => Promise<void>) {
  return async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-"))
    try {
      await fn(new SessionStore({ home }), "alice")
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  }
}

describe("applyContextEdits：删减", () => {
  test("text 粒度删掉正文片段，其余内容原样保留", () => {
    const messages = [msg("user", "第一段 AAA 后面还有内容"), msg("assistant", "回复")]
    const r = applyContextEdits(messages, [{ op: "delete", match: "AAA " }])
    expect(r.changed).toBe(1)
    expect(r.messages[0].content).toBe("第一段 后面还有内容")
    expect(r.messages[1].content).toBe("回复")
  })

  test("message 粒度删掉整条消息（匹配所在的那一条）", () => {
    const messages = [msg("user", "保留我"), msg("assistant", "这轮中间过程很长很长"), msg("user", "保留我二")]
    const r = applyContextEdits(messages, [{ op: "delete", match: "中间过程", scope: "message" }])
    expect(r.removed).toBe(1)
    expect(r.messages.map((m) => m.content)).toEqual(["保留我", "保留我二"])
  })

  test("删到正文为空的消息一并移除（空正文进模型请求毫无意义）", () => {
    const messages = [msg("user", "精确等于这段"), msg("user", "另一条")]
    const r = applyContextEdits(messages, [{ op: "delete", match: "精确等于这段" }])
    expect(r.messages.map((m) => m.content)).toEqual(["另一条"])
    expect(r.removed).toBe(1)
  })

  test("系统提示词与子会话存档不参与匹配（能力面不是对话内容）", () => {
    const messages = [
      msg("system", "这是系统提示词，里面有 TARGET"),
      msg("user", "子会话存档里的 TARGET", { subSessionArchive: {} }),
      msg("user", "真正的对话 TARGET"),
    ]
    const r = applyContextEdits(messages, [{ op: "delete", match: "TARGET" }])
    expect(r.changed).toBe(1)
    expect(r.messages[0].content).toContain("TARGET")
    expect(r.messages[1].content).toContain("TARGET")
    expect(r.messages[2].content).toBe("真正的对话 ")
  })
})

describe("applyContextEdits：替换", () => {
  test("替换正文片段；with 为空串等价于删除该片段", () => {
    const messages = [msg("tool", "输出：旧结论；其余不动")]
    const r = applyContextEdits(messages, [{ op: "replace", match: "旧结论", with: "新结论" }])
    expect(r.messages[0].content).toBe("输出：新结论；其余不动")

    const r2 = applyContextEdits([msg("tool", "输出：旧结论；其余不动")], [{ op: "replace", match: "旧结论", with: "" }])
    expect(r2.messages[0].content).toBe("输出：；其余不动")
  })

  test("替换整条消息正文（scope=message）", () => {
    const messages = [msg("tool", "一坨很长的原始输出"), msg("user", "继续")]
    const r = applyContextEdits(messages, [{ op: "replace", match: "一坨很长", with: "要点：已完成", scope: "message" }])
    expect(r.messages[0].content).toBe("要点：已完成")
    expect(r.messages[1].content).toBe("继续")
  })

  test("all=true 处理全部命中，occurrence 指定第 n 处", () => {
    const all = applyContextEdits([msg("user", "X X X")], [{ op: "replace", match: "X", with: "Y", all: true }])
    expect(all.messages[0].content).toBe("Y Y Y")

    const third = applyContextEdits([msg("user", "X X X")], [{ op: "replace", match: "X", with: "Y", occurrence: 3 }])
    expect(third.messages[0].content).toBe("X X Y")
  })
})

describe("applyContextEdits：插入", () => {
  test("无 anchor 追加到末尾；anchor 定位消息前/后插入", () => {
    const tail = applyContextEdits([msg("user", "a")], [{ op: "insert", text: "补一条" }])
    expect(tail.messages.map((m) => m.content)).toEqual(["a", "补一条"])
    expect(tail.inserted).toHaveLength(1)

    const after = applyContextEdits([msg("user", "锚点"), msg("user", "尾")], [{ op: "insert", anchor: "锚点", text: "中间" }])
    expect(after.messages.map((m) => m.content)).toEqual(["锚点", "中间", "尾"])

    const before = applyContextEdits([msg("user", "锚点"), msg("user", "尾")], [{ op: "insert", anchor: "锚点", position: "before", text: "前" }])
    expect(before.messages.map((m) => m.content)).toEqual(["前", "锚点", "尾"])
  })

  test("插入的 user 消息带 engineNote=context 标记（不冒充用户亲口发言）", () => {
    const r = applyContextEdits([msg("user", "a")], [{ op: "insert", text: "引擎注记" }])
    const inserted = r.inserted[0] as EditableMessage & { engineNote?: string }
    expect(inserted.role).toBe("user")
    expect(inserted.engineNote).toBe("context")
    // assistant 角色不携带该标记（它是模型自己的话，不是注记）
    const asAssistant = applyContextEdits([msg("user", "a")], [{ op: "insert", text: "我的话", role: "assistant" }])
    expect((asAssistant.inserted[0] as { engineNote?: string }).engineNote).toBeUndefined()
  })
})

describe("applyContextEdits：全局串定位（模型视角——会话是一整条文本，不按消息切）", () => {
  test("跨两条消息的连续内容可以匹配并切除（单消息匹配会判找不到）", () => {
    // 提问尾部接回答开头：在模型眼里是一句连续的话
    const messages = [msg("user", "帮我把日志里的报错查一下"), msg("assistant", "好的，先看日志内容"), msg("user", "后续指令")]
    const r = applyContextEdits(messages, [{ op: "replace", match: "查一下\n好的，先看", with: "查一下。已看过：" }])
    expect(r.changed).toBe(2)
    expect(r.messages[0].content).toBe("帮我把日志里的报错查一下。已看过：")
    expect(r.messages[1].content).toBe("日志内容")
    expect(r.messages[2].content).toBe("后续指令")
  })

  test("跨消息删除：两侧文字被切掉，中间不相关消息原样保留", () => {
    const messages = [msg("user", "A段前缀 TAIL"), msg("assistant", "中间这条与删除无关"), msg("user", "HEAD B段后缀")]
    const r = applyContextEdits(messages, [{ op: "delete", match: "TAIL\n中间这条与删除无关\nHEAD" }])
    // 跨过了一条消息：它自己被完全覆盖而清空→移除；两侧只切掉命中的字
    expect(r.messages[0].content).toBe("A段前缀 ")
    expect(r.messages[1].content).toBe(" B段后缀")
    expect(r.messages.some((m) => m.content === "中间这条与删除无关")).toBe(false)
  })

  test("跨消息替换：替换文本只落在起始消息，后续消息只掉命中部分", () => {
    const messages = [msg("user", "前文 旧结论上半"), msg("assistant", "旧结论下半 后文")]
    const r = applyContextEdits(messages, [{ op: "replace", match: "旧结论上半\n旧结论下半", with: "【摘要】" }])
    expect(r.messages[0].content).toBe("前文 【摘要】")
    expect(r.messages[1].content).toBe(" 后文")
  })

  test("命中跨多条消息时报告跨几条（模型据此确认删的是哪一段）", () => {
    const messages = [msg("user", "甲"), msg("assistant", "乙"), msg("user", "丙与后续")]
    const r = applyContextEdits(messages, [{ op: "delete", match: "甲\n乙\n丙" }])
    expect(r.applied.join()).toContain("跨消息边界")
  })

  test("系统提示词不进扁平串：不阻隔两侧匹配（但其自身内容不被改）", () => {
    const messages = [msg("user", "左"), msg("system", "系统提示词里也有 左"), msg("user", "右与尾巴")]
    // 扁平串是「左\n右与尾巴」：系统提示词不参与，中间那条消息不阻隔匹配
    const r = applyContextEdits(messages, [{ op: "replace", match: "左\n右", with: "左与右" }])
    expect(r.messages[0].content).toBe("左与右")
    expect(r.messages[1].content).toBe("系统提示词里也有 左")
    expect(r.messages[2].content).toBe("与尾巴")
  })

  test("insert 的 anchor 可跨消息定位，插在命中起点所在消息旁", () => {
    const messages = [msg("user", "上半句"), msg("assistant", "下半句")]
    const r = applyContextEdits(messages, [{ op: "insert", anchor: "上半句\n下半句", position: "before", text: "补一条背景" }])
    expect(r.messages.map((m) => m.content)).toEqual(["补一条背景", "上半句", "下半句"])
  })

  test("scope=message 跨消息命中：涉及的每一条都算候选（不重复计同一条）", () => {
    const messages = [msg("user", "头"), msg("assistant", "头与尾"), msg("user", "尾")]
    // 跨三条消息的匹配涉及 3 条消息 → 3 处候选；不传 occurrence 时按「命中不唯一」报错
    expect(() => applyContextEdits(messages, [{ op: "delete", match: "头\n头与尾\n尾", scope: "message" }])).toThrow(/命中 3 处/)
    // 指定 occurrence=2 → 删第二条（中间那条）
    const r = applyContextEdits(messages, [{ op: "delete", match: "头\n头与尾\n尾", scope: "message", occurrence: 2 }])
    expect(r.removed).toBe(1)
    expect(r.messages.map((m) => m.content)).toEqual(["头", "尾"])
  })
})

describe("applyContextEdits：一次到位（同批多操作只动一次上下文）", () => {
  test("同批多操作按起始快照定位，互不受位移影响", () => {
    const messages = [msg("user", "开头 AAA 中间 BBB 结尾"), msg("assistant", "CCC 收尾")]
    // 三个操作写在一次调用里：后两个的定位文本仍在原文位置（不因前面删了 AAA 而错位）
    const r = applyContextEdits(messages, [
      { op: "delete", match: "AAA " },
      { op: "replace", match: "BBB", with: "乙乙乙" },
      { op: "delete", match: "CCC " },
    ])
    expect(r.messages[0].content).toBe("开头 中间 乙乙乙 结尾")
    expect(r.messages[1].content).toBe("收尾")
    expect(r.changed).toBe(2)
  })

  test("定位区间重叠时靠接，不会错位或漏改", () => {
    const messages = [msg("user", "ABCDEF")]
    // 「BCD」删掉 + 「CDE」换成 X：两区间相交，按并集处理
    const r = applyContextEdits(messages, [
      { op: "delete", match: "BCD" },
      { op: "replace", match: "CDE", with: "X" },
    ])
    expect(r.messages[0].content).toBe("AXF")
  })

  test("任一操作失败：输入一字不改（不是只改前几条）", () => {
    const messages = [msg("user", "第一条 ABC"), msg("assistant", "第二条")]
    expect(() =>
      applyContextEdits(messages, [
        { op: "delete", match: "ABC" }, // 会成功
        { op: "delete", match: "这条不存在" }, // 会失败
      ]),
    ).toThrow()
    // 关键：第一个操作也不能落下任何痕迹（否则子会话路径直接改内存，报错说没改却已经改了）
    expect(messages[0].content).toBe("第一条 ABC")
    expect(messages).toHaveLength(2)
  })

  test("同批多个失败项一次性全部报出（避免多次往返、多次缓存失效）", () => {
    const messages = [msg("user", "唯一内容")]
    let err: Error | undefined
    try {
      applyContextEdits(messages, [
        { op: "delete", match: "不存在甲" },
        { op: "delete", match: "唯一内容" },
        { op: "replace", match: "不存在乙", with: "x" },
      ])
    } catch (e) {
      err = e as Error
    }
    expect(err?.message).toContain("2 个操作未能执行")
    expect(err?.message).toContain("不存在甲")
    expect(err?.message).toContain("不存在乙")
    // 失败时成功定位的那个也不执行
    expect(messages[0].content).toBe("唯一内容")
  })

  test("删除+插入+替换同批完成，只落一次盘（insert 不会因前序删除而错位）", () => {
    const messages = [msg("user", "任务：先做甲，再做乙"), msg("assistant", "中间的旧计划 待改"), msg("user", "最后一条")]
    const r = applyContextEdits(messages, [
      { op: "delete", match: "中间的旧计划 ", scope: "message" },
      { op: "replace", match: "待改", with: "已定" },
      { op: "insert", anchor: "最后一条", position: "before", text: "补充：优先级按甲先" },
    ])
    expect(r.messages.map((m) => m.content)).toEqual(["任务：先做甲，再做乙", "补充：优先级按甲先", "最后一条"])
    // 删整条消息连带把「待改」所在的那条删掉了：替换智标不因它消失而报错（原定位在起始快照上）
    expect(r.removed).toBe(1)
  })
})

describe("applyContextEdits：无效编辑不算改动", () => {
  test("替换成完全相同的文本：不记为改动（否则会派生出一个内容毫无变化的空会话）", () => {
    const messages = [msg("user", "这段保留不变，别动")]
    const r = applyContextEdits(messages, [{ op: "replace", match: "保留不变", with: "保留不变" }])
    expect(r.changed).toBe(0)
    expect(r.messages[0].content).toBe("这段保留不变，别动")
  })

  test("跨消息替换：替换文本落在起始段，被打空的那条消息随即移除（消息条数会变，这是固有语义）", () => {
    const messages = [msg("user", "甲"), msg("assistant", "乙")]
    // 全局串「甲\n乙」不变，但替换只落在起始段 → 第二条被切空后移除：模型要的就是
    // 「把这段连续文本换成这句」，跨消息落刀必然改变消息切分
    const r = applyContextEdits(messages, [{ op: "replace", match: "甲\n乙", with: "甲\n乙" }])
    expect(r.messages).toHaveLength(1)
    expect(r.messages[0].content).toBe("甲\n乙")
  })

  test("真改动照常计入（与无效编辑对照）", () => {
    const r = applyContextEdits([msg("user", "保留不变")], [{ op: "replace", match: "保留不变", with: "已变更" }])
    expect(r.changed).toBe(1)
  })
})

describe("applyContextEdits：head+tail 区间定位（长段删除不必整段抄写）", () => {
  test("删除「从 head 到 tail」的整段，中间内容不必出现在参数里", () => {
    const long = `${"数字 ".repeat(200)}` // 800 字符的假工具输出
    const messages = [msg("tool", `开头保留 ${long} 结尾保留`)]
    // 参数里只给首尾各一小段（这正是真实模型需要的：整段抄写会撞输出上限）
    const r = applyContextEdits(messages, [{ op: "delete", head: "开头保留 ", tail: " 结尾保留" }])
    // 整段（含 head/tail 自身）被切掉 → 消息正文变空 → 移除；参数里从未出现过那 800 字符
    expect(r.changed).toBeGreaterThan(0)
    expect(r.messages).toHaveLength(0)
  })

  test("区间跨消息边界同样生效", () => {
    const messages = [msg("user", "前置 起点"), msg("assistant", "中间一大段"), msg("user", "终点 后置")]
    const r = applyContextEdits(messages, [{ op: "delete", head: "起点", tail: "终点" }])
    expect(r.messages[0].content).toBe("前置 ")
    // 中间整条被覆盖 → 移除；末条只剩「 后置」
    expect(r.messages.some((m) => m.content === "中间一大段")).toBe(false)
    expect(r.messages[r.messages.length - 1].content).toBe(" 后置")
  })

  test("tail 出现在 head 之前：如实报错", () => {
    expect(() => applyContextEdits([msg("user", "终点在前 起点在后")], [{ op: "delete", head: "起点", tail: "终点" }])).toThrow(/出现在起始片段之前/)
  })

  test("head 或 tail 找不到：如实报错（区分是哪一个）", () => {
    const messages = [msg("user", "这里有起点")]
    expect(() => applyContextEdits(messages, [{ op: "delete", head: "起点", tail: "不存在的尾" }])).toThrow(/找不到结束片段/)
    expect(() => applyContextEdits(messages, [{ op: "delete", head: "没有这个头", tail: "起点" }])).toThrow(/找不到起始片段/)
  })

  test("replace 也支持区间定位（整段换成一句摘要）", () => {
    const messages = [msg("tool", "输出 一二三四五六七八九十 结束")]
    const r = applyContextEdits(messages, [{ op: "replace", head: "一二", tail: "九十", with: "【已摘要】" }])
    expect(r.messages[0].content).toBe("输出 【已摘要】 结束")
  })
})

describe("applyContextEdits：定位严格性（宁报错不猜）", () => {
  test("找不到匹配时抛错，且不做任何修改", () => {
    const messages = [msg("user", "只有这些内容")]
    expect(() => applyContextEdits(messages, [{ op: "delete", match: "不存在" }])).toThrow(/找不到/)
    expect(messages[0].content).toBe("只有这些内容")
  })

  test("命中多处默认抛错并列出候选（不猜改哪一条）", () => {
    const messages = [msg("user", "重复文本 一"), msg("assistant", "重复文本 二")]
    let err: Error | undefined
    try {
      applyContextEdits(messages, [{ op: "delete", match: "重复文本" }])
    } catch (e) {
      err = e as Error
    }
    expect(err?.message).toContain("命中 2 处")
    // 候选里两条消息都被列出来，模型据此把匹配写长或补 occurrence
    expect(err?.message).toContain("user")
    expect(err?.message).toContain("assistant")
    expect(messages[0].content).toBe("重复文本 一")
  })

  test("occurrence 越界抛错（附实际命中数）", () => {
    expect(() => applyContextEdits([msg("user", "只有一个")], [{ op: "delete", match: "一个", occurrence: 5 }])).toThrow(/超出命中数/)
  })

  test("一条消息内多次出现算多处（不是一处）", () => {
    expect(() => applyContextEdits([msg("user", "AA AA")], [{ op: "delete", match: "AA" }])).toThrow(/命中 2 处/)
  })
})

describe("SessionStore.deriveSession：派生新会话（交接）", () => {
  test("继承消息/待办/已装载子Agent，且不共享消息对象（两边各自落盘）", withStore(async (store, user) => {
    const s = await store.createSession(user, "原会话")
    await store.appendMessage(s.id, { id: "m1", role: "user", content: "历史一", createdAt: 1 } as never, user)
    const src0 = (await store.load(s.id, user))!
    src0.loadedSubAgents = ["code"]
    src0.todos = [{ id: "t1", title: "还没做完", status: "pending" }] as never
    await store.save(src0)

    const created = await store.deriveSession(s.id, user)
    expect(created.id).not.toBe(s.id)
    expect(created.messages.map((m) => m.content)).toEqual(["历史一"])
    expect(created.loadedSubAgents).toEqual(["code"])
    expect(created.todos).toHaveLength(1)
    // 不搬 usage 基线（老会话的锚点对新会话无意义）
    expect(created.ctxInputTokens).toBeUndefined()

    // 改新会话的消息不影响原会话（对象不共享）
    created.messages[0].content = "改过了"
    const src1 = (await store.load(s.id, user))!
    expect(src1.messages[0].content).toBe("历史一")
  }))

  test("可指定交接时的消息副本（编辑后的上下文进新会话，原会话一字不改）", withStore(async (store, user) => {
    const s = await store.createSession(user, "原会话")
    await store.appendMessage(s.id, { id: "m1", role: "user", content: "原始内容 AAA", createdAt: 1 } as never, user)

    // 在内存副本上编辑，再派生——原会话不应有任何改动
    const src = (await store.load(s.id, user))!
    const edited = applyContextEdits<Message>(src.messages.map((m) => ({ ...m })), [{ op: "delete", match: " AAA" }])
    const created = await store.deriveSession(s.id, user, { messages: edited.messages })

    expect(created.messages[0].content).toBe("原始内容")
    const stillSrc = (await store.load(s.id, user))!
    expect(stillSrc.messages[0].content).toBe("原始内容 AAA")
  }))

  test("缺省名带「（续）」后缀，显式名优先", withStore(async (store, user) => {
    const s = await store.createSession(user, "长任务")
    const a = await store.deriveSession(s.id, user)
    expect(a.name).toBe("长任务（续）")
    const b = await store.deriveSession(s.id, user, { name: "第二代" })
    expect(b.name).toBe("第二代")
  }))

  test("会话不存在时如实报错", withStore(async (store, user) => {
    await expect(store.deriveSession("nonexist", user)).rejects.toThrow(/session not found/)
  }))
})
