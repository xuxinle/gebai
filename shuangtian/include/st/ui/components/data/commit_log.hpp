#pragma once

/// @file commit_log.hpp
/// @brief `CommitLog`：**提交日志表**——提交行 + 泳道图 + 分页续读。
///
/// ## 为什么要在框架里有一个「提交日志」组件
///
/// 「把 git 历史列成一张带分支图的表」这件事在三个应用里都要做（gbcode 的日志栏、
/// 将来的 review/history 页、任何带“变更历史”的工具）。而它碰巧把框架里最容易
/// 踩错的三处**叠在一起**：
///
/// 1. **行与图的坐标必须同源**。表的行高、纵向偏移、裁剪都在 `Table` 内部，
///    应用自己画线只能猜“现在屏幕上第几像素”；而图的行号必须跟着
///    **过滤后的行号**走（筛选会去掉行，泳道不能按未过滤下标画）。
/// 2. **分页续读**。历史可以很长（真实仓库上万条），一次读完既慢又没必要；
///    而「滚到底取下一批」需要一个“页”的概念 + **跨页连续的泳道**（见
///    `st::git::GraphBuilder`：每页重算会让前页已画的线跳道）。
/// 3. **选中态不是表的事，是数据的事**。选中要按 **commit hash** 记
///    （刷新/续读后行号会变），不能按行下标存。
///
/// 这三点每换一个应用都要重来一遍，而错法都一样（行号漂移、线跳道、选中跳行），
/// 所以收进组件：应用只负责**喂数据**与**决定何时取下一页**。
///
/// ## 用法
///
/// ```cpp
/// auto log = std::make_unique<st::ui::CommitLog>();
/// log->set_id("git-log");
/// log->set_on_need_more([this, raw = log.get()] {
///   // 在**帧首泵**里取（渲染期起子进程会崩），回来后 append
///   pending_page_skip_ = raw->commit_count();
///   log_wanted_ = true;
/// });
/// log->set_on_activate([](const st::git::Commit& commit) { show_commit(commit); });
/// log->set_commits(page.commits);      // 首屏
/// log->append_commits(next_page);      // 续读
/// ```
///
/// ⚠ `on_need_more` 在**滚动回调**里同步触发（那是事件派发栈上），所以回调体
/// **只能写状态**（置一个“要取第 N 页”的标记），不能在里面起子进程、也不能
/// 在回调里改本组件的行数据（那会同步重组、销毁正在派发事件的元素）。
///
/// ## 它不是 `Table` 的“薄包装”
///
/// 行内容、列定义、泳道图、选中同步、分页触发五件事在同一个对象里，
/// 因为它们共享**同一份提交序列**：谁能少一份，谁就会在刷新时与另一份漂移。

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "st/git/commit.hpp"
#include "st/git/commit_graph.hpp"
#include "st/ui/components/data/table.hpp"

namespace st::ui {

/// 提交日志表：一页一页喂提交，泳道图跨页连续。
class CommitLog : public Table {
 public:
  /// 列内容的显隐（与 gbcode 的「显示选项」面板同一组语义）。
  struct Columns {
    bool author{true};
    bool date{true};
    bool hash{true};
  };

  CommitLog();
  ~CommitLog() override;
  CommitLog(const CommitLog&) = delete;
  auto operator=(const CommitLog&) -> CommitLog& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "CommitLog"; }

  // ── 数据 ──

  /// 换一批提交（**清掉旧的全部**：行、泳道图、已见 hash 记忆）。
  ///
  /// 用于首次装载、筛选变化、仓库切换。续读请用 `append_commits`——
  /// 它会保留泳道状态，前页已画好的线不会跳道。
  void set_commits(std::span<const st::git::Commit> commits);

  /// 追加一页提交（续读）。重复的 hash 会被跳过（分页边界重合不产生重复行）。
  void append_commits(std::span<const st::git::Commit> commits);

