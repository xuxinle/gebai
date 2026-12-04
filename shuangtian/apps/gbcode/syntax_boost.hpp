#pragma once

/// gbcode 的**结构高亮增强**：把 tree-sitter 的语法树结果喂给编辑器的词法高亮。
///
/// ## 为什么需要这一层
///
/// 编辑器自带词法器（`st::text::highlight`）是状态机，它在三类构造上会判错：
///
/// - **原始字符串** `R"delim(...)delim"` —— 中间可以有引号、换行、任意字符；
/// - **带转义的字符串** `"a\"b"` —— 转义引号不是结束；
/// - **跨行块注释** `/* … */`。
///
/// 语法解析对这些有定论（它们是一个语法节点，边界由解析器给出）。
///
/// ## 降级（这是本文件最重要的一条约束）
///
/// tree-sitter 是**可选依赖**（`deps/` 不入库）。`available()` 为假时
/// 本模块的所有接口必须返回"我没意见"，**绝不返回空结果冒充结论**——
/// 那会让调用方以为"这里没有需要着色的东西"，从而漏掉本该上色的整段代码。
///
/// 调用方的正确姿势：
///
/// ```cpp
/// if (auto spans = gbcode::syntax_spans(language, text); !spans.empty()) {
///   // 用结构结果覆盖词法结果
/// } else {
///   // 完整退回词法器（不是"什么都不做"）
/// }
/// ```

#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"

namespace gbcode {

/// 结构高亮的可用性（`deps/` 里没有 tree-sitter 时为 false）。
[[nodiscard]] auto syntax_available() -> bool;

/// 把 gbcode 的语言名（`"cpp"`/`"c"`）映射到 tree-sitter 语言包；
/// 没有对应语言包时返回空串。
[[nodiscard]] auto syntax_language_for(std::string_view editor_language) -> std::string_view;

/// 取结构高亮片段，**直接是编辑器要的 `Token` 口径**（字节半开区间）。
///
/// 只返回有信心的那几类（注释/字符串/数字/字符）；关键字与标识符仍交给词法器——
/// 那部分词法器做得又快又对，走语法解析是浪费。
///
/// 返回空 vector = "本模块没有可用意见"，调用方应完整退回词法器。
[[nodiscard]] auto syntax_spans(std::string_view editor_language, std::string_view text)
    -> std::vector<st::text::Token>;

}  // namespace gbcode
