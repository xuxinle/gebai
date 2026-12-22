import type { ToolContext, ToolResult, ToolSet } from "@gebai/sdk"
import { artifactBlocks, truncate } from "@gebai/sdk/node"
import type { ToolSchema } from "@gebai/sdk"
import { isAbsolute, join, normalize, sep } from "node:path"
import { existsSync, readFileSync, statSync } from "node:fs"
import { createLazyBridge, withSessionLock, type BridgeLike } from "../../core/browser/bridge"

/**
 * playwright 子Agent 工具集：浏览器自动化（打开页面/读取内容/截图/交互/JS 执行）。
 *
 * 桥接基建（node driver.mjs 子进程 JSON-RPC、playwright 模块/channel 解析、惰性共享单例、
 * 会话串行化）在 core/browser/bridge.ts——平台级底座，playwright/reverse_site 子Agent 与
 * 透明浏览器代理（core/browser/fetch-proxy.ts）共用同一桥接进程与浏览器会话。
 * Windows 默认驱动系统自带 Edge（channel=msedge，免下载浏览器），GEBAI_PLAYWRIGHT_CHANNEL 覆写。
 *
 * 服务端部署（sandboxed）可用：浏览器是隔离环境，与 desktop（操控宿主机桌面）不同；
 * 但导航/交互/JS 执行类操作默认需审批，防 SSRF 与任意脚本滥用。
 */

function schema(properties: Record<string, unknown>, required: string[] = []): ToolSchema {
  return { type: "object", properties, required }
}

function num(v: unknown, dflt: number): number {
  const n = Number(v)
  return Number.isFinite(n) && n > 0 ? n : dflt
}

/* ---------------- 内置静态文件服务器（B1：本地 HTML 免手工起服务） ---------------- */

/** 已启动的静态服务器（按根目录复用）。 */
const staticServers = new Map<string, { url: string; stop: () => void }>()

function serveMime(p: string): string {
  const ext = p.split(".").pop()?.toLowerCase() ?? ""
  const map: Record<string, string> = {
    html: "text/html; charset=utf-8", htm: "text/html; charset=utf-8", js: "text/javascript; charset=utf-8",
    mjs: "text/javascript; charset=utf-8", css: "text/css; charset=utf-8", json: "application/json; charset=utf-8",
    png: "image/png", jpg: "image/jpeg", jpeg: "image/jpeg", gif: "image/gif", svg: "image/svg+xml",
    webp: "image/webp", ico: "image/x-icon", txt: "text/plain; charset=utf-8", md: "text/markdown; charset=utf-8",
    pdf: "application/pdf", wasm: "application/wasm", woff: "font/woff", woff2: "font/woff2", ttf: "font/ttf",
  }
  return map[ext] ?? "application/octet-stream"
}

/* ---------------- 工具集 ---------------- */

