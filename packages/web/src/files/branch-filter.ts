/**
 * 分支栏的过滤（纯逻辑，可单测）：把分支清单按查询词筛成「本地 / 远程」两组。
 *
 * 为什么单独成模块：过滤规则一旦写进渲染函数，就只能靠“点开界面看结果”来验证——
 * 而这类规则错了不会报错，只会**少几行**（用户看到的是“我的分支不见了”，
 * 而不是“过滤写错了”，于是先怀疑仓库）。所以规则在这里定，单测钉住。
 *
 * 匹配口径（三条，都是实测下来最不容易误伤的）：
 *  1. **大小写不敏感**——分支名里大小写混用是常态（`feature/ABC`），按大小写敏感搜等于“搜不到”；
 *  2. **多个词按 AND 组合**（空格分隔）——`org feat` 应当能命中 `origin/feature/x`。
 *     单串子串匹配做不到这件事，而这正是记不全分支名时最常见的输入方式；
 *  3. 匹配字段 = 名称 + 上游 + 提交信息——搜提交信息能找到「那个改了什么的分支」
 *     （日志栏的范围选择器也是这个口径，两处一致，用户不用记哪个框搜什么）。
 *
 * 不做模糊/缩写匹配（`feax` → `feature/x`）：那种匹配会给出用户没问的结果，
 * 而分支名很短，输入完整的几个词已经够用。
 */
import type { GitBranchInfo } from "./api"

/** 过滤结果：两组各自保持入参顺序（服务端已按「当前分支 → 本地 → 远程」排好）。 */
export interface BranchFilterResult {
  /** 命中过滤的本地分支 */
  local: GitBranchInfo[]
  /** 命中过滤的远程分支 */
  remote: GitBranchInfo[]
  /** 过滤前的分支总数（空态的判据：总数 0 = 仓库没有分支，而不是“没搜到”） */
  total: number
  /** 命中数（= local.length + remote.length） */
  matched: number
}

/** 查询词切成小写词元；空串/空白 → 空数组（= 不过滤）。 */
export function branchQueryTokens(query: string | undefined): string[] {
  return (query ?? "")
    .trim()
    .toLowerCase()
    .split(/\s+/)
    .filter(Boolean)
}

/**
 * 按查询词过滤分支。
 *
 * 每个词元都必须命中同一分支的**某个字段**（词元之间 AND，字段之间 OR）：
 * 这与「输入几个词缩小范围」的直觉一致；反过来（词元之间 OR）会让加词反而变多。
 */
export function filterBranches(branches: GitBranchInfo[], query?: string): BranchFilterResult {
  const tokens = branchQueryTokens(query)
  const out: BranchFilterResult = { local: [], remote: [], total: branches.length, matched: 0 }
  for (const b of branches) {
    if (tokens.length) {
      // 三个字段各自小写一次；字段缺失按空串参与匹配（不影响 AND 语义）
      const fields = [b.name, b.upstream ?? "", b.subject ?? ""].map((s) => s.toLowerCase())
      if (!tokens.every((t) => fields.some((f) => f.includes(t)))) continue
    }
    ;(b.remote ? out.remote : out.local).push(b)
    out.matched++
  }
  return out
}

/**
 * 空态文案（列表空时要区分三种情况，否则用户无法判断该改过滤词还是该抓取远程）：
 *  · 仓库根本没有分支 → 提示可能还没有提交；
 *  · 有分支但被过滤掉 → 说清是过滤导致的，并给出条数（“我漏了多少”本身是信息）；
 *  · 有远程分支但被过滤掉、本地一条没有 → 仍按“被过滤掉”处理（同上一条，不自作主张）。
 */
export function branchEmptyText(r: BranchFilterResult): string {
  if (r.total === 0) return "暂无分支（仓库可能还没有任何提交）"
  return `没有匹配的分支（共 ${r.total} 个，已按过滤词隐藏 ${r.total - r.matched} 个）`
}

/**
 * 远程分支行的「检出」提示文案：**必须说清这一步会顺手建本地分支**。
 *
 * 直接写「检出」会让人以为是只读动作（切过去看看），而实际上它会在本地新建一个同名分支
 * 并设好跟踪——那是仓库状态的变化。所以文案里把“建了什么、跟踪了谁”一起写出来。
 */
export function remoteCheckoutHint(remoteName: string): string {
  const short = localNameOf(remoteName)
  return short ? `检出 ${remoteName}（本地无同名分支时新建 ${short} 并跟踪 ${remoteName}）` : `检出 ${remoteName}`
}

/**
 * 远程分支全名 → 本地分支名（去掉远程名前缀）。
 *
 * 只剥**第一段**：远程分支名本身可以带斜杠（`origin/feature/alpha` → `feature/alpha`）。
 * 远程名里带斜杠的情形（罕见）在前端不做猜测——真正的解析在服务端按已知远程名匹配
 * （见 `GitService.checkoutRemote`），这里只用于展示文案。
 */
export function localNameOf(remoteName: string): string {
  const slash = remoteName.indexOf("/")
  return slash > 0 && slash < remoteName.length - 1 ? remoteName.slice(slash + 1) : ""
}
