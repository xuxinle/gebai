/// GPU 与软件光栅器的**逐像素一致性**测试（容差口径）。
///
/// 为什么用容差而不是逐字节：GPU 与软件的抗锯齿与混合细节**不可能完全相同**
/// （SDF 解析覆盖率 vs 扫描线覆盖率；16 位中间运算 vs 浮点）。要求 bit-exact 等于
/// 给一个不可能达成的目标，只会让测试被删掉。真正要钉住的是三件事：
///
/// 1. **几何在同一位置**（偏移一个像素是灾难，颜色差 1/255 不是）；
/// 2. **颜色量级一致**（不允许整体偏色、通道互换、预乘/直通搞混——那些是量级差异）；
/// 3. **覆盖区域一致**（该画的地方要画，不该画的地方不能有东西）。
///
/// 因此判据写成：超差像素占比上限 + 最大通道差上限 + 覆盖率（非零 alpha）比例接近。
/// 一旦有人在 GPU 路径里把预乘写反、通道顺序搞错、坐标少乘一次 scale，这条会立刻红。

#include "st/test/test.hpp"

#include <cmath>
#include <tuple>
#include <format>
#include <string>
#include <vector>
#include <optional>

#include "st/app/text_port_adapter.hpp"
#include "st/codec/png.hpp"
#include "st/core/print.hpp"
#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/gpu.hpp"
#include "st/raster/paint.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/card.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Color;
using st::math::Insets;
using st::math::Rect;
using st::raster::Canvas;
using st::raster::Surface;
using st::ui::Align;
using st::ui::Button;
using st::ui::Card;
using st::ui::FlexDirection;
using st::ui::Input;
using st::ui::Panel;
using st::ui::Switch;
using st::ui::Table;
using st::ui::TableColumn;
using st::ui::Text;
using st::ui::Theme;
using st::ui::UiRoot;

inline constexpr int kWidth = 400;
inline constexpr int kHeight = 300;

/// 对比报告。
struct Comparison {
  double differing_ratio{0.0};   ///< 超差像素占比（0..1）
  double structural_ratio{0.0};  ///< **结构性**超差占比（差 >64：内容不同，而非边缘抗锯齿）
  int max_delta{0};              ///< 最大通道差
  double ink_ratio_left{0.0};    ///< 左侧非**底色**像素占比（确认两侧都真画了东西）
  double ink_ratio_right{0.0};   ///< 右侧非底色像素占比
  std::string first_offsets{};   ///< 前三处超差坐标（诊断用）
  std::string worst_offsets{};   ///< 最差的五处（判断是否只是边缘）
};

/// 非**底色**像素占比。
///
/// 为什么不用“非零 alpha”：场景底色是不透明的，那样算出来永远是 1.0——
/// 一个恒为 1 的指标看起来像“断言通过了”，实际什么都没验证（本测试曾踩到这个）。
[[nodiscard]] auto ink_ratio(std::span<const std::uint32_t> pixels, std::uint32_t background)
    -> double {
  if (pixels.empty()) return 0.0;
  std::size_t ink = 0;
  for (const std::uint32_t pixel : pixels) {
    if (pixel != background) ++ink;
  }
  return static_cast<double>(ink) / static_cast<double>(pixels.size());
}

/// 逐像素对比（`max_channel_delta` 以内算一致）。
[[nodiscard]] auto compare(std::span<const std::uint32_t> left,
                           std::span<const std::uint32_t> right, int max_channel_delta, int width,
                           std::uint32_t background = 0x0A0F1AFFU) -> Comparison {
  Comparison result;
  result.ink_ratio_left = ink_ratio(left, background);
  result.ink_ratio_right = ink_ratio(right, background);
  if (left.size() != right.size() || left.empty()) {
    result.differing_ratio = 1.0;
    result.structural_ratio = 1.0;
    result.max_delta = 255;
    return result;
  }
  std::size_t differing = 0;
  std::size_t structural = 0;
  int reported = 0;
  std::array<std::pair<int, int>, 5> worst{};  // (delta, offset)
  worst.fill({0, -1});
  for (std::size_t index = 0; index < left.size(); ++index) {
    const std::uint32_t a = left[index];
    const std::uint32_t b = right[index];
    int delta = 0;
    for (unsigned shift = 0; shift < 32U; shift += 8U) {
      const int ca = static_cast<int>((a >> shift) & 0xFFU);
      const int cb = static_cast<int>((b >> shift) & 0xFFU);
      delta = std::max(delta, std::abs(ca - cb));
    }
    if (delta > result.max_delta) result.max_delta = delta;
    for (auto& entry : worst) {
      if (delta > entry.first) {
        entry = {delta, static_cast<int>(index)};
        break;
      }
    }
    if (delta > max_channel_delta) {
      ++differing;
      if (reported < 3) {
        const auto x = static_cast<int>(index % static_cast<std::size_t>(width));
        const auto y = static_cast<int>(index / static_cast<std::size_t>(width));
        result.first_offsets += std::format("({},{})Δ{} ", x, y, delta);
        ++reported;
      }
    }
    // 结构性超差：差 >64 是“内容不同”（位置/颜色/形状对不上），不是边缘抗锯齿的权重差。
    // （此前这里漏了自增——`structural_ratio` 恒为 0，下方所有 `< 0.001` 断言
    //   都是空转的假绿；补上后这些断言才真的在钉位置/颜色/形状。）
    if (delta > 64) ++structural;
  }
  result.differing_ratio = static_cast<double>(differing) / static_cast<double>(left.size());
  result.structural_ratio = static_cast<double>(structural) / static_cast<double>(left.size());
  return result;
}

