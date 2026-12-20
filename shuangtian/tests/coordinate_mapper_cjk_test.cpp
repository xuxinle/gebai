// 中文（宽字符）的坐标换算：X 必须用 `measure_width(前缀)`，不能用「列数 × char_width」。
//
// 这是一条**真实回退过**的钉子。用户报「有中文的行光标位置偏移」，
// 根因是 `column_to_x` 按「码点列 × char_width」估算，而绘制端按字体实际
// 字形宽度画——中文每字实际推进比 `char_width × 2` 小，偏移随中文字数
// 线性累积（实测 `ab中文cd` 行尾偏 ~6px）。
//
// ## 桩的纪律（`CONVENTIONS.md` §7.2）
//
// 桩**必须复现被测的那一段真实行为**：这里的桩刻意让中文推进宽度
// ≠ `char_width × 2`（取 1.4 倍）。若桩让两者相等，那么错误的
// 「列数 × char_width」实现也会判绿——那正是假绿的来源。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/text/coordinate_mapper.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/text_view.hpp"
#include "st/ui/text/text_port.hpp"

using st::ui::CoordinateMapper;
using st::ui::LayoutEngine;
using st::ui::TextView;
using st::ui::WrapMode;

namespace {

/// 最小文本端口：按**码点**累加推进宽度。
///
/// * ASCII 推进 = `char_width`
/// * 中文（3 字节 UTF-8）推进 = `char_width × 1.4`（**故意不等于 2**，
///   复现真实字体里"宽字符占不满 2 格"的行为）
///
/// 本组用例只关心度量，其余成员给最小合法实现（`NullTextPort` 是 `final`，
/// 不能继承，所以这里逐个实现）。
class StubTextPort final : public st::ui::TextPort {
 public:
  explicit StubTextPort(float char_width) : char_width_(char_width) {}

  [[nodiscard]] auto measure(std::string_view utf8, float size) const -> st::math::Size override {
    st::math::Size result;
    result.width = this->measure_width(utf8, size, st::text::FontRole::Monospace);
    result.height = this->line_height(size);
    return result;
  }

  [[nodiscard]] auto measure_width(std::string_view utf8, float size,
                                   st::text::FontRole role) const -> float override {
    (void)size;
    (void)role;
    float width = 0.0F;
    std::size_t i = 0;
    while (i < utf8.size()) {
      const auto lead = static_cast<unsigned char>(utf8[i]);
      std::size_t len = 1;
      if ((lead & 0xF0U) == 0xE0U) {
        len = 3;   // 三字节：CJK
      } else if ((lead & 0xE0U) == 0xC0U) {
        len = 2;
      } else if ((lead & 0xF8U) == 0xF0U) {
        len = 4;
      }
      width += len >= 3 ? char_width_ * 1.4F : char_width_;
      i += len;
    }
    return width;
  }

  [[nodiscard]] auto line_height(float size) const -> float override { return size * 1.3F; }

  // —— 以下不参与本组用例，给最小合法实现 ——
  void draw(st::raster::Surface& canvas, std::string_view utf8, st::math::Point origin,
            float size, st::math::Color color, st::text::FontRole role,
            float embolden, bool bold, st::ui::TextDrawOptions options) const override {
    (void)canvas;
    (void)utf8;
    (void)origin;
    (void)size;
    (void)color;
    (void)role;
    (void)embolden;
    (void)bold;
    (void)options;
  }

  [[nodiscard]] auto ellipsize(std::string_view utf8, float size, float max_width) const
      -> std::string override {
    (void)size;
    (void)max_width;
    return std::string{utf8};
  }

  [[nodiscard]] auto wrap(std::string_view utf8, float size, float max_width) const
      -> std::vector<std::string_view> override {
    (void)size;
    (void)max_width;
    return {utf8};
  }

  [[nodiscard]] auto wrap_limited(std::string_view utf8, float size, float max_width,
                                  std::size_t max_lines) const
      -> std::vector<std::string> override {
    (void)size;
    (void)max_width;
    (void)max_lines;
    return {std::string{utf8}};
  }

 private:
  float char_width_{10.0F};
};

struct Fixture {
  TextView text;
  LayoutEngine layout;
  StubTextPort port{10.0F};

