/** 文件工作台 · Git 服务（DESIGN「文件工作台·Git 图形化」）。
 *
 *  为什么用宿主 git CLI 而非纯 JS 实现：rebase/cherry-pick/worktree/LFS/submodule/credential helper
 *  等功能纯 JS 库覆盖不全，写操作极易损坏仓库。CLI 即 git 本身，能力 100% 对齐。
 *  风险处置：
 *  - **注入**：一律数组参数 spawn，不经 shell（`git` 与参数分列，任何路径/分支名都是纯数据）；
 *  - **编码**：`-c core.quotepath=false -c i18n.logOutputEncoding=UTF-8` 保证中文路径/提交信息可读；
 *  - **并发**：写操作按仓库串行队列（否则并发触发 `.git/index.lock` 冲突，连点即坏仓库）；
 *  - **交互**：`GIT_TERMINAL_PROMPT=0` 杜绝等输入卡死；`--no-pager` 防分页器挂起；
 *  - **输出**：优先 porcelain=v2 / `-z`（NUL 分隔，免转义歧义），日志用 \x1f/\x1e 自定义分隔符自解析。
 */
import { existsSync, readFileSync, rmSync, statSync } from "node:fs"
import { isAbsolute, join } from "node:path"

export interface GitResult {
  stdout: string
  stderr: string
  code: number
}

export class GitError extends Error {
  constructor(
    public status: number,
    message: string,
  ) {
    super(message)
    this.name = "GitError"
  }
}

/** 变更条目（porcelain v2 规范化后）。 */
export interface GitChange {
  path: string
  origPath?: string
  /** 暂存区状态码（X：'.' 表示无） */
  index: string
  /** 工作区状态码（Y：'.' 表示无） */
  worktree: string
  /** 未跟踪（??） */
  untracked: boolean
  /** 冲突（u） */
  conflicted: boolean
  /** 重命名/复制（2） */
  renamed: boolean
  staged: boolean
  unstaged: boolean
  kind: "added" | "modified" | "deleted" | "renamed" | "copied" | "typechange" | "untracked" | "conflicted" | "unknown"
}

export interface GitStatus {
  isRepo: boolean
  root?: string
  branch?: string
  oid?: string
  upstream?: string
  ahead: number
  behind: number
  detached: boolean
  unborn: boolean
  changes: GitChange[]
  counts: { staged: number; unstaged: number; untracked: number; conflicted: number }
  stashCount: number
  /** 进行中的多步操作（merge/rebase/cherry-pick/revert/bisect） */
  operation?: "merge" | "rebase" | "cherry-pick" | "revert" | "bisect" | "am"
}

export interface GitDiffLine {
  type: "context" | "add" | "del"
  text: string
  oldLine: number | null
  newLine: number | null
}

export interface GitDiffHunk {
  header: string
  oldStart: number
  oldLines: number
  newStart: number
  newLines: number
  lines: GitDiffLine[]
}

export interface GitFileDiff {
  path: string
  oldPath?: string
  binary: boolean
  hunks: GitDiffHunk[]
  additions: number
  deletions: number
  /** 新增/删除/重命名等语义 */
  status?: GitChange["kind"]
  /**
   * 逐行内容被省略（文件或整次 diff 超出体量上限）。
   *
   * 为什么需要这个标记：上限一旦生效，**不给逐行内容**与**这个文件没改动**
   * 在数据长得很像（都是 `hunks: []`）——UI 必须能区分，前者要提示
   * 「过大，已省略」，后者该老老实实显示空。统计（+N/-N）与状态不受影响，仍然准确。
   */
  truncated?: boolean
}

export interface GitCommit {
  hash: string
  short: string
  parents: string[]
  author: string
  authorEmail: string
  authorTime: number
  committer: string
  committerEmail: string
  commitTime: number
  refs: string[]
  subject: string
  body?: string
}

export interface GitBranch {
  name: string
  /** 本地 / 远程 */
  remote: boolean
  current: boolean
  hash: string
  upstream?: string
  ahead?: number
  behind?: number
  subject?: string
  time?: number
}

export interface GitTag {
  name: string
  hash: string
  time?: number
  subject?: string
}

export interface GitRemote {
  name: string
  fetchUrl: string
  pushUrl: string
}

export interface GitBlameLine {
  line: number
  hash: string
  author: string
  authorEmail: string
  time: number
  summary: string
  /** 该行是否为未提交改动（0000…） */
  uncommitted: boolean
}

const CMD_TIMEOUT_MS = 60_000
const NET_TIMEOUT_MS = 300_000

/** 自定义字段分隔（\x1f）与记录分隔（\x1e）：提交信息即含换行，不能用行分隔。 */
const F = "\x1f"
const R = "\x1e"

/**
 * git 的**空树对象**（所有仓库共有、内容恒定的那个 tree）。
 *
 * 用来表达「根提交的 A 侧」：根提交没有父提交，`<hash>^` 在 git 里是
 * `fatal: ambiguous argument '<hash>^': unknown revision`（422），但它相对什么变化
 * 并非「错误」而是**空树**——任何文件对它都是新增。前端的提交详情与文件清单
 * 都按 `${hash}^` ↔ `${hash}` 这一对端点取数，不归一的话根提交的跨文件导航
 * 会因为 422 被静默吞掉（`prepareReview` 的 catch），用户以为「没有更多文件」。
 */
export const EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"

/** 编辑历史的一步（与 IDEA 交互式变基的动作一一对应）。 */
export interface HistoryStep {
  /** 要重放的提交（hash 或 ref） */
  commit: string
  action: "pick" | "drop" | "reword" | "squash" | "fixup" | "edit"
  /** reword / squash 的新提交信息（缺省沿用原信息 / 合并两条信息） */
  message?: string
}

/** 计划的步骤按**应用顺序（旧 → 新）**排列，与 `git rebase -i` 的 todo 列表一致（前端列表则新→旧展示）。 */

/**
 * 编辑历史的进行中计划：落在仓库自己的 git 目录（`gebai-history-edit.json`）。
 * 落盘的意义是**中断可续**：冲突停在哪一条、还剩几条，重启进程也还在。
 */
export interface HistoryEditPlan {
  /** 被编辑的分支 */
  branch: string
  /** 基准提交（其后才是被重放的提交） */
  base: string
  /** 动之前的 HEAD（中止时回到这里） */
  originalHead: string
  /** 自动建的备份分支 */
  backupBranch: string
  steps: HistoryStep[]
  /** 下一条待处理步骤 */
  index: number
  /** 冲突/暂停时的上下文：继续时要接上同一步的前后处理。 */
  pending?: { index: number; action: HistoryStep["action"]; prevMsg: string }
}

/**
 * 远程 HEAD 符号引用是否应被当成分支丢掉。
 *
 * 为什么不能只看 `name.endsWith("/HEAD")`：`for-each-ref %(refname:short)` 对
 * `refs/remotes/origin/HEAD` 返回的**可能就是远程名本身**（`origin`）——取决于 git 版本与
 * 配置（`refs/remotes/<remote>/HEAD` 是否被 shorten 成远程名）。拦不住时列表里会多一行叫「origin」
 * 的假分支，点它检出直接失败，且它会把远程分支分组撑出一个怪名。
 *
 * 两个特征一起判：ref 全名以 `/HEAD` 结尾（符号引用的定义位置），或该行是符号引用
 * （for-each-ref 对符号引用输出带箭头的行）。
 * @param refname `%(refname)` 全名
 * @param line 原始输出行（符号引用含箭头标记）
 */
function isRemoteHeadRef(refname: string, line: string): boolean {
  return /\/HEAD$/.test(refname) || /\/HEAD ->/.test(line)
}

export class GitService {
  /** 每仓库写操作串行队列（防 index.lock 竞争）。 */
  private locks = new Map<string, Promise<unknown>>()
  /** 仓库探测缓存（rev-parse --show-toplevel），TTL 内复用。 */
  private repoCache = new Map<string, { root: string | null; ts: number }>()
  private repoCacheTtl = 5000

  constructor(
    private opts: {
      /** 写操作总开关（GEBAI_GIT_WRITE=false → 只读） */
      writeEnabled: boolean
      /** 远程操作开关（GEBAI_GIT_REMOTE=false → fetch/pull/push 拒绝） */
      remoteEnabled: boolean
      /** 凭据注入（P4：临时 GIT_ASKPASS）；返回 env 增量 */
      credentialEnv?: (repo: string) => Record<string, string>
      /** 单次 diff 文本总量上限（GEBAI_FS_MAX_DIFF 字节，默认 8MB）：超限则在**文件边界**截断 */
      maxDiffBytes?: number
      /** 单个文本文件（内容与逐行差异）上限（GEBAI_GIT_MAX_FILE 字符，默认 1M）：超限只给统计 */
      maxFileChars?: number
    },
  ) {}

  /* 体量上限（构造参数可覆盖，见 opts）。
   * 目的不是省资源，而是**把「撑不住」变成一件看得见的事**：
   * 没上限时，超大文件/超大提交会把整份内容 JSON 化、给 Monaco 建巨型 model，
   * 表现是卡死或半途而废且没有任何提示；有上限后最坏情况是「统计 + 一行说明」——
   * 信息少一点，但用户知道发生了什么（truncated / tooLarge 标记 + UI 提示）。 */
  private get maxDiffBytes(): number {
    return this.opts.maxDiffBytes ?? 8 * 1024 * 1024
  }

  private get maxFileChars(): number {
    return this.opts.maxFileChars ?? 1_000_000
  }

  /** 底层执行：数组参数、不经 shell、统一禁交互与分页。 */
  async run(args: string[], cwd: string, opts: { timeout?: number; input?: string; allowFail?: boolean; env?: Record<string, string> } = {}): Promise<GitResult> {
    const env: Record<string, string> = {
      ...process.env as Record<string, string>,
      GIT_TERMINAL_PROMPT: "0",
      GIT_PAGER: "cat",
      GIT_OPTIONAL_LOCKS: "0",
      ...(this.opts.credentialEnv?.(cwd) ?? {}),
      ...(opts.env ?? {}),
    }
    const proc = Bun.spawn(
      [
        "git",
        "-c",
        "core.quotepath=false",
        "-c",
        "i18n.logOutputEncoding=UTF-8",
        "-c",
        "i18n.commitEncoding=UTF-8",
        "-c",
        "color.ui=false",
        "-c",
        "advice.detachedHead=false",
        "--no-pager",
        ...args,
      ],
      { cwd, env, stdin: opts.input === undefined ? "ignore" : "pipe", stdout: "pipe", stderr: "pipe" },
    )
    let timer: ReturnType<typeof setTimeout> | undefined
    const timeout = opts.timeout ?? CMD_TIMEOUT_MS
    const killed = new Promise<null>((resolve) => {
      timer = setTimeout(() => {
        try {
          proc.kill()
        } catch {
          /* 已退出 */
        }
        resolve(null)
      }, timeout)
    })
    if (opts.input !== undefined) {
      // FileSink 的写入在管道已断时返回被拒的 Promise：吞掉，否则未捕获 rejection 会打死宿主进程
      try {
        const w1 = proc.stdin?.write(opts.input) as unknown
        if (w1 && typeof (w1 as Promise<unknown>).catch === "function") (w1 as Promise<unknown>).catch(() => {})
        const w2 = proc.stdin?.end() as unknown
        if (w2 && typeof (w2 as Promise<unknown>).catch === "function") (w2 as Promise<unknown>).catch(() => {})
      } catch {
        /* 进程已退出 */
      }
    }
    const [stdout, stderr] = await Promise.all([new Response(proc.stdout).arrayBuffer(), new Response(proc.stderr).arrayBuffer()])
    await Promise.race([proc.exited, killed])
    if (timer) clearTimeout(timer)
    const code = proc.exitCode ?? (await proc.exited)
    const result: GitResult = {
      stdout: new TextDecoder().decode(stdout),
      stderr: new TextDecoder().decode(stderr),
      code,
    }
    if (code !== 0 && !opts.allowFail) {
      const msg = (result.stderr || result.stdout).trim() || `git ${args[0]} 失败（exit ${code}）`
      throw new GitError(422, msg)
    }
    return result
  }

  /** 写操作串行化（按仓库根排队；队列内异常不阻断后续）。 */
  private serialize<T>(repo: string, fn: () => Promise<T>): Promise<T> {
    const prev = this.locks.get(repo) ?? Promise.resolve()
    const next = prev.then(fn, fn)
    this.locks.set(
      repo,
      next.catch(() => {
        /* 吞掉，避免污染后续排队 */
      }),
    )
    return next
  }

  /** 仓库根探测（缓存 TTL 内复用；非仓库返回 null）。 */
  async repoRoot(dir: string): Promise<string | null> {
    let st
    try {
      st = statSync(dir)
    } catch {
      return null
    }
    const base = st.isDirectory() ? dir : join(dir, "..")
    const cached = this.repoCache.get(base)
    if (cached && Date.now() - cached.ts < this.repoCacheTtl) return cached.root
    const res = await this.run(["rev-parse", "--show-toplevel"], base, { allowFail: true })
    const root = res.code === 0 && res.stdout.trim() ? res.stdout.trim().replace(/\r?\n$/, "") : null
    this.repoCache.set(base, { root, ts: Date.now() })
    return root
  }

