# 三方依赖的**动态拉取**目录（不入库）

这里放的是**按需拉取、不随仓库分发**的第三方源码。整个目录除本文件外全部
被 `.gitignore` 忽略——克隆下来是空的，用 `tools/fetch_deps.py` 获取。

## 为什么不入库

仓库里的 `third_party/` 是**随仓库分发**的（见那里 `SOURCES.md`）：体量可控、
离线可构建。而动态拉取的依赖是另一类：

- **体量大**（tree-sitter 全家桶含语法解析器上百 MB）；
- **只服务个别应用**（tree-sitter 只被 gbcode 用，其它应用不该为它买单）；
- **可以重新获取**（有固定 tag 与校验和，不需要靠仓库保存）。

所以它们走这条通道：**独立目录、按需拉取、各应用各自接入**。

## 如何获取

```bash
python tools/fetch_deps.py            # 拉取全部已声明的依赖
python tools/fetch_deps.py tree-sitter  # 只拉一个
python tools/fetch_deps.py --check     # 只检查是否就绪，不下载
```

## 应用如何接入

**各应用在自己的 `st.pkg` 里声明**，不共享：

```jsonc
"gbcode": {
  // 目标级 include：只对本目标生效，框架与其它目标看不到
  "include_dirs": [
    "deps/tree-sitter/lib/include"
  ],
  "sources": [
    "apps/gbcode/*.cpp",
    "deps/tree-sitter/lib/src/lib.c"     // 直接编进来（不经 framework）
  ]
}
```

依赖缺失时**不能导致构建失败**——应用侧用 `__has_include` 判分支：

```cpp
#if __has_include("tree_sitter/api.h")
#include "tree_sitter/api.h"
#define GBCODE_HAS_TREE_SITTER 1
#else
#define GBCODE_HAS_TREE_SITTER 0
#endif
```

没有 tree-sitter 就走内置词法器降级，功能少一层但不影响使用。

## 为什么不做成"共享层"

考虑过在 `apps/` 下建 `common/` 放共享封装，但**各应用各自接入**更合适：

- 依赖的取舍是**每个应用自己的事**（gbcode 要 tree-sitter，裁云不要）；
- 共享层会变成事实上的"第二个框架"，谁改都要考虑所有人；
- 真要复用时，复制那份封装层比引入一个共享依赖更简单，也更清楚。

## 命名空间纪律

三方 C 库没有命名空间，直接 `#include` 会污染全局。因此每个依赖都有一层
**封装头**（放 `third_party_shims/<库名>/`，入库、我们维护）：

- 公共头**零 C 类型**：只前置声明不透明句柄，值类型全部转成自己的 C++
  类型（同 `st::ext::database` 的姿态，见那里的长注释）；
- 命名空间**按库名**：`st::tree_sitter`；
- 应用只 include 封装头，绝不直接 include 三方 `api.h`。
