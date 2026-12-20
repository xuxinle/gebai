# tools — 构建与资源工具

## 依赖放哪：代码进仓库，二进制走资源管理

| 类别 | 去处 | 例子 |
|---|---|---|
| **代码**（含生成的代码） | 直接进仓库 | `third_party/quickjs`、`nlohmann`、`battery`（`opengl/gl.h` **已随 OpenGL 方案移除**，见 `DESIGN.md` §8.4.1） |
| **二进制 / 大源码库** | 资源管理（不进仓库） | 模型权重走主仓库 `resources/models/`（不进本仓；推理侧另有 `infer/config/assets.manifest.json` 管 13–17 GB 的 GGUF） |

界是"它是不是给人读/给编译器读的代码"。

> **已移除的例子（保留教训）**：`third_party/opengl/gl.h`（glad 生成的加载器单头，33 万字节）
> 曾按上面这条界内置进仓库。**随 OpenGL 方案一并移除**后（见 `DESIGN.md` §8.4.1——
> 三维改为"软件保底 + 系统高阶"，GL 那条腿没有调用者），这个文件已不存在。
>
> 这里曾走过弯路：一开始把 glad 单头划成"生成物、不进仓库"，配了拉取脚本 +
> sha256 清单 + 校验。结果是**凭空多出一条"克隆后还得跑脚本"的路径**，
> 且多了一套要维护的清单。按上面的口径直接内置，这些都不需要了——
> 而后来整个依赖被移除，又验证了另一面：**内置成本低，移除成本也低**
> （没有清单/脚本要改）。

## 构建工具

