import { readdir, access, stat } from "node:fs/promises"
import { join } from "node:path"
import type { SubAgentDef } from "../base/types"
import type { ToolRegistry } from "../base/registry"
import type { SubAgentInfo } from "@gebai/sdk"
import { parseSubAgentMd } from "@gebai/agents"
import { mergeSubAgentDefs } from "./merge"
import { discoverKeqing, disposeKeqingNotIn, keqingEnabled, keqingRoots, keqingSignature, type KeqingRunnerOptions } from "./keqing"
import { log } from "@gebai/sdk/node"

export interface SubAgentManagerOptions {
  registry: ToolRegistry
  preloadOverride?: string[]
  bundledNames?: string[]
  /** 扫描域覆盖（缺省按包内相对位置推导）：测试用——指向不存在的内置域即覆盖 bundle 回退分支。 */
  scanDirs?: SubAgentScanDirs
}

/** 源码目录扫描结果缓存（进程级，存**未过滤全集**）：与目录签名（`discoveredSigCache`）配套——签名未变
 *  直接复用首次扫描的定义（def 为纯数据 + 工具函数引用，跨实例共享安全；测试中每个用例新建
 *  SubAgentManager 再 discover 时跳过重复的目录扫描/动态 import，只做本实例的注册与预载）；签名变化
 *  （新增/修改/删除子Agent 文件）即失效重新扫描（DESIGN「子Agent 热加载」）——self_optimize 生成新子Agent
 *  后当会话可用，无需重启。**实例级移除（unregister/启停名单 removedDefs）只过滤实例视图、不写入缓存**——
 *  过滤态入缓存会让一个实例的启停策略泄漏给同进程所有后续实例（跨实例污染）。 */
let discoveredDefsCache: SubAgentDef[] | null = null
let discoveredSigCache: string | null = null
/** 客卿（多语言）子代理目录签名缓存（与 TS 子代理目录签名拼为一套热加载判定）；配套
 *  nativeDefsCache 缓存最近一次成功发现的定义集（热加载幂等水合：签名未变不重拉起边车）。 */
let nativeSigCache: string | null = null
let nativeDefsCache: SubAgentDef[] | null = null
/** 最近一次 客卿 发现的失败清单（name → 原因；与 nativeDefsCache 配套水合进实例 loadErrors）。 */
let nativeErrorsCache: Array<[string, string]> | null = null
/** 首次扫描的加载错误缓存（与 defs 缓存配套，跨实例水合同源）：name → 失败原因（import 抛错/
 *  缺 def 导出等）。签名未变的后续 discover 直接复用；self_optimize 修复文件后 mtime 变化触发重扫更新。 */
let discoveredErrorsCache: Map<string, string> | null = null

/** 计算子Agent 目录签名：递归收集 .ts/.md 文件（排除 .test.ts）的 路径:mtimeMs 排序拼接——
 *  任何新增/修改/删除都改变签名；**目录不存在返回 null**（dist/二进制形态无源码树）；目录存在但无
 *  定义文件返回空串（「域未二开」与「域缺失」需区分——后者才是 bundle 回退的判定依据）。
 *  成本约一次目录遍历（~30 次 stat，可忽略），供每次 load/run 前的热加载检查。 */
async function subagentsDirSignature(dir: string): Promise<string | null> {
  const parts: string[] = []
  let readable = false
  const walk = async (d: string, prefix: string, depth: number): Promise<void> => {
    if (depth > 2) return
    let entries
    try {
      entries = await readdir(d, { withFileTypes: true })
    } catch {
      return
    }
    if (depth === 0) readable = true
    for (const e of entries) {
      if (e.isDirectory()) await walk(join(d, e.name), `${prefix}${e.name}/`, depth + 1)
      else if (e.isFile() && (e.name.endsWith(".ts") || e.name.endsWith(".md")) && !e.name.endsWith(".test.ts")) {
        const st = await stat(join(d, e.name)).catch(() => null)
        if (st) parts.push(`${prefix}${e.name}:${st.mtimeMs}`)
      }
    }
  }
  await walk(dir, "", 0)
  return readable ? parts.sort().join("|") : null
}

/** 子代理扫描域（内置定义域 + 仓库根 custom 二开域）：discover 与热加载判定共用。 */
export interface SubAgentScanDirs {
  builtin: string
  custom: string
}

function defaultScanDirs(): SubAgentScanDirs {
  return {
    builtin: join(import.meta.dirname, "..", "..", "..", "..", "agents", "src", "agents"),
    custom: join(import.meta.dirname, "..", "..", "..", "..", "..", "custom", "agents"),
  }
}

/** 双域签名（热加载判定单一来源，discover 与 refreshIfChanged 同源防漂移）：**内置域缺失即整体为 null**
 *  （dist/二进制形态无源码树）→ discover 回退 bundle 注册表；custom 域缺失/未二开按空串计入。 */
export async function discoverySignature(dirs: SubAgentScanDirs): Promise<string | null> {
  const builtin = await subagentsDirSignature(dirs.builtin)
  if (builtin === null) return null
  const custom = await subagentsDirSignature(dirs.custom)
  return `${builtin}|custom:${custom ?? ""}`
}

/** 子代理定义模块的 import 前缀（相对本文件）：Bun 相对路径 + 查询参数绕过模块缓存
 *  （file:// URL 的查询参数不生效）。仅 dev 扫描分支使用（bundle 形态不扫描源码）。 */
function agentImportBase(isCustom: boolean): string {
  return isCustom ? "../../../../../custom/agents" : "../../../../agents/src/agents"
}

/**
 * 子Agent 的**辅助模块**签名（入口文件之外的 .ts/.md，排除 .test.ts）。
 *
 * 为什么需要单独一份：热加载只对**入口文件**生效（import 时带 `?t=mtime` 绕模块缓存），
 * 而入口内部以裸相对说明符引用的辅助模块一旦被加载，就在本进程内无法失效——此时重扫会得到
 * 「新入口 + 旧辅助」的混合版本，可能直接报 `Export named X not found` 这类费解错误，
 * 也可能沉默地按旧逻辑运行。实测（Bun 1.3.14）：即使入口与辅助同时修改，辅助模块仍返回旧值。
 * 故此处按基线识别「辅助变了」，把限制说清楚（可操作提示：重启），而不是留给对方猜。
 */
