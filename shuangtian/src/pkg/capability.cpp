/// 目标能力探测与按需裁剪 —— 从 `build.cpp` 拆出的独立 TU（2026-12-19）。
///
/// 拆出的理由见 `capability_internal.hpp` 的文件头：这一组只依赖清单/文件系统/包图，
/// 与编译器/工具链无关；留在 6.6k 行的 `build.cpp` 里意味着改别处也要重编它们。

#include "capability_internal.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/pkg/cpp_lex.hpp"
#include "st/pkg/graph.hpp"
#include "st/pkg/manifest.hpp"

namespace st::pkg {

/// 按词边界找标识符（声明与理由见 `build.hpp`）。
[[nodiscard]] auto mentions_identifier(std::string_view text, std::string_view identifier) -> bool {
  if (identifier.empty() || text.size() < identifier.size()) return false;
  const auto is_ident = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  };
  std::size_t at = 0;
  while ((at = text.find(identifier, at)) != std::string_view::npos) {
    // 前边界：要么是开头，要么前一字符不是标识符字符。
    // 后边界同理——`WebViewPort` 不应该因为含 `WebView` 就被当成“用了 WebView”。
    const bool left_ok = at == 0 || !is_ident(text[at - 1]);
    const std::size_t after = at + identifier.size();
    const bool right_ok = after >= text.size() || !is_ident(text[after]);
    if (left_ok && right_ok) return true;
    at = after;
  }
  return false;
}

/// 目标自己的源里是否用到嵌入浏览器（见 `build()` 的 `ST_NO_WEBVIEW` 段）。
///
/// 只看**目标自己的源**：`targets.<名>.sources` 展开后的那些文件，
/// 加上库级源里**属于目标自己**的部分。不含框架源（那里面有 `WebViewPortAdapter`，
/// 是装配件而不是“应用要用浏览器”）。
///
/// 失败时一律**返回 true**（当作要用）：宁可多编 191 KB，不可让真正要用浏览器的
/// 应用拿到“未编入”。
[[nodiscard]] auto target_uses_webview(const Manifest& manifest, const BuildOptions& options) -> bool;

/// 遍历**目标自己的源**文本，对每个文件调 `looks_like_use`；返回“任一命中”。
///
/// 三条保守规则（任一不满足就返回“用了”，见 `build.hpp` 的判据说明）：
/// - 找不到目标 / 目标不是 `executable` / 源为空 → 当作要用；
/// - 任何一个源读不出来 → 当作要用；
/// - 只扫 C/C++ 源，跳过 `build/<档>/embed/**`（生成物）。
///
/// 抽成一个函数是因为能力会越来越多（WebView / 脚本 / 将来其它）：
/// 每个能力只写自己的“什么算用到”，遍历与保守规则只维护一份。
[[nodiscard]] auto target_matches_source(const Manifest& manifest, const BuildOptions& options,
                                         const std::function<bool(std::string_view)>& looks_like_use)
    -> bool {
  const TargetSpec* target = manifest.find_target(options.target);
  if (target == nullptr) {
    // `st run <应用>` / `st build` 不带目标：清单里只有一个可执行目标时就是它。
    const TargetSpec* only = nullptr;
    std::size_t executable_count = 0;
    for (const auto& candidate : manifest.targets) {
      if (candidate.kind == "executable") {
        ++executable_count;
        only = &candidate;
      }
    }
    if (executable_count != 1) return true;
    target = only;
  }
  if (target == nullptr || target->sources.empty()) return true;
  if (target->kind != "executable") return true;
  for (const auto& pattern : target->sources) {
    auto matches = fs::expand_glob(manifest.directory, pattern);
    if (!matches) return true;
    for (const auto& path : *matches) {
      const std::string normalized = fs::normalize(path);
      if (normalized.find("/embed/") != std::string::npos) continue;
      if (!normalized.ends_with(".cpp") && !normalized.ends_with(".cc") &&
          !normalized.ends_with(".cxx") && !normalized.ends_with(".hpp") &&
          !normalized.ends_with(".h")) {
        continue;
      }
      const auto text = fs::read_text(path);
      if (!text.has_value()) return true;
      // **先净化再判**：注释与字符串字面量里的名字不是“用了”。
      // 实测：`cefu/src/main.cpp` 两处 `// …ThreeView…` 注释把 1254 KB 的
      // three.js 骗进了产物。
      if (looks_like_use(lex::strip_to_code(*text))) return true;
    }
  }
  return false;
}

/// 目标自己的源里是否用到嵌入浏览器（声明与取证见 `build.hpp`）。
[[nodiscard]] auto target_uses_webview(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "WebView");
  });
}

