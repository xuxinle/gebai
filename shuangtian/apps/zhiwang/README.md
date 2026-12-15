# 织网（zhiwang）· 弯曲标量图

**不用张量**的神经网络：每个节点只存**一个标量**，多进多出靠**边上的弯曲曲线**，
图里**允许有环**。非线性不在层里，而在每一条边自己的曲线上——所以选中一条边就能看到
它把输入弯成了什么。

学习**不依赖梯度下降**：主路径是无梯度搜索（进化 / 退火 / 随机），梯度下降保留作对照。

```sh
zhiwang                                        # 梯度下降 + 时序异或（对照组）
zhiwang --learner evolution                    # 无梯度：进化搜索
zhiwang --learner annealing --sigma 0.2        # 无梯度：模拟退火 + 探索步幅
zhiwang --paused                               # 开着就看，结构/曲线全可见
zhiwang --task xor --learner evolution         # 简单任务上快速验证算法
zhiwang --shape 2,8,8,1 --knots 13             # 换宽度与曲线分辨率
zhiwang --task xor --paused --structure sparse # 换 20 种结构原型之一
```

## 一·五、二十个网络结构原型（`structures.hpp`）

结构目录是一张**唯一真相表**（`structure_catalog()`）：CLI（`--structure`）、
控制面属性（`structure`，读/写）、界面按钮「结构：…」与测试读的是同一张表——
文档与代码不会分家。每个原型可按任务的输入/输出通道数自动成形
（`[输入数] + 隐藏层 + [输出数]`），所以同一个结构能直接套到不同任务上。

| 键 | 名 | 特性 |
|---|---|---|
| `feedforward` | 前馈塔 | 两层 4 宽的全连接：无环无跳连（基线） |
| `wide` | 宽浅 | 单隐层 16 宽：一层里并联铺开 |
| `deep` | 窄深 | 五层各 3 宽：一级一级串下去 |
| `bottleneck` | 瓶颈 | 8→1→8：中间只留一个标量，逼出压缩 |
| `hourglass` | 沙漏 | 6→3→2→3→6：宽进—窄出—再宽出 |
| `butterfly` | 蝶形 | 8→4→8 对称收放 |
| `residual` | 残差跳连 | 两层 6 宽 + 2 条跨层跳跃边（恒等初值） |
| `dense` | 密集跳连 | 三层 5 宽 + 5 条跨层跳跃边 |
| `zero-bypass` | 零旁路 | 两层 6 宽 + 2 条**恒零**跳跃边（可剪、不改函数） |
| `loop` | 单环 | 两层 6 宽 + 1 对回边（最小记忆单元） |
| `dual-loop` | 双环 | 两层 6 宽 + 2 对独立回边 |
| `ring-chain` | 环链 | 三层 3 宽 + 3 对回边串成链 |
| `deep-memory` | 深记忆 | 两层 4 宽 + 1 对回边，展开 16 步 |
| `oscillator` | 振荡环 | 两层 4 宽 + 1 对强回授回边（斜率初值 1.25） |
| `sparse` | 稀疏 | 两层 8 宽：相邻层每第 2 条边置零 |
| `fine-curve` | 细曲线 | 两层 4 宽：每条曲线 21 个控制点 |
| `coarse-curve` | 粗曲线 | 两层 4 宽：每条曲线 4 个控制点 |
| `rising-gain` | 递增增益 | 三层 4 宽：激活增益逐层 +25% |
| `falling-gain` | 递减增益 | 三层 5→4→3 宽：激活增益逐层 −20% |
| `hybrid` | 环+跳连 | 三层 5 宽：1 对回边 + 2 条跨层跳跃边 |

控制面读 `structures` 可得完整清单（一行一个）；写完 `structure` 属性就重建网络
（`reset()` 也保留当前原型）。`custom` = 回到按 `--shape` 自建形状。

## 一·六、原始原型网络：从最基本的神经系统穷举（`prototypes.hpp`）

二十个结构是**按人的直觉挑**的（宽/深/瓶颈/环…）；`prototypes.hpp` 换一种生成方式：
从最少节点出发，把**活拓扑**穷举出来，得到一张**有代际的**原型谱系。

**枚举口径**（代码在 `prototype_detail`，测试逐条核）：