async function agentAuxSignature(dir: string, base: string, isDirForm: boolean): Promise<string> {
  const parts: string[] = []
  const collect = async (d: string, prefix: string, depth: number, isEntryDir: boolean): Promise<void> => {
    if (depth > 1) return
    let entries
    try {
      entries = await readdir(d, { withFileTypes: true })
    } catch {
      return
    }
    for (const e of entries) {
      if (e.isDirectory()) {
        if (depth === 0) continue // 只跟进子Agent 自己的目录一层
        continue
      }
      if (!(e.name.endsWith(".ts") || e.name.endsWith(".md")) || e.name.endsWith(".test.ts")) continue
      // 入口文件本身不算辅助（它带 ?t 可更新）
      const isEntry = isEntryDir && depth === 0 && (e.name === `${base}.ts` || e.name === "index.ts")
      if (isEntry) continue
      const st = await stat(join(d, e.name)).catch(() => null)
      if (st) parts.push(`${prefix}${e.name}:${st.mtimeMs}`)
    }
  }
  if (isDirForm) {
    await collect(join(dir, base), "", 0, true)
  } else {
    // 文件形态：同目录下的 {base}.md（入口常以裸说明符 import 它，同样受缓存影响）
    const md = join(dir, `${base}.md`)
    const st = await stat(md).catch(() => null)
    if (st) parts.push(`${base}.md:${st.mtimeMs}`)
  }
  return parts.sort().join("|")
}

/** 辅助模块签名基线（key = 子Agent 绝对路径）：首次记录不告警，后续不同则提示需重启。 */
const auxSignatureBaseline = new Map<string, string>()

/** 测试用：清空辅助签名基线（跨用例隔离）。 */
export function _resetAuxSignatureBaseline(): void {
  auxSignatureBaseline.clear()
}

export class SubAgentManager {
  private defs = new Map<string, SubAgentDef>()
  /** TS 侧贡献集（@gebai/agents 定义域目录扫描/bundle 注册表）：与 nativeDefs 经
   *  rebuildMergedDefs 合成对外 defs（跨语言同名定义合并视图）。 */
  private tsDefs = new Map<string, SubAgentDef>()
  /** 手工注册贡献集（register 动态注册）：独立于目录扫描——热加载重扫（磁盘签名变化，含并行进程
   *  改动目录的跨进程竞态）不冲掉运行期扩展，与 removedDefs 同样跨重扫存活；同名时与文件定义合并。 */
  private manualDefs = new Map<string, SubAgentDef>()
  /** 客卿（多语言）侧贡献集（manifest 发现）：同一合成规则。 */
  private nativeDefs = new Map<string, SubAgentDef>()
  private loaded = new Set<string>()
  private registry: ToolRegistry
  private preloadOverride?: string[]
  private bundledNames: Set<string>
  /** 双域扫描根（构造时固定，测试可覆盖）。 */
  private scanDirs: SubAgentScanDirs
  /** 客卿（多语言）子代理发现选项（boot 接线注入；测试缺省 undefined——本地形态且非 off 才启用）。
   *  null = 显式禁用（沙箱模式/GEBAI_KEQING=off）。 */
  private keqingOpts: KeqingRunnerOptions | null | undefined
  /** 启动期延迟发起的客卿发现在途/完成 promise（deferNative 语义，见 discover）。
   *  null = 无在途发现（从未发起，或已同步完成）。 */
  private nativeReady: Promise<void> | null = null

  /** 同名贡献集合并视图重建（跨语言合并，DESIGN「客卿」）：tsDefs/nativeDefs 任一变化后
   *  调用——逐名 mergeSubAgentDefs（TS 贡献在前、客卿 在后）重算全量 defs，再过滤实例级
   *  removedDefs。客卿 定义独立存于贡献集，TS 目录签名变化触发的全量重扫不影响 客卿 侧
   *  （重扫只重建 tsDefs 后再次合并）；已装载会话沿用装载时的定义（不追踪热合并，与 TS 热加载同语义）。 */
  private rebuildMergedDefs(): void {
    const names = new Set<string>([...this.tsDefs.keys(), ...this.manualDefs.keys(), ...this.nativeDefs.keys()])
    this.defs.clear()
    for (const n of names) {
      const parts = [this.tsDefs.get(n), this.manualDefs.get(n), this.nativeDefs.get(n)].filter((d): d is SubAgentDef => !!d)
      this.defs.set(n, parts.length === 1 ? parts[0]! : mergeSubAgentDefs(n, parts))
    }
    for (const n of this.removedDefs) this.defs.delete(n)
    this.applyTrimPolicy()
  }

  /**
   * 启停名单收敛（策略重放）：白名单非空仅保留名单内、黑名单移除名单内（先白后黑）。
   * **在每次合并视图重建后重放**（而非启动时一次性快照）——客卿定义后台迟到、热加载重扫重新发现、
   * 运行期 `register` 新增，都按同一份名单收敛，能力面不因到达时序漏裁剪。
   * 走 `unregister`：连带注销工具注册（注册表不残留「模型可见但引擎不可用」的工具）并写入 `removedDefs`。
   */
  private applyTrimPolicy(): void {
    if (!this.enablePolicy.length && !this.disablePolicy.length) return
    const enable = new Set(this.enablePolicy)
    for (const name of [...this.defs.keys()]) {
      const keep = (!enable.size || enable.has(name)) && !this.disablePolicy.includes(name)
      if (!keep) this.unregister(name)
    }
  }

  /**
   * 启停/预载名单中的未知名告警（拼写错误不静默失效）。客卿定义后台迟到，故推迟到客卿发现就绪后
   * 判定一次（`trimWarned` 防重复）——就绪前报未知名会把正常配置（客卿子Agent）报成拼写错误。
   */
  private reportTrimUnknowns(): void {
    if (this.trimWarned || this.nativeReady) return
    this.trimWarned = true
    for (const name of this.enablePolicy) {
      if (!this.defs.has(name)) log.warn(`[subagents] GEBAI_SUB_AGENTS_ENABLE 中的子Agent 不存在: ${name}`)
    }
    for (const name of this.disablePolicy) {
      if (!this.defs.has(name)) log.warn(`[subagents] GEBAI_SUB_AGENTS_DISABLE 中的子Agent 不存在: ${name}`)
    }
    for (const name of this.preloadOverride ?? []) {
      if (!this.defs.has(name)) log.warn(`[subagents] 预载名单中的子Agent 不存在: ${name}`)
    }
  }