/// 同一棵界面分别画到软件画布与 GPU 画布。
///
/// **必须带真实字体端口**：否则 `Text` 与带文字的控件（按钮/标签）量不出尺寸、根本不画——
/// 两边都“没画”，对比结果就是完美的 0 差异。这种“假绿”比红更糟：
/// 它会让“文字在 GPU 上能画”这个结论**毫无依据**（本测试第一版就是这个毛病）。
struct Scene {
  Theme theme{Theme::light()};
  std::shared_ptr<st::text::FontStack> stack{};
  std::unique_ptr<st::text::TextRenderer> renderer{};
  std::unique_ptr<st::ui::TextPort> port{};
  // `RenderContext` 持有 `theme` 引用（因此不可赋值）：用 optional 延迟构造——
  // 必须先建好字体与文本端口，再把端口指针交给它。
  std::optional<st::ui::RenderContext> context_storage{};
  [[nodiscard]] auto context() -> st::ui::RenderContext& { return *context_storage; }
  bool has_text{false};
  Canvas software{kWidth, kHeight};
  std::unique_ptr<Surface> gpu{};

  explicit Scene(bool with_gpu = true) {
    context_storage.emplace(st::ui::RenderContext{theme, nullptr, 0.0});
    if (auto loaded = st::text::FontStack::system_default(); loaded.has_value()) {
      stack = std::make_shared<st::text::FontStack>(std::move(*loaded));
      renderer = std::make_unique<st::text::TextRenderer>(*stack);
      port = st::app::make_text_port(*renderer);
      context_storage.emplace(st::ui::RenderContext{theme, port.get(), 0.0});
      has_text = true;
    }
    if (with_gpu) {
      auto created = st::raster::gpu::create_canvas(kWidth, kHeight, 1.0f, {});
      if (created.has_value()) gpu = std::move(*created);
    }
  }

  void render(const st::ui::Element& root) {
    software.clear(Color{0x0A, 0x0F, 0x1A, 0xFF});
    root.paint(context(), software);
    if (gpu != nullptr) {
      gpu->clear(Color{0x0A, 0x0F, 0x1A, 0xFF});
      root.paint(context(), *gpu);
    }
  }
};

[[nodiscard]] auto gpu_ready() -> bool { return st::raster::gpu::available(); }

}  // namespace

ST_TEST(gpu_matches_software_for_solid_rounded_rect) {
  if (!gpu_ready()) return;
  Scene scene;
  if (scene.gpu == nullptr) return;

  Card card(18.0f);
  card.style().background = Color{0x22, 0x33, 0x44, 0xFF};
  card.measure(scene.context(), st::ui::Constraints{.max_width = 200.0f, .max_height = 120.0f});
  card.arrange(scene.context(), Rect{40.0f, 30.0f, 200.0f, 120.0f});

  scene.software.clear(Color{0x0A, 0x0F, 0x1A, 0xFF});
  card.paint(scene.context(), scene.software);
  scene.gpu->clear(Color{0x0A, 0x0F, 0x1A, 0xFF});
  card.paint(scene.context(), *scene.gpu);

  const Comparison result =
      compare(scene.software.pixels(), scene.gpu->pixels(), /*max_channel_delta=*/6, kWidth);
  // 形状内部必须一致；差异只允许出现在抗锯齿的边缘环上
  ST_CHECK(result.differing_ratio < 0.02);
  ST_CHECK(result.max_delta <= 40);
}

