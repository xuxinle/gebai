# Linux 适配第二轮：Wayland 协议层与命令行方言的实测缺陷（2026-11-29）

> 承接 `LINUX_DESKTOP_ADAPTATION_20261124.md`（第一轮：真窗口上屏 + X11 窗口语义 + 剪贴板）。
> 本轮是**新会话、新证据**：在本机（Ubuntu + GNOME 46、Wayland 会话、GNOME 2× 缩放、
> 3840×2160 屏）把工具链、构建、测试、双后端、窗口尺寸语义**从头重跑一遍**，
> 修掉 8 个真实缺陷，其中 4 个是「看着能用、实际全错」那一类。
>
> 与前一轮的分工：上一轮补的是 **X11** 的窗口语义与上屏时序；
> 本轮的重心是 **Wayland 协议的正确性**——因为 Wayland 的窗口尺寸所有权在合成器手里，
> 客户端写错协议不会报错，只会让窗口"看起来怪"。

## 0. 结论速览

| # | 缺陷 | 症状 | 影响面 |
|---|---|---|---|
| 1 | `st` 自举在 Linux 上编不过 | `git pull` 后**任何** `st` 命令都失败 | 全仓（开发入口） |
| 2 | CLI 不认 `--st-backend=x11` | 验证工具全线「未知参数」退出 | 文档 + 4 个验证工具 |
| 3 | 缺 `set_buffer_scale` | 2× 屏上界面被合成器**再放大一倍** | 所有 HiDPI 用户 |
| 4 | `set_window_geometry` 用物理坐标 | 窗口被合成器强制顶成工作区整屏 | 所有 Wayland 应用 |
| 5 | 建窗未锁定尺寸 | 合成器把窗口填满工作区 | 固定尺寸应用（相期/格斗） |
| 6 | `configure_bounds` 被丢弃 | 拿不到工作区，`set_size`/自适应全降级 | Wayland 全部窗口控制 |
| 7 | 无头后端把自身尺寸当工作区 | 无头截图永远比请求小 8%（=92%） | 全部无头验证的基准 |
| 8 | `XOpenDisplay` 未声明返回类型 | 双缓冲验证脚本 **SIGSEGV**、无任何断言输出 | 真桌面验证工具 |
| 9 | 运行时 DPI：`wl_output.scale` 只记不用 | 改系统缩放后界面不跟随，**重启才恢复** | 所有 Wayland 用户 |
| 10 | 运行时 DPI：分数缩放协议未 bind | GNOME 的 1.25/1.5 **完全收不到通知** | GNOME Wayland 用户 |
| 11 | 运行时 DPI：X11 未订阅根属性 + 读缓存 | X11 下同样不跟随 | 所有 X11 用户 |
| 12 | 运行时 DPI：应用层缓存不跟 | 缓冲对了、字仍是旧密度位图 | 所有 HiDPI 用户 |

第 3/4/5 条是同一个根因的三个面：**Wayland 的尺寸语义是"客户端声明意图、合成器裁决"**，
而旧实现按 X11 的"服务端有窗口实体、我说多大就多大"来写。

第 9–12 条（用户报告“运行后切换 DPI 有问题”）详见 §8A——
四条独立缺陷叠在**同一条“运行中”的路径**上，而每一条单独看都像已经实现了。

## 1. 构建入口：`st` 自己在 Linux 上编不过

```
src/core/platform_instance.cpp:210: error: ignoring return value of
  'ssize_t read(int, void*, size_t)' declared with attribute 'warn_unused_result'
```

`(void)::read(...)` **消不掉** glibc 的 `warn_unused_result`（那是 `__attribute__`，
不是普通的未使用警告），而本仓开着 `-Werror`。

更糟的是失败发生在 **`st` 自重建那一步**：清单/工具源码有改动 → `st` 先重建自己 →
编不过 → 整条命令失败。所以这不是"某个应用编不过"，是**工具链把仓库锁死**。

修法：把返回值接住（`[[maybe_unused]] const auto`），而不是继续加 `(void)`。
顺带说明为什么这三处本该接住：`read`/`write` 失败（对端提前断开、管道满）在这些
场景里都不影响计数语义，但**写得像"结果不重要"**会让下一个人以为可以忽略。

## 2. 命令行方言：`--name=value` 不是可选装饰

README 的启动示例、`tools/x11_win_check.py` 的启动命令行都写 `--st-backend=x11`，
而解析器只认 `--st-backend x11`。于是：

```
gallery: invalid: 未知参数: --st-backend=x11（--st-help 查看用法）
```

外部驱动方的症状是「**应用起不来、等不到控制通道就绪**」——看上去像 Linux 适配坏了，
实际是命令行方言不兼容。这也是为什么本轮的验证工具**一开始全是红的**。

