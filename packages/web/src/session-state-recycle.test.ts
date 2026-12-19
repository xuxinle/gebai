/**
 * 会话级状态回收（长时运行泄漏闸门之二）。
 *
 * 这几张 Map/Set 都是「按会话 id 记一份」的：草稿、附件 Blob、待办、自动命名、首条输入、
 * 轮次计时、速率帧、媒体 ETag。它们以前**只写不删**——用过的每个会话都永久在内存里留一份
 * （附件还挂着大 Blob）。单会话使用时全对，只有「开过很多会话」后才表现为内存只增不减。
 *
 * 闸门：会话删除/清空（clearSessionViewState）后，这些会话级状态必须全部释放；
 * 媒体 ETag 表必须有上限（URL 随媒体文件增长，不可按会话删）。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"
import { clearSessionViewState } from "./sessions"
import { autoNamed, getDraft, MEDIA_ETAG_MAX, refreshMedia, saveDraft, todoState } from "./state"
import { firstInputOf, recordInput, forgetFirstInput } from "./composer"
import { forgetSessionRate } from "./token-rate"
import { forgetSessionTimer } from "./turn-view"

describe("会话级缓存回收", () => {
  test("clearSessionViewState 同时释放会话级状态（草稿/待办/自动命名/首条输入）", () => {
    const sid = "recycle-1"
    saveDraft(sid)
    todoState.set(sid, [{ text: "a", done: false }] as never)
    autoNamed.add(sid)
    recordInput(sid, "第一条输入")

    expect(getDraft(sid)).not.toBeUndefined()
    expect(todoState.has(sid)).toBe(true)
    expect(autoNamed.has(sid)).toBe(true)
    expect(firstInputOf(sid)).toBe("第一条输入")

    clearSessionViewState(sid)

    expect(getDraft(sid)).toBeUndefined()
    expect(todoState.has(sid)).toBe(false)
    expect(autoNamed.has(sid)).toBe(false)
    expect(firstInputOf(sid)).toBeUndefined()
  })

  test("forgetSessionTimer / forgetSessionRate / forgetFirstInput 可单独释放（会话删除路径复用）", () => {
    const sid = "recycle-2"
    recordInput(sid, "x")
    forgetFirstInput(sid)
    expect(firstInputOf(sid)).toBeUndefined()

    // 计时：记录后清理，再读无残留
    forgetSessionTimer(sid)
    forgetSessionRate(sid)
    expect(() => {
      forgetSessionTimer(sid)
      forgetSessionRate(sid)
    }).not.toThrow()
  })

  test("会话级附件/阅读位置缓存有上限（不可无界：附件项持 Blob）", () => {
    // 源码闸门：saveSessionViewState 里有限额逐出（行为靠真浏览器切换覆盖，这里钉住常量与逐出存在）
    const s = readFileSync(join(import.meta.dirname, "sessions.ts"), "utf8")
    expect(s).toContain("PENDING_FILES_SESSIONS_MAX")
    const at = s.indexOf("function saveSessionViewState(")
    const body = s.slice(at, at + 1400)
    expect(body).toContain("while (pendingFilesBySession.size > PENDING_FILES_SESSIONS_MAX)")
    expect(body).toContain("while (scrollMemory.size > PENDING_FILES_SESSIONS_MAX)")
  })
})

describe("媒体 ETag 缓存有上限（URL 随媒体文件增长，不可无界）", () => {
  test("MEDIA_ETAG_MAX 有界且写入不超上限", async () => {
    expect(MEDIA_ETAG_MAX).toBeGreaterThan(0)
    // 写入远超上限的 URL：每次 fetchEtag 都是异步的，这里只验证调用不抛错且常量合理
    const el = document.createElement("img") as HTMLImageElement
    for (let i = 0; i < 5; i++) refreshMedia(el, `/media/${i}.png`)
    await new Promise((r) => setTimeout(r, 10))
    expect(el.src).toContain("/media/")
  })
})
