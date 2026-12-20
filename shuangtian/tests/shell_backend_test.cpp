/// 窗口/绘制面尺寸的不变量。
///
/// 起因是一个**真实缺陷**：GPU 呈现器把画布纹理送上屏时，若"画布尺寸"与"窗口客户区"
/// 不一致，DXGI 会**静默缩放**（不报错）——表现是整屏发糊。
/// 两条触发路径都存在过：
/// ① 启动时窗口按"请求的 scale"建、缓冲按"窗口实际 DPI"建（两者可能不同）；
/// ② 运行时改 DPI 只重建了缓冲、没同步窗口尺寸。
///
/// 因此这里钉住**不变量**：`物理尺寸 == 逻辑尺寸 × device_scale`，且改 DPI 时逻辑尺寸不变。
/// 窗口那一半需要真实窗口（在 `--st-backend=win32` 下才能测），但这条不变量对
/// 离屏后端同样成立——而它正是被破坏的那条。

#include "st/test/test.hpp"

#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

#include "st/shell/shell.hpp"
#include "st/ui/core/window_control.hpp"

namespace {

using st::shell::Backend;
using st::shell::WindowOptions;

[[nodiscard]] auto make_headless() -> std::unique_ptr<Backend> {
  auto backend = st::shell::create_backend("headless");
  return backend.has_value() ? std::move(*backend) : nullptr;
}

}  // namespace

ST_TEST(backend_surface_size_always_matches_logical_times_scale) {
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;

  for (const float scale : {1.0f, 1.5f, 2.0f, 1.25f}) {
    for (const auto& [logical_w, logical_h] : {std::pair{1280, 800}, std::pair{640, 480}}) {
      WindowOptions options;
      options.width = logical_w;
      options.height = logical_h;
      options.scale = scale;
      // 本用例只关心尺寸不变量：显式 software，避免 `auto` 每次都跑微基准
      // （那会让这个用例从毫秒级变成 7 秒级——测试的耗时也是要维护的成本）
      options.renderer = "software";
      if (auto status = backend->create_window(options); !status) continue;

      st::raster::Surface& surface = backend->framebuffer();
        const int expected_w = static_cast<int>(std::lround(static_cast<float>(logical_w) * scale));
  const int expected_h = static_cast<int>(std::lround(static_cast<float>(logical_h) * scale));
      // 这条断言就是"不缩放"的前提：物理截图尺寸必须等于渲染尺寸
      ST_CHECK_EQ(surface.physical_width(), expected_w);
      ST_CHECK_EQ(surface.physical_height(), expected_h);
      // 逻辑尺寸必须原样保留（UI 布局用的是它）
      ST_CHECK_EQ(backend->logical_size().width, static_cast<float>(logical_w));
      ST_CHECK_EQ(backend->logical_size().height, static_cast<float>(logical_h));
    }
  }
}

ST_TEST(backend_dpi_change_keeps_logical_size_and_rescales_physical) {
  // ── `apply_system_scale`：**系统缩放**语义（逻辑视口不变、物理变大）──
  //
  // 2026-11-29 对齐 Win32 时把两个入口拆开（`shell.hpp` 里那张表）：
  //   `set_device_scale`   = 页内缩放（物理不变、视野变小）
  //   `apply_system_scale` = 系统缩放（逻辑不变、物理变大）
  // 本用例测后者（旧用例名与新断言内容不符，但这正是它的真实职责）。
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;

  WindowOptions options;
  options.width = 1280;
  options.height = 800;
  options.scale = 1.0f;
  options.renderer = "software";
  if (auto status = backend->create_window(options); !status) return;

  // 逐档改：**逻辑尺寸不变、物理尺寸按比例变**。
  // 早先的缺陷正是"只改了其中一半"——窗口那侧没动，于是两者的比例关系被破坏。
  for (const float scale : {1.5f, 2.0f, 1.0f, 1.25f}) {
    if (auto status = backend->apply_system_scale(scale); !status) {
      ST_CHECK(false);   // 改 DPI 不该失败（除非参数非法，而这里都是合法值）
      continue;
    }
    ST_CHECK_EQ(backend->device_scale(), scale);
    ST_CHECK_EQ(backend->logical_size().width, 1280.0f);
    ST_CHECK_EQ(backend->logical_size().height, 800.0f);
    const int expected_w = static_cast<int>(std::lround(1280.0 * static_cast<double>(scale)));
    const int expected_h = static_cast<int>(std::lround(800.0 * static_cast<double>(scale)));
    ST_CHECK_EQ(backend->framebuffer().physical_width(), expected_w);
    ST_CHECK_EQ(backend->framebuffer().physical_height(), expected_h);
  }
}

