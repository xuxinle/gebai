#pragma once

/// 设计系统（`DESIGN.md` §5）：token 表 + 亮/暗主题。
/// 霜天意象——冷冽清晨：中性色偏冷，品牌色冰蓝，辅以青色点缀。

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/color.hpp"
#include "st/ui/style/style.hpp"

namespace st::ui {

/// 颜色 token（亮/暗各一套）。
///
/// ## 亚克力口径（默认主题）
///
/// 默认调色板是**黑色亚克力 / 白色亚克力**（与歌白同名主题同源）：近中性而略偏冷的
/// 半透明层叠，层次靠**表面阶梯 + 描边 + 内高光**表达，而不是靠高饱和品牌色。
/// 三条因此而来的约定，改 token 时不要破坏：
///
/// 1. **描边与交互态是半透明的**（`border*`/`surface_hover`/`surface_pressed`/`highlight`）。
///    亚克力的描边是「叠在任意底色上的一道白光/黑光」，而不是一个固定灰值——
///    固定灰值在 `bg` 与 `surface` 上会显出两种强度，这也是浅色主题里
///    「同一个 `border` 在卡片上清楚、在页底上糊掉」的根因。
///    测量这类 token 时必须先**合成到底色**（`ui_theme_test.cpp` 的 `composite`）。
/// 2. **表面阶梯必须逐级可辨**：`bg` → `surface` → `surface_alt`/`surface_raised` 相邻
///    对比度差要够（否则「同色系」退化成「一片同色」）。
/// 3. **`surface_sunken` 在两个模式下都更暗**（凹槽/输入底/代码底）：
///    语义是「凹进去」，不随亮暗反转。
///
/// ## 从歌白 CSS 移植主题时的第四条（2026-11-12 实测）
///
/// 歌白的层次感有一半是**毛玻璃（`backdrop-filter`）补出来的**，所以它的
/// `--bg-elev` 与 `--bg-elev-2` 可以只差 1.01~1.06。霜天的毛玻璃**只给弹层开**
/// （常驻面板要逐帧重算，全窗档实测 52~60ms = 3 倍帧预算，见
/// `tests/raster_blur_cost_test.cpp`），因此：
///
/// 4. **移植时不能照搬歌白的相邻色值**：`surface`/`surface_alt` 必须显式拉到 ≥1.08、
///    `surface`/`surface_sunken` ≥1.10。否则侧栏与内容区在实机上糊成一片
///    （实测修正前：8/8 套移植主题都不达标）。`text_faint` 同样不能照搬——
///    歌白的小字可以更淡（有背板模糊托底），霜天要满足对四个底色 ≥4.0。
///    回归：`ui_builtin_themes_test.cpp` 的 `builtin_themes_meet_contrast_floor`。
///    色相与主色（含「红底白字」这类风格选择）**照搬即可**，不是这里要改的。
struct Palette {
  math::Color bg{};
  math::Color surface{};
  math::Color surface_alt{};
  math::Color surface_sunken{};
  /// 抬升面：弹出层 / 菜单 / 对话框 / Toast 的底色，比 `surface` 再亮一档。
  /// 浅色下与 `surface` 同为白系（抬升靠阴影表达），深色下必须**比 `surface` 亮**。
  math::Color surface_raised{};
  math::Color border{};
  math::Color border_strong{};
  /// **代码缩进参考线**专用色。
  ///
  /// 为何不复用 `border_strong`：那个色位是给**控件边界**用的（半透明黑/白，
  /// 不透明度 ~19%），叠在代码底上几乎看不见——而参考线“看不见就等于没有”，
  /// 但它又必须比正文淡（否则抢过字符）。两边的强度区间不重叠，必须单开一档。
  math::Color indent_guide{};
  /// **滚动条滑块**（静默档）。悬浮/拖动时由组件提升 alpha。
  ///
  /// 为何单开一档而不复用 `text_muted`：后者是「弱文字色」，与背景的对比度
  /// 要求 ≥4.5:1；而滚动条是**装饰性指示**，用它会过重、扮戏。
  /// IDEA 的滚动条是 `0x33737373` 这种低不透明度専用色，强度区间不重叠。
  math::Color scrollbar_thumb{};
  /// 滚动条**轨道底**（仅悬浮/拖动时显形）。
  math::Color scrollbar_track{};
  /// 更弱的分隔线（列表行 / 区段之间）：比 `border` 再淡一档，用于「同组内」的细分。
  math::Color border_subtle{};
  math::Color text{};
  math::Color text_muted{};
  math::Color text_faint{};
  math::Color primary{};
  math::Color primary_hover{};
  math::Color primary_active{};
  /// 通用交互态（不依赖主色）：任意可交互表面悬浮/按下时的背景与描边。
  /// 与 `primary_*` 分开：主色是"品牌色按钮"的语气，这两个是"中性表面"的语气。
  math::Color surface_hover{};
  math::Color surface_pressed{};
  math::Color border_hover{};
  /// 悬浮外发光（"特效"）：一圈低不透明度的强调色，用于卡片/列表项的聚焦提示。
  math::Color glow{};
  /// **弹层/卡片的柔和辉光**（亚克力「极光」类主题的氛围层）：
  /// 在阴影**之外**再画一圈大半径、低不透明度的彩色晕。
  ///
  /// 与 `glow` 的分工：`glow` 是**交互态**（悬浮时那圈窄光，见 `element.cpp`）；
  /// `shadow_glow` 是**静态氛围**，用在 `paint_raised_surface`（弹层）与可选的卡片上。
  /// 歌白用 `--shadow-glow: 0 0 24px …` 表达的就是它。
  /// 透明（alpha=0）= 不画（绝大多数主题如此，零开销）。
  math::Color shadow_glow{};
  /// **顶部内高光**（亚克力的"玻璃边缘"）：抬升面顶端一道极弱亮线。
  /// 由 `Style::top_highlight` 消费（`Element::paint_box` 统一绘制），
  /// 在圆角内裁剪后只画顶边那一条——这才有"一块玻璃"而不是"一个色块"的观感。
  math::Color highlight{};
  math::Color primary_soft{};
  math::Color on_primary{};
  math::Color accent{};
  math::Color accent_soft{};
  math::Color success{};
  math::Color warning{};
  math::Color danger{};
  math::Color focus_ring{};
  math::Color overlay{};
  math::Color shadow{};
  math::Color selection{};
  math::Color code_bg{};
  math::Color code_border{};
};

/// 语法高亮色板（代码编辑器与代码块共用；token 类别 → 颜色）。
///
/// 独立于通用 `Palette`：编辑器配色是**高辨识度优先**（关键字/字符串/注释/数字彼此可区分），
/// 与界面语义色（primary/danger）诉求不同——分开后换主题只需替换这一组。
struct SyntaxPalette {
  math::Color plain{};
  math::Color keyword{};
  math::Color type{};
  math::Color string{};
  math::Color number{};
  math::Color comment{};
  math::Color function{};
  math::Color operator_{};
  math::Color punctuation{};
  math::Color preprocessor{};
  math::Color builtin{};
  math::Color attribute{};
  math::Color key{};
  math::Color tag{};
  /// **语言自指关键字**（`this` / `self`）——对应 VSCode 的 `variable.language.this`。
  ///
  /// 为何单开一档：暗色下它（`#79C0FF`）比关键字与常量（`#569CD6`）亮一档，
  /// 共用一个色位就永远对齐不了 VSCode。透明（alpha=0）= 退回 `builtin`（兼容旧主题）。
  math::Color self{};
  math::Color inserted{};   ///< Diff 新增行
  math::Color deleted{};    ///< Diff 删除行
  /// Diff **修改行**（两侧都有、内容不同）。
  ///
  /// 为何要单独一档（IDEA `DiffColors.DIFF_MODIFIED` 也是三个色位）：
  /// "改了一行"与"新增一行"在阅读时的含义完全不同——前者要对照着看两侧，
  /// 后者只看一侧。共用一个色会让"哪个是改的、哪个是加的"分辨不出来。
  math::Color modified{};
  /// Diff 行**背景色**（低不透明度填充，压在代码之下）。
  ///
  /// 与上面的 `inserted`/`deleted`/`modified` 分工：那三个是**文字色**
  ///（语法高亮用，GitHub 配色），这三个是**行底色**。混用会得到一个
  /// "字和底一样艳"的刺眼结果——IDEA 也是分成两组色位。
  /// 新增行底色（**绿色**）。IDEA 的 `DIFF_INSERTED`。
  math::Color diff_inserted_bg{};
  /// 修改行底色（**介于黄绿之间的淡色**）。IDEA 的 `DIFF_MODIFIED`。
  math::Color diff_modified_bg{};
  /// 删除行底色（**灰色**，不是红色）。
  ///
  /// 这一条是照 IDEA 实图定的：左边（旧文件）多出来的行铺的是**中性灰**，
  /// 右边（新文件）多出来的行才是**绿色**。用红色表达"删除"是 git 网页端的习惯，
  /// IDEA 的并排视图不用——它的语义是"这一行在对面没有对应"，中性灰更合适
  /// （红会把注意力全拉到旧文件上，而用户的关注点通常在新文件）。
  math::Color diff_deleted_bg{};
  math::Color line_number{};
  math::Color current_line{};      ///< 当前行底色（半透明）
  math::Color selection{};
  math::Color cursor{};
  math::Color matching_bracket{};  ///< 括号配对高亮
  /// **嵌套括号的彩虹配色**（VSCode 的 bracket pair colorization）。
  ///
  /// 按嵌套深度取色：`bracket_level(depth)` 返回第 `depth % 6` 个。
  ///
  /// ## 为何要分层
  ///
  /// 多级嵌套的括如果全用 `punctuation` 一个色，`f(g(h(x)))` 在视觉上是一团
  /// 平线，看不出哪对括对应哪对。分层上色是唯一能把**结构**读出来的手段
  /// （所以主流编辑器默认开它）。
  ///
  /// ## 为何是 6 个独立字段而不是 `std::array`
  ///
  /// 主题的 token 表（`kSyntaxTokens`）是「名字 → **成员指针**」的映射，
  /// `std::array` 成员取不到单个元素的成员指针。拆成 6 个字段才能让它们
  /// 与其它颜色一样从 XML/DSL 配置、一样进「主题色位清单」的契约。
  math::Color bracket1{};
  math::Color bracket2{};
  math::Color bracket3{};
  math::Color bracket4{};
  math::Color bracket5{};
  math::Color bracket6{};
  math::Color find_highlight{};    ///< 查找命中底色（全部匹配）
  math::Color find_active{};       ///< 查找当前命中（更强）
  /// **查找当前命中的描边**（VSCode 的 `editor.findMatchBorder`）。
  ///
  /// 为何需要它：`find_highlight` / `find_active` 都是**低不透明度底色**
  ///（2026 主题里分别是 10% / 25% 的蓝），在代码底上只有 1.2~1.5:1——
  /// “当前命中是哪一个”靠底色分不出来。VSCode 的做法是给当前命中补一圈
  /// 不透明描边（`editor.findMatchBorder`），本组件照它做。
  /// 透明（alpha=0）= 不画描边（兼容只写底色的自定义主题）。
  math::Color find_active_border{};
  /// **缩进参考线**（括号配对引导线，等价 VSCode 的 bracket pair guides）。
  ///
  /// 为何不复用 `Palette::indent_guide`：那个色位的服务对象是**通用**代码块底
  ///（Markdown 代码块等），而编辑器还要再画一层**活动块**（当前光标所在的块）
  ///——两档强度必须成对给出，单独一档做不出“当前块更亮”。
  math::Color indent_guide{};
  /// 活动块（光标所在括号对）的参考线：比 `indent_guide` 明显一档。
  math::Color indent_guide_active{};
};

/// 尺度 token（间距/圆角/字号/动效）。
///
/// 间距阶梯是 **4px 栅格**：`4 / 8 / 12 / 16 / 24 / 32`。
///
/// ## 为何不补 6 与 10（曾经想补，想清楚后否了）
///
/// 审计发现 gallery 里 `gap = 6` 出现 5 次、`gap = 10` 多处。直觉是“补两个半档令牌”，
/// 但那是**把症状当需求**：
///
/// - 6 与 10 **不在 4px 栅格上**。补进去之后，界面里就会出现“4/6/8/10/12…”
///   六个相邻档位，彼此只差 2px——而 2px 的间距差在视觉上**读不出来**，
///   于是“用哪一档”就成了抛硬币。栅格的价值恰恰来自**少数几档、拉得开**。
/// - 真正该问的是“为什么这里需要 6”：多数场景是**父级 padding 与子级 gap 重叠**
///   （父 padding 8 + 子 gap 6 看起来像 14，于是有人把它调成 8+6 凑效果）。
///   正确解法是统一用栅格内的值组合（如 8+8=16 或 4+8=12），而不是新增半档。
///
/// 所以保持六档不变；gallery 里的 6/10 属于**示例可以自由表达**的部分，
/// 不提升为框架令牌。
struct Metrics {
  float space_xs{4.0f};
  float space_sm{8.0f};
  float space_md{12.0f};
  float space_lg{16.0f};
  float space_xl{24.0f};
  float space_2xl{32.0f};

