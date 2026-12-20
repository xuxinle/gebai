#pragma once

/// 文本整形与渲染：字体回退链（拉丁 → CJK → 符号）、度量、绘制、折行、省略。
///
/// **DPI 策略（关键）**：
/// - 排版（`measure`/`shape`/`wrap`）一律在**逻辑单位**下进行，与 DPI 无关 —— 布局稳定；
/// - 绘制时字形按 **物理分辨率** 栅格化（`画布 device_scale × supersample`），因此 2x/HiDPI 屏上
///   字形边缘同样锐利（覆盖率在物理像素空间计算，非放大插值）；
/// - 字形位图按 `(face, glyph, 物理尺寸, 超采样)` 缓存，命中为常数时间。

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/core/error.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/font.hpp"

namespace st::text {

/// 字形位图**未命中路径**（CPU 栅格化）的累计纳秒与次数。
///
/// 消费者是控制通道的 `metrics`（`glyph_raster_ms` / `glyph_raster_count`）：
/// 有了这个数就能一次分清「这一帧贵在哪一层」。实测（真窗口 GPU、滚到新一屏）：
/// paint 270ms 中 CPU 栅格化约 200ms（~500 个新汉字），其余是绘制与上传。
///
/// 用 `std::atomic` 而不是裸 `std::int64_t`：栅格化发生在**任意**绘制线程，
/// 而 `metrics` 在控制通道线程里读+清零——并发读写非原子变量是数据竞争（UB）。
/// 用 `inline` 变量而不是 `extern` + `.cpp` 定义：让它在头里就完成定义，
/// 避免“声明与定义分居两处”的漏定义风险（C++17 起 `inline` 变量就是为此存在）。
inline std::atomic<std::int64_t> g_raster_ns{0};
inline std::atomic<std::int64_t> g_raster_count{0};

/// 字形类：**覆盖率分档**的维度。
///
/// 为什么需要它（2026-10-06 实测）：全量逐字形与真窗口浏览器比对后发现——在
/// **应用默认档**（拟合 light + 墨量补偿 + 笔画加墨）下，字母类的墨量比已经在
/// **0.94~0.96**（判定为"已对齐"，用户明确要求**不要动**），而**数字类只有 0.88~0.92**，
/// 且在 10/11/12/13px 上**符号一致**（四个字号都偏轻）。
/// 实测（只压 γ、其余档位不动）：**γ≈0.90 让数字落到 0.963~0.978**，
/// 而同批字母只从 0.939~0.961 抬到 0.999~1.016（过冲 2%）——
/// 全局 γ 做不到"只抬数字、不动字母"，所以需要**按类**这一层。
///
/// 判据用**字符类**而不是字号：实测各字类的偏差**在各自字号范围内恒定**
/// （数字、字母、汉字三条线各自成立），所以"按类"才是正确的分档维度
/// （"按字号分档"那条已被 DESIGN §4.3.7.17 的标定证明不成立）。
///
/// 汉字单独成类（2026-10-06 加）：用**一行一字**的专项页测得它在 10~20px 上
/// **稳定偏轻 5~7%**（总墨量比 0.929~0.949），且复杂字比简单字更轻
/// （复杂 0.90~0.93、简单 0.93~1.02）。它此前被并进 `Default`（连同标点/符号），
/// 而这两者的观感诉求不同，所以拆开各定一档。
enum class GlyphClass : std::uint8_t {
  Default,   ///< 其它一切字形（标点、符号…）
  Digit,     ///< ASCII 数字 `0`~`9`
  Letter,    ///< ASCII 拉丁字母 `A`~`Z` / `a`~`z`
  Han,       ///< CJK 汉字（含扩展 A/B 与兼容区）
};

/// 字形类的数量（用于按类保存覆盖参数的数组下标）。
inline constexpr std::size_t kGlyphClassCount = 4;

/// 类 → 数组下标。
[[nodiscard]] constexpr auto glyph_class_index(GlyphClass glyph_class) noexcept -> std::size_t {
  return static_cast<std::size_t>(glyph_class);
}

/// 码点 → 字形类（ASCII 数字单独一类，其余归 `Default`）。
[[nodiscard]] auto glyph_class_of(char32_t codepoint) noexcept -> GlyphClass;

// ── 字形的整数落点与亚像素相位（Skia 的 `SkPackedGlyphID` 语义）──────────

/// 相位档数（2 bit → 横纵各 4 档，1/4 物理像素），即 Skia 的 `kSubPixelPosLen = 2`。
inline constexpr int kSubpixelSteps = 4;

/// 笔位加上的**半相位格**（Skia 的 `SkPackedGlyphID::kSubpixelRound`，
/// `SkGlyph.h:70-71`：`1 / (1 << (kSubPixelPosLen + 1))` = 1/8）。
inline constexpr float kSubpixelRound = 1.0f / 8.0f;

/// 笔位 → { 整数落点, 亚像素相位(0~3) }。**这是全引擎唯一的定义处**。
///
/// 三步与 Skia 逐条对应（`SkGlyphRunPainter.cpp:129-150`）：
///
///   ① 笔位**加** `kSubpixelRound`（半个相位格）——源码注释写得很直白：
///      "Add the rounding constant halfSampleFreq, so we just need to floor"；
///   ② **floor** 得整数落点（`SkScalarFloorToScalar(mappedPos)`）；
///   ③ 相位 = 加法后坐标的**小数部分 × 4 截断**（`(int)(x * magicX)`，
///      `SkGlyph.h:186`）——不是四舍五入。
///
/// ① 与 ③ 必须**同源**：加法后的小数部分落在 `[1/8, 5/8)`，量化成相位就是 `[0, 1/2]`，
/// 于是“整数落点 + 相位偏移”与真实笔位的差始终在 ±1/8 物理像素以内。
///
/// ⚠ 两边不自洽的后果（2026-12-03 实测）：落点用 `lround` 而相位用 `lround(frac*4)`，
/// 小数部分在 `[0.5, 0.95)` 的字形落点进位、相位却是 0，**每个字向右偏 0.05~0.5px**
/// （平均 +0.33px），字距跳幅 1.2px——比完全不做相位定位（0.95px）还差。
/// 回归：`tests/text_placement_phase_test.cpp`。
struct GlyphPlacement {
  int x{0};  ///< 整数物理像素落点（与位图的 `offset_x` 相加得绘制起点）
  int y{0};  ///< 同上，纵向
  int subpixel_x{0};
  int subpixel_y{0};
};

/// 单轴量化（横向与纵向用同一口径，但各自独立调用）。
[[nodiscard]] constexpr auto quantize_axis(float pen, int& placement) noexcept -> int {
  const float rounded = pen + kSubpixelRound;
  placement = static_cast<int>(std::floor(rounded));
  const float frac = rounded - std::floor(rounded);
  return static_cast<int>(frac * 4.0f) & 3;
}

/// 笔位 → 落点 + 相位。绘制路径与量尺/用例都调它，**不各自复刻**。
[[nodiscard]] constexpr auto place_glyph(float pen_x, float pen_y) noexcept -> GlyphPlacement {
  GlyphPlacement out{};
  out.subpixel_x = quantize_axis(pen_x, out.x);
  out.subpixel_y = quantize_axis(pen_y, out.y);
  return out;
}

struct TextRun {
  const FontFace* face{nullptr};  ///< 非拥有（指向 FontStack 内的 face）
  GlyphId glyph{0};
  std::uint32_t codepoint{0};
  /// 该字形所属的**覆盖率类**（ASCII 数字单独一类）。整形时定好、**绘制时照它取位图**
  /// ——这一条漏了，"按类覆盖 γ"就只在诊断接口上生效、实际绘制仍用默认档。
  GlyphClass glyph_class{GlyphClass::Default};
  float x{0.0f};        ///< 逻辑单位：相对行首的笔位
  float advance{0.0f};  ///< 逻辑单位
};

/// 整形后的文本（逻辑单位）。
struct ShapedText {
  std::vector<TextRun> runs{};
  float width{0.0f};
  float ascent{0.0f};
  float descent{0.0f};
  float line_height{0.0f};
};

/// 字体回退链：按顺序查找首个覆盖该码点的 face。
/// 字形角色：同一段文本可以要求"正文字体"或"等宽字体"。
///
/// 存在的理由：代码（Markdown 代码块 / 行内码）必须对齐——等宽字体里 `i` 与 `M` 同宽，
/// 用比例字体渲染代码会让缩进与列对齐全部失真。
/// 回退策略：等宽库里找不到该码点时**回退到正文字体**（汉字在多数等宽字体里没有，
/// 而中文代码注释必须能显示——宁可混排，不可缺字）。
enum class FontRole : std::uint8_t { Proportional, Monospace };

/// 字体回退链：按顺序查找首个覆盖该码点的 face。
class FontStack {
 public:
  /// `mono_faces` 可以为空：此时等宽角色完全回退正文字体（代码块仍可读）。
  /// `mono_faces` 可以为空；`bold_faces` 为空时粗体回退常规库（此时由调用方决定
  /// 是否再用合成加粗补足——`App` 的做法是：没有真粗体面才用合成加粗）。
  explicit FontStack(std::vector<FontFace> faces, std::vector<FontFace> mono_faces = {},
                     std::vector<FontFace> bold_faces = {});