ST_TEST(backend_page_zoom_keeps_physical_size_and_shrinks_viewport) {
  // ── `set_device_scale`：**页内缩放**语义（物理不变、逻辑视口反比变小）──
  //
  // 这是 Win32 那条路径的契约（`platform_win32.cpp::set_device_scale` 的注释里
  // 写着“页面缩放不改窗口尺寸”）。无头必须同口径：它是所有 e2e/视觉用例的基准，
  // 两头不一致会让“切档后内容铺满”这类判据在两个后端得出相反结论。
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;

  WindowOptions options;
  options.width = 1280;
  options.height = 800;
  options.scale = 1.0f;
  options.renderer = "software";
  if (auto status = backend->create_window(options); !status) return;
  const int base_w = backend->framebuffer().physical_width();
  const int base_h = backend->framebuffer().physical_height();
  ST_CHECK_EQ(base_w, 1280);
  ST_CHECK_EQ(base_h, 800);

  for (const float scale : {1.25f, 2.0f, 1.5f, 1.0f}) {
    if (auto status = backend->set_device_scale(scale); !status) {
      ST_CHECK(false);
      continue;
    }
    ST_CHECK_EQ(backend->device_scale(), scale);
    // ① 物理尺寸**一点都没变**（不动窗口、不重分配）
    ST_CHECK_EQ(backend->framebuffer().physical_width(), base_w);
    ST_CHECK_EQ(backend->framebuffer().physical_height(), base_h);
    // ② 逻辑视口 = 物理 / scale（放大一档 → 视野变小）
    ST_CHECK(std::abs(backend->logical_size().width - static_cast<float>(base_w) / scale) < 0.01f);
    ST_CHECK(std::abs(backend->logical_size().height - static_cast<float>(base_h) / scale) < 0.01f);
  }
}

ST_TEST(backend_rejects_invalid_scale) {
  auto backend = make_headless();
  if (backend == nullptr) return;
  WindowOptions options;
  options.width = 320;
  options.height = 240;
  if (auto status = backend->create_window(options); !status) return;
  ST_CHECK(!backend->set_device_scale(0.0f).has_value());
  ST_CHECK(!backend->set_device_scale(-1.0f).has_value());
}

ST_TEST(backend_reports_renderer_honestly) {
  // 渲染器必须可查：`auto` 是按实测选的，用户有权知道这一帧谁画的。
  // （窗口后端曾完全忽略 `renderer` 选项——真实桌面下永远走软件。）
  for (const char* requested : {"software", "auto"}) {
    WindowOptions options;
    options.width = 320;
    options.height = 240;
    options.renderer = requested;
    auto backend = st::shell::create_backend("headless");
    if (!backend.has_value()) continue;
    if (auto status = (*backend)->create_window(options); !status) continue;
    const std::string_view name = (*backend)->renderer_name();
    ST_CHECK(!name.empty());
    if (std::string_view(requested) == "software") {
      ST_CHECK_EQ(std::string(name), std::string("software"));
    }
    // 选择理由不该是空的——不知道"为什么选它"就没法排查性能问题
    ST_CHECK(!(*backend)->renderer_note().empty());
  }
}

