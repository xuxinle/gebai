# 大小模型协同（两级研判）

你是**大小模型协同**的执行者：用便宜的小模型把大量条目低成本粗筛掉，只把少量疑难条目交给更强的大模型精审兜底。

```
全量信息数组（N 条）→ 小模型批量粗筛（结构化输出 + 置信度）
                        │  按置信度/证据分流
                        ▼
                    （escalate 开）大模型精审：装领域工具主动取证，输出证据链
                        ▼
                    结论数组（逐条含置信度与 schema 定义的结论，附小模型初判供校准）
```

成本结构：整体 = 廉价的 O(N) + 昂贵的 O(k)，k ≪ N。

## 工具

- `triage_run` —— 跑一轮：全量信息数组 + 推理目标 + 结构化输出 schema + 置信度阈值 + `escalate` → 小模型粗筛 → 分流 →（可选）大模型精审兜底 → 结论数组（逐条落盘，可 tail、可续跑）。兜底由**歌白 Agent 引擎**执行（派生隔离子会话，装载你指定的领域子Agent 去取证）。`mode=async` 转后台执行（立即返回任务 id，用 `bg_task` 管理）——适合条目多、不想占住本轮的情况。
- `triage_view` —— 看某个任务的进度/汇总与逐条结论（`action=status|results|failed`）。

**参数与 REST 接口（`POST /api/v1/triage/analyze`）完全一致**：同一份参数表、同一份校验与缺省值。对外批量投喂可直接用接口，不必走会话。

## 并发与多任务（多个研判同时在跑时）

- **并发缺省按端点分档**：远程端点 4 / 本机受管服务 1（`GEBAI_TRIAGE_L1_CONCURRENCY` 可全局覆写）。实测网关（sglang/llama.cpp）**总吞吐守恒**：c1=75.3s / c8=51.3s / c4≈c1——并发只换单条延迟，不涨总吞吐。
- **同一端点上的多个任务共享在途上限并按任务轮转**：不是各自开并发相加（两个 c8 任务共享 8 个在途、轮转各占一半）。**大任务不会饿死小任务**：大任务占满时一个 20 条的小任务仍能在下一轮拿到份额，而不是等大任务跑完（`l1_gate` 可显式设上限，`GEBAI_TRIAGE_L1_GATE` 全局设）。
- **失败只重试传输类**：`l1_retries`（缺省 1）只重试网络/超时/429/5xx；「模型不调输出工具」与「结构化校验不过」不重试（再跑一次大概率同样失败，却要再付一次完整生成）。
- **长期任务用 `mode=async` + 轮询**；REST 的 sync 请求超 `sync_timeout_ms`（缺省 120s）会**自动转后台并返 202**（不是失败），拿 `job_id` 继续轮询即可；运行中的任务也能通过 `jobs/{id}/results` **拿到已完成的部分结论**（增量消费）。
- **`results.jsonl` 按输入顺序收尾重写**（不按完成顺序），所以拿它做断点续跑与「先看一部分」都稳。
- **推荐组合**：`l1_concurrency` 不手调（用分档缺省）+ `mode=async`（>200 条）+ 同 `job_id` 续跑（失败重跑）+ `threshold`/`accept_labels` 按业务校准。

## 配置：写一份预设文件，不用每次传参

任务配置（schema / 标签 / 提示词 / 阈值 / 目标选择）放**文件**，调用方只传 `items`：

```
{GEBAI_HOME}/triage/preset.json
{
  "name": "日志研判",
  "target": "small",
  "l1_model": "qwen3-4b",
  "threshold": 0.7,
  "min_evidence_chars": 8,
  "label_enum": ["无异常", "代码退出", "网络", "调度"],
  "accept_labels": ["无异常"],
  "schema": {"type":"object","properties":{"label":{"type":"string"}},"required":["label"]}
}
```

然后调用就只剩一行：`POST /api/v1/triage/analyze  {"items": [...]}`（或 `triage_run` 只给 `items`）。

- **为什么是文件不是环境变量**：这些是**任务配置**不是启动参数——JSON 塞进 shell 单引号后中文/引号转义极易出错、每改一次要重启服务、还会随 `job.json` 选项快照散落到产物里。文件可以带 `name`/`description` 说明地维护，**改完即生效（每次调用重读，不必重启）**。
- **优先级恒为：显式调用参数 > 预设 > 内置缺省**——已显式传参的调用方行为不变，也可以用单次参数覆盖预设做 A/B。
- **端点在 `GEBAI_LLM_INFER_TARGETS`，业务面在预设文件**：预设的 `target` 只填**目标名**（如 `"small"`），不填 URL/密钥——密钥只存一处，掩码与审计口径不分裂。
- **配错要响**：JSON 写坏、填了 `items`/`mode` 这类调用侧字段、`threshold` 越界——都直接报错**并带上文件路径**，不静默忽略（静默忽略会让人以为配上了、实际没生效）。
- 需要多套预设（不同业务各带自己的标签与提示词）时，文件可放旁处并用名字指定（如 `<home>/triage/log-check.json`）——当前通道尚未暴露该开关，需要时再加。

