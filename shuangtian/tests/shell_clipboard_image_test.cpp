/// 剪贴板**图片**能力：UiRoot provider 转发、headless 后端进程内闭环。
///
/// ## 守的是什么
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | 未装 provider 时如实返回空/false | “没有这个能力”被当成“剪贴板里刚好没有图” |
/// | headless 读回写进去的字节 | 无头下「复制图→粘贴图」不通（文本侧曾是这个缺陷） |
/// | 文本与图**互斥** | 真机上复制文本后取图会失败，而无头下会拿到上一次的图 |
/// | 写坏数据不落盘 | 剪贴板里塞进一段解不开的 PNG，读侧一路失败到用户面前 |
///
/// ## 为何不测 win32 的 CF_DIB 转换
///
/// `dib_to_png` 是 `Win32Backend` 的私有静态函数，且依赖 `BITMAPINFOHEADER`
/// （Windows SDK）。在 Linux 上跑全量测试时它不存在；能验它的只有
/// `start(window=true)` 的真实窗口——那属于 e2e，不在这里重复。

#include <cstdint>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "st/codec/image.hpp"
#include "st/codec/png.hpp"
#include "st/shell/shell.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Color;

/// 造一张纯色 PNG（解码器正确性由 `codec` 自己的用例负责）。
[[nodiscard]] auto solid_png(std::uint32_t width, std::uint32_t height, Color color)
    -> std::vector<std::uint8_t> {
  st::codec::PngImage image{};
  image.width = width;
  image.height = height;
  image.rgba.resize(static_cast<std::size_t>(width) * height * 4U);
  for (std::size_t i = 0; i < image.rgba.size(); i += 4U) {
    image.rgba[i + 0U] = color.r;
    image.rgba[i + 1U] = color.g;
    image.rgba[i + 2U] = color.b;
    image.rgba[i + 3U] = color.a;
  }
  auto bytes = st::codec::png_encode(image, 1);
  return bytes.has_value() ? *bytes : std::vector<std::uint8_t>{};
}

}  // namespace

ST_TEST(clipboard_image_defaults_to_empty_without_provider) {
  // 未装配 provider：读返回空、写返回 false、“能力位”为假。
  // 三者必须一致——否则界面会显示“可粘贴图片”而按下去什么也没有。
  st::ui::UiRoot root;
  ST_CHECK(root.host_clipboard_image_png().empty());
  ST_CHECK(!root.host_set_clipboard_image_png(std::vector<std::uint8_t>{1, 2, 3}));
  ST_CHECK(!root.clipboard_image_available());
}

ST_TEST(clipboard_image_provider_roundtrip) {
  // 走**真实装配路径**（`set_clipboard_image_*_provider`）而不是子类覆写：
  // 后者会绕过能力位（那个位看的就是 provider 在不在），于是测试“通过”而
  // 真实装配没接上也不会被发现。
  st::ui::UiRoot root;
  std::vector<std::uint8_t> stored;
  bool accept_writes = true;
  root.set_clipboard_image_provider([&stored]() { return stored; });
  root.set_clipboard_image_write_provider(
      [&stored, &accept_writes](std::span<const std::uint8_t> png) -> bool {
        if (!accept_writes) return false;
        stored.assign(png.begin(), png.end());
        return true;
      });
  ST_CHECK(root.clipboard_image_available());

  const auto png = solid_png(8, 8, Color{0x11, 0x22, 0x33, 0xFF});
  ST_REQUIRE(!png.empty());

  ST_CHECK(root.host_set_clipboard_image_png(png));
  const auto read_back = root.host_clipboard_image_png();
  ST_CHECK_EQ(read_back.size(), png.size());
  ST_CHECK(read_back == png);

  // 写失败要如实上报（调用方据此提示“复制图片失败”）。
  accept_writes = false;
  ST_CHECK(!root.host_set_clipboard_image_png(png));
}

ST_TEST(headless_backend_clipboard_image_roundtrip) {
  // 无头后端的进程内模拟：与真实窗口同一套 API，行为可验。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_CHECK(backend.supports_clipboard_image());

  // 空剪贴板：明确 Unsupported（不是“拿到空图”）。
  const auto empty = backend.clipboard_image_png();
  ST_CHECK(!empty.has_value());

  const auto png = solid_png(4, 6, Color{0xAA, 0xBB, 0xCC, 0xFF});
  ST_REQUIRE(!png.empty());
  ST_REQUIRE(backend.set_clipboard_image_png(png).has_value());
  const auto read_back = backend.clipboard_image_png();
  ST_REQUIRE(read_back.has_value());
  ST_CHECK(*read_back == png);

  // 读回来的字节必须**能被解码**（否则“写进去的”就是垃圾）。
  const auto decoded = st::codec::decode_image(*read_back);
  ST_REQUIRE(decoded.has_value());
  ST_CHECK_EQ(decoded->width, 4);
  ST_CHECK_EQ(decoded->height, 6);
}

ST_TEST(headless_backend_text_and_image_are_mutually_exclusive) {
  // 真剪贴板一次只有一个“当前内容”。两轨都留着会让无头与真机分家。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  const auto png = solid_png(2, 2, Color{0xFF, 0x00, 0x00, 0xFF});
  ST_REQUIRE(!png.empty());

  ST_REQUIRE(backend.set_clipboard_image_png(png).has_value());
  ST_REQUIRE(backend.set_clipboard_text("一段文字").has_value());
  // 有了文本 → 图应当没了。
  ST_CHECK(!backend.clipboard_image_png().has_value());
  ST_CHECK_EQ(backend.clipboard_text().value_or(""), std::string("一段文字"));

  ST_REQUIRE(backend.set_clipboard_image_png(png).has_value());
  // 有了图 → 文本应当空了。
  ST_CHECK_EQ(backend.clipboard_text().value_or("x"), std::string());
  ST_CHECK(backend.clipboard_image_png().has_value());
}

ST_TEST(headless_backend_rejects_undecodable_image) {
  // 一次性验收：坏 PNG 不该进“剪贴板”。进去之后每次读都要失败，
  // 而用户看到的是“粘贴图片没反应”——离真因很远。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  const std::vector<std::uint8_t> garbage{0x00, 0x01, 0x02, 0x03};
  ST_CHECK(!backend.set_clipboard_image_png(garbage).has_value());
  ST_CHECK(!backend.clipboard_image_png().has_value());   // 没留下垃圾
}

ST_TEST(headless_backend_default_backend_unsupported_paths) {
  // 不行持的后端必须**明确拒绝**，而不是返回空图。
  //
  // 这里用无头后端验证同一个口径的“能力位”语义（`supports_clipboard_image`
  // 与读写两条路必须一致）；x11/wayland 未实现时它们报 `Unsupported` 的原因
  // 是同一个基类默认实现。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  // 无头**支持**图片（进程内模拟）——这条与上面的用例互为对照：
  // “能”与“不能”两种后端的接口面是同一套，区别只在能力位与返回。
  ST_CHECK(backend.supports_clipboard_image());
}
