---
title: 写界面 · 三条路怎么选
summary: 声明式（dsl）、XML+JS、手搭元素树——同一棵树、同一套协议，差别在生命周期契约与交付形态。
---

# 写界面：三条路怎么选

三条路产出**同一棵元素树**——`tree`/`find`/`get`/`set`/`invoke` 对三者完全一致（不变式：一套语义、多个入口）。
所以选路只看"谁维护这份界面"和"改一次要多久生效"。

| 路 | 适合 | 生效方式 | 关键契约 |
|---|---|---|---|
| **声明式**（`st::ui::dsl`，C++） | 界面随状态变化、结构复杂（列表/表单/条件内容） | 改代码后重编 | 每帧 `pump_async()` 必须**先于** `dirty()` 判断；元素指针不可跨帧 |
| **XML + JS**（`mount_from_xml` + `ScriptBridge`） | 想"改一行看效果"不重编、把界面交给非 C++ 参与 | 保存即重载（`--watch`） | 写到没导入的标签**不会静默消失**（`XmlBuildReport::unknown_tags` 如实报） |
| **手搭**（`std::make_unique<T>()` + `add_child`） | 外壳、低频结构、自绘面板宿主 | 改代码后重编 | 自己管生命周期与重排 |

实际项目里三者常混用：**外壳手搭 + 内容区声明式子树**（`dsl::mount_into`）是 gbcode 的形态；
**纯 XML+JS** 是 `apps/xiangqi` 的形态；**高频自绘面**（编辑器、三维、时间轴）用手搭 + `custom<T>` 挂进声明式树。

## 声明式：三条不知道就一定会写错的契约

**① `mount` 是单根替换，`mount_into` 才是"挂一块"。**

- `dsl::mount(root, component)` 会替掉 `UiRoot::content()`——整个界面都是声明式时用它。
- 宿主界面（手搭外壳、只想让某一块声明式）必须用 `dsl::mount_into(root, host_element, component)`。
- 两者都返回 `DeclarativeHost*`（`unique_ptr`），**由调用方持有**；丢了它 = 不再重组。

**② 帧首必须先推进宿主，而且 `pump_async()` 在判脏之前。**

```cpp
if (decl != nullptr) {
  (void)decl->pump_async();   // 先泵异步结果（它会把状态写回去）
  if (decl->dirty()) {        // 再判脏（异步落地后这里才为真）
    (void)decl->tick();
    app.request_repaint();
  }
}
```

顺序反过来就是一个**静默死锁**：异步结果到达时状态还没写、作用域不脏，于是 `pump_async` 永远不被调到，
`resource` 永远停在"计算中…"。

**③ 重组会销毁重建元素：构建期存的指针不可跨帧使用。**

- `build()` 里 `custom<T>` 拿到的 `T*` 只在**本帧**有效。
- 需要"跨帧生效"的效果（如"打开文件后跳到某行"）要**排队到下一帧**，不能当场调。
- `set_text` 类接口会重置状态（光标归零、撤销栈清空）：只能在"值真变了"时写，
  否则用户打字会被每帧重置。

## 声明式：三条最容易踩的写法坑

- **给组件加子元素只能 `custom_container<T>`，不能 `custom<T>`**；它的三个参数各有各的活
  （子声明回调用**外层** composer；配置回调才拿 `T&`）。写错就是 `error: 'class X' has no member named 'composer'`。
- **`BoxProps` 没有 `tone` 字段**：文字色调/字号/字重走 `custom<Text>` 的 setter。
- **`BoxProps` 字段有固定初始化顺序**：设计符顺序写错会报 `designator order … does not match declaration order`，
  按报错提示调顺序即可，不要重写整行。

## JS 声明式（运行时/AI 写的）另有四个点

1. `forEach()` 返回**裸数组**，直接塞进 kids 是合法写法（框架会摊平）。
2. 大写 `Text(...)` 返回**链对象**（`.padding()` 可用）；小写 `text(...)` 返回**裸 VNode**（key 经 `{key: …}` 传）。
3. 属性面写后要**下一帧**才看得见——要断言新值先 `tick()`（`wait`/`get` 默认已处理）。
4. `compose()` 换页会先卸旧页，不要指望"再 compose 一次"是叠加。

## 写动画：用 `ScalarPhase` / `RectPhase`，**不要自己维护时间状态**

组件需要「一个值随状态变化而缓动地走到新目标」时，用框架的两个相位类型：

```cpp
#include "st/ui/core/scalar_phase.hpp"

// 单值（开关滑块、进度 0..1、展开度）
mutable ScalarPhase knob_;

// 矩形（页签指示条、分段控件滑块：四个边同起同落）
mutable RectPhase indicator_;
```

在 `paint_content` 里一句搞定（推进 + 续帧 + 只报自己那块脏区）：

