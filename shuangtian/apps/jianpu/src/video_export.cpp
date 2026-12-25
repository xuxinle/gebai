#include "video_export.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <vector>

#include "player.hpp"
#include "score_view.hpp"
#include "st/app/text_port_adapter.hpp"
#include "st/core/fs.hpp"
#include "st/ext/video_encoder.hpp"
#include "st/media/synth.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/style/builtin_themes.hpp"
#include "st/ui/style/theme.hpp"

namespace jianpu {

namespace {

/// 导出的画布 DPI 固定为 1.0：视频的像素就是像素，跟着显示器 DPI 变会让
/// 换一台机器导出的字号不一样（那是"同一份曲谱两台机器出的片子不同"的成因）。
constexpr float kExportScale = 1.0f;

}  // namespace

auto video_export_available() -> bool { return st::ext::VideoEncoder::available(); }

auto export_video(const Score& score, const VideoExportOptions& options,
                  const std::string& output_path,
                  const std::function<void(int, int)>& on_progress) -> st::Result<VideoExportResult> {
  if (score.empty()) {
    return st::unexpected(st::ErrorCode::Invalid, "曲谱为空，没有可导出的内容");
  }
  if (!st::ext::VideoEncoder::available()) {
    return st::unexpected(st::ErrorCode::Unsupported, "未找到 ffmpeg，无法导出视频");
  }
  if (options.width % 2 != 0 || options.height % 2 != 0) {
    return st::unexpected(st::ErrorCode::Invalid,
                          std::format("视频尺寸必须是偶数（当前 {}×{}）", options.width,
                                      options.height));
  }

  // —— 时间轴：用 Player 的推导（与实时播放同一份代码）——
  Player player;
  player.set_score(score);
  const double music_seconds = player.total_seconds();
  const double lead_in = std::max(0.0, options.lead_in);
  const double lead_out = std::max(0.0, options.lead_out);
  double total_seconds = lead_in + music_seconds + lead_out;
  if (options.max_seconds > 0.0) total_seconds = std::min(total_seconds, options.max_seconds);
  const auto fps = std::max(1.0, options.fps);
  const auto frame_count = static_cast<int>(std::ceil(total_seconds * fps));
  if (frame_count <= 0) {
    return st::unexpected(st::ErrorCode::Invalid, "时长太短，没有可导出的帧");
  }

  // —— 音频：先渲出来（帧数确定后才知道要多长，但这里本来就知道总时长）——
  std::string audio_path = options.audio_path;
  std::string warning;
  if (audio_path.empty() && !st::ext::VideoEncoder::available()) {
    warning = "没有 ffmpeg，跳过音轨";
  }
  std::string temp_audio;
  if (audio_path.empty()) {
    const auto audio = player.render_audio();
    if (!audio) {
      warning = std::format("音频渲染失败（{}），导出为无声视频", audio.error().message);
    } else {
      temp_audio = output_path + ".audio.wav";
      const auto written =
          st::codec::wav::write_file(temp_audio, *audio, st::codec::wav::SampleFormat::Int16);
      if (!written) {
        warning = std::format("音频写盘失败（{}），导出为无声视频", written.error().message);
      } else {
        audio_path = temp_audio;
      }
    }
  }

  // —— 离屏界面：自建 UiRoot（不占窗口，可在无头下跑）——
  st::ui::UiRoot root;
  root.set_viewport(st::math::Size{static_cast<float>(options.width),
                                   static_cast<float>(options.height)});
  root.set_theme(st::ui::builtin_theme("light").value_or(st::ui::Theme{}));

  auto font_stack = st::text::FontStack::system_default();
  if (!font_stack) {
    return st::unexpected(st::ErrorCode::Unsupported,
                          "装载系统字体失败（导出需要字体才能排版）");
  }
  st::text::TextRenderer renderer(*font_stack, kExportScale);
  auto port = st::app::make_text_port(renderer);
  root.set_text_port(port.get());

  // 谱面视图：铺满画布，字号按画面高度缩放（1080p 与 720p 的观感要一致）。
  auto view = std::make_unique<ScoreView>();
  const float scale = static_cast<float>(options.height) / 720.0f;
  ScoreStyle style{};
  style.note_font = 22.0f * scale;
  style.lyric_font = 13.0f * scale;
  style.meta_font = 12.0f * scale;
    style.padding = 24.0f * scale;
  view->set_score(score);
  view->set_score_style(style);
  view->set_lyric_verses(2);
  view->style().width = static_cast<float>(options.width);
  view->style().height = static_cast<float>(options.height);
  root.set_content(std::move(view));

  auto* score_view = dynamic_cast<ScoreView*>(root.content());
  if (score_view == nullptr) {
    return st::unexpected(st::ErrorCode::Internal, "导出用的谱面视图创建失败");
  }

  // **先排一次版，并确认字号真拿到非零尺寸**。
  //
  // 为何必须显式验证（实测代价）：导出的 mp4 帧数/时长/音轨全对，而画面
  // **纯白**——因为离屏 UiRoot 的首帧是惰性的，没跑过 `arrange` 时
  // `bounds_` 为零，所有绘制都被裁剪掉。这类失败只有抽帧看图才发现。
  {
    st::raster::Canvas probe = st::raster::Canvas::for_logical_size(
        options.width, options.height, kExportScale);
    probe.clear(st::math::Color{255, 255, 255, 255});
    root.mark_dirty_all();
    root.paint_frame(probe);
    root.clear_dirty();
    // 非白像素占比：为 0 说明什么都没画出来，此时**小错不当成成功**。
    const auto bounds = probe.content_bounds();
    if (bounds.is_empty()) {
      return st::unexpected(
          st::ErrorCode::Internal,
          "导出首帧未画出任何内容（谱面/字体没就绪）——拒绝生成空白视频");
    }
  }

  st::ext::VideoEncodeOptions encode{};
  encode.width = options.width;
  encode.height = options.height;
  encode.fps = fps;
  encode.crf = options.crf;
  encode.keep_frames = options.keep_frames;
  encode.frames_dir = output_path + ".frames";

  st::ext::VideoEncoder encoder;
  if (const auto opened = encoder.open(output_path, encode); !opened) {
    return st::forward_error(opened.error());
  }

  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(
      options.width, options.height, kExportScale);

  for (int frame = 0; frame < frame_count; ++frame) {
    const double t = static_cast<double>(frame) / fps;
    // **帧号反算时间**，不是累加：累加会漂，而视频帧序必须精确等间隔。
    const double music_t = std::clamp(t - lead_in, 0.0, std::max(0.0, music_seconds));
    // 用播放器推进到这一时刻（保证与实时播放同一套"当前音符"判定）。
    player.seek(music_t);
    score_view->set_current(player.current_note());
    score_view->follow_cursor();

    root.set_time(t);
    canvas.clear(st::math::Color{255, 255, 255, 255});
    // **每帧必须显式要求整帧重绘**。
    //
    // 为何（实测代价）：`UiRoot::paint_frame` 从第二帧起会走**增量路径**
    // （只重绘“损坏区”）。而这里的画布是刚刚 `clear()` 过的全新内容，
    // 损坏区之外的部分**没有任何人重画**——于是从第 2 帧起画面全白。
    // 实证：导出帧 0 非白像素 38308，帧 120 起恒为 0。
    root.mark_dirty_all();
    root.paint_frame(canvas);
    root.clear_dirty();

    // 直通 RGBA8（非预乘）——`VideoEncoder` 认的就是这个口径。
    const auto rgba = canvas.to_rgba8();
    if (const auto written = encoder.write_frame(frame, rgba); !written) {
      encoder.abort();
      return st::forward_error(written.error());
    }
    if (on_progress) on_progress(frame + 1, frame_count);
  }

  if (const auto finished = encoder.finish(); !finished) {
    return st::forward_error(finished.error());
  }

  // —— 贴音轨 ——
  if (!audio_path.empty()) {
    const std::string muxed = output_path + ".muxed.mp4";
    if (const auto mux = st::ext::mux_audio_into_video(output_path, audio_path, muxed); mux) {
      (void)st::fs::remove_file(output_path);
      (void)st::fs::rename(muxed, output_path);
    } else {
      warning.append(warning.empty() ? "" : "；");
      warning.append(std::format("音轨封装失败（{}），已保留无声视频", mux.error().message));
    }
  }
  if (!temp_audio.empty()) (void)st::fs::remove_file(temp_audio);

  VideoExportResult result;
  result.output = output_path;
  result.frames = frame_count;
  result.seconds = static_cast<double>(frame_count) / fps;
  result.warning = warning;
  return result;
}

}  // namespace jianpu