  /// 悬浮特效参数（单位：逻辑像素 / 秒）。
  float hover_lift{1.5f};         ///< 上浮距离（卡片/按钮的"抬起"感）
  float hover_glow_width{3.0f};   ///< 外发光宽度
  /// 悬浮过渡时长（0 = 立即，不做动画）。
  ///
  /// 0.12 → **0.07**（用户 2026-10-22：“菜单栏和活动栏的悬浮响应太慢”）：
  /// 悬停反馈是**跟手性**优先的交互，不是装饰动画。实测 0.12s 在快速
  /// 横向划过菜单/活动栏时，看到的是“一格一格追上鼠标”的滞后感；
  /// 0.07s 仍在“有过渡”的感知阈值内（低于 ~0.05s 会被读成硬切），
  /// 但已足够跟得上指针。
  double hover_duration{0.07};
  float press_sink{1.0f};         ///< 按下下沉距离（与 lift 形成"按下"的手感）

  float radius_sm{6.0f};
  float radius_md{10.0f};
  float radius_lg{14.0f};
  float radius_xl{20.0f};
  float radius_pill{999.0f};

  /// **最小档**（版本号/导航分组名/最次要的标注）。
  ///
  /// 为何需要它：中文界面里这类文字实测会用到 11px（gallery 里 26 个节点）。
  /// 阶梯最小档曾是 13，于是这些地方只能写 `set_font_size(11.0f)` 字面量——
  /// 而字面量一经散开，排版节奏就碎了（实测 49/150 个节点在用阶梯外字号）。
  float font_2xs{11.0f};
  float font_xs{12.0f};
  float font_sm{14.0f};
  float font_base{15.0f};
  float font_lg{17.0f};
  float font_xl{20.0f};
  float font_2xl{26.0f};
  float font_3xl{34.0f};

