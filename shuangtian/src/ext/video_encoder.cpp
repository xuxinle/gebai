#include "st/ext/video_encoder.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/process.hpp"

namespace st::ext {

namespace {

/// 探测结果缓存（进程级；改过环境变量后 `reset_probe` 重新探）。
struct ProbeCache {
  std::string override_path{};
  bool probed{false};
  std::string found{};
};

/// 进程级探测缓存的**唯一实例**（函数内 `static` 非平凡对象被 CONVENTIONS §1 禁）。
// 进程生存期的探测结果：ffmpeg 路径在运行期不会变，每次 `available()` 重探
// 要把 PATH 走一遍（实测约 2 ms，而导出每帧都可能问一次）。
// lint-allow: L8 进程级探测缓存（只写一次、之后只读）
ProbeCache g_probe_cache{};

auto probe_cache() -> ProbeCache& { return g_probe_cache; }

/// 在 PATH 里找 ffmpeg（找不到返回空）。
[[nodiscard]] auto probe_ffmpeg() -> std::string {
  auto& cache = probe_cache();
  if (!cache.override_path.empty()) return cache.override_path;
  if (cache.probed) return cache.found;
  cache.probed = true;
  if (const auto found = st::process::which("ffmpeg"); found.has_value()) {
    cache.found = *found;
  }
  return cache.found;
}

/// 读文件尾部（ffmpeg 的报错通常在最后几行）。
[[nodiscard]] auto tail_of(const std::string& text, std::size_t max_lines = 6) -> std::string {
  std::size_t counted = 0;
  std::size_t cursor = text.size();
  while (cursor > 0U && counted < max_lines) {
    --cursor;
    if (text[cursor] == '\n') ++counted;
  }
  return text.substr(cursor);
}

}  // namespace

struct VideoEncoder::Impl {
  std::string output{};
  VideoEncodeOptions options{};
  std::optional<st::process::StreamHandle> pipe{};
  std::int64_t expected_bytes{0};
  int next_order{0};
  int written{0};
  std::string error{};
  /// ffmpeg 的 stderr 尾部（诊断用；由 `drain` 线程写入）。
  std::string stderr_tail{};
  mutable std::mutex stderr_mutex{};
  std::jthread drain{};

  [[nodiscard]] auto alive() const -> bool { return pipe.has_value(); }

