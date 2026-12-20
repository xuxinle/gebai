#pragma once

/// `ThreeView`：把**一份 three.js 场景**渲进界面的一块区域，并支持鼠标交互。
///
/// ## 它与 `SceneView` 的分工
///
/// | | `SceneView` | `ThreeView`（本文件） |
/// |---|---|---|
/// | 内容 | 一个内置形状或一个外部网格 | 任意 three.js 脚本（多物体/程序化几何/层级） |
/// | 相机 | 固定 | 可轨道旋转 / 推拉 / 平移（用户操作） |
/// | 交互 | 无 | 悬浮高亮、点击选中、拖拽旋转、滚轮缩放、右键平移 |
/// | 拾取 | 无 | 屏幕点 → 世界射线 → 与真实三角形求交 |
///
/// 两者并存而不是二合一：`SceneView` 的用途是"界面里放个转着的模型当装饰"，
/// 它不该背相机状态机与拾取；本组件是"把三维当编辑器视口用"。
///
/// ## 相机怎样被操作（Orbit 模型）
///
/// 相机由三个量描述——**目标点**、**距离**、**两个角度（偏航/俯仰）**。
/// 这样做的理由：直接改 `eye` 会积累数值漂移（拖一千次后距离会缓慢变化），
/// 而球坐标天然把"绕目标转"和"靠近/远离"分开，且俯仰可以夹住
/// （否则会翻过头变成倒置视角——那种状态用户无法自行恢复）。
///
/// | 操作 | 行为 |
/// |---|---|
/// | 左键拖拽 | 绕目标点旋转（偏航 × 俯仰，俯仰夹在 ±89°） |
/// | 滚轮 | 推拉距离（按 1.12 的等比缩放，并对数域夹取，避免"越缩越快"） |
/// | 右键/中键拖拽 | 平移目标点（沿相机的右/上方向，位移按当前距离缩放） |
/// | 双击 | 回到初始视角 |
///
/// ## 拾取为什么用 CPU 射线而不是 ID 缓冲
///
/// ID 缓冲要额外一张渲染目标 + 一次回读，而回读在 GPU 腿上是**最贵的单项**
/// （本仓实测 1080p 回读 100ms 量级）。而三维视口的物体数通常是几十个，
/// 一次 CPU 宽相（世界 AABB）+ 窄相（三角形）在微秒级。
/// 更重要的是：CPU 路径**与后端无关**，软件腿与 GPU 腿的拾取结果必然一致
/// （ID 缓冲则要在两条腿各实现一遍，那正是"降级就不是降级"的来源）。

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "st/math/collision.hpp"
#include "st/math/matrix.hpp"
#include "st/raster/mesh_ops.hpp"
#include "st/raster/scene3d.hpp"
#include "st/raster/three_runtime.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 一次命中的结果（拾取）。
struct ThreeHit {
  /// 命中的物体名（three.js 里的 `mesh.name`；空串表示未命名）。
  std::string name{};
  /// 命中点（世界坐标）。
  math::Vec3 point{};
  /// 命中面法线（世界坐标，**朝射线来向**）。
  math::Vec3 normal{};
  /// 沿射线的距离。
  float distance{0.0f};
};

/// 相机状态（球坐标 + 目标点）。
///
/// 单独成结构是为了让"保存/恢复视角""脚本里设视角"都是纯数据操作。
struct OrbitCameraState {
  math::Vec3 target{0.0f, 0.4f, 0.0f};
  float distance{4.5f};
  /// 偏航（弧度，绕世界 Y 轴；0 = 相机在 +Z 侧）。
  float yaw{0.0f};
  /// 俯仰（弧度，正 = 从上方看）。
  float pitch{0.28f};
  float fov_y_degrees{42.0f};
  float near_z{0.05f};
  float far_z{100.0f};

  /// 由球坐标算出实际相机（`raster::Camera`）。
  [[nodiscard]] auto to_camera() const noexcept -> raster::Camera;

  /// 夹取到合法范围（俯仰 ±89°、距离 > near、fov 1..179）。
  ///
  /// 为什么必须有：俯仰越过 ±90° 会让 `up` 与视线共线，look_at 退化，
  /// 画面会瞬间翻转——而用户拖到那里之后**无法自己拖回来**（方向感全失）。
  void clamp() noexcept;
};

class ThreeView : public Element {
 public:
  ThreeView();
  ~ThreeView() override;
  ThreeView(const ThreeView&) = delete;
  auto operator=(const ThreeView&) -> ThreeView& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ThreeView"; }

  // ── 内容 ──