  /// 系统默认回退链（内置 Inter + 汉字首选 Noto → 平台回退）。
  /// @return 失败：`NotFound` 未找到任何可用字体。
  [[nodiscard]] static auto system_default() -> Result<FontStack>;
  /// 显式指定字体文件（按给出顺序即回退优先级）。
  [[nodiscard]] static auto from_files(const std::vector<std::string>& paths) -> Result<FontStack>;

  /// 覆盖该码点的 face（无覆盖返回 nullptr）。
  [[nodiscard]] auto find_face(char32_t codepoint) const -> const FontFace*;
  /// 按角色选 face：`Monospace` 优先等宽库，找不到则**回退正文字体**。
  [[nodiscard]] auto find_face(char32_t codepoint, FontRole role) const -> const FontFace*;

  /// **粗体面**版本的查找：`bold=true` 且粗体库里有该码点时用它，否则回退常规库。
  ///
  /// 为什么要有独立的粗体库（2026-10-04 实测）：此前框架**没有独立字重的字体面**，
  /// 粗体靠**合成加粗**（同一轮廓沿水平平移后重复填充）——结果是用户看到的
  /// 「中文粗体有点糊、英文不够均匀锐利」。把字体栈指向系统里**真实的**粗体面
  /// （`msyhbd.ttc` / `segoeuib.ttf`）后实测：中文过渡带 0.246→**0.155**（锐 37%），
  /// **英文字间离散 14.1%→0.0%**，英文过渡带 0.204→0.131。
  /// 真粗体的笔画与相位是**设计出来的**，不需要靠 smear 去撑。
  [[nodiscard]] auto find_face(char32_t codepoint, FontRole role, bool bold) const
      -> const FontFace*;
  /// 是否探测到粗体库（没有时粗体沿用常规面 + 合成加粗，调用方可如实告知）。
  [[nodiscard]] auto has_bold() const noexcept -> bool { return !bold_faces_.empty(); }
  [[nodiscard]] auto bold_faces() const noexcept -> std::span<const FontFace> {
    return bold_faces_;
  }
  /// 是否真的探测到等宽字体（没有时等宽角色 = 正文字体，调用方可如实告知）。
  [[nodiscard]] auto has_monospace() const noexcept -> bool { return !mono_faces_.empty(); }
  [[nodiscard]] auto primary() const -> const FontFace& { return faces_.front(); }
  [[nodiscard]] auto faces() const noexcept -> std::span<const FontFace> { return faces_; }
  [[nodiscard]] auto monospace_faces() const noexcept -> std::span<const FontFace> {
    return mono_faces_;
  }
  [[nodiscard]] auto empty() const noexcept -> bool { return faces_.empty(); }

  /// 供渲染器使用的共享字节大小（缓存键的一部分）。
  [[nodiscard]] auto fingerprint() const noexcept -> std::uint64_t { return fingerprint_; }