  float line_height_body{1.45f};
  float line_height_heading{1.25f};

  float control_height{34.0f};
  float control_height_sm{28.0f};
  float control_height_lg{40.0f};
  float border_width{1.0f};
  float focus_width{2.0f};

  /// **滚轮一档位移**（逻辑 px/格，正向 = 内容向上滚动 = 看更下面）。
  ///
  /// 为何进 Metrics 而不是各组件自己写常量：滚动手感是**全局一致**的体验量——
  /// 各组件各定一个，新组件忘了乘就回到「一格 1px」（实测：MarkdownView 漏乘
  /// 后滚一屏要百格，用户报「滚动太慢」；而 CodeEditor/补全弹层/文件对话框都是
  /// `wheel_delta * 48`）。统一成 token 后新组件从主题取，lint 层面也有了单一
  /// 引用点；主题可整体调节（如高分辨率屏加大步长）。
  float wheel_step{48.0f};

  /// **图标盒径**（逻辑 px，三档，随控件尺寸走）。
  ///
  /// 为何是独立令牌而不是「按字号推」：图标是**图形**，它的大小由控件的视觉重量
  /// 决定，与文字度量不是一回事。从字号推（旧实现 `font_size + 2`）会把纯图标
  /// 按钮的图标锁在字号阶梯上——而那类按钮的盒子（如活动栏 44×36）比字号阶梯
  /// 宽得多，图标于是缩在中间一小块。实测：旧口径下活动栏图标墨迹仅占按钮宽
  /// 40%、高 20%，而同类产品的图标占宽 60% 量级。
  ///
  /// 与 `font_*` 同样**不随 `scale_fonts` 缩放**：图标是控件级尺寸，跟着字号
  /// 放大会与控件高度脱节（`control_height*` 也不缩放，同一道理）。
  float icon_size_sm{20.0f};
  float icon_size{22.0f};
  float icon_size_lg{26.0f};