  /** 注入 客卿子代理发现选项（boot/compose 接线；roots 覆盖发现根目录供测试隔离）。 */
  setKeqingOpts(opts: KeqingRunnerOptions | null): void {
    this.keqingOpts = opts
  }
  /** 运行期显式移除的子Agent 名（如 GEBAI_TASKS_ENABLED=false 时 unregister task）：
   *  热加载重扫/缓存水合后仍保持移除（重扫会重新发现其文件，不过滤会「复活」）。 */
  private removedDefs = new Set<string>()
  /** 启停名单（`GEBAI_SUB_AGENTS_ENABLE`/`_DISABLE` 与领域档案）：实例级策略，合并视图每次重建时重放。 */
  private enablePolicy: string[] = []
  private disablePolicy: string[] = []
  /** 未知名告警是否已发出（推迟到客卿发现就绪后判定一次）。 */
  private trimWarned = false
  /** 热加载局限提示（name → 提示文本）：该子Agent 的**辅助模块**在进程运行期间被修改，
   *  而辅助模块无法在进程内失效（仅入口文件带 ?t 可绕缓存）——已按「新入口 + 旧辅助」加载，
   *  结果可能与磁盘上的代码不一致，**重启服务**后才确定生效。 */
  private hotReloadNotes = new Map<string, string>()

  /** 热加载局限提示（辅助模块变更导致定义可能不一致的名单）；无则返回空表。 */
  hotReloadWarnings(): Array<[string, string]> {
    return [...this.hotReloadNotes.entries()]
  }

  /**
   * 比较该子Agent 的辅助模块签名与基线：变了则返回可操作提示，否则 null（首次记录不计）。
   *
   * 热加载只对**入口文件**生效（import 时带 `?t=mtime`）；入口以裸相对说明符引用的辅助模块
   * 一旦被加载就在本进程内无法失效（实测 Bun 1.3.14：入口与辅助同时修改，辅助仍返回旧值）。
   * 因此这里不假装能修好它，而是在重扫时把事实说清楚——否则会得到「新入口 + 旧辅助」的
   * 混合版本：可能报 `Export named X not found` 这类费解错误，也可能沉默地按旧逻辑运行。
   */
  private async auxChangeNote(dir: string, base: string, isDirForm: boolean): Promise<string | null> {
    const key = join(dir, base)
    const now = await agentAuxSignature(dir, base, isDirForm)
    const prev = auxSignatureBaseline.get(key)
    auxSignatureBaseline.set(key, now)
    if (prev === undefined || prev === now) return null
    return `辅助模块在进程运行期间被修改过，但辅助模块无法在进程内重载（仅入口文件带 ?t 可绕模块缓存）——当前可能是「新入口 + 旧辅助」的混合版本；请重启服务后再使用本子Agent`
  }
  /** 最近一次扫描中加载失败的子Agent（name → 失败原因）：模型侧可见（load/subsession_run 的未知子Agent
   *  错误附原因），self_optimize 写错文件（import 抛错/缺 def 导出）能立即看到根因并修复——
   *  仅 console.warn 时模型不可见，自修复闭环断在「未知子Agent」无解释。 */
  private loadErrors = new Map<string, string>()

  constructor(opts: SubAgentManagerOptions) {
    this.registry = opts.registry
    this.preloadOverride = opts.preloadOverride
    this.bundledNames = new Set(opts.bundledNames || [])
    this.scanDirs = opts.scanDirs ?? defaultScanDirs()
  }