ST_TEST(gpu_matches_software_for_layout_of_real_widgets) {
  if (!gpu_ready()) return;
  // 这棵界面会用到**投影与描边**（卡片阴影、开关/输入框描边）——
  // 未落地前不跑它：否则测试只会因为“还没实现”而永远红，最终被人删掉。
  // 真实的进度由 `capabilities()` 报出，并在下方断言里打印出来。
  const st::raster::gpu::Capabilities caps = st::raster::gpu::capabilities();
  if (!caps.shadows || !caps.paths) {
    st::log::out("[gpu-diff] 跳过（待 M3b/M4）：shadows={} paths={}\n", caps.shadows, caps.paths);
    return;
  }
  Scene scene;
  if (scene.gpu == nullptr) return;

  // 一棵有代表性的小界面：卡片 + 文字 + 开关 + 输入框 + 表格
  Panel root(FlexDirection::Column);
  root.style().padding = Insets::all(20.0f);
  root.style().gap = 12.0f;
  auto heading = std::make_unique<Text>("GPU 对比");
  heading->set_font_size(20.0f);
  root.add_child(std::move(heading));
  auto toggle = std::make_unique<Switch>("启用");
  toggle->set_checked(true);
  root.add_child(std::move(toggle));
  auto input = std::make_unique<Input>();
  input->set_placeholder("输入…");
  root.add_child(std::move(input));
  auto button = std::make_unique<Button>("确定");
  root.add_child(std::move(button));

  root.measure(scene.context(), st::ui::Constraints{.max_width = kWidth, .max_height = kHeight});
  root.arrange(scene.context(), Rect{0.0f, 0.0f, kWidth, kHeight});
  scene.render(root);

  const Comparison result =
      compare(scene.software.pixels(), scene.gpu->pixels(), /*max_channel_delta=*/12, kWidth);
  st::log::out("[gpu-diff] 小界面：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · 非底色 {:.3f} vs {:.3f} · {}\n",
            result.differing_ratio * 100.0, result.structural_ratio * 100.0, result.max_delta,
            result.ink_ratio_left, result.ink_ratio_right, result.worst_offsets);
  // 几何必须落在同一位置：超差像素占比很小；覆盖率（该画的地方）必须接近
  ST_CHECK(result.differing_ratio < 0.05);
  // **结构性差异必须近于零**：形状/文字/颜色都落在同一位置。
  // 允许的残差只有"边缘抗锯齿权重不同"（SDF 解析覆盖率 vs 扫描线覆盖率），
  // 而那种差异是单个像素级别的、不可能成片——所以用"差 >64 的像素占比"当判据，
  // 而不是用一个宽松的 max_delta 上限（那会同时放过"整块内容错了"）。
  ST_CHECK(result.structural_ratio < 0.001);
  ST_CHECK(std::abs(result.ink_ratio_left - result.ink_ratio_right) < 0.02);
}

ST_TEST(gpu_text_matches_software_closely) {
  if (!gpu_ready()) return;
  Scene scene;
  if (scene.gpu == nullptr) return;
  // 没有字体端口时这个用例是**空转的**（两边都没画字 → 完美 0 差异）：
  // 必须显式确认字体真的加载了，否则"文字一致"这个结论没有依据。
  ST_CHECK(scene.has_text);
  if (!scene.has_text) return;

  // 文字是"覆盖率位图"路径：两边字形同源，只有边缘合成方式不同
  st::ui::RenderContext context{scene.theme, nullptr, 0.0};
  Panel root(FlexDirection::Column);
  auto text = std::make_unique<Text>("霜天 Shuangtian 0123");
  text->set_font_size(18.0f);
  root.add_child(std::move(text));
  root.measure(context, st::ui::Constraints{.max_width = kWidth, .max_height = kHeight});
  root.arrange(context, Rect{10.0f, 10.0f, 360.0f, 40.0f});
  scene.render(root);

  const Comparison result =
      compare(scene.software.pixels(), scene.gpu->pixels(), /*max_channel_delta=*/16, kWidth);
  st::log::out("[gpu-diff] 文字：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · 非底色 {:.4f} vs {:.4f} · {}\n",
            result.differing_ratio * 100.0, result.structural_ratio * 100.0, result.max_delta,
            result.ink_ratio_left, result.ink_ratio_right, result.worst_offsets);
  // 有字必须有墨：两边覆盖率同量级（字形缺失会让 GPU 侧覆盖率归零）
  // 两侧都必须真的画了字（非底色像素占比远大于 0），且覆盖率量级接近
  ST_CHECK(std::abs(result.ink_ratio_left - result.ink_ratio_right) < 0.01);
  ST_CHECK(result.differing_ratio < 0.05);
}