  float motion_fast{120.0f};
  float motion_normal{180.0f};
  float motion_slow{260.0f};

  /// **缓动曲线的形状参数**（`motion_ease_out_power` 是三次曲线的次数）。
  ///
  /// ## 为何需要它（此前曲线是各组件里写死的）
  ///
  /// 实测：`motion_*` 只管**时长**，曲线则分别写在 `toggle.cpp` 与 `tabs.cpp`
  /// 各自的圆函数里（都是 `1-(1-t)³`）。后果有两个：
  ///
  /// ① **换不掉**：想要“更沉一点”就得改所有组件；而时长与曲线是**两个独立旋钮**——
  ///    同样 180ms，线性的手感是“机械跳过去”，缓出的是“滑过去”，
  ///    而缓出再慢一点又会变成“拖泥带水”——三种观感的时长完全可以相同。
  /// ② **会漂**：两份实现只要有一处被调成 `²` 或 `⁴`，两个控件的节奏就不一样了。
  ///
  /// ## 取值与手感（`power` 是 `1-(1-t)^power` 的指数）
  ///
  /// | power | 手感 |
  /// |---|---|
  /// | 2 | 收得早，尾部有拖沓感（小控件会显得“糯”）|
  /// | **3（默认）** | 起步快、收尾干净——开关/标签页这类 120~180ms 的短动效的标准手感 |
  /// | 4~5 | 冲得更猛、尾部更长（适合位移较大的变换，如抽屉/弹层）|
  ///
  /// 长动效（`motion_slow` 以上）用 3 会显得“冲后长时间爬”，那时宜配 4。
  /// 但当前所有动效都在 260ms 以内，所以主题层给一个全局值就够；
  /// 档位差异的必要性尚未出现（不预先加）。
  float motion_ease_out_power{3.0f};

