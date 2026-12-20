/// 主题弹窗的「显示缩放」区：**几何不重叠** + **DPI 走宿主契约（应用不用接）**。
///
/// ## 两条都是用户实测报的（2026-11-30）
///
/// 1. **布局和主题色卡有重叠**：卡片里的“显示缩放”标题与分隔线压在最后一行色卡的
///    名字上。属性面全对（每个控件都有自己的 bounds），只有截图看得见——
///    典型的“形态错”，属性断言只能钉住**相邻两块几何的相对位置**。
/// 2. **大部分应用没有生效**：缩放控件的真切换原本是「组件抛回调 → 应用写实现」，
///    而全仓只有 `gallery` 写了一份。`gbcode` / `xiangqi` / `louyue` 拖了没反应。
///
/// ## 为什么这两条必须进单测（而不是只靠 tools/*.py）
///
/// `tools/linux_dpi_popup_check.py` 要真窗口后端（Linux/wayland/x11），在 Windows
/// 开发机与无头 CI 上直接跳过——于是这两个缺陷在那里**永远是绿的**。
/// 这里用**属性面几何**与**假宿主**在纯离屏环境里钉住它们。

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "st/test/test.hpp"
#include "st/ui/components/layout/theme_picker.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Rect;

/// 假宿主：只实现 DPI 三项能力，其余全部走 `HostFocus` 的默认降级。
///
/// ## 为什么这一段是本文件的重点
///
/// 它模拟的正是「**应用一行 DPI 代码都没写**」的处境（gbcode/xiangqi 的真实情况）：
/// 只装能力，不装任何回调。组件若仍能改缩放，就说明接线真在框架里。
class FakeScaleHost : public st::ui::UiRoot {
 public:
  bool supported{true};
  float scale{1.0f};
  int set_calls{0};

  [[nodiscard]] auto host_scale_supported() const -> bool override { return supported; }
  [[nodiscard]] auto host_device_scale() const -> float override { return scale; }
  auto host_set_device_scale(float value) -> bool override {
    ++set_calls;
    if (!supported) return false;
    // 后端可以拒绝/修正请求值：这里故意取整到 0.25，模拟真实后端的量化。
    scale = std::round(value * 4.0f) / 4.0f;
    return true;
  }
};

/// 假宿主：**不支持**运行时改缩放（无头/离屏的真实处境）。
class FakeNoScaleHost : public st::ui::UiRoot {
 public:
  [[nodiscard]] auto host_scale_supported() const -> bool override { return false; }
};

/// 读一个只读几何属性的浮点值。
[[nodiscard]] auto prop_float(const st::ui::Element& element, std::string_view name)
    -> std::optional<float> {
  const auto value = element.get_property(name);
  if (!value.has_value()) return std::nullopt;
  try {
    return std::stof(*value);
  } catch (...) {
    return std::nullopt;
  }
}

/// 建一个面板并排一次布局（面板自己靠 `bounds_` 算居中，必须先 arrange）。
[[nodiscard]] auto make_panel(st::ui::UiRoot& root) -> st::ui::ThemePanel* {
  root.set_viewport(st::math::Size{1200.0f, 800.0f});
  auto panel = std::make_unique<st::ui::ThemePanel>(
      std::vector<std::string>{"light", "dark", "ink", "tokyo-night", "nebula",
                               "qinhan", "cny", "cyberpunk", "matrix", "synthwave"},
      "light");
  panel->set_id("theme-panel");
  auto* raw = panel.get();
  root.add_overlay(std::move(panel), st::ui::OverlayLayout::FillViewport);
  root.layout(true);
  return raw;
}

}  // namespace

// ───────────────────── ① 几何：缩放区不得压在色卡上 ─────────────────────