  /** 探测是否仓库（供根清单标记）。 */
  async isRepo(dir: string): Promise<boolean> {
    return (await this.repoRoot(dir)) !== null
  }

  /**
   * 轻量仓库探测：**一次 spawn 拿到仓库根与分支名**（供根清单标记）。
   *
   * 为什么不用 `status()`：`status()` 跑 `--porcelain=v2 --branch -z --untracked-files=all`
   * 并额外一次 `stash list`，大仓库上是百毫秒级开销；而根清单只要「是不是仓库、分支叫什么」。
   * 根清单一次要给几十个根打标记，其中大量根落在同一仓库内（会话工作区就在仓库里），
   * 逐个跑全量 status 会把首屏拖到秒级。
   *
   * 为什么分支名不交给 git 而读 `.git/HEAD`：`--abbrev-ref HEAD` 在**未出生的分支**
   * （刚 `git init`、还没首次提交）上会报 `ambiguous argument 'HEAD'` 并以非 0 退出，
   * 而 `--show-toplevel` 本身是成功的——只看退出码会把「空仓库」错判成「非仓库」，
   * 不看退出码又不行（未出生分支与分离头指针都输出字面量 `HEAD`，无法区分）。
   * HEAD 永远是散文件、内容只有两种形态（`ref: refs/heads/<名>` 或提交 hash），
   * 读它既准确又零额外进程；配 `--git-dir` 一并拿到后，子模块/worktree（`.git` 是文件）
   * 也不用自己解析 `.git` 指向。
   *
   * 语义与 `status()` 对齐：非仓库返回 null；分离头指针时 `branch` 为 undefined 且
   * `detached` 为 true（调用方据此显示 `(detached)`）；未出生分支能拿到分支名。
   */
  async probeRepo(dir: string): Promise<{ root: string; branch?: string; detached: boolean } | null> {
    let st
    try {
      st = statSync(dir)
    } catch {
      return null
    }
    const base = st.isDirectory() ? dir : join(dir, "..")
    const res = await this.run(["rev-parse", "--show-toplevel", "--git-dir"], base, { allowFail: true })
    if (res.code !== 0) {
      this.repoCache.set(base, { root: null, ts: Date.now() })
      return null
    }
    const lines = res.stdout.split("\n").map((s) => s.trim())
    const root = lines[0] ?? ""
    if (!root) {
      this.repoCache.set(base, { root: null, ts: Date.now() })
      return null
    }
    // 顺手回填仓库探测缓存（与 repoRoot 同一份信息）：后续 status()/requireRepo() 对该目录
    // 免再 spawn 一次 rev-parse——根清单是首屏第一请求，之前正是它顺带把这份缓存焐热的。
    this.repoCache.set(base, { root, ts: Date.now() })
    // --git-dir 可能是相对路径（仓库就在 cwd 时输出 ".git"），按 base 归一
    const gitDirRaw = lines[1] ?? ".git"
    const gitDir = isAbsolute(gitDirRaw) ? gitDirRaw : join(base, gitDirRaw || ".git")
    let head = ""
    try {
      head = readFileSync(join(gitDir, "HEAD"), "utf8").trim()
    } catch {
      /* 读不到 HEAD（权限等异常形态）：已确认是仓库，分支留空 */
      return { root, detached: false }
    }
    if (!head.startsWith("ref: ")) return { root, detached: true }
    const ref = head.slice(5).trim()
    const branch = ref.startsWith("refs/heads/") ? ref.slice("refs/heads/".length) : ref
    return branch ? { root, branch, detached: false } : { root, detached: false }
  }

  /** 缓存失效（任何写操作后调用，保证后续读取看到新状态）。 */
  invalidate(dir: string): void {
    this.repoCache.delete(dir)
  }

  /** 仓库快捷断言：返回仓库根，非仓库抛 422（消息面向用户可读）。 */
  async requireRepo(dir: string): Promise<string> {
    const root = await this.repoRoot(dir)
    if (!root) throw new GitError(422, `不是 Git 仓库：${dir}`)
    return root
  }

  /* ------------------------- 只读：状态 / 差异 / 日志 ------------------------- */

  /** 状态（porcelain=v2 -z --branch + untracked=all）：分支信息、变更分组、多步操作态。 */
  async status(dir: string): Promise<GitStatus> {
    const empty: GitStatus = {
      isRepo: false,
      ahead: 0,
      behind: 0,
      detached: false,
      unborn: false,
      changes: [],
      counts: { staged: 0, unstaged: 0, untracked: 0, conflicted: 0 },
      stashCount: 0,
    }
    const root = await this.repoRoot(dir)
    if (!root) return empty
    const res = await this.run(["status", "--porcelain=v2", "--branch", "-z", "--untracked-files=all"], root)
    const tokens = res.stdout.split("\0").filter((t) => t.length > 0)
    const status: GitStatus = { ...empty, isRepo: true, root }
    let branch = ""
    for (let i = 0; i < tokens.length; i++) {
      const t = tokens[i]
      if (t.startsWith("# ")) {
        const [key, ...rest] = t.slice(2).split(" ")
        const val = rest.join(" ")
        if (key === "branch.oid") {
          status.oid = val
          if (val === "(initial)") status.unborn = true
        } else if (key === "branch.head") {
          if (val === "(detached)") status.detached = true
          else branch = val
        } else if (key === "branch.upstream") status.upstream = val
        else if (key === "branch.ab") {
          const m = /\+(-?\d+)\s+-(-?\d+)/.exec(val)
          if (m) {
            status.ahead = Number(m[1])
            status.behind = Number(m[2])
          }
        }
        continue
      }
      if (t.startsWith("1 ")) {
        // 1 XY sub mH mI mW hH hI path
        const parts = t.split(" ")
        const xy = parts[1] ?? ".."
        const path = parts.slice(8).join(" ")
        status.changes.push(makeChange(path, xy))
      } else if (t.startsWith("2 ")) {
        // 2 XY sub mH mI mW hH hI Xscore path<NUL>origPath
        const parts = t.split(" ")
        const xy = parts[1] ?? ".."
        const path = parts.slice(9).join(" ")
        const orig = tokens[i + 1]
        if (orig !== undefined) i++
        status.changes.push(makeChange(path, xy, { origPath: orig, renamed: true }))
      } else if (t.startsWith("u ")) {
        const parts = t.split(" ")
        const xy = parts[1] ?? "UU"
        const path = parts.slice(10).join(" ")
        status.changes.push(makeChange(path, xy, { conflicted: true }))
      } else if (t.startsWith("? ")) {
        status.changes.push(makeChange(t.slice(2), "??", { untracked: true }))
      }
    }
    if (branch) status.branch = branch
    status.changes.sort((a, b) => a.path.localeCompare(b.path))
    status.counts = {
      staged: status.changes.filter((c) => c.staged).length,
      unstaged: status.changes.filter((c) => c.unstaged).length,
      untracked: status.changes.filter((c) => c.untracked).length,
      conflicted: status.changes.filter((c) => c.conflicted).length,
    }
    status.stashCount = (await this.stashList(root)).length
    status.operation = detectOperation(root)
    return status
  }

  /** 单文件/整树差异（结构化 hunks，前端交 Monaco diff 渲染）。端点语义见 diffArgs。 */
  /**
   * 差异端点解析（DESIGN「文件工作台·Git 图形化」：**任意两个提交之间、提交与工作树之间**）。
   * 端点语法：
   *  - `WORKTREE`（缺省右侧）→ 工作区文件；`INDEX` → 暂存区；
   *  - 其余字符串按 git rev 解析（分支名/标签/短 hash/`HEAD~2`/`main@{1}`/`A^`…）。
   * 组合语义：
   *  | from | to | 实际命令 | 含义 |
   *  |---|---|---|---|
   *  | 空/WORKTREE | 空/WORKTREE | `git diff` | 暂存区 vs 工作区（未暂存改动） |
   *  | 空 | INDEX | `git diff --cached` | HEAD vs 暂存区（已暂存改动） |
   *  | REF | 空/WORKTREE | `git diff REF` | 提交 vs 工作树（**常查：这个提交之后我又改了什么**） |
   *  | REF | INDEX | `git diff --cached REF` | 提交 vs 暂存区 |
   *  | REF1 | REF2 | `git diff REF1 REF2` | 任意两提交/引用之间 |
   *  | REF1 | REF2 + mergeBase | `git diff REF1...REF2` | 两分支从共同祖先起的变化（分支对比的默认正确语义） |
   *
   * 端点里可能出现的 `<rev>^`（提交详情的 A 侧）先经 normalizeRev 归一（根提交 → 空树）。
   */

  /**
   * 端点归一：`<rev>^` 里的 `<rev>` 若为**根提交**（无父提交），换成 git 空树对象。
   *
   * 为什么需要：根提交的 `^` 在 git 里直接报错（`ambiguous argument '<rev>^'`，422），
   * 而前端的提交详情把 A 侧与文件清单都挂在 `${hash}^` 上——不归一的话
   * ① 跨文件导航静默消失（compare 422 被 `prepareReview` 的 catch 吃掉）；
   * ② 比较视图选「某提交 ↔ 另一提交」时根提交一侧也会报错。
   * 归一是**语义等价**的：根提交没有父提交，它相对空树的变化就是它的全部内容。
   *
   * 其他情况原样返回（含 `<rev>` 本身不合法——那该由 git 报错，不能被这里静默改成空树）。
   */
  private async normalizeRev(root: string, rev: string | undefined): Promise<string | undefined> {
    const s = String(rev ?? "").trim()
    const m = /^(.+)\^$/.exec(s)
    if (!m) return rev
    const hasParent = await this.run(["rev-parse", "--verify", "--quiet", s], root, { allowFail: true })
    if (hasParent.code === 0 && hasParent.stdout.trim()) return rev
    const base = m[1] ?? ""
    const isCommit = await this.run(["rev-parse", "--verify", "--quiet", `${base}^{commit}`], root, { allowFail: true })
    if (isCommit.code !== 0 || !isCommit.stdout.trim()) return rev
    // `rev-list --parents -n 1 <rev>` 对根提交只输出自身一个 token，非根提交带父 hash
    const parents = await this.run(["rev-list", "--parents", "-n", "1", base], root, { allowFail: true })
    return parents.code === 0 && parents.stdout.trim().split(/\s+/).length <= 1 ? EMPTY_TREE : rev
  }

  /** 成对归一（空值原样透传）。 */
  private async normalizePair(root: string, opts: { from?: string; to?: string }): Promise<{ from?: string; to?: string }> {
    const from = await this.normalizeRev(root, opts.from)
    const to = await this.normalizeRev(root, opts.to)
    return { ...opts, from, to }
  }

  /**
   * diff 文本裁剪：超上限时**在文件边界处**截断（不在 hunk 中间剪一刀，
   * 以免解析出半截 hunk 被错当真实内容），并告知调用方已截断。
   */
  private trimDiffText(text: string): { text: string; truncated: boolean } {
    if (text.length <= this.maxDiffBytes) return { text, truncated: false }
    const cut = text.lastIndexOf("\ndiff --git ", this.maxDiffBytes)
    return { text: cut > 0 ? text.slice(0, cut) : text.slice(0, this.maxDiffBytes), truncated: true }
  }

  /**
   * 逐行内容限制：单文件 hunks 总字符超上限时丢掉 hunks、只留统计，并标 truncated。
   * 文件列表与 +N/-N 不受影响（那才是「有哪些文件改了」的骨架信息）。
   */
  private capHunks(files: GitFileDiff[]): GitFileDiff[] {
    return files.map((f) => {
      if (f.truncated) return f
      let chars = 0
      for (const h of f.hunks) {
        chars += h.header.length
        for (const l of h.lines) chars += l.text.length + 8
        if (chars > this.maxFileChars) break
      }
      return chars > this.maxFileChars ? { ...f, hunks: [], truncated: true } : f
    })
  }

  /**
   * 用 `--name-status` 补齐「没有逐行内容」的文件条目（纯重命名/纯模式变更，
   * 以及被 trimDiffText 截掉的那部分）——保证**文件清单完整**，只是部分条目没 hunks。
   *
   * 被截掉的文件光有路径不够：UI 每行都显示 +N/-N，不给计数就会显示成「+0/-0」——
   * 那看起来像「这个文件没改」，比没这行还糟。所以再问一次 `--numstat` 把真实计数补上
   *（只在确实需要补齐时オ发这一趟，正常提交不付这个代价）。
   */
  private async mergeNameStatus(root: string, args: string[], files: GitFileDiff[], opts: { truncated?: boolean } = {}): Promise<void> {
    const base = args.filter((a) => a !== "--stat" && a !== "--numstat")
    const nameRes = await this.run([...base, "--name-status", "-z"], root, { allowFail: true })
    if (nameRes.code !== 0 || !nameRes.stdout.includes("\0")) return
    const tokens = nameRes.stdout.split("\0").filter(Boolean)
    const pending: Array<{ path: string; oldPath?: string; status: GitFileDiff["status"] }> = []
    for (let i = 0; i < tokens.length; ) {
      const statusCode = tokens[i++]
      const p1 = tokens[i++]
      if (!statusCode || p1 === undefined) break
      const code = statusCode[0]
      let path = p1
      let oldPath: string | undefined
      if (code === "R" || code === "C") {
        oldPath = p1
        path = tokens[i++] ?? p1
      }
      const exist = files.find((f) => f.path === path)
      if (exist) {
        if (!exist.status) exist.status = code === "A" ? "added" : code === "D" ? "deleted" : code === "R" ? "renamed" : code === "M" ? "modified" : undefined
        if (oldPath && !exist.oldPath) exist.oldPath = oldPath
      } else {
        pending.push({ path, oldPath, status: code === "A" ? "added" : code === "D" ? "deleted" : code === "R" ? "renamed" : code === "C" ? "copied" : code === "T" ? "typechange" : "modified" })
      }
    }
    if (!pending.length) return
    const stats = await this.numstat(root, base)
    for (const p of pending) {
      const st = stats.get(p.path)
      files.push({
        path: p.path,
        oldPath: p.oldPath,
        binary: false,
        hunks: [],
        additions: st?.add ?? 0,
        deletions: st?.del ?? 0,
        status: p.status,
        /*
         * 只有「整次 diff 被截断」时才标 truncated：那时没有 hunks 的原因是**逐行内容被上限截掉了**；
         * 而正常目录下的 name-status 补齐（纯重命名/纯改权限）是真的没有内容差异，
         * 标成 truncated 会显示成「改动过大」——把「换了个名字」误报成「大到看不了」。
         */
        ...(opts.truncated ? { truncated: true } : {}),
      })
    }
  }

