/// 霜天 UI 的 **reactor 形态**（浏览器可加载）：把 `UiRoot` 组件树 + 事件派发暴露成 C ABI。
///
/// ## 与 `wasm_ui_probe` 的关系
///
/// | | `wasm_ui_probe`（command） | **本文件**（reactor） |
/// |---|---|---|
/// | 入口 | `_start`（main） | 无 `_start`；导出 `st_ui_*` |
/// | 谁来跑 | Node WASI（出 PNG 到 stdout） | 浏览器 `<canvas>`（`putImageData`） |
/// | 交互 | 无（一次性渲染） | **有**：`st_ui_pointer_move/down/up` → `UiRoot::dispatch` → `Button::on_click` |
///
/// 两者共用同一套渲染链（`UiRoot::layout` / `paint` / `TextRenderer` / 嵌 Inter 字体），
/// 所以 §4.3 的像素结果对这里同样成立。
///
/// ## 为什么事件桥值得单独做
///
/// wasm_draw_abi 只是"wasm 画一张图"。有了 `st_ui_pointer_*` →
/// `UiRoot::dispatch(Event)` → 组件自己的 `on_event` → `Button::on_click`，
/// 才叫**真正的霜天界面跑在浏览器里**：命中测试、hover、按下、释放、点击回调
/// 全部走的是桌面端同一份 `UiRoot`/`Element` 代码。
///
/// ## 状态（模块内静态）
///
/// reactor 没有 main，状态只能在模块里：`UiState{ root, canvas, rgba, png, clicks }`。
/// wasm 单线程，不需要锁。`clicks` 是给 JS 侧读的**回执**——它证明事件真的走完了整条链。
///
/// 跑法：见 `tools/wasm_ui_demo.html`。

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
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/panel/panel.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/style/styling.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/text/text_port.hpp"

namespace {

constexpr int kDefaultWidth = 520;
constexpr int kDefaultHeight = 320;

/// 用 `text::TextRenderer` 驱动的文本端口（与 `tools/wasm_ui_probe.cpp` 里那份同源；
/// 探针与 ABI 各自独立成文件 —— 不共享头，避免为 30 行代码再造一个内部头）。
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
  [[nodiscard]] auto ascent(float size) const -> float override { return renderer_.ascent(size); }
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

/// 模块内状态（reactor 无 main，只能静态；wasm 单线程不构成竞争）。
struct UiState {
  std::unique_ptr<st::text::FontStack> stack{};
  std::unique_ptr<st::text::TextRenderer> renderer{};
  std::unique_ptr<WasmTextPort> port{};
  std::unique_ptr<st::ui::UiRoot> root{};
  std::unique_ptr<st::raster::Canvas> canvas{};
  std::vector<std::uint8_t> rgba{};
  std::vector<std::uint8_t> png{};
  int width{0};
  int height{0};
  /// 点击回调**真的被组件调到**了几次（给 JS 读的回执）。
  int clicks{0};
  /// 当前 hover 命中的元素 id（诊断用；空 = 无）。
  std::string hovered{};
};

UiState& state() {
  // L8 豁免理由：reactor wasm 模块没有 main/调用方上下文可传状态（C ABI 只有裸参数），
  // 导出函数之间要共享「上一帧」只能靠模块内静态。wasm 单线程，不构成竞争。
  static UiState instance;  // lint-allow: L8 reactor 模块无上下文可传，导出函数间共享帧状态
  return instance;
}

/// 建树 + 布局 + 画一帧，结果放 `rgba`。
void render_frame(UiState& s) {
  if (s.root == nullptr || s.canvas == nullptr) return;
  s.root->layout(false);
  s.canvas->clear(st::math::Color{20, 22, 27, 255});
  s.root->paint(*s.canvas);
  s.rgba = s.canvas->to_rgba8();
  s.png.clear();
}

/// 建一棵演示树（与 wasm_ui_probe 同一份结构，多了一个可点的按钮与点击计数）。
void build_tree(UiState& s) {
  st::ui::Theme theme = st::ui::Theme::dark();
  s.root = std::make_unique<st::ui::UiRoot>();
  s.root->set_theme(theme);
  s.root->set_text_port(s.port.get());
  s.root->set_viewport(
      st::math::Size{static_cast<float>(s.width), static_cast<float>(s.height)});

  auto column = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  column->style().gap = 14.0f;
  column->style().padding = st::math::Insets::all(22.0f);

  auto title = std::make_unique<st::ui::Text>("Shuangtian UI in WebAssembly");
  title->set_id("title");
  title->set_scale(st::ui::Text::Scale::Xl);
  title->set_tone(st::ui::Tone::Primary);
  column->add_child(std::move(title));

  auto subtitle =
      std::make_unique<st::ui::Text>("UiRoot + layout + paint + events (click the button)");
  subtitle->set_scale(st::ui::Text::Scale::Sm);
  subtitle->set_tone(st::ui::Tone::Muted);
  column->add_child(std::move(subtitle));

  auto primary = std::make_unique<st::ui::Button>("Primary Action");
  primary->set_id("primary");
  primary->set_variant(st::ui::Variant::Primary);
  st::ui::Button* primary_ptr = primary.get();
  primary->on_click = [&s, primary_ptr]() {
    ++s.clicks;
    // 点击后改文案：证明回调真的跑在 wasm 里（JS 侧也能从 st_ui_clicks 读到）
    primary_ptr->set_label("Clicked " + std::to_string(s.clicks));
  };
  column->add_child(std::move(primary));

  auto ghost = std::make_unique<st::ui::Button>("Ghost Action");
  ghost->set_id("ghost");
  ghost->set_variant(st::ui::Variant::Ghost);
  column->add_child(std::move(ghost));

  auto danger = std::make_unique<st::ui::Button>("Danger Action");
  danger->set_id("danger");
  danger->set_variant(st::ui::Variant::Danger);
  column->add_child(std::move(danger));

  s.root->set_content(std::move(column));
  render_frame(s);
}

/// 把事件一次派发 + 重画。
void send_event(UiState& s, st::ui::EventKind kind, float x, float y) {
  if (s.root == nullptr) return;
  st::ui::Event event{};
  event.kind = kind;
  event.position = st::math::Point{x, y};
  (void)s.root->dispatch(event);
  if (kind == st::ui::EventKind::MouseMove) {
    // 命中测试是公开接口：记一笔 hover 到的元素 id（诊断用）。
    if (const st::ui::Element* hit = s.root->hit_test(st::math::Point{x, y}); hit != nullptr) {
      s.hovered = hit->id();
    } else {
      s.hovered.clear();
    }
  }
  render_frame(s);
}

}  // namespace

