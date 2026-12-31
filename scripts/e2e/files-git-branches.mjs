/**
 * 文件工作台 Git 分支栏（过滤 + 远程分支检出）：浏览器实测脚本。
 *
 * 用法：bun run scripts/e2e/files-git-branches.mjs [baseUrl]（缺省 http://localhost:3000）
 *
 * 前置：服务端已起、`packages/web/dist` 已构建（服务端直接托管 dist）。
 * 夹具自理：脚本自己在 /tmp 下建一个带远程的仓库（bare 远程 + 两个远程分支 + 一个本地分支）。
 *
 * 覆盖：
 *  ① 过滤框存在、输入即过滤（列表行数变少），输入过程中**焦点不丢**（连续输入不被打断）；
 *  ② 过滤词清空后恢复全量；Esc 清空；计数文本从「N 个分支」变成「命中/总数」；
 *  ③ 无命中时空态文案说清「被过滤词隐藏」；
 *  ④ 远程分支行双击 → 本地出现同名分支并跟踪远程（列表 + 真实 git 双向确认）；
 *  ⑤ 本地已有同名分支时再检出 → 只切换，不重建（上游保持用户自己的设置）；
 *  ⑥ 控制台零错误。
 */
import { chromium } from "playwright"
import { execFileSync } from "node:child_process"
import { mkdtempSync, writeFileSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"

const BASE = process.argv[2] ?? "http://localhost:3000"
const results = []
const check = (name, ok, detail = "") => {
  results.push({ name, ok, detail })
  console.log(`${ok ? "PASS" : "FAIL"}  ${name}${detail ? "  — " + detail : ""}`)
}
const git = (cwd, ...args) => execFileSync("git", args, { cwd, encoding: "utf8" }).trim()

// ---- 夹具：bare 远程 + 三个分支 ----
const work = mkdtempSync(join(tmpdir(), "gebai-e2e-br-"))
const remote = join(work, "remote.git")
const clone = join(work, "repo")
git(work, "init", "-q", "--bare", "-b", "main", remote)
git(work, "clone", "-q", remote, clone)
git(clone, "config", "user.email", "t@t")
git(clone, "config", "user.name", "T")
writeFileSync(join(clone, "a.txt"), "a\n")
git(clone, "add", ".")
git(clone, "commit", "-q", "-m", "c1")
git(clone, "push", "-q", "origin", "main")
for (const b of ["feature/alpha", "hotfix-线上问题"]) {
  git(clone, "checkout", "-q", "-b", b, "main")
  writeFileSync(join(clone, `${b.replace(/\W+/g, "_")}.txt`), `${b}\n`)
  git(clone, "add", ".")
  git(clone, "commit", "-q", "-m", `提交：${b}`)
  git(clone, "push", "-q", "origin", b)
}
git(clone, "checkout", "-q", "main")
git(clone, "branch", "-D", "feature/alpha", "hotfix-线上问题")
git(clone, "fetch", "-q", "origin", "--prune")
const rootId = `abs:${clone}`

const browser = await chromium.launch()
const ctx = await browser.newContext({ viewport: { width: 1440, height: 900 } })
const page = await ctx.newPage()
const errors = []
page.on("pageerror", (e) => errors.push(`pageerror: ${e.message}`))
page.on("console", (m) => {
  if (m.type() === "error") errors.push(`console.error: ${m.text().slice(0, 300)}`)
})

try {
  await page.goto(`${BASE}/files?root=${encodeURIComponent(rootId)}`, { waitUntil: "domcontentloaded" })
  // Git 工具窗默认可能是收起的：先把「分支」栏唤出来（活动栏 Git 按钮 / Alt+G）
  await page.waitForSelector(".fw-rail", { timeout: 20000 })
  const refsCol = ".fw-git-col[data-col='refs']"
  if (!(await page.locator(refsCol).count())) {
    await page.keyboard.press("Alt+g")
  }
  await page.waitForSelector(`${refsCol} .fw-branch-row`, { timeout: 20000 })

  const rows = () => page.locator(`${refsCol} .fw-branch-list .fw-branch-row`)
  const rowNames = async () => (await rows().allInnerTexts()).map((t) => t.split("\n")[0].trim())

  // ---- ① 过滤框存在、输入即过滤、焦点不丢 ----
  const filter = page.locator(`${refsCol} .fw-git-filterbar input`)
  check("分支栏有过滤框", (await filter.count()) === 1)
  const all = await rowNames()
  check("默认列出本地 + 远程分支", all.length >= 3, JSON.stringify(all))

  await filter.click()
  await filter.type("feature", { delay: 40 })
  await page.waitForTimeout(150)
  const afterType = await rowNames()
  check("输入即过滤（只剩含 feature 的分支）", afterType.length === 1 && afterType[0].includes("feature"), JSON.stringify(afterType))
  const focused = await page.evaluate(() => document.activeElement?.closest(".fw-git-filterbar") !== null)
  check("输入过程中焦点仍在过滤框（连续输入不被打断）", focused)
  const val = await filter.inputValue()
  check("连续输入全部落到输入框", val === "feature", val)

  // ---- ② 计数文本 / 清空 / Esc ----
  const hint = (await page.locator(`${refsCol} .fw-git-filterbar .fw-info`).innerText()).trim()
  check("过滤时计数写成「命中/总数」", /^\d+\/\d+$/.test(hint), hint)
  await page.locator(`${refsCol} .fw-filter-clear`).click()
  await page.waitForTimeout(150)
  check("清空后恢复全量", (await rowNames()).length === all.length)
  const hint2 = (await page.locator(`${refsCol} .fw-git-filterbar .fw-info`).innerText()).trim()
  check("清空后计数写「N 个分支」", /个分支$/.test(hint2), hint2)

  await filter.type("feature", { delay: 20 })
  await page.waitForTimeout(100)
  await filter.press("Escape")
  await page.waitForTimeout(150)
  check("Esc 清空过滤", (await rowNames()).length === all.length && (await filter.inputValue()) === "")

  // ---- ③ 无命中空态 ----
  await filter.type("zzz-不存在", { delay: 20 })
  await page.waitForTimeout(150)
  const empty = (await page.locator(`${refsCol} .fw-empty`).innerText()).trim()
  check("无命中时空态说清是被过滤词隐藏", empty.includes("没有匹配的分支") && empty.includes("隐藏"), empty)
  await filter.press("Escape")
  await page.waitForTimeout(150)

  // ---- ④ 远程分支双击 → 建本地分支并跟踪 ----
  const remoteRow = page.locator(`${refsCol} .fw-branch-row`, { hasText: "origin/feature/alpha" }).first()
  check("列表里有 origin/feature/alpha", (await remoteRow.count()) === 1)
  await remoteRow.dblclick()
  await page.waitForTimeout(1200)
  const localExists = git(clone, "branch", "--list", "feature/alpha")
  check("双击远程分支后本地出现 feature/alpha", localExists.includes("feature/alpha"), localExists)
  const up = git(clone, "rev-parse", "--abbrev-ref", "feature/alpha@{upstream}")
  check("新建的本地分支跟踪 origin/feature/alpha", up === "origin/feature/alpha", up)
  const head = git(clone, "symbolic-ref", "--short", "HEAD")
  check("已经检出到 feature/alpha", head === "feature/alpha", head)
  const toastText = (await page.locator(".fw-toast, .fw-git-toast, body").first().innerText()).slice(0, 0) // 占位：toast 可能已消失
  void toastText
  const names2 = await rowNames()
  check("列表里本地分组出现 feature/alpha", names2.filter((n) => n === "feature/alpha").length >= 1, JSON.stringify(names2))

  // ---- ⑤ 本地已有同名分支时再检出 → 只切换，不重建、不改上游 ----
  git(clone, "checkout", "-q", "main")
  git(clone, "branch", "--unset-upstream", "feature/alpha")
  await page.reload({ waitUntil: "domcontentloaded" })
  await page.waitForSelector(`${refsCol} .fw-branch-row`, { timeout: 20000 })
  const remoteRow3 = page.locator(`${refsCol} .fw-branch-row`, { hasText: "origin/feature/alpha" }).first()
  await remoteRow3.dblclick()
  await page.waitForTimeout(1200)
  check("本地已有同名分支时再检出 → 只切换", git(clone, "symbolic-ref", "--short", "HEAD") === "feature/alpha")
  // 上游仍是被清掉的状态：检出动作不得偷偷改掉用户自己的分支配置
  const upAfter = (() => {
    try {
      return git(clone, "rev-parse", "--abbrev-ref", "feature/alpha@{upstream}")
    } catch {
      return ""
    }
  })()
  check("不重建也不改上游（用户自己的分支配置不被偷改）", upAfter === "", upAfter || "(无上游)")

  // ---- ⑥ 中文远程分支也能建出本地分支 ----
  const remoteRow2 = page.locator(`${refsCol} .fw-branch-row`, { hasText: "origin/hotfix-线上问题" }).first()
  await remoteRow2.dblclick()
  await page.waitForTimeout(1200)
  check("中文远程分支也能建出本地分支", git(clone, "branch", "--list", "hotfix-线上问题").includes("hotfix-线上问题"))

  check("控制台零错误", errors.length === 0, errors.slice(0, 3).join(" | "))
} finally {
  await browser.close()
  rmSync(work, { recursive: true, force: true })
}

const failed = results.filter((r) => !r.ok)
console.log(`\n${results.length - failed.length}/${results.length} 通过`)
if (failed.length) {
  for (const f of failed) console.log(`  ✗ ${f.name}${f.detail ? ` — ${f.detail}` : ""}`)
  process.exit(1)
}