  /** `--numstat -z` → 路径 → 增/删行数（二进制文件的两列是 `-`，按 0 计）。 */
  private async numstat(root: string, base: string[]): Promise<Map<string, { add: number; del: number }>> {
    const out = new Map<string, { add: number; del: number }>()
    const res = await this.run([...base, "--numstat", "-z"], root, { allowFail: true })
    if (res.code !== 0) return out
    const toks = res.stdout.split("\0").filter((t) => t !== "")
    for (let i = 0; i < toks.length; ) {
      const m = /^(\d+|-)\t(\d+|-)\t(.*)$/.exec(toks[i++] ?? "")
      if (!m) break // 遇到 diff 正文即停
      let path = m[3] ?? ""
      if (path === "") {
        i++ // 重命名：紧跟 old、new 两个 token
        path = toks[i++] ?? ""
      }
      out.set(path, { add: m[1] === "-" ? 0 : Number(m[1]), del: m[2] === "-" ? 0 : Number(m[2]) })
    }
    return out
  }
  private diffArgs(opts: { from?: string; to?: string; staged?: boolean; mergeBase?: boolean; path?: string; context?: number; ignoreWhitespace?: boolean; stat?: boolean; nameOnly?: boolean }): string[] {
    const norm = (v: string | undefined): string => {
      const s = String(v ?? "").trim()
      if (!s) return ""
      const u = s.toUpperCase()
      if (u === "WORKTREE" || u === ".") return "WORKTREE"
      if (u === "INDEX" || u === "STAGED" || u === "--cached") return "INDEX"
      return s
    }
    const from = norm(opts.from)
    const to = norm(opts.to)
    const args = ["diff", "--no-color", "--no-ext-diff", "--find-renames", `-U${Math.max(0, Math.min(opts.context ?? 3, 20))}`]
    if (opts.ignoreWhitespace) args.push("-w")
    if (opts.stat) args.push("--stat")
    if (opts.nameOnly) args.push("--name-status", "-z")
    const isWork = (v: string) => v === "" || v === "WORKTREE"
    const isIndex = (v: string) => v === "INDEX"
    if (isWork(from) && isWork(to) && !opts.staged) {
      // 空 → git diff（索引 vs 工作区）
    } else if ((isWork(from) && isIndex(to)) || (isIndex(from) && isWork(to)) || (isWork(from) && isWork(to) && opts.staged)) {
      args.push("--cached")
    } else if (isIndex(from) && !to) {
      args.push("--cached")
    } else if (isWork(from) && !isIndex(to) && to) {
      // 空 → REF：REF 与工作区
      args.push(to)
    } else if (isIndex(from) && !isWork(to) && to) {
      args.push("--cached", to)
    } else if (!isWork(from) && !isIndex(from) && isWork(to)) {
      // REF → 空：REF 与工作区
      args.push(from)
    } else if (!isWork(from) && !isIndex(from) && isIndex(to)) {
      args.push("--cached", from)
    } else if (!isWork(from) && !isWork(to) && !isIndex(from) && !isIndex(to)) {
      args.push(opts.mergeBase ? `${from}...${to}` : from, ...(opts.mergeBase ? [] : [to]))
    } else {
      throw new GitError(400, `不支持的差异端点组合：${from || "工作区"} → ${to || "工作区"}`)
    }
    if (opts.path) args.push("--", opts.path)
    return args
  }

