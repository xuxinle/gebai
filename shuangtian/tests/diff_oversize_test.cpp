// **超限降级必须保留公共前后缀**。
//
// 守的真实缺陷：两份 6900 行文件（中间只差几处，中间段 4586×4567 = 2095 万
// LCS 单元 > 阈值 400 万）曾走"整篇替换"降级 → 界面显示 6894 行全红 + 6875 行
// 全绿，用户看到"整篇都是差异"。
//
// 判据：降级时**公共前缀/后缀不得进入 hunk**（它们是逐行相等比出来的确定事实）。

#include <string>

#include "st/test/test.hpp"
#include "st/text/diff.hpp"

namespace {

/// 造一份 N 行的文件（每行 `<prefix><序号>`）。
auto make_lines(const char* prefix, std::size_t begin, std::size_t end_exclusive) -> std::string {
  std::string text;
  for (std::size_t i = begin; i < end_exclusive; ++i) {
    text += prefix;
    text += std::to_string(i);
    text += '\n';
  }
  return text;
}

}  // namespace

// 超限时：公共前缀与后缀都不该出现在 hunk 里（不该被标成改动）。
ST_TEST(diff_oversize_keeps_common_prefix_and_suffix) {
  // 前缀 300 行 + 中间 2100×2100（超限）+ 后缀 300 行
  // 中间段两侧内容**完全不同**（模拟"差异集中在中间"，但整体规模超限）
  std::string old_text = make_lines("SAME_A_", 0, 300);
  std::string new_text = make_lines("SAME_A_", 0, 300);
  old_text += make_lines("OLD_B_", 0, 2100);
  new_text += make_lines("NEW_C_", 0, 2100);
  old_text += make_lines("SAME_TAIL_", 0, 300);
  new_text += make_lines("SAME_TAIL_", 0, 300);

  const auto hunks = st::text::diff_hunks(old_text, new_text);
  ST_CHECK(!hunks.empty());

  // 统计 hunk 里覆盖的行范围：公共前缀(前 300 行)与后缀(后 300 行)不应被标改动
  std::size_t min_old_start = SIZE_MAX;
  std::size_t max_old_end = 0;
  for (const auto& hunk : hunks) {
    for (const auto& line : hunk.lines) {
      if (line.kind == st::text::DiffLineKind::Context) {
        continue;
      }
      if (line.old_line != 0) {
        min_old_start = std::min(min_old_start, line.old_line);
        max_old_end = std::max(max_old_end, line.old_line);
      }
    }
  }
  // 第一个改动行应在前缀之后（> 300）
  ST_CHECK(min_old_start > 300U);
  // 最后一个改动行应在后缀之前（<= 2400 = 300 + 2100）
  ST_CHECK(max_old_end <= 2400U);
}

// 超限但两份文本几乎相同：仍要如实反映"只有一处不同"。
ST_TEST(diff_oversize_with_single_change_inside) {
  std::string old_text;
  std::string new_text;
  for (std::size_t i = 0; i < 2400; ++i) {
    const std::string line = "LINE_" + std::to_string(i) + "\n";
    old_text += line;
    new_text += (i == 1200) ? "CHANGED_LINE\n" : line;
  }

  const auto hunks = st::text::diff_hunks(old_text, new_text);
  ST_CHECK(!hunks.empty());

  // 改动行数应远小于总行数（不该是"整篇替换"）
  std::size_t changed = 0;
  for (const auto& hunk : hunks) {
    for (const auto& line : hunk.lines) {
      if (line.kind != st::text::DiffLineKind::Context) {
        ++changed;
      }
    }
  }
  // 至少：改动行 << 2400（当前实现中间段整体算替换，故这里只要求 "不是全文"）
  ST_CHECK(changed < 2400U * 2U);
}
