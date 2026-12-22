import { afterAll, afterEach, describe, expect, test } from "bun:test"
import {
  applyCompactMode,
  bindCompactToggle,
  CONTENT_TOOLS,
  getCompactModeSetting,
  globalCompactDefault,
  initCompactMode,
  isCompactHiddenMessage,
  isCompactMode,
  isCompactVisibleMessage,
  isContentTool,
  isInteractionRecord,
  setCompactModeSetting,
  stripThinkBlocks,
  syncCompactToggle,
} from "./compact-mode"

/**
 * bun test 无 DOM：本模块只碰三个全局——`window`（读注入默认 + 绑 storage）、`document.documentElement`
 * （写 data 标记）、`document.dispatchEvent`（派发变更事件）。基线（scripts/test-preload.ts）已提供
 * 这三者（window === globalThis、documentElement 为带 dataset 的元素桩），此处**只临时补缺的成员并
 * 用完还原**，不整体替换 window/document——替换而不还原会把全局变成变量，同进程后续测试文件读到
 * 别人的桩，表现为「单文件全过、合并跑必失败」。
 */
const g = globalThis as Record<string, unknown>
// 包内跑（bunfig.toml 的 preload）时基线已备好 document.documentElement；跨包/根目录跑不加载
// preload——这里自补最小缺件（dataset 容器），不依赖调用方的环境。
const doc = (g.document ??= {}) as Record<string, unknown>
doc.documentElement ??= { dataset: {} }
const root = doc.documentElement as Record<string, unknown>
root.dataset ??= {}
const dataset = root.dataset as Record<string, string>
// 跨包跑时 document 可能是别人的最小档（无 dispatchEvent）：只在缺失时补一个 no-op（收尾还原）
const hadDispatch = typeof doc.dispatchEvent === "function"
if (!hadDispatch) doc.dispatchEvent = () => true
/** getElementById / addEventListener 同理（轮盘开关用例要用；缺则补，收尾删除）。 */
const hadGetElementById = typeof doc.getElementById === "function"
if (!hadGetElementById) doc.getElementById = () => null
const hadAddEventListener = typeof doc.addEventListener === "function"
if (!hadAddEventListener) doc.addEventListener = () => {}
const prevDispatch = doc.dispatchEvent
const prevAddEventListener = g.addEventListener
const prevRemoveEventListener = g.removeEventListener
/** localStorage 兼容：包内跑由 preload 提供；跨包/根目录跑不自带——缺就补一个内存版并在收尾删除
 *  （只在缺失时补，不覆盖环境已有的实现）。 */
const hadLocalStorage = "localStorage" in g
function memoryStorage(): Storage {
  const map = new Map<string, string>()
  return {
    getItem: (k: string) => map.get(k) ?? null,
    setItem: (k: string, v: string) => void map.set(k, String(v)),
    removeItem: (k: string) => void map.delete(k),
    clear: () => map.clear(),
    key: (i: number) => [...map.keys()][i] ?? null,
    get length() {
      return map.size
    },
  } as Storage
}
if (!hadLocalStorage) g.localStorage = memoryStorage()
/** window 同理：模块读注入默认与绑 storage 都经它。浏览器与包内 preload 下都是 globalThis；
 *  跨包跑时可能不存在，缺则指向 globalThis（收尾删除）。 */
const hadWindow = "window" in g
if (!hadWindow || !g.window) g.window = g
/** 基线 window === globalThis：注入默认直接挂在这个对象上，测完删掉。 */
const injectedKey = "__GEBAI_UI_COMPACT__"
const prevInjected = g[injectedKey]

afterAll(() => {
  doc.dispatchEvent = prevDispatch
  g.addEventListener = prevAddEventListener
  g.removeEventListener = prevRemoveEventListener
  if (prevInjected === undefined) delete g[injectedKey]
  else g[injectedKey] = prevInjected
  // 只删自己补的那份（环境本来就有则不动）
  if (!hadLocalStorage) delete g.localStorage
  if (!hadWindow) delete g.window
  if (!hadDispatch) delete doc.dispatchEvent
})

afterEach(() => {
  // 每个用例只清「状态」：存储、注入默认、根元素标记、事件回调
  ;(g.localStorage as Storage).removeItem("gebai.ui.compact")
  delete g[injectedKey]
  for (const k of Object.keys(dataset)) delete dataset[k]
  doc.dispatchEvent = prevDispatch
  g.addEventListener = prevAddEventListener
  // 注意：**不删** getElementById / addEventListener——那是基线提供的基础设施，
  // 删了后续用例（含本文件后面的 bindCompactToggle 调用）会「不是函数」。
  // 用例内的临时覆盖各自在 finally 里还原。
})