修法：解析层统一拆 `--name=value`（GNU 长选项惯例），两种写法走同一条解析路径；
并对「不带值的开关写成 `--x=v`」明确报错（`--st-headless=0` 若静默当开关，
用户以为关掉了无头）。

由 6 条新用例守住（`tests/app_cli_test.cpp`），含一条反面：
**内联值里带 `--` 不得被当成下一个开关**（`--st-title=--st-width` 里 `--st-width` 是标题）。

## 3. Wayland：`set_buffer_scale` 从未被调用（最严重）

Wayland 的缓冲区尺寸与可见尺寸是**两个数**：

```
可见尺寸(surface-local) = 缓冲像素数 / buffer_scale
```

`wl_surface.set_buffer_scale` 不声明就是默认 **1.0**。而本后端按 `device_scale=2`
分配 2 倍像素的缓冲——于是合成器把"2 倍大的缓冲"当成"两倍那么大的窗口"，
整个界面被**再放大一倍**：字变糊、边缘发毛、鼠标命中区错位。

**为什么长期没被发现**：进程内 `capture` 取的是画布（画笔唯一真源），截图依然锐利；
只有真屏幕上放大一倍。而之前的验证脚本比的是「截图尺寸 == 帧缓冲尺寸」——两者
都来自画布，一起错，等式恒成立。

修法：在 `sync_buffers_to_client` 里按 `lround(scale_)` 发 `set_buffer_scale`。
判据随即变成三条等式：**截图尺寸 == 帧缓冲尺寸 == 逻辑 × scale**。

## 4. Wayland：`set_window_geometry` 传了物理坐标

协议原文：

> The arguments are given in the **surface-local coordinate space** of the `wl_surface`.

旧代码传的是 `physical_width/height`（逻辑 × scale）。配合上一条的 `buffer_scale`，
合成器算出的可见尺寸 = 逻辑 × scale × scale。实测（GNOME 46、2× 、请求 800×500）：

| 时序 | 现象 |
|---|---|
| 首次 configure `(0,0)` | 正常上屏 |
| 之后 | 合成器发 `configure(1536, 832)`（= 工作区）强制改写 |

推导出的可见尺寸超出 `configure_bounds`，合成器只好把窗口顶成"能放下"的整屏。
**这也是为什么"尺寸越小越容易被顶飞"**（600×400 反而正常）——看上去像随机的合成器怪癖。

修法：传 surface-local 逻辑尺寸。

## 5. Wayland：建窗时没锁定尺寸

xdg-shell 没有"创建 900×640 的窗口"这种参数（`XCreateWindow` 才有）。
客户端不说尺寸时，合成器只能猜——GNOME 的猜法是**用工作区填满**，
并发一个 `configure(工作区宽, 工作区高)`。一旦收到，我们的 `configure_width_`
就被写成工作区尺寸，而它又被当成"客户区真源"，于是之后无论怎么 `set_size` 都回不去。

实测（相期，请求 560×720）：

```
set_min_size/set_max_size 缺失
configure(0,0)  → 正确上屏 1120×1440   ← 对了一瞬
configure(1469, 832) → 窗口变 2938×1664（整屏）
```

修法：**首次 configure 之前**发 `set_min_size == set_max_size == 期待尺寸`
（官方推荐的"客户端行尺寸"手法）。

⚠ 这一步必须能**解除**：它是"一次性防呆"，不是"这个窗口永远不可缩放"。
所以 `show_when_ready` 时按 `resizable` 释放（min/max 归 0）。
不解除的话，用户拉不动可缩放应用的边，且合成器与我们的约束会持续冲突。

## 6. Wayland：`configure_bounds` 被整个丢掉

```cpp
void toplevel_configure_bounds(void* /*data*/, ..., std::int32_t /*width*/, ...) {}
```

这个事件（v4+）就是合成器告诉客户端"窗口建议不要超过这个尺寸"——
**它就是 Wayland 世界的"工作区"**：多屏、缩放、Dock 全部已由合成器算完。

丢掉它有连锁后果：

- `work_area_logical()` 只能返回"当前窗口尺寸" →
  `fit_window_to_work_area()` 算的是"自身的 92%"（一次**自指的运算**，每次启动莫名小一圈）；
- `set_size`（启动卡缩窗）没有工作区可用，全部降级为 `Unsupported`。

修法：接住并用于 `work_area_logical`；同时补上此前缺失的
`set_size` / `min_logical_size` / `fit_window_to_work_area`（X11 早有，Wayland 一直没有）。

日志证据（修复前后同一应用）：

```diff
- warn  窗口未自适应（后端不支持窗口自适应），当前 1280×720 工作区 1280×720
- info  启动期小窗设置失败（该后端不支持运行时改变窗口尺寸），改为整窗显示启动卡
+ info  启动期小窗：340x322 逻辑（真实窗口 1280x720，首帧后恢复）
```