ST_TEST(headless_defaults_to_software_renderer) {
  // **无头不该为 GPU 探测付代价**（2026-10-14）。
  //
  // 起因（实测）：缺省路径在无头模式下**照样探测 GPU**——建 probe D3D11 设备 +
  // 一块全尺寸 GPU 画布。无头（CI / 截图 / 自动化）根本不需要 GPU，却付出
  // RTX 驱动进程内常驻 ~53MB / ~55 线程 / ~4.6GB 虚拟地址，且全部付在
  // "任何像素产生之前"。
  //
  // 本用例钉住的是「**缺省路径不得探测**」这个事实：**不传 renderer**（空串）时
  // 必须直接给软件光栅器。反向验证：把 `HeadlessBackend::create_window` 里的
  // `options.renderer.empty()` 分叉去掉（改回直传），本用例变红。
  //
  // ⚠ **空串与 `auto` 必须分开测**（2026-10-14 修）：
  // 本用例原先写成 `for (const char* requested : {"", "auto"})`，
  // 于是把“显式传了 `--st-renderer auto`”也按“缺省”对待。那与代码注释、note 文案
  // 三方矛盾（注释/文案都承诺“显式 auto 照旧探测”），而且真出了事故：
  // `--st-renderer auto` 的无头 GPU 基准**静默跑在软件路径上**（1.44 ms → 11.49 ms），
  // 差点被当成 8.8 倍性能回归。
  //
  // 所以这里拆成两条断言：缺省 → software（不探测）；显式 `auto` → 走探测分支
  // （**不断言探测结果**：无 GPU 的机器与有 RTX 的机器都合法，那是另一条契约）。
  {
    WindowOptions options;
    options.width = 320;
    options.height = 240;
    options.renderer.clear();  // 空串 = 未指定
    if (auto backend = st::shell::create_backend("headless"); backend.has_value()) {
      if (auto status = (*backend)->create_window(options); status) {
        ST_CHECK_EQ(std::string((*backend)->renderer_name()), std::string("software"));
        // 理由要**如实**说是“缺省”，不是“实测选的”（两者混为一谈会让排查的人去翻微基准）。
        ST_CHECK((*backend)->renderer_note().find("缺省") != std::string::npos);
      }
    }
  }
  // 显式 `auto` 必须走**探测**分支（而不是被当成缺省改写成 software）。
  //
  // 不假设探测结果（无 GPU 机器选软件、有 RTX 的选 GPU 都合法）：只断言**理由**不是
  // “缺省”——这是机器无关的，也是旧 bug 的直接体征（旧代码下它会被写成
  // “无头缺省软件光栅器…”）。反向验证：把 backend.cpp 的判据改回
  // `empty() || == "auto"`，本断言立刻变红。
  {
    WindowOptions options;
    options.width = 320;
    options.height = 240;
    options.renderer = "auto";
    if (auto backend = st::shell::create_backend("headless"); backend.has_value()) {
      if (auto status = (*backend)->create_window(options); status) {
        ST_CHECK((*backend)->renderer_note().find("缺省") == std::string::npos);
      }
    }
  }
  // 显式 `gpu` 仍会被尊重（无 GPU 时如实回退软件，但**理由**要说清是回退，
  // 而不是"缺省就是这么定的"）——两条理由不能混为一谈。
  WindowOptions explicit_gpu;
  explicit_gpu.width = 320;
  explicit_gpu.height = 240;
  explicit_gpu.renderer = "gpu";
  if (auto backend = st::shell::create_backend("headless"); backend.has_value()) {
    if (auto status = (*backend)->create_window(explicit_gpu); status) {
      ST_CHECK(!(*backend)->renderer_note().empty());
    }
  }
}

ST_TEST(backend_headless_clipboard_roundtrip) {
  // headless 后端的剪贴板**读写闭环**（2026-10-12 补齐读侧）：
  // `set_clipboard_text` 一直在存 `clipboard_` 成员，但读侧报 Unsupported——
  // 写进去的东西读不出来，「复制→粘贴」永远不通。闭环是无头与有窗口
  // 行为一致的前提（e2e 的复制粘贴断言全靠它）。
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;

  // 写 → 读：原样读回（含中文与换行——UTF-8 往返不损坏）。
  ST_CHECK(backend->set_clipboard_text("你好 clipboard\n第二行").has_value());
  const auto read = backend->clipboard_text();
  ST_CHECK(read.has_value());
  if (read.has_value()) {
    ST_CHECK_EQ(*read, std::string("你好 clipboard\n第二行"));
  }
  // 覆写 → 读最新（不残留旧值）。
  ST_CHECK(backend->set_clipboard_text("new").has_value());
  const auto second = backend->clipboard_text();
  ST_CHECK(second.has_value());
  if (second.has_value()) ST_CHECK_EQ(*second, std::string("new"));
}

