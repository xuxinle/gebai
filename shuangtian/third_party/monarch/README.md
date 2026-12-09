# Monarch 语法定义（第三方数据，随仓库分发）

这里是从 **Monaco Editor**（`microsoft/monaco-editor`，MIT）的
`src/languages/definitions/<lang>/<lang>.ts` 自动导出并**转成 JSON** 的语法定义。

## 为什么放在这里

gbcode 的代码高亮由 `st::text::monarch`（见 `include/st/text/monarch.hpp`）驱动，
它是 Monarch 算法的 C++ 实现。算法要的输入就是这些定义——**数据与算法分开**，
升级语法只需要替换本目录的文件。

## 来源与许可

- 上游：<https://github.com/microsoft/monaco-editor>（版本 0.58.0，
  `vscodeRef c132f72ae9f5ff80093e7d722c36f03755865b20`）
- 许可：MIT，见本目录 `LICENSE.monaco.txt`
- 转换：把 TypeScript 模块里的 `export const language = <languages.IMonarchLanguage>{...}`
  求值成对象，再把 `RegExp` 实例序列化成 `{"__re": <source>, "flags": <flags>}`。
  除此之外**逐字段原样保留**（`tokenizer` / `keywords` / `brackets` / `tokenPostfix` …）。

## 体量与目录约定

- 81 个语言文件，合计约 **432 KB**（未压缩），全部由 `b::embed` 嵌进 exe。
- 文件名 = 语言 id（`cpp.json` / `c_sharp.json` 不存在——Monaco 里是 `csharp`）。
- **新增/替换语言**时的完整步骤：
  1. 把导出的 `<lang>.json` 放进本目录；
  2. 在 `src/text/monarch.cpp` 的 `embedded_languages()` 表里加一行
     `add("<lang>", b::embed<"third_party/monarch/<lang>.json">());`
     —— `b::embed` 的键是**编译期字符串**，漏了这一行运行期看不到该语言；
  3. `st.pkg` 的 `embed` 列表已用 `third_party/monarch/*.json` 通配，无需改动。

## 已知的 45 条降级规则

`std::regex`（libstdc++，ECMAScript 方言）编译不了 Monarch 源里的少数写法，
`monarch_compile` 会把**那一条**降级为「按首字符前进」（不是整门语言失效），
并把原因写进 `MonarchLexer::diagnostics()`。实测 3475 条规则中 45 条（1.3%），
集中在：

| 写法 | 涉及语言 | 表现 |
|---|---|---|
| 裸 `{` / `}` 当字面量 | protobuf / mdx / scala / twig / mips / elixir / dockerfile / pug / tcl | 这些语言里个别插值起始符少颜色 |
| `\u{...}`（UA 码点） | swift / wgsl | 标识符的极端 Unicode 区段不着色 |
| 超 BMP 区段 `[\uE0100-\uE01EF]` | swift | 同上 |
| `\${?...}?` 这类畸形量词 | dockerfile | 变量插值的个别形式不着色 |

这些都不影响文件可读性，且**其余 99.7% 的规则照常工作**。
