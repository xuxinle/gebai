---
title: ScrollView · 滚动
summary: 垂直滚动容器：子节点按列堆叠，超出视口部分被裁剪，右侧自动出现 `ScrollBar`。 滚动不改变子节点尺寸，只平移其 `bounds`（因此会触发重排）。
---

# ScrollView

垂直滚动容器：子节点按列堆叠，超出视口部分被裁剪，右侧自动出现 `ScrollBar`。 滚动不改变子节点尺寸，只平移其 `bounds`（因此会触发重排）。

## 头与实现

- 头：`include/st/ui/components/scroll/scroll_view.hpp`
- 实现：`src/ui/components/scroll/scroll_view.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`ScrollView`

```cpp
#include "st/ui/components/scroll/scroll_view.hpp"
// 构造：ScrollView()
auto w = std::make_unique<st::ui::ScrollView>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`scroll` · `offset` · `max_scroll` · `viewport_height` · `content_height`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

`scroll_to` · `scroll_by` · `scroll_to_end` · `scroll_to_top`

> `invoke` 是**绕过鼠标**的可靠触发路径：它直接调组件的动作入口，与真实点击走同一段业务代码但不过命中测试。要验证点击路径本身再用 `click`。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/scroll.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
