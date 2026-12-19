/**
 * 图表渲染缓存必须**有界**（长时运行内存不单调增长）。
 *
 * 形态：缓存键是「色板 + 图表源码」——模型每张图都是新源码、新键；旧代码里有四张无上限的
 * Map（svgCache/mermaidCache/d2Cache/echartsCache），每张新图就多一份 SVG 全文常驻。
 * 网关：把 LRU 语义写成可独立验证的纯行为（插入超限淘汰最旧、命中刷新新近度）。
 */
import { describe, expect, test } from "bun:test"
import { SVG_CACHE_MAX, cacheGet, cacheSet } from "./diagram"

describe("图表 SVG 缓存有界（LRU）", () => {
  test("插入超过上限：淘汰最旧条目，大小恒定在上限", () => {
    const cache = new Map<string, Promise<string>>()
    for (let i = 0; i < SVG_CACHE_MAX + 30; i++) cacheSet(cache, `k${i}`, Promise.resolve(`svg${i}`))
    expect(cache.size).toBe(SVG_CACHE_MAX)
    // 最旧的一批已淘汰；最新的还在
    expect(cache.has("k0")).toBe(false)
    expect(cache.has(`k${SVG_CACHE_MAX + 29}`)).toBe(true)
  })

  test("命中刷新新近度：最近读过的不会被淘汰（LRU 而非 FIFO）", () => {
    const cache = new Map<string, Promise<string>>()
    for (let i = 0; i < SVG_CACHE_MAX; i++) cacheSet(cache, `k${i}`, Promise.resolve(""))
    // 读一下最旧的那条（重插到最新位）
    expect(cacheGet(cache, "k0")).toBeDefined()
    cacheSet(cache, "new", Promise.resolve(""))
    // k0 已刷新为新近：这次被淘汰的是 k1（次旧）
    expect(cache.has("k0")).toBe(true)
    expect(cache.has("k1")).toBe(false)
  })

  test("同键重写不增长（同图重复渲染不撑大内存）", () => {
    const cache = new Map<string, Promise<string>>()
    cacheSet(cache, "k", Promise.resolve("a"))
    cacheSet(cache, "k", Promise.resolve("b"))
    expect(cache.size).toBe(1)
  })

  test("上限常量本身是有限正整数（不是 Infinity/0）", () => {
    expect(Number.isFinite(SVG_CACHE_MAX)).toBe(true)
    expect(SVG_CACHE_MAX).toBeGreaterThan(0)
  })
})
