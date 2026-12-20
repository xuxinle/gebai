#pragma once
#include "st/text/text.hpp"  // text::FontRole（等宽/正文角色）

/// 文本绘制端口：UI 层对"字体引擎"的唯一依赖面（依赖倒置）。
/// 目的：`ui` 层不依赖 `text` 层实现（编译解耦、可注入假实现做布局单测）；
/// 由 `app` 层用 `text::TextRenderer` 适配（见 `include/st/app/text_port_adapter.hpp`）。

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/surface.hpp"  // 只用 `raster::Surface&`（具名引用）；原先拖的是整个 canvas.hpp
#include "st/ui/style/style.hpp"  // FontWeight（合成加粗档位）

namespace st::ui {

/// 单次绘制的**逐调用选项**（默认值 = 沿用渲染器的全局策略，所以不传即旧行为）。
///
/// 为什么是"逐调用"而不是"逐组件"或"全局"：
///
/// · **不能全局**：同一份界面里常常同时有代码与排版文本（Markdown 预览的代码块
///   与正文、裁云的字幕脚本与 UI）。全局打开会把不该量化的也量化。
/// · **逐组件也不够**：`markdown_view` 一个组件里既有正文（比例）又有代码块（等宽），
///   而 `code_editor` 的正文与行号栏是同一个策略——组件粒度表达不了。
/// · 而 `role` 已经区分了"等宽 / 比例"，所以**真正需要逐调用决定的只有一个维度**：
///   等宽文本要不要把落点吸附到物理像素整数倍。
///
/// 为什么要吸附（2026-12-04 实测驱动）：字形位图缓存键含亚像素相位（4×4）。
/// 等宽字体字符 advance 恒定，但那个常量在物理像素上通常不是整数——实测
/// `font_size 13.95 × DPI 1.5` 时字符宽 **12.8769 px**，相位每字符漂 0.8769，
/// 周期约 8 字符，于是**同一个汉字在一行里要建 5~8 份位图**：`CONVENTIONS.md`
/// 的 795 个唯一字形产生 **3858 份**位图，一屏未命中 1177 次，首访 270 ms 中
/// 93% 是重复栅格化。吸附后同行相位恒定，每字形只需一份。
///
/// 实测（同文件滚 5 屏）：墙钟 1377 → **498 ms**，栅格化 1129 → **333 ms**，
/// 位图数 4820 → **1193**。
///
/// 代价：字符间距被吸附到整数物理像素，整行累计宽度最多偏离 ~0.5 px/字符。
/// 等宽场景下这反而更规整（列对齐/表格线严格对齐），但**比例字体不能用**
/// （逐字符宽度本来不同，量化会破坏字距）——所以缺省是 `Off`。
struct TextDrawOptions {
  enum class PixelSnap : std::uint8_t {
    Off,  ///< 不吸附（缺省；比例字体与普通界面文本走这里）
    On,   ///< 落点吸附到物理像素整数倍（等宽文本专用，见下）
  };
  PixelSnap pixel_snap{PixelSnap::Off};
};



class TextPort {
 public:
  virtual ~TextPort() = default;

