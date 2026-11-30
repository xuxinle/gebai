#include "st/core/time.hpp"

#include <array>
#include <chrono>
#include <ctime>
#include <format>

namespace st::time {
namespace {

/// 与 `time.hpp` 的约定一致：`<chrono>` 只活在本翻译单元里，不上浮到头文件。
using SteadyClock = std::chrono::steady_clock;
using SystemClock = std::chrono::system_clock;

/// 天数 → 公历年月日（Howard Hinnant 的 civil_from_days，全部整数运算，无平台时区依赖）。
struct CivilDate {
  std::int64_t year{1970};
  unsigned month{1};
  unsigned day{1};
};

[[nodiscard]] constexpr auto civil_from_days(std::int64_t days) noexcept -> CivilDate {
  const std::int64_t shifted = days + 719468;
  const std::int64_t era = (shifted >= 0 ? shifted : shifted - 146096) / 146097;
  const auto doe = static_cast<unsigned>(shifted - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const std::int64_t year = static_cast<std::int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned day = doy - (153 * mp + 2) / 5 + 1;
  const unsigned month = mp < 10 ? mp + 3 : mp - 9;
  return CivilDate{year + (month <= 2 ? 1 : 0), month, day};
}

[[nodiscard]] constexpr auto floor_div(std::int64_t value, std::int64_t divisor) noexcept
    -> std::int64_t {
  const std::int64_t quotient = value / divisor;
  const std::int64_t remainder = value % divisor;
  return (remainder != 0 && ((remainder < 0) != (divisor < 0))) ? quotient - 1 : quotient;
}

}  // namespace

auto now_ns() noexcept -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch())
      .count();
}

auto unix_ms() noexcept -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(SystemClock::now().time_since_epoch())
      .count();
}

auto iso8601_utc(std::int64_t unix_millis) -> std::string {
  const std::int64_t seconds = floor_div(unix_millis, 1000);
  std::int64_t millis = unix_millis - seconds * 1000;
  if (millis < 0) millis += 1000;
  const std::int64_t days = floor_div(seconds, 86400);
  const std::int64_t second_of_day = seconds - days * 86400;
  const CivilDate date = civil_from_days(days);
  const auto hour = static_cast<unsigned>(second_of_day / 3600);
  const auto minute = static_cast<unsigned>((second_of_day % 3600) / 60);
  const auto second = static_cast<unsigned>(second_of_day % 60);
  return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:03d}Z", date.year, date.month,
                     date.day, hour, minute, second, static_cast<unsigned>(millis));
}

auto iso8601_now() -> std::string { return iso8601_utc(unix_ms()); }

auto hhmm_at_offset(std::int64_t unix_millis, std::int64_t offset_seconds) -> std::string {
  // 用 `floor_div` 而不是 `/`：后者向零截断，负的毫秒/秒会折到错误的一天。
  const std::int64_t seconds = floor_div(unix_millis, 1000) + offset_seconds;
  const std::int64_t second_of_day = seconds - floor_div(seconds, 86400) * 86400;
  return std::format("{:02}:{:02}", second_of_day / 3600, (second_of_day / 60) % 60);
}

auto format_now(std::string_view format) -> std::string {
  // 本地时间的字段分解（状态栏/日志前缀用途，时区跟随系统）：平台差异下沉在
  // platform_time.cpp（MSVC/MinGW 无 localtime_r；CONVENTIONS §10 第 1 条——差异只进平台层）。
  const std::time_t now = static_cast<std::time_t>(unix_ms() / 1000);
  const std::tm fields = local_fields(now);
  std::string out;
  out.reserve(format.size() + 4);
  for (std::size_t index = 0; index < format.size(); ++index) {
    // 占位形如 `{Y}`/`{m}`：遇 `{` 且其后两字符为 `X}` 时替换，其余原样。
    if (format[index] == '{' && index + 2 < format.size() && format[index + 2] == '}') {
      const char token = format[index + 1];
      int value = -1;
      switch (token) {
        case 'Y': value = fields.tm_year + 1900; break;
        case 'm': value = fields.tm_mon + 1; break;
        case 'd': value = fields.tm_mday; break;
        case 'H': value = fields.tm_hour; break;
        case 'M': value = fields.tm_min; break;
        case 'S': value = fields.tm_sec; break;
        default: break;
      }
      if (value >= 0) {
        out += token == 'Y' ? std::format("{:04d}", value) : std::format("{:02d}", value);
        index += 2;
        continue;
      }
    }
    out.push_back(format[index]);
  }
  return out;
}

auto format_duration_ns(std::int64_t nanos) -> std::string {
  const double value = static_cast<double>(nanos);
  if (nanos < 1'000) return std::format("{}ns", nanos);
  if (nanos < 1'000'000) return std::format("{:.2f}us", value / 1'000.0);
  if (nanos < 1'000'000'000) return std::format("{:.2f}ms", value / 1'000'000.0);
  if (nanos < 60'000'000'000) return std::format("{:.2f}s", value / 1'000'000'000.0);
  const auto total_seconds = static_cast<std::int64_t>(value / 1'000'000'000.0);
  return std::format("{}m{:02d}s", total_seconds / 60, total_seconds % 60);
}

}  // namespace st::time