  /// **整条字号阶梯统一放大/缩小**（默认 1.0 = 不动）。
  ///
  /// 为什么是"整条阶梯"而不是单档：字号之间是**相对关系**（正文 vs 次要 vs 标题），
  /// 只动一档会把层次拉平（例如 sm 与 base 都是 14 就分不出主次）。
  /// 缩放作用在 `font_*` 上，**间距/控件高度不动**——它们有自己的视觉基准，
  /// 跟着字号一起放大只会让界面变松散。
  ///
  /// 调用时机：构造主题之后、组件 `apply_theme` 之前（见 `scale_fonts`）。
  float font_scale{1.0f};

  /// **阴影强度档位**（1.0 = 默认；`shadow_sm/md/lg` 依次乘上）。
  ///
  /// 为什么是旋钮而不是写死的数：亚克力的"浮起"全靠阴影，而**浅底与深底对同一道
  /// 阴影的感知差好几倍**（深底几乎看不见、浅底一浓就显脏）。把强度与扩散拆成两个
  /// 可调量，自定义主题才不必改代码就能把投影调到合适——见 `shadow_*()`。
  float shadow_strength{1.0f};
  /// **阴影扩散档位**（1.0 = 默认；乘在两层模糊半径上）。调大可让投影更"散"而不更"黑"。
  float shadow_spread{1.0f};

  /// **凹槽内阴影**（输入框/代码块这类“压进去”的面）。
  ///
  /// 为何是令牌而不是组件里写死：内阴影的**浓度**必须跟主题走——
  /// 亮色主题里它是一道极淡的灰（`surface_sunken` 已经比周围深一档，暗部再重就脏），
  /// 暗色主题里需要稍强才能读出来（暗底上一切都很淡）。两模式各取各的 alpha。
  ///
  /// 实测（默认值）：暗色下输入框上内缘压暗约 8%，亮色下约 5%。
  math::Color sunken_shadow{0, 0, 0, 0};
  float sunken_shadow_blur{6.0f};