  /// 度量文本尺寸（宽 × 行高）。
  [[nodiscard]] virtual auto measure(std::string_view utf8, float size) const -> math::Size = 0;
  [[nodiscard]] virtual auto measure_width(
      std::string_view utf8, float size,
      text::FontRole role = text::FontRole::Proportional) const -> float = 0;
  [[nodiscard]] virtual auto line_height(float size) const -> float = 0;
  /// 行盒内**基线到行顶**的距离（逻辑单位）。默认按行高估（`line_height × 0.8`）。
  ///
  /// 为什么需要它：把一行字在一段高度里**垂直居中**，正确做法是让
  /// **墨迹区（ascent..descent）**居中，而不是让**行盒**居中——行高含 `line_gap`
  /// 与字体的上下留白，两者不等时文字会系统性偏移
  /// （实测：按钮里偏下 2.55px，上留白 13.55 / 下留白 8.45）。
  [[nodiscard]] virtual auto ascent(float size) const -> float {
    return line_height(size) * 0.8f;
  }
  /// `draw` 真正使用的**基线位**（跨 run 最大 ascender；无字体时回退 `ascent`）。
  ///
  /// 存在的理由：「把一行字在盒子里垂直居中」需要**反推 draw 把基线放在哪**。
  /// 拿 `ascent()` 代儙会在中英混排时引入系统性残差：实测一个中文按钮上
  /// 只挪了 1px（预期 2.5px），偏差反而从 +2.50 变成 +3.50。
  [[nodiscard]] virtual auto shaped_ascent(
      std::string_view utf8, float size,
      text::FontRole role = text::FontRole::Proportional) const -> float {
    (void)utf8;
    (void)role;
    return ascent(size);
  }
  /// 行盒内基线到行底的距离（逻辑单位，**正数**）。
  [[nodiscard]] virtual auto descent(float size) const -> float {
    const float height = line_height(size);
    const float top = ascent(size);
    return height > top ? height - top : 0.0f;
  }
  /// **墨迹区**相对基线的高度（`up` 向上、`down` 向下，都是正值、逻辑单位）。
  ///
  /// 把一行字放进一个盒子垂直居中时，要对齐的是**实际画出来的墨迹**，不是字体的
  /// 行盒、也不是 `ascent`——后两者都含大量预留空间：实测 DejaVu Sans 的
  /// `hhea.ascender = 0.928em` / `descender = 0.236em`（`line_height = 1.164em`），
  /// 而字母的实际墨迹只有 `x-height ≈ 0.547em`（小写）到 `cap ≈ 0.729em`（大写）。
  /// 按行盒居中会把文字**系统性推下 2~3px**（用户报的"按钮文字没有居中"）。
  ///
  /// 返回 `nullopt` = 该端口报不出墨迹量（无字体环境/未实现）——调用方应退回
  /// 行盒居中的近似。
  struct InkMetrics {
    float above{0.0f};  ///< 墨迹顶到基线的距离
    float below{0.0f};  ///< 基线到墨迹底的距离
  };
  [[nodiscard]] virtual auto ink_metrics(std::string_view utf8, float size,
                                         text::FontRole role = text::FontRole::Proportional) const
      -> std::optional<InkMetrics> {
    (void)utf8;
    (void)size;
    (void)role;
    return std::nullopt;
  }
  /// `origin` 为行左上角。
  ///
  /// `embolden` 为**合成加粗的笔画外扩半径（物理像素）**，0 = 不加粗。
  /// 存在的理由：框架没有独立字重的字体面（字体栈是单面的），而界面里的标题/按钮/
  /// 大数字都标了非 Regular 字重——不提供这条路，「字重」就只是一个落不到像素上的属性
  /// （实测：`Element::paint_text` 原先完全不读 `style_.font_weight`，
  /// SemiBold 与 Regular 渲染逐像素相同）。
  /// 做法与 Skia `SkFont::setEmbolden` / FreeType `FT_GlyphSlot_Embolden` 同一取向：
  /// 把同一份字形沿**水平方向**外扩。
  ///
  /// 为什么传半径而不是采样格步数：步数取决于**渲染模式**（亚像素/灰度）与超采样倍率，
  /// 那是渲染器自己的状态；端口只转递物理口径的语义量（半径由 `embolden_radius` 给出）。
  virtual void draw(raster::Surface& canvas, std::string_view utf8, math::Point origin, float size,
                    math::Color color, text::FontRole role = text::FontRole::Proportional,
                    float embolden = 0.0f, bool bold = false,
                    TextDrawOptions options = TextDrawOptions{}) const = 0;
  /// 字体栈是否提供**真粗体面**（没有时调用方仍可用合成加粗补足；默认无）。
  [[nodiscard]] virtual auto has_real_bold() const -> bool { return false; }
  /// 尾部省略：保留**头部**，尾端接“…”（适用于句子、标题）。
  [[nodiscard]] virtual auto ellipsize(std::string_view utf8, float size, float max_width) const
      -> std::string = 0;
  /// **中段省略**：保留头尾两段，中间接“…”——路径与长标识专用。
  ///
  /// 为何必须有（2026-11-05，实测代价）：变更列表的路径用尾部省略时，
  /// 目录 `packages/agents/src/agents/shuangtian/` 先把宽度占满，
  /// 文件名全被砍光——用户看到的是“目录还在、文件名没了”（或反过来）。
  /// 而路径的**两端**才是有用信息：头部定位“在哪个项目/哪一层”、
  /// 尾部才是“哪个文件”。中间那截全项目一样，省掉不影响识别。
  ///
  /// 默认实现退化为尾部省略（无字体环境与旧实现行为一致，零行为变化）。
  [[nodiscard]] virtual auto ellipsize_middle(std::string_view utf8, float size,
                                              float max_width) const -> std::string {
    return ellipsize(utf8, size, max_width);
  }
  [[nodiscard]] virtual auto wrap(std::string_view utf8, float size, float max_width) const
      -> std::vector<std::string_view> = 0;
  /// 按最大行数折行（超出末行以省略号收尾）。
  [[nodiscard]] virtual auto wrap_limited(std::string_view utf8, float size, float max_width,
                                          std::size_t max_lines) const -> std::vector<std::string> = 0;
};

/// 空实现：无字体环境下布局仍可运行（文本宽度按 0 计，绘制为 no-op）。
class NullTextPort final : public TextPort {
 public:
  [[nodiscard]] auto measure(std::string_view utf8, float size) const -> math::Size override;
  [[nodiscard]] auto measure_width(
      std::string_view utf8, float size,
      text::FontRole role = text::FontRole::Proportional) const -> float override;
  [[nodiscard]] auto line_height(float size) const -> float override;
  [[nodiscard]] auto ascent(float size) const -> float override;
  [[nodiscard]] auto descent(float size) const -> float override;
  /// 无字体环境：报不出墨迹量 → 调用方退回行盒居中（`nullopt`）。
  [[nodiscard]] auto ink_metrics(std::string_view utf8, float size,
                                 text::FontRole role = text::FontRole::Proportional) const
      -> std::optional<InkMetrics> override {
    (void)utf8;
    (void)size;
    (void)role;
    return std::nullopt;
  }
  /// `bold=true` = 该字重**已由真粗体字体面承担**（见 `prefers_real_bold`）：
  /// 此时合成加粗不要叠加（叠了会把已加粗的字再撑开，字腔粘住）。
  void draw(raster::Surface& canvas, std::string_view utf8, math::Point origin, float size,
            math::Color color, text::FontRole role = text::FontRole::Proportional,
            float embolden = 0.0f, bool bold = false,
            TextDrawOptions options = TextDrawOptions{}) const override;
  [[nodiscard]] auto ellipsize(std::string_view utf8, float size, float max_width) const
      -> std::string override;
  [[nodiscard]] auto ellipsize_middle(std::string_view utf8, float size, float max_width) const
      -> std::string override;
  [[nodiscard]] auto wrap(std::string_view utf8, float size, float max_width) const
      -> std::vector<std::string_view> override;
  [[nodiscard]] auto wrap_limited(std::string_view utf8, float size, float max_width,
                                  std::size_t max_lines) const -> std::vector<std::string> override;