describe("compact-mode 设置优先级（用户显式 > 服务端全局默认 > 关闭）", () => {
  test("默认关闭：无存储、无注入", () => {
    expect(globalCompactDefault()).toBe(false)
    expect(getCompactModeSetting()).toBe("off")
    expect(isCompactMode()).toBe(false)
  })

  test("服务端全局默认开启（window.__GEBAI_UI_COMPACT__ === true）", () => {
    g[injectedKey] = true
    expect(globalCompactDefault()).toBe(true)
    expect(getCompactModeSetting()).toBe("on")
    // 非布尔 true 的注入值一律视为关闭（口径收紧：字符串 "true" / 1 都不认，避免误开）
    g[injectedKey] = "true"
    expect(globalCompactDefault()).toBe(false)
    g[injectedKey] = 1
    expect(globalCompactDefault()).toBe(false)
  })

  test("用户显式选择压过服务端默认（off 也能压过注入的 on）", () => {
    g[injectedKey] = true
    setCompactModeSetting("off")
    expect(getCompactModeSetting()).toBe("off")
    expect(isCompactMode()).toBe(false)
    setCompactModeSetting("on")
    expect(getCompactModeSetting()).toBe("on")
    // 非法存储值忽略，回落到全局默认
    ;(g.localStorage as Storage).setItem("gebai.ui.compact", "bogus")
    expect(getCompactModeSetting()).toBe("on")
  })

  test("applyCompactMode 写根元素标记；值变化才派发事件（幂等不刷事件）", () => {
    const events: unknown[] = []
    doc.dispatchEvent = (ev: unknown) => {
      events.push(ev)
      return true
    }
    setCompactModeSetting("on")
    expect(dataset.compactMode).toBe("on")
    expect(events.length).toBe(1)
    // 再次应用同一值：标记未变，不重复派发
    applyCompactMode()
    expect(events.length).toBe(1)
    setCompactModeSetting("off")
    expect(dataset.compactMode).toBeUndefined()
    expect(events.length).toBe(2)
  })

  test("initCompactMode 应用当前设置并绑定跨标签页 storage 同步（只认本模块的键）", () => {
    const listeners: Array<(e: unknown) => void> = []
    g.addEventListener = (_t: string, cb: (e: unknown) => void) => void listeners.push(cb)
    initCompactMode()
    expect(dataset.compactMode).toBeUndefined()
    expect(listeners.length).toBe(1) // storage 监听绑一次
    // 另一个标签改了存储：storage 事件到达后重新应用
    ;(g.localStorage as Storage).setItem("gebai.ui.compact", "on")
    listeners[0]!({ key: "gebai.ui.compact" })
    expect(dataset.compactMode).toBe("on")
    // 无关键不触发
    setCompactModeSetting("off")
    listeners[0]!({ key: "gebai.ui.theme" })
    expect(dataset.compactMode).toBeUndefined()
  })
})

describe("compact-mode 内容展示型工具（简略模式下必须保留）", () => {  test("show 不隐藏：它的产出就是给用户看的图表/图片", () => {
    expect(isCompactHiddenMessage({ role: "tool", name: "show" })).toBe(false)
    expect(isContentTool("show")).toBe(true)
    // 带子Agent 命名空间前缀也能认（末段匹配）
    expect(isContentTool("some_agent_show")).toBe(true)
    expect(isCompactHiddenMessage({ role: "tool", name: "some_agent_show" })).toBe(false)
  })

  test("即使工具元数据未到位（blockOnly=false），show 仍保留——不依赖运行时拉取", () => {
    // 元数据拉取失败/旧服务端时 isBlockOnly 返回 false；此时 show 必须仍可见
    expect(isCompactHiddenMessage({ role: "tool", name: "show" }, false)).toBe(false)
  })

  test("声明了内容块的工具（blockOnly=true）同样保留：子Agent 的展示类工具不会丢", () => {
    expect(isCompactHiddenMessage({ role: "tool", name: "vendor_render" }, true)).toBe(false)
    // 同名的执行过程工具（未被声明为 block）仍然折叠
    expect(isCompactHiddenMessage({ role: "tool", name: "vendor_render" }, false)).toBe(true)
  })

  test("执行过程类工具仍折叠（read/write/sh/grep/todo…）", () => {
    for (const n of ["read", "write", "edit", "sh", "grep", "todo", "code_read", "bg_task", "subsession_run"]) {
      expect(isCompactHiddenMessage({ role: "tool", name: n })).toBe(true)
    }
  })

  test("历史可见性：show 有内容块时留下（否则切回完整模式后也找不回来）", () => {
    expect(isCompactVisibleMessage({ role: "tool", name: "show", content: "已渲染", blocks: [{ type: "image" }] })).toBe(true)
    expect(isCompactVisibleMessage({ role: "tool", name: "read", content: "ok", blocks: [{ type: "file" }] })).toBe(false)
    expect(isCompactVisibleMessage({ role: "tool", name: "vendor_render", blocks: [{ type: "diagram" }] }, true)).toBe(true)
  })

  test("ask 的两种记录卡（选项询问 / 计划审批）都保留——用户自己的决策", () => {
    // 选项询问记录卡
    expect(isCompactHiddenMessage({ role: "tool", name: "ask" })).toBe(false)
    expect(isCompactVisibleMessage({ role: "tool", name: "ask", content: "已选择：A" })).toBe(true)
    // 计划审批记录卡（同一工具名，不同参数分支）
    expect(isCompactVisibleMessage({ role: "tool", name: "ask", content: "已批准" })).toBe(true)
    // 子Agent 命名空间前缀同样识别
    expect(isCompactHiddenMessage({ role: "tool", name: "some_agent_ask" })).toBe(false)
    expect(isInteractionRecord("some_agent_ask")).toBe(true)
  })

  test("内容展示型工具的完整集合：漏掉任一都会让用户丢内容或丢决策记录", () => {
    for (const n of CONTENT_TOOLS) expect(isCompactHiddenMessage({ role: "tool", name: n })).toBe(false)
    expect([...CONTENT_TOOLS].sort()).toEqual(["ask", "show"])
  })
})

