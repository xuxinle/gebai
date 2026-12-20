---
title: Dialog · 浮层
summary: 模态对话框：遮罩 + 居中卡片 + 标题/正文 + 底部按钮行。 交互：Esc 与点击卡片外区域触发 `on_dismiss`；按钮点击触发 `on_action(index)`。
---

# Dialog

模态对话框：遮罩 + 居中卡片 + 标题/正文 + 底部按钮行。 交互：Esc 与点击卡片外区域触发 `on_dismiss`；按钮点击触发 `on_action(index)`。

## 头与实现

- 头：`include/st/ui/components/overlay/dialog.hpp`
- 实现：`src/ui/components/overlay/dialog.cpp`
- 注册名（XML / `ui.create` / 声明式按名建）：`Dialog`

```cpp
#include "st/ui/components/overlay/dialog.hpp"
// 构造：Dialog(std::string title = {}, std::string body = {})
auto w = std::make_unique<st::ui::Dialog>();
```

## 属性面（控制通道 `get` / `set`）

**可读写**：`title` · `body` · `actions` · `viewport` · `card` · `value`

> 只列组件自己声明的属性；`id` / `visible` / `x` / `width` / `background` 这类**通用属性**由 `Element` 统一提供，任何组件都能读写（见 `overview/properties.md`）。

## 动作面（控制通道 `invoke`）

`dismiss` · `close` · `action` · `invoke`

> `invoke` 是**绕过鼠标**的可靠触发路径：它直接调组件的动作入口，与真实点击走同一段业务代码但不过命中测试。要验证点击路径本身再用 `click`。

## 更细

- 族页（同类控件怎么选、组合套路）：`components/overlay.md`
- 属性/动作/通用属性三张表的口径：`overview/properties.md`
- 用控制通道驱动它跑一遍：`overview/control-protocol.md`