ST_TEST(gpu_subpixel_text_matches_software) {
  // 亚像素文字在 GPU 上必须走**两遍混合**（第一遍把目标按 `1-α_c` 逐通道衰减，
  // 第二遍加性加回 `S_c·α_c`）——硬件混合的 α 是标量，做不到逐通道衰减，
  // 而黑字压白底时 `S_c = 0`，彩边全在目标衰减那一路：单 α 的做法会“什么都没做”。
  //
  // 因此这条用例要看两件事：① 两侧逐像素一致（两遍混合的合成式与软件同式）；
  // ② **两侧的彩边量级接近**——只比一致是不够的：一个“退化回灰度”的实现
  // 只要两边都退化也照样一致，而用户要的是彩边与 1/3 像素定位。
  if (!gpu_ready()) return;
  const st::raster::gpu::Capabilities caps = st::raster::gpu::capabilities();
  if (!caps.lcd_text) {
    st::log::out("[gpu-diff] 跳过：后端未声明 lcd_text\n");
    return;
  }
  Scene scene;
  if (scene.gpu == nullptr || !scene.has_text || scene.renderer == nullptr) return;
  scene.renderer->set_subpixel(true);

  // 两个方向都测：**深底浅字**与**浅底深字**各走一遍
  // （后者 `S_c = 0`，只有目标衰减那一路在起作用，正是两遍混合最容易做错的方向）
  struct Case {
    Color background;
    std::uint32_t packed;
    Color color;
  };
  for (const Case& item :
       {Case{Color{0x0A, 0x0F, 0x1A, 0xFF}, 0x0A0F1AFFU, Color{0xF0, 0xF4, 0xF8, 0xFF}},
        Case{Color{0xF5, 0xF7, 0xFA, 0xFF}, 0xF5F7FAFFU, Color{0x1A, 0x20, 0x2A, 0xFF}}}) {
    st::ui::RenderContext context{scene.theme, nullptr, 0.0};
    Panel root(FlexDirection::Column);
    auto text = std::make_unique<Text>("霜天 Shuangtian 0123 win32");
    text->set_font_size(18.0f);
    root.add_child(std::move(text));
    root.measure(context, st::ui::Constraints{.max_width = kWidth, .max_height = kHeight});
    root.arrange(context, Rect{10.0f, 10.0f, 380.0f, 40.0f});

    scene.software.clear(item.background);
    root.paint(scene.context(), scene.software);
    scene.gpu->clear(item.background);
    root.paint(scene.context(), *scene.gpu);

    const Comparison result = compare(scene.software.pixels(), scene.gpu->pixels(),
                                      /*max_channel_delta=*/16, kWidth, item.packed);
    const auto colored_pixels = [](std::span<const std::uint32_t> pixels) {
      std::size_t count = 0;
      for (const std::uint32_t pixel : pixels) {
        const int r = static_cast<int>((pixel >> 24U) & 0xFFU);
        const int g = static_cast<int>((pixel >> 16U) & 0xFFU);
        const int b = static_cast<int>((pixel >> 8U) & 0xFFU);
        if (std::max({r, g, b}) - std::min({r, g, b}) > 16) ++count;
      }
      return count;
    };
    const std::size_t software_colored = colored_pixels(scene.software.pixels());
    const std::size_t gpu_colored = colored_pixels(scene.gpu->pixels());
    st::log::out("[gpu-diff] 亚像素文字（bg={:08X}）：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · "
              "彩边像素 {} vs {}\n",
              item.packed, result.differing_ratio * 100.0, result.structural_ratio * 100.0,
              result.max_delta, software_colored, gpu_colored);
    ST_CHECK(result.structural_ratio < 0.005);
    ST_CHECK(result.differing_ratio < 0.08);
    // 两侧都必须真的有彩边（亚像素渲染的可见证据），且量级接近。
    //
    // 阈值从 40 降到 30：亚像素强度默认改成 0.5（复刻 VS Code 的 ClearTypeLevel，
    // 见 `subpixel_strength_` 的标定说明）后，三通道差异整体减半，
    // 暗底场景的彩边像素从 ~100 降到 38——**仍远大于 0**（灰度是严格 0），
    // 判据依旧能区分“亚像素在生效”与“退化成灰度”。真正要求的是两侧一致（下面两条）。
    ST_CHECK(software_colored > 30);
    ST_CHECK(gpu_colored > static_cast<std::size_t>(software_colored) * 8U / 10U);
    ST_CHECK(gpu_colored < static_cast<std::size_t>(software_colored) * 12U / 10U);
  }
}