- **单车道**：每层 1 个节点（输入 → H1 → … → 输出），第 N 代 = N 个节点；
- **边预算**：`|E| ≤ N`；**活拓扑**：每个节点都在某条「输入 → 输出」通路上（无死节点）；
- **输入不回指**（输入是钳位端，入边会被 `forward` 跳过）；
- 边有向，允许自环 / 回边 / 跨层跳边；同层互换视为同一原型（本例每层单节点）。

**结果**（第 1~4 代，合计 **38** 个）：`1 + 2 + 6 + 29`；有环 25 个（其中自环 9）、
无环 13 个；有跳连 24、有回边 26、有分叉 33。
键名 `p{代}-{序号}`（如 `p3-05`），与 20 个结构共用 `--structure` / `structure` 属性 / 界面循环，
控制面只读 `prototypes` 给出完整清单（`键 | 代 边数 | 性状 | 边集`）。

**「可以持续演进」的四条判据**（`tests/zhiwang_prototypes_test.cpp` 逐原型验）：

1. 加恒零边 ⇒ 输出逐位不变；2. 加恒零节点 ⇒ 输出逐位不变；
3. 结构生长时状态按 label 搬回 ⇒ 继续前向与“不动结构”逐位一致；
4. 新长出的边反向一步后**真的非零**（不是死重，能继续被塑造）。

**持续记录**在 `PROTOTYPE_LEDGER.md`：口径 + 代际分布 + 38 个全表 + `xor@300 步` 可学性摸底
（7 个把 loss 压到 0.5 以下、其中 3 个 acc 100%；31 个停在 0.72~0.73 = 输出恒为 0 的平凡解）。
台台账里的**每个键**由测试强制覆盖（与 docs 地图同思路：漏记会红）。

## 一、模型（`curved.hpp`）

| 概念 | 是什么 |
|---|---|
| 节点 | **一个标量**（`value`）+ 一条自己的激活曲线 + 偏置 |
| 边 | 一条**单变量弯曲函数** `f(x)`：`K` 个等距控制点，域外夹取（= 饱和） |
| 前向 | 同步迭代 `unroll_steps` 步：`x_{t+1}[i] = act_i( Σ_j f_{j→i}(x_t[j]) + b_i )` |
| 环 | 就是这条迭代的自我依赖；展开几步 = 允许信息绕几圈 = **记忆长度** |
| 反向 | 截断 BPTT（仅梯度下降模式用） |

**为什么分段线性而不是样条**：反向要对控制点求导，折线的导数就是插值权重
（`1-t` / `t`），解析式一眼可验、能跟数值梯度对齐。
**曲线定义域外夹到端点值**：这是"饱和"的数学表述，斜率恒为 0——阈值/门限行为靠它。

任务的单位是**序列**（不是独立样本）：喂完整序列、只在读出步算损失。
把每一步当独立样本训练，网络每步都从零状态开始，环就学不到任何跨步的东西。

## 二、无梯度学习（`learners.hpp`）——本应用的主学习路径

### 2.1 为什么要把学习重新表述成「参数向量的搜索」

梯度下降在这个模型上两处天然不利：

1. **环让梯度有偏**——截断 BPTT 只回传 `unroll_steps` 步，记忆越远越失真；
2. **结构生长是离散的**——"加一个节点/加一条边"没有导数，梯度那套根本无从搜索。

所以把全部可调量摊平成**一个 float 向量**（每条边的控制点、每个节点的激活控制点 + 偏置），
给出向量就能算整库损失——这是个**纯黑箱函数**，不依赖导数。

### 2.2 参数向量的三条硬规矩

| 规矩 | 为什么 |
|---|---|
| **顺序 = 结构**：先所有边、再所有节点，各自按索引 | 编解码必须逐位往返，否则优化的是"别的东西" |
| **长度不符整体拒绝** | 宁可不动，也不能部分写入（那会把网络改成半新半旧） |
| **结构指纹**（节点/边/控制点数） | 结构一变旧解就作废，靠它避免"改了结构就立刻变垃圾" |

### 2.3 三种算法

| 算法 | 想法 | 适合什么 |
|---|---|---|
| `evolution`（进化搜索） | (μ+λ)：保留最好的 μ 个，反复从它们变异出 λ 个子代 | 稳定、易理解；粗搜主力 |
| `annealing`（模拟退火） | 一次改一个参数，变好就收，变差按 `exp(-Δ/T)` 概率收 | 好区域内的细调 |
| `random`（随机搜索） | 纯随机采样 | **对照基线**：判断"算法不够好"还是"搜索空间本身太难" |