  /**
   * 全量发现（TS 域扫描 + 客卿发现）。
   *
   * `deferNative`：客卿发现**不阻塞本次调用**——启动路径（boot/compose）用它，避免被客卿侧车握手与
   * 编译型构建引导拖慢（测过：受限网络下 go 下载 toolchain 的 TCP 超时能把启动拉长 30s）：
   * 客卿发现转为后台任务并存为 nativeReady，就绪后自动重建合并视图；需要完整清单的操作（显式装载）
   * 经 whenNativeReady 等待它。TS 域扫描（本地文件遍历 + 定义 import）仍同步。
   */
  async discover(opts: { deferNative?: boolean } = {}): Promise<void> {
    // TS 子代理已抽包 @gebai/agents（DESIGN「TS 子代理抽包解耦」）：dev 扫描 agents 包 src/agents/ 子代理域（基建在 src/core/），
    // bundle 形态走 subagents.bundle.generated（构建脚本同样指向 agents 包）。
    // 双域扫描（DESIGN「custom 二开域」）：仓库根 custom/agents/ 是二开子代理域（随文件夹整体迁移，
    // 上游更新不触碰）——与内置域同规则扫描、同名覆盖（custom 后扫胜出）；域不存在（未二开/已裁剪）
    // 签名拼空串，零开销零行为差异。签名计算集中在 discoverySignature（discover 与热加载判定同源，
    // 防两处漂移）：内置域缺失（dist/二进制形态）整体为 null，走下方 bundle 分支
    const { builtin: dir, custom: customDir } = this.scanDirs
    const sig = await discoverySignature(this.scanDirs)
    // 命中缓存（签名未变，或 bundled 形态注册表不可变）：直接复用扫描结果
    if (discoveredDefsCache && sig === discoveredSigCache) {
      this.tsDefs.clear()
      for (const def of discoveredDefsCache) this.tsDefs.set(def.name, def)
      this.loadErrors = new Map(discoveredErrorsCache ?? [])
      this.rebuildMergedDefs()
      await this.runNativeDiscovery(opts.deferNative === true)
      await this.preload()
      return
    }
    if (sig === null) {
      // dist/二进制模式：源码目录不存在，回退到构建时生成的 bundle 注册表（不可变，写入缓存）
      this.tsDefs.clear()
      try {
        const { bundledDefs, bundledErrors } = await import("../subagents.bundle.generated")
        for (const def of bundledDefs) this.tsDefs.set(def.name, def)
        // 构建期验证失败清单水合进 loadErrors（模型侧可见根因：agent_load/subsession_run 未知名错误附因）
        for (const [name, err] of bundledErrors) {
          this.loadErrors.set(name, `bundle 构建期验证失败（${err}）——修复该子代理后重新构建可恢复`)
          log.warn(`[subagents] bundle 剔除的子Agent ${name}: ${err}`)
        }
      } catch (err) {
        // 注册表整体不可用（构建脚本未跑/生成文件损坏）：降级为空集而非阻断启动——子代理失败
        // 不炸主流程（DESIGN「子代理失败隔离」），显眼告警后继续（引擎无子代理可用，但服务本体
        // 与全局工具正常；修复构建链路重启即恢复）。单代理模块级失败已被构建期验证隔离（bundledErrors），
        // 走到这里的常见根因是构建脚本未运行/生成文件损坏
        log.error(
          `[subagents] bundle 注册表缺失或加载失败（构建时先运行 scripts/build-subagents.ts），已降级为无子Agent启动: ${err instanceof Error ? err.message : err}`,
        )
      }
      // 模块缓存存「未过滤全集」（实例级 removedDefs 过滤只作用于实例视图——启停名单是实例策略，
      // 写进进程缓存会污染后续所有实例的发现结果）
      discoveredDefsCache = [...this.tsDefs.values()]
      discoveredErrorsCache = new Map(this.loadErrors)
      discoveredSigCache = null
      this.rebuildMergedDefs()
      await this.runNativeDiscovery(opts.deferNative === true)
      await this.preload()
      return
    }
    // 全量扫描（首次或目录签名变化——热加载）：重扫前清空（删除的文件不再保留旧定义）
    this.tsDefs.clear()
    this.loadErrors.clear()
    // 双域依次扫描：内置域 → custom 二开域（同名 def 后写胜出一二开覆盖内置；custom 域缺失零迭代）。
    // 扫描域内全是子代理定义（基建分别在 src/core/ 与 custom/core/，物理分域即排除——无需排除清单）
    for (const scan of [dir, customDir]) await this.scanAgentDir(scan, scan !== dir)
    // 同 bundle 分支：先写未过滤全集缓存，实例级 removedDefs 过滤仅在合并视图上生效
    discoveredDefsCache = [...this.tsDefs.values()]
    discoveredSigCache = sig
    discoveredErrorsCache = new Map(this.loadErrors)
    this.rebuildMergedDefs()
    await this.runNativeDiscovery(opts.deferNative === true)
    await this.preload()
  }

  /**
   * 客卿发现：`defer` 为真则后台进行（存 nativeReady 供 whenNativeReady 等待），否则同步等待。
   * 在途复用以防重复拉起侧车：同一时刻只会有一份发现（重复发现会各自握手并注册同名边车，
   * 先注册的那份被后写覆盖后无人回收 → 进程泄漏）。
   * 后台路径在发现收尾后补跑「名单告警 + 预载」：客卿定义此时才进合并视图，早期跑的预载会
   * 因目标不可见而落空（预载名单里的客卿子Agent 永远不装载）。
   */
  private async runNativeDiscovery(defer: boolean): Promise<void> {
    if (!defer) {
      // 启动期后台发现仍在途：等它（同一份），不另起
      if (this.nativeReady) {
        await this.nativeReady
        return
      }
      await this.discoverNativeIfChanged()
      return
    }
    this.nativeReady = (async () => {
      try {
        await this.discoverNativeIfChanged()
      } catch (err) {
        // 后台发现整体失败不阻断启动（与同步路径同语义：单个客卿失败已记 loadErrors）
        log.warn(`[subagents] 客卿子代理后台发现失败（已跳过）: ${err instanceof Error ? err.message : err}`)
      } finally {
        // 先清在途标记再补跑：补跑的 load 会经 whenNativeReady 等 nativeReady，等自身 promise 即死锁
        this.nativeReady = null
      }
      try {
        this.reportTrimUnknowns()
        await this.preload()
      } catch (err) {
        log.warn(`[subagents] 客卿就绪后补跑预载失败（已跳过）: ${err instanceof Error ? err.message : err}`)
      }
    })()
  }

  /**
   * 等待启动期后台客卿发现完成（无在途发现则立即返回）。
   * 调用方：显式装载（load）——客卿子代理（如 Python 侧 vision、C++ 侧 imgproc）在后台发现完成前
   * 不在合并视图里，不等待会报「未知子Agent」；等一次的成本只在首次（完成后 nativeReady 恒为 null）。
   */
  async whenNativeReady(): Promise<void> {
    await this.nativeReady
  }

