import { describe, expect, test } from "bun:test"
import {
  EMBED_COMMANDS,
  EMBED_EVENT_PREFIXES,
  EMBED_MSG,
  HOST_MSG,
  embedChromeAttrs,
  isOriginAllowed,
  normalizeOrigin,
  parseCommandMessage,
  parseEmbedOptions,
  parseHostResultMessage,
  shouldForwardEvent,
} from "./embed-core"

describe("parseEmbedOptions（URL 参数 → 嵌入选项）", () => {
  test("无参数：不启用嵌入、标题栏与侧栏都保留", () => {
    expect(parseEmbedOptions("")).toEqual({ enabled: false, header: true, sidebar: true, compact: true, allowedOrigins: [], originsExplicit: false })
  })

  test("简略模式默认开（嵌入窗口通常不宽，工具卡与推理是噪声）", () => {
    expect(parseEmbedOptions("?gb_embed=1").compact).toBe(true)
    expect(parseEmbedOptions("?").compact).toBe(true)
  })

  test("gb_compact=full/off 显式关简略模式；on/1 保持开", () => {
    for (const v of ["full", "off", "0", "false", "none"]) {
      expect(parseEmbedOptions(`?gb_embed=1&gb_compact=${v}`).compact).toBe(false)
    }
    for (const v of ["on", "1", "true"]) {
      expect(parseEmbedOptions(`?gb_embed=1&gb_compact=${v}`).compact).toBe(true)
    }
  })

  test("gb_embed=1 即启用，且默认隐藏标题栏（宿主页面自带标题）", () => {
    const o = parseEmbedOptions("?gb_embed=1")
    expect(o.enabled).toBe(true)
    expect(o.header).toBe(false)
    expect(o.sidebar).toBe(true)
  })

  test("显式 gb_chrome=full 保留标题栏（宿主想用歌白自己的标题栏）", () => {
    expect(parseEmbedOptions("?gb_embed=1&gb_chrome=full").header).toBe(true)
  })

  test("给了外观参数即视为嵌入（宿主拼链接不必再记 gb_embed）", () => {
    expect(parseEmbedOptions("?gb_chrome=none").enabled).toBe(true)
    expect(parseEmbedOptions("?gb_sidebar=none").enabled).toBe(true)
    expect(parseEmbedOptions("?gb_embed_origin=https://a.example").enabled).toBe(true)
  })

  test("关闭语义：none/0/off/false/hidden 一律按关闭处理", () => {
    for (const v of ["none", "0", "off", "false", "hidden", " NONE "]) {
      expect(parseEmbedOptions(`?gb_embed=${v}`).enabled).toBe(false)
    }
  })

  test("侧栏：缺省保留，gb_sidebar=none 收起", () => {
    expect(parseEmbedOptions("?gb_embed=1&gb_sidebar=none").sidebar).toBe(false)
    expect(parseEmbedOptions("?gb_embed=1&gb_sidebar=full").sidebar).toBe(true)
  })

  test("来源白名单：逗号分隔、归一为 URL.origin、去重、非法值丢弃", () => {
    const o = parseEmbedOptions("?gb_embed=1&gb_embed_origin=https://a.example/x,https://a.example,http://b.example:8080,not-a-url")
    expect(o.originsExplicit).toBe(true)
    expect(o.allowedOrigins).toEqual(["https://a.example", "http://b.example:8080"])
  })

  test("`*` 原样保留（显式放开任意来源）", () => {
    const o = parseEmbedOptions("?gb_embed=1&gb_embed_origin=*")
    expect(o.allowedOrigins).toEqual(["*"])
    expect(o.originsExplicit).toBe(true)
  })

  test("来源参数为空串等于没给（缺省只认同源，而不是放开）", () => {
    const o = parseEmbedOptions("?gb_embed=1&gb_embed_origin=%20")
    expect(o.originsExplicit).toBe(false)
    expect(o.allowedOrigins).toEqual([])
  })
})

describe("normalizeOrigin", () => {
  test("带路径/大写 scheme 都归一到 origin", () => {
    expect(normalizeOrigin("https://A.example.com/path?q=1")).toBe("https://a.example.com")
    expect(normalizeOrigin("http://127.0.0.1:3000")).toBe("http://127.0.0.1:3000")
  })
  test("空值/非法值返回 null，`*` 单独放行", () => {
    expect(normalizeOrigin("")).toBeNull()
    expect(normalizeOrigin("   ")).toBeNull()
    expect(normalizeOrigin("nope")).toBeNull()
    expect(normalizeOrigin("*")).toBe("*")
  })
})

describe("isOriginAllowed（安全边界：缺省只认同源父页面）", () => {
  const base = { allowedOrigins: [] as string[], originsExplicit: false }

  test("未声明来源：只认同源", () => {
    expect(isOriginAllowed("http://localhost:3000", base, "http://localhost:3000")).toBe(true)
    expect(isOriginAllowed("https://evil.example", base, "http://localhost:3000")).toBe(false)
  })

  test("声明了来源：白名单内放行、名单外拒绝（含同源也要在名单里）", () => {
    const opts = { allowedOrigins: ["https://host.example"], originsExplicit: true }
    expect(isOriginAllowed("https://host.example", opts, "http://localhost:3000")).toBe(true)
    expect(isOriginAllowed("http://localhost:3000", opts, "http://localhost:3000")).toBe(false)
    expect(isOriginAllowed("https://other.example", opts, "http://localhost:3000")).toBe(false)
  })

  test("`*` 显式放开任意来源", () => {
    const opts = { allowedOrigins: ["*"], originsExplicit: true }
    expect(isOriginAllowed("https://anything.example", opts, "http://localhost:3000")).toBe(true)
  })
})