| 文件 | 用途 |
|---|---|
| `stpm/` | `st` 工具链本体（构建/测试/lint/清单解析） |
| `incr_bench.py` | **增量编译速度量尺**（2026-12-19）：四个固定场景（noop / 改一框架 cpp / 改一广传染头 / `st build st`），从 verbose 输出解析 PCH 建了几次 / 框架重编数 / 目标重编数 / 是否触发自重建 |
| `check_incr_gate.py` | **增量门禁**：断言 `noop` 的 `pch_built == 0` 且墙钟 ≤ 5 s（堵住 PCH 身份漂移这类静默退化） |
| `layer_check.py` | **分层层级违规扫描**：下层 include 上层 → 清单（`docs/STRUCTURE.md` §5 的复现脚本；当前基线 10 处 / 5 个文件）|
| `tu_split_audit.py` | **单文件拆分盈亏审计**：只 include 固定开销 / 完整 -O1 / 每个 include 单独成本 / 拆 N 份的净成本（`docs/STRUCTURE.md` §7 用它得出“27 个 L20 文件一个都不该拆”）|
| `st_probe.py` | 控制通道最小示例客户端 |
| `st_ctl.py` | 控制通道批量操作脚本 |
| `ft_compare.py` | 用 FreeType 对照自研 CFF 解释器（仅测试用，不进框架构建） |
| `lcd_compare.cpp` | 文字抗锯齿对照：同一段文字按 灰度/亚像素(滤波)/亚像素(原始) 各渲一张 PNG + 扫描行边缘剖面（仅验证用；手工编译命令见文件头） |
| `stem_phase_probe.cpp` | **小字锐度量尺**：统计竖笔画的边缘相位与过渡带像素数（“边缘落在整数网格”占比、“最糊相位”占比），用于量化网格拟合/hinting 的收益与验收（仅验证用，编译同 `lcd_compare.cpp`） |
| `glyph_phase_probe.cpp` | **字形落点相位量尺**：逐字形比“理想浮点笔位”与“实际整数落点”，报**笔位相位分布**、取整挪动量、**相邻字距误差的标准差/最坏值**——用来量化「有无子像素定位」。2026-10-04 实测：字距误差标准差 **0.406 物理像素**（最坏 0.905），即 `draw` 的 `lround` 把整形保留的浮点笔位抹掉了（见 BACKLOG 的“子像素定位”条） |
| `stroke_uniformity_probe.cpp` | **笔画均匀度量尺**（用户报「中文线条粗细不均匀」时的**第一把尺子**）：逐字形扫描笔画横截面，报 `crisp`（无过渡像素的笔画占比）、`w_sd`、以及**墨量离最近整数的偏差**与直方图。关键洞见：**墨量相同的两条笔画可以一粗一细**——相位在像素中心是 `[1.00]`（看着粗），在像素边界是 `[0.37,0.63]`（看着细），只有后两个量能区分 |
| `fit_recall_probe.cpp` | **笔画抽取漏斗**：逐档报 `全部边 → 直线边 → 够长 → 够直 → 配对失败 → 找到且生效`，回答“那么多笔画为什么没被找到”。定位结果：损失主要在「够长」（`along < 1px`）与「配对失败 51%」，而 `max_edge_slant` 几乎不影响（0.25→1000 只从 294 到 305） |
| `fit_reject_probe.cpp` | **逐字形拟合诊断**：报位图网格、找到笔画数、**被拒笔画数与最坏被拒位移**。用来区分「找不到笔画」（调筛选）与「找到了但推不动」（调 `max_shift`）——两者修法相反；实测被拒为 0，所以当前的不均匀**不是预算问题** |
| `hinting_gain_probe.cpp` | **hinting 收益测量台**：用 FreeType 把「无 hinting / TARGET_LIGHT / 完整 TT 指令 / auto-hinter / MONO」各档对竖笔画边缘网格对齐率的改善量出来，用来**选实现方向**而不是拍脑袋选最大的那个（需 `-I/usr/include/freetype2 -lfreetype`） |
| `grid_fit_report.cpp` | 网格拟合**收益量尺**：中间调占比（越低越锐）+ 墨量变化（形变护栏），逐字号逐文字类型 |
| `grid_fit_sampling_diag.cpp` | **拟合采样格量尺**：逐 supersample 档打印笔画数/生效数/**边缘命中物理像素网格的比例**（比 `grid=1` 与 `grid=supersample`）——用户反馈「拟合没生效/反而更糊」时先跑它 |
| `fit_apply_diag.cpp` | **逐字形生效性量尺**：打印每个字的 `applied`/`vertical_stems`/`mean_shift`/`drift`——护栏是否把 CJK 整体拒掉（`drift` 是判定量）一眼可见 |
| `text_quality_probe.cpp` | **文字质量量尺**：字形覆盖率矩阵（ASCII 直接看轮廓连续性）+ 笔画横截面（宽度一致性：沿长 sd/质心漂移/过渡像素）+ **覆盖率档位直方图**（50% 像素过多 = 拟合把边缘推进了像素正中间）；支持与浏览器截图对照 |
| `lcd_ink_probe.cpp` | **ink 口径分解探针**：逐字形打印「亚像素 vs 灰度」的逐像素平均偏差（滤波开/关两栏），用于定位 ink 口径超阈的构成（2026-10-02 用它确认超阈来自滤波摊墨而非字形走样） |
| `text_sharpness_probe.cpp` | **全组合锐度量尺**：同一段真实界面文本按 (亚像素 on/off) × (LCD 滤波 on/off) × (拟合 off/light/normal) × (画布 DPI) 全组合渲染，逐组合报 `dark/solid/mid/mid(solid)/ink`。**画布 DPI 口径必须与实际一致**——2026-10-04 的第一次测量就是口径错位才漏掉了真缺陷 |
| `text_diff_report.py` | **差异分档定位**：把霜天与浏览器图按最优位移对齐后，按覆盖率分档（实心/深过渡/半覆盖/浅过渡/极浅）报差异——先对齐再比，否则 4 物理像素的基线差会把所有过渡带指标污染成噪声 |
| `text_transfer_report.py` | **覆盖率传递曲线拟合**：按霜天的覆盖率分箱看浏览器覆盖率的中位数与幂律/线性拟合——用来区分「几何差」与「色调映射差」，两者的修法完全不同 |
| `text_preblend_fit.py` | **预混合参数寻优**：把 Skia/ClearType 式 `a^gamma` + 对比度拉伸施加到现有覆盖率上，按 `mean|Δ|` 排序选参数。⚠ 它的“预混合收益 < 2%，不值得做”结论建立在**反解口径**上，已在 2026-10-04 被推翻（详见 DESIGN §4.3.6）；该方向现在**重新开放**：参照比我们黑 ⇒ 该往**加墨**走 |
| `text_linear_report.py` | **线性光口径逐带 A/B**：`α = (Y_bg−Y_px)/(Y_bg−Y_fg)`，`Y` = sRGB→线性亮度。⚠ **它仍是一个反解口径**（隐含“屏幕线性”假设）——2026-10-04 它得出的“霜天发胖”结论**被用户实测推翻了**。现在它只用于“两个霜天版本之间”的相对比较，**不得单独用来定方向** |
| `text_raw_lum_compare.py` | **朴素像素亮度口径**（⚠ **做任何文字渲染结论前的第一把尺子**）：直接统“文字区平均亮度 / 亮度<50% 占比 / 50~90% 过渡带占比”，**不做任何覆盖率反解、不带任何空间假设**。2026-10-04 的教训：带口径假设的量（覆盖率投影）与“在 sRGB 空间混合”这个前提自相矛盾，用它得出的方向是反的（把字提亮说成“回到正确”），而用户一眼看出“变灰变虚、还不如以前”；朴素口径当场证实（实心像素 −19%、过渡带变宽） |
| `text_phase_probe.cpp` + `text_phase_compare.py` | **位图网格相位量尺**：连续字号扫同一字形，报「相位抖动」（相邻字号 `mid/solid` 的平均变化）。奇偶交替大 = 位图原点未锚定采样格；带 `--` 对比两次输出即可验收修复 |
| `text_weight_probe.cpp` | **合成加粗幅度校核**：逐档报墨量增幅与**峰值覆盖率**（后者必须不变——变粗而不是变糊）+ 档位可分性 |
| `text_weight_cost.cpp` | **合成加粗代价量尺**：一屏中英混排（约 2000 字形）逐档报每帧耗时。注意：**同一渲染器连量多帧**才是真实稳态代价（反复新建画布会把缓存抖掉，量出 +264% 的假数） |
| `fit_shift_probe.cpp` | **拟合护栏预算量尺**：复刻位图管线、只扫 `max_shift` 取值，逐字号报 `applied / half / mid / ink`——用来判定「护栏是否在拦掉量化本身需要的位移」。2026-10-04 的「UI 字体差点意思」就是它定位的 |
| `text_role_compare.py` | **真实截图逐区域对照**：按行投影自动切文字带，每个带取「最暗像素众数」当作该带前景基准再归一。同时存在正文/次级/弱化色与语法高亮时必须这样做（统一按正文色会把「设计上就该浅」误判成「笔画没到满黑」） |
| `text_ink_conserve.cpp` | **笔画重量守恒**：与超采样 8 档的「真值」比墨量，用来把「变锐」与「被抽瘦」分开（只看到中间调下降是不够的，墨量跌了就是细了） |
| `text_fit_by_size.cpp` | **拟合按字号的收益/代价**：拟合当初是在 20~21px 验收的，但问题常在 12~14px；逐档报中间调占比与边缘陡度，避免“参数只在一档调过” |
| `frame_profile_probe.cpp` | **整帧绘制分解量尺**（性能轮，`docs/PAINT_DIAGNOSIS.md` §1）：挂 `PaintProfiler` 逐帧增量取分解，报**最快那一帧**（共享/受限机器上噪声只会抬高耗时，均值会骗人）。⚠ **务必默认挂真实文本端口**——门禁与旧探针都没挂，于是 96 个 `Text` 元素实际零字形、`measure_width()` 恒 0；`ST_PROBE_TEXTPORT=0` 可复现那个口径 |
| `paint_ablation_probe.cpp` | **逐原语消融 + 候选实现对照**：圆角/直角填充、两层投影分层、描边 vs 环形填充、文字，各量单项成本，用来把整帧数字拆到可行动的粒度 |
| `paint_equiv_probe.cpp` | **边框实现像素容差对照**：描边（逐段四边形 + 顶点补圆）vs 环形填充（外圈 + **扁平化倒序**内圈）。⚠ 不能用 `Path::reverse()` 造内圈——它把每段拆成独立 `MoveTo`、丢掉曲线控制点，会量出 11.6% 的假超差（探针第一版就这么错过） |
| `shadow_cache_probe.cpp` | **阴影「建遮罩 vs 合成」成本分离**：同几何首调 vs 后续几调。结论（`PAINT_DIAGNOSIS.md` §2.1）：**稳态下缓存命中**，14 ms 全是逐像素合成——此数据推翻了“优化模糊/缓存”的方向 |
| `shadow_sprite_probe.cpp` | **阴影合并贴图对照**：两层各自合成 vs 预合成一张「阴影自身预乘 RGBA」贴图。等价性靠 **src-over 结合律**（与底色无关），逐像素验证见探针输出 |
| `shadow_inner_loop_probe.cpp` | **阴影逐像素吞吐分解**：建 256 项查表 / 纯 `over_premul` / 读遮罩+查表+合成 / 纯内存写，各报 ns/px——用来判断“固定开销 vs 逐像素”哪个才是天花板 |
| `shadow_mask_stats_probe.cpp` | **阴影遮罩可见性分布**：各 blur 档报 region 内“有差/微弱(Δ≤2)/明显(Δ≥16)/总墨量”占比——决定“砍层”或“加阈值”是否划算（实测环境层 60% 像素 Δ≤2，即大半看不见） |
| `shadow_span_probe.cpp` | **遮罩 region 内空白分布**：每行首/末非零位置与空行占比——决定“按行收紧跨度”的收益（实测跨度/非零≈1.00，行内几乎无空隙，只在高 blur 下有空行） |
| `window_shadow_scheme_probe.cpp` | **窗口外阴影方案对照**（这不是画布里的投影：“窗口”是 OS 窗口）：受控纯色背板下逐像素量窗外 1..14px 变暗剖面，比 `DwmExtendFrameIntoClientArea` / 关圆角 / 关系统描边 / `CS_DROPSHADOW` 六种组合。结论见 `DESIGN.md` §4.6.3：**基线 0.0，扩展窗框 19.8，客户区不变** |
| `window_shadow_style_probe.cpp` | **不可缩放窗口靠哪个标志才能拿阴影**：DWM 不认没有 `WS_THICKFRAME` 的 `WS_POPUP`（逐项 0.0），但认 `WS_THICKFRAME` + min==max 锁死。顺带验边缘命中仍为 `HTCLIENT`（真的拖不动） |
| `window_shadow_live_probe.cpp` | **成品验收**：找真实的霜天窗口 → 挪到纯色背板上 → 量窗外阴影剖面 + 上屏校验 + 窗内无系统描边。`--smallest` 在多个候选里取面积最小的（大窗口铺满屏时它没有“窗外”可量） |
| `present_layered_cost_probe.cpp` | **上屏通道成本**（评估“窗口圆角”时的底数）：同尺寸（本机 3533×1921）逐项量通道重排 / `BitBlt` / `UpdateLayeredWindow`。⚠ **第一版量具是错的**：`BitBlt` 只搬 1/16 面积却与 ULW 全量对比，得出被面积比污染的“2 倍”。本版固定同全量，并加 `1×1` 固定开销与 `BitBlt 内存→内存` 两项对照 |
| `dib_bitfields_probe.cpp` | **能不能让 GDI 自己重排通道**（`BI_BITFIELDS`）：通道校验（含不对称色）+ 真 `BitBlt` 计时。结论：通道正确但 `BitBlt` **14.4 ms vs 0.245 ms**（58 倍），GDI 内部逐像素重打包，此路不通 |
| `channel_swap_probe.cpp` | **通道重排四种写法对照**：均要求逐字节等价（不验就上会得到颜色异常）。结论：64 位 + ×8 展开 **6.07→2.97 ms（快 51%）**；逐字节下标反而更慢（阻止 SIMD shuffle）。⚠ 位运算变换必须**逐字节穷举校验**——本探针曾写错两次掩码 |
| `blit_cost_compare.cpp` | **真实 `blit()` 端到端对照**（重排 + 真 `BitBlt`）：6.56→3.48 ms（省 3.08 ms，47%）。只权重排段会高估收益，因为后面那趋 BitBlt 不跟着缩 |
| `scanline_edges_probe.cpp` | **扫描线边扫描量**：现状「按 ymin 排序 + 前缀游标」vs「活动边表」，逐行数边测试次数。结论：**收紧游标不划算**（对连续边只省 10%，全面 AET 还要每次动态分配） |
| `paint_hotspot_probe.cpp` | **采样剖析靶子**（本机无 `perf`，用 `gdb -p` 周期性 `interrupt` + `bt`）：无限循环跑「标脏→布局→清屏→整树绘制」，**不挂剖析器**以免计时污染 |
| `st_visual_check.py` | 视觉树与截图核对 |
| `st_project_check.py` | 独立工程结构检查 |
| `st_win_check.py` | Windows 后端专项检查 |
| `title_bar_probe.py` | **窗框无头探针**：`#titlebar` 类型/属性面/无窗口时动作**如实拒绝**（自动退出的 `--st-frames` 形态，不依赖 quit 路径） |
| `title_bar_win_check.py` | **窗框真窗口检查**：去装饰建窗（无 `WS_CAPTION`）、保留 `WS_THICKFRAME`、**客户区 == 窗口矩形**、最大化 == 工作区、三动作生效、`--decorations` 对照——用 Win32 API 读真实窗口矩形/样式（无需 X 服务器） |
| `gallery_titlebar_shot.py` | 窗框巡检卡取证截图（切到组件页 + 滚轮滑到卡片再截） |
| `gallery_frame_shot.py` | **示例换壳取证**：gallery 的 `WindowFrame` 几何自检（标题栏/品牌/三控件/内容槽）+ 整窗截图（应用自行退出，不依赖 quit 路径） |
| `st_gdb_probe.py` | 崩溃现场信息提取 |
| `st_win_input.py` | **真窗口按键注入库**（Windows）：三条注入通道（`PostMessage` / `keybd_event` / `SendInput`）按"要不要修饰键、要不要前台"选型，带 `ensure_foreground`。**为何不用 PowerShell 拼脚本**：每个按键起一个 PowerShell 会**抢走前台焦点**，按键送不到目标窗口（现象是"完全没反应"，极易误判）；本库用 `ctypes` 在进程内调 user32。配套纪律见 `CONVENTIONS.md` §7.7.1（通道选型）与 §7.7.2（量尺：别拿屏幕文本判读——PSReadLine 预测文本/IME 组合窗会污染读数） |
| `tui_test_double.py` | **TUI 测试替身**：发真 ESC 序列（`ESC[?1049h` 进备用屏 → 逐帧整屏重绘 → 读按键 → `ESC[?1049l` 退出），行为与 vim/htop 同款。**为何不直接用 vim**：CI/开发机不一定装了；而“独占模式”必须用真程序验（它才是备用屏的真实用法） |
| `terminal_render_probe.py` | **终端渲染场景探针**：基本输出 / 长输出滚动 / 滚轮回看 / 备用屏进出 / 光标 / 吞吐，逐项断言 + 截图留证。⚠ 跑前先确认**没有自己留下的前台程序**（如上一轮没退的 TUI）——否则读数全是错的 |
| `terminal_tui_probe.py` | **独占模式端到端**：驱动 `tui_test_double.py` 走完整生命周期（进备用屏 → 逐帧重绘 → 按键 → 反显样式 → 滚轮 → 退出 → 主屏恢复与 shell 可用） |
| `terminal_scroll_probe.py` | **回看滚动端到端（双向）**：造 80 行历史后量「上滚偏移增大 / 下滚偏移减小 / 两端停住 / 一格=3 行」。⚠ 判据必须用**属性面 `scroll`**（`偏移:总行数`）——`screen` 属性是**屏幕模型**、看不到回看叠加层；像素又会被**光标闪烁**污染（采样间隔成周期整数倍时还会被混叠骗过） |
| `terminal_scroll_reverse_verify.py` | **逆向验证（滚动方向）**：3 条回退（旧 `max(1, …)` / 方向取反）→ 期望红 → 恢复。内含一条实测教训：`delta=1` 时“向上”用例对某些错写法**天然无判别力**（`max(1,1*3)` 与正确值同为 3），故必须选**双向**判据 |
| `terminal_cursor_reverse_verify.py` | **逆向验证（光标）**：去掉 `request_animation`（闪烁冻住）/ 默认形状回退 `Block` / 宿主无条覆盖 —— 逐条回退期望红后恢复。**开跑前会先验基线全绿**（脏二进制会让结论反过来）。⚠ 与任何构建**不能并行**（见 CONVENTIONS §9.0③） |
| `st_shot_region.py` | 指定区域截图 |
| `check_docs.py` | **文档引用一致性检查**：扫全部文档/源码里的 `DESIGN.md §X` / `CONVENTIONS.md §X` 引用，确认目标章节真的存在；并核对若干“旧值已清零”与“新内容已到位”。改了章节号或文档结构后跑一下 |
| `agent_docs_gen.py` | **智能体文档树生成器**：从组件头/实现抽取构造签名、属性面（`property_names`）、动作面（`invoke_action`）、头注释小节与源码位置，生成 `docs/agent-docs/components/<族>/<组件>.md`。**只写生成层**（族页与 overview 是手写，本脚本不碰）。`--check` 只核对不写入（漂移则退出码 1；`tests/docs_agent_tree_test.cpp` 同时钉住组件全覆盖与页结构） |
| `agent_docs_normalize.py` | **文档树链接归一化 + 可解析性核对**：把 `../../x.md`、`basic/Text.md` 这类写法归一到“`shuangtian_doc` 真能解析”的形态（树内相对路径 / 相对框架根），并报告仍解析不了的引用（退出码 1）。归一化本身由解析器判定，不靠维护映射表 |
| `check_selfcontained.py` | **自包含体检（不消费 PCH）**：逐个编译头文件（§6.1）与翻译单元（§6.6）。`st build`/`st check`/`st test` 都自动 `-include st/pch.hpp`，PCH 里含整套常用标准库头——**这两条约定在日常构建里根本不被检查**，只在首次自举才炸（实测：`channel.hpp` 缺 `<functional>`/`<cstdint>`，三个命令全绿，`bootstrap.ps1` 报错）。包含根按组补齐（头/框架/stpm/测试/每个示例），避免假失败。前身是只做 IWYU 差集体检的脚本（只查 `.cpp`、包含根写死为无、从未被真跑——528 处全假阳），2026-10-16 已删（处置见 `docs/BACKLOG.md` 已完成段） |
| `font_cache_probe.cpp` | **字体缓存计数器的判别力验证**：热调用必须零新增读盘/解析，且命中数在涨（防假绿）。用来确认 `font_cache_stats()` 真能抓到“缓存没生效” |
| `font_stack_cost_probe.cpp` | **字体栈热调用成本分解**：平台层候选链枚举 / 文件存在性探测 / 完整 `system_default()` 各一段，取**最小值**（均值会被一次杀毒扫描带偏）。曾用来把“热调用 44 ms”定位到 `load_face` |
| `font_face_index_cost_probe.cpp` | **逐 (字体, face_index) 的 `FontFace::load` 耗时**：定位「失败不进缓存 × 盲试 face 下标」——越界那次也要读完全文件才报 `NotFound`，且每次调用重付 |
| `pty_stop_probe.cpp` | **PTY 中止时机探针**：发 `Ctrl+C` 前后逐轮报状态（回显/标记/提示符数/屏幕字节数）。关键发现：命令未真正跑起来时中断会被**吞掉**，且**再发一次 15 ms 就恢复**（⇒ 是测试时序问题，不是会话僵住）。带 `settle_ms`/`early_stop` 旋钮做对照实验 |
| `pty_timeline.py` | **竞态窗口量尺（主判据）**：逐轮采样 `t_marker`（标记字节从 pty 读到）与 `t_fg`（前台进程组易主），报两者**差值的符号**。正 = 标记先出、终端交接在后 ⇒ 这中间的 `Ctrl+C` 会被 bash 收下并丢弃（窗口存在）；负 = 交接早于标记 ⇒ 窗口不存在。实测旧写法 `echo …; sleep 60` **+569…+2277 µs**、新写法 `/bin/sh -c "…; exec sleep 60"` **−1845…−1196 µs**。**它不受 CPU 负载扰动**（负载会同时拖慢两侧、相对时序不变），因此比红率硬：96 路空转加压跑 60 轮仍 0/60 红，而本脚本单跑就能给出正负号。用法：`python3 tools/pty_timeline.py [每形态轮数]` |
| `pty_form_probe.cpp` | **三臂形态对照探针**：P（只等命令行回显）/ A（等 bash 内建 `echo` 打的标记）/ B（整条一个前台作业，`sh -c '…; exec sleep 60'`）——**逐轮轮转**三臂（避免“先跑的那臂恰好赶上别人的构建”变成系统性偏差），各报红率 / 绿轮耗时 / 负载。P 臂是**灵敏度正对照**：P 零红就说明机器太闲、本实验无效，必须加压重跑。用法：`st build pty_form_probe --profile dev` 后 `build/dev/bin/pty_form_probe [每臂轮数] [P\|A\|B\|all]`（需先在 `st.pkg` 的 `targets` 里按 `pty_stop_probe` 同款加一条） |
| `pty_stop_ab.py` | **失败形态分类器**：把 `pty_stop_probe` 的逐轮输出归成两类——「等得不够久」（`back_to_prompt` 晚）vs「`Ctrl+C` 被整条吞掉」（失败轮里再发一次 3 s 内恢复，说明是测试时序而非会话僵住），并报红轮里「after-stop 可见也判绿」的**弱判据**轮次与起止负载。用法：`python3 tools/pty_stop_ab.py <轮数> [--label 名字]`（探针路径经 `PTY_PROBE` 覆盖，默认 `build/dev/bin/pty_stop_probe`） |
| `pty_form_reverse_verify.py` | **逆向验证（pty 前置形态）**：把 `tests/ui_terminal_pty_test.cpp` 的 `long_cmd` 回退成**结构等价、窗口固定放大到 300 ms** 的旧形态（`echo MARK; sh -c 'trap "" INT; sleep 0.3; exec sleep 60'`），要求旧形态**真的变红**、新形态零红。默认用放大器而不用裸旧写法：裸写法窗口只有 1–2 ms，**低负载下 20 轮零红**，拿它当判据会把“复现不出”误读成“旧写法没问题”（`--raw` 仅作对照、不作判据）。**它自己会判「旧形态零红 ⇒ 本环境没有判别力，不要当结论」**。负载生成器只吃 CPU、不碰构建目录，每个 burner 由 `timeout` 把守 + 整段 `try/finally`（早退也不留孤儿空转进程）。用法：`python3 tools/pty_form_reverse_verify.py [每形态轮数] [--raw] [--load N]` |
| `gen_text_ab.py` | **文字 A/B 对照的单一真源**：生成两侧的 HTML / C++ 行表 / JSON 元数据（字符集页 + 字号阶梯页）。三份表手工维护必然漂移，而漂移出来的错位会被读成"渲染差异" |
| `text_ab_shot.mjs` | **浏览器侧参照截图**（真窗口 headed + Xvfb，非 headless）+ 导出逐行**实际字体归属**（CDP）与 DOM 像素框。字体不同源时量到的是字体差异——`text_ab_diff.py` 会据此直接报错 |
| `text_ab_diff.py` | **逐带 A/B 量化**：两侧各自按行投影切带、按序配对（两侧基线口径不同源，@15px/1.5 差 7.8 物理像素），逐通道覆盖率投影。报墨量/实心/过渡三个比值 + 带高带宽比 |
| `text_ab_sheet.py` | **人眼对照图**：上=霜天、下=浏览器，逐行配对、最近邻放大（不插值，避免伪造锐度） |
| `text_ab_families_page.html` + `text_ab_families_probe.cpp` | **分族页**：同一字族单独成行、只变字号（对照页把三族混在混排串里，测出的差异**无法归因**——曾因此得出方向相反的结论） |
| `text_ab_allglyphs_page.html` + `text_ab_allglyphs_probe.cpp` | **全量字母数字页**（62 字符 × 10/11/12/13px，一行一字）：小字号逐字形核对。实测结论：字形盒宽/高比**全部 1.000**；数字类墨量比稳定 0.88~0.92（四个字号一致），字母 0.94~0.96 |
| `text_ab_string_page.html` + `text_ab_string_probe.cpp` | **排布对照页**：同一批 62 字符**拼成一串**（四个字号各一行），用来对账"孤立字形 / 串内字形"的量法差异。实测两者总墨比差 ≤0.7% ⇒ **排布不是变量**，此前把某次 0.92 vs 0.96 的差归给它属于误判 |
| `ink_phase_probe.cpp` | **起点相位**对墨量的影响：同一字形把起点从 .0 扫到 .9，墨量和恒为常数（笔位取整到整数像素）⇒ 排除了"串内相位不同"这个机制 |
| `text_ab_han_page.html` + `text_ab_han_probe.cpp` | **汉字专项**（一行一字）：25 字 × 7 字号，含简单→极复杂笔形。实测汉字 10~20px 稳定偏轻 5~7%，复杂字比简单字更轻 |
| `text_ab_ce_page.html` + `text_ab_ce_probe.cpp` | **单字 × 12 字号**（默认「测/试/霜/一」）：查某个具体字的逐字号表现。⚠ 单字形的"实心比"不可用（满黑像素只有几十个） |
| `text_ab_sheet_all.py` | **多页拼总图**：每页各侧独立切带、按序配对，逐行贴"上=霜天/下=浏览器"。不能各页截图直接拼（两侧基线口径不同会错行） |
| `freetype_hint_ceiling.py` | **提示上限量具**：FreeType 侧渲染（`ft-hint-on/off.png`）+ 逐字形墨量对账。⚠ 必须与待测**同模式**（灰度 vs LCD 差 5%） |
| `ink_phase_probe.cpp` | **起点相位**：同一字形起点扫 .0~.9，墨量和恒定 ⇒ 排除"串内相位不同"这个机制 |
| `text_ab_luminance.py` | **朴素亮度口径**：把"覆盖更多"与"压得更黑"分开（共享墨迹掩码下的面积比 × 每墨像素暗度比）。⚠ 它与覆盖率口径在尾部不一致（外缘像素），**不要拿它单独定方向** |
| `text_ab_sweep.py` | **档位扫描**：同一套口径跑各候选档（fit/gamma/滤波/加墨），输出三类字的墨量/实心/过渡比 |
| `freetype_ink_decompose.cpp` | **机制拆解**：2×2（CFF hint 与 stem darkening 各开/关）逐字形对账，回答"差距来自哪个机制" |
| `glyph_outline_compare.cpp` | **轮廓几何对照**：霜天 CFF/TTF 解释器 vs FreeType，比填充面积/周长/包围盒（实测 1.0000）。默认查汉字+拉丁，`--cp 0x30 0x31` 可指定码点 |
| `freetype_ink_decompose.cpp` | **机制拆解**：2×2（hinting × stem darkening）逐字形对账，回答"差距来自哪个机制"。`--font/--face/--cp` 可切字体与字形——**这一条是区分 CFF 与 TrueType 的关键**：CFF 上 hint 贡献 1.06~1.08、加墨 1.06~1.09；TrueType 上加墨 1.000、**指令 1.055~1.075** |
| `stems_probe.cpp` | **hints 验收入口**：逐字形报字体自带提示数、接上轮廓点数、参与拟合数 |
| `stem_darkening_probe.cpp` | **加墨曲线测量台**：FreeType 侧逐样本开/关加墨的墨量比（确认 `darkening-parameters` 的实际效果） |
| `visual_assert_e2e.py` | **视觉断言原语端到端**：真实应用上验证 `capture.hash`（稳定性/区域敏感）与 `visual.diff`（写基线/同帧零差异/改动检出/tolerance/错误码） |
| `events_e2e.py` | **事件流端到端**：验证订阅后 `ui.changed` 携带 changed 清单（set/invoke/input.text 三路）且 version 递增 |
| `split_view_e2e.py` | **SplitView 端到端**：真实应用上验证初始比例/拖拽改比例/越界夹取/动作面/截图留证 |
| `input_action_e2e.py` | **Input 动作面端到端**：`invoke submit`（不经键盘 Enter）/ `clear` / 未知动作拒绝 |
| `gallery_declarative_e2e.py` | **gallery 声明式页端到端**（`mount_into` 子树挂载路径）：进页 → 声明式元素在树上 → 状态驱动回显 → 列表增项（key 对齐：既有项 id 不变）→ 条件内容裁剪与重新进场 → 截图 |
| `frame_breakdown.py` | **帧分解量尺**（layout/paint/present + p50/p95）：同机同参跨后端/尺寸对照。⚠ 它量的是**按需帧**（gallery 只画 5~7 帧就静止）——只适合看静态开销；反映动画/拖动压力要用 `--bench N`（连续强制全量重绘） |
| `x11_present_probe.cpp` | **X11 上屏路径对照探针**：`XPutImage`（走 socket）vs `XShmPutImage`（共享内存）× 整屏/局部 × 是否每帧 `XSync`，各自报「客户端提交」与「端到端稳态吞吐」。**自带 Xlib 最小 ABI（不链 -lX11、不装 X11 头）**——正是框架“系统能力一律运行时 dlopen”的同一姿态。它量出了“上屏占整帧 27%”与本轮改造的收益上限（见 `DESIGN.md` §4.6.2） |
| `present_reverse_verify.py` | **逆向验证（上屏区域换算）**：4 条回退（丢掉不透明标记 / 向内取整 / 空区当成空 / 去掉夹取）→ 期望红 → 恢复。内含三条**写这类脚本必踩的坑**：判“编译成功”不能用退出码（`st test` 有失败用例时也非 0）、输出带 ANSI 颜色码（不剥掉则恒报全绿）、档位必须编译与运行一致（`st test` 默认 debug）；另有一条“回退测例下修复与缺陷行为相同 ⇒ 假绿”的实例（见 `docs/PITFALLS.md` 场景 15） |

## 探针统一外壳（`st/probe/probe.hpp`）

诊断探针**不再各写各的 main**。外壳把五件事收成一处（测量逻辑一行不动）：

| 维度 | 统一后 |
|---|---|
| 入口 | `auto main(int argc, char** argv) -> int` + `options::from(argc, argv)` |
| 参数 | `options`：具名取值 + 越界安全；`--st-help` / `--json` 自动支持 |
| 结论 | `result` + `check`：一个探针可报多条，便于定位是哪一条不过 |
| 退出码 | `0` 合格 / `1` 不合格 / `77` 条件不具备（跳过）/ `2` 参数错 |
| 帮助 | `--st-help` 由 `spec` 生成，取代手写用法段落 |

**关键口径：`skip` 不是 `ok`。** 探针经常“条件不具备”（缺字体、非真窗口）。
把这种情形报成退出码 0，会让 CI 把「本机没字体」当成「量规合格」——正是本仓反复出现的假绿形态。
故 `skip` 专用退出码 `77`，让「没测」与「测过」可分开统计。

**为什么不用宏**：CONVENTIONS §2 的 R7 把函数式宏列为硬红线。入口是一行**普通函数定义**，
没有隐藏控制流，调试器能正常断进去。

### 守门：`check_probes.py`

`tools/` 的 86 个探针过去**不在任何质量门禁之内**（`check_selfcontained.py` 只扫
`include/ src/ tools/stpm/ tests/ apps/`）。本脚本把三类失效变成可见：

```
py -3 tools/check_probes.py            # 全量报告
py -3 tools/check_probes.py --strict   # 有 fail 即退 1（供提交前/CI 用）
```

### 探针的分类与「为何不全删」

2026-11-22 有人提议“把过期探针清掉”——**量完发现前提就是错的**，记在这里以免重犯。

`tools/` 下 305 个 `.cpp`，按**引用去处**分类：

| 类别 | 数量 | 判据 | 处置 |
|---|---:|---|---|
| A 进构建 | 221 | `st.pkg` 有登记 | 留 |
| B 文档证据 | 75 | 被 `.md` 引用（“这个结论是这么测出来的”） | **必须留** |
| C 脚本使用 | 1 | 被 `.py`/`.sh` 调用来产数据 | 留 |
| D 探针互引 | 0 | 被其他 `.cpp` 引用 | —— |
| E 无人引用 | **8** | 三类引用全空 | 逐个人工看（下面） |

**关键教训：一个 `.cpp` 没登记进 `st.pkg` ≠ 它是垃圾。**
B 类那 75 个是**取证档案**：`DESIGN.md` / `docs/PITFALLS.md` 引用它们作为
实测结论的出处。删掉不会报错（因为它们不进构建），但会让“这个数字哪来的”永久失效。

**健康度实测**（给全 `-I`、`-fsyntax-only`）：

| | 数量 |
|---|---:|
| 能编过（活档案） | **268 / 305（88%）** |
| 缺平台头（X11/Wayland/FreeType，本机不适用） | 7 |
| 真编不过（依赖已删改的 API） | 30 |

那 30 个已统一加上 `⚠ 已失效` 注释头（不改任何代码），说明失效原因与
“当历史档案读”的口径，**没删**。原因分布：

| 失效原因 | 个数 |
|---|---:|
| `Lighting::rim` 已删除 | 11 |
| `Lighting::env_strength` / `env_sky` 已删除 | 4 |
| 数据文件（`.inc`）已移除 | 3 |
| 私头 `rasterize_internal.hpp` 已移除 | 2 |
| `apps/*` 内部头已移除 | 2 |
| 其余（签名变更、`SceneObjectSpec::rotate` 改名、缺 `<algorithm>` 等） | 8 |

E 类那 8 个我们**也没删**——逐个读了文件头，每一个都记着具体的实测：

| 文件 | 它记录的事实 |
|---|---|
| `cng_sha256_probe.cpp` | CNG（BCrypt，走 SHA-NI）对比框架自实现 267MB/s 的速度差 |
| `content_hash_bench.cpp` | 新哈希与旧 FNV-1a 在同一份 259MB 上的对比 |
| `unicode_path_probe.cpp` | 中文标点目录下 `fopen` 失败——**fs 层窄字符路径的根因** |
| `dw_ab_vscode_ref.cpp` | VS Code（Chromium/DWrite）的字体渲染参数，扫 AA×gamma×对比度 |
| `window_shadow_edge_cases_probe.cpp` | 非可缩放窗口 / 最大化后的 DWM 阴影边界 |
| `bpy_script_mark_probe.cpp` | 用脚本自插 MARK 定位崩溃点（比 bisect 可靠） |
| `materialize_roundtrip.cpp` | materialize_server 端到端耗时 |
| `startup_candidates_probe.cpp` | 三个“简单高收益”启动优化候选的真实成本 |

它们“无人引用”只是因为结论已写进文档、但文档里没回链到源文件。
**代价是 32 KB，删掉的代价是永久丢失取证路径。**

若将来真要清，判据应该是“这条结论已不可用/已被推翻”，而不是“没进构建”。


三态判据（与 `st::probe::status` 同源）：

- **fail**：确定的缺陷（清单漂移、裸读 `argv[i]`、有判据却无失败退出码）
- **warn**：可接受但应改进（性能基准无判据；**平台依赖**探针本机不编——那类要求入清单会把「缺库」变成常态红灯）
- **ok**：已接外壳且可构建

**平台依赖靠源码里的实际 `#include` 判，不靠文件名猜**：猜错的两种后果（把真缺陷藏起、
把正常探针报红）都会让人学会不看红灯。

### 批量改造：`harness_probes.py`

```
py -3 tools/harness_probes.py --dry-run     # 只报会改什么
py -3 tools/harness_probes.py --apply       # 全部可机械改造的
```

它只改**外壳**（入口签名、`--st-help`/`--json`、条件不具备→skip、结尾交退出码），
**不改任何测量语句与阈值**——“合格线”需要人读注释决定，脚本猜错会静默改变量规含义。
所以改造后 `spec.criterion` 留空，由人补。