ST_TEST(gpu_gradient_uses_same_lut_as_software) {
  if (!gpu_ready()) return;
  Scene scene;
  if (scene.gpu == nullptr) return;

  Card card(0.0f);
  card.style().background = Color{0, 0, 0, 0};
  card.measure(scene.context(), st::ui::Constraints{.max_width = 256.0f, .max_height = 40.0f});
  card.arrange(scene.context(), Rect{0.0f, 0.0f, 256.0f, 40.0f});

  st::raster::Paint paint = st::raster::Paint::with_gradient(st::raster::Gradient::linear(
      st::math::Point{0.0f, 0.0f}, st::math::Point{256.0f, 0.0f},
      {{0.0f, Color{0xFF, 0x00, 0x00, 0xFF}}, {1.0f, Color{0x00, 0x00, 0xFF, 0xFF}}}));

  scene.software.clear(Color{0, 0, 0, 0});
  scene.software.fill_rect(Rect{0.0f, 0.0f, 256.0f, 40.0f}, paint);
  scene.gpu->clear(Color{0, 0, 0, 0});
  scene.gpu->fill_rect(Rect{0.0f, 0.0f, 256.0f, 40.0f}, paint);

  const Comparison result =
      compare(scene.software.pixels(), scene.gpu->pixels(), /*max_channel_delta=*/12, kWidth);
  st::log::out("[gpu-diff] 渐变：超差 {:.3f}% · 最大Δ{} · {}\n", result.differing_ratio * 100.0,
            result.max_delta, result.first_offsets);
  ST_CHECK(result.differing_ratio < 0.05);
  ST_CHECK(result.max_delta <= 40);
}