  /// 装载一份 three.js 脚本（重新求值整个场景，相机保持用户当前视角）。
  ///
  /// 失败时**不清空**已有的场景（否则改坏一行脚本会让画面消失，
  /// 而用户以为程序坏了）；错误留给 `last_error()`，界面角标会显示它。
  auto load_script(std::string_view script, std::string_view source_name = "<inline>") -> bool;

  /// 按**来源名称的扩展名**装载脚本：`.py` 走 bpy，其余当 three.js。
  ///
  /// ## 为何由视图自己分派
  ///
  /// 两种脚本产出**同一个 `raster::ThreeScene`**（见 `bpy_runtime.hpp` 的图），
  /// 所以下游（相机/拾取/高亮/动画/两条渲染腿）完全同源——差别只在“谁把
  /// 脚本变成场景”。把这个分派放在调用方意味着每个用户（预览器/裁云/探针）
  /// 都要各写一遍扩展名判断与错误归因，而那正是最容易写成“只认 js”的地方。
  ///
  /// 返回值的语义与 `load_script` 完全一致（失败不清空、错误给 `last_error`）。
  auto load_script_file_kind(std::string_view script, std::string_view source_name) -> bool;

  /// 装载**混合场景**：`bpy_script` 只供几何（每个带 mesh 的物体成为
  /// `THREE.__assets.<物体名>`），`three_script` 决定最终场景（相机/灯光/物体）。
  ///
  /// 任一为空则退化为只跑另一方（与 `SceneSpec` 的叠加语义一致）。
  /// 这就是“bpy 建模 + three.js 组装”在**实时预览**里的入口：改任一份脚本，
  /// 下一帧就是新场景，不必先导出资产 JSON 再内联进脚本。
  auto load_mixed(std::string_view bpy_script, std::string_view three_script,
                  std::string_view source_name) -> bool;

  /// 本框架能装载哪些脚本扩展名（供 UI 列举/提示；不含点号）。
  static constexpr std::string_view kScriptExtensions[] = {"js", "py"};

  /// 最近一次装载是否成功的原因（成功时为空）。
  [[nodiscard]] auto last_error() const -> const std::string& { return load_error_; }
  /// 当前场景的物体数。
  [[nodiscard]] auto object_count() const noexcept -> std::size_t { return scene_.objects.size(); }
  /// 已装载的场景（只读；调用方可据此算包围盒、做自己的分析）。
  [[nodiscard]] auto scene() const noexcept -> const raster::ThreeScene& { return scene_; }

  // ── 相机 ──

  [[nodiscard]] auto camera_state() const noexcept -> const OrbitCameraState& { return orbit_; }
  void set_camera_state(const OrbitCameraState& state);
  /// 把相机**框到当前场景的包围盒**（改脚本后调用最方便）。
  ///
  /// 留空（`1.0`）时给 30% 余量；`margin` 是相对包围球半径的倍数。
  void frame_scene(float margin = 1.0f);
  /// 回到上次 `frame_scene`/`set_camera_state` 记下的视角。
  void reset_view();

  // ── 外观 ──

  void set_background(math::Color color) noexcept { background_ = color; }
  /// 悬浮高亮与选中描边用的颜色（默认取主题 accent，这里可覆盖）。
  void set_highlight_color(math::Color color) noexcept { highlight_override_ = color; }
  /// 是否显示左上角的状态角标（物体数/后端/装载错误）。默认开。
  void set_show_hud(bool enabled) noexcept { show_hud_ = enabled; }

  /// 渲染分辨率缩放（相对逻辑尺寸 × DPI）。
  ///
  /// ## 为何需要（实测卡顿的根因）
  ///
  /// 软件光栅器是**逐像素**算的。实测视口逻辑尺寸 2355×1246、DPI 1.5，
  /// 于是渲染缓冲是 **3533×1921 = 680 万像素**——拖拽旋转时每帧都要全算，
  /// 拖动与滚轮明显发卡。
  ///
  /// 而这是张**知识图谱**：主体是文字（文字由二维叠层画，不受此影响），
  /// 三维层只剩几根连线。用半分辨率渲染再放大，连线略软但换到跟手的流畅度，
  /// 在这里是合算的。
  ///
  /// 取值建议：0.4~0.7。
  /// - `1.0`（默认）= 原行为（原生像素）；
  /// - 低于 1 时先在低分辨率渲到中间缓冲、再放大到目标矩形（软件缩放）。
  ///
  /// 不接受 <=0（会除零），内部夹到 [0.2, 2.0]。
  void set_render_scale(float scale) noexcept {
    const float clamped = scale < 0.2F ? 0.2F : (scale > 2.0F ? 2.0F : scale);
    if (render_scale_ == clamped) return;
    render_scale_ = clamped;
    // 尺寸变了 → 下一帧重建缓冲（尺寸比较会自然触发）
    mark_dirty();
  }
  [[nodiscard]] auto render_scale() const noexcept -> float { return render_scale_; }

