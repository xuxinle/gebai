/// 提交日志表：提交行 + 泳道图 + 分页续读。
///
/// 设计与取舍见 `st/ui/components/data/commit_log.hpp` 的头注释。

#include "st/ui/components/data/commit_log.hpp"

#include <algorithm>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <optional>

#include "st/core/log.hpp"
#include "st/core/string.hpp"

namespace st::ui {

namespace {

/// 列宽（逻辑 px）。时间与哈希**不许缩略**（定长内容，缩了就认不出），
/// 所以 `shrink = 0` 且 `min_width == width`。
constexpr float kAuthorWidth = 92.0F;
constexpr float kAuthorMinWidth = 56.0F;
/// 时间列（**紧凑格式**）：`11-29 11:17`（同年）/ `2025-11-29`（跳年）。
///
/// 为何不用 `2026-11-29 11:17` 全格式：16 字符在字号 14 下要 ~152px（含内边距），
/// 而日志表常常只有 500px 宽——四列就装不下了，结果是**被截断或横向滚动**。
/// 而“今天看今天的提交”占绝大多数，年份是冗余信息；跳年时才补上年份
///（那时时分反而不重要，反过来省得更多）。这是 git 界面通行的做法。
///
/// 定长内容且**不许缩略**（缩了就认不出时间），所以 `min_width == width`。
constexpr float kDateWidth = 106.0F;
/// 哈希列：8 位等宽字符（~7.5px/字）+ 左右内边距 24 ⇒ 84。
/// 同样不许缩略（`5992…` 认不出提交）。
constexpr float kHashWidth = 86.0F;
/// 主列（提交信息）的**最小宽**：低于它就只能看到“Merge…”这类截断。
///
/// 为何设下限而不靠 `Table` 的默认自适应最小宽（72px）：日志表的主题就是
/// 提交信息，72px 只够 3~4 个汉字。180 是“能看出这笔提交干了什么”的底线
///（且使“主列 + 三个背景列”在 545px 窄栏里也能全部装下）。
constexpr float kSubjectMinWidth = 180.0F;
/// 行高（= 提交线的纵向间距）。
///
/// 28 而不是更小：分支图的斜边要跨越相邻两行，行高太矮时曲线只能压在一两个
/// 像素里完成横向位移——“换道”看上去就像线被撞了一下。
constexpr float kRowHeight = 28.0F;
/// 泳道带**预算**宽度（实际带宽由 `Table` 按固定道间距 + 道数算，见
/// `Table::set_lane_column_width`）。
constexpr float kLaneColumnWidth = 34.0F;

/// refs（分支/标签）拼在提交信息尾部：它是**这条提交的身份装饰**，
/// 单独开一列会在窄视图里把真正的内容挤没。
[[nodiscard]] auto subject_with_refs(const st::git::Commit& commit) -> std::string {
  if (commit.refs.empty()) return commit.subject;
  std::string text = commit.subject;
  for (const std::string& ref : commit.refs) {
    text += " [";
    text += ref;
    text += "]";
  }
  return text;
}

/// 时间列的**紧凑格式**（见 `kDateWidth`）。
///
/// `2026-11-29 11:17` → 同年 `11-29 11:17`；跨年 `2025-11-29`。
/// `reference_year` 是“当前参照年”（取最新一条提交的年，而不是系统时钟：
/// 旧仓库离线看时两者不一致，那会把所有行都误判成“跳年”）。
[[nodiscard]] auto compact_date(const std::string& date, std::string_view reference_year)
    -> std::string {
  // 预期格式 `YYYY-MM-DD HH:MM`（由 `st/git/commit.hpp` 统一给出）。
  // 其它形态**原样返回**：宁可宽一点，也不在一列时间里做静默重格式化。
  if (date.size() < 16U || date[4] != '-' || date[10] != ' ') return date;
  if (date.compare(0, 4, reference_year) == 0) return date.substr(5);          // `11-29 11:17`
  return date.substr(0, 10);                                                    // `2025-11-29`
}

}  // namespace

CommitLog::CommitLog() {
  set_show_header(false);        // 四列的含意自明；表头要吃掉一行黄金视野
  set_row_height(kRowHeight);
  set_lane_column_width(kLaneColumnWidth);
  // 提交行里**没有**左缘主色条：整行就是一条对象，背景高亮已经够；
  // 而左缘条会与泳道图的线/圆点挤在一起（两个同方向的视觉信号）。
  set_selected_accent_width(0.0F);
  refresh_columns();
  // 纵向滚动 → 必要时要下一页。
  //
  // 为何在构造里挂：滚动回调用的是 `this`，而本对象生命周期跟元素一致
  //（声明式重组会重建元素，新对象重新挂自己的回调）——不需要在 `apply_theme`
  // 里重挂（那反而会在换主题时多一次无意义的赋值）。
  set_on_scroll_y([this](float) { check_need_more(); });
}

CommitLog::~CommitLog() = default;

void CommitLog::refresh_columns() {
  // 列定义 / 色调 / 行数据**三处必须同源**：只改其中一处就会错位
  //（例：只去掉列定义、行数据仍传四个值 → 作者列里显示的是时间）。
  std::vector<TableColumn> columns;
  std::vector<Table::CellTone> tones;
  // 主列始终存在（它是这张表的主题；关掉就只剩元信息）。
  //
  // `shrink` 优先级：主列**最不愿让位**（值最大 = 最后被压），因为它是用户
  // 真正在读的东西；时间/哈希定长且不允许缩略（缩了就认不出），所以它们的
  // `min_width` 等于 `width`（压不动）；作者列第一个让位。
  columns.push_back({.name = "提交信息", .width = 0.0F, .min_width = kSubjectMinWidth,
                     .shrink = 9});
  tones.push_back(Table::CellTone::Normal);
  if (columns_.author) {
    columns.push_back({.name = "作者", .width = kAuthorWidth, .align = TextAlign::Start,
                       .min_width = kAuthorMinWidth, .shrink = 3});
    tones.push_back(Table::CellTone::Muted);
  }
  if (columns_.date) {
    columns.push_back({.name = "时间", .width = kDateWidth, .align = TextAlign::Start,
                       .min_width = kDateWidth, .shrink = 0});
    tones.push_back(Table::CellTone::Muted);
  }
  if (columns_.hash) {
    columns.push_back({.name = "哈希", .width = kHashWidth, .align = TextAlign::Start,
                       .min_width = kHashWidth, .shrink = 0});
    tones.push_back(Table::CellTone::Muted);
  }
  set_columns(std::move(columns));
  set_column_tones(std::move(tones));
}

void CommitLog::set_columns_visible(const Columns& columns) {
  if (columns.author == columns_.author && columns.date == columns_.date &&
      columns.hash == columns_.hash) {
    return;
  }
  columns_ = columns;
  refresh_columns();
  // 列变了，行内容的**单元格数**跟着变：整表重填。
  sync_from();
}

void CommitLog::set_commits(std::span<const st::git::Commit> commits) {
  commits_.assign(commits.begin(), commits.end());
  builder_.reset();
  need_more_at_count_ = 0;
  clear_rows();
  sync_from();  // 选中按 hash 保住（数据换了，但“我在看哪一笔”没变）；已经不在这批里就清掉。
  if (!selected_hash_.empty() && !row_of_hash(selected_hash_).has_value()) {
    selected_hash_.clear();
    set_selected_row(std::nullopt);
    if (on_selection_changed_) on_selection_changed_(std::string{});
  } else if (!selected_hash_.empty()) {
    set_selected_row(row_of_hash(selected_hash_));
  }
  check_need_more();
}

void CommitLog::append_commits(std::span<const st::git::Commit> commits) {
  if (commits.empty()) return;
  commits_.insert(commits_.end(), commits.begin(), commits.end());
  sync_from();
  check_need_more();
}

void CommitLog::sync_from() {
  // ——— 可见行（过滤后的行号）———
  //
  // 行号是**可见行**，不是提交下标：过滤去掉一行，后面所有行都上提 1。
  visible_.clear();
  visible_.reserve(commits_.size());
  for (std::size_t index = 0; index < commits_.size(); ++index) {
    if (filter_ && !filter_(commits_[index])) continue;
    visible_.push_back(index);
  }

  // —— 行内容 ——
  //
  // `Table::add_row` 只能追加，而列显隐变化要改**已存在**的行——所以这条路
  // 走 `clear_rows` + 全量重填。代价可接受：行数据只是字符串（2000 条实测
  // < 2ms），而泳道图才是贵的那部分。
  clear_rows();
  // 时间列参照年：取**最新一条提交**的年（列表首行）——用系统时钟会在旧仓库
  // 上把所有行都判成“跳年”（整列变成 `2024-…`，反而更宽）。
  const std::string_view reference_year =
      commits_.empty() ? std::string_view{} : std::string_view(commits_.front().date).substr(0, 4);
  for (const std::size_t index : visible_) {
    const st::git::Commit& commit = commits_[index];
    std::vector<std::string> cells{subject_with_refs(commit)};
    if (columns_.author) cells.push_back(commit.author);
    if (columns_.date) cells.push_back(compact_date(commit.date, reference_year));
    if (columns_.hash) cells.push_back(commit.short_hash);
    add_row(std::move(cells));
  }
  std::vector<float> scales(visible_.size(), 1.0F);
  set_row_scales(std::move(scales));

  // —— 泳道图 ——
  //
  // ⚠ `Table::set_graph` 收的是**整表坐标**，没有“追加一条边”的接口：所以
  // 每次续读都要把当前全图重新交一遍。这不是“每页重算泳道”（那才是会跳道的
  // 错法）——`GraphBuilder` 保留了跨页状态，这里只是把它的**结果**再同步一次。
  // 实测本仓 2054 条：一次 set_graph 的拷贝 < 0.2ms。
  builder_.append(std::span<const st::git::Commit>(commits_).subspan(builder_.size()));
  const st::git::LaneGraph& graph = builder_.graph();
  std::vector<Table::GraphNodeSpec> nodes;
  std::vector<Table::GraphEdgeSpec> edges;
  // 图行号（提交下标）→ 表行号（可见行）。无过滤时两者相等，但**不靠这个假设**：
  // 有过滤时不一致，而“图行号当表行号”会把线画到别的提交上（且看着“有值只是不对”）。
  const std::vector<std::size_t> table_row_of_graph = graph_row_to_table_row();
  const std::size_t hidden = visible_.size();   // 哨兵：被过滤掉
  nodes.reserve(visible_.size());
  for (const st::git::GraphNode& node : graph.nodes) {
    if (node.row >= table_row_of_graph.size()) continue;
    const std::size_t row = table_row_of_graph[node.row];
    if (row >= hidden) continue;
    nodes.push_back(Table::GraphNodeSpec{.row = row, .lane = node.lane});
  }
  edges.reserve(graph.edges.size());
  for (const st::git::GraphEdge& edge : graph.edges) {
    if (edge.from_row >= table_row_of_graph.size() ||
        edge.to_row >= table_row_of_graph.size()) {
      continue;
    }
    const std::size_t from_row = table_row_of_graph[edge.from_row];
    const std::size_t to_row = table_row_of_graph[edge.to_row];
    // 端点被过滤掉的边**丢掉**：否则会在两行真实提交之间拉一根“跳过一堆隐藏
    // 提交”的线，让人以为它们是直系父子。
    if (from_row >= hidden || to_row >= hidden) continue;
    edges.push_back(Table::GraphEdgeSpec{.from_row = from_row,
                                         .from_lane = edge.from_lane,
                                         .to_row = to_row,
                                         .to_lane = edge.to_lane,
                                         .branch = edge.branch});
  }
  set_graph(std::move(nodes), std::move(edges));

  // —— 悬空边（父提交还没加载）——
  //
  // ## 哪些该画
  //
  // `--date-order` 会把拓扑上的父子拉开很远，但不是所有“未落地”都值得画箭头：
  //
  // | 情形 | 最后一行的距离 | 怎么处理 |
  // |---|---|---|
  // | 父就在下几页 | 近（≤ `kArrowMinGap` 行）| **不画**：续读几页就到了，画成箭头反而让人以为“很远” |
  // | 父在几百条之后 | 远 | **画箭头**：这就是用户看到的“另一条线丢了” |
  //
  // 实测本仓：合并提交 `8d30ae69` 在第 31 行，它的第一个父在第 **427** 条
  // （distance ≈ 396 行）——这是必须画的；而末尾那一行的父只是“下一页就到了”。
  //
  // ## 为何不只看“最后一行”
  //
  // 第一版就是这么写的，结果只剩末尾一行能画——而用户报的恰恰是中间的
  // 合并提交（它在第 31 行，离末尾 269 行）。判据必须是**距离**，不是位置。
  constexpr std::size_t kArrowMinGap = 30;   // 少于这个行数：续读就到，不画
  std::vector<Table::GraphDanglingSpec> dangling_specs;
  if (!commits_.empty() && !graph.nodes.empty()) {
    const std::size_t total_graph_rows = graph.nodes.size();
    for (const st::git::DanglingEdge& edge : builder_.dangling()) {
      // 距离 = 从它出发到“当前已加载末尾”还差多少行。
      // 太近的不画（续读会补上，画了误导），太远的画（用户等不到）。
      const std::size_t distance =
          edge.from_row < total_graph_rows ? total_graph_rows - 1U - edge.from_row : 0U;
      if (distance < kArrowMinGap) continue;
      if (edge.from_row >= table_row_of_graph.size()) continue;
      const std::size_t row = table_row_of_graph[edge.from_row];
      if (row >= hidden) continue;
      dangling_specs.push_back(Table::GraphDanglingSpec{.from_row = row,
                                                        .from_lane = edge.from_lane,
                                                        .lane = edge.lane,
                                                        .to_hash = edge.to_hash,
                                                        .branch = edge.branch});
    }
  }
  set_dangling_edges(std::move(dangling_specs));

  // 悬空箭头 → 上报目标 hash（回调在 `set_on_dangling_activate` 里已交给 Table）。

  // 行点击 → 提交（可见行 → 提交下标的映射是本组件的内部知识）。
  set_on_row_click([this](std::size_t row) {
    const st::git::Commit* commit = commit_at_row(row);
    if (commit == nullptr) return;
    // 选中跟点击走（按 hash 记，刷新后仍指向同一笔提交）。
    set_selected_hash(commit->hash);
    if (on_activate_) on_activate_(*commit);
  });

  // 选中行**重算**（过滤/续读都会改行号）。
  set_selected_row(row_of_hash(selected_hash_));
}

auto CommitLog::graph_row_to_table_row() const -> std::vector<std::size_t> {
  std::vector<std::size_t> map(commits_.size(), visible_.size());
  for (std::size_t row = 0; row < visible_.size(); ++row) map[visible_[row]] = row;
  return map;
}

auto CommitLog::commit_at_row(std::size_t row) const -> const st::git::Commit* {
  if (row >= visible_.size()) return nullptr;
  const std::size_t index = visible_[row];
  if (index >= commits_.size()) return nullptr;
  return &commits_[index];
}

void CommitLog::set_filter(std::function<bool(const st::git::Commit&)> filter,
                          std::string signature) {
  // 签名相同 = 条件没变：**不重排**（声明式每帧重交闭包，不去重就是每帧全表重建）。
  // 闭包仍要换上：应用可能在闭包里带了新的数据指针（如切了仓库）。
  filter_ = std::move(filter);
  if (signature == filter_signature_) return;
  filter_signature_ = std::move(signature);
  // 过滤**不改**泳道状态（`builder_` 保留全量图）：清掉过滤后行号回到全量，
  // 已画好的道不会重排——这也是“过滤”与“重新装载”必须分开的原因。
  need_more_at_count_ = 0;
  sync_from();
  check_need_more();
}

auto CommitLog::reveal_hash(const std::string& hash) -> bool {
  const auto row = row_of_hash(hash);
  if (!row.has_value()) return false;
  set_selected_hash(hash);
  // 滚到“该行大致在视口中部”：只保证可见的话，落在最下缘那一行很难看出
  // 它和上下的关系（而用户点箭头的目的正是“看看那条分支接到哪里”）。
  const float row_height = row_height_at(0);
  const float viewport = bounds_.height - header_height();
  const float target = static_cast<float>(*row) * row_height - viewport * 0.35f;
  set_scroll_offset_y(std::max(0.0f, target));
  return true;
}

auto CommitLog::row_of_hash(const std::string& hash) const -> std::optional<std::size_t> {
  if (hash.empty()) return std::nullopt;
  for (std::size_t row = 0; row < visible_.size(); ++row) {
    if (commits_[visible_[row]].hash == hash) return row;
  }
  return std::nullopt;
}

void CommitLog::set_selected_hash(const std::string& hash) {
  if (hash == selected_hash_) {
    // 同一个 hash：仍然把行号校正一次（数据换过之后行号可能变）。
    set_selected_row(row_of_hash(hash));
    return;
  }
  selected_hash_ = hash;
  set_selected_row(row_of_hash(hash));
  if (on_selection_changed_) on_selection_changed_(selected_hash_);
}

void CommitLog::set_loading(bool loading) {
  loading_ = loading;
  // 取完了若仍贴底（用户没动），再试一次——否则“到底了但没触发”会卡住。
  if (!loading_) {
    need_more_at_count_ = 0;
    check_need_more();
  }
}

void CommitLog::check_need_more() {
  if (on_need_more_ == nullptr) return;
  if (!has_more_ || loading_) return;
  // 未布局（`bounds` 为空）时不知道视口多高，也就无法判“是不是到底了”——
  // 不自作主张：真实路径下它会由 `arrange` 之后的首次滚动回调重新进来。
  //（要是不加这条，`max_scroll_y()==0` 且内容高 0 会让“没布局”被当成“到底了”。）
  if (bounds().is_empty() || max_scroll_y() <= 0.0F) return;
  // 还没铺满一屏时也要取（否则短页面永远滚不动 → 永远不触发）：
  // 判据是“距底部不足 `prefetch_rows` 行”，而 `max_scroll_y() <= 0` 已在上面早退。
  const float bottom = scroll_offset_y() + std::max(0.0F, bounds().height - header_height());
  const float content = content_height();
  const float threshold = static_cast<float>(prefetch_rows_) * row_height();
  if (content - bottom > threshold) return;
  // 同一次“到页尾”只触发一次：应用取回来 append 之后计数会变，才允许再次触发。
  if (need_more_at_count_ == visible_.size()) return;
  need_more_at_count_ = visible_.size();
  on_need_more_();
}

void CommitLog::apply_theme(const Theme& theme) {
  Table::apply_theme(theme);
  // 行高跟随字号（与 `Table::apply_theme` 同一口径），但本组件显式设过 28——
  // 只在字号大到装不下时才抬（字被行盒上下裁切是“设了却看不全”）。
  const float needed = style().font_size * 1.6F;
  if (needed > row_height()) set_row_height(needed);
}

auto CommitLog::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "commit_count") return std::format("{}", commits_.size());
  if (name == "visible_count") return std::format("{}", visible_.size());
  if (name == "has_more") return std::string(has_more_ ? "true" : "false");
  if (name == "loading") return std::string(loading_ ? "true" : "false");
  if (name == "selected_hash") return selected_hash_;
  if (name == "lane_count") return std::format("{}", builder_.graph().lane_count);
  if (name == "graph_edges") return std::format("{}", builder_.graph().edges.size());
  // 悬空边的两个数字：
  // · `dangling_pending`：拓扑上还没落地的**全部**（`pending_of_` 里）
  // · `dangling_drawn`：实际画成箭头的（`Table` 那边）
  // 二者不等 = 筛选规则（太近的不画）在起作用。两个都报才能分清
  // “没东西可画”与“有东西但被滤掉了”。
  if (name == "dangling_pending") return std::format("{}", builder_.dangling().size());
  if (name == "show_author") return std::string(columns_.author ? "true" : "false");
  if (name == "show_date") return std::string(columns_.date ? "true" : "false");
  if (name == "show_hash") return std::string(columns_.hash ? "true" : "false");
  // 最后一行提交的时间（自动化判「时间列单调不增」用：不需要整表读出来）。
  if (name == "last_date") return commits_.empty() ? std::string{} : commits_.back().date;
  if (name == "first_date") return commits_.empty() ? std::string{} : commits_.front().date;
  return Table::get_property(name);
}