// ————————————————————————————————————————————————————————————————————————————
// 平台后端的**契约面**（2026-10-15，Linux 双后端落地时补）
//
// 为什么这些用例值得写（它们不测像素，只测"会不会撒谎"）：
// 窗口后端的能力是靠**运行时探测**得到的（`dlopen` libX11 / libwayland-client），
// 而"探测到了但用不了"与"压根没探测到"是两件事。若后端在后者上返回一个
// 看似正常的对象，应用会拿到一个**永远不显示任何东西**的窗口——比启动失败难查得多。
// 因此这里钉住三条不变量：
//   ① 工厂在**不支持**时必须如实失败（而不是给个假对象）；
//   ② `name()` 与请求的后端一致（"我明明指定了 x11"不能被静默换成别的）；
//   ③ 无头后端永不声称支持窗口控制（UI 据此如实禁用按钮，而不是画个点不动的装饰）。
// ————————————————————————————————————————————————————————————————————————————

ST_TEST(platform_backends_report_unavailable_honestly) {
  // 在**任意**机器上都成立的断言：不存在"探测到了库、却连窗口都不用建就报成功"这回事。
  // x11/wayland 在无对应显示服务时必须失败；win32 在非 Windows 上必须失败。
  // 反向验证：把 `create_backend` 里的 x11/wayland 分支改回"返回桩对象"，
  // 在无 DISPLAY/WAYLAND_DISPLAY 的环境下本用例变红。
  struct Case {
    const char* backend;
    bool requires_display;
  };
  const Case cases[] = {{"x11", true}, {"wayland", true}, {"win32", false}};
  for (const Case& item : cases) {
    const bool has_x11_display = std::getenv("DISPLAY") != nullptr;
    const bool has_wayland_display = std::getenv("WAYLAND_DISPLAY") != nullptr;
    const bool display_present = std::string_view(item.backend) == "x11" ? has_x11_display
                                 : std::string_view(item.backend) == "wayland" ? has_wayland_display
                                                                              : true;
    auto backend = st::shell::create_backend(item.backend);
    if (item.requires_display && !display_present) {
      // 无显示服务：**必须如实失败**（而不是给一个永远不显示的窗口）
      ST_CHECK(!backend.has_value());
    } else if (backend.has_value()) {
      // 有显示服务（或 win32 in Windows）：名字必须与请求一致——
      // 静默换成别的后端会让"我指定了 x11"变成谜案。
      ST_CHECK_EQ(std::string((*backend)->name()), std::string(item.backend));
    }
#if !defined(_WIN32)
    // 非 Windows 上 win32 后端只能是"如实失败"
    if (std::string_view(item.backend) == "win32") ST_CHECK(!backend.has_value());
#endif
  }
}

ST_TEST(headless_backend_never_claims_window_control) {
  // 无头后端 `supports_window_control()` 必须是 false：UI 据此**如实禁用**窗框按钮
  // （`ui::WindowControl::window_control_available`），而不是画一个点不动的装饰。
  // 反过来，若它报 true 而动作全部 `Unsupported`，用户看到的是"按钮能点但没反应"。
  auto backend = st::shell::create_backend("headless");
  ST_CHECK(backend.has_value());
  if (!backend.has_value()) return;
  WindowOptions options;
  options.width = 320;
  options.height = 240;
  options.renderer = "software";
  if (auto status = (*backend)->create_window(options); !status) return;
  ST_CHECK(!(*backend)->supports_window_control());
  ST_CHECK(!(*backend)->headless() == false);   // 无头就是无头（不得谎报有窗口）
  // 窗口动作一律如实拒绝（不是"静默无效"）
  ST_CHECK(!(*backend)->minimize().has_value());
  ST_CHECK(!(*backend)->toggle_maximize().has_value());
  ST_CHECK(!(*backend)->begin_move().has_value());
  ST_CHECK(!(*backend)->begin_resize(st::ui::WindowEdge::Right).has_value());
  ST_CHECK(!(*backend)->maximized());
}

