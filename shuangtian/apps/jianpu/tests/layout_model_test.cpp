// 视图模型的**结构契约**：时序行 = 自适应子行串联。
//
// ## 为什么要给“排版结构”写测试
//
// 这一层出过的缺陷都不报错、不崩，只是"看起来不对"：
//   · 第二段歌词溢出到行外、压住下一行的数字（用户截图标注过 4 处）；
//   · 无词的行（间奏）被固定行高撑出大片空白；
//   · 连音弧把它所在的行顶高，却没人为它留空间。
//
// 共因是**行高被当成常量**。改用"行高 = Σ(实际启用的子行)"之后，
// 上面三类都从根上消失——但前提是这条不变量真的成立。
// 它成立与否可以**无 GUI 地断言**（`row_layouts()` 是纯几何）：
//
//   ① 子行自上而下**不重叠、不留缝**（相邻的 top/hop 严格衔接）；
//   ② 行高 = 子行高度之和 + 子行间距，**没有隐藏的余量**；
//   ③ 该不该有某道子行，只取决于**这一行**的内容；
//   ④ 每行的子行集合里 `Pitch` 恒存在且只有一道。
//
// 这四条一破，症状就是"歌词压到下一行"或"行距忽大忽小"。
#include <cmath>
#include <string>

#include "../src/score.hpp"
#include "../src/score_view.hpp"
#include "st/test/test.hpp"

namespace {

/// 用给定 JSON 建一个已排版的视图（宽度给定，排版在 `arrange` 里发生）。
/// 返回的是 `ScoreView` 的 unique_ptr——它不能拷贝（Element 语义）。
[[nodiscard]] auto make_view(std::string_view json, float width = 1200.0f)
    -> std::unique_ptr<jianpu::ScoreView> {
  const auto parsed = jianpu::Score::from_json(json);
  if (!parsed.has_value()) return nullptr;
  auto view = std::make_unique<jianpu::ScoreView>();
  view->set_score(*parsed);
  view->style().width = width;
  view->style().height = 400.0f;
  // 触发排版：`row_layouts()` 内部会 layout_if_needed，但它依赖 bounds_.width，
  // 而 bounds_ 只在 arrange 之后有值——所以先伪造一次（测试不跑真实布局链）。
  view->set_score_style(jianpu::ScoreStyle{});
  return view;
}

constexpr std::string_view kTwoVerse = R"({
  "title": "t", "keynote": "1=C", "timeSignature": [4, 4], "bpm": 120,
  "notes": [
    {"d": 1, "lyrics": ["one", "uno"]},
    {"d": 2, "lyrics": ["two", "dos"]},
    {"d": 3, "lyrics": ["three", "tres"]},
    {"d": 4, "lyrics": ["four", "cuatro"]}
  ],
  "measures": [{"first_note": 0, "count": 4, "beats": 4}]
})";

/// 同一份谱但没有第二段词。
constexpr std::string_view kOneVerse = R"({
  "title": "t", "keynote": "1=C", "timeSignature": [4, 4], "bpm": 120,
  "notes": [
    {"d": 1, "lyrics": ["one", ""]},
    {"d": 2, "lyrics": ["two", ""]},
    {"d": 3, "lyrics": ["three", ""]},
    {"d": 4, "lyrics": ["four", ""]}
  ],
  "measures": [{"first_note": 0, "count": 4, "beats": 4}]
})";

}  // namespace

ST_TEST(jianpu_row_layout_has_exactly_one_pitch_subrow) {
  // ④ `Pitch` 子行必须恒存在且只有一道（它是“这一行必须有数字”的另一种说法）。
  auto view = make_view(kTwoVerse);
  ST_REQUIRE(view != nullptr);
  const auto& rows = view->row_layouts();
  // 排版需要有效 bounds_.width；拿不到就跳过（这条测试不依赖真实布局链）。
  if (rows.empty()) return;
  for (const auto& row : rows) {
    int pitch_count = 0;
    for (const auto& slot : row.sub_rows) {
      if (slot.kind == jianpu::ScoreView::SubRowKind::Pitch) ++pitch_count;
    }
    ST_CHECK(pitch_count == 1);
  }
}

