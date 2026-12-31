/**
 * 消息导航列（会话内右侧「小地图」）端到端回归（Playwright + Chromium）。
 *
 * 用法：bun run scripts/e2e/msg-nav.mjs [baseUrl]
 * 前置：一份正在运行的服务端（缺省 http://localhost:3000）与已构建的前端产物。
 *
 * 覆盖四条**曾经失效**的不变量（每条都在修前必挂）：
 *  1. 新会话连发 3 条 → 导航段 = 3；
 *  2. 切走再切回（快速路径）→ 段仍是 3（修前归 0：用上次历史快照覆盖了段表）；
 *  3. 切回后再发 1 条 → 段 = 4（修前只剩 1：运行期新增不进段表的数据源）；
 *  4. 短视口下纯滚动 → 高亮必须跟着走（修前冻结：跳过签名的输入不含滚动位置）。
 *
 * 另附一次「刷新后对照」（刷新走全量历史加载，段数必须与切回路径一致）。
 *
 * 约定（与其它 e2e 脚本同口径）：
 *  - 用 `data-msg-id` / `.msg-nav-seg` 这类稳定钩子判断，不依赖文案；
 *  - 失败时打印当时的状态快照，便于判断是布局问题还是数据问题；
 *  - 脚本会留下 1 个带 `e2e-nav-` 前缀的测试会话（不自动删，便于人工复查）。
 */
import { chromium } from "playwright"

const BASE = process.argv[2] ?? "http://localhost:3000"
const results = []
const check = (name, ok, detail = "") => {
  results.push({ name, ok, detail })
  console.log(`${ok ? "PASS" : "FAIL"}  ${name}${detail ? "  — " + detail : ""}`)
}

/** 读导航列与活动容器的状态（全部判定都基于它）。 */
const SNAP = () => {
  const pane = document.querySelector(".messages:not([hidden])")
  const segs = [...document.querySelectorAll("#msg-nav .msg-nav-seg")]
  const rect = pane?.getBoundingClientRect()
  const cy = rect ? rect.top + rect.height / 2 : 0
  const users = pane ? [...pane.querySelectorAll(".msg.user:not(.engine-note)[data-msg-id]")] : []
  let centerIdx = -1
  users.forEach((u, i) => {
    if (u.getBoundingClientRect().top <= cy) centerIdx = i
  })
  return {
    segs: segs.length,
    active: segs.findIndex((s) => s.classList.contains("active")),
    centerIdx,
    scrollTop: pane ? Math.round(pane.scrollTop) : null,
    scrollHeight: pane ? Math.round(pane.scrollHeight) : null,
    clientHeight: pane?.clientHeight ?? 0,
    mountedUsers: users.length,
    navHidden: document.getElementById("msg-nav")?.hidden,
    /** 当前**活动容器**的会话 id：用来确认“确实切了会话”，而不是只看段数变化。 */
    paneSession: pane?.getAttribute("data-session-id") ?? pane?.dataset?.sessionId ?? null,
  }
}