  /** 单个扫描域的子代理收集（dev 双域共用：内置 packages/agents/src/agents/ 与二开 custom/agents/）。
   *  isCustom 仅影响日志标注与 import 路径推导；写入 this.tsDefs（后写覆盖先写——调用方保证 custom 在后）。 */
  private async scanAgentDir(dir: string, isCustom: boolean): Promise<void> {
    const domain = isCustom ? "custom" : "builtin"
    // 扫描域内全是子代理定义（基建物理分域在各自 core/，无需排除清单）
    const entries = await readdir(dir, { withFileTypes: true })
    for (const e of entries) {
      if (e.isFile() && e.name.endsWith(".ts") && !e.name.endsWith(".test.ts")) {
        const base = e.name.slice(0, -3)
        if (!/^[a-z0-9_]+$/.test(base)) continue // 命名规则校验（DESIGN：子Agent 名 [a-z0-9_]+）
        const auxNote = await this.auxChangeNote(dir, base, false)
        try {
          // mtime 查询参数绕过模块缓存（Bun 相对路径 + 查询参数形态；file:// URL 查询参数不生效）：修改过的 TS 文件重新 import 拿到新代码
          const mtime = (await stat(join(dir, e.name)).catch(() => null))?.mtimeMs ?? 0
          const mod = await import(`${agentImportBase(isCustom)}/${e.name}?t=${mtime}`)
          const def = mod.def as SubAgentDef | undefined
          if (def) {
            if (isCustom && this.tsDefs.has(def.name)) log.warn(`[subagents] custom 域 ${def.name} 覆盖内置同名定义（二开覆盖语义）`)
            this.tsDefs.set(def.name, def)
            if (auxNote) {
              this.hotReloadNotes.set(def.name, auxNote)
              log.warn(`[subagents:${domain}] ${def.name}：${auxNote}`)
            }
          } else {
            const msg = `${base}.ts 未导出 def（须 export const def: SubAgentDef）`
            log.warn(`[subagents:${domain}] ${msg}，已跳过`)
            this.loadErrors.set(base, msg)
          }
        } catch (err) {
          const msg = `加载 ${base}.ts 失败: ${(err as Error).message}`
          log.warn(`[subagents:${domain}] ${msg}`)
          // 辅助模块变更 ⇒ 可能是「新入口 + 旧辅助」的混合版本报错，把可操作提示一并给出
          this.loadErrors.set(base, `${String((err as Error).message || err)}${auxNote ? `\n提示：${auxNote}` : ""}`)
        }
      } else if (e.isDirectory()) {
        // 目录形式：{dir}/{dir}.ts 为定义入口；系统提示词可拆 {dir}.md 由入口文件导入并修饰。
        // 无同名 ts（或不导出 def）时支持纯提示词简化定义：{dir}/{dir}.md 单独存在即构成子Agent（零 TS）。
        const base = e.name
        if (!/^[a-z0-9_]+$/.test(base)) continue // 命名规则（基建已物理分域到各自 core/，无需排除清单）
        const tsEntry = join(dir, base, `${base}.ts`)
        const indexEntry = join(dir, base, "index.ts")
        const entry = (await access(tsEntry).then(() => true, () => false)) ? tsEntry : ((await access(indexEntry).then(() => true, () => false)) ? indexEntry : null)
              if (entry) {
        const auxNote = await this.auxChangeNote(dir, base, true)
        try {
          const mtime = (await stat(entry).catch(() => null))?.mtimeMs ?? 0
          // 相对路径 + 查询参数绕过模块缓存（Bun 对 file:// URL 的查询参数不生效）；目录形态入口名拼接
          // 目录形态入口名拼接（entry 即上面选定的 tsEntry/indexEntry）
          const rel = `${agentImportBase(isCustom)}/${base}${entry === indexEntry ? "/index" : `/${base}`}`
          const mod = await import(`${rel}?t=${mtime}`)
          const def = mod.def as SubAgentDef | undefined
          if (def) {
            if (isCustom && this.tsDefs.has(def.name)) log.warn(`[subagents] custom 域 ${def.name} 覆盖内置同名定义（二开覆盖语义）`)
            this.tsDefs.set(def.name, def)
            if (auxNote) {
              this.hotReloadNotes.set(def.name, auxNote)
              log.warn(`[subagents:${domain}] ${def.name}：${auxNote}`)
            }
          } else await this.loadMdOnly(base, dir) // ts 存在但不导出 def（纯辅助目录）→ 回退 md，与 bundle 行为一致
        } catch (err) {
          log.warn(`[subagents:${domain}] 加载 ${base}/${base}.ts 失败: ${(err as Error).message}`)
          this.loadErrors.set(base, `${entry} 加载失败: ${String((err as Error).message || err)}${auxNote ? `\n提示：${auxNote}` : ""}`)
        }
        } else {
          await this.loadMdOnly(base, dir)
        }
      }
    }
  }

  /** 客卿（多语言）子代理发现（discover 尾部调用）：仅 boot 显式接线（setKeqingOpts）且
   *  本地形态（非沙箱部署、GEBAI_KEQING≠off）时启用——测试不注入选项即零影响；
   *  目录签名变化才重拉起（含进程级边车注册表对账回收）。发现的定义写入 nativeDefs 贡献集，
   *  与 TS 同名定义经 rebuildMergedDefs 合并（跨语言合并视图）——不再「同名覆盖」，两侧共存。
   *  进程级 nativeDefsCache 缓存启动结果（热加载幂等：实例重新 discover 而 客卿 签名未变时
   *  不重拉起边车，直接水合缓存）；单项失败记 loadErrors（模型可见根因）不阻断。 */
  private async discoverNativeIfChanged(): Promise<void> {
    if (this.keqingOpts == null || !keqingEnabled()) return
    const roots = this.keqingOpts.roots ?? keqingRoots()
    const nativeSig = await keqingSignature(roots)
    if (nativeSigCache !== null && nativeSig === nativeSigCache) {
      // 签名未变：从进程级缓存水合（含首次发现启动失败重试的窗口——缓存未建立时仍会真实重拉）
      if (nativeDefsCache) {
        this.nativeDefs = new Map([...nativeDefsCache].map((d) => [d.name, d]))
        for (const [name, err] of nativeErrorsCache ?? []) this.loadErrors.set(name, err)
        this.rebuildMergedDefs()
      }
      return
    }
    try {
      const { defs: nativeDefs, errors } = await discoverKeqing(this.keqingOpts ?? {})
      this.nativeDefs = new Map(nativeDefs.map((d) => [d.name, d]))
      for (const [name, err] of errors) this.loadErrors.set(name, err)
      nativeDefsCache = nativeDefs
      nativeErrorsCache = errors
      nativeSigCache = nativeSig
      disposeKeqingNotIn(nativeDefs.map((d) => d.name))
      this.rebuildMergedDefs()
    } catch (err) {
      log.warn(`[subagents] 客卿子代理发现失败（已跳过）: ${(err as Error).message}`)
    }
  }

