/**
 * 分支栏过滤（`files/branch-filter.ts`）：匹配口径与空态文案。
 *
 * 这些规则错了不会报错，只会让列表**少几行**——用户看到的是“我的分支不见了”，
 * 而不是“过滤词写错了”。所以按口径逐条钉住。
 */
import { describe, expect, test } from "bun:test"
import { branchEmptyText, branchQueryTokens, filterBranches, localNameOf, remoteCheckoutHint } from "./branch-filter"
import type { GitBranchInfo } from "./api"

const branch = (name: string, over: Partial<GitBranchInfo> = {}): GitBranchInfo => ({
  name,
  remote: false,
  current: false,
  hash: "a".repeat(40),
  ...over,
})

const names = (r: { local: GitBranchInfo[]; remote: GitBranchInfo[] }): string[] => [...r.local, ...r.remote].map((b) => b.name)

const LIST = [
  branch("main", { current: true, subject: "发布 1.2" }),
  branch("feature/alpha", { upstream: "origin/feature/alpha" }),
  branch("topic", { subject: "修一个线上问题" }),
  branch("origin/main", { remote: true }),
  branch("origin/feature/alpha", { remote: true }),
]

describe("filterBranches：分组与未过滤", () => {
  test("无查询词：全部保留，本地/远程分组且保持入参顺序", () => {
    const r = filterBranches(LIST)
    expect(r.local.map((b) => b.name)).toEqual(["main", "feature/alpha", "topic"])
    expect(r.remote.map((b) => b.name)).toEqual(["origin/main", "origin/feature/alpha"])
    expect(r.total).toBe(5)
    expect(r.matched).toBe(5)
  })

  test("空白查询词 = 不过滤（与空串同义）", () => {
    expect(names(filterBranches(LIST, "   "))).toEqual(names(filterBranches(LIST)))
  })

  test("空清单：total 0（空态据此区分「没有分支」与「没搜到」）", () => {
    const r = filterBranches([])
    expect(r).toEqual({ local: [], remote: [], total: 0, matched: 0 })
  })
})

describe("filterBranches：匹配口径", () => {
  test("大小写不敏感", () => {
    expect(names(filterBranches(LIST, "FEATURE"))).toEqual(["feature/alpha", "origin/feature/alpha"])
  })

  test("子串匹配名称（不必从头匹配）", () => {
    expect(names(filterBranches(LIST, "lpha"))).toEqual(["feature/alpha", "origin/feature/alpha"])
  })

  test("多个词按 AND 组合，且**不同词可以命中不同字段**：`main 发布` → 名称 + 提交信息各命中一个词", () => {
    expect(names(filterBranches(LIST, "main 发布"))).toEqual(["main"])
    // `alpha orig` 不是“只留远程”：本地那条的**上游**里也有 orig（字段之间是 OR）——这是口径，不是 bug
    expect(names(filterBranches(LIST, "alpha orig"))).toEqual(["feature/alpha", "origin/feature/alpha"])
    // 加一个不存在的词就能收到零：AND 语义成立
    expect(names(filterBranches(LIST, "alpha 不存在"))).toEqual([])
  })

  test("命中提交信息也算（搜「线上」找到那条分支）", () => {
    expect(names(filterBranches(LIST, "线上"))).toEqual(["topic"])
  })

  test("命中上游也算（按 origin/feature 搜能找到跟踪它的本地分支）", () => {
    expect(names(filterBranches(LIST, "origin/feature"))).toEqual(["feature/alpha", "origin/feature/alpha"])
  })

  test("无命中：matched 0 但 total 仍是全量（空态要能报「隐藏了几个」）", () => {
    const r = filterBranches(LIST, "不存在")
    expect(r.matched).toBe(0)
    expect(r.total).toBe(5)
    expect(names(r)).toEqual([])
  })
})

describe("branchEmptyText：空态三种情况", () => {
  test("仓库没有分支 → 提示可能还没有提交", () => {
    expect(branchEmptyText(filterBranches([]))).toContain("还没有任何提交")
  })

  test("有分支但被过滤掉 → 说清是被过滤词隐藏的，并给出条数", () => {
    const text = branchEmptyText(filterBranches(LIST, "不存在"))
    expect(text).toContain("没有匹配的分支")
    expect(text).toContain("共 5 个")
    expect(text).toContain("隐藏 5 个")
  })

  test("部分命中时该文案用不上（列表非空），但口径一致：隐藏数 = total − matched", () => {
    const r = filterBranches(LIST, "alpha")
    expect(r.total - r.matched).toBe(3)
  })
})

describe("远程分支检出的文案与命名", () => {
  test("localNameOf 只剥第一段：远程分支名可以自带斜杠", () => {
    expect(localNameOf("origin/feature/alpha")).toBe("feature/alpha")
    expect(localNameOf("origin/main")).toBe("main")
  })

  test("名字不成立时不硬造（无斜杠 / 只有前缀 / 只有后缀）", () => {
    expect(localNameOf("noslash")).toBe("")
    expect(localNameOf("origin/")).toBe("")
    expect(localNameOf("/main")).toBe("")
  })

  test("检出提示写清「会不会新建本地分支、跟踪谁」——它不是只读动作", () => {
    const hint = remoteCheckoutHint("origin/feature/alpha")
    expect(hint).toContain("origin/feature/alpha")
    expect(hint).toContain("feature/alpha")
    expect(hint).toContain("跟踪")
  })
})

describe("branchQueryTokens", () => {
  test("切词并小写；多余空白不算词", () => {
    expect(branchQueryTokens("  Feature   Alpha ")).toEqual(["feature", "alpha"])
    expect(branchQueryTokens(undefined)).toEqual([])
  })
})