describe("compact-mode 消息可见性判据", () => {
  test("工具消息隐藏（含子Agent 命名空间前缀），交互记录卡保留", () => {
    expect(isCompactHiddenMessage({ role: "tool", name: "write" })).toBe(true)
    expect(isCompactHiddenMessage({ role: "tool", name: "code_read" })).toBe(true)
    expect(isCompactHiddenMessage({ role: "tool", name: "ask" })).toBe(false)
    expect(isInteractionRecord("code_ask")).toBe(true)
    expect(isInteractionRecord("write")).toBe(false)
    expect(isInteractionRecord(undefined)).toBe(false)
  })

  test("子Agent 装载提示与旧版子会话过程消息隐藏", () => {
    expect(isCompactHiddenMessage({ role: "system", loadedAgent: "code" })).toBe(true)
    expect(isCompactHiddenMessage({ role: "assistant", subSession: true })).toBe(true)
    expect(isCompactHiddenMessage({ role: "tool", subAgent: true })).toBe(true)
  })

  test("用户消息 / 助手正文 / 引擎提示 / 压缩通知都保留", () => {
    expect(isCompactHiddenMessage({ role: "user", content: "你好" })).toBe(false)
    expect(isCompactHiddenMessage({ role: "assistant", content: "回答" })).toBe(false)
    expect(isCompactHiddenMessage({ role: "user", content: "【验证提醒】", engineNote: "verify" })).toBe(false)
    expect(isCompactHiddenMessage({ role: "system", compacted: true, content: "摘要" })).toBe(false)
  })

  test("历史可见性：隐藏项剔除、空正文剔除；承载子会话登记载荷的消息必须留下", () => {
    expect(isCompactVisibleMessage({ role: "user", content: "问题" })).toBe(true)
    expect(isCompactVisibleMessage({ role: "assistant", content: "" })).toBe(false)
    // 只有推理、没有正文：简略模式下没有可看的内容
    expect(isCompactVisibleMessage({ role: "assistant", content: "", reasoning: "思考中" })).toBe(false)
    expect(isCompactVisibleMessage({ role: "tool", name: "write", content: "ok" })).toBe(false)
    // 子会话登记载荷：消息流里不上屏，但必须留在块表里让观察面板能重建记录
    expect(isCompactVisibleMessage({ role: "assistant", subSession: true, content: "" })).toBe(true)
    expect(isCompactVisibleMessage({ role: "tool", name: "subsession_run", content: "", subSessionArchive: {} })).toBe(true)
    expect(isCompactVisibleMessage({ role: "user", content: "报告", subSessionMerged: {} })).toBe(true)
  })
})

