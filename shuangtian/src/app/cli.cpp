#include "st/app/cli.hpp"

#include <format>
#include <string>
#include <string_view>

#include "st/core/fs.hpp"
#include "st/core/json.hpp"
#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/perf/clock.hpp"
#include "st/perf/report.hpp"

namespace st::app {
namespace {

/// 取 `--name value` 形式的下一个参数（越界或缺失即报错）。
[[nodiscard]] auto next_value(int argc, char** argv, int& index, std::string_view name)
    -> Result<std::string> {
  if (index + 1 >= argc) {
    return unexpected(ErrorCode::Invalid, std::format("{} 缺少取值", name));
  }
  ++index;
  return std::string(argv[index]);
}

[[nodiscard]] auto parse_int(std::string_view text, std::string_view name) -> Result<int> {
  auto parsed = parse_i64(text);
  if (!parsed.has_value()) {
    return unexpected(ErrorCode::Invalid, std::format("{} 的取值不是整数: {}", name, text));
  }
  return static_cast<int>(*parsed);
}

[[nodiscard]] auto parse_float(std::string_view text, std::string_view name) -> Result<float> {
  auto parsed = parse_f64(text);
  if (!parsed.has_value() || *parsed <= 0.0) {
    return unexpected(ErrorCode::Invalid, std::format("{} 的取值不是正数: {}", name, text));
  }
  return static_cast<float>(*parsed);
}

/// 把 `--name=value`（GNU 长选项惯例）拆成 `--name` + `value`。
///
/// 为何必须支持：这是**外部驱动方写熟的形式**——README 的启动示例、
/// `tools/x11_win_check.py` 的启动命令行都用 `--st-backend=x11`。旧解析器只认
/// 空格形式，于是那些文档与工具一跑就是「未知参数: --st-backend=x11」退出，
/// 症状是「应用起不来、等不到控制通道就绪」——看上去像 Linux 适配坏了，
/// 实际是命令行方言不兼容。两种写法都接，文档与工具哪个都不必改。
struct SplitArgument {
  std::string_view name;   // 去掉 `=value` 部分（无 `=` 时就是原参数）
  std::string_view inline_value;  // `=` 之后的部分；空 = 没有内联值
  bool has_inline = false;
};

[[nodiscard]] auto split_inline_value(std::string_view argument) -> SplitArgument {
  // 只对**长选项**拆（`--x=y`）：短选项 `-x` 允许值里带 `=`（如 `-o a=b`），
  // 而本仓的短选项只有 `-h`，没有取值形态，故一刀切按「以 -- 开头」判定。
  if (argument.size() < 3 || argument[0] != '-' || argument[1] != '-') return {argument, {}, false};
  const std::size_t equals = argument.find('=');
  if (equals == std::string_view::npos) return {argument, {}, false};
  return {argument.substr(0, equals), argument.substr(equals + 1), true};
}

}  // namespace

auto common_options_usage(std::string_view program) -> std::string {
  return std::format(
      "用法: {} [选项]\n"
      "———— 框架通用参数（统一前缀 --st-，业务参数不得占用该前缀）————\n"
      "  --st-headless         不创建窗口（无显示环境的默认姿态）\n"
      "  --st-no-splash        不开启动卡（截图/基准要确定性首帧）\n"
      "  --st-app-id ID        应用身份（.desktop 文件名 + hicolor 图标名 + WM_CLASS）\n"
      "  --st-no-desktop-entry 不向 ~/.local/share 安装 .desktop 与图标（默认会装）\n"
      "  --st-backend NAME     headless / win32 / x11 / wayland\n"
      "  --st-fill-work-area M on（默认，铺开到工作区 92%）/ off（严格用 width×height）\n"
      "  --st-width N --st-height N 逻辑尺寸（默认 {}x{}）\n"
      "  --st-scale F          DPI 缩放（物理像素 = 逻辑 × scale；缺省跟随系统显示缩放）\n"
      "  --st-title TEXT       窗口标题\n"
      "  --st-theme MODE       light / dark / system\n"
      "  --st-theme-file PATH  自定义主题 JSON（稀疏覆盖；也看 ST_THEME_FILE）\n"
      "  --st-renderer MODE    auto（按实测帧耗时选更快）/ gpu / software\n"
      "  --st-text-lcd MODE    文字抗锯齿：auto（默认亚像素 LCD）/ on / off（灰度基准）\n"
      "  --st-text-fit MODE    字形网格拟合：auto（默认 off）/ off / light / normal\n"
      "  --st-text-fit-max-size N 拟合的适用字号上限（物理 px，0 = 不限）\n"
      "  --st-text-digit-gamma V  数字类的覆盖率 gamma（auto = 内置默认）\n"
      "  --st-text-letter-gamma V 字母类的覆盖率 gamma（auto = 内置默认）\n"
      "  --st-text-han-gamma V    汉字类的覆盖率 gamma（auto = 内置默认）\n"
      "  --st-text-gamma V        覆盖率全局 gamma（auto / off / 数值；亮暗各自默认）\n"
      "  --st-text-lcd-taps W     5-tap 低通滤波权重（auto / 5 个逗号分隔数，如 8,77,86,77,8）\n"
      "  --st-text-subpixel-strength K 亚像素强度 0~1（只影响彩边，不改墨量）\n"
      "  --st-text-contrast C     覆盖率对比度 S 曲线强度 0~3（补 γ 抬不满黑那段）\n"
      "  --st-text-darken MODE    笔画加墨：auto（= 开）/ on / off\n"
      "  --st-text-lcd-filter M  亚像素低通滤波：auto（= 开）/ on / off\n"
      "  --st-text-correct M     覆盖率校正：auto（= gamma）/ gamma / skia / skia-full\n"
      "  --st-text-skia-contrast C skia 路径的对比度系数（auto = 内置）\n"
      "  --st-text-fit-slant N    拟合斜率上限（物理 px，auto = 内置）\n"
      "  --st-text-min-stem N     笔画最低覆盖率（auto = 内置）\n"
      "  --st-text-ink-compensation M 拟合墨量补偿：auto（= 跟拟合开关）/ on / off\n"
      "  --st-text-color-emoji M  彩色 emoji（COLR）：auto（= 开）/ on / off\n"
      "  --st-text-weight-curve P 字重曲线表：auto（按主题选内置表）/ off / 文件路径\n"
      "  --st-text-gamma-small V  小字号单独一档 gamma（auto = 不分档）\n"
      "  --st-text-gamma-small-max N 小字分档适用的物理字号上限（默认 21）\n"
      "  --st-ui-font-scale F     界面字号缩放（auto = 1.0，整条字号阶梯同乘）\n"
      "  --st-control-port N   控制通道端口（0 = 自动选空闲端口）\n"
      "  --st-control-file PATH 把端口等写入该文件（自动化流程据此连接）\n"
      "  --st-shots DIR        无头截图的落盘目录（控制通道 encode=file 且未给 path 时用）\n"
      "  --st-enable-script    开启进程内脚本能力（默认关闭）\n"
      "  --st-frames N         跑够 N 帧后退出\n"
      "  --st-ms N             跑够 N 毫秒后退出\n"
      "  --st-log-file PATH    日志落盘（父目录自动建；也看 ST_LOG_FILE）\n"
      "  --st-log-level NAME   trace / debug / info / warn / error / off\n"
      "  --st-crash-dir DIR    崩溃报告落盘目录（也看 ST_CRASH_DIR）\n"
      "  --st-perf-frames N    开启帧剖析并保留 N 帧的逐帧序列（默认不剖析）\n"
      "  --st-perf-report PATH 退出时把性能诊断报告写成 JSON（供 st perf --compare 或智能体读取）\n"
      "———— 业务参数（由各应用登记，见下文）————\n",
      program, 1280, 720);
}

auto parse_common_options(int argc, char** argv, CommonOptions& options) -> Status {
  for (int index = 1; index < argc; ++index) {
    const std::string_view raw_argument = argv[index];
    // `--name=value` 与 `--name value` 等价：先把内联值拆出来，再用一个
    // 同类型的取値源统一供给——两套方言走**同一条**解析路径，不存在
    // “等号形式能用、空格形式就不能”这类分家。
    const SplitArgument split = split_inline_value(raw_argument);
    const std::string_view argument = split.name;
    const auto value = [&](std::string_view name) -> Result<std::string> {
      // 内联值优先：`--st-title=--st-width` 里的 `--st-width` 是标题，不是开关。
      if (split.has_inline) return std::string(split.inline_value);
      return next_value(argc, argv, index, name);
    };
    // 错配不能静默：不带值的开关写成 `--st-headless=1` 时，旧行为是把这个参数
    // 当成**未知参数**报错（也算报错），但内联拆分后会静默当成 `--st-headless`
    // 吃掉那个值——用户以为“开了某个模式”，实际是另一回事。直接拒掉。
    if (split.has_inline && !common_option_takes_value(argument) && argument != "--st-help" &&
        argument != "-h") {
      // 先判它是不是个**认识的**开关：不认识的仍走下面的“未知参数”分支（口径不变）。
      // 认识的开关里不带值的那些，配 `=value` 是明确的误用。
      if (is_known_common_flag(argument)) {
        return unexpected(ErrorCode::Invalid,
                          std::format("{} 不接受取值（收到「{}」）——它是开关，不是选项",
                                      argument, raw_argument));
      }
    }

    if (argument == "--st-help" || argument == "-h") {
      options.show_help = true;
    } else if (argument == "--st-no-splash") {
      // 关掉启动卡。为何需要它：截图/基准要**确定性首帧**（启动卡会多一次绘制+上屏，
      // 且多一帧上屏会让“首帧时刻”这个指标不可比）。
      options.app.splash = false;
    } else if (argument == "--st-headless") {
      options.app.headless = true;
    } else if (argument == "--st-fill-work-area") {
      // 启动时是否把窗口铺开到工作区 92%（默认 **true**，见 `AppOptions`）。
      //
      // 为何要能有命令行入口：它是影响**窗口最终尺寸**的一个开关，而“我要一个指定
      // 尺寸的窗口”是脚本/验证/截图最常见的要求——旧版本只能改应用源码（
      // 各应用自己写 `app_options.fill_work_area = false`），于是
      // `--st-width 900 --st-height 640` 看上去像不起作用（实际被铺开盖掉了）。
      // 实测：`tools/x11_double_buffer_check.py` 一直拿不到 900×640 的窗口，
      // 它那条“局部上屏面积 < 半屏”的判据于是永远不成立。
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      const std::string& mode = *parsed;
      // 白名单：拼错就报错（与 --st-renderer/--st-text-lcd 同口径，不静默落回默认）
      if (mode != "on" && mode != "off") {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-fill-work-area 只接受 on / off，收到「{}」", mode));
      }
      options.app.fill_work_area = mode == "on";
    } else if (argument == "--st-backend") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.backend = *parsed;
    } else if (argument == "--st-width") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.app.width = *number;
    } else if (argument == "--st-height") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.app.height = *number;
    } else if (argument == "--st-scale") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_float(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.app.scale = *number;
    } else if (argument == "--st-renderer") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      const std::string mode = *parsed;
      // 白名单：拼错时**报错**而不是静默落回 auto——静默会让"我明明指定了 GPU"变成谜案。
      if (mode != "auto" && mode != "gpu" && mode != "software") {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-renderer 只接受 auto / gpu / software，收到「{}」", mode));
      }
      options.app.renderer = mode;
    } else if (argument == "--st-text-lcd") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      const std::string mode = *parsed;
      // 与 `--st-renderer` 同口径：拼错就报错，不静默落回 auto——
      // “我明明开了亚像素”变成谜案，比直接报错贵得多。
      if (mode != "auto" && mode != "on" && mode != "off") {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-text-lcd 只接受 auto / on / off，收到「{}」", mode));
      }
      options.app.text_lcd = mode;
    } else if (argument == "--st-text-fit") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      const std::string mode = *parsed;
      // 白名单同口径：拼错就报错（静默落回 auto 会把“我明明开了”变成谜案）。
      if (mode != "auto" && mode != "off" && mode != "light" && mode != "normal") {
        return unexpected(
            ErrorCode::Invalid,
            std::format("--st-text-fit 只接受 auto / off / light / normal，收到「{}」", mode));
      }
      options.app.text_fit = mode;
    } else if (argument == "--st-text-fit-max-size") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 连续量：只查"能不能解析出一个数"（白名单不成立）。
      try {
        std::size_t consumed = 0;
        (void)std::stof(*parsed, &consumed);
      } catch (const std::exception&) {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-text-fit-max-size 需要一个数值（物理 px，0 = 不限），"
                                      "收到「{}」",
                                      *parsed));
      }
      options.app.text_fit_max_size = *parsed;
    } else if (argument == "--st-text-lcd-taps") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 只查**形状**（能否拆成 5 个非负数）；归一化与非法拒绝统一在
      // `TextRenderer::set_lcd_taps` 里做——两处各写一份校验必然漂移。
      if (*parsed != "auto") {
        int count = 0;
        std::string_view text = *parsed;
        while (!text.empty() && count < 6) {
          const std::size_t comma = text.find(',');
          const std::string_view piece = text.substr(0, comma);
          try {
            std::size_t consumed = 0;
            (void)std::stof(std::string(piece), &consumed);
            if (consumed != piece.size()) {
              return unexpected(ErrorCode::Invalid,
                                std::format("--st-text-lcd-taps 需要 5 个逗号分隔的数"
                                            "（或 auto），收到「{}」",
                                            *parsed));
            }
          } catch (const std::exception&) {
            return unexpected(ErrorCode::Invalid,
                              std::format("--st-text-lcd-taps 需要 5 个逗号分隔的数"
                                          "（或 auto），收到「{}」",
                                          *parsed));
          }
          ++count;
          if (comma == std::string_view::npos) break;
          text.remove_prefix(comma + 1U);
        }
        if (count != 5) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-text-lcd-taps 需要恰好 5 个权重"
                                        "（如 8,77,86,77,8），收到 {} 个",
                                        count));
        }
      }
      options.app.text_lcd_taps = *parsed;
    } else if (argument == "--st-text-subpixel-strength") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(*parsed, &consumed);
          if (consumed != parsed->size()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("--st-text-subpixel-strength 需要一个数值"
                                          "（或 auto），收到「{}」",
                                          *parsed));
          }
        } catch (const std::exception&) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-text-subpixel-strength 需要一个数值",
                                        "（或 auto），收到「{}」",
                                        *parsed));
        }
      }
      options.app.text_subpixel_strength = *parsed;
    } else if (argument == "--st-text-contrast") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(*parsed, &consumed);
          if (consumed != parsed->size()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("--st-text-contrast 需要一个数值（或 auto），"
                                          "收到「{}」",
                                          *parsed));
          }
        } catch (const std::exception&) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-text-contrast 需要一个数值（或 auto），"
                                        "收到「{}」",
                                        *parsed));
        }
      }
      options.app.text_contrast = *parsed;
    } else if (argument == "--st-text-darken") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto" && *parsed != "on" && *parsed != "off") {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-text-darken 只接受 auto / on / off，收到「{}」",
                                      *parsed));
      }
      options.app.text_darken = *parsed;
    } else if (argument == "--st-text-weight-curve") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 路径或 auto：路径不存在时**不在这里报错**（启动时加载失败只告警，
      // 与主题文件同一姿态：外观配置不是运行前提）。
      options.app.text_weight_curve = *parsed;
    } else if (argument == "--st-text-gamma-small") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.text_gamma_small = *parsed;
    } else if (argument == "--st-text-gamma-small-max") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      try {
        std::size_t consumed = 0;
        const float number = std::stof(*parsed, &consumed);
        if (consumed != parsed->size()) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-text-gamma-small-max 需要一个数值（物理 px），"
                                        "收到「{}」",
                                        *parsed));
        }
        options.app.text_gamma_small_max = number;
      } catch (const std::exception&) {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-text-gamma-small-max 需要一个数值（物理 px），"
                                      "收到「{}」",
                                      *parsed));
      }
    } else if (argument == "--st-text-lcd-filter") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto" && *parsed != "on" && *parsed != "off") {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-text-lcd-filter 只接受 auto / on / off，收到「{}」",
                                      *parsed));
      }
      options.app.text_lcd_filter = *parsed;
    } else if (argument == "--st-text-correct") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
        if (*parsed != "auto" && *parsed != "gamma" && *parsed != "skia" &&
      *parsed != "skia-full") {
    return unexpected(ErrorCode::Invalid,
                      std::format("--st-text-correct 只接受 auto / gamma / skia / skia-full，收到「{}」",
                                  *parsed));
  }
      options.app.text_correct = *parsed;
    } else if (argument == "--st-text-skia-contrast" || argument == "--st-text-fit-slant" ||
               argument == "--st-text-min-stem") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(*parsed, &consumed);
          if (consumed != parsed->size()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("{} 需要一个数值（或 auto），收到「{}」", argument,
                                          *parsed));
          }
        } catch (const std::exception&) {
          return unexpected(ErrorCode::Invalid,
                            std::format("{} 需要一个数值（或 auto），收到「{}」", argument,
                                        *parsed));
        }
      }
      if (argument == "--st-text-skia-contrast") {
        options.app.text_skia_contrast = *parsed;
      } else if (argument == "--st-text-fit-slant") {
        options.app.text_fit_slant = *parsed;
      } else {
        options.app.text_min_stem = *parsed;
      }
    } else if (argument == "--st-text-ink-compensation" ||
               argument == "--st-text-color-emoji") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (*parsed != "auto" && *parsed != "on" && *parsed != "off") {
        return unexpected(ErrorCode::Invalid,
                          std::format("{} 只接受 auto / on / off，收到「{}」", argument, *parsed));
      }
      if (argument == "--st-text-ink-compensation") {
        options.app.text_ink_compensation = *parsed;
      } else {
        options.app.text_color_emoji = *parsed;
      }
    } else if (argument == "--st-text-digit-gamma" || argument == "--st-text-letter-gamma" ||
               argument == "--st-text-han-gamma") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 连续量：只查可解析性（1.35 也是合法值），解析不了就报错——
      // 静默回落会让"我明明设了 gamma=2"变成谜案（与 `--st-text-gamma` 同一姿态）。
      if (*parsed != "auto") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(*parsed, &consumed);
        } catch (const std::exception&) {
          return unexpected(
              ErrorCode::Invalid,
              std::format("{} 需要 auto 或数值，收到「{}」", argument, *parsed));
        }
      }
      if (argument == "--st-text-digit-gamma") {
        options.app.text_digit_gamma = *parsed;
      } else if (argument == "--st-text-letter-gamma") {
        options.app.text_letter_gamma = *parsed;
      } else {
        options.app.text_han_gamma = *parsed;
      }
    } else if (argument == "--st-text-gamma") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 与 `--st-text-lcd`/`--st-text-fit` 的“拼错就报错”不同：这是连续量，
      // 白名单不成立（1.35 也是合法值）。因此只查“能不能解析出一个数”，
      // 解析不了就报错——静默回落会让“我明明设了 gamma=2”变成谜案。
      const std::string mode = *parsed;
      if (mode != "auto" && mode != "off") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(mode, &consumed);
          if (consumed != mode.size()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("--st-text-gamma 只接受 auto / off / 数值，收到「{}」", mode));
          }
        } catch (const std::exception&) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-text-gamma 只接受 auto / off / 数值，收到「{}」", mode));
        }
      }
      options.app.text_gamma = mode;
    } else if (argument == "--st-ui-font-scale") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      // 与 `--st-text-gamma` 同口径：连续量没有白名单，只查“能不能整串解析成一个数”——
      // 拼错就报错，静默回落会让“我明明设了 1.2”变成谜案。范围校验在
      // `resolve_ui_font_scale`（夹到 [0.5, 3]，那是可用性边界而非合法性边界）。
      const std::string mode = *parsed;
      if (mode != "auto") {
        try {
          std::size_t consumed = 0;
          (void)std::stof(mode, &consumed);
          if (consumed != mode.size()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("--st-ui-font-scale 只接受 auto / 数值，收到「{}」",
                                          mode));
          }
        } catch (const std::exception&) {
          return unexpected(ErrorCode::Invalid,
                            std::format("--st-ui-font-scale 只接受 auto / 数值，收到「{}」", mode));
        }
      }
      options.app.ui_font_scale = mode;
    } else if (argument == "--st-title") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.title = *parsed;
    } else if (argument == "--st-app-id") {
      // Linux 桌面的“图标身份”（`.desktop` 名与 hicolor 图标名）——
      // 详见 `AppOptions::app_id` 的说明。
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      if (parsed->empty()) {
        return unexpected(ErrorCode::Invalid, "--st-app-id 不能为空（它是 .desktop 文件名与图标名）");
      }
      options.app.app_id = *parsed;
    } else if (argument == "--st-install-desktop-entry") {
      // 现在**默认就装**（见 `AppOptions::install_desktop_entry` 的说明）；
      // 保留这个 flag 只为兼容既有脚本/文档（显式写一次不产生额外效果）。
      options.app.install_desktop_entry = true;
    } else if (argument == "--st-no-desktop-entry") {
      // 退出机制：不想让应用写 `~/.local/share` 时显式关掉。
      options.app.install_desktop_entry = false;
    } else if (argument == "--st-theme") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.theme = *parsed == "dark" ? ui::ThemeMode::Dark : ui::ThemeMode::Light;
      // ⚠ **必须同时记下名字**（2026-11-08 修的真缺陷）。
      //
      // 旧版只设枚举 `theme`，`theme_name` 一直是空串。而“用户显式给过主题没有”
      // 这个判据是用 `theme_name.empty()` 判的（见相期的 `theme_explicit`），
      // 于是 `--st-theme dark` 被当成“没给”，被持久化的偏好（`home/theme.txt`）
      // 或应用默认的 light 盖掉——实测：`xiangqi --st-theme dark` 启动后日志
      // 写的是“已应用内置主题 light”，而没有任何告警。这是“我设了没生效”那一类。
      //
      // 名字还兼作**内置主题库的 id**（qinhan/nebula/…）：只设枚举会让那些
      // 名字完全不可用（否则得靠应用自己再解析一遍 argv）。
      options.app.theme_name = *parsed;
    } else if (argument == "--st-theme-file") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.theme_file = *parsed;
    } else if (argument == "--st-control-port") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      // **范围校验，不静默截断**（2026-11-08 修）。
      //
      // 旧写法是裸 `static_cast<std::uint16_t>(*number)`：`--st-control-port 99999`
      // 被截成 **34463**，于是应用监听在用户完全没要求的端口上，而外部驱动方
      // 按控制文件里的端口去连——「连上了、但连的是意料之外的一个端口」。
      // 静默截断在这里没有任何好处理由：越界就是用户写错了，报错比猜一个端口好。
      if (*number < 0 || *number > 65535) {
        return unexpected(ErrorCode::Invalid,
                          std::format("--st-control-port 超出端口范围 0~65535，收到「{}」",
                                      *number));
      }
      options.app.control_port = static_cast<std::uint16_t>(*number);
    } else if (argument == "--st-control-file") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.control_file = *parsed;
    } else if (argument == "--st-shots") {
      // 无头截图目录。**必须吸收**：这是**外部驱动方**（歌白桌面子Agent、各 e2e 脚本）
      // 启动应用时的固定契约（`--st-headless --st-control-port 0 --st-control-file X --st-shots DIR`），
      // 而独立工程走的是应用的 `main` → 本函数——不认它就直接「未知参数」退出，
      // 表现是「应用起不来、等不到控制通道就绪」，排查时看的是应用日志而不是参数表。
      // 语义与「不影响行为」不同：它是**真实转发的配置**（截图落盘位置），只是可选。
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.app.screenshot_dir = *parsed;
    } else if (argument == "--st-enable-script") {
      options.app.enable_script = true;
    } else if (argument == "--st-frames") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.max_frames = static_cast<std::uint32_t>(*number < 0 ? 0 : *number);
    } else if (argument == "--st-ms") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.max_ms = static_cast<std::uint32_t>(*number < 0 ? 0 : *number);
    } else if (argument == "--st-perf-frames") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      auto number = parse_int(*parsed, argument);
      if (!number) return forward_error(number.error());
      options.app.profile_frames = static_cast<std::uint32_t>(*number < 0 ? 0 : *number);
      // 显式要剖析帧就必须真的开探针（即使 `ST_PERF` 没设）：用户已经说“我要数据”。
      if (options.app.profile_frames > 0) perf::set_enabled(true);
    } else if (argument == "--st-perf-report") {
      auto parsed = value(argument);
      if (!parsed) return forward_error(parsed.error());
      options.perf_report = *parsed;
      options.perf_on_exit = true;
    } else if (argument == "--st-perf-exit") {
      options.perf_on_exit = true;
    } else if (argument == "--st-log-file" || argument == "--st-log-level" || argument == "--st-crash-dir") {
    // 诊断开关：**已在 `startup_configure_diagnostics` 里生效**（它比这里跑得更早，
    // 才能盖住启动早期的日志）。这里只做“认识它”——否则会被下面那句
    // “未知参数”报错退出，而应用里写死的解析器也可能因为不认识它而拒掉整个命令行。
    if (auto parsed = value(argument); !parsed) return forward_error(parsed.error());
  } else {
    return unexpected(ErrorCode::Invalid,
                      std::format("未知参数: {}（--st-help 查看用法）", argument));
    }
  }
  return ok();
}

