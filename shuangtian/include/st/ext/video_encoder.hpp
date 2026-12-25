#pragma once

/// **视频编码**（`st::ext::VideoEncoder`）：把 RGBA 帧序列 + 可选音轨编成 mp4。
///
/// ## 与 `VideoDecoder` 的分工
///
/// 这两个类走**相反方向**，取舍也相反：
///
/// | | `VideoDecoder`（已有） | `VideoEncoder`（本文件） |
/// |---|---|---|
/// | 用途 | 素材查看与预处理（抽帧、读元信息） | 出片（帧序列 → mp4） |
/// | 形态 | **每帧一次进程**（换取"任何一帧失败不影响下一帧"） | **一条常驻管道**（换取吞吐） |
/// | 理由 | 抽帧是零散的、交互触发的 | 编码是连续的、几百上千帧；每帧起进程会让 1080p 出片慢一个量级 |
///
/// ## 为什么必须走 ffmpeg 管道而不是自己编 h264
///
/// 与 `VideoDecoder` 同一条理由（`CONVENTIONS.md` §1 的运行时可选依赖）：
/// libx264 需要头文件 + 一堆静态库，而目标机器上往往只有 `ffmpeg.exe`；
/// 交叉编译时每个平台各编一份更痛。命令行参数是**稳定契约**，ABI 不是。
///
/// ## 为什么要绕过 PNG 中转
///
/// 直送原始 RGBA 到 ffmpeg 的 stdin 省掉三件事：zlib 压缩（1080p 约 40~60ms/帧）、
/// 写盘（每帧 8MB）、ffmpeg 再读回来解码。实测（裁云 450 帧）总时长差 3~4 倍。
/// 代价是帧序列不留盘——需要留盘时用 `Options::keep_frames`。
///
/// ## 线程契约
///
/// `open` / `write_frame` / `finish` **都在调用线程上同步执行**，内部**不做并行**。
/// 并行渲染多帧是调用方的事（渲染本身应该在工作线程池里）；这里的帧序闸门
/// 只保证"按 order 写入"，因为乱序写入 = 帧序错乱 = 画面抽搐。
///
/// 这样划分的理由：编码本身（x264）**已经**是多线程的，再叠加渲染线程池
/// 只会让两者抢同一批核（裁云实测：管道模式下每帧反而慢了 28%）。

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "st/codec/wav.hpp"
#include "st/core/error.hpp"

namespace st::ext {

/// 编码参数。
struct VideoEncodeOptions {
  int width{0};                       ///< 像素（必须为偶数——h264 4:2:0 的色度对齐要求）
  int height{0};
  double fps{30.0};
  /// 质量（0~51，越小越好；18 接近"视觉无损"，23 是默认档）。
  int crf{20};
  /// 编码预设（`ultrafast`/`veryfast`/`medium`/`slow`；越慢压缩越好）。
  std::string preset{"medium"};
  /// x264 线程数（0 = 让 ffmpeg 自己定）。
  ///
  /// **为什么要能设**：ffmpeg 默认按核数起线程，如果调用方同时用线程池渲染，
  /// 两者会抢同一批核（裁云实测每帧慢 28%）。并行渲染时应设成"核数 − 渲染线程数"。
  int threads{0};
  /// 保留 PNG 帧序列（排查用；正常路径不留盘）。
  bool keep_frames{false};
  /// 帧序列目录（`keep_frames` 为真时必填；否则只用于失败诊断）。
  std::string frames_dir{};
  /// 覆盖 ffmpeg 路径（空 = 按 PATH 探测）。
  std::string ffmpeg_path{};
};

/// 编码器：一条 ffmpeg 子进程管道。
///
/// 典型用法（严格按 open → write_frame × N → finish 的顺序）：
/// ```cpp
/// VideoEncoder encoder;
/// if (!encoder.open("out.mp4", {.width = 1280, .height = 720, .fps = 30})) { … }
/// for (int i = 0; i < frames; ++i) {
///   canvas.clear(...);
///   root.paint_frame(canvas);
///   const auto rgba = canvas.to_rgba8();          // 直通 RGBA8（非预乘）
///   encoder.write_frame(i, rgba);
/// }
/// if (!encoder.finish()) { /* error() */ }
/// ```
class VideoEncoder {
 public:
  VideoEncoder();
  ~VideoEncoder();
  VideoEncoder(const VideoEncoder&) = delete;
  auto operator=(const VideoEncoder&) -> VideoEncoder& = delete;
  VideoEncoder(VideoEncoder&& other) noexcept;
  auto operator=(VideoEncoder&& other) noexcept -> VideoEncoder&;

  /// 本机是否有可用的 ffmpeg（探测一次，结果缓存）。
  [[nodiscard]] static auto available() -> bool;
  /// 探测到的 ffmpeg 路径（空 = 没有）。
  [[nodiscard]] static auto ffmpeg_path() -> std::string;
  /// 覆盖探测结果（测试注入假路径）。
  static void set_ffmpeg_path(std::string path);
  /// 清掉探测缓存（改过环境变量后重新探测）。
  static void reset_probe();

  /// 开始编码（覆盖已存在的输出文件）。
  ///
  /// 失败原因如实返回（找不到 ffmpeg / 尺寸为奇数 / 打不开输出 / 管道起不来），
  /// **不造静默空实现**——那会让"为什么我的 mp4 是 0 字节"变成一个谜。
  [[nodiscard]] auto open(std::string_view output_path, const VideoEncodeOptions& options)
      -> Status;

  /// 写一帧（`order` 必须从 0 连续递增）。
  ///
  /// `rgba` 是**直通 RGBA8**（非预乘）、行优先、尺寸必须等于 `width × height × 4`。
  /// 预乘数据要自己先反预乘——错用会得到"整体发亮"的画面，而它在缩略图上看不出来。
  ///
  /// 尺寸不符或 `order` 不连续时**如实拒绝**，不静默跳过（跳过 = 少一帧 = 音画不同步）。
  [[nodiscard]] auto write_frame(int order, std::span<const std::uint8_t> rgba) -> Status;

  /// 收尾：关 stdin → 等 ffmpeg 刷完 → 若给了音轨则 mux 进去。
  ///
  /// 顺序很关键：**必须先 `close_write()` 再 `finish()`**，否则 ffmpeg 会一直等输入
  /// （表现为"渲染完了但进程不退出"）。
  [[nodiscard]] auto finish() -> Status;

  /// 中止（丢弃、删掉半成品）。
  void abort();

  /// 已写帧数。
  [[nodiscard]] auto frames_written() const noexcept -> int;
  /// 最近一次失败的原因（ffmpeg stderr 尾部；诊断用）。
  [[nodiscard]] auto last_error() const -> const std::string&;
  /// 输出文件路径（`open` 成功后有效）。
  [[nodiscard]] auto output_path() const -> const std::string&;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_{};
};

/// 把音轨 mux 进已有 mp4（视频流 `copy`，不重编码）。
///
/// 为什么要单独一步而不是一次编完：音轨时长只有在帧数确定后才算得出来
/// （配乐/配音要对齐总时长），所以它总是在视频之后生成。
[[nodiscard]] auto mux_audio_into_video(std::string_view video_path, std::string_view audio_path,
                                        std::string_view output_path) -> Status;

/// 把 mp4 里的音轨抽出来成为 WAV（诊断/复用配乐用）。
[[nodiscard]] auto extract_audio(std::string_view video_path, std::string_view output_wav)
    -> Status;

}  // namespace st::ext
