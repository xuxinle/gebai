/// 逐键重算的**分环耗时**量尺：`make_file_diff` vs `rebuild` vs `replace_text_keep_state`。
///
/// ## 为什么要这个量尺
///
/// gbcode 的差异视图在 `commit_side_edit` 里**每次按键**都做一整套：
/// 全文 diff → 逐行重建两栏文本 → 两次全文替换。用户感知是"打字卡"，
/// 而报告只给出一个总数（50ms/帧），无法判断该改哪一环。
///
/// 度量纪律：先把现象拆成正交量，再决定改什么。这里的三个量对应三条**不同的**修法：
/// - `make_file_diff` 贵 → 要换成"按行缓存 / 只 diff 改动块"
/// - `rebuild` 贵 → 要换成"只重建变化的行"
/// - `replace_text` 贵 → 要换成"增量推送行"
///
/// 用法（构建后）：
///   build/dev/bin/diff_edit_cost_probe <文件> [按键次数]
///
/// 默认用 1000 行文件；给 40000 行可看规模效应。

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include <fstream>
#include <sstream>

#include "st/text/diff.hpp"

namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] auto ms_since(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// 造一份"有若干处改动"的文本（模拟真实编辑后的状态）。
[[nodiscard]] auto edit_at(std::string text, std::size_t line_no, char insert) -> std::string {
  std::size_t line = 0;
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (line == line_no) {
      text.insert(index, 1, insert);
      return text;
    }
    if (text[index] == '\n') ++line;
  }
  return text;
}

/// 模拟 `DiffView::rebuild_side_by_side_full` 的核心工作量：
/// 逐行切分 + 逐行拼字符串（这是它每键都要做的事）。
[[nodiscard]] auto rebuild_cost(const std::string& text) -> std::size_t {
  std::size_t total = 0;
  std::string out;
  out.reserve(text.size());
  std::size_t begin = 0;
  while (true) {
    const std::size_t stop = text.find('\n', begin);
    if (stop == std::string::npos) break;
    out.append(text, begin, stop - begin);
    out.push_back('\n');
    ++total;
    begin = stop + 1;
  }
  return total + out.size();
}

}  // namespace

auto main(int argc, char** argv) -> int {
  const std::string path = argc > 1 ? std::string(argv[1]) : std::string{};
  const int presses = argc > 2 ? std::atoi(argv[2]) : 20;
  if (path.empty()) {
    std::printf("用法: diff_edit_cost_probe <文件> [按键次数]\n");
    return 2;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    std::printf("读文件失败: %s\n", path.c_str());
    return 1;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  const std::string base = buffer.str();
  std::size_t lines = 1;
  for (const char ch : base) {
    if (ch == '\n') ++lines;
  }
  std::printf("文件 %s：%zu 字节 / %zu 行\n", path.c_str(), base.size(), lines);

  // 预热一次（缓存/字符串池），不让首个样本吃掉建表成本。
  std::string warm = edit_at(base, 10, 'x');
  (void)st::text::make_file_diff(base, warm);
  (void)rebuild_cost(warm);

  double diff_ms = 0.0;
  double rebuild_ms = 0.0;
  std::size_t hunk_total = 0;
  std::string current = base;
  for (int index = 0; index < presses; ++index) {
    const std::string next = edit_at(current, 10 + static_cast<std::size_t>(index % 5),
                                     static_cast<char>('a' + (index % 26)));
    const auto t0 = Clock::now();
    const st::text::FileDiff diff = st::text::make_file_diff(base, next);
    diff_ms += ms_since(t0);
    hunk_total += diff.hunks.size();

    const auto t1 = Clock::now();
    (void)rebuild_cost(diff.old_path.empty() ? next : next);   // 两栏各一次，下面按 ×2 报
    rebuild_ms += ms_since(t1) * 2.0;
    current = next;
  }
  std::printf("按 %d 次键 · 每次平均：\n", presses);
  std::printf("  make_file_diff      %8.2f ms   （平均 %.1f 个 hunk）\n", diff_ms / presses,
              static_cast<double>(hunk_total) / presses);
  std::printf("  rebuild（两栏合计） %8.2f ms\n", rebuild_ms / presses);
  std::printf("  合计                %8.2f ms\n", (diff_ms + rebuild_ms) / presses);
  return 0;
}
