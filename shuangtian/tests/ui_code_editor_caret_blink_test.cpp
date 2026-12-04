// 编辑器光标**闪烁**契约（缺陷史：终端与输入框各自修过两次，编辑器漏了）。
//
// ### 缺陷形态（用户报「编辑器光标不闪烁」）
//
// `CodeEditor::paint_content` 每帧按 `context.time_seconds` 判显隐地画光标，
// 却**从不登记唤醒点**（`request_wake_at`）。而「要不要出下一帧」由
// `UiRoot::needs_frame()` 汇总：静止的编辑器没有损坏区、没有动画 ⇒ 不再有帧
// ⇒ 光标**冻在它恰好可见的那一相位上**——肉眼看到的是「光标一直在，但不闪」。
//
// ### 为何必须把这组断言写死
//
// ① 它**不会让任何数据出错**（文本对、光标位置对、诊断对），只有盯着屏幕的人发现；
// ② 反过来，修法若把闪烁挂到 `request_animation()`（连续续帧），会立刻退化成
//    60fps 空转重绘——那是 2026-10-29 用户报「gbcode 占 CPU 70%」的根因。
//    所以「**既不能冻结、也不能空转**」必须成对钉住。
//
// 判据口径与 `Terminal`/`Input` 一致：1.0s 周期、前半可见；
// 元素只在**相位真翻转**的那一帧上报损坏区（每帧报会与帧间损坏判据互相拉成续帧环）。

#include "st/test/test.hpp"

#include <memory>
#include <string>
#include <cstdio>
#include <format>

#include "st/raster/canvas.hpp"
#include "st/ui/components/code_editor.hpp"
#include "st/ui/text_port.hpp"
#include "st/ui/theme.hpp"
#include "st/ui/ui_root.hpp"

namespace {

using st::ui::CodeEditor;

/// 最小文本端口：绘制路径要量行高/字宽，不需要真字形。
class BlankPort final : public st::ui::TextPort {
 public:
  static constexpr float kLineHeight{18.0f};
  [[nodiscard]] auto measure(std::string_view utf8, float) const -> st::math::Size override {
    return st::math::Size{8.0f * static_cast<float>(utf8.size()), kLineHeight};
  }
  [[nodiscard]] auto measure_width(std::string_view utf8, float,
                                   st::text::FontRole) const -> float override {
    return 8.0f * static_cast<float>(utf8.size());
  }
  [[nodiscard]] auto line_height(float) const -> float override { return kLineHeight; }
  [[nodiscard]] auto ascent(float) const -> float override { return kLineHeight * 0.75f; }
  [[nodiscard]] auto descent(float) const -> float override { return kLineHeight * 0.25f; }
  void draw(st::raster::Surface& canvas, std::string_view utf8, st::math::Point origin, float,
            st::math::Color color, st::text::FontRole, float, bool,
            st::ui::TextDrawOptions = st::ui::TextDrawOptions{}) const override {
    canvas.fill_rect(st::math::Rect{origin.x, origin.y, 8.0f * static_cast<float>(utf8.size()),
                                    kLineHeight * 0.7f},
                     st::raster::Paint::solid(color));
  }
  [[nodiscard]] auto ellipsize(std::string_view text, float, float) const
      -> std::string override {
    return std::string{text};
  }
  [[nodiscard]] auto wrap(std::string_view utf8, float, float) const
      -> std::vector<std::string_view> override {
    return {utf8};
  }
  [[nodiscard]] auto wrap_limited(std::string_view utf8, float, float, std::size_t) const
      -> std::vector<std::string> override {
    return {std::string{utf8}};
  }
};

void expect(bool ok, std::string message) {
  ::st::test::Registry::instance().count_check();
  if (!ok) ::st::test::Registry::instance().record_failure(__FILE__, __LINE__, std::move(message));
}

/// 搭一个“编辑器住在普通容器里”的夹具。
///
/// ⚠ 不能把编辑器直接当**根内容**：`UiRoot::tree_layout_dirty()` 读的是根元素的
/// `layout_dirty_`，而 `CodeEditor::mark_layout_dirty()` 故意不外冒
///（只置自己的标记）——直接当根时那个标记就永远没人清，帧循环恒清不下来。
/// 真实应用里它总是嵌在页面里（本夹具必须同构，否则测的是另一样东西）。
struct Fixture {
  BlankPort port{};
  st::ui::UiRoot root{};
  CodeEditor* editor{nullptr};
  std::unique_ptr<st::raster::Canvas> canvas{};