### 2.4 变异必须按「段」而不是按点（最关键的一条）

实测：逐参数随机抖动时三种算法都停在 `loss≈0.64` 不动——而 0.64 恰好是
"输出恒为 0"时的平方误差（目标 ±0.8）。原因不是算法弱，是**维度灾难**：
要让输出跟随输入变化，必须让一大批参数**协同**改向；逐点抖动在高维下
几乎必然整体变差，于是搜索被吸到"什么都不变"的平凡解上。

所以变异以**段**为单位（一条边的整条曲线 = 一段）：

| 变异模式 | 干什么 | 占比 |
|---|---|---|
| 整条缩放 | 保持形状，只改强度 | 45% |
| 整条平移 | 上下挪（改阈值/偏置） | 35% |
| 单点微调 | 局部改形状 | 20% |

一次改动就**保持曲线形状**、不会把已学好的拆碎——这是无梯度搜索里唯一便宜的结构知识。

## 三、实验台（运行时可改，不用重编）

界面右侧「实验台」：

| 按钮 | 作用 |
|---|---|
| `+1 步` / `+100 步` | 手动推进（暂停态也能走）；无梯度模式下 = 生成候选 + 评估 |
| `重置` | 重建网络与任务（从头再来不用重启进程） |
| `lr ÷2` / `lr ×2` | 学习率（仅梯度模式） |
| `展开 −` / `展开 +` | 展开步数 = **环的记忆长度** |
| `加节点+环路` | 追加节点并接边（**曲线恒零 ⇒ 函数不变**） |
| `剪零边` | 删掉所有恒零的边（函数不变） |
| `算法：…` | 循环切换：梯度 → 进化 → 退火 → 随机。切到无梯度时**从当前参数继续** |
| `步幅 −` / `步幅 +` | 无梯度搜索的探索步幅（太小原地打转、太大拆碎已学好的） |
| `重启搜索` | 随机新起点重开（陷入平凡解时的出路） |

结构变更与算法切换都写进「结构变更日志」。

### 3.1 两个控制面元素（`#zhiwang-view` 看 · `#zhiwang` 算）

AI 经控制通道驱动应用时，寻址的是两个不同职责的元素：

| 元素 | 职责 | 属性面 |
|---|---|---|
| `#zhiwang-view`（`ZhiwangView`） | **看**：相机与命中 | 可写 `yaw`/`pitch`/`distance`/`flowing`/`fit`/`reset`/`clear_pick`；只读 `nodes`/`edges`/`recurrent`/`layers`/`picked_edge`/`picked_node`/`curve_bend`/`camera_eye` |
| `#zhiwang`（`ZhiwangBridge`，0×0 不占布局） | **算**：训练与实验台 | 见下 |

`#zhiwang` 与界面按钮走**同一份实现**（`main.cpp` 的 `Lab` 结构）：按钮与 `invoke` 不会分家。

```
动作：step <n> / pause / resume / reset / task <名> / structure <键> / learner <名> / lr <f> / sigma <f> /
      unroll <n> / grow / prune / restart / evaluate [参数] / inspect_edge <k> / snapshot <路径> /
      keep_state <on|off> / reset_state / save_state / restore_state
可写：paused / learning_rate / sigma / unroll / task / structure / learner / params / inspect_edge
只读：nodes edges recurrent layers knots shape params_count task task_title structure structures
      learner learner_label step loss accuracy converged final_delta
      topology curves snapshot curve eval_loss last_action last_error persistent_state prototypes
```

### 3.2 跨调用持久状态：让网络「持续活着」

`forward_sequence` 每次从**全零初值**起跑（刻意如此：训练必须可复现）。做“一直在跑”的
网络（在线学习、感知-行动回路、长期记忆）时，这会把环上的历史整批抹掉。所以另开了
`forward_sequence_continuing`：状态在两次调用之间延续。

| 动作 | 干什么 |
|---|---|
| `keep_state on/off` | 是否让 `step` 之间的状态延续（**默认 off**，与旧行为一致） |
| `reset_state` | 清空持久状态（从零重新演化） |
| `save_state` | 把当前状态按**节点身份**（label）存一份 |
| `restore_state` | 结构变更后把快照搬回：同名节点拿回旧值，新节点从 0 |

