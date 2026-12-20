#include "st/ui/style/theme.hpp"

#include <algorithm>
#include <iterator>
#include <optional>

namespace st::ui {
namespace {

// 设计令牌一律用 `from_rgba_hex`（显式 0xRRGGBBAA）：
// `from_hex` 靠数值大小猜格式，遇到“高位字节为 0 且带 alpha”的字面量会静默误读——
// 实测 `0x0000008C`（黑色 55%）被当成 `0x00008C`（纯蓝、不透明），
// 结果是深色主题的卡片阴影发蓝光。字面量都写成 8 位 + 显式 alpha 就没有这个歧义。
[[nodiscard]] auto hex(std::uint32_t value) -> math::Color {
  return math::Color::from_rgba_hex(value);
}

}  // namespace

auto Theme::light() -> Theme {
  Theme theme;
  theme.mode_ = ThemeMode::Light;
  theme.name_ = "light";
  Palette& palette = theme.colors_;
  // —— 白色亚克力（默认亮色）——
  //
  // ## 表面阶梅（2026-10-18 重定，与暗色同构）
  //
  // 旧阶梯的问题（用户报“编辑器不够下沉”）：`bg`/`surface`/`sunken` 三档里
  // 编辑器落在 `bg` 上，而终端面板落在 `surface` 上——结果是编辑器比终端**更暗**，
  // 与“内容区应当最沉”的直觉相反，且侧栏与编辑器完全同色（1.000）。
  //
  // 新阶梯（对齐 VSCode Light+ / IDEA Light）：
  //   外壳条带（标题/活动/状态栏） → `surface_alt`（中性浅灰）
  //   侧栏/面板               → `surface`（近白）
  //   编辑器/终端              → `surface_sunken`（微灰，往里沉）
  //   输入框/代码块            → 再沉一档（`code_bg` / 控件自己的 `sunken`）
  //   弹层/菜单               → `surface_raised`（纯白 + 阴影）
  // 页面底：与面板拉得开（护栏：`surface` 对 `bg` ≥1.08）。
  // —— 白色亚克力（默认亮色，对齐歌白前端 `themes/acrylic.css`）——
  //
  // ## 色相取歌白，**层差按霜天要求拉开**
  //
  // 歌白的亚克力是**半透明叠层 + backdrop-filter 毛玻璃**：它的面板与页底
  // 预合成后只差 1.03（`#FEFEFE` vs `#FAFAFC`），层差靠模糊与阴影补足。
  // 霜天自绘管线没有 backdrop-filter（DESIGN §5），**层差必须自己给足**，
  // 否则 `ui_theme_test` 的相邻 ≥1.08 过不了，界面也会糊成一片。
  //
  // 所以：色相与冷暖基调取歌白（**冷中性**，不是暖中性），明度按最小可辨拉开。
  //
  //   页底 `#F4F5F9`   面板 `#FEFEFF`   外壳/次面 `#F7F7FA`   凹槽 `#E9EAF0`
  //   实测：面板/页底 1.081（要求 ≥1.08）· 面板/次面 1.061（≥1.05）· 凹槽/页底 1.140
  palette.bg = hex(0xF4F5F9FFU);
  palette.surface = hex(0xFEFEFFFFU);
  // 外壳条带：压暗一点（亮色下“更亮”已到头，靠压暗边框区把内容托起来）。
  // VSCode Light：侧栏 #f3f3f3 / 编辑器 #ffffff；本主题同构。
  palette.surface_alt = hex(0xF7F7FAFFU);
  // 凹槽（输入框底/代码块/进度槽）：**真凹进去**（比 `bg` 暗）——
  // 它不服务于编辑器（编辑器走 `Surface::Content`，见下）。
  palette.surface_sunken = hex(0xE9EAF0FFU);
  // 编辑内容区 / 抬升面（同一个 token 服务两个语义）：
  //   · `Surface::Content`（编辑区阅读面）亮色下就是**纯白**——与外壳（`alt` 浅灰）拉开一层；
  //   · 弹层/菜单（`surface_raised`）浅色下也是白系，抬升由**阴影**表达（见 `elevation`）。
  // 两者取值相同是有意的：亮色下“最亮的面”只有一个候选值。
  palette.surface_raised = hex(0xFFFFFFFFU);
  // 描边是**半透明黑光**（`theme.hpp` 亚克力口径 §1）：叠在任意底色上强度一致。
  //
  // 为何不能用“按主体底色合成一次的等效实色”：那只能对**一种**底色正确。
  // 实测等效实色 `#D2D2D9` 的强度在四个底色上是 1.10~1.44（**离散 0.339**），
  // 正是 `theme.hpp` 说的“在卡片上清楚、在页底上糊掉”。
  // 改成 `rgba(0,0,0,.11)` 后：1.27~1.28（**离散 0.006**），且平均强度不变。
  palette.border = hex(0x0000001AU);         // rgba(0,0,0,26/255)  合成 1.276
  palette.border_strong = hex(0x00000030U);  // rgba(0,0,0,48/255)  合成 1.552
  // 缩进参考线：比 `border_strong` 明显一档（≈ 35% 黑）。
  //
  // 为什么不干脆用 `border_strong`：它在浅色底上几乎看不见（实测截图里
  // 只能看到极淡的痕迹），而参考线“看不见就等于没有”。但也不能再深：
  // 再深就与正文同量级，抢读者注意力。这里是“一眼能看出但不会盖上文字”的中间值。
  palette.indent_guide = hex(0x0000005AU);  // rgba(0,0,0,90/255)
  // 滚动条：取 IDEA Windows/Linux 浅色档的**同一色相**（`#737373`）与其
  // 基数 alpha（51/255 ≈ 0.20；悬浮/拖动由组件提升到 0.28/0.40）。
  // 轨道底给 alpha 0（静默不画），与 IDEA 的 `trackBackground 0x00808080` 同义。
  palette.scrollbar_thumb = hex(0x73737333U);
  palette.scrollbar_track = hex(0x73737300U);
  // 细分隔线：**比 `border` 更淡**（护栏：`subtle` 强度 < `border`）——
  // 它的职责是“同组内”的弱分隔，不能抢过控件边界。
  // 半透明后两个条件同时满足：平均 1.16 < 1.27，且对每个底色都 ≥ 1.15。
  palette.border_subtle = hex(0x0000000FU);  // rgba(0,0,0,15/255)  合成 1.152
  // —— 文字三级（2026-12-16 整体向两端收紧）——
  //
  // 观感目标来自用户原话：「亮色字体不够亮，暗色字体不够暗，尤其亮色字体有些灰灰的」。
  // 这里"亮/暗"指**字的明度方向**（浅底深字 = 亮色主题，深底浅字 = 暗色主题），
  // 两个方向的诉求是同一个：**字要离底色更远**。
  //
  // 为何必须靠 token 而不是渲染层：小字经抗锯齿后永远到不了 token 值——实测 15px
  // 副标题（token `#4E4E5A`）的**字芯像素**是 (80,81,94)，11px 侧栏（token `#696976`）
  // 是 (111,108,120)。灰度被抗锯齿按覆盖率掺了底色进来，于是"够不够黑"在观感上
  // 等价于"token 离底有多远"。把 token 推向两端，掺进来的底色占比不变，但掺完的结果
  // 就落到了该落的档位上。
  //
  // 三级的关系保持不变（护栏：相邻两级 ≥1.08 相对对比度），只整体抬高对比：
  //   对四个底色（bg/surface/alt/sunken）的**最差**对比度
  //   text 16.47 · muted 9.36 · faint 6.14（旧值 15.30 / 6.83 / 4.50）
  //
  // `faint` 是这次最该动的一档：旧值对凹槽只有 4.50——刚过 AA 正文线、没有任何余量，
  // 而它恰恰用在**最需要看见**的 11px 标签（侧栏分组/版本号）上。小字对比度不足比大字
  // 更难读，"次要"不等于"允许看不清"。
  palette.text = hex(0x0A0A0DFFU);
  palette.text_muted = hex(0x3A3A44FFU);
  palette.text_faint = hex(0x55555FFFU);
  // 主色取歌白 `accent` 与 `accent-hover` 之间：歌白的 `#5566EE` 对白面只有 4.61（无余量），
  // 而且它的"主色底上白字"也只有 4.65——霜天两个方向都要 ≥4.5，留不出安全边界。
  palette.primary = hex(0x4A5AE0FFU);
  palette.primary_hover = hex(0x3E4DD0FFU);
  palette.primary_active = hex(0x3642BEFFU);
  // 悬浮档位要**看得见**：早先取 0xF2F6FC，与侧栏底色只差 4/2/0（肉眼近乎没有），
  // 实测像素差才 6/255。现在这一步在浅色底上清晰可辨，又不至于喧宾夺主。
  palette.surface_hover = hex(0xF0F1F6FFU);
  palette.surface_pressed = hex(0xE2E4EDFFU);
  palette.border_hover = hex(0x9A9AA6FFU);
  palette.glow = hex(0x4A5AE02EU);
  palette.primary_soft = hex(0xEDEEFBFFU);
  // 顶部内高光：**浅色档留给透明**。
  //
  // 亚克力的"玻璃边缘"在两个模式下不是同一件事：深色底的边缘是**弱白光**（提亮），
  // 而浅色底已经接近纯白，再叠白光不会可见——歌白浅色档用的是一条**暗色发丝线**
  // （`--shadow-glow: 0 0 0 1px rgba(0,0,0,.06)`），而那正是 `border` 已经承担的职责。
  // 所以浅色档不再重复一层：靠 `border` + 阴影表达边缘，深色档才用本令牌。
  palette.highlight = hex(0xFFFFFF00U);
  palette.on_primary = hex(0xFFFFFFFFU);
  palette.accent = hex(0x0E849CFFU);
  palette.accent_soft = hex(0xE2EEF2FFU);
  palette.success = hex(0x1F9D5FFFU);
  palette.warning = hex(0xB07F1EFFU);
  palette.danger = hex(0xD63A40FFU);
  palette.focus_ring = hex(0x4A5AE066U);
  palette.overlay = hex(0x0A0A0F4DU);
  // 阴影基色 alpha 定在 0x26（15%）：`shadow_lg` 的关键层乘 1.05 → ≈16%，
  // 刚好卡在"浅底上单层不超过 16% 否则显脏"的上限内。
  palette.shadow = hex(0x0A0A1226U);
  palette.selection = hex(0xC6CBF7FFU);
  // 编辑器/内容区底（浅色）：VSCode Light Modern 的 `editor.background` 就是**纯白**。
  palette.code_bg = hex(0xFFFFFFFFU);
  palette.code_border = hex(0xE5E5E5FFU);   // VSCode `panel.border`
  // 语法色板（浅色）：**逐项对齐 VSCode「2026 Light」主题的生效值**。
  //
  // ## 这张表怎么来的（2026-12-11 重建，别再用“猜 include 链”的办法）
  //
  // 取值的唯一权威来源是 VSCode **安装目录里的那份主题**（它才是编辑器实际渲染的）：
  //
  //   <VSCode>/resources/app/extensions/theme-defaults/themes/2026-light.json
  //   include 链：2026-light → light_modern → light_plus → light_vs
  //
  // 两个必须同时做对的动作（否则量出来的就不是 VSCode 看到的东西）：
  //
  // 1. **按链逐层合并**：`colors` 按键覆盖、`tokenColors` 按文件顺序**累加**
  //    （后出现的规则优先）。只看 `2026-*.json` 会漏掉下层提供的大部分取值
  //    （number / operator / builtin 全在 `light_vs` 里）。
  // 2. **按 TextMate 的真实匹配语义求值**：规则里的 scope 是**前缀**匹配
  //    （`keyword` 命中 `keyword.control.directive.include.cpp`），同 scope 命中多条时
  //    取 **specificity 最高**的那条（段数优先、同类取更长）。
  //    直接把某个 scope 的色当成“这个 token 的色”是错的——同一个 scope 在不同
  //    语法里落到的规则经常不同。
  //
  // ## 曾经的错误（两次，代价在这记着）
  //
  // ① 声称对齐 2026，值却是估的（keyword 写成深蓝）；
  // ② 只读 `2026-light.json` 单文件，把里面的 `keyword → #CF222E` 当成 C++ 的
  //    keyword 色 —— 实际 C++ 的 `#include` 打的是
  //    `keyword.control.directive.include.cpp`，在**完整链**里命中的是
  //    `2026-light.json` 里 `keyword.control` 那条 `#0550AE`。
  //    症状：编辑器里 `#include` / `namespace` / `class` / `public:` 全部是红的。
  //
  // 回归：`tests/ui_syntax_palette_matches_vscode_test.cpp` 把整张表逐项钉住。
  //
  // | 字段 | 真实 scope | 生效值 | 命中规则 |
  // |---|---|---|---|
  // | plain | `variable.other.cpp`（正文默认） | `#1F2328` | 2026: variable.other |
  // | keyword | `keyword.*` / `storage.type.*` | `#0550AE` | 2026: keyword.control / keyword / storage.type |
  // | type | `entity.name.type` | `#267F99` | light_plus: entity.name.type |
  // | string | `string` | `#0A3069` | 2026: string |
  // | number | `constant.numeric` | `#098658` | light_vs: constant.numeric |
  // | comment | `comment` | `#6E7781` | 2026: comment |
  // | function | `entity.name.function` | `#8250DF` | 2026: entity.name.function |
  // | operator | `keyword.operator` | `#000000` | light_vs: keyword.operator |
  // | punctuation | VSCode 不给标点单独上色 | `#202020` | 默认前景 |
  // | preprocessor | `keyword.control.directive` | `#0550AE` | 2026: keyword.control |
  // | builtin | `constant.language` | `#0000FF` | light_vs: constant.language |
  // | attribute | `entity.other.attribute-name` | `#267F99` | light_plus |
  // | tag | `entity.name.tag` | `#116329` | 2026: entity.name.tag |
  // | inserted | `markup.inserted` | `#116329` | 2026: markup.inserted |
  // | deleted | `markup.deleted` | `#82071E` | 2026: markup.deleted |
  theme.syntax_.plain = hex(0x1F2328FFU);         // 2026: variable.other（正文默认 = #1F2328，不是 colors.foreground #202020）
  theme.syntax_.keyword = hex(0x0550AEFFU);       // 2026: keyword.control / keyword / storage.type
  theme.syntax_.type = hex(0x267F99FFU);          // light_plus: entity.name.type（青绿）
  theme.syntax_.string = hex(0x0A3069FFU);        // 2026: string
  theme.syntax_.number = hex(0x098658FFU);        // light_vs: constant.numeric
  theme.syntax_.comment = hex(0x6E7781FFU);       // 2026: comment
  theme.syntax_.function = hex(0x8250DFFFU);      // 2026: entity.name.function
  theme.syntax_.operator_ = hex(0x000000FFU);     // light_vs: keyword.operator
  theme.syntax_.punctuation = hex(0x202020FFU);   // 默认前景（VSCode 不给标点单独上色）
  theme.syntax_.preprocessor = hex(0x0550AEFFU);  // 2026: keyword.control（`#include`/`#define` 指令本身）
  theme.syntax_.builtin = hex(0x0000FFFFU);       // light_vs: constant.language
  theme.syntax_.attribute = hex(0x267F99FFU);     // light_plus: entity.name.type
  theme.syntax_.key = hex(0x0451A5FFU);           // light_vs: meta.structure...key
  theme.syntax_.tag = hex(0x116329FFU);           // 2026: entity.name.tag
  // `this` / `self`：VSCode 的 `variable.language.this`。
  // 亮色下与关键字的 `#0550AE` **恰好同值**（2026 的 `variable.language` 那条），
  // 但它是独立色位——暗色档两者不同，不能共用一个字段。
  theme.syntax_.self = hex(0x0550AEFFU);
  theme.syntax_.inserted = hex(0x116329FFU);      // 2026: markup.inserted
  theme.syntax_.deleted = hex(0x82071EFFU);       // 2026: markup.deleted
  // Diff **行背景**（不是文字色）：IDEA 的 `DIFF_INSERTED` / `DIFF_MODIFIED` /
  // `DIFF_DELETED` 三个 mark 都是**低不透明度填充**，压在代码上不抢字。
  // 亮色下用绿/黄/红各一档淡底（与 GitHub 的 diff 底色同一强度区间）。
  // 亮色：新增=绿、修改=淡黄绿、删除=**中性灰**（照 IDEA 实图的配色分工）
  theme.syntax_.diff_inserted_bg = hex(0xD7F5D7AAU);
  theme.syntax_.diff_modified_bg = hex(0xEBF3D0AAU);
  theme.syntax_.diff_deleted_bg = hex(0xEDEDEDAAU);
  theme.syntax_.line_number = hex(0x606060FFU);
  theme.syntax_.current_line = hex(0xEAEAEA40U);
  theme.syntax_.selection = hex(0x0069CC40U);
  theme.syntax_.cursor = hex(0x202020FFU);
  theme.syntax_.matching_bracket = hex(0x0069CC40U);
  // 嵌套括号彩虹色（浅色主题）：VSCode Light+ 的六色（金/紫/蓝/橙/绿/粉）。
  // 这六个在**白底**上都满足对比度（回归用例锁 ≥4.5:1）。
  theme.syntax_.bracket1 = hex(0x0431FAFFU);  // 蓝
  theme.syntax_.bracket2 = hex(0x319331FFU);  // 绿
  theme.syntax_.bracket3 = hex(0x7B3814FFU);  // 赭红
  theme.syntax_.bracket4 = hex(0xAF00DBFFU);  // 紫
  theme.syntax_.bracket5 = hex(0x098658FFU);  // 青绿
  theme.syntax_.bracket6 = hex(0xB35A00FFU);  // 橙棕
  theme.syntax_.find_highlight = hex(0x0069CC1AU);
  theme.syntax_.find_active = hex(0x0069CC40U);
  // `editor.findMatchBorder`：亮色档 2026 主题**没给**这个键（只有暗色有），
  // 而 `findMatchBackground` 降到 25% 后与“全部命中”的 10% 只差一档，
  // 单靠底色分不出“当前是哪一个”。这里取亮色主题的主色（`#0069CC`，与
  // `focusBorder`/`list.focusOutline` 同源）做那道描写——不凭空造色。
  theme.syntax_.find_active_border = hex(0x0069CCFFU);
  // 缩进参考线：取 VSCode `editorIndentGuide.background1`。
  //
  // ⚠ 亮色档**有意偏离**：2026 给的是 `#F7F7F740`，合成到白底上只有 1.02:1
  //（等于看不见）——VSCode 那边靠编辑器底更深 + 高 DPI 细线弥补，霜天是
  // 1px 整数对齐实线，照搬就变成“设了等于没设”。所以亮色沿用原可见值。
  // 暗色档照搬 `#8384854D`（对 `#121314` 1.51:1，可见）。
  theme.syntax_.indent_guide = hex(0x0000005AU);
  // 活动块：`editorIndentGuide.activeBackground1`（亮色 `#EEEEEE` 对白底 1.16:1
  // 比常规的 1.02 高，是同一量级的加深）。本组件的“活动”指光标所在块。
  theme.syntax_.indent_guide_active = hex(0x000000C0U);
  // 终端色板（浅色）：**白底 + 暗色 16 色**。
  //
  // 为何不能沿用深底那套：ANSI 色是**协议固定语义**（`31` 永远是红），
  // 但它的**明度必须跟底色走**——为深底调的亮黄 `#E5E510` 放到白底上
  // 对比度只有 1.00（字面看不见）、亮白 `#E5E5E5` 是 1.07、亮绿 `#23D18B` 是 1.47。
  // 这里每个色都对白底 ≥6.2:1（回归断言锁 ≥4.5，即 WCAG AA 正文口径）。
  theme.terminal_.bg = hex(0xFFFFFFFFU);
  theme.terminal_.fg = hex(0x1F2430FFU);
  theme.terminal_.cursor = hex(0x4655D8FFU);
  theme.terminal_.selection = hex(0x4655D833U);
  theme.terminal_.ansi = {
      hex(0x3A3A45FFU), hex(0xB32218FFU), hex(0x0A6234FFU), hex(0x7A5600FFU),
      hex(0x1A46C4FFU), hex(0x861F9BFFU), hex(0x0B6477FFU), hex(0x57616FFFU),
      hex(0x4E4E5CFFU), hex(0xBC1C12FFU), hex(0x0E6F3CFFU), hex(0x865700FFU),
      hex(0x1D4ED8FFU), hex(0x9317A8FFU), hex(0x096B80FFU), hex(0x3A3A45FFU)};
  theme.metrics_ = Metrics{};
  // 凹槽内阴影（亮色）：一道**极淡的灰**。
  //
  // 为何这么淡：`surface_sunken` 已经比周围深一档（#DCDCE5 vs #FAFAFC），
  // 内阴影只负责把“凹进去”的**方向**说出来（上缘略暗、下缘略亮），
  // 再重就会被读成“脏边”——与卡片边框同一个道理（见 DESIGN §4.2.4）。
  theme.metrics_.sunken_shadow = hex(0x00000026U);   // ~15% 黑
  theme.metrics_.sunken_shadow_blur = 5.0f;
  // 弹层毛玻璃：只给弹层（菜单/对话框/命令面板/气泡）开。
  // 半径 14（逻辑 px）：大到能抹平背后的文字与图标细节，又不会把颜色也糊成一片。
  //
  // ## 为何亮色档的着色不透明度要**高**（0.88 而不是 0.72）
  //
  // 弹层绘在**遮罩**之上，而亮色遮罩是 `rgba(10,10,15,0.3)`——把整屏压暗了。
  // 模糊只能让这块背板“糊”掉，**不会让它变亮**：0.72 的着色意味着
  // 还有 28% 的暗遮罩透上来，弹层于是比背后还暗。
  // 实测（亮色对话框）：弹层卡面亮度 **0.168**、背后遮罩区 **0.457**，
  // 比值 0.37——弹层看起来是“陷进去”的，只有主色按钮显眼。
  // 亚克力的“玻璃”是**带着自己的底色**浮在上面的，模糊只贡献质感，不该决定亮度。
  theme.metrics_.overlay_blur_radius = 14.0f;
  theme.metrics_.overlay_blur_tint = 0.88f;
  // —— 页面底渐变（亮色）——
  //
  // 为何需要它：半透明/玻璃元素在**纯色底上永不显透**——模糊的结果与纯色
  // 几乎一致，看上去只是一块“淡一点的灰”。层次必须来自**背景本身的渐变**。
  //
  // ## 跨度要**大**（暖→冷，明确看得出颜色变化）
  //
  // 曾经为了避开边角色相差异，把它压成“同族冷调只变亮度”（跨度只有 13）——
  // 结果**渐变直接看不出来了**。大范围暖→冷本身就是想要的视觉效果，不该为了
  // 防边角问题而牺牲（用户：“之前是随主题的大范围渐变”）。
  //
  // 边角的杂色来自 **`refraction`**（折射按圆角 SDF 位移采样，把远处不同色相的
  // 背景拉进边缘），不是渐变本身——已在 `kGlassSpec` 里把折射关掉，
  // 所以这里可以放心用大跨度（实测关折射后顶缘 R−B 与背景一致）。
  theme.backdrop_gradient_ = raster::Gradient::linear(
      math::Point{0.0f, 0.0f}, math::Point{1.0f, 1.0f},
      {{0.0f, hex(0xFCF1E2FFU)}, {0.5f, hex(0xEAECF6FFU)}, {1.0f, hex(0xD4E4FFFFU)}});
  // 玻璃：亮色下的膜厚。
  //
  // ## 为何定 0.32（实测 2026-11-19，用户：“增大背景模糊范围，区分背景和卡片”）
  //
  // 判据是**卡内外亮度差**（度数正比于“卡片浮出来多少”）：
  //
  // | tint | blur | 卡内外 dL |
  // | 0.12 | 8    | +2.8 ← 旧值：糊在一起，看不出哪是卡片 |
  // | 0.22 | 16   | +3.8 |
  // | 0.32 | 16   | +5.0 ← 取这档 |
  // | 0.32 | 28   | +5.0 |
  // | 0.45 | 28   | +6.5（更浮，但白得不"玻璃"）|
  //
  // 两个关键事实：
  // ① **区分度只跟 tint 走、跟 blur 无关**（0.32 时 blur16 与 blur28 完全相等）；
  // ② 因为小白的气泡背后是**纯平滑渐变**——模糊它与不模糊它没区别，
  //    所以“加大模糊”在这个页面上不会产生任何可见变化（实测 8/16/24/36 四档
  //    的卡内梯度全为 0.42，一模一样）。
  // 要真正“增大背景模糊范围”，得让背后**有东西可糊**（背景纹理/装饰）。
  //
  // 之前取 0.12 是为了“更透”（对比台 #13）——那在当时是对的，因为对比台的
  // 底图是**满铺色块**（透=能看到色块），而小白的底是纯渐变（透=什么都看不到，
  // 只剩“卡片和背景一样”）。同一个参数在两种底图上的后果相反。
  //
  // 暗色档仍用 0.42（同样的白膜在暗底上会把背景抹成灰纸）。
  //
  // 亮档取 **0.28**（原 0.32）：两档差值从 0.10 拉到 0.14。
  // 为何要拉开：差值靠得太近时，"暗档总白膜厚 = alpha × tint" 的实际效果
  // 与亮档几乎等价（暗档 α 本已降到 18%，再乘相近的 tint 就抹不出层次）；
  // 且回归测试 `theme_glass_switches_fill_and_tint_with_mode` 要求差值
  // **严格大于 0.1**——恰好 0.10 在浮点边界上判不过。
  theme.metrics_.glass_fill = hex(0xFFFFFFFFU);
  theme.metrics_.glass_tint = 0.28f;
  // 边缘高光：亮色下用**冷蓝白**（不是纯白）。
  //
  // ## 为何不能用纯白（实测 2026-11-19，用户：“亮色用其他原色区分背景，不要用纯白，难看”）
  //
  // 纯白在暖米色背景上读作**一条白胶带**——它只靠“最亮”说话，不携带任何信息。
  // 而玻璃的高光应该是**黎明色**：偏冷、与周围暖调形成色相差，看上去才像“打上桌的天光”。
  //
  // ## 取舍：放弃“提亮”，改用“色相差”
  //
  // 实测四档（卡片底色 `(249,244,239)` L=244，高光带取 +0px）：
  //
  // | 颜色      | 高光带         | dL  | d(R−B) |
  // | 纯白      | (254,253,253)  | +9  | −9     |
  // | #E8F0FF   | (234,240,253)  | −2  | −29    ← 取这档
  // | #D6E8FF   | (219,233,253)  | −9  | −44    |
  // | #E6F7FF   | (233,246,253)  |  0  | −30    |
  //
  // **只要不是纯白，亮度差就会掉到 ≤ 0**——因为卡底已经 249，任何略暗的颜色
  // 都比卡更暗。所以冷色高光不可能同时“更亮 + 不白”，只能二选一。
  // 选 `#8FB4FF`：亮度几乎无变化，但**色相差足够大**，在白底上能读出边
  //（本轮实测：边缘 RGB `(151,185,254)` vs 背景 `(244,239,235)`——
  //  亮度差不大，色相差异极大，肉眼一眼可辨）。
  //
  // ⚠ `#E8F0FF`（本处早先的取值）**实测看不见**：它太接近白，色相差只有 29，
  // 叠在近白底上完全融入背景。那四档对比是在“高光带取 +0px”的窄带上量的，
  // 没覆盖“环带只有 1~2 物理像素”这个真实工况。取色时请以**成品截图的像素**为准。
  theme.metrics_.glass_highlight = hex(0x8FB4FFFFU);
  theme.metrics_.glass_highlight_strength = 1.0f;
  return theme;
}

auto Theme::dark() -> Theme {
  Theme theme;
  theme.mode_ = ThemeMode::Dark;
  theme.name_ = "dark";
  Palette& palette = theme.colors_;
  // —— 黑色亚克力（默认暗色）——
  //
  // ## 表面阶梅（2026-10-18 重定，对齐 VSCode Dark+ / IDEA Darcula）
  //
  // 旧阶梯的问题（用户报“编辑器背景不够下沉、与 UI 无区分度”）：
  // `bg` 与 `sunken` 都很深，而**编辑器落在 `bg` 上**——于是编辑器、侧栏、
  // 标签条全是同一个色（对比度 1.000），屏幕上一片糊；资源管理器反而更亮，
  // 形成“内亮外暗”的颠倒。
  //
  // 主流的层次不是“越大越亮”，而是：
  //   外壳条带（标题/活动/状态栏）  —— **最亮**，它是“框”
  //   侧栏/面板（内容容器）      —— 中间
  //   编辑器（焦点内容）        —— **比外壳暗**，往里沉
  //   输入框/代码块/凹槽        —— 再暗一档
  //   弹层/菜单            —— 亮回来（靠“浮起”脱离）
  //
  // 实测参照（VSCode Dark+）：编辑器 #1e1e1e < 侧栏 #252526 < 外壳 #333333。
  // 本主题按同一方向排，色相保持“中性极低饱和度”的亚克力口径不变。
  // 页面底。
  // 它是暗色阶梯的**最低点**（`sunken` 必须比它亮——见 `ui_theme_test`），
  // 所以不能像旧值那样比 `sunken` 还亮。同时它参与 `faint` 文字对比度取最小值，
  // 压得太黑会把 `text_faint` 的 4.0:1 拖下去（实测 #0A0A0C 就不过）。
  // —— 黑色亚克力（默认暗色，对齐歌白前端 `themes/acrylic.css`）——
  //
  // 色相取歌白（**冷中性**：`#0B0B0E` 略带冷调，不是偏蓝），层差按霜天要求拉开：
  // 歌白预合成后 面板/页底 只差 1.04，靠毛玻璃补；霜天无毛玻璃，必须自己给到 ≥1.08。
  //
  //   页底 `#0B0B0E`   面板 `#15151A`   外壳/次面 `#1E1E26`   凹槽 `#07070A`   抬升面 `#25252E`
  //   实测：面板/页底 1.080 · 次面/面板 1.100 · 凹槽/面板 1.106 · 抬升面 ≥ 次面
  palette.bg = hex(0x0B0B0EFFU);
  palette.surface = hex(0x15151AFFU);      ///< 侧栏/面板：内容容器
  palette.surface_alt = hex(0x1F1F28FFU);  ///< 外壳条带：比面板再亮一档
  palette.surface_sunken = hex(0x07070AFFU); ///< 编辑器底/输入框/代码块：往内沉
  // 抬升面（弹层/菜单）比 surface 再亮一档：深色下**阴影几乎不可见**，
  // 层次只能靠底色本身拉开。
  palette.surface_raised = hex(0x25252EFFU);
  // 描边 = 半透明白光叠在**面板色**上的等效值。
  // 三档必须**同时**满足两组朝向相反的约束（`ui_theme_test` 锁着）：
  //   ● 各自对 `surface`/`alt` 看得见（≥ 1.10）——外壳条带抬高后旧值集体不够；
  //   ● 亮度顺序 `subtle < border < border_strong`——深色下“更淡 = 更暗”。
  //
  // 与浅色同理：**用半透明白光**，不用不透明实色（`theme.hpp` 亚克力口径 §1）。
  // 不透明实色在四个底色上的强度离散度实测 0.43~0.89，正是“一处清楚一处糊”。
  // 半透明后离散度降到 0.06~0.10，且平均强度与原设计一致（2.05 / 2.84 / 1.37）。
  palette.border = hex(0xFFFFFF1FU);         // rgba(255,255,255,31/255)  合成 1.415
  // `border_strong` 的 alpha **被一条结构性约束卡住**，不是随手取的数：
  // `ui_theme_test` 要求描边族在四个底色上的强度**离散度 ≤ 0.15**，
  // 而暗色四底色的明度跨度（sunken 比 surface 暗 1.11、alt 比 surface 亮 1.11）
  // 本身就决定了同一道白光的离散度有一个随 alpha 单调上升的下限：
  //   alpha 34 → 0.1504（超）  alpha 33 → 0.1451  alpha 32 → 0.1397（取此）
  // 所以取 32：它给量化误差留了 ~0.01 的余量（离散度按**逐通道取整后**的值算，
  // 浮点直算会少算 ~0.004——实测就是这个差把 alpha 34 误判成"能过"）。
  palette.border_strong = hex(0xFFFFFF20U);  // rgba(255,255,255,32/255)  合成 1.427
  // 缩进参考线（深色）：≈ 44% 白，比 `border_strong` 明显一档。
  // 深色底上细线更吃亏（暗线的暗色差不可见），所以百分比比浅色主题高。
  palette.indent_guide = hex(0xFFFFFF6AU);  // rgba(255,255,255,112/255)
  // 滚动条（暗色）：IDEA 暗色档用 `#808080` 系，基色 alpha 89/255 ≈ 0.35
  //——暗底上低 alpha 灰更不容易看出，所以比浅色档高。
  palette.scrollbar_thumb = hex(0x80808059U);
  palette.scrollbar_track = hex(0x80808000U);
  palette.border_subtle = hex(0xFFFFFF12U);  // rgba(255,255,255,18/255)  合成 1.220
  // —— 文字三级（2026-12-16 与亮色档同步向两端收紧，页面顶部注释不重复）——
  //
  // 暗色档要解决的是另一个方向的同一件事：**字不够亮**就架在深底上变成"灰蒙蒙一片"。
  // 旧 `text_muted #B4B4BE` 对四个底色的最差对比度只有 7.95、`text_faint #80808C`
  // 只有 **4.19**（低于亮色档自己的 4.5 口径）——而 `faint` 正是 11px 侧栏分组的颜色。
  //
  // 新值对四个底色的最差对比度：text 16.34 · muted 10.88 · faint 6.47
  // （旧值 14.63 / 7.95 / 4.19）；相邻层级比 text/muted 1.50、muted/faint 1.68（护栏要求≥1.08）。
  //
  // `text` 取纯白 `#FFFFFF`：暗底上的正文本就该是"白字"，留一点灰只会让 15~17px 的正文
  // 读起来发糊（小字经抗锯齿后还会再掺进底色，实测 15px 副标题的字芯只有 (179,180,189)，
  // 而 token 是 #B4B4BE）。
  palette.text = hex(0xFFFFFFFFU);
  palette.text_muted = hex(0xD2D2DBFFU);
  palette.text_faint = hex(0xA2A2ADFFU);
  palette.primary = hex(0x8B9AFFFFU);
  palette.primary_hover = hex(0xA0ADFFFFU);
  palette.primary_active = hex(0x7787F5FFU);
  // 深色主题同样要给这套令牌：漏掉的话默认是全透明，**悬浮在暗色下毫无反馈**——
  // 而这种"某个主题下静默失效"的问题最难发现（浅色看着一切正常）。
  palette.surface_hover = hex(0x1C1C24FFU);
  palette.surface_pressed = hex(0x24242EFFU);
  palette.border_hover = hex(0x70707EFFU);
  palette.glow = hex(0x8B9AFF38U);
  palette.primary_soft = hex(0x23263AFFU);
  palette.highlight = hex(0x2E2E38FFU);   ///< 顶部内高光：深色下的玻璃边缘（弱白光）
  palette.on_primary = hex(0x0B0B14FFU);
  palette.accent = hex(0x6FD8E8FFU);
  palette.accent_soft = hex(0x1C2A2EFFU);
  palette.success = hex(0x55D396FFU);
  palette.warning = hex(0xE6BD6DFFU);
  palette.danger = hex(0xFF7A7AFFU);
  palette.focus_ring = hex(0x8B9AFF66U);
  palette.overlay = hex(0x000000A6U);
  // 深色主题的阴影基色比浅色重得多：深底上投影几乎看不见，需要更高不透明度
  // 才能提供一点“离地”分离度。
  palette.shadow = hex(0x000000B3U);
  palette.selection = hex(0x2B3D66FFU);
  // 编辑器/内容区底：**对齐 VSCode「2026 Dark」的 `editor.background`**。
  //
  // `code_bg` 服务 `Surface::Content`（编辑器这些"阅读面"），
  // 不再与外壳阶梯（`surface_sunken`）挂钩：VSCode 的编辑器底色本来就不在
  // 那套"凹槽"关系里（2026 Dark 的编辑器 #121314 **比**侧栏 #181818 **暗**，
  // 而本仓的外壳阶梯要求凹槽比面板暗 ≥1.10——两条约束不能同时套一层 token）。
  palette.code_bg = hex(0x121314FFU);
  palette.code_border = hex(0x2A2B2CFFU);   // 2026 Dark `textBlockQuote.border` 同族
  // 语法色板（深色）：**逐项对齐 VSCode「2026 Dark」的生效值**。
  //
  // 取值方式与亮色档**完全相同**（权威源、逐层合并、TextMate 求出）——
  // 那三条的详细说明与曾经的两次错误记在 `Theme::light()` 里，这里不重复。
  //
  // | 字段 | 真实 scope | 生效值 | 命中规则 |
  // |---|---|---|---|
  // | plain | `variable.other`（正文默认） | `#C9D1D9` | 2026: variable.other |
  // | keyword | `keyword.*` / `storage.type.*` | `#569CD6` | 2026: keyword.control / keyword / storage.type |
  // | type | `entity.name.type` | `#4EC9B0` | dark_plus: entity.name.type |
  // | string | `string` | `#A5D6FF` | 2026: string |
  // | number | `constant.numeric` | `#B5CEA8` | dark_vs: constant.numeric |
  // | comment | `comment` | `#8B949E` | 2026: comment |
  // | function | `entity.name.function` | `#D2A8FF` | 2026: entity.name.function |
  // | operator | `keyword.operator` | `#D4D4D4` | dark_vs: keyword.operator |
  // | punctuation | VSCode 不给标点单独上色 | `#BFBFBF` | 默认前景 |
  // | preprocessor | `keyword.control.directive` | `#569CD6` | 2026: keyword.control |
  // | builtin | `constant.language` | `#569CD6` | dark_vs: constant.language |
  // | attribute | `entity.other.attribute-name` | `#FFA657` | 2026: entity.name |
  // | tag | `entity.name.tag` | `#7EE787` | 2026: entity.name.tag |
  // | inserted | `markup.inserted` | `#7EE787` | 2026: markup.inserted |
  // | deleted | `markup.deleted` | `#FFA198` | 2026: markup.deleted |
  //
  // 行号/当前行/选择/光标取同主题的 `editorLineNumber.*`、`editor.lineHighlightBackground`、
  // `editor.selectionBackground`、`editorCursor.foreground`（透明度原样保留）。
  theme.syntax_.plain = hex(0xC9D1D9FFU);         // 2026: variable.other（正文默认 = #C9D1D9，不是 colors.foreground #BFBFBF）
  theme.syntax_.keyword = hex(0x569CD6FFU);       // 2026: keyword.control / keyword / storage.type
  theme.syntax_.type = hex(0x4EC9B0FFU);          // dark_plus: entity.name.type
  theme.syntax_.string = hex(0xA5D6FFFFU);        // 2026: string
  theme.syntax_.number = hex(0xB5CEA8FFU);        // dark_vs: constant.numeric
  theme.syntax_.comment = hex(0x8B949EFFU);       // 2026: comment
  theme.syntax_.function = hex(0xD2A8FFFFU);      // 2026: entity.name.function
  theme.syntax_.operator_ = hex(0xD4D4D4FFU);     // dark_vs: keyword.operator
  theme.syntax_.punctuation = hex(0xBFBFBFFFU);   // 默认前景（VSCode 不给标点单独上色）
  theme.syntax_.preprocessor = hex(0x569CD6FFU);  // 2026: keyword.control（`#include`/`#define` 指令本身）
  theme.syntax_.builtin = hex(0x569CD6FFU);       // dark_vs: constant.language
  theme.syntax_.attribute = hex(0xFFA657FFU);     // 2026: entity.name
  theme.syntax_.key = hex(0x9CDCFEFFU);           // dark_plus: meta.object-literal.key
  theme.syntax_.tag = hex(0x7EE787FFU);           // 2026: entity.name.tag
  // `this` / `self`：`variable.language.this` = `#79C0FF`，比常量 `#569CD6` 亮一档。
  theme.syntax_.self = hex(0x79C0FFFFU);
  theme.syntax_.inserted = hex(0x7EE787FFU);      // 2026: markup.inserted
  theme.syntax_.deleted = hex(0xFFA198FFU);       // 2026: markup.deleted
  // 暗色下同一三个色位的淡底：不透明度相近、色相不变（暗底上更暗一档）
  // 暗色：同上分工（灰 vs 绿），暗底上不透明度略提
  theme.syntax_.diff_inserted_bg = hex(0x2EA04333U);
  theme.syntax_.diff_modified_bg = hex(0x4C6B2A33U);
  theme.syntax_.diff_deleted_bg = hex(0x3A3A3A55U);
  theme.syntax_.line_number = hex(0x858889FFU);
  theme.syntax_.current_line = hex(0x242526FFU);
  theme.syntax_.selection = hex(0x276782DDU);
  theme.syntax_.cursor = hex(0xBBBEBFFFU);
  theme.syntax_.matching_bracket = hex(0x3994BC55U);
  // 嵌套括号彩虹色（深色主题）：VSCode Dark+ 的六色（金/紫/蓝/橙/绿/粉）。
  theme.syntax_.bracket1 = hex(0xFFD700FFU);  // 金
  theme.syntax_.bracket2 = hex(0xDA70D6FFU);  // 紫
  theme.syntax_.bracket3 = hex(0x179FFFFFU);  // 蓝
  theme.syntax_.bracket4 = hex(0xFF8C00FFU);  // 橙
  theme.syntax_.bracket5 = hex(0x7CFC00FFU);  // 绿
  theme.syntax_.bracket6 = hex(0xFF69B4FFU);  // 粉
  theme.syntax_.find_highlight = hex(0x27678280U);
  theme.syntax_.find_active = hex(0x27678290U);
  // `editor.findMatchBorder`（2026 Dark 给了这一键）：它是“当前命中”的唯一硬边。
  // 暗色下两个底色（15% / 17% 的蓝）几乎同强度，没有它就读不出当前项。
  theme.syntax_.find_active_border = hex(0x3994BCFFU);
  // 缩进参考线：`editorIndentGuide.background1` / `activeBackground1`。
  theme.syntax_.indent_guide = hex(0x8384854DU);
  theme.syntax_.indent_guide_active = hex(0x838485FFU);
  // 终端色板（深色）：经典终端黑 `#0C0C0C` + 亮 16 色。
  // 底取经典黑而不是 `surface_sunken`（`#050507`）：后者是**通用凹槽语义**
  //（输入框/代码底共用），奇黑偏沉；`#0C0C0C` 才是“一块屏幕”应当的观感。
  // 每个色对底 ≥5.2:1（回归断言锁 ≥4.5；black/brBlack 为灰阶，不参与）。
  theme.terminal_.bg = hex(0x0C0C0CU);
  theme.terminal_.fg = hex(0xE6E6E6FFU);
  theme.terminal_.cursor = hex(0x8B9AFFFFU);
  theme.terminal_.selection = hex(0x8B9AFF44U);
  theme.terminal_.ansi = {
      hex(0x3A3A45FFU), hex(0xE05555FFU), hex(0x0DBC79FFU), hex(0xE5E510FFU),
      hex(0x4A8FE0FFU), hex(0xCE63CEFFU), hex(0x11A8CDFFU), hex(0xE5E5E5FFU),
      hex(0x8A8A8AFFU), hex(0xF14C4CFFU), hex(0x23D18BFFU), hex(0xF5F543FFU),
      hex(0x3B8EEAFFU), hex(0xD670D6FFU), hex(0x29B8DBFFU), hex(0xFFFFFFFFU)};
  theme.metrics_ = Metrics{};
  // 凹槽内阴影（暗色）：比亮色**稍强**。
  //
  // 暗底上一切都很淡：同样的 alpha 在暗色里几乎读不出方向（实测 15% 黑在
  // #0D0D10 上只压出 2/255），所以这里提到 ~26%。
  theme.metrics_.sunken_shadow = hex(0x00000042U);   // ~26% 黑
  theme.metrics_.sunken_shadow_blur = 6.0f;
  // 弹层毛玻璃（暗色）：半径与亮色同。
  //
  // 暗色着色 0.82（比亮色的 0.88 略低）：暗底上背板本来就暗，透上来一点
  // 不会把弹层压暗，而透得多一些才能看出“背后有东西”（亚克力的意思就在这里）。
  // 但**不能低到让弹层比背板暗**——那是同一类缺陷，只是更容易在暗色里发生。
  theme.metrics_.overlay_blur_radius = 14.0f;
  theme.metrics_.overlay_blur_tint = 0.82f;
  // —— 页面底渐变（暗色）——
  //
  // —— 页面底渐变（暗色）——
  //
  // 与亮色**同构的大范围暖→冷**：亮色是暖米→冷蓝，暗色是暖黑→冷蓝。
  //
  // 跨度按**实测**定（不是拍脑袋）：暗底上同样的绝对亮度差比亮底更难辨，
  // 所以两端亮度取 34 → 10（差 24），再加色相 −4 → −22。
  // 第一版只差 3 个亮度阶（实测量出来 [22,23,25,25]），完全看不出是渐变。
  // 若这里留空，玻璃在暗色下就回到“透出一块死黑”的老路。
  // 边角杂色已由关掉 `refraction` 解决，不再需要靠压渐变来绕。
  theme.backdrop_gradient_ = raster::Gradient::linear(
      math::Point{0.0f, 0.0f}, math::Point{1.0f, 1.0f},
      {{0.0f, hex(0x221A14FFU)}, {0.5f, hex(0x181A24FFU)}, {1.0f, hex(0x0A1626FFU)}});
  // 玻璃：暗色下**必须换成淡白**，否则同一组参数会把它抹成发辉的灰纸。
  //
  // 实测（暗色背景亮度 23.0）：用亮色的纯白 + `tint 0.22` 时气泡内 **73.7**，
  // 比背景亮 50——看上去是“一块灰纸”而不是玻璃。
  // 暗色档把“亮”交给**高光边**（`top_highlight`），白膜只留一点点做文字兜底。
  theme.metrics_.glass_fill = hex(0xFFFFFF2EU);   // 白但 α≈18%
  theme.metrics_.glass_tint = 0.42f;              // 再乘一道，总量约 8%
  // 边缘高光：暗底上给**弱冷光**（不是纯白）——
  // 纯白在暗底上像一道 1px 白线（发假），而淡蓝白才像“玻璃边被环境光打亮”。
  // 强度降到 0.55：暗底的对比敏感度远高于亮底，同样的 alpha 会显刺眼。
  theme.metrics_.glass_highlight = hex(0xBFD8FFC8U);
  theme.metrics_.glass_highlight_strength = 0.55f;
  return theme;
}

auto Theme::by_mode(ThemeMode mode) -> Theme { return mode == ThemeMode::Dark ? dark() : light(); }

auto tone_color(const Theme& theme, Tone tone) -> math::Color {
  const Palette& palette = theme.colors();
  switch (tone) {
    case Tone::Default: return palette.text;
    case Tone::Muted: return palette.text_muted;
    case Tone::Faint: return palette.text_faint;
    case Tone::Primary: return palette.primary;
    case Tone::Accent: return palette.accent;
    case Tone::Success: return palette.success;
    case Tone::Warning: return palette.warning;
    case Tone::Danger: return palette.danger;
    case Tone::OnPrimary: return palette.on_primary;
  }
  return palette.text;
}

auto tone_soft_color(const Theme& theme, Tone tone) -> math::Color {
  const Palette& palette = theme.colors();
  switch (tone) {
    case Tone::Primary: return palette.primary_soft;
    case Tone::Accent: return palette.accent_soft;
    case Tone::Success: return palette.success.with_alpha_f(0.14f);
    case Tone::Warning: return palette.warning.with_alpha_f(0.16f);
    case Tone::Danger: return palette.danger.with_alpha_f(0.14f);
    case Tone::Default:
    case Tone::Muted:
    case Tone::Faint:
    case Tone::OnPrimary: return theme.mode() == ThemeMode::Dark ? palette.surface_alt
                                                                : palette.surface_alt;
  }
  return palette.surface_alt;
}

/// 阴影三档（均为“关键光 + 环境光”两层，基色取主题的 `colors().shadow`，可被主题覆盖）。
///
/// 参数取值原则：
/// - **关键层**紧（blur 小、偏移 1~4px）：提供“边缘与底面接触”的可信感；
/// - **环境层**大（blur 是关键层的 3~4 倍、更淡）：提供“离地高度”的纵深感；
/// - 浅色底上总不透明度控制在 20% 以内：超过会显脏（像污渍而不是光）；
/// - 深色底上阴影几乎看不见，层次靠 `border`/`surface_alt`——阴影只补一点分离度。
///
/// ⚠ 返回的 `color.a` **不受 `shadow_strength` 影响**，只改模糊半径与偏移？——不：两者都受控。
/// 因为 `ui_theme_test.cpp` 的“单层不透明度 ≤ 16%”契约是对**默认档**的断言，
/// 所以强度旋钮作用在**基色透明度**上，而默认值下各层结果与旧值一致。
namespace {

/// 从基色按比例派生一层（`factor` 为相对基色不透明度的倍数）。
[[nodiscard]] auto shadow_layer(const math::Color& base, float factor) -> math::Color {
  return base.with_alpha_f(static_cast<float>(base.a) / 255.0f * factor);
}

/// 应用主题的强度/扩散旋钮：强度乘在透明度上，扩散乘在模糊与偏移上。
/// 非正值忽略（宁可保留默认，也不要静默把阴影变成 0 或负偏移）。
void apply_shadow_tuning(const Theme& theme, Shadow& shadow) {
  const Metrics& metrics = theme.metrics();
  if (metrics.shadow_strength > 0.0f && metrics.shadow_strength != 1.0f) {
    shadow.color = shadow.color.scale_alpha(metrics.shadow_strength);
    shadow.color2 = shadow.color2.scale_alpha(metrics.shadow_strength);
  }
  if (metrics.shadow_spread > 0.0f && metrics.shadow_spread != 1.0f) {
    shadow.blur *= metrics.shadow_spread;
    shadow.blur2 *= metrics.shadow_spread;
  }
}

}  // namespace

[[nodiscard]] auto shadow_sm(const Theme& theme) -> Shadow {
  const math::Color base = theme.colors().shadow;
  Shadow shadow;
  shadow.color = shadow_layer(base, 0.90f);
  shadow.blur = 3.0f;
  shadow.offset_y = 1.0f;
  shadow.color2 = shadow_layer(base, 0.60f);
  shadow.blur2 = 10.0f;
  shadow.offset2_y = 3.0f;
  apply_shadow_tuning(theme, shadow);
  return shadow;
}

[[nodiscard]] auto shadow_md(const Theme& theme) -> Shadow {
  const math::Color base = theme.colors().shadow;
  Shadow shadow;
  shadow.color = base;
  shadow.blur = 6.0f;
  shadow.offset_y = 2.0f;
  shadow.color2 = shadow_layer(base, 0.70f);
  shadow.blur2 = 22.0f;
  shadow.offset2_y = 6.0f;
  apply_shadow_tuning(theme, shadow);
  return shadow;
}

[[nodiscard]] auto shadow_lg(const Theme& theme) -> Shadow {
  const math::Color base = theme.colors().shadow;
  Shadow shadow;
  shadow.color = shadow_layer(base, 1.05f);
  shadow.blur = 10.0f;
  shadow.offset_y = 4.0f;
  shadow.color2 = shadow_layer(base, 0.85f);
  shadow.blur2 = 40.0f;
  shadow.offset2_y = 14.0f;
  apply_shadow_tuning(theme, shadow);
  return shadow;
}

auto ease_out(float t, float power) noexcept -> float {
  // 夹到 [0,1]：动画首尾会因为时间戳抖动给出 −1e-7 这类值,
  // 而 `pow(负数, 非整数次)` 是 NaN——NaN 混进布局会变成“元素凭空消失”。
  const float clamped = std::clamp(t, 0.0f, 1.0f);
  // `power <= 0` 退化成线性（而不是让整体变成 0：那会让动画卡在起点）。
  if (!(power > 0.0f)) return clamped;
  // `power == 1` 时 `pow` 与直减等价，但省一次 `pow` 调用（每帧每控件都在算）。
  if (power == 1.0f) return clamped;
  return 1.0f - std::pow(1.0f - clamped, power);
}

auto ease_out(const Theme& theme, float t) noexcept -> float {
  return ease_out(t, theme.metrics().motion_ease_out_power);
}

// —— 令牌名表 ——
//
// 实现方式是"名字数组 + 一个取址表"，而不是两张 switch：
// 前者能保证"名字清单"与"按名取址"**不会漂移**（两者共用同一份列表），
// 而手写的 switch 很容易新增 token 时漏掉、且编译器不会提醒。
namespace {

/// 每个 token 一个 `(名字, 成员指针)` 对。成员指针让三个入口
/// （名表 / 取色 / 写色）共用一个真值源。
struct ColorToken {
  std::string_view name;
  math::Color Palette::*member;
};

constexpr ColorToken kColorTokens[] = {
    {"bg", &Palette::bg},
    {"surface", &Palette::surface},
    {"surface_alt", &Palette::surface_alt},
    {"surface_sunken", &Palette::surface_sunken},
    {"surface_raised", &Palette::surface_raised},
    {"border", &Palette::border},
    {"border_strong", &Palette::border_strong},
    {"indent_guide", &Palette::indent_guide},
    // 滚动条（`paint_scroll_bars` 用；单开色位而不是借 `text_muted`，
    // 见 `Palette::scrollbar_thumb` 的注释）
    {"scrollbar_thumb", &Palette::scrollbar_thumb},
    {"scrollbar_track", &Palette::scrollbar_track},
    {"border_subtle", &Palette::border_subtle},
    {"border_hover", &Palette::border_hover},
    {"text", &Palette::text},
    {"text_muted", &Palette::text_muted},
    {"text_faint", &Palette::text_faint},
    {"primary", &Palette::primary},
    {"primary_hover", &Palette::primary_hover},
    {"primary_active", &Palette::primary_active},
    {"primary_soft", &Palette::primary_soft},
    {"on_primary", &Palette::on_primary},
    {"accent", &Palette::accent},
    {"accent_soft", &Palette::accent_soft},
    {"success", &Palette::success},
    {"warning", &Palette::warning},
    {"danger", &Palette::danger},
    {"surface_hover", &Palette::surface_hover},
    {"surface_pressed", &Palette::surface_pressed},
    {"glow", &Palette::glow},
    {"shadow_glow", &Palette::shadow_glow},
    {"highlight", &Palette::highlight},
    {"focus_ring", &Palette::focus_ring},
    {"overlay", &Palette::overlay},
    {"shadow", &Palette::shadow},
    {"selection", &Palette::selection},
    {"code_bg", &Palette::code_bg},
    {"code_border", &Palette::code_border},
};

struct MetricToken {
  std::string_view name;
  float Metrics::*member;
  /// 写入时的合法区间（含）；`min > max` 表示不限。
  /// 为什么要夹取：主题文件/协议参数是**外部输入**，一个负的圆角或 0 字号会让界面消失，
  /// 而这属于"配置写错了不该让进程崩"的范畴（与 `json_get_*` 退化为默认值同姿态）。
  float minimum;
  float maximum;
};

constexpr MetricToken kMetricTokens[] = {
    {"space_xs", &Metrics::space_xs, 0.0f, 256.0f},
    {"space_sm", &Metrics::space_sm, 0.0f, 256.0f},
    {"space_md", &Metrics::space_md, 0.0f, 256.0f},
    {"space_lg", &Metrics::space_lg, 0.0f, 256.0f},
    {"space_xl", &Metrics::space_xl, 0.0f, 256.0f},
    {"space_2xl", &Metrics::space_2xl, 0.0f, 256.0f},
    {"radius_sm", &Metrics::radius_sm, 0.0f, 256.0f},
    {"radius_md", &Metrics::radius_md, 0.0f, 256.0f},
    {"radius_lg", &Metrics::radius_lg, 0.0f, 256.0f},
    {"radius_xl", &Metrics::radius_xl, 0.0f, 256.0f},
    {"radius_pill", &Metrics::radius_pill, 0.0f, 4096.0f},
    {"font_2xs", &Metrics::font_2xs, 4.0f, 256.0f},
    {"font_xs", &Metrics::font_xs, 4.0f, 256.0f},
    {"font_sm", &Metrics::font_sm, 4.0f, 256.0f},
    {"font_base", &Metrics::font_base, 4.0f, 256.0f},
    {"font_lg", &Metrics::font_lg, 4.0f, 256.0f},
    {"font_xl", &Metrics::font_xl, 4.0f, 256.0f},
    {"font_2xl", &Metrics::font_2xl, 4.0f, 256.0f},
    {"font_3xl", &Metrics::font_3xl, 4.0f, 256.0f},
    {"line_height_body", &Metrics::line_height_body, 1.0f, 4.0f},
    {"line_height_heading", &Metrics::line_height_heading, 1.0f, 4.0f},
    {"control_height_sm", &Metrics::control_height_sm, 8.0f, 256.0f},
    {"control_height", &Metrics::control_height, 8.0f, 256.0f},
    {"control_height_lg", &Metrics::control_height_lg, 8.0f, 256.0f},
    {"icon_size_sm", &Metrics::icon_size_sm, 4.0f, 256.0f},
    {"icon_size", &Metrics::icon_size, 4.0f, 256.0f},
    {"icon_size_lg", &Metrics::icon_size_lg, 4.0f, 256.0f},
    {"border_width", &Metrics::border_width, 0.0f, 16.0f},
    {"focus_width", &Metrics::focus_width, 0.0f, 16.0f},
    {"motion_fast", &Metrics::motion_fast, 0.0f, 10000.0f},
    {"motion_normal", &Metrics::motion_normal, 0.0f, 10000.0f},
    {"motion_slow", &Metrics::motion_slow, 0.0f, 10000.0f},
    // 缓动幂次：上限取 8（再高就近似“瞬间到位后再爬一段”，没有实际用途）。
    {"motion_ease_out_power", &Metrics::motion_ease_out_power, 0.0f, 8.0f},
    {"hover_lift", &Metrics::hover_lift, 0.0f, 64.0f},
    {"hover_glow_width", &Metrics::hover_glow_width, 0.0f, 64.0f},
    {"press_sink", &Metrics::press_sink, 0.0f, 64.0f},
    {"shadow_strength", &Metrics::shadow_strength, 0.0f, 4.0f},
    {"shadow_spread", &Metrics::shadow_spread, 0.1f, 4.0f},
    // 弹层毛玻璃（2026-10 新增）。必须进 token 表，否则主题文件/控制通道改不了它们——
    // 而"从 CSS 主题移植"恰恰最需要：歌白十个主题的 `--glass` 半径各不相同
    //（18~28px），tint 也必须按明暗分别给（亮色低了弹层就“陷进去”）。
    {"overlay_blur_radius", &Metrics::overlay_blur_radius, 0.0f, 128.0f},
    {"overlay_blur_tint", &Metrics::overlay_blur_tint, 0.0f, 1.0f},
    {"shadow_glow_strength", &Metrics::shadow_glow_strength, 0.0f, 4.0f},
};

// `hover_duration` 是 `double`（秒）——单独处理。
//
// 为什么不为它把整张表改成 `double`：其余 30 多个尺度令牌都是 `float`（布局量），
// 为了一个成员把全部类型放宽，反而掩盖了"尺度令牌该是 `float`"这个约束。
using DoubleMetric = double Metrics::*;
constexpr std::string_view kHoverDuration{"hover_duration"};
constexpr DoubleMetric kHoverDurationMember = &Metrics::hover_duration;

}  // namespace

auto palette_token_names() -> const std::vector<std::string_view>& {
  static const std::vector<std::string_view> names = [] {
    std::vector<std::string_view> out;
    out.reserve(std::size(kColorTokens));
    for (const ColorToken& token : kColorTokens) out.push_back(token.name);
    return out;
  }();
  return names;
}

auto palette_token(const Palette& palette, std::string_view name) -> std::optional<math::Color> {
  for (const ColorToken& token : kColorTokens) {
    if (token.name == name) return palette.*(token.member);
  }
  return std::nullopt;
}

auto set_palette_token(Palette& palette, std::string_view name, math::Color color) -> bool {
  for (const ColorToken& token : kColorTokens) {
    if (token.name == name) {
      palette.*(token.member) = color;
      return true;
    }
  }
  return false;
}

/// 语法色板的 token 表（名字 ↔ `SyntaxPalette` 字段）。
///
/// 表的**唯一用途**是让 JSON 与属性面都能按名字改色——没有它的话，
/// 这套色板就只能靠改 C++ 重编，而调一档颜色一轮要 20~30 秒。
///
/// 名字规则：与结构体字段一致，唯一例外是 `operator_` 写作 `operator`
///（下划线是 C++ 关键字避让，不该泄漏到数据格式里）。
struct SyntaxToken {
  std::string_view name;
  math::Color SyntaxPalette::*member;
};

constexpr SyntaxToken kSyntaxTokens[] = {
    {"plain", &SyntaxPalette::plain},
    {"keyword", &SyntaxPalette::keyword},
    {"type", &SyntaxPalette::type},
    {"string", &SyntaxPalette::string},
    {"number", &SyntaxPalette::number},
    {"comment", &SyntaxPalette::comment},
    {"function", &SyntaxPalette::function},
    {"operator", &SyntaxPalette::operator_},
    {"punctuation", &SyntaxPalette::punctuation},
    {"preprocessor", &SyntaxPalette::preprocessor},
    {"builtin", &SyntaxPalette::builtin},
    {"attribute", &SyntaxPalette::attribute},
    {"key", &SyntaxPalette::key},
    {"tag", &SyntaxPalette::tag},
    {"self", &SyntaxPalette::self},
    {"inserted", &SyntaxPalette::inserted},
    {"deleted", &SyntaxPalette::deleted},
    {"line_number", &SyntaxPalette::line_number},
    {"current_line", &SyntaxPalette::current_line},
    {"selection", &SyntaxPalette::selection},
    {"cursor", &SyntaxPalette::cursor},
    {"matching_bracket", &SyntaxPalette::matching_bracket},
    // 嵌套括号彩虹色（按深度循环，见 `bracket_level`）
    {"bracket1", &SyntaxPalette::bracket1},
    {"bracket2", &SyntaxPalette::bracket2},
    {"bracket3", &SyntaxPalette::bracket3},
    {"bracket4", &SyntaxPalette::bracket4},
    {"bracket5", &SyntaxPalette::bracket5},
    {"bracket6", &SyntaxPalette::bracket6},
    {"find_highlight", &SyntaxPalette::find_highlight},
    {"find_active", &SyntaxPalette::find_active},
    {"find_active_border", &SyntaxPalette::find_active_border},
    {"indent_guide", &SyntaxPalette::indent_guide},
    {"indent_guide_active", &SyntaxPalette::indent_guide_active},
};

auto metric_token_names() -> const std::vector<std::string_view>& {
  static const std::vector<std::string_view> names = [] {
    std::vector<std::string_view> out;
    out.reserve(std::size(kMetricTokens) + 1);
    for (const MetricToken& token : kMetricTokens) out.push_back(token.name);
    out.push_back(kHoverDuration);
    return out;
  }();
  return names;
}

auto metric_token(const Metrics& metrics, std::string_view name) -> std::optional<float> {
  for (const MetricToken& token : kMetricTokens) {
    if (token.name == name) return metrics.*(token.member);
  }
  if (name == kHoverDuration) return static_cast<float>(metrics.*kHoverDurationMember);
  return std::nullopt;
}

auto syntax_token_names() -> const std::vector<std::string_view>& {
  static const std::vector<std::string_view> names = [] {
    std::vector<std::string_view> out;
    out.reserve(std::size(kSyntaxTokens));
    for (const SyntaxToken& token : kSyntaxTokens) out.push_back(token.name);
    return out;
  }();
  return names;
}

auto syntax_token(const SyntaxPalette& palette, std::string_view name)
    -> std::optional<math::Color> {
  for (const SyntaxToken& token : kSyntaxTokens) {
    if (token.name == name) return palette.*(token.member);
  }
  return std::nullopt;
}

auto set_syntax_token(SyntaxPalette& palette, std::string_view name, math::Color color) -> bool {
  for (const SyntaxToken& token : kSyntaxTokens) {
    if (token.name == name) {
      palette.*(token.member) = color;
      return true;
    }
  }
  return false;
}

auto bracket_level(const SyntaxPalette& palette, std::uint32_t depth) noexcept -> math::Color {
  // `depth` 从 **1** 开始（最外层），而数组从 0 开始，所以要减 1；
  // 不减的话最外层会取到第二个色（第一个色永远用不上）。
  const auto index = depth == 0 ? 0U : (depth - 1U) % 6U;
  const math::Color levels[] = {palette.bracket1, palette.bracket2, palette.bracket3,
                                palette.bracket4, palette.bracket5, palette.bracket6};
  const math::Color picked = levels[index];
  // 未配置的主题（自定义主题只给了一部分色位）要有兜底：alpha 为 0 就是全透明，
  // 画出来什么都没有。退回标点色至少可读。
  if (picked.a == 0) return palette.punctuation;
  return picked;
}

auto set_metric_token(Metrics& metrics, std::string_view name, float value) -> bool {
  if (!(value == value)) return false;  // NaN：宁可拒绝也不要让它污染布局
  for (const MetricToken& token : kMetricTokens) {
    if (token.name == name) {
      metrics.*(token.member) = std::clamp(value, token.minimum, token.maximum);
      return true;
    }
  }
  if (name == kHoverDuration) {
    metrics.*kHoverDurationMember = static_cast<double>(std::clamp(value, 0.0f, 10.0f));
    return true;
  }
  return false;
}

}  // namespace st::ui