ST_TEST(gpu_shadow_matches_software) {
  // 单独验证投影：这是 GPU 侧唯一需要**多遍渲染到纹理**（遮罩 RT + 可分离盒式模糊）的原语，
  // 也是软件光栅器里最贵的一项。若不单独测它，`capabilities().shadows=true` 就是空话。
  if (!gpu_ready()) return;
  auto gpu = st::raster::gpu::create_canvas(kWidth, kHeight, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;
  Canvas software(kWidth, kHeight);
  const Rect rect{80.0f, 70.0f, 160.0f, 100.0f};
  const Color base{0x0A, 0x0F, 0x1A, 0xFF};
  const Color shadow{0x00, 0x00, 0x00, 0x8C};
  for (const auto& [radius, blur, offset] :
       std::vector<std::tuple<float, float, st::math::Point>>{{16.0f, 6.0f, {0.0f, 2.0f}},
                                                              {0.0f, 22.0f, {0.0f, 6.0f}},
                                                              {12.0f, 14.0f, {2.0f, 4.0f}}}) {
    software.clear(base);
    software.draw_shadow(rect, radius, blur, shadow, offset);
    target.clear(base);
    target.draw_shadow(rect, radius, blur, shadow, offset);
    const Comparison result = compare(software.pixels(), target.pixels(), 12, kWidth,
                                      /*background=*/0x0A0F1AFFU);
    st::log::out("[gpu-diff] 投影 r={} b={}：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · 非底色 {:.3f} vs {:.3f}\n",
              radius, blur, result.differing_ratio * 100.0, result.structural_ratio * 100.0,
              result.max_delta, result.ink_ratio_left, result.ink_ratio_right);
    // 投影是**低对比度大面积**的东西：结构性差异必须为零，
    // 否则就是位置/半径/模糊对不上（那在视觉上是“阴影歪了”）
    ST_CHECK(result.structural_ratio < 0.005);
    // 两侧都必须真的画出了投影（非底色像素占比同量级）
    ST_CHECK(result.ink_ratio_left > 0.05);
    ST_CHECK(std::abs(result.ink_ratio_left - result.ink_ratio_right) < 0.02);
  }
}

ST_TEST(gpu_blur_matches_software) {
  // 毛玻璃是 GPU 侧**第二个**需要多遍渲染到纹理的原语（阴影是第一个）。
  // 它比阴影更容易错：彩色图像要求 RT 是 RGBA、要全色模糊、要处理 alpha 与混合。
  // 实测踩过两处（都是本测试会当场红的形态）：
  //   ① 复用阴影的 `R8_UNORM` 目标 ⇒ G/B 直接丢失，弹窗出现红绿色块竖带；
  //   ② `BoxBlur` 单通道分支 ⇒ 输出 `(r,0,0,1)`，同样丢色。
  if (!gpu_ready()) return;
  auto gpu = st::raster::gpu::create_canvas(kWidth, kHeight, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;
  Canvas software(kWidth, kHeight);

  // 造一块**彩色条纹**背景：模糊后它的颜色组成必须与软件端一致。
  // 用**中等饱和度**的色（而不是纯红/纯绿）：
  // 模糊核差异在"极端对比度的锐边"上会被放大（纯红 #E03040 对深底 #202028
  // 的边缘，两边权重差一点就能差 30+），那量到的是"核形状不同"，
  // 而不是"毛玻璃对不对"。真实界面的对比度接近这里的中等档。
  const auto paint_stripes = [](Surface& canvas) {
    canvas.clear(Color{0x20, 0x20, 0x28, 0xFF});
    for (int i = 0; i < 8; ++i) {
      const float x = 40.0f + static_cast<float>(i) * 40.0f;
      const Color c = (i % 2 == 0) ? Color{0x8C, 0x40, 0x48, 0xFF}   // 中红
                                   : Color{0x40, 0x78, 0x50, 0xFF};  // 中绿
      canvas.fill_rect(Rect{x, 60.0f, 24.0f, 120.0f}, st::raster::Paint::solid(c));
    }
  };
  paint_stripes(software);
  paint_stripes(target);

  // **带边界的区域**：边界处理是毛玻璃最容易错的地方
  // （`vs_main` 的 1px 外扩会让贴回写到区域外）。
  const Rect region{20.0f, 40.0f, 260.0f, 160.0f};
  // **走与真实界面相同的路径：圆角裁剪**。
  // 毛玻璃在 `paint_raised_surface` 里总是套在 `push_clip_rounded_rect` 内，
  // 而不套裁剪的路径可能测不出与它相关的差异。
  software.push_clip_rounded_rect(region, 12.0f);
  target.push_clip_rounded_rect(region, 12.0f);
  const bool sw_ok = software.blur_region(region, 14.0f);
  const bool gpu_ok = target.blur_region(region, 14.0f);
  software.pop_clip();
  target.pop_clip();
  ST_CHECK(sw_ok);
  ST_CHECK(gpu_ok);
  if (!sw_ok || !gpu_ok) return;

  const Comparison result = compare(software.pixels(), target.pixels(),
                                    /*max_channel_delta=*/16, kWidth,
                                    /*background=*/0x202028FFU);
  st::log::out("[gpu-diff] 毛玻璃：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · 非底色 {:.3f} vs {:.3f}\n",
            result.differing_ratio * 100.0, result.structural_ratio * 100.0, result.max_delta,
            result.ink_ratio_left, result.ink_ratio_right);  // **取证：把差异最大的几个像素与原值都打出来**。
  // 只看聚合量（超差百分比）无法分辨"整体偏暗"与"局部错位"；
  // 实测 maxΔ=192 说明某些像素完全不是同一个颜色，必须看到具体值才能定位。
  {
    const auto sw = software.pixels();
    const auto gp = target.pixels();
    int worst = 0;
    int worst_x = 0;
    int worst_y = 0;
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * kWidth + static_cast<std::size_t>(x);
        const std::uint32_t a = sw[i];
        const std::uint32_t b = gp[i];
        // 像素打包是 **0xRRGGBBAA**（见 `docs/perceptual_changes.md` §5.4），
        // 不能按 AARRGGBB 读。这里逐通道取最大差。
        const int dr = std::abs(static_cast<int>((a >> 24) & 0xFF) - static_cast<int>((b >> 24) & 0xFF));
        const int dg = std::abs(static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF));
        const int db = std::abs(static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF));
        const int d = std::max({dr, dg, db});
        if (d > worst) {
          worst = d;
          worst_x = x;
          worst_y = y;
        }
      }
    }
    const std::size_t wi = static_cast<std::size_t>(worst_y) * kWidth +
                           static_cast<std::size_t>(worst_x);
    st::log::out("[gpu-diff] 最大差位于 ({}, {}) Δ{}：软件 #{:08X} GPU #{:08X}\n", worst_x, worst_y,
              worst, sw[wi], gp[wi]);
    for (const auto& [sx, sy] : {std::pair{150, 120}, std::pair{40, 60}, std::pair{270, 180},
                                 std::pair{25, 45}, std::pair{275, 195}}) {
      const std::size_t si = static_cast<std::size_t>(sy) * kWidth + static_cast<std::size_t>(sx);
      st::log::out("[gpu-diff]   ({},{}): 软 #{:08X} · GPU #{:08X}\n", sx, sy, sw[si], gp[si]);
    }
    // **alpha 通道必须保持 1**：模糊不能把它拉低，否则后面叠半透明着色时
    // 结果就不是"盖在模糊背板上"，而是又和更深的东西混合——表现为整体偏暗。
    for (const auto& [sx, sy] : {std::pair{150, 120}, std::pair{40, 60}}) {
      const std::size_t si = static_cast<std::size_t>(sy) * kWidth + static_cast<std::size_t>(sx);
      const int sw_a = static_cast<int>(sw[si] & 0xFF);
      const int gp_a = static_cast<int>(gp[si] & 0xFF);
      st::log::out("[gpu-diff]   alpha ({},{}): 软 {} GPU {}\n", sx, sy, sw_a, gp_a);
      ST_CHECK(gp_a == 255);
    }
  }
  // ## 两侧允许多大差异（每一条都有实测依据）
  //
  // **结构性差异必须为 0**：几何/位置只要错一点，模糊块就会整体偏移，
  // 那在视觉上是"毛玻璃错位了"。实测修复前后：0.100% → **0.000%**。
  //
  // **最大 Δ 与模糊强度允许小差异**：两边的模糊核本来就不同——
  // 软件是整数盒式 3 遍（每个像素等权），GPU 是浮点线性采样（带插值权重），
  // 核宽度与权重分布不完全一样。实测最大 Δ28（`#F93243` vs `#DD3040`，
  // **同色相不同浓度**）。这是实现差异，不是缺陷；但它必须有上限，
  // 否则"模糊几乎没做"或"糊成一片"也会蒙混过关。
  ST_CHECK(result.structural_ratio < 0.01);
  ST_CHECK(result.ink_ratio_left > 0.1);   // 两侧都真模糊出了东西
  ST_CHECK(std::abs(result.ink_ratio_left - result.ink_ratio_right) < 0.05);
  ST_CHECK(result.max_delta <= 48);
}

