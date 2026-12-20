---
title: MenuBar · 导航与组织
summary: 顶部菜单栏：水平排布顶级标题（高 32、hover `surface_alt`、点击打开下拉）。
---

# MenuBar

顶部菜单栏：水平排布顶级标题（高 32、hover `surface_alt`、点击打开下拉）。

## 头与实现

- 头：`include/st/ui/components/navigation/menu.hpp`
- 实现：`src/ui/components/navigation/menu.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`MenuBar`

```cpp
#include "st/ui/components/navigation/menu.hpp"
// 构造：MenuBar()
auto w = std::make_unique<st::ui::MenuBar>();
```

## 属性面（控制通道 `get` / `set`）

本组件**没有自己的属性面**——只能读写通用属性（`id`/`visible`/几何/样式）与它自己的 C++ 接口。要断言内容，用 `tree` 的 `text`/`value` 字段或截图。

## 动作面（控制通道 `invoke`）

本组件没有自定义动作。通用动作（`focus` 等）由 `Element` 提供。

## 设计章节

`DESIGN.md` §4.5

> 章节号是稳定接口（源码注释按号寻址），按号 grep 不要按内容找。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/navigation.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
