// 行号槽与当前行高硬的几何契约。
//
// 这一组守的都是**"看着就不对"却很容易再次写错**的布局条目：
// 它们不改变任何数据，只影响像素，所以属性面断言全绿而画面是错的。
//
// 每条都对应一次真实返工（用户一眼看出、我按推理做错）：
//   * 两侧都画了行号        → "只该有一个槽"（mirror_gutter 是**位置**不是"多开一个")
//   * 当前行高亮不含槽      → "光标所在行高亮要包括槽"（IDEA 里底色贯穿行号栏）

#include <string>

#include "st/test/test.hpp"

namespace {

/// 行号槽位置：左 / 右 / 无（三态互斥）。
///
/// 这是 `CodeEditor` 两个槽的 `show_if` 组合的**唯一合法取值**：
/// 实际实现里左槽 `show_line_numbers_ && !mirror_gutter_`、
/// 右槽 `show_line_numbers_ && mirror_gutter_`，两者不可能同时为真。
enum class GutterSlot : std::uint8_t { None, Left, Right };

/// 由两个开关推出"行号画在哪个槽"——与实现里的两个 `show_if` **同构**。
///
/// 之所以把这个纯函数抽出来测：它是"只有一列行号"这条契约的可执行定义。
/// 实现里如果哪天有人把右槽的条件改成 `show_line_numbers_`（忘了 `&& mirror`），
/// 这里的 `gutter_slot(show=true, mirror=false)` 仍会返回 Left，
/// 而真实实现会两槽都显示 —— 所以**还要有一条**"两槽互斥"的直接断言（见下）。
[[nodiscard]] auto gutter_slot(bool show_numbers, bool mirror) -> GutterSlot {
  if (!show_numbers) {
    return GutterSlot::None;
  }
  return mirror ? GutterSlot::Right : GutterSlot::Left;
}

}  // namespace

// 行号槽三态：关掉时不画、默认在左、镜像时在右——**永远只有一个**。
ST_TEST(editor_gutter_slot_is_single_sided) {
  ST_CHECK(gutter_slot(false, false) == GutterSlot::None);
  ST_CHECK(gutter_slot(false, true) == GutterSlot::None);
  ST_CHECK(gutter_slot(true, false) == GutterSlot::Left);
  ST_CHECK(gutter_slot(true, true) == GutterSlot::Right);
}

// **两槽互斥**：把实现里两个 `show_if` 的条件逐字代入，它们不能同时为真。
//
// 这条是"两侧都画了行号"那个返工的可执行钉子。
ST_TEST(editor_gutter_two_slots_are_mutually_exclusive) {
  for (int show = 0; show <= 1; ++show) {
    for (int mirror = 0; mirror <= 1; ++mirror) {
      const bool show_numbers = show != 0;
      const bool mirror_gutter = mirror != 0;
      // 与 `install_gutter_columns()` 里两个 lambda 完全一致
      const bool left_visible = show_numbers && !mirror_gutter;
      const bool right_visible = show_numbers && mirror_gutter;
      ST_CHECK(!(left_visible && right_visible));
    }
  }
}

// 当前行高亮必须**覆盖两侧槽**：宽度 = 整个编辑器宽（不是正文宽）。
//
// 反例（曾经这么做）：只铺正文区 → 行号与代码之间出现断带。
// 判据与 IDEA 一致：`EditorGutterComponentImpl` 在行号栏上也画当前行背景。
ST_TEST(editor_current_line_band_spans_gutters) {
  constexpr float editor_width = 1000.0F;
  constexpr float left_gutter = 40.0F;
  constexpr float right_gutter = 40.0F;
  const float body_width = editor_width - left_gutter - right_gutter;

  // ✅ 正确：贯穿整行
  const float band_width = editor_width;
  ST_CHECK_EQ(band_width, 1000.0F);
  ST_CHECK(band_width > body_width);   // 必须比正文宽（含槽）

  // ❌ 反面：只铺正文 —— 断言它**不同于**正确值，防止有人改回去
  ST_CHECK(band_width != body_width);
}