 private:
  std::vector<FontFace> faces_{};
  /// 等宽库（代码用）。可以为空——没探到等宽字体时等宽角色完全回退正文字体。
  std::vector<FontFace> mono_faces_{};
  /// 粗体库。可以为空——没探到粗体面时粗体回退常规库（并可由调用方合成加粗）。
  std::vector<FontFace> bold_faces_{};
  std::uint64_t fingerprint_{0};
};

/// 文本渲染器：整形 + 度量 + 绘制（带字形位图缓存）。
class TextRenderer {
 public:
  explicit TextRenderer(const FontStack& stack, float supersample = 1.0f);
  ~TextRenderer();
  TextRenderer(const TextRenderer&) = delete;
  auto operator=(const TextRenderer&) -> TextRenderer& = delete;

  /// 整形（逻辑单位；`role` 选字体库，代码用 `Monospace`）。
  [[nodiscard]] auto shape(std::string_view utf8, float size,
                           FontRole role = FontRole::Proportional, bool bold = false) const
      -> ShapedText;
  /// 整形（共享指针版：命中缓存零拷贝；调用方可持有到缓存淘汰之后）。
  [[nodiscard]] auto shape_cached(std::string_view utf8, float size,
                                  FontRole role = FontRole::Proportional, bool bold = false) const
      -> std::shared_ptr<const ShapedText>;
  /// 度量：宽 × 行高（逻辑单位）。
  [[nodiscard]] auto measure(std::string_view utf8, float size,
                             FontRole role = FontRole::Proportional) const -> math::Size;
  [[nodiscard]] auto measure_width(std::string_view utf8, float size,
                                   FontRole role = FontRole::Proportional) const -> float;
  /// 宽度缓存的**命中/未命统计**（自构造起到现在）。
  ///
  /// 为何要暴露它（可观测性）：缓存策略是否正确**只能用命中率证**——
  /// 计时在共享/负载波动的机器上噪声极大（同一个实现可能时快时慢），写成回归断言
  /// 会时红时绿。而“命中率跌到 0”是缓存被全清的确定性指纹：实测踩到的缺陷正是
  /// `if (size > N) clear();` 让超过 N 行的文档变成“每次重算 → 全清 → 下次全部重算”，
  /// 当时**无法用一个稳定断言把它钉住**（试过耗时比，不可靠）。
  ///
  /// 返回 `(hits, misses)`。
  [[nodiscard]] auto width_cache_stats() const -> std::pair<std::size_t, std::size_t>;

  /// **字形位图缓存**的命中/未命统计（自构造起到现在）。
  ///
  /// 为何单独暴露它（2026-12-04 实测驱动）：排查「中文文档滚动 130~230ms」时，
  /// `draw` 内耗时占 93%，但**无法判断是"位图没命中、每帧重栅格化"还是
  /// "命中率高但单次本来就贵"**——两种根因的修法完全相反（前者调缓存，
  /// 后者优化栅格化）。加了这个统计一次就分清。
  ///
  /// 返回 `(hits, misses)`。
  [[nodiscard]] auto glyph_cache_stats() const -> std::pair<std::size_t, std::size_t>;
  /// 当前字形位图条目数（诊断：与 `glyph_cache_stats` 合看能判断是否被 LRU 挤压）。
  [[nodiscard]] auto glyph_cache_entries() const -> std::size_t;
  [[nodiscard]] auto line_height(float size) const -> float;
  /// 基线相对行顶的偏移（逻辑单位）。
  [[nodiscard]] auto ascent(float size) const -> float;

  /// **墨迹区**：`utf8` 实际画出来的部分相对基线的上下边界（正值，逻辑单位）。
  ///
  /// 垂直居中的正确依据。`line_height` 与 `ascent` 都是**行盒**度量，含字体预留的
  /// 头尾空间：实测 DejaVu Sans 的 `hhea` 给出 `ascender = 0.928em` /
  /// `descender = 0.236em`，而 `H` 的墨迹只有 `cap height = 0.729em`
  /// （`x` 更低，`x-height = 0.547em`）。按行盒居中会把文字推下 2~3px。
  ///
  /// 无字形可量（空串/无字体覆盖）时返回 `nullopt`，调用方应退回行盒居中。
  struct InkMetrics {
    float above{0.0f};  ///< 墨迹顶到基线的距离
    float below{0.0f};  ///< 基线到墨迹底的距离
  };
  [[nodiscard]] auto ink_metrics(std::string_view utf8, float size,
                                 FontRole role = FontRole::Proportional) const
      -> std::optional<InkMetrics>;
  /// `draw` 真正使用的**基线位** = 该文本**跨 run 的最大 ascender**
  /// （与 `shape()` 里的 `shaped.ascent` 同源，只是这里不建整形结果）。
  ///
  /// 中英混排时它与 `ascent(size)`（主面）**不等**：汉字回退到 CJK 面，
  /// 而 CJK 面的 ascender 明显更大——用它做垂直对齐才有意义。
  [[nodiscard]] auto shaped_ascent(std::string_view utf8, float size,
                                   FontRole role = FontRole::Proportional) const -> float;

