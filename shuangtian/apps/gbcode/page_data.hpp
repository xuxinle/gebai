/// gbcode 数据与工具（与界面无关）：轻量检查、缓冲区读取、自定义语言注册。
///
/// ⚠ 2026-10-18：**内置样例表已删除**（`samples()` / `Sample`）。
/// 理由：gbcode 转为正式使用后，工作区数据一律来自磁盘（`--workspace` / 当前目录），
/// “无参数时给几份假文件”是演示形态，不是产品形态。

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/fs.hpp"
#include "st/ui/components/code_editor.hpp"  // ViewState（切标签恢复视图与撤销栈）

namespace gbcode_ui {

/// 编辑器字号档位默认值（相对正文 `font_base` 的倍数）。
///
/// 为什么用档位而不是绝对像素：主题是字号缩放的唯一真值源——
/// 绝对像素会与 `--st-ui-font-scale` 脱钩（实测踩到：UI 文字 15→22.5，编辑器恒为 13.5）。
/// 档位还让“设置面板列几档字号”变成一件自然的事。
///
/// `1.0` = **与正文同级**（与组件默认一致）。`--editor-font-scale` 可覆盖。
constexpr float kEditorFontScale{1.0f};

/// 自定义语言：业务日志（`stlog`）。
///
/// 这不是演示摆拍：它验证一个**真能力**——运行时注册的语言规则
/// 与内置语言走同一台扫描器（“规则即数据”）。产物是用户可用的高亮语言
///（`include/st/text/language_registry.hpp`），而不是界面上的弹窗。
void register_custom_language();

/// 一条轻量检查结果（**真检查**，不是占位数据）。
struct Problem {
  std::size_t line{0};   ///< 1 起行号
  bool warning{true};    ///< true = 警告，false = 错误
  std::string message{};
};

/// 便宜的逐行检查（不引入分析器）：行尾空白 / Tab 缩进 / TODO·FIXME / 超长行。
///
/// ## 为何还要一个“单行版”
///
/// 全文版是 O(文件大小)，而它挂在**每一次按键**路径上（`on_edit` → `refresh_problems`）。
/// 实测 40000 行 / 4MB：它与全文哈希一起构成输入延迟的主要部分。按行做则单次代价
/// 与文件大小无关。
[[nodiscard]] auto lint_line(std::string_view line, std::size_t line_no) -> std::vector<Problem>;
[[nodiscard]] std::vector<Problem> lint_text(std::string_view text);

/// 一个打开的编辑器缓冲区。
struct OpenBuffer {
  std::string key;       ///< 业务身份（样例名或绝对路径）——标签按它对账
  std::string label;     ///< 标签名（文件名）
  std::string language;
  std::string text;      ///< 当前文本（切回来时恢复）
  bool dirty{false};     ///< 修改点
  std::string path{};    ///< 真实文件绝对路径（空 = 尚无命名的未保存缓冲区）
  /// **二进制文件（只读打开）**：见 `looks_binary`。
  ///
  /// 为何要这个位（实测踩到）：二进制文件按文本读进来有两个后果——
  /// ① 屏幕上是一堆控制字符（无意义，也谈不上高亮）；
  /// ② 更危险：它**可以被编辑并 Ctrl+S 写回磁盘**——实测输入 3 个字节后保存，
  ///    文件就变成了乱码。所以在打开那一刻就判定“这不是文本”，
  ///    按只读展示（编辑器 read_only=true）+ 保存路径直接拒绕。
  bool binary{false};

  /// 切到该标签时恢复的**视图状态**（垂直滚动偏移 + 光标字节偏移）。
  ///
  /// 为何需要它（用户报「切 tab 后浏览位置丢失、又回到开头」）：切标签会
  /// `editor->set_text()`，而 `set_text` 把 scroll/cursor 归零（那是“换了一份文档”
  /// 的正确语义，不能改）。要保住浏览位置，就在**离开**标签时把视口与光标存回当前
  /// 缓冲，切回来再恢复。两者都是 0 时与旧行为一致（首次打开从开头展示）。
  /// **完整视图状态**（光标/锚点/横纵滚动/撤销重做栈）。
  ///
  /// 旧版只有 `scroll_y` + `cursor_index` 两个标量，能保住"看到哪儿"，但保不住
  /// **撤销历史**——用户切走再切回来，改动就撤不回来了（2026-12-04 实测）。
  /// 改为直接存编辑器的 `ViewState`（它带完整撤销/重做栈）。
  ///
  /// `std::optional`：首次打开没有旧状态，此时 `set_text` 给的"从头展示"就是对的；
  /// 用一个"空状态"表达"没存过"，比用 0 值伪造要少一类歧义。
  std::optional<st::ui::CodeEditor::ViewState> view_state{};

  /// 相等：`State<T>::set` 用它判变化（整个 vector 的比较依赖它）。
  /// 文本比较成本可接受（只在写入时判一次）；真要省可就只比元数据，
  /// 但那样「内容变了却不重组」会让编辑器显示与数据脱节——宁可多比。
  auto operator==(const OpenBuffer& other) const -> bool = default;
};

/// 读文件进列表（已打开则刷新内容，保持同一标签）；返回该标签下标（失败 = size()）。
[[nodiscard]] std::size_t read_into_buffers(std::vector<OpenBuffer>& buffers, const std::string& path);

/// 这段字节像不像二进制（而非文本）。
///
/// 判据（工程折中，不求严格）：头 8 KiB 里出现 `\0`，或控制字符（除 `\t\r\n\f\v\b`）
/// 占比 > 5%。两条合起来既能把 PE/PNG/压缩包一次认出来，也不会误伤正常源码
///（源码里偶发一个 ANSI 转义字符不至于被当成二进制）。
[[nodiscard]] bool looks_binary(std::string_view bytes);

/// 树目录扫描的最小条目（比 `st::fs::DirEntry` 轻：不带 path/size）。
struct DirEntryLite {
  std::string name{};
  bool is_dir{false};
};

/// 扫描一层目录并归一为「目录在前、各自字典序、忽略点开头」的稳定序。
/// 与旧实现同口径，但面向工作区树的缓存扫描（每帧重扫的系统调用不再能承受）。
[[nodiscard]] std::vector<DirEntryLite> list_dir_sorted(const std::string& root);

}  // namespace gbcode_ui
