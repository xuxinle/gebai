/** 文件类全局工具（read/write/ls/file/grep/glob/edit）——自 core/tools.ts 按域拆分。
 *  注册条目见文件尾 globalTools（聚合器自动扫描，丢文件即注册）。 */
import { spawn } from "node:child_process"
import { tmpdir } from "node:os"
import { dirname, isAbsolute, join, relative } from "node:path"
import type { Tool, ToolContext } from "../base/types"
import { VISION_IMAGE_MIME } from "../llm/llm"
import type { FileEntry } from "@gebai/sdk"
import { concatBytes, decodeTextFile, detectEncoding, encodeText, ENCODING_LABEL, gbkCharOffsets, normalizeEol, type DecodedText } from "../base/file-text"
import { REGEX_MAX_MATCHES, runRegexMatcher } from "../base/regex-runner"
import { safeModeWriteCheck } from "../security/safety"
import { isTruncationNotice, truncate, sliceLines, TRUNCATION_MARKER } from "../support/truncate"
import { walkDirFiles, WALK_SKIP_DIRS } from "../support/walk"
import { grepEnginePreference, resolveRipgrep, runRipgrep } from "../support/ripgrep"
import { artifactBlocks, previewLogicalPath } from "../support/artifacts"
import { jsRuntimeCommand } from "../exec/js-tool"
import { schema, type GlobalToolEntry } from "./shared"

/** read/edit 文件大小上限（内存护栏）：全量读入内存前先 stat 预检——GB 级文件直接读入会 OOM；
 *  超限引导 offset/limit 分段读取（read）或缩小 edit 的改动范围（edit）。 */
const READ_MAX_FILE_BYTES = 8 * 1024 * 1024
const EDIT_MAX_FILE_BYTES = 5 * 1024 * 1024

/** 读前大小预检：超过上限返回明确错误（throw 由工具框架转为输出）。 */
async function assertReadableSize(path: string, tool: string, maxBytes: number): Promise<void> {
  const { stat } = await import("node:fs/promises")
  const st = await stat(path)
  if (st.size > maxBytes) {
    throw new Error(`${tool}: 文件过大（${st.size} 字节，上限 ${maxBytes}）——请用 offset/limit 分段读取，或用 grep 定位后小范围修改`)
  }
}
/** grep：单文件读取上限与最大匹配行数。 */
const GREP_MAX_FILE_BYTES = 1024 * 1024
const GREP_MAX_MATCHES = 200
/** grep 匹配子进程超时：模型提供的正则可能含灾难性回溯形态（如 (a+)+b 配超长单行）。
 *  正则 test 是**同步 CPU 操作、不可中断**（连 setTimeout 回调也要排在它后面），而真实工作量是
 *  「每文件 × 每行」各调一次（数千次）——故**单次调用的引擎级缓解约束不了整体**：
 *  - 单次就有界但远非小数字：本项目仅部署 Bun（JSC），其回溯预算上界实测随形态而异——
 *    `(a+)+b` ~0.78s、`(a*)*b` **~2.1s**、`(a|a)+b` 在长输入达 **3.5s**（亦有 14ms 级形态，差两个数量级）；
 *    即使单次，2.1s 的同步阻塞对一个多会话服务已不可接受。
 *  - 累积才是决定性的：实测 **20 次调用即 >10s**（强杀）；按 ~0.78s/次外推，1000 行 ≈ 13 分钟、
 *    5000 行 ≈ 66 分钟。
 *  - 该预算属**引擎内部实现**（非文档化契约），把安全性建立在它上面很脆（引擎升级可能改变）。
 *  故隔离到独立子进程 + 超时强杀：把「无界挂死」变成「20s 内有界失败 + 引导」，且期间主进程
 *  事件循环照常服务其他会话（否则全部会话 WS/HTTP 冻结）。 */
const GREP_MATCHER_TIMEOUT_MS = 20_000

/** grep 匹配 runner（独立子进程，bun 直跑）：stdin 收 JSON 请求、stdout 回 JSON 结果。
 *  只做正则匹配（返回每文件命中行号），文件读取与结果渲染留在进程内（ctx.readFile 抽象/上下文块逻辑）。 */
const GREP_MATCHER_SCRIPT = [
  "let input = ''",
  "process.stdin.setEncoding('utf8')",
  "process.stdin.on('data', (d) => { input += d })",
  "process.stdin.on('end', () => {",
  "  try {",
  "    const req = JSON.parse(input)",
  "    const re = new RegExp(req.pattern, req.flags || '')",
  "    const hits = []",
  "    let total = 0, capped = false",
  "    for (const f of req.files) {",
  "      const hitIdx = []",
  "      for (let i = 0; i < f.lines.length; i++) {",
  "        if (!re.test(f.lines[i])) continue",
  "        if (total >= req.maxMatches) { capped = true; break }",
  "        total++; hitIdx.push(i)",
  "      }",
  "      hits.push({ display: f.display, hitIdx })",
  "      if (capped) break",
  "    }",
  "    process.stdout.write(JSON.stringify({ hits, total, capped }))",
  "  } catch (e) {",
  "    process.stdout.write(JSON.stringify({ error: String((e && e.message) || e) }))",
  "  }",
  "})",
].join("\n")

let grepRunnerPath: string | null = null

/** grep 匹配子进程执行：请求 {pattern, flags, maxMatches, files:[{display,lines}]} → {hits, total, capped}。
 *  超时/崩溃/输出非法时返回 error（不回退进程内匹配——回退即重新暴露事件循环挂死面）。 */
async function runGrepMatcher(
  req: Record<string, unknown>,
): Promise<{ error?: string; hits?: Array<{ display: string; hitIdx: number[] }>; total?: number; capped?: boolean }> {
  const { writeFile } = await import("node:fs/promises")
  // 落盘判定带存在性复核（而非仅缓存非空）：runner 位于系统临时目录，可能被外部清理（如 tmp 清理任务、
  // 同 pid 复用的测试进程删文件）——仅凭缓存会认为“已写好”而反复启动子进程失败（且失败现象是超时误导）
  if (!grepRunnerPath || !(await Bun.file(grepRunnerPath).exists())) {
    grepRunnerPath = join(tmpdir(), `gebai-grep-runner-${process.pid}.js`)
    await writeFile(grepRunnerPath, GREP_MATCHER_SCRIPT)
  }
  const cmd = jsRuntimeCommand(grepRunnerPath)
  const isWin = process.platform === "win32"
  const child = spawn(cmd[0], cmd.slice(1), { stdio: ["pipe", "pipe", "pipe"], detached: !isWin })
  let settled = false
  const kill = () => {
    if (settled) return
    try {
      if (isWin) spawn("taskkill", ["/pid", String(child.pid), "/T", "/F"])
      else if (child.pid) process.kill(-child.pid, "SIGKILL")
    } catch {
      try { child.kill("SIGKILL") } catch { /* 已退出 */ }
    }
  }
  const timer = setTimeout(kill, GREP_MATCHER_TIMEOUT_MS)
  // stdin 的错误（EPIPE：子进程提前退出）必须有监听者，否则流上的 error 事件会抛到进程级
  child.stdin!.on("error", () => {})
  try {
    child.stdin!.end(JSON.stringify(req))
    const stdout = await new Promise<string>((resolve, reject) => {
      let buf = ""
      child.stdout!.setEncoding("utf8")
      child.stdout!.on("data", (d: string) => (buf += d))
      child.stdout!.on("end", () => resolve(buf))
      child.stdout!.on("error", reject)
      child.on("error", reject)
    })
    const parsed = JSON.parse(stdout) as Record<string, unknown>
    if (typeof parsed.error === "string") return { error: parsed.error }
    return parsed as { hits: Array<{ display: string; hitIdx: number[] }>; total: number; capped: boolean }
  } catch {
    return { error: `正则匹配超时或子进程异常（> ${Math.round(GREP_MATCHER_TIMEOUT_MS / 1000)}s）——模式可能引发灾难性回溯（如嵌套量词 (a+)+b），请简化 pattern 或缩小 path/include 范围` }
  } finally {
    settled = true
    clearTimeout(timer)
    kill()
  }
}
/** cat -n 风格行号前缀：startLine 为首行真实行号（offset/limit 切片后仍对应文件行号），右对齐 + 制表符分隔。 */
function withLineNumbers(text: string, startLine: number): string {
  const lines = text.split("\n")
  if (lines.length && lines[lines.length - 1] === "") lines.pop()
  const width = String(startLine + Math.max(0, lines.length - 1)).length
  return lines.map((l, i) => `${String(startLine + i).padStart(width)}\t${l}`).join("\n")
}

/** 剥离 UTF-8 BOM（文件头 \uFEFF）：read 展示与 edit 匹配用干净正文（BOM 会让文件首行的
 *  old_string 精确匹配静默失败——Windows 工具生成的文件常见）。写入口径统一**不带 BOM**（write/edit 均如此），
 *  因此无需“按原文件有无 BOM 补回”；UTF-16 的 BOM 承载字节序，由编解码层原样保留。 */
function stripBom(s: string): string {
  return s.charCodeAt(0) === 0xfeff ? s.slice(1) : s
}
export const readTool: Tool = {
  name: "read",
  label: "读取中",
  description:
    "读取文件内容。默认每行前缀真实行号（cat -n 风格；复制原文给 edit 时须去掉；不需要可传 line_numbers:false）。编码自动识别（BOM/UTF-16/GBK），也可传 encoding 指定。图片（png/jpg/jpeg/gif/webp）不以文本读取：主模型多模态时内联供查看，非多模态返回 vision 指引。",
  card: { titleParams: ["path"], file: "path" },
  parameters: schema({
    path: { type: "string", description: "文件路径" },
          offset: { type: "integer", description: "起始行号（1 起始，默认 1）" },
      limit: { type: "integer", description: "读取行数（正数取 offset 起 N 行；负数取末尾 N 行）" },
      line_numbers: { type: "boolean", description: "每行前缀行号（默认 true；offset/limit 切片仍对应真实行号）" },

    encoding: { type: "string", description: "可选：按指定编码解码（如 gbk；缺省自动识别；支持 TextDecoder 编码名）。仅解码不转码，改写文件用 py" },
  }, ["path"]),
  async execute(args, ctx) {
    const path = ctx.resolvePath(String(args.path))
    await assertReadableSize(path, "read", READ_MAX_FILE_BYTES)
    // 编码指定读取：按原始字节解码（非 UTF-8 文件——file info 探测为 GBK 等场景）；目录在此一并给出可读引导
    let content: string
    let encodingNote = ""
    try {
      // 多模态图片读取（DESIGN「多模态支持」）：白名单图片（png/jpg/jpeg/gif/webp）不按文本解码（乱码无意义）——
      // 二进制读入后经 ToolResult.images 交引擎内联进工具结果消息（主模型多模态时模型直接可见，无需视觉工具）；
      // 非多模态（ctx.multimodal 未注入/为 false）返回说明 + 视觉子代理指引。encoding 显式指定时按文本解码（模型明确要原始字节内容）
      const ext = path.split(".").pop()?.toLowerCase() ?? ""
      const imageMime = VISION_IMAGE_MIME[ext]
      if (imageMime && !args.encoding) {
        const buf = await ctx.readBinaryFile(path)
        const size = humanSize(buf.byteLength)
        ctx.fileGuard?.markRead(path)
        return {
          output: ctx.multimodal
            ? `已读取图片文件 ${args.path}（${imageMime}，${size}）——图片已作为多模态内容附加在本结果中，可直接查看分析，无需调用其他工具。`
            : `已读取图片文件 ${args.path}（${imageMime}，${size}）：当前主模型未声明多模态能力（GEBAI_LLM_MULTIMODAL），图片内容未注入上下文。如需查看图片内容，请调用 vision_analyze（vision 子代理，装载 vision 后 image 参数传该路径）。`,
          images: [{ path, display: String(args.path), mime: imageMime, data: Buffer.from(buf).toString("base64") }],
          blocks: artifactBlocks(previewLogicalPath(path, ctx)),
        }
      }
      if (ext === "bmp") {
        return { output: `read 拒绝：${args.path} 是 bmp 图片，不在多模态支持格式内（png/jpg/jpeg/gif/webp）。请先用 sh/py 脚本转换为支持格式后读取；若只需把该文件展示给用户，可直接用 show 工具。` }
      }
      if (args.encoding) {
        const enc = String(args.encoding)
        const bytes = await ctx.readBinaryFile(path)
        try {
          // @types/node 的 Encoding 枚举不含任意标签（运行时支持），断言绕过类型限制（同 sniffGbk 惯例）
          content = new TextDecoder(enc as never, { fatal: true }).decode(bytes)
        } catch {
          return { output: `read 失败：按 ${enc} 解码失败（编码名非法或内容不是该编码）——可先用 file 工具（action=info）探测实际编码。` }
        }
      } else {
        // 编码自动识别（与 edit 同一实现）：BOM/UTF-16/UTF-8/GBK 按探测结果解码——非 UTF-8 文本不再按 UTF-8 读成乱码；
        // 不可识别（二进制/未知编码）回落到既有文本读取通道（保持原行为与错误语义）
        let auto: DecodedText | null = null
        try {
          auto = decodeTextFile(await ctx.readBinaryFile(path))
        } catch {
          auto = null
        }
        if (auto) {
          content = auto.text
          if (auto.encoding !== "utf-8") {
            encodingNote = `（编码：${ENCODING_LABEL[auto.encoding]}）`
          }
        } else {
          content = await ctx.readFile(path)
        }
      }
    } catch (err) {
      try {
        const { stat } = await import("node:fs/promises")
        if ((await stat(path)).isDirectory()) {
          return { output: `read 拒绝：${args.path} 是目录——请用 ls 列出内容后选择具体文件（或 glob 按文件名模式查找）。` }
        }
      } catch {
        /* 保持原错误 */
      }
      throw err
    }
    content = stripBom(content)
    const offset = args.offset == null ? undefined : Number(args.offset)
    const limit = args.limit == null ? undefined : Number(args.limit)
    const sliced = sliceLines(content, offset, limit)
    let body = sliced
    if (args.line_numbers !== false) {
      // 切片首行的真实行号：offset 起 → offset；尾部切片（limit<0）按全文行数倒推
      let startLine = 1
      if (limit != null && limit < 0) {
        const total = content.split("\n").length - (content.endsWith("\n") ? 1 : 0)
        const shown = sliced.split("\n").length
        startLine = Math.max(1, total - shown + 1)
      } else if (offset != null && offset > 1) startLine = offset
      body = withLineNumbers(sliced, startLine)
    }
    // 分段读取（offset/limit）附位置注记：模型据此判断是否还有未读内容、推算下一段 offset（尾注不进文件本体）
    if ((offset != null || limit != null) && sliced) {
      const totalLines = content.split("\n").length - (content.endsWith("\n") ? 1 : 0)
      const shownLines = sliced.split("\n").length - (sliced.endsWith("\n") ? 1 : 0)
      const firstLine = limit != null && limit < 0 ? Math.max(1, totalLines - shownLines + 1) : Math.max(1, offset ?? 1)
      body += `\n（第 ${firstLine}–${firstLine + shownLines - 1} 行，共 ${totalLines} 行）`
    }
    // 非 UTF-8 编码注记：模型据此知悉文件编码（edit 按原编码写回，无需手动转码）
    if (encodingNote) body += `\n${encodingNote}`
    const truncated = await truncate(body, "read", ctx)
    // 登记已读与内容指纹（write 防误覆盖/防陈旧覆盖守卫依据；读取失败抛错不登记）
    ctx.fileGuard?.markRead(path, content)
    // 产物块路径用解析后的可预览路径（会话 tmp/ 逻辑路径或绝对路径——原始参数路径在项目工具下无法由 files 接口解析）
    const blocks = artifactBlocks(previewLogicalPath(path, ctx), content)
    return { ...truncated, blocks }
  },
}

