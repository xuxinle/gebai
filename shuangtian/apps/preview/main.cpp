/// `preview`：**把一份 XML 直接渲染成可运行窗口**。
///
/// ## 它解决什么
///
/// 一条"先让用户看，再开始写 C++"的路径：
///
/// ```
/// 写 HTML 原型（快速试布局）  →  用户确认  →  写 XML（同结构，真组件）
///     ↓ 用户再看一眼                                    ↓
///   改 HTML                                          st run target=preview -- --xml x.xml
///                                                         ↓
///                                              确认后按同一结构写 C++/JS
/// ```
///
/// 在此之前，"让用户确认 UI"只能靠 HTML 原型（浏览器渲染，**不是**霜天的真实
/// 组件与主题），或者直接写 C++ 应用（一轮 20~30 秒，且改动要动代码）。
/// `preview` 补上中间那一档：**XML 就是霜天的真元素树**，所见即最终产品，
/// 而改一行 XML 只要热重载（不重编）。
///
/// ## 用法
///
/// ```sh
/// st run target=preview -- --xml D:/path/proto.xml          # 渲染一个 XML
/// st run target=preview -- --xml a.xml --st-headless        # 无头（回归/截图）
/// st run target=preview -- --xml a.xml --watch              # 改文件即重载
/// st run target=preview -- --xml a.xml --report             # 把建树诊断打到日志
/// ```
///
/// 不给 `--xml` 时渲染内置的示例页（说明怎么用、演示常用组件）。
///
/// ## 两条与"演示"直接相关的行为
///
/// 1. **建树诊断默认打到 stderr**：认不出的标签（`<Buton>` 拼错）、认不出的属性、
///    "收下了但没生效"的属性都会列出——原型阶段的笔误必须当场看见，
///    否则画面只是"少了一个按钮"，没人知道为什么。
/// 2. **`--watch` 只在非内嵌源时可用**：监视 XML 的修改时间，变了就重建整棵树
///    （原型阶段最常用的循环：改 XML → 存盘 → 看窗口变了）。
///
/// ## 与 `apps/xiangqi` 的关系
///
/// 相期是"XML + JS + C++ 动作"的**完整应用**；本程序只做**渲染与展示**，
/// 不跑业务逻辑、不连数据。两者的 XML 走同一条 `st::ui::build_from_xml`。

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/app/app.hpp"
#include "st/app/cli.hpp"
#include "st/core/entry.hpp"
#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/layout/title_bar.hpp"
#include "st/ui/components/layout/window_frame.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/dsl/xml_ui.hpp"

#include "icon.hpp"

namespace {

/// 内置示例：没有给 `--xml` 时渲染这个。
///
/// 内容取向是"**一页讲完怎么用**"：标题说明、常用组件各来一个、
/// 以及一条"改这个文件就能改画面"的提示。原型阶段的第一次运行看到的就是它。
constexpr const char* kSampleXml = R"XML(<?xml version="1.0" encoding="UTF-8"?>
<!--
  preview 内置示例。用自己的文件：st run target=preview -- --xml your.xml
-->
<Column gap="14" padding="20" surface="base">
  <Row gap="10" align="center">
    <Text font_size="18" weight="semi_bold">XML 原型预览</Text>
    <Text font_size="12" tone="faint">改 XML → 存盘 → 窗口就变</Text>
  </Row>

  <Column gap="8" padding="14" radius="10" surface="alt">
    <Text font_size="13" weight="semi_bold">常用组件</Text>
    <Row gap="8" align="center">
      <Button id="demo-primary" variant="primary">主按钮</Button>
      <Button id="demo-soft" variant="soft">次按钮</Button>
      <Button id="demo-ghost" variant="ghost">幽灵按钮</Button>
      <Switch id="demo-switch" label="开关" checked="true"/>
    </Row>
    <Row gap="8" align="center">
      <Input id="demo-input" placeholder="输入框（可写 placeholder）" width="240"/>
      <Text font_size="12" tone="faint">← 输入框</Text>
    </Row>
  </Column>

  <Column gap="8" padding="14" radius="10" surface="alt">
    <Text font_size="13" weight="semi_bold">布局：Row / Column / 间距对齐</Text>
    <Row gap="6">
      <Text font_size="12">左</Text>
      <Spacer/>
      <Text font_size="12">中（被 Spacer 推开）</Text>
      <Spacer/>
      <Text font_size="12">右</Text>
    </Row>
    <Text font_size="12" tone="faint">gap 管间距，padding 管内边距，grow 让元素占满剩余空间。</Text>
  </Column>

