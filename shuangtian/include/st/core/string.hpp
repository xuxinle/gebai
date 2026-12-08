#pragma once

/// 字符串与 UTF-8 工具（`std::string` / `std::string_view` 语义，禁止 `char*` 运算）。
/// UTF-8 一律按码点处理，切片以码点为单位（UI 文本布局依赖该语义）。

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace st {

/// 单个 UTF-8 码点及其字节长度。
struct Codepoint {
  char32_t value{0};
  std::uint8_t bytes{0};  ///< 1..4；非法序列返回 1（按替换字符处理）
};

[[nodiscard]] auto is_ascii(std::string_view text) noexcept -> bool;
[[nodiscard]] auto ascii_lower(std::string_view text) -> std::string;
[[nodiscard]] auto ascii_upper(std::string_view text) -> std::string;
[[nodiscard]] auto ascii_iequals(std::string_view a, std::string_view b) noexcept -> bool;
[[nodiscard]] auto ascii_starts_with_ci(std::string_view text, std::string_view prefix) noexcept -> bool;

/// 大小写归一（ASCII 快路径）：纯 ASCII 输入等价 `ascii_lower/upper`；含非 ASCII 时
/// 其余字节原样保留（UI 场景的 key/扩展名归一用，不做 Unicode 语义折叠）。
[[nodiscard]] auto lower(std::string_view text) -> std::string;
[[nodiscard]] auto upper(std::string_view text) -> std::string;

[[nodiscard]] auto trim(std::string_view text) -> std::string_view;
[[nodiscard]] auto trim_start(std::string_view text) -> std::string_view;
[[nodiscard]] auto trim_end(std::string_view text) -> std::string_view;

/// 按分隔符切分（保留空段；不分配字符串，返回视图）。
[[nodiscard]] auto split(std::string_view text, char sep) -> std::vector<std::string_view>;
[[nodiscard]] auto split_str(std::string_view text, std::string_view sep) -> std::vector<std::string_view>;
/// 按任意空白切分并丢弃空段（命令行/清单解析用）。
[[nodiscard]] auto split_whitespace(std::string_view text) -> std::vector<std::string_view>;
[[nodiscard]] auto join(const std::vector<std::string_view>& parts, std::string_view sep) -> std::string;
[[nodiscard]] auto replace_all(std::string_view text, std::string_view from, std::string_view to) -> std::string;

[[nodiscard]] auto parse_i64(std::string_view text) -> std::optional<std::int64_t>;
[[nodiscard]] auto parse_u64(std::string_view text) -> std::optional<std::uint64_t>;
[[nodiscard]] auto parse_f64(std::string_view text) -> std::optional<double>;
[[nodiscard]] auto parse_bool(std::string_view text) -> std::optional<bool>;

/// 数字 → 文本（避免 std::format 的本地化差异，固定 C locale 语义）。
[[nodiscard]] auto to_string(std::int64_t value) -> std::string;
[[nodiscard]] auto to_string(std::uint64_t value) -> std::string;
[[nodiscard]] auto to_string(double value) -> std::string;

// —— UTF-8 ——

/// 从 `index` 处解码一个码点并前进（非法字节按单字节替换处理，不抛错）。
[[nodiscard]] auto decode_utf8(std::string_view text, std::size_t& index) -> Codepoint;
auto encode_utf8(char32_t codepoint, std::string& out) -> void;
[[nodiscard]] auto utf8_encode(std::u32string_view codepoints) -> std::string;
[[nodiscard]] auto utf8_decode(std::string_view text) -> std::u32string;
/// 码点数量（越界字节计入）。
[[nodiscard]] auto utf8_length(std::string_view text) noexcept -> std::size_t;
/// 按码点切片：[begin, begin+count) 的字节视图（越界自动夹取）。
[[nodiscard]] auto utf8_slice(std::string_view text, std::size_t begin, std::size_t count) -> std::string_view;
/// 第 n 个码点的字节偏移（n == 长度时返回字节长度）。
[[nodiscard]] auto utf8_offset(std::string_view text, std::size_t index) noexcept -> std::size_t;
/// 第 `index` 字节处**所在码点**的起始字节偏移（光标向左一步）。
///
/// 语义（正式定义，与 `utf8_next` 配成一对）：
/// - `index == 0` → `0`；
/// - `index >= text.size()` → **最后一个码点的起点**（文本非空）/ `0`（空文本）；
///   即「光标在文末时向左一步」——这是**编辑场景的默认**（打字后光标停在文末，
///   退格必须删掉末码点而不是什么都不删）；
/// - 否则从 `index - 1` 往回跳过 ASCII 延续字节（`10xxxxxx`）到该码点首字节。
///
/// 注：若 `index` 恰落在某码点的延续字节上（非法光标位置），返回该码点首字节——
/// 即“左移到所在码点起点”，不复原调用方传入的越界偏移。
[[nodiscard]] auto utf8_prev(std::string_view text, std::size_t index) noexcept -> std::size_t;
/// 第 `index` 字节处**所在码点之后**的起始字节偏移（光标向右一步）。
///
/// 语义（正式定义，与 `utf8_prev` 配成一对）：
/// - `index + 1 > text.size()` → `text.size()`（已到/越过文末）；
/// - 否则从 `index + 1` 往后跳过 ASCII 延续字节，得到下一个码点起点。
[[nodiscard]] auto utf8_next(std::string_view text, std::size_t index) noexcept -> std::size_t;
[[nodiscard]] auto utf8_is_valid(std::string_view text) noexcept -> bool;

[[nodiscard]] constexpr auto is_space_codepoint(char32_t value) noexcept -> bool {
  return value == U' ' || value == U'\t' || value == U'\n' || value == U'\r' || value == U'\f' || value == U'\v';
}

/// 把文本转义为可安全单行打印的形式（控制字符转 `\xNN`）。
[[nodiscard]] auto escape_control(std::string_view text) -> std::string;

// —— 文本 ⇄ 字节视图 ——
//
// 为什么需要它们：`std::span<const std::uint8_t>` 与 `std::string` 之间的转换到处
// 都要做（网络/哈希/压缩/编码入口），而手写 `reinterpret_cast<const std::uint8_t*>(
// text.data())` 在本仓库是禁用的（L6：位级重解释只能出现在 `platform_*`/`simd*`）。
// 这两个函数就是那个「单点封装」——它自己没有双关（`std::byte` 与 `char` 的别名
// 关系由标准保证），调用方拿到的是干净的字节视图。
[[nodiscard]] auto to_bytes(std::string_view text) noexcept
    -> std::span<const std::uint8_t>;
[[nodiscard]] auto to_bytes(std::span<const std::byte> bytes) noexcept
    -> std::span<const std::uint8_t>;
[[nodiscard]] auto to_string_view(std::span<const std::uint8_t> bytes) noexcept
    -> std::string_view;

}  // namespace st
