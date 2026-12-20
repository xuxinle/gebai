#include "pages.hpp"

#include "audit.hpp"
#include "native_host_page.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <tuple>
#include <vector>
#include <optional>

#include "battery/embed.hpp"  // 编译期资源嵌入（stpm 生成）
#include "st/core/fs.hpp"      // FileDialog 卡起始目录（st::fs::current_dir）
#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/heading.hpp"
#include "st/ui/components/basic/icon_view.hpp"
#include "st/ui/components/basic/card.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/basic/key_value_row.hpp"
#include "st/ui/components/navigation/breadcrumb.hpp"
#include "st/ui/components/navigation/pagination.hpp"
#include "st/ui/components/navigation/steps.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/basic/divider_label.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/navigation/status_bar.hpp"
#include "st/ui/components/navigation/breadcrumb.hpp"
#include "st/ui/components/input/calendar_panel.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/components/input/color_picker.hpp"
#include "st/ui/components/navigation/command_palette.hpp"
#include "st/ui/components/editor/completion_popup.hpp"
#include "st/ui/components/input/date_picker.hpp"
#include "st/ui/components/input/date_time_field.hpp"
#include "st/ui/components/editor/diff_view.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/feedback/progress_bar.hpp"
#include "st/ui/components/feedback/spinner.hpp"
#include "st/ui/components/feedback/badge.hpp"
#include "st/ui/components/feedback/chip.hpp"
#include "st/ui/components/feedback/avatar.hpp"
#include "st/ui/components/feedback/avatar_group.hpp"
#include "st/ui/components/feedback/tooltip.hpp"
#include "st/ui/components/feedback/status_dot.hpp"
#include "st/ui/components/feedback/empty_state.hpp"
#include "st/ui/components/feedback/banner.hpp"
#include "st/ui/components/feedback/skeleton.hpp"
#include "st/ui/components/editor/file_dialog.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/components/input/text_area.hpp"
#include "st/ui/components/input/number_input.hpp"
#include "st/ui/components/input/search_box.hpp"
#include "st/ui/components/input/form_row.hpp"
#include "st/ui/components/toggle/radio_group.hpp"
#include "st/ui/components/input/tag_input.hpp"
#include "st/ui/components/basic/kbd.hpp"
#include "st/ui/components/basic/link.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/list/list_item.hpp"
#include "st/ui/components/list/list_view.hpp"
#include "st/ui/components/layout/theme_picker.hpp"
// 展示微件（2026-11-08 补全包五）
#include "st/ui/components/feedback/sparkline.hpp"
#include "st/ui/components/feedback/progress_ring.hpp"
#include "st/ui/components/input/rating.hpp"
#include "st/ui/components/basic/kbd.hpp"
#include "st/ui/components/basic/link.hpp"
#include "st/ui/components/basic/image_view.hpp"
#include "st/ui/components/3d/connector.hpp"
#include "st/ui/style/builtin_themes.hpp"   // builtin_theme_display_name（主题卡回显）
#include "st/ui/components/editor/markdown_view.hpp"
#include "st/ui/components/editor/html_view.hpp"
#include "st/ui/components/navigation/menu.hpp"
#include "st/ui/components/editor/merge_view.hpp"
#include "st/ui/components/navigation/pagination.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/navigation/steps.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/overlay/dialog.hpp"
#include "st/ui/components/feedback/toast.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/scroll/scroll_view.hpp"
#include "st/ui/components/select/select_panel.hpp"
#include "st/ui/components/select/select_box.hpp"
#include "st/ui/components/input/slider.hpp"
#include "st/ui/components/layout/split_view.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/components/navigation/tabs.hpp"
#include "st/ui/components/editor/terminal.hpp"
#include "st/ui/components/input/time_picker.hpp"
#include "st/ui/components/data/commit_log.hpp"
#include "st/ui/components/data/timeline_view.hpp"
#include "st/ui/components/data/mermaid_view.hpp"
#include "st/ui/components/data/mind_map_view.hpp"
#include "st/ui/components/layout/title_bar.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/toggle/checkbox.hpp"
#include "st/ui/components/toggle/radio.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/components/navigation/tree.hpp"
#include "st/ui/components/layout/viewport.hpp"
#include "st/ui/components/3d/scene_view.hpp"
#include "st/ui/dsl/dsl.hpp"          // 声明式页（声明式 UI 的演示）
#include "st/ui/graphics/icon.hpp"
#include "st/ui/style/theme.hpp"

namespace gallery {
namespace {

using st::math::Insets;
using st::math::Point;
using st::math::Rect;
using st::ui::Align;
using st::ui::Avatar;
using st::ui::AvatarGroup;
using st::ui::Badge;
using st::ui::Banner;
using st::ui::Breadcrumb;
using st::ui::Button;
using st::ui::CalendarPanel;
using st::ui::Card;
using st::ui::Checkbox;
using st::ui::CodeEditor;
using st::ui::ColorPicker;
using st::ui::CommandPalette;
using st::ui::CompletionItemView;
using st::ui::CompletionPopup;
using st::ui::ContextMenu;
using st::ui::Chip;
using st::ui::DateTimeField;
using st::ui::DateTimeValue;
using st::ui::DatePicker;
using st::ui::DiffLayout;
using st::ui::DiffView;
using st::ui::Divider;
using st::ui::EmptyState;
using st::ui::Element;
using st::ui::FormRow;
using st::ui::NumberInput;
using st::ui::RadioGroup;
using st::ui::RadioOption;
using st::ui::SearchBox;
using st::ui::TagInput;
using st::ui::Accordion;
using st::ui::Toolbar;
using st::ui::StatusBar;
using st::ui::DividerLabel;
using st::ui::Sparkline;
using st::ui::ProgressRing;
using st::ui::Rating;
using st::ui::Kbd;
using st::ui::Connector;
using st::ui::Link;
using st::ui::ImageView;
using st::ui::FileDialog;
using st::ui::FlexDirection;
using st::ui::FontWeight;
using st::ui::Heading;
using st::ui::Icon;
using st::ui::IconView;
using st::ui::Input;
using st::ui::Justify;
using st::ui::KeyValueRow;
using st::ui::List;
using st::ui::MarkdownView;
using st::ui::Menu;
using st::ui::MenuBar;
using st::ui::MenuItem;
using st::ui::MenuPanel;
using st::ui::MergeView;
using st::ui::Panel;
using st::ui::Pagination;
using st::ui::ProgressBar;
using st::ui::Radio;
using st::ui::SegmentedControl;
using st::ui::Select;
using st::ui::Slider;
using st::ui::Skeleton;
using st::ui::Spinner;
using st::ui::StatusDot;
using st::ui::Steps;
using st::ui::ThemePicker;
using st::ui::SplitView;
using st::ui::Switch;
using st::ui::Table;
using st::ui::TableColumn;
using st::ui::Tabs;
using st::ui::Terminal;
using st::ui::Text;
using st::ui::TextAlign;
using st::ui::CommitLog;
using st::ui::TimelineView;
using st::ui::TimePicker;
using st::ui::MermaidView;
using st::ui::MindMapView;
using st::ui::Tone;
using st::ui::Tooltip;
using st::ui::Tree;
using st::ui::TreeNode;
using st::ui::Viewport;
// 时间轴模型的四个名字（TimelineView 卡直接填 Model：与 caiyun 几何层回流同一套数据层）。
using st::ui::timeline::Clip;
using st::ui::timeline::Millis;
using st::ui::timeline::SnapOptions;
using st::ui::timeline::Track;

// ————————————————————————————————————————————————————————————————————————————
// 通用小组件：让每个页面用同一套节奏，避免"每页各写一种间距"
// ————————————————————————————————————————————————————————————————————————————

/// 页面容器：列 + 统一内边距/间距 + 页标题与副标题。
[[nodiscard]] auto make_page(std::string_view id, std::string_view title,
                             std::string_view subtitle) -> std::unique_ptr<Panel> {
  auto page = std::make_unique<Panel>(FlexDirection::Column);
  page->set_id(std::format("page-{}", id));
  page->style().padding = Insets::all(24.0f);
  page->style().gap = 16.0f;
  page->add_child(std::make_unique<Heading>(std::string(title), 2));
  auto sub = std::make_unique<Text>(std::string(subtitle));
  sub->set_tone(Tone::Muted);
  page->add_child(std::move(sub));
  return page;
}

/// 带标题的分组卡片（页面的基本分节单位）。
[[nodiscard]] auto make_card(std::string_view id, std::string_view title)
    -> std::unique_ptr<Card> {
  auto card = std::make_unique<Card>(18.0f);
  card->set_id(std::string(id));
  card->style().direction = FlexDirection::Column;
  card->style().gap = 12.0f;
  if (!title.empty()) {
    auto heading = std::make_unique<Text>(std::string(title));
    heading->set_weight(FontWeight::SemiBold);
    card->add_child(std::move(heading));
  }
  return card;
}

/// 横向容器（行 + 间距 + 可选换行）。
[[nodiscard]] auto make_row(float gap = 8.0f, bool wrap = false) -> std::unique_ptr<Panel> {
  auto row = std::make_unique<Panel>(FlexDirection::Row);
  row->style().gap = gap;
  row->style().wrap = wrap;
  row->style().align_items = Align::Center;
  return row;
}

/// 小节标签（卡片内的次级说明）。
[[nodiscard]] auto make_caption(std::string_view text) -> std::unique_ptr<Text> {
  auto caption = std::make_unique<Text>(std::string(text));
  caption->set_tone(Tone::Faint);
  caption->set_scale(Text::Scale::Xs2);
  return caption;
}

/// 统计卡片：大数字 + 标签 + 图标。
/// `value_out` 非空时回填大数字那个 `Text*`——调用方需要**运行时改值**时用得上
/// （比"再按 id 去全树里查一遍"直接得多，也不依赖 id 拼写约定）。
[[nodiscard]] auto make_stat_card(const std::string& id, std::string_view icon, std::string label,
                                  std::string value, Tone tone,
                                  st::ui::Text** value_out = nullptr) -> std::unique_ptr<Card> {
  auto card = std::make_unique<Card>(16.0f);
  card->set_id(id);
  card->style().grow = true;
  card->style().direction = FlexDirection::Column;
  card->style().gap = 6.0f;

  auto header = make_row(8.0f);
  auto icon_view = std::make_unique<IconView>(std::string(icon), 16.0f);
  icon_view->set_tone(tone);
  header->add_child(std::move(icon_view));
  auto label_text = std::make_unique<Text>(std::move(label));
  label_text->set_tone(Tone::Muted);
  label_text->set_scale(Text::Scale::Xs);
  header->add_child(std::move(label_text));
  card->add_child(std::move(header));

  auto value_text = std::make_unique<Text>(std::move(value));
  value_text->set_font_size(26.0f);
  value_text->set_weight(FontWeight::SemiBold);
  value_text->set_id(id + "-value");
  if (value_out != nullptr) *value_out = value_text.get();
  card->add_child(std::move(value_text));
  return card;
}

/// 自绘组件示例：进度条（示范"组件即代码"——不依赖内置控件也能得到同一套视觉语言）。
class ProgressRow : public Element {
 public:
  ProgressRow(std::string label, float value, Tone tone = Tone::Primary)
      : label_(std::move(label)), value_(value), tone_(tone) {
    set_id("progress-" + label_);
  }
  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ProgressRow"; }
  [[nodiscard]] auto role() const noexcept -> st::ui::Role override {
    return st::ui::Role::ProgressBar;
  }

  void set_value(float value) {
    value_ = st::math::clamp01(value);
    mark_dirty();
  }
  [[nodiscard]] auto semantics_value() const -> std::string override {
    return std::format("{:.0f}%", static_cast<double>(value_ * 100.0f));
  }
  [[nodiscard]] auto semantics_text() const -> std::string override { return label_; }
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override {
    if (name == "value") return std::format("{:.3f}", static_cast<double>(value_));
    if (name == "label") return label_;
    return std::nullopt;
  }
  auto set_property(std::string_view name, std::string_view value) -> bool override {
    if (name == "value") {
      if (const auto parsed = st::parse_f64(value); parsed.has_value()) {
        set_value(static_cast<float>(*parsed));
        return true;
      }
      return false;
    }
    if (name == "label") {
      label_ = std::string(value);
      mark_layout_dirty();
      return true;
    }
    return false;
  }
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override {
    return {"value", "label"};
  }
  void apply_theme(const st::ui::Theme& theme) override {
    style_.font_size = theme.metrics().font_sm;
    style_.color = theme.colors().text_muted;
  }
  void measure(const st::ui::RenderContext& context,
               const st::ui::Constraints& constraints) override {
    (void)context;
    measured_ = st::math::Size{constraints.max_width, 34.0f};
  }
  void paint_content(const st::ui::RenderContext& context,
                     st::raster::Surface& canvas) const override {
    const auto& colors = context.theme.colors();
    const float label_height = style_.font_size * 1.4f;
    const float track_y = bounds_.y + label_height + 2.0f;
    const float track_height = 6.0f;
    const st::math::Color accent = st::ui::tone_color(context.theme, tone_);

    canvas.fill_rect(Rect{bounds_.x, track_y, bounds_.width, track_height},
                     st::raster::Paint::solid(colors.surface_sunken), track_height * 0.5f);
    const float filled = std::max(track_height, bounds_.width * value_);
    st::raster::Gradient gradient = st::raster::Gradient::linear(
        Point{bounds_.x, track_y}, Point{bounds_.x + filled, track_y},
        {{0.0f, accent}, {1.0f, accent.mix(colors.primary_hover, 0.35f)}});
    canvas.fill_rect(Rect{bounds_.x, track_y, filled, track_height},
                     st::raster::Paint::with_gradient(std::move(gradient)), track_height * 0.5f);

    if (context.text != nullptr) {
      context.text->draw(canvas, label_, Point{bounds_.x, bounds_.y}, style_.font_size,
                         colors.text);
      const std::string percent = semantics_value();
      const float width = context.text->measure_width(percent, style_.font_size);
      context.text->draw(canvas, percent, Point{bounds_.right() - width, bounds_.y},
                         style_.font_size, accent);
    }
  }

 private:
  std::string label_{};
  float value_{0.0f};
  Tone tone_{Tone::Primary};
};

/// 图标格：图标 + 名字（画廊要能**逐个核对**图标描边是否完整——这正是一处曾经缺陷的现场：
/// 描边由"线段四边形 + 顶点圆"拼成，绕向不一致时会被非零环绕规则错误抵消，图标缺半截弧线）。
class IconCell : public Element {
 public:
  explicit IconCell(std::string name) : name_(std::move(name)) {
    set_id("icon-cell-" + name_);
  }
  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "IconCell"; }
  [[nodiscard]] auto semantics_text() const -> std::string override { return name_; }
  void apply_theme(const st::ui::Theme& theme) override {
    style_.color = theme.colors().text_muted;
    // 字号取 9：最长的图标名（`chevron-down` 12 字符）也要能放进格子，
    // 否则名字会溢出到相邻格、看起来像"图标排错了位"
    style_.font_size = 9.0f;
    border_ = theme.colors().border;
  }
  void measure(const st::ui::RenderContext& context,
               const st::ui::Constraints& constraints) override {
    (void)context;
    (void)constraints;
    measured_ = st::math::Size{kCellWidth, kCellHeight};
  }
  void paint_content(const st::ui::RenderContext& context,
                     st::raster::Surface& canvas) const override {
    const float icon_size = 18.0f;
    const float icon_x = bounds_.x + (bounds_.width - icon_size) * 0.5f;
    Icon::draw(canvas, name_, Rect{icon_x, bounds_.y + 6.0f, icon_size, icon_size},
               style_.color, 0.0f);
    if (context.text != nullptr) {
      const float width = context.text->measure_width(name_, style_.font_size);
      context.text->draw(canvas, name_, Point{bounds_.x + (bounds_.width - width) * 0.5f,
                                              bounds_.y + 6.0f + icon_size + 4.0f},
                         style_.font_size, context.theme.colors().text_faint);
    }
  }

  static constexpr float kCellWidth{78.0f};
  static constexpr float kCellHeight{58.0f};

 private:
  std::string name_{};
  st::math::Color border_{};
};

/// SVG 图标格：名字 + 同图标三档尺寸（16/32/64px）——矢量重栅的直观对照。
/// 画法走 `Icon::draw("svg:<id>")`（与内置表同一入口；注册表补位）。
class SvgIconCell : public Element {
 public:
  explicit SvgIconCell(std::string id) : icon_id_(std::move(id)) {
    set_id("svg-cell-" + icon_id_);
  }
  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "SvgIconCell"; }
  [[nodiscard]] auto semantics_text() const -> std::string override { return icon_id_; }
  void apply_theme(const st::ui::Theme& theme) override {
    style_.color = theme.colors().text;
    style_.font_size = 9.0f;
    border_ = theme.colors().border;
  }
  void measure(const st::ui::RenderContext& context,
               const st::ui::Constraints& constraints) override {
    (void)context;
    (void)constraints;
    measured_ = st::math::Size{kCellWidth, kCellHeight};
  }
  void paint_content(const st::ui::RenderContext& context,
                     st::raster::Surface& canvas) const override {
    // 三档尺寸纵向排：16（基线对齐名区）/ 32 / 64——宽度按最大档占位
    const std::string name = "svg:" + icon_id_;
    float x = bounds_.x + 6.0f;
    const float top = bounds_.y + 6.0f;
    Icon::draw(canvas, name, Rect{x, top, 16.0f, 16.0f}, style_.color, 0.0f);
    Icon::draw(canvas, name, Rect{x + 20.0f, top, 32.0f, 32.0f}, style_.color, 0.0f);
    Icon::draw(canvas, name, Rect{x + 56.0f, top, 64.0f, 64.0f}, style_.color, 0.0f);
    if (context.text != nullptr) {
      const float width = context.text->measure_width(icon_id_, style_.font_size);
      context.text->draw(canvas, icon_id_,
                         Point{bounds_.x + (bounds_.width - width) * 0.5f, top + 64.0f + 2.0f},
                         style_.font_size, context.theme.colors().text_faint);
    }
  }

  static constexpr float kCellWidth{132.0f};
  static constexpr float kCellHeight{86.0f};

 private:
  std::string icon_id_{};  // 不叫 id_——遮蔽 Element::id_ 是 L13 违规（实测踩过）
  st::math::Color border_{};
};

/// 色板格：颜色块 + 名字（令牌核对用）。
class SwatchCell : public Element {
 public:
  SwatchCell(std::string name, st::math::Color color) : name_(std::move(name)), color_(color) {
    set_id("swatch-" + name_);
  }
  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "SwatchCell"; }
  [[nodiscard]] auto semantics_text() const -> std::string override { return name_; }
  void measure(const st::ui::RenderContext& context,
               const st::ui::Constraints& constraints) override {
    (void)context;
    (void)constraints;
    measured_ = st::math::Size{kCellWidth, kCellHeight};
  }
  void paint_content(const st::ui::RenderContext& context,
                     st::raster::Surface& canvas) const override {
    const float swatch = 26.0f;
    const Rect chip{bounds_.x + (bounds_.width - swatch) * 0.5f, bounds_.y + 6.0f, swatch, swatch};
    canvas.fill_rect(chip, st::raster::Paint::solid(color_), 6.0f);
    // 描边保证浅色块在浅底上也有边界（同"输入框描边"的道理）
    st::math::Path outline;
    outline.add_rounded_rect(chip, 6.0f);
    canvas.stroke_path(outline, st::raster::Paint::solid(context.theme.colors().border), 1.0f);
    if (context.text != nullptr) {
      const float width = context.text->measure_width(name_, 10.0f);
      context.text->draw(canvas, name_,
                         Point{bounds_.x + (bounds_.width - width) * 0.5f, chip.bottom() + 5.0f},
                         10.0f, context.theme.colors().text_faint);
    }
  }

  static constexpr float kCellWidth{92.0f};
  static constexpr float kCellHeight{62.0f};

 private:
  std::string name_{};
  st::math::Color color_{};
};

}  // namespace
/// 「关于」页渲染的 Markdown 原文。
///
/// 刻意覆盖**全部块级与行内语法**（标题/段落/列表/引用/代码块/表格/行内码/强调）：
/// 这样"关于页看起来对不对"就等价于"Markdown 渲染的各分支都落到了像素上"——
/// 一次截图核验多个分支，而不是只验证最容易写对的那种。
inline constexpr std::string_view kAboutMarkdown = R"md(
## 霜天是什么

通用 C++ 应用框架：主体是**全自绘**的原生界面（无系统控件、软硬件渲染兼容，并可在**没有桌面的服务器上**开发），底座是不依赖界面的通用层（文件系统、错误模型、JSON、PNG、TCP、LSP…），可给无界面的程序单独链。

- 渲染：自研软件光栅器（扫描线覆盖抗锯齿），硬件后端可选加速
- 文本：TTF/OTF/CFF/CID 解析 + 整形，CJK 回退，字形按物理分辨率栅格化
- 布局：Flex 子集（间距/增长/对齐/换行）
- 组件：按钮/表单/列表/表格/开关/滑块/标签页/下拉/对话框/徽章…全部自绘

> 设计原则：**能被自动观察和操作的界面，才有资格被自动开发。**
> 因此无头模式与控制通道是一等公民，而不是调试附属品。

### 一段代码

```cpp
// 组件只需四个扩展点即可与内置控件共享同一套视觉语言
void measure(const RenderContext& ctx, const Constraints& box) override;
void arrange(const RenderContext& ctx, math::Rect rect) override;
void paint_content(const RenderContext& ctx, raster::Surface& canvas) const override;
auto on_event(const RenderContext& ctx, Event& event) -> bool override;
```

### 分层

| 层 | 职责 |
|---|---|
| `core` | 进程/文件/字符串/时间（平台差异单点封装） |
| `raster` | 画布、路径、覆盖率光栅化、SIMD 快路径 |
| `text` | 字体解析、整形、字形缓存 |
| `ui` | 元素树、布局、组件、主题令牌 |
| `app` | 生命周期、无头模式、控制通道 |

行内样式同样有效：`code`、**粗体**、*斜体*、[链接](https://example.com)。
)md";

// ————————————————————————————————————————————————————————————————————————————
// 概览页：一眼看全框架的主要能力（统计 + 按钮 + 表单 + 进度）
// ————————————————————————————————————————————————————————————————————————————