  /** 热加载检查：目录签名变化时重新扫描（幂等、未变化时零成本目录遍历）。装载/新任务前调用——
   *  已装载会话沿用旧定义（工具注册与注入的提示词保持稳定），新定义对未装载与新会话生效。
   *  仅校验既有扫描结果（进程内从未 discover 过时不主动发起首次扫描——生产由启动 discover 负责，
   *  测试桩手工 register 的管理器不因 load 意外扫入真实子Agent）。TS 签名与 客卿 签名各自判定：
   *  TS 变化走全量 discover（尾部含 客卿 检查），仅 客卿 变化只重拉 客卿（幂等跳过 TS 扫描）。 */
  async refreshIfChanged(): Promise<void> {
    if (!discoveredDefsCache && !nativeDefsCache) return
    // 双域签名（与 discover 同一 helper：任一域变化都触发全量重扫；bundle 形态下内置域缺失，
    // 签名与缓存同为 null——判定相等，不做无谓重扫）
    const sig = await discoverySignature(this.scanDirs)
    if (sig !== discoveredSigCache) {
      await this.discover()
      return
    }
    // 启动期后台客卿发现仍在途：不重复发起（重复发现会各自握手并注册同名边车 → 进程泄漏）。
    // 需要完整清单的调用方（load）经 whenNativeReady 等它；新任务构提示词不等它——启动不被
    // 慢发现拖住是本改动的目的，若在此处等待等于把 30s 又搬到第一条消息上
    if (this.nativeReady) return
    await this.discoverNativeIfChanged()
  }

  /** 纯提示词简化定义：{dir}/{dir}.md 单独构成子Agent（零 TS，可选 frontmatter description/dependencies/preload/env_vars）。
   *  加载失败记入 loadErrors（模型侧可见根因）。 */
  private async loadMdOnly(base: string, dir: string): Promise<void> {
    try {
      const md = await Bun.file(join(dir, base, `${base}.md`)).text()
      const { description, systemPrompt, dependencies, preload, envVars } = parseSubAgentMd(base, md)
      this.tsDefs.set(base, {
        name: base,
        description,
        systemPrompt,
        ...(dependencies?.length ? { dependencies } : {}),
        ...(preload != null ? { preload } : {}),
        ...(envVars?.length ? { envVars } : {}),
      })
    } catch (err) {
      const msg = `加载 ${base}/${base}.md 失败: ${String((err as Error).message || err)}`
      log.warn(`[subagents] ${msg}`)
      this.loadErrors.set(base, msg)
    }
  }

  private async preload(): Promise<void> {
    const targets = this.preloadOverride?.length ? this.preloadOverride : []
    // 快照迭代：load 内部的 refreshIfChanged 可能重建合并视图（defs 清空后重填），
    // 直接迭代 Map 会因本轮插入的条目再次被访问而永不终止（预载名单非空 + 客卿发现就绪时必现）
    for (const def of [...this.defs.values()]) {
      const shouldPreload = targets.length ? targets.includes(def.name) : !!def.preload
      if (!shouldPreload) continue
      // 逐个隔离（DESIGN「子代理失败隔离」）：单个预载失败（工具注册抛错/依赖缺失）只记 loadErrors
      // + 告警，不抛穿 discover→启动主流程；其余子代理照常预载
      try {
        await this.load(def.name)
      } catch (err) {
        const msg = `预载 ${def.name} 失败: ${err instanceof Error ? err.message : String(err)}`
        log.warn(`[subagents] ${msg}（已跳过，不影响其他子代理与启动）`)
        this.loadErrors.set(def.name, msg)
      }
    }
  }

  /** 装载者引用表（agent → owner 集合）：全局装载记 GLOBAL_OWNER，会话级装载记会话 id。
   *  卸载按 owner 解引用——还有其他装载者时只解除本方引用、工具注册保留（一个会话卸载
   *  不得砍掉其他会话正在使用的工具：注册表是全局的，装载状态却按会话建模）。 */
  private static readonly GLOBAL_OWNER = "*global*"
  private ownersByAgent = new Map<string, Map<string, true>>()

  /** 依赖级联展开（DESIGN「子Agent 依赖与自动装载」）：返回装载本子Agent 需要的完整名单——
   *  依赖在前、自身在后（依赖先注册工具先注入提示词），传递依赖递归展开，去重。
   *  循环依赖抛错（定义缺陷须暴露给模型修复）；依赖缺失（被启停名单移除/构建裁剪）跳过并告警，
   *  不阻断装载方（自身工具照常可用，仅失去该依赖能力——与旧 self_optimize→code 的 defs.has 守卫同语义）。 */
  cascade(name: string): string[] {
    const out: string[] = []
    const state = new Map<string, "visiting" | "done">()
    const visit = (n: string, path: string[]): void => {
      const st = state.get(n)
      if (st === "done") return
      if (st === "visiting") throw new Error(`子Agent 依赖循环: ${[...path, n].join(" → ")}`)
      const def = this.defs.get(n)
      if (!def) {
        if (path.length) log.warn(`[subagents] ${path[path.length - 1]} 依赖的子Agent ${n} 不存在（可能被启停名单移除或构建裁剪），已跳过`)
        state.set(n, "done")
        return
      }
      state.set(n, "visiting")
      for (const dep of def.dependencies ?? []) visit(dep, [...path, n])
      state.set(n, "done")
      out.push(n)
    }
    visit(name, [])
    return out
  }

  /** 装载子Agent 能力模块（agent_load 工具 / WS sub_agent.load / 预加载的统一入口，幂等）：
   *  模块语义（DESIGN「装载 vs 子会话运行」）——工具并入当前工具集（{agent}_ 命名空间注册）、完整系统提示词由调用方写入会话记录，
   *  不创建新上下文、无独立执行；与子会话运行（subsession_run，派生临时子会话执行任务）是两种不同概念。
   *  owner：装载者（会话 id / subsession_run 共享标记 / 缺省全局），unload 按其解引用。
   *  依赖自动装载：cascade 展开的名单逐个幂等装载（依赖方只注册 def 声明的独有工具，依赖的工具由
   *  依赖方 def 以其自身命名空间注册，不重复定义——如 reverse_site 复用 playwright_*、self_optimize 复用 code_*）。
   *  返回本次实际装载的名字列表（幂等跳过的不计入；连带装载依赖时依赖也计入）。 */
  async load(name: string, owner: string = SubAgentManager.GLOBAL_OWNER): Promise<string[]> {
    // 热加载检查（目录签名变化即重扫）：agent_load/路由自愈/subsession_run 预加载前拿到最新定义
    // （如 self_optimize 刚生成的子Agent 文件）；签名未变时零成本（一次目录遍历）
    await this.refreshIfChanged()
    // 启动期后台客卿发现尚未回：显式装载要求定义可见，先等它（无在途发现则零等待；
    // 客卿定义就绪后自动重建合并视图，等完再取 defs）
    await this.whenNativeReady()
    const def = this.defs.get(name)
    if (!def) throw new Error(this.unknownAgentError(name))
    const track = (n: string) => {
      let owners = this.ownersByAgent.get(n)
      if (!owners) {
        owners = new Map()
        this.ownersByAgent.set(n, owners)
      }
      owners.set(owner, true)
    }
    const added: string[] = []
    for (const n of this.cascade(name)) {
      if (this.loaded.has(n)) {
        track(n) // 已注册（他方/依赖连带装载）：幂等跳过注册，但记入本装载者引用
        continue
      }
      const d = n === name ? def : this.defs.get(n)!
      this.registry.registerSubAgentTools(n, d.tools ?? {}, d.requiresApproval)
      this.loaded.add(n)
      track(n)
      added.push(n)
    }
    return added
  }