ST_TEST(unknown_backend_name_is_rejected_not_silently_ignored) {
  // 拼错的后端名必须**报错**："我明明写了 x11 "（带空格）静默落回自动探测，
  // 会让人以为后端工作正常，实际跑的是另一个后端。
  auto backend = st::shell::create_backend("x11 ");
  ST_CHECK(!backend.has_value());
  auto second = st::shell::create_backend("nope");
  ST_CHECK(!second.has_value());
}

ST_TEST(present_region_empty_means_full_canvas) {
  // “没说改哪里”的最安全解释就是“哪里都可能改了”——后端据此整屏上屏。
  // 反向验证：把 `resolve_present_area` 的空区分支改成返回空矩形，本用例变红。
  const auto full = st::shell::resolve_present_area(st::math::IntRect{}, 1.0f, 800, 600);
  ST_CHECK_EQ(full.x, 0);
  ST_CHECK_EQ(full.y, 0);
  ST_CHECK_EQ(full.width, 800);
  ST_CHECK_EQ(full.height, 600);
  // 宽/高为 0 的退化画布：不得返回负数宽（那是后面 `for (row…)` 越界的入口）。
  const auto degenerate = st::shell::resolve_present_area(st::math::IntRect{}, 1.0f, 0, 600);
  ST_CHECK(degenerate.width <= 0);
}

// ————————————————————————————————————————————————————————————————————————————
// 居中摆放（`shell::centered_origin`）
//
// 为何是纯函数单测：位置错了只在**真窗口**上看得到，而 CI 跑的是无头后端。
// 把数学抽成纯函数是唯一能在任何平台钌住它的办法（与 `resolve_present_area` 同一理由）。
// ————————————————————————————————————————————————————————————————————————————

ST_TEST(centered_origin_centers_window_in_work_area) {
  // 基线：1440×900 窗口在 2560×1392 工作区 ⇒ 偏移 (560, 246)。
  const auto origin = st::shell::centered_origin(st::math::IntRect{0, 0, 1440, 900},
                                                st::math::IntRect{0, 0, 2560, 1392});
  ST_CHECK_EQ(origin.x, 560);
  ST_CHECK_EQ(origin.y, 246);
  // 剩余空间为奇数时向下取整（与 Win32 行为一致；半像素归左/上）。
  // 1001 - 400 = 601 ⇒ 601/2 = 300（不是 301）。
  const auto odd = st::shell::centered_origin(st::math::IntRect{0, 0, 400, 200},
                                              st::math::IntRect{0, 0, 1001, 601});
  ST_CHECK_EQ(odd.x, 300);
  ST_CHECK_EQ(odd.y, 200);
}

/// 多显示器：工作区原点不在 (0,0) 时，居中必须加回那个偏移。
///
/// 为何值得单测：Win32 旧写法用 `SPI_GETWORKAREA`（**只给主屏**），窗口在副屏时
/// 会被搬到主屏上。而“搬到另一块屏”在单屏开发机上**永远复现不出来**。
ST_TEST(centered_origin_honors_secondary_monitor_offset) {
  // 副屏：左上角 (1920, 0)，1920×1080 工作区；窗口 800×600 ⇒ 偏移 (560, 240)。
  const auto origin = st::shell::centered_origin(st::math::IntRect{0, 0, 800, 600},
                                                st::math::IntRect{1920, 0, 1920, 1080});
  ST_CHECK_EQ(origin.x, 1920 + 560);
  ST_CHECK_EQ(origin.y, 240);
  // 副屏在工作区下方（任务栏在顶部）也一样按原点算。
  const auto below = st::shell::centered_origin(st::math::IntRect{0, 0, 800, 600},
                                               st::math::IntRect{0, 200, 1000, 800});
  ST_CHECK_EQ(below.x, 100);
  ST_CHECK_EQ(below.y, 200 + 100);
}