  /**
   * 差异（结构化 hunks + 原始文本）。覆盖工作区/暂存区/任意两个 rev 的全部组合（见 diffArgs 语义表）。
   */
  async diff(
    dir: string,
    opts: { path?: string; staged?: boolean; from?: string; to?: string; mergeBase?: boolean; context?: number; ignoreWhitespace?: boolean } = {},
  ): Promise<{ files: GitFileDiff[]; raw: string; truncated: boolean }> {
    const root = await this.requireRepo(dir)
    // 端点归一（根提交的 `<hash>^` → 空树）：见 normalizeRev
    const ep = await this.normalizePair(root, opts)
    const args = this.diffArgs({ ...opts, ...ep })
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) throw new GitError(422, (res.stderr || "git diff 失败").trim())
    const t = this.trimDiffText(res.stdout)
    const files = this.capHunks(parseUnifiedDiff(t.text))
    // 重命名/仅内容不变（纯 mode 变更）时 parseUnifiedDiff 可能产出空 hunks 的文件条目：保留
    return { files, raw: t.text, truncated: t.truncated }
  }

  /**
   * 差异统计摘要（对齐 `git diff --stat` 的形状：每文件一行 + 末尾汇总）。
   *
   * 为什么自己拼：`--stat` 是**又一次完整内容 diff**（含重命名探测），而我们只要一行摘要
   * 加每文件的增删数——后者已经在 files 里算好了（调用方为 hunk 解析付过代价了）。
   * 文件多时只列前 200 行（与 `--stat` 截断显示同一个意思），避免响应体白胖。
   */
  private summarize(files: GitFileDiff[]): string {
    if (!files.length) return ""
    const lines = files.slice(0, 200).map((f) => {
      const total = f.additions + f.deletions
      const bar = `${"+".repeat(Math.min(f.additions, 40))}${"-".repeat(Math.min(f.deletions, 40))}`
      return ` ${f.path} | ${total} ${bar}`.trimEnd()
    })
    if (files.length > 200) lines.push(` …（另有 ${files.length - 200} 个文件）`)
    const ins = files.reduce((n, f) => n + f.additions, 0)
    const del = files.reduce((n, f) => n + f.deletions, 0)
    const parts = [`${files.length} file${files.length === 1 ? "" : "s"} changed`]
    if (ins) parts.push(`${ins} insertion${ins === 1 ? "" : "s"}(+)`)
    if (del) parts.push(`${del} deletion${del === 1 ? "" : "s"}(-)`)
    lines.push(` ${parts.join(", ")}`)
    return lines.join("\n")
  }

  /**
   * 任意两端对比总览：文件清单（含状态/增删行数/重命名前后路径）+ 统计。
   * 前端「比较」视图的数据源（A 端 / B 端可分别选提交、分支、标签、工作区、暂存区）。
   */
  async compare(
    dir: string,
    opts: { from?: string; to?: string; mergeBase?: boolean; path?: string; context?: number; ignoreWhitespace?: boolean } = {},
  ): Promise<{ files: GitFileDiff[]; additions: number; deletions: number; from: string; to: string; stats: string; mergeBaseOf?: string; truncated?: boolean }> {
    const root = await this.requireRepo(dir)
    // 端点归一（根提交的 `<hash>^` → 空树）：见 normalizeRev
    const ep = await this.normalizePair(root, opts)
    // 三点（分支对比）：显式解析共同祖先，UI 上显示「基准 = merge-base(A,B)」，避免用户误以为在比 A..B
    let mergeBaseOf: string | undefined
    if (opts.mergeBase && ep.from && ep.to) {
      if (ep.from === EMPTY_TREE || ep.to === EMPTY_TREE) {
        // 根提交参与的比较：它没有祖先，「共同祖先」就是空树（全量新增），不必也无法交给 merge-base
        mergeBaseOf = EMPTY_TREE
      } else {
        const mb = await this.run(["merge-base", ep.from, ep.to], root, { allowFail: true })
        if (mb.code === 0 && mb.stdout.trim()) {
          mergeBaseOf = mb.stdout.trim()
        } else {
          throw new GitError(422, `无法计算共同祖先（${ep.from} / ${ep.to}）：${(mb.stderr || "无共同祖先").trim()}`)
        }
      }
    }
    /*
     * 根提交参与比较时**不能再走三点（`A...B`）**：git 的对称差需要两个 commit，
     * 而 A 侧已经是空树（tree），会报 `object <hash> is a tree, not a commit`。
     * 语义上空树**就是**共同祖先，直接用普通两点即可（拿到的正是「全量新增」）。
     */
    const usesEmptyTree = ep.from === EMPTY_TREE || ep.to === EMPTY_TREE
    const args = this.diffArgs({ ...opts, ...ep, mergeBase: opts.mergeBase && !usesEmptyTree })
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) throw new GitError(422, (res.stderr || "git diff 失败").trim())
    const t = this.trimDiffText(res.stdout)
    const files = this.capHunks(parseUnifiedDiff(t.text))
    // 补全「无内容差异但状态变化」（纯重命名/纯模式变更），以及被体量上限截掉的那部分文件：
    // --name-status 的代价很小，却能把**文件清单的完整性**与逐行内容分开——
    // 用户至少知道「这次提交一共动了哪些文件」。
    await this.mergeNameStatus(root, args, files)
    const additions = files.reduce((n, f) => n + f.additions, 0)
    const deletions = files.reduce((n, f) => n + f.deletions, 0)
    // stats 由已算好的 files 汇总（不再跑 `git diff --stat`：那又是一次完整内容 diff，
    // 只为拿一行摘要——见 summarize）
    return { files, additions, deletions, from: opts.from ?? "WORKTREE", to: opts.to ?? "WORKTREE", stats: this.summarize(files), mergeBaseOf, truncated: t.truncated }
  }

  /** 单文件差异（任意两端组合：工作区/暂存区/两 rev）。 */
  async fileDiff(
    dir: string,
    path: string,
    opts: { staged?: boolean; from?: string; to?: string; mergeBase?: boolean; context?: number; ignoreWhitespace?: boolean } = {},
  ): Promise<GitFileDiff> {
    const root = await this.requireRepo(dir)
    // 端点归一（根提交的 `<hash>^` → 空树）：见 normalizeRev
    const ep = await this.normalizePair(root, opts)
    const args = this.diffArgs({ ...opts, ...ep, path })
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) throw new GitError(422, (res.stderr || "git diff 失败").trim())
    const t = this.trimDiffText(res.stdout)
    const files = this.capHunks(parseUnifiedDiff(t.text))
    if (files.length) return files[0]
    // 无内容差异时给出状态（重命名/删除/新增）
    const nameRes = await this.run([...args.filter((a) => a !== "--name-status" && a !== "-z"), "--name-status"], root, { allowFail: true })
    const line = nameRes.stdout.trim().split("\n").pop() ?? ""
    const m = /^([A-Z])\d*\t(.*)$/.exec(line)
    const statusMap: Record<string, GitFileDiff["status"]> = { A: "added", D: "deleted", R: "renamed", C: "copied", M: "modified", T: "typechange" }
    return { path, binary: false, hunks: [], additions: 0, deletions: 0, status: m ? statusMap[m[1]] : undefined, truncated: t.truncated || undefined }
  }

  /**
   * 引用清单（比较视图的端点选择器）：本地/远程分支、标签、HEAD 与最近提交，附相对时间与主题。
   * 单次调用拿齐，避免前端为选择器打多个请求。
   */
  async refs(dir: string, opts: { recent?: number } = {}): Promise<{
    head: { branch?: string; hash?: string; detached: boolean; unborn: boolean }
    branches: GitBranch[]
    tags: GitTag[]
    recent: Array<{ hash: string; short: string; subject: string; author: string; time: number; refs: string[] }>
  }> {
    const root = await this.requireRepo(dir)
    const [status, branches, tags, log] = await Promise.all([this.status(root), this.branches(root), this.tags(root), this.log(root, { limit: Math.max(1, Math.min(opts.recent ?? 40, 200)), all: true })])
    return {
      head: { branch: status.branch, hash: status.oid, detached: status.detached, unborn: status.unborn },
      branches,
      tags,
      recent: log.commits.map((c) => ({ hash: c.hash, short: c.short, subject: c.subject, author: c.author, time: c.commitTime, refs: c.refs })),
    }
  }

  /**
   * 某端点下的文件内容（并列 diff 的取数口）：端点语法同 diffArgs（WORKTREE / INDEX / rev）。
   * - WORKTREE：读磁盘（相对仓库根）；
   * - INDEX：`git show :0:path`（冲突时为 `:2:` 我方）；
   * - rev：`git show rev:path`。
   * 返回 missing 便于前端把「新增/删除」侧渲染成空文档而非报错；
   * 超体量上限时返回 `tooLarge: true` + `size`，**不拉正文**——
   * 两侧内容是要进 Monaco model 的，几 MB 的字符串建 model + 算差异会把主线程锁死。
   */
  async contentAt(dir: string, ref: string, path: string): Promise<{ content: string; binary: boolean; missing: boolean; size: number; ref: string; tooLarge?: boolean }> {
    const root = await this.requireRepo(dir)
    const norm = String(ref ?? "").trim()
    const up = norm.toUpperCase()
    const rel = path.replace(/\\/g, "/").replace(/^\/+/, "")
    if (!rel) throw new GitError(400, "缺少 path")
    if (!norm || up === "WORKTREE" || up === ".") {
      const abs = join(root, ...rel.split("/"))
      if (!existsSync(abs)) return { content: "", binary: false, missing: true, size: 0, ref: "WORKTREE" }
      const st = statSync(abs)
      if (st.isDirectory()) return { content: "", binary: false, missing: true, size: 0, ref: "WORKTREE" }
      // 先看大小再读盘：上限之外的文件连读都不读（读一个几十 MB 的文件只为了发现它太大，很亏）
      if (st.size > this.maxFileChars) return { content: "", binary: false, missing: false, size: st.size, ref: "WORKTREE", tooLarge: true }
      const buf = new Uint8Array(await Bun.file(abs).arrayBuffer())
      const binary = buf.subarray(0, 8192).includes(0)
      if (binary) return { content: "", binary: true, missing: false, size: buf.length, ref: "WORKTREE" }
      const { decodeBuffer } = await import("../fs/service")
      return { content: decodeBuffer(buf).text, binary: false, missing: false, size: buf.length, ref: "WORKTREE" }
    }
    if (up === "INDEX" || up === "STAGED") {
      const big = await this.oversizedBlob(root, `:0:${rel}`)
      if (big) return { content: "", binary: false, missing: false, size: big, ref: "INDEX", tooLarge: true }
      const res = await this.run(["show", `:0:${rel}`], root, { allowFail: true })
      if (res.code !== 0) {
        const ours = await this.run(["show", `:2:${rel}`], root, { allowFail: true })
        if (ours.code !== 0) return { content: "", binary: false, missing: true, size: 0, ref: "INDEX" }
        return { content: ours.stdout, binary: false, missing: false, size: ours.stdout.length, ref: "INDEX" }
      }
      return { content: res.stdout, binary: false, missing: false, size: res.stdout.length, ref: "INDEX" }
    }
    const big = await this.oversizedBlob(root, `${norm}:${rel}`)
    if (big) return { content: "", binary: false, missing: false, size: big, ref: norm, tooLarge: true }
    const res = await this.run(["show", `${norm}:${rel}`], root, { allowFail: true })
    if (res.code !== 0) return { content: "", binary: false, missing: true, size: 0, ref: norm }
    return { content: res.stdout, binary: false, missing: false, size: res.stdout.length, ref: norm }
  }

  /**
   * 先问 git「这个对象多大」而不是直接 `show`：`cat-file -s` 只读元数据，
   * 几十 MB 的 blob 不会被拉进进程。返回 > 0 表示超限（即大小），否则 0。
   * 对象不存在时也返回 0——让后面的 `show` 正常走 missing 分支，保持原有语义。
   */
  private async oversizedBlob(root: string, spec: string): Promise<number> {
    const r = await this.run(["cat-file", "-s", spec], root, { allowFail: true })
    if (r.code !== 0) return 0
    const size = Number(r.stdout.trim())
    return Number.isFinite(size) && size > this.maxFileChars ? size : 0
  }

  /** 提交日志（分页 + 路径/作者/关键字过滤；parents 供前端画泳道图）。 */
  async log(
    dir: string,
    opts: {
      limit?: number
      skip?: number
      path?: string
      ref?: string
      all?: boolean
      since?: string
      until?: string
      author?: string
      grep?: string
      /** `grep` 按扩展正则解释（--extended-regexp）；否则按**字面文本**搜（--fixed-strings） */
      grepRegex?: boolean
      /** `grep` / `author` 大小写不敏感（-i） */
      grepIgnoreCase?: boolean
      firstParent?: boolean
      /** 精确到某个提交（完整/短哈希或可解析 rev）：只返回那一条，优先于 ref/all（不做分页续页）；
       *  解析不出（打错前缀 / 不存在 / HEAD~越界）按「没匹配到」处理——返空列表，不执错误条。 */
      rev?: string
    } = {},
  ): Promise<{ commits: GitCommit[]; hasMore: boolean }> {
    const root = await this.requireRepo(dir)
    const limit = Math.max(1, Math.min(opts.limit ?? 50, 500))
    const args = [
      "log",
      "--date-order",
      `--max-count=${limit}`,
      "--pretty=format:" + ["%H", "%P", "%an", "%ae", "%at", "%cn", "%ce", "%ct", "%D", "%s", "%b"].join(F) + R,
    ]
    // 提交 ID 过滤：精确到某个提交（git log <rev> --max-count=1）。有 rev 就不做翻页——结果最多一条。
    if (opts.rev) {
      args.push(`--max-count=1`, opts.rev)
    } else {
      if (opts.skip) args.push(`--skip=${opts.skip}`)
      if (opts.all) args.push("--all")
      if (opts.firstParent) args.push("--first-parent")
      if (opts.since) args.push(`--since=${opts.since}`)
      if (opts.until) args.push(`--until=${opts.until}`)
      if (opts.author) args.push(`--author=${opts.author}`)
      // 过滤开关：关正则 = 按**字面文本**搜（--fixed-strings），开正则 = 扩展正则（--extended-regexp）。
      // 不能只加 --extended-regexp 而不加 --fixed-strings：git 默认是 BRE（仍是正则，`初.提` 会命中「初始提交」），
      // 那样「关掉正则」对用户就是尞设。大小写不敏感（-i）对 --grep/--author 都生效。
      if (opts.grep) {
        args.push(opts.grepRegex ? "--extended-regexp" : "--fixed-strings")
        if (opts.grepIgnoreCase) args.push("-i")
        args.push(`--grep=${opts.grep}`)
      }
      if (opts.ref) args.push(opts.ref)
    }
    if (opts.path) args.push("--", opts.path)
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) {
      // 提交 ID 过滤的容错：解析不出（打错前缀 / 已不存在的哈希 / HEAD~越界）等价于「没匹配到」——
      // 这是过滤语义而非命令失败，返空列表让前端给「没有匹配的提交记录」，而不是错误条 + 重试（重试不会有结果）。
      if (opts.rev) return { commits: [], hasMore: false }
      throw new GitError(422, (res.stderr || "git log 失败").trim())
    }
    const commits = res.stdout
      .split(R)
      .map((rec) => rec.replace(/^\n/, ""))
      .filter((rec) => rec.includes(F))
      .map((rec) => {
        const f = rec.split(F)
        return {
          hash: f[0] ?? "",
          short: (f[0] ?? "").slice(0, 8),
          parents: (f[1] ?? "").split(" ").filter(Boolean),
          author: f[2] ?? "",
          authorEmail: f[3] ?? "",
          authorTime: Number(f[4] ?? 0) * 1000,
          committer: f[5] ?? "",
          committerEmail: f[6] ?? "",
          commitTime: Number(f[7] ?? 0) * 1000,
          refs: (f[8] ?? "")
            .split(",")
            .map((s) => s.trim())
            .filter(Boolean),
          subject: f[9] ?? "",
          body: (f[10] ?? "").trim() || undefined,
        } satisfies GitCommit
      })
    return { commits, hasMore: opts.rev ? false : commits.length >= limit }
  }

  /** 单提交详情（元信息 + 变更文件 + 统计）。 */
  async commitDetail(dir: string, hash: string): Promise<{ commit: GitCommit; files: GitFileDiff[]; stats: string; truncated?: boolean }> {
    const root = await this.requireRepo(dir)
    const meta = await this.log(root, { limit: 1, ref: hash })
    const commit = meta.commits[0]
    if (!commit) throw new GitError(404, `提交不存在: ${hash}`)
    const args = ["show", "--no-color", "--no-ext-diff", "-U0", "--format=", hash]
    const res = await this.run(args, root, { allowFail: true })
    const t = this.trimDiffText(res.stdout)
    const files = this.capHunks(parseUnifiedDiff(t.text))
    // 体量上限截掉了后面的文件时，用 --name-status 把清单补齐（提交详情的重心是「动了哪些文件」）
    if (t.truncated) await this.mergeNameStatus(root, args, files, { truncated: true })
    const stat = await this.run(["show", "--no-color", "--stat", "--format=", hash], root, { allowFail: true })
    return { commit, files, stats: stat.stdout.trim(), truncated: t.truncated }
  }

  /** 单提交对某文件的差异。 */
  async commitFileDiff(dir: string, hash: string, path: string, context = 3): Promise<GitFileDiff> {
    const root = await this.requireRepo(dir)
    const res = await this.run(["show", "--no-color", "--no-ext-diff", `-U${context}`, "--format=", hash, "--", path], root, { allowFail: true })
    const t = this.trimDiffText(res.stdout)
    const files = this.capHunks(parseUnifiedDiff(t.text))
    return files[0] ?? { path, binary: false, hunks: [], additions: 0, deletions: 0, truncated: t.truncated || undefined }
  }

  /** 某文件的完整历史（跨重命名）。 */
  async fileHistory(dir: string, path: string, limit = 50): Promise<GitCommit[]> {
    const root = await this.requireRepo(dir)
    const res = await this.run(
      ["log", "--follow", `--max-count=${limit}`, "--pretty=format:" + ["%H", "%P", "%an", "%ae", "%at", "%cn", "%ce", "%ct", "%D", "%s", "%b"].join(F) + R, "--", path],
      root,
      { allowFail: true },
    )
    if (res.code !== 0) return []
    return res.stdout
      .split(R)
      .map((rec) => rec.replace(/^\n/, ""))
      .filter((rec) => rec.includes(F))
      .map((rec) => {
        const f = rec.split(F)
        return {
          hash: f[0] ?? "",
          short: (f[0] ?? "").slice(0, 8),
          parents: (f[1] ?? "").split(" ").filter(Boolean),
          author: f[2] ?? "",
          authorEmail: f[3] ?? "",
          authorTime: Number(f[4] ?? 0) * 1000,
          committer: f[5] ?? "",
          committerEmail: f[6] ?? "",
          commitTime: Number(f[7] ?? 0) * 1000,
          refs: (f[8] ?? "").split(",").map((s) => s.trim()).filter(Boolean),
          subject: f[9] ?? "",
          body: (f[10] ?? "").trim() || undefined,
        } satisfies GitCommit
      })
  }

  /**
   * 分支清单（本地 + 远程；跟踪分支附 ahead/behind）。
   *
   * ahead/behind 用 `%(upstream:track)` **一次带出来**：早期是筛出跟踪分支后逐个
   * `git rev-list --left-right --count`（上限 50 个 = 最多 50 次进程启动；Windows 上单次
   * 约 65ms，大型仓库点开 Git 面板就是秒级等待）。现在零额外进程。
   * 极老版本 git（< 2.13）不认识 `:track` 字段时会整条 for-each-ref 失败，退回旧的逐分支计数路径。
   */
  async branches(dir: string): Promise<GitBranch[]> {
    const root = await this.requireRepo(dir)
    const fields = ["%(refname)", "%(refname:short)", "%(objectname)", "%(upstream:short)"]
    const fmt = [...fields, "%(upstream:track)", "%(HEAD)", "%(committerdate:unix)", "%(contents:subject)"].join(F)
    const res = await this.run(["for-each-ref", `--format=${fmt}`, "refs/heads", "refs/remotes"], root, { allowFail: true })
    if (res.code !== 0) return this.branchesByRevList(root)
    const out: GitBranch[] = []
    for (const line of res.stdout.split("\n")) {
      if (!line.includes(F)) continue
      const [refname, name, hash, upstream, track, head, time, subject] = line.split(F)
      // 远程 HEAD 是符号引用（`refs/remotes/origin/HEAD -> origin/main`），for-each-ref 下它的
      // `:short` 就是**远程名本身**（`origin`）。旧判据 `name.endsWith("/HEAD")` 只在部分 git 版本上
      // 能拦住它——拦不住时界面上会多出一行叫「origin」的假分支（点它检出会失败）。
      // 按 ref 全名与符号引用两个特征一起拦，两个分支路由（branches / branchesByRevList）同口径。
      if (!name || isRemoteHeadRef(refname ?? "", line)) continue
      const b: GitBranch = {
        name,
        // 靠 **ref 命名空间**判定远程，不能看名字里有没有斜杠：本地分支也可以叫 feature/alpha
        remote: (refname ?? "").startsWith("refs/remotes/"),
        current: head === "*",
        hash: hash ?? "",
        upstream: upstream || undefined,
        time: time ? Number(time) * 1000 : undefined,
        subject: subject || undefined,
      }
      // track 形如 `[ahead 2, behind 1]` / `[ahead 2]` / `[behind 1]` / `[gone]`；同步时为 None
      const ahead = /ahead (\d+)/.exec(track ?? "")
      const behind = /behind (\d+)/.exec(track ?? "")
      if (ahead) b.ahead = Number(ahead[1])
      if (behind) b.behind = Number(behind[1])
      out.push(b)
    }
    out.sort((a, b) => (a.current ? -1 : b.current ? 1 : a.remote === b.remote ? a.name.localeCompare(b.name) : a.remote ? 1 : -1))
    return out
  }

  /** 分支清单的兼容路径（不支持 `%(upstream:track)` 的老 git）：查询后逐分支 rev-list 数 ahead/behind。 */
  private async branchesByRevList(root: string): Promise<GitBranch[]> {
    const fmt = ["%(refname)", "%(refname:short)", "%(objectname)", "%(upstream:short)", "%(HEAD)", "%(committerdate:unix)", "%(contents:subject)"].join(F)
    const res = await this.run(["for-each-ref", `--format=${fmt}`, "refs/heads", "refs/remotes"], root, { allowFail: true })
    const out: GitBranch[] = []
    for (const line of res.stdout.split("\n")) {
      if (!line.includes(F)) continue
      const [refname, name, hash, upstream, head, time, subject] = line.split(F)
      if (!name || isRemoteHeadRef(refname ?? "", line)) continue
      out.push({
        name,
        // 同 branches()：远程与否只看 ref 命名空间（本地分支可以带斜杠）
        remote: (refname ?? "").startsWith("refs/remotes/"),
        current: head === "*",
        hash: hash ?? "",
        upstream: upstream || undefined,
        time: time ? Number(time) * 1000 : undefined,
        subject: subject || undefined,
      })
    }
    // ahead/behind：仅对跟踪分支计算（上限 50 个，避开大仓库慢）
    for (const b of out.filter((x) => x.upstream).slice(0, 50)) {
      const r = await this.run(["rev-list", "--left-right", "--count", `${b.name}...${b.upstream}`], root, { allowFail: true })
      const m = /^(\d+)\s+(\d+)/.exec(r.stdout.trim())
      if (m) {
        b.ahead = Number(m[1])
        b.behind = Number(m[2])
      }
    }
    out.sort((a, b) => (a.current ? -1 : b.current ? 1 : a.remote === b.remote ? a.name.localeCompare(b.name) : a.remote ? 1 : -1))
    return out
  }

  async tags(dir: string): Promise<GitTag[]> {
    const root = await this.requireRepo(dir)
    const fmt = ["%(refname:short)", "%(objectname)", "%(creatordate:unix)", "%(contents:subject)"].join(F)
    const res = await this.run(["for-each-ref", `--format=${fmt}`, "refs/tags"], root, { allowFail: true })
    return res.stdout
      .split("\n")
      .filter((l) => l.includes(F))
      .map((l) => {
        const [name, hash, time, subject] = l.split(F)
        return { name: name ?? "", hash: hash ?? "", time: time ? Number(time) * 1000 : undefined, subject: subject || undefined }
      })
  }

  async remotes(dir: string): Promise<GitRemote[]> {
    const root = await this.requireRepo(dir)
    const res = await this.run(["remote", "-v"], root, { allowFail: true })
    const map = new Map<string, GitRemote>()
    for (const line of res.stdout.split("\n")) {
      const m = /^(\S+)\s+(\S+)\s+\((fetch|push)\)$/.exec(line.trim())
      if (!m) continue
      const cur = map.get(m[1]) ?? { name: m[1], fetchUrl: "", pushUrl: "" }
      if (m[3] === "fetch") cur.fetchUrl = m[2]
      else cur.pushUrl = m[2]
      map.set(m[1], cur)
    }
    return [...map.values()].map((r) => ({ ...r, pushUrl: r.pushUrl || r.fetchUrl }))
  }

  /** 逐行 blame（前端左侧 blame 栏 + 悬浮提交信息）。 */
  async blame(dir: string, path: string, ref?: string): Promise<GitBlameLine[]> {
    const root = await this.requireRepo(dir)
    const args = ["blame", "--line-porcelain"]
    if (ref) args.push(ref)
    args.push("--", path)
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) throw new GitError(422, (res.stderr || "git blame 失败").trim())
    const out: GitBlameLine[] = []
    let cur: Partial<GitBlameLine> | null = null
    let lineNo = 0
    for (const raw of res.stdout.split("\n")) {
      const m = /^([0-9a-f]{7,40})\s+\d+\s+(\d+)(?:\s+(\d+))?$/.exec(raw)
      if (m) {
        if (cur && cur.hash) out.push(cur as GitBlameLine)
        lineNo = Number(m[2])
        cur = { line: lineNo, hash: m[1], author: "", authorEmail: "", time: 0, summary: "", uncommitted: /^0{40}$/.test(m[1]) }
        continue
      }
      if (!cur) continue
      if (raw.startsWith("author ")) cur.author = raw.slice(7)
      else if (raw.startsWith("author-mail ")) cur.authorEmail = raw.slice(12).replace(/[<>]/g, "")
      else if (raw.startsWith("author-time ")) cur.time = Number(raw.slice(12)) * 1000
      else if (raw.startsWith("summary ")) cur.summary = raw.slice(8)
    }
    if (cur && cur.hash) out.push(cur as GitBlameLine)
    return out
  }

  /** 读取仓库内某路径在指定 ref 下的内容（`:0:path` 索引版、`HEAD:path`、`<hash>^:path` 等）。
   *  用途：前端拿「旧版/新版」两侧真实文本，交给 Monaco 差异编辑器做带语法高亮的并列 diff。 */
  async showFile(dir: string, ref: string, path: string): Promise<{ content: string; binary: boolean; missing: boolean; size: number }> {
    const root = await this.requireRepo(dir)
    const res = await this.run(["show", `${ref}:${path}`], root, { allowFail: true })
    if (res.code !== 0) return { content: "", binary: false, missing: true, size: 0 }
    const buf = new TextEncoder().encode(res.stdout)
    const binary = buf.subarray(0, 8192).includes(0)
    return { content: res.stdout, binary, missing: false, size: buf.length }
  }

  async stashList(dir: string): Promise<Array<{ index: number; ref: string; message: string; time?: number }>> {
    const root = await this.requireRepo(dir)
    const res = await this.run(["stash", "list", `--format=%gd${F}%s${F}%ct`], root, { allowFail: true })
    return res.stdout
      .split("\n")
      .filter((l) => l.includes(F))
      .map((l) => {
        const [ref, message, time] = l.split(F)
        const idx = Number(/stash@\{(\d+)\}/.exec(ref ?? "")?.[1] ?? 0)
        return { index: idx, ref: ref ?? "", message: message ?? "", time: time ? Number(time) * 1000 : undefined }
      })
  }

  /** 冲突三方内容（前端冲突解决器数据源）：base/ours/theirs + 当前工作区（含冲突标记）。 */
  async conflicts(dir: string, paths?: string[]): Promise<Array<{ path: string; base: string | null; ours: string | null; theirs: string | null; current: string | null }>> {
    const root = await this.requireRepo(dir)
    const status = await this.status(root)
    const targets = (paths && paths.length ? status.changes.filter((c) => paths.includes(c.path)) : status.changes.filter((c) => c.conflicted)).map((c) => c.path)
    const out: Array<{ path: string; base: string | null; ours: string | null; theirs: string | null; current: string | null }> = []
    for (const p of targets) {
      out.push({
        path: p,
        base: await this.stageBlob(root, 1, p),
        ours: await this.stageBlob(root, 2, p),
        theirs: await this.stageBlob(root, 3, p),
        current: existsSync(join(root, p)) ? await Bun.file(join(root, p)).text().catch(() => null) : null,
      })
    }
    return out
  }

  private async stageBlob(root: string, stage: 1 | 2 | 3, path: string): Promise<string | null> {
    const res = await this.run(["show", `:${stage}:${path}`], root, { allowFail: true })
    return res.code === 0 ? res.stdout : null
  }

  /* ------------------------- 写操作（串行化 + 开关校验） ------------------------- */

  private assertWrite(): void {
    if (!this.opts.writeEnabled) throw new GitError(403, "Git 写操作已禁用（GEBAI_GIT_WRITE=false）")
  }

  private assertRemote(): void {
    this.assertWrite()
    if (!this.opts.remoteEnabled) throw new GitError(403, "Git 远程操作已禁用（GEBAI_GIT_REMOTE=false）")
  }

  async stage(dir: string, paths: string[]): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    if (!paths.length) throw new GitError(400, "未指定文件")
    await this.serialize(root, () => this.run(["add", "--", ...paths], root))
    this.invalidate(root)
  }

  async unstage(dir: string, paths: string[]): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    if (!paths.length) throw new GitError(400, "未指定文件")
    await this.serialize(root, async () => {
      const res = await this.run(["reset", "-q", "HEAD", "--", ...paths], root, { allowFail: true })
      // 无 HEAD（unborn 分支）：reset HEAD 失败，改用 rm --cached
      if (res.code !== 0) await this.run(["rm", "--cached", "-r", "--quiet", "--", ...paths], root, { allowFail: true })
    })
    this.invalidate(root)
  }

  /** 丢弃工作区改动（可选先自动 stash 备份——破坏性操作兜底）。 */
  async discard(dir: string, paths: string[], opts: { backup?: boolean } = {}): Promise<{ backupRef?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      let backupRef: string | undefined
      if (opts.backup !== false) {
        const msg = `gebai-backup-${new Date().toISOString().replace(/[:.]/g, "-")}`
        const res = await this.run(["stash", "push", "-u", "-m", msg, "--", ...paths], root, { allowFail: true })
        if (res.code === 0 && !/No local changes/i.test(res.stdout + res.stderr)) backupRef = "stash@{0}"
      }
      // 已跟踪文件恢复；未跟踪文件删除
      const st = await this.run(["status", "--porcelain=v2", "-z", "--", ...paths], root, { allowFail: true })
      const untracked: string[] = []
      for (const t of st.stdout.split("\0")) if (t.startsWith("? ")) untracked.push(t.slice(2))
      const tracked = paths.filter((p) => !untracked.includes(p))
      if (tracked.length) await this.run(["checkout", "--", ...tracked], root, { allowFail: true })
      for (const u of untracked) await this.run(["clean", "-f", "--", u], root, { allowFail: true })
      this.invalidate(root)
      return { backupRef }
    })
  }

  /* ------------------------------ 部分暂存（hunk / 行级） ------------------------------
   * 「只提交这次改动的一部分」是提交环节最高频的诉求，底层都是同一条路：
   * **构造一条只含选中改动的补丁**，再按方向施加（stage 正向进暂存区 / unstage 反向退暂存区 /
   * discard 反向改工作区）。补丁构造在 buildPartialPatch（纯函数，见文件末）。
   * ---------------------------------------------------------------------------------- */

  /** 单文件原始补丁：`worktree` = 暂存区 → 工作区；`index` = HEAD → 暂存区。 */
  private async filePatchText(root: string, path: string, side: "worktree" | "index"): Promise<string> {
    const args = ["diff", "--no-color", "--no-ext-diff", "--find-renames", "-U3"]
    if (side === "index") args.push("--cached")
    args.push("--", path)
    const res = await this.run(args, root, { allowFail: true })
    if (res.code !== 0) throw new GitError(422, (res.stderr || "git diff 失败").trim())
    return res.stdout
  }

  /** 部分操作的适用性：新增/删除/重命名/二进制没有「部分」可言，整文件操作才是它们的语义。 */
  private assertPartialOk(raw: string, path: string): void {
    if (!raw.trim()) throw new GitError(422, `「${path}」在当前状态下没有可比对的改动`)
    if (/^(new file mode|deleted file mode)/m.test(raw)) throw new GitError(422, "新增／删除的文件不支持部分操作，请对整文件进行")
    if (/^Binary files /m.test(raw) || /^GIT binary patch/m.test(raw)) throw new GitError(422, "二进制文件不支持部分操作")
    if (!/^@@/m.test(raw)) throw new GitError(422, `「${path}」没有逐行改动可供部分操作`)
  }

  /**
   * 部分暂存：把选中改动写入暂存区，其余留在工作区。
   *
   * 方向：补丁取「暂存区 → 工作区」（`git diff`），`git apply --cached` 把选中部分落到 index，
   * 工作区不受影响——所以可以反复执行（先暂存一块、再暂存另一块）。
   * 生成补丁时的行号与施加时的实际情况若有偏移，由 `git apply` 的上下文匹配兜底：
   * 它要么整体成功、要么整体失败，不会写进半个补丁。
   */
  async stageHunks(dir: string, path: string, selections: HunkSelection[]): Promise<{ hunks: number[]; changed: number }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const raw = await this.filePatchText(root, path, "worktree")
      this.assertPartialOk(raw, path)
      const built = buildPartialPatch(raw, selections)
      if (!built.patch) throw new GitError(422, "选中的改动已不在工作区（内容可能已变化，请刷新后重试）")
      await this.run(["apply", "--cached", "--unidiff-zero", "--whitespace=nowarn", "-"], root, { input: built.patch })
      this.invalidate(root)
      return { hunks: built.hunks, changed: built.changed }
    })
  }

  /**
   * 部分取消暂存：把选中改动从暂存区退回工作区（等价 `git reset -p`）。
   *
   * 方向：补丁取「HEAD → 暂存区」（`git diff --cached`），它的新侧正是暂存区当前内容，
   * 故用 `--cached --reverse` 施加——只把选中的那部分还原成 HEAD 版本，其余仍留在暂存区。
   */
  async unstageHunks(dir: string, path: string, selections: HunkSelection[]): Promise<{ hunks: number[]; changed: number }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const head = await this.run(["rev-parse", "--verify", "--quiet", "HEAD"], root, { allowFail: true })
      if (head.code !== 0 || !head.stdout.trim()) throw new GitError(422, "仓库尚无提交，新增文件请整文件取消暂存")
      const raw = await this.filePatchText(root, path, "index")
      this.assertPartialOk(raw, path)
      const built = buildPartialPatch(raw, selections)
      if (!built.patch) throw new GitError(422, "选中的改动已不在暂存区（内容可能已变化，请刷新后重试）")
      await this.run(["apply", "--cached", "--reverse", "--unidiff-zero", "--whitespace=nowarn", "-"], root, { input: built.patch })
      this.invalidate(root)
      return { hunks: built.hunks, changed: built.changed }
    })
  }

  /**
   * 部分丢弃：撤掉工作区里选中的改动，其余改动保留。
   *
   * 备份沿用整文件丢弃的机制（`git stash push` 建备份条目）：建完立即 `stash apply --index`
   * 把工作区与暂存区原样还原，备份条目留在栈里——所以备份是**无副作用**的，真正的删除是后面那一步。
   * 还原失败即中止：此时改动完整躺在 stash@{0} 里，不会丢。
   */
  async discardHunks(
    dir: string,
    path: string,
    selections: HunkSelection[],
    opts: { backup?: boolean } = {},
  ): Promise<{ hunks: number[]; changed: number; backupRef?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const raw = await this.filePatchText(root, path, "worktree")
      this.assertPartialOk(raw, path)
      const built = buildPartialPatch(raw, selections)
      if (!built.patch) throw new GitError(422, "选中的改动已不在工作区（内容可能已变化，请刷新后重试）")
      let backupRef: string | undefined
      if (opts.backup !== false) {
        const msg = `gebai-backup-${new Date().toISOString().replace(/[:.]/g, "-")}`
        const res = await this.run(["stash", "push", "-u", "-m", msg, "--", path], root, { allowFail: true })
        if (res.code === 0 && !/No local changes/i.test(res.stdout + res.stderr)) {
          const back = await this.run(["stash", "apply", "--index"], root, { allowFail: true })
          if (back.code !== 0) {
            throw new GitError(422, `丢弃前的备份还原失败，已中止（改动仍在 stash@{0} 中，可手动恢复）：${(back.stderr || "").trim()}`)
          }
          backupRef = "stash@{0}"
        }
      }
      await this.run(["apply", "--reverse", "--unidiff-zero", "--whitespace=nowarn", "-"], root, { input: built.patch })
      this.invalidate(root)
      return { hunks: built.hunks, changed: built.changed, backupRef }
    })
  }

  /**
   * 三向暂存编辑器：把一份**任意内容**写入暂存区（不动工作区、不动 HEAD）。
   *
   * 与 stageHunks 的区别是「粒度」：前者按 diff 切块，这里直接给定完整文件内容——
   * 用户在三窗格中间栏（HEAD ｜ 暂存结果 ｜ 工作区）改完什么样，暂存区就是什么样。
   * 走 `hash-object` + `update-index` 而不是写文件再 add：工作区文件不该被暂存动作碰到。
   */
  async stageContent(dir: string, path: string, content: string): Promise<{ hash: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      // 仓库开了 autocrlf / 属性过滤时，入 index 的字节应与 `git add` 一致，故传 --path 走同一套 filter
      const blob = await this.run(["hash-object", "-w", "--stdin", "--path", path], root, { input: content })
      const hash = blob.stdout.trim()
      if (!hash) throw new GitError(422, "写入 blob 失败")
      // 模式沿用索引里已有的（100755 可执行文件不能被降级成 100644）
      const ls = await this.run(["ls-files", "-s", "--", path], root, { allowFail: true })
      const mode = /^(\d{6})\s/.exec(ls.stdout.trim())?.[1] ?? "100644"
      await this.run(["update-index", "--add", "--cacheinfo", `${mode},${hash},${path}`], root)
      this.invalidate(root)
      return { hash }
    })
  }

  async commit(
    dir: string,
    opts: { message: string; paths?: string[]; amend?: boolean; signoff?: boolean; author?: string; allowEmpty?: boolean },
  ): Promise<{ hash: string; subject: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    const message = String(opts.message ?? "").trim()
    if (!message && !opts.amend) throw new GitError(422, "提交信息不能为空")
    return this.serialize(root, async () => {
      if (opts.paths && opts.paths.length) await this.run(["add", "--", ...opts.paths], root)
      const args = ["commit", "-F", "-"]
      if (opts.amend) args.push("--amend")
      if (opts.signoff) args.push("--signoff")
      if (opts.allowEmpty) args.push("--allow-empty")
      if (opts.author) args.push(`--author=${opts.author}`)
      const res = await this.run(args, root, { input: message ? `${message}\n` : undefined, allowFail: true })
      if (res.code !== 0) throw new GitError(422, (res.stderr || res.stdout || "提交失败").trim())
      this.invalidate(root)
      const hashRes = await this.run(["rev-parse", "HEAD"], root, { allowFail: true })
      const hash = hashRes.stdout.trim()
      const subj = await this.run(["log", "-1", "--pretty=%s"], root, { allowFail: true })
      return { hash, subject: subj.stdout.trim() }
    })
  }

  async branchOp(
    dir: string,
    op: { action: "create" | "checkout" | "delete" | "rename" | "track" | "upstream"; name: string; startPoint?: string; newName?: string; force?: boolean; remote?: boolean },
  ): Promise<void> {
    if (op.remote) this.assertRemote()
    else this.assertWrite()
    const root = await this.requireRepo(dir)
    await this.serialize(root, async () => {
      if (op.action === "create") await this.run(["branch", ...(op.force ? ["-f"] : []), op.name, ...(op.startPoint ? [op.startPoint] : [])], root)
      else if (op.action === "checkout") await this.run(["checkout", op.name], root)
      else if (op.action === "rename") await this.run(["branch", "-m", op.name, op.newName ?? ""], root)
      else if (op.action === "track") await this.run(["branch", "--set-upstream-to", op.startPoint ?? "", op.name], root)
      else if (op.action === "upstream") await this.run(["branch", `--set-upstream-to=${op.startPoint ?? ""}`, op.name], root)
      else if (op.remote) {
        // 远程分支删除就是一次带删除的推送（`git push <remote> --delete <branch>`）；
        // 远程名从分支全名解析（远程分支在前端用全名，形如 origin/feat）
        const slash = op.name.indexOf("/")
        if (slash <= 0) throw new GitError(422, `远程分支名需要形如 <remote>/<branch>：${op.name}`)
        await this.run(["push", op.name.slice(0, slash), "--delete", op.name.slice(slash + 1)], root)
      } else await this.run(["branch", op.force ? "-D" : "-d", op.name], root)
      this.invalidate(root)
    })
  }

  /**
   * 检出**远程**分支：一次动作里包含「按需建本地同名分支 + 带上跟踪 + 检出」。
   *
   * 为什么不交给 `git checkout <remote>/<branch>` 的 DWIM（自动建同名本地分支）：DWIM 在
   * 两个远程有同名分支时直接拒绝，报的还是 `is not a commit` 之类看不出所以然的话；而界面上的
   * 那一行本来就写着 `origin/feat`，用户的意思很明确。这里显式解析 → 显式 `-b --track`，
   * 失败的报错也就落在真正的原因上（工作区脏、分支名非法）。
   *
   * 三条路径（返回 `created` 让前端说清楚到底做了什么）：
   *  · 本地没有同名分支 → `git checkout -b <short> --track <remote>/<short>`；
   *  · 本地**已有**同名分支 → 直接检出它，**不改它的上游**——那可能是用户自己的本地分支，
   *    它跟踪谁、走到哪个提交，都不该被「检出」这个动作偷偷改掉；
   *  · 名字解析按**已知远程名**做最长前缀匹配：远程分支名本身可以带斜杠（`origin/feature/alpha`），
   *    远程名理论上也可带，取第一个 `/` 之前的部分会把两者都解析错。
   */
  async checkoutRemote(dir: string, ref: string): Promise<{ local: string; created: boolean; upstream?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    const full = ref.trim().replace(/^refs\/remotes\//, "")
    if (!full) throw new GitError(422, "未指定远程分支")
    const remote = (await this.remotes(root))
      .map((r) => r.name)
      .sort((a, b) => b.length - a.length)
      .find((n) => full.startsWith(`${n}/`))
    if (!remote) throw new GitError(422, `「${full}」不在已知远程列表里：先抓取远程分支，或检查远程名`)
    const short = full.slice(remote.length + 1)
    if (!short) throw new GitError(422, `远程分支名不完整：${full}`)
    return this.serialize(root, async () => {
      const exists = (await this.run(["show-ref", "--verify", "--quiet", `refs/heads/${short}`], root, { allowFail: true })).code === 0
      if (exists) await this.run(["checkout", short], root)
      else {
        const res = await this.run(["checkout", "-b", short, "--track", full], root, { allowFail: true })
        if (res.code !== 0) throw new GitError(422, (res.stderr || res.stdout || "检出失败").trim())
      }
      this.invalidate(root)
      return exists ? { local: short, created: false } : { local: short, created: true, upstream: full }
    })
  }

  async checkoutRef(dir: string, ref: string, opts: { detach?: boolean } = {}): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    await this.serialize(root, () => this.run(["checkout", ...(opts.detach ? ["--detach"] : []), ref], root))
    this.invalidate(root)
  }

  async merge(dir: string, ref: string, opts: { noFf?: boolean; squash?: boolean; message?: string } = {}): Promise<{ ok: boolean; conflicts: string[]; output: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args = ["merge", "--no-edit"]
      if (opts.noFf) args.push("--no-ff")
      if (opts.squash) args.push("--squash")
      if (opts.message) args.push("-m", opts.message)
      args.push(ref)
      const res = await this.run(args, root, { allowFail: true })
      this.invalidate(root)
      const st = await this.status(root)
      return { ok: res.code === 0, conflicts: st.changes.filter((c) => c.conflicted).map((c) => c.path), output: (res.stdout + res.stderr).trim() }
    })
  }

  async rebase(dir: string, ref: string, opts: { abort?: boolean; continue?: boolean; skip?: boolean } = {}): Promise<{ ok: boolean; conflicts: string[]; output: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args = ["rebase"]
      if (opts.abort) args.push("--abort")
      else if (opts.continue) args.push("--continue")
      else if (opts.skip) args.push("--skip")
      else args.push(ref)
      const res = await this.run(args, root, { allowFail: true, env: { GIT_EDITOR: "true" } })
      this.invalidate(root)
      const st = await this.status(root)
      return { ok: res.code === 0, conflicts: st.changes.filter((c) => c.conflicted).map((c) => c.path), output: (res.stdout + res.stderr).trim() }
    })
  }

  async cherryPick(dir: string, ref: string, opts: { abort?: boolean; continue?: boolean } = {}): Promise<{ ok: boolean; conflicts: string[]; output: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args = ["cherry-pick"]
      if (opts.abort) args.push("--abort")
      else if (opts.continue) args.push("--continue")
      else args.push(ref)
      const res = await this.run(args, root, { allowFail: true, env: { GIT_EDITOR: "true" } })
      this.invalidate(root)
      const st = await this.status(root)
      return { ok: res.code === 0, conflicts: st.changes.filter((c) => c.conflicted).map((c) => c.path), output: (res.stdout + res.stderr).trim() }
    })
  }

  async revert(dir: string, ref: string, opts: { abort?: boolean; continue?: boolean; noCommit?: boolean } = {}): Promise<{ ok: boolean; conflicts: string[]; output: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args = ["revert", "--no-edit"]
      if (opts.abort) args.push("--abort")
      else if (opts.continue) args.push("--continue")
      else if (opts.noCommit) args.push("--no-commit")
      if (!opts.abort && !opts.continue) args.push(ref)
      const res = await this.run(args, root, { allowFail: true, env: { GIT_EDITOR: "true" } })
      this.invalidate(root)
      const st = await this.status(root)
      return { ok: res.code === 0, conflicts: st.changes.filter((c) => c.conflicted).map((c) => c.path), output: (res.stdout + res.stderr).trim() }
    })
  }

  /* ------------------------------ 编辑历史（交互式变基） ------------------------------
   * 对齐 IDEA 的「Rebasing Commits」：pick / reword / squash / fixup / drop / 排序 / 停在某条编辑。
   *
   * 实现取向：**自己重放提交**（切到基准 → 逐条 cherry-pick → 回写分支），而不是 `git rebase -i`：
   * ① `-i` 要一个交互式序列编辑器（GIT_SEQUENCE_EDITOR），跨平台得写临时脚本，而每一步的语义
   *    （压缩时如何合并提交信息、停在哪条）依旧要自己掌握；
   * ② 重放把「计划」变成**我们自己的数据**——冲突或暂停时能把它落盘，继续与中止都可控。
   *
   * 安全网：动原分支前先建备份分支 `gebai/backup-<ts>`，任何一步出错都能回原状。
   * ---------------------------------------------------------------------------------- */

  /** 计划文件路径（落在仓库自己的 git 目录里：切分支、刷新页面都不会丢）。 */
  private async editPlanPath(root: string): Promise<string> {
    const res = await this.run(["rev-parse", "--absolute-git-dir"], root, { allowFail: true })
    return join(res.stdout.trim() || join(root, ".git"), "gebai-history-edit.json")
  }

  private async readEditPlan(root: string): Promise<HistoryEditPlan | null> {
    try {
      const plan = JSON.parse(readFileSync(await this.editPlanPath(root), "utf8")) as HistoryEditPlan
      return plan && Array.isArray(plan.steps) && plan.steps.length ? plan : null
    } catch {
      return null
    }
  }

  private async writeEditPlan(root: string, plan: HistoryEditPlan): Promise<void> {
    await Bun.write(await this.editPlanPath(root), `${JSON.stringify(plan, null, 2)}\n`)
  }

  private async clearEditPlan(root: string): Promise<void> {
    rmSync(await this.editPlanPath(root), { force: true })
  }

  /** 仓库是否处于「编辑历史」中途（前端据此显示继续/中止横幅）。 */
  async editPlan(dir: string): Promise<HistoryEditPlan | null> {
    const root = await this.requireRepo(dir)
    return this.readEditPlan(root)
  }

  /**
   * 按计划重放提交。`plan.index` 指向下一条待处理的步骤，就地推进；
   * 遇冲突或 `edit` 动作就停下来（计划落盘），由调用方决定继续还是中止。
   */
  private async replay(root: string, plan: HistoryEditPlan): Promise<{ applied: number; conflicts: string[]; output: string; halted: null | "conflict" | "edit" }> {
    let applied = 0
    const conflicts: string[] = []
    const logs: string[] = []
    const editorEnv = { GIT_EDITOR: "true", GIT_SEQUENCE_EDITOR: "true" }

    while (plan.index < plan.steps.length) {
      const step = plan.steps[plan.index]!
      const commit = step.commit
      // 压合/修补需要「上一条」才有意义——计划的第一条不能是它们（前端也会拦住）
      if ((step.action === "squash" || step.action === "fixup") && plan.index === 0) {
        throw new GitError(422, "第一条提交不能用压合／修补（没有可合并的上一条）")
      }
      if (step.action === "drop") {
        plan.index += 1
        continue
      }
      const prevMsg = step.action === "squash" || step.action === "fixup" ? await this.lastMessage(root) : ""
      const res = await this.run(["cherry-pick", commit], root, { allowFail: true, env: editorEnv })
      const text = (res.stdout + res.stderr).trim()
      if (res.code !== 0) {
        // 「已包含同样的改动」（重放后变空）不算失败：这条改动已经在历史里了，跳过即可
        if (/nothing to commit|now empty|previously applied/i.test(text)) {
          await this.run(["cherry-pick", "--skip"], root, { allowFail: true, env: editorEnv })
          logs.push(`${commit.slice(0, 8)}：改动已在历史中，已跳过`)
          plan.index += 1
          applied += 1
          continue
        }
        const st = await this.status(root)
        for (const c of st.changes.filter((x) => x.conflicted)) conflicts.push(c.path)
        if (conflicts.length) {
          // 停在这一条：把「做到哪、什么动作、上一条信息」一并存下，继续时才接得上后处理
          plan.pending = { index: plan.index, action: step.action, prevMsg }
          await this.writeEditPlan(root, plan)
          this.invalidate(root)
          return { applied, conflicts, output: [...logs, text].join("\n").trim(), halted: "conflict" }
        }
        await this.writeEditPlan(root, plan)
        throw new GitError(422, `重放 ${commit.slice(0, 8)} 失败：${text || "未知错误"}（计划已保留，可中止以恢复原状）`)
      }
      await this.postStep(root, step, prevMsg)
      logs.push(text)
      plan.index += 1
      applied += 1
      if (step.action === "edit") {
        await this.writeEditPlan(root, plan)
        this.invalidate(root)
        return { applied, conflicts, output: [...logs, `已停在 ${commit.slice(0, 8)}，改完后续继续`].join("\n").trim(), halted: "edit" }
      }
    }
    this.invalidate(root)
    return { applied, conflicts, output: logs.join("\n").trim(), halted: null }
  }

  /** 上一条提交的完整提交信息（压合时用来拼合并后的信息）。 */
  private async lastMessage(root: string): Promise<string> {
    return (await this.run(["log", "-1", "--pretty=%B"], root, { allowFail: true })).stdout.trim()
  }

  /**
   * 一条提交落地后的后处理（reword 改信息；squash/fixup 并入上一条）。
   * 压合的写法是「先正常 cherry-pick 出提交，再 `reset --soft HEAD~1` 把它拆回暂存区，
   * 最后 `commit --amend` 让上一条吸收」——好处是**中途出冲突也走 git 自己的 CHERRY_PICK_HEAD 状态**，
   * 继续/中止都能沿用 git 的语义（用 `--no-commit` 则冲突后无法区分后处理该不该做）。
   */
  private async postStep(root: string, step: HistoryStep, prevMsg: string): Promise<void> {
    const env = { GIT_EDITOR: "true" }
    if (step.action === "reword" && step.message?.trim()) {
      const amend = await this.run(["commit", "--amend", "-F", "-"], root, { allowFail: true, input: `${step.message.trim()}\n`, env })
      if (amend.code !== 0) throw new GitError(422, (amend.stderr || amend.stdout || "改写提交信息失败").trim())
      return
    }
    if (step.action !== "squash" && step.action !== "fixup") return
    const soft = await this.run(["reset", "--soft", "HEAD~1"], root, { allowFail: true })
    if (soft.code !== 0) throw new GitError(422, (soft.stderr || soft.stdout || "压合失败").trim())
    if (step.action === "fixup") {
      const amend = await this.run(["commit", "--amend", "--no-edit"], root, { allowFail: true, env })
      if (amend.code !== 0) throw new GitError(422, (amend.stderr || amend.stdout || "修补失败").trim())
      return
    }
    const orig = (await this.run(["log", "-1", "--pretty=%B", step.commit], root, { allowFail: true })).stdout.trim()
    const message = step.message?.trim() || (prevMsg && orig && prevMsg !== orig ? `${prevMsg}\n\n${orig}` : prevMsg || orig)
    const amend = await this.run(["commit", "--amend", "-F", "-"], root, { allowFail: true, input: `${message}\n`, env })
    if (amend.code !== 0) throw new GitError(422, (amend.stderr || amend.stdout || "压合失败").trim())
  }

  /** 重放结束后把原分支指向新历史（当前处于游离 HEAD，故 `branch -f` 合法）。 */
  private async finishReplay(root: string, plan: HistoryEditPlan): Promise<{ branch: string; head: string }> {
    const head = (await this.run(["rev-parse", "HEAD"], root)).stdout.trim()
    await this.run(["branch", "-f", plan.branch, head], root)
    await this.run(["checkout", plan.branch], root)
    await this.clearEditPlan(root)
    this.invalidate(root)
    return { branch: plan.branch, head }
  }

  /**
   * 编辑当前分支历史（IDEA 的交互式变基）。
   *
   * `base` 是**基准提交**（其后的提交才可编辑，与 `git rebase -i <base>` 一致），
   * `steps` 按新顺序给出要保留/改写的提交。要求：在分支上、工作区干净。
   */
  async editHistory(
    dir: string,
    opts: { base: string; steps: HistoryStep[] },
  ): Promise<{ ok: boolean; applied: number; conflicts: string[]; output: string; halted: null | "conflict" | "edit"; backupBranch?: string; branch?: string; head?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const steps = (opts.steps ?? []).filter((s) => s && typeof s.commit === "string" && s.commit)
      if (!steps.length) throw new GitError(422, "没有要重放的提交")
      const base = String(opts.base ?? "").trim()
      if (!base) throw new GitError(422, "未指定基准提交")
      if (await this.readEditPlan(root)) throw new GitError(422, "已有一个未完成的编辑历史，请先继续或中止")
      const branchRes = await this.run(["symbolic-ref", "--quiet", "--short", "HEAD"], root, { allowFail: true })
      const branch = branchRes.stdout.trim()
      if (branchRes.code !== 0 || !branch) throw new GitError(422, "当前处于游离 HEAD，编辑历史需要先切到一个分支")
      const dirty = await this.run(["status", "--porcelain"], root, { allowFail: true })
      if (dirty.stdout.trim()) throw new GitError(422, "工作区有未提交的改动，请先提交或暂存（编辑历史要求干净的工作区）")
      const anc = await this.run(["merge-base", "--is-ancestor", base, "HEAD"], root, { allowFail: true })
      if (anc.code !== 0) throw new GitError(422, `${base} 不是当前分支的祖先提交，无法作为编辑基准`)
      for (const s of steps) {
        if (!["pick", "drop", "reword", "squash", "fixup", "edit"].includes(s.action)) throw new GitError(422, `不支持的动作：${s.action}`)
        const parents = await this.run(["rev-list", "--parents", "-n", "1", s.commit], root, { allowFail: true })
        if (parents.stdout.trim().split(/\s+/).length > 2) throw new GitError(422, `${s.commit.slice(0, 8)} 是合并提交，编辑历史不支持重放合并提交`)
      }
      const originalHead = (await this.run(["rev-parse", "HEAD"], root)).stdout.trim()
      const backupBranch = `gebai/backup-${Date.now()}`
      await this.run(["branch", backupBranch], root, { allowFail: true })
      const plan: HistoryEditPlan = { branch, base, originalHead, backupBranch, steps, index: 0 }
      await this.writeEditPlan(root, plan)
      await this.run(["checkout", "--detach", base], root)
      const res = await this.replay(root, plan)
      if (res.halted) {
        return { ok: false, applied: res.applied, conflicts: res.conflicts, output: res.output, halted: res.halted, backupBranch, branch }
      }
      const done = await this.finishReplay(root, plan)
      return { ok: true, applied: res.applied, conflicts: [], output: res.output, halted: null, backupBranch, branch: done.branch, head: done.head }
    })
  }

  /** 继续未完成的编辑历史（冲突解决后 / `edit` 暂停后）。 */
  async continueHistoryEdit(dir: string): Promise<{ ok: boolean; applied: number; conflicts: string[]; output: string; halted: null | "conflict" | "edit"; branch?: string; head?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const plan = await this.readEditPlan(root)
      if (!plan) throw new GitError(422, "没有未完成的编辑历史")
      const pending = plan.pending
      const inCherryPick = async (): Promise<boolean> => {
        const r = await this.run(["rev-parse", "--verify", "--quiet", "CHERRY_PICK_HEAD"], root, { allowFail: true })
        return r.code === 0 && !!r.stdout.trim()
      }
      if (await inCherryPick()) {
        const st = await this.status(root)
        const left = st.changes.filter((c) => c.conflicted).map((c) => c.path)
        if (left.length) return { ok: false, applied: 0, conflicts: left, output: "仍有未解决的冲突", halted: "conflict" }
        const cont = await this.run(["cherry-pick", "--continue"], root, { allowFail: true, env: { GIT_EDITOR: "true" } })
        if (cont.code !== 0) throw new GitError(422, (cont.stderr || cont.stdout || "继续 cherry-pick 失败").trim())
        // 冲突的那一条刚落地，压合／改写信息还得补上（当时只做到 cherry-pick）
        if (pending) {
          const step = plan.steps[pending.index]
          if (step) await this.postStep(root, step, pending.prevMsg)
          plan.index = pending.index + 1
          plan.pending = undefined
        } else {
          plan.index += 1
        }
      } else if (pending) {
        // CHERRY_PICK_HEAD 不在了：那一步已被外部（命令行）收尾，按原样保留
        plan.index = pending.index + 1
        plan.pending = undefined
      }
      const res = await this.replay(root, plan)
      if (res.halted) return { ok: false, applied: res.applied, conflicts: res.conflicts, output: res.output, halted: res.halted }
      const done = await this.finishReplay(root, plan)
      return { ok: true, applied: res.applied, conflicts: [], output: res.output, halted: null, branch: done.branch, head: done.head }
    })
  }

  /** 中止编辑历史并回到原状（分支指回原 HEAD，备份分支保留供比对）。 */
  async abortHistoryEdit(dir: string): Promise<{ branch: string; restored: string; backupBranch?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const plan = await this.readEditPlan(root)
      if (!plan) throw new GitError(422, "没有未完成的编辑历史")
      await this.run(["cherry-pick", "--abort"], root, { allowFail: true, env: { GIT_EDITOR: "true" } })
      await this.run(["checkout", "--force", plan.branch], root, { allowFail: true })
      await this.run(["reset", "--hard", plan.originalHead], root, { allowFail: true })
      await this.clearEditPlan(root)
      this.invalidate(root)
      return { branch: plan.branch, restored: plan.originalHead, backupBranch: plan.backupBranch }
    })
  }

   /** reset（hard 时可选自动建备份分支）。 */
  async reset(dir: string, ref: string, mode: "soft" | "mixed" | "hard", opts: { backup?: boolean } = {}): Promise<{ backupBranch?: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      let backupBranch: string | undefined
      if (mode === "hard" && opts.backup) {
        backupBranch = `gebai/backup-${Date.now()}`
        await this.run(["branch", backupBranch], root, { allowFail: true })
      }
      await this.run(["reset", `--${mode}`, ref], root)
      this.invalidate(root)
      return { backupBranch }
    })
  }

  async stashOp(dir: string, action: "push" | "pop" | "apply" | "drop" | "show" | "clear", opts: { message?: string; index?: number; staged?: boolean; path?: string } = {}): Promise<{ output: string }> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args = ["stash", action]
      if (action === "push") {
        if (opts.staged) args.push("--staged")
        if (opts.message) args.push("-m", opts.message)
        if (opts.path) args.push("--", opts.path)
      } else if (action === "show") args.push(`stash@{${opts.index ?? 0}}`, "--stat")
      else if (opts.index !== undefined) args.push(`stash@{${opts.index}}`)
      const res = await this.run(args, root, { allowFail: true })
      if (res.code !== 0) throw new GitError(422, (res.stderr || res.stdout || `stash ${action} 失败`).trim())
      this.invalidate(root)
      return { output: (res.stdout + res.stderr).trim() }
    })
  }

  async tagOp(dir: string, action: "create" | "delete", name: string, opts: { ref?: string; message?: string; force?: boolean } = {}): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    await this.serialize(root, async () => {
      if (action === "create") {
        const args = ["tag"]
        if (opts.force) args.push("-f")
        if (opts.message) args.push("-a", name, "-m", opts.message)
        else args.push(name)
        if (opts.ref) args.push(opts.ref)
        await this.run(args, root)
      } else await this.run(["tag", "-d", name], root)
      this.invalidate(root)
    })
  }

  async remoteOp(dir: string, action: "add" | "remove" | "set-url", name: string, url?: string): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    await this.serialize(root, async () => {
      if (action === "add") await this.run(["remote", "add", name, url ?? ""], root)
      else if (action === "remove") await this.run(["remote", "remove", name], root)
      else await this.run(["remote", "set-url", name, url ?? ""], root)
      this.invalidate(root)
    })
  }

  /** fetch / pull / push（网络操作，长超时；失败原样回传可读消息）。 */
  async network(
    dir: string,
    action: "fetch" | "pull" | "push",
    opts: { remote?: string; all?: boolean; branch?: string; refspec?: string; forceWithLease?: boolean; rebase?: boolean; ffOnly?: boolean; tags?: boolean; prune?: boolean; setUpstream?: boolean } = {},
  ): Promise<{ ok: boolean; output: string }> {
    this.assertRemote()
    const root = await this.requireRepo(dir)
    return this.serialize(root, async () => {
      const args: string[] = [action]
      // --all 只在 fetch 有意义（pull/push 永远作用于当前分支）；与 remote 互斥，--all 优先
      if (opts.all && action === "fetch") args.push("--all")
      if (opts.prune && action === "fetch") args.push("--prune")
      if (opts.tags) args.push("--tags")
      if (action === "pull") {
        if (opts.rebase) args.push("--rebase")
        if (opts.ffOnly) args.push("--ff-only")
      }
      if (action === "push") {
        if (opts.forceWithLease) args.push("--force-with-lease")
        if (opts.setUpstream) args.push("--set-upstream")
      }
      if (opts.remote && !(opts.all && action === "fetch")) args.push(opts.remote)
      if (opts.refspec) args.push(opts.refspec)
      else if (opts.branch) args.push(opts.branch)
      const res = await this.run(args, root, { allowFail: true, timeout: NET_TIMEOUT_MS })
      this.invalidate(root)
      return { ok: res.code === 0, output: (res.stdout + res.stderr).trim() }
    })
  }

  async init(dir: string, opts: { bare?: boolean; initialBranch?: string } = {}): Promise<void> {
    this.assertWrite()
    const args = ["init"]
    if (opts.bare) args.push("--bare")
    if (opts.initialBranch) args.push(`--initial-branch=${opts.initialBranch}`)
    await this.run(args, dir)
    this.invalidate(dir)
  }

  /** 追加 .gitignore 条目（文件树右键「忽略」）。 */
  async addIgnore(dir: string, rootAbs: string, entries: string[]): Promise<void> {
    this.assertWrite()
    const root = await this.requireRepo(dir)
    const file = join(root, ".gitignore")
    let existing = ""
    try {
      existing = await Bun.file(file).text()
    } catch {
      existing = ""
    }
    const lines = existing.split(/\r?\n/)
    const add = entries.filter((e) => e.trim() && !lines.includes(e))
    if (!add.length) return
    const sep = existing && !existing.endsWith("\n") ? "\n" : ""
    await Bun.write(file, `${existing}${sep}${add.join("\n")}\n`)
    void rootAbs
  }
}

