#include "st/control/control.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <functional>
#include <memory>
#include <vector>
#include <optional>

#include "st/core/base64.hpp"
#include "st/core/fs.hpp"
#include "st/core/hash.hpp"
#include "st/core/log.hpp"
#include "st/core/net.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/core/time.hpp"
#include "st/text/text.hpp"
#include "st/codec/png.hpp"
#include "st/ui/core/actions.hpp"
#include "st/ui/dsl/dsl.hpp"
#include "st/ui/core/selector.hpp"

#include "st/core/json.hpp"

namespace st::control {
namespace {

inline constexpr std::uint32_t kProtocolVersion = 1;
inline constexpr std::size_t kKeepAliveLogLines = 200;

[[nodiscard]] auto bounds_to_json(math::Rect rect) -> Json {
  Json value = Json::object();
  value["x"] = static_cast<double>(rect.x);
  value["y"] = static_cast<double>(rect.y);
  value["width"] = static_cast<double>(rect.width);
  value["height"] = static_cast<double>(rect.height);
  return value;
}

[[nodiscard]] auto semantics_to_json(const ui::SemanticsNode& node) -> Json {
  Json value = Json::object();
  value["id"] = node.id;
  value["type"] = node.type;
  value["role"] = std::string(ui::to_string(node.role));
  value["bounds"] = bounds_to_json(node.bounds);
  if (!node.text.empty()) value["text"] = node.text;
  if (!node.value.empty()) value["value"] = node.value;
  const ui::SemanticsFlags& flags = node.flags;
  Json state = Json::object();
  state["visible"] = flags.visible;
  state["enabled"] = flags.enabled;
  state["focused"] = flags.focused;
  state["hovered"] = flags.hovered;
  state["pressed"] = flags.pressed;
  state["selected"] = flags.selected;
  state["checked"] = flags.checked;
  state["scrollable"] = flags.scrollable;
  state["editable"] = flags.editable;
  value["state"] = std::move(state);
  if (!node.children.empty()) {
    Json children = Json::array();
    for (const auto& child : node.children) children.push_back(semantics_to_json(child));
    value["children"] = std::move(children);
  }
  return value;
}

[[nodiscard]] auto visual_to_json(const ui::VisualNode& node) -> Json {
  Json value = Json::object();
  value["id"] = node.id;
  value["type"] = node.type;
  value["bounds"] = bounds_to_json(node.bounds);
  value["visible"] = node.visible;
  if (!node.fill.empty()) value["fill"] = node.fill;
  if (node.radius > 0.0f) value["radius"] = static_cast<double>(node.radius);
  if (!node.text.empty()) value["text"] = node.text;
  // 文本颜色/字号/字重：与 `fill`（背景）分开报——同一层上不同的笔画。
  // 它们是“标红/加大/加粗到底生效了没”的唯一读数口（语义树里没有、像素里难断言），
  // 因此**有文本就报**，不当“默认值不报”处理。
  if (!node.text_color.empty()) {
    value["text_color"] = node.text_color;
    value["font_size"] = static_cast<double>(node.font_size);
    value["font_weight"] = node.font_weight;
  }
  value["hit_target"] = node.hit_target;
  if (!node.children.empty()) {
    Json children = Json::array();
    for (const auto& child : node.children) children.push_back(visual_to_json(child));
    value["children"] = std::move(children);
  }
  return value;
}

[[nodiscard]] auto parse_modifiers(const Json& params) -> std::array<bool, 4> {
  // ctrl / shift / alt / meta（也接受逗号分隔的 modifiers 字符串）
  std::array<bool, 4> flags{false, false, false, false};
  if (const Json* modifiers = json_find(params, "modifiers"); modifiers != nullptr) {
    if (modifiers->is_array()) {
      for (const auto& item : *modifiers) {
        const std::string name = ascii_lower(json_as_string(item));
        if (name == "ctrl" || name == "control") flags[0] = true;
        if (name == "shift") flags[1] = true;
        if (name == "alt" || name == "option") flags[2] = true;
        if (name == "meta" || name == "cmd" || name == "super") flags[3] = true;
      }
    } else if (modifiers->is_string()) {
      for (const auto part : split(json_as_string(*modifiers), ',')) {
        const std::string name = ascii_lower(trim(part));
        if (name == "ctrl" || name == "control") flags[0] = true;
        if (name == "shift") flags[1] = true;
        if (name == "alt" || name == "option") flags[2] = true;
        if (name == "meta" || name == "cmd" || name == "super") flags[3] = true;
      }
    }
  }
  for (const auto name : {"ctrl", "shift", "alt", "meta"}) {
    // 注意：这里**不能**用 nlohmann 的 `at()`——它在键缺失时抛 out_of_range，而按修饰键
    // 是否出现过是可选的（`{"kind":"click"}` 不带任何修饰键）。`json_child` 缺键返回 null 节点。
    if (const Json& flag = json_child(params, name); flag.is_boolean() && json_as_bool(flag)) {
      const std::string key = name;
      if (key == "ctrl") flags[0] = true;
      if (key == "shift") flags[1] = true;
      if (key == "alt") flags[2] = true;
      if (key == "meta") flags[3] = true;
    }
  }
  return flags;
}

struct Frame {
  std::uint32_t length{0};
  std::string body{};
};

}  // namespace

struct Server::Impl {
  struct Client {
    std::uint64_t id{0};               ///< 稳定连接 id（自增，不随 vector erase 漂移）
    st::net::TcpStream stream{};
    std::vector<std::uint8_t> buffer{};  ///< 接收缓冲（二进制字节，非文本）
    std::size_t consumed{0};           ///< 已消费游标（避免头部 erase 的 O(n) 搬移）
    bool subscribed{false};
    bool greeted{false};               ///< 鉴权门：hello（且 token 校验通过）前拒绝一切其他方法
    /// `hello.params.agent` 原文（空 = 调用方未声明为霜天子Agent 客户端）。
    /// 不参与鉴权，只用于“这条连接是谁”的可观测性：服务端日志与 `hello` 回执都会带上它。
    std::string agent{};
    /// 本连接上刚提交了一个挂起的 `wait`：之后的请求一律**如实拒绝**。
    /// 静默挂起是最坏的形态——调用方以为“先 wait、再改状态”在做两件事，
    /// 实际第二件事永远不会被处理（本会话实测白等 6 秒），而错误里一个字都没提。
    bool waiting{false};
    std::vector<std::string> event_kinds{};
    std::string peer{};
  };

  struct PendingWait {
    std::uint64_t client{0};           ///< 稳定连接 id（非 vector 下标：erase 后下标会漂移，
                                       ///< 响应会发给错误的客户端——审视报告 P1-3）
    std::uint64_t request_id{0};
    std::string kind{};
    std::string selector{};
    std::string text{};
    /// `kind == "property"` 的期望：命中 `selector` 的元素上，`get_property(name) == value`。
    std::string property_name{};
    std::string property_value{};
    /// 该属性是否只做“存在”判定（`value` 为空时）。
    bool property_any{false};
    std::int64_t started_ms{0};        ///< 请求入队时刻（elapsed_ms 的唯一依据）
    std::int64_t deadline_ms{0};
    std::int64_t stable_since_ms{0};
    std::uint64_t last_version{0};
    std::uint64_t frames_target{0};
  };

  explicit Impl(Host& host_ref) : host(host_ref) {}

  Host& host;
  ServerOptions options{};

  st::net::TcpListener listener{};
  std::vector<std::unique_ptr<Client>> clients{};
  std::vector<PendingWait> waits{};
  std::vector<std::string> log_ring{};
  std::vector<std::string> capture_dirs{};   ///< 启动时展开后的落盘白名单
  std::uint64_t requests{0};
  std::uint64_t event_sequence{0};
  std::uint64_t next_client_id{1};
  std::uint64_t last_published_version{0};
  std::int64_t started_ms{0};
  std::uint64_t frames_seen{0};           ///< 全局帧计数（wait for=frames 用）
  bool active{false};

  /// 发送失败不再静默：写不进去的连接必然已坏（对端关闭/半开），
  /// 旧实现 `(void)send` 会把「响应丢失」留给客户端当超时猜——停摆事故里
  /// 客户端等 60s+ 也不知道发生了什么。现在：失败即返 false，由调用方回收连接。
  [[nodiscard]] auto send(Client& client, const Json& message) -> bool {
    const std::string body = json_dump(message);
    if (body.size() > options.max_frame) {
      ST_LOG_WARN("控制通道响应超过帧上限（{} 字节）", body.size());
      return false;
    }
    const auto length = static_cast<std::uint32_t>(body.size());
    std::array<std::uint8_t, 4> header{static_cast<std::uint8_t>((length >> 24U) & 0xFFU),
                                       static_cast<std::uint8_t>((length >> 16U) & 0xFFU),
                                       static_cast<std::uint8_t>((length >> 8U) & 0xFFU),
                                       static_cast<std::uint8_t>(length & 0xFFU)};
    // 帧头与体合并成一次 send：分两次发在 Nagle/慢网络下多一次拆包机会，
    // 且只需一次 would-block 判定（Windows 错误码修复后这里是安全路径）。
    std::vector<std::uint8_t> frame;
    frame.reserve(body.size() + 4);
    frame.insert(frame.end(), header.begin(), header.end());
    frame.insert(frame.end(), body.begin(), body.end());
    if (auto status = client.stream.write_all(frame); !status) {
      ST_LOG_WARN("控制通道发送失败（{}）：{}", client.peer, status.error().message);
      return false;
    }
    return true;
  }

  void respond(Client& client, std::uint64_t id, Json result) {
    Json message = Json::object();
    message["id"] = static_cast<std::uint64_t>(id);
    message["ok"] = true;
    message["result"] = std::move(result);
    (void)send(client, message);
  }

  void fail(Client& client, std::uint64_t id, ErrorCode code, std::string text) {
    Json message = Json::object();
    message["id"] = static_cast<std::uint64_t>(id);
    message["ok"] = false;
    Json error = Json::object();
    error["code"] = std::string(st::to_string(code));
    error["message"] = std::move(text);
    message["error"] = std::move(error);
    (void)send(client, message);
  }

  /// 按稳定 id 找客户端（erase 后下标会漂移；nullptr = 已断开，挂起 wait 作废）
  [[nodiscard]] auto client_by_id(std::uint64_t id) -> Client* {
    for (auto& client : clients) {
      if (client->id == id) return client.get();
    }
    return nullptr;
  }

  /// 回收已断开的客户端：同时作废它名下所有挂起 wait（旧实现只删客户端不删 wait，
  /// 悬垂 wait 到期时按漂移后的下标把响应发错人）。
  void drop_client(Client& client) {
    std::erase_if(waits, [&](const PendingWait& wait) { return wait.client == client.id; });
    auto iterator = std::find_if(clients.begin(), clients.end(),
                                 [&](const std::unique_ptr<Client>& item) { return item.get() == &client; });
    if (iterator != clients.end()) clients.erase(iterator);
  }

  void publish_to_clients(std::string_view event, const Json& data) {
    Json message = Json::object();
    message["event"] = std::string(event);
    message["seq"] = ++event_sequence;
    message["data"] = data;
    for (auto iterator = clients.begin(); iterator != clients.end();) {
      Client* client = iterator->get();
      if (!client->subscribed) {
        ++iterator;
        continue;
      }
      if (!client->event_kinds.empty()) {
        const auto& kinds = client->event_kinds;
        if (std::ranges::find(kinds, std::string(event)) == kinds.end()) {
          ++iterator;
          continue;
        }
      }
      if (!send(*client, message)) {
        // 事件推送失败 = 连接已坏：立即回收（否则坏连接永远留在列表里，每次推送都再失败一次）
        drop_client(*client);
        continue;
      }
      ++iterator;
    }
  }

  /// 组件定位：接受 `id` 与选择器风格 `#id`（智能体常用后者，容错更省一轮往返）。
  /// 检查路径是否落在白名单目录内（归一化后按前缀比较）。
  ///
  /// ## 为什么不只是"把 `\\` 换成 `/`"
  ///
  /// 这个判据曾经只做分隔符归一化，于是**同一个目录的两种写法被判成不同目录**——
  /// 实测代价（2026-11-08，册府图谱 e2e）：白名单条目是
  /// `C:/Users/ADMINI~1/AppData/Local/Temp`（`temp_dir()` 走
  /// `std::filesystem::temp_directory_path`，Windows 上给的是 **8.3 短名**），
  /// 而客户端传来的是 `C:\Users\Administrator\AppData\Local\Temp\…\x.png`（**长名**）——
  /// 逐字前缀不同，合法路径被拒。现象是"截图功能坏了"，实际是**路径身份**没归一。
  ///
  /// 两个修正（都是路径身份问题，不是安全放宽）：
  /// 1. **交给 `fs::normalize`**：它处理分隔符、`.`/`..`、结尾斜杠——
  ///    「`/tmp/` 与 `/tmp` 是同一个目录」这类判断不该每个调用点各写一遍；
  /// 2. **Windows 下大小写不敏感**：NTFS 不区分大小写，`c:/users/…` 与
  ///    `C:/Users/…` 是同一位置。对**安全判据**这样处理不会放宽范围
  ///    （只是把同一位置的两种拼写认成同一个），但漏了它会让合法请求随机被拒。
  /// 3. **两侧都取一次 `weakly_canonical`**：8.3 短名（`ADMINI~1`）与长名
  ///    （`Administrator`）指向**同一个目录**，但任何字串比较都看不出来。
  ///    只有文件系统自己知道它们等价，所以**只能向它问**（解析失败就用原串，
  ///    否则临时目录不存在这种情形会把所有写入都拒掉）。
  [[nodiscard]] auto capture_path_allowed(std::string_view path) -> bool {
    if (capture_dirs.empty()) return false;
    const auto fold = [](std::string text) -> std::string {
      std::ranges::replace(text, '\\', '/');
      // 去结尾斜杠（`/tmp/` 与 `/tmp` 是同一目录）
      while (text.size() > 1 && text.back() == '/') text.pop_back();
#if defined(_WIN32)
      std::ranges::transform(text, text.begin(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte - 'A' + 'a' : byte);
      });
#endif
      return text;
    };
    const std::string normalized = fold(fs::canonical_or_self(std::string(path)));
    for (const auto& dir : capture_dirs) {
      // 白名单目录本身也归一化（同一个口径），再比较**目录边界**
      const std::string prefix = fold(fs::canonical_or_self(dir));
      if (prefix.empty()) continue;
      if (normalized.size() <= prefix.size()) {
        if (normalized == prefix) return true;
        continue;
      }
      if (normalized.compare(0, prefix.size(), prefix) != 0) continue;
      // 边界位必须是分隔符：否则 `/tmp/evil` 会被 `/tmp/e` 误放行（前缀匹配经典错）
      if (normalized[prefix.size()] == '/') return true;
    }
    return false;
  }

  /// 白名单内容拼成一行（拒绝报错用）：报错时把实际放行目录列出来，
  /// 调用方（智能体）不必猜「控制文件目录是哪里」——裸文件名控制文件的场景里
  /// 这一行会显示 CWD 绝对路径（BACKLOG P2：旧文案不指向真因，排查多走一轮）。
  [[nodiscard]] auto capture_dirs_text() const -> std::string {
    std::string text;
    for (const auto& dir : capture_dirs) {
      if (!text.empty()) text.append("; ");
      text.append(dir);
    }
    return text;
  }

  [[nodiscard]] auto find_element(std::string_view id) -> ui::Element* {
    if (!id.empty() && id.front() == '#') id.remove_prefix(1);
    return host.root().find(id);
  }