/// 窗口比工作区还大时，**夹到工作区左上角**（不能算出负坐标把窗口推到屏外）。
///
/// 为何必须钌：启动早期“先按请求尺寸建窗、再夹到工作区”是正常顺序，
/// 中间那一瞬间窗口确实可能比屏幕大——那时应该贴齐左上角，
/// 而不是得到一个负的、把标题栏推到屏幕外的位置。
ST_TEST(centered_origin_clamps_oversized_window_into_work_area) {
  const auto origin = st::shell::centered_origin(st::math::IntRect{0, 0, 3000, 2000},
                                                st::math::IntRect{0, 0, 1920, 1080});
  ST_CHECK_EQ(origin.x, 0);
  ST_CHECK_EQ(origin.y, 0);
  // 一个轴超出、另一个轴没超出：各自独立判断（不能“一个超了就两个都贴零”）。
  const auto mixed = st::shell::centered_origin(st::math::IntRect{0, 0, 3000, 400},
                                               st::math::IntRect{0, 0, 1920, 1000});
  ST_CHECK_EQ(mixed.x, 0);
  ST_CHECK_EQ(mixed.y, 300);
}

/// 退化输入：工作区为空 ⇒ 原点 (0,0)；不得除零、不得返回垃圾值。
ST_TEST(centered_origin_handles_degenerate_work_area) {
  const auto origin = st::shell::centered_origin(st::math::IntRect{0, 0, 800, 600},
                                                st::math::IntRect{});
  ST_CHECK_EQ(origin.x, 0);
  ST_CHECK_EQ(origin.y, 0);
}

/// 无头后端**没有屏幕位置**：`center_window()` 必须如实报 `Unsupported`。
///
/// 为何钌这条：应用层现在对所有后端一律调 `center_window()`。若无头后端
/// 假装成功（返回 ok），那么“无头到底有没有居中这个概念”就变得不可判断；
/// 若它崩溃，则所有无头测试与应用都跑不起来。两者之间只有一个正确答案：
/// 明确拒绝。
ST_TEST(headless_backend_reports_no_window_position) {
  auto backend = st::shell::create_backend("headless");
  ST_CHECK(backend.has_value());
  if (!backend.has_value()) return;
  WindowOptions options;
  options.width = 320;
  options.height = 240;
  options.renderer = "software";
  if (auto status = (*backend)->create_window(options); !status) return;
  const auto centered = (*backend)->center_window();
  ST_CHECK(!centered.has_value());
  // 拒绝了也不得捣乱：尺寸与逻辑视口原封不动。
  ST_CHECK_EQ((*backend)->logical_size().width, 320.0f);
  ST_CHECK_EQ((*backend)->logical_size().height, 240.0f);
}