/// 目标自己的源里是否用到进程内脚本宿主（见 `build()` 的 `ST_NO_SCRIPT` 段）。
///
/// 两个征兆任一命中就算“用”：
/// - `enable_script`（显式打开开关——`jianmu` / `xiangqi` / `cefu` 都这么写）；
/// - `ScriptHost` / `script()`（直接用宿主对象或取其指针）。
///
/// 为何不把 `--st-enable-script` 的透传（`gbcode` 那种）算作“用”：那条路径只是把
/// 命令行参数转发给 `AppOptions`，应用本身**没有内置脚本可跑**——宏定义后
/// `script()` 恒空、控制协议报“未编入”，而那本来就是它当前的行为。
///
/// ⚠ 这是**唯一**一处比 WebView 判据宽松的地方（子串 `enable_script` 而非整词）：
/// 它在源码里几乎只以赋值形式出现，没有同名长标识符；而漏判的代价是白背 1 MB。
[[nodiscard]] auto target_uses_script(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return text.find("enable_script") != std::string_view::npos ||
           mentions_identifier(text, "ScriptHost") ||
           text.find(".script()") != std::string_view::npos;
  });
}

/// 目标自己的源里是否用到三维场景脚本（见 `build()` 的 `ST_NO_THREE` 段）。
///
/// 三维这条路有多个入口，任一命中就算“用”（宁可多编不可漏编）：
/// - `three_runtime` / `ThreeScene` / `scene3d`：直用运行时或场景类型；
/// - `Scene3D` / `ThreeView`：用画布或视图组件；
/// - `bpy`：bpy 也产出 `ThreeScene`（同一条渲染通路）；
/// - `gltf` / `geom::`：三维资产加载。
///
/// 不用三维的 GUI 应用命中不到任何一个——它们拿到 `ST_NO_THREE`，
/// 于是 1254 KB 的 `three.cjs` 不进 `.rdata`。
[[nodiscard]] auto target_uses_three(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "three_runtime") ||
           mentions_identifier(text, "ThreeScene") || mentions_identifier(text, "Scene3D") ||
           mentions_identifier(text, "ThreeView") || mentions_identifier(text, "scene3d_script") ||
           mentions_identifier(text, "bpy_render") || mentions_identifier(text, "BpyScene") ||
           mentions_identifier(text, "gltf");
  });
}

/// 目标自己的源里是否用到**等宽（代码）字体**（见 `build()` 的 `ST_NO_EMBEDDED_MONO` 段）。
///
/// 内置 Fira Code（289 KB）只有“界面里真会出代码/等宽文字”时才值得带：
/// 判据就是“目标源里出现了那些**会按 `FontRole::Monospace` 绘制**的组件”。
///
/// 这份名单对应框架里全部等宽消费方：`CodeEditor`（正文/行号）、`Terminal`（等宽是它
/// 一切对齐的基底）、`DiffView`/`MergeView`（两侧都是编辑器）、`MarkdownView`（代码块）、
/// `HtmlView`（`<code>` 段）。另加两条直接写等宽角色的写法（自绘代码区的应用会这么用）。
///
/// ⚠ 退化方向与 `ST_NO_THREE` 相反：**漏判不会报错**，只会退化成系统等宽字体
/// （外观不统一，但仍可读可编辑）。所以本判据可以**宽松**——宁可多编 289 KB。
[[nodiscard]] auto target_uses_mono_font(const Manifest& manifest, const BuildOptions& options)
    -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "CodeEditor") || mentions_identifier(text, "Terminal") ||
           mentions_identifier(text, "DiffView") || mentions_identifier(text, "MergeView") ||
           mentions_identifier(text, "MarkdownView") || mentions_identifier(text, "HtmlView") ||
           text.find("FontRole::Monospace") != std::string_view::npos ||
           text.find("font_mono") != std::string_view::npos;
  });
}

/// 目标自己的源里是否用到**正文（比例）字体**（见 `build()` 的 `ST_NO_EMBEDDED_UI_FONT` 段）。
///
/// 内置 Inter Regular+Bold（共 ~830 KB）在**几乎任何**带文字的界面上都值得带——
/// 所以这里的判据故意宽松到“只要会用 `Text`/`Button`/`Label` 这类文字组件就算用”。
///
/// 为什么不像三维那样精确：Inter 没有“用不到”的场景，只有“完全不画字”的程序（服务器/錤标）；
/// 而那类程序本来就不会链接 `st/ui`，`src_text_text.cpp.o` 也进不了产物。
/// 留这条判据的意义在于**给出显式开关**：若某个应用确实想回到纯系统字体，
/// 可以在自己的目标上写 `ST_NO_EMBEDDED_UI_FONT`（契约测试钉着这一行为）。
[[nodiscard]] auto target_uses_text_ui(const Manifest& manifest, const BuildOptions& options)
    -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "Text") || mentions_identifier(text, "Button") ||
           mentions_identifier(text, "Label") || mentions_identifier(text, "dsl") ||
           mentions_identifier(text, "Component") || mentions_identifier(text, "Application") ||
           mentions_identifier(text, "WindowFrame") || mentions_identifier(text, "UiRoot");
  });
}

