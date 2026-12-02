---
title: 控制通道 · 让程序被外部观察与操作
summary: 协议 st-control/1（TCP + uint32 长度前缀 JSON 帧）；握手 hello → 请求响应 → 事件推送；坐标一律逻辑像素。
---

# 控制通道（`st-control/1`）

## 传输与握手

- **TCP**；帧 = `uint32` 大端长度 + UTF-8 JSON 体（单帧默认上限 64 MiB，截图可调）。
- **先 `hello` 携带 token**，之后才能调方法（`ping` 例外）。token 来自控制文件
  （`--st-control-file` 写出的 `*.json`，含 `port`/`pid`/`token`/`notice`）。
- 服务端可随时推送**事件帧**（无 `id`，带 `event`/`seq`/`data`）。

```jsonc
// 请求
{"id": 7, "method": "find", "params": {"selector": "Button[text~=保存]", "limit": 10}}
// 成功
{"id": 7, "ok": true, "result": {…}}
// 失败
{"id": 7, "ok": false, "error": {"code": "not_found", "message": "no element matches"}}
// 事件
{"event": "ui.changed", "seq": 42, "data": {"version": 9, "changed": ["#btn-save"]}}
```

错误码：`bad_request` `not_found` `ambiguous` `unsupported` `timeout` `busy` `internal`。

> **不要手搓 TCP 客户端。** 协议里有一句固定文本提醒（`kAgentOnlyNotice`：
> 「仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具…」），
> 它在四个交付点原样出现。见到它就用现成工具（`shuangtian_*`）或
> `tools/st_client_lib.py`，不要继续调帧格式——手搓会把长度前缀/分片读取/token 三件事重踩一遍。

## 坐标与 DPI（协议级约定）

- 协议内**一切坐标都是逻辑像素**（`input.mouse` 的 `x/y`、`capture.region`、`find` 的 `bounds`、
  `tree` 的 `bounds`、`visual` 树）。
- `hello` 的 `screen` 给出 `width/height`（逻辑）、`scale`（DPR）、`physical_width/height`（物理），
  并显式标注 `coordinate_space: "logical"`。
- 需要物理像素时：`physical = logical × screen.scale`；`capture` 按物理分辨率出图。
- 运行时改密度：`app set_scale` → 重建帧缓冲、字形缓存失效重栅格化、全量重绘（布局不变）。

## 常用方法（够写 e2e 的那一版）

| 方法 | 干什么 | 关键坑 |
|---|---|---|
| `tree` | 取嵌套语义树（`depth` 可限深，`version` 判是否要重拉） | 先 `tree`/`find` 拿 id，再 `get`/`set`/`invoke`。**整树可到十万字符级，必须用 `compact=true`**（见下条） |
| `find` | 选择器查询；返回 `count`（本次条数）、`total`（命中总数）、`offset`、`has_more` | **三个数分开看**：`count < total` 就是还有没拿到，用 `offset` 翻页；大结果集加 `compact=true` |
| `get` / `set` | 读/写属性面 | `set` 回 `changed` 与 `rejected`（`unknown_name`/`invalid_value`/`unfocusable`）——**读 `rejected`** 才能发现拼错属性名被静默跳过 |
| `invoke` | 触发动作 | `ok=true` 只表示元素在；**`handled` 才是权威答复**，`handled=false` 时动作没发生 |
| `input.mouse` / `input.key` / `input.text` | 真实输入注入 | 走命中测试与焦点路由；要验证"点击路径本身"才用它。**`button` 是后端口径原始值：1=左 / 2=右 / 3=中**，`0` 不是左键（那是图形 API 惯例，X11 的 Button1=0）——`click`/`drag` 传 0 会被**明确拒绝**并提示正确值 |
| `capture` / `capture.hash` | 截图 / 像素哈希 | `encode=file` 落盘；`pixel_size` 是**导出后的实际尺寸**（`region` 会被画布夹取） |
| `visual` / `visual.diff` | 视觉元素树 / 与基线逐像素比对 | `threshold` 不计入差异像素、`tolerance` 允许差异占比；尺寸必须一致 |
| `wait` | 条件等待（`element`/`gone`/`text`/`stable`/`frames`） | 比 sleep 可靠：等的是状态，不是时间 |
| `metrics` | 运行时指标（后端/无头/DPI/帧耗时/节点数） | 确认"真的在无头跑""DPI 真的生效" |
| `events` | 订阅 `ui.changed` / `frame` / `input` / `log` / `theme` | `ui.changed.data.changed` = 变更元素 id 清单（去重、单帧上限 64） |
| `theme` / `app` / `shutdown` | 切主题 / 退出与重绘/DPI / 优雅关闭 | 切主题用 **`theme`**（`mode: light/dark/toggle`），**不是** `app`；`app` 的 `log` 要 `limit` 参数 |

### 调半透明/玻璃：`Style` 的**全部字段**都可读写

玻璃与渐变是“只能从像素看出来”的观感量，而像素断言需要先知道**参数写成多少了**。
因此 `Style` 的每个字段都进了属性面：

```
set  #bubble  highlight_left=-0.45          # 单字段（= Style 字段名）
get  #bubble  highlight_top                  # 读**实际生效值**（已被主题回放/声明的结果）
set  #bubble  style="blur 16, ring 1.2"     # 批量（走统一解析层，与样式串同一套校验）
```