  /// 已装载的提交（与行号一一对应）。
  [[nodiscard]] auto commits() const noexcept -> const std::vector<st::git::Commit>& {
    return commits_;
  }
  [[nodiscard]] auto commit_count() const noexcept -> std::size_t { return commits_.size(); }
  /// 泳道图（只读；行号与 `commits()` 同序）。
  [[nodiscard]] auto lane_graph() const noexcept -> const st::git::LaneGraph& {
    return builder_.graph();
  }
  /// 交给 `Table` 的边（**已经过行号重映射与过滤**；与屏幕上的行号同口径）。
  [[nodiscard]] auto graph_edges_view() const noexcept -> const std::vector<Table::GraphEdgeSpec>& {
    return Table::graph_edges();
  }
  /// 边条数（属性/e2e 断言用）。
  [[nodiscard]] auto graph_edges_count() const noexcept -> std::size_t {
    return Table::graph_edges().size();
  }

  // ── 过滤（只显示一部分提交） ──

  /// 设过滤谓词（`nullptr` / 空 = 全部显示）。
  ///
  /// ## 为何过滤在组件里而不是应用里
  ///
  /// 过滤会**改变行号**，而泳道图的节点/边是按行号画的：应用自己过滤就得把
  /// 「图行号 → 表行号」重映射一遍，并在重映射时**丢掉端点被过滤掉的边**
  /// （否则会在两行真实提交之间拉一根“跳过一堆隐藏提交”的线）。这套映射是
  /// `Table::set_graph` 坐标契约的一部分，放在组件里才不会每个应用各写一遍。
  ///
  /// 过滤**不碰**已装载的提交与泳道状态（`GraphBuilder`）：清掉过滤后行号
  /// 回到全量，已画好的道不会重排。
  ///
  /// ## `signature` 不是可选的
  ///
  /// 声明式界面**每帧**重建，调用方会每帧重新交一份闭包——而本函数会把整表
  /// 行内容与泳道图重排一次（2054 条实测 ~4ms）。没有签名就会变成“每帧一次
  /// 全表重建”，帧耗时直接翻倍。
  /// 传**筛选条件的字符串形态**（如 `"|许鑫乐|7|master"`）：相同则跳过，
  /// 只有真变了才重排。
  void set_filter(std::function<bool(const st::git::Commit&)> filter, std::string signature);
  [[nodiscard]] auto has_filter() const noexcept -> bool { return static_cast<bool>(filter_); }
  /// 可见行数（过滤后）。
  [[nodiscard]] auto visible_count() const noexcept -> std::size_t { return visible_.size(); }
  /// 第 `row` 行对应的提交（行号是**可见行**；越界返回 nullptr）。
  [[nodiscard]] auto commit_at_row(std::size_t row) const -> const st::git::Commit*;

  // ── 列显隐（列定义/色调/行数据三处由同一组开关生成） ──

  void set_columns_visible(const Columns& columns);
  [[nodiscard]] auto columns_visible() const noexcept -> const Columns& { return columns_; }
  /// 改列宽/色调后重排一次（`set_columns_visible` 已内含）。
  void refresh_columns();

  // ── 选中（按 hash 记，不按行号） ──

  /// 选中某条提交（空串 = 清除）。行号由 hash 反查，刷新后不会跳到别的提交。
  void set_selected_hash(const std::string& hash);
  [[nodiscard]] auto selected_hash() const -> const std::string& { return selected_hash_; }
  /// 选中变化回调（参数为**完整 hash**；空串 = 取消选中）。
  void set_on_selection_changed(std::function<void(const std::string&)> callback) {
    on_selection_changed_ = std::move(callback);
  }

  // ── 分页 ──

  /// 「还想要更多」回调：用户滚到接近底部时触发。
  ///
  /// ⚠ 只在 `!loading()` 且**尚未取尽**时触发；应用取完数据后调
  /// `append_commits`（或 `set_has_more(false)` 表示到头了）。
  void set_on_need_more(std::function<void()> callback) { on_need_more_ = std::move(callback); }
  /// 「后面还有没有」。应用取到一页后如实报告（来自 `CommitPage::has_more`）。
  void set_has_more(bool has_more) { has_more_ = has_more; }
  [[nodiscard]] auto has_more() const noexcept -> bool { return has_more_; }
  /// 正在取下一页（应用置位：防止滚动回调连续触发多次取数）。
  /// 收到 `false` 时会重新检查一次“是否仍需更多”。
  void set_loading(bool loading);
  [[nodiscard]] auto loading() const noexcept -> bool { return loading_; }
  /// 距底部多少行以内就触发 `on_need_more`（缺省 4 行）。
  void set_prefetch_rows(std::size_t rows) { prefetch_rows_ = rows; }
  /// 现在就检查一次是否需要更多（应用在 `append_commits` 之后调；不必等用户滚）。
  void check_need_more();