  /// **弹层毛玻璃的模糊半径**（逻辑 px；0 = 关闭，弹层退回实色底）。
  ///
  /// 它模糊的是**弹层背后已绘的内容**（`Surface::blur_region`），
  /// 与 CSS `backdrop-filter: blur()` 同口径；不是模糊弹层自身。
  ///
  /// 只给**弹层**（菜单/对话框/命令面板/气泡）开，不给侧栏与常驻面板：
  /// 弹层是静止、面积有限的，模糊代价可控；而常驻面板每帧模糊会把
  /// 局部重绘的收益吃掉（模糊成本与面积成正比）。
  ///
  /// 后端不支持时（`Surface::supports_blur` 为假）自动退回实色底，界面仍正确。
  float overlay_blur_radius{0.0f};
  /// **毛玻璃上叠的底色不透明度**（0 = 不画底，1 = 完全不透明，后者等于模糊白做）。
  ///
  /// 毛玻璃 = 模糊 + 半透明着色，两者必须同时存在：
  /// 只模糊不叠色 → 背后内容抢眼，弹层上的文字读不出来；
  /// 只叠色不模糊 → 就是实色底（模糊白做）。
  float overlay_blur_tint{0.72f};
  /// **玻璃元素的底色**（`fill`）：亮色下是白、暗色下是“淡白”。
  ///
  /// 为何不能两边都用纯白（实测）：暗色主题里白了 50 个亮度阶——气泡内 **73.7**
  /// vs 背景 **23.0**，看上去是一块发辉的灰纸，而不是玻璃。
  /// 暗色档给白但 **alpha 低**（与 `backdrop_tint` 一起控总量）：
  /// 玻璃在暗底上的“亮”应该来自**高光边**，而不是涂一层白膜。
  math::Color glass_fill{255, 255, 255, 255};
  /// 玻璃叠色不透明度（`Style::backdrop_tint`）的主题缺省档。
  ///
  /// 与 `glass_fill` 共同决定“亮不亮”：两者相乘才是最终的白膜厚度。
  /// 暗色档显著更低——否则亮底用的同一组参数会把暗色气泡抹成一块灰。
  float glass_tint{0.22f};
  /// **边缘高光的颜色**（`Style::top_highlight` 的主题缺省档）。
  ///
  /// 为何必须随主题（实测 2026-11-19，用户：“高光亮度和颜色要随主题背景”）：
  /// 高光原先在 `glass` 字符串里被硬编码为**纯白**（`255,255,255`）——
  /// 亮色主题下它只在接近饱和的卡底上提亮 5~12 个阶（勉强看得见），
  /// 而暗色主题下白得发假（暗底上应该是一道**弱冷光**，不是纯白线）。
  /// 彩底主题（cny/qinhan 等暗红/棕调）更是完全不搭。
  ///
  /// 语义：这是一枚**受光色**，不是纸白色——它应该偏“天光”（略冷）而不是中性白。
  math::Color glass_highlight{255, 255, 255, 255};
  /// 边缘高光的**不透明度倍率**（0~1；`Style::top_highlight.a` 再乘它）。
  ///
  /// 与 `glass_highlight` 分工：颜色管“什么色相的光”，本项管“多亮”。
  /// 暗色档给得更低——白线在暗底上的对比远高于亮底。
  float glass_highlight_strength{1.0f};
  /// **辉光强度**（`Palette::shadow_glow` 的倍率；0 = 关）。
  ///
  /// 歌白的 `--shadow-glow` 是多层 `box-shadow` 里最外层那道大半径彩光。
  /// 它不像阴影那样有统一的几何参数（各主题的 blur/扩散值相差很大），
  /// 所以霜天只暴露一个“强度”旋钮：几何固定为**阴影半径的 2 倍、偏移 0**，
  /// 强度改变 alpha。这样既能让“极光/霓虹”类主题有氛围，又不会让
  /// 每套主题都要手调四个几何量（那些量在令牌体系里没有语义）。
  float shadow_glow_strength{0.0f};

  /// 按 `factor` 缩放全部 `font_*` 档位（结果写回各字段，并记录 `font_scale`）。
  /// 只接受正数；非正值忽略（不要静默把字号变成 0——那会让整屏文字消失）。
  void scale_fonts(float factor) noexcept {
    if (!(factor > 0.0f)) return;
    const float ratio = factor / font_scale;
    font_2xs *= ratio;
    font_xs *= ratio;
    font_sm *= ratio;
    font_base *= ratio;
    font_lg *= ratio;
    font_xl *= ratio;
    font_2xl *= ratio;
    font_3xl *= ratio;
    font_scale = factor;
    // `icon_size*` 刻意**不缩放**：见其定义处的说明。
  }
};

enum class ThemeMode : std::uint8_t { Light, Dark };

/// 终端色板（`st::ui::Terminal` 专用）。
///
/// 为什么独立于 `Palette`：终端要的是「一块屏幕」的观感——底色 / 前景 / 光标
/// 自成一套，且 **16 个 ANSI 标准色必须成组上下标**。后者是硬需求：
/// ANSI 色是**协议固定语义**（`31` 永远是红、`93` 永远是亮黄），
/// 程序按它们选色，主题不能只换个底色就了事。
///
/// 为何不能一套色用到底：前 16 色在不同底色上**对比度方向相反**——
/// 为深底调的亮黄（`#E5E510`）放到白底上对比度只有 **1.00**（字面看不见）、
/// 亮白 `#E5E5E5` 是 **1.07**、亮绿 `#23D18B` 是 **1.47**。
/// 所以亮暗两套各自成表，且**每色对底色 ≥4.5:1**（WCAG AA 正文口径，见回归断言）。
struct TerminalPalette {
  math::Color bg{};        ///< 屏幕底色（不借 `surface_sunken`：那是通用凹槽语义）
  math::Color fg{};        ///< 默认前景（`SGR 39` 回到它）
  math::Color cursor{};
  math::Color selection{};
  /// xterm 前 16 色：0-7 标准、8-15 亮色。加粗（`SGR 1`）会把 0-7 提升到 8-15。
  std::array<math::Color, 16> ansi{};
};

/// 语义色调（组件用它表达意图，实际颜色由主题解析）。
enum class Tone : std::uint8_t {
  Default,
  Muted,
  Faint,
  Primary,
  Accent,
  Success,
  Warning,
  Danger,
  OnPrimary,
};

class Theme {
 public:
  [[nodiscard]] static auto light() -> Theme;
  [[nodiscard]] static auto dark() -> Theme;
  [[nodiscard]] static auto by_mode(ThemeMode mode) -> Theme;