describe("parseCommandMessage（宿主命令帧）", () => {
  test("合法帧解析出 id/cmd/args", () => {
    expect(parseCommandMessage({ type: HOST_MSG.command, id: "r1", cmd: "prompt", args: { text: "hi" } })).toEqual({ id: "r1", cmd: "prompt", args: { text: "hi" } })
  })

  test("args 缺省为空对象；非对象 args 归一为空（不猜语义）", () => {
    expect(parseCommandMessage({ type: HOST_MSG.command, id: "r1", cmd: "stop" })?.args).toEqual({})
    expect(parseCommandMessage({ type: HOST_MSG.command, id: "r1", cmd: "stop", args: [1, 2] })?.args).toEqual({})
  })

  test("非命令帧、缺 id/cmd、类型不符一律 null", () => {
    expect(parseCommandMessage(null)).toBeNull()
    expect(parseCommandMessage("x")).toBeNull()
    expect(parseCommandMessage({ type: "gebai:reply", id: "r1", cmd: "prompt" })).toBeNull()
    expect(parseCommandMessage({ type: HOST_MSG.command, id: "", cmd: "prompt" })).toBeNull()
    expect(parseCommandMessage({ type: HOST_MSG.command, id: "r1", cmd: "  " })).toBeNull()
  })
})

describe("parseHostResultMessage（宿主工具结果回传帧）", () => {
  test("解析 ok/output/data/error", () => {
    expect(parseHostResultMessage({ type: HOST_MSG.hostResult, id: "c1", ok: true, output: "done", data: { n: 1 } })).toEqual({
      id: "c1",
      ok: true,
      output: "done",
      data: { n: 1 },
    })
  })

  test("ok 非 true 一律按失败（避免字符串 \"1\" 之类被误当成功）", () => {
    expect(parseHostResultMessage({ type: HOST_MSG.hostResult, id: "c1", ok: "yes" })?.ok).toBe(false)
  })

  test("缺 id 或类型不符返回 null", () => {
    expect(parseHostResultMessage({ type: HOST_MSG.hostResult, ok: true })).toBeNull()
    expect(parseHostResultMessage({ type: "gebai:command", id: "c1" })).toBeNull()
  })
})

describe("事件转发范围", () => {
  test("任务生命周期、消息、交互请求与通知都转发", () => {
    for (const t of ["event.task.start", "event.task.done", "event.user.message", "event.message.done", "event.approval.request", "event.choice.request", "event.env.request", "event.interaction.settled", "event.notice"]) {
      expect(shouldForwardEvent(t)).toBe(true)
    }
  })

  test("流式增量与内部遥测不转发（宿主按需自己拉，不做逐字转发）", () => {
    for (const t of ["event.message.delta", "event.message.reasoning", "event.session.tps", "event.tool.call", "event.tool.result", "event.todo.update"]) {
      expect(shouldForwardEvent(t)).toBe(false)
    }
  })

  test("前缀项按前缀匹配，精确项不吞同前缀的更长类型", () => {
    expect(EMBED_EVENT_PREFIXES).toContain("event.task.")
    // event.user.message 是精确项：event.user.messageX 不该命中
    expect(shouldForwardEvent("event.user.messageX")).toBe(false)
  })
})

describe("embedChromeAttrs（外观落位）", () => {
  test("未嵌入：不写任何属性（普通整页使用零改变）", () => {
    expect(embedChromeAttrs({ enabled: false, header: false, sidebar: false })).toEqual({ header: null, sidebar: null })
  })

  test("嵌入且都保留：同样不写属性（保持默认布局）", () => {
    expect(embedChromeAttrs({ enabled: true, header: true, sidebar: true })).toEqual({ header: null, sidebar: null })
  })

  test("隐藏标题栏/侧栏写 none", () => {
    expect(embedChromeAttrs({ enabled: true, header: false, sidebar: true })).toEqual({ header: "none", sidebar: null })
    expect(embedChromeAttrs({ enabled: true, header: true, sidebar: false })).toEqual({ header: null, sidebar: "none" })
  })
})

describe("契约常量", () => {
  test("命令清单与消息类型稳定（宿主按名调用/按名监听）", () => {
    expect(EMBED_COMMANDS).toContain("prompt")
    expect(EMBED_COMMANDS).toContain("stop")
    expect(EMBED_COMMANDS).toContain("approval.decide")
    expect(EMBED_COMMANDS).toContain("agent.register")
    expect(EMBED_MSG.ready).toBe("gebai:ready")
    expect(EMBED_MSG.hostCall).toBe("gebai:host-call")
    expect(HOST_MSG.command).toBe("gebai:command")
    expect(HOST_MSG.hostResult).toBe("gebai:host-result")
  })
})