`keep_state on` 时每次 `step` 额外推进一拍零输入（`forward_sequence_continuing({{}})`）
——注意**不是** `{}`（零步会被早退挡掉，等于空操作）；推进后把展开步数还原成
`network.unroll_steps()` 而不是 `options.unroll`（前者是结构原型的 16 等，后者是启动参数 8）。
对照读数用只读属性 `persistent_state`（节点值逗号分隔；`none` = 尚未跑过）——
不要看 `topology` 里的 `node.value`：那个会被 `refresh_metrics` 的 `forward_sequence`
（每次从零起跑）覆盖，拿它判“状态推没推进”会误判。

为何需要 `save_state`/`restore_state`：结构一变（`grow`/`prune`）就会清空状态，
因为节点与边的下标都会变。若不清空，就是拿错位状态接着算；但“加东西不破坏已有函数”
正是这个模型“结构可演进”的卖点——函数不变而状态被重置，卖点就只成立了一半。
两个动作合起来就能做到“边跑边长而不打断”。

> 实测：振荡环跑到第 12 拍加一条恒零边，不搬状态时节点值从 `[-0.47, -0.44, -0.41]`
> 直接回成 `[0.6, 0, 0]`；搬状态后与“完全不动结构”的对照**逐位相同**。

### 3.3 ⚠ 写应用钩子时的陷阱：`finish(空串) = 成功`

`ZhiwangBridge` 的钩子签名是 `std::function<std::string(...)>`，**返回空串 = 成功**、
非空 = 错误原因。我接入新钩子时把成功提示（“持久状态：开”）当返回值，
结果动作明明执行了（`last_error` 里还写着那句成功文案），却被判成 `handled=false`——
**症状与“动作未实现”一模一样**，极难定位。

**结论**：成功路径一律 `return {}`，说明文本另走一路。写新钩子时先看一眼这一点。

读数的三条口径（写代码/写实验报告时最容易弄反）：

- `loss` / `accuracy` 是**整库**口径（与 `evaluate` 同一公式），不是“最后一条序列”的；
- `params` 是**先所有边、再所有节点（激活 + 偏置）**的平铺向量；`params_count` 随结构变；
- `evaluate` 是**纯前向**：给了参数就先写入再评估（不改梯度、不更新学习器的“最好解”）。

## 四、可视化

- **节点**：值的大小映射亮度、正负映射色相（暖 = 正、冷 = 负）。
- **边**：粗细与亮度 = 该边的**弯曲度**；回边是紫色并沿**外侧车道**绕行。
- **选中一条边**：高亮 + 右下角画出它实际的 `f(x)` 曲线（虚线 = 恒等对角线作对照），
  同时给 `f(-1) / f(0) / f(+1)` 三个采样值。这就是"这条边把 x 弯成了什么"。
- **选中节点**：当前值、偏置、激活曲线弯曲度。

暂停态两次 `capture_hash` 一致（数据流相位用自有时钟，不读墙钟）。

> **截图取“最后一帧”，不强制重绘。** 暂停态是零续帧的（这是设计：静止不烧 CPU），
> 所以 `invoke` 改完数据后立刻 `capture` 可能拿到旧帧——而 `get` 读到的属性已是新值。
> 要让画面跟上：先跑几帧（`paused=false` → `wait for=frames 30` → `paused=true`）。

## 五、任务（`tasks.hpp` + `corpus.hpp`）

### 5.1 合成任务（判“环到底在干什么”）

| 任务 | 说明 |
|---|---|
| `temporal-xor`（默认） | 依次读 4 个数，输出最后两个是否异号。**必须靠环记住上一拍** |
| `xor` | 两个数分两步读入，输出是否同号。**不装环**（实测装了反而学不动） |

### 5.2 四层语料任务（`--task corpus-4level`）：字 → 词 → 短语 → 句

真实语料上的任务，四种粒度落成网络的**四层**（层标签就画在图上）：

| 层 | 粒度 | 数据源 | 规模 |
|---|---|---|---|
| 1 | 字 | 语料高频汉字 | 48 |
| 2 | 词 | `chinese-xinhua` 的 `ci.json` ∩ 语料（双字） | 32 |
| 3 | 短语 | 语料内高频三字搭配 | 15 |
| 4 | 句 | `ChnSentiCorp_htl_all` 酒店评论（平衡 80/80） | 160 |

一条句子的前向按**粒度块**铺开：前 1/3 拍喂字、中 1/3 喂词、后 1/3 喂短语，
读出步输出极性（+0.85 正 / −0.85 负）。