  /// 解析 `capture` / `capture.hash` / `visual.diff` 共用的区域参数：
  /// `id`（元素边框，逻辑坐标）> `region`（显式逻辑矩形）> 空（全屏）。
  /// 三处必须同一口径——分开写会让「同一个 region 在三个方法里含义不同」。
  ///
  /// **两侧都不接受"半形参数"**：
  /// - 扁平 `x`/`y`/`width`/`height`（没用 `region` 包起来）→ 报错。
  ///   实测踩到：调用方发扁平参数、而这里只认 `region` 对象，于是**静默截了全屏**，
  ///   调用方拿到"成功"却是一张完全不对的图（比报错险得多）。
  /// - `region` 宽/高 ≤ 0 → 报错，而不是当成全屏。`IntRect{}` 在全屏分支里兼做哨兵，
  ///   若把 `width=0` 静默当全屏，"忘了传宽高"看起来就像成功。
  [[nodiscard]] auto capture_region_of(const Json& params) -> Result<math::IntRect> {
    if (const std::string target = json_get_string(params, "id"); !target.empty()) {
      ui::Element* element = find_element(target);
      if (element == nullptr) {
        return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", target));
      }
      return element->bounds().round_out();
    }
    const Json* raw = json_find(params, "region");
    if (raw == nullptr) {
      // 没给 `region`，但给了扁平的四个字段之一 ⇒ 几乎可以肯定是忘了嵌套。
      const bool has_flat = json_find(params, "x") != nullptr || json_find(params, "y") != nullptr ||
                            json_find(params, "width") != nullptr ||
                            json_find(params, "height") != nullptr;
      if (has_flat) {
        return unexpected(ErrorCode::Invalid,
                          "区域参数必须包在 region 对象里，如 {region:{x,y,width,height}}"
                          "（扁平的 x/y/width/height 会被忽略并静默截全屏）");
      }
      return math::IntRect{};   // 全屏：**唯一**合法的空区域
    }
    if (!raw->is_object()) {
      return unexpected(ErrorCode::Invalid, "region 必须是对象 {x,y,width,height}");
    }
    const math::IntRect area{static_cast<int>(json_get_i64(*raw, "x", 0)),
                             static_cast<int>(json_get_i64(*raw, "y", 0)),
                             static_cast<int>(json_get_i64(*raw, "width", 0)),
                             static_cast<int>(json_get_i64(*raw, "height", 0))};
    if (area.width <= 0 || area.height <= 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("region 宽高必须为正：{}×{}", area.width, area.height));
    }
    return area;
  }


  [[nodiscard]] auto wait_satisfied(const PendingWait& wait) -> std::optional<bool> {
    [[maybe_unused]] auto& root = host.root();
    if (wait.kind == "element" || wait.kind == "gone") {
      auto selector = ui::Selector::parse(wait.selector);
      if (!selector) return false;
      const auto matches = root.query(*selector, 1);
      const bool present = !matches.empty();
      return wait.kind == "element" ? present : !present;
    }
    if (wait.kind == "text" || wait.kind == "text_gone") {
      const auto node = root.semantics(64);
      bool found = false;
      const auto search = [&](auto&& self, const ui::SemanticsNode& item) -> void {
        if (found) return;
        if (item.text.find(wait.text) != std::string::npos ||
            item.value.find(wait.text) != std::string::npos) {
          found = true;
          return;
        }
        for (const auto& child : item.children) self(self, child);
      };
      search(search, node);
      return wait.kind == "text" ? found : !found;
    }
    if (wait.kind == "property") {
      // 等**某个元素的某个属性变成期望值**——真实开发里绝大多数等待是这个形状：
      // “文字变成 X”“列表有 N 项”“滚动到某行”。
      //
      // 旧办法只能拿 `text` 条件去碰：它把整棵语义树拼一遍（大界面上昂贵）且**只能匹配
      // 文本子串**——属性是数字/布尔/复合值时根本表达不了。
      //
      // 这里只查命中元素（选择器 + 一次 `get_property`），代价与元素数无关。
      auto selector = ui::Selector::parse(wait.selector);
      if (!selector) return false;
      const auto matches = root.query(*selector, 1);
      if (matches.empty()) return false;
      ui::Element* element = matches.front();
      if (element == nullptr) return false;
      const auto current = element->get_property(wait.property_name);
      if (!current.has_value()) {
        // 该元素没声明这个属性：如实报不满足（而不是默默当成满足）。
        return false;
      }
      return wait.property_any || *current == wait.property_value;
    }
    if (wait.kind == "stable") {
      return false;  // 由时间判定（见 poll_waits）
    }
    return std::nullopt;
  }

  void poll_waits() {
    const std::int64_t now = time::now_ms();
    for (auto iterator = waits.begin(); iterator != waits.end();) {
      PendingWait& wait = *iterator;
      Client* owner = client_by_id(wait.client);
      if (owner == nullptr) {
        // 客户端已断开：挂起 wait 作废（旧实现按下标取 clients，断开漂移后会把响应发错人）
        owner->waiting = false;  // 等待结束：这条连接恢复可用
        iterator = waits.erase(iterator);
        continue;
      }
      std::optional<bool> satisfied = wait_satisfied(wait);
      if (wait.kind == "stable") {
        const std::uint64_t version = host.root().version();
        if (version != wait.last_version) {
          wait.last_version = version;
          wait.stable_since_ms = now;
        }
        const std::int64_t stable_ms = now - wait.stable_since_ms;
        if (stable_ms >= 120) {
          Json result = Json::object();
          result["satisfied"] = true;
          result["elapsed_ms"] = static_cast<std::int64_t>(now - wait.started_ms);
          result["detail"] = "画面已稳定";
          respond(*owner, wait.request_id, std::move(result));
          owner->waiting = false;  // 等待结束：这条连接恢复可用
          iterator = waits.erase(iterator);
          continue;
        }
      } else if (wait.kind == "frames") {
        if (frames_seen >= wait.frames_target) {
          Json result = Json::object();
          result["satisfied"] = true;
          result["elapsed_ms"] = static_cast<std::int64_t>(now - wait.started_ms);
          result["detail"] = std::format("已渲染 {} 帧", frames_seen);
          respond(*owner, wait.request_id, std::move(result));
          owner->waiting = false;  // 等待结束：这条连接恢复可用
          iterator = waits.erase(iterator);
          continue;
        }
      } else if (satisfied.has_value() && *satisfied) {
        Json result = Json::object();
        result["satisfied"] = true;
        result["elapsed_ms"] = 0;
        result["detail"] = std::format("条件满足: {}", wait.kind);
        respond(*owner, wait.request_id, std::move(result));
        // 等待到此结束：这条连接必须**立刻恢复可用**（不清的话它以后每次调用
        // 都会被 `Client::waiting` 那道门拒掉——实测踩到：等完之后连 `get` 都失败）。
        owner->waiting = false;
        iterator = waits.erase(iterator);
        continue;
      }
      if (now >= wait.deadline_ms) {
        Json result = Json::object();
        result["satisfied"] = false;
        result["elapsed_ms"] = static_cast<std::int64_t>(now - wait.started_ms);
        result["detail"] = std::format("等待超时: {}", wait.kind);
        respond(*owner, wait.request_id, std::move(result));
        // 等待到此结束：这条连接必须**立刻恢复可用**（不清的话它以后每次调用
        // 都会被 `Client::waiting` 那道门拒掉——实测踩到：等完之后连 `get` 都失败）。
        owner->waiting = false;
        iterator = waits.erase(iterator);
        continue;
      }
      ++iterator;
    }
  }

  [[nodiscard]] auto handle(Client& client, std::uint64_t id, std::string_view method,
                            const Json& params, bool& deferred) -> Result<Json>;

  void dispatch_frame(Client& client, std::string_view body) {
    auto message = json_parse(body);
    if (!message) {
      Json error = Json::object();
      error["id"] = 0;
      error["ok"] = false;
      Json detail = Json::object();
      detail["code"] = "bad_request";
      // 帧都解不开 = 手揉协议的典型症状（漏了 4 字节长度前缀、长度算错、把文本当帧发），
      // 因此错误信息里先给出解析错误，再带上固定句指明该改用工具。
      detail["message"] = std::format("{}——{}", message.error().message, kAgentOnlyNotice);
      error["error"] = std::move(detail);
      (void)send(client, error);
      return;
    }
    const std::uint64_t id = json_get_i64(*message, "id", 0) < 0
                                 ? 0
                                 : static_cast<std::uint64_t>(json_get_i64(*message, "id", 0));
    const std::string method = json_get_string(*message, "method");
    const Json& params = json_child(*message, "params");
    if (method.empty()) {
      fail(client, id, ErrorCode::Invalid, std::format("缺少 method——{}", kAgentOnlyNotice));
      return;
    }
    // 鉴权门：hello 之前只允许 ping（便于探活）与 hello 本身。token 不匹配直接断连——
    // 未握手的连接没有资格调用任何方法（旧实现任何本地进程连上就能读屏/注入键鼠）。
    // 拒绝文案统一带上「只许霜天子Agent 连接」固定句：手揉协议的调用方拿到的第一句话
    // 就是“改用工具”，而不是像“选择器不对/方法不存在”那样把人引向错误方向。
    if (!client.greeted && method != "hello" && method != "ping") {
      fail(client, id, ErrorCode::Invalid,
           std::format("必须先 hello（携带 token）——{}", kAgentOnlyNotice));
      drop_client(client);
      return;
    }
    if (method == "hello" && !client.greeted) {
      // 鉴权开关：只有「显式设置且非空」的 token 才要求校验（空串 = 显式关闭鉴权）。
      const bool auth_required = options.token.has_value() && !options.token->empty();
      const std::string provided = json_get_string(params, "token");
      if (auth_required && provided != *options.token) {
        // token 错误：回错误帧后立即断连——未鉴权连接不允许逗留（探活用 ping 即可）。
        fail(client, id, ErrorCode::Invalid,
             std::format("token 校验失败：请从控制文件读取 token 并在 hello 参数携带——{}",
                         kAgentOnlyNotice));
        drop_client(client);
        return;
      }
      // `agent` 标识：霜天子Agent 的每个客户端都会在 `hello.params.agent` 里送同一句固定文本。
      // 缺失不阻断（自研脚本/旧客户端仍可用），但**如实写回**在响应里：调用方与日志都能
      // 看出“这条连接是手揉的”，而不是靠 token 漏送之类的事后症状去猜。
      client.agent = json_get_string(params, "agent");
      client.greeted = true;
    }
    ++requests;
    // —— 挂起 wait 与“同一连接重复使用”的两条硬约束 ——
    //
    // ① 等待期间**不再受理其它请求**。它们不构成“新条件”（条件由服务端每帧自查），
    //    盲区地抱在队列里就是“静默挂起”：调用方以为“先 wait、再改状态”在做两件事，
    //    实际第二件事永远不会被处理——本会话实测白等 6 秒，而错误里一个字都没提。
    //    现在当场拒绝，把“要边等边改请另开连接”说清楚。
    //
    // ② 一个连接**同时只能有一个挂起的 wait**：多个 wait 会互相抢“谁先满足”的语义，
    //    而“哪些请求会被拒”也随之变得难以推理。要并行等多个条件就开多条连接。
    if (client.waiting) {
      fail(client, id,
           ErrorCode::Invalid,
           method == "wait"
               ? "本连接已有挂起的 wait（同时只允许一个）"
               : "本连接有挂起的 wait：等待期间不再受理其它请求（它们不会构成新条件），"
                 "要边等边改请另开一条连接");
      return;
    }
    bool deferred = false;
    const std::int64_t start_ns = time::now_ns();
    client.waiting = (method == "wait");
    auto result = handle(client, id, method, params, deferred);
    // 等待已满足/超时（都走 respond 分支）→ 标志必须**立即清掉**，否则这条连接
    // 以后每次调用都被上面那道门拒掉（实测踩到：等完之后连 `get` 都失败）。
    if (!deferred) client.waiting = false;
    if (deferred) {
      // 已挂起（wait）：不立即响应
    } else if (result) {
      respond(client, id, std::move(*result));
    } else {
      fail(client, id, result.error().code, result.error().message);
    }
    if (options.log_calls) {
      // 未声明 agent 的连接在日志里显式标记：本框架自己的客户端都会带那句固定文本，
      // 留空就说明是手拼的 TCP 客户端（排查“谁在乱连”时不必再去差异帧）。
      const std::string actor = client.agent.empty() ? "agent=<未声明>" : "agent=霜天子Agent";
      const std::string line = std::format("{} [{}] {} {} {}us", time::iso8601_now(), client.peer,
                                           actor, method, (time::now_ns() - start_ns) / 1000);
      ST_LOG_INFO("control {}", line);
      log_ring.push_back(line);
      if (log_ring.size() > kKeepAliveLogLines) log_ring.erase(log_ring.begin());
    }
  }

  void accept_clients() {
    while (true) {
      auto ready = listener.wait_readable(0);
      if (!ready || !*ready) return;
      auto stream = listener.accept();
      if (!stream) return;
      auto client = std::make_unique<Client>();
      client->id = next_client_id++;
      client->peer = stream->peer_address();
      client->stream = std::move(*stream);
      client->stream.set_nonblocking(true);
      client->stream.set_no_delay(true);   // 响应是小帧：Nagle 会让后续小包等确认，白添延迟
      ST_LOG_INFO("控制通道：客户端接入 {} (#{})", client->peer, client->id);
      clients.push_back(std::move(client));
    }
  }

  void read_clients() {
    for (std::size_t index = 0; index < clients.size();) {
      Client& client = *clients[index];
      std::array<std::uint8_t, 8192> buffer{};
      bool closed = false;
      // dispatch 可能在**本轮迭代中途**回收本连接（鉴权失败/发送失败 → `drop_client`
      // 把元素从 `clients` 里 erase 掉）：此时 `client` 引用已悬垂，后续任何访问都是
      // use-after-free，包括“检查是否还在”本身（`client_by_id(client.id)` 要先读已释放的 id）。
      // 因此 id 必须在 dispatch **之前**拷出来，用拷贝判定存活。
      bool recycled = false;
      // **先探可读再读**：客户端是非阻塞的，直接 read_some 在无数据时会走「等待可读」分支，
      // 空转 5 秒后被判超时——既拖慢主循环，又会把"只是没说话"的连接误判为断开（曾因此丢掉 wait 挂起连接）。
      while (true) {
        auto readable = client.stream.wait_readable(0);
        if (!readable) {
          closed = true;
          break;
        }
        if (!*readable) break;  // 本次没有数据，保持连接
        auto chunk = client.stream.read_some(buffer);
        if (!chunk) {
          // 非阻塞下的 EAGAIN/超时按"暂时无数据"处理；真正的 EOF 由 `*chunk == 0` 表达
          if (chunk.error().code == ErrorCode::Timeout) break;
          closed = true;
          break;
        }
        if (*chunk == 0) {
          closed = true;
          break;
        }
        client.buffer.insert(client.buffer.end(), buffer.begin(),
                             buffer.begin() + static_cast<std::ptrdiff_t>(*chunk));
        if (*chunk < buffer.size()) break;
      }
      // 游标消费：帧解析不再从头 erase（每帧 O(n) 搬移），只在游标推进后一次性压实。
      while (client.buffer.size() - client.consumed >= 4) {
        const auto base = client.buffer.begin() + static_cast<std::ptrdiff_t>(client.consumed);
        const auto first = static_cast<std::uint8_t>(base[0]);
        const auto second = static_cast<std::uint8_t>(base[1]);
        const auto third = static_cast<std::uint8_t>(base[2]);
        const auto fourth = static_cast<std::uint8_t>(base[3]);
        const std::uint32_t length = (static_cast<std::uint32_t>(first) << 24U) |
                                     (static_cast<std::uint32_t>(second) << 16U) |
                                     (static_cast<std::uint32_t>(third) << 8U) |
                                     static_cast<std::uint32_t>(fourth);
        if (length == 0 || length > options.max_frame) {
          ST_LOG_WARN("控制通道：帧长度非法（{} 字节，上限 {}）来自 {}", length, options.max_frame,
                    client.peer);
          // **不能只断连**：这一支正是手揉协议的典型现场（漏写 4 字节长度前缀 / 长度算错），
          // 而旧行为是写一条日志就关连接——调用方在 recv 上只能看到 EOF，会去猜
          // “应用崩了 / 被拒”。改为先回一帧带固定提示句的错误，再断开（尽力而为：
          // 发不出去也不影响断连）。
          fail(client, 0, ErrorCode::Invalid,
               std::format("帧长度非法（{} 字节，上限 {}）：每帧必须是 4 字节大端长度 + UTF-8 JSON 体——{}",
                           length, options.max_frame, kAgentOnlyNotice));
          closed = true;
          break;
        }
        if (client.buffer.size() - client.consumed < static_cast<std::size_t>(length) + 4) break;
        const std::string body(base + 4,
                               base + 4 + static_cast<std::ptrdiff_t>(length));
        client.consumed += static_cast<std::size_t>(length) + 4;
        const std::uint64_t live_id = client.id;   // dispatch 之前拷出（见上方注释）
        dispatch_frame(client, body);        // 已被回收：立即跳出，且**不得再触碰 client**
        if (!client_by_id(live_id)) {
          recycled = true;
          break;
        }
      }
      // 连接已被回收：它后面的客户端已前移到当前下标，因此**不 ++index**（否则会跳过一个），
      // 同时跳过下面所有对 `client` 的访问（缓冲区压实/断开口志/回收都已完成或不再适用）。
      if (recycled) continue;
      if (client.consumed > 0 && !client.buffer.empty()) {
        client.buffer.erase(client.buffer.begin(),
                            client.buffer.begin() + static_cast<std::ptrdiff_t>(
                                std::min(client.consumed, client.buffer.size())));
      }
      client.consumed = 0;
      if (closed) {
        ST_LOG_INFO("控制通道：客户端断开 {}", client.peer);
        drop_client(client);
        continue;
      }
      ++index;
    }
  }

  // —─ 协议方法处理（一方法一函数；原先是一个 840 行的 if 链）─────────────
  // 统一签名：分支只用到 client / id / params / deferred；`method` 不传
  // （唯一用到它的是 handle 末尾的兜底返回）。
  [[nodiscard]] auto handle_hello(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_ping(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_tree(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_find(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_get(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_set(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_ui_create(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_ui_remove(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_invoke(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_input_mouse(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
    [[nodiscard]] auto handle_input_key(Client& client, std::uint64_t id, const Json& params,
                                       bool& deferred) -> Result<Json>;
  /// `input.drop_files`：模拟一次**文件拖放**（无头下的唯一拖放通道）。
  ///
  /// 为何需要它：拖放的真源是系统消息（`WM_DROPFILES`），而无头后端没有
  /// 窗口、收不到任何系统消息。而“拖一张图进来能不能用”是必须能被回归的
  /// 一件事（它是识别页的主入口）——所以拖放与其他输入一样，得到一条可注入通道。
  [[nodiscard]] auto handle_input_drop_files(Client& client, std::uint64_t id, const Json& params,
                                             bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_capture(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_capture_hash(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_visual_diff(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_visual(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_script(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
    [[nodiscard]] auto handle_metrics(Client& client, std::uint64_t id, const Json& params,
                                    bool& deferred) -> Result<Json>;
  /// 性能诊断（`perf`）：`snapshot`（默认）/ `start` / `stop` / `reset` / `report`。
  ///
  /// 为什么是一个方法而不是四个：**对调用方而言只存在“给我一份诊断”这一件事**；
  /// 开/停/清空只是它的参数。这样模型不必先学会四个动词再拼流程。
  [[nodiscard]] auto handle_perf(Client& client, std::uint64_t id, const Json& params,
                                 bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_events(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_theme(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_wait(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_app(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;
  /// 剪贴板（`clipboard`）：`get`（默认）/ `set`。
  ///
  /// ## 为何需要一个独立方法（而不是靠 `script`）
  ///
  /// 剪贴板是**跨进程**能力，而两个平台后端都存在“进程内闭环看起来对、跟别的应用
  /// 不通”的失败模式（X11 需 ICCCM 往返、Wayland 需 data_source 协商）。
  /// 验证这类能力必须能从**外部驱动两侧**：本方法让外部进程能读/写应用侧剪贴板，
  /// 与另一侧（`tools/linux_clipboard_check.py` 直调 X11）双向对要么。
  /// 而 `script` 默认关（进程内执行代码），拿它做验收等于要求验收环境开一个危险开关。
  [[nodiscard]] auto handle_clipboard(Client& client, std::uint64_t id, const Json& params,
                                      bool& deferred) -> Result<Json>;
  [[nodiscard]] auto handle_shutdown(Client& client, std::uint64_t id, const Json& params,
                       bool& deferred) -> Result<Json>;

  void publish_changes() {
    const std::uint64_t version = host.root().version();
    if (version == last_published_version) return;
    last_published_version = version;
    Json data = Json::object();
    data["version"] = version;
    // 变更元素 id 清单（BACKLOG「事件流完整消费」）：
    // 只报"状态/内容变了的元素"（set/invoke/输入/焦点/增删），不报纯悬浮过渡与光标闪烁——
    // 后者逐帧都在动，混进来会把事件流的信噪比拉到零。
    // 仅在发布时取走：版本未变时让它继续累积，避免"变了但还没发"的窗口里丢清单。
    Json changed = Json::array();
    for (auto& id : host.root().take_changed_ids()) changed.push_back(Json(std::move(id)));
    if (!changed.empty()) data["changed"] = std::move(changed);
    publish_to_clients("ui.changed", data);
  }
};

auto Server::Impl::handle(Client& client, std::uint64_t id, std::string_view method,
                          const Json& params, bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
  (void)root;
  if (method == "hello") { return handle_hello(client, id, params, deferred); }
  if (method == "ping") { return handle_ping(client, id, params, deferred); }
  if (method == "tree") { return handle_tree(client, id, params, deferred); }
  if (method == "find") { return handle_find(client, id, params, deferred); }
  if (method == "get") { return handle_get(client, id, params, deferred); }
  if (method == "set") { return handle_set(client, id, params, deferred); }
  if (method == "ui.create") { return handle_ui_create(client, id, params, deferred); }
  if (method == "ui.remove") { return handle_ui_remove(client, id, params, deferred); }
  if (method == "invoke") { return handle_invoke(client, id, params, deferred); }
  if (method == "input.mouse") { return handle_input_mouse(client, id, params, deferred); }
  if (method == "input.key" || method == "input.text") { return handle_input_key(client, id, params, deferred); }
  if (method == "input.drop_files") { return handle_input_drop_files(client, id, params, deferred); }
  if (method == "capture") { return handle_capture(client, id, params, deferred); }
  if (method == "capture.hash") { return handle_capture_hash(client, id, params, deferred); }
  if (method == "visual.diff") { return handle_visual_diff(client, id, params, deferred); }
  if (method == "visual") { return handle_visual(client, id, params, deferred); }
  if (method == "script") { return handle_script(client, id, params, deferred); }
  if (method == "metrics") { return handle_metrics(client, id, params, deferred); }
  if (method == "perf") { return handle_perf(client, id, params, deferred); }
  if (method == "events") { return handle_events(client, id, params, deferred); }
  if (method == "theme") { return handle_theme(client, id, params, deferred); }
  if (method == "wait") { return handle_wait(client, id, params, deferred); }
  if (method == "app") { return handle_app(client, id, params, deferred); }
  if (method == "clipboard") { return handle_clipboard(client, id, params, deferred); }
  if (method == "shutdown") { return handle_shutdown(client, id, params, deferred); }
return unexpected(ErrorCode::Unsupported, std::format("未知方法: {}", method));

}


auto Server::Impl::handle_hello([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                [[maybe_unused]] const Json& params,
                                [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
Json result = Json::object();
result["protocol"] = static_cast<std::uint64_t>(kProtocolVersion);
Json app = Json::object();
app["name"] = host.app_name();
app["version"] = host.app_version();
result["app"] = std::move(app);
// 之前这里是 `::getpid() == 0 ? 0 : 0`——**永远返回 0**（pid 从未真正上报过），
// 且 `getpid` 是 POSIX 接口，Windows 上不存在（交叉编译直接报错）。
result["pid"] = process::current_id();
result["backend"] = std::string(host.backend_name());
result["headless"] = host.headless();
Json screen = Json::object();
const math::Size viewport = host.viewport();
// 坐标语义：**协议内一切坐标均为逻辑像素**；物理像素 = 逻辑 × scale
screen["width"] = static_cast<double>(viewport.width);
screen["height"] = static_cast<double>(viewport.height);
screen["scale"] = static_cast<double>(host.device_scale());
// 系统基准缩放：应用内切档的**下限**（低于它会比同屏其他应用小一圈）。
// 上报它是为了可验证：`tools/linux_dpi_button_check.py` 靠它判定
// “切档序列不会掉到基准以下”。
screen["base_scale"] = static_cast<double>(host.base_scale());
// 缓冲倍率：**不能**用 `device_scale()`（系统缩放 1.25）——
// Wayland 的实际缓冲是 `ceil(scale)` = 2 倍。混用会让报告值跟真实缓冲对不上，
// 而验证工具据此算出的期望值会全错（我踩过：工具报红而应用其实是对的）。
screen["buffer_scale"] = static_cast<double>(host.buffer_scale());
// 真实缓冲尺寸优先取渲染器的值（`metrics.physical_*`）；拿不到才退回推算。
//
// ⚠ 不能直接用 `viewport.width × buffer_scale`：`viewport` 是 **UI 逻辑尺寸**，
// 页面缩放时它会小于窗口（surface），于是推算出的“缓冲”也跟着变小——
// 而实际缓冲是按 surface 算的、根本没变。这会让人误判成“切 DPI 时窗口变了”。
{
  const auto metrics_now = host.metrics();
  if (metrics_now.physical_width > 0) {
    screen["physical_width"] = static_cast<double>(metrics_now.physical_width);
    screen["physical_height"] = static_cast<double>(metrics_now.physical_height);
  } else {
    screen["physical_width"] =
        static_cast<double>(static_cast<float>(viewport.width) * host.buffer_scale());
    screen["physical_height"] =
        static_cast<double>(static_cast<float>(viewport.height) * host.buffer_scale());
  }
}
screen["coordinate_space"] = "logical";
// ## 指针换算自检（2026-11-29，解决一个真实的“测不到”困境）
//
// `to_logical()` 多除一次 `scale_` 的缺陷，用控制通道 `input.mouse` **测不出来**：
// 那条路收的就是逻辑坐标，直接写 `event.position`，根本不经过换算。
// 而真实鼠标注入需要 xdotool（本机没有）。所以把换算本身上报：
// 验证工具拿一组 surface-local 坐标问“换算后是多少”，逐点断言。
//
// 报告两个点就能抓住“除法方向/次数错”：
//   - (0,0) 应当是 (0,0)（原点不会因缩放而偏）；
//   - (s,s) 应当等于 scale 倍关系下的正确值。
// 若实现多除了一次，第二点会变成 s/scale，一看就穿。
{
  Json probe = Json::array();
  for (const double value : {100.0, 200.0}) {
    Json point = Json::object();
    point["surface"] = Json::array({value, value});
    const math::Point mapped = host.pointer_to_logical(math::Point{static_cast<float>(value),
                                                                   static_cast<float>(value)});
    point["logical"] = Json::array({static_cast<double>(mapped.x),
                                    static_cast<double>(mapped.y)});
    probe.push_back(std::move(point));
  }
  screen["pointer_probe"] = std::move(probe);
}
result["screen"] = std::move(screen);
Json theme = Json::object();
theme["mode"] = root.theme().mode() == ui::ThemeMode::Dark ? "dark" : "light";
result["theme"] = std::move(theme);
Json capabilities = Json::array();
  for (const auto name : {"tree", "find", "get", "set", "invoke", "ui.create", "ui.remove",
                         "input.mouse", "input.key", "input.text", "input.drop_files", "capture", "capture.hash",
                         "visual", "visual.diff", "wait", "metrics", "perf", "events", "theme",
                         "app", "clipboard"}) {
    capabilities.push_back(Json(name));
  }
// `script` 只在真正启用时上报：能力清单是"这个进程能做什么"的事实说明，
// 不能列一个一调就报 Unsupported 的方法。
if (host.script() != nullptr) capabilities.push_back(Json("script"));
result["capabilities"] = std::move(capabilities);
if (json_get_bool(params, "subscribe", false)) {
  client.subscribed = true;
  for (const auto& kind : json_get_string_array(params, "kinds")) client.event_kinds.push_back(kind);
}
// 固定提示句原样回给客户端：能对着它自检“我是不是按约定送来 handshake 的”，
// 也是手拼客户端唯一的“应该改用工具”提示。
result["notice"] = std::string(kAgentOnlyNotice);
result["agent"] = client.agent;
return result;
  
}

auto Server::Impl::handle_ping([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                               [[maybe_unused]] const Json& params,
                               [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
Json result = Json::object();
result["ts"] = static_cast<std::int64_t>(time::unix_ms());
return result;
  
}

auto Server::Impl::handle_tree([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                               [[maybe_unused]] const Json& params,
                               [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const auto depth = json_get_i64(params, "depth", 0);
// ## 输出体的裁剪（AI 可控的前提）
//
// 真实界面的整树动辄十几万字符（实测 119 节点的 gallery = 14.1 万），而这个包要经模型
// 的工具输出护标（首尾各 4K）——于是**全量树根本送不到模型眼前**，拿到的只是断在中间的
// JSON。过去只能靠调用方自己把 depth 调小，但“调到几”是瞎猜。
//
// 三个参数让**服务端**把体积管住，先裁再序列化：
// - `compact`：紧凑层级文本（一条一行，只留非缺省字段），同内容体积降一个量级；
// - `types`：只保留这些类型的节点及其祖先链（“我只看 Button 和 Input”）；
// - `max_chars`：硬上限（超出时不返回不完整的树，而是报错并指路——半棵树比不给更危险）。
const bool compact = json_get_bool(params, "compact", false);
const auto types = json_get_string_array(params, "types");
const auto max_chars = static_cast<std::size_t>(json_get_i64(params, "max_chars", 0));
const ui::SemanticsNode full = root.semantics(static_cast<std::uint32_t>(depth));
Json result = Json::object();
if (compact) {
  std::string text;
  std::size_t nodes = 0;
  const auto wanted = [&types](const std::string& type) {
    if (types.empty()) return true;
    for (const auto& item : types) if (item == type) return true;
    return false;
  };
  // 递归输出：命中自身就整枝输出；不命中也要向下探（子孙里可能有想要的）。
  std::function<bool(const ui::SemanticsNode&, int)> emit = [&](const ui::SemanticsNode& node,
                                                                int indent) -> bool {
    const bool keep = wanted(node.type);
    const std::size_t before = text.size();
    if (keep) {
      std::string line(static_cast<std::size_t>(indent) * 2, ' ');
      line += node.id.empty() ? "·" : node.id;
      line += " [" + node.type + "]";
      line += std::format(" {:.1f},{:.1f} {:.1f}x{:.1f}", static_cast<double>(node.bounds.x),
                          static_cast<double>(node.bounds.y), static_cast<double>(node.bounds.width),
                          static_cast<double>(node.bounds.height));
      if (!node.text.empty()) line += " \"" + node.text + "\"";
      if (!node.value.empty()) line += " =" + node.value;
      // 状态位：只报**非缺省**的那几个（visible/enabled 缺省为 true，其余为 false）。
      std::string flags;
      const auto add = [&flags](bool value, bool fallback, const char* name) {
        if (value == fallback) return;
        if (!flags.empty()) flags += ",";
        flags += value ? name : std::format("!{}", name);
      };
      add(node.flags.visible, true, "visible");
      add(node.flags.enabled, true, "enabled");
      add(node.flags.focused, false, "focused");
      add(node.flags.hovered, false, "hovered");
      add(node.flags.pressed, false, "pressed");
      add(node.flags.selected, false, "selected");
      add(node.flags.checked, false, "checked");
      add(node.flags.scrollable, false, "scrollable");
      add(node.flags.editable, false, "editable");
      if (!flags.empty()) line += " {" + flags + "}";
      text += line;
      text += '\n';
      ++nodes;
    }
    bool any_below = keep;
    for (const auto& child : node.children) any_below = emit(child, keep ? indent + 1 : indent) || any_below;
    if (!any_below) {
      // 整枝都没有想要的类型：撤回刚写的行（保持层级紧凑）
      text.resize(before);
      return false;
    }
    return true;
  };
  emit(full, 0);
  result["format"] = "compact";
  result["node_count"] = static_cast<std::uint64_t>(nodes);
  result["text"] = text;
  result["chars"] = static_cast<std::uint64_t>(text.size());
  if (max_chars > 0 && text.size() > max_chars) {
    return unexpected(ErrorCode::Invalid,
                      std::format("紧凑树仍超 max_chars={}（实际 {} 字符 / {} 节点）："
                                  "请调小 depth、用 types 收窄，或加 max_chars 直接分次看",
                                  max_chars, text.size(), nodes));
  }
  result["version"] = root.version();
  return result;
}
result["tree"] = semantics_to_json(full);
result["version"] = root.version();
if (max_chars > 0) {
  const std::string json = result["tree"].dump();
  if (json.size() > max_chars) {
    return unexpected(ErrorCode::Invalid,
                      std::format("树太大（{} 字符，超过 max_chars={}）："
                                  "请加 compact=true（同内容体积降一个量级）、调小 depth，或用 types 收窄",
                                  json.size(), max_chars));
  }
}
return result;
  
}

auto Server::Impl::handle_find([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                               [[maybe_unused]] const Json& params,
                               [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string selector_text = json_get_string(params, "selector");
auto selector = ui::Selector::parse(selector_text);
if (!selector) return forward_error(selector.error());

// 含点 id 的容错（BACKLOG P2 2026-10-15 轮发现）：`Selector::parse` 按 CSS 语义把
// `.` 当类型分隔符，而业务 id 常含点（`git-file-<path>`、`task-42`）——
// `find("#git-file-alpha.txt")` 被拆成 `Id: git-file-alpha + Type: txt`，count 恒 0，
// 调用方只看到「找不到元素」，离真因很远（智能体会反复撞）。
// 容错策略：**整串 id 匹配优先**——形如 `#xxx` 的纯 id 选择器先按整串试精确 id 匹配，
// 命中即用；不命中再退回 CSS 解析结果；两者都不中且 `#` 后含 `.`/`:` 时，报错文案
// 附属性写法指引（不再只有一句「找不到」）。
// 语义不变性：不带 `.`/`:`/`[` 的 `#id` 两条路径本就等价（精确 id 匹配）；带分隔符时
// 整串命中优先只会覆盖「拆分后碰巧还能中」的场景（如 `#a.b` 命中 id=a.b 的元素——
// 这正是期望的业务语义），而 CSS 拆分仍作为第二道路径保留。
std::size_t whole_id_total = 0;
const auto find_offset = static_cast<std::size_t>(std::max<std::int64_t>(0, json_get_i64(params, "offset", 0)));
const auto find_limit = static_cast<std::size_t>(json_get_i64(params, "limit", 50));
// 紧凑形态：一条匹配一行（只留非缺省字段）——全量 JSON 在几十条命中时会过万字符，
// 在工具输出护标处被截成“首 4K + 尾 4K”，**中间整段匹配直接消失**。
const bool find_compact = json_get_bool(params, "compact", false);
const auto compact_match = [](ui::Element& element) -> std::string {
  const ui::SemanticsFlags flags = element.semantics_flags();
  const math::Rect box = element.bounds();
  std::string line = element.derived_id().empty() ? "·" : element.derived_id();
  line += std::format(" [{}] {:.1f},{:.1f} {:.1f}x{:.1f}", element.type(),
                      static_cast<double>(box.x), static_cast<double>(box.y),
                      static_cast<double>(box.width), static_cast<double>(box.height));
  const std::string text_value = element.semantics_text();
  if (!text_value.empty()) line += " \"" + text_value + "\"";
  const std::string item_value = element.semantics_value();
  if (!item_value.empty()) line += " =" + item_value;
  std::string state;
  const auto add = [&state](bool value, bool fallback, const char* name) {
    if (value == fallback) return;
    if (!state.empty()) state += ",";
    state += value ? name : std::format("!{}", name);
  };
  add(flags.visible, true, "visible");
  add(flags.enabled, true, "enabled");
  add(flags.focused, false, "focused");
  add(flags.hovered, false, "hovered");
  add(flags.selected, false, "selected");
  add(flags.checked, false, "checked");
  if (!state.empty()) line += " {" + state + "}";
  return line;
};
const auto build_list = [&](const std::vector<ui::Element*>& hits) -> Json {
  Json list = Json::array();
  if (find_compact) {
    for (auto* element : hits) list.push_back(Json(compact_match(*element)));
  } else {
    for (auto* element : hits) list.push_back(ui::element_to_json(*element));
  }
  return list;
};
if (selector_text.size() >= 2 && selector_text[0] == '#') {
  const std::string whole_id = selector_text.substr(1);
  // 遇到 CSS 元字符（` ` 祖先组合子 / `>` 子代 / `[` 属性段）即不适用：容错只
  // 针对「纯 id 选择器」，混合选择器的语义不能被覆盖。
  if (whole_id.find_first_of(" >[") == std::string::npos) {
    const ui::Selector exact = ui::Selector::exact_id(whole_id);
    whole_id_total = root.query(exact, 0).size();
    if (whole_id_total > 0) {
      const auto whole_matches = root.query(exact, find_limit, find_offset);
      Json whole = Json::object();
      Json whole_list = build_list(whole_matches);
      whole["selector"] = selector_text;
      whole["count"] = static_cast<std::uint64_t>(whole_list.size());
      whole["total"] = static_cast<std::uint64_t>(whole_id_total);
      whole["offset"] = static_cast<std::uint64_t>(find_offset);
      whole["matches"] = std::move(whole_list);
      return whole;
    }
  }
}

const auto limit = find_limit;
// `total` = **命中总数**（不受 `limit`/`offset` 影响），`count` 保留为「本次返回条数」。
//
// 为何要加 `total`：旧结果里只有一个 `count`，而它其实等于 `matches.size()`——
// 于是「命中几个」与「回了几个」是同一个数，调用方拿 `limit=20` 时会把
// `count:20` 读成「命中 20 个」，明明多于 20 也看不出来。实测：小模型据此
// 误解返回结构并写出错误的解析分支——这是「名字与语义不符」最贵的形态。
// 命中总数按 `limit=0`（不限）另查一次，保证 `total` 是真数而不是被截断的值。
const auto total = root.query(*selector, 0).size();
auto matches = root.query(*selector, limit, find_offset);
Json list = build_list(matches);
// 整串与 CSS 两条路径都不中，且 `#` 后含 `.`/`:`：报错文案附属性写法指引。
// 此时 `#xxx.yyy` 多半是把含特殊字符的 id 直接写成了 CSS 语法——仅报「找不到」
// 会让调用方反复撞同一堵墙（BACKLOG：离真因很远）；指引给出可用的替代写法。
if (matches.empty() && whole_id_total == 0 && selector_text.size() >= 2 &&
    selector_text[0] == '#') {
  const std::string whole_id = selector_text.substr(1);
  if (whole_id.find_first_of(" >[") == std::string::npos &&
      whole_id.find_first_of(".:") != std::string::npos) {
    return unexpected(
        ErrorCode::NotFound,
        std::format("找不到元素：选择器 {} 未命中（含 . 或 : 的 id 会被按 CSS 语法拆分；"
                    "可用属性写法 [id=...] 精确匹配，如 [id={}]）",
                    selector_text, whole_id));
  }
}
Json result = Json::object();
result["selector"] = json_get_string(params, "selector");
result["count"] = static_cast<std::uint64_t>(list.size());
result["total"] = static_cast<std::uint64_t>(total);
result["offset"] = static_cast<std::uint64_t>(find_offset);
if (find_compact) result["format"] = "compact";
// 还有没有下一批：调用方（尤其分页取数）不必自己拿 offset+count 与 total 比。
result["has_more"] = find_offset + list.size() < total;
result["matches"] = std::move(list);
return result;
  
}

auto Server::Impl::handle_get([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                              [[maybe_unused]] const Json& params,
                              [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
ui::Element* element = find_element(json_get_string(params, "id"));
if (element == nullptr) {
  return unexpected(ErrorCode::NotFound,
                    std::format("未找到元素: {}", json_get_string(params, "id")));
}
return ui::element_snapshot(*element);
  
}

auto Server::Impl::handle_set([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                              [[maybe_unused]] const Json& params,
                              [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
ui::Element* element = find_element(json_get_string(params, "id"));
if (element == nullptr) {
  return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", json_get_string(params, "id")));
}
const Json& props = json_child(params, "props");
if (!props.is_object()) return unexpected(ErrorCode::Invalid, "props 必须是对象");
// 被拒项与 changed 对偶回传（BACKLOG 4022 方向①）：拼错名字/值不再需要 diff
// changed 才能发现。非空才带字段（与 ui.changed 事件的 "changed" 同一写法），
// 老客户端（不读 rejected）零感知。
std::vector<ui::RejectedProperty> rejected;
Json changed = ui::apply_properties(root, *element, props, &rejected);
host.request_repaint();
Json result = Json::object();
result["changed"] = std::move(changed);
if (!rejected.empty()) {
  Json list = Json::array();
  for (const auto& item : rejected) {
    Json entry = Json::object();
    entry["name"] = item.name;
    entry["reason"] = std::string(ui::to_string(item.reason));
    list.push_back(std::move(entry));
  }
  result["rejected"] = std::move(list);
}
return result;
  
}

auto Server::Impl::handle_ui_create([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                    [[maybe_unused]] const Json& params,
                                    [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string type = json_get_string(params, "type");
if (type.empty()) return unexpected(ErrorCode::Invalid, "type 不能为空");
  // 协议 `create` 按类型名建元素。这里**不**主动全量导入：控制通道是每个应用
  // 都链接的必链路径，在这里引用导入会让所有应用背整套组件（实测 gedou 11.52 MB）。
  // 语义上也不需要它：`make_element` 只会造出**产物里已有**的组件，这是对的口径——
  // “控制通道能造什么”等于“这个应用本来就有什么”，而不是“框架里有什么”。
  // （XML / 脚本应用天然会全量导入；纯 `new` 的应用按名字造重组件本就该报未知类型。）
auto created = ui::dsl::make_element(type);
if (created == nullptr) {
  return unexpected(ErrorCode::Unsupported,
                    std::format("未知组件类型: {}（见 factory 注册表）", type));
}
// 属性（可选）：在建树前先应用，行为与 `set` 一致
if (const Json* props = json_find(params, "props"); props != nullptr && props->is_object()) {
  (void)ui::apply_properties(root, *created, *props);
}
// 父元素：缺省挂到 root 内容；指定 parent 时挂为子元素。
//
// 注意「挂到 root 内容」的语义：**不替换**已有内容——改为包一层匿名容器？
// 不行（那会改变上层布局）。准确的做法是**追加到根内容容器**（若根内容是容器）
// 或把两者都放进一个新的纵向容器（保持两者都可见）。
// 这里选前者：根内容是容器 → 追加；否则（单元素根）→ 把旧内容与新元素
// 包进一个新建的纵向 Panel（两者都可见，不丢界面）。
const std::string parent_id = json_get_string(params, "parent");
const std::string key = json_get_string(params, "key");
if (!key.empty()) created->set_key(key);
const std::string explicit_id = json_get_string(params, "id");
if (!explicit_id.empty()) created->set_id(explicit_id);
ui::Element* mounted = nullptr;
if (parent_id.empty()) {
  ui::Element* root_content = root.content();
  if (root_content == nullptr) {
    mounted = created.get();
    root.set_content(std::move(created));
  } else if (dynamic_cast<ui::Panel*>(root_content) != nullptr) {
    // 根是容器：追加（不破坏已有界面）
    mounted = root_content->add_child(std::move(created));
  } else {
    // 单元素根：包一层纵向容器（旧内容 + 新元素都保留）
    auto wrapper = std::make_unique<ui::Panel>(ui::FlexDirection::Column);
    wrapper->set_id("ui-create-wrapper");
    auto detached = root.take_content();
    ui::Panel* wrapper_raw = wrapper.get();
    if (detached != nullptr) wrapper_raw->add_child(std::move(detached));
    mounted = wrapper_raw->add_child(std::move(created));
    root.set_content(std::move(wrapper));
  }
} else {
  ui::Element* parent = find_element(parent_id);
  if (parent == nullptr) {
    return unexpected(ErrorCode::NotFound, std::format("父元素未找到: {}", parent_id));
  }
  const std::int64_t index = json_get_i64(params, "index", -1);
  mounted = index < 0 ? parent->add_child(std::move(created))
                      : parent->insert_child(static_cast<std::size_t>(index),
                                             std::move(created));
}
host.request_repaint();
Json result = Json::object();
result["id"] = mounted != nullptr ? mounted->derived_id() : std::string();
result["type"] = mounted != nullptr ? std::string(mounted->type()) : std::string();
// 增删元素是结构变更：新元素登记进变更清单（客户端可据此增量处理）。
if (mounted != nullptr) root.note_changed(*mounted);
return result;
  
}

auto Server::Impl::handle_ui_remove([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                    [[maybe_unused]] const Json& params,
                                    [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string target_id = json_get_string(params, "id");
ui::Element* element = find_element(target_id);
if (element == nullptr) {
  return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", target_id));
}
// 根元素：清空内容（与 `ui.create` 的 parent 缺省配对）
if (element->parent() == nullptr) {
  root.set_content(nullptr);
} else {
  // 先记父元素再删子元素（删完子指针就悬垂了，不能再去读）：
  // 父的 children 变了 = 父这块区域变了。
  ui::Element* parent = element->parent();
  auto removed = parent->remove_child(element);
  (void)removed;
  root.note_changed(*parent);
}
host.request_repaint();
Json result = Json::object();
result["removed"] = true;
result["id"] = target_id;
return result;
  
}

auto Server::Impl::handle_invoke([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                 [[maybe_unused]] const Json& params,
                                 [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
// 动作合法性：**不用协议层白名单拦**，直接把动作交给元素。
//
// 旧的 `kActions` 名单把「组件自定义动作」挡在外面：`CodeEditor` 的
// `undo`/`redo`/`set_text`/`goto_line`/`select_all`/`copy`/`paste`/`scroll_to_line`…
// 都实现了 `invoke_action`，却因不在名单里被拒（`Unsupported`）——对自动化是
// **反向假阴性**：能力存在却报“未知动作”；而且名单要跟着每个新组件手改，天然滞后。
//
// 新口径与「动作必须能得到显式答复」的目标相容得更好：`handled` 就是权威答复，
// 拼错的动作名仍是 `handled=false`（不假装成功），而真正的组件动作终于可达。
ui::Element* element = find_element(json_get_string(params, "id"));
if (element == nullptr) {
  return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", json_get_string(params, "id")));
}
const std::string action = json_get_string(params, "action", "click");
const std::string argument = json_get_string(params, "argument");
// `force`：对“看不见的元素”也强行触发点击类动作（默认不开）。
// 默认拒绝的理由见 `ui::invoke_element` 的注释——隐藏页里的元素 `visible=true`，
// 调用方拿到就点，结果是“回调执行了、界面没变”，比找不到更难查。
const bool force = json_get_bool(params, "force", false);
const bool handled = ui::invoke_element(root, *element, action, argument, force);
host.request_repaint();
Json result = Json::object();
result["handled"] = handled;
result["action"] = action;
result["id"] = element->derived_id();
// **未处理 ≠ 成功**：`handled=false` 时响应顶层带 `error` 说明。
//
// 背景（BACKLOG P1「invoke 对未定义动作返回 ok=true」）：旧响应里 `handled=false`
// 藏在正常返回中，调用方只看 `ok` 就被骗（实测：`invoke terminal expand` 后
// 以为面板展开了，实际什么都没发生）。`ok` 语义保持不变（兼容既有客户端：
// invoke 元素存在即 ok，动作是否被处理看 `handled`），但**必须**让不读 `handled`
// 的人也能看见异常——顶层 `error` 字段就是给他们的红线。
if (!handled) {
  // 区分“元素看不见”与“组件不支持这个动作”：两者修复动作完全不同。
  const bool click_like =
      action == "click" || action == "dblclick" || action == "tripleclick";
  if (click_like && !force && !element->effective_visible()) {
    result["error"] = std::format(
        "元素 {} 当前看不见（自己或祖先 visible=false），点击未执行；"
        "确实要强行触发传 force=true",
        element->derived_id());
  } else {
    result["error"] = std::format("元素 {} 不支持动作 {}（handled=false）",
                                  element->derived_id(), action);
  }
}
// **回带变更后的属性快照**：`invoke` 之后几乎总要看一眼“变成什么了”。
// 不随身带就得再发一次 `get`——每个动作多一次往返（实测本地回环 0.1ms 可忽略，
// 但跨主机/批处理场景是实打实的一倍开销；更重要的是调用方少一步就能自查）。
// 只带**元素自己声明的属性面**（同一个 `property_names`，不另立白名单）。
Json state = Json::object();
for (const auto name : element->property_names()) {
  if (auto value = element->get_property(name); value.has_value()) {
    state[std::string(name)] = *value;
  }
}
if (!state.empty()) result["state"] = std::move(state);
const ui::SemanticsFlags flags = element->semantics_flags();
result["visible"] = flags.visible;
result["enabled"] = flags.enabled;
return result;
  
}

auto Server::Impl::handle_input_mouse([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                      [[maybe_unused]] const Json& params,
                                      [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string kind = json_get_string(params, "kind", "move");
// 窗口级指针离开：不定位任何元素，只让 UiRoot 清掉悬浮/光标残留。
// （AI 驱动验证“指针出窗后高亮不复现”就是靠它；与元素级 hover/unhover 分工
// 见 `EventKind::WindowLeave` 的注释。）
if (kind == "leave") {
  ui::Event leave;
  leave.kind = ui::EventKind::WindowLeave;
  (void)root.dispatch(leave);
  host.request_repaint();
  Json result = Json::object();
  result["handled"] = true;
  result["kind"] = kind;
  return result;
}
ui::Event event;
// —— 按 **id** 点击/移动：AI 的常见意图是“点这个元素”，而不是“点在 (x,y)” ——
// 没有这条快捷路径时，调用方必须先 `find` 拿 `bounds`、再自己算中心点，
// 而 `find` 连**不可见**元素也会返回（本会话实测因此点空两次）。
// 这里在服务端直接解析 bounds 中心，并如实拒绝“找不到 / 尺寸为空 / 不可见”。
if (const std::string target = json_get_string(params, "id"); !target.empty()) {
  ui::Element* element = find_element(target);
  if (element == nullptr) {
    return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", target));
  }
  const math::Rect box = element->bounds();
  if (box.is_empty()) {
    return unexpected(ErrorCode::Invalid,
                      std::format("元素 {} 尚未布局（bounds 为空）——先让界面跑一帧", target));
  }
  if (!element->visible()) {
    return unexpected(ErrorCode::Invalid, std::format("元素 {} 不可见，拒绝点击", target));
  }
  event.position = math::Point{box.center().x, box.center().y};
} else {
  event.position = math::Point{static_cast<float>(json_get_double(params, "x", 0.0)),
                               static_cast<float>(json_get_double(params, "y", 0.0))};
}
event.button = static_cast<int>(json_get_i64(params, "button", 1));
event.click_count = static_cast<int>(json_get_i64(params, "click_count", 1));
event.wheel_delta = static_cast<float>(json_get_double(params, "delta", 0.0));
// ## `button` 只接受 1/2/3（后端口径），其余**如实拒绝**
//
// 为什么不是“顺手把 0 映射成左键”：`button` 是**后端口径的原始值**
// （`platform_win32.cpp` 的 `push_mouse(..., 1/2/3, ...)`、`platform_x11.cpp`
// 的 1/2/3 映射）。`0` 在真实事件里只出现在不带按钮号的 `MouseMove` 上，
// 于是“按住左键拖拽”这类手势在组件侧什么都不会发生。
//
// 旧行为是**静默接受**：写 `button: 0` 的调用方拿到 `ok=true, handled=true`，
// 而组件里一次 `MouseDown` 分支都没走到。实测代价：`jianmu_e2e.py` 的三条
// 断言（拖拽旋转 / 点击计数 / 点击选中）长期报红，看起来像拾取坏了，
// 真因在脚本把 0 当成了左键。
//
// 也不映射成 1：那会让“0 = 左键”这个错误观念（图形 API 的惯例，如 X11 的
// Button1=0）继续扩散，而下一个写 0 的人依然需要被提醒。拒绝 + 写清正确值，
// 才不会在下一次换成另一个组件再踩一遭。
//
// `move` / `leave` / `wheel` 不查：它们本来就不携带按钮（真实后端也是如此）。
const int kMouseButtonMax = 3;
const bool carries_button = kind == "down" || kind == "up" || kind == "click" ||
                            kind == "dblclick" || kind == "triple" || kind == "drag";
if (carries_button && (event.button < 1 || event.button > kMouseButtonMax)) {
  return unexpected(
      ErrorCode::Invalid,
      std::format("input.mouse 的 button={} 无效：只接受 1=左 / 2=右 / 3=中"
                  "（后端口径，与真实鼠标事件一致）。注意 0 **不是**左键——"
                  "它只是不带按钮号的 move 事件的取值，"
                  "按住鼠标的 click/drag 请传 button=1。",
                  event.button));
}
const std::array<bool, 4> modifiers = parse_modifiers(params);
event.ctrl = modifiers[0];
event.shift = modifiers[1];
event.alt = modifiers[2];
event.meta = modifiers[3];

if (kind == "move") {
  event.kind = ui::EventKind::MouseMove;
} else if (kind == "down") {
  event.kind = ui::EventKind::MouseDown;
} else if (kind == "up") {
  event.kind = ui::EventKind::MouseUp;
} else if (kind == "click") {
  event.kind = ui::EventKind::MouseDown;
  (void)root.dispatch(event);
  event.kind = ui::EventKind::MouseUp;
  (void)root.dispatch(event);
  event.kind = ui::EventKind::Click;
} else if (kind == "dblclick") {
  event.kind = ui::EventKind::DoubleClick;
} else if (kind == "triple") {
  event.kind = ui::EventKind::TripleClick;
} else if (kind == "scroll" || kind == "wheel") {
  event.kind = ui::EventKind::Wheel;
} else if (kind == "drag") {
  // §6.2 声明的 drag：合成 move→down→move(to)→up 序列（拖拽语义 = 按住起点拖到终点）。
  // 之前文档声明了但实现缺失（审视报告 P0-1）——AI 按文档写 drag 必失败。
  const double to_x = json_get_double(params, "to_x", 0.0);
  const double to_y = json_get_double(params, "to_y", 0.0);
  const math::Point from = event.position;
  const math::Point to{static_cast<float>(to_x), static_cast<float>(to_y)};
  Json seq = Json::array();
  auto step = [&](ui::EventKind kind_value, math::Point at) {
    ui::Event piece = event;
    piece.kind = kind_value;
    piece.position = at;
    const bool piece_handled = root.dispatch(piece);
    Json entry = Json::object();
    entry["kind"] = std::string(kind_value == ui::EventKind::MouseDown ? "down"
                          : kind_value == ui::EventKind::MouseMove ? "move" : "up");
    entry["handled"] = piece_handled;
    seq.push_back(std::move(entry));
  };
  step(ui::EventKind::MouseMove, from);
  step(ui::EventKind::MouseDown, from);
  // 中间插一步移动（拖拽控件往往在 move 路径上响应，不是只在 up 时）
  step(ui::EventKind::MouseMove, math::Point{(from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f});
  step(ui::EventKind::MouseMove, to);
  step(ui::EventKind::MouseUp, to);
  host.request_repaint();
  Json result = Json::object();
  result["handled"] = true;
  result["kind"] = kind;
  result["from"] = bounds_to_json(math::Rect{from.x, from.y, 0, 0});
  result["to"] = bounds_to_json(math::Rect{to.x, to.y, 0, 0});
  result["steps"] = std::move(seq);
  if (ui::Element* target = root.hit_test(to); target != nullptr) {
    result["hit"] = ui::element_to_json(*target);
  }
  return result;
} else {
  return unexpected(ErrorCode::Invalid, std::format("未知鼠标消息: {}", kind));
}
Json hit = Json::object();
if (ui::Element* target = root.hit_test(event.position); target != nullptr) {
  hit = ui::element_to_json(*target);
}
const bool handled = root.dispatch(event);
// 输入是状态变更源（点击选中/拖拽/键入）：把命中元素登记进变更清单。
if (handled) {
  if (ui::Element* target = root.hit_test(event.position); target != nullptr) {
    root.note_changed(*target);
  }
}
host.request_repaint();
Json result = Json::object();
result["handled"] = handled;
result["hit"] = std::move(hit);
result["kind"] = kind;
return result;
  
}

/// 同时承载 `input.text`（原分派是合并条件，行为不变）。
auto Server::Impl::handle_input_key([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                    [[maybe_unused]] const Json& params,
                                    [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
ui::Event event;
const std::array<bool, 4> modifiers = parse_modifiers(params);
event.ctrl = modifiers[0];
event.shift = modifiers[1];
event.alt = modifiers[2];
event.meta = modifiers[3];
if (params.contains("text")) {   // 原 `method == "input.text"`：key 分支只走到下行 else
  event.kind = ui::EventKind::TextInput;
  event.text = json_get_string(params, "text");
  if (const std::string target = json_get_string(params, "id"); !target.empty()) {
    // 指定了目标就必须真把文本送进去：目标不存在或不可聚焦时**明确报错**——
    // 默默不回，事件会落到旧焦点元素上（写错元素比报告失败危险得多）。
    ui::Element* element = find_element(target);
    if (element == nullptr) {
      return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", target));
    }
    if (!root.set_focus(element)) {
      return unexpected(ErrorCode::Invalid,
                        std::format("元素不可聚焦（focusable() == false），文本无法送达: {}",
                                    target));
    }
  }
} else {
  const std::string kind = json_get_string(params, "kind", "press");
  event.key = json_get_string(params, "key");
  event.code = json_get_string(params, "code");
  event.text = json_get_string(params, "text");
  if (kind == "down") {
    event.kind = ui::EventKind::KeyDown;
  } else if (kind == "up") {
    event.kind = ui::EventKind::KeyUp;
  } else {
    // press = down + up 完整序列（旧实现只发 KeyDown：按住类语义（shift+拖拽、长按）
    // 与真实事件流不符，且按住状态会泄漏到后续事件——审视报告 P1-4）。
    event.kind = ui::EventKind::KeyDown;
    const bool down_handled = root.dispatch(event);
    event.kind = ui::EventKind::KeyUp;
    const bool up_handled = root.dispatch(event);
    host.request_repaint();
    Json result = Json::object();
    result["handled"] = down_handled || up_handled;
    const ui::Element* focused_now = root.focused();
    result["focused"] = focused_now != nullptr ? focused_now->derived_id() : std::string{};
    result["kind"] = "press";
    return result;
  }
}
if (event.kind == ui::EventKind::TextInput && event.text.empty()) {
  return unexpected(ErrorCode::Invalid, "input.text 需要 text 参数");
}
const bool handled = root.dispatch(event);
// 键盘/文本输入是状态变更源（编辑内容/焦点移动）：焦点元素登记进变更清单。
if (handled) {
  if (ui::Element* focused_now = root.focused(); focused_now != nullptr) {
    root.note_changed(*focused_now);
  }
}
host.request_repaint();
Json result = Json::object();
result["handled"] = handled;
const ui::Element* focused = root.focused();
result["focused"] = focused != nullptr ? focused->derived_id() : std::string{};
return result;
  
}

auto Server::Impl::handle_input_drop_files([[maybe_unused]] Client& client,
                                           [[maybe_unused]] std::uint64_t id,
                                           [[maybe_unused]] const Json& params,
                                           [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
  // 入参：`paths`（字符串数组，必需）+ `x` / `y`（逻辑坐标，缺省 = 视口中心）。
  //
  // 为何要给坐标：拖放的语义是“拖到**某个地方**”，而归属就是靠松手那一点
  // 命中出来的。缺省用中心只是为了让“随便拖一下”能跑，不能拿来验证
  // “拖到某个卡片上”这类真正的行为。
  ui::Event event;
  event.kind = ui::EventKind::FileDrop;
  const Json* raw = params.contains("paths") ? &params["paths"] : nullptr;
  if (raw == nullptr || !raw->is_array() || raw->empty()) {
    return unexpected(ErrorCode::Invalid, "input.drop_files 需要非空的 paths 数组");
  }
  for (const auto& each : *raw) {
    if (!each.is_string()) {
      return unexpected(ErrorCode::Invalid, "paths 里的每一项都必须是字符串");
    }
    event.paths.push_back(each.get<std::string>());
  }
  const auto viewport = host.viewport();
  event.position = math::Point{static_cast<float>(json_get_double(params, "x", viewport.width * 0.5f)),
                               static_cast<float>(json_get_double(params, "y", viewport.height * 0.5f))};
  ui::Element* target = root.hit_test(event.position);
  const bool handled = target != nullptr && root.dispatch(event);
  if (handled) root.note_changed(*target);
  host.request_repaint();
  Json result = Json::object();
  result["handled"] = handled;
  result["count"] = static_cast<std::uint64_t>(event.paths.size());
  result["at"] = bounds_to_json(math::Rect{event.position.x, event.position.y, 0.0f, 0.0f});
  result["hit"] = target != nullptr ? ui::element_to_json(*target) : Json::object();
  return result;
}

auto Server::Impl::handle_capture([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                  [[maybe_unused]] const Json& params,
                                  [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
auto region_result = capture_region_of(params);
if (!region_result) return forward_error(region_result.error());
const math::IntRect region = *region_result;
const std::string encode = json_get_string(params, "encode", "base64");
Json result = Json::object();
// 实际导出的**物理像素**尺寸。由两个分支各自从导出结果抄下，不在末尾重算（详见下方注释）。
int actual_width = 0;
int actual_height = 0;
if (encode == "file" || params.contains("path")) {
  const std::string path = json_get_string(params, "path");
  // 落盘白名单：capture 是「让应用进程写文件」的原语，不限制路径等于本地越权写
  // （审视报告 P0：客户端可指定任意 path 覆盖属主可写文件）。空 path = 应用自动命名
  // （落在自己的 shots 目录，安全）；显式 path 必须落在白名单目录内。
  if (!path.empty() && !capture_path_allowed(path)) {
    return unexpected(ErrorCode::Invalid,
                      std::format("截图落盘路径不在白名单目录内: {}（白名单：{}）",
                                  path, capture_dirs_text()));
  }
  auto saved = host.capture_to_file(path, region);
  if (!saved) return forward_error(saved.error());
  result["path"] = saved->path;
  actual_width = saved->width;
  actual_height = saved->height;
} else {
  auto png = host.capture_png(region);
  if (!png) return forward_error(png.error());
  result["base64"] = base64_encode(std::span<const std::uint8_t>(png->png));
  result["bytes"] = static_cast<std::uint64_t>(png->png.size());
  actual_width = png->width;
  actual_height = png->height;
}
result["format"] = "png";
// 回包标注：region 为**请求的**逻辑坐标（协议口径），pixel_size 为**实际导出**的物理像素尺寸。
// 两者在 HiDPI 下不同（2x 时像素尺寸是逻辑尺寸的两倍），调用方据此换算而不必猜。
//
// ⚠ `pixel_size` **必须来自导出结果**，不能拿 `region` 乘 `scale` 算：
// `region` 会被画布夹取（超出视口、起点为负都是合法输入），算出来的值在那些情况下
// 就是**谎报**——实测请求 200×200 落在右下角、文件实际 80×50，而响应写着 200×200。
// 那让"按响应校验尺寸"这件事彻底失效（比报错险得多）。
result["region"] = bounds_to_json(math::Rect{static_cast<float>(region.x),
                                               static_cast<float>(region.y),
                                               static_cast<float>(region.width),
                                               static_cast<float>(region.height)});
{
  Json pixels = Json::object();
  pixels["width"] = static_cast<std::int64_t>(actual_width);
  pixels["height"] = static_cast<std::int64_t>(actual_height);
  pixels["device_scale"] = static_cast<double>(host.device_scale());
  result["pixel_size"] = pixels;
}
return result;
  
}

auto Server::Impl::handle_capture_hash([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                       [[maybe_unused]] const Json& params,
                                       [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
// 像素哈希："画面变了没有"的快速判定（比传回 PNG 再比对便宜几个量级）。
//
// 口径：对**物理像素的 RGBA 字节**做 FNV-1a 64——含 alpha，因为"同一颜色、不同
// 透明度"在合成上不是同一画面；区域取 id/region（与 capture 同一口径，
// 见 capture_region_of）。回包带宽高与像素字节数，调用方可断言"同区域"再比哈希。
// 注意：哈希只回答"完全一致吗"——"差多少"用 visual.diff。
auto region_result = capture_region_of(params);
if (!region_result) return forward_error(region_result.error());
auto pixels = host.capture_pixels(*region_result);
if (!pixels) return forward_error(pixels.error());
Json result = Json::object();
result["hash"] = std::format("{:016x}", st::hash::fnv1a64_bytes(pixels->rgba));
result["algorithm"] = "fnv1a64";
result["width"] = static_cast<std::int64_t>(pixels->width);
result["height"] = static_cast<std::int64_t>(pixels->height);
result["bytes"] = static_cast<std::uint64_t>(pixels->rgba.size());
return result;
  
}

auto Server::Impl::handle_visual_diff([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                      [[maybe_unused]] const Json& params,
                                      [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
// 与基线图对比：「改代码→看图→断言」闭环的最后一公里（BACKLOG）；
// 以 `path` 指向的 PNG 为基线（无基线时 `write_baseline=true` 将当前帧落盘为基线），
// 结果给出差异像素占比/均值/最大差/差异包围盒——布尔断言之外的量化证据。
//
// 口径细节：
// - 基线 PNG 是**物理像素**（与 capture 一致）；两侧尺寸必须一致（不等即 Invalid，
//   不缩放对齐——缩放本身会引入差异，把「界面变了」混入）；
// - 逐像素算 RGBA 四通道最大绝对差，`threshold`（默认 0）不计入"差异像素"；
// - `tolerance`（默认 0）允许少量差异像素（抗锯齿/字体版本的微差），超限时才 `changed=true`。
const std::string path = json_get_string(params, "path");
if (path.empty()) {
  return unexpected(ErrorCode::Invalid, "visual.diff 需要 path 参数（基线 PNG 路径）");
}
const bool write_baseline = json_get_bool(params, "write_baseline", false);
auto region_result = capture_region_of(params);
if (!region_result) return forward_error(region_result.error());
auto current = host.capture_pixels(*region_result);
if (!current) return forward_error(current.error());

if (write_baseline || !fs::exists(path)) {
  if (!write_baseline) {
    return unexpected(ErrorCode::NotFound,
                      std::format("基线不存在: {}（先以 write_baseline=true 写入当前帧，或检查路径）", path));
  }
  if (!capture_path_allowed(path)) {
    return unexpected(ErrorCode::Invalid,
                      std::format("基线写入路径不在白名单目录内: {}（白名单：{}；控制文件为裸文件名时，"
                                  "白名单含进程 CWD 的绝对路径）",
                                  path, capture_dirs_text()));
  }
  codec::PngImage image;
  image.width = static_cast<std::uint32_t>(current->width);
  image.height = static_cast<std::uint32_t>(current->height);
  image.rgba = current->rgba;
  if (auto status = codec::png_write_file(path, image); !status) {
    return forward_error(status.error());
  }
  Json result = Json::object();
  result["written"] = true;
  result["path"] = path;
  result["width"] = static_cast<std::int64_t>(current->width);
  result["height"] = static_cast<std::int64_t>(current->height);
  result["hash"] = std::format("{:016x}", st::hash::fnv1a64_bytes(current->rgba));
  return result;
}

auto baseline = codec::png_read_file(path);
if (!baseline) return forward_error(baseline.error());
const std::uint32_t width = baseline->width;
const std::uint32_t height = baseline->height;
  if (static_cast<int>(width) != current->width || static_cast<int>(height) != current->height) {
    // 这个报错最常见的真因不是“截图坏了”，而是**两次用的取景范围不同**：
    // 写基线时全屏，比对时传了 `id`/`region`（或反过来），尺寸当然不同。
    // 只说“尺寸不一致”会把人引向去查渲染，而真正要改的是把两次的取景范围对齐。
    const bool scoped = params.contains("id") || params.contains("region");
    return unexpected(
        ErrorCode::Invalid,
        std::format("基线尺寸与当前截图不一致: 基线 {}x{} vs 当前 {}x{}"
                    "（不缩放对齐——缩放会引入伪差异）{}",
                    width, height, current->width, current->height,
                    scoped ? "：本次传了 id/region（或基线是全屏的），写基线与比对必须用**同一个**取景范围"
                           : "：未传 id/region，说明基线是在别的取景范围下写的"));
  }
const double threshold = json_get_double(params, "threshold", 0.0);
const double tolerance = json_get_double(params, "tolerance", 0.0);
const std::size_t pixels_total = static_cast<std::size_t>(width) * height;
std::size_t diff_pixels = 0;
double diff_sum = 0.0;
int diff_max = 0;
math::IntRect diff_bounds{};
bool bounds_valid = false;
// IntRect 无 union_with（那是 float Rect 的方法）：手写并集（取 min/max 边界）。
const auto include_pixel = [&](int x, int y) {
  if (!bounds_valid) {
    diff_bounds = math::IntRect{x, y, 1, 1};
    bounds_valid = true;
    return;
  }
  const int left = std::min(diff_bounds.x, x);
  const int top = std::min(diff_bounds.y, y);
  const int right = std::max(diff_bounds.right(), x + 1);
  const int bottom = std::max(diff_bounds.bottom(), y + 1);
  diff_bounds = math::IntRect{left, top, right - left, bottom - top};
};
for (std::size_t index = 0; index < pixels_total; ++index) {
  int channel_max = 0;
  for (int channel = 0; channel < 4; ++channel) {
    const std::size_t offset = index * 4U + static_cast<std::size_t>(channel);
    const int a = baseline->rgba[offset];
    const int b = current->rgba[offset];
    channel_max = std::max(channel_max, std::abs(a - b));
  }
  if (static_cast<double>(channel_max) <= threshold) continue;
  ++diff_pixels;
  diff_sum += static_cast<double>(channel_max);
  diff_max = std::max(diff_max, channel_max);
  include_pixel(static_cast<int>(index % width), static_cast<int>(index / width));
}
const double ratio =
    pixels_total > 0 ? static_cast<double>(diff_pixels) / static_cast<double>(pixels_total) : 0.0;
Json result = Json::object();
result["changed"] = ratio > tolerance;
result["diff_pixels"] = static_cast<std::uint64_t>(diff_pixels);
result["total_pixels"] = static_cast<std::uint64_t>(pixels_total);
result["diff_ratio"] = ratio;
result["mean_diff"] = diff_pixels > 0 ? diff_sum / static_cast<double>(diff_pixels) : 0.0;
result["max_diff"] = diff_max;
result["threshold"] = threshold;
result["tolerance"] = tolerance;
result["width"] = static_cast<std::int64_t>(width);
result["height"] = static_cast<std::int64_t>(height);
if (bounds_valid) result["diff_bounds"] = bounds_to_json(math::Rect{static_cast<float>(diff_bounds.x),
                                                                    static_cast<float>(diff_bounds.y),
                                                                    static_cast<float>(diff_bounds.width),
                                                                    static_cast<float>(diff_bounds.height)});
result["baseline_hash"] = std::format("{:016x}", st::hash::fnv1a64_bytes(baseline->rgba));
result["current_hash"] = std::format("{:016x}", st::hash::fnv1a64_bytes(current->rgba));
return result;
  
}

auto Server::Impl::handle_visual([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                [[maybe_unused]] const Json& params,
                                [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
  // 与 `tree` 同一套裁剪口径（`compact` / `types` / `max_chars`）：视觉树比语义树更大
  //（实测 gallery 94K 字符），全量回传在工具输出护标处会被截成断在中间的 JSON。
  const bool compact = json_get_bool(params, "compact", false);
  const auto types = json_get_string_array(params, "types");
  const auto max_chars = static_cast<std::size_t>(json_get_i64(params, "max_chars", 0));
  const ui::VisualNode full = root.visual_tree();
  const auto wanted = [&types](const std::string& type) {
    if (types.empty()) return true;
    for (const auto& item : types) if (item == type) return true;
    return false;
  };
  if (!compact) {
    Json result = Json::object();
    result["tree"] = visual_to_json(full);
    result["version"] = root.version();
    if (max_chars > 0) {
      const std::string json = result["tree"].dump();
      if (json.size() > max_chars) {
        return unexpected(ErrorCode::Invalid,
                          std::format("视觉树太大（{} 字符，超过 max_chars={}）："
                                      "请加 compact=true、用 types 收窄，或只截目标区域（capture 的 id/region）",
                                      json.size(), max_chars));
      }
    }
    return result;
  }
  std::string text;
  std::size_t nodes = 0;
  std::function<bool(const ui::VisualNode&, int)> emit = [&](const ui::VisualNode& node,
                                                            int indent) -> bool {
    const bool keep = wanted(node.type);
    const std::size_t before = text.size();
    if (keep) {
      std::string line(static_cast<std::size_t>(indent) * 2, ' ');
      line += node.id.empty() ? "·" : node.id;
      line += " [" + node.type + "]";
      line += std::format(" {:.1f},{:.1f} {:.1f}x{:.1f}", static_cast<double>(node.bounds.x),
                          static_cast<double>(node.bounds.y), static_cast<double>(node.bounds.width),
                          static_cast<double>(node.bounds.height));
      // 视觉树的三个“只能从绘制层看见”的量：填充色、圆角、文本色/字号/字重。
      if (!node.fill.empty()) line += " fill=" + node.fill;
      if (node.radius > 0.0f) line += std::format(" r={:.1f}", static_cast<double>(node.radius));
      if (!node.text.empty()) line += " \"" + node.text + "\"";
      if (!node.text_color.empty()) {
        line += " text=" + node.text_color;
        line += std::format(" {:.1f}px", static_cast<double>(node.font_size));
        // 字重是稳定短名（`regular`/`bold`…），默认值不报。
        if (!node.font_weight.empty() && node.font_weight != "regular") line += " w=" + node.font_weight;
      }
      if (!node.visible) line += " {invisible}";
      if (!node.hit_target) line += " {no-hit}";
      text += line;
      text += '\n';
      ++nodes;
    }
    bool any_below = keep;
    for (const auto& child : node.children) any_below = emit(child, keep ? indent + 1 : indent) || any_below;
    if (!any_below) {
      text.resize(before);
      return false;
    }
    return true;
  };
  emit(full, 0);
  if (max_chars > 0 && text.size() > max_chars) {
    return unexpected(ErrorCode::Invalid,
                      std::format("紧凑视觉树仍超 max_chars={}（实际 {} 字符 / {} 节点）：请用 types 收窄",
                                  max_chars, text.size(), nodes));
  }
  Json result = Json::object();
  result["format"] = "compact";
  result["node_count"] = static_cast<std::uint64_t>(nodes);
  result["text"] = text;
  result["chars"] = static_cast<std::uint64_t>(text.size());
  result["version"] = root.version();
  return result;
}

auto Server::Impl::handle_script([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                 [[maybe_unused]] const Json& params,
                                 [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
// ## `ST_NO_SCRIPT`：按需链接的编译期拆链（见 st.pkg 的 gbcode 目标）
//
// 定义了它 = 本产物不携带脚本引擎：调用点全部不编译 → `script_host.cpp` →
// `ext/script.cpp` → QuickJS 整链不进产物（实测 786KB）。能力清单不会列 `script`，
// 这里给一句可行动的回复而不是含糊的“未知方法”。
#ifdef ST_NO_SCRIPT
  return unexpected(ErrorCode::Unsupported,
                    "脚本能力未编入本产物（构建时定义了 ST_NO_SCRIPT；如需脚本，去掉该宏重新构建）");
#else
// 默认关闭：未开启时明确告知"该能力未启用"（而不是含糊的"未知方法"）
ui::ScriptHost* script = host.script();
if (script == nullptr) {
  return unexpected(ErrorCode::Unsupported,
                    "脚本能力未启用（需以 --st-enable-script 启动；脚本=进程内执行代码，故默认关闭）");
}
// 一个方法覆盖四种用途：执行 / 调用 / 绑定 / 读状态（AI 用同一入口完成"写逻辑 → 触发 → 验证"）
const std::string handler = json_get_string(params, "on");
if (!handler.empty()) {
  auto bound = script->bind(json_get_string(params, "selector"),
                            json_get_string(params, "event", "click"), handler);
  if (!bound) return forward_error(bound.error());
  host.request_repaint();
  Json result = Json::object();
  result["binding"] = *bound;
  return result;
}
const std::string unbind_id = json_get_string(params, "off");
if (!unbind_id.empty()) {
  Json result = Json::object();
  result["removed"] = script->unbind(unbind_id);
  return result;
}
if (json_get_bool(params, "bindings", false)) {
  Json list = Json::array();
  for (const auto& binding : script->bindings()) {
    Json item = Json::object();
    item["id"] = binding.id;
    item["selector"] = binding.selector;
    item["event"] = binding.event;
    item["handler"] = binding.handler;
    list.push_back(std::move(item));
  }
  Json result = Json::object();
  result["bindings"] = std::move(list);
  return result;
}
if (json_get_bool(params, "state", false)) {
  auto state = script->state();
  if (!state) return forward_error(state.error());
  Json result = Json::object();
  result["state"] = std::move(*state);
  return result;
}
const std::string code = json_get_string(params, "code");
if (!code.empty()) {
  auto evaluated = script->eval(code, json_get_string(params, "filename", "<control>"));
  host.request_repaint();
  if (!evaluated) return forward_error(evaluated.error());
  Json result = Json::object();
  result["result"] = std::move(*evaluated);
  result["ops"] = static_cast<std::uint64_t>(script->last_stats().ops);
  result["memory"] = static_cast<std::uint64_t>(script->last_stats().memory_used);
  return result;
}
const std::string function = json_get_string(params, "function");
if (function.empty()) {
  return unexpected(ErrorCode::Invalid, "script 需要 code / function / on / off / bindings / state 之一");
}
std::vector<Json> arguments;
const Json& raw_arguments = json_child(params, "args");
if (raw_arguments.is_array()) {
  for (const Json& item : raw_arguments) arguments.push_back(item);
}
auto called = script->call(function, arguments);
host.request_repaint();
if (!called) return forward_error(called.error());
Json result = Json::object();
result["result"] = std::move(*called);
return result;
#endif  // ST_NO_SCRIPT
  
}

auto Server::Impl::handle_metrics([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                  [[maybe_unused]] const Json& params,
                                  [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
Metrics metrics = host.metrics();
Json result = Json::object();
result["backend"] = metrics.backend;
// 渲染器必须可查：`auto` 是按实测选的，用户有权知道这一帧谁画的、以及为什么。
result["renderer"] = metrics.renderer;
result["renderer_note"] = metrics.renderer_note;
// 上屏路径（X11：MIT-SHM vs XPutImage）：与 renderer_note 并列上报——
// 两者一起构成“这一帧是谁画的、怎么送上屏的”完整事实。
result["present_note"] = metrics.present_note;
// 文字抗锯齿形态："字看着糊/带彩边"这类观感问题，第一件要确认的就是它在用哪一种
// （它随“有无窗口”与启动参数而变，不报就只能猜）
result["text_renderer"] = metrics.text_renderer;
// 网格拟合模式（off/light/normal）：同一段文字在不同档下**字形边沿不同**，
// 它与 text_renderer 一起构成“这一帧的字是怎么画的”。
result["text_fit"] = metrics.text_fit;
result["headless"] = metrics.headless;
// 当前指针形态（语义名）。光标是**系统级效果，截图里看不见**——不报出来，
// “hover 分隔线时光标变成双向箭头”就只能靠人眼验收，自动化断言无从下手。
result["cursor"] = std::string(ui::mouse_cursor_name(root.cursor()));
// 字体加载方式（映射 / 回退整读）：字体原始字节是内存占用的头号单项（实测 ~86MB），
// 而“映射不可用 → 回退整读”这件事必须可见——否则内存差异会变成谜案。
// 无字体环境（不链字体）时 `faces_loaded == 0`，如实报零。
result["font_faces_loaded"] = metrics.font_faces_loaded;
result["font_mapped_loads"] = metrics.font_mapped_loads;
result["font_read_fallbacks"] = metrics.font_read_fallbacks;
// 几何 sprite 缓存（矢量图案的重复绘制是否真的被免掉）——实测踩过“缓存永不命中"
// 只因位图坐标系漏了平移，而分析器里只看到“加了缓存反而更慢”。
result["sprite_hits"] = metrics.sprite_hits;
result["sprite_misses"] = metrics.sprite_misses;
result["sprite_rejected"] = metrics.sprite_rejected;
result["sprite_entries"] = metrics.sprite_entries;
result["device_scale"] = static_cast<double>(metrics.device_scale);
result["physical_width"] = static_cast<std::uint64_t>(metrics.physical_width);
result["physical_height"] = static_cast<std::uint64_t>(metrics.physical_height);
result["uptime_ms"] = metrics.uptime_ms;
  result["frames"] = static_cast<std::uint64_t>(metrics.frames);
result["last_frame_ms"] = metrics.last_frame_ms;
result["layout_ms"] = metrics.layout_ms;
result["paint_ms"] = metrics.paint_ms;
result["present_ms"] = metrics.present_ms;
  // “调了 present 但没送到屏幕”的帧数：>0 就是“窗口应该显示东西却空着”。
  // 它必须与 `present_ms` 分开看——后者只度量调用耗时，提前返回也照样有值
  // （2026-10-20 的软件路径空白窗口正是这样：present_ms 正常、屏幕全空）。
  result["present_skipped"] = static_cast<std::uint64_t>(metrics.present_skipped);
  result["blocking_count"] = static_cast<std::uint64_t>(metrics.blocking_count);
  result["blocking_max_ms"] = metrics.blocking_max_ms;
result["frame_p50_ms"] = metrics.frame_p50_ms;
  // 墙钟帧间隔（与帧内耗时对照见 `Metrics::wall_p50_ms` 的说明）：
  // “帧内小、墙钟大”是被限帧，“两个都大”才是真的重。
  result["wall_p50_ms"] = metrics.wall_p50_ms;
  result["wall_p95_ms"] = metrics.wall_p95_ms;
  // 下一个定时唤醒点距现在多久（ms；无登记 = -1）。
  //
  // 为何要它：帧循环"有唤醒点就睡到唤醒点"，而`tick` 每帧重登唤醒点。
  // 若这个值长期停在几百毫秒，输入就得等它醒才上屏——**回显延迟的直接量**。
  result["next_wake_in_ms"] = host.root().next_wake_in_ms();
result["frame_p95_ms"] = metrics.frame_p95_ms;
result["nodes"] = static_cast<std::uint64_t>(metrics.nodes);
  // 上一帧实际绘制的元素数：视口剔除的效果**只能**这样观测——
  // 应用跨运行的像素不确定（动画冻结值依赖帧时序），截图 A/B 不可靠。
  result["painted_elements"] = static_cast<std::uint64_t>(host.root().painted_elements());
  // 增量重绘的可观测性：上一帧是否走局部路径、重绘区域多大（AI/性能回归都用得上）。
  result["partial_frame"] = host.root().last_frame_partial();
  // **整帧成因**（局部帧时为空串）：`partial_frame=false` 只说"整帧了"，不说"为什么"。
  // 六条成因的修法完全不同（改画布/改阈值/改标脏时机/改布局），看不到成因就只能反复改代码重编。
  result["full_reason"] = host.root().last_full_reason();
  result["full_culprit"] = host.root().last_full_culprit();
  // **字形 CPU 栅格化耗时**（自上次读数起累计，读后清零）。
  //
  // 为何要它：`paint_ms` 把"CPU 栅格化字形 / GPU 提交绘制 / 纹理更新"三类成本
  // 混成一个数，而三者的修法完全不同（优化轮廓 / 减绘制调用 / 改纹理上传策略）。
  // 有了这个数就能一次分清"这一帧贵在哪一层"。
  // 实测（`CONVENTIONS.md` / 真窗口 GPU / 滚到新一屏）：
  //   paint 270ms 中，CPU 栅格化约 200ms（~500 个新汉字），其余是绘制与上传。
  result["glyph_raster_ms"] =
      static_cast<double>(st::text::g_raster_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
  result["glyph_raster_count"] =
      static_cast<std::uint64_t>(st::text::g_raster_count.exchange(0, std::memory_order_relaxed));
  // 悬停提示的**计时诊断**：延时到底有没有生效只能看这两个数——
  // “推进了几次、每次多少 ms”直接回答“等够没有”，而“气泡何时出现”是间接观测量
  //（会被帧率、鼠标事件间隔混在一起）。排查提示不弹/弹太快时先看这里。
  result["hint_update_calls"] =
      static_cast<std::uint64_t>(host.root().hint_update_calls());
  result["hint_last_delta_ms"] = host.root().hint_last_delta_ms();
  result["hint_elapsed_ms"] = host.root().hint_elapsed_ms();
  result["hint_target_calls"] =
      static_cast<std::uint64_t>(host.root().hint_target_calls());
  result["hint_target_null"] =
      static_cast<std::uint64_t>(host.root().hint_target_null_count());
  result["hint_target_changed"] =
      static_cast<std::uint64_t>(host.root().hint_target_changed_count());
  result["hint_bail_prune"] =
      static_cast<std::uint64_t>(host.root().hint_bail_prune_count());
  result["hint_bail_start"] =
      static_cast<std::uint64_t>(host.root().hint_bail_start_count());
  result["hint_start_ns"] = host.root().hint_start_ns();
  result["hint_bail_live"] =
      static_cast<std::uint64_t>(host.root().hint_bail_live_count());
  result["hint_bail_gone"] =
      static_cast<std::uint64_t>(host.root().hint_bail_gone_count());
  result["now_ns"] = st::time::now_ns();
  {
const math::IntRect painted = host.root().dirty_rect();
Json rect = Json::object();
rect["x"] = painted.x;
rect["y"] = painted.y;
rect["width"] = painted.width;
rect["height"] = painted.height;
result["dirty_rect"] = std::move(rect);
  }
result["requests"] = static_cast<std::uint64_t>(requests);
result["clients"] = static_cast<std::uint64_t>(clients.size());
Json log_value = Json::array();
for (const auto& line : log_ring) log_value.push_back(Json(line));
result["log"] = std::move(log_value);
return result;
  
}

auto Server::Impl::handle_events([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                 [[maybe_unused]] const Json& params,
                                 [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
client.subscribed = json_get_bool(params, "enable", true);
client.event_kinds = json_get_string_array(params, "kinds");
Json result = Json::object();
result["enabled"] = client.subscribed;
Json kinds = Json::array();
for (const auto& kind : client.event_kinds) kinds.push_back(Json(kind));
result["kinds"] = std::move(kinds);
return result;
  
}

auto Server::Impl::handle_theme([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                [[maybe_unused]] const Json& params,
                                [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
  // **按主题名切换**（`name`）：内置两档之外的命名主题（`cny` / `ink` / `matrix`…）。
  //
  // 为何必须是单独一个参数而不是塞进 `mode`：`mode` 的语义是**亮暗模式**（影响
  // `ThemeMode` 派生的那批 token），而命名主题是**整套调色板**——两件事，
  // 混在一起会让“`mode=ink` 到底算亮还是算暗”变成一个隐含约定。
  //
  // 存在的理由（实测缺口）：没有它就无法验证“每套主题的渐变/玻璃观感”
  // （控制通道只能切 light/dark），而这类观感差异恰恰只能逐主题看。
  if (const std::string name = json_get_string(params, "name"); !name.empty()) {
    if (auto status = host.set_theme_name(name); !status) {
      return forward_error(status.error());
    }
    host.request_repaint();
  }
  if (const std::string mode = json_get_string(params, "mode"); !mode.empty()) {
    if (mode == "light") {
      host.set_theme_mode(ui::ThemeMode::Light);
    } else if (mode == "dark") {
      host.set_theme_mode(ui::ThemeMode::Dark);
    } else if (mode == "toggle") {
      host.set_theme_mode(root.theme().mode() == ui::ThemeMode::Dark ? ui::ThemeMode::Light
                                                                   : ui::ThemeMode::Dark);
    } else {
      return unexpected(ErrorCode::Invalid, std::format("未知主题模式: {}", mode));
    }
    host.request_repaint();
  }
  // `set`：运行时改 token（稀疏覆盖，与主题文件同一套 token 名与颜色语法）。
  // 存在的理由：外观调优（"把主色换成这个值看看"）不应要求改文件 + 重启——
  // 而控制通道本来就是"让智能体可驱动应用"的入口，主题是它的一个旋钮。
  if (const Json* overrides = json_find(params, "set"); overrides != nullptr) {
    const auto applied = host.apply_theme_overrides(*overrides);
    if (!applied) return forward_error(applied.error());
    host.request_repaint();
  }
  Json result = Json::object();
  result["mode"] = root.theme().mode() == ui::ThemeMode::Dark ? "dark" : "light";
  result["name"] = root.theme().name();
  // `tokens=true`：回传完整 token 快照（导出当前主题 / 校对改动是否落地）。
  // 默认不返回：一份完整快照有 30+ 颜色 + 30+ 尺度，每次切主题都收发一遍是浪费。
  if (json_get_bool(params, "tokens", false)) {
    result["tokens"] = host.theme_snapshot();
  }
  return result;
}

auto Server::Impl::handle_wait([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                               [[maybe_unused]] const Json& params,
                               [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string kind = json_get_string(params, "for", "element");
if (kind != "element" && kind != "gone" && kind != "text" && kind != "text_gone" &&
    kind != "stable" && kind != "frames" && kind != "property") {
  return unexpected(ErrorCode::Unsupported, std::format("不支持的等待条件: {}", kind));
}
PendingWait wait;
wait.client = client.id;   // 稳定连接 id（非下标）
wait.request_id = id;
wait.kind = kind;
wait.selector = json_get_string(params, "selector");
wait.text = json_get_string(params, "text");
wait.property_name = json_get_string(params, "property");
wait.property_value = json_get_string(params, "value");
wait.property_any = json_get_string(params, "value").empty() && !params.contains("value");
wait.frames_target = frames_seen + static_cast<std::uint64_t>(
                         std::max<std::int64_t>(1, json_get_i64(params, "frames", 1)));
const std::int64_t timeout = json_get_i64(params, "timeout_ms", 5000);
wait.started_ms = time::now_ms();
wait.deadline_ms = wait.started_ms + timeout;
wait.stable_since_ms = time::now_ms();
wait.last_version = root.version();
if (kind == "element" || kind == "gone") {
  if (wait.selector.empty()) return unexpected(ErrorCode::Invalid, "wait 需要 selector");
}
if (kind == "text" || kind == "text_gone") {
  if (wait.text.empty()) return unexpected(ErrorCode::Invalid, "wait 需要 text");
}
if (kind == "property") {
  if (wait.selector.empty() || wait.property_name.empty()) {
    return unexpected(ErrorCode::Invalid,
                      "wait for=property 需要 selector 与 property（可选 value：给了就等相等，"
                      "不给只等“该属性可读”）");
  }
}
if (kind == "frames") {
  const std::int64_t want = json_get_i64(params, "frames", 0);
  if (want <= 0) return unexpected(ErrorCode::Invalid, "wait for=frames 需要正的 frames 参数");
}
// 立即满足则直接返回，不再挂起
if (kind == "stable" || kind == "frames") {
  waits.push_back(wait);
  deferred = true;
  return Json::object();
}
const std::optional<bool> satisfied = wait_satisfied(wait);
if (satisfied.has_value() && *satisfied) {
  Json result = Json::object();
  result["satisfied"] = true;
  result["elapsed_ms"] = 0;
  result["detail"] = std::format("条件已满足: {}", kind);
  return result;
}
waits.push_back(wait);
deferred = true;
return Json::object();
  
}

auto Server::Impl::handle_app([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                              [[maybe_unused]] const Json& params,
                              [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
const std::string action = json_get_string(params, "action");
if (action == "quit" || action == "close") {
  host.request_quit();
  Json result = Json::object();
  result["ok"] = true;
  result["action"] = action;
  return result;
}
  if (action == "reload" || action == "repaint") {
    host.request_repaint();
    Json result = Json::object();
    result["ok"] = true;
    return result;
  }
if (action == "set_scale" || action == "scale") {
  const double requested = json_get_double(params, "scale", 0.0);
  if (requested <= 0.0) return unexpected(ErrorCode::Invalid, "set_scale 需要正的 scale 参数");
  if (auto status = host.set_device_scale(static_cast<float>(requested)); !status) {
    return forward_error(status.error());
  }
  host.request_repaint();
  Json result = Json::object();
  result["scale"] = static_cast<double>(host.device_scale());
  result["physical_width"] = static_cast<double>(host.viewport().width * host.device_scale());
  result["physical_height"] = static_cast<double>(host.viewport().height * host.device_scale());
  return result;
}
if (action == "set_system_scale") {
  // ## 两条 DPI 路径里的第二条（见 `shell.hpp` 里那张表）
  //
  // `set_scale` 是**页内缩放**（物理不变、视野变小）；本动作是**系统缩放跟随**
  // （逻辑不变、物理变大）。两者语义相反——只验一个方向的验证工具会把
  // “两条路径其实是一回事”这种缺陷放过去，所以两条都要能从外部驱动。
  const double requested = json_get_double(params, "scale", 0.0);
  if (requested <= 0.0) return unexpected(ErrorCode::Invalid, "set_system_scale 需要正的 scale 参数");
  if (auto status = host.apply_system_scale(static_cast<float>(requested)); !status) {
    return forward_error(status.error());
  }
  host.request_repaint();
  Json result = Json::object();
  result["scale"] = static_cast<double>(host.device_scale());
  const math::Size logical = host.viewport();
  result["logical_width"] = static_cast<double>(logical.width);
  result["logical_height"] = static_cast<double>(logical.height);
  return result;
}
if (action == "log") {
  const auto limit = static_cast<std::size_t>(json_get_i64(params, "limit", 50));
  Json lines = Json::array();
  for (const auto& line : host.log_lines(limit)) lines.push_back(Json(line));
  Json result = Json::object();
  result["lines"] = std::move(lines);
  return result;
}
// —— 全局热键（2026-12-01 补齐）——
//
// `app.hotkey` 是**模拟按下**（无头下的唯一通道），不是注册：注册由应用自己
// 在启动时做完（它才知道自己要哪些键）。
//
// 为何模拟必须走宿主而不是控制通道自己记账：热键表在**后端**里（真实平台由系统
// 持有），控制通道再维护一份就是两份状态，而两份必然漂移——
// “注册成功但注入不认”这类缺陷会归因到错误的地方。
if (action == "hotkey" || action == "press_hotkey") {
  const auto hotkey_id = static_cast<int>(json_get_i64(params, "id", 0));
  if (hotkey_id <= 0) return unexpected(ErrorCode::Invalid, "app.hotkey 需要正的 id");
  if (!host.simulate_hotkey(hotkey_id)) {
    return unexpected(ErrorCode::Unsupported,
                      std::format("热键 {} 未注册（或本后端不支持模拟）", hotkey_id));
  }
  host.request_repaint();
  Json result = Json::object();
  result["ok"] = true;
  result["id"] = hotkey_id;
  return result;
}
if (action == "hotkeys") {
  Json result = Json::object();
  result["supported"] = host.global_hotkey_supported();
  Json ids = Json::array();
  for (const int each : host.registered_hotkeys()) ids.push_back(Json(each));
  result["registered"] = std::move(ids);
  return result;
}
if (action == "focus") {
  const std::string target = json_get_string(params, "id");
  if (target.empty()) return unexpected(ErrorCode::Invalid, "app.focus 需要 id");
  ui::Element* element = find_element(target);
  if (element == nullptr) return unexpected(ErrorCode::NotFound, std::format("未找到元素: {}", target));
  if (!root.set_focus(element)) {
    return unexpected(ErrorCode::Invalid,
                      std::format("元素不可聚焦（focusable() == false）: {}", target));
  }
  Json result = Json::object();
  result["ok"] = true;
  return result;
}
// —— 窗口控制（自绘窗框的那组能力；测试与自动化要能从外部驱动）——
//
// 为何需要这些动作：窗口语义（最大化/最小化/置底/铺满/尺寸）全都是**写给
// 窗口管理器的状态**，进程内属性面看不到。`tools/linux_window_semantics_check.py`
// 从 X 服务器侧读证据，但**得先有个办法把它们触发**——就是这几条动作。
// 不支持的后端（headless）会如实返回 `Unsupported`，而不是假装成功。
//
// 为何走 `root.window_control()` 而不是 `host.window_*`：`control::Host` 是控制通道
// 对宿主的**最小**接口面（tree/get/set/metrics…），窗口控制属于 `ui::WindowControl`
// （窗框组件用的那一份）。两者刻意分开——控制通道不该为了几个窗口动作就把
// `Host` 接口撑大（每多一个纯虚函数，所有 Host 实现都要跟改）。
ui::WindowControl* window_control = host.window_control();
if (window_control == nullptr) {
  return unexpected(ErrorCode::Unsupported, "本应用未提供窗口控制（WindowControl）");
}
if (action == "toggle_maximize" || action == "maximize") {
  if (!window_control->window_toggle_maximize()) {
    return unexpected(ErrorCode::Unsupported, "该后端/窗口管理器不支持最大化切换");
  }
  Json result = Json::object();
  result["ok"] = true;
  result["maximized"] = window_control->window_maximized();
  return result;
}
if (action == "stay_at_bottom") {
  const bool enabled = json_get_bool(params, "enabled", true);
  if (!window_control->window_stay_at_bottom(enabled)) {
    return unexpected(ErrorCode::Unsupported, "该后端不支持窗口置底");
  }
  Json result = Json::object();
  result["ok"] = true;
  result["enabled"] = enabled;
  return result;
}
if (action == "fit_work_area") {
  if (!window_control->window_fit_to_work_area()) {
    return unexpected(ErrorCode::Unsupported, "该后端不支持工作区铺开");
  }
  Json result = Json::object();
  result["ok"] = true;
  const math::Size size = host.viewport();
  result["width"] = static_cast<double>(size.width);
  result["height"] = static_cast<double>(size.height);
  return result;
}
if (action == "fit_monitor") {
  // 与 `fit_work_area` 的区别：那个是“工作区 92%”（普通主窗口），这个要**整块屏**
  // （桌面壳/展示）。两者后端各有入口，这里只是把第二个也暴露给外部验证。
  if (!window_control->window_fit_to_monitor()) {
    return unexpected(ErrorCode::Unsupported, "该后端不支持铺满显示器");
  }
  Json result = Json::object();
  result["ok"] = true;
  const math::Size size = host.viewport();
  result["width"] = static_cast<double>(size.width);
  result["height"] = static_cast<double>(size.height);
  return result;
}
if (action == "pointer_to_logical") {
  // ## 指针换算自检（2026-11-29，平台中立版）
  //
  // 为何不直接用 `hello.screen.pointer_probe`：那里面是**固定两点**（100/200），
  // 它们落在窗口内部，验不出“窗口逆沿映射错”这种缺陷。而验证工具真正要问的是
  // “**窗口最右边**映射到哪里”——那才同时能拓住 x11 上的“忘除 scale”
  // 与 Wayland 上的“忘乘 zoom”。
  //
  // 入参 `surface` 是**后端自己的输入坐标系**（x11/win32 = 物理客户区，
  // wayland = surface-local），回传换算后的逻辑坐标。
  const Json& surface = params["surface"];
  if (!surface.is_array() || surface.size() < 2) {
    return unexpected(ErrorCode::Invalid, "pointer_to_logical 需要 surface: [x, y]");
  }
  const double sx = surface[0].is_number() ? surface[0].get<double>() : 0.0;
  const double sy = surface[1].is_number() ? surface[1].get<double>() : 0.0;
  const math::Point mapped =
      host.pointer_to_logical(math::Point{static_cast<float>(sx), static_cast<float>(sy)});
  Json result = Json::object();
  result["logical"] = Json::array({static_cast<double>(mapped.x), static_cast<double>(mapped.y)});
  return result;
}
if (action == "system_taskbar") {
  const bool show = json_get_bool(params, "visible", true);
  if (!window_control->window_set_system_taskbar_visible(show)) {
    return unexpected(ErrorCode::Unsupported,
                      "该平台无系统任务栏概念（仅 Windows 桌面壳有意义）");
  }
  Json result = Json::object();
  result["ok"] = true;
  result["visible"] = show;
  return result;
}
if (action == "restore") {
  if (!window_control->window_restore()) {
    return unexpected(ErrorCode::Unsupported, "该后端不支持恢复窗口");
  }
  Json result = Json::object();
  result["ok"] = true;
  return result;
}
return unexpected(ErrorCode::Unsupported, std::format("未知 app 动作: {}", action));
  
}

auto Server::Impl::handle_perf([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                              [[maybe_unused]] const Json& params,
                              [[maybe_unused]] bool& deferred) -> Result<Json> {
  const std::string action = json_get_string(params, "action", "snapshot");
  const auto capacity = static_cast<std::uint32_t>(json_get_i64(params, "frames", 0));
  if (action == "start" || action == "stop") {
    const bool want_active = action == "start";
    if (!host.perf_set_active(want_active, capacity)) {
      return unexpected(ErrorCode::Unsupported, "该应用不支持运行期剖析");
    }
    // 开/停之后**立即给一份状态**：调用方不必再发一条命令才知道生效了没有。
    Json result = Json::object();
    result["ok"] = true;
    result["active"] = want_active;
    result["capacity"] = static_cast<std::uint64_t>(capacity);
    return result;
  }
  if (action == "reset") {
    host.perf_reset_samples();
    Json result = Json::object();
    result["ok"] = true;
    return result;
  }
  if (action == "snapshot" || action == "report") {
    const std::string text = host.perf_report_json(capacity);
    if (text.empty()) {
      return unexpected(ErrorCode::Unsupported,
                        "该应用未提供性能报告（Host::perf_report_json 返回空）");
    }
    // 报告是**完整 JSON 文本**：原样嵌进协议，不重新解码再编码——
    // 两者的字段顺序/浮点格式不同，会让“同一份报告”在命令行与通道下呈现不同样子。
    auto parsed = json_parse(text);
    if (!parsed.has_value()) {
      return unexpected(ErrorCode::Internal, "性能报告序列化失败");
    }
    Json result = Json::object();
    result["report"] = std::move(*parsed);
    // 额外的**粗粒度摘要**：模型看一眼就知道要不要展开 `report`。
    const Json& report = json_child(result, "report");
    const Json& findings = json_child(report, "findings");
    result["finding_count"] = static_cast<std::uint64_t>(findings.size());
    const Json& caveats = json_child(report, "caveats");
    // “这份数据能不能用来下结论”——把 ok=false 的条数直接报出来，
    // 比让调用方自己遍历数组更容易被用上。
    std::uint64_t blockers = 0;
    for (const auto& caveat : caveats) {
      if (!json_get_bool(caveat, "ok", true)) ++blockers;
    }
    result["caveat_blockers"] = blockers;
    return result;
  }
  return unexpected(ErrorCode::Unsupported, std::format("未知 perf 动作: {}", action));
}

auto Server::Impl::handle_clipboard([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,
                                    [[maybe_unused]] const Json& params,
                                    [[maybe_unused]] bool& deferred) -> Result<Json> {
  const std::string action = json_get_string(params, "action");
  Json result = Json::object();
  if (action.empty() || action == "get") {
    // 读：把后端结果**原样**区分“空”与“不支持”。
    //
    // 为何不能把失败折成空串：验证脚本必须能分辨“剪贴板真的空”与“这个后端
    // 根本读不了”（后者是真缺陷）。两者合起来会让“跨进程剪贴板坏了”彻底隐形。
    const std::string text = host.root().host_clipboard_text();
    result["text"] = text;
    result["available"] = host.root().clipboard_available();
    if (!host.root().clipboard_available()) {
      return unexpected(ErrorCode::Unsupported, "该后端的剪贴板不可用（未装 provider）");
    }
    return result;
  }
  if (action == "set") {
    const std::string text = json_get_string(params, "text");
    const bool written = host.root().host_set_clipboard_text(text);
    result["ok"] = written;
    result["writable"] = host.root().clipboard_writable();
    result["length"] = static_cast<std::uint64_t>(text.size());
    if (!written) return unexpected(ErrorCode::Unsupported, "该后端的剪贴板不可写");
    return result;
  }
  if (action == "text") {
    // 与默认分支（缺省 = get）同一个语义：读文本。显式名字便于脚本自述。
    result["text"] = host.root().host_clipboard_text();
    result["available"] = host.root().clipboard_available();
    return result;
  }
  if (action == "image") {
    // 读剪贴板**图片**（2026-12-01 补齐）：返回 base64 的 PNG。
    //
    // 为何用 base64 而不是直接塞字节数组：JSON 里字节数组没人愿意读，
    // 而 base64 是控制通道里图片的唯一通行形态（`capture` 回传也是这条路）。
    // 脚本侧一行 `base64 -d > x.png` 就能拿到真图，便于人工核验。
    std::vector<std::uint8_t> png = host.root().host_clipboard_image_png();
    result["available"] = host.root().clipboard_image_available();
    result["bytes"] = static_cast<std::uint64_t>(png.size());
    result["png_base64"] = png.empty() ? std::string() : st::base64_encode(png);
    if (png.empty()) {
      return unexpected(ErrorCode::Unsupported, "剪贴板里没有图片（或后端不支持）");
    }
    return result;
  }
  if (action == "set_image") {
    // 写剪贴板**图片**：入参 `png_base64`（与 `image` 的返回对称）。
    const std::string encoded = json_get_string(params, "png_base64");
    if (encoded.empty()) {
      return unexpected(ErrorCode::Invalid, "set_image 需要 png_base64 参数");
    }
    auto bytes = st::base64_decode(encoded);
    if (!bytes.has_value()) {
      return unexpected(ErrorCode::Invalid,
                        std::format("png_base64 解码失败：{}", bytes.error().to_string()));
    }
    const bool written = host.root().host_set_clipboard_image_png(*bytes);
    result["ok"] = written;
    result["bytes"] = static_cast<std::uint64_t>(bytes->size());
    if (!written) return unexpected(ErrorCode::Unsupported, "该后端的剪贴板不可写图片");
    return result;
  }
  if (action == "rich_text") {
    // 读剪贴板的**富文本轨**（`kind` + `content`）。
    //
    // 为何需要这个入口：`set_clipboard_rich_text` 现在会同时写**富文本与纯文本
    // 两份格式**（为了适应两类粘贴方）。要验证“两份都在”，必须能分别读回两条轨——
    // 只看 `get`（文本轨）无法区分“富文本也写了”与“只写了纯文本”。
    //
    // 同时回 `plain`：那是**纯文本轨**的内容，与 `content` 并列给出，
    // 于是“富文本是原文、纯文本是剔过标签的可见文本”这件事可以在一次调用里断言。
    if (!host.root().clipboard_rich_available()) {
      return unexpected(ErrorCode::Unsupported, "该后端没有接上富文本读侧");
    }
    const auto rich = host.root().host_clipboard_rich_text();
    result["plain"] = host.root().host_clipboard_text();
    result["available"] = !rich.first.empty();
    if (rich.first.empty()) {
      return unexpected(ErrorCode::Unsupported, "剪贴板里没有富文本");
    }
    result["kind"] = rich.first;
    result["content"] = rich.second;
    return result;
  }
  return unexpected(ErrorCode::Invalid,
                    std::format("clipboard 的 action 只接受 get / set / text / image / set_image / "
                                "rich_text，收到「{}」",
                                action));
}

auto Server::Impl::handle_shutdown([[maybe_unused]] Client& client, [[maybe_unused]] std::uint64_t id,                                   [[maybe_unused]] const Json& params,
                                   [[maybe_unused]] bool& deferred) -> Result<Json> {
  [[maybe_unused]] auto& root = host.root();
host.request_quit();
Json result = Json::object();
result["ok"] = true;
return result;
  
}

Server::Server(Host& host) : impl_(std::make_unique<Impl>(host)) {}

// 定义在**本翻译单元**（`server.cpp` 已含完整 `st/core/json.hpp`）：
// `control.hpp` 只前向声明了 `Json`（不拉入 nlohmann 的 2.5 万行），
// 而按值返回需要完整类型——把定义放在这里两边都成立。
auto Host::theme_snapshot() const -> st::Json { return st::Json::object(); }

Server::~Server() { stop(); }

auto Server::start(const ServerOptions& options) -> Result<std::uint16_t> {
  impl_->options = options;
  // 鉴权 token：未显式设置（`nullopt`）→ 自动生成。时间戳纳秒 + 指针熵 + 序号的十六进制，
  // 不追求密码学强度（本地回环 + 控制文件分发），只要求不可猜。
  if (!impl_->options.token.has_value()) {
    const std::int64_t ns = time::now_ns();
    const void* entropy = static_cast<const void*>(&impl_);
    const auto mix = static_cast<std::uint64_t>(ns) ^
                     (std::hash<const void*>{}(entropy) << 17U) ^ (impl_->next_client_id << 33U);
    impl_->options.token = std::format("{:016x}", mix);
  }
  // 落盘白名单：**显式列表优先（可为空 = 禁止落盘），未设置才用默认**。
  // 旧写法 `options.capture_dirs.empty() ? 默认 : 显式` 把“显式空向量（禁止）”
  // 当成“未设置”而扩成默认白名单——**安全语义的反向**（2026-10-14 修，同 `token`）。
  impl_->capture_dirs =
      options.capture_dirs.has_value() ? *options.capture_dirs : options.default_capture_dirs();
  auto listener = st::net::TcpListener::bind(options.bind, options.port);
  if (!listener) return forward_error(listener.error());
  listener->set_nonblocking(false);
  impl_->listener = std::move(*listener);
  impl_->active = true;
  impl_->started_ms = time::now_ms();

  if (!options.control_file.empty()) {
    Json info = Json::object();
    info["port"] = static_cast<std::uint64_t>(impl_->listener.port());
    // 又一个"恒为 0"的占位写法（同 `hello` 里那处 `getpid()`）：外部工具靠这个 pid
    // 判断进程是否还活着，写 0 等于让它永远判不出来。
    info["pid"] = static_cast<std::int64_t>(process::current_id());
    info["app"] = impl_->host.app_name();
    info["version"] = impl_->host.app_version();
    info["backend"] = std::string(impl_->host.backend_name());
    info["headless"] = impl_->host.headless();
    info["protocol"] = static_cast<std::uint64_t>(kProtocolVersion);
    // token 随控制文件分发：客户端（智能体/工具）从文件读出后在 hello 携带。
    // 显式关闭鉴权时不写该字段（客户端据此知道无需 token）。
    if (impl_->options.token.has_value() && !impl_->options.token->empty()) {
      info["token"] = *impl_->options.token;
    }
    // 固定提示句也写进控制文件：读文件发现端口的一方还没建连就先看到“只许霜天子Agent 连接”，
    // 不必先用一次错误请求去撞出这句话。
    info["notice"] = std::string(kAgentOnlyNotice);
    if (auto status = json_write_file(options.control_file, info, true); !status) {
      return forward_error(status.error());
    }
  }
  // `auth_on` 只服务下面那条日志：日志被裁（`ST_LOG_DISABLED`）时它会成“未使用变量”，
  // 而 `-Werror` 直接断构建。把计算搬进日志语句——裁掉时整行（含计算）一起消失。
  ST_LOG_INFO("控制通道已启动 tcp://{}:{}{}", options.bind, impl_->listener.port(),
              (impl_->options.token.has_value() && !impl_->options.token->empty())
                  ? "（需 token）"
                  : "（鉴权关闭）");
  return impl_->listener.port();
}

void Server::stop() {
  if (!impl_ || !impl_->active) return;
  impl_->clients.clear();
  impl_->waits.clear();
  impl_->listener.close();
  impl_->active = false;
  // 退出时清理控制文件：残留文件会让客户端把死实例误判为可控制（审视报告 P0-2）。
  // best-effort：删除失败（被占用等）不阻断退出。
  if (!impl_->options.control_file.empty()) {
    (void)fs::remove_file(impl_->options.control_file);
  }
}

void Server::poll() {
  if (!impl_ || !impl_->active) return;
  ++impl_->frames_seen;   // 每帧推进（wait for=frames 的条件源）
  impl_->accept_clients();
  impl_->read_clients();
  impl_->poll_waits();
  impl_->publish_changes();
}

void Server::publish(std::string_view event, const Json& data) {
  if (!impl_) return;
  impl_->publish_to_clients(event, data);
}

auto Server::port() const noexcept -> std::uint16_t {
  return impl_ ? impl_->listener.port() : 0;
}

auto Server::wait_handles() const -> std::vector<std::intptr_t> {
  std::vector<std::intptr_t> handles;
  if (!impl_) return handles;
  handles.push_back(impl_->listener.native_handle());
  for (const auto& client : impl_->clients) {
    if (client != nullptr) handles.push_back(client->stream.native_handle());
  }
  return handles;
}

auto Server::token() const -> std::string {
  if (!impl_ || !impl_->options.token.has_value()) return {};
  // 空串 = 显式关闭鉴权；对外同样表现为空串（与「未 start」不可区分，调用方无需区分）。
  return *impl_->options.token;
}

auto Server::client_count() const noexcept -> std::size_t {
  return impl_ ? impl_->clients.size() : 0;
}

auto Server::running() const noexcept -> bool { return impl_ && impl_->active; }

auto ServerOptions::default_capture_dirs() const -> std::vector<std::string> {
  // 系统临时目录：**先尝试取长名**。
  //
  // 为何（2026-11-08 实测）：`fs::temp_dir()` 走
  // `std::filesystem::temp_directory_path`，Windows 上它可能给 **8.3 短名**
  // （`C:/Users/ADMINI~1/AppData/Local/Temp`），而客户端传的是长名
  // （`C:/Users/Administrator/AppData/Local/Temp/...`）。两者是**同一个目录**，
  // 但字串前缀不同。虽然 `capture_path_allowed` 已按路径身份做了归一，
  // 这里再把**白名单侧**也写成长名，是为了让拒绝报文里列出的目录是**人能对上的形式**
  // （报一堆 `ADMINI~1` 会让人以为白名单配错了）。取不到就退回原值，不影响可用性。
  std::string temp = fs::temp_dir();
  if (auto resolved = fs::absolute(temp); resolved && !resolved->empty()) {
    temp = *resolved;
  }
  std::vector<std::string> dirs;
  dirs.push_back(std::move(temp));
  // 可执行文件同目录（默认 shots 目录的蓄意写应用通常在这里）
  if (auto exe = process::executable_path(); exe) {
    const std::size_t slash = exe->find_last_of("\\/");
    if (slash != std::string::npos) dirs.push_back(exe->substr(0, slash));
  }
  // 控制文件所在目录：智能体会话目录通常在这里（客户端凭控制文件发现本服务，
  // 截图直落会话目录免二次搬运——否则工作流断一截：只能先落 temp 再搬）。
  // 持有控制文件 = 已持有 token（文件权限由 OS 管），放行该目录不扩大攻击面。
  if (!control_file.empty()) {
    const std::size_t slash = control_file.find_last_of("\\/");
    if (slash != std::string::npos) {
      std::string dir = control_file.substr(0, slash == 0 ? 1 : slash);
      if (dir.size() == 1 && (dir == "/" || dir == "\\")) {
        // 控制文件在根目录：只放行根目录本身（前缀比较语义即如此，无需转殊）
      }
      dirs.push_back(std::move(dir));
    } else {
      // 裸文件名（无分隔符）：控制文件落在进程 CWD，白名单必须放行**该目录的绝对路径**，
      // 不能放行字面 "."——客户端请求的 path 是绝对路径，前缀比较永远不匹配，
      // 该目录下会全部拒绝（BACKLOG P2 2026-10-15：视觉断言基线写入莫名被拒的真因）。
      // `current_dir()` 走 `generic_u8string()`（正斜杠、UTF-8），与
      // `capture_path_allowed` 的归一化比较口径一致。
      const auto cwd = fs::current_dir();
      if (cwd) dirs.push_back(*cwd);
    }
  }
  return dirs;
}

}  // namespace st::control
