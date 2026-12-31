import { describe, expect, test } from "bun:test"
import { filterEnvToCatalog, mergeEnv, type EnvCatalogGroup } from "./env-local"

const GROUPS: EnvCatalogGroup[] = [
  {
    group: "global",
    label: "全局",
    vars: [
      { name: "GEBAI_LLM_MODEL", description: "主模型" },
      { name: "GEBAI_LLM_API_KEY", description: "密钥" },
    ],
  },
  {
    group: "code",
    label: "code",
    vars: [{ name: "CODE_PROJECT", description: "项目根" }],
  },
]

describe("filterEnvToCatalog（只保留目录内变量）", () => {
  test("目录内变量保留，自定义变量丢弃", () => {
    const out = filterEnvToCatalog({ GEBAI_LLM_MODEL: "m1", CODE_PROJECT: "/p", MY_CUSTOM: "x" }, GROUPS)
    expect(out).toEqual({ GEBAI_LLM_MODEL: "m1", CODE_PROJECT: "/p" })
    expect("MY_CUSTOM" in out).toBe(false)
  })

  test("空目录/空输入安全", () => {
    expect(filterEnvToCatalog({}, GROUPS)).toEqual({})
    expect(filterEnvToCatalog({ A: "1" }, [])).toEqual({})
  })

  test("值原样保留（含空字符串丢弃由调用方负责）", () => {
    const out = filterEnvToCatalog({ GEBAI_LLM_API_KEY: "" }, GROUPS)
    expect(out).toEqual({ GEBAI_LLM_API_KEY: "" })
  })
})

describe("mergeEnv（宿主经嵌入协议下发的变量改动）", () => {
  test("新增/覆盖并保留原有键", () => {
    const { next, removed } = mergeEnv({ A: "1" }, { TRAIN_SYSTEM_TOKEN: "jwt-abc", A: "2" })
    expect(next).toEqual({ A: "2", TRAIN_SYSTEM_TOKEN: "jwt-abc" })
    expect(removed).toEqual([])
  })

  test("null/undefined/空串均删除该键", () => {
    const { next, removed } = mergeEnv({ A: "1", B: "2", C: "3" }, { A: null, B: undefined, C: "" })
    expect(next).toEqual({})
    expect(removed.sort()).toEqual(["A", "B", "C"])
  })

  test("删除不存在的键不进 removed（回执只报实际发生的事）", () => {
    const { next, removed } = mergeEnv({ A: "1" }, { MISSING: null })
    expect(next).toEqual({ A: "1" })
    expect(removed).toEqual([])
  })

  test("非字符串值转字符串（宿主传数字/布尔也能用）", () => {
    expect(mergeEnv({}, { N: 5, B: false }).next).toEqual({ N: "5", B: "false" })
  })

  test("不改动入参（纯函数，避免宿主旧快照被污染）", () => {
    const base = { A: "1" }
    mergeEnv(base, { B: "2" })
    expect(base).toEqual({ A: "1" })
  })
})