  [[nodiscard]] auto mode() const noexcept -> ThemeMode { return mode_; }
  [[nodiscard]] auto colors() const noexcept -> const Palette& { return colors_; }
  [[nodiscard]] auto colors() noexcept -> Palette& { return colors_; }
  [[nodiscard]] auto metrics() const noexcept -> const Metrics& { return metrics_; }
  [[nodiscard]] auto metrics() noexcept -> Metrics& { return metrics_; }
  [[nodiscard]] auto syntax() const noexcept -> const SyntaxPalette& { return syntax_; }
  [[nodiscard]] auto syntax() noexcept -> SyntaxPalette& { return syntax_; }
  [[nodiscard]] auto terminal() const noexcept -> const TerminalPalette& { return terminal_; }
  [[nodiscard]] auto terminal() noexcept -> TerminalPalette& { return terminal_; }

  [[nodiscard]] auto font_family() const -> const std::string& { return font_family_; }
  void set_font_family(std::string family) { font_family_ = std::move(family); }

  /// 主题名（`light`/`dark` 等内置名，或自定义主题自报的名字）。
  /// 只作标识与上报用：不改色、不影响渲染。
  [[nodiscard]] auto name() const -> const std::string& { return name_; }
  void set_name(std::string name) { name_ = std::move(name); }

  /// 基础间距的倍数（4px 栅格）。
  [[nodiscard]] auto space(float steps) const noexcept -> float { return 4.0f * steps; }

  /// **页面底渐变**（随主题走；`nullopt` = 纯色底）。
  ///
  /// 为何是主题令牌而不是应用写死：玻璃/半透明层的通透感建立在
  /// “背后有层次”上，而层次的颜色必须与亮/暗主题同时成立。在应用里
  /// 硬编码一组暖→冷色，换到暗色主题就是一层灰蒙。放进令牌表后，
  /// 换肤时它跟着 `refresh_theme` 一起重算，应用不用改一行。
  [[nodiscard]] auto backdrop_gradient() const noexcept
      -> const std::optional<raster::Gradient>& {
    return backdrop_gradient_;
  }
  void set_backdrop_gradient(std::optional<raster::Gradient> gradient) {
    backdrop_gradient_ = std::move(gradient);
  }

