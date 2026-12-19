/**
 * walkFiles（并行目录遍历）与 listSessionInfos 的并发读。
 *
 * 背景（实测）：109 个会话时 `state.snapshot` 平均 63ms —— 而前端「定时自检」每 3 秒发一次
 * 快照（attach.ts 的 VERIFY_INTERVAL_MS）。耗时构成：串行 readdir 走 3 层分片目录 44.7ms、
 * 逐会话串行 stat 6ms、逐会话串行读 meta.json 17ms；同样的活并发做只要 2.9ms。
 * 会话数只增不减（用户用久了），这条「每 3 秒一次」的路径就越来越重。
 *
 * 闸门：
 * - walkFiles 返回与 walkDir 等价的文件清单（顺序不保证）；
 * - listSessionInfos 的结果与语义不变（meta 命中 / 陈旧回退 / 跨用户隔离），
 *   但读 meta 是并发的（源码上 Promise.all，不是逐个 await）。
 */
import { describe, expect, test } from "bun:test"
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { walkDir, walkFiles } from "./paths"

describe("walkFiles：并行收集文件清单", () => {
  test("清单与 walkDir 等价（多层目录、深度限制都一致）", async () => {
    const dir = mkdtempSync(join(tmpdir(), "gebai-walkfiles-"))
    try {
      mkdirSync(join(dir, "a", "b"), { recursive: true })
      writeFileSync(join(dir, "root.txt"), "1")
      writeFileSync(join(dir, "a", "one.txt"), "2")
      writeFileSync(join(dir, "a", "b", "deep.txt"), "3")

      const viaWalk: string[] = []
      await walkDir(dir, 3, async (p) => {
        viaWalk.push(p)
      })
      const viaWalkFiles = await walkFiles(dir, 3)

      expect(viaWalkFiles.map((p) => p.slice(dir.length)).sort()).toEqual(viaWalk.map((p) => p.slice(dir.length)).sort())
      expect(viaWalkFiles.length).toBe(3)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })

  test("深度限制生效（depth=0 只取本层文件，不递归）", async () => {
    const dir = mkdtempSync(join(tmpdir(), "gebai-walkfiles-depth-"))
    try {
      mkdirSync(join(dir, "sub"), { recursive: true })
      writeFileSync(join(dir, "top.txt"), "1")
      writeFileSync(join(dir, "sub", "inner.txt"), "2")
      const files = await walkFiles(dir, 0)
      expect(files.map((p) => p.slice(dir.length).replace(/\\/g, "/"))).toEqual(["/top.txt"])
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })

  test("不存在的目录返回空清单（不抛错）", async () => {
    expect(await walkFiles(join(tmpdir(), "gebai-walkfiles-missing-xxx"), 3)).toEqual([])
  })
})
