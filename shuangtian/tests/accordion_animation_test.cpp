/// `Accordion` 展开动画的验证（迁移到 `ScalarPhase` 后）。
///
/// ## 它钉住的两件事
///
/// 1. **进度按绝对时间推进**（旧实现 `progress += 1/(60*0.16)` 把帧率写死 60fps，
///    实际帧率一变动画时长就不对）；
/// 2. **动画期间必须保持“需要重排”**，且那一步必须在 `Element::arrange` **之后**——
///    `Element::arrange` 结尾会 `layout_dirty_ = false`，先置脏会被当场清掉
///    （实测 2026-12-07：`arrange` 只跑一次、`progress` 恒 0）。
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/text/font.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/core/ui_root.hpp"

#include "support/text_port_fixtures.hpp"

namespace {

using namespace st::ui;
using st::raster::Canvas;
using st::test::RendererTextPort;

inline constexpr int kWidth = 800;
inline constexpr int kHeight = 600;

struct Harness {
  std::optional<st::text::FontStack> stack{};
  std::unique_ptr<RendererTextPort> port{};
  UiRoot root{};
  double now{1.0};

  Harness() {
    const auto loaded = st::text::FontStack::system_default();
    if (loaded.has_value()) {
      stack.emplace(std::move(*loaded));
      port = std::make_unique<RendererTextPort>(*stack);
      root.set_text_port(port.get());
    }
    root.set_viewport({static_cast<float>(kWidth), static_cast<float>(kHeight)});
  }

  ~Harness() {
    root.clear_overlays();
    root.set_content(nullptr);
  }
  Harness(const Harness&) = delete;
  auto operator=(const Harness&) -> Harness& = delete;

  template <typename T>
  auto mount(std::unique_ptr<T> element) -> T* {
    T* raw = element.get();
    root.set_content(std::move(element));
    for (int i = 0; i < 2; ++i) {
      now += 0.016;
      root.set_time(now);
      Canvas canvas(kWidth, kHeight);
      root.paint_frame(canvas);
    }
    root.clear_dirty();
    return raw;
  }

  auto tick(double ms) -> bool {
    now += ms / 1000.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    return root.paint_frame(canvas);
  }
};

}  // namespace

/// 展开必须**跨多帧**增高，不是瞬间跳到位。
ST_TEST(accordion_expansion_animates_across_frames) {
  Harness harness;
  auto acc = std::make_unique<Accordion>();
  acc->add_panel("标题", std::make_unique<Text>("内容内容内容内容内容"));
  Accordion* raw = harness.mount(std::move(acc));
  ST_REQUIRE(raw != nullptr);

  const float collapsed = raw->measured_size().height;
  raw->open(0);

  std::vector<float> progresses;
  for (int frame = 0; frame < 10; ++frame) {
    (void)harness.tick(25.0);   // 25ms × 10 = 250ms，覆盖 160ms 动画
    progresses.push_back(raw->panel_progress(0));
  }

  // ① 进度必须真的推进到接近 1（不是恒 0）。
  ST_CHECK(progresses.back() > 0.9f);
  // ② 中途必须出现**中间值**（不是一帧就到位）。
  bool saw_intermediate = false;
  for (float p : progresses) {
    if (p > 0.05f && p < 0.95f) {
      saw_intermediate = true;
      break;
    }
  }
  if (!saw_intermediate) {
    st::log::err("[acc] progress 序列: ");
    for (float p : progresses) st::log::err("{} ", p);
    st::log::err("\n");
  }
  ST_CHECK(saw_intermediate);
  // ③ 动画结束后必须收敛（不然帧循环永不停止）。
  ST_CHECK(!raw->panel_animating(0));
  // ④ 展开后面板总高必须增加。
  (void)harness.tick(25.0);
  ST_CHECK(raw->measured_size().height > collapsed + 1.0f);
}