/** 变更条目构造（porcelain v2 状态码 → 语义化）。 */
function makeChange(path: string, xy: string, extra: { origPath?: string; renamed?: boolean; untracked?: boolean; conflicted?: boolean } = {}): GitChange {
  const index = xy[0] ?? "."
  const worktree = xy[1] ?? "."
  const untracked = extra.untracked ?? xy === "??"
  const conflicted = extra.conflicted ?? (index === "U" || worktree === "U" || xy === "AA" || xy === "DD")
  const renamed = extra.renamed ?? (index === "R" || worktree === "R")
  const staged = !untracked && !conflicted && index !== "." && index !== "?"
  const unstaged = !untracked && !conflicted && worktree !== "." && worktree !== "?"
  const code = index !== "." && index !== "?" ? index : worktree
  const kind: GitChange["kind"] = conflicted
    ? "conflicted"
    : untracked
      ? "untracked"
      : renamed
        ? "renamed"
        : code === "A"
          ? "added"
          : code === "D"
            ? "deleted"
            : code === "M"
              ? "modified"
              : code === "T"
                ? "typechange"
                : code === "C"
                  ? "copied"
                  : "unknown"
  return { path, origPath: extra.origPath, index, worktree, untracked, conflicted, renamed, staged, unstaged, kind }
}