  explicit Fixture(std::string content) : text(std::move(content)) {
    layout.set_text_port(&port);
    layout.set_font_size(14.0F);
    layout.set_wrap_mode(WrapMode::None);
    layout.rebuild(text);
  }

  [[nodiscard]] auto mapper() const -> CoordinateMapper { return {&text, &layout}; }
};

}  // namespace

// 纯 ASCII：X = 码点数 × char_width（与网格口径一致）
ST_TEST(mapper_ascii_x_uses_measure_width) {
  Fixture f("abcdef");
  const auto mapper = f.mapper();
  ST_CHECK_EQ(mapper.column_to_x(0, 3), 30.0F);
  ST_CHECK_EQ(mapper.column_to_x(0, 6), 60.0F);
}

// **核心用例**：中文的 X 是真实推进，不是 `char_width × 2`
//
// 桩里中文推进 = 14，而「2 格」会是 20。若实现退回网格口径，这里立刻变红。
ST_TEST(mapper_cjk_x_follows_actual_advance_not_grid) {
  Fixture f("中文");
  const auto mapper = f.mapper();
  ST_CHECK_EQ(mapper.column_to_x(0, 1), 14.0F);   // 1 个中文 = 14（不是 20）
  ST_CHECK_EQ(mapper.column_to_x(0, 2), 28.0F);   // 2 个中文 = 28（不是 40）
}

// 混排：`ab中文` 的 X 逐码点累加
ST_TEST(mapper_mixed_cjk_x) {
  Fixture f("ab中文");
  const auto mapper = f.mapper();
  ST_CHECK_EQ(mapper.column_to_x(0, 1), 10.0F);   // a
  ST_CHECK_EQ(mapper.column_to_x(0, 2), 20.0F);   // ab
  ST_CHECK_EQ(mapper.column_to_x(0, 3), 34.0F);   // ab中
  ST_CHECK_EQ(mapper.column_to_x(0, 4), 48.0F);   // ab中文
}

// **`column` 的单位是码点数**（不是显示列）：中文一个字算 1 列。
//
// 守的是"把 column 当显示列（中文算 2）累加"这个错——那会让
// `column_to_x(0, 3)` 只走到第 2 个码点，光标停在字中间。
ST_TEST(mapper_column_unit_is_codepoint_not_display_column) {
  Fixture f("ab中文cd");
  const auto mapper = f.mapper();
  // 6 个码点：abcd = 40，中文 = 28
  ST_CHECK_EQ(mapper.column_to_x(0, 6), 68.0F);
}

// 反查：X → 码点列，与 `column_to_x` 同一把尺子（往返恒等）
ST_TEST(mapper_x_to_column_roundtrip_cjk) {
  Fixture f("ab中文cd");
  const auto mapper = f.mapper();
  for (std::size_t column = 0; column <= 6; ++column) {
    const float x = mapper.column_to_x(0, column);
    ST_CHECK_EQ(mapper.x_to_column(0, x), column);
  }
}

// 反查：中文中间偏左 → 本字左侧；偏右 → 下一个字
ST_TEST(mapper_x_to_column_cjk_snapping) {
  Fixture f("中文");
  const auto mapper = f.mapper();
  ST_CHECK_EQ(mapper.x_to_column(0, 2.0F), 0U);    // 第 1 个字中心之前
  ST_CHECK_EQ(mapper.x_to_column(0, 20.0F), 1U);   // 第 1 个字之后
  ST_CHECK_EQ(mapper.x_to_column(0, 100.0F), 2U);  // 行尾之后 → 夹到末列
}

// 无 TextPort（纯数据测试）时退回网格估算，且**不崩**
ST_TEST(mapper_without_port_falls_back_to_grid) {
  TextView text("中文");
  LayoutEngine layout;
  layout.set_char_width_override(10.0F);
  layout.set_font_size(14.0F);
  layout.set_wrap_mode(WrapMode::None);
  layout.rebuild(text);
  ST_CHECK(layout.text_port() == nullptr);
  const CoordinateMapper mapper(&text, &layout);
  ST_CHECK_EQ(mapper.column_to_x(0, 2), 20.0F);   // 回退：码点数 × char_width
}