namespace {

[[nodiscard]] auto build_overview(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  auto page = make_page("overview", "概览",
                        "自绘 UI · 跨平台 · 软硬件渲染兼容 · 无头可控 · DPI 感知");

  auto stats = make_row(12.0f);
  stats->set_id("stats-row");
  // 前两张是**会变的**事实（渲染器 / DPI）：初值只占位，真实值由应用在刷新时填。
  // 写死的"软件光栅器"在切到 GPU 后会变成假信息——而这正是这一页要展示的可观测性。
  {
    st::ui::Text* renderer_text = nullptr;
    stats->add_child(make_stat_card("stat-backend", "cpu", "渲染器", "—", Tone::Primary,
                                    &renderer_text));
    if (renderer_text != nullptr && hooks.register_runtime_field) {
      hooks.register_runtime_field("stat_renderer",
                                   [renderer_text](std::string value) {
                                     renderer_text->set_content(std::move(value));
                                   });
    }
    st::ui::Text* dpi_text = nullptr;
    stats->add_child(make_stat_card("stat-dpi", "eye", "DPI 缩放", "—", Tone::Accent, &dpi_text));
    if (dpi_text != nullptr && hooks.register_runtime_field) {
      hooks.register_runtime_field("stat_dpi", [dpi_text](std::string value) {
        dpi_text->set_content(std::move(value));
      });
    }
  }
  // 组件节点数与控制端口也是**会变的事实**（切页/主题/DPI 都会改）：全部走运行时字段，
  // 不再写死——静态占位在演示里就是假信息（v0.1.5 补全）。
  {
    st::ui::Text* nodes_text = nullptr;
    stats->add_child(make_stat_card("stat-nodes", "layers", "组件节点", "—", Tone::Success,
                                    &nodes_text));
    if (nodes_text != nullptr && hooks.register_runtime_field) {
      hooks.register_runtime_field("stat_nodes", [nodes_text](std::string value) {
        nodes_text->set_content(std::move(value));
      });
    }
    st::ui::Text* port_text = nullptr;
    stats->add_child(make_stat_card("stat-control", "terminal", "控制通道", "—", Tone::Warning,
                                    &port_text));
    if (port_text != nullptr && hooks.register_runtime_field) {
      hooks.register_runtime_field("stat_port", [port_text](std::string value) {
        port_text->set_content(std::move(value));
      });
    }
  }
  page->add_child(std::move(stats));

  // 按钮与图标
  auto button_card = make_card("card-buttons", "按钮与图标");
  auto button_row = make_row(8.0f, /*wrap=*/true);
  for (const auto& [label, variant] : std::vector<std::pair<std::string, Button::Variant>>{
           {"主要操作", Button::Variant::Primary},
           {"次要", Button::Variant::Neutral},
           {"轻量", Button::Variant::Ghost},
           {"柔和", Button::Variant::Soft},
           {"危险", Button::Variant::Danger}}) {
    auto button = std::make_unique<Button>(label, variant);
    button->set_id("btn-" + st::ascii_lower(label));
    button_row->add_child(std::move(button));
  }
  button_card->add_child(std::move(button_row));
  button_card->add_child(std::make_unique<Divider>(false));

  // 图标按钮：**纯图标**（常用操作）与**图标 + 文字**（带语义的主/次操作）。
  // 两者都必须内容居中——纯图标按钮靠“只有图标”时的宽度规则，
  // 图标+文字靠“图标 + 间距 + 文字”整块居中（见 `Button::paint_content`）。
  auto icon_button_row = make_row(8.0f, /*wrap=*/true);
  icon_button_row->set_id("icon-button-row");
  for (const auto& [icon_name, variant] : std::vector<std::pair<std::string, Button::Variant>>{
           {"refresh", Button::Variant::Neutral},
           {"settings", Button::Variant::Neutral},
           {"search", Button::Variant::Ghost},
           {"edit", Button::Variant::Ghost},
           {"trash", Button::Variant::Ghost},
           {"send", Button::Variant::Primary}}) {
    // 空标签 = 纯图标按钮；`set_icon` 的名字必须在内置表里（否则不画也不占位）
    auto icon_button = std::make_unique<Button>("", variant);
    icon_button->set_id("btn-icon-" + icon_name);
    icon_button->set_icon(icon_name);
    icon_button_row->add_child(std::move(icon_button));
  }
  button_card->add_child(std::move(icon_button_row));
  button_card->add_child(std::make_unique<Divider>(false));

  // 图标 + 文字按钮：三种变体各一个，验证“合成整块居中”而非“文字居中”。
  auto icon_text_row = make_row(8.0f, /*wrap=*/true);
  icon_text_row->set_id("icon-text-row");
  for (const auto& [icon_name, label, variant] : std::vector<std::tuple<std::string, std::string, Button::Variant>>{
           {"plus", "新建", Button::Variant::Primary},
           {"upload", "上传", Button::Variant::Neutral},
           {"download", "导出", Button::Variant::Neutral},
           {"refresh", "刷新", Button::Variant::Ghost},
           {"trash", "删除", Button::Variant::Danger}}) {
    auto icon_text = std::make_unique<Button>(label, variant);
    icon_text->set_id("btn-icon-text-" + icon_name);
    icon_text->set_icon(icon_name);
    icon_text_row->add_child(std::move(icon_text));
  }
  button_card->add_child(std::move(icon_text_row));
  button_card->add_child(std::make_unique<Divider>(false));

  auto icon_strip = make_row(14.0f);
  icon_strip->set_id("icon-strip");
  for (const auto* icon_name :
       {"search", "settings", "user", "folder", "code", "terminal", "bell", "calendar", "star",
        "heart", "bolt", "shield", "cloud", "database", "send", "tag"}) {
    auto icon = std::make_unique<IconView>(icon_name, 18.0f);
    icon->set_tone(Tone::Muted);
    icon->set_id(std::string("icon-") + icon_name);
    icon_strip->add_child(std::move(icon));
  }
  button_card->add_child(std::move(icon_strip));
  page->add_child(std::move(button_card));

  // 表单
  auto form_card = make_card("card-form", "表单");
  auto search_input = std::make_unique<Input>();
  search_input->set_id("input-search");
  search_input->set_placeholder("搜索组件、图标或文档…");
  search_input->set_icon_prefix("search");
  auto* search_ptr = search_input.get();
  form_card->add_child(std::move(search_input));

  auto password_input = std::make_unique<Input>();
  password_input->set_id("input-password");
  password_input->set_placeholder("密码");
  password_input->set_password(true);
  form_card->add_child(std::move(password_input));

  auto form_actions = make_row(8.0f);
  auto submit_button = std::make_unique<Button>("提交", Button::Variant::Primary, Button::Size::Small);
  submit_button->set_id("btn-submit");
  auto* submit_ptr = submit_button.get();
  auto reset_button = std::make_unique<Button>("重置", Button::Variant::Ghost, Button::Size::Small);
  reset_button->set_id("btn-reset");
  auto* reset_ptr = reset_button.get();
  form_actions->add_child(std::move(submit_button));
  form_actions->add_child(std::move(reset_button));
  form_card->add_child(std::move(form_actions));
  page->add_child(std::move(form_card));

  // 进度
  auto progress_card = make_card("card-progress", "进度与状态（示例自绘组件）");
  progress_card->add_child(std::make_unique<ProgressRow>("光栅器覆盖率", 0.86f, Tone::Primary));
  progress_card->add_child(std::make_unique<ProgressRow>("字体缓存命中", 0.72f, Tone::Success));
  progress_card->add_child(std::make_unique<ProgressRow>("协议实现度", 0.94f, Tone::Accent));
  page->add_child(std::move(progress_card));

  submit_ptr->on_click = [search_ptr, hooks]() {
    hooks.set_status("已提交: " + search_ptr->value());
  };
  reset_ptr->on_click = [search_ptr, hooks]() {
    search_ptr->set_text("");
    hooks.set_status("已重置");
  };
  return page;
}

// ————————————————————————————————————————————————————————————————————————————
// 组件页：控件全集（此前一半组件从未被人看过）
// ————————————————————————————————————————————————————————————————————————————

/// 一个组件展示位（分类视图里的一行）。
struct ExhibitSlot {
  std::string section{};
  std::string title{};
  std::string names{};      ///< 逗号分隔的注册名（搜索命中用）
  Element* card{nullptr};   ///< 卡片容器（分类切换时切它的 visible）
};

[[nodiscard]] auto build_components(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  auto page = make_page("components", "组件",
                        "组件浏览器：左侧按分类筛选（或输入关键字搜索），右侧只显示命中的卡。"
                        "全部卡片始终在树上——分类只是切 visible，所以树自检与元素状态保留都不受影响。");

  // —— 分类桶 ——
  //
  // 为什么"全部卡都在树上、只切 visible"而不是按分类动态建卡：
  // ① 框架在 measure/arrange/paint/hit_test/semantics/visual 六处尊重 visible，
  //    隐藏子树零布局零绘制，成本与"没建"几乎等同；
  // ② **状态不丢**（编辑器里的文本、表格选中行、滑块位置切回来原样还在）——
  //    销毁重建会让质检时"改了一半切走再回来全没了"，那是最扫兴的体验；
  // ③ 启动树自检（audit.cpp / main.cpp）要求每个非懒组件都真的在树上，
  //    动态建卡会让它随分类而变红。
  // —— 分类 / 搜索的**共享状态** ——
  //
  // ⚠ 必须用 `shared_ptr` 持有，不能是 `build_components()` 的局部变量。
  // 本函数返回后页面仍会响应点击，而回调里要读「当前分类」与卡片清单——
  // 按引用捕获局部量 = 返回后全是悬垂引用。实测代价：点分类按钮直接
  // **0xC0000005 访问违例**（debug 档 `pages.cpp:2765` 的 `set_variant`，
  // 因为读到的 `Button*` 是回收过的内存），而 dev 档可能只是“点了没反应”——
  // 后者更难归因，因为看起来像“回调没接上”。
  //
  // 用 `shared_ptr` 而不是 `unique_ptr`：状态被 N 个回调共同持有，生命周期
  // 跟着"还有谁在用"走，不需要额外定义"页面什么时候销毁"。
  auto slots = std::make_shared<std::vector<ExhibitSlot>>();
  slots->reserve(64);
  // 当前选中的分类（空 = 全部）
  auto active_section = std::make_shared<std::string>();
  // 分类容器：每类一个 Panel，卡片挂在自己那一组下，切组 = 切这一组的 visible。
  auto group_ptrs = std::make_shared<std::array<Panel*, gallery::kExhibitSections.size()>>();
  auto groups_column = std::make_unique<Panel>(FlexDirection::Column);
  groups_column->set_id("exhibit-groups");
  groups_column->style().gap = 16.0f;
  for (std::size_t index = 0; index < gallery::kExhibitSections.size(); ++index) {
    auto group = std::make_unique<Panel>(FlexDirection::Column);
    group->set_id("exhibit-group-" + std::string(gallery::kExhibitSections[index].id));
    group->style().gap = 16.0f;
    group_ptrs->at(index) = group.get();
    groups_column->add_child(std::move(group));
  }

  // —— 分类导航（左）与卡片区（右）——
  auto browser = std::make_unique<Panel>(FlexDirection::Row);
  browser->set_id("component-browser");
  browser->style().gap = 20.0f;
  browser->style().align_items = Align::Start;

  auto side = std::make_unique<Panel>(FlexDirection::Column);
  side->set_id("exhibit-sidebar");
  side->style().width = 190.0f;
  side->style().gap = 4.0f;
  side->style().padding = Insets::all(10.0f);
  side->set_surface(Element::Surface::Alt);
  auto side_hint = std::make_unique<Text>("分类");
  side_hint->set_tone(Tone::Faint);
  side_hint->set_scale(Text::Scale::Xs2);
  side->add_child(std::move(side_hint));

  // 同样进 `shared_ptr`：回调要遍历它把选中态在各按钮间搬（见页尾接线处）。
  auto section_buttons =
      std::make_shared<std::array<Button*, gallery::kExhibitSections.size()>>();
  std::array<Text*, gallery::kExhibitSections.size()> section_counters{};
  for (std::size_t index = 0; index < gallery::kExhibitSections.size(); ++index) {
    auto button = std::make_unique<Button>(std::string(gallery::kExhibitSections[index].title),
                                           Button::Variant::Ghost, Button::Size::Small);
    button->set_id("exhibit-tab-" + std::string(gallery::kExhibitSections[index].id));
    button->style().justify = Justify::Start;
    button->style().text_align = TextAlign::Start;
    button->set_hint(std::string(gallery::kExhibitSections[index].hint));
    section_buttons->at(index) = button.get();
    side->add_child(std::move(button));
    // 该类有多少个展示位（数字随卡片登记而变，装上时填）
    auto count_text = std::make_unique<Text>("");
    count_text->set_id("exhibit-count-" + std::string(gallery::kExhibitSections[index].id));
    count_text->set_tone(Tone::Faint);
    count_text->set_scale(Text::Scale::Xs2);
    count_text->style().padding = Insets{0.0f, 0.0f, 0.0f, 12.0f};
    section_counters[index] = count_text.get();
    side->add_child(std::move(count_text));
  }
  // 分类说明（选中哪一类，这里显示那一类的"何时用"）
  auto section_hint = std::make_unique<Text>(std::string(gallery::kExhibitSections[0].hint));
  section_hint->set_id("exhibit-section-hint");
  section_hint->set_tone(Tone::Muted);
  section_hint->set_scale(Text::Scale::Xs);
  side->add_child(std::move(section_hint));
  browser->add_child(std::move(side));

  auto card_area = std::make_unique<Panel>(FlexDirection::Column);
  card_area->set_id("exhibit-card-area");
  card_area->style().gap = 12.0f;
  card_area->style().grow = true;
  auto search_input = std::make_unique<Input>();
  search_input->set_id("exhibit-search");
  search_input->set_placeholder("搜索组件名（如 tree / editor / 按钮）…");
  search_input->set_icon_prefix("search");
  auto* search_ptr = search_input.get();
  card_area->add_child(std::move(search_input));
  auto search_state = std::make_unique<Text>("");
  search_state->set_id("exhibit-search-state");
  search_state->set_tone(Tone::Faint);
  search_state->set_scale(Text::Scale::Xs);
  auto* search_state_ptr = search_state.get();
  card_area->add_child(std::move(search_state));
  card_area->add_child(std::move(groups_column));
  browser->add_child(std::move(card_area));
  page->add_child(std::move(browser));

  // 把一张卡挂进它所属的分类组（同时登记展示位）。
  //
  // 为什么收口成一个 lambda 而不是每张卡自己 page->add_child：分类归属、搜索索引、
  // 展示位登记三件事必须**同时发生**，分三处写必然漂移（漏一处就出现"能搜到但不显示"
  // 或"显示了却不受分类控制"）。
  //
  // 捕获用**值**（`slots`/`group_ptrs` 是 `shared_ptr`，值拷 = 共享所有权），
  // 不能用引用——本函数返回后它仍会被调用，引用即悬垂。
  const auto attach = [slots, group_ptrs](std::string_view section, std::unique_ptr<Card> card,
                                          std::string_view title, std::string_view names) {
    const std::size_t index = gallery::section_index(section);
    if (index >= gallery::kExhibitSections.size()) return;   // 分类名写错（表是编译期常量，不会错）
    ExhibitSlot slot{.section = std::string(section), .title = std::string(title),
                     .names = std::string(names), .card = card.get()};
    slots->push_back(std::move(slot));
    group_ptrs->at(index)->add_child(std::move(card));
  };

  // —— 选择控件 ——
  auto choice_card = make_card("card-choice", "选择控件");
  auto choice_row = make_row(28.0f, /*wrap=*/true);
  auto check_group = std::make_unique<Panel>(FlexDirection::Column);
  check_group->style().gap = 8.0f;
  check_group->add_child(make_caption("Checkbox"));
  for (const auto& [label, checked, enabled] :
       std::vector<std::tuple<std::string, bool, bool>>{
           {"启用硬件加速", true, true}, {"记录调试日志", false, true}, {"不可用项", false, false}}) {
    auto box = std::make_unique<Checkbox>(label);
    box->set_id("cb-" + st::ascii_lower(label));
    box->set_checked(checked);
    box->set_enabled(enabled);
    check_group->add_child(std::move(box));
  }
  choice_row->add_child(std::move(check_group));

  auto radio_group = std::make_unique<Panel>(FlexDirection::Column);
  radio_group->style().gap = 8.0f;
  radio_group->add_child(make_caption("Radio"));
  for (const auto& [label, checked] : std::vector<std::pair<std::string, bool>>{
           {"软件光栅器", true}, {"X11 后端", false}, {"Wayland 后端", false}}) {
    auto radio = std::make_unique<Radio>(label);
    radio->set_id("radio-" + st::ascii_lower(label));
    radio->set_checked(checked);
    radio_group->add_child(std::move(radio));
  }
  choice_row->add_child(std::move(radio_group));

  auto switch_group = std::make_unique<Panel>(FlexDirection::Column);
  switch_group->style().gap = 8.0f;
  switch_group->add_child(make_caption("Switch"));
  for (const auto& [label, checked, enabled] : std::vector<std::tuple<std::string, bool, bool>>{
           {"无头模式", true, true}, {"垂直同步", false, true}, {"只读", false, false}}) {
    auto toggle = std::make_unique<Switch>(label);
    toggle->set_id("sw-" + st::ascii_lower(label));
    toggle->set_checked(checked);
    toggle->set_enabled(enabled);
    switch_group->add_child(std::move(toggle));
  }
  choice_row->add_child(std::move(switch_group));
  choice_card->add_child(std::move(choice_row));
  attach("toggle", std::move(choice_card), "选择控件（Checkbox / Radio / Switch）", "Checkbox,Radio,Switch");

  // —— 滑块 ——
  auto slider_card = make_card("card-slider", "滑块");
  for (const auto& [label, value] : std::vector<std::pair<std::string, float>>{
           {"不透明度", 0.72f}, {"圆角半径", 0.35f}, {"动画时长", 0.90f}}) {
    auto slider = std::make_unique<Slider>(value);
    slider->set_id("slider-" + st::ascii_lower(label));
    slider->set_label(label);
    slider->style().width = 420.0f;
    slider_card->add_child(std::move(slider));
  }
  attach("input", std::move(slider_card), "滑块（Slider）", "Slider");

  // —— 标签页 ——
  auto tabs_card = make_card("card-tabs", "标签页");
  auto tabs = std::make_unique<Tabs>();
  tabs->set_id("demo-tabs");
  tabs->set_tabs({"外观", "行为", "数据"});
  auto* tabs_ptr = tabs.get();
  tabs_card->add_child(std::move(tabs));

  auto tabs_body = std::make_unique<Panel>(FlexDirection::Column);
  tabs_body->set_id("tabs-body");
  tabs_body->style().gap = 6.0f;
  std::array<Text*, 3> tab_texts{};
  for (std::size_t index = 0; index < 3; ++index) {
    auto text = std::make_unique<Text>(std::vector<std::string>{
        "外观页：颜色/圆角/阴影全部来自设计令牌，改令牌即改全局——且对比度有测试兜底。",
        "行为页：键盘 Tab 可遍历、Enter 激活、滚轮与方向键滚动，焦点环是键盘可达性的唯一线索。",
        "数据页：列表用业务 key 对齐（sync_items），刷新不会让选中态与 id 漂移。",
    }[index]);
    text->set_tone(Tone::Muted);
    text->set_id(std::format("tab-body-{}", index));
    text->set_visible(index == 0);
    tab_texts[index] = text.get();
    tabs_body->add_child(std::move(text));
  }
  tabs_card->add_child(std::move(tabs_body));
  attach("nav", std::move(tabs_card), "标签页（Tabs）", "Tabs");
  tabs_ptr->on_change = [tab_texts, hooks](std::size_t index) {
    for (std::size_t each = 0; each < tab_texts.size(); ++each) {
      tab_texts[each]->set_visible(each == index);
    }
    hooks.set_status(std::format("标签页切到 #{}", index));
  };

  // —— 下拉选择（浮层：面板挂到 UiRoot 叠加层，绘制在内容之上、事件优先命中）——
  auto select_card = make_card("card-select", "下拉选择");
  select_card->add_child(make_caption("点击展开：面板是叠加层，不占内容布局"));
  auto select = std::make_unique<Select>();
  select->set_id("demo-select");
  select->style().width = 260.0f;
  select->set_placeholder("选择渲染后端…");
  select->add_option("headless", "headless（无头离屏）");
  select->add_option("win32", "win32（真实窗口）");
  select->add_option("x11", "x11（Linux 窗口）");
  select->add_option("wayland", "wayland（Linux 窗口）");
  select->set_selected_index(0);
  auto* select_ptr = select.get();
  select_card->add_child(std::move(select));
  auto select_state = std::make_unique<Text>("当前：headless（无头离屏）");
  select_state->set_id("select-state");
  select_state->set_tone(Tone::Faint);
  select_state->set_scale(Text::Scale::Xs);
  auto* select_state_ptr = select_state.get();
  select_card->add_child(std::move(select_state));
  attach("select", std::move(select_card), "下拉选择（Select / SelectPanel）", "Select,SelectPanel");

  select_ptr->overlay_host = [hooks](std::unique_ptr<Element> panel) {
    hooks.add_overlay(std::move(panel));
  };
  select_ptr->overlay_remove = [hooks](Element* panel) { hooks.remove_overlay(panel); };
  select_ptr->on_change = [select_ptr, select_state_ptr, hooks](std::string_view value) {
    const std::string label(select_ptr->selected_label());
    select_state_ptr->set_content(std::format("当前：{}（值 {}）", label, value));
    hooks.set_status(std::format("已选择 {}（值 {}）", label, value));
  };

  // —— 主题选择器（内置主题库色卡墙；选中回调由装配层接 Application::set_theme_name）——
  auto theme_card = make_card("card-theme", "主题选择");
  theme_card->add_child(make_caption("ThemePicker：内置主题库色卡墙（中文名 + 三段拼色样品），点击即选"));
  auto theme_picker = std::make_unique<ThemePicker>();
  theme_picker->set_id("demo-theme-picker");
  theme_picker->style().width = 48.0f;
  auto* theme_picker_ptr = theme_picker.get();
  theme_card->add_child(std::move(theme_picker));
  auto theme_state = std::make_unique<Text>("当前：亮色");
  theme_state->set_id("theme-state");
  theme_state->set_tone(Tone::Faint);
  theme_state->set_scale(Text::Scale::Xs);
  auto* theme_state_ptr = theme_state.get();
  theme_card->add_child(std::move(theme_state));
  attach("advanced", std::move(theme_card), "主题选择（ThemePicker）", "ThemePicker");

  theme_picker_ptr->on_change = [theme_state_ptr, hooks](std::string_view name) {
    // 模态弹窗/真实切换由宿主契约自动接通（上树后 host_apply_theme 生效）；
    // 这里只回显演示态。
    theme_state_ptr->set_content(std::format("当前：{}（已自动切换：宿主契约）",
                                             st::ui::builtin_theme_display_name(name)));
    hooks.set_status(std::format("已选主题 {}", name));
  };

  // —— 反馈与徽标 ——
  auto feedback_card = make_card("card-feedback", "反馈与徽标");
  feedback_card->add_child(make_caption("Badge（各语义色）"));
  auto badge_row = make_row(8.0f, true);
  badge_row->set_id("badge-row");
  for (const auto& [text, tone] : std::vector<std::pair<std::string, Tone>>{
           {"默认", Tone::Default}, {"主色", Tone::Primary}, {"成功", Tone::Success},
           {"警告", Tone::Warning}, {"危险", Tone::Danger}, {"强调", Tone::Accent}}) {
    auto badge = std::make_unique<Badge>(text, tone);
    badge->set_id("badge-" + st::ascii_lower(text));
    badge_row->add_child(std::move(badge));
  }
  feedback_card->add_child(std::move(badge_row));

  feedback_card->add_child(make_caption("Chip（可关闭）× Avatar（三档尺寸）× Spinner"));
  auto chip_row = make_row(10.0f, true);
  auto* chip_row_ptr = chip_row.get();
  for (const auto& [text, closable] : std::vector<std::pair<std::string, bool>>{
           {"C++23", false}, {"零依赖", false}, {"可关闭", true}, {"再点一次消失", true}}) {
    auto chip = std::make_unique<Chip>(text, closable);
    auto* chip_self = chip.get();
    chip->set_id("chip-" + st::ascii_lower(text));
    if (closable) {
      // `on_close` 是 `void()`，不带自身参数：在 lambda 外先取到裸指针即可
      //（组件不掌握自己的所有权，"移不移除"由宿主决定）。
      chip_self->on_close = [chip_row_ptr, chip_self, text, hooks]() {
        if (Element* parent = chip_self->parent(); parent != nullptr && parent == chip_row_ptr) {
          (void)parent->remove_child(chip_self);
          hooks.set_status(std::format("已移除标签「{}」", text));
        }
      };
    }
    chip_row->add_child(std::move(chip));
  }
  for (const float size : {28.0f, 36.0f, 48.0f}) {
    auto avatar = std::make_unique<Avatar>("霜天", size);
    avatar->set_id(std::format("avatar-{}", static_cast<int>(size)));
    chip_row->add_child(std::move(avatar));
  }
  auto spinner = std::make_unique<Spinner>();
  spinner->set_id("demo-spinner");
  chip_row->add_child(std::move(spinner));
  feedback_card->add_child(std::move(chip_row));

  feedback_card->add_child(make_caption("ProgressBar（内置组件，对比页面上的自绘 ProgressRow）"));
  for (const auto& [id, value, tone] :
       std::vector<std::tuple<std::string, float, Tone>>{{"progress-build", 0.62f, Tone::Primary},
                                                         {"progress-sync", 0.28f, Tone::Warning},
                                                         {"progress-done", 1.0f, Tone::Success}}) {
    auto bar = std::make_unique<ProgressBar>(value);
    bar->set_id(id);
    bar->set_tone(tone);
    bar->style().width = 420.0f;
    feedback_card->add_child(std::move(bar));
  }
  attach("feedback", std::move(feedback_card), "反馈与徽标（Badge / Chip / Avatar / Spinner）", "Badge,Chip,Avatar,AvatarGroup,Spinner");

  // —— 窗框（自绘标题栏）——
  //
  // 为什么摆在这一页：窗框是**组件**而不是平台特性（`CONVENTIONS.md` §10 第 7 条），
  // 而它跨平台长得一样——正是本页"组件集巡检"要盯的东西。
  //
  // ⚠ 这里的三个按钮在无头/不支持窗口控制时**照样画、动作如实拒绝**：
  // 这就是"画面跨平台一致、能力如实上报"那份契约在示例里的可见形态。
  auto titlebar_card = make_card("card-titlebar", "窗框（自绘标题栏）");
  titlebar_card->add_child(make_caption(
      "窗口装饰一律自绘：不依赖系统标题栏。标题区可拖动/双击最大化，边缘 6px 内为缩放带；"
      "右侧三按钮经 WindowControl 端口生效（无窗口时如实拒绝，但画面不变）"));
  auto demo_bar = std::make_unique<st::ui::TitleBar>("gallery · 霜天");
  demo_bar->set_id("demo-titlebar");
  demo_bar->set_icon("layers");
  demo_bar->set_window_control(hooks.window_control);
  demo_bar->style().width = 640.0f;
  titlebar_card->add_child(std::move(demo_bar));
  titlebar_card->add_child(make_caption(
      "注：真实窗口的窗框在应用最顶层（`gbcode` 示例）；此处是同一个组件在卡片里的一面"));
  attach("advanced", std::move(titlebar_card), "窗框（TitleBar / WindowFrame）", "TitleBar,WindowFrame");

  // —— 图标全集（逐个核对描边完整性）——
  auto icons_card = make_card("card-icons", std::format("图标全集（{} 个：描边由线段四边形与顶点圆求并，"
                                                        "绕向不一致时会被非零环绕规则抵消——这正是曾经的缺陷现场）",
                                                        Icon::names().size()));
  auto icon_grid = make_row(2.0f, /*wrap=*/true);
  icon_grid->set_id("icon-grid");
  for (const auto& name : Icon::names()) {
    icon_grid->add_child(std::make_unique<IconCell>(std::string(name)));
  }
  icons_card->add_child(std::move(icon_grid));

  // —— SVG 图标集（矢量数据源：同一图标多尺寸渲染，任意缩放清晰）——
  // 首次构建该卡时把编译期嵌入的 sprite 装进进程级注册表（幂等；随后
  // IconView/Icon::draw 走「内置表优先、SVG 补位」的统一入口）。
  static const bool sprite_loaded = [] {
    const auto sprite = b::embed<"apps/gallery/assets/icons.svg">();
    return st::ui::svg_registry().load_sprite(
        std::string_view(sprite.data(), sprite.length()));
  }();
  const auto svg_ids = st::ui::svg_registry().ids();
  auto svg_card = make_card("card-svg-icons",
                            std::format("SVG 图标集（{} 个：矢量数据源 · 按目标尺寸重新光栅化 · "
                                        "任意缩放清晰 · Lucide 风格 sprite）",
                                        svg_ids.size() - (sprite_loaded ? 0 : 0)));
  auto svg_head = std::make_unique<st::ui::Text>(
      std::format("装载 {} 个图标；同一图标从 16px 到 64px 逐级放大——边缘始终平滑（位图放大会糊）",
                  svg_ids.size()));
  svg_head->set_scale(Text::Scale::Xs);
  svg_head->set_tone(st::ui::Tone::Muted);
  svg_card->add_child(std::move(svg_head));
  auto svg_grid = make_row(2.0f, /*wrap=*/true);
  svg_grid->set_id("svg-icon-grid");
  for (const auto& id : svg_ids) {
    svg_grid->add_child(std::make_unique<SvgIconCell>(id));
  }
  svg_card->add_child(std::move(svg_grid));
  attach("basic", std::move(svg_card), "SVG 图标集（矢量 sprite）", "Icon");
  {
    auto gl_card = make_card("card-gl", "三维视图（OpenGL）");
    auto view = std::make_unique<st::ui::SceneView>(st::ui::SceneShape::Cube);
    view->set_id("gl-view");
    view->set_preferred_height(200.0f);
    gl_card->add_child(std::move(view));
  attach("advanced", std::move(gl_card), "三维视图（SceneView）", "");
  }

  attach("basic", std::move(icons_card), "图标全集（内置矢量）", "Icon");

  // —— 文字样式 ——
  auto type_card = make_card("card-typography", "文字样式");
  for (std::uint32_t level = 1; level <= 3; ++level) {
    auto heading = std::make_unique<Heading>(std::format("Heading {} · 标题层级", level), level);
    heading->set_id(std::format("type-heading-{}", level));
    type_card->add_child(std::move(heading));
  }
  const st::ui::Theme light_theme = st::ui::Theme::light();
  const auto& metrics = light_theme.metrics();
  for (const auto& [label, size] : std::vector<std::pair<std::string, float>>{
           {"font_base 14 · 正文", metrics.font_base},
           {"font_sm 13 · 次要", metrics.font_sm},
           {"font_xs 12 · 辅助", metrics.font_xs}}) {
    auto text = std::make_unique<Text>(label);
    text->set_font_size(size);
    text->set_id("type-body-" + st::ascii_lower(label.substr(0, 9)));
    type_card->add_child(std::move(text));
  }
  auto tone_row = make_row(16.0f, true);
  for (const auto& [label, tone] : std::vector<std::pair<std::string, Tone>>{
           {"Default", Tone::Default}, {"Muted", Tone::Muted}, {"Faint", Tone::Faint},
           {"Primary", Tone::Primary}, {"Accent", Tone::Accent}, {"Success", Tone::Success},
           {"Warning", Tone::Warning}, {"Danger", Tone::Danger}}) {
    auto text = std::make_unique<Text>(label);
    text->set_tone(tone);
    text->set_id("tone-" + st::ascii_lower(label));
    tone_row->add_child(std::move(text));
  }
  type_card->add_child(std::move(tone_row));
  attach("basic", std::move(type_card), "文字样式（Text / Heading）", "Text,Heading");

  // —— 分栏（SplitView；v0.1.5 补全：由「示例级自绘升为框架组件」）——
  auto split_card = make_card("card-split", "可拖拽分栏（SplitView）");
  split_card->add_child(make_caption(
      "拖拽中间手柄改比例（悬停变粗、拖拽主色）；键盘 ←/→ 步进、双击归位；"
      "控制通道：set ratio / invoke step_forward·reset——两个面板是真实子元素（tree 可查）"));
  auto split_demo = std::make_unique<SplitView>();
  split_demo->set_id("demo-split");
  split_demo->style().height = 140.0f;
  split_demo->set_ratio(0.4f, false);
  split_demo->set_min_ratio(0.15f);
  {
    auto left = std::make_unique<Panel>(FlexDirection::Column);
    left->set_id("demo-split-left");
    left->style().padding = Insets::all(10.0f);
    left->style().gap = 6.0f;
    auto left_title = std::make_unique<Text>("左面板");
    left_title->set_weight(FontWeight::SemiBold);
    left_title->set_scale(Text::Scale::Xs);
    left->add_child(std::move(left_title));
    auto left_note = std::make_unique<Text>("拖右边的手柄\n改变两侧比例");
    left_note->set_tone(Tone::Faint);
    left_note->set_scale(Text::Scale::Xs);
    left->add_child(std::move(left_note));
    split_demo->set_first(std::move(left));
  }
  {
    auto right = std::make_unique<Panel>(FlexDirection::Column);
    right->set_id("demo-split-right");
    right->style().padding = Insets::all(10.0f);
    right->style().gap = 6.0f;
    auto right_title = std::make_unique<Text>("右面板");
    right_title->set_weight(FontWeight::SemiBold);
    right_title->set_scale(Text::Scale::Xs);
    right->add_child(std::move(right_title));
    auto right_note = std::make_unique<Text>("双击手柄回 50%；\n上下方向用 orientation=vertical");
    right_note->set_tone(Tone::Faint);
    right_note->set_scale(Text::Scale::Xs);
    right->add_child(std::move(right_note));
    split_demo->set_second(std::move(right));
  }
  SplitView* split_demo_ptr = split_demo.get();
  auto split_actions = make_row(8.0f, /*wrap=*/true);
  const auto make_split_button = [&](const char* id, const char* label,
                                     const char* argument) {
    auto button = std::make_unique<Button>(label, Button::Variant::Neutral,
                                           Button::Size::Small);
    button->set_id(id);
    button->on_click = [split_demo_ptr, argument]() {
      (void)split_demo_ptr->invoke_action("set", argument);
    };
    return button;
  };
  split_actions->add_child(make_split_button("split-set-30", "30%", "0.3"));
  split_actions->add_child(make_split_button("split-set-50", "50%", "0.5"));
  split_actions->add_child(make_split_button("split-set-70", "70%", "0.7"));
  auto vertical_button = std::make_unique<Button>("切上下分栏", Button::Variant::Ghost,
                                                 Button::Size::Small);
  vertical_button->set_id("split-toggle-orientation");
  vertical_button->on_click = [split_demo_ptr]() {
    const bool horizontal =
        split_demo_ptr->get_property("orientation").value_or("horizontal") == "horizontal";
    (void)split_demo_ptr->set_property("orientation", horizontal ? "vertical" : "horizontal");
    split_demo_ptr->style().height = horizontal ? 220.0f : 140.0f;
    split_demo_ptr->mark_layout_dirty();
  };
  split_actions->add_child(std::move(vertical_button));
  split_card->add_child(std::move(split_actions));
  split_card->add_child(std::move(split_demo));
  attach("nav", std::move(split_card), "可拖拽分栏（SplitView）", "SplitView");

  // —— 导航与定位（2026-11-08 补全：此前这四类控件在画廊零出现）——
  auto nav_card = make_card("card-nav", "导航与定位");
  nav_card->add_child(make_caption(
      "Breadcrumb：分段路径（末段=当前位置、不可点；超宽折叠中段但保留两端）"));
  auto crumb = std::make_unique<Breadcrumb>();
  crumb->set_id("demo-breadcrumb");
  crumb->set_segments({{.label = "首页", .icon = "home"},
                       {.label = "组件", .value = "components"},
                       {.label = "导航", .value = "nav", .icon = "layers"}});
  crumb->style().width = 520.0f;
  auto* crumb_ptr = crumb.get();
  nav_card->add_child(std::move(crumb));
  auto crumb_state = std::make_unique<Text>("点前两段可回退（末段是当前位置，默认不可点）");
  crumb_state->set_id("breadcrumb-state");
  crumb_state->set_tone(Tone::Faint);
  crumb_state->set_scale(Text::Scale::Xs);
  auto* crumb_state_ptr = crumb_state.get();
  nav_card->add_child(std::move(crumb_state));
  crumb_ptr->on_navigate = [crumb_state_ptr, hooks](std::string_view value) {
    crumb_state_ptr->set_content(std::format("已导航到「{}」（按业务值回调，不用段序号）", value));
    hooks.set_status(std::format("面包屑：{}", value));
  };

  nav_card->add_child(make_caption(
      "Pagination：页码窗口固定 2s+1，靠边时向中间撑开（页码条长度恒定，按钮不集体跳）"));
  auto pager = std::make_unique<Pagination>();
  pager->set_id("demo-pagination");
  pager->set_page_count(30);
  pager->set_page(15);
  pager->style().width = 420.0f;
  auto* pager_ptr = pager.get();
  nav_card->add_child(std::move(pager));
  auto pager_state = std::make_unique<Text>("第 15 / 30 页");
  pager_state->set_id("pagination-state");
  pager_state->set_tone(Tone::Faint);
  pager_state->set_scale(Text::Scale::Xs);
  auto* pager_state_ptr = pager_state.get();
  nav_card->add_child(std::move(pager_state));
  pager_ptr->on_change = [pager_state_ptr, hooks](int current_page) {
    pager_state_ptr->set_content(std::format("第 {} / 30 页", current_page));
    hooks.set_status(std::format("翻到第 {} 页", current_page));
  };

  nav_card->add_child(make_caption(
      "Steps：已完成画对勾、进行中外圈光环、待办淡描边；连线颜色取左端那一步的状态"));
  auto steps = std::make_unique<Steps>();
  steps->set_id("demo-steps");
  steps->set_titles({"打开工程", "选择模板", "导出产物"});
  steps->set_current(1);
  steps->style().height = 48.0f;
  steps->style().width = 560.0f;
  auto* steps_ptr = steps.get();
  nav_card->add_child(std::move(steps));
  auto steps_actions = make_row(8.0f, /*wrap=*/true);
  const auto make_steps_button = [&](const char* id, const char* label, const char* action) {
    auto button = std::make_unique<Button>(label, Button::Variant::Ghost, Button::Size::Small);
    button->set_id(id);
    button->on_click = [steps_ptr, action]() { (void)steps_ptr->invoke_action(action, ""); };
    return button;
  };
  steps_actions->add_child(make_steps_button("steps-prev", "上一步", "prev"));
  steps_actions->add_child(make_steps_button("steps-next", "下一步", "next"));
  steps_actions->add_child(make_steps_button("steps-done", "全部完成", "done"));
  nav_card->add_child(std::move(steps_actions));

  nav_card->add_child(make_caption(
      "SegmentedControl：选中段有随动滑块（motion_normal 滑动）；键盘 ←/→ 循环切换"));
  auto segmented = std::make_unique<SegmentedControl>();
  segmented->set_id("demo-segmented");
  segmented->set_options({"日", "周", "月"});
  segmented->set_stretch(true);
  segmented->style().width = 240.0f;
  auto* segmented_ptr = segmented.get();
  nav_card->add_child(std::move(segmented));
  auto segmented_state = std::make_unique<Text>("当前：日");
  segmented_state->set_id("segmented-state");
  segmented_state->set_tone(Tone::Faint);
  segmented_state->set_scale(Text::Scale::Xs);
  auto* segmented_state_ptr = segmented_state.get();
  nav_card->add_child(std::move(segmented_state));
  segmented_ptr->on_change = [segmented_ptr, segmented_state_ptr, hooks](int index) {
    segmented_state_ptr->set_content(
        std::format("当前：{}（序号 {}）", segmented_ptr->selected_label(), index));
    hooks.set_status(std::format("分段切到「{}」", segmented_ptr->selected_label()));
  };
  attach("nav", std::move(nav_card), "导航与定位（面包屑 / 分页 / 步骤 / 分段）", "Breadcrumb,Pagination,Steps,SegmentedControl");

  // —— HTML 预览（自研排版 + 基础 CSS 子集）——
  auto html_card = make_card("card-html", "HTML 预览（基础 CSS）");
  html_card->add_child(make_caption(
      "自研 HTML+CSS 子集排版：标签/class/id 选择器、特异性与继承、块级流与行内折行、列表/表格/pre"));
  auto html_view = std::make_unique<st::ui::HtmlView>(std::string(R"(
<style>
  body { color: #1b1f24; font-size: 15px; }
  h2 { color: #2563eb; font-size: 22px; margin-bottom: 6px; }
  .lead { color: #4b5563; font-size: 15px; margin-bottom: 10px; }
  .box { background: #eef2ff; padding: 10px; border-left: 4px solid #2563eb; margin: 8px 0; }
  .box strong { color: #1d4ed8; }
  ul { margin-top: 6px; }
  li { margin-bottom: 3px; }
  code { background: #f3f4f6; padding: 2px; color: #b91c1c; }
  td { padding: 4px; border: 1px solid #d1d5db; }
  th { padding: 4px; border: 1px solid #d1d5db; }
</style>
<h2>HtmlView 能力演示</h2>
<p class="lead">这是一段正文，包含 <b>粗体</b>、<i>斜体</i>、<code>行内代码</code>
与 <a href="https://example.com">一个链接</a>。超长文本会自动折行——中文没有空格也可以逐字断行。</p>
<div class="box">引用式提示块：<strong>背景色 + 左边框</strong>由 CSS 控制，不是写死的。</div>
<p>无序列表：</p>
<ul><li>标签 / <code>.class</code> / <code>#id</code> 选择器</li>
<li>后代会与子代选择器</li>
<li>层叠：特异性 + 顺序 + !important</li></ul>
<pre>code block
  保留空白
    缩进不变</pre>
<table><tr><th>能力</th><th>状态</th></tr>
<tr><td>块级排版</td><td>支持</td></tr>
<tr><td>flex / float</td><td>忽略</td></tr></table>
)"));
  html_view->set_id("demo-html-view");
  html_view->style().height = 380.0f;
  auto* html_view_ptr = html_view.get();
  html_card->add_child(std::move(html_view));
  html_view_ptr->on_link_click = [hooks](std::string_view url) {
    hooks.set_status(std::format("点了链接：{}", url));
  };
  attach("editor", std::move(html_card), "HTML 预览（HtmlView）", "HtmlView");

  // —— 反馈与状态（补全包二：EmptyState / Banner / Skeleton / StatusDot / AvatarGroup）——
  auto status_showcase_card = make_card("card-status-showcase", "反馈与状态（空态 / 通知条 / 骨架屏 / 状态点 / 头像组）");
  status_showcase_card->add_child(make_caption(
      "均自带布局与命中：空态的图标-标题-说明-动作四块、通知条的色调-图标-关闭、骨架的呼吸（时间驱动）、状态点的墨迹对齐、头像组的 +N 溢出"));

  // Banner：四档语义色调，最上面一条可关。
  auto banner_info = std::make_unique<Banner>("有新版本可用", Tone::Primary);
  banner_info->set_description("重启后生效；它占位在内容流里，不会被忽略");
  banner_info->set_action("重启");
  banner_info->set_closable(true);
  banner_info->set_id("demo-banner-info");
  auto* banner_info_ptr = banner_info.get();
  status_showcase_card->add_child(std::move(banner_info));

  auto banner_warn = std::make_unique<Banner>("网络连接不稳定", Tone::Warning);
  banner_warn->set_description("部分请求可能超时");
  banner_warn->set_id("demo-banner-warn");
  status_showcase_card->add_child(std::move(banner_warn));

  // 状态点：五档一行排开（颜色差异一眼可见）。
  auto status_row = make_row(16.0f, /*wrap=*/true);
  struct StatusSpec {
    const char* id;
    const char* label;
    StatusDot::State state;
  };
  const StatusSpec statuses[] = {{"demo-dot-ok", "正常", StatusDot::State::Ok},
                                 {"demo-dot-warn", "降级", StatusDot::State::Warn},
                                 {"demo-dot-error", "故障", StatusDot::State::Error},
                                 {"demo-dot-idle", "空闲", StatusDot::State::Idle},
                                 {"demo-dot-busy", "连接中", StatusDot::State::Busy}};
  for (const auto& spec : statuses) {
    auto dot = std::make_unique<StatusDot>(spec.label, spec.state);
    dot->set_id(spec.id);
    status_row->add_child(std::move(dot));
  }
  status_showcase_card->add_child(std::move(status_row));

  // 头像组： 全部放得下 / 溢成 +N 两种。
  auto avatars = std::make_unique<AvatarGroup>();
  avatars->set_members({"张三", "李四", "王五", "赵六", "孙七"});
  avatars->set_id("demo-avatars");
  status_showcase_card->add_child(std::move(avatars));

  auto avatars_narrow = std::make_unique<AvatarGroup>();
  avatars_narrow->set_members({"A", "B", "C", "D", "E", "F", "G", "H"});
  avatars_narrow->set_max_visible(3);
  avatars_narrow->set_id("demo-avatars-capped");
  status_showcase_card->add_child(std::move(avatars_narrow));

  // 骨架屏： 三行文本 + 一个头像位。
  auto skeleton_row = make_row(16.0f, /*wrap=*/false);
  auto skeleton_circle = std::make_unique<Skeleton>();
  skeleton_circle->set_shape(Skeleton::Shape::Circle);
  skeleton_circle->style().width = 48.0f;
  skeleton_circle->style().height = 48.0f;
  skeleton_circle->set_pulse(false);   // 画廊截图要可复现：相位固定在 t=0
  skeleton_circle->set_id("demo-skeleton-circle");
  skeleton_row->add_child(std::move(skeleton_circle));

  auto skeleton_text = std::make_unique<Skeleton>(3);
  skeleton_text->set_shape(Skeleton::Shape::Text);
  skeleton_text->style().width = 220.0f;
  skeleton_text->style().height = 48.0f;
  skeleton_text->set_pulse(false);
  skeleton_text->set_id("demo-skeleton-text");
  skeleton_row->add_child(std::move(skeleton_text));
  status_showcase_card->add_child(std::move(skeleton_row));

  // 空态：带主动作。
  auto empty_demo = std::make_unique<EmptyState>("还没有任何项目", "创建第一个项目开始同步的体验");
  empty_demo->set_action("新建项目");
  empty_demo->set_size(EmptyState::Size::Small);
  empty_demo->set_id("demo-empty-state");
  auto* empty_ptr = empty_demo.get();
  status_showcase_card->add_child(std::move(empty_demo));

  auto feedback_state = std::make_unique<Text>("点主按钮 / 关通知可以试：状态会显示在这里");
  feedback_state->set_id("feedback-state");
  feedback_state->set_tone(Tone::Faint);
  feedback_state->set_scale(Text::Scale::Xs);
  auto* feedback_state_ptr = feedback_state.get();
  status_showcase_card->add_child(std::move(feedback_state));
  attach("feedback", std::move(status_showcase_card), "反馈与状态（空态 / 通知条 / 骨架 / 状态点 / 头像组）", "EmptyState,Banner,Skeleton,StatusDot,AvatarGroup");

  // 回调要在卡片挂上之后再接（否则钩子里的 status 写不到已存在的控件上）。
  empty_ptr->on_action = [hooks, feedback_state_ptr] {
    feedback_state_ptr->set_content("空态的主按钮被点了（on_action 已派发）");
    hooks.set_status("空态：新建项目");
  };
  banner_info_ptr->on_dismiss = [hooks, feedback_state_ptr] {
    feedback_state_ptr->set_content("通知条已被关闭（dismiss 会把自身设为不可见）");
    hooks.set_status("通知条：已关闭");
  };

  // —— 输入与表单（补全包三：NumberInput / SearchBox / FormRow / RadioGroup / TagInput）——
  auto input_form_card = make_card("card-input-form", "输入与表单（数值 / 搜索 / 表单行 / 单选组 / 标签）");
  input_form_card->add_child(make_caption(
      "数值框：区间夹取 + 步进 + 非法输入不污染值；搜索框：放大镜 + 清除 × + 计数徽标；表单行：标签列对齐 + 错误文案占位；单选组：互斥 + 方向键跳过禁用；标签：折行 + 去重 + 空草稿退格删尾"));

  auto form_row1 = make_row(12.0f, /*wrap=*/true);
  auto num_demo = std::make_unique<NumberInput>(5.0);
  num_demo->set_min(0.0);
  num_demo->set_max(100.0);
  num_demo->set_step(5.0);
  num_demo->set_suffix("%");
  num_demo->style().width = 120.0f;
  num_demo->set_id("demo-number");
  form_row1->add_child(std::move(num_demo));

  auto search_demo = std::make_unique<SearchBox>("搜索组件…");
  search_demo->set_value("table");
  search_demo->set_count(3);
  search_demo->style().width = 240.0f;
  search_demo->set_id("demo-search");
  form_row1->add_child(std::move(search_demo));
  input_form_card->add_child(std::move(form_row1));

  // 表单行：同一标签宽 + 一个错误态。
  auto row_a = std::make_unique<FormRow>("项目名");
  row_a->set_label_width(80.0f);
  row_a->set_required(true);
  auto input_a = std::make_unique<Input>();
  input_a->set_text("shuangtian");
  input_a->set_id("demo-form-input-a");
  row_a->add_child(std::move(input_a));
  row_a->set_id("demo-form-row-a");
  input_form_card->add_child(std::move(row_a));

  auto row_b = std::make_unique<FormRow>("端口");
  row_b->set_label_width(80.0f);
  row_b->set_required(true);
  row_b->set_error("端口已被占用，请换一个");
  auto input_b = std::make_unique<Input>();
  input_b->set_text("8080");
  input_b->set_id("demo-form-input-b");
  row_b->add_child(std::move(input_b));
  row_b->set_id("demo-form-row-b");
  input_form_card->add_child(std::move(row_b));

  // 单选组：水平 + 一个禁用项（键盘可跳）。
  auto radio_demo = std::make_unique<RadioGroup>();
  radio_demo->set_options({RadioOption{"浅色", "light", true},
                           RadioOption{"深色", "dark", true},
                           RadioOption{"跟随系统", "auto", false}});
  radio_demo->set_direction(RadioGroup::Direction::Horizontal);
  radio_demo->set_value("dark");
  radio_demo->set_id("demo-radio-group");
  auto* radio_ptr = radio_demo.get();
  input_form_card->add_child(std::move(radio_demo));

  // 标签输入：多到需要折行。
  //
  // 显式给高：`TagInput` 的高度由内容行数决定，但父级（卡片列布局）会把它
  // 拉到剩余高度，于是框底会空出一大片（截图实测）。这里按「一行标签 + 内边距」给死。
  auto tag_demo = std::make_unique<TagInput>();
  tag_demo->set_tags({"C++", "Rust", "Qt", "自绘渲染", "无头测试", "跨平台"});
  tag_demo->style().width = 420.0f;
  tag_demo->style().height = 40.0f;
  tag_demo->set_id("demo-tag-input");
  input_form_card->add_child(std::move(tag_demo));

  auto form_state = std::make_unique<Text>("改单选 / 加标签 / 步进数值：状态会显示在这里");
  form_state->set_id("form-state");
  form_state->set_tone(Tone::Faint);
  form_state->set_scale(Text::Scale::Xs);
  auto* form_state_ptr = form_state.get();
  input_form_card->add_child(std::move(form_state));
  attach("input", std::move(input_form_card), "输入与表单（数值 / 搜索 / 表单行 / 单选组 / 标签）", "NumberInput,SearchBox,FormRow,RadioGroup,TagInput");

  // —— 结构与容器（补全包四：DividerLabel / Accordion / Toolbar / StatusBar）——
  auto structure_card = make_card("card-structure", "结构与容器（分隔标题 / 折叠面板 / 工具条 / 状态栏）");
  structure_card->add_child(make_caption(
      "分隔标题：线居中于行盒、两侧留白相等；折叠面板：单选互斥 + 整行可点 + 展开动画；工具条：溢出时从右往左折叠、pinned 永不折；状态栏：左右分流、中间空白被压缩"));

  // 分隔标题（三档对齐示意）。
  auto divider_demo = std::make_unique<DividerLabel>("高级设置");
  divider_demo->set_action("查看全部");
  divider_demo->set_id("demo-divider-label");
  structure_card->add_child(std::move(divider_demo));

  // 折叠面板：单选模式 + 两项带内容。
  auto accordion_demo = std::make_unique<Accordion>();
  accordion_demo->set_mode(Accordion::Mode::Single);
  auto panel1 = std::make_unique<Text>("面板一的内容：这里可以放任意 Element，高度会参与布局。");
  panel1->set_tone(Tone::Muted);
  accordion_demo->add_panel("面板一（默认展开）", std::move(panel1));
  auto panel2 = std::make_unique<Text>("面板二的内容：单选模式下打开它会自动收起前一个。");
  panel2->set_tone(Tone::Muted);
  accordion_demo->add_panel("面板二", std::move(panel2));
  accordion_demo->add_panel("面板三（空内容）");
  accordion_demo->open(0);
  accordion_demo->style().width = 420.0f;
  accordion_demo->set_id("demo-accordion");
  structure_card->add_child(std::move(accordion_demo));

  // 工具条：足够多的按钮，窄宽下会折叠。
  auto toolbar_demo = std::make_unique<Toolbar>();
  const char* toolbar_labels[] = {"新建", "打开", "保存", "撤销", "重做", "查找", "替换"};
  int toolbar_index = 0;
  for (const char* label : toolbar_labels) {
    auto button = std::make_unique<Button>(label, Button::Variant::Neutral, Button::Size::Small);
    button->set_id(std::format("demo-toolbar-{}", toolbar_index++));
    // 第一项固定：窄宽时也不该折。
    toolbar_demo->add_item(std::move(button), /*pinned=*/toolbar_index == 1);
  }
  toolbar_demo->style().width = 380.0f;
  toolbar_demo->set_id("demo-toolbar");
  structure_card->add_child(std::move(toolbar_demo));

  // 状态栏。
  auto statusbar_demo = std::make_unique<StatusBar>();
  StatusBar::Segment ready{};
  ready.text = "就绪";
  ready.icon = "success";
  ready.tone = Tone::Success;
  statusbar_demo->add_left(ready);
  StatusBar::Segment problems{};
  problems.text = "3 个问题";
  problems.icon = "warning";
  problems.tone = Tone::Warning;
  statusbar_demo->add_left(problems);
  StatusBar::Segment position{};
  position.text = "行 12, 列 5";
  position.id = "position";
  position.clickable = true;
  statusbar_demo->add_right(position);
  StatusBar::Segment encoding{};
  encoding.text = "UTF-8";
  statusbar_demo->add_right(encoding);
  statusbar_demo->style().width = 560.0f;
  statusbar_demo->set_id("demo-status-bar");
  auto* statusbar_ptr = statusbar_demo.get();
  structure_card->add_child(std::move(statusbar_demo));

  auto structure_state = std::make_unique<Text>("点折叠面板标题 / 工具条溢出按钮 / 状态栏「行 12」：状态会显示在这里");
  structure_state->set_id("structure-state");
  structure_state->set_tone(Tone::Faint);
  structure_state->set_scale(Text::Scale::Xs);
  auto* structure_state_ptr = structure_state.get();
  structure_card->add_child(std::move(structure_state));
  attach("nav", std::move(structure_card), "结构与容器（分隔标题 / 折叠 / 工具条 / 状态栏）", "DividerLabel,Accordion,Toolbar,StatusBar");

  // —— 展示微件（补全包五：Sparkline / ProgressRing / Rating / Kbd / Link）——
  auto widget_card = make_card("card-widgets", "展示微件（迷你趋势 / 环形进度 / 评分 / 键帽 / 链接）");
  widget_card->add_child(make_caption(
      "迷你图：纵轴按数据自适应 + 笔画内缩（峰谷不被削）；环形进度：弧从 12 点顺时针、不确定态转动；评分：半星用裁剪（不是画小星）、悬停只预览；键帽：平台修饰键名；链接：下划线贴基线"));

  auto widget_row = make_row(20.0f, /*wrap=*/true);

  auto spark_line = std::make_unique<Sparkline>(std::vector<double>{3.1, 3.4, 2.9, 3.8, 4.2, 3.6, 4.5, 4.1, 4.8});
  spark_line->set_shape(Sparkline::Shape::Line);
  spark_line->style().width = 110.0f;
  spark_line->set_id("demo-spark-line");
  widget_row->add_child(std::move(spark_line));

  auto spark_area = std::make_unique<Sparkline>(std::vector<double>{2.0, 3.5, 3.0, 4.2, 3.8, 5.0, 4.4});
  spark_area->set_shape(Sparkline::Shape::Area);
  spark_area->set_tone(Tone::Success);
  spark_area->style().width = 110.0f;
  spark_area->set_id("demo-spark-area");
  widget_row->add_child(std::move(spark_area));

  auto spark_bar = std::make_unique<Sparkline>(std::vector<double>{4.0, 7.0, 3.0, 9.0, 5.0, 6.0, 8.0});
  spark_bar->set_shape(Sparkline::Shape::Bar);
  spark_bar->style().width = 110.0f;
  spark_bar->set_id("demo-spark-bar");
  widget_row->add_child(std::move(spark_bar));

  auto ring_demo = std::make_unique<ProgressRing>(0.72f);
  ring_demo->style().width = 44.0f;
  ring_demo->style().height = 44.0f;
  ring_demo->set_id("demo-ring-72");
  widget_row->add_child(std::move(ring_demo));

  auto ring_busy = std::make_unique<ProgressRing>();
  ring_busy->set_indeterminate(true);
  ring_busy->style().width = 32.0f;
  ring_busy->style().height = 32.0f;
  ring_busy->set_id("demo-ring-busy");
  widget_row->add_child(std::move(ring_busy));
  widget_card->add_child(std::move(widget_row));

  // 评分（半星 + 显示数值）与键帽、链接一行。
  auto widget_row2 = make_row(20.0f, /*wrap=*/true);
  auto rating_demo = std::make_unique<Rating>(5);
  rating_demo->set_allow_half(true);
  rating_demo->set_show_value(true);
  rating_demo->set_value(3.5f);
  rating_demo->set_id("demo-rating-half");
  auto* rating_ptr = rating_demo.get();
  widget_row2->add_child(std::move(rating_demo));

  auto rating_read = std::make_unique<Rating>(5);
  rating_read->set_readonly(true);
  rating_read->set_value(4.0f);
  rating_read->set_show_value(true);
  rating_read->set_id("demo-rating-readonly");
  widget_row2->add_child(std::move(rating_read));

  auto kbd_demo = std::make_unique<Kbd>();
  kbd_demo->set_shortcut("Ctrl+Shift+S");
  kbd_demo->set_separator(Kbd::Separator::Plus);
  kbd_demo->set_id("demo-kbd");
  widget_row2->add_child(std::move(kbd_demo));

  auto link_demo = std::make_unique<Link>("查看文档");
  link_demo->set_url("https://example.com/docs");
  link_demo->set_external(true);
  link_demo->set_id("demo-link");
  widget_row2->add_child(std::move(link_demo));
  widget_card->add_child(std::move(widget_row2));

  auto widget_state = std::make_unique<Text>("点评分星 / 点链接：状态会显示在这里");
  widget_state->set_id("widget-state");
  widget_state->set_tone(Tone::Faint);
  widget_state->set_scale(Text::Scale::Xs);
  auto* widget_state_ptr = widget_state.get();
  widget_card->add_child(std::move(widget_state));
  attach("feedback", std::move(widget_card), "展示微件（迷你趋势 / 环形进度 / 评分 / 键帽 / 链接）", "Sparkline,ProgressRing,Rating,Kbd,Link");

  // —— 图片展示（ImageView：contain / cover / fill 三种缩放 + 失败保留旧图）——
  //
  // 三格并排：同一张图三种 `fit`，差异要**看得出来**（同一张方图放进 160×90 的框里，
  // contain 留白、cover 裁切、fill 拉伸）。末格是**加载失败的源**：它必须显示占位文
  // 而**不**影响前面已加载的图（“失败不该让已有画面消失”是交互契约，得能看见）。
  auto image_card = make_card("card-image", "图片展示（contain / cover / fill；加载失败保留占位）");
  image_card->add_child(make_caption(
      "同一张 256² 的图标放进 160×90 的框：contain 整张可见且留白、cover 铺满但裁掉上下、"
      "fill 拉成矩形（比例失真）。末格指向一个不存在的文件：显示占位文而不是崩溃或空白卡死"));

  auto image_row = make_row(16.0f, /*wrap=*/true);
  for (const auto& [suffix, fit, title] :
       {std::tuple{"contain", ImageView::Fit::Contain, "contain（整张可见）"},
        std::tuple{"cover", ImageView::Fit::Cover, "cover（铺满裁切）"},
        std::tuple{"fill", ImageView::Fit::Fill, "fill（拉伸）"}}) {
    auto cell = std::make_unique<Panel>();
    cell->style().direction = FlexDirection::Column;
    cell->style().gap = 4.0f;
    auto label = std::make_unique<Text>(std::string(title));
    label->set_scale(Text::Scale::Xs);
    label->set_tone(Tone::Muted);
    cell->add_child(std::move(label));
    auto view = std::make_unique<ImageView>();
    view->set_id(std::string("demo-image-") + suffix);
    view->style().width = 160.0f;
    view->style().height = 90.0f;
    view->set_fit(fit);
    // 路径直接指磁盘上的资源：gallery 以仓库根为工作目录运行时就在。
    // 拿不到时 ImageView 自会显示 `error`（而那本身就是另一条要展示的行为）。
    view->set_source_file("apps/gallery/assets/gallery-icon.png");
    cell->add_child(std::move(view));
    image_row->add_child(std::move(cell));
  }
  {
    auto cell = std::make_unique<Panel>();
    cell->style().direction = FlexDirection::Column;
    cell->style().gap = 4.0f;
    auto label = std::make_unique<Text>("加载失败（占位）");
    label->set_scale(Text::Scale::Xs);
    label->set_tone(Tone::Muted);
    cell->add_child(std::move(label));
    auto view = std::make_unique<ImageView>();
    view->set_id("demo-image-missing");
    view->style().width = 160.0f;
    view->style().height = 90.0f;
    view->set_placeholder("（文件不存在）");
    view->set_source_file("apps/gallery/assets/definitely-not-here.png");
    cell->add_child(std::move(view));
    image_row->add_child(std::move(cell));
  }
  image_card->add_child(std::move(image_row));
  attach("feedback", std::move(image_card),
         "图片展示（ImageView；contain / cover / fill + 失败占位）", "ImageView");

  // —— 连线（Connector：三种路由 + 箭头 + 虚线 + 跟随元素）——
  //
  // 每条线挂在**一块独立的小卡片**上（卡片即它的坐标盒）：`absolute` 铺满卡片，
  // 于是 `set_points` 的坐标就是卡片内的局部坐标——页面重排/滚动都不会飘。
  auto connector_card = make_card("card-connector",
                                  "连线（直线 / 正交折线 / 贝塞尔曲线；箭头、虚线、元素跟随）");
  connector_card->add_child(make_caption(
      "Straight 直连；Orthogonal 按两端法线走折线（转角圆化）；Curve 控制点沿出线方向外推→端点切线水平。"
      "虚线是路径层切段（StrokeStyle 没有 dash）；末格是 set_source/set_target 跟着元素走——"
      "节点一动线就跟着动，节点不可见时整条不画"));

  auto connector_stage = std::make_unique<Panel>();
  connector_stage->set_id("connector-stage");
  connector_stage->style().height = 150.0f;
  connector_stage->style().direction = FlexDirection::Row;
  connector_stage->style().gap = 12.0f;
  connector_stage->style().align_items = Align::Stretch;
  // 展示格 = 一块固定尺寸的容器 + 一行标题 + 一条 absolute 铺满它的线。
  auto make_cell = [](std::string_view id, std::string_view title, Tone tone) {
    auto cell = std::make_unique<Card>(10.0f);
    cell->set_id(std::string(id));
    cell->style().width = 150.0f;
    cell->style().direction = FlexDirection::Column;
    cell->style().gap = 4.0f;
    auto name = std::make_unique<Text>(std::string(title));
    name->set_tone(tone);
    name->set_scale(Text::Scale::Xs);
    cell->add_child(std::move(name));
    return cell;
  };
  // ① 直线（固定端点 + 末端箭头）
  {
    auto cell = make_cell("connector-node-a", "A · 直线", Tone::Primary);
    auto line = std::make_unique<Connector>();
    line->set_id("demo-connector-straight");
    line->style().absolute = true;
    line->style().left = 0.0f;
    line->style().top = 0.0f;
    line->style().width = 150.0f;
    line->style().height = 110.0f;
    line->set_route(Connector::Route::Straight);
    line->set_arrow(Connector::Arrow::End);
    line->set_points({14.0f, 50.0f}, {132.0f, 100.0f});
    cell->add_child(std::move(line));
    connector_stage->add_child(std::move(cell));
  }
  // ② 正交折线（转角圆化 + 中点标注）
  {
    auto cell = make_cell("connector-node-b", "B · 正交", Tone::Accent);
    auto line = std::make_unique<Connector>();
    line->set_id("demo-connector-orthogonal");
    line->style().absolute = true;
    line->style().left = 0.0f;
    line->style().top = 0.0f;
    line->style().width = 150.0f;
    line->style().height = 110.0f;
    line->set_route(Connector::Route::Orthogonal);
    line->set_points({14.0f, 52.0f}, {136.0f, 100.0f});
    line->set_label("正交");
    cell->add_child(std::move(line));
    connector_stage->add_child(std::move(cell));
  }
  // ③ 贝塞尔曲线 + 虚线 + 双箭头
  {
    auto cell = make_cell("connector-node-c", "C · 曲线", Tone::Success);
    auto line = std::make_unique<Connector>();
    line->set_id("demo-connector-curve");
    line->style().absolute = true;
    line->style().left = 0.0f;
    line->style().top = 0.0f;
    line->style().width = 150.0f;
    line->style().height = 110.0f;
    line->set_route(Connector::Route::Curve);
    line->set_dash_csv("6 4");
    line->set_arrow(Connector::Arrow::Both);
    line->set_points({14.0f, 52.0f}, {136.0f, 100.0f});
    cell->add_child(std::move(line));
    connector_stage->add_child(std::move(cell));
  }
  // ④ 跟随元素：两个小节点 + 一条连接它们的曲线（`set_source/set_target`）
  //
  // 这是**节点编辑器/流程图的实际形态**：线不持有坐标，每次绘制现读两端元素的
  // `bounds()`（所以节点重排、窗口缩放、列表重建后线自动跟上，无需 `refresh()`）。
  {
    auto cell = make_cell("connector-node-d", "D · 跟随元素", Tone::Warning);
    auto from = std::make_unique<Panel>();
    from->set_id("connector-d-from");
    from->style().absolute = true;
    from->style().left = 12.0f;
    from->style().top = 34.0f;
    from->style().width = 44.0f;
    from->style().height = 26.0f;
    from->set_surface(Element::Surface::Sunken);
    auto* from_ptr = from.get();
    auto to = std::make_unique<Panel>();
    to->set_id("connector-d-to");
    to->style().absolute = true;
    to->style().left = 94.0f;
    to->style().top = 84.0f;
    to->style().width = 44.0f;
    to->style().height = 26.0f;
    to->set_surface(Element::Surface::Sunken);
    auto* to_ptr = to.get();
    auto line = std::make_unique<Connector>();
    line->set_id("demo-connector-follow");
    line->style().absolute = true;
    line->style().left = 0.0f;
    line->style().top = 0.0f;
    line->style().width = 150.0f;
    line->style().height = 110.0f;
    line->set_route(Connector::Route::Curve);
    line->set_arrow(Connector::Arrow::End);
    line->set_source(from_ptr, Connector::Side::Right);
    line->set_target(to_ptr, Connector::Side::Left);
    cell->add_child(std::move(from));
    cell->add_child(std::move(to));
    cell->add_child(std::move(line));
    connector_stage->add_child(std::move(cell));
  }
  connector_card->add_child(std::move(connector_stage));
  attach("data", std::move(connector_card), "连线（Connector）", "Connector");

  rating_ptr->on_change = [hooks, widget_state_ptr](float value) {
    widget_state_ptr->set_content(std::format("评分改成：{}", value));
    hooks.set_status(std::format("评分：{}", value));
  };

  statusbar_ptr->on_segment_click = [hooks, structure_state_ptr](std::string_view id) {
    structure_state_ptr->set_content(std::format("状态栏段被点了：{}", id));
    hooks.set_status(std::format("状态栏：{}", id));
  };

  radio_ptr->on_change = [hooks, form_state_ptr](std::string_view value) {
    form_state_ptr->set_content(std::format("单选组选到：{}", value));
    hooks.set_status(std::format("单选：{}", value));
  };

  // —— 浮层与反馈（Dialog / Toast / Tooltip；v0.1.5 补全：此前三个组件在画廊零出现） ——
  auto overlay_card = make_card("card-overlay", "浮层与反馈（对话框 / 轻提示 / 提示气泡）");
  overlay_card->add_child(make_caption(
      "Dialog：遮罩 + 居中卡片，Esc / 点遮罩 / 按钮三条关闭路径；Toast：自动消失（时间轴驱动）；Tooltip：悬浮跟随"));

  auto overlay_actions = make_row(8.0f, /*wrap=*/true);
  // —— Dialog 触发 ——
  auto dialog_button = std::make_unique<Button>("打开对话框", Button::Variant::Primary,
                                                Button::Size::Small);
  dialog_button->set_id("btn-open-dialog");
  auto* dialog_button_ptr = dialog_button.get();
  overlay_actions->add_child(std::move(dialog_button));
  // —— Toast 触发（两种色调 + 自动消失） ——
  auto toast_ok_button = std::make_unique<Button>("成功 Toast", Button::Variant::Neutral,
                                                  Button::Size::Small);
  toast_ok_button->set_id("btn-toast-ok");
  auto toast_warn_button = std::make_unique<Button>("警告 Toast", Button::Variant::Soft,
                                                    Button::Size::Small);
  toast_warn_button->set_id("btn-toast-warn");
  auto* toast_ok_ptr = toast_ok_button.get();
  auto* toast_warn_ptr = toast_warn_button.get();
  overlay_actions->add_child(std::move(toast_ok_button));
  overlay_actions->add_child(std::move(toast_warn_button));
  overlay_card->add_child(std::move(overlay_actions));

  auto overlay_state = std::make_unique<Text>("尚未触发浮层");
  overlay_state->set_id("overlay-state");
  overlay_state->set_tone(Tone::Faint);
  overlay_state->set_scale(Text::Scale::Xs);
  auto* overlay_state_ptr = overlay_state.get();
  overlay_card->add_child(std::move(overlay_state));
  attach("select", std::move(overlay_card), "浮层与反馈（对话框 / 轻提示 / 提示气泡）", "Dialog,Toast,Tooltip");

  // —— 多行文本（TextArea：折行 / 光标 / 内部滚动；此前画廊零覆盖） ——
  auto multiline_card = make_card("card-multiline", "多行文本（TextArea）");
  auto textarea = std::make_unique<st::ui::TextArea>();
  textarea->set_id("demo-textarea");
  textarea->set_placeholder("这里支持多行：Enter 换行，方向键移动光标，滚轮滚动…");
  textarea->set_text("第一行：多行文本域自动折行，\n第二行：光标上下左右可移动，\n"
                     "第三行：内容超出可视高时内部滚动，光标始终可见。");
  textarea->style().height = 96.0f;
  auto* textarea_ptr = textarea.get();
  multiline_card->add_child(std::move(textarea));
  auto textarea_state = std::make_unique<Text>("内容 0 字");
  textarea_state->set_id("textarea-state");
  textarea_state->set_tone(Tone::Faint);
  textarea_state->set_scale(Text::Scale::Xs);
  auto* textarea_state_ptr = textarea_state.get();
  multiline_card->add_child(std::move(textarea_state));
  attach("input", std::move(multiline_card), "多行文本（TextArea）", "TextArea");

  // —— 禁用态（Button/Input：控件全状态的最后一环） ——
  auto disabled_card = make_card("card-disabled", "禁用态");
  auto disabled_row = make_row(10.0f, true);
  auto disabled_button = std::make_unique<Button>("不可用按钮", Button::Variant::Primary);
  disabled_button->set_id("btn-disabled");
  disabled_button->set_enabled(false);
  disabled_row->add_child(std::move(disabled_button));
  auto disabled_input = std::make_unique<Input>();
  disabled_input->set_id("input-disabled");
  disabled_input->set_placeholder("不可输入的输入框");
  disabled_input->set_enabled(false);
  disabled_input->style().width = 200.0f;
  disabled_row->add_child(std::move(disabled_input));
  disabled_card->add_child(std::move(disabled_row));
  disabled_card->add_child(make_caption(
      "语义树可见 disabled 标记；点击/键盘均不响应（选择器 `Button:disabled` 可命中）"));
  attach("basic", std::move(disabled_card), "禁用态（全控件族）", "");

  // —— 树（Tree）：无子元素、扁平数组驱动；展开/选中状态由调用方数据表达 ——
  auto tree_card = make_card("card-tree", "树（Tree）");
  tree_card->add_child(make_caption(
      "目录行点击展开/收起（状态由调用方数据表达，组件不持有层级）；"
      "文件行点击选中；↑↓ 移动、Enter 激活、←→ 收起/展开；"
      "控制通道：get rows·selected_key，invoke click——本树静态演示不接懒加载"));
  auto tree_demo = std::make_unique<Tree>();
  tree_demo->set_id("demo-tree");
  tree_demo->set_row_height(26.0f);
  tree_demo->style().height = 130.0f;
  auto* tree_ptr = tree_demo.get();
  auto tree_state = std::make_unique<Text>("未选中");
  tree_state->set_id("tree-state");
  tree_state->set_tone(Tone::Faint);
  tree_state->set_scale(Text::Scale::Xs);
  auto* tree_state_ptr = tree_state.get();
  tree_card->add_child(std::move(tree_demo));
  tree_card->add_child(std::move(tree_state));
  attach("nav", std::move(tree_card), "树（Tree）", "Tree");

  // —— 提示气泡（Tooltip）——
  auto tooltip_card = make_card("card-tooltip", "提示气泡（Tooltip）");
  tooltip_card->add_child(make_caption(
      "按钮“显示气泡”把一张 Tooltip 挂到 UiRoot 叠加层：它按目标矩形自动定位到上方居中（"
      "空间不足翻到下方），set_active 控制显隐——UiRoot 悬停 450ms 的 hint-bubble 走的是"
      "同一张组件（Element::set_hint，见右侧按钮，无头验证控制面可用）"));
  auto tooltip_actions = make_row(8.0f, /*wrap=*/true);
  auto tooltip_button = std::make_unique<Button>("显示气泡", Button::Variant::Neutral,
                                                 Button::Size::Small);
  tooltip_button->set_id("btn-tooltip");
  auto tooltip_hide_button = std::make_unique<Button>("隐藏", Button::Variant::Ghost,
                                                       Button::Size::Small);
  tooltip_hide_button->set_id("btn-tooltip-hide");
  auto* tooltip_button_ptr = tooltip_button.get();
  auto* tooltip_hide_ptr = tooltip_hide_button.get();
  tooltip_button->set_hint("悬停 450ms 也会弹出这张气泡（UiRoot 共享气泡，与本卡同一组件）");
  tooltip_hide_button->set_hint("Ghost 变体 + 提示气泡");
  tooltip_actions->add_child(std::move(tooltip_button));
  tooltip_actions->add_child(std::move(tooltip_hide_button));
  tooltip_card->add_child(std::move(tooltip_actions));
  auto tooltip_state = std::make_unique<Text>("气泡未挂出");
  tooltip_state->set_id("tooltip-state");
  tooltip_state->set_tone(Tone::Faint);
  tooltip_state->set_scale(Text::Scale::Xs);
  auto* tooltip_state_ptr = tooltip_state.get();
  tooltip_card->add_child(std::move(tooltip_state));
  attach("feedback", std::move(tooltip_card), "提示气泡（Tooltip）", "Tooltip");

  // —— 取色器（ColorPicker）：HSV 交互、RGB 真值 ——
  auto color_card = make_card("card-color", "取色器（ColorPicker）");
  color_card->add_child(make_caption(
      "色相条 + 饱和度/明度块可拖拽；十六进制输入只认 #RRGGBB(AABB)、"
      "解析失败如实拒绝并保留原色；拖拽与输入均经 on_change 回显——真值源是 RGB，HSV 只是交互量"));
  auto picker_row = make_row(24.0f, /*wrap=*/true);
  auto picker = std::make_unique<ColorPicker>();
  picker->set_id("demo-colorpicker");
  picker->set_color(st::math::Color::rgb(37, 99, 235), /*notify=*/false);
  auto* picker_ptr = picker.get();
  picker_row->add_child(std::move(picker));
  auto picker_state = std::make_unique<Text>("#2563EB（rgba(37, 99, 235, 255)）");
  picker_state->set_id("colorpicker-state");
  picker_state->set_tone(Tone::Faint);
  picker_state->set_scale(Text::Scale::Xs);
  auto* picker_state_ptr = picker_state.get();
  auto picker_swatch = std::make_unique<Panel>(FlexDirection::Column);
  picker_swatch->set_id("colorpicker-swatch");
  picker_swatch->style().gap = 6.0f;
  auto* picker_swatch_ptr = picker_swatch.get();
  picker_swatch->add_child(std::move(picker_state));
  picker_swatch->add_child(make_caption("拖 SV 块/色相条或改十六进制，色板与回显实时联动"));
  picker_row->add_child(std::move(picker_swatch));
  color_card->add_child(std::move(picker_row));
  attach("input", std::move(color_card), "取色器（ColorPicker）", "ColorPicker");

  // —— 日期与时间（CalendarPanel / DatePicker / TimePicker / DateTimeField）——
  //
  // 四件拆开展：`DateTimeField` 是组合体，但另外三件各自也能独立用
  // （日历做日期范围面板、单独一个时间选择器做"每天几点提醒"）。
  auto datetime_card = make_card("card-datetime", "日期与时间（日历 / 日期 / 时间 / 组合）");
  datetime_card->add_child(make_caption(
      "分钟级（不涉秒）；手输合法值直接生效、非法值如实拒绝并保留原值；"
      "日历点开定位到「今天」、手输仍可绕开步进；DateTimeField 的空态是一等状态（空串 = 无值）"));

  auto datetime_row = make_row(20.0f, /*wrap=*/true);

  // ① 日历面板（直接内联展示，不弹层）——一眼看到网格形态
  auto cal_demo = std::make_unique<CalendarPanel>(st::ui::calendar::Date{2026, 11, 27});
  cal_demo->set_id("demo-calendar");
  cal_demo->set_today(st::ui::calendar::Date{2026, 11, 27});
  datetime_row->add_child(std::move(cal_demo));

  // ② 三个控件纵排：日期 / 时间 / 组合
  auto picker_column = std::make_unique<Panel>(FlexDirection::Column);
  picker_column->style().gap = 10.0f;
  auto date_demo = std::make_unique<DatePicker>(st::ui::calendar::Date{2026, 11, 27});
  date_demo->set_id("demo-datepicker");
  date_demo->set_today(st::ui::calendar::Date{2026, 11, 27});
  picker_column->add_child(std::move(date_demo));

  auto time_demo = std::make_unique<TimePicker>(st::ui::calendar::Clock{14, 30});
  time_demo->set_id("demo-timepicker");
  time_demo->set_minute_step(5);
  picker_column->add_child(std::move(time_demo));

  auto field_demo = std::make_unique<DateTimeField>();
  field_demo->set_id("demo-datetime-field");
  field_demo->set_today(st::ui::calendar::Date{2026, 11, 27});
  field_demo->set_value(st::ui::DateTimeValue{st::ui::calendar::Date{2026, 11, 27},
                                              st::ui::calendar::Clock{17, 45}},
                        /*notify=*/false);
  auto* field_demo_ptr = field_demo.get();
  picker_column->add_child(std::move(field_demo));

  // 空态对照：同一个组件的另一种合法状态（"没有值"不等于"值是 1970"）
  auto field_empty = std::make_unique<DateTimeField>();
  field_empty->set_id("demo-datetime-empty");
  field_empty->set_today(st::ui::calendar::Date{2026, 11, 27});
  picker_column->add_child(std::move(field_empty));
  datetime_row->add_child(std::move(picker_column));

  auto datetime_state = std::make_unique<Text>("2026-11-27 17:45");
  datetime_state->set_id("datetime-state");
  datetime_state->set_tone(Tone::Faint);
  datetime_state->set_scale(Text::Scale::Xs);
  auto* datetime_state_ptr = datetime_state.get();
  field_demo_ptr->on_change = [datetime_state_ptr](std::optional<DateTimeValue> value) {
    if (!value.has_value()) {
      datetime_state_ptr->set_content("无值（空态）");
      return;
    }
    datetime_state_ptr->set_content(st::ui::calendar::format_date(value->date) + " " +
                                    st::ui::calendar::format_clock(value->clock));
  };
  datetime_card->add_child(std::move(datetime_row));
  datetime_card->add_child(std::move(datetime_state));
  attach("input", std::move(datetime_card), "日期与时间（日历 / 日期 / 时间 / 组合）", "CalendarPanel,DatePicker,TimePicker,DateTimeField");

  // —— 视口（Viewport）：二维缩放/平移，与 ScrollView 的一维滚动分工 ——
  auto viewport_card = make_card("card-viewport", "缩放视口（Viewport）");
  viewport_card->add_child(make_caption(
      "滚轮以光标为锚缩放、中键/空格拖拽平移、fit 适配内容；棋盘格是透明底不是白像素；"
      "控制通道：get/set zoom·pan_x·pan_y，invoke zoom_in·zoom_out·fit；"
      "内容是一张真实子元素（矢量图标），二维缩放平移都是它的变化"));
  auto viewport_demo = std::make_unique<Viewport>();
  viewport_demo->set_id("demo-viewport");
  viewport_demo->style().height = 160.0f;
  {
    auto image = std::make_unique<st::ui::IconView>("image", 120.0f);
    image->set_id("demo-viewport-content");
    viewport_demo->set_content(std::move(image));
  }
  auto* viewport_ptr = viewport_demo.get();
  viewport_card->add_child(std::move(viewport_demo));
  auto viewport_state = std::make_unique<Text>("缩放 100% · pan (0, 0)——滚轮/拖拽后实时回显");
  viewport_state->set_id("viewport-state");
  viewport_state->set_tone(Tone::Faint);
  viewport_state->set_scale(Text::Scale::Xs);
  auto* viewport_state_ptr = viewport_state.get();
  viewport_card->add_child(std::move(viewport_state));
  attach("advanced", std::move(viewport_card), "缩放视口（Viewport）", "Viewport");

  // —— 代码编辑器（CodeEditor）：语法高亮 + 查找高亮 + 只读切换 ——
  // 四卡第二包（编辑器族；对账兑现见 tests/support/gallery_exhibits.hpp）：四组件
  // 的组件页首现；交互面按「真实可交互」标准——每个操作都有稳定 id 与回显。
  auto editor_card = make_card("card-code-editor", "代码编辑器（CodeEditor）");
  editor_card->add_child(make_caption(
      "语法高亮（内置 30+ 语言）· 行号/缩进参考线· 只读切换 · 查找高亮；"
      "控制通道：get text·language·read_only·lines，invoke select_all·find·goto_line——本卡只演示一层交互面，完整能力见 gbcode"));
  auto editor_demo = std::make_unique<CodeEditor>();
  editor_demo->set_id("demo-code-editor");
  editor_demo->set_language("cpp");
  editor_demo->set_tab_width(2);
  editor_demo->set_text(
      "// 编辑器内直接敲字、拖选、Ctrl+Z 撤销——都走真值树\n"
      "int main() {\n"
      "  int answer = 42;\n"
      "  return answer;  // 控制通道可断言 selection/read_only\n"
      "}\n");
  editor_demo->style().height = 150.0f;
  auto* editor_ptr = editor_demo.get();
  editor_card->add_child(std::move(editor_demo));
  auto editor_actions = make_row(8.0f, /*wrap=*/true);
  auto editor_ro_button = std::make_unique<Button>("切只读", Button::Variant::Neutral,
                                                   Button::Size::Small);
  editor_ro_button->set_id("btn-editor-readonly");
  auto* editor_ro_button_ptr = editor_ro_button.get();
  editor_actions->add_child(std::move(editor_ro_button));
  auto editor_find_button = std::make_unique<Button>("查找 answer", Button::Variant::Ghost,
                                                     Button::Size::Small);
  editor_find_button->set_id("btn-editor-find");
  auto* editor_find_button_ptr = editor_find_button.get();
  editor_actions->add_child(std::move(editor_find_button));
  editor_card->add_child(std::move(editor_actions));
  auto editor_state = std::make_unique<Text>("（装载后回显行数/字符数）");
  editor_state->set_id("editor-state");
  editor_state->set_tone(Tone::Faint);
  editor_state->set_scale(Text::Scale::Xs);
  auto* editor_state_ptr = editor_state.get();
  editor_card->add_child(std::move(editor_state));
  attach("editor", std::move(editor_card), "代码编辑器（CodeEditor）", "CodeEditor");

  // —— 差异视图（DiffView）：两段文本 → 高亮差异 + hunk 导航 + 布局切换 ——
  auto diff_card = make_card("card-diff", "差异视图（DiffView）");
  diff_card->add_child(make_caption(
      "两段文本→行级差异（删除红/新增绿/占位对齐）；←→ 在 hunk 间环绕跳转；"
      "并列/内联两布局；控制通道：get hunk_count·current_hunk，invoke next_hunk·set_layout"));
  auto diff_demo = std::make_unique<DiffView>();
  diff_demo->set_id("demo-diff");
  diff_demo->set_read_only(true);
  diff_demo->set_texts(
      "int main() {\n  int a = 1;\n  int b = 2;\n  return a + b;\n}\n",
      "int main() {\n  int a = 1;\n  int b = 4;\n  int c = 5;\n  return a + b + c;\n}\n");
  diff_demo->style().height = 170.0f;
  auto* diff_ptr = diff_demo.get();
  diff_card->add_child(std::move(diff_demo));
  auto diff_actions = make_row(8.0f, /*wrap=*/true);
  auto diff_next_button = std::make_unique<Button>("下一处差异", Button::Variant::Neutral,
                                                   Button::Size::Small);
  diff_next_button->set_id("btn-diff-next");
  diff_next_button->set_hint("DiffView::next_hunk（环绕）");
  auto diff_layout_button = std::make_unique<Button>("切内联/并列", Button::Variant::Ghost,
                                                     Button::Size::Small);
  diff_layout_button->set_id("btn-diff-layout");
  diff_layout_button->set_hint("DiffLayout::Unified / SideBySide");
  auto* diff_next_button_ptr = diff_next_button.get();
  auto* diff_layout_button_ptr = diff_layout_button.get();
  diff_actions->add_child(std::move(diff_next_button));
  diff_actions->add_child(std::move(diff_layout_button));
  diff_card->add_child(std::move(diff_actions));
  auto diff_state = std::make_unique<Text>("（装载后回显差异块数）");
  diff_state->set_id("diff-state");
  diff_state->set_tone(Tone::Faint);
  diff_state->set_scale(Text::Scale::Xs);
  auto* diff_state_ptr = diff_state.get();
  diff_card->add_child(std::move(diff_state));
  attach("editor", std::move(diff_card), "差异视图（DiffView）", "DiffView");

  // —— 补全弹层（CompletionPopup）：候选列表 + 键盘导航 + 选中回显 ——
  // 浮层组件：按钮触发时才构造并挂叠加层（锚点 = 触发按钮实时 bounds）；
  // ⚠ 构造默认不可见，挂载后必须显式 set_visible(true)（否则绘制与键盘派发都被跳过）。
  auto completion_card = make_card("card-completion", "补全弹层（CompletionPopup）");
  completion_card->add_child(make_caption(
      "按钮唤起：候选列表（徽标+类型）贴锚点下方、空间不足翻上方；↑↓ 导航、Enter/Tab 接受、Esc 关闭；"
      "控制通道：get items·visible_items·selected，invoke next·prev·select·accept"));
  auto completion_open_button = std::make_unique<Button>("唤起补全弹层", Button::Variant::Neutral,
                                                         Button::Size::Small);
  completion_open_button->set_id("btn-completion-open");
  completion_open_button->set_hint("锚点 = 本按钮实时 bounds（点击时已排布）");
  auto* completion_open_ptr = completion_open_button.get();
  completion_card->add_child(std::move(completion_open_button));
  auto completion_state = std::make_unique<Text>("未唤起（LSP 场景见 gbcode；本卡静态候选表）");
  completion_state->set_id("completion-state");
  completion_state->set_tone(Tone::Faint);
  completion_state->set_scale(Text::Scale::Xs);
  auto* completion_state_ptr = completion_state.get();
  completion_card->add_child(std::move(completion_state));
  attach("editor", std::move(completion_card), "补全弹层（CompletionPopup）", "CompletionPopup");

  // —— 命令面板（CommandPalette）：Ctrl+Shift+P 形态的命令入口 ——
  auto palette_card = make_card("card-palette", "命令面板（CommandPalette）");
  palette_card->add_child(make_caption(
      "顶部居中卡片 + 输入过滤（title/detail 子串、不分大小写）；↑↓ 环绕导航、Enter 执行、Esc/遮罩关闭；"
      "挂载后必须 grab_focus（否则敲的字跑进底层焦点元素）；控制通道：get query·match_count·active，invoke activate·close"));
  auto palette_open_button = std::make_unique<Button>("唤起命令面板", Button::Variant::Primary,
                                                       Button::Size::Small);
  palette_open_button->set_id("btn-palette-open");
  auto* palette_open_ptr = palette_open_button.get();
  palette_card->add_child(std::move(palette_open_button));
  auto palette_state = std::make_unique<Text>("未唤起（选命令后回显；Esc/点遮罩关闭）");
  palette_state->set_id("palette-state");
  palette_state->set_tone(Tone::Faint);
  palette_state->set_scale(Text::Scale::Xs);
  auto* palette_state_ptr = palette_state.get();
  palette_card->add_child(std::move(palette_state));
  attach("nav", std::move(palette_card), "命令面板（CommandPalette）", "CommandPalette");

  // —— 时间轴（TimelineView）：标尺 + 轨道 + 片段块 + 播放头，几何层为
  // timeline::Model（与 caiyun 几何层回流同一套数据层）。
  auto timeline_card = make_card("card-timeline", "时间轴（TimelineView）");
  timeline_card->add_child(make_caption(
      "两轨道三片段：拖播放头/片段体/左右边缘（吸附到边缘/播放头，阈值 8px）；"
      "滚轮缩放（指针下那刻不动）、Shift+滚轮平移、空白拖拽平移；"
      "控制通道：get playhead·pixels_per_second·snap，invoke zoom_in·zoom_out·play·scroll_to"));
  auto timeline_demo = std::make_unique<TimelineView>();
  timeline_demo->set_id("demo-timeline");
  {
    // 填 Model：两轨道（视频/音频）×三片段；与 caiyun 同构的毫秒制数据层。
    auto& model = timeline_demo->model();
    Track video;
    video.label = "V";
    video.height = 40.0f;
    video.locked = false;
    video.clips = {Clip{.id = "v1", .label = "开场", .start = 0, .duration = 4000,
                        .source_in = 0, .selected = true},
                   Clip{.id = "v2", .label = "中段", .start = 4500, .duration = 3000,
                        .source_in = 0, .selected = false}};
    Track audio;
    audio.label = "A";
    audio.height = 40.0f;
    audio.locked = false;
    audio.clips = {Clip{.id = "a1", .label = "配音", .start = 0, .duration = 7500,
                        .source_in = 0, .selected = false}};
    model.set_tracks({std::move(video), std::move(audio)});
    model.set_playhead(2000);
    model.set_pixels_per_second(48.0f);
    SnapOptions snap_options;
    snap_options.threshold_px = 8.0f;
    snap_options.to_zero = true;
    snap_options.to_playhead = true;
    snap_options.to_clip_edges = true;
    timeline_demo->set_snap_options(snap_options);
  }
  timeline_demo->style().height = 150.0f;
  auto* timeline_ptr = timeline_demo.get();
  timeline_card->add_child(std::move(timeline_demo));
  auto timeline_state = std::make_unique<Text>("（装载后回显播放头时间码）");
  timeline_state->set_id("timeline-state");
  timeline_state->set_tone(Tone::Faint);
  timeline_state->set_scale(Text::Scale::Xs);
  auto* timeline_state_ptr = timeline_state.get();
  timeline_card->add_child(std::move(timeline_state));
  attach("data", std::move(timeline_card), "时间轴（TimelineView）", "TimelineView");

  // —— 三方合并（MergeView）：base/ours/theirs 三栏并列，冲突段逐段取舍 ——
  auto merge_card = make_card("card-merge", "三方合并（MergeView）");
  merge_card->add_child(make_caption(
      "与 Git 无关的纯文本三方合并：只有冲突段需要人来选（未变/单侧改/双侧同改自动可解）；"
      "按钮逐段取舍或一键全取；控制通道：get conflicts·resolved·pending·current，"
      "invoke take_ours·take_theirs·take_ours_all·take_theirs_all·next_conflict·previous_conflict"));
  auto merge_demo = std::make_unique<MergeView>();
  merge_demo->set_id("demo-merge");
  merge_demo->set_sides(
      "第一行：共同祖先\n第二行：我方保留\n第三行：双改冲突\n第四行：他方新增\n",
      "第一行：共同祖先\n第二行：我方保留\n第三行：我方修改\n第四行：他方新增\n第五行：我方收尾\n",
      "第一行：共同祖先\n第二行：我方保留\n第三行：他方改法\n第四行：他方新增\n第五行：我方收尾\n");
  merge_demo->style().height = 180.0f;
  auto* merge_ptr = merge_demo.get();
  merge_card->add_child(std::move(merge_demo));
  auto merge_actions = make_row(8.0f, /*wrap=*/true);
  auto merge_ours_button = std::make_unique<Button>("当前段取我方", Button::Variant::Neutral,
                                                    Button::Size::Small);
  merge_ours_button->set_id("btn-merge-ours");
  merge_ours_button->set_hint("take_ours：作用于当前聚焦段");
  auto merge_theirs_button = std::make_unique<Button>("当前段取他方", Button::Variant::Neutral,
                                                      Button::Size::Small);
  merge_theirs_button->set_id("btn-merge-theirs");
  merge_theirs_button->set_hint("take_theirs：作用于当前聚焦段");
  auto merge_next_button = std::make_unique<Button>("下一处冲突", Button::Variant::Ghost,
                                                    Button::Size::Small);
  merge_next_button->set_id("btn-merge-next");
  merge_next_button->set_hint("next_pending_conflict（未决定的才算）");
  auto* merge_ours_button_ptr = merge_ours_button.get();
  auto* merge_theirs_button_ptr = merge_theirs_button.get();
  auto* merge_next_button_ptr = merge_next_button.get();
  merge_actions->add_child(std::move(merge_ours_button));
  merge_actions->add_child(std::move(merge_theirs_button));
  merge_actions->add_child(std::move(merge_next_button));
  merge_card->add_child(std::move(merge_actions));
  auto merge_state = std::make_unique<Text>("（装载后回显冲突/已解计数）");
  merge_state->set_id("merge-state");
  merge_state->set_tone(Tone::Faint);
  merge_state->set_scale(Text::Scale::Xs);
  auto* merge_state_ptr = merge_state.get();
  merge_card->add_child(std::move(merge_state));
  attach("editor", std::move(merge_card), "三方合并（MergeView）", "MergeView");


  // —— 菜单栏（MenuBar）：顶部标题条 + 下拉面板（overlay；锚点惰性跟标题）——
  auto menubar_card = make_card("card-menubar", "菜单栏（MenuBar）");
  menubar_card->add_child(make_caption(
      "三顶级菜单：点标题/悬停切换/键盘 ←→+Enter 都能开；面板是叠加层，"
      "Esc/点外/激活后关闭；控制通道：面板 get anchor，invoke activate_item（参数=条目 id）"));
  auto menubar_demo = std::make_unique<MenuBar>();
  menubar_demo->set_id("demo-menubar");
  menubar_demo->set_menus(std::vector<Menu>{
      Menu{.id = "file", .label = "文件", .items = {
                MenuItem{.id = "file.new", .label = "新建"},
                MenuItem{.id = "file.open", .label = "打开…"},
                MenuItem{.id = "sep1", .label = "", .separator = true},
                MenuItem{.id = "file.quit", .label = "退出"},
            }},
      Menu{.id = "edit", .label = "编辑", .items = {
                MenuItem{.id = "edit.undo", .label = "撤销"},
                MenuItem{.id = "edit.redo", .label = "重做"},
                MenuItem{.id = "edit.find", .label = "查找…"},
            }},
      Menu{.id = "view", .label = "查看", .items = {
                MenuItem{.id = "view.zoom_in", .label = "放大"},
                MenuItem{.id = "view.zoom_out", .label = "缩小"},
                MenuItem{.id = "view.icons", .label = "查看图标页"},
            }},
  });
  auto* menubar_ptr = menubar_demo.get();
  // 面板身份记在 shared_ptr 单元格里：与首包 Tooltip 同一套防悬垂/防重复挂层手段
  //（on_open_menu 生命周期长于本函数栈帧，裸捕栈引用会悬垂）。
  auto menubar_panel_cell = std::make_shared<MenuPanel*>(nullptr);
  menubar_card->add_child(std::move(menubar_demo));
  auto menubar_state = std::make_unique<Text>("点菜单标题展开；条目点击回显到这里");
  menubar_state->set_id("menubar-state");
  menubar_state->set_tone(Tone::Faint);
  menubar_state->set_scale(Text::Scale::Xs);
  auto* menubar_state_ptr = menubar_state.get();
  menubar_card->add_child(std::move(menubar_state));
  attach("nav", std::move(menubar_card), "菜单栏（MenuBar）", "MenuBar,MenuPanel");

  // —— 右键菜单（ContextMenu）：按钮触发 + dismiss barrier（点外/Esc 关闭）——
  auto context_card = make_card("card-context", "右键菜单（ContextMenu）");
  context_card->add_child(make_caption(
      "按钮唤起（锚点=按钮实时 bounds；真实场景是右键，gbcode 编辑器右键同款）："
      "面板外不拦截命中，点击面板外或 Esc 触发 on_close；"
      "控制通道：面板 get anchor，invoke activate_item（参数=条目 id）"));
  auto context_open_button = std::make_unique<Button>("唤起右键菜单", Button::Variant::Neutral,
                                                       Button::Size::Small);
  context_open_button->set_id("btn-context-open");
  context_open_button->set_hint("锚点 = 本按钮实时 bounds（点击时已排布）");
  auto* context_open_ptr = context_open_button.get();
  context_card->add_child(std::move(context_open_button));
  auto context_state = std::make_unique<Text>("未唤起（条目激活后回显；Esc/点外关闭）");
  context_state->set_id("context-state");
  context_state->set_tone(Tone::Faint);
  context_state->set_scale(Text::Scale::Xs);
  auto* context_state_ptr = context_state.get();
  context_card->add_child(std::move(context_state));
  attach("select", std::move(context_card), "右键菜单（ContextMenu）", "ContextMenu");

  // —— 文件对话框（FileDialog）：打开模式，真实目录浏览 ——
  auto filedialog_card = make_card("card-filedialog", "文件对话框（FileDialog）");
  filedialog_card->add_child(make_caption(
      "打开模式：左侧常用位置/盘符 + 面包屑 + 目录列表（双击进入）+ 文件名行 +"
      "确认/取消；Esc/遮罩/取消三路关闭；控制通道：get directory·filename，"
      "invoke select·activate·confirm·up·goto_place"));
  auto filedialog_open_button = std::make_unique<Button>("打开文件对话框", Button::Variant::Neutral,
                                                          Button::Size::Small);
  filedialog_open_button->set_id("btn-filedialog-open");
  filedialog_open_button->set_hint("起始目录 = 进程 CWD（失败兑底主目录）");
  auto* filedialog_open_ptr = filedialog_open_button.get();
  filedialog_card->add_child(std::move(filedialog_open_button));
  auto filedialog_state = std::make_unique<Text>("未打开（确认后回显全路径；Esc/取消关闭）");
  filedialog_state->set_id("filedialog-state");
  filedialog_state->set_tone(Tone::Faint);
  filedialog_state->set_scale(Text::Scale::Xs);
  auto* filedialog_state_ptr = filedialog_state.get();
  filedialog_card->add_child(std::move(filedialog_state));
  attach("editor", std::move(filedialog_card), "文件对话框（FileDialog）", "FileDialog");

  // —— 终端（Terminal）：行模式静态回显 + 按钮注入（真 PTY 形态见 gbcode）——
  auto terminal_card = make_card("card-terminal", "终端（Terminal）");
  terminal_card->add_child(make_caption(
      "行模式（非 PTY）：等宽字体、滚回截断上限 4000 行、标签栏可关；"
      "真终端（PTY/ConPTY、字节级输入、vim 可开）见 gbcode 的 Ctrl+`；"
      "控制通道与属性面详 terminal.cpp；本卡演示 append 静态回显 + 按钮注入"));
  auto terminal_demo = std::make_unique<Terminal>();
  terminal_demo->set_id("demo-terminal");
  terminal_demo->set_tabs_visible(true);
  auto* terminal_ptr = terminal_demo.get();
  terminal_card->add_child(std::move(terminal_demo));
  auto terminal_actions = make_row(8.0f, /*wrap=*/true);
  auto terminal_send_button = std::make_unique<Button>("注入一条命令回显", Button::Variant::Neutral,
                                                        Button::Size::Small);
  terminal_send_button->set_id("btn-terminal-send");
  terminal_send_button->set_hint("append()：行模式宿主写入输出");
  auto* terminal_send_button_ptr = terminal_send_button.get();
  terminal_actions->add_child(std::move(terminal_send_button));
  auto terminal_clear_button = std::make_unique<Button>("清屏", Button::Variant::Ghost,
                                                        Button::Size::Small);
  terminal_clear_button->set_id("btn-terminal-clear");
  terminal_clear_button->set_hint("clear()：行模式清滚回");
  auto* terminal_clear_button_ptr = terminal_clear_button.get();
  terminal_actions->add_child(std::move(terminal_clear_button));
  terminal_card->add_child(std::move(terminal_actions));
  auto terminal_state = std::make_unique<Text>("（装载后回显行数）");
  terminal_state->set_id("terminal-state");
  terminal_state->set_tone(Tone::Faint);
  terminal_state->set_scale(Text::Scale::Xs);
  auto* terminal_state_ptr = terminal_state.get();
  terminal_card->add_child(std::move(terminal_state));
  attach("editor", std::move(terminal_card), "终端（Terminal）", "Terminal");

  // —— 浮层交互逻辑（Dialog / Toast：面板挂 UiRoot 叠加层，摘除经 hooks） ——
  dialog_button_ptr->on_click = [hooks, overlay_state_ptr]() {
    auto dialog = std::make_unique<st::ui::Dialog>(
        "确认操作",
        "对话框经 UiRoot 叠加层挂载：Esc、点击遮罩、底部按钮三条路径都能关闭。\n"
        "本例验证模态交互与自动测试可行性（tree 可见 Dialog 节点，invoke 可点按钮）。");
    dialog->set_id("demo-dialog");
    dialog->set_actions({"取消", "确认"});
    auto* dialog_ptr = dialog.get();
    dialog->on_dismiss = [hooks, dialog_ptr, overlay_state_ptr]() {
      if (hooks.remove_overlay) hooks.remove_overlay(dialog_ptr);
      overlay_state_ptr->set_content("对话框已关闭（Esc / 遮罩 / 按钮）");
    };
    dialog->on_action = [hooks, dialog_ptr, overlay_state_ptr](std::size_t index) {
      overlay_state_ptr->set_content(std::format("对话框按钮 #{} 已点", index));
      if (hooks.remove_overlay) hooks.remove_overlay(dialog_ptr);
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(dialog));
    overlay_state_ptr->set_content("对话框已打开（叠加层，点遮罩或按钮关闭）");
  };

  // Toast：自动消失（2600ms 默认）；到期回调里经 hooks 摘除（延迟摘除协议）
  const auto spawn_toast = [hooks, overlay_state_ptr](std::string message, st::ui::Tone tone) {
    auto toast = st::ui::Toast::make(std::move(message), tone);
    toast->set_id("demo-toast");
    toast->set_auto_dismiss_ms(st::ui::Toast::kDefaultDismissMs);
    auto* toast_ptr = toast.get();
    toast->on_dismiss = [hooks, toast_ptr, overlay_state_ptr]() {
      if (hooks.remove_overlay) hooks.remove_overlay(toast_ptr);
      overlay_state_ptr->set_content("Toast 已自动消失（2600ms 到期）");
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(toast));
    overlay_state_ptr->set_content("Toast 展示中…（2.6 秒后自动消失）");
  };
  toast_ok_ptr->on_click = [spawn_toast]() { spawn_toast("已保存到本地 ✓", st::ui::Tone::Success); };
  toast_warn_ptr->on_click =
      [spawn_toast]() { spawn_toast("磁盘空间不足 10%", st::ui::Tone::Warning); };

  // TextArea：内容变化回显（字符数 + 行数）
  textarea_ptr->on_change = [textarea_state_ptr](std::string_view text) {
    std::size_t lines = 1;
    for (const char ch : text) {
      if (ch == '\n') ++lines;
    }
    textarea_state_ptr->set_content(
        std::format("内容 {} 字 · {} 行", st::utf8_length(text), lines));
  };
  // 初值也回显一次（静态构造时不触发 on_change）
  if (const std::string& initial = textarea_ptr->value(); !initial.empty()) {
    std::size_t lines = 1;
    for (const char ch : initial) {
      if (ch == '\n') ++lines;
    }
    textarea_state_ptr->set_content(
        std::format("内容 {} 字 · {} 行", st::utf8_length(initial), lines));
  }

  // —— 四卡交互接线（Tree/Tooltip/ColorPicker/Viewport；静态展示部分在建卡处） ——

  // Tree：静态两层树（组件只要求“可见行扁平数组”，本卡不接懒加载；点目录行只回报 toggle 意图）
  tree_ptr->sync_nodes(std::vector<TreeNode>{
      {"src", "src", true, true, 0},
      {"src/ui", "ui", true, true, 1},
      {"tree.hpp", "tree.hpp", false, false, 2},
      {"viewport.hpp", "viewport.hpp", false, false, 2},
      {"apps", "apps", true, true, 0},
      {"gallery", "gallery", false, true, 1},
      {"README.md", "README.md", false, false, 0},
  });
  tree_ptr->on_select = [tree_state_ptr, hooks](std::string_view key) {
    tree_state_ptr->set_content(std::format("选中 {}（目录行不选，只展开）", key));
    hooks.set_status(std::format("树选中：{}", key));
  };
  tree_ptr->on_toggle = [tree_state_ptr](std::string_view key, bool expanded) {
    tree_state_ptr->set_content(std::format("{} {}（静态演示不重灌数据）", key,
                                           expanded ? "展开" : "收起"));
  };

  // Tooltip：按挂出时按钮的实时 bounds 定位（FillViewport 形态：气泡在 arrange 里自定位）。
  // 生命周期：气泡挂出后由 UiRoot 叠加层持有，本卡不再移除（唯一所有者恒为叠加层，
  // 裸指针不悬垂）；指针存 shared_ptr 单元格是因为 on_click 生命周期长于本函数栈帧，
  // 直接捕栈引用会悬垂。显隐走 set_active：语义树上恒在（get id 可见），绘制/命中随 active 开关。
  auto bubble_cell = std::make_shared<Tooltip*>(nullptr);
  const auto tooltip_show = [hooks, bubble_cell, tooltip_state_ptr](Element* target) {
    if (Tooltip* live = *bubble_cell; live != nullptr) {  // 已挂出：只按最新目标矩形重新定位
      live->set_target_rect(target->bounds());
      live->set_active(true);
      tooltip_state_ptr->set_content("气泡已重新定位（set_target_rect → 上方居中）");
      return;
    }
    auto bubble = std::make_unique<Tooltip>(
        "组件级 Tooltip：挂 UiRoot 叠加层，按目标矩形自动定位");
    bubble->set_id("demo-tooltip");
    bubble->set_target_rect(target->bounds());
    bubble->set_active(true);
    *bubble_cell = bubble.get();
    if (hooks.add_overlay) hooks.add_overlay(std::move(bubble));
    tooltip_state_ptr->set_content("气泡已挂出（set_target_rect 后自动上方居中）");
  };
  tooltip_button_ptr->on_click = [tooltip_show, tooltip_button_ptr]() {
    tooltip_show(tooltip_button_ptr);
  };
  tooltip_hide_ptr->on_click = [bubble_cell, tooltip_state_ptr]() {
    if (Tooltip* live = *bubble_cell; live != nullptr) {
      live->set_active(false);
      tooltip_state_ptr->set_content("气泡已收起（set_active(false)：绘制与命中关，语义树仍在）");
    } else {
      tooltip_state_ptr->set_content("气泡尚未挂出");
    }
  };

  // ColorPicker：颜色变化回显（拖拽/十六进制输入均触发；程序 set_color(..., false) 不触发）。
  // 色板直接改 style().background（Panel 默认 surface=None，不会被主题重刷覆盖）。
  picker_ptr->on_change = [picker_swatch_ptr, picker_state_ptr, hooks](st::math::Color color) {
    picker_swatch_ptr->style().background = color;
    picker_state_ptr->set_content(std::format("当前 rgba({}, {}, {}, {})",
                                              static_cast<int>(color.r),
                                              static_cast<int>(color.g),
                                              static_cast<int>(color.b),
                                              static_cast<int>(color.a)));
    hooks.set_status(std::format("取色器：rgba({}, {}, {}, {})",
                                  static_cast<int>(color.r), static_cast<int>(color.g),
                                  static_cast<int>(color.b), static_cast<int>(color.a)));
  };

  // Viewport：缩放/平移变化回显（滚轮、拖拽、控制通道 set/invoke 均经此回调）。
  const auto refresh_viewport_state = [viewport_ptr, viewport_state_ptr]() {
    const float zoom = viewport_ptr->zoom();
    const st::math::Point pan = viewport_ptr->pan();
    viewport_state_ptr->set_content(std::format(
        "缩放 {:.0f}% · pan ({:.0f}, {:.0f})", zoom * 100.0f, pan.x, pan.y));
  };
  viewport_ptr->on_view_changed = refresh_viewport_state;

  // —— 编辑器族四卡接线（CodeEditor/DiffView/CompletionPopup/CommandPalette）——

  // CodeEditor：只读切换（按钮文案与状态回显同步）；查找高亮 + 命中导航。
  // on_change 只在用户编辑时触发（程序化 set_text 不冒充——与 Input/TextArea 同决议），
  // 所以回显状态条在切只读/查找时由各自按钮直接刷新；字符数则在真编辑时更新。
  const auto refresh_editor_state = [editor_ptr, editor_state_ptr, hooks]() {
    std::string finds;
    if (editor_ptr->find_match_count() > 0U) {
      finds = std::format("，命中 {} 处", editor_ptr->find_match_count());
      if (editor_ptr->find_active_index() != CodeEditor::kNoFindMatch) {
        finds += std::format("（当前 #{}）", editor_ptr->find_active_index() + 1);
      }
    }
    editor_state_ptr->set_content(std::format(
        "{}（高亮 {}；内容 {} 字 · {} 行{}）",
        editor_ptr->read_only() ? "只读（仍可选中/复制）" : "可编辑",
        editor_ptr->language(), st::utf8_length(editor_ptr->text()),
        editor_ptr->line_count(), finds));
    hooks.set_status(std::format("编辑器：{} 行 · {}只读", editor_ptr->line_count(),
                                 editor_ptr->read_only() ? "" : "非"));
  };
  editor_ro_button_ptr->on_click = [editor_ptr, editor_ro_button_ptr, refresh_editor_state]() {
    const bool next = !editor_ptr->read_only();
    editor_ptr->set_read_only(next);
    editor_ro_button_ptr->set_label(next ? "切可编辑" : "切只读");
    refresh_editor_state();
  };
  editor_find_button_ptr->on_click = [editor_ptr, refresh_editor_state]() {
    if (editor_ptr->find_needle() == "answer") {
      (void)editor_ptr->find_next();  // 再点：在命中间环绕跳
    } else {
      (void)editor_ptr->set_find("answer");  // 首点：全部命中高亮
      (void)editor_ptr->find_next();
    }
    refresh_editor_state();
  };
  editor_ptr->on_change = [refresh_editor_state](std::string_view) { refresh_editor_state(); };

  // DiffView：hunk 导航回显 + 布局切换（并列 ⇄ 内联，重建两侧文本）。
  const auto refresh_diff_state = [diff_ptr, diff_state_ptr]() {
    diff_state_ptr->set_content(std::format(
        "差异块 {} 处 · 当前 #{}（{}布局）", diff_ptr->hunk_count(),
        diff_ptr->current_hunk() + 1,
        diff_ptr->layout() == DiffLayout::Unified ? "内联" : "并列"));
  };
  diff_ptr->on_hunk_change = [refresh_diff_state](std::size_t) { refresh_diff_state(); };
  diff_next_button_ptr->on_click = [diff_ptr, refresh_diff_state, hooks]() {
    if (diff_ptr->hunk_count() == 0U) return;
    (void)diff_ptr->next_hunk();
    refresh_diff_state();
    hooks.set_status(std::format("差异跳到 #{} / {}", diff_ptr->current_hunk() + 1,
                                 diff_ptr->hunk_count()));
  };
  diff_layout_button_ptr->on_click = [diff_ptr, refresh_diff_state, hooks]() {
    const bool unified = diff_ptr->layout() == DiffLayout::Unified;
    diff_ptr->set_layout(unified ? DiffLayout::SideBySide : DiffLayout::Unified);
    refresh_diff_state();
    hooks.set_status(unified ? "差异切回并列两栏" : "差异切到内联单栏");
  };

  // CompletionPopup：按钮唤起（锚点=按钮实时 bounds）→ 候选导航/接受回显；
  // 关闭路径（Esc/点别处/接受后）统一走 on_dismiss 摘除浮层。
  completion_open_ptr->on_click = [hooks, completion_open_ptr, completion_state_ptr]() {
    auto popup = std::make_unique<CompletionPopup>();
    popup->set_id("demo-completion");
    popup->set_anchor(completion_open_ptr->bounds());
    popup->set_items(std::vector<CompletionItemView>{
        {.label = "gallery", .detail = "str", .badge = "\u25cb"},
        {.label = "gallery_exhibits", .detail = "file", .badge = "\u25cb"},
        {.label = "gbcode", .detail = "dir", .badge = "\u25cb"},
        {.label = "grab_focus", .detail = "method", .badge = "\u0192"},
        {.label = "goto_line", .detail = "method", .badge = "\u0192"},
    });
    popup->set_visible(true);
    auto* popup_ptr = popup.get();
    popup->on_accept = [popup_ptr, completion_state_ptr, hooks](const std::string& insert) {
      completion_state_ptr->set_content(std::format("已接受候选「{}」（insert_text 回报）", insert));
      hooks.set_status(std::format("补全接受：{}", insert));
      if (hooks.remove_overlay) hooks.remove_overlay(popup_ptr);  // 接受后关闭（gbcode 同策略）
    };
    popup->on_dismiss = [hooks, popup_ptr, completion_state_ptr](bool accepted) {
      if (hooks.remove_overlay) hooks.remove_overlay(popup_ptr);
      if (!accepted) {
        completion_state_ptr->set_content("已取消（Esc / 点击弹层外）");
      }
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(popup));
    completion_state_ptr->set_content("弹层展示中：↑↓ 导航、Enter/Tab 接受、Esc 取消");
  };

  // CommandPalette：按钮唤起 → 命令表过滤/执行回显；Esc/遮罩关闭。
  // 挂载后必须 grab_focus（否则键盘进不来——组件注释里的实测坑）；
  // on_command 只回 id，执行的语义在各 handler 里（本表把 id 回显到状态条）。
  palette_open_ptr->on_click = [hooks, palette_state_ptr]() {
    auto palette = std::make_unique<CommandPalette>(std::vector<CommandPalette::Command>{
        {.id = "demo.a", .title = "演示: 打个招呼", .detail = "状态栏回显命令 id"},
        {.id = "demo.b", .title = "演示: 报个时辰", .detail = "证明 handler 真在跑"},
        {.id = "demo.c", .title = "演示: 什么都不做", .detail = "空 handler（如实回报）"},
        {.id = "view.icons", .title = "查看: 图标全集", .detail = "本页下方图标卡"},
        {.id = "view.split", .title = "查看: 可拖拽分栏", .detail = "本页分栏卡"},
    });
    palette->set_id("demo-palette");
    // CommandPalette 构造即可见（与 CompletionPopup 相反——那个构造默认隐藏，
    // 必须显式 set_visible(true)，见上一卡的坑）；这里无需再设。
    auto* palette_ptr = palette.get();
    palette->on_command = [palette_state_ptr, hooks, palette_ptr](std::string_view id) {
      palette_state_ptr->set_content(std::format("已执行「{}」（{} 条命中，active）", id,
                                                 palette_ptr->match_count()));
      hooks.set_status(std::format("命令面板执行：{}", id));
    };
    palette->on_close = [hooks, palette_ptr, palette_state_ptr]() {
      if (hooks.remove_overlay) hooks.remove_overlay(palette_ptr);
      palette_state_ptr->set_content("面板已关闭（Esc / 遮罩 / 执行后）");
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(palette));
    // 挂树之后才能把焦点交给过滤框：grab_focus 经 UiRoot::set_focus 生效
    // （gbcode 实测坑：挂前调不生效，敲的字会跑进底层焦点元素）。
    // （命令面板不自动关：执行后由用户 Esc——本表是演示，多选几条看回显。）
    palette_ptr->grab_focus();
    palette_state_ptr->set_content("面板展示中：输入过滤 · ↑↓ 导航 · Enter 执行 · Esc 关闭");
  };

  // —— 六卡接线（TimelineView/MergeView/MenuBar/ContextMenu/FileDialog/Terminal；
  // 静态展示部分在建卡处）——

  // TimelineView：播放头/片段拖动与修剪回显（组件改 Model 后回调；拖拽期间
  // 不吸附到自己——组件内已按约定传 exclude）。
  const auto refresh_timeline_state = [timeline_ptr, timeline_state_ptr, hooks]() {
    const Millis playhead = timeline_ptr->model().playhead();
    timeline_state_ptr->set_content(std::format(
        "播放头 {:02}:{:02}.{:03} · 缩放 {:.0f}px/s",
        static_cast<int>(playhead / 60000), static_cast<int>((playhead / 1000) % 60),
        static_cast<int>(playhead % 1000), timeline_ptr->model().pixels_per_second()));
    hooks.set_status(std::format("时间轴：播放头 {}ms", static_cast<std::int64_t>(playhead)));
  };
  timeline_ptr->on_playhead_changed = [refresh_timeline_state](Millis) { refresh_timeline_state(); };
  timeline_ptr->on_clip_moved = [timeline_state_ptr, hooks](std::size_t track, std::size_t clip) {
    timeline_state_ptr->set_content(std::format("片段移动：轨道 #{} · #{}（吸附候选拉齐）",
                                                track, clip));
    hooks.set_status(std::format("时间轴：轨道 #{} 片段 #{} 已移动", track, clip));
  };
  timeline_ptr->on_clip_trimmed = [timeline_state_ptr, hooks](std::size_t track, std::size_t clip) {
    timeline_state_ptr->set_content(std::format("片段修剪：轨道 #{} · #{}（左右边缘）",
                                                track, clip));
    hooks.set_status(std::format("时间轴：轨道 #{} 片段 #{} 已修剪", track, clip));
  };

  // MergeView：冲突计数回显 + 当前段取舍按钮（作用于当前聚焦段，非冲突段如实拒绝）。
  const auto refresh_merge_state = [merge_ptr, merge_state_ptr]() {
    merge_state_ptr->set_content(std::format(
        "冲突 {} 段 · 已解 {} · {}（当前段 #{}）", merge_ptr->conflict_count(),
        merge_ptr->resolved_count(),
        merge_ptr->has_pending_conflicts() ? "还有待决" : "全部已决",
        merge_ptr->current_segment()));
  };
  merge_ptr->on_choice_changed = [refresh_merge_state]() { refresh_merge_state(); };
  merge_ours_button_ptr->on_click = [merge_ptr, refresh_merge_state, hooks]() {
    (void)merge_ptr->invoke_action("take_ours", {});  // 与控制通道同一条路径
    refresh_merge_state();
    hooks.set_status("合并：当前段取我方");
  };
  merge_theirs_button_ptr->on_click = [merge_ptr, refresh_merge_state, hooks]() {
    (void)merge_ptr->invoke_action("take_theirs", {});
    refresh_merge_state();
    hooks.set_status("合并：当前段取他方");
  };
  merge_next_button_ptr->on_click = [merge_ptr, refresh_merge_state, hooks]() {
    (void)merge_ptr->invoke_action("next_conflict", {});
    refresh_merge_state();
    hooks.set_status(std::format("合并：跳到未决冲突段 #{}", merge_ptr->current_segment()));
  };

  // MenuBar：开面板（make_panel 锚定到标题下方）→ 挂 overlay；条目激活回显。
  // 切换菜单时框架先触发 on_menu_close（尽旧面板）再回调本处（参数=目标菜单序号，
  // 此时 open_index_ 已改到目标——直接用参数，不反读内部状态）。
  menubar_ptr->on_open_menu = [menubar_ptr, menubar_panel_cell, hooks](std::size_t index) {
    if (MenuPanel* live = *menubar_panel_cell; live != nullptr) {
      if (hooks.remove_overlay) hooks.remove_overlay(live);  // 兜底：首开/未走 close 路径
      *menubar_panel_cell = nullptr;
    }
    if (auto panel = menubar_ptr->make_panel(index); panel != nullptr) {
      panel->set_id("demo-menubar-panel");
      MenuPanel* panel_ptr = panel.get();
      *menubar_panel_cell = panel_ptr;
      panel->on_close = [menubar_panel_cell, hooks]() {
        if (MenuPanel* live = *menubar_panel_cell; live != nullptr) {
          if (hooks.remove_overlay) hooks.remove_overlay(live);
          *menubar_panel_cell = nullptr;
        }
      };
      if (hooks.add_overlay) hooks.add_overlay(std::move(panel));
    }
  };
  menubar_ptr->on_menu_close = [menubar_panel_cell, hooks]() {
    if (MenuPanel* live = *menubar_panel_cell; live != nullptr) {
      if (hooks.remove_overlay) hooks.remove_overlay(live);
      *menubar_panel_cell = nullptr;
    }
  };
  menubar_ptr->on_action = [menubar_state_ptr, hooks](const std::string& menu_id,
                                                       const std::string& item_id) {
    menubar_state_ptr->set_content(std::format("已执行 {}.{}（on_action 回报）", menu_id, item_id));
    hooks.set_status(std::format("菜单执行：{}.{}", menu_id, item_id));
  };

  // ContextMenu：按钮唤起（锚点=按钮实时 bounds）→ 条目激活/关闭回显。
  // 工厂 make 已接面板 on_close → 转发 on_close；条目激活需自己接（on_activate）。
  context_open_ptr->on_click = [hooks, context_open_ptr, context_state_ptr]() {
    auto menu = ContextMenu::make(
        Point{context_open_ptr->bounds().x, context_open_ptr->bounds().y},
        std::vector<MenuItem>{
            MenuItem{.id = "ctx.copy", .label = "复制"},
            MenuItem{.id = "ctx.paste", .label = "粘贴"},
            MenuItem{.id = "sep", .label = "", .separator = true},
            MenuItem{.id = "ctx.rename", .label = "重命名…"},
            MenuItem{.id = "ctx.delete", .label = "删除"},
        });
    menu->set_id("demo-context");
    auto* menu_ptr = menu.get();
    menu->panel()->on_activate = [menu_ptr, context_state_ptr, hooks](std::size_t index) {
      context_state_ptr->set_content(std::format(
          "已激活条目 #{}（id={}，invoke activate_item 同路径）", index,
          menu_ptr->panel()->item_id(index)));
      hooks.set_status(std::format("右键菜单：条目 #{}", index));
    };
    menu->on_close = [hooks, menu_ptr, context_state_ptr]() {
      if (hooks.remove_overlay) hooks.remove_overlay(menu_ptr);
      context_state_ptr->set_content("已关闭（Esc / 点击面板外 / 激活条目后）");
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(menu));
    context_state_ptr->set_content("菜单展示中：点击条目激活 · Esc/点外关闭");
  };

  // FileDialog：按钮打开（Open 模式；起始目录 = 进程 CWD）→ 确认回显全路径。
  // ⚠ 构造即建一个会话并进入目录（reload 同步 fs），所以只在打开时构造，
  // 不预建常驻（每帧重组不存在——本页是命令式，面板生命周期由叠加层持有）。
  filedialog_open_ptr->on_click = [hooks, filedialog_state_ptr]() {
    auto dialog = std::make_unique<FileDialog>(FileDialog::Mode::Open, "打开文件");
    dialog->set_id("demo-filedialog");
    std::string start_dir = ".";
    if (const auto cwd = st::fs::current_dir(); cwd) start_dir = *cwd;
    dialog->set_directory(start_dir);
    auto* dialog_ptr = dialog.get();
    dialog->on_confirm = [dialog_ptr, filedialog_state_ptr, hooks](const std::string& full_path) {
      filedialog_state_ptr->set_content(std::format("已确认：{}", full_path));
      hooks.set_status(std::format("文件对话框：{}", full_path));
      if (hooks.remove_overlay) hooks.remove_overlay(dialog_ptr);
    };
    dialog->on_cancel = [hooks, dialog_ptr, filedialog_state_ptr]() {
      if (hooks.remove_overlay) hooks.remove_overlay(dialog_ptr);
      filedialog_state_ptr->set_content("已取消（Esc / 取消按钮 / 遮罩点击）");
    };
    if (hooks.add_overlay) hooks.add_overlay(std::move(dialog));
    filedialog_state_ptr->set_content("对话框展示中：双击进入目录 · Enter 确认 · Esc 取消");
  };

  // Terminal：行模式静态输出 + 按钮注入/清屏（行模式不需要每帧 pump）。
  terminal_ptr->append("$ stpm run gallery --st-headless");
  terminal_ptr->append("[就绪] 行模式静态回显（无 PTY；真终端见 gbcode Ctrl+`）");
  terminal_ptr->append("[提示] 点「注入一条命令回显」看 append；「清屏」走 clear()");
  const auto refresh_terminal_state = [terminal_ptr, terminal_state_ptr]() {
    terminal_state_ptr->set_content(std::format(
        "行模式 · 当前会话 {} 行（标签栏可见，单会话演示）",
        terminal_ptr->line_count(terminal_ptr->active_session())));
  };
  terminal_send_button_ptr->on_click = [terminal_ptr, refresh_terminal_state, hooks]() {
    terminal_ptr->append("$ echo gallery-terminal（按钮注入）");
    terminal_ptr->append("gallery-terminal");
    refresh_terminal_state();
    hooks.set_status("终端：已注入一条命令回显");
  };
  terminal_clear_button_ptr->on_click = [terminal_ptr, refresh_terminal_state, hooks]() {
    terminal_ptr->clear();
    refresh_terminal_state();
    hooks.set_status("终端：已清屏");
  };
  refresh_terminal_state();  // 初值回显（建卡处占位换成实测行数）

  // 编辑器/差异卡初值回显（建卡处的占位文案在此换成实测值；与首包 TextArea 同姿态）。
  refresh_editor_state();
  refresh_diff_state();
  refresh_timeline_state();
  refresh_merge_state();

  // ——————————————————————————————————————————————————————————————————————————
  // 分类 / 搜索的接线（页尾收口：此时 slots 已全部登记）
  // ——————————————————————————————————————————————————————————————————————————

  const auto refresh_visibility = [slots, group_ptrs, active_section, search_state_ptr](
                                      std::string_view query) {
    // 归一化：小写 + 去空白（组件名与标题都可能是英文/中文混排）
    std::string needle(st::ascii_lower(std::string(query)));
    while (!needle.empty() && (needle.back() == ' ' || needle.back() == '\t')) needle.pop_back();
    std::size_t shown = 0;
    std::array<std::size_t, gallery::kExhibitSections.size()> per_section{};
    for (const ExhibitSlot& slot : *slots) {
      const std::size_t index = gallery::section_index(slot.section);
      if (index >= gallery::kExhibitSections.size()) continue;
      const bool section_ok = active_section->empty() || *active_section == slot.section;
      bool query_ok = true;
      if (!needle.empty()) {
        std::string haystack = st::ascii_lower(slot.title + " " + slot.names);
        query_ok = haystack.find(needle) != std::string::npos;
      }
      const bool visible = section_ok && query_ok;
      slot.card->set_visible(visible);
      if (visible) {
        ++shown;
        ++per_section[index];
      }
    }
    // 空分类的组整块隐藏（否则切到某类时下面留着几条空组，看着像"卡没建出来"）
    for (std::size_t index = 0; index < gallery::kExhibitSections.size(); ++index) {
      group_ptrs->at(index)->set_visible(per_section[index] > 0);
    }
    if (search_state_ptr != nullptr) {
      // 显示**标题**而不是 id：id 是给选择器/自动化用的（`select`），而人是读中文的。
      std::string section_title;
      if (!active_section->empty()) {
        const std::size_t active = gallery::section_index(*active_section);
        section_title = active < gallery::kExhibitSections.size()
                            ? std::string(gallery::kExhibitSections[active].title)
                            : *active_section;
      }
      search_state_ptr->set_content(
          needle.empty()
              ? std::format("共 {} 个展示位（当前分类：{}）", shown,
                            section_title.empty() ? std::string("全部") : section_title)
              : std::format("搜索「{}」命中 {} 个展示位", query, shown));
    }
  };

  for (std::size_t index = 0; index < gallery::kExhibitSections.size(); ++index) {
    const std::string section_id(gallery::kExhibitSections[index].id);
    Text* hint_ptr = section_hint.get();
    section_buttons->at(index)->on_click = [active_section, section_buttons, hint_ptr,
                                           refresh_visibility, search_ptr, section_id,
                                           index]() {
      *active_section = section_id;
      for (std::size_t each = 0; each < gallery::kExhibitSections.size(); ++each) {
        section_buttons->at(each)->set_variant(each == index ? Button::Variant::Soft
                                                             : Button::Variant::Ghost);
      }
      if (hint_ptr != nullptr) {
        hint_ptr->set_content(std::string(gallery::kExhibitSections[index].hint));
      }
      refresh_visibility(search_ptr != nullptr ? search_ptr->value() : std::string());
    };
  }
  section_buttons->front()->set_variant(Button::Variant::Soft);   // 初始选中第一类
  if (search_ptr != nullptr) {
    search_ptr->on_change = [refresh_visibility](std::string_view value) {
      refresh_visibility(value);
    };
  }
  // 各分类展示位计数（写进左栏的小字；数量变了一看就知道）
  std::array<std::size_t, gallery::kExhibitSections.size()> totals{};
  for (const ExhibitSlot& slot : *slots) {
    const std::size_t index = gallery::section_index(slot.section);
    if (index < gallery::kExhibitSections.size()) ++totals[index];
  }
  for (std::size_t index = 0; index < gallery::kExhibitSections.size(); ++index) {
    if (section_counters[index] != nullptr) {
      section_counters[index]->set_content(std::format("{} 个展示位", totals[index]));
    }
  }
  refresh_visibility(std::string());

  (void)hooks;
  return page;
}

// ————————————————————————————————————————————————————————————————————————————
// 数据页：表格 / 列表 / 键值
// ————————————————————————————————————————————————————————————————————————————

[[nodiscard]] auto build_data(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  auto page = make_page("data", "数据", "表格（斑马纹/对齐/横向滚动）· 列表（业务 key 对齐）· 键值对");

  // —— 表格 ——
  auto table_card = make_card("card-table", "数据表格");
  table_card->add_child(make_caption("固定列宽 + 自适应列 + 右对齐数字列；表头、斑马纹、hover 全部自绘"));
  std::vector<TableColumn> columns{
      TableColumn{.name = "组件", .width = 130.0f},
      TableColumn{.name = "层", .width = 90.0f},
      TableColumn{.name = "状态", .width = 90.0f},
      TableColumn{.name = "说明"},
      TableColumn{.name = "用例数", .width = 80.0f, .align = TextAlign::End},
  };
  auto table = std::make_unique<Table>(std::move(columns));
  table->set_id("demo-table");
  table->style().height = 248.0f;
  table->set_row_height(34.0f);
  // 斑马纹默认**关**（`Table::zebra_` 缺省 false，那是留给调用方的开关），
  // 而本页的说明文字明写着“表头、斑马纹、hover 全部自绘”——不打开就是
  // **文案与画面不符**；且这张表跨度近 860px，不隔行很容易跟错行。
  table->set_zebra(true);
  for (const auto& row : std::vector<std::vector<std::string>>{
           {"光栅器", "raster", "稳定", "扫描线覆盖抗锯齿 · 运行段覆盖率", "18"},
           {"字体引擎", "text", "稳定", "TTF/OTF/CFF/CID · CJK 回退 · 字形缓存", "12"},
           {"布局引擎", "ui", "稳定", "Flex 子集 · 间距/增长/对齐/换行", "24"},
           {"控制通道", "control", "稳定", "组件树/视觉树/属性读写/键鼠注入", "9"},
           {"脚本层", "ext", "可选", "QuickJS（默认关闭）· 四重配额", "7"},
           {"包管理器", "pkg", "稳定", "求解/lock/获取/校验/构建/lint", "15"},
           {"Markdown", "md", "稳定", "解析 · 流式增量 · 零依赖高亮", "11"},
           {"窗口后端", "shell", "部分", "win32 完整；x11/wayland 探测 + 回退", "4"}}) {
    table->add_row(row);
  }
  auto* table_ptr = table.get();
  table_card->add_child(std::move(table));
  page->add_child(std::move(table_card));
  // 点击行即选中（数据页语义：单选导航）——选中态由表格自绘（primary_soft 底 + 主色左缘条），
  // 语义树/协议可断言（get selected_row）。
  table_ptr->set_on_row_click([table_ptr, hooks](std::size_t row) {
    table_ptr->set_selected_row(row);
    const std::string_view name = table_ptr->cell(row, 0U);
    hooks.set_status(std::format("选中表格第 {} 行（组件列：{}）", row + 1, name));
  });

  // —— 列表 ——
  auto list_card = make_card("card-list", "列表");
  list_card->add_child(make_caption(
      "`sync_items` 用业务 key 对齐：刷新数据不会让选中态与元素 id 漂移（clear+add 会）"));
  auto list = std::make_unique<List>();
  list->set_id("demo-list");
  list->style().height = 220.0f;
  const std::vector<std::pair<std::string, std::string>> items{
      {"布局引擎", "Flex 子集 · 间距/增长/对齐"},
      {"光栅器", "扫描线覆盖抗锯齿 · SIMD 快路径"},
      {"字体引擎", "TTF/CFF/CID · CJK 回退"},
      {"控制通道", "组件树 · 视觉树 · 键鼠注入"},
      {"Markdown", "流式增量 · 代码高亮"},
      {"脚本层", "QuickJS · 默认关闭"},
      {"包管理器", "求解 · lock · 校验 · 构建"},
      {"图标集", "72 个内置图标 · 矢量描边"},
  };
  for (const auto& [label, subtitle] : items) list->add_item(label, subtitle);
  auto* list_ptr = list.get();
  list_card->add_child(std::move(list));
  page->add_child(std::move(list_card));
  list_ptr->set_on_select([list_ptr, hooks](std::size_t index) {
    // 回读真实 label（旧实现只输出索引，自动化拿不到"选了什么"）
    const st::ui::ListItem* item = list_ptr->item(index);
    const std::string_view label = item != nullptr ? std::string_view{item->label()} : "?";
    hooks.set_status(std::format("选中列表项 #{}：{}", index, label));
  });

  // —— 键值 ——
  auto facts_card = make_card("card-facts", "键值对");
  facts_card->add_child(std::make_unique<KeyValueRow>("语言", "C++23"));
  {
    // 真实文件的编译期嵌入：与控制通道读回交叉验证
    const auto embedded = b::embed<"apps/gallery/assets/about.txt">();
    const std::string_view body(embedded.data(), embedded.length());
    const std::size_t newline = body.find('\n');
    st::log::out("嵌入资源 about.txt: {} 字节 · 首行「{}」\n", embedded.length(),
              body.substr(0, newline == std::string_view::npos ? body.size() : newline));
    auto row =
        std::make_unique<KeyValueRow>("嵌入资源", std::format("about.txt · {} 字节", embedded.length()));
    row->set_id("embedded-about");
    facts_card->add_child(std::move(row));
  }
  facts_card->add_child(std::make_unique<KeyValueRow>("渲染", "软件光栅器"));
  facts_card->add_child(std::make_unique<KeyValueRow>("后端", "headless / x11 / wayland / win32"));
  facts_card->add_child(std::make_unique<KeyValueRow>("协议", "st-control/1"));
  facts_card->add_child(std::make_unique<KeyValueRow>("编译", "stpm 直驱（g++ 默认 / MSVC 回退）"));
  page->add_child(std::move(facts_card));

  // —— Mermaid 图（自绘：流程图 / 时序图 / 饼图）——
  auto mermaid_card = make_card("card-mermaid", "Mermaid 图（自绘解析 + 布局）");
  mermaid_card->add_child(make_caption(
      "一段 Mermaid 文本 → 原生自绘：流程图（分层正交连线/菱形判定/自环）、时序图（生命线 + 实虚线消息）、"
      "饼图（12 点顺时针 + 图例）；**左键拖拽平移 · 滚轮以指针为锚缩放 · 双击复位**；"
      "控制通道：get kind·error·node_count·dragging，set source·zoom·pan_x·pan_y，"
      "invoke zoom_in·zoom_out·reset_view"));
  auto mermaid_flow = std::make_unique<MermaidView>();
  mermaid_flow->set_id("demo-mermaid-flow");
  mermaid_flow->set_source(
      "flowchart TD\n"
      "  A[提交] --> B{校验通过?}\n"
      "  B -->|是| C[构建]\n"
      "  B -->|否| D[报错]\n"
      "  C --> E((发布))\n"
      "  D --> A\n");
  mermaid_flow->style().height = 240.0f;
  mermaid_card->add_child(std::move(mermaid_flow));

  auto mermaid_row = make_row(12.0f, /*wrap=*/true);
  auto mermaid_sequence = std::make_unique<MermaidView>();
  mermaid_sequence->set_id("demo-mermaid-sequence");
  mermaid_sequence->set_source(
      "sequenceDiagram\n"
      "  participant C as 客户端\n"
      "  participant S as 服务端\n"
      "  C->>S: 请求\n"
      "  S-->>C: 响应\n");
  mermaid_sequence->style().width = 320.0f;
  mermaid_sequence->style().height = 200.0f;
  mermaid_row->add_child(std::move(mermaid_sequence));

  auto mermaid_pie = std::make_unique<MermaidView>();
  mermaid_pie->set_id("demo-mermaid-pie");
  mermaid_pie->set_source(
      "pie title 用例分布\n"
      "  \"ui\" : 62\n"
      "  \"raster\" : 24\n"
      "  \"text\" : 14\n");
  mermaid_pie->style().width = 320.0f;
  mermaid_pie->style().height = 200.0f;
  mermaid_row->add_child(std::move(mermaid_pie));
  mermaid_card->add_child(std::move(mermaid_row));
  page->add_child(std::move(mermaid_card));

  // —— 思维导图（查看 / 编辑 / 保存）——
  auto mindmap_card = make_card("card-mindmap", "思维导图（查看 · 编辑 · 保存）");
  mindmap_card->add_child(make_caption(
      "双击节点改名 · 拖节点到另一节点改父级 · 点折叠徽标展开/折叠 · 滚轮以指针为锚缩放 · "
      "键盘 Tab/方向键选节点、Enter 改名、Space 折叠、Insert 加子节点、Delete 删子树、"
      "Ctrl+Z 撤销 · Ctrl+S 保存为 FreeMind .mm；控制通道：get node_count·selected_text·dirty，"
      "set selected·direction·zoom，invoke add_child·remove·rename·toggle_collapse·undo·save"));
  auto mindmap = std::make_unique<MindMapView>();
  mindmap->set_id("demo-mindmap");
  mindmap->set_source(
      "2026 平台技术路线图\n"
      "  框架内核\n"
      "    组件库\n"
      "      思维导图\n"
      "      Mermaid 图\n"
      "    渲染管线\n"
      "  应用生态\n"
      "    裁云（视频）\n"
      "    镂月（海报）\n"
      "  文档体系\n");
  mindmap->style().height = 360.0f;
  mindmap_card->add_child(std::move(mindmap));
  page->add_child(std::move(mindmap_card));

  // —— 提交日志（CommitLog）：表格 + 泳道图的组合件 ——
  //
  // ## 为何卡里用**写死的假数据**而不是读真 git
  //
  // 这张卡的职责是“展示组件形态”，不是“展示当前仓库”。读真 git 会让卡内容
  // 随仓库状态变（提交数、作者、分支名）——那对“控件全集”是无益变量：
  // 截图对账不稳定、e2e 断言写不准、别人机器上看到的不一样。
  // 而泳道图的重点恰是**拓扑形态**（分叉/合流），用手搭的几行就能说清。
  //
  // 数据形状对齐 `st::git::Commit` 的真实字段，且 **parents 必须真实成链**：
  // `GraphBuilder` 靠它算泳道，填错就退化成“每行一条新道”。
  auto commitlog_card = make_card("card-commitlog", "提交日志（CommitLog）");
  commitlog_card->add_child(make_caption(
      "表格 + 泳道图的组合件：分叉/合流按 parents 真拓扑算；列（作者/日期/hash）可显隐；"
      "选中按 hash 记（不按行号，刷新后不会跳到别的提交）；"
      "控制通道：get commit_count·graph_edges·selected_hash，invoke select"));
  auto commitlog_demo = std::make_unique<CommitLog>();
  commitlog_demo->set_id("demo-commitlog");
  {
    // 六个提交构成“一次分叉 + 一次合流”的拓扑：
    //
    //   A ← B ← C ← E(merge)   主线
    //        ↖ D ↙            分支（D 从 B 分出，合进 E）
    //
    // 为何分叉与合流各要一次：只给一条直线的话泳道图退化成竖线，
    // 这张卡就看不出“它到底会不会画多道”。
    using st::git::Commit;
    const auto make_commit = [](std::string hash, std::string subject, std::string author,
                                std::string date, std::int64_t timestamp,
                                std::vector<std::string> refs,
                                std::vector<std::string> parents) {
      Commit commit;
      commit.hash = std::move(hash);
      commit.short_hash = commit.hash.substr(0, 8);   // 与真实一致：从完整 hash 截
      commit.subject = std::move(subject);
      commit.author = std::move(author);
      commit.date = std::move(date);
      commit.timestamp = timestamp;
      commit.refs = std::move(refs);
      commit.parents = std::move(parents);
      return commit;
    };
    const std::vector<Commit> demo_commits = {
        // 新 → 旧（与 `git log` 同序：首行是最新）。
        // 合并提交有**两个** parents —— 那是合流的唯一信号。
        make_commit("e7a1c4f2", "合并分支 feature/lane：泳道图在合流处收道", "许鑫乐",
                    "2026-11-29 22:10", 1796067000, {"HEAD -> master"},
                    {"c9b0d3e1", "d4f2a8b7"}),
        make_commit("c9b0d3e1", "提交日志分页无限续读 + 详情 LRU 缓存", "许鑫乐",
                    "2026-11-29 21:40", 1796065200, {}, {"b3e7c105"}),
        make_commit("d4f2a8b7", "分支上的改动：泳道应当自动向右让开一列", "林晓",
                    "2026-11-29 21:05", 1796063100, {"feature/lane"}, {"b3e7c105"}),
        make_commit("b3e7c105", "Table 泳道图：跨道曲线的拐点改到父提交侧", "许鑫乐",
                    "2026-11-29 20:30", 1796061000, {}, {"a1d9f6b4"}),
        make_commit("a1d9f6b4", "把 git 读面从 gbcode 归位到框架 st::git", "许鑫乐",
                    "2026-11-29 19:55", 1796058900, {"v0.9.0"}, {"9f2c81d6"}),
        make_commit("9f2c81d6", "初始化：组件画廊骨架", "许鑫乐",
                    "2026-11-28 10:00", 1795946400, {}, {}),   // 根提交：无父
    };
    commitlog_demo->set_commits(demo_commits);
    // 默认选中中间一条：让“按 hash 记选中”在截图里直接可见
    //（否则跑完卡是空的，看不出选中态长什么样）。
    commitlog_demo->set_selected_hash("c9b0d3e1");
  }
  commitlog_demo->style().height = 220.0f;
  auto* commitlog_ptr = commitlog_demo.get();
  commitlog_card->add_child(std::move(commitlog_demo));
  auto commitlog_state = std::make_unique<Text>("（装载后回显提交数/边数/选中）");
  commitlog_state->set_id("commitlog-state");
  commitlog_state->set_tone(Tone::Faint);
  commitlog_state->set_scale(Text::Scale::Xs);
  auto* commitlog_state_ptr = commitlog_state.get();
  commitlog_card->add_child(std::move(commitlog_state));
  // 选中变化 → 回显（证明回调真的接通了，而不是“设了但没人知道”）。
  commitlog_ptr->set_on_selection_changed(
      [commitlog_state_ptr, commitlog_ptr](const std::string& hash) {
        commitlog_state_ptr->set_content(
            std::format("{} 条提交 · {} 条泳道边 · 选中 {}", commitlog_ptr->commit_count(),
                        commitlog_ptr->graph_edges_count(),
                        hash.empty() ? "（无）" : hash.substr(0, 8)));
      });
  // 首帧就把回显写上（不依赖用户先点一下）。
  commitlog_state_ptr->set_content(std::format("{} 条提交 · {} 条泳道边 · 选中 {}",
                                               commitlog_ptr->commit_count(),
                                               commitlog_ptr->graph_edges_count(),
                                               commitlog_ptr->selected_hash().substr(0, 8)));
  page->add_child(std::move(commitlog_card));

  return page;
}

// ————————————————————————————————————————————————————————————————————————————
// 控制通道页：把"这个界面能被远程驱动"本身展示出来
// ————————————————————————————————————————————————————————————————————————————

[[nodiscard]] auto build_control(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  auto page = make_page("control", "控制通道",
                        "TCP + st-control/1：组件树 / 选择器 / 属性读写 / 动作触发 / 键鼠注入 / 截图");

  // —— 端点与实时信息 ——
  auto endpoint_card = make_card("card-endpoint", "端点");
  auto runtime_row = make_row(16.0f, true);
  runtime_row->set_id("runtime-row");
  // 四个实时字段：页面只声明"这里要实时值"，具体值由应用在刷新时填（见 `PageHooks`）。
  const auto add_runtime_field = [&hooks, &runtime_row](std::string_view field,
                                                       std::string_view icon,
                                                       std::string_view label) {
    st::ui::Text* value_text = nullptr;
    runtime_row->add_child(make_stat_card(std::format("rt-{}", field), icon, std::string(label),
                                          "—", Tone::Primary, &value_text));
    if (value_text != nullptr && hooks.register_runtime_field) {
      hooks.register_runtime_field(field, [value_text](std::string value) {
        value_text->set_content(std::move(value));
      });
    }
  };
  // "渲染后端" = 窗口后端（headless/win32）；"渲染器" = 谁在画这一帧（software/gpu）。
  // 两者是**不同的问题**：同一台机器上 headless+GPU 与 win32+软件都合法。
  // 之前这里写死"软件光栅器"，切到 GPU 后就成了假信息。
  add_runtime_field("backend", "cpu", "窗口后端");
  add_runtime_field("renderer", "zap", "渲染器");
  add_runtime_field("dpi", "eye", "DPI 缩放");
  add_runtime_field("frames", "activity", "累计帧");
  add_runtime_field("port", "terminal", "控制端口");
  endpoint_card->add_child(std::move(runtime_row));
  endpoint_card->add_child(make_caption(
      "这些值由状态栏的刷新按钮从 `metrics` 实时回读——界面自己展示自己的可观测性"));
  page->add_child(std::move(endpoint_card));

  // —— 方法与选择器（说明性内容）——
  auto api_card = make_card("card-api", "协议方法");
  struct ApiRow {
    std::string_view method;
    std::string_view description;
  };
  const std::array<ApiRow, 10> api_rows{{
      {.method = "tree", .description = "语义树（只含可见节点——切页后即可据此判断当前在哪一页）"},
      {.method = "find", .description = "选择器查询（`#id` / `Type` / `[text~=关键词]` / `:focused`）"},
      {.method = "get / set", .description = "属性读写（属性面与脚本 `$('#x').set()` 共用同一实现）"},
      {.method = "invoke", .description = "动作触发（click / focus / select / submit …）"},
      {.method = "input.*", .description = "真实鼠标键盘注入（click / scroll / text / key）"},
      {.method = "capture", .description = "截图 PNG（物理分辨率；无头模式下的唯一“看见”通道）"},
      {.method = "visual", .description = "视觉树（实际绘制层：bounds / 填充色 / 圆角 / 文本）"},
      {.method = "wait", .description = "条件等待（element / gone / text / stable）——替代轮询截图"},
      {.method = "metrics", .description = "运行指标（后端 / 无头 / DPI / 帧耗时 / 组件数）"},
      {.method = "app", .description = "应用控制（主题、DPI 切换、退出）"},
  }};
  for (const ApiRow& entry : api_rows) {
    auto row = std::make_unique<KeyValueRow>(std::string(entry.method),
                                             std::string(entry.description));
    row->set_id("api-" + st::ascii_lower(entry.method));
    api_card->add_child(std::move(row));
  }
  page->add_child(std::move(api_card));

  // —— 可远程操作靶区 ——
  auto target_card = make_card("card-target", "操作靶区（供自动化练手）");
  target_card->add_child(make_caption(
      "自动化可在这里完成\"点击 → 回读 → 断言\"的闭环：控件都有稳定 id，属性可读可写"));
  auto target_row = make_row(10.0f, true);
  auto drill_button = std::make_unique<Button>("点我计数", Button::Variant::Primary,
                                               Button::Size::Small);
  drill_button->set_id("drill-button");
  auto* drill_ptr = drill_button.get();
  auto drill_input = std::make_unique<Input>();
  drill_input->set_id("drill-input");
  drill_input->set_placeholder("输入点什么…");
  drill_input->style().width = 220.0f;
  auto* drill_input_ptr = drill_input.get();
  auto drill_switch = std::make_unique<Switch>("拨动我");
  drill_switch->set_id("drill-switch");
  auto* drill_switch_ptr = drill_switch.get();
  target_row->add_child(std::move(drill_button));
  target_row->add_child(std::move(drill_input));
  target_row->add_child(std::move(drill_switch));
  target_card->add_child(std::move(target_row));

  auto drill_state = std::make_unique<Text>("计数 0 · 输入空 · 开关 关");
  drill_state->set_id("drill-state");
  drill_state->set_tone(Tone::Muted);
  drill_state->set_scale(Text::Scale::Xs);
  auto* drill_state_ptr = drill_state.get();
  target_card->add_child(std::move(drill_state));
  page->add_child(std::move(target_card));

  auto counter = std::make_shared<int>(0);
  const auto refresh = [drill_input_ptr, drill_switch_ptr, drill_state_ptr, counter]() {
    drill_state_ptr->set_content(std::format("计数 {} · 输入「{}」· 开关 {}",
                                             *counter, drill_input_ptr->value(),
                                             drill_switch_ptr->checked() ? "开" : "关"));
  };
  drill_ptr->on_click = [hooks, counter, refresh]() {
    ++(*counter);
    refresh();
    hooks.set_status(std::format("计数 → {}", *counter));
  };
  drill_input_ptr->on_change = [hooks, refresh](std::string_view text) {
    refresh();
    hooks.set_status(std::format("输入变为「{}」", text));
  };
  drill_switch_ptr->on_change = [hooks, refresh](bool checked) {
    refresh();
    hooks.set_status(checked ? "开关 → 开" : "开关 → 关");
  };
  return page;
}

// ————————————————————————————————————————————————————————————————————————————
// 关于页：版本 / 分层 / 真实 Markdown 渲染
// ————————————————————————————————————————————————————————————————————————————

[[nodiscard]] auto build_about(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  (void)hooks;
  auto page = make_page("about", "关于", "霜天（Shuangtian）· 通用 C++ 应用框架 · 全自绘");

  auto version_card = make_card("card-version", "版本");
  version_card->add_child(std::make_unique<KeyValueRow>("名称", "霜天 Shuangtian"));
  version_card->add_child(std::make_unique<KeyValueRow>("版本", "0.1.0"));
  version_card->add_child(std::make_unique<KeyValueRow>("语言", "C++23（全现代子集 + 静态禁令扫描）"));
  version_card->add_child(std::make_unique<KeyValueRow>("依赖", "框架本体零依赖"));
  version_card->add_child(std::make_unique<KeyValueRow>("目标平台", "Linux / Windows / macOS"));
  page->add_child(std::move(version_card));

  // Markdown 实时渲染（真实解析 + 零依赖代码高亮）
  auto md_card = make_card("card-markdown", "Markdown 渲染（真实解析，非拼字符串）");
  auto markdown = std::make_unique<MarkdownView>(std::string(kAboutMarkdown));
  markdown->set_id("about-markdown");
  markdown->style().height = 420.0f;
  md_card->add_child(std::move(markdown));
  page->add_child(std::move(md_card));

  // 嵌入资源原文（与 Markdown 渲染对照）
  auto embed_card = make_card("card-embed", "编译期嵌入资源（assets/about.txt 原文）");
  {
    const auto embedded = b::embed<"apps/gallery/assets/about.txt">();
    auto text = std::make_unique<Text>(std::string(std::string_view(embedded.data(), embedded.length())));
    text->set_id("about-embedded-text");
    text->set_tone(Tone::Muted);
    text->set_multiline(true);
    embed_card->add_child(std::move(text));
  }
  page->add_child(std::move(embed_card));
  return page;
}

// ————————————————————————————————————————————————————————————
// 声明式页：壳（手搭） + 内容区（声明式组件）
//
// 这一页同时承担两件事：
// ① 演示声明式 UI（状态驱动重组 / key 对齐列表 / 条件内容 / 异步 resource）；
// ② 验证「声明式与手搭可以待在同一个界面里」——这是它区别于独立示例的意义：
//    声明式不是一个只能写整个应用的孤岛，而是可以填进任何容器的编排层。
// ————————————————————————————————————————————————————————————

/// 页壳：标题 + 说明卡 + 一个**空的锚点容器**（`declarative-host`）——
/// 声明式树由应用侧 `dsl::mount_into` 挂到它下面（框架的单根语义见 pages.hpp 注释）。
[[nodiscard]] auto build_declarative_shell(const PageHooks& hooks) -> std::unique_ptr<Panel> {
  (void)hooks;
  auto page = make_page("declarative", "声明式",
                        "描述 |状态 → 界面|，重组由框架做（对标 Compose / ArkTS）");

  auto intro = make_card("card-declarative-intro", "为什么值得这样写");
  intro->add_child(make_caption(
      "下面的内容不是手搭的：它由一段 `Component::build()` 描述，改状态 → 下一帧重组 → "
      "真值树按 diff 更新。再也不会有「改了数据忘了同步界面」这类漂移。"));
  page->add_child(std::move(intro));

  // 声明式宿主：空容器，挂载点（应用侧填）。用 `Column` 包一层避免锚点自身被裁剪语义影响。
  auto host = std::make_unique<Panel>(FlexDirection::Column);
  host->set_id("declarative-host");
  host->style().gap = 12.0f;
  page->add_child(std::move(host));

  auto note = make_card("card-declarative-note", "控制通道照常可驱动");
  note->add_child(make_caption(
      "声明式产出的元素与手搭的**在同一棵真值树上**——tree / find / get / set / invoke "
      "对它们完全一致（不变式 2：一套语义、多个入口）。"));
  page->add_child(std::move(note));
  return page;
}

// —— 声明式内容：一个带表单 + 列表 + 异步 + 条件卡片的页 ——
//
// 四种典型形态各占一块（每一块都对应 docs/declarative.md 里的一项能力）：
//   ① 表单：输入 → 状态 → 回显（状态驱动重组的最小闭环）；
//   ② 列表：key 对齐复用（增删不悳动已有项的元素身份）；
//   ③ 异步：`resource` 在工作线程上算，结果回主线程写状态；
//   ④ 条件内容：开关控制一块卡片的在场与缺席（裁剪，不是隐藏）。

struct TodoRow {
  std::string key;
  std::string text;
  bool done{false};
  auto operator==(const TodoRow& other) const -> bool = default;
};

struct DeclarativePage : st::ui::dsl::Component {
  using Component::Component;

  // —— 状态（≈ @State）——
  st::ui::dsl::State<std::string> name{"霜天"};
  st::ui::dsl::State<int> clicks{0};
  st::ui::dsl::State<std::vector<TodoRow>> todos{std::vector<TodoRow>{
      TodoRow{"a", "读 DESIGN.md", true},
      TodoRow{"b", "写一个声明式页面", false},
      TodoRow{"c", "跑通控制通道验证", false},
  }};
  st::ui::dsl::State<std::string> draft{""};
  st::ui::dsl::State<bool> show_stats{true};
  st::ui::dsl::State<std::string> query{"shuangtian"};
  st::ui::dsl::State<std::string> filter{""};        // ⑤ 派生：过滤词（memo 的依赖）
  st::ui::dsl::State<std::string> effect_log{""};    // ⑤ 副作用写的行（effect 的产物）

  void build(st::ui::dsl::Composer& c) override {
    using namespace st::ui::dsl;

    // ⑤ hooks 集中在 build 开头：hooks 按**调用点序号**对齐槽位，顺序必须每帧一致
    //    （写在条件分支里会错位——同 React Hooks 的规则）。
    //
    // 下面两个 `Deps` 与一个 lambda 都**具名**传——不是为了好看，是绕开 GCC 的
    // `-Wdangling-reference` 误报：该启发式看到「返回引用的函数」+「实参里有绑定到
    // 临时的东西」就报（它**不看**被引用的对象其实是 `Composer` 里活得更久的缓存槽）。
    // 实测触发点先后踩过两个：临时 `Deps`（已用局部变量回避）、以及这里把 lambda
    // 直接写在实参里（闭包对象本身是临时——“a temporary bound to a reference parameter”）。
    // 具名变量把两个触发条件都消掉，改动面最小，也不像 `-Wno-dangling-reference`
    // 那样把本文件里**真正**的悬垂风险一并静默掉。
    const Deps memo_deps{{&todos, &filter}};
    const Deps effect_deps{{&name}};
    const auto visible_source = [&] {
      std::vector<TodoRow> out;
      for (const auto& item : todos.value()) {
        if (filter.value().empty() || item.text.find(filter.value()) != std::string::npos) {
          out.push_back(item);
        }
      }
      return out;
    };
    const auto& visible = memo<std::vector<TodoRow>>(c, visible_source, memo_deps);
    int& builds = ref<int>(c, 0);
    ++builds;   // ref：每次重组自增（它**不触发**重组——要驱动界面得用 State）
    effect(c, [this] { effect_log.set("name 变了 → " + name.value()); }, effect_deps);

    // ① 表单 + 计数（状态驱动重组）
    (void)card(c, {.gap = 10.0f, .padding = 16.0f, .key = "form"}, [&] {
      (void)heading(c, "① 状态驱动：输入即回显", 3);
      (void)input(c, name.value(),
                  [this](std::string next) { name.set(std::move(next)); },
                  {.id = "decl-name", .key = "name-input"});
      (void)text(c, [&] { return "你好，" + name.value() + "！（改上面输入框，这行自己变）"; },
                 {.id = "decl-greeting", .key = "greeting"});
      (void)row(c, {.gap = 8.0f}, [&] {
        (void)button(c, "点击 +1", [this] { clicks.set(clicks.value() + 1); },
                     {.id = "decl-inc", .key = "inc"});
        (void)button(c, "重置", [this] { clicks.set(0); }, {.id = "decl-reset", .key = "reset"});
        (void)text(c, [&] { return "计数 " + std::to_string(clicks.value()); },
                   {.id = "decl-clicks", .key = "clicks"});
      });
    });

    // ② 列表：key 对齐复用 + 增删
    (void)card(c, {.gap = 10.0f, .padding = 16.0f, .key = "list"}, [&] {
      (void)heading(c, "② 列表：key 对齐复用", 3);
      (void)row(c, {.gap = 8.0f}, [&] {
        (void)input(c, draft.value(), [this](std::string next) { draft.set(std::move(next)); },
                    {.id = "decl-draft", .key = "draft"});
        (void)button(c, "添加", [this] { add_item(); }, {.id = "decl-add", .key = "add"});
        (void)button(c, "清空", [this] { todos.set({}); }, {.id = "decl-clear", .key = "clear"});
      });
      const auto items = todos.value();
      if (items.empty()) {
        (void)text(c, [] { return std::string("（空列表）"); }, {.key = "empty"});
      }
      for (const auto& item : items) {
        (void)row(c, {.gap = 8.0f, .key = item.key}, [&, key = item.key] {
          (void)checkbox(c, item.text, item.done,
                         [this, key](bool next) { set_done(key, next); },
                         {.key = key + "-box"});
          (void)button(c, "×", [this, key] { remove_item(key); }, {.key = key + "-del"});
        });
      }
    });

    // ③ 异步 resource：工作线程算，结果回主线程写状态
    (void)card(c, {.gap = 10.0f, .padding = 16.0f, .key = "async"}, [&] {
      (void)heading(c, "③ 异步资源：工作线程上算", 3);
      (void)input(c, query.value(), [this](std::string next) { query.set(std::move(next)); },
                  {.id = "decl-query", .key = "query"});
      const auto& data = resource<std::string>(c, [](const std::string& input,
                                                     AsyncCancel cancel) -> std::string {
          // 模拟一个不快的计算（改输入会翻旧代的牌——旧任务提前退出）
          for (int step = 0; step < 20; ++step) {
            if (cancel.is_cancelled()) return "（已取消）";
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
          }
          return "「" + input + "」长度 = " + std::to_string(input.size());
        }, query.value());
      const auto state = data.value();
      const std::string line = state.status == AsyncStatus::Pending ? std::string("计算中…")
                               : state.status == AsyncStatus::Error ? "出错：" + state.error
                                                                    : state.value;
      (void)text(c, [line] { return line; }, {.id = "decl-async", .key = "async-result"});
    });

    // ④ 条件内容：关掉 = 本帧不声明 = 框架裁剪掉（不是 hidden）
    (void)card(c, {.gap = 10.0f, .padding = 16.0f, .key = "cond"}, [&] {
      (void)heading(c, "④ 条件内容：不声明即移除", 3);
      (void)checkbox(c, "显示统计卡", show_stats.value(),
                     [this](bool next) { show_stats.set(next); }, {.key = "toggle-stats"});
      if (show_stats.value()) {
        (void)card(c, {.gap = 6.0f, .padding = 12.0f, .key = "stats"}, [&] {
          (void)text(c, [&] { return "待办 " + std::to_string(todos.value().size()) + " 项"; });
          (void)text(c, [&] { return "点击 " + std::to_string(clicks.value()) + " 次"; });
        });
      }
    });

    // ⑤ 状态系统的高层原语：memo（依赖未变不重算）/ effect（依赖变化跑一次）/
    //    ref（跨重组稳定、不触发重组）。三种在同一份 build 里共存，槽位按调用点对齐。
    (void)card(c, {.gap = 10.0f, .padding = 16.0f, .key = "hooks"}, [&] {
      (void)heading(c, "⑤ memo / effect / ref", 3);
      (void)input(c, filter.value(), [this](std::string next) { filter.set(std::move(next)); },
                  {.id = "decl-filter", .key = "filter"});
      (void)text(c,
                 [&] {
                   return "memo 过滤出 " + std::to_string(visible.size()) + " / " +
                          std::to_string(todos.value().size()) + " 项（每帧 " +
                          std::to_string(builds) + " 次 build）";
                 },
                 {.id = "decl-memo", .key = "memo-line"});
      (void)text(c, [&] { return "effect：" + effect_log.value(); },
                 {.id = "decl-effect", .key = "effect-line"});
    });
  }

 private:
  void add_item() {
    std::string text = draft.value();
    if (text.empty()) return;
    auto list = todos.value();
    list.push_back(TodoRow{std::to_string(next_key_++), std::move(text), false});
    todos.set(std::move(list));
    draft.set({});
  }

  void set_done(const std::string& key, bool done) {
    auto list = todos.value();
    for (auto& item : list) {
      if (item.key == key) item.done = done;
    }
    todos.set(std::move(list));
  }

  void remove_item(const std::string& key) {
    auto list = todos.value();
    std::erase_if(list, [&key](const TodoRow& item) { return item.key == key; });
    todos.set(std::move(list));
  }

  int next_key_{100};
};

// ————————————————————————————————————————————————————————————————————————————
// 动效页（CSS 式动画）
// ————————————————————————————————————————————————————————————————————————————

/// 演示块：一块带标题的色卡，可起播预设动画。
[[nodiscard]] auto make_motion_tile(std::string_view id, std::string_view label,
                                    std::string_view preset, st::math::Color color)
    -> std::unique_ptr<Element> {
  auto tile = std::make_unique<Panel>(FlexDirection::Column);
  tile->set_id(std::string(id));
  tile->style().width = 132.0f;
  // ⚠ **高度必须显式给**：入场动画里的上移/缩放会让元素在绘制期“挪位置”，
  // 而布局仍是静态的——给一个稳定尺寸，动画做完后周围不应该重排。
  tile->style().height = 84.0f;
  tile->style().background = color;
  tile->style().radius = 10.0f;
  tile->style().align_items = Align::Center;
  tile->style().justify = Justify::Center;
  auto caption = std::make_unique<Text>(std::string(label));
  caption->set_text_color(st::math::Color{255, 255, 255});
  caption->set_weight(FontWeight::SemiBold);
  tile->add_child(std::move(caption));
  if (!preset.empty()) (void)tile->set_preset_animation(preset);
  return tile;
}

[[nodiscard]] auto build_motion(const PageHooks& hooks) -> std::unique_ptr<Element> {
  auto page = make_page("motion", "动效",
                        "CSS 式动画：过渡（transition）+ 关键帧（@keyframes）。"
                        "时长/缓动/循环/方向/填充模式都与 CSS 同语义。");

  // —— ① 入场动画（最常用的一类）——
  {
    auto card = make_card("motion-entrance", "入场动画（预设）");
    auto note = std::make_unique<Text>(
        "批量入场用 delay 做出依次出现的节奏（stagger）——每块晚 80ms。");
    note->set_tone(Tone::Muted);
    note->set_font_size(13.0f);
    card->add_child(std::move(note));
    auto row = make_row(12.0f, true);
    const auto palette = std::array<st::math::Color, 6>{
        st::math::Color::rgb(0x3B, 0x5B, 0xDB), st::math::Color::rgb(0x0E, 0x93, 0x8A),
        st::math::Color::rgb(0xC0, 0x5C, 0x1E), st::math::Color::rgb(0x7C, 0x3A, 0xED),
        st::math::Color::rgb(0x1F, 0x8A, 0x4C), st::math::Color::rgb(0xB9, 0x1C, 0x4A)};
    const auto presets = std::array<std::string_view, 6>{
        "fadeInUp", "modalIn", "slideInLeft", "slideInRight", "fadeIn", "pulse"};
    for (std::size_t index = 0; index < presets.size(); ++index) {
      auto tile = make_motion_tile(std::format("motion-tile-{}", index), presets[index],
                                   presets[index], palette[index]);
      tile->set_animation_delay(static_cast<double>(index) * 0.08);
      row->add_child(std::move(tile));
    }
    card->add_child(std::move(row));
    page->add_child(std::move(card));
  }

  // —— ② 交互过渡（transition）：值变了就补间 ——
  {
    auto card = make_card("motion-transition", "过渡（值变化时补间）");
    auto note = std::make_unique<Text>(
        "点按钮改色——有 transition 时是滑过去，没有时是瞬变。");
    note->set_tone(Tone::Muted);
    note->set_font_size(13.0f);
    card->add_child(std::move(note));
    auto row = make_row(12.0f);
    auto swatch = std::make_unique<Panel>();
    swatch->set_id("motion-swatch");
    swatch->style().width = 120.0f;
    swatch->style().height = 56.0f;
    swatch->style().radius = 12.0f;
    swatch->style().background = st::math::Color::rgb(0x3B, 0x5B, 0xDB);
    st::ui::anim::Transition transition{};
    transition.duration = 0.35;
    transition.easing = st::ui::anim::Easing::ease_in_out();
    // 空 `properties` = `transition: all`（与 CSS 同义）。
    swatch->set_transition(transition);
    Panel* swatch_ptr = swatch.get();
    row->add_child(std::move(swatch));
    auto next = std::make_unique<Button>("换个颜色");
    next->set_id("motion-next-color");
    // 轮换游标用 `shared_ptr` 捕获（不用函数内 `static`：那是**进程级可变状态**，
    // 同页开两个实例会互相推着走，且 CONVENTIONS §2 R11 / lint L8 明令禁止）。
    auto cursor = std::make_shared<std::size_t>(0);
    next->on_click = [swatch_ptr, cursor, hooks] {
      static constexpr std::array<st::math::Color, 4> kColors{
          st::math::Color::rgb(0x3B, 0x5B, 0xDB), st::math::Color::rgb(0x0E, 0x93, 0x8A),
          st::math::Color::rgb(0x7C, 0x3A, 0xED), st::math::Color::rgb(0xC0, 0x5C, 0x1E)};
      *cursor = (*cursor + 1) % kColors.size();
      swatch_ptr->style().background = kColors[*cursor];
      // **必须标脏**：过渡从“值真变了”那一刻起算，而不标脏的帧可能走
      // 「空帧」分支（根本不进 `paint`）。交互路径上框架会自己标脏，
      // 但这里直接改 `style()`，所以要自己补。
      swatch_ptr->mark_dirty();
      hooks.set_status("背景色变了——若有 transition，它是滑过去的");
    };
    row->add_child(std::move(next));
    card->add_child(std::move(row));
    page->add_child(std::move(card));
  }

  // —— ③ 重播（控制通道与手动点按共用同一入口）——
  {
    auto card = make_card("motion-control", "重播");
    auto note = std::make_unique<Text>(
        "动画用 invoke_action(\"animate\", 预设名) 起播——它是动作不是属性："
        "重复设同一个属性名会反复重播（声明式每帧下发就成死循环）。");
    note->set_tone(Tone::Muted);
    note->set_font_size(13.0f);
    card->add_child(std::move(note));
    auto row = make_row(12.0f);
    auto replay = std::make_unique<Button>("重播 fadeInUp");
    replay->set_id("motion-replay");
    replay->on_click = [hooks] {
      hooks.set_status("控制通道等价写法：invoke animate fadeInUp @#motion-tile-0");
    };
    row->add_child(std::move(replay));
    card->add_child(std::move(row));
    page->add_child(std::move(card));
  }

  return page;
}

}  // namespace

// 工厂在 `gallery` 命名空间（与 pages.hpp 的声明对应）——组件定义在匿名空间无妨：
// 返回类型是基类指针，定义与使用都在本翻译单元内。
[[nodiscard]] auto make_declarative_component() -> std::shared_ptr<st::ui::dsl::Component> {
  return std::make_shared<DeclarativePage>();
}

auto page_specs() -> const std::array<PageSpec, kPageCount>& { return kPages; }

auto build_page(std::size_t index, const PageHooks& hooks) -> std::unique_ptr<Element> {
  // 按**页 id** 分派而不是按数字：页序会随重构变动，而 id 是自动化契约。
  // 数字分派的旧写法在插页时静默错位（第 3 页的内容跑到第 4 页，测试按 nav-id
  // 点击时看到的是另一页）——这类错“程序不报错、只是到处不对”。
  const std::string_view id = index < kPageCount ? kPages[index].id : std::string_view{};
  if (id == "overview") return build_overview(hooks);
  if (id == "components") return build_components(hooks);
  if (id == "properties") return gallery::build_properties_page(hooks);
  if (id == "audit") return gallery::build_audit_page(hooks);
  if (id == "motion") return build_motion(hooks);
  if (id == "data") return build_data(hooks);
  // 声明式页：页壳（标题/说明卡）手搭，内容区交给声明式子树（应用侧 mount_into 挂）——
  // 两者边界清楚：页面模块管「页里有什么」，应用管「声明式宿主接在哪」。
  if (id == "declarative") return build_declarative_shell(hooks);
  if (id == "control") return build_control(hooks);
  if (id == "native-host") return gallery::build_native_host_page(hooks.native_host_source);
  if (id == "webview") return gallery::build_webview_page();
  if (id == "capabilities") return gallery::build_capabilities_page(hooks);
  return build_about(hooks);
}

}  // namespace gallery