## 7. 无头后端：把"自己"当成工作区

`HeadlessBackend::work_area_logical()` 在未设覆盖值时返回 `logical_size()`，
于是 `fit_window_to_work_area()` 算的是「窗口自身的 92%」：

| 请求 | 实际得到 |
|---|---|
| `--st-width 900 --st-height 600` | 828×552 |
| `--st-width 1280 --st-height 720` | 1178×662 |

危害不在真窗口（真后端读真实工作区，口径正确），而在**所有无头验证**：
截图尺寸永远不等于请求尺寸，于是"无头与真窗口逐像素一致"这条核心承诺
**在尺寸上先就断了**，而按尺寸断言的 e2e/视觉用例全在拿一个缩水 8% 的基准做比较。

修法：没给 `work_area_override` 时**如实报 `Unsupported`**（上层退回请求尺寸——
`app.cpp` 里本来就是这么写的），给了才铺开。两条语义各一个用例：

- `headless_keeps_requested_size_when_work_area_unknown`
- `headless_honors_work_area_override_for_small_screen_repro`

## 8. 验证工具自身的三处缺陷

工具的判据错了，比没有工具更贵——它把"没测"伪装成"测过了"。

### 8.1 `XOpenDisplay` 未声明返回类型 → SIGSEGV

ctypes 默认返回 `int`（32 位），而 `Display*` 是 64 位指针：高 32 位被截掉。
后果不是报错，而是 `XQueryTree` 直接段错误——脚本 `returncode=139` 死掉，
**没有任何断言输出**，看上去像"后端崩了"。

这与第一轮的真缺陷 2.2（`XErrorEvent` 字段偏移写错）是同一类：
**声明写错不会编译失败、只会让工具长期骗人**。顺带核查了另外三个工具，其余都有正确声明。

### 8.2 「尺寸一致」判据拿逻辑比物理

```python
elif abs(logical_w - win_w) > 2:   # 2× 屏上恒成立
```

`hello.screen.width` 是逻辑像素，`XGetGeometry` 给的是物理像素。任何 HiDPI 屏幕上
恒报"逻辑宽 1352 与客户区宽 2704 不符"——一个**永远为真的假红**。
改为 `客户区 == 逻辑 × device_scale`（容差 2 物理像素）。

### 8.3 「局部上屏」采样点落在动画结束之后

`hover_duration` 默认 **0.07 秒**。局部上屏只发生在**过渡帧**；过渡结束后那帧
无损坏区 → 回整帧（这是正确行为：没脏区时整帧更划算）。旧脚本 `sleep(0.08)` 后
只读一次，那正好落在动画刚结束之后，读到的恒是整屏面积 → 假红永存。

实测（同一窗口、同一按钮）：

```
紧跟 move 采样：290x95 / 777x181 / 273x212   ← 局部上屏确实生效
80ms 后采样：   900x640                      ← 已回落整帧（正确）
```

改为连采 6 个点（每个 ~12ms）覆盖整个过渡窗口。

### 8.4 附带：`fill_work_area` 没有命令行入口

验证工具想要一个"我说多大就多大"的窗口，但 `fill_work_area` 只能各应用自己写死。
补通用开关 `--st-fill-work-area on|off`（白名单校验，拼错报错）。

## 8A. 运行时 DPI 切换（用户报告 ⇒ **分两轮才修对**）

用户反馈：“应用运行后切换 DPI 有问题”。这一条**不在本轮最初的清单里**，
而且我**第一轮修错了方向**——这是本文档里代价最大的一段，完整留档。

### 8A.0 第一轮走错的路：把“应用内按钮”当成了“系统缩放变化”

我一开始去查“系统缩放变化时应用能否跟随”，并据此修了四条：
`wl_output.scale` 只记不用、分数缩放协议未 bind、X11 未订阅根窗口属性、
应用层缓存不同步。这四条**确实都是真缺陷**（系统缩放变化时确实不跟随），
但它们**不是用户说的那个问题**。

用户要的是：**画廊标题栏那个 `DPI 1x` 按钮**——应用内手动切档。

教训：用户描述里的名词（“DPI”）不等于我以为的机制（“系统缩放”）。
本轮后续补充了真实桌面截图能力后，一眼就能看出区别：按按钮后**界面与按钮标签对不上**。

### 8A.1 Wayland：`wl_output.scale` 回调只记录、从不应用

```cpp
void WaylandBackend::on_output_scale(std::int32_t factor) {
  if (factor > 0) server_scale_ = static_cast<float>(factor);   // 只写进一个“备查变量”
}
```