/** 进行中的多步操作探测（.git 目录标记文件）。 */
function detectOperation(root: string): GitStatus["operation"] {
  const gitDir = join(root, ".git")
  if (existsSync(join(gitDir, "MERGE_HEAD"))) return "merge"
  if (existsSync(join(gitDir, "rebase-merge")) || existsSync(join(gitDir, "rebase-apply"))) {
    return existsSync(join(gitDir, "rebase-apply", "applying")) ? "am" : "rebase"
  }
  if (existsSync(join(gitDir, "CHERRY_PICK_HEAD"))) return "cherry-pick"
  if (existsSync(join(gitDir, "REVERT_HEAD"))) return "revert"
  if (existsSync(join(gitDir, "BISECT_LOG"))) return "bisect"
  return undefined
}

/**
 * 部分操作的选中项：`hunk` 为差异里的 hunk 序号（0 起，与 parseUnifiedDiff 的顺序一致），
 * `lines` 为该块内**改动行**的序号（0 起，与 hunk.lines 顺序一致）——缺省表示整块。
 */
export interface HunkSelection {
  hunk: number
  lines?: number[]
}

export interface PartialPatch {
  /** 可直接交给 `git apply` 的补丁文本（没有选中任何改动时为空串） */
  patch: string
  /** 实际纳入的 hunk 序号（原顺序） */
  hunks: number[]
  /** 纳入的改动行数（+ 与 - 合计） */
  changed: number
}