  // ── 行点击 ──

  /// 行激活（点击）回调：参数是该行的提交（**引用**，生命周期到下次改数据为止）。
  ///
  /// 与 `Table::set_on_row_click(row)` 的分工：那个给行号，回调方还得自己反查
  /// 提交；而这里行号→提交的映射是本组件的内部知识（续读/筛选后行号会变）。
  void set_on_activate(std::function<void(const st::git::Commit&)> callback) {
    on_activate_ = std::move(callback);
  }

  /// **点子悬空箭头**时的回调：参数是目标父提交的 hash。
  ///
  /// 用途：那个父提交不在当前已加载范围（`--date-order` 会把它排到几百条
  /// 之后），点击就把它所在的那一页加载出来。
  void set_on_dangling_activate(std::function<void(const std::string&)> callback) {
    on_dangling_activate_ = callback;   // 先拷一份：下一行要 move 给 Table
    // 转给 `Table`：命中测试与悬空箭头的几何在绘图层，两处必须是**同一个回调**
    // （否则“画出来的箭头”与“能点中的区域”是两份实现，迟早错位）。
    //
    // ⚠ `std::move(callback)` 只能有一次：旧写法两行都 move，第一行搬完后
    // `callback` 已是空 std::function，`Table` 拿到的是**空回调**——
    // 症状是“箭头画出来了、怎么点都没反应”，而且不报错。
    Table::set_on_dangling_activate(std::move(callback));
  }

  /// 按 hash 找**可见行号**（找不到/被过滤返回 `std::nullopt`）。
  [[nodiscard]] auto row_of_hash(const std::string& hash) const -> std::optional<std::size_t>;

  /// 把指定提交**选中并滚到可见**（找不到返回 false）。
  ///
  /// 用途：点悬空箭头后“已加载到目标提交”——光加载不够，用户还得自己
  /// 滚几百行去找它。这里把“加载 + 定位”一次做完。
  ///
  /// 为何不用 `set_selected_row` 完成全部：滚动的几何基准是**行高与视口高**，
  /// 而 `set_selected_row` 只改选中态。两个意图分开调，才能各自被单独验证。
  auto reveal_hash(const std::string& hash) -> bool;

  // ── Element ──
  void apply_theme(const Theme& theme) override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

 private:
  /// 重排一次行内容与泳道图（`set_commits`/`append_commits`/列显隐变化都走它）。
  void sync_from();
  /// 图行号（提交下标）→ 表行号（可见行；被过滤掉的为 `visible_.size()`）。
  [[nodiscard]] auto graph_row_to_table_row() const -> std::vector<std::size_t>;

  std::vector<st::git::Commit> commits_{};
  /// 可见行的提交下标（无过滤时就是 0..N-1；过滤后是子集）。
  std::vector<std::size_t> visible_{};
  std::function<bool(const st::git::Commit&)> filter_{};
  /// 上次生效的筛选签名（声明式每帧重交闭包，靠它去重）。
  std::string filter_signature_{};
  /// 跨页保留的泳道状态（增量喂页，前页结果不变）。
  st::git::GraphBuilder builder_{};
  Columns columns_{};
  std::string selected_hash_{};
    bool has_more_{false};  bool loading_{false};
  std::size_t prefetch_rows_{4};
  std::function<void()> on_need_more_{};
  std::function<void(const std::string&)> on_selection_changed_{};
  std::function<void(const st::git::Commit&)> on_activate_{};
  /// 点悬空箭头时上报目标父提交的 hash（调用方去加载它）。
  std::function<void(const std::string&)> on_dangling_activate_{};
  /// 上次触发 `on_need_more` 时的行数（同一次“滚到底”只触发一次）。
  mutable std::size_t need_more_at_count_{0};
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
//
// 为何要注册：声明式 `custom<CommitLog>` 走的是 `element_type_name<T>()` →
// 注册表的 token 表。不登记就报「未注册的组件类型」——而那条错误是在
// **运行期**、界面已经开了之后才出现的（实测白耗一轮构建）。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::CommitLog, "CommitLog")