/** 同路径写串行队列：把「读旧值 → 守卫判定 → 计算 → 落盘」整段 RMW 串起来执行。
 *  仅给 ctx.writeFile 加锁不够——并发 append 的多个调用各自读到同一份旧值，各自算完再整体落盘，
 *  后写者会覆盖前写者（js/py 脚本内 `Promise.all` 并行 append/写同一文件时静默丢行）。
 *  队列只保序不做错误传播：前序失败不阻塞后续，锁随队尾出清（Map 不随路径数无限增长）。 */
const pathWriteChains = new Map<string, Promise<void>>()
async function withPathWriteLock<T>(absPath: string, fn: () => Promise<T>): Promise<T> {
  const key = process.platform === "win32" ? absPath.toLowerCase() : absPath
  const prev = pathWriteChains.get(key) ?? Promise.resolve()
  let release!: () => void
  const gate = new Promise<void>((r) => {
    release = r
  })
  const tail = prev.then(() => gate)
  pathWriteChains.set(key, tail)
  await prev.catch(() => {})
  try {
    return await fn()
  } finally {
    release()
    if (pathWriteChains.get(key) === tail) pathWriteChains.delete(key)
  }
}

export const writeTool: Tool = {
  name: "write",
  label: "写入中",
  description:
    "写入文件（默认整体覆盖；append:true 追加到文件末尾、不存在则新建）。写入一律**不带 UTF-8 BOM**（原文件带 BOM 时覆盖写会清掉它）。目标文件**已存在且本会话未 read 过**、或**自上次读取/写入后已被改动**（并行分支、脚本命令、外部编辑）时拒绝写入（防盲覆盖与陈旧覆盖；新建文件不受限）。**内容护栏**：content 若以「[输出超长，已截断」开头会被拒绝——那是 `read` 的**截断提示文本**、不是文件内容。**大文件（约 300 行以上）分段写入**：先 write 首段，再以 append:true 续写（每段 200~300 行），避免单次输出过长被截断或接口超时。",
  card: { titleParams: ["path"], args: "code", codeField: "content", file: "path" },
  parameters: schema({
    path: { type: "string" },
    content: { type: "string" },
    append: { type: "boolean", description: "追加模式：内容接在文件末尾（不存在则新建）；大文件分段续写用" },
  }, ["path", "content"]),
  async execute(args, ctx) {
    const path = ctx.resolvePath(String(args.path))
    // 安全模式：写入限定用户目录内（降级而非禁用）
    const safeMsg = ctx.safeMode ? safeModeWriteCheck([path], ctx) : null
    if (safeMsg) return { output: safeMsg }
    // 写范围守卫（子Agent 声明，引擎注入）：拒绝则作为工具结果返回（不落盘）
    const guardMsg = await ctx.writeGuard?.([path])
    if (guardMsg) return { output: guardMsg }
    const append = args.append === true
    // 临界区（同路径串行，见 withPathWriteLock）：读旧值 → 防误覆盖/防陈旧/编码守卫 → 计算 → 落盘 → 登记指纹。
    // 并发写同一文件时后续调用会排队，读到的是前一次落盘后的内容（append 不再互相覆盖丢行）。
    return withPathWriteLock(path, async () => {
      let existing: string | null = null
      try {
        existing = await ctx.readFile(path)
      } catch {
        existing = null
      }
      // 防误覆盖守卫（ZCode Write 语义，覆盖/追加同规则）：已存在但未读过 → 拒绝并引导先 read（模型下一轮自纠，一次往返）
      if (existing !== null && ctx.fileGuard && !ctx.fileGuard.hasRead(path)) {
        return {
          output: `write 拒绝：${args.path} 已存在，但本会话尚未读取过其内容（防盲覆盖）。请先 read 该文件确认现有内容，确实要整体覆盖时再 write；只改局部用 edit（定点替换）。新建文件不受此限制。`,
        }
      }
      // 防陈旧覆盖守卫：内容自本会话上次读取/写入后已漂移（并行分支/主线/脚本命令/外部编辑）→ 拒绝并引导重读，
      // 防基于旧认知静默覆盖他人改动
      if (existing !== null && ctx.fileGuard?.staleSinceRead(path, existing)) {
        return {
          output: `write 拒绝：${args.path} 的内容自本会话上次读取/写入后已被修改（可能是并行分支、主线任务、脚本命令或外部编辑）。请重新 read 最新内容后再写，避免覆盖他人的改动；确认要覆盖时在 read 之后立即 write。`,
        }
      }
      // 非 UTF-8 目标文件：write 恒按 UTF-8 落盘，覆盖/追加会破坏原编码（GBK/UTF-16 文件被静默写坏）——
      // 解码文本出现替换符时按字节复核编码，非 UTF 系明确拒绝并引导转码（局部修改改用 edit，其按原编码写回）
      if (existing !== null && existing.includes("\uFFFD")) {
        const det = detectEncoding(await ctx.readBinaryFile(path))
        if (det && det.encoding !== "utf-8" && det.encoding !== "utf-8-bom") {
          return {
            output: `write 拒绝：${args.path} 当前编码为 ${ENCODING_LABEL[det.encoding]}，整体写入会按 UTF-8 落盘并破坏原编码。请先转码为 UTF-8（如 py 脚本），或改用 edit（按原编码写回）做局部修改。`,
          }
        }
      }
      const content = stripBom(String(args.content ?? ""))
      /* 内容护栏：把 `read` 的**截断提示文本**当内容写回，会把整个文件覆盖成一段提示语（实测事故：
         3684 行的文件被覆盖成 175 行）。截断提示是机器生成、格式固定（见 support/truncate.ts），
         这里按首部标记特征拒绝——代价近乎零，也不会误伤真实内容（正常源码/文档不会以此开头）。
         确有必要写入含该文本的内容（如自测夹具），用 `py` 脚本或先拼一个前缀绕过本护栏。 */
      if (isTruncationNotice(content)) {
        return {
          output:
            `write 拒绝：content 是工具输出的**截断提示文本**，不是文件内容（形如「${TRUNCATION_MARKER} truncated/read_xxx.txt」）。` +
            `写下去会把 ${args.path} 整个覆盖成一段提示语（内容全丢）。` +
            `大文件改写请用 edit 定点改；确需整体覆盖先分段 read 拼出全文（或直接读截断落盘文件），并核对行数与原文一致。`,
        }
      }
      // 覆盖写一律按无 BOM 落盘（append 模式接在 existing 之后不动文件头）。
      // UTF-8 的 BOM 是可选的，留着会让首行带零宽字符——git diff 多一行、shebang/JSON 首字符被污染；
      // 模型给的是正文，所以要的就是正文。原文件若带 BOM，覆盖后即被清掉。
      const final = append && existing !== null ? existing + content : content
      await ctx.writeFile(path, final)
      ctx.fileGuard?.markRead(path, final)
      const blocks = artifactBlocks(previewLogicalPath(path, ctx), final)
      // 追加模式若接在一个带 BOM 的文件后面（BOM 是既有的，不是这次写进去的）如实标一声，
      // 免得用户以后看到首行有怪字符却以为是这个工具写坏的
      const keptBom = append && existing !== null && existing.startsWith("\uFEFF")
      return {
        output: append && existing !== null
          ? `已追加 ${content.length} 字符至 ${args.path}（现共 ${final.length} 字符）${keptBom ? "；该文件原有 UTF-8 BOM 未动（覆盖写即可清掉）" : ""}`
          : `已写入 ${args.path}（${content.length} 字符）${existing?.startsWith("\uFEFF") ? "；原文件的 UTF-8 BOM 已清掉" : ""}`,
        blocks,
      }
    })
  },
}

export const lsTool: Tool = {
  name: "ls",
  label: "列目录中",
  description: "列出目录内容（文件/子目录、大小）。路径默认工作目录。",
  card: { titleParams: ["path"] },
  parameters: schema({ path: { type: "string", description: "目录路径（默认 .）" } }),
  outputSchema: schema({
    entries: {
      type: "array",
      description: "目录条目（目录在前，按路径排序）",
      items: schema({ path: { type: "string", description: "相对路径" }, isDir: { type: "boolean" }, size: { type: "integer", description: "字节（目录为 0）" } }, ["path", "isDir", "size"]),
    },
  }, ["entries"]),
  async execute(args, ctx) {
    const path = ctx.resolvePath(args.path ? String(args.path) : ".")
    const entries = await ctx.listDir(path)
    if (!entries.length) return { output: `（空目录）`, data: { entries: [] } }
    const sorted = entries.sort((a, b) => Number(b.isDir) - Number(a.isDir) || a.path.localeCompare(b.path))
    const lines = sorted.map((e) => (e.isDir ? `${e.path}/` : `${e.path}  (${e.size} B)`))
    return {
      output: lines.join("\n"),
      data: { entries: sorted.map((e) => ({ path: e.path, isDir: e.isDir, size: e.size })) },
    }
  },
}

/** file info 类型猜测（扩展名 → 描述；目录与未知扩展名另行处理）。 */
const FILE_TYPE_BY_EXT: Record<string, string> = {
  ts: "TypeScript 源码", tsx: "TypeScript JSX 源码", js: "JavaScript 源码", mjs: "JavaScript 模块", jsx: "JSX 源码",
  py: "Python 源码", go: "Go 源码", rs: "Rust 源码", java: "Java 源码", c: "C 源码", h: "C 头文件", cpp: "C++ 源码",
  cs: "C# 源码", rb: "Ruby 源码", php: "PHP 源码", sh: "Shell 脚本", bat: "Windows 批处理", ps1: "PowerShell 脚本",
  json: "JSON 数据", yaml: "YAML 配置", yml: "YAML 配置", toml: "TOML 配置", ini: "INI 配置", env: "环境变量文件",
  md: "Markdown 文档", txt: "纯文本", html: "HTML 文档", htm: "HTML 文档", css: "样式表", csv: "CSV 数据", sql: "SQL 脚本",
  png: "PNG 图片", jpg: "JPEG 图片", jpeg: "JPEG 图片", gif: "GIF 图片", webp: "WebP 图片", svg: "SVG 矢量图", ico: "图标文件",
  pdf: "PDF 文档", docx: "Word 文档", xlsx: "Excel 表格", pptx: "PPT 演示", log: "日志文件", lock: "锁文件",
  zip: "ZIP 压缩包", gz: "Gzip 压缩", tar: "TAR 归档", "7z": "7z 压缩包", rar: "RAR 压缩包",
  exe: "可执行文件", msi: "Windows 安装包", dll: "动态链接库", so: "共享库", dylib: "共享库", bin: "二进制文件",
  mp3: "音频", wav: "音频", flac: "音频", mp4: "视频", mov: "视频", mkv: "视频", webm: "视频",
  mmd: "Mermaid 图表", puml: "PlantUML 图表", plantuml: "PlantUML 图表", d2: "D2 图表",
}