export function createPlaywrightTools(deps: { bridge?: BridgeLike } = {}): ToolSet {
  const bridge: BridgeLike = deps.bridge ?? createLazyBridge()
  const request = (sessionId: string, op: string, args: Record<string, unknown>): Promise<unknown> =>
    withSessionLock(sessionId, () => bridge.request(op, { sessionId, ...args }))

  /** 会话锁内执行并统一错误文案。 */
  const run = async (
    ctx: ToolContext,
    op: string,
    args: Record<string, unknown>,
    describe: string
  ): Promise<ToolResult> => {
    try {
      await request(ctx.sessionId, op, args)
      return { output: describe }
    } catch (err) {
      return { output: `操作失败: ${err instanceof Error ? err.message : String(err)}` }
    }
  }

  const tools: ToolSet = {
    open: {
      name: "open",
      label: "打开页面中",
      description:
        "打开 URL（http/https 或 file:// 本地文件），返回页面标题与最终地址。会话内首次调用自动启动无头浏览器；后续调用复用当前页面。waitUntil 可选择加载完成条件（默认 load）。本地 HTML 文件可用 file:// 直接打开，或先用 serve_dir 起静态服务器。",
      card: { titleParams: ["url"], args: "none" },
      parameters: schema(
        {
          url: { type: "string", description: "要打开的 http(s) 或 file:// 地址" },
          wait_until: { type: "string", description: "等待加载完成的条件：load/domcontentloaded/networkidle/commit（默认 load）" },
          timeout: { type: "number", description: "超时毫秒（默认 30000，上限 120000）" },
        },
        ["url"]
      ),
      async execute(args, ctx) {
        try {
          const r = await request(ctx.sessionId, "open", {
            url: String(args.url ?? "").trim(),
            waitUntil: String(args.wait_until ?? "load"),
            timeout: num(args.timeout, 30_000),
          })
          const info = r as { url: string; title: string }
          return { output: `已打开: ${info.url}\n标题: ${info.title || "(无标题)"}` }
        } catch (err) {
          return {
            output: `打开失败: ${err instanceof Error ? err.message : String(err)}（本地文件用 file:// 绝对路径；域名解析/连接失败时换可达地址重试）`,
          }
        }
      },
    },

    content: {
      name: "content",
      label: "读取页面中",
      description:
        "读取当前页面（或指定元素）的内容。mode 选择 text（可见文本，省 token）/ html（DOM 结构）/ both（默认 text）；selector 省略则作用于整个页面。内容较大时自动截断保存，可用 read 读取全文。文本与结构另以结构化 data 给出（`data.text` / `data.html`，供 js 编排取用；超长截断时不再附 data）。",
      parameters: schema({
        mode: { type: "string", description: "text（可见文本，省 token）/ html（DOM 结构）/ both（默认 text）" },
        selector: { type: "string", description: "可选：CSS 选择器，读取指定元素" },
        index: { type: "number", description: "可选：标签页序号（默认当前页）" },
      }),
      outputSchema: schema({
        mode: { type: "string", description: "本次读取模式：text / html / both" },
        selector: { type: "string", description: "限定的 CSS 选择器（整页读取时省略）" },
        html: { type: "string", description: "DOM 结构（mode 含 html 时）" },
        text: { type: "string", description: "可见文本（mode 含 text 时）" },
      }),
      async execute(args, ctx) {
        const mode = String(args.mode ?? "text")
        if (!["text", "html", "both"].includes(mode)) return { output: `mode 必须是 text/html/both: ${mode}` }
        const r = (await request(ctx.sessionId, "content", {
          mode,
          selector: args.selector === undefined ? "" : String(args.selector),
          index: args.index,
        })) as { html?: string; text?: string }
        const out = [r.html ? `【HTML】\n${r.html}` : "", r.text ? `【文本】\n${r.text}` : ""].filter(Boolean).join("\n\n")
        if (!out) return { output: "(无内容)" }
        const res = await truncate(out, "playwright_content", ctx)
        // 结构化输出（DESIGN「工具双输出」）：编排要的是"文本/结构"这两项本身，而不是拼接好的展示文本。
        // 超长转文件时不附 data（那是给人读的长文；编排需要时应先用 selector 收窄）。
        if (res.truncated) return res
        const selector = args.selector === undefined ? "" : String(args.selector)
        return { ...res, data: { mode, ...(selector ? { selector } : {}), ...(r.html ? { html: r.html } : {}), ...(r.text ? { text: r.text } : {}) } }
      },
    },

    screenshot: {
      name: "screenshot",
      label: "截图中",
      description:
        "对当前页面（或指定元素）截图，保存 PNG 到会话 tmp/ 并返回图片。full_page 截整页、selector 指定元素区域。",
      card: { titleParams: ["selector"], args: "none" },
      parameters: schema({
        full_page: { type: "boolean", description: "是否整页截图（默认 false）" },
        selector: { type: "string", description: "可选：CSS 选择器，只截该元素" },
        index: { type: "number", description: "可选：标签页序号（默认当前页）" },
      }),
      async execute(args, ctx) {
        const rel = `tmp/playwright_${Date.now()}.png`
        const abs = ctx.resolvePath(rel)
        try {
          await request(ctx.sessionId, "screenshot", {
            path: abs,
            fullPage: !!args.full_page,
            selector: args.selector === undefined ? "" : String(args.selector),
            index: args.index,
          })
          return { output: `已截图: ${rel}\n绝对路径: ${abs}`, blocks: artifactBlocks(rel) }
        } catch (err) {
          return { output: `截图失败: ${err instanceof Error ? err.message : String(err)}` }
        }
      },
    },

    click: {
      name: "click",
      label: "点击中",
      description: "点击页面元素（CSS 选择器；支持 `iframe选择器 >> 目标选择器` 穿透 iframe，多级 iframe 用多个 >> 链接）。点击前建议先用 content/pages 确认目标存在。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector"]
      ),
      async execute(args, ctx) {
        return run(ctx, "click", { selector: String(args.selector), timeout: num(args.timeout, 30_000) }, `已点击: ${args.selector}`)
      },
    },

    fill: {
      name: "fill",
      label: "填写中",
      description: "向输入框/文本域填入文本（覆盖原值；先自动清空）。textarea 与 contenteditable 均支持。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          value: { type: "string", description: "要填入的文本" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector", "value"]
      ),
      async execute(args, ctx) {
        return run(ctx, "fill", { selector: String(args.selector), value: String(args.value ?? ""), timeout: num(args.timeout, 30_000) }, `已填写: ${args.selector}`)
      },
    },

    press: {
      name: "press",
      label: "按键中",
      description:
        "按键：selector 省略时作用于当前焦点（如 Enter 提交表单）；提供 selector 时先聚焦该元素。键名如 Enter/Tab/Escape/ArrowDown/Control+a。",
      parameters: schema({
        key: { type: "string", description: "按键名（如 Enter/Control+a）" },
        selector: { type: "string", description: "可选：先聚焦该元素" },
        timeout: { type: "number", description: "超时毫秒（默认 30000）" },
      }),
      async execute(args, ctx) {
        const key = String(args.key ?? "")
        if (!key) return { output: "缺少 key 参数" }
        return run(ctx, "press", { key, selector: args.selector === undefined ? "" : String(args.selector), timeout: num(args.timeout, 30_000) }, `已按键: ${key}`)
      },
    },

    select: {
      name: "select",
      label: "选择中",
      description: "下拉框（<select>）选择：value（选项值）或 label（选项文本）二选一。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          value: { type: "string", description: "选项的 value" },
          label: { type: "string", description: "选项的可见文本" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector"]
      ),
      async execute(args, ctx) {
        return run(ctx, "select", {
          selector: String(args.selector),
          value: args.value === undefined ? "" : String(args.value),
          label: args.label === undefined ? "" : String(args.label),
          timeout: num(args.timeout, 30_000),
        }, `已选择: ${args.selector} (${args.value ?? args.label})`)
      },
    },

    check: {
      name: "check",
      label: "勾选中",
      description: "勾选/取消勾选 checkbox 或 radio。checked=false 表示取消勾选。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          checked: { type: "boolean", description: "勾选（默认 true）或取消勾选" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector"]
      ),
      async execute(args, ctx) {
        const checked = args.checked
        if (checked !== undefined && typeof checked !== "boolean") {
          return { output: `checked 必须是布尔值（当前收到 ${typeof checked}）：省略即视为勾选` }
        }
        const want = checked !== false
        return run(
          ctx,
          "check",
          { selector: String(args.selector), checked: want, timeout: num(args.timeout, 30_000) },
          `已${want ? "" : "取消"}勾选: ${args.selector}`,
        )
      },
    },

    hover: {
      name: "hover",
      label: "悬停中",
      description: "悬停在页面元素上（展开下拉菜单/触发 hover 显示的内容）。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector"]
      ),
      async execute(args, ctx) {
        return run(ctx, "hover", { selector: String(args.selector), timeout: num(args.timeout, 30_000) }, `已悬停: ${args.selector}`)
      },
    },

    dblclick: {
      name: "dblclick",
      description: "双击页面元素（文本编辑/行内改名等双击语义交互）。",
      parameters: schema(
        {
          selector: { type: "string", description: "CSS 选择器" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector"]
      ),
      async execute(args, ctx) {
        return run(ctx, "dblclick", { selector: String(args.selector), timeout: num(args.timeout, 30_000) }, `已双击: ${args.selector}`)
      },
    },

    drag: {
      name: "drag",
      description: "把 source 元素拖拽到 target 元素（排序/看板/滑块类交互）。",
      parameters: schema(
        {
          source: { type: "string", description: "拖拽起点的 CSS 选择器" },
          target: { type: "string", description: "拖拽目标的 CSS 选择器" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["source", "target"]
      ),
      async execute(args, ctx) {
        return run(ctx, "drag", { source: String(args.source), target: String(args.target), timeout: num(args.timeout, 30_000) }, `已拖拽: ${args.source} → ${args.target}`)
      },
    },

    upload: {
      name: "upload",
      label: "上传中",
      description: "向文件上传控件（input[type=file]）设置本地文件（可多选）。files 为相对会话工作区的路径或绝对路径。",
      parameters: schema(
        {
          selector: { type: "string", description: "文件输入框的 CSS 选择器" },
          files: { type: "array", items: { type: "string" }, description: "要上传的文件路径（字符串数组，单文件传一项）" },
          timeout: { type: "number", description: "超时毫秒（默认 30000）" },
        },
        ["selector", "files"]
      ),
      async execute(args, ctx) {
        const selector = String(args.selector ?? "")
        if (!selector) return { output: "缺少 selector 参数" }
        const raw = Array.isArray(args.files) ? args.files : [args.files]
        const paths = raw.filter((f) => f !== undefined && f !== null && String(f).trim() !== "").map((f) => ctx.resolvePath(String(f)))
        if (paths.length === 0) return { output: "缺少 files 参数（要上传的文件路径）" }
        return run(ctx, "upload", { selector, paths, timeout: num(args.timeout, 30_000) }, `已设置上传文件（${paths.length} 个）: ${selector}`)
      },
    },

    wait_for: {
      name: "wait_for",
      label: "等待页面中",
      description:
        "等待页面条件：selector（元素出现，state 指定等待状态）、url（地址匹配，支持 glob）、或 loadState（网络加载状态，默认 networkidle）。适合等待异步渲染完成后再读取/截图。",
      parameters: schema({
        selector: { type: "string", description: "等待出现的 CSS 选择器" },
        state: { type: "string", description: "selector 的等待状态（visible/attached/hidden/detached，默认 visible）" },
        url: { type: "string", description: "等待 URL 匹配（glob 模式，如 **/order/*）" },
        load_state: { type: "string", description: "load | domcontentloaded | networkidle" },
        timeout: { type: "number", description: "超时毫秒（默认 30000）" },
      }),
      async execute(args, ctx) {
        return run(ctx, "wait_for", {
          selector: args.selector === undefined ? "" : String(args.selector),
          state: String(args.state ?? "visible"),
          url: args.url === undefined ? "" : String(args.url),
          loadState: args.load_state === undefined ? "" : String(args.load_state),
          timeout: num(args.timeout, 30_000),
        }, "等待完成")
      },
    },

    evaluate: {
      name: "evaluate",
      label: "执行脚本中",
      description:
        "在当前页面执行 JavaScript 表达式并返回结果（JSON 序列化）。适用于读取动态数据、模拟复杂交互。返回结果超长时自动截断。**返回值同时以结构化形式给编排用**（`data.value` = 返回值的 JSON 解析结果，可直接用于 js 脚本比较/断言，不必再解析 output 文本；返回值序列化被截断时 data 省略）。注意：可访问页面内一切数据（含表单值/cookie），请谨慎使用。**页面内 fetch 取 JSON 前先确认响应是 JSON**（看 `r.ok` 与 `content-type`）——对非 JSON 响应（如 404 的 text/plain 正文）调用 `r.json()` 会抛 JSON 解析错误，错误文本描述的是响应体、与本工具无关；执行失败时错误里附求值形态与表达式首行（据此判断是表达式自身问题还是页面问题）。",
      parameters: schema(
        {
          expression: { type: "string", description: "JavaScript 表达式（如 `document.title` 或 `() => [...document.querySelectorAll('a')].map(a => a.href)`）" },
        },
        ["expression"]
      ),
      outputSchema: schema({
        value: { type: "object", description: "页面返回值的 JSON 解析结果（对象/数组/标量均可；serialize 被截断或结果不是合法 JSON 时省略）" },
      }),
      async execute(args, ctx) {
        const expression = String(args.expression ?? "").trim()
        if (!expression) return { output: "缺少 expression 参数" }
        try {
          const r = (await request(ctx.sessionId, "evaluate", { expression })) as { value: { value: string; truncated?: boolean } }
          const res = await truncate(r.value.value, "playwright_evaluate", ctx)
          // driver 的 serialize 给的是 JSON 文本（截断时 truncated=true，那截出来的半截 JSON 解析不了也不该解析）
          if (r.value.truncated) return res
          try {
            return { ...res, data: { value: JSON.parse(r.value.value) as unknown } }
          } catch {
            return res // 非 JSON 文本（如 driver 对 undefined 的哨兵值）：保持 output 原样，不附 data
          }
        } catch (err) {
          // 错误原文保留（保真）+ 补求值上下文：页面内抛出的错误（如对非 JSON 响应调 r.json() 的 JSON
          // 解析失败、ReferenceError/TypeError 等）与桥接自身异常形态不同，附上形态与输入首行即可
          // 判断问题出在表达式/页面还是工具——否则单看错误文本极易误判为工具缺陷
          const detail = err instanceof Error ? err.message : String(err)
          // 判定同 driver.mjs 的 isFunctionLiteral（函数字面量会被自动调用）
          const asFunction = /^(async\s+)?function\b/.test(expression) || /^(async\s+)?(\([^()]*\)|[A-Za-z_$][\w$]*)\s*=>/.test(expression)
          const head = expression.split("\n")[0].slice(0, 120)
          const more = expression.includes("\n") ? " …（多行）" : ""
          const kind = asFunction ? "函数字面量，已自动调用" : "表达式"
          return { output: `执行失败: ${detail}\n求值输入（${kind}）首行: ${head}${more}（可改用 content 工具读取页面 text/html 观察结构）` }
        }
      },
    },

    pages: {
      name: "pages",
      description: "列出当前会话浏览器打开的全部标签页（序号、地址、标题），用于多页管理。只读操作。",
      card: { args: "none" },
      parameters: schema({}),
      outputSchema: schema({
        pages: {
          type: "array",
          items: schema(
            { index: { type: "number" }, url: { type: "string" }, title: { type: "string" }, active: { type: "boolean" } },
            ["index", "url"]
          ),
        },
      }),
      async execute(_args, ctx) {
        try {
          const r = (await request(ctx.sessionId, "pages", {})) as { pages: Array<{ index: number; url: string; title: string; active: boolean }> }
          if (r.pages.length === 0) return { output: "当前会话没有打开的页面（先 open / new_page）" }
          const lines = r.pages.map((p) => `[${p.index}]${p.active ? " ◀当前" : ""} ${p.title || "(无标题)"}\n    ${p.url}`)
          return { output: `已打开 ${r.pages.length} 个标签页：\n${lines.join("\n")}`, data: { pages: r.pages } }
        } catch (err) {
          return { output: `查询失败: ${err instanceof Error ? err.message : String(err)}` }
        }
      },
    },

    new_page: {
      name: "new_page",
      label: "开新页中",
      description: "新开一个标签页（可选直接导航到 url，支持 http(s)/file://），新页成为当前操作页。",
      card: { titleParams: ["url"], args: "none" },
      parameters: schema({
        url: { type: "string", description: "可选：新标签页打开的地址" },
        wait_until: { type: "string", description: "等待加载完成的条件（默认 load）" },
        timeout: { type: "number", description: "超时毫秒（默认 30000）" },
      }),
      async execute(args, ctx) {
        try {
          const r = (await request(ctx.sessionId, "new_page", {
            url: String(args.url ?? "").trim(),
            waitUntil: String(args.wait_until ?? "load"),
            timeout: num(args.timeout, 30_000),
          })) as { index: number; url: string; title: string }
          return { output: `新标签页 [${r.index}]: ${r.title || "(无标题)"}\n${r.url || "(空白页)"}` }
        } catch (err) {
          return { output: `开页失败: ${err instanceof Error ? err.message : String(err)}` }
        }
      },
    },

    switch_page: {
      name: "switch_page",
      description: "切换当前操作页到指定标签页序号（见 pages 的 index）。",
      card: { titleParams: ["index"], args: "none" },
      parameters: schema(
        {
          index: { type: "number", description: "标签页序号（pages 工具返回的 index）" },
        },
        ["index"]
      ),
      async execute(args, ctx) {
        try {
          const r = (await request(ctx.sessionId, "switch_page", { index: args.index })) as { index: number; url: string; title: string }
          return { output: `已切换到 [${r.index}]: ${r.title || "(无标题)"}\n${r.url}` }
        } catch (err) {
          return { output: `切换失败: ${err instanceof Error ? err.message : String(err)}` }
        }
      },
    },

    close_page: {
      name: "close_page",
      description: "关闭当前（或指定序号）标签页。浏览器内部页（edge://\u2026 WebUI）无法关闭，会标记忽略而不报错。",
      card: { titleParams: ["index"], args: "none" },
      parameters: schema({
        index: { type: "number", description: "可选：标签页序号（默认当前页）" },
      }),
      async execute(args, ctx) {
        try {
          const r = (await request(ctx.sessionId, "close_page", { index: args.index })) as {
            closed: number
            remaining: number
            hint?: string
          }
          if ((r.closed ?? 0) < 0) return { output: r.hint ?? "该页无法关闭，已从标签页索引忽略" }
          const rest = typeof r.remaining === "number" ? `（剩余 ${r.remaining} 个）` : ""
          return { output: `标签页已关闭${rest}` }
        } catch (err) {
          return { output: `关闭失败: ${err instanceof Error ? err.message : String(err)}` }
        }
      },
    },

    close: {
      name: "close",
      label: "关闭中",
      description: "关闭当前会话的整个浏览器上下文（清空全部标签页与 Cookie 等站点数据），释放资源。结束浏览器任务时调用。",
      card: { args: "none" },
      parameters: schema({}),
      async execute(_args, ctx) {
        return run(ctx, "close", {}, "浏览器上下文已关闭")
      },
    },

    serve_dir: {
      name: "serve_dir",
      label: "起服务中",
      description:
        "启动内置静态文件服务器服务本地目录（解决 file:// 受限场景：本地 HTML/资源用浏览器打开），返回 http://127.0.0.1:<port>/ 地址供 open 使用。同一目录重复调用返回已有地址。服务端部署模式仅可服务预置项目目录。",
      card: { titleParams: ["path"], args: "none" },
      parameters: schema({
        path: { type: "string", description: "本地目录（绝对路径或预置项目名）" },
        port: { type: "number", description: "可选：端口（默认自动分配）" },
      }),
      async execute(args, ctx) {
        const pathArg = String(args.path ?? "").trim()
        if (!pathArg) return { output: "缺少 path 参数" }
        let root: string
        if (isAbsolute(pathArg)) {
          if (ctx.sandboxed) return { output: "服务端部署模式仅可服务预置项目目录（传项目名而非绝对路径）" }
          root = pathArg
        } else {
          try {
            root = ctx.resolveProjectPath(pathArg)
          } catch {
            return { output: `无法解析目录: ${pathArg}` }
          }
        }
        const { stat } = await import("node:fs/promises")
        try {
          const st = await stat(root)
          if (!st.isDirectory()) return { output: `不是目录: ${root}` }
        } catch {
          return { output: `目录不存在: ${root}` }
        }
        // 数量上限（最旧淘汰）：每个服务过的目录长期占用端口与监听句柄、无停止工具，防无界累积
        while (staticServers.size >= 8 && !staticServers.has(root)) {
          const oldest = staticServers.keys().next().value
          if (oldest === undefined) break
          const s = staticServers.get(oldest)
          staticServers.delete(oldest)
          try { s?.stop() } catch { /* 已停 */ }
        }
        const existing = staticServers.get(root)
        if (existing) return { output: `该目录已在服务中: ${existing.url}` }
        const port = num(args.port, 0)
        const server = Bun.serve({
          port,
          fetch(req) {
            try {
              const url = new URL(req.url)
              const p = decodeURIComponent(url.pathname)
              const file = normalize(join(root, p))
              const base = normalize(root)
              if (file !== base && !file.toLowerCase().startsWith(base.toLowerCase() + sep)) {
                return new Response("Forbidden", { status: 403 })
              }
              const target = statSync(file).isDirectory() ? join(file, "index.html") : file
              if (!existsSync(target)) return new Response("Not Found", { status: 404 })
              return new Response(readFileSync(target), { headers: { "content-type": serveMime(target) } })
            } catch {
              return new Response("Bad Request", { status: 400 })
            }
          },
        })
        const url = `http://127.0.0.1:${server.port}`
        staticServers.set(root, { url, stop: () => server.stop() })
        return { output: `已启动静态服务器: ${url}（服务目录 ${root}）\n用 open 打开该地址即可浏览/自动化。` }
      },
    },
  }
  return tools
}