auto finish_with_report(Application& app, const CommonOptions& options) -> bool {
  if (!options.perf_on_exit) return false;
  const auto report = app.perf_report();
  if (!report.has_value()) {
    // 剖析没开就没什么可写的。**不静默**：调用方给了 `--st-perf-report` 却没拿到文件，
    // 那种“以为采到了、其实没采”的空白最难查（与 ST_SKIP 同一姿态：说清楚没测）。
    st::eprint("未生成性能报告：剖析未开启（需要 --st-perf-frames N 或 ST_PERF=1）\n");
    return false;
  }
  const std::string json = perf::to_json(*report);
  if (options.perf_report.empty()) {
    // 没给路径：打到 stdout（自动化流程直接读管道）。
    st::print("{}\n", json);
    return true;
  }
  if (const auto parent = fs::parent(options.perf_report); !parent.empty()) {
    (void)fs::create_directories(parent);
  }
  if (auto written = fs::write_text(options.perf_report, json); !written) {
    st::eprint("性能报告写入失败（{}）: {}\n", options.perf_report,
               written.error().to_string());
    return false;
  }
  st::print("性能报告: {}\n", options.perf_report);
  return true;
}

auto common_option_takes_value(std::string_view name) noexcept -> bool {
  // 单一事实源：这张表与 `parse_common_options` 里的分支**必须同步**。
  // 不把两边合并的理由：那边的分支还管“取值怎么验证”（枚举白名单 / 数值 / 路径），
  // 而这里是纯“吃不吃值”的判据。把两者合成一张大表会把验证逻辑塞进数据，
  // 反而更难改。
  //
  // ⚠ 同步由 `cli_every_value_flag_is_declared` 那条用例拦住：它遍历这张表，
  // 逐个验证“带值的开关真能吃掉一个值、布尔的开关真的不吃”——
  // 新增一个通用开关却漏登这里，那条用例当场变红。
  static constexpr std::string_view kValueFlags[] = {
      "--st-backend",         "--st-width",         "--st-height",
      "--st-fill-work-area",
      "--st-scale",           "--st-renderer",      "--st-text-lcd",
      "--st-text-fit",        "--st-text-fit-max-size", "--st-text-digit-gamma",
      "--st-text-letter-gamma", "--st-text-han-gamma", "--st-text-gamma",
      "--st-text-lcd-taps",   "--st-text-subpixel-strength", "--st-text-contrast",
      "--st-text-darken",     "--st-text-weight-curve",       "--st-text-gamma-small",
      "--st-text-gamma-small-max",
      "--st-text-lcd-filter",
      "--st-text-correct",
      "--st-text-skia-contrast",
      "--st-text-fit-slant",
      "--st-text-min-stem",
      "--st-text-ink-compensation",
      "--st-text-color-emoji",
      "--st-ui-font-scale",   "--st-title",         "--st-theme",
      "--st-app-id",
      "--st-theme-file",      "--st-control-port",  "--st-control-file",
      "--st-shots",           "--st-frames",        "--st-ms",
      "--st-perf-frames",     "--st-perf-report",   "--st-log-file",
      "--st-log-level",       "--st-crash-dir",
  };
  for (const std::string_view flag : kValueFlags) {
    if (flag == name) return true;
  }
  return false;
}