  <Text font_size="11" tone="faint">
    可用标签：Row Column Text Button Input Switch Spacer Scroll ...（认不出的标签会在启动日志里点名）
  </Text>
</Column>
)XML";

struct Options {
  std::string xml_path{};
  bool watch{false};
  bool report{false};
  /// 导出图标 PNG 的尺寸（0 = 不导出）。
  ///
  /// 为何做进程序而不是另写脚本：`.ico` 必须与**运行期窗口图标同一套绘制代码**，
  /// 否则两处会漂（任务栏和 exe 图标看着像两个应用）。
  /// 用法：`preview --dump-icon 256 --dump-icon-out assets/preview-icon.png`
  std::uint32_t dump_icon{0};
  std::string dump_icon_out{};
};

/// 应用自有参数表（**必须登记**，否则会被当成未知参数拒掉）。
///
/// 为何不能只靠下面的手写循环：`parse_options` 会把参数流切成令牌，
/// "哪些开关吃值"的知识只能有一份。未登记的开关直接报 "未知参数" 并以 exit 2 退出
/// ——实测踩过：先写手写循环，结果 `--dump-icon` 被框架拒了，而框架的拒绝**不阻断**，
/// 应用接着跑成了 UI 模式（看着像"参数没生效"）。
///
/// 命名分层：框架通用参数一律 `--st-` 前缀（自动登记），业务参数裸 `--`（写在这里）。
/// 写错前缀会被**直接报错退出**，而不是默默变成别的东西。
auto app_options_table() -> std::vector<st::app::AppOption> {
  return {
      st::app::takes_value("--xml", "要渲染的 XML 文件路径（不给则渲染内置示例）"),
      st::app::flag("--watch", "监视 XML 修改时间，变了就重建整棵树（原型阶段最常用）"),
      st::app::flag("--report", "把建树诊断打到日志（默认只在有问题时打）"),
      st::app::takes_value("--dump-icon", "导出指定边长的图标 PNG（配合 --dump-icon-out）"),
      st::app::takes_value("--dump-icon-out", "图标 PNG 的输出路径"),
  };
}

auto parse(int argc, char** argv) -> std::pair<Options, st::app::CommonOptions> {
  st::app::CommonOptions common;
  st::app::AppOptionValues values;
  const auto table = app_options_table();
  if (auto parsed = st::app::parse_options(argc, argv, table, common, values); !parsed) {
    std::fprintf(stderr, "%s\n", parsed.error().to_string().c_str());
    // `--st-help` 不靠错误退出：把两段用法分开列给用户看
    if (common.show_help) {
      std::fputs(st::app::options_usage("preview", table).c_str(), stdout);
      return {{}, common};
    }
    std::exit(2);
  }
  if (common.show_help) {
    std::fputs(st::app::options_usage("preview", table).c_str(), stdout);
    std::exit(0);
  }
  Options options;
  options.xml_path = values.get("--xml");
  options.watch = values.has("--watch");
  options.report = values.has("--report");
  if (const std::string size_text = values.get("--dump-icon"); !size_text.empty()) {
    options.dump_icon = static_cast<std::uint32_t>(std::atoi(size_text.c_str()));
  }
  options.dump_icon_out = values.get("--dump-icon-out");
  return {std::move(options), std::move(common)};
}

/// 把建树诊断打出来。**不静默**：原型阶段的笔误必须当场看见。
void print_report(const st::ui::XmlBuildReport& report, const std::string& source) {
  const bool any = !report.unknown_tags.empty() || !report.unknown_attributes.empty() ||
                   !report.parse_warning.empty() || !report.ineffective_attributes.empty();
  if (!any) {
    st::log::out("[preview] 建树干净：{} 个元素，无未知标签/属性\n", report.elements);
    return;
  }
  st::log::out("[preview] 建树诊断（{}，{} 个元素）\n", source, report.elements);
  if (!report.parse_warning.empty()) {
    st::log::err("[preview]   XML 本身：{}\n", report.parse_warning);
  }
  for (const std::string& tag : report.unknown_tags) {
    st::log::err("[preview]   认不出的标签（拼错？）：<{}>\n", tag);
  }
  for (const std::string& attr : report.unknown_attributes) {
    st::log::err("[preview]   认不出的属性（拼错？）：{}\n", attr);
  }
  for (const std::string& attr : report.ineffective_attributes) {
    // 这一类最危险：名字对、值也合法，但**渲染的是另一层**——只能靠回读发现。
    st::log::err("[preview]   收下了但没生效（同名被别的通道盖回？）：{}\n", attr);
  }
}