  /** 卸载（解引用）：仅当无其他装载者时才注销工具注册（owner 缺省为全局卸载）。 */
  unload(name: string, owner: string = SubAgentManager.GLOBAL_OWNER): void {
    const owners = this.ownersByAgent.get(name)
    if (owners && owners.size > 0) {
      owners.delete(owner)
      if (owners.size > 0) return // 其他装载者仍在用：保留工具注册
      this.ownersByAgent.delete(name)
    }
    this.registry.unregisterAgent(name)
    this.loaded.delete(name)
  }

  /** 按装载者全量解引用（会话删除时释放 owner 占位，防 ownersByAgent 无界增长）：
   *  遍历全部已装载子Agent，解除该 owner 的引用；引用归零的注销工具注册（同 unload 语义）。
 *  幂等，未装载过的 owner 调用无副作用。 */
  releaseOwner(owner: string): void {
    for (const name of [...this.loaded]) {
      const owners = this.ownersByAgent.get(name)
      if (!owners?.has(owner)) continue
      owners.delete(owner)
      if (owners.size > 0) continue // 其他装载者仍在用：保留工具注册
      this.ownersByAgent.delete(name)
      this.registry.unregisterAgent(name)
      this.loaded.delete(name)
    }
  }

  def(name: string): SubAgentDef | undefined {
    return this.defs.get(name)
  }

  /** 最近一次扫描中该子Agent 的加载失败原因（无失败/未知返回 undefined）：未知子Agent 错误附因，
   *  self_optimize 写错文件（import 抛错/缺 def 导出）当场可见根因。 */
  loadError(name: string): string | undefined {
    return this.loadErrors.get(name)
  }

  /** 未知子Agent 错误信息（agent_load/subsession_run 校验共用）：命中加载失败记录时附原因——
   *  文件存在但加载失败（语法错误/缺导出/缺依赖）与名字拼错是两类问题，附因引导精确修复。 */
  unknownAgentError(name: string): string {
    const err = this.loadErrors.get(name)
    return err ? `unknown sub-agent: ${name}（其文件加载失败: ${err}——修复该文件后即可装载）` : `unknown sub-agent: ${name}`
  }

  /** 全部子Agent 定义（含 envVars 声明；环境变量目录等消费方）。 */
  allDefs(): SubAgentDef[] {
    return [...this.defs.values()]
  }

  /** 动态注册子Agent 定义（测试/运行期扩展用；重名覆盖）：写入手工贡献集并重建合并视图——
   *  独立于目录扫描，热加载重扫不冲掉（运行期注册与磁盘定义同名时按合并规则共存）。 */
  register(def: SubAgentDef): void {
    this.manualDefs.set(def.name, def)
    this.rebuildMergedDefs()
  }

  /** 宿主注册的子代理名（iframe 嵌入的宿主页面贡献）：它们存在于 manualDefs，单独记账以便
   *  宿主断开时精确注销与重注册（不依赖去掉整个 manualDefs）。 */
  private hostDefs = new Set<string>()

  /**
   * 注册**宿主子代理**（嵌入方页面贡献的能力单元，见 `core/agents/host-agents.ts`）。
   *
   * 与内置/二开/客卿子代理同处 manualDefs → 装载、提示词注入、agent_list 都走同一套机制；
   * 差别只在两条约束：**同名一律拒绝**（宿主页面无权替换歌白自身能力）与**可重复注册**（页面刷新后
   * 重新握手会再注册一次，同名同来源视为更新）。已装载的同名宿主子代理在重注册时先卸载再装，
   * 否则注册表里的旧工具（旧 execute 闭包）会盖住新定义。
   */
  registerHostAgent(def: SubAgentDef): { replaced: boolean } {
    const existing = this.defs.get(def.name)
    const ownedByHost = this.hostDefs.has(def.name)
    if (existing && !ownedByHost) {
      throw new Error(`子代理名已被占用: ${def.name}（内置/二开/客卿子代理不可被宿主页面覆盖，请换一个名字）`)
    }
    // 同名曾在 removedDefs（被启停名单移除）时不得因注册而复活：那是启动级策略，宿主无权改
    if (this.removedDefs.has(def.name)) {
      throw new Error(`子代理 ${def.name} 已被启动配置禁用（GEBAI_SUB_AGENTS_DISABLE / 领域档案），宿主不能注册`)
    }
    // 已装载的重注册：注册表里的旧工具（旧 execute 闭包）必须先摘掉——
    // 直接覆盖定义会让模型调到旧闭包（表现：页面重连后工具行为还是上一版的）
    const wasLoaded = ownedByHost && this.loaded.has(def.name)
    if (wasLoaded) this.registry.unregisterAgent(def.name)
    this.hostDefs.add(def.name)
    this.manualDefs.set(def.name, def)
    this.rebuildMergedDefs()
    if (wasLoaded) {
      // 装载态与 owner 引用保持不变，立即把新 execute 装回（不等下一个任务）
      const fresh = this.defs.get(def.name)!
      this.registry.registerSubAgentTools(fresh.name, fresh.tools ?? {}, fresh.requiresApproval)
    }
    return { replaced: ownedByHost }
  }