auto is_known_common_flag(std::string_view name) noexcept -> bool {
  // 与 `parse_common_options` 的分支同步；由 `cli_inline_value_*` 用例守住。
  // 为何需要单独一张表：内联值（`--x=y`）路径要区分两种错——
  // 「认识的开关写错了形态」与「压根不认识」——前者报得具体得多。
  static constexpr std::string_view kFlags[] = {
      "--st-help",
      "-h",
      "--st-no-splash",
      "--st-install-desktop-entry",
      "--st-no-desktop-entry",
      "--st-headless",
      "--st-enable-script",
      "--st-perf-exit",
      "--decorations",
      "--st-backend",
      "--st-width",
      "--st-height",
      "--st-fill-work-area",
      "--st-scale",
      "--st-renderer",
      "--st-text-lcd",
      "--st-text-fit",
      "--st-text-fit-max-size",
      "--st-text-digit-gamma",
      "--st-text-letter-gamma",
      "--st-text-han-gamma",
      "--st-text-gamma",
      "--st-text-lcd-taps",
      "--st-text-subpixel-strength",
      "--st-text-contrast",
      "--st-text-darken",
      "--st-text-weight-curve",
      "--st-text-gamma-small",
      "--st-text-gamma-small-max",
      "--st-text-lcd-filter",
      "--st-text-correct",
      "--st-text-skia-contrast",
      "--st-text-fit-slant",
      "--st-text-min-stem",
      "--st-text-ink-compensation",
      "--st-text-color-emoji",
      "--st-ui-font-scale",
      "--st-title",
      "--st-theme",
      "--st-theme-file",
      "--st-control-port",
      "--st-control-file",
      "--st-shots",
      "--st-frames",
      "--st-ms",
      "--st-perf-frames",
      "--st-perf-report",
      "--st-log-file",
      "--st-log-level",
      "--st-crash-dir",
  };
  for (const std::string_view flag : kFlags) {
    if (flag == name) return true;
  }
  return false;
}