  /// 角标里一段文字的位置：**背景框矩形 + 文本行盒顶边**。
  ///
  /// 公开出来是为了让“文字落在框里”成为可断言的事实，而不是靠看截图判断。
  /// 曾经这里写过 `origin.y = 框顶 + padding + shaped_ascent(...)`，而
  /// `TextPort::draw` 的 `origin.y` 本意就是**行盒顶边**（它内部会再 `+ ascent` 落基线）——
  /// 于是补偿做了两遍，字迹整体比框低约一个行高（实测 19.3px），溢出框外。
  struct HudChip {
    math::Rect box{};        ///< 背景压条
    math::Point text_origin; ///< 传给 `TextPort::draw` 的 `origin`（y = 行盒顶边）
  };
  /// 算一个角标 chip 的几何。`bottom_aligned`：从 `anchor_y` 向上排（底部标签用）。
  [[nodiscard]] static auto hud_chip(float left, float anchor_y, float line_height,
                                     float content_width, float padding, float max_width,
                                     bool bottom_aligned = false) -> HudChip;

  /// 三维后端偏好（`""` = 自动选；`"software"` / `"gpu"` 强制）。
  ///
  /// ## 历史结论已反实（2026-11-08 实测）
  ///
  /// 这里曾写着“GPU 腿在交互式视口里合成失效，只剩背景色”——那是**已过时的观测**，
  /// 大概是零拷贝合成（`composite_native_texture`）修好之前记的。
  ///
  /// 现测数据（册府知识图谱，3533×1870 全分辨率，每次旋转）：
  ///
  /// | 三维腿 | 主画布 | 耗时 |
  /// |---|---|---|
  /// | **GPU** | GPU | **5ms** |
  /// | 软件 | GPU | 285ms |
  /// | 软件 | 软件 | 392ms |
  ///
  /// 差 57 倍。原因很具体：GPU 腿把三维纹理零拷贝合成到 GPU 主画布（全程不过 CPU），
  /// 软件腿要逐像素光栅化 680 万像素。
  ///
  /// 教训：**头文件里的“实测结论”也会过期**。照抄旧结论而不验证，
  /// 代价是“明明有快 57 倍的路径却一直在用慢的”。
  void set_backend(std::string_view backend) {
    backend_pref_ = std::string(backend);
    backend_.reset();   // 下一帧按新偏好重建
    mark_dirty();
  }
  [[nodiscard]] auto backend_preference() const -> const std::string& { return backend_pref_; }

  // ── 交互开关（默认全开）──

  /// 是否按时间推进物体自转/振荡（默认 true）。
  ///
  /// 关掉用于“定格看一个姿态”：此时画面不再随时间变，截图可复现。
  void set_animation_enabled(bool enabled) noexcept;
  [[nodiscard]] auto animation_enabled() const noexcept -> bool { return animation_enabled_; }

  /// 主动推进动画时钟并登记损坏区（**宿主每帧调一次**）。
  ///
  /// ## 为何必须由宿主调，而不能在 `paint_content` 里做
  ///
  /// 这是本会话耗时最久的缺陷。`UiRoot` 绘制前会做**视口剔除**：
  /// 与当前裁剪区无交集的元素整块不画。而局部重绘时裁剪区只含损坏区。
  /// 于是形成死锁：
  ///
  ///   视口没被登记损坏 → 被剔除 → `paint_content` 不执行
  ///   → 里面的 `request_animation` / `record_damage` 永不执行
  ///   → 下一帧依旧没 damage → 依旧被剔除
  ///
  /// 症状极具欺骗性：物体数、网格（51.8 万顶点）、矩阵、后端全部正常，
  /// `three_check` 渲染同一份场景也正常，**只有屏幕上什么都没有**。
  ///
  /// 所以损坏登记必须发生在**绘制之外**——由宿主在主循环里每帧调一次。
  /// 返回 true 表示本帧有变化（调用方可据此重绘）。
  auto tick_animation() -> bool;

  /// 把一份已求值的场景装进来（`load_script` 与 bpy 通路的共用下半段）。
  ///
  /// 抽出来是为了让两条表达层（three.js / bpy）**共享同一套接手逻辑**：
  /// 失败不清空、拾取缓存重建、换场景才重新取景。两条路各写一遍的话，
  /// 必然有一边会漏一项（而且漏了不报错，只表现为“bpy 场景镜头不对”）。
  auto adopt_scene(Result<raster::ThreeScene> loaded, std::string_view source_name)
      -> bool;