  /// 绘制：`origin` 为**逻辑坐标**下的行左上角；字形按画布 DPI 物理栅格化。
  ///
  /// `embolden` 为合成加粗的**笔画外扩半径（物理像素）**，0 = 不加粗。
  /// 存在的理由：框架没有独立字重的字体面（字体栈是单面的），而界面里的标题/按钮/
  /// 大数字都标了非 Regular 字重——不提供这条路，「字重」就只是一个落不到像素上的属性
  /// （实测：`Element::paint_text` 原先完全不读 `style_.font_weight`，
  /// SemiBold 与 Regular 渲染逐像素相同）。
  /// 做法与 Skia `SkFont::setEmbolden` / `FT_GlyphSlot_Embolden` 同一取向：
  /// 同一份轮廓沿水平正方向按**采样格**平移后重复填充，再一起栅格化。  /// `embolden` 为**合成加粗的笔画外扩半径（物理像素）**，0 = 不加粗。
  ///
  /// 用**步数**而不是像素半径作为渲染器接口：步数是整数，能直接进缓存键，
  /// 也能保证平移落在采样格上（像素半径在两种模式下换算出的格宽不同，
  /// 由 `embolden_steps()` 统一换算）。
  /// `bold=true` 时**优先用真粗体字体面**（见 `FontStack::find_face(…, bold)`）——
  /// 实测比合成加粗锐 36~37%，并把英文字间离散从 14.1% 降到 **0%**；
  /// 探不到真粗体面时自动回退常规面（此时 `embolden` 仍可按需叠加）。
  /// 等宽文本的**像素吸附**策略（`draw` 的最后一个参数）。
  ///
  /// 为什么需要它（2026-12-04 实测驱动）：字形位图缓存键含亚像素相位（4×4）。
  /// 等宽字体字符 advance 恒定，但那个常量在物理像素上通常不是整数——实测
  /// `font_size 13.95 × DPI 1.5` 时字符宽 **12.8769 px**（小数 0.8769），
  /// 相位每字符漂 0.8769、周期约 8 字符，于是**同一个汉字在一行里要建 5~8 份位图**：
  /// `CONVENTIONS.md` 的 795 个唯一字形产生 **3858 份**位图，一屏未命中 1177 次，
  /// 首访 270 ms 里 93% 是重复栅格化。
  ///
  /// 吸附后同行相位恒定 ⇒ 每字形只需一份。实测（同文件滚 5 屏）：
  /// | | 墙钟 | 栅格化 | 位图数 |
  /// |---|---|---|---|
  /// | 关（相位漂移） | 1377 ms | 1129 ms | 4820 |
  /// | 开（像素吸附） | **498 ms** | **333 ms** | **1193** |
  ///
  /// 代价：字符间距吸附到整数物理像素，整行累计宽度最多偏离 ~0.5 px/字符。
  /// 等宽场景（代码/终端）这反而**更规整**（列对齐是硬需求）；比例字体**不能用**
  /// （逐字符宽度本来不同，量化会破坏字距）。
  ///
  /// 为何是**逐调用**参数而不是渲染器的全局开关：同一份界面里常常同时有代码与
  /// 排版文本（Markdown 预览的代码块与正文、裁云的字幕脚本与 UI），
  /// 全局开关必然误伤；而组件粒度也表达不了"同一组件内两种文本"。
  enum class PixelSnap : std::uint8_t {
    Off,  ///< 不吸附（缺省；比例字体与普通界面文本走这里）
    On,   ///< 落点吸附到物理像素整数倍（等宽文本专用）
  };

  auto draw(raster::Surface& canvas, std::string_view utf8, math::Point origin, float size,
            math::Color color, FontRole role = FontRole::Proportional,
            float embolden = 0.0f, bool bold = false,
            PixelSnap pixel_snap = PixelSnap::Off) const -> Status;

  /// 折行（按空格与 CJK 断点；返回各行原文区间）。
  [[nodiscard]] auto wrap(std::string_view utf8, float size, float max_width) const
      -> std::vector<std::string_view>;
  /// 截断加省略号（保留**头部**）。
  [[nodiscard]] auto ellipsize(std::string_view utf8, float size, float max_width) const
      -> std::string;
  /// 中段省略（保留头尾两段）——路径专用（见 `TextPort::ellipsize_middle`）。
  [[nodiscard]] auto ellipsize_middle(std::string_view utf8, float size,
                                      float max_width) const -> std::string;
  /// 单个字符的推进宽度（用于光标定位）。
  [[nodiscard]] auto advance_of(char32_t codepoint, float size,
                                FontRole role = FontRole::Proportional) const -> float;
  /// 光标 x 偏移（逻辑单位）。
  [[nodiscard]] auto cursor_x(std::string_view utf8, float size, std::size_t codepoint_index) const
      -> float;
  /// 命中测试：给定局部 x 求最近的码点索引。
  [[nodiscard]] auto index_at_x(std::string_view utf8, float size, float local_x) const
      -> std::size_t;

  void set_supersample(float factor);
  [[nodiscard]] auto supersample() const noexcept -> float { return supersample_; }

  /// **亚像素（LCD）文字渲染开关**。
  ///
  /// 开启后字形按 **3× 水平超采样**光栅化，再按每像素的 R/G/B 三个子像素分别聚合出
  /// 覆盖率（等价于 FreeType 的 `FT_RENDER_MODE_LCD`）：水平分辨率变成 3 倍，
  /// 笔画边缘能落在 1/3 像素上（带 RGB 彩边）——这是桌面系统文字“看着锐”的来源。
  /// 关闭 = 灰度抗锯齿：像素对像素可与截图/回归断言直接比对。
  ///
  /// **位图网格与开关无关**：两种模式算出的 `width/height/offset_x/offset_y` 完全相同，
  /// 所以开与关只改变边缘合成方式，不会让文字挪位（排版稳定是硬约束）。
  /// 缓存键含模式位：两种位图**共存而不混淆**（切换无需清缓存）。
  ///
  /// 写配置与后台预热的读同受 `cache_->mutex` 保护（实现见 `text.cpp`）。
  void set_subpixel(bool enabled) noexcept;
  [[nodiscard]] auto subpixel() const noexcept -> bool { return subpixel_; }




  /// Skia 管线的对比度系数（`SK_GAMMA_CONTRAST`，取值 `[0, 1]`，默认 0.5）。
  /// 它进缓存键：不同 contrast = 不同 LUT = 不同位图。
  ///
  /// ⚠ **它只作用于亮底**。Skia 的 `adjustedContrast = contrast · linDst`
  /// （`linDst = to_luma(1 − 文字色)`），暗底白字的 `linDst ≈ 0.004`，于是对比度
  /// 被衰减到几乎为零——实测暗底 0.5 → 0.9 墨量只动 0.1%（噪声级），连**负值**
  /// 也毫无效果。要调暗底笔画的浓淡，用 `set_coverage_gamma`（那条路只动暗底）。
  void set_coverage_contrast(float contrast) noexcept;
  [[nodiscard]] auto coverage_contrast() const noexcept -> float { return coverage_contrast_; }