启动路径是对的（`create_window` 里 `scale_ = server_scale_`），缺的正是**运行中**这一条。
后果：缩放从 1 变 2 后，缓冲仍按旧倍率分配、`set_buffer_scale` 也停在旧值 →
界面被放大一倍/缩小一号、字变糊、命中区错位，**重启应用才恢复**。

### 8A.2 Wayland：分数缩放协议从未 bind（GNOME 的实际路径）

`wl_output.scale` **只能表达整数倍**。而 GNOME 的系统缩放是 **1.25 / 1.5 / 1.75**，
这些值走 `wp_fractional_scale_v1.preferred_scale`（以 120 分之一为单位）。

实测证据（`WAYLAND_DEBUG=1`）：合成器**提供了**这个全局，而本进程从未 `bind` 它；
改缩放后两个旧事件都没有消息——于是界面 **永远** 不跟随（不是“跟错”。）

修法：把 `fractional-scale-v1.xml` 入库（`third_party/wayland/`，带 SHA-256 台账），
用自研生成器生成绑定，建 surface 时拉一个 `wp_fractional_scale_v1` 并接 `preferred_scale`。

### 8A.3 两条缩放信号**互相矛盾**，且相位在变

修完前两条后又碰到一件很贵的事：同一台机器上，两条事件的相位**不是固定的**：

| 转换 | `wl_output.scale` | `preferred_scale` | 正确的值 |
|---|---|---|---|
| 1.25 → 2.0 | 先到 `2` | 后到 `150`（**旧值**）| **2.0** |
| 2.0 → 1.25 | **不发**（仍是 2）| 到 `150`（**新值**）| **1.25** |

所以“冲突时信谁”**没有固定答案**，只能看到达先后：分数值晚于输出级事件 → 它是最新的；
早于（即输出级后到）→ 输出级已覆盖。

实现时踩了一个自己埋的坑：第一版写了“重复事件保护”
`if (last_fractional_ns_ > last_output_scale_ns_) return;`，而这两个变量只记
**最近一次各自事件**——于是从第二次分数变化开始条件恒为真，回调**永久失效**
（实测：`150 → 240 → 150` 的第三步停住）。`preferred_scale` 本就只在值变时发，
这类保护既不需要又极易写错。

### 8A.4 分数缩放时 `set_buffer_scale` 传了分数

`set_buffer_scale` 的参数是 **int**，而 `scale_` 可能是 1.25。旧代码直接
`lround(scale_)` 后发送，而**算缓冲时用的是分数**——两者不一致，合成器算出的可见尺寸就偏。

修法：分开两个概念——`buffer_scale_`（整数，向上取整）给协议；
画布尺寸用真实 `scale_`；`set_window_geometry` 用**逻辑**尺寸（分数交给合成器换算）。

### 8A.5 X11：三个“看着都对”的缺口

1. **根窗口属性没订阅**：事件掩码是**每窗口一份**，只在自家窗口上选
   `PropertyChangeMask` 时，根窗口的 `RESOURCE_MANAGER` 变化根本不会送到本进程；
2. **`XResourceManagerString` 会缓存**：首次调用取一次就存进 `Display`，
   之后属性变了它仍返回旧串——于是“监听再重读”这条链看似完整、实际恒读到启动值；
3. **应用层不知道缩放变了**：后端自己改完后，`impl_->device_scale`（字形超采样 /
   逻辑↔物理换算的输入）只在 `Application::set_device_scale` 里同步——
   于是缓冲对了、字仍是旧密度的位图。

修法：（1）在根窗口上 `XSelectInput(root, PropertyChangeMask)`；
（2）改从 `XGetWindowProperty` 实时读属性；（3）`tick()` 每帧对一次
`backend->device_scale()` 与应用缓存（只比一个 float），不一致就同步超采样并重绘。

## 8B. 真正的那个缺陷：应用内 DPI 按钮（用户指路后）

用户原话：“我要的不是监听，是应用内手动切换，画廊标题栏就有按钮”。

按那个按钮后，桌面截图显示：**窗口矩形变了（或被拉大），而里面的界面内容
反而只占左上角一块，右下整片黑底**；按钮标签写着 “DPI 1.5x/2.0x” 而字体没跟着变。

### 8B.1 Wayland：`buffer_scale` 与缓冲尺寸**不同源**

Wayland 只有一条铁等式：

```
可见尺寸(surface-local) = 缓冲像素数 / buffer_scale
```

`set_buffer_scale` 参数是 **int**。旧代码声明了 `ceil(scale)`（=2）却按**真实** `scale`
（=1.5）算缓冲 → 合成器按「÷2」解释 → 界面被缩成 **0.75 倍**，右下整片黑底。

