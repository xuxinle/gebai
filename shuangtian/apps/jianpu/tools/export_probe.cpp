// 独立探针：复现「导出到一半卡死」——离屏 UiRoot + paint_frame + ScoreView + 编码器。
//
// 存在理由：`video_encoder_probe` 已证明编码器自身 300 帧零阻塞，而曲谱应用里
// 导到 849/7767 帧就永久卡住、mp4 却已完整落盘。差别只在**每帧之间还做了
// `UiRoot::paint_frame`**。所以这个探针把那条完整路径独立跑一遍：
// 每帧设播放位置 → paint_frame → to_rgba8 → write_frame，逐帧打印耗时。
//
// 判据：若某帧的 paint 或 write 耗时跳到秒级/不返回，卡点就定位到了那一段。

#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "score.hpp"
#include "score_view.hpp"

#include "st/app/text_port_adapter.hpp"
#include "st/core/fs.hpp"
#include "st/ext/video_encoder.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/style/builtin_themes.hpp"

auto run_export(int argc, char** argv) -> int {
  const std::string score_path = argc > 1 ? argv[1] : "assets/score.json";
  const std::string output = argc > 2 ? argv[2] : "probe-export.mp4";
  const int frame_limit = argc > 3 ? std::atoi(argv[3]) : 200;
  const int width = 1280;
  const int height = 720;

  const auto loaded = jianpu::Score::load(score_path);
  if (!loaded) {
    std::printf("载入曲谱失败: %s\n", loaded.error().to_string().c_str());
    return 1;
  }
  const auto& score = *loaded;
  std::printf("曲谱：%zu 音\n", score.note_count());

  st::ext::VideoEncoder encoder;
  st::ext::VideoEncodeOptions options{};
  options.width = width;
  options.height = height;
  options.fps = 30.0;
  if (const auto opened = encoder.open(output, options); !opened) {
    std::printf("open 失败: %s\n", opened.error().to_string().c_str());
    return 2;
  }

  st::ui::UiRoot root;
  root.set_viewport(st::math::Size{static_cast<float>(width), static_cast<float>(height)});
  root.set_theme(st::ui::builtin_theme("light").value_or(st::ui::Theme{}));
  auto font_stack = st::text::FontStack::system_default();
  if (!font_stack) {
    std::printf("字体装载失败\n");
    return 3;
  }
  st::text::TextRenderer renderer(*font_stack, 1.0f);
  auto port = st::app::make_text_port(renderer);
  root.set_text_port(port.get());

  auto view = std::make_unique<jianpu::ScoreView>();
  view->set_score(score);
  view->style().width = static_cast<float>(width);
  view->style().height = static_cast<float>(height);
  root.set_content(std::move(view));
  auto* score_view = dynamic_cast<jianpu::ScoreView*>(root.content());
  if (score_view == nullptr) {
    std::printf("视图创建失败\n");
    return 4;
  }

  auto canvas = st::raster::Canvas::for_logical_size(width, height, 1.0f);
  std::int64_t worst_paint = 0;
  std::int64_t worst_write = 0;

  // **并发对照**：另一个线程不停地在同一套字体栈/渲染器上做排版+绘制。
  //
  // 为何要这个对照：曲谱应用里导出线程与主线程（帧循环）**共用同一个
  // `TextRenderer`**（都走 `Application` 注入的那份），而独立探针原先只有
  // 一个线程。若卡死只并发时出现，根因就在字体渲染器的锁/缓存，而不在编码器。
  std::atomic<bool> stop_concurrent{false};
  std::atomic<std::int64_t> concurrent_frames{0};
  std::jthread concurrent([&] {
    st::raster::Canvas local = st::raster::Canvas::for_logical_size(400, 300, 1.0f);
    st::ui::UiRoot side;
    side.set_viewport(st::math::Size{400.0f, 300.0f});
    side.set_theme(st::ui::builtin_theme("light").value_or(st::ui::Theme{}));
    side.set_text_port(port.get());
    auto label = std::make_unique<st::ui::Text>("并发绘制对照 concurrent paint");
    label->style().width = 400.0f;
    label->style().height = 300.0f;
    side.set_content(std::move(label));
    while (!stop_concurrent.load()) {
      side.set_time(static_cast<double>(concurrent_frames.load()) / 60.0);
      local.clear(st::math::Color{255, 255, 255, 255});
      side.mark_dirty_all();
      side.paint_frame(local);
      side.clear_dirty();
      concurrent_frames.fetch_add(1);
    }
  });
  for (int frame = 0; frame < frame_limit; ++frame) {
    const double t = static_cast<double>(frame) / 30.0;
    score_view->set_current(static_cast<std::size_t>(frame) % score.note_count());
    score_view->follow_cursor();
    root.set_time(t);
    canvas.clear(st::math::Color{255, 255, 255, 255});

    const auto paint_start = std::chrono::steady_clock::now();
    root.paint_frame(canvas);
    root.clear_dirty();
    const auto paint_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - paint_start)
                              .count();

    const auto rgba = canvas.to_rgba8();
    const auto write_start = std::chrono::steady_clock::now();
    if (const auto written = encoder.write_frame(frame, rgba); !written) {
      std::printf("写第 %d 帧失败: %s\n", frame, written.error().to_string().c_str());
      return 5;
    }
    const auto write_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - write_start)
                              .count();
    worst_paint = std::max(worst_paint, paint_ms);
    worst_write = std::max(worst_write, write_ms);
    if (frame % 20 == 0 || paint_ms > 500 || write_ms > 500) {
      std::printf("帧 %d：paint %lld ms，write %lld ms（最差 paint %lld / write %lld）\n", frame,
                  static_cast<long long>(paint_ms), static_cast<long long>(write_ms),
                  static_cast<long long>(worst_paint), static_cast<long long>(worst_write));
      std::fflush(stdout);
    }
  }
  stop_concurrent.store(true);
  concurrent.join();
  std::printf("并发对照线程跑了 %lld 帧\n", static_cast<long long>(concurrent_frames.load()));
  if (const auto finished = encoder.finish(); !finished) {
    std::printf("finish 失败: %s\n", finished.error().to_string().c_str());
    return 6;
  }
  std::printf("完成：%d 帧 → %s（最差 paint %lld ms / write %lld ms）\n", encoder.frames_written(),
              output.c_str(), static_cast<long long>(worst_paint),
              static_cast<long long>(worst_write));
  return 0;
}

auto main(int argc, char** argv) -> int {
  // 可选第 4 个参数 `worker`：把整个导出放进**工作线程**跑。
  //
  // 为何要这个开关（实测驱动）：曲谱应用里导出线程跑出的 mp4 **画面纯白**
  // （帧数/时长/音轨全对），而同样代码在主线程跑就对。先确认根因到底是
  // "工作线程"还是"应用侧接线"，这是最小的一刀。
  const bool on_worker = argc > 4 && std::string(argv[4]) == "worker";
  if (on_worker) {
    int code = 0;
    std::thread worker([&] { code = run_export(argc, argv); });
    worker.join();
    return code;
  }
  return run_export(argc, argv);
}