  /// LUT 的 gamma 指数（Skia 的 `SK_GAMMA_EXPONENT`）：`0` = sRGB 传递函数（默认），
  /// `1` = 线性光，其余按幂函数理解。取值夹在 `[0, 4]`。
  ///
  /// ⚠ **它是调暗底笔画浓淡的那条路**：与 `set_coverage_contrast` 恰好相反，
  /// gamma 在暗底上作用显著、在亮底上影响有限。实测（墨量积分，亮/暗分别 0.7/0.5
  /// 对比度）：
  ///
  /// | gamma | 亮底 #141418/#F4F5F9 | 暗底 #F2F2F5/#0B0B0E |
  /// |---|---|---|
  /// | 0（sRGB，默认） | 0.592 | 0.514 |
  /// | 1.0 | 0.765 | **0.323** |
  /// | 2.0 | 0.618 | **0.486** |
  /// | 2.6 | 0.553 | 0.551 |
  ///
  /// 两个旋钮**正交**：想「亮色加实」就抬 contrast，想「暗色减薄」就抬 gamma
  /// （暗底 gamma↑ 使中间调变浅）。它同样进缓存键（不同 LUT = 不同位图）。
  void set_coverage_gamma(float gamma) noexcept;
  [[nodiscard]] auto coverage_gamma() const noexcept -> float { return coverage_gamma_; }

  /// **LUT 之后的覆盖率 gamma**（`c^g`，默认 `1.0` = 不做任何事）。
  ///
  /// 为何需要它：Skia 的两个旋钮在暗底上都不可用——对比度被
  /// `adjustedContrast = contrast·linDst ≈ 0.004` 归零；gamma 一降到 1 以下
  /// 就撞进 sRGB 的线性分支（暗底墨量 −37%，字体直接变虚）。也就是说暗底
  /// **没有可用的中间档**。要「轻微打薄」，只能在这一层加一道后置曲线：
  ///
  /// | 后置 g | 墨量 | vs 原样 | 实心门槛 |
  /// |---|---|---|---|
  /// | **1.0（默认）** | 0.6900 | ±0 | 0.695 |
  /// | 1.10 | 0.6694 | −3.0% | 0.715 |
  /// | 1.20 | 0.6501 | −5.8% | 0.738 |
  /// | 1.30 | 0.6319 | −8.4% | 0.758 |
  ///
  /// ⚠ **这是 Skia 没有的一道工序**（Skia 的 LUT 输出直接就是覆盖率）。
  /// 所以默认值必须是 `1.0`，且 `1.0` 时**完全跳过**这一步——否则就是无声地
  /// 偏离了“复刻 Skia”这个前提，而那种偏离事后极难归因。
  void set_coverage_post_gamma(float gamma) noexcept;
  [[nodiscard]] auto coverage_post_gamma() const noexcept -> float {
    return coverage_post_gamma_;
  }

  /// 文字色 / 背景色（`0xRRGGBB`）。Skia 按**文字色**索引 LUT、
  /// 按 `dst = 1 − src`（感知反色）猜背景——与 `SkTMaskGamma::preBlend` 同口径。
  void set_text_colors(std::uint32_t text, std::uint32_t background) noexcept {
    text_color_ = text;
    background_color_ = background;
  }

  /// **笔画浓度调节**（stem darkening / thinning），默认 `1.0` = 关闭。
  ///
  /// ## 解决的是哪个问题
  ///
  /// 小字号下字形竖笔画只有 ~1 物理像素宽，无提示（hinting）时光栅器把它
  /// **摊到相邻两个像素**上，各拿 50~60% 覆盖率；查完 LUT 就是一片中间灰。
  /// 实测 13.5px 的 `M`：299 个墨迹像素里只有 **4 个**是实色（1.3%），
  /// 而同一个字形在 48px 下实色占 63%——这就是“字边缘发糊”的全部来源。
  ///
  /// ## 取值（**两个方向，1.0 在中间**）
  ///
  /// | 区间 | 含义 | 曲线 |
  /// |---|---|---|
  /// | `< 1.0` | **加墨**（笔画变实） | `1-(1-c)^(1/k)` |
  /// | `= 1.0` | 关闭 | 恒等 |
  /// | `> 1.0` | **减墨**（笔画变轻） | `c^k` |
  ///
  /// 两个方向在 `k=1` 处都退化为恒等，所以刻度是一条连续的线：
  /// `0.80` ↔ 加墨、`1.0` ↔ 不动、`1.25` ↔ 减墨。
  ///
  /// 为何不用同一公式把参数推过 1 来实现反方向：`1-(1-c)^k` 在 k>1 时
  /// **仍然是加墨**（只是越来越平），永远不会变成减墨——两个方向必须
  /// 以 `1-c` 翻转镜像。
  ///
  /// ## 方向由**文字色**自动判定
  ///
  /// `glyph_bitmap` 会按传入的 `text_color` 算感知亮度：深字加墨、亮字减墨。
  /// 所以宿主**不需要**按主题明暗传不同值（那样每新增一个主题变更入口都得
  /// 记得重施，漏一个就是“切了主题但墨量没变”）。
  ///
  /// 设置本函数（非 `1.0`）是**强制覆盖**自动判据，仅供现场对照/应急。
  ///
  /// ## 字号补偿（`glyph_bitmap` 内部）
  ///
  /// 两个方向**都**按字号调，且目标一致：小字多调、大字归原版。
  /// 大字笔画已够宽（≥20px 时竖笔约 2 像素），不需要干预；小字笔画糊在
  /// 一起分不清，才需要拉开对比。
  ///
  /// | 文字色 | 参数 | 小字（sf=0.80） | 大字（sf=1.00） |
  /// |---|---|---|---|
  /// | 深字 | `0.80 × sf` | 0.640（加更多） | 0.800 |
  /// | 亮字 | `1.00 / sf` | **1.250**（减更多） | **1.000（原版）** |
  ///
  /// 一个方向乘、一个方向除，是因为 `k → 1` 才是“不调”——参数要往 1 靠。
  ///
  /// ## 为何默认关
  ///
  /// 它是**观感取向**的调整，不是正确性修复。默认 `1.0` 保持“复刻 Skia”
  /// 的口径不变，由 `glyph_bitmap` 按文字色自动判定方向与强度。
  ///
  /// 实现放在 `.cpp`（而不是内联）：它要清字形缓存。
  void set_stem_darkening(float exponent) noexcept;