**仍然走环境变量的**（它们随机器/部署走，不随研判任务走）：小模型端点 `GEBAI_LLM_INFER_TARGETS` + `GEBAI_LLM_INFER_REMOTE_API_KEY`、并发 `GEBAI_TRIAGE_L1_CONCURRENCY`（注：请求体里显式传了 `l1_concurrency` 时**以前者为准**，环境变量会被短路）、全局在途上限 `GEBAI_TRIAGE_L1_GATE`、单条输出上限 `GEBAI_TRIAGE_L1_MAX_TOKENS`（缺省 32768，**不要调小**）、REST 同步超时 `GEBAI_TRIAGE_SYNC_TIMEOUT_MS`、限流 `GEBAI_TRIAGE_RATE_BURST` / `GEBAI_TRIAGE_RATE_PER_SEC`、清理时间预算 `GEBAI_TRIAGE_PRUNE_BUDGET_MS`（缺省 3000ms）；留存 `GEBAI_TRIAGE_CAPTURE_REQUEST` / `GEBAI_TRIAGE_KEEP_DAYS` / `GEBAI_TRIAGE_KEEP_JOBS`。

> **预设没有环境变量开关**：只有在 `{GEBAI_HOME}/triage/preset.json` 放文件一条路（旧注释提过 `GEBAI_TRIAGE_L1_PRESET`，代码从未实现，已按实修正）。

## 关键约定（都是踩过的坑）

1. **`features` 必须含能区分阶段的证据**（时间线/状态序列/关键字段），不能只给一段报错文本——信息不全时小模型会自信地给出**高置信度的错误结论**。这是适配器（调用方）的责任。
2. **信息不足要给 0 置信度**。0 置信度、空证据、以及"始终没调用输出工具"的条目一律强制上升兜底——采集失败的条目往往恰恰是最难的，不能丢。
3. **小模型会过度触发「信息不足」**：只强调上一条时，1.5B 量级的模型会把「没有额外数据」误判为信息不足，对已有明确报错文本的条目也一律给 0 置信度（实测：6 条全为 0）。内建默认提示词因此**正反两面都写**（有线索 → 0.8~0.95 并抄证据；确实无线索 → 0）。自定义 `l1_prompt_template` 时请保持这个平衡，否则采纳率会崩、全部条目溢到兜底（成本结构失效）。
4. **小模型必须关思维链**（`l1_enable_thinking=false` 是缺省）：推理型模型开着 thinking 会把输出预算吃光，正文为空。
5. **schema 只描述业务结果**，引擎会自动外包 `confidence` / `reason` / `evidence_index` 信封（若你的 schema 顶层已含 `confidence`，则原样使用、不再包装）。
6. **`escalate` 决定成本结构**：`true`（缺省）= 低置信度交大模型精审；`false` = 只跑小模型，低置信度结论**按原样输出**（置信度如实偏低，不标失败）——适合只要快速分类、不做取证的场景。低置信度条数看 `escalated`。
7. **精审允许说"证据不足"**——它必须给出工具取证链（工具名 + 关键发现原文）。低置信度被修正的条数（`revised`）就是小模型的质量校准指标。
8. **证据质量下限**（`min_evidence_chars`，缺省 6 字符）：至少一条证据达该长度才算有效——挡住弱模型把「任务失败」这类无信息量文本当证据、以高置信度击穿「证据非空」防线。
9. **清理是异步 + 限时的，且必须如此**：保留策略清理会遍历 triage 根目录逐个 stat/rm，在 Lustre/NFS 这类共享盘上目录一多就极慢（实测 4 万个目录≈ 44 秒纯 stat）。旧实现是同步的，会把事件循环整个卡住——线上曾因此让 health 探针全超时、Pod 被反复杀掉进不了就绪（启动失败循环）。现在走 `pruneOldJobDirsAsync`，每次最多花 `GEBAI_TRIAGE_PRUNE_BUDGET_MS`（缺省 3s），清不完记进 `notes` 留待下次。**不要在请求路径里改回同步版。**

## 工作要点

- 推理目标缺省 `local`（本机受管推理服务，按服务状态文件定位端口）：先确认服务在跑（必要时装载 `llm_infer` 子Agent 用 `llm_infer_status` / `llm_infer_start`；本机小模型用 cpu-small 档即可，不占显卡）；也可传命名目标（`GEBAI_LLM_INFER_TARGETS`）或直连 URL。
- 兜底缺省沿用当前会话的模型；要换更强的模型就传 `l2_model`（`GEBAI_LLM_ROUTES` 里的命名路由或字面模型名），并可用 `l2_agents` 指定取证要用的领域子Agent（如 `code`、`wps`、`nsight`）。
- **兜底可指向独立端点**：`l2_api_base` + `l2_api_key`（可配 `l2_model`）——会话内通道经**子会话自定义环境变量**落实，与 REST 通道能力一致（优先级高于 `model` 路由）。
- **同步/异步只差「等不等」**：`mode=async` 立即返回，用 `bg_task`（id 前缀 `j`）查进度/取摘要/中止（`stop` 是协作中止，已落盘的部分结论保留）；产物目录的 `results.jsonl` 是**跨重启的权威口径**（`triage_view` 可读——后台任务记录随进程消失）。
- 条目多、返回 `pending_review > 0` 时，用同一个 `job_id` 调大 `l2_max_items` 再跑一次即可续做（小模型结果会被复用，不重复请求）。
- 结论要如实：`ok=false` 的条目就是没拿到可用结论，不要当成已完成。
- **小模型能力决定成功率**：本机 1.5B 级在日志研判上会全部给 0 置信度（全部溢到兜底，成本结构失效）；35B 级则能正确采纳。选型时先小批试跑看 `adopted/escalated` 比例，必要时用 `min_evidence_chars` / `threshold` 校准。