```cpp
const float progress = drive_phase(knob_, context, track_rect());   // 返回当前值
const Rect  slider   = drive_phase(indicator_, context, indicator_phase_.value());
```

设定目标：`phase.to(目标值, context.time_seconds)`（语义等于 CSS `transition`：
从**当前显示值**补间，连点两次不会跳回去）。

### 为什么不要再自己写状态机

这是 2026-12-07 用三轮返工换来的：`Switch` 当时有一套自写状态机
（`toggle_time_` / `last_time_` / `animation_from_` 三个哨兵值），它漏了三件事，
**每件都不报错，症状却各不相同**：

| 漏了什么 | 症状 |
|---|---|
| 起点不申请续帧 | 一帧都不动（与帧循环的唤醒条件互锁） |
| 绘制期不重新申请 | **只出一帧**就停（消费-重立协议的要求） |
| 报整个 `bounds_` 当脏区 | 每帧**整帧重绘**（撞 `damage_too_large`，看着卡） |

而且这三件事在**不同组件里以不同方式漏**：`Tabs` / `SegmentedControl` / `Accordion`
都曾逐行复制同一套状态机。所以问题不在“某个人写错了”，而在**把框架职责下放给了每个组件**。

### 三条硬约束（写的时候会撞到）

**① 绘制期不能直接 `request_animation(rect)`**

绘制期报的脏区会被**帧尾** `take_root_damage()` 清掉（框架假设“绘制期上报 = 本帧已画”）。
而动画需要的是“下帧还要画”。`drive_phase` 内部已经处理了这件事：它把脏区记到成员上，
帧首 `flush_pending_phase()` 才变成真正的请求。**直接手调会得到“第一帧动了、后面不动”**。

**② 时长要跟主题走**

`phase.set_duration_ms(theme.metrics().motion_normal)`——主题改“全局动效快慢”时应当同步。
`RectPhase`/`ScalarPhase` 本身不查主题（曲线是语义，快慢是主题）。

**③ 脏区要给“真的会变的那块”**

- `Switch`：只给轨道（`track_rect()`）——它的 `bounds_` 含一段不参与动画的长标签。
- `Accordion`：给整块（`panels_dirty_rect()`）——每一行都随高度变化重排。
- `Tabs` / `SegmentedControl`：给指示条自己那块。

判断方法：**问“动画跑的时候，哪些像素真的在变”**。

### 无限循环动画不走这套

`Skeleton`（呼吸）、`StatusDot`（脉冲）、`ProgressRing`（扫掠）用的是**全局时间轴**
（`pulse_factor(time_seconds)`），没有「从 A 走到 B」的目标态，不适合相位类型。
它们只需在自己的绘制里 `request_animation()`（并在静态帧下不推进）。

### 量它是否真的在动

看 `metrics.frames` 的**净增**（点击前记一次、动画跑完再记一次），
或者看 `metrics.frame_p50_ms`（动画期间应降到个位数 ms；整帧重绘是 20ms+）。
**别用控制通道逐帧取属性**——一次往返约 1.5s，比默认动画（`motion_normal`≈200ms）
长两个数量级。

## 三条路之外：从 HTML 生成 XML

若手上是一份 **HTML**（页面/原型/设计稿导出），不必手写一遍 XML：

```cpp
const auto result = st::html::to_ui_xml(html_text);   // 只翻视图，不翻逻辑
```

产出的是可直接 `build_from_xml` 的 XML（标签映射、CSS 声明、报告都会给全）。
它**只负责视图**：不生成事件、不生成 JS、不碰数据源——逻辑仍由你用 JS/C++ 后加。

两条不能写错的样式通道（都不是顾名思义）：字号用 `text_size` 而不是 `font_size`；
块间空隙用父级 `gap` 而不是 `margin`。理由与量法见 `overview/pitfalls.md` 同名条目
与 `docs/xml-ui.md`「从 HTML 生成 XML」节。

## 元素身份：`id` 与 `key` 分工

- **`id`** 给外部世界（协议/选择器/测试）定位用；不写则自动生成（`Type@key` / `Type[i]`）。
- **`key`** 是业务身份，重组时按它对齐（列表增删不串台）。
- 二者都不写时元素仍可用，但**自动化定位会退化成按序号猜**——要测的界面请显式给 `id`。

## 更细

- 声明式完整设计（VDOM/重组/异步 resource/overlay 生命周期）：`docs/declarative.md`
  （**§5.5 是硬契约**，写代码前必读）
- XML + JS 通路（含**从 HTML 生成 XML**）：`docs/xml-ui.md`
- 改文件即生效（热重载语义）：`docs/hot-reload.md`
- 组件清单与属性面：`components/index.md`
- 属性/通用属性口径：`overview/properties.md`
