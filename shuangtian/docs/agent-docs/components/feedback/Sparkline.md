---
title: Sparkline · 反馈与状态
summary: 迷你趋势线。
---

# Sparkline

迷你趋势线。

## 头与实现

- 头：`include/st/ui/components/feedback/sparkline.hpp`
- 实现：`src/ui/components/feedback/sparkline.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`Sparkline`

```cpp
#include "st/ui/components/feedback/sparkline.hpp"
// 构造：Sparkline()
auto w = std::make_unique<st::ui::Sparkline>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`values` · `shape` · `tone` · `baseline` · `emphasis_tail` · `min` · `max`

**只读**（能 `get`，`set` 不生效）：`count` · `data_min` · `data_max`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

本组件没有自定义动作。通用动作（`focus` 等）由 `Element` 提供。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/feedback.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
