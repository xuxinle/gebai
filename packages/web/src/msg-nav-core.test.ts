/**
 * 导航段判据与段表派生（`msg-nav-core.ts`）：纯函数，无 DOM。
 *
 * 这一层是「导航列里该有哪些短横线」的唯一口径。以前同一判据有两份实现
 * （`sessions.buildMsgNav` 按消息对象判、`msg-nav.isTopUserMsg` 按 DOM class 判），
 * 两份会漂移——本文件把它们合并后的语义一条条钉住。
 */
import { describe, expect, test } from "bun:test"
import { buildNavSegs, isEngineNoteMessage, isNavMessage, isRunMessageLike, navText } from "./msg-nav-core"

const user = (id: string, content = "问题") => ({ id, role: "user", content })

describe("段判据：只认用户自己的输入", () => {
  test("普通用户输入建段", () => {
    expect(isNavMessage(user("m1"))).toBe(true)
  })

  test("助手 / 工具 / 系统消息不建段（输出由它所归属的下一条输入代表）", () => {
    for (const role of ["assistant", "tool", "system"]) {
      expect(isNavMessage({ id: "x", role, content: "…" })).toBe(false)
    }
  })

  test("引擎注入的 user 角色消息不建段（不是用户说的话）", () => {
    // 服务端把待办续做/收尾验证/任务写回/子会话合入都以 role=user + engineNote 落盘
    for (const note of ["todo", "verify", "task", "subsession", "interrupted", "context"]) {
      expect(isNavMessage({ ...user("m1"), engineNote: note })).toBe(false)
    }
  })

  test("存量数据（无 engineNote 标记、assistant 形态的提醒）按内容前缀兜底排除", () => {
    expect(isNavMessage({ id: "m1", role: "assistant", content: "【待办提醒】还有 2 项没做" })).toBe(false)
    expect(isNavMessage({ id: "m1", role: "assistant", content: "【验证提醒】确认一下" })).toBe(false)
    // 普通 assistant 正文里出现这些字样不算（只在行首）
    expect(isEngineNoteMessage({ role: "assistant", content: "关于【待办提醒】这个机制" })).toBe(false)
  })

  test("子会话执行过程消息不建段（它们不在消息流里占位置）", () => {
    expect(isNavMessage({ ...user("m1"), subSession: true })).toBe(false)
    expect(isNavMessage({ ...user("m1"), subAgent: true })).toBe(false)
    expect(isRunMessageLike({ subSession: true })).toBe(true)
    expect(isRunMessageLike({})).toBe(false)
  })

  test("没有 id 的消息不建段（段的 key 就是 id，无 id 点不动）", () => {
    expect(isNavMessage({ role: "user", content: "问题" })).toBe(false)
    expect(isNavMessage({ id: "", role: "user", content: "问题" })).toBe(false)
  })

  test("空/未定义输入不炸", () => {
    expect(isNavMessage(undefined)).toBe(false)
    expect(isNavMessage({})).toBe(false)
    expect(isNavMessage({ id: "m1", role: "user", content: undefined })).toBe(true)
  })
})

describe("段表派生：顺序、去重、幂等", () => {
  test("按清单顺序取用户输入，跳过不该建段的", () => {
    const segs = buildNavSegs([
      user("u1", "第一个问题"),
      { id: "a1", role: "assistant", content: "回答" },
      { id: "e1", role: "user", content: "引擎提示", engineNote: "todo" },
      { id: "t1", role: "tool", content: "→ grep" },
      user("u2", "第二个问题"),
    ])
    expect(segs.map((s) => s.key)).toEqual(["u1", "u2"])
    expect(segs.map((s) => s.text)).toEqual(["第一个问题", "第二个问题"])
  })

  test("同一条消息重复登记只留一段（回显/合批可能重复）", () => {
    expect(buildNavSegs([user("u1"), user("u1"), user("u2")]).map((s) => s.key)).toEqual(["u1", "u2"])
  })

  test("幂等：同一份清单反复派生结果完全相同（可安全地全量重建）", () => {
    const msgs = [user("u1"), user("u2"), user("u3")]
    expect(buildNavSegs(msgs)).toEqual(buildNavSegs(msgs))
  })

  test("空清单 → 空段表", () => {
    expect(buildNavSegs([])).toEqual([])
    expect(buildNavSegs(null)).toEqual([])
    expect(buildNavSegs(undefined)).toEqual([])
  })

  test("运行期新增的消息追加进清单后，段表跟着多一段（切回会话不再丢段的核心）", () => {
    const history = [user("u1"), user("u2")]
    expect(buildNavSegs(history)).toHaveLength(2)
    // 追加一条运行期新增（发送上屏）——这正是 `pane.navMsgs` 承载的东西
    expect(buildNavSegs([...history, user("u3")])).toHaveLength(3)
  })
})

describe("段文本：单行预览", () => {
  test("压平换行与 markdown 记号", () => {
    expect(navText("## 标题\n\n**粗体** 与 `代码`")).toBe("标题 粗体 与 代码")
  })

  test("代码围栏整体折叠掉（否则段气泡里全是代码）", () => {
    expect(navText("看这个：\n```js\nconst a = 1\n```\n就这样")).toBe("看这个： 就这样")
  })

  test("链接只留文字", () => {
    expect(navText("参见 [设计文档](https://example.com/a.md) 第三章")).toBe("参见 设计文档 第三章")
  })

  test("空内容给占位（否则气泡是空白方块）", () => {
    expect(navText("   ")).toBe("（无内容）")
    expect(navText("```js\nx\n```")).toBe("（无内容）")
  })

  test("超长截断并带省略号", () => {
    const s = navText("啊".repeat(100))
    expect(s.length).toBe(61) // 60 + 省略号
    expect(s.endsWith("…")).toBe(true)
  })
})
