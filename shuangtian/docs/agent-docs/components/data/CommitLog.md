---
title: CommitLog · 数据展示
summary: 提交日志表：一页一页喂提交，泳道图跨页连续。
---

# CommitLog

提交日志表：一页一页喂提交，泳道图跨页连续。

## 头与实现

- 头：`include/st/ui/components/data/commit_log.hpp`
- 实现：`src/ui/components/data/commit_log.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`CommitLog`

```cpp
#include "st/ui/components/data/commit_log.hpp"
// 构造：CommitLog()
auto w = std::make_unique<st::ui::CommitLog>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`show_author` · `show_date` · `show_hash` · `has_more` · `selected_hash`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

`select` · `more`

> `invoke` 是**绕过鼠标**的可靠触发路径：它直接调组件的动作入口，与真实点击走同一段业务代码但不过命中测试。要验证点击路径本身再用 `click`。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/data.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