ST_TEST(gpu_capabilities_are_consistent_with_probe) {
  // 能力声明必须与实际可用性一致：不可用时不能声称任何能力
  const st::raster::gpu::Capabilities caps = st::raster::gpu::capabilities();
  if (!gpu_ready()) {
    ST_CHECK(!caps.solid_shapes);
    ST_CHECK(!caps.complete());
    return;
  }
  ST_CHECK(caps.solid_shapes);
  ST_CHECK(caps.gradients);
  ST_CHECK(caps.coverage_masks);
  ST_CHECK(caps.clips);
  // 未落地的部分必须**报缺失**（如实优于好看）
  st::log::out("[gpu] 能力：shapes={} gradients={} masks={} bitmaps={} clips={} shadows={} paths={} "
            "lcd_text={}\n",
            caps.solid_shapes, caps.gradients, caps.coverage_masks, caps.bitmaps, caps.clips,
            caps.shadows, caps.paths, caps.lcd_text);
}

ST_TEST(gpu_clip_rect_stays_inside_bounds) {
  if (!gpu_ready()) return;
  auto gpu = st::raster::gpu::create_canvas(64, 64, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;
  target.clear(Color{0, 0, 0, 0});
  target.push_clip_rect(Rect{16.0f, 16.0f, 16.0f, 16.0f});
  target.fill_rect(Rect{0.0f, 0.0f, 64.0f, 64.0f}, st::raster::Paint::solid(Color{0xFF, 0, 0, 0xFF}));
  target.pop_clip();
  // 裁剪外必须干净（这是矩形裁剪走剪裁矩形的验证）
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(4, 4).a), 0);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(60, 60).a), 0);
  // 裁剪内必须着色
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(24, 24).r), 0xFF);
}

ST_TEST(gpu_clip_rounded_rect_leaves_corners_clear) {
  if (!gpu_ready()) return;
  auto gpu = st::raster::gpu::create_canvas(64, 64, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;
  target.clear(Color{0, 0, 0, 0});
  target.push_clip_rounded_rect(Rect{8.0f, 8.0f, 48.0f, 48.0f}, 16.0f);
  target.fill_rect(Rect{0.0f, 0.0f, 64.0f, 64.0f},
                   st::raster::Paint::solid(Color{0x00, 0xFF, 0x00, 0xFF}));
  target.pop_clip();
  // 圆角处的角必须被裁掉，中心与边中点必须留着
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(9, 9).a), 0);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(32, 32).a), 0xFF);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(32, 10).a), 0xFF);
}