/** 人类可读大小（B/KB/MB/GB，保留 1 位小数）。 */
function humanSize(n: number): string {
  if (n < 1024) return `${n} B`
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`
  if (n < 1024 * 1024 * 1024) return `${(n / 1024 / 1024).toFixed(1)} MB`
  return `${(n / 1024 / 1024 / 1024).toFixed(1)} GB`
}

/** 扩展名隐含的粗分类（info 扩展名/内容不符判定用；文本类参与——内容探测为 text 时一致不报，为二进制/图片等时报不符）。 */
const EXT_KIND: Record<string, string> = {
  txt: "text", md: "text", json: "text", html: "text", htm: "text", xml: "text", yaml: "text", yml: "text",
  toml: "text", ini: "text", env: "text", csv: "text", css: "text", log: "text", sql: "text",
  ts: "text", tsx: "text", js: "text", mjs: "text", jsx: "text", py: "text", go: "text", rs: "text",
  java: "text", c: "text", h: "text", cpp: "text", cs: "text", rb: "text", php: "text",
  sh: "text", bat: "text", ps1: "text", mmd: "text", puml: "text", plantuml: "text", d2: "text",
  png: "image", jpg: "image", jpeg: "image", gif: "image", webp: "image", bmp: "image", ico: "image", svg: "image",
  pdf: "document", docx: "document", xlsx: "document", pptx: "document",
  zip: "archive", gz: "archive", tgz: "archive", "7z": "archive", rar: "archive", tar: "archive",
  exe: "executable", msi: "executable", dll: "executable", so: "executable", dylib: "executable", bin: "executable",
  mp3: "audio", wav: "audio", flac: "audio", mp4: "video", mov: "video", mkv: "video", webm: "video",
}

/** 二进制魔数探测（类似 file 命令）：命中返回 { type, kind, encoding? }，未命中返回 null（继续按文本处理）。 */
function sniffMagic(buf: Buffer, ext: string): { type: string; kind: string; encoding?: string } | null {
  const a = (n: number, s = 0) => buf.toString("latin1", s, s + n)
  if (buf[0] === 0x89 && buf[1] === 0x50) return { type: "PNG 图片", kind: "image" }
  if (buf[0] === 0xff && buf[1] === 0xd8 && buf[2] === 0xff) return { type: "JPEG 图片", kind: "image" }
  if (a(6) === "GIF87a" || a(6) === "GIF89a") return { type: "GIF 图片", kind: "image" }
  if (a(4) === "RIFF" && a(4, 8) === "WEBP") return { type: "WebP 图片", kind: "image" }
  if (a(2) === "BM") return { type: "BMP 图片", kind: "image" }
  if (buf[0] === 0 && buf[1] === 0 && buf[2] === 1 && buf[3] === 0) return { type: "ICO 图标", kind: "image" }
  if (a(5) === "%PDF-") return { type: "PDF 文档", kind: "document" }
  if (buf[0] === 0x50 && buf[1] === 0x4b && (buf[2] === 3 || buf[2] === 5 || buf[2] === 7)) {
    // ZIP 容器：Office Open XML/EPUB/JAR 等按扩展名细分，否则泛称 ZIP
    const z: Record<string, string> = {
      docx: "Word 文档（Office Open XML，ZIP 容器）", xlsx: "Excel 表格（Office Open XML，ZIP 容器）", pptx: "PPT 演示（Office Open XML，ZIP 容器）",
      epub: "EPUB 电子书（ZIP 容器）", jar: "JAR 包（ZIP 容器）", apk: "APK 安装包（ZIP 容器）",
    }
    return { type: z[ext] ?? "ZIP 压缩包（或 Office/EPUB 等 ZIP 容器）", kind: "archive" }
  }
  if (buf[0] === 0x1f && buf[1] === 0x8b) return { type: "Gzip 压缩", kind: "archive" }
  if (a(6) === "7z\xbc\xaf\x27\x1c") return { type: "7z 压缩包", kind: "archive" }
  if (a(4) === "Rar!") return { type: "RAR 压缩包", kind: "archive" }
  if (a(5, 257) === "ustar") return { type: "TAR 归档", kind: "archive" }
  if (a(15) === "SQLite format ") return { type: "SQLite 数据库", kind: "data" }
  if (buf[0] === 0x7f && a(4) === "\x7fELF") return { type: "ELF 可执行/共享库", kind: "executable" }
  if (a(2) === "MZ") return { type: "PE 可执行（exe/dll）", kind: "executable" }
  if (buf[0] === 0xca && buf[1] === 0xfe && buf[2] === 0xba && buf[3] === 0xbe) return { type: "Java class 文件", kind: "executable" }
  // UTF-16 BOM（文本族，带编码）
  if (buf[0] === 0xff && buf[1] === 0xfe) return { type: "UTF-16 LE 文本", kind: "text", encoding: "utf-16le" }
  if (buf[0] === 0xfe && buf[1] === 0xff) return { type: "UTF-16 BE 文本", kind: "text", encoding: "utf-16be" }
  return null
}

/** UTF-8 文本内容判定：shebang 解释器 / 高置信格式（SVG/HTML/XML/JSON）→ 具体类型，否则纯 UTF-8 文本。 */
function sniffText(buf: Buffer, bytesRead: number, wholeFile: boolean): { type: string; encoding: string } | null {
  try {
    const text = new TextDecoder("utf-8", { fatal: true }).decode(buf.subarray(0, bytesRead))
    const hasBom = buf[0] === 0xef && buf[1] === 0xbb && buf[2] === 0xbf
    const encoding = hasBom ? "utf-8-bom" : "utf-8"
    const m = /^#!/.test(text)
    if (m) {
      // shebang 解析：取首行去掉 #! 后按空白切分——env 形式取其后解释器（env python3 → python3），
      // 路径形式取最后一段（/usr/bin/python3 → python3，/bin/bash -e → bash）
      const nl = text.indexOf("\n")
      const line = (nl === -1 ? text : text.slice(0, nl)).slice(2).trim()
      const parts = line.split(/\s+/).filter(Boolean)
      const interp = parts[0] === "env" ? (parts[1] ?? "env") : parts[parts.length - 1] ?? ""
      return { type: `脚本（shebang: ${interp}）`, encoding }
    }
    const head = text.trimStart().slice(0, 32).toLowerCase()
    if (head.startsWith("<svg")) return { type: "SVG 矢量图（XML 文本）", encoding }
    if (head.startsWith("<!doctype html") || head.startsWith("<html")) return { type: "HTML 文档（文本）", encoding }
    if (head.startsWith("<?xml")) return { type: "XML 文档（文本）", encoding }
    const t = text.trim()
    if (wholeFile && (t.startsWith("{") || t.startsWith("["))) {
      try {
        JSON.parse(t)
        return { type: "JSON 数据（文本）", encoding }
      } catch {
        // 形似 JSON 但解析失败，按普通文本
      }
    }
    return { type: "UTF-8 文本", encoding }
  } catch {
    return null
  }
}

/** 非 UTF-8 且无魔数：疑似 GBK/ANSI 编码文本（合法 GBK 解码 + 含 CJK + 无替换符；NUL 字节按二进制处理）。 */
function sniffGbk(buf: Buffer, bytesRead: number): boolean {
  const slice = buf.subarray(0, bytesRead)
  if (slice.includes(0)) return false
  try {
    // @types/node 的 Encoding 枚举未含 gbk（Node/Bun 运行时均支持），断言绕过类型限制
    const s = new TextDecoder("gbk" as never).decode(slice)
    return !s.includes("\uFFFD") && /[\u4e00-\u9fff]/.test(s)
  } catch {
    return false
  }
}

/** 未知二进制判定：NUL 字节或控制字符占比过高（\t\n\r 除外）。 */
function looksBinary(buf: Buffer, bytesRead: number): boolean {
  const slice = buf.subarray(0, bytesRead)
  if (slice.includes(0)) return true
  let ctrl = 0
  for (const b of slice) if (b < 0x20 && b !== 9 && b !== 10 && b !== 13) ctrl++
  return ctrl / Math.max(1, bytesRead) > 0.3
}

/** file copy 动作大小上限（二进制整读整写，防巨文件拖垮内存/磁盘；超限引导 sh 复制）。 */
const FILE_COPY_MAX_BYTES = 100 * 1024 * 1024
export const fileTool: Tool = {
  name: "file",
  label: "文件操作中",
  description:
    "文件管理（单工具多动作）：copy 复制文件（支持二进制，to 含文件名，父目录自动创建）/ rename 重命名 / move 移动或跨目录改名 / mkdir 新建目录（递归）/ delete 删除文件或目录（递归，不可恢复，需审批）/ info 查看文件信息——**按内容探测**：魔数识别类型、文本/二进制判定（二进制勿盲 read）、编码、**扩展名与实际内容不符时提示**、大小与修改时间。",
  card: { titleParams: ["action", "path"] },
  // delete 递归且不可恢复（能力上甚于一次 sh rm，sh 一律审批）：与审批矩阵对齐，delete 动态需审批
  requiresApproval: (args) => args.action === "delete",
  parameters: schema(
    {
      action: { enum: ["copy", "rename", "move", "mkdir", "delete", "info"], description: "操作类型" },
      path: { type: "string", description: "目标文件/目录路径（copy/rename/move 的源路径，mkdir/delete/info 的目标路径）" },
      to: { type: "string", description: "copy/move 目标路径（含目标文件名；父目录不存在时自动创建）" },
      new_name: { type: "string", description: "rename 新名字（仅名字、不含路径分隔符；跨目录改名用 move）" },
    },
    ["action", "path"],
  ),
  outputSchema: schema({
    path: { type: "string", description: "info：逻辑路径" },
    type: { type: "string", description: "info：类型描述（内容探测结果：魔数/文本格式/编码，目录/空文件）" },
    size: { type: "integer", description: "info：字节数（目录为 0）" },
    isDir: { type: "boolean", description: "info：是否目录" },
    modifiedAt: { type: "string", description: "info：修改时间（ISO 8601）" },
    entries: { type: "integer", description: "info：目录直接子条目数（仅目录）" },
    encoding: { type: "string", description: "info：文本编码（utf-8/utf-8-bom/utf-16le/utf-16be/gbk，仅文本）" },
    text: { type: "boolean", description: "info：是否文本内容（true 时可安全 read）" },
    extMismatch: { type: "boolean", description: "info：扩展名隐含分类与实际内容不符" },
  }),
  async execute(args, ctx) {
    const action = String(args.action ?? "")
    const path = ctx.resolvePath(String(args.path))
    // 安全模式：变更动作（copy/rename/move/mkdir/delete）限定用户目录内；info 只读不限
    if (ctx.safeMode && action !== "info") {
      const targets = action === "copy" || action === "move" ? [path, ctx.resolvePath(String(args.to ?? path))] : [path]
      const safeMsg = safeModeWriteCheck(targets, ctx)
      if (safeMsg) return { output: safeMsg }
    }
    if (action === "copy") {
      if (!args.to) return { output: "file 拒绝：copy 需要 to（目标路径，含目标文件名）。" }
      const to = ctx.resolvePath(String(args.to))
      const guardMsg = await ctx.writeGuard?.([path, to])
      if (guardMsg) return { output: guardMsg }
      try {
        if (ctx.readBinaryFile && ctx.writeBinaryFile) {
          const data = await ctx.readBinaryFile(path)
          if (data.byteLength > FILE_COPY_MAX_BYTES) {
            return { output: `file 拒绝：源文件过大（${data.byteLength} 字节，复制上限 ${FILE_COPY_MAX_BYTES}），请用 sh 命令复制。` }
          }
          await ctx.writeBinaryFile(to, data)
        } else {
          await ctx.writeFile(to, await ctx.readFile(path))
        }
      } catch (err) {
        return { output: `file copy 失败：${err instanceof Error ? err.message : String(err)}（请确认源文件存在且可读）` }
      }
      return { output: `已复制 ${args.path} → ${args.to}` }
    }
    if (action === "mkdir") {
      const guardMsg = await ctx.writeGuard?.([path])
      if (guardMsg) return { output: guardMsg }
      const { mkdir } = await import("node:fs/promises")
      await mkdir(path, { recursive: true })
      return { output: `已创建目录 ${args.path}（已存在时不报错、不改变现有内容）` }
    }
    if (action === "rename") {
      const newName = String(args.new_name ?? "").trim()
      if (!newName || newName.includes("/") || newName.includes("\\") || newName === "." || newName === "..") {
        return { output: "file 拒绝：rename 需要合法的 new_name（仅新名字、不含路径分隔符）；跨目录移动请用 action=move。" }
      }
      const to = join(dirname(path), newName)
      const guardMsg = await ctx.writeGuard?.([path, to])
      if (guardMsg) return { output: guardMsg }
      await ctx.moveFile(path, to)
      return { output: `已重命名 ${args.path} → ${newName}` }
    }
    if (action === "move") {
      if (!args.to) return { output: "file 拒绝：move 需要 to（目标路径，含目标文件名）。" }
      const to = ctx.resolvePath(String(args.to))
      const guardMsg = await ctx.writeGuard?.([path, to])
      if (guardMsg) return { output: guardMsg }
      await ctx.moveFile(path, to)
      return { output: `已移动 ${args.path} → ${args.to}` }
    }
    if (action === "delete") {
      const guardMsg = await ctx.writeGuard?.([path])
      if (guardMsg) return { output: guardMsg }
      await ctx.deleteFile(path)
      return { output: `已删除 ${args.path}` }
    }
    if (action === "info") {
      const { stat, readdir, open } = await import("node:fs/promises")
      let st
      try {
        st = await stat(path)
      } catch (err) {
        return { output: `file: 无法访问 ${args.path}（${err instanceof Error ? err.message : String(err)}）——不存在或无权限，可用 ls/glob 确认。` }
      }
      const modifiedAt = new Date(st.mtimeMs).toISOString()
      if (st.isDirectory()) {
        let entries = -1
        try {
          entries = (await readdir(path)).length
        } catch {
          // 无权限列举时保留 -1（输出省略条目数）
        }
        return {
          output: `${args.path}: 目录${entries >= 0 ? `，${entries} 个直接子条目` : ""}，修改时间 ${modifiedAt}`,
          data: { path: String(args.path), type: "目录", size: 0, isDir: true, modifiedAt, ...(entries >= 0 ? { entries } : {}) },
        }
      }
      const base = path.replace(/[\\/]/g, "/").split("/").pop() ?? ""
      const dot = base.lastIndexOf(".")
      const ext = dot > 0 ? base.slice(dot + 1).toLowerCase() : ""
      const extLabel = FILE_TYPE_BY_EXT[ext] ?? ""
      // 内容探测（类似 file 命令，读头部 1KB）：魔数 → UTF-8 文本（shebang/格式/编码）→ 疑似 GBK → 未知二进制
      if (st.size === 0) {
        return {
          output: `${args.path}: 空文件，修改时间 ${modifiedAt}`,
          data: { path: String(args.path), type: "空文件", size: 0, isDir: false, modifiedAt },
        }
      }
      const fh = await open(path, "r")
      const buf = Buffer.alloc(1024)
      const { bytesRead } = await fh.read(buf, 0, 1024, 0)
      await fh.close()
      const wholeFile = st.size <= 1024
      let type: string
      let kind: string
      let encoding: string | undefined
      const magic = sniffMagic(buf, ext)
      if (magic) {
        type = magic.type
        kind = magic.kind
        encoding = magic.encoding
      } else {
        const text = sniffText(buf, bytesRead, wholeFile)
        if (text) {
          kind = "text"
          encoding = text.encoding
          // 内容有更具体的判定（shebang/SVG/HTML/XML/JSON）用它；否则扩展名标签 + 编码组合，无扩展名泛称
          const specific = !/^(UTF-8 文本)$/.test(text.type)
          const encNote = text.encoding === "utf-8-bom" ? "UTF-8（BOM）" : "UTF-8"
          type = specific ? text.type : extLabel ? `${extLabel}（${encNote} 文本）` : `${encNote} 文本`
        } else if (sniffGbk(buf, bytesRead)) {
          kind = "text"
          encoding = "gbk"
          type = extLabel ? `${extLabel}（疑似 GBK/ANSI 编码，非 UTF-8——read 传 encoding=gbk 读取）` : "文本（疑似 GBK/ANSI 编码，非 UTF-8——read 传 encoding=gbk 读取）"
        } else {
          kind = "binary"
          type = extLabel ? `${extLabel}（二进制内容）` : looksBinary(buf, bytesRead) ? "二进制文件（未知格式）" : "未知格式（非 UTF-8，且无法识别魔数）"
        }
      }
      // 扩展名隐含分类与实际内容不符时显式提示（防误读/误传：模型据此不再盲 read 二进制）
      const extKind = EXT_KIND[ext]
      const mismatch = extKind && extKind !== kind && !(extKind === "image" && ext === "svg" && kind === "text")
      const mismatchNote = mismatch ? `（扩展名 .${ext} 与实际内容不符）` : ""
      return {
        output: `${args.path}: ${type}${mismatchNote}，${humanSize(st.size)}（${st.size} B），修改时间 ${modifiedAt}`,
        data: {
          path: String(args.path), type, size: st.size, isDir: false, modifiedAt,
          ...(encoding ? { encoding } : {}), ...(kind === "text" ? { text: true } : {}), ...(mismatch ? { extMismatch: true } : {}),
        },
      }
    }
    return { output: `file: 未知 action「${action}」，支持 copy/rename/move/mkdir/delete/info。` }
  },
}

/** 列表逻辑路径坐标候选：会话列表带 `tmp/` 前缀（UI/REST 契约），剥离前缀后的裸坐标一并匹配，
 *  使 path/include 过滤在「带/不带 tmp/ 前缀」两种写法下等价（统一路径基准后无需感知前缀）；
 *  项目上下文列表无前缀，仅原样候选。 */
function listPathCandidates(p: string): string[] {
  return p.startsWith("tmp/") ? [p, p.slice(4)] : [p]
}
/* ---------------- grep 引擎（ripgrep 优先 + 内置遍历回退） ---------------- */

/** 路径归一化键（统一 POSIX 分隔符 + Windows 大小写不敏感）：rg 回传的是自身遍历得到的路径，
 *  需与 ctx.resolvePath 解析出的绝对路径对得上（同一文件两种写法必须先归一再比对）。 */
function fsPathKey(p: string): string {
  const s = p.replace(/\\/g, "/")
  return process.platform === "win32" ? s.toLowerCase() : s
}

/** 引擎归一事件：命中行（hit=true）与上下文行（hit=false），按文件分组、行号升序。
 *  两个引擎都归一到本中间表示，渲染层（上限注记/上下文组/三键数据）完全共用。 */
interface GrepEvent {
  line: number
  text: string
  hit: boolean
}
interface GrepFileEvents {
  display: string
  events: GrepEvent[]
}

/** 引擎统一返回：files 非空即成功（可能是空数组——确实无命中）；error 非空交调用方换引擎。 */
interface GrepEngineResult {
  files: GrepFileEvents[]
  capped: boolean
  error?: string
}

/**
 * ripgrep 引擎：rg 直接扫真实文件系统（不把候选文件全文读进内存），结果按「绝对路径 → 显示路径」
 * allowlist 精确回填——**过滤语义仍由 ctx.listFiles() + include/exclude 决定**（两层分离：过滤权威不变、
 * 扫描提速；rg 视野 ⊇ 过滤结果，回填时只做收敛，不会漏命中）。
 *
 * 与内置引擎对齐的三处取舍（否则两引擎结果会静默漂移）：
 *  - `--hidden --no-ignore*`：内置遍历只跳过 WALK_SKIP_DIRS，既不读 .gitignore 也不跳过隐藏文件
 *  - `--max-count maxMatches+1`：多读一行即可判定 capped，与内置子进程匹配器同口径
 *  - `--max-filesize`：与内置的候选文件大小上限一致（超限文件本就不在 allowlist 内）
 * rg 不支持的正则语法（Rust 引擎无后向引用/环视）、超时、启动失败均返回 error 交调用方回退内置引擎。
 */
async function searchWithRipgrep(opts: {
  rgPath: string
  rootAbs: string
  /** 搜索目标：单文件内搜给该文件相对路径，否则给 path 子树（缺省整根 `.`）。 */
  target: string
  pattern: string
  literal: boolean
  ignoreCase: boolean
  before: number
  after: number
  maxMatches: number
  /** 候选文件大小上限（字节）：与调用方的候选过滤同口径（超限文件本就未进 allowlist）。 */
  maxFileBytes: number
  files: FileEntry[]
  resolveAbs: (display: string) => string
  /** 传给 rg 的排除目录（`-g !<dir>`）：与内置引擎的默认跳过规则同源。 */
  excludeDirs: string[]
}): Promise<GrepEngineResult> {
  const allow = new Map<string, string>()
  for (const f of opts.files) allow.set(fsPathKey(opts.resolveAbs(f.path)), f.path)
  const args = [
    "--json",
    "--no-messages",
    // 与内置引擎对齐：内置遍历只跳过 WALK_SKIP_DIRS、不读 .gitignore、不跳过隐藏文件
    "--hidden",
    "--no-ignore",
    "--no-ignore-vcs",
    "--no-ignore-parent",
    "--no-ignore-dot",
    "--no-ignore-global",
    "--max-filesize",
    String(opts.maxFileBytes),
    "--max-count",
    String(opts.maxMatches + 1),
  ]
  if (opts.ignoreCase) args.push("-i")
  if (opts.literal) args.push("-F")
  if (opts.before > 0) args.push("-B", String(opts.before))
  if (opts.after > 0) args.push("-A", String(opts.after))
  for (const d of opts.excludeDirs) args.push("-g", `!${d}`)
  args.push("-e", opts.pattern, opts.target || ".")

  const byDisplay = new Map<string, GrepFileEvents>()
  let total = 0
  let capped = false
  // summary 事件里的实际扫描文件数（仅正常跑完才有）：用于识别「rg 看不到候选文件」的情形
  let searched = -1
  const run = await runRipgrep(opts.rgPath, {
    cwd: opts.rootAbs,
    args,
    onLine: (line) => {
      if (!line) return
      let obj: { type?: string; data?: Record<string, unknown> }
      try {
        obj = JSON.parse(line) as { type?: string; data?: Record<string, unknown> }
      } catch {
        return // rg 正常输出全为行式 JSON；防御性忽略异常行
      }
      if (obj.type === "summary") {
        const stats = (obj.data as { stats?: { searches?: number } } | undefined)?.stats
        searched = Math.max(0, Math.floor(Number(stats?.searches ?? -1)))
        return
      }
      if (obj.type !== "match" && obj.type !== "context") return
      const d = obj.data as { path?: { text?: string }; lines?: { text?: string | null; bytes?: string }; line_number?: number } | undefined
      // rg 在 Windows 上以本地分隔符输出路径（`.\a.txt`）：先归一分隔符再剥 `./` 前缀
      const rel = (d?.path?.text ?? "").replace(/\\/g, "/").replace(/^\.\//, "")
      if (!rel) return
      const display = allow.get(fsPathKey(join(opts.rootAbs, rel)))
      if (!display) return // allowlist 之外（过滤层的范围比 rg 收窄时的边角）→ 丢弃
      const hit = obj.type === "match"
      // 非 UTF-8 行：rg 改给 base64 的 bytes（UTF-8 有损解码，与内置引擎按文本读取同效）
      let text = typeof d?.lines?.text === "string" ? d.lines.text : ""
      if (!text && typeof d?.lines?.bytes === "string") text = Buffer.from(d.lines.bytes, "base64").toString("utf8")
      // 上限判定先于记录：超限的那一条**不进入结果**（与内置匹配器只记 maxMatches 条同口径）——
      // 多读一条才发现超限，故同时确知「结果不完整」（capped）
      if (hit) {
        if (total >= opts.maxMatches) {
          capped = true
          return false
        }
        total++
      }
      let f = byDisplay.get(display)
      if (!f) {
        f = { display, events: [] }
        byDisplay.set(display, f)
      }
      f.events.push({ line: Math.max(1, Math.floor(Number(d?.line_number ?? 0))), text, hit })
      return undefined
    },
  })
  if (run.error) return { files: [], capped, error: run.error }
  // 退出码 2 = rg 报错（Rust 正则语法不支持 / 路径消失等）；code 为 null 且非主动停止 = 被外部杀掉，
  // 两种情况结果都可能不完整，交调用方回退内置引擎（宁可慢、不可错）
  if (!run.stopped && (run.code === 2 || run.code === null)) {
    return { files: [], capped, error: "rg 无法执行该 pattern（Rust 正则语法与 JS 不同：不支持后向引用/环视等）或被中断" }
  }
  // 候选非空、零命中、而 rg 一个文件都没扫到：ctx.listFiles 的坐标在磁盘上不存在（虚拟/陈旧清单）——
  // rg 看不见它们，只有内置引擎（走 ctx.readFile 抽象）能给出正确结果，交调用方回退
  if (!run.stopped && searched === 0 && total === 0 && opts.files.length > 0) {
    return { files: [], capped: false, error: "rg 未能访问到候选文件（列表与磁盘不一致）" }
  }
  return { files: [...byDisplay.values()], capped }
}

/**
 * 内置遍历引擎（rg 不可用或运行失败时的回退，也是「功能不降级」的兜底）：读候选文件内容 → 按行匹配
 * → 命中行号归一为事件流。两条匹配通道：
 *  - **literal（字面量）→ 进程内匹配**：转义后不含量词/交替，**只有一条匹配路径**，不存在回溯组合爆炸
 *    （回溯的本质是多条可能路径的指数组合）——故可安全进程内执行，省掉「内容序列化 + 跨进程搬运 +
 *    反序列化」的开销
 *  - **正则 → 子进程匹配**（灾难性回溯防护，见 GREP_MATCHER_TIMEOUT_MS 与 runGrepMatcher）：
 *    内容按 4MB 批经 stdin 送子进程
 * 读取按块**并发**（限额 16，文件顺序与串行版一致）：旧实现逐文件串行 await，是回退路径的主要耗时来源
 *  （实测 2058 文件 / 108MB：串行读 ~1.2s → 并发读 ~0.1s；跨进程搬运 108MB 另需 ~1.6s，故 literal
 *   走进程内后，回退路径从秒级降到百毫秒级）。
 */
async function searchWithBuiltin(opts: {
  ctx: ToolContext
  files: FileEntry[]
  pattern: string
  flags: string
  maxMatches: number
  before: number
  after: number
  /** literal 模式（pattern 为已转义字面量）→ 进程内匹配；false（正则）→ 子进程隔离匹配。 */
  literal: boolean
}): Promise<GrepEngineResult> {
  /** 读并发上限：块内并发、块间串行入批（顺序不变、瞬时内存受限于块大小）。 */
  const READ_CONCURRENCY = 16
  const hitFiles: Array<{ display: string; lines: string[]; hitIdx: number[] }> = []
  let capped = false
  let stop = false
  let totalHits = 0

  /** 读一个候选文件 → 行数组与字节数；不可读（二进制等）返回 null。行切分与 rg 引擎对齐。 */
  const load = async (f: FileEntry): Promise<{ display: string; lines: string[]; bytes: number } | null> => {
    let content: string
    try {
      content = await opts.ctx.readFile(opts.ctx.resolvePath(f.path))
    } catch {
      return null // 二进制等不可读文件跳过
    }
    // 二进制内容（NUL 字节）跳过：防乱码匹配行刷进上下文（同 grep 二进制检测语义）
    if (content.includes("\0")) return null
    // 行切分与 rg 引擎对齐：以换行结尾的文件**不产出末尾幻影空行**（否则 -A 上下文会多渲染一行
    // 文件中并不存在、只由末尾换行产生的空行；`^$` 之类的匹配也会因此在行尾多一处命中）
    const lines = content.endsWith("\n") ? content.slice(0, -1).split("\n") : content.split("\n")
    return { display: f.path, lines, bytes: content.length }
  }

  if (opts.literal) {
    // 字面量：进程内逐行匹配（转义后不含量词/交替 → 无回溯形态，不需要子进程隔离）
    const re = new RegExp(opts.pattern, opts.flags)
    for (let base = 0; base < opts.files.length; base += READ_CONCURRENCY) {
      const loaded = await Promise.all(opts.files.slice(base, base + READ_CONCURRENCY).map(load))
      for (const item of loaded) {
        if (!item) continue
        const hitIdx: number[] = []
        for (let i = 0; i < item.lines.length; i++) {
          if (!re.test(item.lines[i])) continue
          // 全局上限：超限的那一条**不进入结果**（与 rg 引擎同口径）
          if (totalHits >= opts.maxMatches) {
            capped = true
            stop = true
            break
          }
          totalHits++
          hitIdx.push(i)
        }
        if (hitIdx.length) hitFiles.push({ display: item.display, lines: item.lines, hitIdx })
        if (stop) break
      }
      if (stop) break
    }
  } else {
    // 正则：分批读 → 行数据送子进程匹配 → 命中行号回父进程渲染。批大小上限控制 stdin 载荷与瞬时内存；
    // 命中文件的行保留用于上下文渲染（受匹配上限约束）
    const BATCH_BYTES = 4 * 1024 * 1024
    let matcherError: string | null = null
    let batch: Array<{ display: string; lines: string[] }> = []
    let batchBytes = 0
    const flushBatch = async () => {
      if (!batch.length) return
      const sent = batch
      // 全局上限**跳批生效**（旧实现每批各自从 0 计数——大仓上批数多，累计命中可达上千，违背「全局 200」契约），
      // 额度 +1：多读一条才能判定 capped，且超限的那一条**不进入结果**（与 rg 引擎同口径）
      const r = await runGrepMatcher({
        pattern: opts.pattern,
        flags: opts.flags,
        maxMatches: Math.max(1, opts.maxMatches - totalHits + 1),
        files: sent,
      })
      batch = []
      batchBytes = 0
      if (r.error) {
        matcherError = r.error
        stop = true
        return
      }
      for (const [i, h] of (r.hits ?? []).entries()) {
        if (!h.hitIdx.length) continue
        const room = Math.max(0, opts.maxMatches - totalHits)
        const take = h.hitIdx.slice(0, room)
        totalHits += take.length
        if (take.length) hitFiles.push({ display: h.display, lines: sent[i]?.lines ?? [], hitIdx: take })
        if (take.length < h.hitIdx.length) {
          capped = true
          stop = true
        }
      }
      if (r.capped) {
        capped = true
        stop = true
      }
    }
    for (let base = 0; base < opts.files.length && !stop; base += READ_CONCURRENCY) {
      const loaded = await Promise.all(opts.files.slice(base, base + READ_CONCURRENCY).map(load))
      for (const item of loaded) {
        if (!item || stop) continue
        if (batchBytes + item.bytes > BATCH_BYTES) {
          await flushBatch()
          if (stop) break
        }
        batch.push({ display: item.display, lines: item.lines })
        batchBytes += item.bytes
      }
    }
    await flushBatch()
    if (matcherError) return { files: [], capped, error: matcherError }
  }
  // 归一为事件流（与 rg 引擎同一中间表示）：命中行 + 上下文行
  const out: GrepFileEvents[] = []
  for (const f of hitFiles) {
    const events: GrepEvent[] = []
    if (opts.before > 0 || opts.after > 0) {
      // 重叠区间合并（与既有上下文渲染口径一致）：命中行 hit=true、区间内其余行为上下文行
      const hitSet = new Set(f.hitIdx)
      const ranges: Array<[number, number]> = []
      for (const i of f.hitIdx) {
        const s = Math.max(0, i - opts.before)
        const e = Math.min(f.lines.length - 1, i + opts.after)
        const last = ranges[ranges.length - 1]
        if (last && s <= last[1] + 1) last[1] = Math.max(last[1], e)
        else ranges.push([s, e])
      }
      for (const [s, e] of ranges) {
        for (let i = s; i <= e; i++) events.push({ line: i + 1, text: f.lines[i] ?? "", hit: hitSet.has(i) })
      }
    } else {
      for (const i of f.hitIdx) events.push({ line: i + 1, text: f.lines[i] ?? "", hit: true })
    }
    out.push({ display: f.display, events })
  }
  return { files: out, capped }
}

export const grepTool: Tool = {
  name: "grep",
  label: "搜索中",
  description:
    "按正则表达式在会话工作目录（tmp/）中递归搜索文本内容，返回命中按文件分组（路径独占一行、其下 `行号: 匹配行`；路径带 tmp/ 前缀可直接用于 read 等文件工具）。宽泛摸底优先 output=files。node_modules/.git/dist 等大型目录默认跳过（显式 include 点名除外）。搜索含正则元字符的代码片段（如 foo.bar(）传 literal:true 按字面匹配。include/exclude 支持逗号分隔多模式与花括号（如 *.{ts,tsx}、tests/**,*.md）。匹配上限 200 处。文件大小上限：目录递归跳过超过 1MB 的文件，**显式指定单个文件时放宽到 8MB**。内置 ripgrep 优先，rg 不可用或其正则语法不支持该 pattern 时自动回退内置遍历引擎。",
  card: { titleParams: ["pattern"] },
  parameters: schema(
    {
      pattern: { type: "string" },
      path: { type: "string", description: "搜索起点：目录（递归）或单个文件（直接内搜）（默认 .；tmp/ 前缀可省略）" },
      ignore_case: { type: "boolean", description: "true 时大小写不敏感" },
      literal: { type: "boolean", description: "true 时按字面字符串匹配（正则元字符自动转义；默认 false 正则）" },
      output: { enum: ["content", "files", "count"], description: "结果形态（默认 content；大范围定位优先 files，只看命中文件不刷内容）" },
      context: { type: "integer", description: "匹配行前后各附上下文行数（0-10，默认 0；仅 content 模式；行前缀 `行号: ` / `行号- `，不连续处 -- 分隔，同 grep -n -C）" },
      context_before: { type: "integer", description: "匹配行**前**附上下文行数（0-10，同 grep -B）" },
      context_after: { type: "integer", description: "匹配行**后**附上下文行数（0-10，同 grep -A——看定义后的实现体常用）" },
      include: { type: "string", description: "文件路径 glob 过滤（如 *.ts、src/**、*.{ts,tsx}，逗号分隔多模式；** 跨目录、* 任意、? 单字符、{a,b} 交替）" },
      exclude: { type: "string", description: "排除的路径 glob（同 include 语法，命中即排除；无 / 的模式按目录/文件名匹配任意层级）" },
      head_limit: { type: "integer", description: "匹配上限（默认 200；达上限结果标 truncated——files/count 计数同口径截断）" },
    },
    ["pattern"],
  ),
  outputSchema: schema(
    {
      mode: { type: "string", enum: ["content", "files", "count"], description: "本次结果形态（主键）" },
      matches: {
        type: "array",
        description: "匹配列表（mode=content 为主；其余模式为空数组）",
        items: schema({ file: { type: "string" }, line: { type: "integer", description: "行号（1 起始）" }, text: { type: "string", description: "匹配行（去除首尾空白，截取前 200 字符）" } }, ["file", "line", "text"]),
      },
      files: { type: "array", description: "命中文件列表（mode=files 为主；content/count 模式下为同一结果的文件视图）", items: { type: "string" } },
      counts: { type: "array", description: "每文件命中行数（mode=count 为主，按命中数降序；content/files 模式下为同一结果的计数视图）", items: schema({ file: { type: "string" }, count: { type: "integer" } }, ["file", "count"]) },
      truncated: { type: "boolean", description: "是否达到匹配上限（结果可能不完整）" },
      engine: { type: "string", enum: ["rg", "builtin"], description: "本次实际所用的搜索引擎：rg=内置 ripgrep（默认）/ builtin=内置遍历回退（rg 不可用或其正则语法不支持该 pattern 时）" },
    },
    ["mode"],
  ),
  async execute(args, ctx) {
    const rawPattern = String(args.pattern)
    // literal 固定字符串模式：正则元字符转义后按字面匹配（默认正则）
    const pattern = args.literal === true ? rawPattern.replace(/[.*+?^${}()|[\]\\]/g, "\\$&") : rawPattern
    // 正则合法性预检（实际匹配在子进程，见 runGrepMatcher）
    try {
      new RegExp(pattern, args.ignore_case ? "i" : "")
    } catch {
      return { output: `grep: 无效正则: ${args.pattern}` }
    }
    const mode = args.output === "files" || args.output === "count" ? args.output : "content"
    const ctxLine = (v: unknown): number | null => (v == null ? null : Math.max(0, Math.min(10, Math.floor(Number(v) || 0))))
    const context = ctxLine(args.context) ?? 0
    // 非对称上下文（-B/-A）：指定时覆盖 context 的对应侧
    const before = ctxLine(args.context_before) ?? context
    const after = ctxLine(args.context_after) ?? context
    const maxMatches = Math.max(1, Math.min(GREP_MAX_MATCHES, Math.floor(Number(args.head_limit) || GREP_MAX_MATCHES)))
    const includeRes = globFilters(args.include)
    const includeRaw = args.include ? String(args.include) : ""
    const excludeRes = globFilters(args.exclude)
    // 引擎选择：内置 ripgrep 优先（随包分发、无需系统安装，见 core/support/ripgrep.ts）——rg 直接扫真实文件
    // 系统、不把候选文件全文读进内存（gebai 仓库根搜索实测 20s+ → 亚秒级）；不可用或运行失败回退内置遍历
    // 引擎（只降速不降级，逃生口见 GEBAI_GREP_ENGINE）
    const pref = grepEnginePreference()
    const rgPath = pref === "builtin" ? null : await resolveRipgrep()
    const engineLabel: "rg" | "builtin" = rgPath ? "rg" : "builtin"
    if (pref === "rg" && !rgPath) {
      return {
        output:
          "grep: 内置 ripgrep 不可用（GEBAI_GREP_ENGINE=rg 要求 rg 可用）——请运行 packages/server/scripts/build-rg-embed.ts 生成内置产物，" +
          "或置 GEBAI_RG_PATH 指向 rg 可执行体；置 GEBAI_GREP_ENGINE=auto 可回退内置引擎",
        data: { mode, matches: [], files: [], counts: [], engine: "builtin" },
      }
    }
    const path = args.path ? String(args.path).replace(/\\/g, "/") : ""
    // path 统一经 resolvePath 解析归一化（同 glob：显式传 "." 与省略等价、tmp/ 前缀可省略）
    let relPath = ""
    let outside: FileEntry[] | undefined
    if (path) {
      const root = ctx.resolvePath(".")
      const resolved = ctx.resolvePath(path)
      const rel = relative(root, resolved).replace(/\\/g, "/")
      if (rel === ".." || rel.startsWith("../") || isAbsolute(rel)) {
        // tmp/项目根外路径：本地模式与 read 同款自由度，按给定 path 前缀实际遍历搜索；沙箱部署模式仍拒绝越界
        if (ctx.sandboxed) return { output: "（无匹配文件）", data: { mode, matches: [], files: [], counts: [], engine: engineLabel } }
        outside = await walkDirFiles(resolved, path.replace(/\/+$/, ""))
        if (!outside.length) return { output: `grep: 路径不存在或无可搜文件: ${path}`, data: { mode, matches: [], files: [], counts: [], engine: engineLabel } }
      } else relPath = rel === "." ? "" : rel.replace(/\/+$/, "")
    }
    const prefix = relPath ? `${relPath}/` : ""
    const listing = outside ?? (await ctx.listFiles())
    // path 精确命中单文件时直接内搜该文件（grep 传文件语义），否则按目录前缀过滤（范围外已按给定 path 定界）
    const exact = !outside && relPath ? listing.find((f) => !f.isDir && listPathCandidates(f.path).includes(relPath)) : undefined
    // 大小上限：目录递归搜索用紧凑上限（候选可达上万，防大量大文件拖慢整体）；**显式指名单个文件**时
    // 放宽到 read 同口径——调用方已指名要搜的文件，因体积被静默跳过（报「无匹配」）最违背预期
    const sizeLimit = exact ? READ_MAX_FILE_BYTES : GREP_MAX_FILE_BYTES
    if (exact && exact.size > sizeLimit) {
      return { output: `grep: 文件过大（${exact.size} 字节，上限 ${sizeLimit}）——请用 read 的 offset/limit 分段读取定位`, data: { mode, matches: [], files: [], counts: [], engine: engineLabel } }
    }
    // 目录搜索时被大小上限挡下的文件数：输出末尾附提示，使「跳过」与「确实无命中」可区分
    let skippedLarge = 0
    const files = (exact ? [exact] : listing).filter((f) => {
      if (f.isDir) return false
      if (f.size > sizeLimit) {
        skippedLarge++
        return false
      }
      const cs = listPathCandidates(f.path)
      if (prefix && !exact && !cs.some((c) => c.startsWith(prefix))) return false
      if (includeRes && !globMatchAny(includeRes, cs)) return false
      if (excludeRes && globMatchAny(excludeRes, cs)) return false
      // 默认排除大型/生成目录（node_modules/.git/dist 等；include 原文显式点名该目录时不排除，单文件内搜不受限）
      if (!exact && isDefaultExcluded(cs, includeRaw)) return false
      return true
    })
    const sizeNote =
      skippedLarge > 0
        ? `\n注：另有 ${skippedLarge} 个 >${Math.round(sizeLimit / 1024)}KB 文件未搜（要搜请直接指定其路径，单文件上限 ${Math.round(READ_MAX_FILE_BYTES / 1024 / 1024)}MB）`
        : ""
    if (!files.length) return { output: `（无匹配文件）${sizeNote}`, data: { mode, matches: [], files: [], counts: [], engine: engineLabel } }
    // 引擎调度：rg 优先（rg 视野 ⊇ 过滤结果，回填时按 allowlist 收敛）；运行失败则回退内置遍历，
    // engine 如实反映**实际所用**引擎（可观测：rg 不可用/不支持的正则会静默回退，但不掩盖给调用方）
    const rootAbs = outside ? ctx.resolvePath(path) : ctx.resolvePath(".")
    let result: GrepEngineResult | null = null
    let engine: "rg" | "builtin" = "builtin"
    if (rgPath) {
      // 搜索目标：单文件内搜直接给该文件（避免为一次内搜扫全树），否则给 path 子树（缺省整根）
      const relTarget = exact ? relative(rootAbs, ctx.resolvePath(exact.path)).replace(/\\/g, "/") : relPath
      const target = relTarget && !relTarget.startsWith("../") && !isAbsolute(relTarget) ? relTarget : "."
      const r = await searchWithRipgrep({
        rgPath,
        rootAbs,
        target,
        pattern: rawPattern,
        // literal 由 rg 的 -F 承担，此处必须传**未转义**原文（转义后的 pattern 只给内置引擎用）
        literal: args.literal === true,
        ignoreCase: args.ignore_case === true,
        before,
        after,
        maxMatches,
        maxFileBytes: sizeLimit,
        files,
        resolveAbs: (d) => ctx.resolvePath(d),
        // 默认跳过大型/生成目录（与内置引擎同款规则：include 显式点名该目录时不排除；单文件内搜无需）
        excludeDirs: exact ? [] : [...WALK_SKIP_DIRS].filter((d) => !includeRaw.includes(d)),
      })
      if (!r.error) {
        result = r
        engine = "rg"
      }
    }
    if (!result) {
      result = await searchWithBuiltin({
        ctx,
        files,
        pattern,
        flags: args.ignore_case ? "i" : "",
        maxMatches,
        before,
        after,
        literal: args.literal === true,
      })
    }
    if (result.error) return { output: `grep: ${result.error}`, data: { mode, matches: [], files: [], counts: [], engine } }
    const capped = result.capped
    // 渲染（两引擎共用事件流）：文件块按显示路径排序——输出顺序与引擎无关、跨次运行稳定
    const ordered = [...result.files].sort((a, b) => a.display.localeCompare(b.display))
    const matches: Array<{ file: string; line: number; text: string }> = []
    // content 模式渲染行（含 context 组）；非 content 模式按文件聚合命中数
    const blocks: string[] = []
    const fileCounts: Array<{ file: string; count: number }> = []
    for (const f of ordered) {
      // 行级匹配与文件计数在**所有模式**下都收集（三键齐备的数据基础；总数受 maxMatches 上限约束）
      fileCounts.push({ file: f.display, count: f.events.filter((e) => e.hit).length })
      for (const e of f.events) {
        if (e.hit) matches.push({ file: f.display, line: e.line, text: e.text.trim().slice(0, 200) })
      }
      if (mode !== "content" || !f.events.length) continue
      // heading 分组（同 ripgrep --heading）：文件路径独占一行（可直接用于 read 等文件工具），
      // 其下按行渲染「行号: 命中行」/「行号- 上下文行」——逐行重复完整路径是纯冗余
      // （实测历史会话中匹配行的路径前缀占其字符数的 49%）。
      blocks.push(f.display)
      let prev = -2
      for (const e of f.events) {
        if (before > 0 || after > 0) {
          // 上下文模式：事件流已按行升序，不连续处 -- 分隔（同 grep -C 的组语义；可非对称）
          if (prev !== -2 && e.line !== prev + 1) blocks.push("--")
        }
        blocks.push(`${e.line}${e.hit ? ": " : "- "}${e.text.trim().slice(0, 200)}`)
        prev = e.line
      }
    }
    // 三键齐备：任何模式都同时给出 matches（行级）/ files（文件清单）/ counts（每文件命中数）——
    // 此前各模式只给主键（content→matches / files→files / count→counts），调用方（js 编排/子 agent）
    // 统一按 `data.matches` 读取时，files/count 模式会静默得到空数组，把「未找到」误判为「不存在」。
    const capNote = (capped ? "\n…（已达匹配上限，结果不完整；可缩 pattern/path/include 或提 head_limit）" : "") + sizeNote
    const sortCounts = (list: Array<{ file: string; count: number }>) => [...list].sort((a, b) => b.count - a.count || a.file.localeCompare(b.file))
    const counts = sortCounts(fileCounts)
    const fl = counts.map((c) => c.file)
    if (mode === "files") {
      if (!fl.length) return { output: "（无匹配）", data: { mode, matches: [], files: [], counts: [], engine } }
      return { ...(await truncate(fl.join("\n") + capNote, "grep", ctx)), data: { mode, matches, files: fl, counts, truncated: capped, engine } }
    }
    if (mode === "count") {
      if (!counts.length) return { output: "（无匹配）", data: { mode, matches: [], files: [], counts: [], engine } }
      return { ...(await truncate(counts.map((c) => `${c.file}: ${c.count}`).join("\n") + capNote, "grep", ctx)), data: { mode, matches, files: fl, counts, truncated: capped, engine } }
    }
    if (!matches.length) return { output: `（无匹配）${sizeNote}`, data: { mode, matches: [], files: [], counts: [], engine } }
    const truncated = await truncate(blocks.join("\n") + capNote, "grep", ctx)
    return { ...truncated, data: { mode, matches, files: fl, counts, truncated: capped, engine } }
  },
}

/** 花括号展开（支持嵌套）：`*.{ts,tsx}` → [`*.ts`, `*.tsx`]；无花括号/不闭合原样返回。 */
function expandBraces(pattern: string): string[] {
  const start = pattern.indexOf("{")
  if (start < 0) return [pattern]
  let depth = 0
  let end = -1
  for (let i = start; i < pattern.length; i++) {
    if (pattern[i] === "{") depth++
    else if (pattern[i] === "}") {
      if (--depth === 0) {
        end = i
        break
      }
    }
  }
  if (end < 0) return [pattern]
  // 顶层逗号分割（嵌套花括号内的逗号不分割）
  const parts: string[] = []
  let d = 0
  let cur = ""
  for (const ch of pattern.slice(start + 1, end)) {
    if (ch === "{") d++
    else if (ch === "}") d--
    if (ch === "," && d === 0) {
      parts.push(cur)
      cur = ""
      continue
    }
    cur += ch
  }
  parts.push(cur)
  const out: string[] = []
  for (const p of parts) out.push(...expandBraces(pattern.slice(0, start) + p + pattern.slice(end + 1)))
  return out
}

/** glob 模式转正则：星号与双星号 → 任意字符（跨目录层级，本工具按「递归查找」契约设计），`?` → 单字符，
 *  `{a,b}` 花括号交替展开为多候选。
 *  **双星号后紧跟斜杠时特判为零层或多层目录前缀**（`(?:.*` 与斜杠收尾的 `)?` 组，语义与
 *  core/fs/service.ts 的 globToRegExp 对齐）——旧实现把该斜杠当字面量，于是
 *  「双星号 + 斜杠 + 星号」这类模式要求至少一层真实目录：工具自身描述里的示例模式
 *  「双星号 + 斜杠 + test/星号.js」匹配不到根级 test/ 目录，把 path 限定到子目录后
 *  用递归模式也查不到该目录的直接子文件（返回 0 个）。 */
function globToRegExp(pattern: string): RegExp {
  const parts = expandBraces(pattern).map((v) => {
    let out = ""
    for (let i = 0; i < v.length; i++) {
      const c = v[i]
      if (c === "*") {
        if (v[i + 1] === "*" && v[i + 2] === "/") {
          // `**/`：零层或多层目录前缀（旧实现把 / 当字面量要求，导致根级文件永不命中）
          out += "(?:.*/)?"
          i += 2
        } else {
          out += ".*"
          if (v[i + 1] === "*") i++
        }
      } else if (c === "?") out += "."
      else out += c.replace(/[.+^${}()|[\]\\]/g, "\\$&")
    }
    return out
  })
  return new RegExp(`^(?:${parts.join("|")})$`)
}

/** include/exclude 过滤器列表（逗号分隔多模式 + 各自花括号展开，任一命中即匹配）；空/未传返回 null。 */
function globFilters(v: unknown): RegExp[] | null {
  const s = v == null ? "" : String(v).trim()
  if (!s) return null
  // 顶层逗号分割（花括号内的逗号是交替项不分割），再各自花括号展开
  const pats: string[] = []
  let d = 0
  let cur = ""
  for (const ch of s) {
    if (ch === "{") d++
    else if (ch === "}") d = Math.max(0, d - 1)
    if (ch === "," && d === 0) {
      pats.push(cur)
      cur = ""
      continue
    }
    cur += ch
  }
  pats.push(cur)
  const out: RegExp[] = []
  for (const p of pats.map((x) => x.trim()).filter(Boolean)) out.push(...expandBraces(p).map(globToRegExp))
  return out.length ? out : null
}

/** glob 过滤匹配（include/exclude 共用）：候选相对路径整条或任一路径段（含文件名）命中任一模式即真
 *  ——含 `/` 的模式只能整条命中（锚定正则含 / 不可能匹配单段），无 `/` 的模式（如 dist、*.log）按段命中（同 rg --glob 语义）。 */
function globMatchAny(filters: RegExp[], candidates: string[]): boolean {
  return candidates.some((c) => filters.some((re) => re.test(c) || c.split("/").some((seg) => re.test(seg))))
}

/** 默认排除判定：路径任一段命中 WALK_SKIP_DIRS（node_modules/.git/dist 等大型目录）且 include/pattern 原文未显式点名该目录。 */
function isDefaultExcluded(candidates: string[], rawPattern: string): boolean {
  return candidates.some((c) => c.split("/").some((seg) => WALK_SKIP_DIRS.has(seg) && !rawPattern.includes(seg)))
}
export const globTool: Tool = {
  name: "glob",
  label: "找文件中",
  description:
    "按文件名模式（glob，如 *.ts、**/test/*.js、*.{ts,tsx}——花括号交替）递归查找文件，返回相对路径（带 tmp/ 前缀，可直接用于 read 等文件工具）。node_modules/.git/dist 等大型目录默认跳过（模式显式点名除外）。path 可限定起点，也支持 tmp/ 外的绝对/相对路径（本地模式实际遍历该目录）。",
  card: { titleParams: ["pattern"] },
  parameters: schema(
    {
      pattern: { type: "string", description: "文件名 glob 模式（** 跨目录、* 任意、? 单字符、{a,b} 交替；`**/*.ts` 同时命中根级与子目录）" },
      path: { type: "string", description: "搜索起点（默认 .；本地模式可传 tmp/ 外绝对/相对路径）" },
      exclude: { type: "string", description: "排除的路径 glob（逗号分隔多模式；与 grep exclude 同语法——无 / 的模式按目录/文件名匹配任意层级）" },
    },
    ["pattern"],
  ),
  outputSchema: schema({
    files: { type: "array", items: { type: "string" }, description: "匹配文件相对路径（最多 200 个）" },
    total: { type: "integer", description: "匹配总数（可能大于 files 长度）" },
  }, ["files", "total"]),
  async execute(args, ctx) {
    const rawPattern = String(args.pattern ?? "")
    const re = globToRegExp(rawPattern)
    const excludeRes = globFilters(args.exclude)
    const path = args.path ? String(args.path).replace(/\\/g, "/") : ""
    // path 统一经 resolvePath 解析（与 read/write/ls 一致：相对路径基于会话工作目录 tmp/，tmp/ 前缀可省略；
    // 项目上下文基于项目根），解析回基准相对逻辑路径后与列表坐标做前缀匹配（沙箱模式拒绝越界路径）
    let prefix = ""
    let outside: FileEntry[] | undefined
    if (path) {
      const root = ctx.resolvePath(".")
      const resolved = ctx.resolvePath(path)
      const rel = relative(root, resolved).replace(/\\/g, "/")
      if (rel === ".." || rel.startsWith("../") || isAbsolute(rel)) {
        // tmp/项目根外路径：本地模式与 read/grep 同款自由度，按给定 path 前缀**实际遍历**（walkDirFiles：
        // 跳过 node_modules/.git/dist 等大型/生成目录、深度上限 10，与 code/explore 项目遍历同一实现），
        // 结果路径带给定前缀可直接用于 read；沙箱部署模式仍拒绝越界
        if (ctx.sandboxed) return { output: "（无匹配文件）", data: { files: [], total: 0 } }
        outside = await walkDirFiles(resolved, path.replace(/\/+$/, ""))
        // 路径不存在或无可列文件：**明确报错**——旧实现这里直接返回「（无匹配文件）」，与「目录存在但无匹配」
        // 完全同义，调用方（含模型）会把「访问不到」误判为「不存在」（与 grep 的 tmp 外路径三态提示对齐）
        if (!outside.length) return { output: `glob: 路径不存在或无可列文件: ${path}`, data: { files: [], total: 0 } }
      } else prefix = !rel || rel === "." ? "" : `${rel.replace(/\/+$/, "")}/`
    }
    // 范围外已由 walkDirFiles 按给定 path 定界（其输出带该前缀），故此时 prefix 为空、只做模式与排除过滤；
    // 范围外的模式/exclude 统一按「相对给定 path 的路径」判定——与会话内的相对坐标语义一致
    // （否则 exclude: "src/**" 这类含分隔符的模式对绝对路径永不命中，出现「排除静默不生效」）；
    // path 指向**单个文件**时 walkDirFiles 只回一条且等于给足路径本身（不以「目录/」开头），此处退化为
    // 文件名判定（与 grep 的单文件内搜语义对齐）
    const outsideBase = outside ? `${path.replace(/\/+$/, "")}/` : ""
    const files = (outside ?? (await ctx.listFiles()))
      .filter((f) => !f.isDir)
      .map((f) => f.path)
      .filter((p) => {
        const cs = outside
          ? [p.startsWith(outsideBase) ? p.slice(outsideBase.length) : (p.split("/").pop() ?? p)]
          : listPathCandidates(p)
        return cs.some((c) => {
          const rel = prefix ? c.slice(prefix.length) : c
          return (prefix ? c.startsWith(prefix) : true) && re.test(rel)
        }) && !(excludeRes && globMatchAny(excludeRes, cs)) && !isDefaultExcluded(cs, rawPattern)
      })
    // total 恒给（outputSchema 声明 files/total 必填，旧实现空结果缺 total）
    if (!files.length) return { output: "（无匹配文件）", data: { files: [], total: 0 } }
    const listed = files.slice(0, 200)
    return { output: listed.join("\n"), data: { files: listed, total: files.length } }
  },
}
/** 统计 needle 在 content 中的非重叠出现位置（起始索引），limit 后截断（防巨量匹配耗尽内存）。 */
function findOccurrences(content: string, needle: string, limit = 1000): number[] {
  const out: number[] = []
  let i = content.indexOf(needle)
  while (i >= 0 && out.length < limit) {
    out.push(i)
    i = content.indexOf(needle, i + needle.length)
  }
  return out
}

/** 空白归一化（近似匹配提示用）：所有空白段完全移除（token 序列比对，与 fuzzyWhitespaceMatches
 *  同口径——多打/漏打空白均归一为同一结果，双向近似判定）。 */
function collapseWhitespace(s: string): string {
  return s.replace(/\s+/g, "")
}

/** 空白容错匹配：old_string 按非空白字符序列转成正则（每个空白段 → \s+），
 *  在 source 中查找命中——模型抄写时多打/漏打空格、缩进不一致、全角/行尾差异
 *  均能命中（非空白字符仍须全字面一致）。返回全部命中区间（LF 归一坐标）。 */
function fuzzyWhitespaceMatches(source: string, needle: string): Array<{ start: number; end: number }> {
  // 字符级双向容错：去掉全部空白后的字符序列转正则（字符间 \\s*，每字符转义）——
  // needle 多空白或 source 多空白（含 CJK 文本内漏/多空格、缩进/行尾差异）均命中；
  // 仍要求唯一命中才采用（多处命中报错不盲替换），误报面可控
  const chars = [...needle.replace(/\s+/g, "")].map((c) => c.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"))
  if (!chars.length) return []
  const rx = new RegExp(chars.join("\\s*"), "g")
  const out: Array<{ start: number; end: number }> = []
  for (let m = rx.exec(source); m && out.length < 100; m = rx.exec(source)) {
    out.push({ start: m.index, end: m.index + m[0].length })
    rx.lastIndex = m.index + m[0].length
  }
  return out
}

/** 首个分歧点定位：逐字符比对到失配处，返回两侧上下文（供错误信息指出分歧位置）。
 *  共同前缀 <4 字符时无法给出有意义分歧点（返回 null）。 */
function firstDivergence(source: string, needle: string): string | null {
  let i = 0
  while (i < needle.length && source.includes(needle.slice(0, i + 1))) i++
  if (i < 4) return null
  const ctxLeft = needle.slice(Math.max(0, i - 20), i)
  const ctxRight = needle.slice(i, i + 20)
  return `分歧起点约在「…${ctxLeft}◀${ctxRight}…」（第 ${i} 个字符处起与文件不一致）`
}

/** 行号前缀剥离：每行开头的「空白 + 数字 + 制表符」（read 默认行号输出形态）。
 *  仅在精确匹配失败后作为修正手段尝试——精确匹配优先，TSV 等含合法数字前缀的内容不受影响。 */
function stripLineNumberPrefixes(s: string): { text: string; changed: boolean } {
  let changed = false
  const text = s
    .split("\n")
    .map((l) => {
      const m = /^[ \t]*\d+\t/.exec(l)
      if (!m) return l
      changed = true
      return l.slice(m[0].length)
    })
    .join("\n")
  return { text, changed }
}

/** 一组起始位置对应的行号（1 起始，按入参顺序返回；单趟扫描，replace_all 的千级匹配不退化）。 */
function lineNumbersFor(text: string, starts: number[]): number[] {
  const order = starts.map((s, i) => [s, i] as const).sort((a, b) => a[0] - b[0])
  const res = new Array<number>(starts.length)
  let line = 1
  let cursor = 0
  for (const [start, i] of order) {
    while (cursor < start) {
      if (text.charCodeAt(cursor) === 10) line++
      cursor++
    }
    res[i] = line
  }
  return res
}

/** 正则替换模板展开：$& 整段匹配、$1..$9 捕获组（未参与匹配为空串）、$$ 字面 $；其余 $ 序列原样保留。 */
function expandRegexReplacement(template: string, whole: string, groups: Array<string | null>): string {
  return template.replace(/\$(\$|&|[1-9])/g, (_raw, g: string) => {
    if (g === "$") return "$"
    if (g === "&") return whole
    const v = groups[Number(g) - 1]
    return v == null ? "" : v
  })
}

/** 字节序列相等判定（内容无变化时不落盘）。 */
function sameBytes(a: Uint8Array, b: Uint8Array): boolean {
  if (a.length !== b.length) return false
  for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false
  return true
}

/** edit 的**虚拟文档段**：orig = 源文本（LF 归一坐标）切片；ins = 某编辑项替换生成的内容，
 *  携带它覆盖的源文本区间（同 LF 归一坐标；纯插入时 srcStart 与 srcEnd 相等）。段列表让「已应用的
 *  替换」与「尚未触碰的源文本」共存，编辑项按序在其上匹配——先改大块、再补改块内一处（后项原文
 *  落在前项替换结果里）这一常见写法因此不再报区间交叠。 */
type EditSeg =
  | { kind: "orig"; start: number; end: number }
  | { kind: "ins"; text: string; srcStart: number; srcEnd: number; item: number }

function segLen(s: EditSeg): number {
  return s.kind === "orig" ? s.end - s.start : s.text.length
}

/** 段列表 → 当前文本（LF 归一）。 */
function segsText(segs: EditSeg[], source: string): string {
  let out = ""
  for (const s of segs) out += s.kind === "orig" ? source.slice(s.start, s.end) : s.text
  return out
}

/** 段内 [a,b) 子段（段内偏移）。ins 子段保留整段覆盖的源区间——被切开的同级 ins 段在合并时
 *  源区间取并，故各自保留原值即等价。 */
function subSeg(s: EditSeg, a: number, b: number): EditSeg {
  if (s.kind === "orig") return { kind: "orig", start: s.start + a, end: s.start + b }
  return { kind: "ins", text: s.text.slice(a, b), srcStart: s.srcStart, srcEnd: s.srcEnd, item: s.item }
}

/** 相邻同类段合并：orig 仅当源区间相接；ins 恒可合（文本相接、源区间取并、来源项取较小者）。
 *  合并 ins 段只为减少段数——拼接写回时「替换文本 + 其覆盖源区间」的语义不变。 */
function coalesceSegs(segs: EditSeg[]): EditSeg[] {
  const out: EditSeg[] = []
  for (const s of segs) {
    if (!segLen(s)) continue
    const last = out[out.length - 1]
    if (last?.kind === "orig" && s.kind === "orig" && last.end === s.start) {
      out[out.length - 1] = { kind: "orig", start: last.start, end: s.end }
      continue
    }
    if (last?.kind === "ins" && s.kind === "ins") {
      out[out.length - 1] = {
        kind: "ins",
        text: last.text + s.text,
        srcStart: Math.min(last.srcStart, s.srcStart),
        srcEnd: Math.max(last.srcEnd, s.srcEnd),
        item: Math.min(last.item, s.item),
      }
      continue
    }
    out.push({ ...s })
  }
  return out
}

/** 在段列表上应用一组**升序且互不重叠**的替换区间（当前文本坐标）：区间覆盖的源内容被丢弃、
 *  由替换文本取代（覆盖到的源区间取并记入新 ins 段）；区间整个落在既有 ins 段内时，该段文本
 *  被就地改写而**保留其覆盖的源区间**（后项嵌在前项替换结果里，语义上仍在改同一处原文）。 */
function applySegSpans(
  segs: EditSeg[],
  spans: Array<{ start: number; end: number; text: string }>,
  item: number,
): EditSeg[] {
  // ① 在全部区间边界处切段：使每个区间恰好由整数个段构成
  const cuts = new Set<number>()
  for (const sp of spans) {
    cuts.add(sp.start)
    cuts.add(sp.end)
  }
  const work: EditSeg[] = []
  let pos = 0
  for (const seg of segs) {
    const len = segLen(seg)
    const rel = [0, len]
    for (const c of cuts) if (c > pos && c < pos + len) rel.push(c - pos)
    rel.sort((a, b) => a - b)
    for (let i = 0; i < rel.length - 1; i++) work.push(subSeg(seg, rel[i]!, rel[i + 1]!))
    pos += len
  }
  // ② 丢弃区间覆盖的段（累计其源区间），在区间末尾插入替换段
  const out: EditSeg[] = []
  let si = 0
  let cur: (typeof spans)[number] | null = null
  let srcStart = 0
  let srcEnd = 0
  pos = 0
  for (const seg of work) {
    const len = segLen(seg)
    const s = pos
    const e = pos + len
    while (si < spans.length && spans[si]!.end <= s) si++
    const sp = si < spans.length ? spans[si]! : null
    if (!sp || sp.start > s || e > sp.end) {
      out.push(seg)
      pos = e
      continue
    }
    if (cur !== sp) {
      cur = sp
      srcStart = Number.POSITIVE_INFINITY
      srcEnd = Number.NEGATIVE_INFINITY
    }
    srcStart = Math.min(srcStart, seg.kind === "orig" ? seg.start : seg.srcStart)
    srcEnd = Math.max(srcEnd, seg.kind === "orig" ? seg.end : seg.srcEnd)
    if (e === sp.end) {
      out.push({ kind: "ins", text: sp.text, srcStart, srcEnd, item })
      cur = null
    }
    pos = e
  }
  return coalesceSegs(out)
}

/** 当前文本位置 → 源文本（LF 归一）位置：orig 段精确映射，ins 段取其覆盖区间的起点（源侧锚点，
 *  行号回报据此落回原文件的可读位置）。 */
function segsPosToSource(segs: EditSeg[], positions: number[], source: string): number[] {
  const order = positions.map((p, i) => [p, i] as const).sort((a, b) => a[0] - b[0])
  const res = new Array<number>(positions.length).fill(source.length)
  let oi = 0
  let pos = 0
  for (const seg of segs) {
    const len = segLen(seg)
    while (oi < order.length && order[oi]![0] <= pos + len) {
      const [p, i] = order[oi]!
      if (p >= pos) res[i] = seg.kind === "orig" ? seg.start + Math.min(p - pos, len) : seg.srcStart
      oi++
    }
    pos += len
  }
  return res
}

/** 匹配区间是否落在既有 ins 段内：返回来源编辑项序号（1 起始；未落入为 0）——用于「已按序合并应用」注记。 */
function insItemAt(segs: EditSeg[], spans: Array<{ start: number; end: number }>): number {
  let hit = 0
  let pos = 0
  for (const seg of segs) {
    const len = segLen(seg)
    if (seg.kind === "ins" && spans.some((sp) => sp.start < pos + len && pos < sp.end)) hit = Math.max(hit, seg.item)
    pos += len
  }
  return hit
}

/** edit 单个编辑项：old_string（字面）与 pattern（正则）二选一。 */
interface EditItem {
  old_string?: string
  pattern?: string
  regex_flags?: string
  new_string?: string
  replace_all?: boolean
}

export const editTool: Tool = {
  name: "edit",
  label: "修改中",
  description:
    "精确修改文件：old_string → new_string 定点替换（或 pattern 正则），可一次多处、整体原子落盘；编辑项按序应用——后一项在前几项应用后的内容上匹配，因此原文落在前项改写范围内也能继续改（自动合并，无需自己拼一个大编辑项）。目标文件须本会话已 read（防盲改）；编码与行尾自适应（UTF-8 文件写回时**清掉 BOM**，UTF-16 的 BOM 保留）；old_string 误携行号前缀时自动剥离。大文件改动用本工具或 write 分段，不要 read 全文后整体 write。",
  card: { titleParams: ["path"], args: "edits", codeField: "edits", file: "path" },
  parameters: schema(
    {
      path: { type: "string" },
      edits: {
        type: "array",
        items: {
          type: "object",
          properties: {
            old_string: { type: "string", description: "原文片段（与 pattern 二选一，从文件当前内容复制、含缩进；须唯一，否则补充上下文或用 replace_all）" },
            pattern: { type: "string", description: "正则模式（与 old_string 二选一；字面匹配用 old_string）——匹配在 LF 归一空间进行，大段原文仅改少量字符时用它省去整段重发" },
            regex_flags: { type: "string", description: "正则标志（仅 pattern 项；支持 g/i/m/s/u/y，g 自动补齐，默认无）" },
            new_string: { type: "string", description: "替换后的内容（删除内容传空串）；pattern 项支持 $& 整段匹配、$1..$9 捕获组、$$ 字面 $" },
            replace_all: { type: "boolean", description: "true 时替换全部匹配（默认 false：多处匹配报错不落盘）" },
          },
          required: ["new_string"],
        },
      },
    },
    ["path", "edits"],
  ),
  async execute(args, ctx) {
    const path = ctx.resolvePath(String(args.path))
    // 安全模式：修改限定用户目录内（降级而非禁用）
    const safeMsg = ctx.safeMode ? safeModeWriteCheck([path], ctx) : null
    if (safeMsg) return { output: safeMsg }
    const guardMsg = await ctx.writeGuard?.([path])
    if (guardMsg) return { output: guardMsg }
    // 参数前置校验（不读文件即可判定）：条目类型、old_string/pattern 二选一、old_string 非空
    const rawEdits = Array.isArray(args.edits) ? (args.edits as unknown[]) : []
    if (!rawEdits.length) return { output: `edit 拒绝：${args.path} 的 edits 为空——请提供至少一个编辑项（{old_string|pattern, new_string}）。` }
    const edits: EditItem[] = []
    for (const [idx, raw] of rawEdits.entries()) {
      const nth = `第 ${idx + 1} 项`
      if (!raw || typeof raw !== "object" || Array.isArray(raw)) return { output: `edit 拒绝：${nth} 不是对象——每项应为 {old_string|pattern, new_string, replace_all?}。` }
      const e = raw as EditItem
      const hasOld = typeof e.old_string === "string" && e.old_string !== ""
      const hasPattern = typeof e.pattern === "string" && e.pattern !== ""
      if (hasOld && hasPattern) return { output: `edit 拒绝：${nth} 同时给了 old_string 与 pattern——二者只能选其一（字面匹配用 old_string，正则用 pattern）。` }
      if (!hasOld && !hasPattern) return { output: `edit 拒绝：${nth} 缺少 old_string 或 pattern——old_string 为要替换的原文片段（新建文件用 write）。` }
      if (typeof e.new_string !== "string") return { output: `edit 拒绝：${nth} 缺少 new_string（删除内容传空串）。` }
      if (e.replace_all !== undefined && typeof e.replace_all !== "boolean") return { output: `edit 拒绝：${nth} 的 replace_all 应为布尔值。` }
      if (hasOld && e.old_string === e.new_string) return { output: `edit 拒绝：${nth} 的 old_string 与 new_string 完全相同（无改动）——请检查该项是否必要。` }
      edits.push(e)
    }
    // 读取与大小预检：文件不存在/不可读、超出上限均给出明确引导（不抛原始 ENOENT）
    let bytes: Uint8Array
    try {
      await assertReadableSize(path, "edit", EDIT_MAX_FILE_BYTES)
      bytes = await ctx.readBinaryFile(path)
    } catch (err) {
      return { output: `edit 拒绝：无法读取 ${args.path}（${(err as Error).message}）——文件不存在时新建用 write，文件过大先用 grep 定位再小范围 edit，只改局部需先 read 确认路径与内容。` }
    }
    const decoded = decodeTextFile(bytes)
    if (!decoded) {
      return { output: `edit 拒绝：${args.path} 不是可识别的文本文件（二进制或未知编码）——二进制文件请用专用工具处理，非 UTF-8 文本先用 file 工具（action=info）探测编码。` }
    }
    const { encoding, eol, text } = decoded
    // 防盲改守卫（与 write 防盲覆盖同规则）：已存在但本会话未 read 过 → 拒绝，防凭记忆/假设内容盲改
    if (ctx.fileGuard && !ctx.fileGuard.hasRead(path)) {
      return {
        output: `edit 拒绝：${args.path} 已存在，但本会话尚未读取过其内容（防盲改）。请先 read 该文件（或目标区域）确认当前内容后再 edit；read/edit/write 成功过的文件视为已读。`,
      }
    }
    // 防陈旧改守卫（与 write 防陈旧覆盖同规则）：内容自本会话上次读取/写入后已漂移 → 拒绝并引导重读。
    // 指纹按解码文本比对（与 read 登记口径一致——去 BOM、保留行尾），编码探测先于守卫（非 UTF-8 文件的指纹同样可比）
    if (ctx.fileGuard?.staleSinceRead(path, text)) {
      return {
        output: `edit 拒绝：${args.path} 的内容自本会话上次读取/写入后已被修改（可能是并行分支、主线任务、脚本命令或外部编辑）。请重新 read 最新内容后再修改。`,
      }
    }
    // 匹配在 LF 归一空间进行（CRLF/裸 CR 与 LF 双向自适应），写回按源字符区间拼接——未修改区域字节级保留，
    // 混合行尾文件不被整文件改写；仅替换文本按文件主导行尾
    const norm = normalizeEol(text)
    const source = norm.text
    const toSource = norm.toSource
    const gbkOffsets = encoding === "gbk" ? gbkCharOffsets(text) : null
    if (encoding === "gbk" && !gbkOffsets) {
      return { output: `edit 拒绝：${args.path} 含 GB18030 四字节字符，字节级替换不支持——请先转码为 UTF-8（如 py 脚本）后再编辑。` }
    }

    const applied: string[] = []
    // 编辑项按序应用：每项在「前面项应用后的文本」上匹配——先改大块、再补改块内一处（后项原文落在
    // 前项替换结果里）这一常见写法不再被判为区间交叠；段模型让「已应用替换」与「未触碰源文本」共存
    let segs: EditSeg[] = source ? [{ kind: "orig", start: 0, end: source.length }] : []

    for (const [idx, e] of edits.entries()) {
      const nth = `第 ${idx + 1} 项`
      const replaceAll = e.replace_all === true
      const doc = segsText(segs, source)
      let mergedFrom = 0
      let fuzzyApplied = false
      let matches: Array<{ start: number; end: number; whole: string; groups: Array<string | null> }> = []
      if (typeof e.pattern === "string" && e.pattern !== "") {
        // 正则定位：独立子进程执行（灾难性回溯防护，与 grep 同机制）
        const flagsRaw = typeof e.regex_flags === "string" ? e.regex_flags : ""
        if (/[^gimsuy]/.test(flagsRaw)) return { output: `edit 拒绝：${nth} 的 regex_flags 含不支持的标志（仅 g/i/m/s/u/y）：${flagsRaw}` }
        const flags = flagsRaw.includes("g") ? flagsRaw : `${flagsRaw}g`
        const res = await runRegexMatcher({ pattern: e.pattern, flags, source: doc, maxMatches: REGEX_MAX_MATCHES })
        if (res.error) throw new Error(`修改失败: ${nth} ${res.error}`)
        const found = res.matches ?? []
        if (!found.length) {
          throw new Error(
            `修改失败: ${nth} pattern 未在文件中匹配: ${e.pattern.slice(0, 80)}（请先 read 当前文件核对，或改用 old_string 字面匹配）`,
          )
        }
        if (res.truncated) throw new Error(`修改失败: ${nth} pattern 匹配超过 ${REGEX_MAX_MATCHES} 处（已达上限，无法安全判定替换范围）——请收窄 pattern 或改用更精确的 old_string。`)
        matches = found.map((m) => ({ start: m.start, end: m.end, whole: doc.slice(m.start, m.end), groups: m.groups }))
      } else {
        // 字面匹配：行尾归一后比对（模型给的片段为 LF 或 CRLF 均适配）
        let needle = String(e.old_string ?? "").replace(/\r\n/g, "\n")
        let occ = findOccurrences(doc, needle)
        if (!occ.length) {
          // 行号前缀自动剥离（read 默认带行号，复制时易误携）：去掉后能命中则直接按修正后的原文替换
          const stripped = stripLineNumberPrefixes(needle)
          if (stripped.changed) {
            const occ2 = findOccurrences(doc, stripped.text)
            if (occ2.length) {
              needle = stripped.text
              occ = occ2
            }
          }
        }
        if (!occ.length) {
          // 空白容错匹配：非空白字符全字面、空白段放宽 \s+（抄写多/漏空格、缩进/行尾差异均能命中）。
          // 唯一命中才采用（多处命中无法确定目标，仍报错）；命中后作为正则区间的字面替换落地。
          const fz = fuzzyWhitespaceMatches(doc, needle)
          if (fz.length === 1) {
            matches = [{ start: fz[0].start, end: fz[0].end, whole: doc.slice(fz[0].start, fz[0].end), groups: [] }]
            fuzzyApplied = true
          }
        }
        if (!occ.length && !fuzzyApplied) {
          // 空白近似提示：归一化后可命中 → 大概率是缩进/空白复制不精确
          const near = collapseWhitespace(doc).includes(collapseWhitespace(needle))
          const div = firstDivergence(doc, needle)
          const prior = idx > 0 ? `（本项在**前面 ${idx} 项应用后**的内容里未匹配——若原文落在前面项改写的那段里，请把该项的编辑合并进前面项的 new_string，或把本项排到前面）` : ""
          const hint = near
            ? "（检测到空白/缩进不一致的近似原文——已尝试空白容错但非唯一命中；请 read 后从原文逐字符复制 old_string）"
            : div
              ? `（${div}；大段原文只改少量字符时可用 pattern 正则）`
              : "（请先 read 当前文件核对最新内容；大段原文只改少量字符时可用 pattern 正则）"
          throw new Error(`修改失败: ${nth} old_string 未在文件中匹配: ${needle.slice(0, 60)}${prior}${hint}`)
        }
        if (!fuzzyApplied) matches = occ.map((i) => ({ start: i, end: i + needle.length, whole: needle, groups: [] }))
      }

      // 零长度匹配（如正则 ^ 或 a*）无替换意义，且会造成区间歧义——明确拒绝
      const zero = matches.find((m) => m.end === m.start)
      if (zero) throw new Error(`修改失败: ${nth} 匹配到零长度片段（模式可能写成 ^ / a* 类空匹配）——请改用能命中实际文本的模式。`)
      if (matches.length > 1 && !replaceAll) {
        const lines = lineNumbersFor(doc, matches.slice(0, 8).map((m) => m.start)).join("、")
        throw new Error(
          `修改失败: ${nth} 匹配 ${matches.length} 处（行 ${lines}${matches.length > 8 ? "…" : ""}）——请扩大匹配范围使其唯一，或确认全部替换时该项传 replace_all: true`,
        )
      }
      const chosen = replaceAll ? matches : [matches[0]]
      // 匹配区间按起点升序——顺序应用只依赖「当前文本坐标」的单调性，项与项、项内多处均无需判交叠
      const sorted = [...chosen].sort((a, b) => a.start - b.start)

      // 与「前面编辑项的替换结果」相接的匹配——顺序应用（后项可嵌在前项的新内容里，后续项亦可继续改它）
      if (idx > 0) mergedFrom = insItemAt(segs, sorted)

      const spans: Array<{ start: number; end: number; text: string }> = []
      for (const m of sorted) {
        const replacement = typeof e.pattern === "string" && e.pattern !== "" ? expandRegexReplacement(String(e.new_string ?? ""), m.whole, m.groups) : String(e.new_string ?? "")
        // 替换文本内的换行按文件主导行尾落地（模型给的 new_string 恒为 LF 或 CRLF，统一按源行尾风格写入）
        const styled = eol === "\n" ? replacement.replace(/\r\n/g, "\n") : replacement.replace(/\r\n/g, "\n").replace(/\n/g, eol)
        spans.push({ start: m.start, end: m.end, text: styled })
      }
      // GBK 无编码表（TextEncoder 只支持 UTF 系）：字节级替换要求命中区域与替换文本均为纯 ASCII——
      // 非 ASCII 场景明确拒绝并引导转码，不再静默写坏（校验先于应用，命中区间与段列表此时同坐标）
      if (gbkOffsets) {
        const starts = segsPosToSource(segs, sorted.map((m) => m.start), source)
        const ends = segsPosToSource(segs, sorted.map((m) => m.end), source)
        for (const [i] of sorted.entries()) {
          const start = toSource[starts[i]!]!
          const end = ends[i]! >= source.length ? text.length : toSource[ends[i]!]!
          if (!/^[\x00-\x7f]*$/.test(text.slice(start, end)) || !/^[\x00-\x7f]*$/.test(spans[i]!.text)) {
            throw new Error(
              `修改失败: ${nth} 目标文件为 GBK 编码，仅支持命中区域与替换文本均为纯 ASCII 的替换（非 ASCII 内容请先转码为 UTF-8 再编辑）——已中止，文件未改动。`,
            )
          }
        }
      }
      segs = applySegSpans(segs, spans, idx + 1)

      // 行号回报：当前文本位置映射回源文本（ins 段取锚点）
      const lineNos = lineNumbersFor(source, segsPosToSource(segs, sorted.map((m) => m.start), source))
      const notes: string[] = [fuzzyApplied ? "空白容错命中——old_string 与原文仅空白字符差异，已自动对齐" : ""]
      if (mergedFrom > 0) notes.push(`与第 ${mergedFrom} 项的替换结果相接，已按序合并应用`)
      applied.push(
        `${idx + 1}) 行 ${lineNos.slice(0, 8).join("、")}${lineNos.length > 8 ? `（共 ${lineNos.length} 处）` : ""}${notes.filter(Boolean).length ? `（${notes.filter(Boolean).join("；")}）` : ""}`,
      )
    }

    // 段拼接写回：orig 段覆盖的源文本取原始字节（行尾风格/非目标编码字节原样保留），ins 段按主导行尾落地
    const regions: Array<{ start: number; end: number; text: string }> = []
    for (const s of segs) {
      if (s.kind === "ins") {
        regions.push(
          gbkOffsets
            ? { start: gbkOffsets[s.srcStart]!, end: gbkOffsets[s.srcEnd]!, text: s.text }
            : { start: toSource[s.srcStart]!, end: s.srcEnd === source.length ? text.length : toSource[s.srcEnd]!, text: s.text },
        )
      }
    }
    regions.sort((a, b) => a.start - b.start)
    let cursor = 0
    let newText = ""
    for (const r of regions) {
      newText += text.slice(cursor, r.start) + r.text
      cursor = r.end
    }
    newText += text.slice(cursor)
    let outBytes: Uint8Array
    if (encoding === "gbk") {
      const parts: Uint8Array[] = []
      let cursor = 0
      for (const r of regions) {
        parts.push(bytes.subarray(cursor, r.start), new TextEncoder().encode(r.text))
        cursor = r.end
      }
      parts.push(bytes.subarray(cursor))
      outBytes = concatBytes(parts)
    } else {
      /*
       * UTF-8 文件一律按**无 BOM** 写回：BOM 在 UTF-8 里是可选的“签名”，留着会让首行带一个零宽字符
       * （git diff 多一行 `﻿`、shebang/JSON 首字符被污染、构建脚本识别失败）。
       * 探测出来是 `utf-8-bom` 时只是“读到了 BOM”，不等于用户要它——写入口径统一去 BOM，并在结果里如实报出。
       * UTF-16 的 BOM 不同：它承载字节序，是解码必需的，必须原样保留（见下方 encodeText）。
       */
      outBytes = encodeText(newText, encoding === "utf-8-bom" ? "utf-8" : encoding)
    }
    if (!sameBytes(outBytes, bytes)) {
      // 二进制通道优先（编码精确保留）；未注入时（最小测试桩）UTF-8 系回落到文本写入通道
      if (ctx.writeBinaryFile) await ctx.writeBinaryFile(path, outBytes)
      else if (encoding === "utf-8" || encoding === "utf-8-bom") await ctx.writeFile(path, newText)
      else return { output: `edit 失败：${args.path} 为 ${ENCODING_LABEL[encoding]} 编码，当前环境未提供二进制写入通道——请改用 write。` }
    }
    // 修改后内容即已掌握（模型无需重读验证），登记已读——指纹按落盘解码文本（与 read 口径一致）
    const finalText = decodeTextFile(outBytes)?.text ?? newText
    ctx.fileGuard?.markRead(path, finalText)
    // 产物块（与 read/write 同款）：修改后的文件内容卡（内容无变化时不产出，与调用方「无变化不落盘」口径一致）
    const noChange = sameBytes(outBytes, bytes)
    const blocks = noChange ? undefined : artifactBlocks(previewLogicalPath(path, ctx), finalText)
    const encNote = encoding === "utf-8" ? "" : encoding === "utf-8-bom" ? "（原带 UTF-8 BOM，已按无 BOM 写回）" : `（${ENCODING_LABEL[encoding]}）`
    const outNote = noChange ? "，内容无变化" : ""
    return { output: `已对 ${args.path}${encNote} 应用 ${edits.length} 处修改${outNote}：${applied.join("；")}`, blocks }
  },
}

/** 本文件的全局工具注册条目（projectAware 默认包装：会话相对路径 + project 参数切换解析基准）。 */
export const globalTools: GlobalToolEntry[] = [
  { name: "read", tool: readTool, project: true },
  { name: "write", tool: writeTool, project: true },
  { name: "ls", tool: lsTool, project: true },
  { name: "grep", tool: grepTool, project: true },
  { name: "glob", tool: globTool, project: true },
  { name: "file", tool: fileTool, project: true },
  { name: "edit", tool: editTool, project: true },
]