  /** 注销宿主注册的子代理（宿主断开/主动注销时调；幂等）。已装载的先注销工具注册。 */
  unregisterHostAgent(name: string): boolean {
    if (!this.hostDefs.has(name)) return false
    this.hostDefs.delete(name)
    if (this.loaded.has(name)) {
      this.registry.unregisterAgent(name)
      this.loaded.delete(name)
      this.ownersByAgent.delete(name)
    }
    this.manualDefs.delete(name)
    this.defs.delete(name)
    return true
  }

  /** 宿主来源的子代理名清单（宿主/管理面查“当前有哪些页面贡献了能力”用）。 */
  hostAgentNames(): string[] {
    return [...this.hostDefs]
  }

  /** 撤销子Agent 定义（能力开关关闭时隐藏，如 GEBAI_TASKS_ENABLED=false 移除 task）：未装载直接删除定义；
   *  已装载则先注销其工具（注册表残留工具不清理会让模型可见但引擎不可用）；热加载重扫后仍保持移除
   *  （从三套贡献集删除，合并视图随重建消失）。 */
  unregister(name: string): void {
    if (this.loaded.has(name)) this.unload(name)
    this.tsDefs.delete(name)
    this.manualDefs.delete(name)
    this.nativeDefs.delete(name)
    this.defs.delete(name)
    this.removedDefs.add(name)
  }

  /** 按启停名单收敛子Agent 集（GEBAI_SUB_AGENTS_ENABLE 白名单 / GEBAI_SUB_AGENTS_DISABLE 黑名单，
   *  启动 discover 后调用一次）：enable 非空 = 白名单（未列出的全部 unregister）；disable = 黑名单；
   *  两者同时配置先白后黑（黑名单最终生效）。unregister 含工具注销、已预载卸载与热加载防复活
   *  （removedDefs），agent_list/系统提示词注入/subsession_run 校验随之完全不可见；名单存为实例策略，
   *  客卿迟到定义与热加载重扫同样收敛（见 applyTrimPolicy），未知名告警推迟到客卿就绪后判定。 */
  applyEnableDisable(enable: string[] = [], disable: string[] = []): void {
    const preloaded = [...this.loaded] // 过滤前已预载的名单（def.preload 与 GEBAI_PRELOAD_SUB_AGENTS），用于移除告警
    this.enablePolicy = [...enable]
    this.disablePolicy = [...disable]
    this.trimWarned = false
    this.applyTrimPolicy()
    this.reportTrimUnknowns()
    for (const name of preloaded) {
      if (!this.defs.has(name)) log.warn(`[subagents] 预载的子Agent ${name} 已被启停名单移除（不再预载）`)
    }
  }

  isLoaded(name: string): boolean {
    return this.loaded.has(name)
  }

  /** 子Agent 是否对某会话可见（装载工具会话可见性，DESIGN「装载工具会话可见性」）：
   *  该会话装载过、或经全局装载（GLOBAL_OWNER：启动预载/admin 全局装载——设计上对所有会话生效）。
   *  其他会话的装载不扩散——共享注册表里的 {agent}_* 工具对未装载会话不可见（防跨会话泄漏）。 */
  visibleTo(name: string, owner: string): boolean {
    if (!this.loaded.has(name)) return false
    const owners = this.ownersByAgent.get(name)
    if (!owners) return false
    return owners.has(owner) || owners.has(SubAgentManager.GLOBAL_OWNER)
  }

  getLoaded(): SubAgentDef[] {
    return [...this.loaded].map((n) => this.defs.get(n)!).filter(Boolean)
  }

  /**
   * 按名字取一个子Agent 定义（未发现/未注册时 undefined）。
   *
   * 供需要**直接调用某个子Agent 工具**的宿主内代码用（如授权提醒经相期卡片下发）：
   * 走子Agent 定义取工具，与模型的 `agent_load` 同一来源，不另开一条引用源码的路。
   */
  defOf(name: string): SubAgentDef | undefined {
    return this.defs.get(name)
  }

  list(): SubAgentInfo[] {
    return [...this.defs.values()].map((d) => ({
      name: d.name,
      description: d.description,
      tools: Object.keys(d.tools ?? {}),
      preload: !!d.preload,
      loaded: this.loaded.has(d.name),
      bundled: this.bundledNames.size === 0 || this.bundledNames.has(d.name),
    }))
  }

  /** 未装载子Agent 轻量引导注入总Agent 系统提示词。
   *  已装载子Agent 的完整系统提示词不在此注入——装载时已作为 system 消息写入会话记录（chat.json 持久化，
   *  loadHistory 透传进模型上下文），此处再注入会双份占用上下文；未装载的仅注入轻量列表（名称 + 描述），
   *  引导模型 agent_load 装载（工具注册进会话、提示词写入会话记录）或 subsession_run 派生子会话。
   *  不展开工具列表——工具名已注册进工具集（schema 全名）。
   *  describe：可选描述覆写（engine 用于在描述中动态体现预置项目清单，方便按项目名关联任务）。
   *  visibleToOwner：可选会话过滤（会话 id）——按「对该会话可见」判定未装载（其他会话装载过的不算本会话已装载，
   *  防跨会话泄漏：A 装载后 B 的目录仍应列出该子Agent 供 B 装载）；缺省按进程装载状态过滤（兼容旧语义）。 */
  systemPromptInjection(describe?: (d: SubAgentDef) => string, visibleToOwner?: string): string {
    const lines: string[] = []
    const unloaded = [...this.defs.values()].filter((d) => (visibleToOwner ? !this.visibleTo(d.name, visibleToOwner) : !this.loaded.has(d.name)))
    if (unloaded.length) {
      lines.push("可选子Agent（未装载）:")
      lines.push("（装载后其工具以 `{名}_` 前缀并入本工具集）")
      for (const d of unloaded) {
        lines.push(`- ${d.name}: ${describe ? describe(d) : d.description}`)
      }
    }
    return lines.length ? `\n\n${lines.join("\n")}` : ""
  }
}
