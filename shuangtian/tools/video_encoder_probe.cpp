// 独立探针：验证 st::ext::VideoEncoder 能否连续写入 300 帧不阻塞。
//
// 存在理由：曲谱应用的导出线上「写到一半永久阻塞」，而 mp4 却已完整落盘
// （说明编码其实跑完了）。要分清是**编码器本身阻塞**还是**应用侧的调用时序**问题，
// 只能把编码器单独拎出来跑——带界面的应用里 multi-thread + UI 帧循环把线索搅在一起。
//
// 判据：每帧打印一行“已写 N 帧 + 耗时”，若某帧耗时突然变成秒级/不返回，就是编码器。

#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "st/core/error.hpp"
#include "st/ext/video_encoder.hpp"

auto main(int argc, char** argv) -> int {
  const std::string output = argc > 1 ? argv[1] : "probe-encoder.mp4";
  const int frames = argc > 2 ? std::atoi(argv[2]) : 300;
  const int width = 640;
  const int height = 360;

  st::ext::VideoEncoder encoder;
  st::ext::VideoEncodeOptions options{};
  options.width = width;
  options.height = height;
  options.fps = 30.0;
  options.crf = 20;
  if (const auto opened = encoder.open(output, options); !opened) {
    std::printf("open 失败: %s\n", opened.error().to_string().c_str());
    return 1;
  }
  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4U, 0U);
  for (int frame = 0; frame < frames; ++frame) {
    // 每帧内容不同（纯灰阶渐变），保证编码器真的在干活而不是全同帧被跳过。
    const std::uint8_t value = static_cast<std::uint8_t>(frame * 255 / (frames > 1 ? frames - 1 : 1));
    for (std::size_t i = 0; i < rgba.size(); i += 4U) {
      rgba[i] = value;
      rgba[i + 1U] = static_cast<std::uint8_t>(255U - value);
      rgba[i + 2U] = value;
      rgba[i + 3U] = 255U;
    }
    const auto started = std::chrono::steady_clock::now();
    const auto written = encoder.write_frame(frame, rgba);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                             started)
            .count();
    if (!written) {
      std::printf("写第 %d 帧失败: %s\n", frame, written.error().to_string().c_str());
      return 2;
    }
    if (frame % 25 == 0 || elapsed > 500) {
      std::printf("已写 %d/%d 帧（本帧 %lld ms）\n", frame + 1, frames,
                  static_cast<std::int64_t>(elapsed));
      std::fflush(stdout);
    }
  }
  if (const auto finished = encoder.finish(); !finished) {
    std::printf("finish 失败: %s\n", finished.error().to_string().c_str());
    return 3;
  }
  std::printf("完成：%d 帧 → %s\n", encoder.frames_written(), output.c_str());
  return 0;
}