  [[nodiscard]] static auto instance() -> const NullTextPort&;
};

/// 合成加粗（fake bold）在**物理像素**下的笔画外扩半径。
///
/// ## 本框架已**禁用**合成加粗，此函数恒返回 0
///
/// 保留函数而不删（且保留签名）是为了：① 叫所有现有调用点无需改动就能退到
/// “不加粗”；② 以后若真的要恢复，只需改这一处。
///
/// ## 为何禁用（不是口味问题，是画质问题）
///
/// 合成加粗的本质是“把同一份轮廓沿水平方向平移后重复填充”，与真粗体面
/// （另一套字形轮廓）相比有结构性差异，实测（下方 `prefers_real_bold` 的表）：
///
/// · 中文过渡带占比 0.246 vs **0.155**（锐 37%）
/// · 英文字间离散 **14.1% → 0.0%**
/// · 字面宽只 +3px（247 vs 258）——**只增墨、不改骨架**，所以看起来“胖而糊”
///
/// 对**大字号**（海报、动效片标题）尤其致命：过渡带被放大到整屏可见，
/// 观感就是“糊、脏”。实测裁云把 `design(size)/20` 硬编码进 `Painter::text`，
/// 使大标题走了合成加粗——用户直接报“粗体很糊很脏”。
///
/// ## 代价（已知且接受）
///
/// 系统没有对应字重面时（如 `Medium`，多数系统无 Medium 面），该档位会
/// **退化成 Regular**——看起来“没那么粗了”。这是有意的取舍：
/// **宁可不粗，不要脏**。需要视觉层次时改用字号/颜色/间距，而不是假加粗。
[[nodiscard]] inline auto embolden_radius(float pixel_size, FontWeight weight) noexcept -> float {
  (void)pixel_size;
  (void)weight;
  return 0.0f;
}

/// 该字重是否应当改用**真粗体字体面**（`FontStack::find_face(…, bold=true)`）。
///
/// 依据（2026-10-04 实测）：用户报「中文粗体有点糊、英文不够均匀锐利」，根因是
/// 粗体靠**合成加粗**（同轮廓水平平移重复填充），而系统里**本来就有真粗体面**。
/// 同一口径实测（逻辑字号 20.25 / 缩放 1.5）：
///
/// | 指标 | 合成加粗 | 真粗体面 |
/// |---|---|---|
/// | 中文过渡带占比 | 0.246 | **0.155**（锐 37%） |
/// | 中文过渡/墨像素 | 0.433 | **0.369** |
/// | 英文字间离散 | 14.1% | **0.0%** |
/// | 英文过渡带占比 | 0.204 | **0.131**（锐 36%） |
///
/// **SemiBold 也走这条路（与浏览器同口径）**。2026-10-07 以真窗口浏览器为参照复测
/// （26px「GPU (D3D11)」/「127.0.0.1:61751」，物理 39px，灰度口径）：
///
/// | | 字面宽 | Σ墨 | 实心/墨 | 过渡/墨 |
/// |---|---|---|---|---|
/// | 浏览器 `font-weight:600`（真粗体面） | **258** | 3222 | 0.731 | 0.228 |
/// | 霜天 SemiBold（合成加粗，修前） | 247 | 2800 | 0.688 | 0.250 |
/// | 霜天 SemiBold（真粗体面，修后） | 258 | 3800 | 0.748 | 0.204 |
///
/// 两个关键事实：① 浏览器的 600 与 700 **逐像素相同**（它把 600 吸到 Bold 面），
/// 与 400/500（常规面，字面宽 244）**明显不同**——即参照系里 SemiBold 就是真粗体；
/// ② 合成加粗只加墨、**不改字面宽**（247 vs 参照 258），所以字看着「胖而糊」
/// （过渡带 0.250 比参照宽，实心率仍低 6%），而真粗体面的三个量同时朝参照靠。
///
/// 探不到真粗体面时 `find_face` 自动回退常规面，**此时不再用合成加粗补足**：
/// 该字重退化为 Regular。这是有意的取舍（见 `embolden_radius` 的注释）：
/// **宁可不粗，不要脏**。
[[nodiscard]] inline auto prefers_real_bold(FontWeight weight) noexcept -> bool {
  return weight == FontWeight::Bold || weight == FontWeight::SemiBold;
}

}  // namespace st::ui