修法：**先定 `buffer_scale = ceil(scale)`，再按它算缓冲** = 逻辑 × buffer_scale。
代价是 1.5 缩放下多渲染 33% 像素（用带宽换正确性），这也是只有整数
`buffer_scale` 时的标准做法。

### 8B.2 两端：`Canvas::set_device_scale` 从未被调用

`Canvas` 绘制时把逻辑坐标乘 `device_scale` 换算成物理像素。旧代码只 `resize()`
改了缓冲尺寸，**没告诉画布新倍率** → 缓冲变大了，内容仍按旧倍率只画左上。

`platform_win32.cpp` 里早有这条教训（“快路径只换缓冲尺寸，不会把新缩放告诉画布
（`Canvas::set_device_scale`）”）——**本轮等于把 Win32 的坑在 Linux 上重踩了一遍**。
现在 Wayland 与 X11 都在 `sync_buffers_to_client` 里同步（**含快路径**：尺寸没变时
也必须同步，否则 1.5→2.0 这种“ceil 后同样为 2”的档位切换就不生效）。

### 8B.3 应用层：切档后不同步布局视口

`Application::set_device_scale` 只 `mark_dirty_all()` 就重绘：按**旧视口**排的布局
被画进按新换算比算出的画布 → 控件互相重叠、右侧被裁。
修法：调完后立即把 `root_.set_viewport(backend->logical_size())` 对齐。

### 8B.4 两个平台的**自由度不同**（不是语义不一致）

同为“页面缩放”，两个后端的表现不一样，这是平台约束而非实现差异：

| | X11 | Wayland |
|---|---|---|
| 窗口像素数由谁定 | 客户端（`XResizeWindow`） | **合成器**（configure） |
| 物理尺寸 | 1.5x → 1200×750（真实比例） | 1.5x → 1600×1000（`ceil` 到 2 倍） |
| 逻辑视口 | 800×500（不变） | 800×500（不变） |
| 观感 | 窗口变大、内容同比例 | 窗口逻辑尺寸不变，屏幕上按系统缩放映射 |

两者的共同不变量是：**逻辑视口不随缩放变**（“窗口不动”），且
**内容必须铺满整块缓冲**。

### 8B.5 验证工具：`tools/linux_dpi_button_check.py`

四条判据：

1. 物理尺寸 == 逻辑 × 每逻辑像素的物理倍数（X11 用 `scale`、Wayland 用 `ceil(scale)`）；
2. 逻辑视口切档前后不变；
3. **内容铺满**：已绘制像素 >97% 且四条边带都 ≥50%；
4. 截图尺寸 == 物理尺寸。

第 3 条是本轮最关键的一条，也是**只有看像素才能发现**的。它的取法也踩了一坑：
首版用“与角落采样色不同”作判据，而霜天深色主题主色 `(21,21,26)` 占 54%，
于是**六个档全报 31% 假红**。改用“是否**纯黑**”（画布清屏色，正常画面仅 0.5%）
后判据才稳。

实测：两端各 3 档，**6/6 通过**（覆盖率 98.4~98.5%，边带 100%）。

**逆向验证**（把缓冲改回“按真实 scale 算”）：

```
✗ [wayland] 档1: 物理 1200x750 != 逻辑 800x500 × 2（期望 1600x1000）
```

⚠ 另两处单点回滚（`Canvas::set_device_scale` / 视口同步）**不会变红**：
因为这两处有多层冗余（`tick()` 每帧还会再对一次）。这是“结构性防护优于单点依赖”的
正面例子，但也意味着**逆向验证必须找对注入点**——只拆一层测不出来。

## 8C. “DPI 1x 怎么那么小”（用户第二轮报告——**轴错了**）

### 8C.1 症状与根因

§8B 修完后按钮能切了，但用户又一句：“DPI 1x 怎么那么小”。

桌面截图对比发现：**同一屏幕下只有霜天变小，旁边的终端/文件管理器不变**。
而当时系统缩放是 **1.25**。根因就在档位序列：

```cpp
// 旧实现（apps/gallery/main.cpp）
if (current < 1.25f) return 1.5f;
if (current < 1.75f) return 2.0f;
return 1.0f;      // ← 从 2.0 绕回 **1.0**
```

`1.0` 是**绝对倍率**，低于系统的 1.25。于是循环里存在一个“比其他应用都小”的档，
而且它是回绕终点——**每次绕一圈就会看见一次**。

### 8C.2 修法：基准是系统缩放，不是 1.0

“应用内切 DPI”的参照系必须是**系统当前缩放**：

- 新增 `Backend::base_scale()` / `Host::base_scale()` / `Application::base_scale()`
  （默认实现返回 `device_scale()`——无头环境没有“系统缩放”这回事）；
- Wayland 取 `server_scale_`，X11 在启动时把 `query_display_scale()` 存到 `base_scale_`
  （**启动那一刻**的值，不能被应用内切档改写）；
