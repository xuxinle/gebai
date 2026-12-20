---
title: ThemePicker · 布局与窗口
summary: 主题选择按钮：通常由 `TitleBar` 默认创建（标题栏命令按钮形态）； 也可独立摆放（图标按钮，点击弹模态色卡墙）。
---

# ThemePicker

主题选择按钮：通常由 `TitleBar` 默认创建（标题栏命令按钮形态）； 也可独立摆放（图标按钮，点击弹模态色卡墙）。

## 头与实现

- 头：`include/st/ui/components/layout/theme_picker.hpp`
- 实现：`src/ui/components/layout/theme_picker.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`ThemePicker`

```cpp
#include "st/ui/components/layout/theme_picker.hpp"
// 构造：ThemePicker()
auto w = std::make_unique<st::ui::ThemePicker>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`value` · `label` · `text` · `options` · `open`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

`change` · `open` · `close` · `toggle`

> `invoke` 是**绕过鼠标**的可靠触发路径：它直接调组件的动作入口，与真实点击走同一段业务代码但不过命中测试。要验证点击路径本身再用 `click`。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/layout.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
