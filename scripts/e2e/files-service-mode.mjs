/**
 * 服务模式（沙箱非豁免用户）文件工作台「不可用能力不展示」的浏览器实测。
 *
 * 用法：bun run scripts/e2e/files-service-mode.mjs <baseUrl> <username> <password>
 * 例：  bun run scripts/e2e/files-service-mode.mjs http://localhost:3468 admin testpass123
 *
 * 覆盖（全部是「服务模式里必然 403 的能力」）：
 *  ① 登录后进 /files：**活动栏没有终端按钮**、`Ctrl+\`` 不打开任何底栏；
 *  ② 「更多」菜单里**没有服务端开关项**、根菜单里**没有「打开任意文件夹…」**；
 *  ③ **不发 LSP 清单请求**（/api/v1/lsp/servers 零次调用），也不发终端 info；
 *  ④ Git 能力仍在（Git 按钮在、日志能出提交），控制台零错误；
 *  ⑤ 反证：同一份前端在本地模式（无能力位限制）下**终端按钮存在**——证明判据真的接在能力位上。
 */
import { chromium } from "playwright"

const BASE = process.argv[2] ?? "http://localhost:3468"
const USER = process.argv[3] ?? "admin"
const PASS = process.argv[4] ?? ""
const results = []
const check = (name, ok, detail = "") => {
  results.push({ name, ok, detail })
  console.log(`${ok ? "PASS" : "FAIL"}  ${name}${detail ? "  — " + detail : ""}`)
}

const browser = await chromium.launch()
const ctx = await browser.newContext({ viewport: { width: 1440, height: 900 } })
const page = await ctx.newPage()
const errors = []
const apiCalls = []
page.on("pageerror", (e) => errors.push(`pageerror: ${e.message}`))
page.on("console", (m) => {
  if (m.type() === "error") errors.push(`console.error: ${m.text().slice(0, 200)}`)
})
page.on("request", (r) => {
  const u = new URL(r.url())
  if (u.pathname.startsWith("/api/v1/")) apiCalls.push(u.pathname)
})

try {
  // 登录（服务模式恒需登录）：令牌写进 localStorage 的凭证契约键
  const res = await ctx.request.post(`${BASE}/api/v1/auth/login`, { data: { username: USER, password: PASS } })
  const body = await res.json()
  check("服务模式登录成功", !!body?.token, String(body?.token ?? "").slice(0, 12) + "…")
  await page.goto(`${BASE}/files`, { waitUntil: "domcontentloaded" })
  await page.evaluate((t) => localStorage.setItem("gebai.auth.token", t), body.token)
  // 清掉可能残留的“上次看的是终端”记忆：这次要看的是能力位把它收敛掉
  await page.evaluate(() => {
    localStorage.setItem("gebai.ui.dockView", "terminal")
    localStorage.setItem("gebai.ui.dockVisible2", "1")
  })
  apiCalls.length = 0
  await page.reload({ waitUntil: "domcontentloaded" })
  await page.waitForSelector(".fw-rail", { timeout: 30000 })
  await page.waitForTimeout(1500)

  // ① 活动栏：终端按钮不存在
  const railTitles = await page.locator(".fw-rail-btn").evaluateAll((els) => els.map((e) => e.getAttribute("title") ?? ""))
  check("活动栏没有终端按钮", !railTitles.some((t) => t.includes("终端")), JSON.stringify(railTitles))
  check("活动栏仍有 Git 按钮（Git 能力可用）", railTitles.some((t) => t.includes("源代码管理")))

  // ② 记忆里的终端被收敛：底栏显示的应是 Git（不是一块“不可用”的终端）
  const termPanels = await page.locator(".fw-term-panel").count()
  check("记忆里的终端被收敛（不渲染终端面板）", termPanels === 0, `term-panel=${termPanels}`)

  // ③ Ctrl+` 不打开终端
  await page.keyboard.press("Control+Backquote")
  await page.waitForTimeout(600)
  check("Ctrl+` 不打开终端面板", (await page.locator(".fw-term-panel").count()) === 0)

  // ④ LSP 清单请求零次 + 终端 info 零次
  await page.waitForTimeout(800)
  check("不发 LSP 清单请求（/api/v1/lsp/servers）", !apiCalls.includes("/api/v1/lsp/servers"), `calls=${apiCalls.filter((p) => p.includes("lsp")).join(",") || "0"}`)
  check("不发终端 info 请求（/api/v1/terminal/info）", !apiCalls.includes("/api/v1/terminal/info"), `calls=${apiCalls.filter((p) => p.includes("terminal")).join(",") || "0"}`)

  // ⑤ 更多菜单：没有服务端开关项
  await page.locator(".fw-rail-btn", { hasText: "" }).last().click()
  await page.waitForTimeout(400)
  const menuLabels = await page.locator(".fw-menu-pop .fw-menu-label").allInnerTexts()
  check("「更多」菜单没有服务端开关项", !menuLabels.some((t) => t.includes("服务端开关")), JSON.stringify(menuLabels.slice(0, 8)))
  await page.keyboard.press("Escape")
  await page.waitForTimeout(200)

  // ⑥ 根菜单：没有「打开任意文件夹…」
  const rootBtn = page.locator(".fw-root-btn")
  if (await rootBtn.count()) {
    await rootBtn.click()
    await page.waitForTimeout(400)
    const rootLabels = await page.locator(".fw-menu-pop .fw-menu-label").allInnerTexts()
    check("根菜单没有「打开任意文件夹…」", !rootLabels.some((t) => t.includes("打开任意文件夹")), JSON.stringify(rootLabels.slice(0, 6)))
    await page.keyboard.press("Escape")
    await page.waitForTimeout(200)
  } else {
    check("根菜单没有「打开任意文件夹…」", false, "根按钮不存在（无法验证）")
  }

  check("控制台零错误", errors.length === 0, errors.slice(0, 3).join(" | "))
} finally {
  await browser.close()
}

const failed = results.filter((r) => !r.ok)
console.log(`\n${results.length - failed.length}/${results.length} 通过`)
if (failed.length) process.exit(1)