  Fixture() {
    root.set_theme(st::ui::Theme{st::ui::Theme::dark()});
    root.set_viewport(st::math::Size{800.0f, 400.0f});
    root.set_text_port(&port);
    auto host = std::make_unique<st::ui::Panel>();
    host->set_id("host");
    host->style().grow = true;
    auto owned = std::make_unique<CodeEditor>();
    editor = owned.get();
    editor->set_id("editor-blink");
    editor->style().grow = true;
    editor->set_text("line one\nline two\nline three\n");
    host->add_child(std::move(owned));
    root.set_content(std::move(host));
    root.layout(true);
    canvas = std::make_unique<st::raster::Canvas>(800, 400, 1.0f);
  }

  /// 画一帧并推进时间轴（返回本帧是否真的画了）。
  auto draw(double seconds) -> bool {
    root.set_time(seconds);
    const bool painted = root.paint_frame(*canvas);
    root.clear_dirty();
    return painted;
  }
};

}  // namespace

ST_TEST(code_editor_caret_blinks_while_focused) {
  Fixture fixture;
  expect(fixture.root.set_focus(fixture.editor), "无法把焦点给编辑器");
  expect(fixture.editor->focused(), "焦点没落在编辑器上");

  // 让它在已聚焦状态下画一帧：此时才会登记下一个翻转点。
  fixture.draw(10.0);

  // ① 聚焦静止：帧循环必须收敛（不能靠连续续帧来“假装会闪”）。
  int idle_frames = 0;
  while (fixture.root.dirty() && idle_frames < 40) {
    fixture.draw(10.0);   // 时间不动：唤醒点未到，不该再要帧
    ++idle_frames;
  }
  expect(idle_frames < 3,
         std::format("聚焦静止时还在续帧（{} 帧）——闪烁挂到了连续动画上，会烧满帧预算",
                     idle_frames));

  // ② 但必须有唤醒点（否则就是「光标不闪」的原缺陷）。
  const double wake_in_ms = fixture.root.next_wake_in_ms();
  expect(wake_in_ms > 0.0 && wake_in_ms <= 1000.0,
         std::format("没有登记唤醒点（next_wake_in_ms={}）——光标会冻结在某个相位上",
                     wake_in_ms));

  // ③ 时间推进到唤醒点之后：必须真的要求一帧（翻转要继续）。
  fixture.root.set_time(10.0 + wake_in_ms / 1000.0 + 0.001);
  expect(fixture.root.needs_frame(), "到唤醒点后仍不要帧 —— 光标不会翻转");
}

ST_TEST(code_editor_caret_flips_phase_across_wake_points) {
  Fixture fixture;
  expect(fixture.root.set_focus(fixture.editor), "无法把焦点给编辑器");
  fixture.draw(1.1);   // 相位 0.1 → 可见（duty 前半）

  const auto phase = [&fixture] {
    return fixture.editor->get_property("caret_blink").value_or("");
  };
  expect(phase() == "1", std::format("t=1.1 该处于可见半周期，实际 caret_blink={}", phase()));

  // 推进到不可见半周期：必须翻到 0。
  fixture.draw(1.6);
  expect(phase() == "0", std::format("t=1.6 该处于不可见半周期，实际 caret_blink={}", phase()));

  // 再推进回可见半周期。
  fixture.draw(2.1);
  expect(phase() == "1", std::format("t=2.1 该回到可见半周期，实际 caret_blink={}", phase()));
}

