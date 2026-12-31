import { describe, expect, test, beforeAll, afterAll } from "bun:test"
import { mkdtempSync, mkdirSync, rmSync, statSync, writeFileSync, symlinkSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { hardenPath, hardenTree, hardenUmask, mkdirPrivate } from "./modes"
import { isSensitive, isSensitiveForScript } from "../session/env"

const posix = process.platform !== "win32"

describe("数据面权限收口", () => {
  let root = ""
  beforeAll(() => {
    root = mkdtempSync(join(tmpdir(), "gebai-modes-"))
  })
  afterAll(() => {
    rmSync(root, { recursive: true, force: true })
  })

  test.skipIf(!posix)("mkdirPrivate 建出的目录是 0700", () => {
    const dir = join(root, "u1")
    mkdirPrivate(dir)
    expect(statSync(dir).mode & 0o777).toBe(0o700)
  })

  test.skipIf(!posix)("hardenTree 递归收口：目录 0700、文件 0600", () => {
    const tree = join(root, "tree")
    mkdirSync(join(tree, "a", "b"), { recursive: true })
    writeFileSync(join(tree, "top.txt"), "x")
    writeFileSync(join(tree, "a", "mid.json"), "{}")
    writeFileSync(join(tree, "a", "b", "deep.txt"), "y")
    // 先做成宽松权限（模拟历史遗留/默认 umask 产物）
    for (const p of [tree, join(tree, "a"), join(tree, "a", "b")]) chmodLoose(p, 0o777)
    for (const p of [join(tree, "top.txt"), join(tree, "a", "mid.json"), join(tree, "a", "b", "deep.txt")]) chmodLoose(p, 0o666)

    const r = hardenTree(tree)
    expect(r.dirs).toBeGreaterThanOrEqual(3)
    expect(r.files).toBe(3)
    expect(statSync(tree).mode & 0o777).toBe(0o700)
    expect(statSync(join(tree, "a", "b")).mode & 0o777).toBe(0o700)
    expect(statSync(join(tree, "top.txt")).mode & 0o777).toBe(0o600)
    expect(statSync(join(tree, "a", "b", "deep.txt")).mode & 0o777).toBe(0o600)
  })

  test.skipIf(!posix)("符号链接不跟随（不改根外目标权限）", () => {
    const tree = join(root, "link-tree")
    const outside = join(root, "outside.txt")
    mkdirSync(tree, { recursive: true })
    writeFileSync(outside, "secret")
    chmodLoose(outside, 0o666)
    symlinkSync(outside, join(tree, "link"))
    hardenTree(tree)
    // 链接目标保持原权限（未被 0600 收口，说明未被跟随修改）
    expect(statSync(outside).mode & 0o777).toBe(0o666)
  })

  test.skipIf(!posix)("hardenUmask 把新建文件收紧到 0600", () => {
    const prev = process.umask()
    try {
      hardenUmask()
      const f = join(root, "umask-probe.txt")
      writeFileSync(f, "x")
      expect(statSync(f).mode & 0o777).toBe(0o600)
    } finally {
      process.umask(prev)
    }
  })

  test.skipIf(!posix)("hardenPath 对缺失路径不抛错", () => {
    expect(() => hardenPath(join(root, "nope"), "file")).not.toThrow()
  })
})

describe("脚本环境敏感过滤", () => {
  test("密钥/令牌仍判敏感（对外掩码口径不变）", () => {
    expect(isSensitive("GEBAI_LLM_API_KEY")).toBe(true)
    expect(isSensitive("TRAIN_SYSTEM_TOKEN")).toBe(true)
    expect(isSensitive("FEISHU_DOCS_APP_SECRET")).toBe(true)
    expect(isSensitive("GEBAI_ADMIN_PASSWORD_HASH")).toBe(true)
  })

  test("模型凭据从脚本环境豁免（否则脚本里的 SDK 读不到 key）", () => {
    expect(isSensitiveForScript("GEBAI_LLM_API_KEY")).toBe(false)
    expect(isSensitiveForScript("OPENAI_API_KEY")).toBe(false)
    expect(isSensitiveForScript("GEBAI_VISION_API_KEY")).toBe(false)
  })

  test("非模型类敏感变量仍从脚本环境剔除", () => {
    expect(isSensitiveForScript("TRAIN_SYSTEM_TOKEN")).toBe(true)
    expect(isSensitiveForScript("FEISHU_DOCS_APP_SECRET")).toBe(true)
    expect(isSensitiveForScript("GEBAI_ADMIN_PASSWORD_HASH")).toBe(true)
    expect(isSensitiveForScript("AWS_SECRET_ACCESS_KEY")).toBe(true)
  })

  test("非敏感变量不受影响", () => {
    expect(isSensitiveForScript("PATH")).toBe(false)
    expect(isSensitiveForScript("GEBAI_HOME")).toBe(false)
  })
})

/** 显式设权限（不受当前 umask 影响）。 */
function chmodLoose(p: string, mode: number): void {
  const { chmodSync } = require("node:fs") as typeof import("node:fs")
  chmodSync(p, mode)
}
