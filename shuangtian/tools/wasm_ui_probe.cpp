/// 霜天 UI 层在 wasm 里的端到端探针：**在 wasm 里建一棵真实的 `UiRoot` 组件树、用真字体渲染成 PNG**。
///
/// ## 它证明什么（比 `wasm_draw_probe` 更进一步）
///
/// | 探针 | 用到的东西 |
/// |---|---|
/// | `wasm_draw_probe` | `raster::Canvas` 原语（fill_rect / 渐变 / 圆） |
/// | **本探针** | `ui::UiRoot` + `ui::Button`/`ui::Text`/`ui::Divider`（真组件） + `ui::Theme` + 布局引擎 + `text::TextRenderer` + 嵌字体 |
///
/// `UiRoot::layout()` → `UiRoot::paint(canvas)` 这条**与窗口模式完全同一条路径**的渲染链，
/// 在 wasm 里跑通：主题解析 → 元素样式 → measure/arrange → 绘制 → 字形栅格化 → PNG。
///
/// ## 字体从哪来（wasm 里没有系统字体）
///
/// 用**编译期嵌入**的 Inter（`assets/fonts/Inter-Regular.ttf`，与桌面端同一个文件）：
/// `b::embed<"…">()` 的字节 → `FontFace::from_bytes` → `FontStack` → `TextRenderer`。
/// 于是 wasm 里的文字排版与桌面端**同一套整形/栅格化代码、同一份字体**。
/// （汉字仍缺——CJK 不内置，wasm 侧暂时也没有系统回退链；拉丁文本正常。）
///
/// 跑法：st build wasm_ui_probe --toolchain=wasm && st run wasm_ui_probe --toolchain=wasm out.png

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "battery/embed.hpp"
#include "st/codec/png.hpp"
#include "st/core/string.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/panel/panel.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/style/styling.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/text/text_port.hpp"

namespace {

constexpr int kWidth = 520;
constexpr int kHeight = 320;

/// 用 `text::TextRenderer` 驱动的 UI 文本端口（wasm 内自备一份，避免拉进整个 app 层）。
///
/// 与 `st::app::RendererTextPort` 是同一接口的另一份实现——桌面端那份在 `src/app/`，
/// 而 app 层在本探针范围内（要拉 shell/board/控制通道）。探针只需要「量 + 画」。
class WasmTextPort final : public st::ui::TextPort {
 public:
  explicit WasmTextPort(const st::text::TextRenderer& renderer) : renderer_(renderer) {}

  [[nodiscard]] auto measure(std::string_view utf8, float size) const -> st::math::Size override {
    return renderer_.measure(utf8, size);
  }
  [[nodiscard]] auto measure_width(std::string_view utf8, float size,
                                   st::text::FontRole role) const -> float override {
    return renderer_.measure_width(utf8, size, role);
  }
  [[nodiscard]] auto line_height(float size) const -> float override {
    return renderer_.line_height(size);
  }
  [[nodiscard]] auto ascent(float size) const -> float override {
    return renderer_.ascent(size);
  }
  [[nodiscard]] auto descent(float size) const -> float override {
    const float height = renderer_.line_height(size);
    const float top = renderer_.ascent(size);
    return height > top ? height - top : 0.0f;
  }
  [[nodiscard]] auto shaped_ascent(std::string_view utf8, float size,
                                   st::text::FontRole role) const -> float override {
    return renderer_.shaped_ascent(utf8, size, role);
  }
  [[nodiscard]] auto ink_metrics(std::string_view utf8, float size,
                                 st::text::FontRole role) const
      -> std::optional<InkMetrics> override {
    const auto ink = renderer_.ink_metrics(utf8, size, role);
    if (!ink) return std::nullopt;
    return InkMetrics{ink->above, ink->below};
  }
  [[nodiscard]] auto has_real_bold() const -> bool override {
    return renderer_.stack().has_bold();
  }
  void draw(st::raster::Surface& canvas, std::string_view utf8, st::math::Point origin, float size,
            st::math::Color color, st::text::FontRole role, float embolden, bool bold,
            st::ui::TextDrawOptions options) const override {
    renderer_.draw(canvas, utf8, origin, size, color, role, embolden, bold,
                   options.pixel_snap == st::ui::TextDrawOptions::PixelSnap::On
                       ? st::text::TextRenderer::PixelSnap::On
                       : st::text::TextRenderer::PixelSnap::Off);
  }
  [[nodiscard]] auto ellipsize(std::string_view utf8, float size, float max_width) const
      -> std::string override {
    return renderer_.ellipsize(utf8, size, max_width);
  }
  [[nodiscard]] auto ellipsize_middle(std::string_view utf8, float size, float max_width) const
      -> std::string override {
    return renderer_.ellipsize_middle(utf8, size, max_width);
  }
  [[nodiscard]] auto wrap(std::string_view utf8, float size, float max_width) const
      -> std::vector<std::string_view> override {
    return renderer_.wrap(utf8, size, max_width);
  }
  [[nodiscard]] auto wrap_limited(std::string_view utf8, float size, float max_width,
                                  std::size_t max_lines) const -> std::vector<std::string> override {
    // 与 `st::app::RendererTextPort::wrap_limited` 同语义（桌面端那份在 src/app）。
    std::vector<std::string> lines;
    for (const auto& line : renderer_.wrap(utf8, size, max_width)) lines.emplace_back(line);
    if (lines.size() <= max_lines) return lines;
    lines.resize(max_lines);
    lines.back() = renderer_.ellipsize(lines.back(), size, max_width);
    return lines;
  }

