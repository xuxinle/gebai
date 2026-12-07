import { describe, expect, test } from "bun:test"
import * as zhiwang from "./zhiwang"
import { zhiwangApprovals, zhiwangTools } from "./zhiwang_tools"

/**
 * 织网子代理的结构约定。
 *
 * 与裁云/镂月/建木那组测试同一个理由：依赖名单被误删时，装载会"成功"但一个能力都没有
 * （现象是"工具不存在"，很难从现象反推到"依赖丢了"）；而自有工具与依赖命名前缀
 * 撞车时，注册表会装不下来。
 */
describe("zhiwang", () => {
  test("导出完整的 SubAgentDef 形状", () => {
    const def = zhiwang as unknown as Record<string, unknown>
    expect(def.name).toBe("zhiwang")
    expect(typeof def.description).toBe("string")
    // 描述会被宿主写进"可选子Agent"清单——太短就等于没写，模型不会选它
    expect((def.description as string).length).toBeGreaterThan(120)
    expect(typeof def.systemPrompt).toBe("string")
    expect(def.preload).toBe(false)
    expect(def.def).toBeTruthy()
  })

  test("系统提示词写清了四条最贵的判据", () => {
    // 这四条是"读数读反"的四个入口。缺任一条，这个子代理就退化成"通用霜天代理 + 跑几步"：
    //   ① 非线性在边上（不在层里）→ 判断"学到什么"只能看 f(x)
    //   ② loss 是整库口径、accuracy 是符号口径，且 temporal-xor 上会打架
    //   ③ 结构变更不改变函数（grow/prune 后 loss 必须逐位不变）
    //   ④ 变异必须按段（逐点抖动会被吸到平凡解）
    const prompt = zhiwang.systemPrompt
    expect(prompt).toContain("非线性在边上")
    expect(prompt).toContain("0.64")
    expect(prompt).toContain("逐位不变")
    expect(prompt).toMatch(/按段|变异必须按段/)
    // 界面元素分工必须写清：AI 面是 #zhiwang，看的那半是 #zhiwang-view
    expect(prompt).toContain("#zhiwang")
    expect(prompt).toContain("#zhiwang-view")
    // invoke 的权威答复是 handled（不是 ok）——这条最容易误判
    expect(prompt).toContain("handled")
    // 截图取的是最后一帧，暂停态下不会为你强制重绘（实测踩过半小时）
    expect(prompt).toMatch(/最后一帧|不会为你强制重绘/)
    // 无梯度算法的 RNG 是固定种子的：重复跑结果逐位相同，别把“重跑一样”当稳健
    expect(prompt).toContain("固定种子")
    // 饱和诊断：N 次相同不等于“这段参数没用”
    expect(prompt).toContain("饱和")
  })

  test("依赖只有霜天；自有工具不撞依赖前缀", () => {
    const deps = (zhiwang as unknown as { def: { dependencies?: string[] } }).def.dependencies
    expect(deps).toEqual(["shuangtian"])
    const own = Object.keys(zhiwang.tools)
    for (const key of own) {
      for (const dep of deps ?? []) {
        expect(key.startsWith(`${dep}_`)).toBe(false)
        expect(key).not.toBe(dep)
      }
    }
    // 自有工具清单写死：逼人回看"为什么这七个只能由本代理提供"。
    //   · observe/layout/edges —— 读（免审）：现状、参数↔结构对照、边曲线
    //   · train/compare/params/perturb —— 写/算（需审）：步进、对比、参数交接、扰动实验
    expect(own.sort()).toEqual(["compare", "edges", "layout", "observe", "params", "perturb", "train"])
  })

  test("审批姿态：读类免审、写/算类需审", () => {
    // 与霜天同一姿态（get/tree 免审、set/invoke 需审）。搞反的后果不是安全问题而是
    // 交互卡死：一个实验里会读几十次，每次都弹审批就没人用得了。
    expect(zhiwangApprovals.observe).toBe(false)
    expect(zhiwangApprovals.layout).toBe(false)
    expect(zhiwangApprovals.edges).toBe(false)
    expect(zhiwangApprovals.train).toBe(true)
    expect(zhiwangApprovals.compare).toBe(true)
    expect(zhiwangApprovals.params).toBe(true)
    expect(zhiwangApprovals.perturb).toBe(true)
    // 每个工具都得有审批声明（漏了就会按"未声明"落到默认，行为不可预期）
    for (const name of Object.keys(zhiwangTools)) {
      expect(typeof zhiwangApprovals[name]).toBe("boolean")
    }
  })

  test("工具都声明了参数 schema 与描述", () => {
    for (const [name, tool] of Object.entries(zhiwangTools)) {
      expect(tool.name).toBe(name)
      expect(tool.description.length).toBeGreaterThan(30)
      expect(tool.parameters.type).toBe("object")
      expect(tool.parameters.properties).toBeTruthy()
    }
  })

  test("环境变量带 ZHIWANG_ 前缀（前端面板白名单要求）", () => {
    for (const item of zhiwang.envVars) {
      expect(item.name.startsWith("ZHIWANG_")).toBe(true)
    }
  })
})