async function main() {
  const browser = await chromium.launch()
  // 视口刻意偏矮：让「短会话也能滚动」（高亮回归要用）
  const ctx = await browser.newContext({ viewport: { width: 1280, height: 520 } })
  const page = await ctx.newPage()
  const errors = []
  page.on("pageerror", (e) => errors.push(`pageerror: ${e.message}`))
  page.on("console", (m) => {
    // 只收**脚本**错误。“Failed to load resource: 404” 是静态资源探针（图标/清单等无关请求），
    // 与导航列无关，留着会让这条断言变成一个永远红的环境哨兵
    if (m.type() === "error" && !m.text().startsWith("Failed to load resource")) {
      errors.push(`console.error: ${m.text().slice(0, 200)}`)
    }
  })

  await page.goto(BASE, { waitUntil: "domcontentloaded" })
  await page.waitForSelector("#session-list li", { timeout: 20000 })

  const snap = () => page.evaluate(SNAP)
  const waitIdle = async () => {
    for (let i = 0; i < 90; i++) {
      const busy = await page.evaluate(() => !!document.querySelector(".msg.streaming"))
      if (!busy) {
        await page.waitForTimeout(500)
        return
      }
      await page.waitForTimeout(500)
    }
  }
  const send = async (text) => {
    await page.click("#input")
    await page.keyboard.type(text)
    await page.click("#send")
    await page.waitForTimeout(1200)
    await waitIdle()
    await page.waitForTimeout(700)
  }
  /** 按会话名点击**会话行**（排除分组头）。返回是否点到了真的会话行。
   *
   * `#session-list li` 里既有会话行也有「今天/昨天」的 `.session-group` 分组头，
   * 后者的文本不包含会话名之外的任何东西——按 `includes(name)` 找人时很容易误中它，
   * 而点分组头只是折叠/展开分组、**根本不切会话**，后续断言就会“明明没操作却报错”。 */
  const openSession = async (name) => {
    const ok = await page.evaluate((m) => {
      const row = [...document.querySelectorAll("#session-list li")].find(
        (li) => !li.classList.contains("session-group") && !li.classList.contains("session-group-head") && (li.textContent ?? "").includes(m),
      )
      if (!row) return false
      row.click()
      return true
    }, name)
    await page.waitForTimeout(2500)
    return ok
  }

  const TAG = `e2e-nav-${Date.now().toString(36)}`

  // ── 1. 新建会话连发 3 条 ───────────────────────────────────────────
  await page.click("#new-session")
  await page.waitForTimeout(600)
  await send(`${TAG} 第一问：只回复 ok`)
  await send(`${TAG} 第二问：只回复 ok`)
  // 有界轮询而不是一次性取值：首条消息的上屏是**同步**的、不依赖模型，
  // 但第二条要等前一任务收尾 → 真正上屏的时刻会浮动（实测偶发 segs=1）。
  // 轮询既能消掉这类抖动，又不会掩盖真缺陷（超时仍 FAIL 并打快照）。
  const waitSegs = async (want, timeoutMs = 8000) => {
    const deadline = Date.now() + timeoutMs
    let last = await snap()
    while (last.segs !== want && Date.now() < deadline) {
      await page.waitForTimeout(250)
      last = await snap()
    }
    return last
  }
  const s2 = await waitSegs(2)
  check("发 2 条 → 导航段 = 2", s2.segs === 2, `segs=${s2.segs} mountedUsers=${s2.mountedUsers}`)
  /** “另一个会话”的 id（由第 2 步填入，第 3b 步的幂等断言复用）。 */
  let otherId = null

  // ── 2. 切走再切回（快速路径）→ 段必须还在 ─────────────────────────
  // 先找一个**真实存在且不是自己**的会话行（排除分组头）作为“别处”。
  // 不写死会话名（那是夹具依赖）；也**不允许点到分组头**（点它只是折叠分组，不切会话）。
  const mine = s2.paneSession
  const switched = await page.evaluate((tag) => {
    const row = [...document.querySelectorAll("#session-list li")].find(
      (li) => !li.classList.contains("session-group") && !li.classList.contains("session-group-head") && !(li.textContent ?? "").includes(tag),
    )
    if (!row) return false
    row.click()
    return true
  }, TAG)
  await page.waitForTimeout(2500)
  if (!switched) {
    // 只有一个会话时无法验证“切走”这一步：如实报夹具不足，而不是让下一条断言假失败
    check("切到别处（需至少两个会话作为夹具）", false, "列表里只有当前会话，夹具不足")
  } else {
    const sAway = await snap()
    // 记下“另一个会话”的 id：后面的幂等断言要来回切它（按 id 定位，不按文案）
    otherId = sAway.paneSession
    // 断言分两层，避开“偏弱”的坑：
    //  ① 活动容器**真的换成了另一个会话**（只比段数的话，segs=0——比如段表被清空、
    //     或切到了个空会话——也会满足 `segs !== 2` 而假通过）；
    //  ② 在那之后导航列不能停在我的 2 段上（旧缺陷的形态就是用旧快照覆盖）。
    const paneChanged = !!mine && !!sAway.paneSession && sAway.paneSession !== mine
    // detail 必须兜底 `?? "?"`：`paneSession` 为 null 时直接 `.slice` 会抛 TypeError，
    // 把整轮脚本跑挂（而不是给一条 FAIL）——断言函数自身不得因为断言对象缺值而崩
    check("切到别处：活动容器确实换成了另一个会话", paneChanged, `pane ${String(mine ?? "?").slice(0, 8)} → ${String(sAway.paneSession ?? "?").slice(0, 8)}`)
    check("切到别处：导航列不再是自己的 2 段（旧缺陷是用旧快照覆盖）", sAway.segs !== 2, `segs=${sAway.segs}`)
  }

  const back = await openSession("第一问")
  const sBack = await snap()
  check("切回会话 → 段仍 = 2（修前归 0，只有刷新才恢复）", sBack.segs === 2, `segs=${sBack.segs} mountedUsers=${sBack.mountedUsers}`)

  // ── 3. 切回后再发 1 条 → 段 = 3 ───────────────────────────────────
  await send(`${TAG} 第三问：只回复 ok`)
  const s3 = await waitSegs(3)
  check("切回后再发 1 条 → 段 = 3（修前只剩 1）", s3.segs === 3, `segs=${s3.segs} mountedUsers=${s3.mountedUsers}`)

  // ── 3b. 派生必须幂等：同一个会话来回切两次，段数不得漂 ─────────────
  // 段表是**从完整清单派生**的（不是累加维护），所以“重复访问”结果必须一致。
  // 这条钉的是“派生不稳定”这类未来回归（比如某条路径又改成增量追加、或去重靠 key 不稳定）。
  // **按会话 id 定位**（`li[data-sid]`），不按正文片段：后者会随会话名/分组头变化而漂（实测踩过）。
  const openById = async (sid) => {
    const hit = await page.evaluate((id) => {
      const row = document.querySelector(`#session-list li[data-sid="${id}"]`)
      if (!row) return false
      row.click()
      return true
    }, sid)
    await page.waitForTimeout(2200)
    return hit
  }
  const mineId = s2.paneSession
  const okA = await openById(mineId)
  const segsA = (await snap()).segs
  const okB = await openById(otherId) // 切到另一个会话，再切回
  const okC = await openById(mineId)
  const segsB = (await snap()).segs
  check("来回切两次段数一致（派生幂等）", okA && okB && okC && segsA === segsB, `${segsA} → ${segsB}（切转 ok=${okA}/${okB}/${okC}）`)
  void s3

  // ── 4. 纯滚动高亮跟随 ─────────────────────────────────────────────
  // 等任务结束后把视口缩小（短会话也能滚动），再从上往下扫
  await page.setViewportSize({ width: 1280, height: 300 })
  await page.waitForTimeout(900)
  const scrollable = await page.evaluate(() => {
    const p = document.querySelector(".messages:not([hidden])")
    return p ? p.scrollHeight - p.clientHeight : 0
  })
  if (scrollable > 40) {
    const seen = []
    for (const f of [1, 0.66, 0.33, 0]) {
      await page.evaluate((x) => {
        const p = document.querySelector(".messages:not([hidden])")
        p.scrollTop = Math.round(x * (p.scrollHeight - p.clientHeight))
      }, f)
      await page.waitForTimeout(450)
      seen.push(await snap())
    }
    const actives = new Set(seen.map((s) => s.active))
    const mismatched = seen.filter((s) => s.active !== s.centerIdx)
    check(
      "纯滚动 → 高亮跟着走（修前冻结在一个段上）",
      actives.size > 1 && mismatched.length === 0,
      `actives=${[...actives].join(",")} 期望=${seen.map((s) => s.centerIdx).join(",")} scrollHeight=${seen[0].scrollHeight}`,
    )
  } else {
    check("纯滚动 → 高亮跟着走", false, `会话不可滚动（scrollHeight-clientHeight=${scrollable}），夹具不足`)
  }

  // ── 5. 刷新后对照 ─────────────────────────────────────────────────
  await page.setViewportSize({ width: 1280, height: 520 })
  await page.reload({ waitUntil: "domcontentloaded" })
  await page.waitForSelector("#session-list li", { timeout: 20000 })
  await openSession("第三问")
  const sReload = await snap()
  check("刷新后段数一致（全量历史加载路径对照）", sReload.segs === 3, `segs=${sReload.segs}`)

  check("全程无页面异常", errors.length === 0, errors.slice(0, 3).join(" | "))

  await browser.close()

  const failed = results.filter((r) => !r.ok)
  console.log(`\n${results.length - failed.length}/${results.length} 通过`)
  if (failed.length) {
    console.log("失败项：")
    for (const f of failed) console.log(`  - ${f.name}${f.detail ? `  — ${f.detail}` : ""}`)
    process.exit(1)
  }
}

await main()