-  循环改为 **从基准往上、步长 0.25、到 3.0 回绕**，并且**低于基准时直接回基准**
  （否则要按好几次才回到正常大小）。

于是系统 1.25 时的序列是 `1.25 → 1.5 → 1.75 → 2.0 → … → 回 1.25`，没有低于基准的档。

### 8C.3 顺带的一个真缺陷：标签把 1.25 显示成 “1.2”

`dpi_label` 用 `{:.1f}`，1.25 → “DPI 1.2x”，而旁边统计卡是 “1.25x”——
**同一屏两处自相矛盾**，而且标签那个数是错的。

更麻烦的是“同一屏有 **6 处**显示当前缩放”（按钮、统计卡、状态栏左/右、切档提示、
退出日志），各自写 `{:.1f}`。改为统一抽 `dpi_number()`（精确到 2 位、去尾随 0）：
`2.00→2`、`1.50→1.5`、`1.25→1.25`。

### 8C.4 新增判据：档位不得低于系统基准

`tools/linux_dpi_button_check.py` 加了第 5 条判据，靠 `hello.screen.base_scale` 上报的
基准值比对各档（该字段就是为了可验证而新加的）。

逆向验证（把 `next_scale` 改回旧逻辑）：

```
✗ [wayland] 档2: 档位 1 低于系统基准 1.25（会比同屏其他应用小一圈）
```

正常态：两端各 3 档，**12/12 通过**。

### 8C.5 教训：用户的“太小”是在跟**别的应用**比

我第一遍只看“值对不对”（值是 1.0、没算错），却没问“跟谁比显得小”。
用户拿的是**同屏其它应用**这个参照物——而它们是按系统 1.25 渲染的。
这正是桌面截图的用处：单看截图只能看出“变了”，**同屏对比才能看出“不对”**。

## 8D. “不只是字体”——**默认启动**那条从未被测试的路径

用户第三句：“**不只是字体**”。然后又说：“你这个图没有问题，但我实际启动不对”。

这一句直接指出了我方法论上的根本错误：

> 我所有验证都写着 `--st-backend wayland --st-width 800 --st-height 500 --st-fill-work-area off`。
> **而用户是直接 `./gallery`。** 那是两条完全不同的代码路径。

### 8D.1 缺陷一：默认选中 X11（而 Xwayland 报的屏幕是假的）

`probe_backend()` 只看“libX11.so.6 在不在库” —— 那在 Wayland 桌面上**永远为真**
（都装了 Xwayland 兼容层）。于是默认总是选 x11，wayland 后端永远走不到。

而 Xwayland `-rootless` 报的屏幕是**虚拟画布**，实测：

```
真实: 1920×1080 @1.25     X11 报: 3072×1728  (膨胀 1.6 倍)
DisplayWidthMM 也被同比膨胀: 真实 508×285 → 报 812×457
=> 像素与毫米同比膨胀 -> X11 内部 DPI 仍自洽(96) -> 从任何字段都看不出破绽
```

应用信了它 → 按 2938×1664 建窗 → 合成器再把窗口压回暗屏尺寸
→ **整个界面（不只字）缩小到约 65%**。

修法：`probe_backend()` 先判 `is_xwayland_session()`（`DISPLAY` 与
`WAYLAND_DISPLAY` 同时存在），是则优先 wayland。

### 8D.2 缺陷二：窗口永远铺不开（`1280×720` 写死）

即使后端对了，默认启动仍只有 1600×900 物理（占屏 83%），而设计意图是 92%。

实测时序（GNOME 46）——这是本轮最难查的一条，因为**每个单一事实单看都对**：

```
1. toplevel 创建        bounds=0x0      <- 建窗时工作区还不知
2. bounds 到达          1469×832
3. toplevel.configure   0x0
4. toplevel.configure   1280×720       <- 请求值（OPTIONS 默认宽高）
```

`fill_work_area_on_create` 明明要铺 92%（1351×765），但第 1 步 `have_work=false`，
于是只能锁在请求值 1280×720。之后怎么改都无效。

**试过且全部失败的四种写法**（每一条都真实跑过、看 configure 回的什么）：

| 写法 | 结果 |
|---|---|
| `set_size` → `commit_frame()` | 缓冲忙时直接 return，什么都没发 |
| 改 `commit_surface_only()` | 约束发出去了，configure 仍 1280×720 |
| 先 `set_min/max(0,0)` 解除再设 | 仍 1280×720 |
| 只抬 `set_min_size(1351,765)` | 仍 1280×720（只保证不小于，不主动放大）|

**关键对照实验**：`./gallery --st-width 1469 --st-height 832` → configure **就是 1469×832**。
于是结论明确：GNOME **接受建窗时声明的尺寸**，只是**一旦锁成某个值就不再接受扩大**。