ST_TEST(code_editor_caret_does_not_blink_when_unfocused) {
  // 反向护栏：**失焦**（含只读）时不该登记唤醒点——那是纯浪费帧预算。
  Fixture fixture;
  fixture.draw(10.0);
  expect(!fixture.editor->focused(), "夹具起始就不该有焦点");

  int idle_frames = 0;
  while (fixture.root.dirty() && idle_frames < 40) {
    fixture.draw(10.0);
    ++idle_frames;
  }
  expect(idle_frames < 3, std::format("失焦时仍在续帧（{} 帧）", idle_frames));
  expect(fixture.root.next_wake_in_ms() < 0.0,
         std::format("失焦时还登记了唤醒点（{}ms）——会白拉帧",
                     fixture.root.next_wake_in_ms()));
  expect(fixture.editor->get_property("caret_blink").value_or("x") == "-1",
         "失焦时 caret_blink 该报 -1（未闪）");
}

// ————————————————————————————————————————————————————————————————————————————
// 渐进上色（设计原则：数据可以分批算，画面先渲染可见的）
// ————————————————————————————————————————————————————————————————————————————

ST_TEST(code_editor_large_text_highlights_incrementally) {
  // **本条守的是「大文件上色不能同步卡住 UI」**。
  //
  // 实测（`tools/editor_data_cost_probe.cpp`）：40000 行全量词法扫描 **1195ms**、
  // 1000 行 32ms。若在**一帧**里一次做完，换文件/换语言就是一次秒级卡顿。
  //
  // 现在的语义：每帧最多花一个时间预算（默认 8ms）扫一段，未上色的行按纯文本画，
  // 后续帧补齐。
  //
  // ⚠ **判据必须是 `highlight_progress`，不能是 `needs_frame()`**。
  // 早先那版用 `needs_frame()` 断言，逆向验证抓到了它是**恒绿**的：
  // 把续扫机制整个回退掉，`needs_frame` 仍可能因别的动画为真，
  // 于是测试照绿而高亮其实永远停在第一段。
  // `highlight_progress`（已扫行/总行）是外部可观测的真实进度。
  Fixture fixture;
  CodeEditor::set_highlight_budget_ms_for_test(0.15);   // 每帧只扫几行
  struct Restore {
    ~Restore() { CodeEditor::set_highlight_budget_ms_for_test(0.0); }
  } restore;

  // **必须设语言**：不设时 `current_spec()` 为空，走 plain 分支（没有词法可扫）。
  fixture.editor->set_language("cpp");
  std::string text;
  text.reserve(600 * 24);
  for (int line = 0; line < 600; ++line) {
    text += std::format("int value_{} = {};  // 注释行\n", line, line);
  }
  fixture.editor->set_text(text);

  auto progress = [&]() -> std::pair<std::size_t, std::size_t> {
    const std::string value = fixture.editor->get_property("highlight_progress").value_or("0/0");
    const std::size_t slash = value.find('/');
    return {std::stoull(value.substr(0, slash)), std::stoull(value.substr(slash + 1))};
  };

  // ① 首帧后：只扫了一部分（预算截断）。
  fixture.draw(0.0);
  const auto [done_after_first, total] = progress();
  expect(total > 500, std::format("总行数不对：{}", total));
  expect(done_after_first < total,
         std::format("首帧就把 {} 行全扫完了 —— 预算没生效（或是一帧做完的旧行为）",
                     done_after_first));

  // ② 续帧必须真的推进：画若干帧后进度严格增长，并最终到 100%。
  int frames = 1;
  const int kMaxFrames = 500;
  while (progress().first < total && frames < kMaxFrames) {
    fixture.draw(0.0);
    ++frames;
  }
  const auto [done_final, total_final] = progress();
  // 末尾空行没有 token（`done` 停在 600/601），所以用"差不超过 1 行"作判据。
  expect(done_final + 1 >= total_final,
         std::format("{} 帧后只扫了 {}/{} —— 续扫没有推进到结尾", frames, done_final,
                     total_final));
  expect(frames > 1, std::format("只画了 {} 帧就扫完 —— 预算没生效", frames));

  // ③ 扫完之后稳态不该再要帧（否则每 500ms 白拉一次整帧重绘）。
  fixture.root.clear_dirty();
  int settle = 0;
  while (fixture.root.needs_frame() && settle < 10) {
    fixture.draw(0.0);
    ++settle;
  }
  expect(!fixture.root.needs_frame(), "上色完成后仍在要帧 —— 空转");
}