/**
 * 从单文件 unified diff 里**切出选中的改动**，构造一条只含这些改动的补丁。
 *
 * 规则（与 `git add -p` 同一套语义）：
 * - 未选中的 `+` 行**整行丢弃**——不进新侧，等于「不添加」；
 * - 未选中的 `-` 行**降级为上下文**——旧侧本来就有这一行，改写成上下文后既不删也不加；
 * - 上下文行原样保留，所以补丁仍能精确落位（`git apply` 靠上下文匹配，位置不对就整体失败）；
 * - hunk 头按新计数重写：旧侧计数不变（`-`→上下文本就不改旧侧），新侧减去被丢弃的 `+` 行；
 * - 整块都没选中改动时跳过该块；`\ No newline at end of file` 只跟随被发出的那一行。
 *
 * 纯函数：不碰文件系统、不跑 git——「构造错了就是静默改错内容」，必须能单独测。
 */
export function buildPartialPatch(rawDiff: string, selections: HunkSelection[]): PartialPatch {
  const lines = rawDiff.replace(/\n$/, "").split("\n")
  const starts: number[] = []
  for (let i = 0; i < lines.length; i++) if (lines[i]!.startsWith("@@")) starts.push(i)
  if (!starts.length) return { patch: "", hunks: [], changed: 0 }

  const picked = new Map<number, Set<number> | null>()
  for (const s of selections) picked.set(s.hunk, s.lines ? new Set(s.lines) : null)

  const out: string[] = lines.slice(0, starts[0]!)
  const hunks: number[] = []
  let changed = 0
  /** 已纳入块对新侧行号的净影响（新侧起点对齐用；位置匹配靠上下文，不靠它） */
  let delta = 0

  for (let k = 0; k < starts.length; k++) {
    const pick = picked.get(k)
    if (pick === undefined) continue
    const from = starts[k]!
    const to = k + 1 < starts.length ? starts[k + 1]! : lines.length
    const hm = /^@@ -(\d+)(?:,\d+)? \+\d+(?:,\d+)? @@/.exec(lines[from]!)
    const oldStart = hm ? Number(hm[1]) : 1

    const body: string[] = []
    let oldCount = 0
    let newCount = 0
    let touched = 0
    let lastEmitted = -1
    let idx = -1
    for (const raw of lines.slice(from + 1, to)) {
      if (raw.startsWith("\\")) {
        if (lastEmitted >= 0) body.push(raw)
        continue
      }
      idx++
      const sign = raw[0] ?? " "
      const selected = pick === null || pick.has(idx)
      if (sign === "+") {
        if (selected) {
          body.push(raw)
          lastEmitted = body.length - 1
          newCount++
          touched++
        } else {
          lastEmitted = -1
        }
      } else if (sign === "-") {
        if (selected) {
          body.push(raw)
          oldCount++
          touched++
        } else {
          body.push(` ${raw.slice(1)}`)
          oldCount++
          newCount++
        }
        lastEmitted = body.length - 1
      } else {
        body.push(raw)
        lastEmitted = body.length - 1
        oldCount++
        newCount++
      }
    }
    if (!touched) continue
    out.push(`@@ -${oldStart},${oldCount} +${oldStart + delta},${newCount} @@`)
    out.push(...body)
    hunks.push(k)
    changed += touched
    delta += newCount - oldCount
  }
  if (!hunks.length) return { patch: "", hunks: [], changed: 0 }
  return { patch: `${out.join("\n")}\n`, hunks, changed }
}