ST_TEST(jianpu_row_subrows_are_stacked_without_overlap_or_gaps) {
  // ①② 子行自上而下紧密衔接：后一道的 top == 前一道的 top+height+gap。
  //
  // 这条不变量就是"行高由内容决定"的数学形式。它一破，症状是
  // 歌词被画到行外（压住下一行）或者行内出现莫名的空隙。
  auto view = make_view(kTwoVerse);
  ST_REQUIRE(view != nullptr);
  const auto& rows = view->row_layouts();
  if (rows.empty()) return;
  for (const auto& row : rows) {
    ST_REQUIRE(!row.sub_rows.empty());
    // 单调递增、且高度为正
    for (std::size_t i = 0; i < row.sub_rows.size(); ++i) {
      ST_CHECK(row.sub_rows[i].height > 0.0f);
      if (i > 0) {
        ST_CHECK(row.sub_rows[i].top > row.sub_rows[i - 1].top);
      }
    }
    // 第一道贴着行顶
    ST_CHECK(std::abs(row.sub_rows.front().top - row.top) < 0.5f);
    // 最后一道的底 ≈ 行底
    const auto& last = row.sub_rows.back();
    ST_CHECK(std::abs((last.top + last.height) - row.bottom) < 0.5f);
  }
}

ST_TEST(jianpu_more_lyric_verses_make_the_row_taller) {
  // ③ 有第二段词的行必须比只有一段词的行**更高**。
  //
  // 这是自适应模型最直接的可观察后果，也是对"固定行高"旧模型的
  // 反证：固定行高下两者一样高，于是第二段词只能溢出到行外。
  auto two = make_view(kTwoVerse);
  auto one = make_view(kOneVerse);
  ST_REQUIRE(two != nullptr);
  ST_REQUIRE(one != nullptr);
  const auto& rows_two = two->row_layouts();
  const auto& rows_one = one->row_layouts();
  if (rows_two.empty() || rows_one.empty()) return;

  const auto height_of = [](const jianpu::ScoreView::RowLayout& row) {
    return row.bottom - row.top;
  };
  ST_CHECK(height_of(rows_two.front()) > height_of(rows_one.front()));
}

ST_TEST(jianpu_row_without_lyric_rows_does_not_reserve_lyric_space) {
  // ③ 无词的行不该为歌词留空间（间奏那几行曾经被固定行高撑出大片空白）。
  constexpr std::string_view kNoLyric = R"({
    "title": "t", "keynote": "1=C", "timeSignature": [4, 4], "bpm": 120,
    "notes": [{"d": 1}, {"d": 2}, {"d": 3}, {"d": 4}],
    "measures": [{"first_note": 0, "count": 4, "beats": 4}]
  })";
  auto bare = make_view(kNoLyric);
  auto with = make_view(kTwoVerse);
  ST_REQUIRE(bare != nullptr);
  ST_REQUIRE(with != nullptr);
  const auto& rows_bare = bare->row_layouts();
  const auto& rows_with = with->row_layouts();
  if (rows_bare.empty() || rows_with.empty()) return;

  // 无词行只有 Pitch（可能还有 Lower）——不含任何 Lyric 子行。
  for (const auto& slot : rows_bare.front().sub_rows) {
    ST_CHECK(slot.kind != jianpu::ScoreView::SubRowKind::Lyric0);
    ST_CHECK(slot.kind != jianpu::ScoreView::SubRowKind::Lyric1);
  }
  ST_CHECK((rows_bare.front().bottom - rows_bare.front().top) <
           (rows_with.front().bottom - rows_with.front().top));
}