  [[nodiscard]] auto stderr_snapshot() const -> std::string {
    const std::scoped_lock lock(stderr_mutex);
    return stderr_tail;
  }
};

VideoEncoder::VideoEncoder() : impl_(std::make_unique<Impl>()) {}
VideoEncoder::~VideoEncoder() {
  if (impl_ && impl_->alive()) abort();
}
VideoEncoder::VideoEncoder(VideoEncoder&& other) noexcept = default;
auto VideoEncoder::operator=(VideoEncoder&& other) noexcept -> VideoEncoder& = default;

auto VideoEncoder::available() -> bool { return !ffmpeg_path().empty(); }

auto VideoEncoder::ffmpeg_path() -> std::string { return probe_ffmpeg(); }

void VideoEncoder::set_ffmpeg_path(std::string path) {
  probe_cache().override_path = std::move(path);
  probe_cache().probed = true;
}

void VideoEncoder::reset_probe() {
  ProbeCache& cache = probe_cache();
  cache.override_path.clear();
  cache.probed = false;
  cache.found.clear();
}

auto VideoEncoder::open(std::string_view output_path, const VideoEncodeOptions& options)
    -> Status {
  impl_->error.clear();
  if (impl_->alive()) {
    return st::unexpected(ErrorCode::Busy, "编码器已经打开（先 finish 或 abort）");
  }
  if (options.width <= 0 || options.height <= 0) {
    return st::unexpected(ErrorCode::Invalid, "视频尺寸必须为正");
  }
  if (options.width % 2 != 0 || options.height % 2 != 0) {
    // h264 的 4:2:0 色度子采样要求偶数尺寸；宽高为奇数时 ffmpeg 会自己裁掉一行/列，
    // 那样输出尺寸与调用方以为的不一致（字幕/叠加层会错位）。所以在这里就拒绝。
    return st::unexpected(
        ErrorCode::Invalid,
        std::format("视频尺寸必须是偶数（{}×{}）——h264 的 4:2:0 色度对齐要求",
                    options.width, options.height));
  }
  if (options.fps <= 0.0) {
    return st::unexpected(ErrorCode::Invalid, "帧率必须为正");
  }
  const std::string ffmpeg = options.ffmpeg_path.empty() ? ffmpeg_path() : options.ffmpeg_path;
  if (ffmpeg.empty()) {
    return st::unexpected(ErrorCode::Unsupported,
                          "未找到 ffmpeg（视频编码需要它；已保留合成路径，可自行封装）");
  }
  const auto parent = st::fs::ensure_parent(output_path);
  if (!parent) return parent;

  std::vector<std::string> args = {
      "-y",
      "-loglevel", "error",
      "-f", "rawvideo",
      "-pix_fmt", "rgba",
      "-s", std::format("{}x{}", options.width, options.height),
      "-framerate", std::format("{:.3f}", options.fps),
      "-i", "pipe:0",
      "-c:v", "libx264",
      "-preset", options.preset,
      "-crf", std::to_string(options.crf),
      "-pix_fmt", "yuv420p",
  };
  if (options.threads > 0) {
    args.insert(args.end(), {"-threads", std::to_string(options.threads)});
  }
  args.push_back(std::string(output_path));

  st::process::StreamHandle handle;
  // `merge_stderr=true`：ffmpeg 的报错全在 stderr，而不读它会导致两个后果：
  // ① 管道缓冲写满后 ffmpeg 阻塞在 stderr 写入上（连带 stdin 也不再消费，
  //    调用方的 `write_frame` 就**永久阻塞**——实测导出到 849 帧后整条链卡死）；
  // ② 出错时 `last_error()` 只有“管道断了”，完全不知道 ffmpeg 抱怨了什么。
  handle.open(ffmpeg, args, {}, true);
  if (!handle.valid() || !handle.can_write()) {
    impl_->error = std::format("无法启动 ffmpeg：{}", handle.error());
    return st::unexpected(ErrorCode::Io, impl_->error);
  }
  impl_->pipe = std::move(handle);
  impl_->output = std::string(output_path);
  impl_->options = options;
  impl_->expected_bytes = static_cast<std::int64_t>(options.width) * options.height * 4;
  impl_->next_order = 0;
  impl_->written = 0;
  impl_->stderr_tail.clear();
  // 后台抽干 stderr：ffmpeg 的日志量不小（每个 warn 一行），不读就会把管道写满
  // 而卡住编码（见上面 `merge_stderr` 的说明）。
  st::process::StreamHandle* raw_pipe = &*impl_->pipe;
  impl_->drain = std::jthread([raw_pipe, tail = &impl_->stderr_tail,
                               mutex = &impl_->stderr_mutex](std::stop_token token) {
    std::string line;
    while (!token.stop_requested() && raw_pipe->read_line(line)) {
      const std::scoped_lock lock(*mutex);
      tail->append(line);
      tail->push_back('\n');
      if (tail->size() > 4096U) tail->erase(0, tail->size() - 4096U);
    }
  });
  return {};
}

auto VideoEncoder::write_frame(int order, std::span<const std::uint8_t> rgba) -> Status {
  if (!impl_->alive()) {
    return st::unexpected(ErrorCode::Invalid, "编码器未打开");
  }
  if (order != impl_->next_order) {
    return st::unexpected(ErrorCode::Invalid,
                          std::format("帧序错乱：期望 {}，收到 {}（乱序写入会让画面抽搐）",
                                      impl_->next_order, order));
  }
  if (static_cast<std::int64_t>(rgba.size()) != impl_->expected_bytes) {
    return st::unexpected(
        ErrorCode::Invalid,
        std::format("帧字节数不符：期望 {}（{}×{}×4，直通 RGBA8），收到 {}",
                    impl_->expected_bytes, impl_->options.width, impl_->options.height,
                    rgba.size()));
  }
  const auto view = std::string_view(reinterpret_cast<const char*>(rgba.data()),  // lint-allow: L6
                                     rgba.size());
  if (!impl_->pipe->write(view)) {
    const std::string detail = impl_->stderr_snapshot();
    impl_->error = detail.empty()
                       ? "写入 ffmpeg 管道失败（子进程可能已退出）"
                       : std::format("写入 ffmpeg 管道失败：{}", detail);
    return st::unexpected(ErrorCode::Io, impl_->error);
  }
  ++impl_->next_order;
  ++impl_->written;
  return {};
}

auto VideoEncoder::finish() -> Status {
  if (!impl_->alive()) {
    return st::unexpected(ErrorCode::Invalid, "编码器未打开");
  }
  impl_->pipe->close_write();
  const int code = impl_->pipe->finish();
  // 抽干线程要在这里停：`finish()` 回收进程后管道已断，它自己也会退出，
  // 但显式 request_stop + join 让“已回收的句柄还被读”这条窗口归零（ASan 友好）。
  if (impl_->drain.joinable()) {
    impl_->drain.request_stop();
    impl_->drain.join();
  }
  impl_->pipe.reset();
  if (code != 0) {
    const std::string detail = impl_->stderr_snapshot();
    impl_->error = detail.empty() ? std::format("ffmpeg 编码失败（退出码 {}）", code)
                                  : std::format("ffmpeg 编码失败（退出码 {}）：{}", code, detail);
    return st::unexpected(ErrorCode::Io, impl_->error);
  }
  return {};
}

void VideoEncoder::abort() {
  if (!impl_->alive()) return;
  impl_->pipe->close_write();
  impl_->pipe->terminate();
  (void)impl_->pipe->finish();
  if (impl_->drain.joinable()) {
    impl_->drain.request_stop();
    impl_->drain.join();
  }
  impl_->pipe.reset();
  if (!impl_->output.empty()) (void)st::fs::remove_file(impl_->output);
}

auto VideoEncoder::frames_written() const noexcept -> int { return impl_->written; }

auto VideoEncoder::last_error() const -> const std::string& { return impl_->error; }

auto VideoEncoder::output_path() const -> const std::string& { return impl_->output; }

auto mux_audio_into_video(std::string_view video_path, std::string_view audio_path,
                          std::string_view output_path) -> Status {
  const std::string ffmpeg = probe_ffmpeg();
  if (ffmpeg.empty()) {
    return st::unexpected(ErrorCode::Unsupported, "未找到 ffmpeg");
  }
  const auto parent = st::fs::ensure_parent(output_path);
  if (!parent) return parent;
  const std::string merged = std::string(output_path) + ".muxed.tmp.mp4";
  std::vector<std::string> args = {
      "-y", "-loglevel", "error",
      "-i", std::string(video_path),
      "-i", std::string(audio_path),
      "-c:v", "copy", "-c:a", "aac", "-b:a", "192k",
      "-shortest", merged,
  };
  const auto result = st::process::run(ffmpeg, args, {.timeout_ms = 600000});
  if (!result || result->exit_code != 0) {
    const std::string detail = result ? tail_of(result->stderr_text) : std::string("无法启动 ffmpeg");
    (void)st::fs::remove_file(merged);
    return st::unexpected(ErrorCode::Io, std::format("封装音轨失败：{}", detail));
  }
  // rename 是原子的：避免"半成品覆盖了成品"。
  (void)st::fs::remove_file(output_path);
  return st::fs::rename(merged, output_path);
}

auto extract_audio(std::string_view video_path, std::string_view output_wav) -> Status {
  const std::string ffmpeg = probe_ffmpeg();
  if (ffmpeg.empty()) {
    return st::unexpected(ErrorCode::Unsupported, "未找到 ffmpeg");
  }
  const auto parent = st::fs::ensure_parent(output_wav);
  if (!parent) return parent;
  std::vector<std::string> args = {
      "-y", "-loglevel", "error",
      "-i", std::string(video_path),
      "-vn", "-acodec", "pcm_s16le", std::string(output_wav),
  };
  const auto result = st::process::run(ffmpeg, args, {.timeout_ms = 600000});
  if (!result || result->exit_code != 0) {
    const std::string detail = result ? tail_of(result->stderr_text) : std::string("无法启动 ffmpeg");
    return st::unexpected(ErrorCode::Io, std::format("抽取音轨失败：{}", detail));
  }
  return {};
}

}  // namespace st::ext