// ————————————————————————————————————————————————————————————————————————————
// 应用自有参数：声明式登记 + 统一解析（设计理由见头文件）
// ————————————————————————————————————————————————————————————————————————————

auto AppOptionValues::has(std::string_view name) const -> bool {
  for (const auto& [key, _value] : values) {
    if (key == name) return true;
  }
  return false;
}

auto AppOptionValues::get(std::string_view name, std::string_view fallback) const -> std::string {
  for (const auto& [key, value] : values) {
    if (key == name && !value.empty()) return value.front();
  }
  return std::string(fallback);
}

auto AppOptionValues::last(std::string_view name) const -> std::vector<std::string> {
  for (auto entry = values.rbegin(); entry != values.rend(); ++entry) {
    if (entry->first == name) return entry->second;
  }
  return {};
}

auto AppOptionValues::value_at(std::string_view name, std::size_t index) const -> std::string {
  for (const auto& [key, value] : values) {
    if (key == name) return index < value.size() ? value[index] : std::string{};
  }
  return {};
}

namespace {

/// 已登记的开关定义（找不到 = 不是应用参数）。
[[nodiscard]] auto find_app_option(const std::vector<AppOption>& table, std::string_view name)
    -> const AppOption* {
  for (const AppOption& entry : table) {
    if (entry.name == name) return &entry;
  }
  return nullptr;
}

/// 登记表自身的一致性：返回第一条有问题的条目说明（空 = 表合法）。
///
/// 为何要在解析前先查一次：参数表是**手写常量**，写错（漏 `--`、重复登记）
/// 的症状是“这个开关永远不生效”或“后者静默覆盖前者”——两者都不报错，
/// 而排雷要翻三个应用入口。在入口处一次性报出来，代价是一次 O(n²) 扫描。
[[nodiscard]] auto validate_app_options(const std::vector<AppOption>& table) -> std::string {
  for (std::size_t index = 0; index < table.size(); ++index) {
    const AppOption& entry = table[index];
    if (entry.name.size() < 3 || entry.name.substr(0, 2) != "--") {
      return std::format("应用参数名必须以 -- 开头: 「{}」", entry.name);
    }
    if (entry.help.empty()) {
      return std::format("应用参数 {} 缺少说明（--st-help 会列不出来）", entry.name);
    }
    // **命名空间守卫**：`--st-` 是框架通用参数的前缀（`--st-headless` /
    // `--st-text-lcd` …）。业务参数占用它，就会与未来的框架参数撞名，
    // 而撞名的症状是“应用自己的开关静默变成框架的”（或者反之），很难查。
    // 在登记时就拒掉，代价是一次字符串比较。
    if (entry.name.size() > 5 && entry.name.substr(0, 5) == "--st-") {
      return std::format(
          "应用参数 {} 占用了框架保留前缀 --st-（通用参数统一用它）；"
          "业务参数请另取名（如 --myapp-{}）",
          entry.name, std::string_view(entry.name).substr(5));
    }
    for (std::size_t other = index + 1; other < table.size(); ++other) {
      if (table[other].name == entry.name) {
        return std::format("应用参数重复登记: {}", entry.name);
      }
    }
  }
  return {};
}

}  // namespace

