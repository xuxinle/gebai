#pragma once

/// **外部播放器音频后端**（POSIX：`aplay` / `paplay` / `ffplay` / `afplay`）。
///
/// ## 为什么走外部命令而不是链接 ALSA/PulseAudio
///
/// `CONVENTIONS.md` §1 已经为 X11/Wayland 记过这条教训：目标机器常常**有运行库而无
/// `-dev` 头文件**（容器/最小安装的 Ubuntu 就是），编译期依赖会让"连无头都编不出来"。
/// 音频这边还多一层：ALSA 的 `libasound` 在无 `-dev` 时连 `dlopen` 的符号名都对不上
/// （版本化符号 `snd_pcm_open@ALSA_0.9`），而 `aplay -` 只需要一个可执行文件。
///
/// 取舍与 `st::ext::VideoDecoder` 对 ffmpeg 的选择同源：**能出声**比**低延迟**重要得多，
/// 而低延迟需求将来可以由一个真正的 ALSA 后端补上（接口面已隔离）。
///
/// ## 探测顺序
///
/// `aplay` → `paplay` → `ffplay` → `afplay`（macOS）。
/// 用 `aplay -q -` 从 stdin 吃原始 PCM：16 位小端、指定采样率与声道。
///
/// ## 位置精度
///
/// 子进程喂管道时**拿不到硬件播放位置**，所以 `played_frames()` 如实返回 0——
/// 上层（`AudioOutput::position_seconds`）用墙钟推算。这是刻意的：
/// 在这里编一个"估算帧数"会让上层的偏差无法归因。

#include <memory>

#include "st/media/audio_backend.hpp"

namespace st::media {

/// 创建外部播放器后端（一个都找不到时返回 `nullptr`）。
[[nodiscard]] auto create_external_player_backend() -> std::unique_ptr<AudioBackend>;

}  // namespace st::media