/**
 * 解析 unified diff 文本为结构化 hunks（多文件）。
 * 支持 `diff --git` 段、`new file`/`deleted file`/`rename` 元信息、二进制段与 `\ No newline` 标记。
 */
export function parseUnifiedDiff(text: string): GitFileDiff[] {
  const files: GitFileDiff[] = []
  let cur: GitFileDiff | null = null
  let hunk: GitDiffHunk | null = null
  let oldLine = 0
  let newLine = 0
  const push = () => {
    if (cur) files.push(cur)
    cur = null
    hunk = null
  }
  for (const line of text.split("\n")) {
    if (line.startsWith("diff --git ")) {
      push()
      const m = /^diff --git a\/(.*) b\/(.*)$/.exec(line)
      cur = { path: m?.[2] ?? "", oldPath: m?.[1], binary: false, hunks: [], additions: 0, deletions: 0 }
      continue
    }
    if (!cur) continue
    if (line.startsWith("new file mode")) {
      cur.status = "added"
      continue
    }
    if (line.startsWith("deleted file mode")) {
      cur.status = "deleted"
      continue
    }
    if (line.startsWith("rename from ")) {
      cur.oldPath = line.slice(12)
      cur.status = "renamed"
      continue
    }
    if (line.startsWith("rename to ")) {
      cur.path = line.slice(10)
      cur.status = "renamed"
      continue
    }
    if (line.startsWith("copy from ")) {
      cur.oldPath = line.slice(10)
      cur.status = "copied"
      continue
    }
    if (line.startsWith("copy to ")) {
      cur.path = line.slice(8)
      cur.status = "copied"
      continue
    }
    if (line.startsWith("Binary files ") || line.startsWith("GIT binary patch")) {
      cur.binary = true
      continue
    }
    if (line.startsWith("--- ")) continue
    if (line.startsWith("+++ ")) continue
    if (line.startsWith("index ") || line.startsWith("old mode") || line.startsWith("new mode") || line.startsWith("similarity index") || line.startsWith("dissimilarity index")) continue
    const hm = /^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(.*)$/.exec(line)
    if (hm) {
      oldLine = Number(hm[1])
      newLine = Number(hm[3])
      hunk = {
        header: line,
        oldStart: oldLine,
        oldLines: hm[2] === undefined ? 1 : Number(hm[2]),
        newStart: newLine,
        newLines: hm[4] === undefined ? 1 : Number(hm[4]),
        lines: [],
      }
      cur.hunks.push(hunk)
      continue
    }
    if (!hunk) continue
    if (line.startsWith("\\")) continue // \ No newline at end of file
    const marker = line[0]
    const body = line.slice(1)
    if (marker === "+") {
      hunk.lines.push({ type: "add", text: body, oldLine: null, newLine })
      newLine++
      cur.additions++
    } else if (marker === "-") {
      hunk.lines.push({ type: "del", text: body, oldLine, newLine: null })
      oldLine++
      cur.deletions++
    } else {
      hunk.lines.push({ type: "context", text: body, oldLine, newLine })
      oldLine++
      newLine++
    }
  }
  push()
  return files.filter((f) => f.hunks.length > 0 || f.binary || f.status)
}