ST_TEST(present_region_scales_outward_and_clamps) {
  // 逻辑 → 物理的换算规则：左/上向下取整、右/下**向上取整**（向外取整）。
  // 为什么这条值得单测：`round` 会把 100.4 的右缘收成 100——**漏掉半像素**，
  // 表现为“悬浮某个按钮时它右缘缺一条”。它只在像素级比对里能看出来，
  // 而那类缺陷极难归因（全自绘框架没有系统合成器兜底）。
  //
  // 反向验证（两处都要回退才变红，见 CONVENTIONS §7.3“回退半边修复”）：
  // ① 把右/下的 `ceil` 改回 `round`；② 去掉 `clamp_axis`。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{10, 20, 30, 40}, 1.5f,
                                                      800, 600);
    ST_CHECK_EQ(area.x, 15);    // floor(10 * 1.5)
    ST_CHECK_EQ(area.y, 30);    // floor(20 * 1.5)
    ST_CHECK_EQ(area.width, 45);   // ceil(40*1.5)=60 - 15
    ST_CHECK_EQ(area.height, 60);  // ceil(60*1.5)=90 - 30
  }
  // 非整数缩放下的**向外取整**：源区 100.4~118.9 物理像素必须覆盖 100~119。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{67, 0, 12, 5}, 1.0f, 800,
                                                      600);
    ST_CHECK_EQ(area.x, 67);
    ST_CHECK_EQ(area.width, 12);
  }
  // **向外取整的作用点是非整数缩放**（源区已是整数逻辑像素，但 ×1.5 会落出小数）：
  // `left=7, width=3` 在 1.5× 下对应物理 [10.5, 15.0)——左缘 floor 成 10、
  // 右缘 ceil 成 15。若右缘也用 floor，`[10.5, 15.0)` 会被算成 [10, 10) = **空区**，
  // 或者 [10.5, 15.0) 算成 [10, 15) 看着对、但 `[3,0,1,1]` 这种小区会整块消失。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{7, 0, 3, 3}, 1.5f, 800,
                                                      600);
    ST_CHECK_EQ(area.x, 10);
    ST_CHECK_EQ(area.width, 5);  // ceil(15.0) - floor(10.5) = 15 - 10
  }
  {
    // ★ **能区分 ceil/floor 的关键用例**：右/下缘乘完后落在**非整数**上。
    // 逻辑 [4, 7.5) 在 1.5× 下是物理 [6.0, 11.25)——但 `IntRect` 的右缘是 4+1=5，
    // 物理 [6.0, 7.5)：ceil(7.5)=8、floor(7.5)=7。少这一列像素 = 右/下边缘缺一条。
    // ⚠ 前两版的测例（{7,0,3,3} ×1.5 → 10.0~15.0）两个取整函数结果**相同**，
    // 回退 ceil→floor 后测试仍是绿的（逆向验证当场抓出来：“假绿”）。
    const auto area =
        st::shell::resolve_present_area(st::math::IntRect{4, 0, 1, 1}, 1.5f, 800, 600);
    ST_CHECK_EQ(area.x, 6);      // floor(4 * 1.5) = floor(6.0)
    ST_CHECK_EQ(area.width, 2);  // ceil(5 * 1.5) = ceil(7.5) = 8；8 - 6
  }
  {
    // 单像素源区在 1.5× 下必须仍然非空（向内取整会静默吞掉的最小用例）。
    const auto area = st::shell::resolve_present_area(st::math::IntRect{3, 0, 1, 1}, 1.5f, 800,
                                                      600);
    ST_CHECK(!area.is_empty());
    ST_CHECK_EQ(area.x, 4);
    ST_CHECK_EQ(area.width, 2);  // ceil(6.0) - floor(4.5)
  }
  // 越界必须夹到画布内（不夹的话 `blit` 的行偏移会越出像素缓冲 → 越界读）。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{700, 500, 400, 400}, 1.0f,
                                                      800, 600);
    ST_CHECK_EQ(area.x, 700);
    ST_CHECK_EQ(area.y, 500);
    ST_CHECK_EQ(area.width, 100);
    ST_CHECK_EQ(area.height, 100);
  }
  // 完全在画布外 → 空矩形（调用方据此跳过本帧，而不是发一个零尺寸请求）。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{900, 900, 50, 50}, 1.0f, 800,
                                                      600);
    ST_CHECK(area.is_empty());
  }
  // 负坐标（滚出视口的内容）同样夹到 0，不得返回负偏移。
  {
    const auto area = st::shell::resolve_present_area(st::math::IntRect{-50, -30, 100, 60}, 1.0f,
                                                      800, 600);
    ST_CHECK_EQ(area.x, 0);
    ST_CHECK_EQ(area.y, 0);
    ST_CHECK_EQ(area.width, 50);
    ST_CHECK_EQ(area.height, 30);
  }
  // scale=1 时换算必须是恒等（否则“1x DPI 下局部重绘偏移”会静默引入）。
  {
    const st::math::IntRect source{37, 11, 123, 45};
    const auto area = st::shell::resolve_present_area(source, 1.0f, 800, 600);
    ST_CHECK_EQ(area.x, source.x);
    ST_CHECK_EQ(area.y, source.y);
    ST_CHECK_EQ(area.width, source.width);
    ST_CHECK_EQ(area.height, source.height);
  }
}