auto read_source(const Options& options, std::string& label) -> std::string {
  if (options.xml_path.empty()) {
    label = "内置示例";
    return kSampleXml;
  }
  if (auto text = st::fs::read_text(options.xml_path); text.has_value()) {
    label = options.xml_path;
    return *text;
  }
  st::log::err("[preview] 读不到 {}（{}），改用内置示例\n", options.xml_path,
               st::fs::read_text(options.xml_path).error().message);
  label = "内置示例（读取失败后回退）";
  return kSampleXml;
}

auto run_app(int argc, char** argv) -> int {
  auto [options, common] = parse(argc, argv);

  // ── 图标导出（不进 UI 流程） ──
  if (options.dump_icon > 0 && !options.dump_icon_out.empty()) {
    const auto png = preview_icon::make(options.dump_icon);
    if (png.empty()) {
      st::log::err("[preview] 图标生成失败\n");
      return 1;
    }
    if (auto written = st::fs::write_bytes(options.dump_icon_out, png); !written) {
      st::log::err("[preview] 写不到 {}：{}\n", options.dump_icon_out,
                   written.error().message);
      return 1;
    }
    st::log::out("[preview] 已导出 {}px 图标：{}\n", options.dump_icon, options.dump_icon_out);
    return 0;
  }

  std::string label;
  std::string source = read_source(options, label);

  st::ui::XmlBuildReport report;
  auto root = st::ui::build_from_xml(source, &report);
  if (root == nullptr) {
    st::log::err("[preview] 建树失败（{}）\n", label);
    print_report(report, label);
    return 1;
  }
  print_report(report, label);

  // ## 先拿框架解析好的 AppOptions，“再往上加”
  //
  // `common.app` 里已包含控制通道/端口/控制文件/主题/脚本开关/无头标记等——
  // 它们全由 `parse_common_options` 从 `--st-*` 参数填好。自定义项只能在它**基础上叠加**；
  // 如果重头建一份 AppOptions，控制通道就丢了（症状：应用起来了、控制文件却不出现）。
  st::app::AppOptions app_options = common.app;
  if (app_options.title.empty()) app_options.title = "XML 原型预览";
  app_options.width = 1000;
  app_options.height = 700;
  // ── 图标 ──
  //
  // 窗口图标按 **128px** 源图生成：桌面/任务栏实际要 32/16，框架会面积平均缩下去
  // （128→32 是 4 倍缩幅，足够干净）。不给 256：图标生成在启动路径上是同步开销，
  // 计算量随边长平方增长，而桌面最大只显示 48px。
  //
  // 无头模式**不生成**：回归/截图跑上千次，不该为看不见的图标付启动时间。
  if (!app_options.headless) {
    app_options.window_icon_png = preview_icon::make(128);
    // 托盘图标按目标尺寸直绘（16px 走小尺寸极简式，不走「画大再缩」）
    app_options.tray_icon_png = preview_icon::make(16);
    app_options.tray_tooltip = "XML 原型预览";
    app_options.tray_enabled = true;
  }
  // Linux 桌面的图标身份：反向域名，必须与 .desktop / hicolor 图标名一致。
  if (app_options.app_id.empty()) app_options.app_id = "dev.shuangtian.XmlPreview";
  st::app::Application app("preview", "1.0.0", app_options);

  auto frame = std::make_unique<st::ui::WindowFrame>(app_options.title);
  frame->set_window_control(&app);
  auto* content = frame->content();
  app.set_content(std::move(frame));
  if (content == nullptr) return 1;
  content->add_child(std::move(root));

  if (auto started = app.start(); !started) {
    if (started.error().code == st::ErrorCode::Busy) return 0;
    st::log::err("[preview] 启动失败：{}\n", started.error().to_string());
    return 1;
  }
  st::log::out("[preview] 就绪：{}（控制通道 {}）\n", label, app.control_port());

  while (!app.quit_requested()) {
    const std::int64_t frame_start = st::time::now_ms();
    app.tick();
    app.pace_loop(frame_start);
  }
  return 0;
}

}  // namespace

ST_MAIN(run_app)