```sh
zhiwang --task corpus-4level --learner evolution    # 三级全开（cwp）
zhiwang --task corpus-4level --levels c            # 对照：只用字
zhiwang --task corpus-4level --levels cw           # 对照：字+词
```

**为何符号必须用多通道二进制，而不是归一化下标**（这条是实测踩出来的）：
第一版把 48 个字归一化到 `[-1,1]` 的**单通道**上，相邻两个字只差 `2/47 = 0.043`，
而一条 9 控制点的曲线在 `[-1,1]` 上的控制点间距是 `2/8 = 0.25`——**6 个字共用同一段
线性函数**，它们对网络的贡献被强制相同。演化 1000 步后 loss 从 2.596 降到 0.685、
准确率卡在 **53.1%**（随机水平）。改成「6 位二进制（每通道只承载 ±0.8）+ 1 个层水位」
后，曲线只需在 ±0.8 处各有一个控制点就能区分符号。

**层水位的用途**：位通道只编码“符号是表里第几项”，不编码“是哪张表”（三张表的第 5 项
位模式相同）。区分粒度靠第一通道的三档固定水位（+0.9 字 / +0.3 词 / −0.3 短语），
于是网络必须在**边上**做出「水位低 ⇒ 短语层，请走另一条路」这种判断。

语料是**外部文件**（`apps/zhiwang/corpus/zhiwang-4level.json`，单文件分发时放 `corpus/`），
找不到时退回合成任务而不是启动失败。

### 5.3 三级粒度的可学量（逻辑回归上限，供判模型该到多好）

同一批 160 条句子、同一套词表，字/词/短语词袋的逻辑回归：

| 只用 | 特征数 | 准确率 |
|---|---|---|
| 字 | 48 | 88.8% |
| 词 | 32 | 74.4% |
| 短语 | 12 | 63.1% |
| 字+词 | 80 | 94.4% |
| 字+词+短语 | 92 | 95.6% |

这张表是**判据尺子**：三级都开时，一个能工作的模型至少应超过 88.8%（单用字的上限）。

## 六、已知的算法状况（供继续实验，不是功能缺陷）

功能完整（前向/反向/梯度检查/结构变换/编解码契约/三种无梯度算法全部可验）。
**训练算法本身的强度是开放的**，下面如实记录已测到的数字。

### 6.1 已复现的：`xor` 能学到 100%

`xor`（2 拍、不装环、`--shape 2,6,6,1 --unroll 5 --steps 3000`，梯度下降）：
**`loss=0.28129`、`acc=100%`**。这条证明前后向与学习器本身是通的。

⚠ 给 `xor` **装环反而变差**：`loss=0.72250`、`acc=0%`。环对这条 2 拍序列是干扰
而不是记忆——已回退，且不打算再装。

### 6.2 还没解开的：多序列 + 长序列学不动（2026-12-05 实测）

`temporal-xor`（16 条序列 × 5 拍）无论怎样训都停在 `loss=0.64000`（= 0.8²，即“输出恒为 0”）
与 `acc=50%`。**梯度下降同此**：`--unroll` 5/8/12/16、`--lr` 0.05/0.2/0.5、
`--shape 2,4,4,1` / `2,6,6,1` / `2,8,8,1` 全部不变。

用**原版 HEAD 代码**（未做任何改动）复现同样结果，所以不是本次接入引入的。
四层语料任务也受这条限制：三级全开 1700 参数、演化/梯度各 500~2000 步，
准确率始终 49~53%（＝随机水平），远低于 88.8% 的尺子。

后续排查方向已写进 `docs/BACKLOG.md`（P1「织网的梯度/环学不动多序列任务」），
包括两个已量到的缺陷：`eval_loss` 是缓存值、`forward_sequence` 会把最后一序列的终态
留在 `nodes_[].value` 上。

无梯度（`xor`，隐宽 4，曲线 7 点）：三种算法都能把损失真降下来
（进化 −63%、随机 −62%、退火 −37%），但**都没到 100% 准确率**，与梯度下降差得明显。
可调方向：探索步幅、种群大小（`set_population`）、重启频率、段内变异比例、
展开步数、曲线点数、层宽。

## 七、测试（35 条）

