---
title: ImageView · 基础展示
summary: 位图展示组件。
---

# ImageView

位图展示组件。

## 头与实现

- 头：`include/st/ui/components/basic/image_view.hpp`
- 实现：`src/ui/components/basic/image_view.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`ImageView`

```cpp
#include "st/ui/components/basic/image_view.hpp"
// 构造：ImageView()
auto w = std::make_unique<st::ui::ImageView>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`src` · `path` · `fit` · `placeholder`

**只读**（能 `get`，`set` 不生效）：`loaded` · `format` · `error` · `image_width` · `image_height`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

`clear` · `reload` · `load`

> `invoke` 是**绕过鼠标**的可靠触发路径：它直接调组件的动作入口，与真实点击走同一段业务代码但不过命中测试。要验证点击路径本身再用 `click`。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/basic.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