/// **色卡墙下沿必须在缩放区上沿之上**（严格不等，留出呼吸位）。
///
/// 反向验证：把 `scale_area()` 改回“从卡片底部倒推 `scale_section_height()`”
/// 并把 `k_scale_top_gap` 塞进那段高度里——`swatch_bottom` 会恰好等于
/// `scale_top - k_scale_title_height` 以下，本用例立刻变红。
ST_TEST(theme_panel_scale_section_does_not_overlap_swatches) {
  st::ui::UiRoot root;
  st::ui::ThemePanel* panel = make_panel(root);
  ST_REQUIRE(panel != nullptr);

  const auto wall = prop_float(*panel, "swatch_bottom");
  const auto top = prop_float(*panel, "scale_top");
  ST_REQUIRE(wall.has_value());
  ST_REQUIRE(top.has_value());
  // 至少要有一个可见的呼吸位（旧实现这里是 0 甚至负数 —— 标题压在名字上）。
  ST_CHECK(*top - *wall >= 8.0f);

  // 卡片自身也要装得下这两块：缩放区下沿不得越出卡片下沿。
  const auto box = panel->get_property("panel");
  ST_REQUIRE(box.has_value());
  const std::string text = *box;
  const auto first = text.find(',');
  const auto second = text.find(',', first + 1);
  const auto third = text.find(',', second + 1);
  ST_REQUIRE(third != std::string::npos);
  const float card_y = std::stof(text.substr(first + 1, second - first - 1));
  const float card_h = std::stof(text.substr(third + 1));
  const float scale_height = *top - *wall + 200.0f;   // 上沿 + 下界余量（只做越界判断）
  (void)scale_height;
  // 缩放区（标题 + 滑杆 + 3 行档位 + 两处行缝）的实际下沿：
  const float sections = 26.0f + 34.0f + 3.0f * 28.0f + 2.0f * 6.0f;
  ST_CHECK(*top + sections <= card_y + card_h + 0.5f);
}

/// **弹窗位置不因缩放区而跳动**（既有约定，别在本轮改动里退回去）。
ST_TEST(theme_panel_first_card_position_stays_with_scale_section) {
  st::ui::UiRoot root;
  st::ui::ThemePanel* panel = make_panel(root);
  ST_REQUIRE(panel != nullptr);
  const auto first = prop_float(*panel, "card0");
  ST_REQUIRE(first.has_value());
  // 换缩放值只改控件高亮/标题，不该动几何。
  panel->apply_scale(2.0f);
  root.layout(true);
  const auto again = prop_float(*panel, "card0");
  ST_REQUIRE(again.has_value());
  ST_CHECK(std::abs(*first - *again) < 0.5f);
}

// ───────────────────── ② DPI：应用不接线也要能改 ─────────────────────

/// **宿主有能力时，组件自己就能落地 DPI**（这是“大部分应用没生效”的修复判据）。
///
/// 姿态同应用侧：只说“用户选了 2x”，不问宿主之外任何人。
ST_TEST(theme_picker_applies_scale_through_host_contract) {
  FakeScaleHost host;
  host.scale = 1.25f;
  host.set_viewport(st::math::Size{1200.0f, 800.0f});

  auto picker = std::make_unique<st::ui::ThemePicker>();
  picker->set_id("theme-picker");
  auto* raw = picker.get();
  host.set_content(std::move(picker));
  host.layout(true);

  ST_CHECK(raw->open());
  const auto panel = host.overlay_at(0);
  ST_REQUIRE(panel != nullptr);

  // 点 2x 档位：与用户点按钮同一条路径（`invoke_action click`）。
  st::ui::Element* button = host.find("theme-scale-2");
  ST_REQUIRE(button != nullptr);
  ST_CHECK(button->invoke_action("click", ""));

  // ① 宿主真被请求了；② 组件回读的是**宿主给的实际值**（不是请求值）。
  ST_CHECK(host.set_calls >= 1);
  ST_CHECK(std::abs(host.scale - 2.0f) < 0.01f);
  ST_CHECK(std::abs(raw->scale() - 2.0f) < 0.01f);
  // ③ 面板里的“当前值”也跟着走（标题/滑杆/高亮的数据源）。
  const auto shown = panel->get_property("scale");
  ST_REQUIRE(shown.has_value());
  ST_CHECK(std::abs(std::stof(*shown) - 2.0f) < 0.01f);

  raw->close();
  host.set_content(nullptr);
}