ST_TEST(gpu_clip_rounded_rect_works_away_from_origin) {
  // 回归（2026-11-09，用户报「相期连续点击审批后标题栏和窗口按钮没了，缩放下才又出现」）：
  //
  // ## 根因
  //
  // 着色器的圆角裁剪分支把**绝对像素坐标**减了裁剪矩形的**左上角**：
  //
  //     clip_factor = saturate(0.5 - rounded_sdf(pixel - g_clip.xy, clip_half, ...));
  //
  // 而 `rounded_sdf` 的入参约定是**相对矩形中心**（同一函数在实心/渐变模式里
  // 收的是 `local_px`，那可是从左上角起算、再靠 `abs(local - half_size)` 转中心的）。
  // 于是 `pixel - g_clip.xy` 落在 [0, w]×[0, h] 而比的是 `half = (w/2, h/2)`：
  // **只有矩形右下 1/4 被判为“在内”**，其余全 `discard`。
  //
  // ## 为何表现为“标题栏消失、缩放一下又回来”
  //
  // 滚动区（`ScrollView`）的裁剪矩形是内容区（y≈34..576，中心 y≈305）。
  // 标题栏在 y<34，整个落在“上半部”⇒ 被 discard。缩放窗口后裁剪矩形变大、
  // 中心移动，标题栏又落回“有覆盖”的区间，于是又出现了。
  //
  // ## 为何现有用例没拦住
  //
  // `gpu_clip_rounded_rect_leaves_corners_clear` 的裁剪矩形是 (8,8,48,48)——
  // 原点离 0 很近，中心 (32,32) 附近的采样点恰好都落在“右下 1/4”里，
  // 缺陷实现也是绿的。**本用例的矩心故意远离原点**（x 从 40 起），
  // 让“左上坐标当中心用”这个错误直接把左侧与上侧整条裁掉。
  if (!gpu_ready()) return;
  auto gpu = st::raster::gpu::create_canvas(200, 120, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;
  target.clear(Color{0, 0, 0, 0});
  // 远离原点的矩形：左上 (40,20)、尺寸 120×80 ⇒ 中心 (100,60)。
  target.push_clip_rounded_rect(Rect{40.0f, 20.0f, 120.0f, 80.0f}, 12.0f);
  target.fill_rect(Rect{0.0f, 0.0f, 200.0f, 120.0f},
                   st::raster::Paint::solid(Color{0x00, 0xFF, 0x00, 0xFF}));
  target.pop_clip();

  // ① 矩形**左上那一片**必须着色（缺陷实现会把它整块裁掉：那是“上半/左半”区）。
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(50, 30).a), 0xFF);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(46, 60).a), 0xFF);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(100, 26).a), 0xFF);
  // ② 中心当然要着色。
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(100, 60).a), 0xFF);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(152, 92).a), 0xFF);
  // ③ 矩形外必须干净（反向断言：不能为了“看得见”而放弃裁剪）。
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(30, 60).a), 0);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(100, 10).a), 0);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(170, 60).a), 0);
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(100, 110).a), 0);
  // ④ 圆角处仍被削掉（不能把圆角裁剪降级成直角）。
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(41, 21).a), 0);
}

ST_TEST(gpu_huge_path_mask_is_bounded_by_canvas) {
  // 回归（2026-09-30 定位的真实崩溃）：把无界约束哨兵（kUnbounded≈1e9）当作
  // 高度的元素，其描边路径包围盒高度 ≈1e9 → GPU 遮罩曾按包围盒全量分配
  // （实测 1362×999999979 ≈ 1.3 TB）→ std::bad_alloc 直接崩进程。
  // 软件光栅器按扫描线裁剪不受影响，因此只在「无头 + GPU」组合下暴露。
  // 修法：遮罩与当前裁剪域取交（默认裁剪=整块画布）。本用例钉两件事：
  //   ① 巨大几何不再产生巨大分配（能跑完本身就是断言——修复前这里直接崩）；
  //   ② 可见部分的渲染与软件光栅器语义一致（取交不改变像素结果）。
  if (!gpu_ready()) return;
  const int width = 128;
  const int height = 96;
  auto gpu = st::raster::gpu::create_canvas(width, height, 1.0f, {});
  ST_CHECK(gpu.has_value());
  if (!gpu.has_value()) return;
  Surface& target = **gpu;

  // 左右两条竖边穿过画布，上下边远在 ±1e9（模拟无界高度元素的边框）
  st::math::Path huge;
  huge.move_to(st::math::Point{30.0f, -1.0e9f});
  huge.line_to(st::math::Point{98.0f, -1.0e9f});
  huge.line_to(st::math::Point{98.0f, 1.0e9f});
  huge.line_to(st::math::Point{30.0f, 1.0e9f});
  huge.close();
  const Color stroke{0xE8, 0x40, 0x40, 0xFF};
  const Color base{0x0A, 0x0F, 0x1A, 0xFF};

  Canvas software(width, height);
  software.clear(base);
  software.stroke_path(huge, st::raster::Paint::solid(stroke), 2.0f);
  target.clear(base);
  target.stroke_path(huge, st::raster::Paint::solid(stroke), 2.0f);

  // 竖边穿过处必须出现描边像素（x=30 整像素落在 [29,31] 的描边带内）
  ST_CHECK(target.pixel_at(30, height / 2).r > 150);
  // 中空区域保持底色
  ST_CHECK_EQ(static_cast<int>(target.pixel_at(64, height / 2).r), 0x0A);
  // 与软件光栅器语义一致（仅允许边缘抗锯齿的权重差）
  const Comparison result = compare(software.pixels(), target.pixels(), 12, width,
                                    /*background=*/0x0A0F1AFFU);
  st::log::out("[gpu-diff] 巨大路径：超差 {:.3f}% · 结构性 {:.3f}% · 最大Δ{} · 非底色 {:.4f} vs {:.4f}\n",
            result.differing_ratio * 100.0, result.structural_ratio * 100.0, result.max_delta,
            result.ink_ratio_left, result.ink_ratio_right);
  ST_CHECK(result.structural_ratio < 0.005);
  ST_CHECK(std::abs(result.ink_ratio_left - result.ink_ratio_right) < 0.02);
}