  /// **亚像素 FIR 核选择**：`< 0.5` 用窄核，`≥ 0.5` 用原版 Skia 核（默认 `1.0`）。
  ///
  /// ## 两套核的差别
  ///
  /// LCD 亚像素渲染的横轴是 **4 采样/像素 + 12 项高斯 FIR**。原版核
  /// （`skia::kFirCoefficients`）的 σ≈1.67 采样（0.42 像素），是一个明显的
  /// **横向模糊核**：每个输出像素读到左右各 1 个像素的邻近采样。
  ///
  /// 实测对比 VSCode（DirectWrite）：同一段文字下 gbcode 的墨迹总量多 7%、
  /// 实心像素占比低 2.4 个百分点——多出来的全是中间调灰边，观感是
  /// “通体发光、没有一段干净的白”。
  ///
  /// 窄核（`skia::kFirCoefficientsNarrow`）三处收紧：
  ///   · σ 0.90（扩散减半）；
  ///   · 三通道中心间距 0.90（色边变窄）；
  ///   · 总和 0x100（去掉原版那 6.25% 的“墨水扩散”）。
  ///
  /// ## 为何是“换核”而不是“混合”
  ///
  /// 早先这里做的是“FIR 结果与本像素采样线性混合”，**实测作用不大**：
  /// 它只是把已扩散的灰边往回收一点，而卷积形状没变——中心峰值依旧不够高。
  /// 直接换一套更窄的系数才能让 1 像素宽的笔画真正打满。
  ///
  /// ## 亮/暗各自一档
  ///
  /// 与浓度同理：暗底的亮字与白底的深字观感需求不同，同一个核宽在一侧合适、
  /// 另一侧就偏硬或偏糊。所以这里存**两个值**，由 `glyph_bitmap` 按实际
  /// 文字色（感知亮度）选——与浓度的判据完全一致，不会出现“墨量变了核宽没变”。
  ///
  /// ## 与笔画浓度的区别
  ///
  /// · 浓度（`set_stem_darkening`）改**深浅**——把中间调抬高或压低；
  /// · 核宽改**几何**——决定笔画边缘扩散多宽。
  ///
  /// `light` / `dark` 都是 `0`（最窄，σ≈0.90）到 `1`（原版 Skia，σ≈1.67）。
  void set_subpixel_sharpness(float light, float dark) noexcept;

  /// 亮字侧核宽（深字在亮底用另一档，见 `set_subpixel_sharpness`）。
  [[nodiscard]] auto subpixel_sharpness() const noexcept -> float {
    return subpixel_sharpness_light_;
  }
  /// 暗字侧核宽。
  [[nodiscard]] auto subpixel_sharpness_dark() const noexcept -> float {
    return subpixel_sharpness_dark_;
  }

  [[nodiscard]] auto stem_darkening() const noexcept -> float { return stem_darkening_; }





  [[nodiscard]] auto stack() const noexcept -> const FontStack& { return *stack_; }
  /// 合成加粗的**档位数**（`embolden_steps` 的上限）。
  ///
  /// 单位是**采样格**，不是物理像素：亚像素 + supersample=2 时一个采样格只有
  /// 1/6 物理像素。上限取 16 才能覆盖最大的 Bold（1/24 em）在 48px 上的外扩量；
  /// 它只是防荒唐值的护栏，实际步数由 `embolden_steps(radius)` 算出。
  static constexpr int kMaxEmboldenSteps = 16;
  /// 把「合成加粗半径（**物理像素**）」换算成当前模式下可生效的**采样格步数**。
  [[nodiscard]] auto embolden_steps(float pixel_radius) const noexcept -> int;
  /// 字形位图缓存条目数（诊断用）。
  [[nodiscard]] auto cache_entries() const noexcept -> std::size_t;

  /// 字形覆盖率位图。
  ///
  /// 与 `glyph_bitmap_of` 一起**公开**：字形位图是"字对不对"的第一现场，
  /// 藏在私有实现里就只能靠截图比对，写不成可重复的检查。
  struct GlyphBitmap {
    int width{0};
    int height{0};
    int offset_x{0};  ///< 相对笔位的物理像素偏移（左上角）
    int offset_y{0};  ///< 相对基线的物理像素偏移（向上为负）
    /// 通道布局（与 `coverage` 的长度一一对应）：
    /// `Grayscale` = `width×height` 项；`Lcd` = `width×height×3` 项（像素内 R→G→B 交错）。
    /// 它同时是**混合公式的开关**：调用方必须把它原样交给 `blend_coverage_bitmap`。
    raster::CoverageFormat format{raster::CoverageFormat::Grayscale};
    std::vector<float> coverage{};  ///< 物理像素覆盖率（已按超采样下采样）
    /// 该字形的**稳定身份**（face + 字形号 + 字号档 + 超采样）。
    ///
    /// 为什么必须带上它：GPU 后端要把覆盖率上传成纹理并缓存，而缓存键若用
    /// "位图地址"就不成立——字体引擎的缓存会被清空（超过上限时 `clear()`），
    /// 位图内存随之释放并被**新字形复用同一地址**，于是 GPU 端"按地址命中"
    /// 会把上一个字形的纹理当成这个字形的。实测症状就是界面文字间歇性地变成别的字。
    /// 稳定身份不受内存生命周期影响，重算同一个字形得到同一个键。
    std::uint64_t cache_key{0};
    /// 位图原点在**采样空间**的坐标（= 输出像素 X 平均的采样列起点）。
    ///
    /// 本字段存在的唯一理由是**可断言性**：该值必须是 `supersample` 的整数倍
    /// （否则输出像素平均的采样窗口横跨两个物理像素，等于把墨迹糊开），
    /// 而不看内部值就无法写出钉住它的回归测试——实测踩到过
    /// 「凭外观写的测试回退修复后依然全绿」。
    int origin_x{0};
    int origin_y{0};
  };

  /// 彩色字形（`COLR` v0 分层）开关；默认**开**。
  ///
  /// 关掉 = 回到“单色轮廓”的旧行为（`ST_TEXT_COLOR_EMOJI=0`）。
  /// 保留这个旋钮是因为彩色与单色是**两种产品取向**（单色 emoji 跟主题色走，
  /// 与周围文字协调；彩色 emoji 信息更丰富但会跳出主题色板），
  /// 而观感取舍需要能一次切换对比，而不是改代码重编。
  void set_color_emoji(bool enabled) noexcept { color_emoji_ = enabled; }
  [[nodiscard]] auto color_emoji() const noexcept -> bool { return color_emoji_; }