正确修法（三处小改，合起来才成立）：

1. 建窗时：要铺开的路径（`fill_work_area_on_create` 且 bounds 未到）**不锁尺寸**；
2. `on_toplevel_configure_bounds`：bounds 到了只置 `pending_work_area_fit_`，**不锁**；
3. `on_toplevel_configure`：**首个 configure 到达后**、`configure_*` 尚未写进逻辑尺寸
   那一瞬，才 `apply_size_constraints(92%)` —— 此时 bounds 已有、且还没锁过。

实测结果：`configure 1351×765` ✓，默认启动物理 **1766×956**（占屏 92%）。

### 8D.3 验证工具：`tools/linux_default_launch_check.py`

核心是**零参数启动**（不加任何 `--st-backend/--st-width/--st-height`），因为那才是用户的路径。
判据里最关键两条：

- **窗口物理尺寸不得超过真实屏幕**（原来最刺眼的错：2938 > 1920）；
- **不得小于屏幕的 60%**（防缩得过小那一侧）。

真实屏幕尺寸从 **GNOME DisplayConfig** 取，**不能用 `xrandr`**：
在 Xwayland 下它报的就是那块被放水 1.6 倍的虚拟画布，
拿它当“真值”会让工具在缺陷态下也判为通过（那就白做了）。

逆向验证（把 `probe_backend` 改回“只问 libX11”）命中 3 条：

```
✗ 后端 = x11，但当前是 Wayland 会话（...会得到缩小约 65% 的界面）
✗ 窗口物理宽 2356 > 真实屏幕 1920（窗口比屏幕还大 —— 合成器会把界面压小）
✗ 窗口物理高 1326 > 真实屏幕 1080
```

### 8D.4 教训：测试参数把缺陷遮得干干净净

这一轮我一共发了三个 commit（§8B、§8C、§8D），后两个都是因为
**我的验证方式与用户的启动方式不同**。

`--st-backend wayland --st-width 800 --st-height 500 --st-fill-work-area off`
这串参数把三个缺陷同时绕开了：

| 参数 | 绕开的缺陷 |
|---|---|
| `--st-backend wayland` | probe_backend 选了 x11（§8D.1） |
| `--st-width 800 --st-height 500` | 默认 1280×720 写死（§8D.2） |
| `--st-fill-work-area off` | 铺开工作区的整条路径（§8D.2） |

以后凡是“启动观感”类问题，**第一个要跑的就是零参数启动**。
这条已固化成 `tools/linux_default_launch_check.py`。

### 8A.6 验证工具：`tools/linux_runtime_dpi_check.py`

判据是**四条等式同时成立**（少一条就说明上面某一处漏了）：

```
metrics.device_scale == 期望缩放
physical_{w,h}       == 逻辑尺寸 × 期望缩放
capture.pixel_size   == physical_{w,h}
PNG 实际尺寸          == physical_{w,h}
```

注入方式按后端各用**最真实**的那条：X11 改写根窗口 `Xft.dpi`（`xrdb -merge`，
正是 GNOME/KDE 改缩放时做的事）；Wayland 走 `org.gnome.Mutter.DisplayConfig.ApplyMonitorsConfig`。
两者都真改系统状态，脚本在 `finally` 里恢复并**如实打印**跑前/跑后的值。

实测结果（X11 四步 + Wayland 三步全部通过）：

```
✓ [x11] start:        scale=2.00 physical=1600x1000 capture=1600x1000 png=1600x1000
✓ [x11] step1-to-1.0: scale=1.00 physical=800x500  ...
✓ [x11] step2-to-2.0: scale=2.00 physical=1600x1000 ...
✓ [x11] step3-to-1.25:scale=1.25 physical=1000x626  ...
✓ [wayland] start:    scale=2.00 physical=1600x1000 ...
✓ [wayland] step1-to-2.0:  scale=2.00 ...
✓ [wayland] step2-to-1.25: scale=1.25 physical=1000x625 ...
```

**两处逆向验证**（证明判据真的会红）：

| 注入的缺陷 | 工具的反应 |
|---|---|
| 不 bind 分数缩放（= 修复前） | `[wayland] step2-to-1.25: device_scale=2.00，期望 1.25（缩放没跟上）` |
| X11 不订阅根窗口属性（= 修复前） | `[x11] step1-to-1.0` 与 `step3-to-1.25` **两条同时变红** |

## 9. 本轮验证结果

