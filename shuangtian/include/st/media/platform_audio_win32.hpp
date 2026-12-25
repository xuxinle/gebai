#pragma once

/// **Windows 音频后端**（`waveOut`，经 `LoadLibrary` 可选加载）。
///
/// 本头只暴露"创建后端"的工厂；所有 `windows.h` / `mmsystem.h` 的细节
/// 封在 `src/media/platform_audio_win32.cpp` 里（`CONVENTIONS.md` §10 第 1 条）。
///
/// ## 为什么用 `waveOut` 而不是 WASAPI
///
/// | | `waveOut`（winmm） | WASAPI |
/// |---|---|---|
/// | 依赖 | 一个系统 DLL，`LoadLibrary` 即可 | COM 接口 + 设备枚举 + 重采样 |
/// | 延迟 | 20~60ms | 5~15ms |
/// | 代码量 | 约 200 行 | 约 800 行（还要处理设备热插拔/独占模式） |
/// | 缺失时 | `LoadLibrary` 失败 → 如实不支持 | 同 |
///
/// 曲谱播放/提示音这类用途对 20ms 延迟无感，而 WASAPI 的复杂度全在"设备管理"上，
/// 与"把一段 PCM 播出去"这件事无关。需要低延迟时再补一个后端即可——接口面
/// （`AudioBackend`）已经把它隔离好了。

#include <memory>

#include "st/media/audio_backend.hpp"

namespace st::media {

/// 创建 Windows `waveOut` 后端（winmm 加载失败或没有输出设备时返回 `nullptr`）。
[[nodiscard]] auto create_waveout_backend() -> std::unique_ptr<AudioBackend>;

}  // namespace st::media
