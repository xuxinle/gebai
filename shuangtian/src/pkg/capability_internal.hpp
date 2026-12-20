#pragma once

/// 目标能力探测与按需裁剪（`src/pkg/capability.cpp`）的内部接口声明。
///
/// ## 为什么单独一个 TU（2026-12-19）
///
/// 这组函数（`target_uses_*` / `target_matches_source` / `auto_prune_units`，340 行）只依赖
/// `Manifest` / `BuildOptions` / `fs` / `PackageGraph` / `cpp_lex`——**不碰编译器与工具链**。
/// 原先它们住在 6,653 行的 `src/pkg/build.cpp` 里：改一行 `build.cpp`（哪怕是别处）
/// 都要重编整个 6.6k 行 TU（实测 `-c -O1` 3.3 s；`-fsyntax-only` 也 1.5 s）。
///
/// 拆出去后：这组函数的 include 面收窄到 ~15 个头（含 `build.hpp`），
/// 改它只重编本 TU；改 `build.cpp` 的其它部分不再连带它们。
///
/// 声明放这里而不是 `build.hpp`：它们**不是**公开 API（`build.hpp` 只导出
/// `mentions_identifier` 与 `framework_flags_carry_profile` 两条供回归断言）。

#include <string>
#include <vector>

#include "st/pkg/build.hpp"
#include "st/pkg/manifest.hpp"

namespace st::pkg {

/// 目标自己的源里是否用到嵌入浏览器（见 `build()` 的 `ST_NO_WEBVIEW` 段）。
[[nodiscard]] auto target_uses_webview(const Manifest& manifest, const BuildOptions& options) -> bool;
/// 目标自己的源里是否用到进程内脚本宿主（见 `build()` 的 `ST_NO_SCRIPT` 段）。
[[nodiscard]] auto target_uses_script(const Manifest& manifest, const BuildOptions& options) -> bool;
/// 目标自己的源里是否碰到三维场景脚本（见 `build()` 的 `ST_NO_THREE` 段）。
[[nodiscard]] auto target_uses_three(const Manifest& manifest, const BuildOptions& options) -> bool;
/// 目标自己的源里是否用到等宽（代码）字体（见 `build()` 的 `ST_NO_EMBEDDED_MONO` 段）。
[[nodiscard]] auto target_uses_mono_font(const Manifest& manifest, const BuildOptions& options) -> bool;
/// 目标自己的源里是否用到正文（比例）字体（见 `build()` 的 `ST_NO_EMBEDDED_UI_FONT` 段）。
[[nodiscard]] auto target_uses_text_ui(const Manifest& manifest, const BuildOptions& options) -> bool;

/// 按包图**自动裁剪**库级框架单元（按需编译）——对应 Go 的“没 import 的包不编”。
[[nodiscard]] auto auto_prune_units(const Manifest& manifest, const BuildOptions& options,
                                    const std::vector<std::string>& candidates)
    -> std::vector<std::string>;

}  // namespace st::pkg