`tests/zhiwang_curved_test.cpp`（15 条）+ `tests/zhiwang_learners_test.cpp`（8 条）
+ `tests/zhiwang_structures_test.cpp`（5 条）+ `tests/zhiwang_prototypes_test.cpp`（7 条）：

| 用例 | 钉住什么 |
|---|---|
| `codec_round_trip_is_exact` | 参数编解码逐位往返（错位会让优化器改"别的东西"） |
| `codec_rejects_wrong_length` | 长度不符**整体拒绝**，不许部分写入 |
| `codec_signature_tracks_structure` | 结构指纹随结构变化 |
| `evaluate_does_not_touch_gradients` | 评估只做前向（无梯度学习的前提） |
| `gradient_free_learners_improve` | 三种算法都真能降损失（不是原地打转） |
| `learner_rejects_stale_solution_after_growth` | 结构变了，旧解不能被硬套 |
| `learner_restart_changes_solution` | 重启真换了起点 |
| `curve_interpolates_knots` | 控制点精确命中、段内线性、域外夹取 |
| `curve_slope_matches_numeric` | 斜率 = 中心差分 |
| `curve_scatter_grad_matches_numeric` | 控制点梯度 = 数值梯度 |
| `graph_forward_is_deterministic` | 同输入同输出 |
| `recurrent_edge_makes_state_matter` | 环真的跨步传递 |
| `adding_zero_edge_preserves_function` | 加恒零边 ⇒ 输出逐位不变 |
| `removing_nonzero_edge_changes_function` | **拒绝**删非零边 |
| `graph_gradients_match_numeric` | 整图梯度 vs 中心差分 |
| `graph_learns_xor_like_problem` | 曲线有表达力（能学非线性可分） |
| `structure_catalog_has_twenty_unique_entries` | 结构目录恰好 20 个、键名唯一 |
| `structure_each_builds_with_expected_topology` | 每个原型的节点/边/回边/控制点/展开数与定义一致 |
| `structure_features_land_on_the_graph` | 稀疏边恒零、跳跃边跨层、环成对真的落到图上 |
| `structure_zero_bypass_does_not_change_function` | 恒零旁路不改变输出（可剪零边） |
| `structure_variants_are_distinct` | 20 个原型的拓扑签名互不重复 |
| `single_layer_skeleton_builds_nodes_only` | 单层骨架建出**只有节点、没有边**的图（手工搭拓扑的起点） |
| `continuing_forward_keeps_state_across_calls` | 分段喂 = 一次喂（状态真的在推进，不是每次从零重跑） |
| `training_does_not_touch_persistent_state` | 训练路径不读也不写持久状态（保证可复现） |
| `structural_change_clears_persistent_state` | 结构一变就丢状态（宁可重置，也不拿错位状态接着算） |
| `state_survives_structural_growth_by_label` | 快照/搬回后与“不动结构”逐位一致（边跑边长） |
| `continuing_forward_accepts_empty_input_step` | 一拍的零输入 `{{}}` 真的推进状态；零步 `{}` 是空操作 |
| `trainer_attach_clears_accumulator` | `Trainer::attach` 归零梯度累积计数（否则 reset 后复跑结果不可复现） |
| `prototypes_enumerates_four_generations` | 第 1~4 代恰好 38 个；键唯一、顺序确定、可复算 |
| `prototypes_traits_match_topology` | 性状（自环/环/跳连/分叉）与边集自洽；环 25 / 无环 13 / 自环 9 |
| `prototypes_build_exact_topology` | 建网节点/边/回边/逐条边与定义一致 |
| `prototypes_growth_preserves_function` | 加恒零边/恒零节点不改变输出（逐位） |
| `prototypes_growth_keeps_persistent_state` | 生长时按 label 搬回状态后继续前向与不动结构一致 |
| `prototypes_grown_edge_is_learnable` | 新长出的边反向一步后真的非零（不是死重） |
| `prototypes_ledger_covers_every_key` | 台账 `PROTOTYPE_LEDGER.md` 覆盖每个键且合计数字一致 |

其中 `codec_rejects_wrong_length` 与 `learner_restart_changes_solution` 做过**逆向验证**：
故意把修复改回去，确认它们真变红——不是恒绿的护栏。

## 八、历史

早先版本是**张量版**（矩阵 MLP + function-preserving 结构生长），已整体迁到
`tools/zhiwang_legacy/`（含测试，用例名前缀 `zhiwang_legacy_`）——能力仍在、测试仍跑，
只是不再是本应用的主路径。