  void set_orbit_enabled(bool enabled) noexcept { orbit_enabled_ = enabled; }
  void set_zoom_enabled(bool enabled) noexcept { zoom_enabled_ = enabled; }
  void set_pan_enabled(bool enabled) noexcept { pan_enabled_ = enabled; }
  void set_pick_enabled(bool enabled) noexcept { pick_enabled_ = enabled; }

  /// 自然高度（未给定具体尺寸时用它；默认 320）。
  ///
  /// 为何需要：三维视口没有“内容高度”可推（几何在大地上无限铺）。
  /// 而在纵向布局里**不能**吃满 `available_height`——那会把同级的状栏挤成 0 高。
  void set_preferred_height(float height) noexcept {
    preferred_height_ = height > 0.0f ? height : 1.0f;
  }

  /// 是否**吃满可用高度**（默认 false）。
  ///
  /// 典型用法：视口是页面主体（本示例就是）时应吃满剩余空间；
  /// 而“界面里放个预览小窗”则不该（会把同级元素挤掉）。
  void set_fill_height(bool enabled) noexcept { fill_height_ = enabled; }

  // ── 观察结果 ──

  /// 当前悬浮命中的物体（无则空）。
  [[nodiscard]] auto hovered() const noexcept -> const std::optional<ThreeHit>& { return hovered_; }
  /// 当前选中的物体（无则空）。
  [[nodiscard]] auto selected() const noexcept -> const std::optional<ThreeHit>& { return selected_; }
  /// 拾取事件计数器（**用于测试与诊断**：证明"确实发生了拾取"而不是"没画高亮"）。
  [[nodiscard]] auto hover_events() const noexcept -> std::uint64_t { return hover_events_; }
  [[nodiscard]] auto click_events() const noexcept -> std::uint64_t { return click_events_; }

  /// 屏幕坐标（**组件内的逻辑像素**）→ 世界射线。
  ///
  /// 公开它是因为"从屏幕点算射线"是视口的公共语义：调用方（脚本、测试、
  /// 将来的拖拽放置）都会需要它，而它依赖相机与视口尺寸两个私有状态。
  [[nodiscard]] auto ray_from_point(math::Point local) const noexcept -> math::Ray;

  /// 把一个**世界坐标**投到屏幕（本元素的局部坐标）。
  ///
  /// ## 为何必须有这个接口（一条代价四轮的教训）
  ///
  /// 我曾在另一层（`LabelOverlay`）手写了一遍轨道相机的投影公式摆文字。
  /// 公式本身对（同样的球坐标 → 视图 → 透视除法），但它是**另一套计算**：
  /// 参数靠人工同步、精度不同、更新时机也不同。表现就是转过镜头后
  /// 文字与几何开始错位，越转越多；而且靠屏幕距离猜出来的“淡出”
  /// 完全不是三维意义上的远。
  ///
  /// 正确的做法：让视口自己回答“这个三维点现在在屏幕哪里”。
  /// 它是唯一知道真实相机与视口尺寸的地方，投影只算一遍。
  struct ScreenPoint {
    math::Point point{};  ///< 局部坐标（与 `bounds()` 同一坐标系）
    float depth{0.0f};    ///< 相机空间深度（越大越远）
    bool visible{false};  ///< false = 在近平面后 / 视锥外，不该画
  };
  [[nodiscard]] auto project_to_screen(math::Vec3 world) const noexcept -> ScreenPoint;

  /// 视口内容区在**本控件坐标系**里的左上角（叠层对齐用）。
  [[nodiscard]] auto content_origin() const noexcept -> math::Point {
    const math::Rect box = bounds().inset(style_.padding);
    return math::Point{box.x, box.y};
  }

  // ── Element ──

  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  [[nodiscard]] auto cursor_at(math::Point point) const noexcept -> MouseCursor override;

  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 只读观测面（`objects`/`backend`/`picked`/`error`/计数等）。
  ///
  /// ⚠ 必须单独声明：控制通道的属性快照只遍历 `property_names()` +
  /// 本方法，写在 `get_property` 里而没列进来就**永远不会被导出**。
  [[nodiscard]] auto readonly_property_names() const
      -> std::vector<std::string_view> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