  /// 取某个**码点**的字形位图（公开的诊断入口）。
  ///
  /// 用途：验证“字形没有被裁切”——位图四周必须留白，墨迹一旦贴边就说明包围盒
  /// 算小了（曲线极值被切掉），而**字宽不变**（advance 不受影响）→ 现象就是
  /// “排版完好、字却变了样”。返回 `nullptr` 表示该码点在字体栈里没有对应字形。
  /// `bold=true` 时**用真粗体字体面**（见 `FontStack::find_face(…, bold)`）。
  ///
  /// ⚠ `text_color` 是**语义必需**项（不是提示）：Skia 的覆盖率校正表按
  /// **文字色**挑桶（`SkMaskGamma::preBlend`），于是同一字形在深色/浅色文字下是
  /// **两份不同的位图**。缺省黑色（桶 0）= 深字压亮底的那套曲线，与历史行为一致。
  [[nodiscard]] auto glyph_bitmap_of(char32_t codepoint, float pixel_size,
                                     FontRole role = FontRole::Proportional,
                                     int embolden_steps = 0, bool bold = false,
                                     std::uint32_t text_color = 0x000000U) const
      -> std::shared_ptr<const GlyphBitmap>;

  /// 同上，但指定**亚像素相位**（0~3，单位为 1/4 物理像素）。
  /// 相位是同一字形的不同位图（见私有 `glyph_bitmap` 的说明），公开入口留给
  /// 量尺与回归用例——绘制路径自己按笔位小数部分算相位，不经过这里。
  [[nodiscard]] auto glyph_bitmap_of_phase(char32_t codepoint, float pixel_size, int subpixel_x,
                                           int subpixel_y,
                                           FontRole role = FontRole::Proportional,
                                           int embolden_steps = 0, bool bold = false,
                                           std::uint32_t text_color = 0x000000U) const
      -> std::shared_ptr<const GlyphBitmap>;

  /// **预热**一段文本用到的全部字形位图（不绘制、不碰任何 `Surface`）。
  ///
  /// 用途：把「首次看到才栅格化」的成本从**用户可见的绘制帧**挪到**空闲时**。
  /// 这是设计原则「数据可以后台更新，画面只实时渲染可见的」在字体这一层的直接应用。
  ///
  /// 实测依据（2026-12-04，真窗口 D3D11）：
  /// · 画廊各页**全部常驻**（`set_visible` 切换），但**首次显示某页要 262~793 ms**，
  ///   其中 `paint` 占 95%+、`layout` 只 2 ms —— 就是首次字形栅格化；
  ///   同一页再次显示只要 **25~52 ms**（已命中缓存）。
  /// · `gbcode` 滚到新的一屏：136 ms 里 78 ms 是栅格化。
  ///
  /// 做法：逐码点铺 `phases_x × phases_y` 个相位组合。
  ///
  /// **纵向相位为什么要铺**（实测教训，2026-12-04）：我第一版按「纵向不铺」实现，
  /// 结果预热 60 个位图后绘制又新建了 19 个——因为 `draw` 里的 `subpixel_y` 由
  /// **行基线的像素位置**决定（`baseline = (origin.y + ascent) × device_scale`，
  /// 再经 `place_glyph` 量化），这个值随行变化，不是 0。
  ///
  /// 所以调用方要么：
  /// · 传 `phases_y = 4`（全铺，预热成本 ×4，但最保险）；
  /// · 或者只传**该处排版真会遇到的**纵向相位（能从行基线的 `place_glyph` 反算）。
  ///
  /// 对 `PixelSnap::On` 的等宽文本，纵向基线与落点都吸附到整数像素 ⇒ `subpixel_y`
  /// 恒为 0，此时传 `phases_y = 1` 即可（`gbcode` 走这条）。
  ///
  /// 返回**实际新建的位图数**（命中已有缓存的不计）——调用方据此判断本轮预热
  /// 是否还有活、要不要继续切片（避免一口气卡住主线程）。
  ///
  /// 线程安全：内部走 `glyph_bitmap` 的同一条加锁路径（`cache_->mutex`）——
  /// 配置读取（`ConfigSnap`）与 `set_*` 的写入也都在该锁内，因此可与绘制并发、
  /// 也可与主线程调 `set_*`（切 DPI/主题）并发。
  /// `device_scale` 必须与**绘制路径**一致（`draw` 用 `size × device_scale` 算像素尺寸）。
  /// 传错的后果不是崩溃，而是**预热到另一个字号档的缓存里**——绘制时全部未命中，
  /// 表现为「预热跑完了却一点没快」。这个参数不能有默认值，正是为了让调用方
  /// 必须显式想一次「我的绘制用的是哪个 scale」。
  [[nodiscard]] auto warm_text(std::string_view utf8, float size, float device_scale,
                               FontRole role = FontRole::Proportional, bool bold = false,
                               std::uint32_t text_color = 0x000000U, int phases_x = 4,
                               int phases_y = 4) const -> std::size_t;

  /// 预热**单个码点**（`warm_text` 的细分入口，便于按预算切片的调度器）。
  /// `phases` 为要铺的横向相位数（1~4）；返回新建的位图数。
  [[nodiscard]] auto warm_codepoint(char32_t codepoint, float size, float device_scale,
                                    FontRole role = FontRole::Proportional, bool bold = false,
                                    std::uint32_t text_color = 0x000000U, int phases_x = 4,
                                    int phases_y = 4) const -> std::size_t;

  /// 彩色字形的一层（`COLR` v0 的层 + `CPAL` 颜色），带**已栅格化的覆盖率位图**。
  struct ColorGlyphLayer {
    std::shared_ptr<const GlyphBitmap> bitmap{};  ///< 该层的覆盖率（每层是字体里的另一个字形）
    math::Color color{0, 0, 0, 255};
    /// 该层用**文字色**而不是调色板色（`paletteIndex == 0xFFFF`）。
    bool use_text_color{false};
  };

