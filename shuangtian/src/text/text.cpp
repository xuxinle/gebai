#include <array>
#include "st/text/text.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "st/core/fs.hpp"
#include "st/core/font_platform.hpp"
#include "st/core/hash.hpp"
#include <map>
#include <set>
#include <chrono>

#include "st/core/log.hpp"
#include "st/core/memory_budget.hpp"
#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/core/time.hpp"
#include "st/raster/analytic_aa_skia_aet.hpp"
#include "st/raster/paint.hpp"
#include "st/text/skia_glyph.hpp"
// 内置字体（Fira Code / Inter）的字节：按能力宏裁剪。
//
// **为何包含是被宏包住的**：`b::embed<"…">()` 是编译期模板——它一旦被编进某个
// 翻译单元，那些字节就会跟着该单元的 `.o` 一起被归档。而“用不用这些字体”
// 是**应用级**的事实（由构建器从目标源推导，见 build.cpp），所以整个 include
// 都放在宏里：不需要的目标连头都不开。
//
// ⚠ 条件是「**任一个**字体需要」而不是「两个都要」：等宽与正文是两个独立的
// 能力开关，只开其中一个的目标（如不带代码编辑器的应用）也必须能 include——
// 写成 `!defined(ST_NO_EMBEDDED_MONO)` 时，那类目标会报 `'b' has not been declared`。
#if !defined(ST_NO_EMBEDDED_MONO) || !defined(ST_NO_EMBEDDED_UI_FONT)
#include "battery/embed.hpp"
#endif

