#pragma once

/// 视频导出（`jianpu::VideoExport`）：把曲谱渲染成**会跟着音乐走**的 mp4。
///
/// ## 做法：离屏渲染 + 框架的 VideoEncoder
///
/// 每一帧做三件事：
/// 1. 把播放位置设到该帧时刻（**按帧号反算时间，而不是按墙钟累加**——
///    累加会漂移，而视频的帧序必须是精确的等间隔）；
/// 2. `UiRoot::paint_frame(canvas)` 把这个时刻的界面画进离屏画布；
/// 3. 把 RGBA 字节送进 `st::ext::VideoEncoder`。
///
/// 界面本身就是"播放中的样子"，所以导出与实时播放**共用同一棵 UI 树**：
/// 不需要另写一套渲染代码，也不会出现"导出的版式和预览不一样"。
///
/// ## 为什么要用离屏 `UiRoot`
///
/// `Application` 的根树绑定在窗口与上屏回路上；导出时既要能在无头下跑，
/// 也要能在用户眼皮底下后台跑（不影响他继续看谱）。所以这里自建一个
/// `UiRoot` + 离屏 `Canvas`：它是**同一套组件**，只是没有窗口。
///
/// ## 音轨
///
/// 先出无声 mp4（帧序精确），再用 `mux_audio_into_video` 把 WAV 贴上去。
/// 分开的理由：音轨时长取决于总帧数（先要确定帧数才知道音频要多长），
/// 而 mux 是 `-c:v copy`（几百毫秒，不重编码）。
///
/// ## 分帧回调
///
/// `render()` 是**同步阻塞**的（几百帧，几十秒）。要显示进度就传 `on_progress`
/// 并从工作线程调用；它拿到的 `(frame, total)` 只用于界面显示，
/// **不得在里面碰 UI 树**（`CONVENTIONS.md` §3.5：回主线程用 `Tasks::post_ui`）。

#include <cstdint>
#include <functional>
#include <string>

#include "score.hpp"
#include "st/core/error.hpp"

namespace jianpu {

/// 导出参数。
struct VideoExportOptions {
  int width{1280};
  int height{720};
  double fps{30.0};
  /// 每帧时长上限（秒；0 = 跟着曲谱长度）。
  double max_seconds{0.0};
  /// 片头/片尾留白（秒）。
  double lead_in{0.6};
  double lead_out{1.2};
  /// 质量（0~51，越小越好）。
  int crf{20};
  /// 音频来源 WAV（空 = 导出时现场渲染）。
  std::string audio_path{};
  /// 保留中间帧序列（排查用）。
  bool keep_frames{false};
};

/// 导出结果。
struct VideoExportResult {
  std::string output{};
  int frames{0};
  double seconds{0.0};
  std::string warning{};  ///< 非致命问题（如"无音频后端但仍出了带音轨的片子"）
};

/// 导出视频。
///
/// `score` 在这里被复制一份——导出过程会改它的 bpm（与播放参数对齐），
/// 而调用方手上的那份不该被悄悄改掉。
[[nodiscard]] auto export_video(const Score& score, const VideoExportOptions& options,
                                const std::string& output_path,
                                const std::function<void(int, int)>& on_progress = {})
    -> st::Result<VideoExportResult>;

/// 视频导出是否可用（需要 ffmpeg）。
[[nodiscard]] auto video_export_available() -> bool;

}  // namespace jianpu