  /// 取某个码点的**彩色分层**（带覆盖率位图；空表 = 该字形不是彩色字形）。
  ///
  /// 与 `glyph_bitmap_of` 的分工：那个只能回答“单色覆盖率长什么样”，
  /// 而彩色字形的覆盖面由**多层**叠成——只看单层会把“颜色不对”变成只能靠截图判的事。
  /// 返回顺序即绘制顺序（先画的在前）。
  ///
  /// 每层位图走**同一套**字形位图缓存（层本身就是字体里的另一个字形），
  /// 所以重复取同一字形是常数时间。
  [[nodiscard]] auto color_layers_of(char32_t codepoint, float pixel_size,
                                     FontRole role = FontRole::Proportional,
                                     int embolden_steps = 0, bool bold = false,
                                     std::uint32_t text_color = 0x000000U) const
      -> std::vector<ColorGlyphLayer>;

 private:
  /// 取字形覆盖率位图（按 face/字形/物理尺寸/超采样/**亚像素相位**/**文字亮度桶** 缓存）。
  /// 返回 `shared_ptr`：即使该条目随后被淘汰，调用方手里的位图依然有效
  /// （曾因缓存「插入后淘汰」并返回裸指针导致 use-after-free，见 text.cpp 注释）。
  ///
  /// `subpixel_x` / `subpixel_y` 是**已量化到 2 bit 的亚像素相位**（0~3，单位 1/4 物理像素），
  /// 按 Skia 的 `SkPackedGlyphID` 语义：同一字形的 4 个相位是**各自独立缓存**的位图。
  ///
  /// `text_color`（0xRRGGBB，**不含 alpha**）决定覆盖率查**哪一张校正表**（Skia 的
  /// `SkTMaskGamma::preBlend`：桶 = 通道值 >> 5，共 8 桶）——因此它必须进缓存键，
  /// 漏了就是“深色文字的位图被浅色文字拿去用”，表现为字重忽轻忽重。
  /// `glyph_class` 仅保留签名（Skia 管线不按字形类分档）。
  [[nodiscard]] auto glyph_bitmap(const FontFace& face, GlyphId glyph, float pixel_size,
                                  int embolden_steps, GlyphClass glyph_class = GlyphClass::Default,
                                  int subpixel_x = 0, int subpixel_y = 0,
                                  std::uint32_t text_color = 0x000000U) const
      -> std::shared_ptr<const GlyphBitmap>;
  /// 无缓存版整形（`shape_cached` 未命中时的计算体）。
  [[nodiscard]] auto shape_uncached(std::string_view utf8, float size, FontRole role,
                                    bool bold) const -> ShapedText;
  /// 淘汰超出预算的字形条目（**调用方须持有锁**，且在插入之前调用）。
  /// `incoming_bytes` 是即将插入条目的内存量——先腾出它的位置。
  void trim_cache(std::size_t incoming_bytes) const;

  const FontStack* stack_{nullptr};
  float supersample_{1.0f};
  /// 亚像素（LCD）渲染开关；默认**关**——灰度是可逐像素断言的参考口径。
  bool subpixel_{false};
  /// Skia 管线的对比度（`SK_GAMMA_CONTRAST`，默认 0.5）。
  float coverage_contrast_{0.5f};
  /// LUT 的 gamma 指数（`SK_GAMMA_EXPONENT`，默认 `0` = sRGB 传递函数）。
  ///
  /// 与对比度**正交**：对比度只作用于亮底（`adjustedContrast = contrast·linDst`
  /// 在暗底衰减到零），而 gamma 在暗底上作用显著——它是「暗底打薄」的通路。
  float coverage_gamma_{0.0f};
  /// LUT **之后**的覆盖率 gamma（`c^g`，默认 1.0 = 跳过）。
  ///
  /// 存在理由：暗底上 Skia 的两个旋钮都不可用（见 `set_coverage_post_gamma`），
  /// 而“轻微打薄”需要一个**平滑**的中间档。`1.0` 时整段计算被短路，
  /// 因此默认行为与复刻 Skia 的管线**逐字节一致**。
  float coverage_post_gamma_{1.0f};
  /// 笔画加墨的着色曲线幂（`1.0` = 关闭，见 `set_stem_darkening`）。
  ///
  /// 与 `coverage_post_gamma_` 分开成两个旋钮：后者是**主题级**的打薄/加实
  /// （亮暗底各自的观感校准），而本项只针对“小字号细笔画被摊开”这一个问题，
  /// 由宿主按 DPI 决定。两者存任一个都能过测，但语义混在一起就不可调了。
  float stem_darkening_{1.0f};
  /// **亚像素 FIR 核宽**：亮字侧 / 暗字侧各一档（见 `set_subpixel_sharpness`）。
  ///
  /// `0` = 最窄（σ≈0.90）、`1` = 原版 Skia（σ≈1.67）。两档由 `glyph_bitmap`
  /// 按实际文字色的感知亮度选，与浓度用同一套判据。
  float subpixel_sharpness_light_{1.0f};
  float subpixel_sharpness_dark_{1.0f};
  /// 文字色 / 背景色（用于索引 LUT 的亮度桶；默认黑字白底）。
  ///
  /// 口径是 **0xRRGGBB（不含 alpha）**——必须与 `MaskGamma::preblend` 的解析
  /// 一致（它按 `(rgb >> 16) & 0xFF` 取 R 通道）。
  ///
  /// ⚠ 这里曾写作 `0xFF000000` / `0xFFFFFFFF`（`0xAARRGGBB` 口径）：
  /// 于是缺省的“黑字” R 被读成 **0xFF**——落到了桶 7（亮字侧）而不是桶 0。
  /// 后果是灰度与亚像素两条路径查到了**不同的表**，同一字形两份墨量差 17.34%。
  /// 回归：`text_subpixel_ink_matches_grayscale`（现为 2.22%）。
  std::uint32_t text_color_{0x000000U};
  std::uint32_t background_color_{0xFFFFFFU};
  /// 彩色 emoji（`COLR` 分层）开关，见 `set_color_emoji`。
  bool color_emoji_{true};
  struct Cache;
  std::unique_ptr<Cache> cache_{};
};

}  // namespace st::text