describe("标题栏轮盘开关（#compact-toggle：随手切 + 状态同步）", () => {
  /** 最小按钮桩：只需 classList / dataset / onclick。 */
  interface BtnStub {
    dataset: Record<string, string>
    classList: { toggle(c: string, on?: boolean): void; contains(c: string): boolean; add(c: string): void; remove(c: string): void }
    onclick: (() => void) | null
  }
  function makeBtn(): BtnStub {
    const classes = new Set<string>()
    return {
      dataset: {},
      classList: {
        toggle: (c: string, on?: boolean) => {
          const want = on ?? !classes.has(c)
          if (want) classes.add(c)
          else classes.delete(c)
        },
        contains: (c: string) => classes.has(c),
        add: (c: string) => void classes.add(c),
        remove: (c: string) => void classes.delete(c),
      },
      onclick: null,
    }
  }

  /** 临时把 document.getElementById 指向给定按钮（其余 id 返回 null）；用完还原。 */
  function withButton<T>(btn: BtnStub | null, fn: () => T): T {
    const prev = doc.getElementById
    doc.getElementById = (id: string) => (id === "compact-toggle" ? btn : null)
    try {
      return fn()
    } finally {
      doc.getElementById = prev
    }
  }

  test("syncCompactToggle：开启态打 .active 并给「已开启」提示，关闭态反之", () => {
    const btn = makeBtn()
    withButton(btn, () => {
      setCompactModeSetting("on")
      syncCompactToggle()
      expect(btn.classList.contains("active")).toBe(true)
      expect(String(btn.dataset.tip)).toContain("已开启")

      setCompactModeSetting("off")
      syncCompactToggle()
      expect(btn.classList.contains("active")).toBe(false)
      expect(String(btn.dataset.tip)).toContain("折叠工具调用")
    })
  })

  test("点击即切：一次落盘 on、再一次落盘 off（设置面板那边走同一入口）", () => {
    const btn = makeBtn()
    withButton(btn, () => {
      bindCompactToggle()
      const click = btn.onclick as (() => void) | null
      expect(typeof click).toBe("function")

      click!()
      expect(getCompactModeSetting()).toBe("on")
      expect((g.localStorage as Storage).getItem("gebai.ui.compact")).toBe("on")
      expect(dataset.compactMode).toBe("on")
      expect(btn.classList.contains("active")).toBe(true)

      click!()
      expect(getCompactModeSetting()).toBe("off")
      // 显式关闭也落盘（能压过服务端注入的默认开启）
      expect((g.localStorage as Storage).getItem("gebai.ui.compact")).toBe("off")
      expect(dataset.compactMode).toBeUndefined()
    })
  })

  test("外部改值（设置面板/另一标签）后按钮态跟随：订阅变更事件，幂等无副作用", () => {
    const btn = makeBtn()
    const listeners: Array<(e: unknown) => void> = []
    const prevAdd = doc.addEventListener
    doc.addEventListener = (_t: string, cb: (e: unknown) => void) => void listeners.push(cb)
    try {
      withButton(btn, () => {
        bindCompactToggle()
        // 订阅了两条：按钮态同步 + 模式变更钩子（供状态气泡等订阅方）。
        // 取**第一条**（按钮态）——调用它才能观察按钮跟着变。
        const onChange = listeners[0]
        expect(typeof onChange).toBe("function")
        // 设置面板把值改了（同一 set 入口）→ 变更事件 → 按钮态刷新
        setCompactModeSetting("on")
        // 所有订阅者都要收到（真实事件会全部派发，这里模拟同一语义）
        for (const cb of listeners) cb({})
        expect(btn.classList.contains("active")).toBe(true)
        setCompactModeSetting("off")
        for (const cb of listeners) cb({})
        expect(btn.classList.contains("active")).toBe(false)
      })
    } finally {
      // 还原成原来的那一份（不能无条件 delete：基线提供的 addEventListener 删掉后，
      // 后续用例再订阅就炸）
      doc.addEventListener = prevAdd
    }
  })

  test("缺按钮元素（文件工作台等不渲染轮盘的页面）时静默跳过，不抛错", () => {
    withButton(null, () => {
      expect(() => bindCompactToggle()).not.toThrow()
      expect(() => syncCompactToggle()).not.toThrow()
    })
  })
})

describe("stripThinkBlocks：内嵌推理片段剔除", () => {
  test("成对标签整段剔除，其余正文保留", () => {
    expect(stripThinkBlocks("<think>思考</think>正式回答")).toBe("正式回答")
    expect(stripThinkBlocks("前文<think>思考</think>后文")).toBe("前文后文")
    expect(stripThinkBlocks("<think>a</think><think>b</think>答")).toBe("答")
  })

  test("无标签原样返回（含空串）", () => {
    expect(stripThinkBlocks("普通正文")).toBe("普通正文")
    expect(stripThinkBlocks("")).toBe("")
  })

  test("流式未闭合的 <think>：从它起整段丢掉（推理内容不闪出来）", () => {
    expect(stripThinkBlocks("正文<think>还在思考")).toBe("正文")
    expect(stripThinkBlocks("<think>只有推理没写完")).toBe("")
  })
})
