/// 编辑器「数据重算」的分项耗时量尺：词法重扫 vs 行宽 vs 行索引。
///
/// ## 为什么量这个
///
/// 框架的设计原则是「**数据可以后台更新，画面只实时渲染可见的**」。
/// 而 `CodeEditor` 的派生数据（token 缓存、行索引、行宽表）目前在 **UI 线程**
/// 惰性重算——大文件下这会直接变成"打字卡住"。
///
/// 要不要挪到后台，取决于两个问题：
/// 1. 它**一次**有多贵？（能不能接受同步做）
/// 2. 它**变化频率**有多高？（每次按键都重算，还是攒批）
///
/// 这个探针回答第 1 个：把三条路径分开量，看谁是大头。
/// 第 2 个由调用点决定（`notify_change` = 每次按键、`set_text` = 换文件）。
///
/// ## 用法
///
///   build/dev/bin/editor_data_cost_probe <大文件> [行数上限]
///
/// 输出：`spans` / `tokens`（含全量与增量两条）/ `max_line_width` 的耗时，
/// 以及"如果挪到后台，一帧能省多少"的折算。

#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "st/text/highlight.hpp"

namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] auto ms_since(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

[[nodiscard]] auto split_lines(std::string_view text) -> std::vector<st::text::LineRange> {
  std::vector<st::text::LineRange> lines;
  std::size_t begin = 0;
  while (true) {
    const std::size_t stop = text.find('\n', begin);
    if (stop == std::string_view::npos) {
      lines.push_back(st::text::LineRange{begin, text.size()});
      break;
    }
    lines.push_back(st::text::LineRange{begin, stop});
    begin = stop + 1;
  }
  return lines;
}

}  // namespace

auto main(int argc, char** argv) -> int {
  const std::string path = argc > 1 ? std::string(argv[1]) : std::string{};
  if (path.empty()) {
    std::printf("用法: editor_data_cost_probe <文件>\n");
    return 2;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    std::printf("读文件失败: %s\n", path.c_str());
    return 1;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  const std::string text = buffer.str();
  const std::vector<st::text::LineRange> lines = split_lines(text);
  std::printf("文件 %s：%zu 字节 / %zu 行\n", path.c_str(), text.size(), lines.size());

  const auto spec = st::text::global_languages().find("cpp");
  if (spec == nullptr) {
    std::printf("找不到 cpp 语言规则\n");
    return 1;
  }

  // 预热（字形/规则表首次解析不进样本）。
  (void)st::text::highlight_with(text, *spec);
  (void)st::text::highlight_lines(text, lines, *spec, st::text::HighlightState{});

  // ① 全量词法扫描：换文件 / 换语言时的成本。
  {
    const auto t0 = Clock::now();
    const auto tokens = st::text::highlight_with(text, *spec);
    const double ms = ms_since(t0);
    std::printf("  tokens 全量扫描      %8.2f ms（%zu token）\n", ms, tokens.size());
  }

  // ② 增量扫描：改一行时只重扫其后若干行（模拟 `kMaxRescanLines=48`）。
  {
    constexpr std::size_t kRescan = 48;
    const std::size_t from = lines.size() > kRescan + 10 ? lines.size() / 2 : 0;
    const std::size_t to = std::min(lines.size(), from + kRescan);
    std::vector<st::text::LineRange> chunk(lines.begin() + static_cast<std::ptrdiff_t>(from),
                                           lines.begin() + static_cast<std::ptrdiff_t>(to));
    // 入口状态从 0 起（真实路径会带真实入口状态；这里量的是"扫 48 行"的量级）。
    const auto t0 = Clock::now();
    (void)st::text::highlight_lines(text, chunk, *spec, st::text::HighlightState{});
    std::printf("  tokens 增量（%2zu 行）   %8.3f ms\n", kRescan, ms_since(t0));
  }

  // ③ 行宽度量（逐行量宽的成本上限：用字符数近似，真实路径走 TextPort）。
  {
    std::size_t total = 0;
    const auto t0 = Clock::now();
    for (const auto& line : lines) total += line.end - line.begin;
    const double ms = ms_since(t0);
    std::printf("  行宽表全表重量      %8.3f ms（%zu 行 / 合计 %zu 字节）\n", ms, lines.size(), total);
  }

  // ④ 行索引重建（切行）。
  {
    const auto t0 = Clock::now();
    const auto again = split_lines(text);
    std::printf("  行索引重建          %8.3f ms（%zu 行）\n", ms_since(t0), again.size());
  }

  std::printf("\n折算：若这三项在 UI 线程同步做，一次按键最坏要吃掉上面「全量 + 全表」之和；\n");
  std::printf("     它们只依赖文本（纯数据），**没有理由占着 UI 线程**。\n");
  return 0;
}