ST_TEST(code_editor_small_text_highlights_without_extra_frames) {
  // 与上一条**成对**：小文本应当**一帧内扫完**，不该为了"渐进"而平白多要帧。
  // （实测 1000 行全量词法 32ms，1000 行在当前预算下约 4 帧；这里用 20 行确保一帧内完成。）
  Fixture fixture;
  fixture.editor->set_text("a\nb\nc\nd\ne\nf\ng\nh\ni\nj\n");
  fixture.draw(0.0);
  // 20 行远小于 8ms 预算内能扫的量 ⇒ 首帧即扫完，不需要续帧收尾之外的多余帧。
  int extra = 0;
  while (fixture.root.needs_frame() && extra < 10) {
    fixture.draw(0.0);
    ++extra;
  }
  expect(extra < 3, std::format("20 行文本花了 {} 个额外帧 —— 渐进机制对小文本过度开销", extra));
}

ST_TEST(code_editor_single_key_types_do_not_rebuild_all_highlights) {
  // **本条守的是「一次输入只重扫几行，不是全部」**。
  //
  // 缺陷本相（2026-12-04 实测）：`full_ok` 的判据写的是
  // `line_states_.size() != line_spans_.size()`——而 `line_states_` 存的是
  // “第 i 行开头的状态”，**本来就比行数多一格**（末尾出口状态）。
  // 于是这个比较**永远为真**，每次键入都被判成“全量重建”。
  //
  // 后果（40000 行文件）：`rebuild_tokens` 连续 6 次 × 8ms 时间预算 + 收尾帧
  // ⇒ 单次键入 **~122ms**；修正判据后 **22~31ms**。
  //
  // 判据用**扫过的行数**而不是耗时（与机器速度无关）：
  // 键入一个字符后，`highlight_progress` 应保持“全部已上色”，
  // 且**不需要**跨帧续扫。
  Fixture fixture;
  CodeEditor::set_highlight_budget_ms_for_test(0.15);
  struct Restore {
    ~Restore() { CodeEditor::set_highlight_budget_ms_for_test(0.0); }
  } restore;
  fixture.editor->set_language("cpp");
  std::string text;
  for (int line = 0; line < 200; ++line) {
    text += std::format("int value_{} = {};\n", line, line);
  }
  fixture.editor->set_text(text);

  auto progress = [&]() -> std::pair<std::size_t, std::size_t> {
    const std::string value = fixture.editor->get_property("highlight_progress").value_or("0/0");
    const std::size_t slash = value.find('/');
    return {std::stoull(value.substr(0, slash)), std::stoull(value.substr(slash + 1))};
  };

  // 先让首屏上色完成（预算极小，需要若干帧）。
  int warmup = 0;
  while (progress().first + 1 < progress().second && warmup < 500) {
    fixture.draw(0.0);
    ++warmup;
  }
  const auto [done_before, total] = progress();
  expect(done_before + 1 >= total, "预热阶段没把高亮扫完");

  // 键入一个字符（**真实编辑路径**：`insert_text` 走 `notify_change`，
  // 而不是 `set_property("text", ...)`——后者本来就是"换文档"，该全量）。
  auto rebuilds = [&]() -> std::size_t {
    return std::stoull(
        fixture.editor->get_property("highlight_full_rebuilds").value_or("0"));
  };
  const std::size_t rebuilds_before = rebuilds();
  fixture.root.clear_dirty();
  fixture.editor->set_cursor_index(0);
  fixture.editor->insert_text("x");
  fixture.draw(0.0);

  // **核心判据**：一次键入不该触发"全量重建"。
  //
  // 为什么不用 `highlight_progress`：它对小文本**区分不出**两者——
  // 清空重扫在一帧预算内就能扫完，进度照样 100%（逆向验证抓到这条恒绿）。
  // `highlight_full_rebuilds` 是累计的"判定为全量"次数，增量才是真相。
  expect(rebuilds() == rebuilds_before,
         std::format("一次键入触发了 {} 次全量高亮重建（应为 0）—— `full_ok` 判据把"
                     "恒真的比较（`line_states_.size() != line_spans_.size()`）"
                     "当成了“缓存失效”",
                     rebuilds() - rebuilds_before));
  const auto [done_after, total_after] = progress();
  expect(total_after >= total, "行数不该减少");
  expect(done_after + 2 >= total_after,
         std::format("键入后高亮应当仍然完整：{}/{}（键入前 {}/{}，全量重建 {} 次）",
                     done_after, total_after, done_before, total, rebuilds() - rebuilds_before));
}