/// **宿主不支持时控件置灰**（无头/离屏）：而不是让用户拖了半天没反应。
ST_TEST(theme_picker_disables_scale_when_host_unsupported) {
  FakeNoScaleHost host;
  host.set_viewport(st::math::Size{1200.0f, 800.0f});

  auto picker = std::make_unique<st::ui::ThemePicker>();
  auto* raw = picker.get();
  raw->set_id("theme-picker");
  host.set_content(std::move(picker));
  host.layout(true);

  ST_REQUIRE(raw->open());
  const auto panel = host.overlay_at(0);
  ST_REQUIRE(panel != nullptr);
  st::ui::Element* button = host.find("theme-scale-2");
  ST_REQUIRE(button != nullptr);
  // `enabled` 不在可读属性表里（它属语义标志，见 `Element::semantics_flags`），
  // 所以断言走 `Element::enabled()` 而不是属性面。
  ST_CHECK(!button->enabled());

  raw->close();
  host.set_content(nullptr);
}

/// **应用仍可显式关掉缩放区**（`set_scale_enabled(false)`）——额外开关不是必接项。
ST_TEST(theme_picker_app_can_disable_scale_explicitly) {
  FakeScaleHost host;
  host.set_viewport(st::math::Size{1200.0f, 800.0f});

  auto picker = std::make_unique<st::ui::ThemePicker>();
  auto* raw = picker.get();
  raw->set_id("theme-picker");
  raw->set_scale_enabled(false);
  host.set_content(std::move(picker));
  host.layout(true);

  ST_REQUIRE(raw->open());
  const auto panel = host.overlay_at(0);
  ST_REQUIRE(panel != nullptr);
  ST_REQUIRE(host.find("theme-scale-2") != nullptr);
  ST_CHECK(!host.find("theme-scale-2")->enabled());

  raw->close();
  host.set_content(nullptr);
}

/// **应用侧回调收的是“落地后的实际值”**（不是用户点的目标值）。
///
/// 为何要钉：`gallery` 那种应用拿这个值刷新状态栏/统计卡，若拿到的是目标值，
/// 后端一拒绝就变成“界面说 3x、实际 2.5x”。
ST_TEST(theme_picker_reports_actual_scale_to_app_callback) {
  FakeScaleHost host;
  host.scale = 1.0f;
  host.set_viewport(st::math::Size{1200.0f, 800.0f});
  // 后端“只会给到 2.5x”：验证回调拿到的是回读值而非请求值。
  struct CappedHost : FakeScaleHost {
    auto host_set_device_scale(float value) -> bool override {
      ++set_calls;
      scale = std::min(value, 2.5f);
      return true;
    }
  } capped;
  capped.set_viewport(st::math::Size{1200.0f, 800.0f});

  auto picker = std::make_unique<st::ui::ThemePicker>();
  auto* raw = picker.get();
  raw->set_id("theme-picker");
  float reported = 0.0f;
  raw->on_scale_change = [&reported](float value) { reported = value; };
  capped.set_content(std::move(picker));
  capped.layout(true);

  ST_REQUIRE(raw->open());
  const auto panel = capped.overlay_at(0);
  ST_REQUIRE(panel != nullptr);
  ST_CHECK(capped.find("theme-scale-3")->invoke_action("click", ""));
  // 请求 3x、后端只给 2.5x → 界面与应用都停在 2.5x。
  ST_CHECK(std::abs(raw->scale() - 2.5f) < 0.01f);
  ST_CHECK(std::abs(reported - 2.5f) < 0.01f);

  raw->close();
  capped.set_content(nullptr);
}