| 工具 | 结果 |
|---|---|
| `st build`（gallery + 其他 8 应用） | ✅ 全部通过 |
| `st test` | ✅ **1889 passed / 0 failed**（含 6 条新 CLI 用例 + 2 条无头尺寸用例） |
| `st lint` | ✅ 与基线一致（32 项既有违反，本轮改动**零新增**） |
| `tools/x11_win_check.py --spawn-xwayland` | ✅ 15/15（含**逐像素一致**） |
| `tools/wayland_win_check.py` | ✅ 10/10 |
| `tools/x11_double_buffer_check.py` | ✅ 7/7（修复前：SIGSEGV 无输出） |
| `tools/linux_window_semantics_check.py` | ✅ 全部通过（图标/去装饰/铺开/尺寸/置底/最大化/指针） |
| `tools/linux_clipboard_check.py` | ✅ 双向跨进程一致（中英文 + emoji） |
| `tools/linux_runtime_dpi_check.py` | ✅ **7/7**（X11 4 步 + Wayland 3 步；含 2 处逆向验证） |

9 个应用在 X11 与 Wayland 双后端下逐一启动、截图、度量（亮度 = 截图灰度均值；
`None` = 该应用自己提前退出、没拿到截图，见上方 backlog 条目）：

| 应用 | X11 物理尺寸 | Wayland 物理尺寸 | X11 亮度 | Wayland 亮度 |
|---|---|---|---|---|
| gallery | 2704×1532 | 2560×1440 | 25.1 | 25.8 |
| gbcode | 2704×1532 | 2560×1440 | 251.6 | 251.3 |
| louyue | 2704×1532 | 2360×1520 | 117.7 | 141.6 |
| caiyun | 2704×1532 | 2560×1440 | 220.6 | 218.1 |
| jianmu | 2704×1532 | 2560×1440 | （见 backlog） | （见 backlog） |
| xiangqi | **1120×1440** | **1120×1440** | 244.3 | 244.3 |
| cefu | 2704×1532 | 2704×1532 | 247.3 | 247.3 |
| gedou | **2360×1360** | **2360×1360** | 20.8 | 20.8 |
| xiaobai | 2704×1532 | 2560×1440 | 236.0 | 236.0 |

读法：

- **加粗三行是本轮修复的直接证据**：相期与格斗都是 `fill_work_area=false` 的固定尺寸应用，
  修复前 Wayland 侧会被撑成 `2938×1664`（整个工作区），与 X11 完全不同；
  现在两列逐字相同，且亮度也相同——说明**同一份画面**。
- 其余应用（`fill_work_area=true`）两列尺寸略有差异属设计行为：两个后端拿到工作区的
  **时点**不同（X11 随时可问；Wayland 只能等 `configure_bounds`），但都收敛到工作区 92%。
- `gedou` 亮度 20.8 是深色游戏场景的正常值（不是“黑屏”——黑屏是 7 附近）。

## 10. 窗口尺寸语义：三后端对齐后的口径

修完之后，"同一个请求尺寸"在三个后端的含义终于一致：

| 应用 | 声明 | headless | x11 | wayland |
|---|---|---|---|---|
| 相期 | `fill_work_area=false`，560×720 | 560×720 | 1120×1440（2×） | 1120×1440（2×） |
| 格斗 | `fill_work_area=false`，1180×680 | 1180×680 | 2360×1360（2×） | 2360×1360（2×） |
| gallery | `fill_work_area=true`（默认） | 请求值 | 工作区 92% | 工作区 92% |

**前两条是本轮的关键修复**：修复前 wayland 列分别是 `2938×1664`（整工作区）与
`2938×1664`——与 x11 完全不同，而日志里没有任何告警。

第三条两列数字可以不同，因为两个后端拿到工作区的**时点**不同（X11 可从服务端随时问；
Wayland 只能等 `configure_bounds`），最终都会收敛到工作区 92%，这是设计而非缺陷。

## 11. 环境备忘（补充第一轮 §9）

本轮实测中额外踩到的两个坑：

1. **`gnome-screenshot` 在本机不可用**：GNOME Shell 的 D-Bus 截图接口对非交互 shell
   返回 `AccessDenied: Screenshot is not allowed`，回退 X11 路径又因
   `gdk_pixbuf_get_from_surface: width > 0` 失败。直接 `XGetImage(root)` 在 Xwayland
   下同样被拒（`BadMatch`：root 不保留内容）。
   → **桌面全屏截图这条判据在本机拿不到**；能用的是
   「应用窗口级像素（`XGetImage` on window，`x11_win_check.py` 用的就是它）」+
   「控制通道 capture」+「`_NET_*` 属性」三条组合。这三条已足以判定
   "像素到了窗口"（逐像素一致）与"窗口语义正确"，缺的只是"合成器有没有把它摆在最上层"。
2. **锁屏会伪装成"测过了"**：`loginctl unlock-session` 之后才是真桌面。
   锁屏时截图/取像素会拿到锁屏壁纸（第一轮 §9 已记，本轮再次验证）。