namespace st::text {

namespace {

/// 无限宽哨兵（与 `ui::kUnbounded` 同值；text 层不依赖 ui 层）。
inline constexpr float kUnbounded = 1.0e9f;

/// CJK 断行机会（可在任意汉字之间断行）。避头尾规则由调用处（`TextRenderer::wrap`）
/// 的 `is_no_line_start` 处理。
[[nodiscard]] auto is_cjk(char32_t codepoint) noexcept -> bool {
  return (codepoint >= 0x2E80U && codepoint <= 0x9FFFU) ||
         (codepoint >= 0xF900U && codepoint <= 0xFAFFU) ||
         (codepoint >= 0xFF00U && codepoint <= 0xFFEFU) ||
         (codepoint >= 0x20000U && codepoint <= 0x3FFFFU);
}

[[nodiscard]] auto is_break_space(char32_t codepoint) noexcept -> bool {
  return codepoint == U' ' || codepoint == U'\t' || codepoint == U'\n' || codepoint == U'\r' ||
         codepoint == U'\u3000';
}

/// **排版上零宽的码点**（不该占一个前进宽度）。
///
/// 为什么需要（2026-11-22 实测）：`seguiemj.ttf` 给 `U+FE0F`（emoji 变体选择符）
/// 的 advance 是 **2812 字体单位**（= 1 em，与 emoji 本身同宽）——因为规范上
/// "emoji 表现"该由 **GSUB 合字**把它吃掉。而本引擎不跑 GSUB，于是
/// `❤️`（heart + VS16）被排成**两个 emoji 宽**，中间多出一大段空白
/// （实测 width@32 = 87.88，而不带 VS16 的 = 43.94）。
///
/// 口径：这些码点在排版上“零宽”，但**仍保留 run 与字形**——变体选择符与
/// 零宽连接符的意义是修饰邻字，把它们静默丢掉会让"后面能不能加合字"失去信息。
[[nodiscard]] auto is_zero_width_mark(char32_t codepoint) noexcept -> bool {
  // VS1..VS16（U+FE00..FE0F）与 VS17..VS256（U+E0100..E01EF）：变体选择符。
  // ZWJ（U+200D）/ ZWNJ（U+200C）：连接符，本身永远不占宽。
  return (codepoint >= 0xFE00U && codepoint <= 0xFE0FU) ||
         (codepoint >= 0xE0100U && codepoint <= 0xE01EFU) || codepoint == 0x200DU ||
         codepoint == 0x200CU;
}

/// 系统字体候选（按回退优先级：拉丁 → CJK → 通用）。
struct FontCandidate {
  std::string path;
  bool prefer_cjk_face;
};

/// 系统字体候选（按回退优先级：平台首选 → 拉丁 → CJK → 符号）。
///
/// **候选路径全部来自平台层**（`st/core/font_platform.hpp`）：字体目录与
/// “首选哪一族”都是平台知识，引擎只管按顺序探测。环境变量覆盖仍是最高优先
/// （调试/特殊环境用：插在首选之前会让新字体接管**全部**字符，正是“我要换字体”的语义）。
[[nodiscard]] auto font_candidates() -> std::vector<FontCandidate> {
  std::vector<FontCandidate> candidates;
  const auto push = [&candidates](const platform::FontPreference& entry) {
    if (entry.path.empty()) return;
    if (!fs::is_regular_file(entry.path)) return;
    candidates.push_back(FontCandidate{entry.path, entry.cjk});
  };
  if (const auto custom = fs::read_env("ST_FONT_LATIN"); custom.has_value()) {
    push(platform::FontPreference{*custom, false});
  }
  if (const auto custom = fs::read_env("ST_FONT_CJK"); custom.has_value()) {
    push(platform::FontPreference{*custom, true});
  }
  for (const auto& entry : platform::preferred_text_fonts()) push(entry);
  return candidates;
}

/// 粗体候选（与 `font_candidates` **逐位同序**，只是换成 Bold 面）。
///
/// 为什么要同序（实测踩到，2026-10-04）：`find_face(..., bold)` 按**下标**把常规档
/// 配到同族粗体面；两张表顺序不一致时，拉丁粗体（`segoeuib.ttf`）会接管中文字——
/// 而它没有真正的汉字轮廓，整串中文渲染成**豆腐块**。
///
/// 另外，粗体**不再靠合成加粗**（同轮廓水平平移重复填充）：实测「中文粗体糊、
/// 英文不够均匀锐利」（中文过渡带 0.246 / 英文字间离散 14.1%）。用真粗体面后：
/// 中文过渡带 0.155（锐 37%）、**英文字间离散 0.0%**。
[[nodiscard]] auto bold_font_candidates() -> std::vector<FontCandidate> {
  std::vector<FontCandidate> candidates;
  const auto push = [&candidates](const platform::FontPreference& entry) {
    if (entry.path.empty()) return;
    if (!fs::is_regular_file(entry.path)) return;
    candidates.push_back(FontCandidate{entry.path, entry.cjk});
  };
  if (const auto custom = fs::read_env("ST_FONT_LATIN_BOLD"); custom.has_value()) {
    push(platform::FontPreference{*custom, false});
  }
  if (const auto custom = fs::read_env("ST_FONT_CJK_BOLD"); custom.has_value()) {
    push(platform::FontPreference{*custom, true});
  }
  for (const auto& entry : platform::preferred_text_fonts_bold()) push(entry);
  return candidates;
}

/// 等宽候选（代码用）。与正文档**分开探测**：等宽字体失败只是"没有等宽"
/// （代码块退化成正文字体仍可读），不该让整个字体栈失败。
/// 平台首选（Windows：Consolas）位于首位。
[[nodiscard]] auto mono_font_candidates() -> std::vector<FontCandidate> {
  std::vector<FontCandidate> candidates;
  const auto push = [&candidates](const platform::FontPreference& entry) {
    if (entry.path.empty() || !fs::is_regular_file(entry.path)) return;
    candidates.push_back(FontCandidate{entry.path, false});
  };
  if (const auto custom = fs::read_env("ST_FONT_MONO"); custom.has_value()) {
    push(platform::FontPreference{*custom, false});
  }
  for (const auto& entry : platform::preferred_mono_fonts()) push(entry);
  return candidates;
}

/// 嵌入资源 → `uint8_t` 字节视图。
///
/// 为何不用 `reinterpret_cast` 之外的写法：`b::embed<>()` 的元素类型是 `char`，
/// 而字体层要的是 `uint8_t`——这**是语义标注而不是位重解释**（两侧都是 8 位字节）。
/// `std::span` 没有跨元素类型的构造函数（`char*` 不能隐式转 `uint8_t*`），
/// 所以这处转换不可避；集中到**一个**模板函数里，让它将来的审计只有一处。
/// 与 `st::app::icon::attach_png` 同一手法（那里因为要拷贝进 vector 才能走 `assign`）。
template <typename Asset>
[[nodiscard]] auto asset_bytes(const Asset& asset) -> std::span<const std::uint8_t> {
  // 走 `st::to_bytes` 这个单点封装（`st/core/string.hpp`）：`std::span` 没有跨元素类型
  // 的转换，而 `embed` 的字节元素类型是 `char`——`char` 与 `std::uint8_t` 在标准里
  // 互为别名，该函数内部用 `std::bit_cast` 完成标注，不需要 `reinterpret_cast`（L6）。
  return st::to_bytes(std::string_view(asset.data(), asset.length()));
}

/// 内置等宽字体（Fira Code Regular）的字节；未编入时返回空视图。
///
/// **为何内置等宽**：系统等宽字体在不同平台上不是一回事（Windows 是 Consolas、
/// macOS 是 Menlo、Linux 视发行版而定），而代码的**字面大小与列宽**直接决定
/// “看着大不大”与“一行能放多少字符”——同一份代码在三个平台上排成三个样子，
/// 是产品层的不一致。选 Fira Code 而非各平台自带字体：它**同字号下字面更开**
/// （实测 15px：advance 9.0 / x 高 8 / 自然行高 19，而 Consolas 是 8.0 / 7 / 16）——
/// 用户反馈的“Consolas 看着小”正是这个原因；换字体比调字号更对症。
///
/// `ST_NO_EMBEDDED_MONO` 未定义时才有内容：那 289 KB 只在**用得到等宽的应用**里。
#if !defined(ST_NO_EMBEDDED_MONO)
[[nodiscard]] auto embedded_mono_bytes() -> std::span<const std::uint8_t> {
  const auto file = b::embed<"assets/fonts/FiraCode-Regular.ttf">();
  return asset_bytes(file);
}
#else
[[nodiscard]] auto embedded_mono_bytes() -> std::span<const std::uint8_t> { return {}; }
#endif

/// 内置 UI 正文字体（Inter Regular / Bold）的字节；未编入时返回空视图。
///
/// **为何内置正文**：拉丁字形是界面里数量最多的字（标签、按钮、菜单、状态栏），
/// 而平台默认拉丁字体（Windows 的微软雅黑 / macOS 的 SF / Linux 的 DejaVu）在
/// **字宽、x 高、字形风格**上差得很远——同一套界面在三个平台上“长得不一样”。
/// 内置 Inter 后，拉丁部分由同一份字形决定（Inter 是专为屏幕界面设计的字族，
/// 小字号下 x 高与字重层次都比雅黑的拉丁面强）。
///
/// 汉字**不内置**（一个 CJK 字族动辄十几 MB，且会与系统已装的那份重复），
/// 走 `noto_sans_candidates()`——系统有 Noto Sans 就用它，没有则回退平台主力字体。
///
/// `ST_NO_EMBEDDED_UI_FONT` 未定义时才有内容（裁剪口径同等宽）。
#if !defined(ST_NO_EMBEDDED_UI_FONT)
[[nodiscard]] auto embedded_ui_bytes() -> std::span<const std::uint8_t> {
  const auto file = b::embed<"assets/fonts/Inter-Regular.ttf">();
  return asset_bytes(file);
}
[[nodiscard]] auto embedded_ui_bold_bytes() -> std::span<const std::uint8_t> {
  const auto file = b::embed<"assets/fonts/Inter-Bold.ttf">();
  return asset_bytes(file);
}
#else
[[nodiscard]] auto embedded_ui_bytes() -> std::span<const std::uint8_t> { return {}; }
[[nodiscard]] auto embedded_ui_bold_bytes() -> std::span<const std::uint8_t> { return {}; }
#endif


/// 载入字体：CJK 集合字体挑出真正覆盖汉字的 face（NotoSansCJK OTC 的 SC face 常非 0 号）。
///
/// **带进程级缓存**（2026-10-08 加）：解析一个字体文件要读盘 + 解析 `cmap`/`head`/`glyf`
/// 等表，实测单次 `FontStack::system_default()` 要 **63.5 ms**。测试里每个用例都建一次
/// 字体栈（936 个用例中 167 个各造一次）——那 20 秒测试耗时里 94% 花在这里，
/// 而每个用例的字体是**同一批文件**。
///
/// 缓存键是「路径 + face_index」（`FontFace` 内部是 `shared_ptr<Data>`，拷贝廉价，
/// 共享的是不可变的解析结果）。失败**不缓存**：字体文件可能在运行期被装上/卸下，
/// 而“重试一次失败”的代价只是读盘失败，比“把一次失败永久钉死”安全。
///
/// ⚠ 「失败不缓存」有一条前提容易破：**不要把“越界尝试”当作探测手段**。
/// 它本身合理，但与「猜下标」一碰上就变成每调用重付一次读盘（见 `load_face`）。
[[nodiscard]] auto load_face_cached(std::string_view path, int face_index) -> Result<FontFace> {
  // 键：路径 + '#' + index（路径里不会出现 `#`——它是文件系统允许的字符，
  // 但用它将与 index 分隔比拼字符串 + 元组哈希更省事；真要撞也只影响缓存命中率）。
  //
  // **进程级缓存**（2026-10-14 改，此前是 `thread_local`）：
  //
  // 为何必须改：`thread_local` 意味着**每个线程各持一份**已解析 face。而 Tasks 池
  // （上限 8 线程）里任何非首线程首次碰字体都会重新走 `FontFace::load`——
  // 在映射改造前那是**整读全部字体文件一遍**（实测最坏 8×86MB），映射改造后
  // 每份仍是各自页表 + 各自的解析结果与字形/整形缓存。
  // 当前没爆是因为 UI 渲染恰好在主线程，但那是**偶然**：任何一次"从工作线程量文字"
  // （后台排版、异步测量、测试的并行用例）都会把它变成真问题。
  //
  // 锁口径：**临界区只保护容器**——命中也只插/查一次哈希表，而读盘/解析
  // （尤其是 20MB 集合字体的表目录解析）**在锁外**做。代价是两个线程可能同时
  // 加载同一个 face（重复一次解析，结果相同，后写者用双检让位给先写者）。
  // 为何不引 `shared_mutex`：命中路径也得先拼 key，临界区本来就只剩查表
  //  （纳秒级），读者/写者锁的额外开销与复杂度挣不回来。
  //
  // 不做 LRU：字体数量是**个位数**（系统链 15 个 face），淘汰反而把"偶发重读 20MB"
  // 引回来；这个表只增不减，但大小上界由安装的字体数封顶。
  //
  // lint-allow: L8 字体 face 缓存按设计是**进程级共享**（与 text.cpp 的 thread_local
  // 表相反）：它缓存的是"文件 → 不可变解析结果"的纯函数，多线程各持一份只会
  // 重复付解析与内存。已加锁且临界区不含 I/O。
  struct Cache {
    std::mutex mutex{};
    std::unordered_map<std::string, FontFace> entries{};
    /// **负缓存**：加载**失败**过的 key（含失败原因）。
    ///
    /// ## 为何必须有它（2026-11-24 真机实测发现的真缺陷）
    ///
    /// 旧码是 `if (!face) return face;`——失败不缓存（原注释的理由是“字体可能被装上/卸下”）。
    /// 后果在**系统链里有“能探到但加载不了”的字体**时暴露：
    /// 本机 `/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf` 是**位图彩色 emoji**
    /// （只有 CBDT/CBLC，无 glyf/CFF 轮廓），而本引擎只支持轮廓字体 → `FontFace::load`
    /// 恒回 `Unsupported`。而它**每次**重建字体栈都会被再试一遍（探到 → 尝试 → 失败），
    /// 于是“热调用零新增加载”这个契约被打破（实测 `face_loads` 17 → 19）。
    ///
    /// 刷新的代价不是纳秒级：失败前它已经把 10 MB 字体文件的目录读完了。
    /// 在 Tasks 池八个线程上就是八倍。
    ///
    /// ## 为何负缓存可以安全（与“字体可能被装上/卸下”不矛盾）
    ///
    /// 负缓存同样**有界且随进程生命期**：真发生“装上字体”时，用户新装的字体路径
    /// 不在旧链里（候选链是每次重拼的），而**同一路径换内容**（发行版热更新字体包）
    /// 才需要失效——那种情况下进程重启本来也是唯一可靠的手段（已加载的 face 已经
    /// 持有旧内容了，只失效负缓存帮不了忙）。两张表用**同一个作用域**，语义一致。
    std::unordered_map<std::string, Error> failures{};
  };
  static Cache cache;
  std::string key = std::format("{}\\#{}", path, face_index);
  {
    const std::scoped_lock guard(cache.mutex);
    if (const auto found = cache.entries.find(key); found != cache.entries.end()) {
      note_face_hit();
      return found->second;   // `FontFace` 拷贝廉价（共享 `shared_ptr<Data>`）
    }
    // 失败也命中缓存：**不再重付一次读盘 + 解析 + 必然失败**。
    if (const auto failed = cache.failures.find(key); failed != cache.failures.end()) {
      note_face_hit();
      return unexpected(failed->second);
    }
  }
  auto face = FontFace::load(path, face_index);
  if (!face) {
    const std::scoped_lock guard(cache.mutex);
    cache.failures.emplace(std::move(key), face.error());
    return face;
  }
  {
    const std::scoped_lock guard(cache.mutex);
    // 双检：锁外加载期间可能已有别的线程写入同一 key（用那份，避免后面的线程
    // 抱着一份重复的解析结果回去、且两份的轮廓缓存不共享）。
    if (const auto found = cache.entries.find(key); found != cache.entries.end()) {
      note_face_hit();
      return found->second;
    }
    cache.entries.emplace(std::move(key), *face);
  }
  return face;
}

/// 集合字体的 face 数（**带缓存**）。
///
/// 为什么必须缓存：`font_face_count` 要读文件头，而 `st::fs` 没有局部读接口，
/// 它实际会把整个 `msyh.ttc`（20 MB）读一遍（实测 9 ms）。若不缓存，
/// 「热调用只付缓存命中」这个目标就被它一个人否定了——每次 `system_default()`
/// 都要为每个 CJK 候选重读一遍全文件。
///
/// 失败**不缓存**（同 `load_face_cached` 的理据：字体可能被装上/卸下）。
[[nodiscard]] auto face_count_cached(std::string_view path) -> Result<std::uint32_t> {
  thread_local std::unordered_map<std::string, std::uint32_t> cache;
  const std::string key(path);
  if (const auto found = cache.find(key); found != cache.end()) return found->second;
  auto count = font_face_count(path);
  if (!count) return count;
  cache.emplace(key, *count);
  return count;
}

[[nodiscard]] auto load_face(const FontCandidate& candidate) -> Result<FontFace> {
  constexpr char32_t kProbe = U'霜';
  if (candidate.prefer_cjk_face) {
    // 集合字体（Noto Sans CJK OTC 等）内含 JP/KR/SC/TC 多个 face，字形码位相同但**字形形态不同**：
    // 优先选简体（SC）face，避免中文界面出现日文字形变体；无 SC 时取首个覆盖汉字的 face。
    //
    // **先把 face 数问出来，再按下标试**（2026-10-08 修）：原本写的是 `index = 0..11`
    // 「试到失败为止」，而 `FontFace::load` **先读完整个文件**才开始校验——越过界那一次
    // 一样要读 20 MB 才报 `NotFound`（实测 msyh.ttc 越界那次 9 ms），
    // 且那条失败**不进缓存**，于是每次 `system_default()` 都重付一遍（实测量到 44 ms，
    // 而缓存本该把它压到亚毫秒）。问出数量就不会产生越界尝试。
    auto count = face_count_cached(candidate.path);
    if (!count) return st::forward_error(count.error());
    const int faces = static_cast<int>(*count);
    std::optional<FontFace> first_covering;
    for (int index = 0; index < faces; ++index) {
      auto face = load_face_cached(candidate.path, index);
      if (!face) break;
      if (!face->has_glyph(kProbe)) continue;
      const std::string name = face->name();
      if (name.contains("SC") || name.contains("Simplified")) {
        return face;
      }
      if (!first_covering.has_value()) first_covering = std::move(*face);
    }
    if (first_covering.has_value()) return *first_covering;
  }
  return load_face_cached(candidate.path, 0);
}

/// 正文字体链的**完整装配**：内置 Inter → Noto Sans（中文首选）→ 平台候选。
///
/// 顺序即优先级，而每一项都是为了解决一个具体问题：
///
/// - **内置 Inter 在最前**：拉丁字形（标签/按钮/菜单/数字）全平台统一。Inter 的
///   `cmap` 里**没有汉字**，所以中文会自动落到后面的 CJK 档——不需要额外开关。
/// - **Noto Sans 紧跟其后**：汉字首选。它的中文字形比例与 Inter 最接近（两者都是
///   低对比度无衬线），混排时“中英文像同一套字”；且它是**跨平台可获取**的（
///   Windows 10+ 可装/自带、Linux 各发行版主力、macOS 可装），比各平台默认中文字体
///   （雅黑/苹方）更中立。
/// - **平台主力字体最后**：Noto 缺席时回退（Windows 雅黑、macOS 苹方、Linux 各系）。
///   这条保证“没有 Noto 的机器也一定能显示中文”，而不是叠成豆腐块。
///
/// 为何 Latin 与 CJK 分两档而不是“一个能涵盖两者的字族”：涵盖两者的字族（如雅黑）
/// 必然在某一侧有妥协（雅黑的拉丁面偏窄偏竖，小字号下不如 Inter 均匀）；而分档后
/// 中文回退是按**码点**发生的，所以混排不需要任何额外的排版逻辑。
///
/// 粗体链**必须与常规链逐位同族**（见 `find_face(..., bold)` 按下标配对的说明），
/// 所以这里一并给出。
[[nodiscard]] auto proportional_face_chain() -> std::vector<FontFace> {
  std::vector<FontFace> chain;
  const bool user_override = fs::read_env("ST_FONT_LATIN").has_value() ||
                             fs::read_env("ST_FONT_CJK").has_value();
  // 显式环境变量覆盖时**不插内置字体**：那两个变量的语义是“我要换字体”，
  // 而内置 Inter 排在最前会让 `ST_FONT_LATIN` 看上去没生效（它确实只能接管
  // Inter 没覆盖的码点）。与 `ST_FONT_MONO` 同一姿态：用户明确指定优先于产品默认。
  const auto ui_bytes = user_override ? std::span<const std::uint8_t>{} : embedded_ui_bytes();
  if (!ui_bytes.empty()) {
    if (auto face = FontFace::from_bytes(ui_bytes, "Inter-Regular"); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  // Noto Sans（中文首选）+ 平台主力回退 —— 这正是 `font_candidates()` 的顺序，
  // 只是 `primary_text_faces()` 的雅黑排到了 Noto 之后（见它的注释）。
  for (const auto& candidate : font_candidates()) {
    if (auto face = load_face(candidate); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  return chain;
}

/// 粗体链：与 `proportional_face_chain()` **逐位同序**。
[[nodiscard]] auto proportional_bold_face_chain() -> std::vector<FontFace> {
  std::vector<FontFace> chain;
  const bool user_override = fs::read_env("ST_FONT_LATIN_BOLD").has_value() ||
                             fs::read_env("ST_FONT_CJK_BOLD").has_value();
  const auto ui_bytes = user_override ? std::span<const std::uint8_t>{} : embedded_ui_bold_bytes();
  if (!ui_bytes.empty()) {
    if (auto face = FontFace::from_bytes(ui_bytes, "Inter-Bold"); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  for (const auto& candidate : bold_font_candidates()) {
    if (auto face = load_face(candidate); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  return chain;
}

/// 等宽字体链的**完整装配**（内置优先 + 系统回退）。
///
/// 顺序：`ST_FONT_MONO`（环境变量显式指定）→ 内置 Fira Code → 平台候选链。
///
/// 为何 `ST_FONT_MONO` 仍排在内置之前：它是**用户显式指定**的字体，
/// “我就要这个”应当赢过产品默认（与 `--st-ui-font-scale` 听用户的口径一致）。
/// 它原本也排在内置之前，保留原有优先级，不让新功能静默推翻已有用法。
///
/// 为何内置排在系统候选之前：内置字体才是“全平台统一”的那个——
/// 系统字体只在它**加载失败**时兵底（嵌入字节损坏/裁剪后为空）。
/// 中文仍按既有规则回退正文档（Fira Code 不含汉字），那个逻辑不在这里。
[[nodiscard]] auto mono_face_chain() -> std::vector<FontFace> {
  std::vector<FontFace> chain;
  // 内置字体：通过 `from_bytes` 加载（不读盘）。失败不报错——
  // 等宽字体整体缺席只意味着“代码块回退正文字体仍可读”，不该拖垮字体栈。
  const auto bytes = embedded_mono_bytes();
  if (!bytes.empty()) {
    if (auto face = FontFace::from_bytes(bytes, "FiraCode-Regular"); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  // 系统候选：`ST_FONT_MONO` 已在候选表首位（若设了），所以直接接在后面。
  for (const auto& candidate : mono_font_candidates()) {
    if (auto face = load_face(candidate); face.has_value()) {
      chain.push_back(std::move(*face));
    }
  }
  return chain;
}

[[nodiscard]] auto size_key(float size) noexcept -> std::uint32_t {
  const float clamped = size < 1.0f ? 1.0f : size;
  return static_cast<std::uint32_t>(std::lround(clamped * 4.0f));
}

/// 亚像素光栅化的水平采样倍数（每个物理像素 3 个子像素：R/G/B）。
inline constexpr int kSubpixelColumns = 3;

/// 亚像素 scratch 的宽度上限（防荒诞字号把内存吃光；超出则该字形退回灰度——
/// 位图的 `format` 字段会随之写成 Grayscale，所以混合端不会按 3 通道去读）。
inline constexpr int kMaxSubpixelWidth = 4096;

/// Skia 的 `SK_MAX_SIZE_FOR_LCDTEXT`（`SkScalerContext.cpp:1159`）：超过该**物理字号**
/// 就不再走亚像素。Skia 注释原文："Beyond this size, LCD doesn't appreciably improve
/// quality, but it always cost more RAM and draws slower"。
inline constexpr float kMaxSizeForLcd = 48.0f;

/// Skia 模式的光栅化：横轴 `skia::kSamplesPerPixel` 采样 → 12 项三组 FIR → 分通道查表。
///
/// `scratch` 的尺寸是 `width × height`，其中 `width = out_width · supersample`：
/// 轮廓先在横向放大 `kSpp` 倍再整体乘 `supersample`。因此**每个输出像素横向占有
/// `kSpp · supersample` 个采样列**，必须先把它们聚成 `kSpp` 个才交给 FIR。
///
/// ⚠ 漏了这一步的后果（实测）：只读前 `kSpp` 个采样等于取到画布左侧 1/supersample，
/// 字形被水平压缩到左半边，且整行其余位置全空——1.5x DPI（supersample=2）上表现为
/// “字形只能看到左半边”、文字内容错乱。1x 下 supersample=1，故不会暴露。
///
/// 与其余模式的三个关键差异（都是 Skia 的语义，不是调参）：
///   1. **先滤波后映射**。其余模式先映射后滤波；Skia 把映射做在 FIR 之后的同一循环里
///      （`SkScalerContext.cpp:437-441`）。
///   2. **三通道各自查表**，且表由**文字色**选（`maskPreBlend.fR/fG/fB`）——
///      不是用整像素均值去反推同一个增益，也不是按覆盖率选桶。
///   3. 灰度路径取 `(r+g+b)/3` 再只查**绿**表。
/// 卷积用的系数表类型（与 `skia::kFirCoefficients` 同形）。
using FirCoeffs = std::array<std::array<std::uint32_t, skia::kFirTaps>, skia::kLcdPerPixel>;

/// 用**任意系数表**算一个输出像素的三通道 FIR 值。
///
/// 为何不直接用 `skia::fir_pixel`：那个函数绑定在两张 `constexpr` 表上
///（原版 / 窄核），而核宽需要**连续可调**。把卷积搬到这里，就能传入
/// 运行时插值出来的系数，同时给头文件的常量表做参照。
[[nodiscard]] auto fir_pixel_mixed(const std::uint8_t* src, int sample_width, int px,
                                   const FirCoeffs& coeffs) noexcept
    -> std::array<std::uint8_t, skia::kLcdPerPixel> {
  constexpr int kSpp = skia::kSamplesPerPixel;
  const int sample_x = px * kSpp;
  std::array<int, skia::kLcdPerPixel> acc{0, 0, 0};

  // ## 窗口跨 **3 个像素**（12 项）——这是必要的，不是历史包袱
  //
  // 我曾把窗口收窄到本像素的 4 个采样，想让斜笔“不被抹开”。结果相反：
  // 横向失去了信息交换，斜边变成「一个过渡像素都没有」的硬跳变
  // （实测 `l` 竖笔旁 45° 斜边：0 → 57 → 255，中间没有 180）。
  //
  // 真正的分辨率来源是**跨像素的采样融合**：`kSpp=4` 的横向采样在聚合后
  // 每像素只剩 1 个值，必须靠卷积把邻近采样拉回来才能形成渐变。
  //
  // 所以扩散要**控制**，不能取消——这靠系数的 σ，而不是窗口宽度。
  const int begin = sample_x - kSpp;
  const int first = begin < 0 ? 0 : begin;
  const int last = sample_x + 2 * kSpp < sample_width ? sample_x + 2 * kSpp : sample_width;
  for (int i = first; i < last; ++i) {
    const int coeff_index = i - begin;
    if (coeff_index < 0 || coeff_index >= skia::kFirTaps) continue;
    const int value = src[i];
    for (int c = 0; c < skia::kLcdPerPixel; ++c) {
      acc[static_cast<std::size_t>(c)] +=
          static_cast<int>(coeffs[static_cast<std::size_t>(c)]
                                 [static_cast<std::size_t>(coeff_index)]) *
          value;
    }
  }
  std::array<std::uint8_t, skia::kLcdPerPixel> out{};
  for (int c = 0; c < skia::kLcdPerPixel; ++c) {
    const int v = acc[static_cast<std::size_t>(c)] / 0x100;
    out[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(v < 255 ? v : 255);
  }
  return out;
}

/// **核宽插值**：在“窄核”与“原版 Skia 核”之间按 `t ∈ [0,1]` 取中间态。
///
/// `t = 0` → 窄核（`kFirCoefficientsNarrow`，σ≈0.90）
/// `t = 1` → 原版核（`kFirCoefficients`，σ≈1.67）
///
/// ## 为何是插值系数，而不是“两张位图再混”
///
/// 卷积是线性的：`t·(A*c) + (1-t)·(B*c) = (t·A + (1-t)·B)*c`。
/// 所以把**系数**先混好再卷积一次，与算两遍再混结果精确相等，
/// 但只花一遍的开销。
///
/// ## 为何不改头文件里那两张表
///
/// 核宽是**连续量**，用户会来回试。若每试一档就往头文件里加一张常量表，
/// 每次都要重编大半个工程。插值让“核宽”变成一个单精度旋钮：改 `.cpp` 的一个
/// 常量即可，也只重编一个单元。
/// **真子像素核**：三通道围绕同一中心、各偏 **0.125 像素**（0.5 采样）。
///
/// ## 为何是这个间距
///
/// 直接把字形位图的三通道覆盖率打出来（`l` 的竖笔）：
///
///   x=5: R 59% / G 91% / B 99%
///   x=6: R 91% / G 78% / B 48%
///
/// 也就是说“红墨在右格、蓝墨在左格”，**笔画被撑成了两格**，每格都不满。
/// 根因是三通道中心间距过大（旧窄核 R→B 差 2.66 采样 = 0.67 像素）：
/// 红与蓝分别落到相邻输出像素上，等于把一条竖笔摊成两条。
///
/// 真子像素的意图是**让一个输出像素内的三个子像素各采一点**，靠这点错位
/// 换取三分之一的横向分辨率；间距过大就变成几何错位了。
/// 实测 0.5 采样（0.125 像素）时三通道仍在同一格内，笔画不再分裂。
///
/// σ 取 0.75：比窄核（0.90）再紧一档，配合小间距让峰值更集中。
inline constexpr FirCoeffs kFirCoefficientsIdeal = {{
    // σ=1.2 采样（0.30px）、三通道间距 1.333 采样（1/3 像素）。
    //
    // ⚠ 关键是**重叠度**（三通道中心相距 1.333 采样时的相关系数）：
    //     σ=0.60 → 重叠 0.08（三通道几乎分离：笔画中心不是本色，而是三条细线，
    //                       叠加后发薄、彩边极重——实测用户直接判定“都不是本色了”）
    //     σ=1.20 → 重叠 0.54（当前）
    //     σ=1.67 → 重叠 0.29（Skia 原版，间距也更大）
    //
    // 重叠太低就失去“一个像素内的三个子像素共同合成一个白点”的语义，
    // 变成三条独立的彩色细线。0.5 左右是既保留本色、又有子像素定位的平衡点。
    {0x00, 0x01, 0x05, 0x1a, 0x43, 0x54, 0x35, 0x11, 0x03, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x01, 0x0a, 0x27, 0x4e, 0x4e, 0x27, 0x0a, 0x01, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x03, 0x11, 0x35, 0x54, 0x43, 0x1a, 0x05, 0x01, 0x00},
}};

/// **亮字专用**：σ 更窄（0.42），间距仍是 1/3 像素。
///
/// 暗底亮字的笔画在视觉上比白底深字更"胖"（亮色在暗背景上扩散感更强），
/// 用同一套核会显得发虚；收窄 σ 把响应压到约 1 采样的范围，让边界更利落。
/// 三通道间距仍是 1.333 采样（= 1/3 像素），所以子像素定位不受影响。
inline constexpr FirCoeffs kFirCoefficientsIdealLight = {{
    // 亮字侧：**非对称核**（峰值同位、尾巴不对称）。
    //
    // ## 为什么之前"颜色不对"
    //
    // 之前的做法是三个高斯**整体平移**（R 中心偏左、B 偏右）。后果是：
    // 笔画落在像素中心时，三通道的响应并不相等——实测 R:G:B = 159:226:159，
    // **绿色远高于红蓝**，所以中心不是纯白而是偏绿；同时整条笔画全程都在错位，
    // 边沿也一直带彩边。
    //
    // 这正是用户描述的"VSCode 中心白亮、边沿才是本色"的反面。
    //
    // ## 非对称核怎么解决
    //
    // 三通道的**主峰对齐在同一位置**（5.5 采样），只让一侧的尾巴更长：
    //   · R 的右尾长、左尾短；
    //   · B 的右尾短、左尾长；
    //   · G 两边对称。
    //
    // 于是：
    //   · 笔画中心三通道响应接近相等（实测 190:202:190）⇒ **合成纯白**；
    //   · 边缘处 R 与 B 的尾巴一长一短 ⇒ 左边缘偏青蓝、右边缘偏红，
    //     子像素定位的收益仍在，但只出现在真正需要它的过渡区。
    //
    // 实现：`sigma_l = σ(1−s)`、`sigma_r = σ(1+s)`，中心固定 5.5。
    //
    // ## σ 的选择（决定边缘粗细）
    //
    // σ 直接决定中间项（索引 4/7）的大小，也就是边缘过渡的宽度：
    //
    //   σ=0.85 → 中间项 51，中心 190:202:190（比色平衡，但边缘偏粗）
    //   σ=0.70 → 中间项 42，中心 209:226:209（当前）
    //   σ=0.60 → 中间项 32，中心 222:242:222（更紧，中心开始偏绿）
    //   σ=0.50 → 中间项 19，中心 237:252:237（过窄，G 明显突出）
    //
    // 收窄 σ 会同时抬高峰值（101→113），所以“变细”不必靠减墨补。
    // 但 σ 太小时三通道中心响应的差距会拉大（G 比 R/B 高），中心重新偏色。
    {0x00, 0x00, 0x00, 0x00, 0x01, 0x51, 0x80, 0x2a, 0x04, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x0f, 0x71, 0x71, 0x0f, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x04, 0x2a, 0x80, 0x51, 0x01, 0x00, 0x00, 0x00, 0x00},
}};

[[nodiscard]] auto mixed_fir_coefficients(float t, bool light_text, float strength) -> FirCoeffs {
  // **默认走真子像素核**（三通道严格偏 1/3 像素）。
  //
  // 它是 LCD 子像素渲染的本来面目：一个输出像素内的 R/G/B 三个物理子像素
  // 各自偏 1/3 像素采样，因此每个通道都能在自己的位置上打满（实测 `l` 的竖笔
  // 红通道达 100%），从而换取三分之一的横向分辨率。
  //
  // 旧核（`kFirCoefficientsNarrow`）的三通道中心间距是 0.44~0.67 像素，
  // **大于**物理子像素间距 0.33 像素——那不是子像素，是几何错位：
  // 红与蓝分别落到相邻输出像素上，一条竖笔被摊成两格、每格都不满。
  //
  // `ST_TEXT_FIR_IDEAL=0` 可退回按核宽插值的老路径（对照用）。
  static const bool use_ideal = [] {
    const auto value = fs::read_env("ST_TEXT_FIR_IDEAL");
    return !(value.has_value() && !value->empty() && *value == "0");
  }();
  if (use_ideal) {
    // **特效强度为 0（大字号）→ 直接用原版 Skia 核**，不做任何收窄。
    // 这是“大字号回归干净渲染”的一部分：笔画够宽时，收窄核只会让边缘发硬。
    if (strength <= 0.0f) return skia::kFirCoefficients;
    // 中间强度：在“原版核”与目标核之间按系数插值（卷积线性，混系数等价于混结果）。
    const FirCoeffs& target = light_text ? kFirCoefficientsIdealLight : kFirCoefficientsIdeal;
    if (strength >= 1.0f) return target;
    FirCoeffs blended{};
    for (std::size_t c = 0; c < skia::kLcdPerPixel; ++c) {
      for (std::size_t i = 0; i < skia::kFirTaps; ++i) {
        const auto from = static_cast<float>(skia::kFirCoefficients[c][i]);
        const auto to = static_cast<float>(target[c][i]);
        blended[c][i] = static_cast<std::uint32_t>(from + (to - from) * strength + 0.5f);
      }
    }
    return blended;
  }
  const float clamped = std::clamp(t, 0.0f, 1.0f);
  FirCoeffs out{};
  for (std::size_t c = 0; c < skia::kLcdPerPixel; ++c) {
    for (std::size_t i = 0; i < skia::kFirTaps; ++i) {
      const auto narrow = static_cast<float>(skia::kFirCoefficientsNarrow[c][i]);
      const auto wide = static_cast<float>(skia::kFirCoefficients[c][i]);
      out[c][i] = static_cast<std::uint32_t>(narrow + (wide - narrow) * clamped + 0.5f);
    }
  }
  return out;
}

[[nodiscard]] auto rasterize_skia_lcd(const std::vector<std::uint8_t>& samples,
                                      int sample_width, int out_width, int out_height,
                                      const skia::MaskGamma::PreBlend& preblend,
                                      const FirCoeffs& coeffs)
    -> std::vector<float> {
  std::vector<float> coverage(
      static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height) * 3, 0.0f);

  for (int y = 0; y < out_height; ++y) {
    for (int x = 0; x < out_width; ++x) {
      const auto rgb = fir_pixel_mixed(
          samples.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(sample_width),
          sample_width, x, coeffs);
      const std::size_t base =
          (static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) +
           static_cast<std::size_t>(x)) *
          3;
      // 三通道各查各的表（`SkScalerContext.cpp:437-441`）。
      // `preblend` 不可用时（linear：对比度 0 且 gamma 1）如实不施加校正。
      const std::uint8_t* const luts[3] = {preblend.r, preblend.g, preblend.b};
      for (int c = 0; c < 3; ++c) {
        const std::uint8_t raw = rgb[static_cast<std::size_t>(c)];
        const std::uint8_t mapped = (luts[c] != nullptr) ? luts[c][raw] : raw;
        coverage[base + static_cast<std::size_t>(c)] = static_cast<float>(mapped) / 255.0f;
      }
    }
  }
  return coverage;
}

/// Skia 模式的灰度光栅化：采样聚合 → FIR → `(r+g+b)/3` → 查**绿**表。
/// 采样口径与 `rasterize_skia_lcd` 完全相同（每像素 `kSpp · supersample` 列 × `supersample` 行）。
[[nodiscard]] auto rasterize_skia_gray(const std::vector<std::uint8_t>& samples,
                                       int sample_width, int out_width, int out_height,
                                       const skia::MaskGamma::PreBlend& preblend,
                                       const FirCoeffs& coeffs)
    -> std::vector<float> {
  constexpr int kSpp = skia::kSamplesPerPixel;
  (void)kSpp;
  std::vector<float> coverage(
      static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height), 0.0f);
  for (int y = 0; y < out_height; ++y) {
    for (int x = 0; x < out_width; ++x) {
      // 灰度路径：平均后只查绿表（Skia `SkScalerContext.cpp:430-435`）。
      // 绿表同样由**文字色**选（`maskPreBlend.fG`），不是由覆盖率选。
      const std::uint8_t* const lut = preblend.gray();
      const auto rgb = fir_pixel_mixed(
          samples.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(sample_width),
          sample_width, x, coeffs);
      const auto mean = static_cast<std::uint8_t>((rgb[0] + rgb[1] + rgb[2]) / 3);
      const std::uint8_t a = lut != nullptr ? lut[mean] : mean;
      coverage[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) +
               static_cast<std::size_t>(x)] = static_cast<float>(a) / 255.0f;
    }
  }
  return coverage;
}

}  // namespace

// —— FontStack ——

FontStack::FontStack(std::vector<FontFace> faces, std::vector<FontFace> mono_faces,
                     std::vector<FontFace> bold_faces)
    : faces_(std::move(faces)), mono_faces_(std::move(mono_faces)),
      bold_faces_(std::move(bold_faces)) {
  std::uint64_t fingerprint = 1469598103934665603ULL;
  for (const auto& face : faces_) {
    fingerprint ^= st::hash::fnv1a64(face.path());
    fingerprint *= 1099511628211ULL;
    fingerprint ^= static_cast<std::uint64_t>(face.face_index());
  }
  // 指纹要覆盖等宽库：字形缓存按指纹分桶，漏掉它会让两套字体互相污染。
  for (const auto& face : mono_faces_) {
    fingerprint ^= st::hash::fnv1a64(face.path());
    fingerprint *= 1099511628211ULL;
    fingerprint ^= static_cast<std::uint64_t>(face.face_index()) + 0x9E3779B9ULL;
  }
  fingerprint_ = fingerprint;
}

auto FontStack::system_default() -> Result<FontStack> {
  // 正文档 = 内置 Inter + Noto Sans（中文首选）+ 平台回退（见 `proportional_face_chain`）。
  std::vector<FontFace> faces = proportional_face_chain();
  std::string last_error = faces.empty() ? std::string("未找到可用系统字体") : std::string{};
  if (faces.empty()) {
    // 诊断信息仍要能指向“系统字体到底出了什么错”：逐档试一次只为取错误文本。
    for (const auto& candidate : font_candidates()) {
      auto face = load_face(candidate);
      if (!face) last_error = std::format("{}: {}", candidate.path, face.error().message);
    }
    return unexpected(ErrorCode::NotFound,
                      std::format("未找到可用系统字体（最后错误：{}）", last_error));
  }
  // 等宽库单独探测：失败只是"没有等宽"（代码块退化成正文字体仍可读），
  // 不该让整个字体栈失败——完全没字体才是什么都渲染不出来。
  std::vector<FontFace> mono_faces = mono_face_chain();
  // 粗体面单独探测：探不到也不算失败——此时粗体回退常规面，调用方可再用合成加粗补足。
  std::vector<FontFace> bold_faces = proportional_bold_face_chain();
  return FontStack(std::move(faces), std::move(mono_faces), std::move(bold_faces));
}

auto FontStack::from_files(const std::vector<std::string>& paths) -> Result<FontStack> {
  std::vector<FontFace> faces;
  for (const auto& path : paths) {
    FontCandidate candidate{path, false};
    auto face = load_face(candidate);
    if (!face) return forward_error(face.error());
    faces.push_back(std::move(*face));
  }
  if (faces.empty()) return unexpected(ErrorCode::Invalid, "字体列表为空");
  std::vector<FontFace> mono_faces = mono_face_chain();
  // 粗体面单独探测：探不到也不算失败——此时粗体回退常规面，调用方可再用合成加粗补足。
  std::vector<FontFace> bold_faces = proportional_bold_face_chain();
  return FontStack(std::move(faces), std::move(mono_faces), std::move(bold_faces));
}

auto FontStack::find_face(char32_t codepoint, FontRole role, bool bold) const -> const FontFace* {
  if (!bold || bold_faces_.empty()) return find_face(codepoint, role);
  // **按「常规链的那一档」去配粗体面**，而不是“粗体库里第一个有该码点的面”。
  //
  // 为什么必须配对（实测踩到，2026-10-04）：拉丁字体常覆盖少量 CJK 标点/兼容区，
  // 于是“粗体库里谁有该码点”会让 `segoeuib.ttf`（Segoe UI Bold）**接管中文字**——
  // 而它没有真正的汉字轮廓，整串中文渲染成**豆腐块**（实测「霜天概览」五字全成 U+FFFD）。
  // 正确做法与常规链同序：拉丁档 → 拉丁粗体，CJK 档 → CJK 粗体。
  for (std::size_t index = 0; index < faces_.size(); ++index) {
    if (!faces_[index].has_glyph(codepoint)) continue;
    if (index < bold_faces_.size() && bold_faces_[index].has_glyph(codepoint)) {
      return &bold_faces_[index];
    }
    break;  // 该档没有对应粗体面 → 回退常规链（宁可混排，不可缺字）
  }
  return find_face(codepoint, role);
}

auto FontStack::find_face(char32_t codepoint, FontRole role) const -> const FontFace* {
  if (role == FontRole::Monospace) {
    // 先等宽库，再回退正文档：汉字在多数等宽字体里没有，而代码块里的中文注释
    // 必须能显示——宁可混排，不可缺字。
    for (const auto& face : mono_faces_) {
      if (face.has_glyph(codepoint)) return &face;
    }
  }
  return find_face(codepoint);
}

auto FontStack::find_face(char32_t codepoint) const -> const FontFace* {
  for (const auto& face : faces_) {
    if (face.has_glyph(codepoint)) return &face;
  }
  return nullptr;
}

// —— TextRenderer ——

struct TextRenderer::Cache {
  mutable std::mutex mutex{};
  /// 字形位图缓存条目。
  /// 值用 `shared_ptr` 而非 `unique_ptr`——淘汰时仍持有该位图的调用方不受影响
  /// （曾因"插入后清空缓存 + 返回裸指针"导致 heap-use-after-free，ASan 实测定位）。
  struct GlyphEntry {
    std::shared_ptr<const GlyphBitmap> bitmap{};
    std::size_t bytes{0};                  ///< 位图内存估计（淘汰预算用）
    std::list<std::uint64_t>::iterator lru{};  ///< 指向 `lru_order` 中自己的位置
  };
  std::unordered_map<std::uint64_t, GlyphEntry> glyphs{};
  /// LRU 顺序：front = 最近使用。
  ///
  /// 旧实现超限时 `glyphs.clear()` 全清——CJK 大文档（>上限字形）滚动时
  /// 周期性"全清 → 全部重栅格化"造成帧尖峰。真 LRU 后淘汰是增量的。
  std::list<std::uint64_t> lru_order{};
  std::size_t glyph_bytes{0};
  /// 字形位图的命中/未命计数（可观测性：缓存策略是否正确只能用命中率证）。
  mutable std::size_t glyph_hits{0};
  mutable std::size_t glyph_misses{0};
  std::unordered_map<std::uint64_t, float> widths{};  ///< 文本宽度缓存（键：文本 + 字号档）
  /// `widths` 的 LRU 顺序（front = 最近使用）+ 反向索引（key → 它在链中的位置）。
  ///
  /// 为何从“超限全清”改成真 LRU（2026-10-18，实测驱动）：旧实现是
  /// `if (widths.size() > 4096) widths.clear();`——而**条目数上限与文档行数同量级**。
  /// 打开 5465 行的 DESIGN.md 后每行宽度都会进缓存，于是任何一次重算都会把整表清空、
  /// 下次全部重新整形：实测单帧 paint 从 4.5ms 涨到 **90ms**，用户感知就是“整页变卡”。
  /// 与字形位图缓存同构（那边早已改成 LRU，注释里还记着 CJK 大文档的同一类帧尖峰——
  /// 宽度缓存当时漏了）。
  ///
  /// 为何另存 `widths_pos`：LRU 命中时要把节点挤到队首，而 `std::list::remove`
  /// 是**线性扫**——32k 条目下每次命中都扫一遍，热路径会退化成 O(n)。
  /// 存迭代器后命中/插入/淘汰都是 O(1)。
  std::list<std::uint64_t> widths_lru{};
  std::unordered_map<std::uint64_t, std::list<std::uint64_t>::iterator> widths_pos{};
  /// 宽度缓存的条目上限（来自内存预算单点，与字形/整形缓存同口径）。
  const std::size_t kWidthsMaxEntries = st::memory::scale_entry_limit(32768U);
  /// 命中/未命计数（`width_cache_stats()` 读它）。
  ///
  /// 为何要在热路径上加两个整数：它们是“缓存策略是否退化成全清”的唯一
  /// 确定性观测量（当时试过“耗时比”，在负载波动的机器上不可靠）。开销两次自增。
  std::size_t width_hits{0};
  std::size_t width_misses{0};
  /// 整形结果缓存（键：文本 + 字号档 + role + 字体栈指纹，与 widths 同构）。
  ///
  /// 为什么值得缓存：`draw()` 每帧对每段文本重新整形（逐码点 face 查找 + 字距 +
  /// runs 向量分配）。静态界面的文字跨帧不变，重复整形是纯浪费（§4.3 声称的
  /// 「缓存：整形结果」此前并未实现）。
  struct ShapedEntry {
    std::shared_ptr<const ShapedText> text{};
    std::size_t bytes{0};
    std::list<std::uint64_t>::iterator lru{};
  };
  std::unordered_map<std::uint64_t, ShapedEntry> shaped{};
  std::list<std::uint64_t> shaped_lru{};
  std::size_t shaped_bytes{0};
  /// 上限来自**内存预算单点**（`st::memory`；`ST_MEM_BUDGET=low` 可声明式压缩）——
  /// 原先这些魔数散在各个模块里，"这个进程最多为缓存吃多少"得翻三个文件。
  /// 字段而非 `static constexpr`：预算档位在**构造期**读环境，需要是每实例的值
  ///（虽然当前进程内一致，但写死 constexpr 会把"随环境变"这件事又绑回去）。
  const std::size_t kShapedMaxBytes = st::memory::shaped_cache_bytes();
  /// 条目数上限（与宽度缓存对齐）。
  ///
  /// 为何从 4096 抬到同口径的上限（2026-10-18）：整形与宽度缓存都按**行**入缓存，
  /// 而 4096 这个数字与“正常文件的行数”同量级——超过它的文档会持续落于
  /// “插入一条→淘汰一条”的抖动区，每帧都在重新整形。实测 5465 行的 DESIGN.md
  /// 编辑时单帧 paint 90ms（同内容 546 行仅 11ms）。预算仍由
  /// `kShapedMaxBytes`（内存）卡住，抬条目数不会让内存失控。
  const std::size_t kShapedMaxEntries = st::memory::scale_entry_limit(32768U);
  /// 淘汰预算：按**内存**而不是条目数（字形位图大小差异极大——空白字形与 64px 汉字
  /// 差三个数量级；512 条目的旧上限对 16px 汉字只值 ~800 KiB，对 64px 却要 32 MiB）。
  const std::size_t kMaxBytes = st::memory::glyph_cache_bytes();
  /// 条目数硬上限（防小位图海量时的 map 开销）。
  const std::size_t kMaxEntries = st::memory::scale_entry_limit(32768U);
};

TextRenderer::TextRenderer(const FontStack& stack, float supersample)
    : stack_(&stack), supersample_(supersample < 1.0f ? 1.0f : supersample),
      cache_(std::make_unique<Cache>()) {
  // 加墨与锐度的**保底值**（与 `set_supersample` 同口径）：
  // 具体档位由宿主按主题明暗设定，环境变量覆盖也在那边统一处理——
  // 这里不重复读环境变量，否则“两处各自解析”迟早会不一致。
  //
  // 两者保底都取 `1.0` = **完全不变**：渲染器自己不预设任何观感取向，
  // 那样“改了主题/宿主参数却没生效”才容易被发现。
  stem_darkening_ = 1.0f;
  subpixel_sharpness_light_ = 1.0f;
  subpixel_sharpness_dark_ = 1.0f;
  // 彩色 emoji 同样留一个对照开关（`ST_TEXT_COLOR_EMOJI=0`）：彩色与单色是
  // 两种产品取向（单色跟主题色、彩色信息更丰富），得能一次切换对比。
  if (const auto value = fs::read_env("ST_TEXT_COLOR_EMOJI"); value.has_value()) {
    color_emoji_ = !(*value == "0" || *value == "off" || *value == "false");
  }
}

TextRenderer::~TextRenderer() = default;

auto glyph_class_of(char32_t codepoint) noexcept -> GlyphClass {
  if (codepoint >= U'0' && codepoint <= U'9') return GlyphClass::Digit;
  if ((codepoint >= U'A' && codepoint <= U'Z') || (codepoint >= U'a' && codepoint <= U'z')) {
    return GlyphClass::Letter;
  }
  // CJK 汉字：基本区 + 扩展 A + 兼容表意 + 扩展 B 及以上（代理对已在解码时合成一个码点）。
  if ((codepoint >= 0x4E00U && codepoint <= 0x9FFFU) ||
      (codepoint >= 0x3400U && codepoint <= 0x4DBFU) ||
      (codepoint >= 0xF900U && codepoint <= 0xFAFFU) ||
      (codepoint >= 0x20000U && codepoint <= 0x3FFFFU)) {
    return GlyphClass::Han;
  }
  return GlyphClass::Default;
}

void TextRenderer::set_supersample(float factor) {
  // 写配置与后台预热的读同受 `cache_->mutex` 保护（见 `glyph_bitmap` 的配置快照）。
  const std::scoped_lock lock(cache_->mutex);
  supersample_ = factor < 1.0f ? 1.0f : factor;
  // ## 这里是**切 DPI 的唯一入口**，但不该碰加墨
  //
  // `stem_darkening_` 的取值归宿主（`apply_theme_text_params`）按主题明暗定，
  // 而**物理字号补偿在 `glyph_bitmap` 里按 `size × supersample_` 现算**——
  // 两者都不需要在这里重置。
  //
  // ⚠ 这里曾经写过 `stem_darkening_ = 1.0f`，造成一个很难查的缺陷：
  // 启动时序是“构造 → apply_theme_text_params（设好 0.45）→ set_supersample
  // （冲回 1.0）”，于是**初始画面不加墨**；而手动切一次 DPI 会再走一遍
  // `apply_theme_text_params`，加墨又回来了——用户看到的就是
  // “初始太黑/太淡，切一下 DPI 就正常”。
  //
  // 锐度同理：不在切 DPI 时重置。它是宿主的旋钮（`ST_TEXT_SHARPNESS`），
  // 渲染器擅自写值会重现上面那个“切 DPI 后画面变了”的问题。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

auto TextRenderer::cache_entries() const noexcept -> std::size_t { return cache_->glyphs.size(); }

auto TextRenderer::ascent(float size) const -> float {
  if (stack_->empty()) return size * 0.8f;
  const FontMetrics& metrics = stack_->primary().metrics();
  const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
  return metrics.ascender / units * size;
}

auto TextRenderer::ink_metrics(std::string_view utf8, float size, FontRole role) const
    -> std::optional<InkMetrics> {
  if (stack_->empty() || utf8.empty() || size <= 0.0f) return std::nullopt;
  bool any = false;
  float above = 0.0f;
  float below = 0.0f;
  std::size_t index = 0;
  while (index < utf8.size()) {
    const Codepoint codepoint = decode_utf8(utf8, index);
    if (codepoint.bytes == 0) break;
    const FontFace* face = stack_->find_face(codepoint.value, role, false);
    if (face == nullptr) continue;
    const auto glyph = face->glyph_for(codepoint.value);
    // 无字形的码点（空格、无覆盖）不参与墨迹——它们本来就不画东西。
    if (!glyph || glyph->empty) continue;
    const FontMetrics& metrics = face->metrics();
    const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
    const float scale = size / units;
    above = std::max(above, glyph->bearing_y * scale);
    below = std::max(below, -glyph->ink_bottom * scale);
    any = true;
  }
  if (!any) return std::nullopt;
  return InkMetrics{above, std::max(below, 0.0f)};
}

auto TextRenderer::shaped_ascent(std::string_view utf8, float size, FontRole role) const -> float {
  if (stack_->empty() || utf8.empty()) return ascent(size);
  // **基线是“行的属性”，不是“token 的属性”**：取主字体量尺，与 `draw` 同源。
  //
  // `ShapedText::ascent` 就不能用：它是“这段文字用到的字体面里最大的 ascender”，
  // 中文字体比拉丁字体大得多（实测 15.87 vs 11.14）。编辑器**逐 token** 调 `draw`，
  // 若基线跟着 token 变，同一行里中文会比 `//` 画低 4.7px——用户报的
  // 「注释没有在行背景垂直居中」正是这个（截图里中文明显低于 `//`）。
  //
  // `draw` 那边也已统一到 `ascent(size)`（见那里的长注释）；两处必须**同一个量**，
  // 否则“几何按 A 算居中、绘制按 B 落笔”。
  (void)utf8;
  (void)role;
  return ascent(size);
}

auto TextRenderer::line_height(float size) const -> float {
  // **向上取整到整像素**。
  //
  // ## 为何必须取整（整条布局链都受它影响）
  //
  // 字体度量算出来的是小数：字号 15 在默认字体上是 **19.797**，字号 12 是 **15.838**。
  // 而 `Text::measure` 直接把它当高度，于是小数沿布局链一路传下去：
  // 实测 gallery 一屏 105 个节点里 **Text 的 43/64 个高度非整**，
  // 卡片（`88.315`）、面板（`913.320`）、侧栏撑杆（`368.964`）全部跟着带小数。
  //
  // 两个具体代价：
  // ① **基线落在半像素**⇒ 字形栅格化时被反馈到纵向上，竖笔发虚、发胖不一致；
  // ② 卡片上/下边界非整 ⇒ 1px 描边无法盖满一整行像素（`paint_box` 里已有
  //    “边框吸到整像素”的对策，但那是治标：真正的源头在这里）。
  //
  // ## 为何向上取整而不是四舍五入
  //
  // 行高是**容量**：向下取整会让多行文本的行间挤在一起（尤其 11px 小字，
  // 15.838→15 只剩 3.2px 行间距），而向上取整最多多 0.5px 留白，永远不会挤。
  // 这跟 `ceil` 在排版里的惯例一致。
  //
  // 注意：只对齐**行高**，不对齐字形位置——字形的 y 由基线决定，
  // 强制整像素会让基线随字号在小数上跳，反而破坏纵向节奏（见 `ascent` 的说明）。
  if (stack_->empty()) return std::ceil(size * 1.45f);
  const FontMetrics& metrics = stack_->primary().metrics();
  const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
  const float span = metrics.ascender - metrics.descender + metrics.line_gap;
  const float height = span / units * size;
  return std::ceil(height > size ? height : size * 1.2f);
}

auto TextRenderer::shape(std::string_view utf8, float size, FontRole role,
                       bool bold) const -> ShapedText {
  // 拷贝返回（公开 API 保持值语义）；缓存命中时省下的是整形本身，
  // 拷贝只是一次 runs 向量复制（远低于逐码点 face 查找 + 字距的开销）。
  return *shape_cached(utf8, size, role, bold);
}

auto TextRenderer::shape_cached(std::string_view utf8, float size, FontRole role,
                                bool bold) const
    -> std::shared_ptr<const ShapedText> {
  // **`bold` 必须进键**（与 `role`、`size` 同等）。
  //
  // `bold` 决定的是用哪个字体面（`shape_uncached` 里 `find_face(..., bold)`），
  // 而 `ShapedText::runs` 里存的是 **(face 指针, glyph id)** 对。两张面返回的
  // glyph id 是两个不同命名空间里的数：不进键的话，布局阶段先跑的
  // `measure_width()`（`bold` 默认 `false`）会把**常规面**的整形结果写成缓存条目，
  // 绘制阶段再用 `bold=true` 去取时命中同一条——于是 Bold 档拿到常规面的字形，
  // 「真粗体字体面」这条路径从未生效（实测 `tests/ui_text_weight_test.cpp` 的
  // Bold 墨量与 Regular 逐位相等，而它当时被当成“字体设计”解释掉了）。
  // 后果不只是“不变粗”：`(face, glyph)` 跨面混搭时取到的是另一张表的位图，
  // 即**字被换成另一个**（宽度不变、版面无差异，是那种最难查的“合法但错误的字”）。
  const std::uint64_t key = st::hash::fnv1a64(utf8) ^
                            (static_cast<std::uint64_t>(size_key(size)) << 32U) ^
                            (static_cast<std::uint64_t>(role) << 56U) ^
                            (bold ? std::uint64_t{1} << 60U : std::uint64_t{0}) ^
                            stack_->fingerprint();
  {
    const std::scoped_lock lock(cache_->mutex);
    if (const auto iterator = cache_->shaped.find(key); iterator != cache_->shaped.end()) {
      // 命中：提到 LRU 头部
      cache_->shaped_lru.splice(cache_->shaped_lru.begin(), cache_->shaped_lru,
                                iterator->second.lru);
      return iterator->second.text;
    }
  }
  auto shaped = std::make_shared<ShapedText>(shape_uncached(utf8, size, role, bold));
  const std::size_t bytes = shaped->runs.size() * sizeof(TextRun) + utf8.size() + 64;
  if (bytes <= cache_->kShapedMaxBytes) {  // 超大文本不入缓存（一跳进就会出现"刚插就淘汰"）
    const std::scoped_lock lock(cache_->mutex);
    while (!cache_->shaped_lru.empty() &&
           (cache_->shaped_bytes + bytes > cache_->kShapedMaxBytes ||
            cache_->shaped.size() >= cache_->kShapedMaxEntries)) {
      const std::uint64_t victim = cache_->shaped_lru.back();
      cache_->shaped_lru.pop_back();
      const auto iterator = cache_->shaped.find(victim);
      if (iterator == cache_->shaped.end()) continue;
      cache_->shaped_bytes -= iterator->second.bytes;
      cache_->shaped.erase(iterator);
    }
    cache_->shaped_lru.push_front(key);
    cache_->shaped_bytes += bytes;
    cache_->shaped.emplace(key, Cache::ShapedEntry{shaped, bytes, cache_->shaped_lru.begin()});
  }
  return shaped;
}

auto TextRenderer::shape_uncached(std::string_view utf8, float size, FontRole role,
                                 bool bold) const
    -> ShapedText {
  ShapedText shaped;
  if (stack_->empty() || utf8.empty() || size <= 0.0f) {
    shaped.line_height = line_height(size);
    shaped.ascent = ascent(size);
    return shaped;
  }
  // —— 先逐码点解出（face, 字形）候选 ——
  //
  // 拆成两趟是合字要求的：GSUB 的合字匹配看的是**字形序列**，而逐码点渲染
  // 只能看到当前一个。先解完再合，才能把 `👍` + 肤色 变成单个字形。
  struct Item {
    const FontFace* face{nullptr};
    GlyphId glyph{0};
    char32_t codepoint{0};
    bool no_face{false};  ///< 字体栈里没有覆盖该码点（按空格宽度占位）
    bool no_glyph{false}; ///< 覆盖但取不到字形
  };
  std::vector<Item> items{};
  {
    std::size_t index = 0;
    while (index < utf8.size()) {
      const Codepoint codepoint = decode_utf8(utf8, index);
      if (codepoint.bytes == 0) break;
      Item item{};
      item.codepoint = codepoint.value;
      item.face = stack_->find_face(codepoint.value, role, bold);
      if (item.face == nullptr) {
        item.no_face = true;
        items.push_back(item);
        continue;
      }
      const auto glyph = item.face->glyph_for(codepoint.value);
      if (!glyph) {
        item.no_glyph = true;
        items.push_back(item);
        continue;
      }
      item.glyph = glyph->id;
      items.push_back(item);
    }
  }
  // —— `ccmp` 单字替换（如 `uni2764` → 彩色基础字形）——
  for (Item& item : items) {
    if (item.no_face || item.no_glyph) continue;
    if (const auto composed = item.face->compose_single(item.glyph); composed.has_value()) {
      item.glyph = *composed;
    }
  }
  // —— `ccmp` 合字（emoji 序列靠它变成一个字形）——
  //
  // 只在**同一字体面**内合字（合字规则是按字体给的，跨面混排没有语义）。
  std::vector<Item> merged{};
  merged.reserve(items.size());
  for (std::size_t i = 0; i < items.size();) {
    const Item& head = items[i];
    if (head.no_face || head.no_glyph || !head.face->has_ligature(head.glyph)) {
      merged.push_back(head);
      ++i;
      continue;
    }
    // 收集同一 face 的连续候选字形（最多 32 个——足够所有已知 emoji 序列）。
    std::array<GlyphId, 32> candidates{};
    std::size_t available = 0;
    while (i + available < items.size() && available < candidates.size()) {
      const Item& next = items[i + available];
      if (next.face != head.face || next.no_face || next.no_glyph) break;
      candidates[available] = next.glyph;
      ++available;
    }
    const auto ligature = head.face->compose_ligature(
        std::span<const GlyphId>(candidates.data(), available));
    if (!ligature.has_value()) {
      merged.push_back(head);
      ++i;
      continue;
    }
    // 合成后的字形继承**首码点**（排版与字形类都看它；后面的码点只是修饰）。
    Item composed = head;
    composed.glyph = ligature->first;
    merged.push_back(composed);
    i += ligature->second;
  }
  items = std::move(merged);

  const FontFace* previous_face = nullptr;
  GlyphId previous_glyph = 0;
  float pen = 0.0f;
  float max_ascent = 0.0f;
  float max_descent = 0.0f;
  for (const Item& item : items) {
    const FontFace* face = item.face;
    if (face == nullptr) {
      // 无字体覆盖：按空格宽度占位（保证排版不塌陷）
      pen += size * 0.5f;
      previous_face = nullptr;
      continue;
    }
    const auto glyph = face->glyph(item.glyph);
    if (!glyph) {
      pen += size * 0.5f;
      previous_face = nullptr;
      continue;
    }
    // **变体选择符/连接符不占前进宽度**（见 `is_zero_width_mark`）：
    // 它们修饰邻字，字体却给了 1 em 的 advance；不拦的话 `❤️` 会被排成两个 emoji 宽。
    const float advance_scale = is_zero_width_mark(item.codepoint) ? 0.0f : 1.0f;
    const FontMetrics& metrics = face->metrics();
    const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
    float kerning = 0.0f;
    if (previous_face == face && previous_glyph != 0) {
      kerning = face->kerning(previous_glyph, glyph->id) / units * size;
    }
    pen += kerning;
    TextRun run;
    run.face = face;
    run.glyph = glyph->id;
    run.codepoint = item.codepoint;
    run.glyph_class = glyph_class_of(item.codepoint);
    run.x = pen;
    run.advance = advance_scale * glyph->advance / units * size;
    pen += run.advance;
    max_ascent = std::max(max_ascent, metrics.ascender / units * size);
    max_descent = std::max(max_descent, -metrics.descender / units * size);
    shaped.runs.push_back(run);
    previous_face = face;
    previous_glyph = glyph->id;
  }
  shaped.width = pen;
  shaped.ascent = max_ascent > 0.0f ? max_ascent : ascent(size);
  shaped.descent = max_descent;
  shaped.line_height = line_height(size);
  return shaped;
}

auto TextRenderer::measure_width(std::string_view utf8, float size, FontRole role) const -> float {
  if (utf8.empty()) return 0.0f;
  // 缓存键**必须带 role**：同一段文字在等宽/比例下的宽度不同，
  // 漏掉它会让代码块与正文互相污染（宽度随机对不上）。
  const std::uint64_t key = st::hash::fnv1a64(utf8) ^
                            (static_cast<std::uint64_t>(size_key(size)) << 32U) ^
                            (static_cast<std::uint64_t>(role) << 56U) ^ stack_->fingerprint();
  {
    const std::scoped_lock lock(cache_->mutex);
    if (const auto iterator = cache_->widths.find(key); iterator != cache_->widths.end()) {
      // 命中：移到 LRU 队首（用反向索引，O(1)；已在前头就不动）。
      if (cache_->widths_lru.front() != key) {
        cache_->widths_lru.splice(cache_->widths_lru.begin(), cache_->widths_lru,
                                  cache_->widths_pos[key]);
      }
      ++cache_->width_hits;
      return iterator->second;
    }
  }
  const float width = shape_cached(utf8, size, role)->width;
  {
    const std::scoped_lock lock(cache_->mutex);
    // **增量淘汰而非全清**（2026-10-18 修，见 `widths_lru` 的注释）。
    //
    // 旧写法 `if (size > 4096) clear();` 在“行数 > 4096”的文档上是灾难：
    // 每次新增一条就可能触发一次全清，而随后的重建又要把所有行重新整形。
    // 实测：5465 行的 DESIGN.md 编辑时单帧 paint 90ms（同内容 546 行仅 11ms）。
    //
    // 现在：超限时只淘汰 LRU 尾部（一条一条淘，直到回到上限之下）。
    while (cache_->widths.size() >= cache_->kWidthsMaxEntries &&
           !cache_->widths_lru.empty()) {
      const std::uint64_t oldest = cache_->widths_lru.back();
      cache_->widths_lru.pop_back();
      cache_->widths.erase(oldest);
      cache_->widths_pos.erase(oldest);
    }
    // 新条目同时入 map 与 LRU 队首（若键已存在，先从链上摘掉旧位置）。
    if (const auto where = cache_->widths_pos.find(key); where != cache_->widths_pos.end()) {
      cache_->widths_lru.erase(where->second);
    }
    cache_->widths_lru.push_front(key);
    cache_->widths_pos[key] = cache_->widths_lru.begin();
    cache_->widths[key] = width;
    ++cache_->width_misses;
  }
  return width;
}

auto TextRenderer::glyph_cache_stats() const -> std::pair<std::size_t, std::size_t> {
  const std::scoped_lock lock(cache_->mutex);
  return {cache_->glyph_hits, cache_->glyph_misses};
}

auto TextRenderer::glyph_cache_entries() const -> std::size_t {
  const std::scoped_lock lock(cache_->mutex);
  return cache_->glyphs.size();
}

auto TextRenderer::width_cache_stats() const -> std::pair<std::size_t, std::size_t> {
  const std::scoped_lock lock(cache_->mutex);
  return {cache_->width_hits, cache_->width_misses};
}

auto TextRenderer::measure(std::string_view utf8, float size, FontRole role) const -> math::Size {
  return math::Size{measure_width(utf8, size, role), line_height(size)};
}

auto TextRenderer::advance_of(char32_t codepoint, float size, FontRole role) const -> float {
  if (stack_->empty()) return size * 0.5f;
  const FontFace* face = stack_->find_face(codepoint, role);
  if (face == nullptr) return size * 0.5f;
  auto glyph = face->glyph_for(codepoint);
  if (!glyph) return size * 0.5f;
  const FontMetrics& metrics = face->metrics();
  const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
  return glyph->advance / units * size;
}

auto TextRenderer::cursor_x(std::string_view utf8, float size, std::size_t codepoint_index) const
    -> float {
  const std::string_view prefix = utf8_slice(utf8, 0, codepoint_index);
  return measure_width(prefix, size);
}

auto TextRenderer::index_at_x(std::string_view utf8, float size, float local_x) const -> std::size_t {
  const std::size_t total = utf8_length(utf8);
  if (local_x <= 0.0f) return 0;
  float pen = 0.0f;
  std::size_t index = 0;
  while (index < total) {
    const std::string_view slice = utf8_slice(utf8, index, 1);
    const float advance = measure_width(slice, size);
    if (local_x < pen + advance * 0.5f) return index;
    pen += advance;
    ++index;
  }
  return total;
}

/// 淘汰超出预算的条目（**调用方须持有锁**，且在插入之前调用）。
///
/// 按 LRU 从尾部逐出；预算按字节（见 `cache_->kMaxBytes`）。
/// `incoming_bytes` 是即将插入条目的内存量——先腾出它的位置再插入，
/// 保持"先淘汰、后插入"的顺序（反过来曾出现"插入后清空"把新位图一起销毁，
/// `return slot.get()` 返回悬垂指针，ASan 实测 heap-use-after-free）。
void TextRenderer::trim_cache(std::size_t incoming_bytes) const {
  while (!cache_->lru_order.empty() &&
         (cache_->glyph_bytes + incoming_bytes > cache_->kMaxBytes ||
          cache_->glyphs.size() >= cache_->kMaxEntries)) {
    const std::uint64_t victim = cache_->lru_order.back();
    cache_->lru_order.pop_back();
    const auto iterator = cache_->glyphs.find(victim);
    if (iterator == cache_->glyphs.end()) continue;
    cache_->glyph_bytes -= iterator->second.bytes;
    cache_->glyphs.erase(iterator);
  }
}

void TextRenderer::set_subpixel(bool enabled) noexcept {
  const std::scoped_lock lock(cache_->mutex);
  subpixel_ = enabled;
}

void TextRenderer::set_coverage_contrast(float contrast) noexcept {
  const float clamped = std::clamp(contrast, 0.0f, 1.0f);
  // 写配置（含提前返回路径）与后台预热的读同受 `cache_->mutex` 保护。
  const std::scoped_lock lock(cache_->mutex);
  if (clamped == coverage_contrast_) return;
  coverage_contrast_ = clamped;
  // 对比度改的是**位图内容**（不同 LUT），旧位图必须作废。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_coverage_gamma(float gamma) noexcept {
  // 上界 4 是**护栏**：Skia 的 `SK_GAMMA_EXPONENT` 是浮点常量，实际有意义的是
  // sRGB(0) / 线性(1) / 幂函数三档。过大的值会把 LUT 推到纯白/纯黑两端
  // （中间调全失），表现为“文字只剩一圈边”——那不是可用的档位。
  const float clamped = std::clamp(gamma, 0.0f, 4.0f);
  const std::scoped_lock lock(cache_->mutex);
  if (clamped == coverage_gamma_) return;
  coverage_gamma_ = clamped;
  // 与对比度同理：换 gamma = 换 LUT = 换位图，旧条目必须作废。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_coverage_post_gamma(float gamma) noexcept {
  // 下界 1.0：小于 1 是「加实」方向，而那条路在 LUT 里已经有对比度可走；
  // 上界 3 是护栏（3 以上笔画会细到断线，不是可用档位）。
  const float clamped = std::clamp(gamma, 1.0f, 3.0f);
  const std::scoped_lock lock(cache_->mutex);
  if (clamped == coverage_post_gamma_) return;
  coverage_post_gamma_ = clamped;
  // 后置曲线同样改位图内容，旧条目必须作废。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_stem_darkening(float exponent) noexcept {
  // 取值范围 `[0.05, 2.0]`，**中心 1.0 = 关闭**：
  //   · `< 1.0` → 加墨（抬高中间调，笔画变实）
  //   · `= 1.0` → 不做任何事
  //   · `> 1.0` → **减墨**（压低中间调，笔画变轻）
  //
  // 两个方向的曲线不同（见 `glyph_bitmap` 里的施加处），但参数同一套刻度：
  // 加墨用 `1-(1-c)^(1/k)`，减墨用 `c^k`——两者在 `k=1` 处重合且连续。
  //
  // 下界 0.05：再小会把 50% 覆盖率推到 1.0，整字变纯黑块（不是“加墨”而是否掉灰阶）。
  // 上界 2.0：再大笔画会细到断线，不是可用档位。
  const float clamped = std::clamp(exponent, 0.05f, 2.0f);
  const std::scoped_lock lock(cache_->mutex);
  if (clamped == stem_darkening_) return;
  stem_darkening_ = clamped;
  // 加墨改的是**位图内容**，与对比度/gamma 同理：旧条目必须作废。
  // 漏了会让新旧强度混用（位图按强度分键，但旧键的条目还占着缓存预算）。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_subpixel_sharpness(float light, float dark) noexcept {
  const float clamped_light = std::clamp(light, 0.0f, 1.0f);
  const float clamped_dark = std::clamp(dark, 0.0f, 1.0f);
  const std::scoped_lock lock(cache_->mutex);
  if (clamped_light == subpixel_sharpness_light_ && clamped_dark == subpixel_sharpness_dark_) {
    return;
  }
  subpixel_sharpness_light_ = clamped_light;
  subpixel_sharpness_dark_ = clamped_dark;
  // 核宽改的是 FIR 核的输出，同样是**位图内容**——旧条目必须作废。
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

auto TextRenderer::glyph_bitmap_of(char32_t codepoint, float pixel_size, FontRole role,
                                    int embolden_steps, bool bold, std::uint32_t text_color) const
    -> std::shared_ptr<const GlyphBitmap> {
  return glyph_bitmap_of_phase(codepoint, pixel_size, 0, 0, role, embolden_steps, bold,
                               text_color);
}

auto TextRenderer::glyph_bitmap_of_phase(char32_t codepoint, float pixel_size, int subpixel_x,
                                         int subpixel_y, FontRole role, int embolden_steps,
                                         bool bold, std::uint32_t text_color) const
    -> std::shared_ptr<const GlyphBitmap> {
  const FontFace* face = stack_->find_face(codepoint, role, bold);
  if (face == nullptr) return nullptr;
  const auto id = face->glyph_index(codepoint);
  if (!id.has_value()) return nullptr;
  return glyph_bitmap(*face, *id, pixel_size, embolden_steps, glyph_class_of(codepoint), subpixel_x,
                      subpixel_y, text_color);
}

/// 合成加粗的步数换算：把物理像素半径换成**当前模式下的采样格步数**。
///
/// 采样格 = 一次叠填位移的最小有效量。水平方向的采样密度在两种模式下不同：
/// 灰度是 `supersample`（1 物理像素 / supersample），亚像素是 `3 × supersample`
/// （每物理像素三个子像素）。按采样格取整才能保证位移真的生效
/// （否则会被栅格化取整吃成 0——症状是「字重档位看起来没有任何区别」）。
auto TextRenderer::embolden_steps(float pixel_radius) const noexcept -> int {
  // **合成加粗已禁用**（本框架的硬性取向，见 `st/ui/text/text_port.hpp` 的 `embolden_radius`）。
  //
  // 在**渲染器这一层**再拦一次，而不是只靠上层的 `embolden_radius` 返回 0：
  // 上层是可以被绕过的（裁云/镂月就曾各自硬编码 `size/20.0f` 直接传给端口）。
  // 一旦有人再绕开，这里会静默地不加粗——症状是“粗体没生效”，
  // 而不是“粗体很糊”——前者好查，后者会被当成字体问题查很久。
  (void)pixel_radius;
  return 0;
}

auto TextRenderer::glyph_bitmap(const FontFace& face, GlyphId glyph, float pixel_size,
                                int embolden_steps, GlyphClass glyph_class, int subpixel_x,
                                int subpixel_y, std::uint32_t text_color) const
    -> std::shared_ptr<const GlyphBitmap> {
  // `glyph_class` 不参与位图生成：Skia 管线按**文字色**选 LUT，不按字形类分档
  // （保留签名是为了调用方不必改动）。
  (void)glyph_class;
  const std::uint32_t size_bucket = size_key(pixel_size);
  const int steps = std::clamp(embolden_steps, 0, TextRenderer::kMaxEmboldenSteps);
  // —— 配置快照（**锁内一次取全**）——
  // 预热现在跑在**后台线程**（`Application` 的 `warm_codepoint` 可以从任意线程调），
  // 而主线程会在切主题/切 DPI 时调 `set_*` 写下面这些配置字段。
  // 旧写法在锁外逐个读 `supersample_` / `coverage_contrast_` ...，与 `set_*` 的写
  // 构成数据竞争（且同一张位图的键与内容可能取自不同配置，拼出一份错的位图）。
  // 现在全部从这一次锁内快照读，`set_*` 也改成**锁内写**。
  struct ConfigSnap {
    float supersample;
    bool subpixel;
    float sharpness_light;
    float sharpness_dark;
    float contrast;
    float gamma;
    float post_gamma;
    float darkening;
  };
  ConfigSnap cfg{};
  {
    const std::scoped_lock lock(cache_->mutex);
    cfg.supersample = supersample_;
    cfg.subpixel = subpixel_;
    cfg.sharpness_light = subpixel_sharpness_light_;
    cfg.sharpness_dark = subpixel_sharpness_dark_;
    cfg.contrast = coverage_contrast_;
    cfg.gamma = coverage_gamma_;
    cfg.post_gamma = coverage_post_gamma_;
    cfg.darkening = stem_darkening_;
  }
  // 缓存键 = 逐字段 FNV-1a 混合，而不是"移位后 XOR 拼装"。
  //
  // 两者看起来等价，实际不然：XOR 拼装**只有位段互不重叠**时才等价于元组，
  // 一旦重叠（或字段被移出 64 位）不同的 (face, glyph, size) 就会落到同一个键，
  // 症状是**取到别人的字形**——字宽不变（CJK 全角等宽）、肉眼看到的就是"字变了"。
  // 混合式写法对任意位宽的字段都安全，也不需要人肉核对位段。
  const auto mix = [](std::uint64_t seed, std::uint64_t value) noexcept -> std::uint64_t {
    return (seed ^ value) * 1099511628211ULL;
  };
  const auto supersample_bucket =
      static_cast<std::uint64_t>(std::lround(cfg.supersample * 8.0f));
  // 渲染模式**必须进键**：灰度与亚像素的覆盖率位图排布不同（1 项/像素 vs 3 项/像素），
  // 混用等于按错误长度解读（表现是"字缺一块"或"字整片消失"，且只在切换模式的那一刻出现）。
  //
  // **大字号自动关亚像素**（Skia 的 `SK_MAX_SIZE_FOR_LCDTEXT = 48`，见
  // `SkScalerContext.cpp:1156-1176`）：超过该字号时亚像素的提升不可觉察，
  // 却总是更占内存、画得更慢。
  const bool lcd = cfg.subpixel && pixel_size < kMaxSizeForLcd;

  // ## 特效强度：随字号**平滑关掉**所有观感修正
  //
  // 小字号需要子像素、加墨、窄核这些补偿，因为一个笔画只有 1~2 物理像素。
  // 字号大了之后，这些补偿从“帮助”变成“干扰”——笔画自己立得住，再加墨就偏粗、
  // 窄核就偏硬、子像素带来不必要的彩边。
  //
  // 所以用一条统一的强度曲线，让**所有特效随字号一起淡出**：
  //
  //   物理字号 ≤ 16px  → 1.0（全特效）
  //   16 ~ 40px        → 线性降到 0
  //   ≥ 40px           → 0（纯原版渲染：无加墨、原版核、灰度抗锯齿）
  //
  // 为何用“连续淡出”而不是阈值：硬切会在阈值附近让同一段文字里
  // 不同字号的字符观感突变（标题 + 正文混排时很明显）。
  constexpr float kEffectFullSize = 16.0f;   // 此字号及以下：全特效
  constexpr float kEffectNoneSize = 40.0f;   // 此字号及以上：无特效
  const float effect_strength =
      pixel_size <= kEffectFullSize
          ? 1.0f
          : std::clamp((kEffectNoneSize - pixel_size) / (kEffectNoneSize - kEffectFullSize),
                       0.0f, 1.0f);
  // **核宽**：`subpixel_sharpness_` 当连续旋钮用，`0` = 最窄、`1` = 原版 Skia。
  //
  // 中间值走“系数插值”（见 `mixed_fir_coefficients`）：卷积是线性的，
  // 先把两张表的系数混好再卷一次，与算两遍再混结果精确相等但只花一遍开销。
  //
  // 这样核宽可**连续调**，而且每次只想改观感不必往头文件里加常量表。
  // **实际文字色 → 感知亮度**：浓度与核宽都靠它分流（两处判据必须同源，
  // 否则会出现“墨量变了但核宽没变”这类不一致）。
  const auto to_linear_luma = [](std::uint32_t rgb) noexcept -> float {
    const auto channel = [](std::uint32_t v) noexcept -> float {
      const float c = static_cast<float>(v) / 255.0f;
      return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * channel((rgb >> 16U) & 0xFFU) + 0.7152f * channel((rgb >> 8U) & 0xFFU) +
           0.0722f * channel(rgb & 0xFFU);
  };
  const float perceptual_luma =
      std::pow(std::clamp(to_linear_luma(text_color), 0.0f, 1.0f), 1.0f / 2.2f);
  const bool light_text = perceptual_luma >= 0.5f;

  // **核宽**：亮字/暗字各一档（`0` = 最窄、`1` = 原版 Skia），中间值按系数插值
  //（见 `mixed_fir_coefficients`）。卷积是线性的，先把两张表的系数混好再卷一次，
  // 与算两遍再混结果精确相等但只花一遍开销。
  //
  // **随字号淡出**：`effect_strength` 为 0 时直接取 `1.0`（原版 Skia 核），
  // 等于“大字号不做任何核调整”。
  const float base_sharpness =
      light_text ? cfg.sharpness_light : cfg.sharpness_dark;
  const float sharpness_now = 1.0f - (1.0f - base_sharpness) * effect_strength;
  // 核宽改的是位图内容，**必须进缓存键**（见下面的 `sharpness_bucket`）。
  const FirCoeffs fir_coeffs = mixed_fir_coefficients(sharpness_now, light_text, effect_strength);
  // **对比度进键**：它改的是位图映射（不同 contrast = 不同 LUT = 不同位图）。
  const auto contrast_bucket =
      static_cast<std::uint64_t>(std::lround(cfg.contrast * 100.0f));
  // **gamma 也必须进键**：它同样改 LUT（见 `set_coverage_gamma`）。
  // 漏了就重现“切主题后字重不变”的假象：暗底换了 gamma，但命中的是亮底那份位图。
  const auto gamma_bucket = static_cast<std::uint64_t>(std::lround(cfg.gamma * 100.0f));
  // 后置 gamma 同样进键（它改的是位图内容）。同为 Centi 粒度：
  // 低于 0.01 的变化不可能肉眼分辨，但必须**分开缓存**（否则切档看不出变化）。
  const auto post_gamma_bucket =
      static_cast<std::uint64_t>(std::lround(cfg.post_gamma * 100.0f));
  // **亚像素相位也必须进键**：同一字形的 4 个相位是**不同位图**（边缘相位不同），
  // 混用等于把上一个相位的位图当这个用——症状是"某些字突然变模糊/变锐"。
  // 按 Skia 的 `SkPackedGlyphID` 语义：它把亚像素位置直接编进字形 ID。
  const auto subpixel_bucket = static_cast<std::uint64_t>(std::clamp(subpixel_x, 0, 3)) * 4U +
                               static_cast<std::uint64_t>(std::clamp(subpixel_y, 0, 3));
  // —— 文字色的**亮度桶**必须进键（2026-12-03 修）——
  //
  // Skia 的覆盖率校正表是**按文字色挑**的（`SkTMaskGamma::preBlend`：
  // 桶 = 通道值 >> 5，三通道各一桶）。于是同一字形在深色/浅色文字下
  // 是**两份不同的位图**（桶 0 与桶 7 的表在 a=128 相差 91 vs 188）。
  //
  // 不进键的后果：先画深色文字把位图存进缓存，再画浅色文字**白白拿到深色的那份**
  // （主题暗亮切换、选中文本反色都会造成同字形双色共存）。
  //
  // 粒度取**每通道 3 bit**（与 Skia 的 `SkTMaskGamma<3,3,3>` 同桶），拼成一个 9 bit 字段。
  // 不用完整 24 bit：桶内两个颜色共用的就是同一套表，分开缓存只是浪费内存。
  const auto luminance_bucket =
      static_cast<std::uint64_t>(((text_color >> 16U) & 0xFFU) >> 5U) |
      (static_cast<std::uint64_t>(((text_color >> 8U) & 0xFFU) >> 5U) << 3U) |
      (static_cast<std::uint64_t>((text_color & 0xFFU) >> 5U) << 6U);
  // **合成加粗步数必须进键**：它是同一字形的不同笔画宽度版本，
  // 混用等于把 Regular 的位图当成 SemiBold 的（症状："字重一会儿生效一会儿不生效"）。
  //
  // **笔画加墨也必须进键**（同理由）：它改变的是位图内容，不是绘制方式；
  // 漏了会让新旧强度混用——症状是“部分字锐、部分字糊”。
  const auto darkening_bucket = static_cast<std::uint64_t>(std::lround(cfg.darkening * 100.0f));
  // **核宽也必须进键**（同上理由）：它改的是卷积系数 ⇒ 位图内容。
  // 用实际选中的那一档（按文字色分流后的值），这样同一个字形在亮/暗两侧
  // 各有一份位图，互不复用。
  const auto sharpness_bucket =
      static_cast<std::uint64_t>(std::lround(sharpness_now * 1000.0f));
  std::uint64_t key = st::hash::fnv1a64(face.path());
  for (const std::uint64_t field :
       {static_cast<std::uint64_t>(face.face_index()), static_cast<std::uint64_t>(glyph),
        static_cast<std::uint64_t>(size_bucket), supersample_bucket, contrast_bucket,
        gamma_bucket, post_gamma_bucket, lcd ? std::uint64_t{1} : std::uint64_t{0},
        static_cast<std::uint64_t>(steps), subpixel_bucket, luminance_bucket,
        darkening_bucket, sharpness_bucket}) {
    key = mix(key, field);
  }
  {
    const std::scoped_lock lock(cache_->mutex);
    if (const auto iterator = cache_->glyphs.find(key); iterator != cache_->glyphs.end()) {
      // 命中：提到 LRU 头部（真 LRU——被复用的字形永远不会被"周期性全清"波及）
      cache_->lru_order.splice(cache_->lru_order.begin(), cache_->lru_order,
                               iterator->second.lru);
      ++cache_->glyph_hits;
      return iterator->second.bitmap;
    }
  }

  {
    const std::scoped_lock lock(cache_->mutex);
    ++cache_->glyph_misses;
  }
  const auto t_bitmap0 = std::chrono::steady_clock::now();
  const FontMetrics& metrics = face.metrics();
  const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
  const float effective_size = static_cast<float>(size_bucket) / 4.0f;
  // ## 采样密度**向上取整**，不能 `lround`
  //
  // `supersample_` 是**真实浮点缩放**（Windows 的 125% 就是 1.25），而垂直采样数
  // 只能是整数。旧代码用 `lround`：1.25 会变成 **1**——于是字号按 1.25 倍算
  //（`size_bucket` 来自 `pixel_size = size × 1.25`）、采样却只有 1x，
  // **覆盖率精度不足以表现出那个放大后字形的细节**，笔画被摊成一片灰。
  //
  // 而手动切一次 DPI 后缩放变成 1.5/2.0 → `lround` 得 2，采样翻倍、画面立刻变干净。
  // 这正是用户报的“1.25x 初始太黑，切一下 DPI 又很好”。
  //
  // 向上取整的代价是内存（超采样²）与光栅化时间，但**正确性优先**：
  // 宁可多采一点，也不要“声明了缩放却没按那个密度采样”。
  const int supersample = std::max(1, static_cast<int>(std::ceil(cfg.supersample - 0.001f)));
  // —— Skia 的校正表（`SkTMaskGamma<3,3,3>`）——
  //
  // 参数取 Skia 的量化口径（gamma 2.6 定点、contrast 8bit），建表用**量化后**还原的值，
  // 否则与 Skia 差一档。contast 用 `coverage_contrast_`（默认 `SK_GAMMA_CONTRAST` = 0.5），
  // gamma 用 `coverage_gamma_`（默认 `kDefaultGamma` = 0，即 sRGB）。
  //
  // 两个旋钮的**作用面不重叠**：对比度经 `adjustedContrast = contrast·linDst`
  // 在暗底衰减到零，而 gamma 在暗底上作用显著——所以“亮底加实”与“暗底减薄”
  // 用的是不同旋钮，互不干扰（实测数据见 `set_coverage_gamma` 的注释）。
  const skia::MaskGamma skia_gamma = skia::MaskGamma::build(
      skia::external_contrast(skia::internal_contrast(cfg.contrast)),
      skia::external_gamma(skia::internal_gamma(cfg.gamma)));
  // ⚠ 挑表用**文字色**，不是覆盖率（Skia `SkScalerContext.cpp:173` →
  // `SkMaskGamma.h:237`）。按覆盖率选桶会把校正的“方向性”彻底弄丢：
  // 同一字形随边缘浓淡去查 8 张语义互斥的表，边缘中间调被抽走。
  const skia::MaskGamma::PreBlend preblend = skia_gamma.preblend(text_color);
  const float scale = effective_size * static_cast<float>(supersample) / units;
      auto bitmap = std::make_shared<GlyphBitmap>();
  bitmap->cache_key = key;   // 稳定身份 = 上面那份缓存键（与内存地址无关）
  // 通道布局先按当前模式写好；下面若因尺寸护栏退回灰度，这里会同步改掉
  // （blend 端读的是**位图自带的** format，不是渲染器的当前模式，所以两者必须一致）。
  bitmap->format = lcd ? raster::CoverageFormat::Lcd : raster::CoverageFormat::Grayscale;
  auto outline = face.glyph_outline(glyph);
  const bool blank = !outline || outline->is_empty();

  if (!blank) {
    // 字体单位（y 向上）→ 物理像素（y 向下，笔位为原点）。
    // `horizontal`：亚像素模式下水平坐标再乘 3——同一份几何、两种采样密度。
    const auto build_path = [&outline, scale](float horizontal) {
      math::Path path;
      const auto map_point = [scale, horizontal](math::Point point) noexcept -> math::Point {
        return math::Point{point.x * scale * horizontal, -point.y * scale};
      };
      for (const auto& command : outline->commands()) {
        switch (command.kind) {
          case math::PathCommand::Kind::MoveTo:
            path.move_to(map_point(command.p1));
            break;
          case math::PathCommand::Kind::LineTo:
            path.line_to(map_point(command.p1));
            break;
          case math::PathCommand::Kind::QuadTo:
            path.quad_to(map_point(command.p1), map_point(command.p2));
            break;
          case math::PathCommand::Kind::CubicTo:
            path.cubic_to(map_point(command.p1), map_point(command.p2), map_point(command.p3));
            break;
          case math::PathCommand::Kind::Close:
            path.close();
            break;
        }
      }
      return path;
    };
    // —— 亚像素相位（Skia 的 `SkPackedGlyphID` 语义）——
    //
    // 相位是**轮廓在物理像素网格内的相对位置**（0/4 ~ 3/4 物理像素）。
    // 实现方式是平移轮廓，但必须同时保证两条不变式：
    //   ① 位图尺寸不随相位变（网格稳定——排版与缓存都靠它）；
    //   ② 落点仍按整像素（相位已由位图本身承担）。
    //
    // 实测踩到过：只平移轮廓，`floor(bounds)` 在相位 ≥ 3/4 时进位，
    // 位图宽高跟着变 1 像素——`dpi_text_rasterizes_at_physical_resolution`
    // 的“逻辑包围盒跨 DPI 一致”当场变红（差 8 像素）。
    //
    // 修法：**把相位偏移并入包围盒计算之前**，但位图尺寸仍从**未平移**轮廓的
    // 网格推得（即相位不影响网格），平移量只作用在轮廓上。
    const float phase_x = static_cast<float>(std::clamp(subpixel_x, 0, 3)) / 4.0f;
    const float phase_y = static_cast<float>(std::clamp(subpixel_y, 0, 3)) / 4.0f;
    const math::Path transformed = build_path(1.0f);

    // 包围盒**必须在拟合之前算**：拟合会把墨迹边界推到新的整数位置，
    // 于是 `floor`/`ceil` 的结果可能差 1px——位图尺寸随“拟合开关”跳变，
    // 就是“开一下同一个字就挪了半像素”的来源。**网格稳定是硬不变式**
    // （排版与缓存都靠它），所以网格取自未拟合的轮廓。
    //
    // **位图原点必须锢定物理像素边界**（本函数里最容易被忽略的一条硬约束）。
    // 坐标处在**超采样空间**（1 物理像素 = `supersample` 单位）：若原点只是
    // `floor(bounds) - padding`，它就落在采样单位上，而 `supersample > 1` 时
    // 它多半**不是** `supersample` 的整数倍——后果有两个，都不是小事：
    // ① 输出像素 x 平均的是采样列 `[x·ss, (x+1)·ss)`，当原点错半个物理像素时
    //    这个窗口**横跨两个物理像素**，等于把墨迹向水平方向糊开；
    // ② `offset_x = min_x / supersample` 是整数截断（向零），负的奇数原点会与
    //    `floor` 差 1，位图落点再错一像素。
    // 症状：同一字形的锐度随字号**奇偶交替**（实测「三」在 21.5px 的中间调占比
    // 1.788、22.0px 只有 0.037），且与抗锯齿模式、网格拟合全都无关——
    // 所以它必须在这里修，而不是在拟合里修。
    const math::Rect bounds = transformed.flattened_bounds(0.2f);
    // **留白 2 像素**：Skia 的 12 项 FIR 在横轴上跨 ±1 个输出像素（`sample_x` 从
    // −4 起、到 `sample_width + 4`）。只留 1 像素时边缘那圈会被核读到、却已超出位图，
    // 结果墨迹贴边（实测：`text_glyphs_are_not_clipped` 报 115 个字形贴边）。
    const int padding = 2;
    // 向下/向上对齐到 `supersample` 的整数倍（负数也按 floor 语义，不用整数截断）。
    const auto align_down = [supersample](int value) -> int {
      const int remainder = value % supersample;
      return remainder == 0 ? value : value - (remainder < 0 ? remainder + supersample : remainder);
    };
    const auto align_up = [&align_down, supersample](int value) -> int {
      const int down = align_down(value);
      return down == value ? value : down + supersample;
    };
    const int pad = padding * supersample;
    const auto min_x = align_down(static_cast<int>(std::floor(bounds.x)) - pad);
    const auto min_y = align_down(static_cast<int>(std::floor(bounds.y)) - pad);
    const auto max_x = align_up(static_cast<int>(std::ceil(bounds.right())) + pad);
    const auto max_y = align_up(static_cast<int>(std::ceil(bounds.bottom())) + pad);
    const int width = max_x - min_x;
    const int height = max_y - min_y;
    // **网格拟合**：把笔画边缘吸附到像素网格。在像素空间做（坐标变换之后、
    // 栅格化之前），且用上一步的稳定网格——拟合只改边缘相位，不改位图尺寸。
    //
    // 在**输出位图局部坐标**里拟合（先平移 `-min_x/-min_y`）：吸附格点因此锚定在
    // **位图自己的物理像素边界**上。直接在轮廓坐标里用整数格点会错位——
    // 位图原点是 `floor(bounds)-1`，与轮廓坐标的整数格点相差一个任意小数部分。
    //
    // **相位在这里施加**：位图网格已按未平移轮廓定好（尺寸不随相位变），
    // 平移只改边缘相位。坐标是采样空间，故乘 `supersample`。
    const math::Path local_unfitted =
        transformed
            .translated(static_cast<float>(-min_x) + phase_x * static_cast<float>(supersample),
                        static_cast<float>(-min_y) + phase_y * static_cast<float>(supersample));
    // Skia 管线不做网格拟合：边缘相位由亚像素定位（`subpixel_x/y`）承担，
    // 拟合会把相位吸回网格（两者直接对冲，实测覆盖率差异降到 0）。
    if (width > 0 && height > 0 && width <= 4096 && height <= 4096) {
      const int out_width = std::max(1, width / supersample);
      const int out_height = std::max(1, height / supersample);
      bitmap->width = out_width;
      bitmap->height = out_height;
      bitmap->offset_x = min_x / supersample;
      bitmap->offset_y = min_y / supersample;
      // 把**采样空间原点**一并报出：它必须是 `supersample` 的整数倍，
      // 否则输出像素平均的采样窗口横跨两个物理像素（诊断字段见头文件）。
      bitmap->origin_x = min_x;
      bitmap->origin_y = min_y;

      // —— 栅格化：唯一路径（Skia 管线）——
      //
      // 横轴 `skia::kSamplesPerPixel` 采样（不是 `supersample`）× 纵向 `supersample`。
      // 几何必须按同一比例重建，否则采样密度与轮廓尺度不匹配。
      //
      // **相位在这里也必须乘上 `kSpp`**：坐标被横向放大 `kSpp` 倍，
      // 同样的物理相位在采样空间里也就是 `kSpp` 倍。
      constexpr int kSpp = skia::kSamplesPerPixel;
      const int sample_width = out_width * kSpp;
      const math::Path skia_local =
          build_path(static_cast<float>(kSpp))
              .translated(static_cast<float>(-min_x * kSpp) +
                              phase_x * static_cast<float>(kSpp * supersample),
                          static_cast<float>(-min_y) + phase_y * static_cast<float>(supersample));
      // —— 栅格化：解析面积抗锯齿（复刻 Skia 的 SkScan_AAAPath）——
      //
      // 三层与 Skia 对齐：
      //   ① 顶点量化到 1/64 像素（`SkScalarRoundToFDot6`，银行家舍入）；
      //   ② X 吸附到 1/16 像素（`kSnapDigit = SK_Fixed1 >> 4`）；
      //   ③ 面积用 16.16 定点算，再 `fixed_to_alpha`（round(255·f)）量化。
      //
      // 与采样法的区别：覆盖率由**像素与路径的交集面积**解析算出，
      // 所以纵向不再靠 `supersample` 重复采样来收敛。
      // 但**采样空间的尺度必须一致**：轮廓坐标已整体乘过 `supersample`，
      // 故解析画布就是 `sample_width · ss` × `height`（宽度已含 kSpp 放大）。
      const int ss = std::max(1, supersample);
      const int analytic_width = sample_width * ss;
      const int analytic_height = height;   // = out_height · ss
      std::vector<float> analytic;
      raster::skia_fixed::rasterize_aet(skia_local.flatten(0.2f), analytic_width,
                                        analytic_height, analytic);
      // 聚合成 FIR 的 A8 口径（`pack4xHToMask` 的 src）：每输出像素取 ss × ss 块的平均。
      //
      // ⚠ 漏了这步 = 只取到字形左上角 1/ss² 的小块。实测（2026-12-02，
      // 1.5x DPI → ss=2）全屏文字碎成无法辨认的线段。
      std::vector<std::uint8_t> samples(static_cast<std::size_t>(sample_width) *
                                        static_cast<std::size_t>(out_height));
      const float block = static_cast<float>(ss) * static_cast<float>(ss);
      for (int y = 0; y < out_height; ++y) {
        for (int index = 0; index < sample_width; ++index) {
          float total = 0.0f;
          for (int sy = 0; sy < ss; ++sy) {
            const int ay = y * ss + sy;
            if (ay >= analytic_height) continue;
            for (int sx = 0; sx < ss; ++sx) {
              const int ax = index * ss + sx;
              if (ax >= analytic_width) continue;
              total += analytic[static_cast<std::size_t>(ay) *
                                    static_cast<std::size_t>(analytic_width) +
                                static_cast<std::size_t>(ax)];
            }
          }
          samples[static_cast<std::size_t>(y) * static_cast<std::size_t>(sample_width) +
                  static_cast<std::size_t>(index)] =
              static_cast<std::uint8_t>(std::min(255.0f, std::max(0.0f, total / block * 255.0f +
                                                                                      0.5f)));
        }
      }
      if (lcd) {
        bitmap->format = raster::CoverageFormat::Lcd;
        bitmap->coverage = rasterize_skia_lcd(samples, sample_width, out_width, out_height,
                                              preblend, fir_coeffs);
      } else {
        bitmap->coverage = rasterize_skia_gray(samples, sample_width, out_width, out_height,
                                               preblend, fir_coeffs);
      }
      // —— LUT 之后的覆盖率 gamma（`c^g`）——
      //
      // **`1.0` 时跳过**：这是默认值，也是“复刻 Skia”的前提。短路的目的有两条，
      // 第二条才是正确性相关的：
      //   ① **性能**：避免对每个字形每个像素调一次 `pow`（CAD 字形 3 通道 × 上千像素）。
      //   ② **可证性**：`:post_gamma_default_is_identity` 断言的是“默认档与不做
      //      任何后置逐位相等”——它抓住的是“**默认值被改成非 1.0**”这类回退。
      //
      // ⚠ 如实说明：`std::pow(c, 1.0f)` 实测对 500 万个随机 float **全部精确恒等**
      // （diff=0），所以去掉这个短路**不会**改变默认输出——本条曾被当作逆向验证的
      // 靶子，结果“回退后测试仍绿”并非护栏失效，而是这个回退真的不改变行为。
      // 要验证那条断言有效，应当把**默认值**改成 1.2（届时它必须变红）。
      //
      // 为何需要它：暗底上 Skia 的两个旋钮都失效（对比度被 `linDst≈0.004` 归零、
      // gamma<1 直接砍 37%），而“轻微打薄”需要平滑的中间档。数据见
      // `set_coverage_post_gamma` 的注释。
        if (cfg.post_gamma != 1.0f) {
    const float exponent = cfg.post_gamma;
        for (float& value : bitmap->coverage) {
          value = std::pow(std::clamp(value, 0.0f, 1.0f), exponent);
        }
      }
      // —— 笔画浓度：**由实际文字色自己决定方向** ——
      //
      // ## 为什么不再由宿主按主题传值
      //
      // 这套补偿补的是“字与背景的对比”。而对比是**相对的**：深字在亮底、
      // 亮字在暗底，需要的量完全相反。靠宿主传一个全局值，必然出现
      // “切主题后墨量没变”——宿主得在每个主题变更点都记得重施，
      // 而入口有好几个（启动 / 亮暗切换 / 选主题库 / 改色 / 读配置），漏一个就错。
      //
      // 所以把判据放到**字形位图这一层**：`text_color` 是绘制时真实用的颜色，
      // 它自己就说明“这是深字还是亮字”。位图本来就按颜色亮度分桶缓存
      //（`luminance_bucket`），所以两种文字色天然是不同位图，不存在混用。
      //
      // ## 判据
      //
      // 用**感知亮度**（线性亮度开 1/2.2 次幂近似 sRGB 中段观感），阈值 0.5：
      //   · 深字（< 0.5，白底黑字）：加墨 0.80，再乘 size_factor
      //   · 亮字（≥ 0.5，暗底白字）：减墨 1.25，再乘 size_factor
      //
      // 亮字要减墨而不是“少加墨”，因为暗底上 Skia 的对比度补偿会失效：
      // `adjustedContrast = contrast × linDst`，而暗底白字的 `linDst ≈ 0.004`
      // 乘上去就归零——白底那层“压淡”在暗底完全不存在，同一份覆盖率自然更实。


      // 物理字号 = `effective_size`（它已含 `device_scale`）。
      //
      // ⚠ 别写成 `effective_size * supersample`：`supersample` 是**采样密度**
      //（`ceil` 后的整数），不是 DPI。那样算会让 1.25x 屏上“物理字号 27px”，
      // 于是判定“字够大、不需补偿”，补偿整体失效。
      const float physical_size = effective_size;
      const float size_factor = std::clamp(physical_size / 20.0f, 0.80f, 1.0f);

      // ## 暗字（白底深字）：小字加墨，大字归原版
      //
      // `size_factor` 从 0.80（≤16px）到 1.00（≥20px），归一化成
      // `t = (sf − 0.80) / 0.20 ∈ [0, 1]`，两端插值：
      //
      //   `k = kInkSmallDark + (1 − kInkSmallDark) × t`
      //
      // `t = 0`（小字）→ `k = 0.50`（强加墨）；`t = 1`（大字）→ `k = 1.0`。
      //
      // **大字归原版**是有意的：≥20px 时竖笔约 2 像素宽，笔画自己立得住，
      // 再动覆盖率只会改变观感而无补于清晰度。
      //
      // ## 为何用“两端插值”而不是某个乘法式
      //
      // 早先写过 `0.8 × (2.25 − sf)`：那个常数同时承担“归零点”和“斜率”两个
      // 职责——想把小字加重点就必须动 `0.8`，而那会把大字一起推离 1.0
      //（实测 `0.74 × 1.0 = 0.74`，大字平白变淡）。
      //
      // 现在参数各管一件事：
      //   · `kInkSmallDark` = 小字端的强度；
      //   · 大字端永远是 1.0，不受它影响。
      //
      // ⚠ 别写成“两侧都乘 `sf`”`（如 `1.25 × 0.80 = 1.0`）——那会让小字
      // 恰好等于恒等，等于**最糊的一档反而没调**。
      //
      // ## 最终取值
      //
      //   · **亮字（暗底）**：`k = 1.0` 恒定——直接用原版墨量，不做任何增减。
      //     观感交给**核宽**负责（亮字小核、更窄），两条通路不叠加，
      //     否则“核窄了→变细”与“减墨→更淡”会互相放大，越调越淡。
      //   · **暗字（白底）**：小字加墨、大字归 1.0（笔量不足要靠墨量补）。
      //
      // 实测（`c = 0.5` 处）：
      //
      //   物理字号  sf     暗字k   输出      亮字k   输出
      //   13.5px    0.80   0.800   0.580     1.260   0.418   ← 暗加墨 / 亮减墨
      //   16.9px    0.84   0.840   0.562     1.208   0.433
      //   20px+     1.00   1.000   0.500     1.000   0.500   ← 两侧都归原版
      constexpr float kInkSmallDark = 0.80f;    // 暗字小字端（<1 加墨）
      constexpr float kInkSmallLight = 1.26f;   // 亮字小字端（>1 减墨）
      constexpr float kSizeFloor = 0.80f;       // 小字端对应的 size_factor
      const float span = 1.0f - kSizeFloor;
      const float t = std::clamp((size_factor - kSizeFloor) / span, 0.0f, 1.0f);
      // 两侧共用一条插值：`k = small_end + (1 − small_end) × t`
      //
      //   · `t = 0`（13.5px 及以下）→ 取 `small_end`，强度最大；
      //   · `t = 1`（≥20px）→ 恒为 `1.0`，即原版渲染。
      //
      // 方向由 `small_end` 落在 1 的哪一侧决定（`<1` 加墨、`>1` 减墨），
      // 所以两侧可以一个加一个减，不必写两套分支。
      const float small_end = light_text ? kInkSmallLight : kInkSmallDark;
      const float base_darkening = small_end + (1.0f - small_end) * t;
      // **随字号淡出**：`effect_strength` 为 0（大字号）时回到 `1.0`（不加不减）。
      // 与核宽用同一条曲线，保证“特效一起淡出”而不是各自为政。
      const float auto_darkening = 1.0f - (1.0f - base_darkening) * effect_strength;
      // `stem_darkening_` 现在是**调试口**（`ST_TEXT_STEM_DARKENING`）：
      // 非 1.0 时强制覆盖自动判据，便于现场对照。
      const float darkening = cfg.darkening == 1.0f ? auto_darkening : cfg.darkening;

      // 为何放在**最后**（post_gamma 之后）：它是一道“给小字号细笔画收窄”的
      // 观感修正，应当作用在完整链路算出的最终覆盖率上。若放在前面，
      // post_gamma 会把刚抬上去的中间调又压回来，两个旋钮互相抵消。
      //
      // ## 曲线取 `1 - (1-c)^k`（k > 1），不是 `c^(1/k)`
      //
      // 两者都叫“gamma”，方向相反：
      //   · `c^k`（k<1）或 `c^(1/k)`（k>1）在 `c∈(0,1)` 上 **降低**覆盖率——
      //     那是**减墨**（把字打薄），实测墨迹从 299 直接掉到 0。
      //   · `1-(1-c)^k`（k>1）才是**加墨**：`c=0.55, k=2` → `0.80`。
      // 我第一版写成了前者，结果字整个消失——方向搞反比参数调错难查得多。
      //
      // 凸函数的两端不动：`c=1` 恒为 1（已满覆盖的像素不碰，不把笔画变胖）、
      // `c=0` 恒为 0（不凭空造墨）。所以字的轮廓宽度不变，
      // 只是把“摊到两像素上的 55%+55%”推成“主像素 80% + 邻像素少量”。
      //
      // ## 反向：`> 1.0` 是**减墨**
      //
      // 加墨用 `1-(1-c)^k`（凸函数，抬中间调），减墨用 `c^k`（凹函数，压中间调）。
      // 两者在 `k=1` 处都退化为恒等，所以刻度是连续的一条线：
      // `0.80` ↔ 加墨，`1.0` ↔ 不动，`1.25` ↔ 减墨。
      //
      // 为何不能用同一个公式把 k 推过 1 来实现反方向：
      // `1-(1-c)^k` 在 k>1 时仍然是加墨（只是越来越平），永远不会变成减墨——
      // 两个方向必须以 `1-c` 翻转镜像。
      if (darkening > 1.0f) {
        // 减墨：压低中间调。`k` 直接取参数（大于 1 ⇒ 覆盖率变小）。
        const float exponent = std::min(4.0f, darkening);
        for (float& value : bitmap->coverage) {
          if (value <= 0.0f || value >= 1.0f) continue;   // 两端不动
          value = std::pow(value, exponent);
        }
      } else if (darkening < 1.0f) {
        const float exponent = 1.0f / std::max(0.05f, darkening);
        for (float& value : bitmap->coverage) {
          if (value <= 0.0f || value >= 1.0f) continue;   // 两端不动（省 pow，也避开边界）
          const float complement = 1.0f - value;
          value = 1.0f - std::pow(complement, exponent);
        }
      }
    }
  }
  // **先淘汰、后插入**：反过来会在插入后清空缓存，把刚插入的位图一起销毁，
  // 于是 `return slot.get()` 返回悬垂指针（ASan 实测 heap-use-after-free）。
  const std::scoped_lock lock(cache_->mutex);
  const std::size_t entry_bytes =
      bitmap->coverage.size() * sizeof(float) + sizeof(Cache::GlyphEntry) + 32;
  trim_cache(entry_bytes);
  cache_->lru_order.push_front(key);
  cache_->glyph_bytes += entry_bytes;
  cache_->glyphs.emplace(key, Cache::GlyphEntry{bitmap, entry_bytes, cache_->lru_order.begin()});
  g_raster_ns.fetch_add(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                           t_bitmap0)
          .count(),
      std::memory_order_relaxed);
  g_raster_count.fetch_add(1, std::memory_order_relaxed);
  return bitmap;
}

auto TextRenderer::warm_codepoint(char32_t codepoint, float size, float device_scale,
                                  FontRole role, bool bold, std::uint32_t text_color, int phases_x,
                                  int phases_y) const -> std::size_t {
  if (stack_->empty() || size <= 0.0f || device_scale <= 0.0f) return 0;
  // **必须与 `draw` 同一口径**：`draw` 里是 `size * device_scale`（不是 supersample）。
  const float pixel_size = size * device_scale;
  const int before = static_cast<int>(cache_entries());
  const int count_x = std::clamp(phases_x, 1, kSubpixelSteps);
  const int count_y = std::clamp(phases_y, 1, kSubpixelSteps);
  for (int phase_y = 0; phase_y < count_y; ++phase_y) {
    for (int phase_x = 0; phase_x < count_x; ++phase_x) {
      (void)glyph_bitmap_of_phase(codepoint, pixel_size, phase_x, phase_y, role, 0, bold,
                                  text_color);
    }
  }
  return static_cast<std::size_t>(std::max(0, static_cast<int>(cache_entries()) - before));
}

auto TextRenderer::warm_text(std::string_view utf8, float size, float device_scale, FontRole role,
                             bool bold, std::uint32_t text_color, int phases_x, int phases_y) const
    -> std::size_t {
  if (utf8.empty()) return 0;
  // 逐**码点**（不是逐字节）：UTF-8 多字节序列按字节处理会把一个汉字拆成三次查询，
  // 每次都是无效码点 → 预热变成空转。
  std::size_t created = 0;
  std::size_t index = 0;
  while (index < utf8.size()) {
    const auto byte = static_cast<unsigned char>(utf8[index]);
    char32_t codepoint = 0;
    std::size_t length = 1;
    if (byte < 0x80U) {
      codepoint = byte;
    } else if ((byte & 0xE0U) == 0xC0U && index + 1 < utf8.size()) {
      codepoint = ((byte & 0x1FU) << 6U) | (static_cast<unsigned char>(utf8[index + 1]) & 0x3FU);
      length = 2;
    } else if ((byte & 0xF0U) == 0xE0U && index + 2 < utf8.size()) {
      codepoint = ((byte & 0x0FU) << 12U) |
                  ((static_cast<unsigned char>(utf8[index + 1]) & 0x3FU) << 6U) |
                  (static_cast<unsigned char>(utf8[index + 2]) & 0x3FU);
      length = 3;
    } else if ((byte & 0xF8U) == 0xF0U && index + 3 < utf8.size()) {
      codepoint = ((byte & 0x07U) << 18U) |
                  ((static_cast<unsigned char>(utf8[index + 1]) & 0x3FU) << 12U) |
                  ((static_cast<unsigned char>(utf8[index + 2]) & 0x3FU) << 6U) |
                  (static_cast<unsigned char>(utf8[index + 3]) & 0x3FU);
      length = 4;
    } else {
      index += 1;   // 非法字节：跳过（预热不是校验，不值得为它中断）
      continue;
    }
    index += length;
    // 空格**也要预热**。
    //
    // 我第一版跳过了它，理由是"空轮廓没什么可栅格化"——但 `glyph_bitmap` 对空格
    // 同样会建条目（空覆盖率）并缓存，绘制时会查它。于是预热漏掉 N 个空格，
    // 绘制时就多 N 次未命中：实测 `"预热字形 table 缓存 width"`（2 个空格）
    // 预热 240 个后绘制仍新建 **2** 个，正好对上。
    // 这个数量小但会掩盖真实命中率——预热的目的就是"绘制零新建"。
    if (codepoint == U'\n' || codepoint == U'\r') continue;   // 换行不出字形
    created +=
        warm_codepoint(codepoint, size, device_scale, role, bold, text_color, phases_x, phases_y);
  }
  return created;
}

auto TextRenderer::color_layers_of(char32_t codepoint, float pixel_size, FontRole role,
                                    int embolden_steps, bool bold, std::uint32_t text_color) const
    -> std::vector<ColorGlyphLayer> {
  std::vector<ColorGlyphLayer> layers{};
  // **必须跟随 `color_emoji` 开关**：这是诊断/量尺入口，它若无视开关，就会出现
  // “API 报告有彩色层、画面却是单色”——那种不一致会让人去查渲染而不是查开关。
  // （实测踩到：`ST_TEXT_COLOR_EMOJI=0` 时探针仍报 `drawn_layers=6`。）
  if (!color_emoji_) return layers;
  const FontFace* face = stack_->find_face(codepoint, role, bold);
  if (face == nullptr) return layers;
  const auto id = face->glyph_index(codepoint);
  if (!id.has_value()) return layers;
  const auto& sources = face->color_layers(*id);
  if (sources.empty()) return layers;
  layers.reserve(sources.size());
  // 层的字形类一律取外层码点的类：它们不是独立排版的字符，而是同一字形的一部分
  // （若逐层按层字形号推类，同一个 emoji 在“有汉字类覆盖”时会分层变色）。
  const GlyphClass glyph_class = glyph_class_of(codepoint);
  for (const ColorLayer& source : sources) {
    ColorGlyphLayer layer{};
    layer.color = source.color;
    layer.use_text_color = source.use_text_color;
    layer.bitmap = glyph_bitmap(*face, source.glyph, pixel_size, embolden_steps, glyph_class, 0, 0,
                                text_color);
    if (layer.bitmap == nullptr || layer.bitmap->coverage.empty()) continue;
    layers.push_back(std::move(layer));
  }
  return layers;
}

auto TextRenderer::draw(raster::Surface& surface, std::string_view utf8, math::Point origin,
                        float size, math::Color color, FontRole role, float embolden, bool bold,
                        PixelSnap pixel_snap) const
    -> Status {
  if (stack_->empty() || utf8.empty() || size <= 0.0f || color.a == 0U) return ok();
  // 文本是跨模块的绘制路径（字形位图直接按覆盖率行混合），在画布上单独记一笔：
  // 否则“绘制 30ms”里看不出文字占多少（界面里文字往往是第一位的调用次数大户）。
  const bool profiling = surface.profiler() != nullptr;
  const std::int64_t profile_start = profiling ? st::time::now_ns() : 0;
  std::uint64_t profile_pixels = 0;
  const std::shared_ptr<const ShapedText> shaped_ptr = shape_cached(utf8, size, role, bold);
  const ShapedText& shaped = *shaped_ptr;
  const float device_scale = surface.device_scale();
  // **基线取主字体量尺（与内容无关），不能取本段文字的 `shaped.ascent`。**
  //
  // `ShapedText::ascent` 是“这段文字用到的字体面里最大的 ascender”：中文字体
  // （SimSun/微软雅黑）的 ascender 比拉丁字体大得多（实测 15.87 vs 11.14，差 4.7px）。
  // 编辑器是**逐 token** 调 `draw` 的，于是同一行里**中文比 `//` 矮一号地画低 4.7px**——
  // 用户报的「注释没有在行背景垂直居中」就是这个（截图里中文比 `//` 低）。
  //
  // 基线的本职是“这一行的字都坐在哪儿”，它必须是**行的属性**，不是 token 的属性。
  // 字体回退（fallback）的通行语义也是“**字形**换字体、**基线不动**”。
  // 用主字体 ascender 后，混排行里所有 token 同底。
  //
  // 与 `TextRenderer::shaped_ascent` 必须返回**同一个量**（那里已统一到 `ascent(size)`，
  // 回归见 `tests/text_baseline_test.cpp`）——否则“几何按 A 算居中、绘制按 B 落笔”。
  const float baseline = (origin.y + ascent(size)) * device_scale;
  const raster::Paint paint = raster::Paint::solid(color);
  // 文字色的 0xRRGGBBAA 形式——**字形位图的输入之一**（Skia 按它挑校正表）。
  //
  // 为什么要单独构造：`math::Color` 是字节组，而 Skia 的桶序号直接用通道值算
  // （`R >> 5`），把两者混用的地方一目了然。
  const std::uint32_t color_bits = (static_cast<std::uint32_t>(color.r) << 16U) |
                                   (static_cast<std::uint32_t>(color.g) << 8U) |
                                   static_cast<std::uint32_t>(color.b);
  const float opacity = static_cast<float>(color.a) / 255.0f;
  // 半径 → **采样格步数**：换算依赖当前渲染模式（亚像素/灰度）与超采样倍率，
  // 而这两种状态都只存在于渲染器内部——调用方无从自算，所以放在这里。
  const int embolden_steps = this->embolden_steps(embolden);

  // **合成加粗已在字形位图内部完成**（见 `glyph_bitmap` 的两条分支）：
  // 同一份轮廓沿水平正方向按**采样格**平移后重复填充，再一起栅格化。
  //
  // 为什么不在贴图时叠绘多次：那会让**灰度模式静默失效**（位移被栅格化取整吃成 0，
  // 表现为「字重档位完全一样」），而且每条文本要多次跨界提交。位图内做则两条模式
  // 各做一次、位移精确落在格点上，代价只是缓存多一份带加粗的条目
  // （缓存键含步数，不会与 Regular 的位图混用）。
  for (const auto& run : shaped.runs) {
    if (run.face == nullptr) continue;
    // **变体选择符/连接符不画**：它们不是可见字形，而是修饰邻字的控制码。
    //
    // 实测（2026-11-22）：`seguiemj.ttf` 的 `uni200D`（ZWJ）advance = 0 但**带轮廓**，
    // 把这串 `👨‍👩‍👧` 直接画出来就成了"人脸 + 叉号 + 人脸…"。它们应当被
    // GSUB 合字吃掉；在合字未实现前，至少不能当可见字形画。
    if (is_zero_width_mark(static_cast<char32_t>(run.codepoint))) continue;
    const float pixel_size = size * device_scale;
    // —— 亚像素定位（Skia 的 `SkPackedGlyphID` 语义）——
    //
    // 笔位是浮点，而字形位图在整数网格上。Skia 的做法是：
    //
    //   ① 先把笔位加上**半个相位格**（`kSubpixelRound = 1/8`，
    //      `SkGlyph.h:70-71`）——`SkGlyphRunPainter.cpp:132` 的
    //      `positionMatrixWithRounding.postTranslate(halfSampleFreq)`；
    //   ② **floor** 得整数落点（同文件 `:147` `SkScalarFloorToScalar`）；
    //   ③ 相位 = 加法后坐标的小数部分量化到 1/4（非四舍五入）。
    //
    // 两条必须**同源**：加法后的小数部分落在 [1/8, 5/8)，量化后就是 [0, 1/2]，
    // 即“整数落点 + 相位”的合计位移始终在 ±1/8 物理像素以内。
    //
    // ⚠ 曾经错过的地方（2026-12-03 修）：落点用 `lround(笔位)`（四舍五入），
    // 而相位仍算 `lround(frac·4)`——两者不自洽。小数部分在 [0.5, 0.95) 的字形
    // 落点进位到 N+1、相位却是 0，于是**每个字向右偏 0.5~0.05px**（平均 +0.33px）。
    // 后果是“字距很怪”：字宽没变，但逐个字在像素网格上来回跳（跳幅 1.2px，
    // 比不加相位时的 0.95px 还差），并整行系统性右移。
    // 量尺：`tools/glyph_phase_probe.cpp`（看“字距误差”与“字形被取整挪动的平均量”）。
    // **等宽像素吸附**（`PixelSnap::On`）：把落点吸附到物理像素整数倍。
    //
    // 为何在这里而不是 `shape_uncached`：量化必须以**物理像素**为单位，而 `device_scale`
    // 只有绘制路径知道（同一份整形结果会用于多档 DPI 的自检，整形层不能烧死一个 DPI）。
    //
    // 为何由调用方逐次决定而不是渲染器全局：见 `PixelSnap` 的注释（同一界面里
    // 代码与排版文本并存，全局必然误伤）。
    float pen_x = origin.x + run.x;
    if (pixel_snap == PixelSnap::On) {
      pen_x = std::round(pen_x * device_scale) / device_scale;
    }
    const float phys_x = pen_x * device_scale;
    // 纵向笔位就是基线（**物理像素**）：`baseline` 在上面已经乘过 `device_scale`，
    // 这里不能再乘（旧代码写作 `baseline * device_scale`，在 1.5x DPI 上多乘了一次；
    // 当时落点又用 `lround(baseline)` 未乘，两错相消才没暴露出位置错误）。
    //
    // **纵向也要吸附**（`PixelSnap::On`）：行高非整数时（实测 `font_size 13.95` × DPI 1.5
    // 下每行基线的小数部分逐行不同），纵向相位同样逐行漂移，同一个汉字在**不同行**
    // 又是新位图。只做横向吸附时实测仍有 786 字形 → 2093 份位图（2.7 倍）；
    // 补齐纵向后降到 1.0 倍（每字形一份）。
    const float phys_y = pixel_snap == PixelSnap::On
                             ? std::round(baseline)
                             : baseline;
    // `kSubpixelRound = 1 / (1 << (kSubPixelPosLen + 1))` = 1/8（2 bit 相位）。
    // 量化逻辑在头文件里（`place_glyph`）：绘制与用例**共用同一份定义**，
    // 否则“测试在用例里自己复刻一份”就是测了看不出变化（内置检查的一条逆向验证就此阵亡）。
    const auto placement = st::text::place_glyph(phys_x, phys_y);
    const int sub_x = placement.subpixel_x;
    const int sub_y = placement.subpixel_y;
    const int place_x = placement.x;
    const int place_y = placement.y;
    // —— 彩色字形（COLR/CPAL 分层）——
    //
    // 为什么在**这里**分支而不是在 `glyph_bitmap` 里：一个彩色字形不是一个位图，
    // 而是“若干层位图 + 各自的颜色”。`glyph_bitmap` 的契约是“一个字形一个覆盖率”，
    // 把多层塞回去会让所有调用方（含诊断入口与 GPU 图集）都误以为它是一个字形。
    //
    // 逐层走 **同一个** `blend_coverage_bitmap`：软件与 GPU 两条腿因此自动一致
    // （GPU 把每层当一张覆盖率纹理 + 一个纯色画笔），不需要新的 Surface 原语。
    if (color_emoji_ && run.face->has_color_layers()) {
      const auto& sources = run.face->color_layers(run.glyph);
      if (!sources.empty()) {
        const GlyphClass glyph_class = run.glyph_class;
        for (const ColorLayer& source : sources) {
          const std::shared_ptr<const GlyphBitmap> layer_bitmap =
              glyph_bitmap(*run.face, source.glyph, pixel_size, embolden_steps, glyph_class, sub_x,
                           sub_y, color_bits);
          if (layer_bitmap == nullptr || layer_bitmap->coverage.empty()) continue;
          profile_pixels += static_cast<std::uint64_t>(layer_bitmap->width) *
                            static_cast<std::uint64_t>(layer_bitmap->height);
          // 与单色路径同一口径：落点用 **floor 后的**物理坐标，相位由位图承担。
          const auto layer_x = place_x + layer_bitmap->offset_x;
          const auto layer_y = place_y + layer_bitmap->offset_y;
          // `paletteIndex == 0xFFFF`（单色图标层）用**文字色**：那些层本来就是
          // “随主题变色的字形”，固定成白/黑会在浅暗两套主题里各错一半。
          const raster::Paint layer_paint =
              source.use_text_color ? paint : raster::Paint::solid(source.color);
          surface.blend_coverage_bitmap(layer_x, layer_y, layer_bitmap->coverage,
                                        layer_bitmap->width, layer_bitmap->height, layer_paint,
                                        opacity, raster::BlendMode::SrcOver,
                                        layer_bitmap->cache_key, layer_bitmap->format);
        }
        // 有彩色层时**不再画基础字形的轮廓**：它的轮廓要么为空（emoji），
        // 要么是与层重叠的占位形状（图标字体）——叠上去会把颜色盖掉。
        continue;
      }
    }
    // **绘制路径也必须按字形类取位图**（见 `set_class_gamma`）：漏传就会让
    // "类 γ 覆盖"只在 `glyph_bitmap_of`（诊断/探针）里生效、**实际绘制却仍用默认档**
    // ——实测症状是"改了类 γ 看不出任何变化"（量尺全绿、画面不动）。
    // 这是本功能唯一容易漏的接线点，故显式写在这一行而不是靠默认实参。
    // —— 亚像素定位（Skia 的 `SkPackedGlyphID` 语义）——
    const std::shared_ptr<const GlyphBitmap> bitmap = glyph_bitmap(
        *run.face, run.glyph, pixel_size, embolden_steps, run.glyph_class, sub_x, sub_y, color_bits);
    if (bitmap == nullptr || bitmap->coverage.empty()) continue;
    profile_pixels += static_cast<std::uint64_t>(bitmap->width) *
                      static_cast<std::uint64_t>(bitmap->height);
    // 落点用 **floor 后的**物理坐标（与相位同源，见上面 `quantize` 的说明）：
    // 相位已由位图自身承担，再叠加就是重复施加（表现为字形整体偏移半像素）。
    const auto x_begin = place_x + bitmap->offset_x;
    const auto y_begin = place_y + bitmap->offset_y;
    // 经**接口**提交字形覆盖率位图（而不是直接调软件内部的行混合 API）：
    // 这样同一条文字路径在 CPU 与 GPU 上都能画（GPU 把它当纹理贴一个四边形）。
    // 文字是界面里最常见的原语，若它只能走软件，GPU 渲染就名存实亡。
    //
    // `bitmap->format` 必须原样传出（而不是看渲染器当前模式）：灰度是 1 项/像素、
    // 亚像素是 3 项/像素，混合公式与纹理格式都随它变——传错就是“按错误长度解读”。
    surface.blend_coverage_bitmap(x_begin, y_begin, bitmap->coverage, bitmap->width,
                                  bitmap->height, paint, opacity, raster::BlendMode::SrcOver,
                                  bitmap->cache_key, bitmap->format);
  }
  if (profiling) {
    surface.add_profile(raster::PaintOp::Text,
                        static_cast<double>(st::time::now_ns() - profile_start) / 1'000'000.0,
                        profile_pixels);
  }
  return ok();
}

auto TextRenderer::wrap(std::string_view utf8, float size, float max_width) const
    -> std::vector<std::string_view> {
  std::vector<std::string_view> lines;
  if (utf8.empty()) {
    lines.push_back(utf8);
    return lines;
  }
  if (max_width <= 0.0f || max_width >= kUnbounded) {
    lines.push_back(utf8);
    return lines;
  }

  const std::size_t total = utf8_length(utf8);
  std::size_t line_start = 0;
  std::size_t last_break = std::string_view::npos;  // 码点索引（可断处之后）
  float pen = 0.0f;

  // **词内不断**（2026-10-13 修）：旧实现对“前一个是 CJK”的任意位置都记成
  // 可断点，于是**英文长词被拦腰断开**（实测表格里 `batterycenter/embed`
  // 断成 `batterycenter/em` + `bed 1.2.19`）。
  // 口径：只在「空白之后」与「CJK 字符相邻处」断行——
  // 英文词（含路径、包名这类带 `/`/`-` 的标识符）因此保持完整，CJK 仍可逐字断。
  //
  // 为何不在 `/`/`-` 后断：实测那样会把 `batterycenter/embed` 拆成两行，
  // 读者得自己拼回去——标识符的可读性比“行尾齐整”重要。
  const auto is_break_after = [](char32_t previous, char32_t current) {
    if (is_break_space(previous)) return true;   // 空白之后必可断
    // CJK 之间可断（中文本来就可以逐字断）；**不在 CJK 与拉丁字母之间**断。
    return is_cjk(previous) && is_cjk(current);
  };

  // **避头尾**：这些标点不能出现在行首（中日韩排版惯例）。
  // 旧实现无此规则，实测 `…（单头）` 的右括号被挤到下一行行首。
  const auto is_no_line_start = [](char32_t codepoint) {
    switch (codepoint) {
      case U')': case U']': case U'}':
      case U'，': case U'。': case U'、': case U'；': case U'：':
      case U'？': case U'！': case U'）': case U'】': case U'》': case U'」': case U'』':
      case U'…': case U'·': case U'%': case U'‰':
        return true;
      default:
        return false;
    }
  };

  char32_t previous = U'\0';
  for (std::size_t index = 0; index < total; ++index) {
    const std::string_view slice = utf8_slice(utf8, index, 1);
    const char32_t codepoint = utf8_decode(slice).front();
    if (codepoint == U'\n') {
      lines.push_back(utf8_slice(utf8, line_start, index - line_start));
      line_start = index + 1;
      last_break = std::string_view::npos;
      pen = 0.0f;
      previous = U'\0';
      continue;
    }
    const float advance = measure_width(slice, size);
    // 可断点 = 当前位置之前（`previous` 与当前字符之间）是个合法断点。
    // 记成 `index`（= 本字符开始处）：溢出时从本字符另起一行。
    if (is_break_after(previous, codepoint)) last_break = index;
    if (pen + advance > max_width && index > line_start) {
      // 无可用断点（整行就是一个超长词，如长 URL）时退化为 `index` —— **硬断**：
      // 宁可把标识符拆开，也不能让它溢出容器（溢出会盖到邻列上，比换行难看得多）。
      std::size_t break_at =
          last_break != std::string_view::npos && last_break > line_start ? last_break : index;
      // 避头尾：断点后若紧跟一个“不能行首”的字符，把断点前移一码点
      //（宁可本行多一个字，也不让标点落行首）。只在断点就落在该标点前时处理。
      if (break_at == index && is_no_line_start(codepoint) && break_at > line_start) {
        --break_at;
      }
      if (break_at <= line_start) {
        // 断点前移到了行首（本行只有一个字符）——原文硬约束，只能让它落行首。
        break_at = index;
      }
      lines.push_back(utf8_slice(utf8, line_start, break_at - line_start));
      line_start = break_at;
      // 断行后重算 `pen`：**必须与循环里的累加口径一致**（逐码点）。
      // 旧实现用 `measure_width(整段)`——那是带字距调整/连字的整串测量，
      // **比逐字累加小**。两种口径混用会让后续的溢出判断偏一两个字符：
      // 实测 `batterycenter/embed` 因此被硬断成 `embe|d`（列宽明明够）。
      pen = 0.0f;
      for (std::size_t rewind = line_start; rewind <= index; ++rewind) {
        pen += measure_width(utf8_slice(utf8, rewind, 1), size);
      }
      last_break = std::string_view::npos;
      previous = codepoint;
      continue;
    }
    pen += advance;
    previous = codepoint;
  }
  if (line_start <= total) lines.push_back(utf8_slice(utf8, line_start, total - line_start));
  return lines;
}

auto TextRenderer::ellipsize(std::string_view utf8, float size, float max_width) const
    -> std::string {
  if (utf8.empty()) return {};
  if (max_width <= 0.0f || max_width >= kUnbounded) return std::string(utf8);
  if (measure_width(utf8, size) <= max_width) return std::string(utf8);

  constexpr std::string_view kEllipsis = "…";
  const float ellipsis_width = measure_width(kEllipsis, size);
  if (ellipsis_width > max_width) return {};

  const std::size_t total = utf8_length(utf8);
  std::size_t low = 0;
  std::size_t high = total;
  while (low < high) {
    const std::size_t middle = (low + high + 1) / 2;
    const std::string_view prefix = utf8_slice(utf8, 0, middle);
    if (measure_width(prefix, size) + ellipsis_width <= max_width) {
      low = middle;
    } else {
      high = middle - 1;
    }
  }
  std::string out(utf8_slice(utf8, 0, low));
  out.append(kEllipsis);
  return out;
}

auto TextRenderer::ellipsize_middle(std::string_view utf8, float size,
                                   float max_width) const -> std::string {
  if (utf8.empty()) return {};
  if (max_width <= 0.0f || max_width >= kUnbounded) return std::string(utf8);
  if (measure_width(utf8, size) <= max_width) return std::string(utf8);

  constexpr std::string_view kEllipsis = "…";
  const float ellipsis_width = measure_width(kEllipsis, size);
  if (ellipsis_width > max_width) return {};

  // 头/尾分配：尾部（文件名）优先。
  //
  // 为何尾部优先：路径里“哪个文件”比“在哪个子目录”更常用（同名文件少，
  // 但 `src/`、`include/` 这类中间层级几乎每条都一样）。
  // 3/4 给头部（足够放下项目名 + 一级目录），1/4 保底给尾部。
  const float budget = max_width - ellipsis_width;
  const std::size_t total = utf8_length(utf8);
  // 先在“尾部占 budget/4”的假设下算头能放多少，再逐级均衡——
  // 但两段各自都是变宽字符，一次估算不准，故用**二分总长度、按比例劈开**：
  // 先二分出“头+尾合计最多能放多少字符”，再在它内部按 3:1 劈开。
  std::size_t low = 0;
  std::size_t high = total;
  while (low < high) {
    const std::size_t middle = (low + high + 1) / 2;
    const std::size_t head = (middle * 3) / 4;
    const std::size_t tail = middle - head;
    std::string probe(utf8_slice(utf8, 0, head));
    probe.append(kEllipsis);
    probe.append(utf8_slice(utf8, total - tail, tail));
    if (measure_width(probe, size) <= max_width) {
      low = middle;
    } else {
      high = middle - 1;
    }
  }
  if (low == 0) {
    // 一个字符都放不下：退回纯尾部省略（至少给点东西，不返回空）。
    return ellipsize(utf8, size, max_width);
  }
  const std::size_t head = (low * 3) / 4;
  const std::size_t tail = low - head;
  std::string out(utf8_slice(utf8, 0, head));
  out.append(kEllipsis);
  out.append(utf8_slice(utf8, total - tail, tail));
  (void)budget;
  return out;
}

}  // namespace st::text