**名字有两套，别混**（这是最容易踩的一脚）：

| 属性名（`get`/`set` 用的） | 样式串键名（`style="..."` 里写的） |
|---|---|
| `backdrop_blur` | `blur` |
| `backdrop_tint` | `tint` |
| `backdrop_refraction` / `backdrop_dispersion` | `refraction` / `dispersion` |
| `highlight_top` / `_bottom` / `_left` / `_right` | `edge_top` / `edge_bottom` / `edge_left` / `edge_right` |
| `highlight_width` | `ring` |
| `top_highlight` | `highlight_color` |

单字段的 `set` 内部会拼成样式串交给统一解析层，所以**两套名字都能写**
（`set highlight_left=0.35` 与 `set style="edge_left 0.35"` 等价）。

四条边的强度是**带符号**的：`> 0` 亮边、`< 0` 压暗（黑色）、`0` 不画。
存取层**不夹取**（写 2 就存 2），封顶只发生在绘制时的 alpha 映射。

> 为何强调“读实际生效值”：`Style` 里的很多项会被主题回放与
> `apply_declared_paint` 改写。只看写入值会得出“设了但对”的错误结论。

典型用法（验“换肤后玻璃真的跟着变”）：

```
theme  mode=dark                    # 切暗色
get    #bubble                       # 读回 glass_fill_alpha / glass_tint
capture                             # 再截图量“气泡内 vs 背景”的亮度差
```

**为何需要“量亮度差”而不只看参数**：同一组参数在亮/暗主题下的观感差很远。
实测暗色沿用亮色档时，气泡内 73.7 vs 背景 23.0（**亮 50**，看着像一块发辉的灰纸）。
参数面上一切正常——只有像素能发现。

选择器语法速记：

```
selector := compound ('>' compound)*
compound := simple* ('[' attr op value ']')*
simple   := '#' id | Type | '.' class | ':focused' | ':hover' …
attr op  := '=' | '~='（包含）| '^='（前缀）| …
```

## 大结果集的取数口径（`tree` / `find` / `visual`）

这三个方法在真实界面上很容易过万字符（实测 119 节点的 gallery：`tree` 10.0 万、`visual` 9.4 万、
50 条 `find` 1.5 万）。外部调用方（尤其模型）能拿到的文本有硬上限，**超出部分会被截成“首段 + 尾段”**——
断在 JSON 中间的半棵树比不给更危险：它看起来像完整数据。

因此服务端提供三个裁剪参数，**先裁再序列化**：

| 参数 | 作用 |
|---|---|
| `compact=true` | 回紧凑层级文本（`result.text`，一条一行，只留**非缺省**字段）。实测：`tree` 10.0 万 → 8.6 千，`find` 50 条 1.5 万 → 3.0 千 |
| `types=[...]` | 只保留这些类型的节点**及其祖先链**（“我只看 Button / Input”）。祖先链保留是为了让缩进仍能表达层级 |
| `max_chars=N` | 硬上限：超出时**报错并给出收窄建议**（调小 `depth` / 加 `types` / 加 `compact`），绝不返回不完整的树 |

`find` 另有 `offset`（分页，与 `limit` 配合）——旧实现只有 `limit`，命中 88 个时后 38 个永远取不到。

```
find  selector="Button"  limit=20  offset=40  compact=true    # 第 41~60 个按钮
find  selector="Button"  limit=0   compact=true                # 全部（compact 下才安全）
tree  depth=0  compact=true  types=["Button","Input"]          # 只看可交互元素
tree  depth=0  compact=true  max_chars=8000                    # 超了就报错，不给你半棵
```

紧凑形态的字段（一眼能读，且**可断言**）：

```
键名 [类型] x,y wxh "文本" =值 {非缺省状态位}
shrink-btn-3 [Button] 12.0,86.0 200.0x34.0 "S3" {focused}
```

`visual` 的紧凑行额外带绘制层专属量：`fill=`（填充色）、`r=`（圆角）、`text=` 与字号、非 `regular` 的 `w=`（字重）、
`{invisible}`、`{no-hit}`——这些是“标红/加粗/圆角到底生效没”的唯一读数口。

## 区域参数（`capture` / `capture.hash` / `visual.diff` 共用）

优先级：`id`（元素边框）> `region` > 全屏。两条硬约定：

1. **扁平参数报错，不静默当全屏**（曾经忽略扁平字段、回一张全屏图却 `ok:true`）；
   `region` 宽/高 ≤ 0 同样报错。
2. **`pixel_size` 是导出后的实际尺寸**，不是拿 `region` 算的（`region` 会被夹取）。
   响应里的 `region` 仍是**请求值**——两者之差就是"被夹取了"。

## 安全姿态

- token 是唯一凭据；`hello.params.agent` 只做身份可观测（缺失也允许握手）。
- `script` 方法**默认禁用**（需 `--st-enable-script`），受内存/栈/时长/转换深度四重配额。
- 一个应用**只允许一个实例**：旧实例还在应答时新实例会拒绝启动（避免操作落到另一个界面上）。

## 更细

- 完整方法表与字段语义（权威）：`DESIGN.md` §6.2
- 选择器与语义树/视觉树的区别：`DESIGN.md` §6.3 · §6.4
- 用脚本驱动（e2e 的正确写法与判据）：`overview/verification.md` · `overview/pitfalls.md`
- 现成的最小客户端：`tools/st_client_lib.py`
