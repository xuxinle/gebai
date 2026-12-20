/// `Toast` 的实现（从 `overlay.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/toast.hpp"

#include <algorithm>
#include <format>
#include <span>
#include <utility>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::draw_line;
using components_internal::fill_round_rect;
using components_internal::paint_raised_surface;
using components_internal::text_port_of;
using components_internal::tone_from_name;

// —— Toast ——

Toast::Toast(std::string message, Tone tone) : message_(std::move(message)), tone_(tone) {
  style_.background = math::Color{0, 0, 0, 0};
}

auto Toast::make(std::string message, Tone tone) -> std::unique_ptr<Toast> {
  return std::make_unique<Toast>(std::move(message), tone);
}

void Toast::set_message(std::string message) {
  if (message_ == message) return;
  message_ = std::move(message);
  mark_layout_dirty();
}

void Toast::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
}

void Toast::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};  // 卡片底自绘（见 fill_round_rect 说明）
  style_.color = theme.colors().text;
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.radius = metrics.radius_md;
  style_.shadow = shadow_md(theme);
  style_.height = kHeight;
  style_.font_size = metrics.font_base;
  style_.text_align = TextAlign::Start;
  style_.padding = math::Insets{kAccentWidth + kPaddingX, 0.0f, kPaddingX, 0.0f};
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：消息文本走 paint_text（读 style_）。
  apply_text_overrides();
}

void Toast::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  float width = port.measure_width(message_, style_.font_size) + style_.padding.horizontal();
  width = std::max(width, kHeight * 2.0f);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, style_.min_width, style_.max_width);

  float height = style_.has_explicit_height() ? style_.height : kHeight;
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Toast::arrange(const RenderContext& context, math::Rect rect) {
  // FillViewport 挂载（分到整视口）：底部居中（习惯的 Toast 位），其余留空不遮内容。
  // 判据：分到的高度远超自身量得高度（Stack 形态分到的高度恰好等于自身）。
  if (measured_.height > 0.0f && rect.height > measured_.height * 2.0f) {
    const float width = std::min(measured_.width, rect.width);
    const float x = rect.x + (rect.width - width) * 0.5f;
    const float y = rect.bottom() - measured_.height - kBottomMargin;
    Element::arrange(context, math::Rect{x, y, width, measured_.height});
    return;
  }
  // 居中：UiRoot 对叠加层的默认排布是顶部左对齐，轻提示习惯上水平居中。
  // 宽度用自己量得的（rect 宽可能被拉满可用宽），保持胶囊尺寸后居中。
  const float width = std::min(measured_.width, rect.width);
  const float x = rect.x + (rect.width - width) * 0.5f;
  Element::arrange(context, math::Rect{x, rect.y, width, rect.height});
}

void Toast::paint_impl(const RenderContext& context, raster::Surface& canvas) const {
  // —— 自动消失推演（先于一切绘制：连阴影都不落盘） ——
  // 不额外起线程/定时器：到期时刻由帧时间轴（context.time_seconds）推演，
  // 到期即置位并调 on_dismiss（宿主负责在下一帧前经 overlay_remove 摘除；
  // 与 Select::flush_dismiss 同一套"延迟摘除"约定：绘制路径不能在 UiRoot 遍历 overlays 时改动容器）。
  // 放在 paint_content 里做不到"什么都不画"——基类 Element::paint 会先画盒子（阴影），
  // 到期那帧就会残留一块阴影。
  if (auto_dismiss_ms_ > 0.0 && !expired_) {
    const double now = context.time_seconds;
    if (dismiss_at_ < 0.0) {
      dismiss_at_ = now + auto_dismiss_ms_ / 1000.0;  // 首次绘制起算
      request_wake_at(dismiss_at_);
    } else if (now >= dismiss_at_) {
      expired_ = true;
      record_damage();  // 摘除后需要一帧把旧内容抹掉（mark_dirty 非 const；绘制路径用损坏区上报）
      if (on_dismiss) on_dismiss();
      return;  // 到期：整组件不绘制（含阴影）
    } else {
      // **倒计时走定时唤醒**（2026-10-29 改）：Toast 的自动消失是"到点一次性事件"，
      // 却原先每帧 `request_animation()` 续帧——一个挂 4 秒的 Toast 就把帧循环
      // 拉满 4 秒（60fps 空转重绘静止画面）。现在登记到期点，到点才拉一帧。
      request_wake_at(dismiss_at_);
    }
  }
  // ⚠ 与 Tooltip 同源的错误：这里必须是 `Element::paint_impl`，不是 `Element::paint`
  //（后者会虚派发回本函数 → 无限递归爆栈；见 `feedback.cpp` Tooltip 同名修复）。
  Element::paint_impl(context, canvas);
}

void Toast::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Metrics& metrics = context.theme.metrics();
  // 卡片底（自绘，见 fill_round_rect 说明）+ 左侧 4px 色条（左侧圆角随卡片）。
  fill_round_rect(canvas, bounds_, metrics.radius_md, context.theme.colors().surface);
  const math::Rect bar{bounds_.x, bounds_.y, kAccentWidth, bounds_.height};
  fill_round_rect(canvas, bar, metrics.radius_md, 0.0f, 0.0f, metrics.radius_md,
                  raster::Paint::solid(tone_color(context.theme, tone_)));
  paint_text(context, canvas, message_, content_box());
}

void Toast::set_auto_dismiss_ms(double milliseconds) noexcept {
  if (milliseconds < 0.0) milliseconds = 0.0;
  if (milliseconds == auto_dismiss_ms_) return;
  auto_dismiss_ms_ = milliseconds;
  dismiss_at_ = -1.0;  // 重置起算：下一次绘制重新起表
  expired_ = false;
  mark_dirty();
}

auto Toast::remaining_ms() const noexcept -> double {
  // 只读推算：无"当前时间"输入，返回配置上限；精确剩余看 expired()/绘制时刻。
  if (auto_dismiss_ms_ <= 0.0 || expired_ || dismiss_at_ < 0.0) return 0.0;
  return auto_dismiss_ms_;
}

auto Toast::semantics_value() const -> std::string { return std::string(tone_name(tone_)); }

auto Toast::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "message" || name == "text" || name == "value") return message_;
  if (name == "tone") return std::string(tone_name(tone_));
  if (name == "auto_dismiss_ms") return std::format("{:.0f}", auto_dismiss_ms_);
  if (name == "expired") return expired_ ? "true" : "false";
  return Element::get_property(name);
}

auto Toast::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "message" || name == "text" || name == "value") {
    set_message(std::string(value));
    return true;
  }
  if (name == "tone") {
    const auto parsed = tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  if (name == "auto_dismiss_ms") {
    const auto parsed = st::parse_f64(value);
    if (!parsed.has_value() || *parsed < 0.0) return false;
    set_auto_dismiss_ms(*parsed);
    return true;
  }
  return Element::set_property(name, value);
}

auto Toast::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"message", "text", "value", "tone", "auto_dismiss_ms", "expired"});
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Toast);