 private:
  ThemeMode mode_{ThemeMode::Light};
  Palette colors_{};
  SyntaxPalette syntax_{};
  TerminalPalette terminal_{};
  Metrics metrics_{};
  std::optional<raster::Gradient> backdrop_gradient_{};
  std::string font_family_{"Noto Sans CJK SC"};
  std::string name_{"light"};
};

/// 色调 → 实际颜色（亮/暗主题通用）。
[[nodiscard]] auto tone_color(const Theme& theme, Tone tone) -> math::Color;
/// 色调的稳定短名（控制通道/视觉树上报复用；不要拿枚举序号——那会随枚举顺序变）。
[[nodiscard]] constexpr auto tone_name(Tone tone) noexcept -> std::string_view {
  switch (tone) {
    case Tone::Default: return "default";
    case Tone::Muted: return "muted";
    case Tone::Faint: return "faint";
    case Tone::Primary: return "primary";
    case Tone::Accent: return "accent";
    case Tone::Success: return "success";
    case Tone::Warning: return "warning";
    case Tone::Danger: return "danger";
    case Tone::OnPrimary: return "on_primary";
  }
  return "default";
}

/// 色调的浅底（徽标/Chip 背景）。
[[nodiscard]] auto tone_soft_color(const Theme& theme, Tone tone) -> math::Color;

/// 阴影 token（随主题取色，并受 `Metrics::shadow_strength/shadow_spread` 调节）。
[[nodiscard]] auto shadow_sm(const Theme& theme) -> Shadow;
[[nodiscard]] auto shadow_md(const Theme& theme) -> Shadow;
[[nodiscard]] auto shadow_lg(const Theme& theme) -> Shadow;

/// **缓出曲线**：`1 - (1-t)^power`，`t ∈ [0,1]`。
///
/// 为何抽到公共头（而不是让开关/标签页各写一份）：见
/// `Metrics::motion_ease_out_power` 的说明——原先两份私有实现，
/// 任何一处被调成 `²` 或 `⁴`，两个控件的节奏就不一致了。
///
/// `power <= 0` 时退化成线性（不静默返回 0，否则动画会“卡在起点”）。
/// 越界输入夹到 `[0,1]`：动画在首尾两端会因为浮点/时间戳抖动而给出 −1e-7 这类值，
/// 不夹会让 `pow` 算出 NaN（`(1-t)` 为负数的非整数次幂）。
[[nodiscard]] auto ease_out(float t, float power) noexcept -> float;

/// 按主题令牌取缓出曲线（`power` 取自 `Metrics`）。
///
/// **组件一律走这个入口**：这样“改手感”只改主题一处。
[[nodiscard]] auto ease_out(const Theme& theme, float t) noexcept -> float;

/// **令牌名表**（`"bg"` `"surface"` `"text_muted"` …）——自定义主题与控制通道共用同一份。
///
/// 为什么把名字集中在这里而不是各写各的字符串：
/// 主题文件的键、控制通道 `theme` 方法的 `set` 键、以及错误消息里的提示
/// 必须是**同一套拼写**。分散写时改一处漏一处的结果是「文件里写对了、通道不认」，
/// 而两边都只报「未知 token」。
///
/// 返回的向量顺序即设计文档里的叙述顺序；每项是 `std::string_view`（指向静态存储）。
[[nodiscard]] auto palette_token_names() -> const std::vector<std::string_view>&;
/// 按名取色；未知名返回 `nullopt`。
[[nodiscard]] auto palette_token(const Palette& palette, std::string_view name)
    -> std::optional<math::Color>;
/// 按名写色；未知名返回 `false`（且不碰 `palette`）。
[[nodiscard]] auto set_palette_token(Palette& palette, std::string_view name, math::Color color)
    -> bool;

/// 尺度令牌名（`"radius_md"` `"font_base"` `"shadow_strength"` …），同上。
[[nodiscard]] auto metric_token_names() -> const std::vector<std::string_view>&;
/// 按名取尺度值；未知名返回 `nullopt`。
[[nodiscard]] auto metric_token(const Metrics& metrics, std::string_view name)
    -> std::optional<float>;
/// 按名写尺度值；未知名返回 `false`。`font_scale` 是**派生量**（记录缩放倍数），
/// 直接写它不会重算字号阶梯——要整体缩放字号用 `Metrics::scale_fonts`。
[[nodiscard]] auto set_metric_token(Metrics& metrics, std::string_view name, float value) -> bool;

/// 语法色板令牌名（keyword/type/string …）。
///
/// 与 palette_token_names() 同一套约定：主题 JSON 的 syntax 键、控制通道
/// theme 的 set 键、以及报错提示必须是**同一套拼写**。
///
/// 为何要单独一张表：语法色属于 SyntaxPalette 而不是 Palette，
/// 但价值完全一样——调一档颜色不该重编。
[[nodiscard]] auto syntax_token_names() -> const std::vector<std::string_view>&;
/// 按名取语法色；未知名返回 nullopt。
[[nodiscard]] auto syntax_token(const SyntaxPalette& palette, std::string_view name)
    -> std::optional<math::Color>;
/// 按名写语法色；未知名返回 false（且不碰 palette）。
[[nodiscard]] auto set_syntax_token(SyntaxPalette& palette, std::string_view name,
                                    math::Color color) -> bool;

/// 按**嵌套深度**取括号色（`depth` 从 1 开始，0/循环取模）。
///
/// 单独给一个函数而不是让调用方自己下标，是为了把两件事收到一处：
/// ① `depth % 6` 的循环口径；
/// ② **未配置兜底**：主题只给了一部分色位时（自定义主题常见），
///    缺的那一档退回 `punctuation`，而不是变成黑色方块。
[[nodiscard]] auto bracket_level(const SyntaxPalette& palette, std::uint32_t depth) noexcept
    -> math::Color;

}  // namespace st::ui