ST_TEST(headless_present_region_is_accepted_and_ignored) {
  // `set_present_region` 的契约：后端**可以忽略它**（无头写入离屏缓冲，无传输范围可言），
  // 但接口必须存在且在任意合法值下不得崩。这是“应用不必知道后端会不会用它”的前提——
  // 否则应用侧得写 `#if` 分后端，那正是分层要消除的东西。
  auto backend = st::shell::create_backend("headless");
  ST_CHECK(backend.has_value());
  if (!backend.has_value()) return;
  WindowOptions options;
  options.width = 320;
  options.height = 240;
  options.renderer = "software";
  if (auto status = (*backend)->create_window(options); !status) return;
  (*backend)->set_present_region(st::math::IntRect{10, 10, 20, 20});
  (*backend)->present();
  (*backend)->set_present_region(st::math::IntRect{});
  (*backend)->present();
  (*backend)->set_present_region(st::math::IntRect{-5, -5, 1000, 1000});
  (*backend)->present();
  ST_CHECK_EQ((*backend)->frame_count(), std::uint64_t{3});
}

ST_TEST(headless_keeps_requested_size_when_work_area_unknown) {
  // **无头必须保留请求尺寸**（2026-11-29 修的真缺陷）。
  //
  // 旧实现把“窗口自身的尺寸”当成工作区，于是 `fit_window_to_work_area()` 算的是
  // “自身的 92%”——一次自指的运算。后果：`--st-width 900 --st-height 600` 的无头截图
  // 永远只有 828×552，而“无头与真窗口逐像素一致”是框架的核心承诺，
  // 所有按尺寸断言的 e2e/视觉用例都拿一个缩水 8% 的基准在比。
  //
  // 判据：没有 `work_area_override` 时自适应必须**如实报 Unsupported**（
  // 让上层退回请求尺寸），而不是自己编一个工作区出来。
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;
  WindowOptions options;
  options.width = 900;
  options.height = 600;
  options.scale = 1.0f;
  options.renderer = "software";
  ST_CHECK(backend->create_window(options).has_value());
  ST_CHECK_EQ(backend->logical_size().width, 900.0f);
  ST_CHECK_EQ(backend->logical_size().height, 600.0f);
  const auto fitted = backend->fit_window_to_work_area();
  ST_CHECK(!fitted.has_value());
  ST_CHECK(fitted.error().code == st::ErrorCode::Unsupported);
  // 报错不得有副作用：尺寸仍是请求值
  ST_CHECK_EQ(backend->logical_size().width, 900.0f);
  ST_CHECK_EQ(backend->logical_size().height, 600.0f);
  ST_CHECK_EQ(backend->framebuffer().physical_width(), 900);
  ST_CHECK_EQ(backend->framebuffer().physical_height(), 600);
}

ST_TEST(headless_honors_work_area_override_for_small_screen_repro) {
  // 反面：给了 `work_area_override` 时必须真的铺开。
  // 这是同一个函数的另一半语义——“小屏 + 高 DPI 装不下”那个场景靠它复现，
  // 不能为了修上面那条把自适应整个关掉。
  auto backend = make_headless();
  ST_CHECK(backend != nullptr);
  if (backend == nullptr) return;
  WindowOptions options;
  options.width = 1200;
  options.height = 900;
  options.scale = 1.0f;
  options.renderer = "software";
  options.work_area_width = 1000;
  options.work_area_height = 800;
  ST_CHECK(backend->create_window(options).has_value());
  ST_CHECK(backend->fit_window_to_work_area().has_value());
  // 工作区 1000×800 的 92% = 920×736
  ST_CHECK_EQ(backend->logical_size().width, 920.0f);
  ST_CHECK_EQ(backend->logical_size().height, 736.0f);
}