auto parse_options(int argc, char** argv, const std::vector<AppOption>& app_options,
                   CommonOptions& common, AppOptionValues& values) -> Status {
  if (const std::string problem = validate_app_options(app_options); !problem.empty()) {
    return unexpected(ErrorCode::Invalid, problem);
  }
  values.values.clear();

  // **一次循环同时处理两类参数**，而不是“先摘应用参数、剩下的交给通用”。
  //
  // 为何不沿用 gd 那个“先过滤再转交”的写法（它现在能跑通，但只因为它自己是那个特例）：
  // 两次遍历意味着**两份“未知参数”判据**——过滤阶段放行的东西通用阶段可能不认，
  // 反之亦然；而错位的症状是“参数有时被吃掉、有时报错”，取决于顺序。
  // 一次遍历只有一个“认不认识”的判据，不存在两边不一致的可能。
  for (int index = 1; index < argc; ++index) {
    const std::string_view raw_argument = argv[index];
    // 与 `parse_common_options` 同一方言：`--name=value` 等价于 `--name value`。
    // 这一层必须先拆：否则 `--st-backend=x11` 会首字匹配不到任何登记项，
    // 然后被归为“未知参数”（现象与应用自己直接调 `parse_common_options` 时一致）。
    const SplitArgument split = split_inline_value(raw_argument);
    const std::string_view argument = split.name;
    if (const AppOption* matched = find_app_option(app_options, argument); matched != nullptr) {
      std::vector<std::string> collected{};
      collected.reserve(matched->value_count);
      if (split.has_inline) {
        // 内联值占第一个槽；剩下的（多值参数）继续吃下一个 argv。
        if (matched->value_count == 0) {
          return unexpected(ErrorCode::Invalid,
                            std::format("{} 不接受取值（收到「{}」）——它是开关，不是选项",
                                        argument, raw_argument));
        }
        collected.emplace_back(split.inline_value);
      }
      for (std::size_t slot = collected.size(); slot < matched->value_count; ++slot) {
        if (index + 1 >= argc) {
          return unexpected(ErrorCode::Invalid, std::format("{} 缺少取值", argument));
        }
        ++index;
        collected.emplace_back(argv[index]);
      }
      // 白名单只看**第一个**值（本仓的枚举类参数都是单值；多值参数是路径/文件对）。
      if (!matched->allowed.empty() && !collected.empty()) {
        bool allowed = false;
        for (const std::string_view candidate : matched->allowed) {
          if (candidate == collected.front()) {
            allowed = true;
            break;
          }
        }
        if (!allowed) {
          std::string list{};
          for (std::size_t slot = 0; slot < matched->allowed.size(); ++slot) {
            if (slot != 0) list += " / ";
            list += matched->allowed[slot];
          }
          return unexpected(ErrorCode::Invalid,
                            std::format("{} 只接受 {}，收到「{}」", argument, list,
                                        collected.front()));
        }
      }
      values.values.emplace_back(std::string(argument), std::move(collected));
      continue;
    }
    // 不是应用参数 → 交给框架通用开关。
    //
    // 把**单个**参数拼成 `argc = 2` 的 argv 交给 `parse_common_options`：
    // 这样“通用开关的取值规则”只有一份实现。把那一大堆 `else if` 在两边各写
    // 一遍，就会重现本仓反复踩过的“两处默认值不一致”类缺陷。
    // 代价：每个参数多一次函数调用（命令行只有几十项，不在热路径上）。
    //
    // 它吃值（`--st-width 800`）时把下一位一并交给它——**判据问实现**，不在这里
    // 另写一份“哪些开关带值”的局面（两份必分家）。
    const bool takes_value = common_option_takes_value(argument);
    auto status = ok();
    if (split.has_inline) {
      // 原样把带等号的整个参数交给它（它自己会拆）——不必在这里重建字符串。
      char* single[2]{const_cast<char*>("app"), const_cast<char*>(argv[index])};
      status = parse_common_options(2, single, common);
    } else if (takes_value) {
      if (index + 1 >= argc) {
        return unexpected(ErrorCode::Invalid, std::format("{} 缺少取值", argument));
      }
      char* pair[3]{const_cast<char*>("app"), const_cast<char*>(argv[index]),
                    const_cast<char*>(argv[index + 1])};
      status = parse_common_options(3, pair, common);
      if (status) ++index;
    } else {
      char* single[2]{const_cast<char*>("app"), const_cast<char*>(argv[index])};
      status = parse_common_options(2, single, common);
    }
    if (!status) return forward_error(status.error());
  }
  return ok();
}

auto options_usage(std::string_view program, const std::vector<AppOption>& app_options)
    -> std::string {
  std::string text = common_options_usage(program);
  if (app_options.empty()) return text;
  // 应用段单独列出：用户要能分清“哪些是所有霜天应用都有的、哪些是这一个特有的”。
  // 不存在的开关就别占版面——旧写法里每个应用都把通用开关在自家表里再拄一遍，
  // 结果两份“事实”注定会分家（多一个少一个都看不出来）。
  text += "  —— 本应用特有 ——\n";
  for (const AppOption& entry : app_options) {
    text += std::format("  {:<22}{}{}\n", entry.name,
                        entry.value_count > 0 ? "VALUE " : "      ", entry.help);
  }
  return text;
}

}  // namespace st::app
