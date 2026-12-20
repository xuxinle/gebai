---
title: DiffView · 编辑器与文档视图
summary: DiffView 的构造、属性面、动作面与源码位置。
---

# DiffView

## 头与实现

- 头：`include/st/ui/components/editor/diff_view.hpp`
- 实现：`src/ui/components/editor/diff_view.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`DiffView`

```cpp
#include "st/ui/components/editor/diff_view.hpp"
// 构造：DiffView()
auto w = std::make_unique<st::ui::DiffView>();
```

## 属性面（控制通道 `get` / `set`）


**只读**（能 `get`，`set` 不生效）：`change_count` · `current_change` · `additions` · `deletions` · `accept_hunks` · `toolbar_height` · `content_top` · `can_undo_left` · `can_redo_left` · `changes_dump`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

本组件没有自定义动作。通用动作（`focus` 等）由 `Element` 提供。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/editor.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