extern "C" {

/// 初始化：建字体栈 + 文本端口 + 组件树 + 画第一帧。返回 RGBA 缓冲地址（0 失败）。
__attribute__((export_name("st_ui_init"))) std::uint32_t st_ui_init(int width, int height) {
  UiState& s = state();
  s.width = width > 0 ? width : kDefaultWidth;
  s.height = height > 0 ? height : kDefaultHeight;
  s.clicks = 0;

  const auto regular = b::embed<"assets/fonts/Inter-Regular.ttf">();
  auto regular_face = st::text::FontFace::from_bytes(
      // 走 st::to_bytes（st/core/string.hpp）这个单点封装：embed 的字节元素是 char，
      // 字体层要 uint8_t——span 没有跨元素类型转换，to_bytes 内部用 bit_cast 完成标注。
      st::to_bytes(std::string_view(regular.data(), regular.length())), "Inter-Regular");
  if (!regular_face) {
    std::fprintf(stderr, "st_ui_init: 字体解析失败：%s\n", regular_face.error().message.c_str());
    return 0;
  }
  std::vector<st::text::FontFace> faces;
  faces.push_back(std::move(*regular_face));
  s.stack = std::make_unique<st::text::FontStack>(std::move(faces), std::vector<st::text::FontFace>{},
                                                  std::vector<st::text::FontFace>{});
  s.renderer = std::make_unique<st::text::TextRenderer>(*s.stack, 1.0f);
  s.port = std::make_unique<WasmTextPort>(*s.renderer);
  s.canvas = std::make_unique<st::raster::Canvas>(s.width, s.height, 1.0f);
  build_tree(s);
  if (s.rgba.empty()) return 0;
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.rgba.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

__attribute__((export_name("st_ui_width"))) int st_ui_width() { return state().width; }
__attribute__((export_name("st_ui_height"))) int st_ui_height() { return state().height; }
__attribute__((export_name("st_ui_clicks"))) int st_ui_clicks() { return state().clicks; }

/// 当前 hover 命中的元素 id —— 地址/长度两个导出（C ABI 只能回 i32；
/// JS 侧 `new TextDecoder().decode(new Uint8Array(memory.buffer, ptr, len))`）。
__attribute__((export_name("st_ui_hovered_ptr"))) std::uint32_t st_ui_hovered_ptr() {
  const std::string& hovered = state().hovered;
  if (hovered.empty()) return 0;
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(hovered.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

__attribute__((export_name("st_ui_hovered_len"))) std::uint32_t st_ui_hovered_len() {
  return static_cast<std::uint32_t>(state().hovered.size());
}

/// 指针移动（逻辑坐标）。返回新一帧的 RGBA 地址（0 = 尚未初始化）。
__attribute__((export_name("st_ui_pointer_move"))) std::uint32_t st_ui_pointer_move(float x,
                                                                                  float y) {
  UiState& s = state();
  if (s.root == nullptr) return 0;
  send_event(s, st::ui::EventKind::MouseMove, x, y);
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.rgba.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

/// 指针按下（逻辑坐标）。
__attribute__((export_name("st_ui_pointer_down"))) std::uint32_t st_ui_pointer_down(float x,
                                                                                  float y) {
  UiState& s = state();
  if (s.root == nullptr) return 0;
  send_event(s, st::ui::EventKind::MouseDown, x, y);
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.rgba.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

/// 指针释放（逻辑坐标）——与 Win32 后端同一口径：先 `MouseUp`，再补一条 `Click`
///（`UiRoot` 的 Click 分支才走 `activate()` → `Button::on_click`；只发 MouseUp 不会激活）。
__attribute__((export_name("st_ui_pointer_up"))) std::uint32_t st_ui_pointer_up(float x,
                                                                                float y) {
  UiState& s = state();
  if (s.root == nullptr) return 0;
  send_event(s, st::ui::EventKind::MouseUp, x, y);
  send_event(s, st::ui::EventKind::Click, x, y);
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.rgba.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

/// 上一帧编码成 PNG，返回地址（随后 `st_ui_png_len` 取长度）。
__attribute__((export_name("st_ui_encode_png"))) std::uint32_t st_ui_encode_png(int level) {
  UiState& s = state();
  if (s.rgba.empty() || s.width <= 0 || s.height <= 0) return 0;
  st::codec::PngImage image{};
  image.width = s.width;
  image.height = s.height;
  image.rgba = s.rgba;
  const int use_level = level > 0 && level <= 9 ? level : 6;
  auto encoded = st::codec::png_encode(image, use_level);
  if (!encoded) {
    s.png.clear();
    return 0;
  }
  s.png = std::move(*encoded);
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.png.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

__attribute__((export_name("st_ui_png_len"))) std::uint32_t st_ui_png_len() {
  return static_cast<std::uint32_t>(state().png.size());
}

}  // extern "C"
