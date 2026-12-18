#include "st/ui/text/text_view.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace st::ui {

namespace {

/// 合并窗口：同一 `merge_key` 的连续编辑在此毫秒内合并成一步撤销。
constexpr std::int64_t kMergeWindowMs = 700;

}  // namespace

auto count_newlines(std::string_view text) noexcept -> std::size_t {
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

struct TextView::Impl {
  std::vector<std::pair<std::size_t, std::function<void(const Change&)>>> change_subscribers{};
  std::function<void(std::size_t)> undo_redo_callback{};
};

TextView::TextView() : impl_(std::make_unique<Impl>()) {
  rebuild_line_index();
}

TextView::TextView(std::string text) : impl_(std::make_unique<Impl>()) {
  text_ = std::move(text);
  rebuild_line_index();
}

TextView::~TextView() = default;

TextView::TextView(const TextView& other)
    : impl_(std::make_unique<Impl>()),
      text_(other.text_),
      line_spans_(other.line_spans_),
      undo_(other.undo_),
      redo_(other.redo_),
      undo_limit_(other.undo_limit_) {
  impl_->undo_redo_callback = other.impl_->undo_redo_callback;
}

auto TextView::operator=(const TextView& other) -> TextView& {
  if (this == &other) {
    return *this;
  }
  auto saved_subs = std::move(impl_->change_subscribers);
  auto saved_cb = impl_->undo_redo_callback;
  impl_ = std::make_unique<Impl>();
  impl_->change_subscribers = std::move(saved_subs);
  impl_->undo_redo_callback = std::move(saved_cb);

  text_ = other.text_;
  line_spans_ = other.line_spans_;
  undo_ = other.undo_;
  redo_ = other.redo_;
  undo_limit_ = other.undo_limit_;
  return *this;
}

TextView::TextView(TextView&&) noexcept = default;
auto TextView::operator=(TextView&&) noexcept -> TextView& = default;

// ————————————————————————————— 行索引 —————————————————————————————

void TextView::rebuild_line_index() {
  line_spans_.clear();
  std::size_t begin = 0;
  for (std::size_t i = 0; i < text_.size(); ++i) {
    if (text_[i] == '\n') {
      line_spans_.push_back(LineSpan{begin, i});
      begin = i + 1;
    }
  }
  // 末尾总有一行（哪怕是空行）——这是 line_count = '\n' 数 + 1 的由来。
  line_spans_.push_back(LineSpan{begin, text_.size()});
}

auto TextView::line_span(std::size_t line) const -> LineSpan {
  if (line >= line_spans_.size()) {
    return LineSpan{text_.size(), text_.size()};
  }
  return line_spans_[line];
}

auto TextView::line_text(std::size_t line) const -> std::string_view {
  const auto span = line_span(line);
  if (line >= line_spans_.size()) {
    return {};
  }
  return std::string_view{text_}.substr(span.begin, span.size());
}

auto TextView::line_begin(std::size_t line) const noexcept -> std::size_t {
  if (line >= line_spans_.size()) {
    return text_.size();
  }
  return line_spans_[line].begin;
}

auto TextView::line_of_offset(std::size_t offset) const noexcept -> std::size_t {
  if (line_spans_.empty()) {
    return 0;
  }
  const std::size_t clamped = std::min(offset, text_.size());
  // 二分找最后一个 begin <= clamped 的行。
  std::size_t lo = 0;
  std::size_t hi = line_spans_.size();
  while (lo + 1 < hi) {
    const std::size_t mid = (lo + hi) / 2;
    if (line_spans_[mid].begin <= clamped) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return lo;
}

auto TextView::line_column(std::size_t offset) const -> std::pair<std::size_t, std::size_t> {
  const std::size_t line = line_of_offset(offset);
  const std::size_t begin = line_begin(line);
  const std::size_t clamped = std::min(offset, text_.size());
  return {line, clamped >= begin ? clamped - begin : 0};
}

auto TextView::offset_of(std::size_t line, std::size_t column) const -> std::size_t {
  if (line >= line_spans_.size()) {
    return text_.size();
  }
  const auto span = line_spans_[line];
  return span.begin + std::min(column, span.size());
}

// ————————————————————————————— 变更通知 —————————————————————————————

auto TextView::on_change(std::function<void(const Change&)> callback) -> std::size_t {
  const std::size_t id = next_subscription_++;
  impl_->change_subscribers.emplace_back(id, std::move(callback));
  return id;
}

void TextView::unsubscribe(std::size_t id) {
  auto& subs = impl_->change_subscribers;
  subs.erase(std::remove_if(subs.begin(), subs.end(),
                            [id](const auto& item) { return item.first == id; }),
             subs.end());
}

void TextView::on_undo_redo(std::function<void(std::size_t)> callback) {
  impl_->undo_redo_callback = std::move(callback);
}

void TextView::notify(const Change& change) {
  // 先复制一份订阅者列表：回调里可能有人 unsubscribe（迭代器失效）。
  auto subs = impl_->change_subscribers;
  for (auto& [id, callback] : subs) {
    if (callback) {
      callback(change);
    }
  }
}

// ————————————————————————————— 撤销栈 —————————————————————————————

void TextView::set_undo_limit(std::size_t limit) {
  undo_limit_ = limit;
  while (undo_limit_ != 0 && undo_.size() > undo_limit_) {
    undo_.erase(undo_.begin());
  }
}

void TextView::clear_undo() {
  undo_.clear();
  redo_.clear();
}

void TextView::begin_merge_group(std::int64_t merge_key, std::int64_t now_ms) {
  if (merge_key_ != merge_key || now_ms - merge_last_ms_ > kMergeWindowMs) {
    merging_ = false;
  }
  merge_key_ = merge_key;
  merge_last_ms_ = now_ms;
  if (!merging_) {
    merging_ = true;
  }
}

void TextView::end_merge_group() {
  merging_ = false;
  merge_key_ = 0;
}

namespace {

/// 在 `text` 里数 `offset` 之前有多少个 `'\n'`（= 该偏移所在行号，0 基）。
/// 用于在改文本**之前**拍下"变更发生在旧文本的哪一行"。
auto line_of_offset_in(std::string_view text, std::size_t offset) noexcept -> std::size_t {
  const std::size_t limit = std::min(offset, text.size());
  return static_cast<std::size_t>(
      std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(limit), '\n'));
}

}  // namespace

void TextView::push_undo(std::size_t offset, std::string removed, std::string inserted,
                        std::size_t cursor_before, std::size_t cursor_after) {
  redo_.clear();

  // 合并：同一 key 的连续编辑，把本次的 inserted 接在上一条的 inserted 后面、
  // 保留上一条的 removed——撤销时一次撤掉整段。
  if (merging_ && !undo_.empty() && merge_key_ != 0) {
    auto& last = undo_.back();
    const bool adjacent = last.offset + last.inserted.size() == offset;
    if (adjacent) {
      last.inserted += inserted;
      last.cursor_after = cursor_after;
      return;
    }
  }

  undo_.push_back(UndoRecord{offset, std::move(removed), std::move(inserted), cursor_before,
                             cursor_after});
  while (undo_limit_ != 0 && undo_.size() > undo_limit_) {
    undo_.erase(undo_.begin());
  }
}

auto TextView::undo() -> bool {
  if (undo_.empty()) {
    return false;
  }
  UndoRecord record = std::move(undo_.back());
  undo_.pop_back();

  const std::size_t old_lines = line_count();
  const std::size_t old_line = line_of_offset_in(text_, record.offset);
  text_.replace(record.offset, record.inserted.size(), record.removed);
  rebuild_line_index();

  redo_.push_back(record);
  merging_ = false;

  notify(Change{record.offset, record.inserted.size(), record.removed.size(), old_lines,
                line_count(), old_line});
  if (impl_->undo_redo_callback) {
    impl_->undo_redo_callback(record.cursor_before);
  }
  return true;
}

auto TextView::redo() -> bool {
  if (redo_.empty()) {
    return false;
  }
  UndoRecord record = std::move(redo_.back());
  redo_.pop_back();

  const std::size_t old_lines = line_count();
  const std::size_t old_line = line_of_offset_in(text_, record.offset);
  text_.replace(record.offset, record.removed.size(), record.inserted);
  rebuild_line_index();

  undo_.push_back(record);
  merging_ = false;

  notify(Change{record.offset, record.removed.size(), record.inserted.size(), old_lines,
                line_count(), old_line});
  if (impl_->undo_redo_callback) {
    impl_->undo_redo_callback(record.cursor_after);
  }
  return true;
}

// ————————————————————————————— 编辑 —————————————————————————————

void TextView::set_text(std::string text) {
  const std::size_t old_lines = line_count();
  const std::size_t old_size = text_.size();

  text_ = std::move(text);
  rebuild_line_index();
  clear_undo();
  merging_ = false;

  notify(Change{0, old_size, text_.size(), old_lines, line_count(), 0});
}

auto TextView::insert(std::size_t offset, std::string_view text) -> std::size_t {
  if (text.empty()) {
    return 0;
  }
  const std::size_t at = std::min(offset, text_.size());
  const std::size_t old_lines = line_count();
  const std::size_t old_line = line_of_offset_in(text_, at);

  text_.insert(at, text);
  rebuild_line_index();
  push_undo(at, {}, std::string{text}, at, at + text.size());

  notify(Change{at, 0, text.size(), old_lines, line_count(), old_line});
  return text.size();
}

auto TextView::erase(std::size_t offset, std::size_t length) -> std::size_t {
  if (offset >= text_.size() || length == 0) {
    return 0;
  }
  const std::size_t at = offset;
  const std::size_t count = std::min(length, text_.size() - at);
  const std::size_t old_lines = line_count();
  const std::size_t old_line = line_of_offset_in(text_, at);

  std::string removed = text_.substr(at, count);
  text_.erase(at, count);
  rebuild_line_index();
  push_undo(at, std::move(removed), {}, at, at);

  notify(Change{at, count, 0, old_lines, line_count(), old_line});
  return count;
}

auto TextView::replace(std::size_t offset, std::size_t length, std::string_view replacement)
    -> bool {
  if (offset > text_.size()) {
    return false;
  }
  const std::size_t at = offset;
  const std::size_t count = std::min(length, text_.size() - at);

  if (count == 0 && replacement.empty()) {
    return false;
  }
  // 内容完全相同 → 不动（避免每帧重排把撤销栈塞满）。
  if (count == replacement.size() &&
      std::string_view{text_}.substr(at, count) == replacement) {
    return false;
  }

  const std::size_t old_lines = line_count();
  const std::size_t old_line = line_of_offset_in(text_, at);
  std::string removed = text_.substr(at, count);

  text_.replace(at, count, replacement);
  rebuild_line_index();
  push_undo(at, std::move(removed), std::string{replacement}, at, at + replacement.size());

  notify(Change{at, count, replacement.size(), old_lines, line_count(), old_line});
  return true;
}

void TextView::patch_line_index(std::size_t /*from_line*/, std::ptrdiff_t /*line_delta*/,
                                std::ptrdiff_t /*byte_delta*/) {
  // 目前统一走 rebuild_line_index()：它是 O(n) 的，而 n 是文件字节数。
  // 对 10 万行的文件，一次编辑后重建约 1~2 ms——在"打字"这条路径上可以接受
  // （实测 4 MB 文件 0.9 ms）。真正需要局部更新的是 `LineStore`（行属性），
  // 它按 Change 的行数差平移，不重建整表。
  //
  // 保留本函数是为了将来把行索引换成"差分数组 + 前缀和"，届时在此实现局部更新，
  // 调用点无需改动。
}

}  // namespace st::ui