/// 按包图**自动裁剪**库级框架单元（按需编译）——对应 Go 的“没 import 的包不编”。
///
/// ## 它做什么
///
/// 从**目标自己的源**的 `#include` 起点算出包闭包（头 + 实现两侧都算，严口径），
/// 然后把“闭包外、且不是目标自己”的框架单元从编译集合里剔除。
///
/// ## 为何默认开
///
/// 全量编译 + 链接期裁剪的旧路径里，编译成本与应用用量无关：一个不碰
/// 3D/LSP/打包器的应用也要先把 `st/raster` 的 3D 部分、`st/lsp`、`st/pkg` 编一遍。
/// 实测（2026-11-23）每个应用可剔除 11~14% 的框架单元。
///
/// ## 安全阀（三道，缺一不可）
///
/// 1. **清单声明优先**：目标写了 `include_sources` 就完全跳过本函数
///    （清单是声明式的，人的意图高于推导）；
/// 2. **读不出就全留**：目标源读不到/展开失败/没有任何 `st/` include 时返回空，
///    即"不裁"——宁可多编，不可错裁；
/// 3. **`--no-auto-prune`**：显式关掉（见 `BuildOptions::auto_prune`）。
///
/// 裁错的失败模式是**链接期 undefined reference**（可见、可定位到符号），
/// 而不是静默错误——这是选在“黑名单”方向裁剪的理由。
///
/// 自注册组件（58 个 `ST_UI_COMPONENT_IMPL`）不进 include 图，但实测它们
/// **全部**落在 `st/ui` / `st/ui/components`，同属一个强连通分量且是任何 UI 应用
/// 的必经依赖——所以不会被本函数裁掉（由 `pkg_graph` 的用例钉住）。
[[nodiscard]] auto auto_prune_units(const Manifest& manifest, const BuildOptions& options,
                                    const std::vector<std::string>& candidates)
    -> std::vector<std::string> {
  if (!options.auto_prune) return candidates;
  // 安全阀 ①：清单显式声明了白名单 → 人的意图优先，不猜。
  if (const TargetSpec* spec = manifest.find_target(options.target);
      spec != nullptr && !spec->include_sources.empty()) {
    return candidates;
  }

  // 收集：目标自己的源（用于取 include 起点）与全部头文件（用于定包归属）。
  std::vector<std::string> app_sources;
  if (const TargetSpec* spec = manifest.find_target(options.target); spec != nullptr) {
    for (const auto& pattern : spec->sources) {
      auto matches = fs::expand_glob(manifest.directory, pattern);
      if (!matches) return candidates;  // 安全阀 ②：展开失败 → 不裁
      for (const auto& path : *matches) app_sources.push_back(path);
    }
  } else {
    return candidates;  // 没有目标（如整库构建）→ 不裁
  }
  if (app_sources.empty()) return candidates;

  // **应用自己的头文件也要算起点**（实测踩过一次，gbcode 链接失败）：
  // 应用常把框架头收敛在自己的 `.hpp` 里（`apps/gbcode/page.hpp` 就 include 了
  // `st/search/search.hpp`），而 `.cpp` 只 include 自己的 `page.hpp`。
  // 只扫 `.cpp` 会漏掉这类间接依赖 ⇒ `st/search` 被判“不需要”⇒
  // 链接报 `undefined symbol: st::search::enumerate`。
  //
  // 取**目标源同目录及其子目录**下的全部 `.hpp`（只多扫几个文件，代价可忽略；
  // 除 `.hpp` 外也收 `.h`/`.inl`，与 `target_matches_source` 的收录口径一致）。
  {
    std::set<std::string> directories;
    for (const auto& source : app_sources) {
      directories.insert(std::string(fs::parent(source)));
    }
    for (const auto& directory : directories) {
      const std::string relative = fs::relative_to(directory, manifest.directory);
      if (auto found = fs::expand_glob(manifest.directory, relative + "/**/*.hpp"); found) {
        for (const auto& path : *found) app_sources.push_back(path);
      }
      if (auto found = fs::expand_glob(manifest.directory, relative + "/**/*.h"); found) {
        for (const auto& path : *found) app_sources.push_back(path);
      }
    }
    std::ranges::sort(app_sources);
    app_sources.erase(std::unique(app_sources.begin(), app_sources.end()), app_sources.end());
  }

  // 头文件全表（**相对仓库根**的 posix 路径，如 `include/st/ui/button.hpp`）。
  //
  // ⚠ 必须归一成相对路径：`fs::expand_glob` 返回的是**绝对路径**，而
  // `package_of_unit` / `package_of_header` 只会认 `src/…`、`st/…` 这类前缀。
  // 拿绝对路径直接丢给它们，算出来的“包名”是 `D:/code/…/include/st/ui` 这种无意义值，
  // 与include 命中的 `st/ui` 永远对不上 ⇒ 闭包失真 ⇒ **整包误裁**。
  // 实测症状：链接报 `undefined symbol: st::ui::WebView::load_html`（整个
  // `st/ui/components` 被当成“未被需要”）。
  std::vector<std::string> headers;
  if (auto found = fs::expand_glob(manifest.directory, "include/st/**/*.hpp"); found) {
    for (const auto& path : *found) {
      headers.push_back(std::string(fs::relative_to(path, manifest.directory)));
    }
  }
  if (headers.empty()) return candidates;  // 安全阀 ②：连头都找不到 → 不裁
  // 候选单元同样归一成相对路径（`PackageGraph` 的包归属规则以相对路径为前提）。
  std::vector<std::string> relative_candidates;
  relative_candidates.reserve(candidates.size());
  for (const auto& path : candidates) {
    relative_candidates.push_back(std::string(fs::relative_to(path, manifest.directory)));
  }

  const auto read_includes = [&](const std::string& file) -> std::set<std::string> {
    std::set<std::string> result;
    const auto text = fs::read_text(file);
    if (!text.has_value()) return result;
    // 只认行首的 `#include "st/…"`：尖括号是系统/第三方，不进包图。
    //
    // ⚠ **不能先 `lex::strip_to_code` 再找**（这是个静默失效的坑，已踩过一次）：
    // 那个函数会把**字符串字面量一起糊掉**，而 `#include "st/x.hpp"` 的路径
    // 恰好就是一个字符串字面量——净化后变成 `#include ""`，于是提取结果恒为空，
    // 三道安全阀里的“目标一个 st/ 头都不引用 → 不裁”永远成立，
    // 按需编译**静默地一次也不生效**（现象：单元数完全不变，无任何告警）。
    //
    // 正确做法：按行扫，只认行首（允许前导空白）的 `#include "…"`——
    // 注释里的 `#include` 本来就不会出现在行首，因此不需要净化。
    static constexpr std::string_view kMarker = "#include \"";
    std::size_t line_begin = 0;
    while (line_begin < text->size()) {
      std::size_t line_end = text->find('\n', line_begin);
      if (line_end == std::string::npos) line_end = text->size();
      const std::string_view line(text->data() + line_begin, line_end - line_begin);
      std::size_t cursor = 0;
      while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) ++cursor;
      if (line.compare(cursor, kMarker.size(), kMarker) == 0) {
        const std::size_t begin = cursor + kMarker.size();
        const std::size_t end = line.find('"', begin);
        if (end != std::string_view::npos) {
          const std::string target(line.substr(begin, end - begin));
          if (target.starts_with("st/")) result.insert(target);
        }
      }
      line_begin = line_end + 1;
    }
    return result;
  };

  const auto graph = PackageGraph::build(headers, relative_candidates, read_includes);

  // include 起点：目标源里出现过的 `st/…` 头对应的包。
  std::set<std::string> roots;
  for (const auto& source : app_sources) {
    for (const auto& included : read_includes(source)) roots.insert(package_of_header(included));
  }
  roots.erase("");
  if (roots.empty()) return candidates;  // 安全阀 ②：目标一个 st/ 头都不引用 → 不裁

  const auto needed_packages = graph.closure(roots);
  const auto needed_units = graph.units_for(needed_packages);
  const std::set<std::string> keep(needed_units.begin(), needed_units.end());

  std::vector<std::string> pruned;
  std::vector<std::string> dropped;
  for (const auto& unit : candidates) {
    const std::string relative = fs::relative_to(unit, manifest.directory);
    // 只裁“框架单位”（`src/` 下的库源）：第三方源、目标自己的源、
    // 嵌入生成物（`build/<档>/embed/**`）一律保留。
    if (!relative.starts_with("src/")) {
      pruned.push_back(unit);
      continue;
    }
    if (keep.contains(relative)) {
      pruned.push_back(unit);
    } else {
      dropped.push_back(relative);
    }
  }
  if (!dropped.empty()) {
    // 打印明细：裁错时的症状是链接期 undefined reference，没有这份清单就没法定位
    // 到底是“推错了”还是“源码真的没引用”。用 `--no-auto-prune` 对照即可二分。
    ST_LOG_INFO("按需裁剪：目标 {} 剔除 {} / {} 个框架单元（包闭包 {} 个包）", options.target,
                dropped.size(), candidates.size(), needed_packages.size());
    for (const auto& unit : dropped) ST_LOG_DEBUG("  裁剪: {}", unit);
  }
  return pruned;
}

}  // namespace st::pkg