auto CommitLog::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "show_author" || name == "show_date" || name == "show_hash") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    Columns columns = columns_;
    if (name == "show_author") columns.author = *parsed;
    if (name == "show_date") columns.date = *parsed;
    if (name == "show_hash") columns.hash = *parsed;
    set_columns_visible(columns);
    return true;
  }
  if (name == "has_more") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    has_more_ = *parsed;
    return true;
  }
  if (name == "selected_hash") {
    set_selected_hash(std::string(value));
    return true;
  }
  return Table::set_property(name, value);
}

auto CommitLog::property_names() const -> std::vector<std::string_view> {
  std::vector<std::string_view> names = Table::property_names();
  names.insert(names.end(), {"show_author", "show_date", "show_hash", "has_more",
                             "selected_hash"});
  return names;
}

auto CommitLog::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "select") {
    set_selected_hash(std::string(argument));
    return true;
  }
  if (action == "more") {
    check_need_more();
    return true;
  }
  return Table::invoke_action(action, argument);
}

}  // namespace st::ui

// 与头里的 `ST_UI_COMPONENT(::st::ui::CommitLog, "CommitLog")` 配对：
// 它把本 `.cpp` 定成注册表的一项与**导入锚点**（`import_components<T>()` 取它地址），
// 于是“用到组件 → 自动注册”。
ST_UI_COMPONENT_IMPL(::st::ui::CommitLog);