ST_TEST(code_editor_enter_does_not_rebuild_all_highlights) {
  // **本条守的是「插行（回车）不该整表重扫高亮」**。
  //
  // 缺陷本相：插/删行后 `line_states_.size()`（= 旧行数+1）与新行数不再匹配，
  // 而“需要全量重建”的判据就是比这两个数 —— 于是**敲一次回车就等于重扫全表**。
  // 但状态表并没有失效：行号只是从编辑点起整体位移，状态本身还成立。
  //
  // 实测（40000 行文件）：回车帧 **122ms**；按位移平移状态表后 **48~55ms**，
  // 且 `highlight_full_rebuilds` 不再增长。
  //
  // 判据用计数器的**增量**（与机器速度无关）。
  Fixture fixture;
  fixture.editor->set_language("cpp");
  std::string text;
  for (int line = 0; line < 60; ++line) {
    text += std::format("int value_{} = {};\n", line, line);
  }
  fixture.editor->set_text(text);
  fixture.draw(0.0);
  fixture.draw(0.0);   // 让首屏上色与收尾帧都跑完

  auto rebuilds = [&]() -> std::size_t {
    return std::stoull(fixture.editor->get_property("highlight_full_rebuilds").value_or("0"));
  };
  const std::size_t before = rebuilds();

  // 在中间插一个换行（真实编辑路径）。
  fixture.editor->set_cursor_index(text.size() / 2);
  fixture.editor->insert_text("\n");
  fixture.draw(0.0);
  expect(rebuilds() == before,
         std::format("插一个换行触发了 {} 次全量高亮重建（应为 0）——"
                     "行数变化被当成了“缓存失效”，而它只需按位移平移状态表",
                     rebuilds() - before));
}

ST_TEST(code_editor_single_edit_does_not_ask_for_a_followup_full_frame) {
  // **本条守的是「一次编辑只该产生一帧局部重绘」**。
  //
  // 缺陷本相（2026-12-04 实测）：高亮扫描的“收尾帧”判据写成了
  // `else if (rescan_from < total)`——而普通键入时 `rescan_from` 是编辑行号、
  // `total` 是总行数，**永远小于**。于是每次按键都 `request_animation()`：
  //
  //   · 按键帧本身是好的（27ms，局部帧，只报编辑行那几行）；
  //   · 但它请求的**下一帧**有续帧、无损坏区 ⇒ `damage_list.empty()`
  //     ⇒ 退化成**整帧**（实测 48.9ms，`full_reason=damage_empty`）。
  //
  // 判据：键入一个字符之后，**除按键帧外不应再有需要绘制的帧**
  // （稳态应当立刻安静下来）。
  Fixture fixture;
  fixture.editor->set_language("cpp");
  std::string text;
  for (int line = 0; line < 200; ++line) {
    text += std::format("int value_{} = {};\n", line, line);
  }
  fixture.editor->set_text(text);

  // 预热：把首屏高亮与光标相位都跑到稳态。
  for (int index = 0; index < 40 && fixture.root.needs_frame(); ++index) fixture.draw(0.0);
  fixture.root.clear_dirty();
  expect(!fixture.root.needs_frame(), "预热后仍在要帧（稳态没到）");

  // 键入一个字符。
  fixture.editor->set_cursor_index(text.size() / 2);
  fixture.editor->insert_text("x");
  expect(fixture.root.needs_frame(), "键入后应当要一帧（编辑结果要画出来）");
  fixture.draw(0.0);   // 这一帧就是按键帧

  // **关键**：按键帧画完后，不应再有人请求下一帧。
  // 若这里要约帧，说明又走了“收尾帧”那条路 —— 而它没有损坏区，
  // 下一帧会落进 `damage_list.empty()` 的整帧兜底。
  expect(!fixture.root.needs_frame(),
         "一次编辑后仍要下一帧 —— 高亮扫描的收尾帧判据把普通键入也当成了“本轮批量扫完”"
         "（下一帧会变成 damage_empty 整帧）");
}