 private:
  /// 做一次拾取（`point` 是组件内逻辑坐标）。
  [[nodiscard]] auto pick(math::Point point) const -> std::optional<ThreeHit>;
  /// 当前高亮色（覆盖值优先，否则取主题 accent）。
  [[nodiscard]] auto highlight_color(const RenderContext& context) const noexcept -> math::Color;
  /// 把场景画进 `box`（`paint_content` 与自检共用）。
  void render_into(const RenderContext& context, raster::Surface& canvas, math::Rect box) const;

  raster::ThreeScene scene_{};
  /// 每个物体一份可拾取对象（世界 AABB 预算好，避免每次点击重算）。
  ///
  /// `bounds` 得在**装载时**算：它依赖网格与 world 矩阵，两者装载后都不变。
  /// 每次点击重算就是"点一下遍历几万个顶点"——实测在 2 万三角形的场景上有 3ms 级抖动。
  struct PickCache {
    std::string name{};
    raster::Bounds world_bounds{};
    std::size_t index{0};
  };
  std::vector<PickCache> pick_cache_{};

  OrbitCameraState orbit_{};
  OrbitCameraState home_{};
  bool has_home_{false};
  /// 装载发生在拿到真实尺寸之前：第一次 `arrange` 后要补算一次取景。
  ///
  /// 为何必须有它：`frame_scene()` 的横向约束读 `bounds_` 的宽高比，而创建期它还是 0。
  /// 缺这一步的症状是“物体只占画面底部一小块”，而物体数/网格/帧数全部正常。
  bool frame_pending_{false};

  math::Color background_{0x0E, 0x12, 0x1A, 0xFF};
  std::optional<math::Color> highlight_override_{};
  bool show_hud_{true};
  /// 渲染分辨率缩放（见 `set_render_scale`）。
  float render_scale_{1.0F};
  float preferred_height_{320.0f};
  bool fill_height_{false};

  bool orbit_enabled_{true};
  bool zoom_enabled_{true};
  bool pan_enabled_{true};
  bool pick_enabled_{true};
  bool animation_enabled_{true};
  /// 动画时钟（秒）。由 `paint_content` 用 `RenderContext::time_seconds` 推进；
  /// 渲染与测试都不依赖墙钟，因此可复现。
  mutable double animation_time_{0.0};
  mutable double last_frame_time_{-1.0};
  /// `render_into` 真正执行的次数（诊断用）。
  ///
  /// 存在的理由：动画失效有两种截然不同的原因——“没画”（帧被跳过）与
  /// “画了但时间没走”。没有这个计数就只能靠猜。
  mutable std::uint64_t paint_frames_{0};
  /// 三维后端重建次数（诊断用）：若每帧都在重建，画面会永远停在初始时刻。
  mutable std::uint64_t backend_rebuilds_{0};
  /// 三维后端偏好（`""` = 自动选；`"software"` / `"gpu"` 强制）。
  ///
  /// ## 默认给空串（跟框架实测选腿），但调用方通常应显式写 `"gpu"`
  ///
  /// 实测（见 `set_backend` 的表格）：GPU 腿比软件腿快 **57 倍**。
  /// 早前这里注释过“默认 software 以免 GPU 合成失效”——那个观测已过时。
  std::string backend_pref_{};

  std::optional<ThreeHit> hovered_{};
  std::optional<ThreeHit> selected_{};
  std::uint64_t hover_events_{0};
  std::uint64_t click_events_{0};

  std::string load_error_{};
  std::string source_name_{};

  // 拖拽状态（不是"按了哪个键"，而是"这次拖拽在干什么"）
  enum class DragMode : std::uint8_t { None, Orbit, Pan };
  DragMode drag_mode_{DragMode::None};
  math::Point drag_last_{};
  /// 按下时的位置与是否已移动超过阈值（用于区分"点击"与"拖拽"）。
  math::Point press_origin_{};
  bool press_moved_{false};

  /// 三维场景实例（按需创建；尺寸变化时重建）。
  mutable std::unique_ptr<raster::Scene3D> backend_{};
  /// 上一帧尺寸（物理像素），用于判断是否需要重建后端。
  mutable int backend_width_{0};
  mutable int backend_height_{0};
};

}  // namespace st::ui

// ── 本组件**不进声明式注册表** ─────────────────────────────────────────
//
// 它是三维族：构造本身不报错，但声明式创建（`dsl::make_element`）在无头环境
// 没有意义，而且 gallery 对账要求"注册了就得上卡或写豁免"。它由 C++ 直接
// `new` 并挂树，不走 `make_element`。
//
// 需要它参与声明式创建时：加 `ST_UI_COMPONENT` + `.cpp` 里 `ST_UI_COMPONENT_IMPL`，
// 并在 `gallery_exhibits.hpp` 补一张卡（或写一条豁免理由）。