 private:
  const st::text::TextRenderer& renderer_;
};

}  // namespace

auto main() -> int {
  // ① 嵌入的 Inter → FontFace → FontStack → TextRenderer
  const auto regular = b::embed<"assets/fonts/Inter-Regular.ttf">();
  auto regular_face = st::text::FontFace::from_bytes(
      // 走 st::to_bytes（st/core/string.hpp）这个单点封装：embed 的字节元素是 char，
      // 字体层要 uint8_t——span 没有跨元素类型转换，to_bytes 内部用 bit_cast 完成标注。
      st::to_bytes(std::string_view(regular.data(), regular.length())), "Inter-Regular");
  if (!regular_face) {
    std::fprintf(stderr, "wasm_ui_probe: 字体解析失败：%s\n",
                 regular_face.error().message.c_str());
    return 5;
  }
  std::vector<st::text::FontFace> faces;
  faces.push_back(std::move(*regular_face));
  st::text::FontStack stack(std::move(faces), {}, {});
  st::text::TextRenderer renderer(stack, 1.0f);
  WasmTextPort port(renderer);

  // ② 一棵小树：标题 + 两个按钮 + 分隔线（全部真组件）
  st::ui::Theme theme = st::ui::Theme::dark();
  st::ui::UiRoot root;
  root.set_theme(theme);
  root.set_text_port(&port);
  root.set_viewport(st::math::Size{static_cast<float>(kWidth), static_cast<float>(kHeight)});

  auto column = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  column->style().gap = 14.0f;
  column->style().padding = st::math::Insets::all(22.0f);

  auto title = std::make_unique<st::ui::Text>("Shuangtian UI in WebAssembly");
  title->set_scale(st::ui::Text::Scale::Xl);
  title->set_tone(st::ui::Tone::Primary);
  column->add_child(std::move(title));

  auto subtitle = std::make_unique<st::ui::Text>("UiRoot + layout + paint + TextRenderer + embedded Inter");
  subtitle->set_scale(st::ui::Text::Scale::Sm);
  subtitle->set_tone(st::ui::Tone::Muted);
  column->add_child(std::move(subtitle));

  auto primary = std::make_unique<st::ui::Button>("Primary Action");
  primary->set_variant(st::ui::Variant::Primary);
  column->add_child(std::move(primary));

  auto ghost = std::make_unique<st::ui::Button>("Ghost Action");
  ghost->set_variant(st::ui::Variant::Ghost);
  column->add_child(std::move(ghost));

  column->add_child(std::make_unique<st::ui::Divider>());

  auto danger = std::make_unique<st::ui::Button>("Danger Action");
  danger->set_variant(st::ui::Variant::Danger);
  column->add_child(std::move(danger));

  root.set_content(std::move(column));

  // ③ 渲染
  st::raster::Canvas canvas(kWidth, kHeight, 1.0f);
  canvas.clear(st::math::Color{20, 22, 27, 255});
  root.layout(true);
  root.paint(canvas);

  const std::vector<std::uint8_t> rgba = canvas.to_rgba8();
  if (rgba.size() != static_cast<std::size_t>(kWidth) * kHeight * 4U) {
    std::fprintf(stderr, "wasm_ui_probe: 像素缓冲长度不对 (%zu)\n", rgba.size());
    return 2;
  }
  st::codec::PngImage image{};
  image.width = kWidth;
  image.height = kHeight;
  image.rgba = rgba;
  auto encoded = st::codec::png_encode(image, 6);
  if (!encoded) {
    std::fprintf(stderr, "wasm_ui_probe: PNG 编码失败\n");
    return 3;
  }
  const std::size_t written = std::fwrite(encoded->data(), 1, encoded->size(), stdout);
  std::fflush(stdout);
  if (written != encoded->size()) {
    std::fprintf(stderr, "wasm_ui_probe: 写出不完整 (%zu/%zu)\n", written, encoded->size());
    return 4;
  }
  std::fprintf(stderr, "wasm_ui_probe: ok %zu bytes\n", encoded->size());
  return 0;
}
