# 三方依赖的**动态拉取**目录（不入库）

这里放**按需拉取、不随仓库分发**的第三方源码。除本文件外整个目录被 `.gitignore`
忽略——克隆下来是空的，用 `tools/fetch_deps.py` 取回来。

## 为什么不入库

仓库里的 `third_party/` 是**随仓库分发**的（见那里 `SOURCES.md`）：体量可控、
离线可构建。动态拉取的依赖是另一类：

- **体量大**（一个语法包动辄几百 KB~几 MB，每种语言一个）；
- **只服务个别应用**（tree-sitter 只被 gbcode 用，其它应用不该为它买单）；
- **可以重新获取**（有固定 tag，不需要靠仓库保存）。

## 如何获取

```bash
python tools/fetch_deps.py             # 拉取全部
python tools/fetch_deps.py tree-sitter # 只拉一个
python tools/fetch_deps.py --check     # 只检查是否就绪，不下载
```

依赖清单就在脚本里的 `DEPS` 列表（仓库/tag/用途一行一个）。改版本改那里。
每个依赖拉完会写 `.fetched` 记下 tag——tag 变了自动重拉。

## 当前依赖

| 依赖 | 版本 | 用途 |
|---|---|---|
| `tree-sitter` | v0.27.2 | 语法解析运行时 |
| `tree-sitter-c` | v0.23.4 | C 语法包（验证用；gbcode 按需换/加别的语言包） |

## 接入方式

**各应用在自己的 `st.pkg` 目标里声明**，框架与其它目标看不到：

```jsonc
"gbcode": {
  "include_dirs": ["deps/tree-sitter/lib/include"],
  "sources": [
    "apps/gbcode/*.cpp",
    "deps/tree-sitter/lib/src/lib.c"     // 当 C 编，一字不改
  ]
}
```

**依赖缺失时不能导致构建失败**：`include/st/syntax/syntax.hpp` 用
`__has_include` 判分支，`st::syntax::available()` 返回 false，调用方降级到词法器。

## 隔离姿态：C 源码不改成 C++

**关键决策与实测（2026-12-04）**：不要试图用 `namespace X { ... }` 包住 C 源码
再当 C++ 编。曾试过，代价是——

| C99 → C++ 的差异 | 代价 |
|---|---|
| 指定初始化器乱序 | C++ 要求声明顺序，9 处需重排（含宏拼接字段，静态分析看不到） |
| `goto` 跨过带初始化的声明 | C++ 禁止，`ts_parser_parse`/`ts_query__analyze_patterns` 都撞上 |
| 匿名 struct/union 的指定初始化器 | C++ 不允许，需逐字段改写 |
| `_Static_assert` | C++ 叫 `static_assert` |

写到 12/13 个文件通过时停下——因为**即便打通，这套变换也要永远跟着上游走**。

现在的做法与 `st::ext::database`（sqlite）一致：

- **三方源码一字不改，当 C 编**（`gcc -std=c11`，零兼容问题）；
- **C++ 封装层**（`include/st/syntax/syntax.hpp` + `src/syntax/syntax.cpp`）做隔离：
  公共头**零 C 类型**，`TSParser`/`TSTree`/`TSNode` 全部藏在 pimpl 里；
- 上游更新 = 替换目录重编，我们零维护。

## 为什么不做成"共享层"

考虑过在 `apps/` 下建 `common/` 放共享封装，但**各应用各自接入**更合适：

- 依赖的取舍是每个应用自己的事（gbcode 要 tree-sitter，裁云不要）；
- 共享层会变成事实上的"第二个框架"，谁改都要考虑所有人。
