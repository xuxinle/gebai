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
#include "st/core/log.hpp"
#include "st/core/memory_budget.hpp"
#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/core/time.hpp"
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
  // `std::span` 没有跨元素类型的转换，而 `embed` 的字节元素类型是 `char`：
  // 转成 `uint8_t` 是**语义标注**而非位重解释（两侧都是 8 位字节）。
  // 集中在本函数，只此一处。
  // lint-allow: L6 嵌入资源的 char → uint8_t 是语义标注（不是位重解释）
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(asset.data()), asset.length());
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

/// Skia 模式的光栅化：横轴 `skia::kSamplesPerPixel` 采样 → 12 项三组 FIR → 分桶查表。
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
///   2. **三通道各自查表**，不是用整像素均值去反推同一个增益。
///   3. 灰度路径取 `(r+g+b)/3` 再只查**绿**表。
[[nodiscard]] auto rasterize_skia_lcd(raster::Canvas& scratch, int supersample, int out_width,
                                      int out_height,
                                      const skia::MaskGamma& gamma) -> std::vector<float> {
  constexpr int kSpp = skia::kSamplesPerPixel;
  const int ss = std::max(1, supersample);
  std::vector<float> coverage(
      static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height) * 3, 0.0f);
  // 横轴 4 采样的 A8 缓冲（`pack4xHToMask` 的 src 口径）。
  const int sample_width = out_width * kSpp;
  std::vector<std::uint8_t> samples(static_cast<std::size_t>(sample_width));
  const float sample_count = static_cast<float>(ss) * static_cast<float>(ss);

  for (int y = 0; y < out_height; ++y) {
    std::fill(samples.begin(), samples.end(), std::uint8_t{0});
    for (int index = 0; index < sample_width; ++index) {
      const int sx_base = index * ss;
      float total = 0.0f;
      for (int sy = 0; sy < ss; ++sy) {
        const int py = y * ss + sy;
        for (int sx = 0; sx < ss; ++sx) {
          total += static_cast<float>(scratch.pixel_at(sx_base + sx, py).a) / 255.0f;
        }
      }
      const float mean = sample_count > 0.0f ? total / sample_count : 0.0f;
      samples[static_cast<std::size_t>(index)] =
          static_cast<std::uint8_t>(std::min(255.0f, mean * 255.0f));
    }
    for (int x = 0; x < out_width; ++x) {
      const auto rgb = skia::fir_pixel(samples.data(), sample_width, x);
      const std::size_t base =
          (static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) +
           static_cast<std::size_t>(x)) *
          3;
      for (int c = 0; c < 3; ++c) {
        const std::uint8_t raw = rgb[static_cast<std::size_t>(c)];
        const auto& table = gamma.table_for(static_cast<std::uint8_t>(raw));
        coverage[base + static_cast<std::size_t>(c)] =
            static_cast<float>(table[static_cast<std::size_t>(raw)]) / 255.0f;
      }
    }
  }
  return coverage;
}

/// Skia 模式的灰度光栅化：采样聚合 → FIR → `(r+g+b)/3` → 查**绿**表。
/// 采样口径与 `rasterize_skia_lcd` 完全相同（每像素 `kSpp · supersample` 列 × `supersample` 行）。
[[nodiscard]] auto rasterize_skia_gray(raster::Canvas& scratch, int supersample, int out_width,
                                       int out_height,
                                       const skia::MaskGamma& gamma) -> std::vector<float> {
  constexpr int kSpp = skia::kSamplesPerPixel;
  const int ss = std::max(1, supersample);
  std::vector<float> coverage(
      static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height), 0.0f);
  const int sample_width = out_width * kSpp;
  std::vector<std::uint8_t> samples(static_cast<std::size_t>(sample_width));
  const float sample_count = static_cast<float>(ss) * static_cast<float>(ss);
  for (int y = 0; y < out_height; ++y) {
    std::fill(samples.begin(), samples.end(), std::uint8_t{0});
    for (int index = 0; index < sample_width; ++index) {
      const int sx_base = index * ss;
      float total = 0.0f;
      for (int sy = 0; sy < ss; ++sy) {
        const int py = y * ss + sy;
        for (int sx = 0; sx < ss; ++sx) {
          total += static_cast<float>(scratch.pixel_at(sx_base + sx, py).a) / 255.0f;
        }
      }
      const float mean = sample_count > 0.0f ? total / sample_count : 0.0f;
      samples[static_cast<std::size_t>(index)] =
          static_cast<std::uint8_t>(std::min(255.0f, mean * 255.0f));
    }
    for (int x = 0; x < out_width; ++x) {
      // 灰度路径：平均后只查绿表（Skia `SkScalerContext.cpp:430-435`）。
      const std::uint8_t a = skia::fir_pixel_to_a8(
          samples.data(), sample_width, x, [](std::uint8_t v) { return v; });
      const auto& table = gamma.table_for(a);
      coverage[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) +
               static_cast<std::size_t>(x)] =
          static_cast<float>(table[static_cast<std::size_t>(a)]) / 255.0f;
    }
  }
  return coverage;
}

/// 子像素轴低通滤波（权重默认见 `TextRenderer::lcd_taps_default()`）。
void apply_lcd_filter(std::span<float> subpixels, const std::array<float, 5>& kWeights) {
  const std::size_t count = subpixels.size();
  if (count == 0) return;
  const std::vector<float> source(subpixels.begin(), subpixels.end());
  const auto last = static_cast<std::ptrdiff_t>(count) - 1;
  for (std::size_t index = 0; index < count; ++index) {
    float sum = 0.0f;
    for (int tap = -2; tap <= 2; ++tap) {
      const std::ptrdiff_t position = static_cast<std::ptrdiff_t>(index) + tap;
      const std::ptrdiff_t clamped = std::clamp(position, std::ptrdiff_t{0}, last);
      sum += source[static_cast<std::size_t>(clamped)] *
             kWeights[static_cast<std::size_t>(tap + 2)];
    }
    subpixels[index] = sum / 256.0f;
  }
}

/// **把一份轮廓栅格化成覆盖率**（灰度分支）——1 个输出像素 = `supersample²` 个采样。
///
/// 抽出来的理由：它是「同一字形、不同轮廓 → 两份位图」的那一步，而**墨量补偿**
/// 需要对同一字形栅格化两次（基准 + 拟合后）后比墨量（见 `TextRenderer::glyph_bitmap`）。
/// 复刻两份会把"两模式各做一次加粗"这类细节漏在副本里。
[[nodiscard]] auto rasterize_grayscale(const math::Path& local, int width, int height,
                                       int out_width, int out_height, int supersample,
                                       int steps) -> std::vector<float> {
  raster::Canvas scratch(width, height);
  const raster::Paint fill = raster::Paint::solid(math::Color::rgb(255, 255, 255));
  scratch.fill_path(local, fill);
  for (int step = 1; step <= steps; ++step) {
    scratch.fill_path(local.translated(static_cast<float>(step), 0.0f), fill);
  }
  std::vector<float> coverage(static_cast<std::size_t>(out_width) *
                              static_cast<std::size_t>(out_height));
  const float sample_count = static_cast<float>(supersample) * static_cast<float>(supersample);
  for (int y = 0; y < out_height; ++y) {
    for (int x = 0; x < out_width; ++x) {
      float total = 0.0f;
      for (int sy = 0; sy < supersample; ++sy) {
        for (int sx = 0; sx < supersample; ++sx) {
          total +=
              static_cast<float>(scratch.pixel_at(x * supersample + sx, y * supersample + sy).a) /
              255.0f;
        }
      }
      coverage[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) +
               static_cast<std::size_t>(x)] = sample_count > 0.0f ? total / sample_count : 0.0f;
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
  // 亚像素低通滤波可由环境变量关掉（对照实验/排障用）：`ST_TEXT_LCD_FILTER=0`。
  if (const auto value = fs::read_env("ST_TEXT_LCD_FILTER"); value.has_value()) {
    subpixel_filter_ = !(*value == "0" || *value == "off" || *value == "false");
  }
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

void TextRenderer::set_coverage_correct(CoverageCorrect mode) noexcept {
  if (mode == coverage_correct_) return;
  coverage_correct_ = mode;
  // 与 `set_coverage_gamma` 同理：位图随映射变，旧位图留着只会白占预算。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_coverage_contrast(float contrast) noexcept {
  const float clamped = std::clamp(contrast, 0.0f, 1.0f);
  if (clamped == coverage_contrast_) return;
  coverage_contrast_ = clamped;
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_subpixel_strength(float strength) noexcept {
  const float clamped = std::clamp(strength, 0.0f, 1.0f);
  if (clamped == subpixel_strength_) return;
  subpixel_strength_ = clamped;
  // 与 gamma 同理：强度改的是**位图内容**，旧位图留着只会白占预算。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_lcd_taps(std::span<const float, 5> taps) noexcept {
  std::array<float, 5> normalized{};
  float sum = 0.0f;
  for (float tap : taps) {
    if (!(tap >= 0.0f)) return;   // 负数/NaN 一律拒绝（保持当前权重）
    sum += tap;
  }
  if (!(sum > 0.0f)) return;      // 全零没有方向，同样拒绝
  for (std::size_t i = 0; i < normalized.size(); ++i) {
    normalized[i] = taps[i] / sum * 256.0f;   // 归一化到 256，与历史默认核同一量级
  }
  if (normalized == lcd_taps_) return;
  lcd_taps_ = normalized;
  // 权重改的是**位图内容**（子像素值被重新分配），旧位图必须作废。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_weight_curve(WeightCurve curve) {
  weight_curve_ = std::move(curve);
  // 曲线改的是**位图内容**（每字号的 γ/对比度），旧位图必须作废。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_coverage_contrast_strength(float strength) noexcept {
  const float clamped = std::clamp(strength, 0.0f, 3.0f);
  if (clamped == coverage_contrast_strength_) return;
  coverage_contrast_strength_ = clamped;
  // 与 gamma 同理：改的是**位图内容**。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_ink_compensation(bool enabled) noexcept {
  if (enabled == ink_compensation_) return;
  ink_compensation_ = enabled;
  // 与 gamma 同理：补偿改变的是**位图内容**，旧位图留着只会白占预算。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_coverage_gamma(float gamma) noexcept {
  const float clamped = sanitize_coverage_gamma(gamma);
  if (clamped == coverage_gamma_) return;
  coverage_gamma_ = clamped;
  // 覆盖率位图随指数变（见头文件），旧位图不能留着——留着不会出错（键已区分），
  // 但会白占最多 24 MiB 预算把当前指数下的热字形挤出去。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_fitted_gamma(float pixel_size, float gamma) noexcept {
  const float size = pixel_size > 0.0f ? pixel_size : 0.0f;
  const float value = size > 0.0f ? sanitize_coverage_gamma(gamma) : 0.0f;
  if (size == fitted_gamma_size_ && value == fitted_gamma_) return;
  fitted_gamma_size_ = size;
  fitted_gamma_ = value;
  // 与 `set_coverage_gamma` 同理：它改的是**位图内容**，旧位图留着只会白占预算。
  const std::scoped_lock lock(cache_->mutex);
  cache_->glyphs.clear();
  cache_->lru_order.clear();
  cache_->glyph_bytes = 0;
}

void TextRenderer::set_supersample(float factor) {
  supersample_ = factor < 1.0f ? 1.0f : factor;
  const std::scoped_lock lock(cache_->mutex);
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

auto TextRenderer::glyph_bitmap_of(char32_t codepoint, float pixel_size, FontRole role,
                                    int embolden_steps, bool bold) const
    -> std::shared_ptr<const GlyphBitmap> {
  return glyph_bitmap_of_phase(codepoint, pixel_size, 0, 0, role, embolden_steps, bold);
}

auto TextRenderer::glyph_bitmap_of_phase(char32_t codepoint, float pixel_size, int subpixel_x,
                                         int subpixel_y, FontRole role, int embolden_steps,
                                         bool bold) const
    -> std::shared_ptr<const GlyphBitmap> {
  const FontFace* face = stack_->find_face(codepoint, role, bold);
  if (face == nullptr) return nullptr;
  const auto id = face->glyph_index(codepoint);
  if (!id.has_value()) return nullptr;
  return glyph_bitmap(*face, *id, pixel_size, embolden_steps, glyph_class_of(codepoint), subpixel_x,
                      subpixel_y);
}

/// 合成加粗的步数换算：把物理像素半径换成**当前模式下的采样格步数**。
///
/// 采样格 = 一次叠填位移的最小有效量。水平方向的采样密度在两种模式下不同：
/// 灰度是 `supersample`（1 物理像素 / supersample），亚像素是 `3 × supersample`
/// （每物理像素三个子像素）。按采样格取整才能保证位移真的生效
/// （否则会被栅格化取整吃成 0——症状是「字重档位看起来没有任何区别」）。
auto TextRenderer::embolden_steps(float pixel_radius) const noexcept -> int {
  // **合成加粗已禁用**（本框架的硬性取向，见 `st/ui/text_port.hpp` 的 `embolden_radius`）。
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
                                int subpixel_y) const
    -> std::shared_ptr<const GlyphBitmap> {
  const std::uint32_t size_bucket = size_key(pixel_size);
  const int steps = std::clamp(embolden_steps, 0, TextRenderer::kMaxEmboldenSteps);
  // 缓存键 = 逐字段 FNV-1a 混合，而不是"移位后 XOR 拼装"。
  //
  // 两者看起来等价，实际不然：XOR 拼装**只有位段互不重叠**时才等价于元组，
  // 一旦重叠（或字段被移出 64 位）不同的 (face, glyph, size) 就会落到同一个键，
  // 症状是**取到别人的字形**——字宽不变（CJK 全角等宽）、肉眼看到的就是"字变了"。
  // 实测就踩到过：`supersample*8 << 60` 在 supersample ≥ 4 时会整体移出 64 位，
  // 也就是"没有参与键"。混合式写法对任意位宽的字段都安全，也不需要人肉核对位段。
  const auto mix = [](std::uint64_t seed, std::uint64_t value) noexcept -> std::uint64_t {
    return (seed ^ value) * 1099511628211ULL;
  };
  /// 吸附幅度上限（物理像素）——**恒为网格拟合的默认值 0.5**。
  ///
  /// 为什么要有这个具名常量而不是直接把默认值写在选项里：它是**被实测排除过的旋钮**，
  /// 留个名字与依据，免得下一个人重复摸它。
  ///
  /// 实测（`tools/weight_spread_probe.cpp` + `ST_TEXT_MAXSHIFT` 对照，汉字 @物理 20.25px）：
  /// 把它从 0.5 扫到 0.05，**逐字墨量分布逐位不变**——因为宽度量化分支给护栏的预算是
  /// `max_shift + grid/2`，`grid/2`（ss=2 时 = 1.0 物理像素）把差异全淹没了。
  /// 即**它不是“字间不一致”的杠杆**；真正的杠杆见 DESIGN §4.3.7.8。
  ///
  /// 本常量**按物理像素定义**（与头文件口径一致），不随采样倍率变。
  const float fit_max_shift = 0.5f;
  // 墨量补偿由渲染器开关决定（`set_ink_compensation`）：它是**位图内容**的一部分，
  // 所以既进缓存键、也由调用方（app）按默认档位设置，而不是在这里读环境变量——
  // 读写环境变量的开关既不可测、也不会进键。
  // ⚠ 这里 `effective_size` 还没定义（缓存键在函数前段），用 `size_bucket` 自己换算——
  // 与下面 `gamma_bucket` 同一手法。漏了这一步会在编译期报"使用未定义变量"。
  const float fit_size_px = static_cast<float>(size_bucket) / 4.0f;
  const bool ink_compensate =
      ink_compensation_ && effective_grid_fit(fit_size_px) != GridFitMode::Off;
  const auto supersample_bucket = static_cast<std::uint64_t>(std::lround(supersample_ * 8.0f));
  // 覆盖率 gamma 同样进键：它是对**同一字形**的位图做不同映射，不进键就会取到上一个指数的字
  // （症状是“改了参数却看不出变化”，直到某个字形被淘汰才“突然生效”）。
  // **用逐字形实际生效值**：分档覆盖生效时，`coverage_gamma_` 不足以区分两个字号档。
  // **用逐字形实际生效值**：分档覆盖生效时，`coverage_gamma_` 不足以区分两个字号档。
  // 这里必须用 `size_bucket` 自己换算（`effective_size` 到后面才定义——缓存键在函数前段）。
  // **字形类分档也必须进键**：同一个字形在"默认档"与"类覆盖档"下是两份不同位图，
  // 键里只放 `effective_gamma` 会让两档互相取到对方的位图（症状：改了类 γ 看不出变化，
  // 直到缓存淘汰才"突然生效"——与 gamma/加墨/量化同类的疏漏）。
  const float size_px = static_cast<float>(size_bucket) / 4.0f;
  const float class_gamma_for_key = class_gamma_[glyph_class_index(glyph_class)];
  const auto gamma_bucket = static_cast<std::uint64_t>(std::lround(
      (      class_gamma_for_key > 0.0f ? class_gamma_for_key : effective_gamma(size_px)) * 100.0f));
  // 校正模式与 Skia 模式的对比度也要进键：同理由——不同映射 = 不同位图。
  const auto correct_bucket =
      static_cast<std::uint64_t>(coverage_correct_) * 1000U +
      (coverage_correct_ == CoverageCorrect::Skia ||
               coverage_correct_ == CoverageCorrect::SkiaCorrect
           ? static_cast<std::uint64_t>(std::lround(coverage_contrast_ * 100.0f))
           : 0U);
  // 渲染模式**必须进键**：灰度与亚像素的覆盖率位图排布不同（1 项/像素 vs 3 项/像素），
  // 混用等于按错误长度解读（表现是"字缺一块"或"字整片消失"，且只在切换模式的那一刻出现）。
  //
  // **大字号自动关亚像素**（Skia 的 `SK_MAX_SIZE_FOR_LCDTEXT = 48`，见
  // `SkScalerContext.cpp:1156-1176`）：超过该字号时亚像素的提升不可觉察，
  // 却总是更占内存、画得更慢。
  const bool lcd = subpixel_ && pixel_size < kMaxSizeForLcd;
  // 网格拟合模式同样要进键：拟合前后是两份不同的位图（边缘相位不同），
  // 与亚像素同理——混用会取到“不符合当前模式”的字形（症状是“开关看起来没生效”）。
    // **拟合的字号上限也必须进键**：同一 `grid_fit_` 下，上限 15 与 16 在 15.5px 上
    // 产生不同位图（一个拟合、一个不拟合）——不进键就会互相取到对方的位图。
    const auto fit_bucket = static_cast<std::uint64_t>(grid_fit_) * 100000U +
                            static_cast<std::uint64_t>(
                                std::lround(grid_fit_max_size_ * 10.0f));
  // **拟合的数值参数也必须进键**（`max_shift` 等）：它们改变的是**位图内容**
  //（边缘吸附到哪、吸不吸），与模式位同理。
  // 实测踩到：加了 `ST_TEXT_MAXSHIFT` 对照开关后扫描四个值得到**逐位相同**的结果，
  // 排查半天才发现是取到了缓存里同一份位图——“参数改了却看不出变化”。
  const auto fit_shift_bucket = static_cast<std::uint64_t>(std::lround(fit_max_shift * 100.0f));
  // 墨量补偿同样进键：它改变位图内容（同 gamma 一类的映射变化）。
  //
  // ⚠ 字面量一律写成 `std::uint64_t{…}` 而不是 `1ULL`：在 LP64 平台上
  // `unsigned long` ≠ `unsigned long long`，而初始化列表要求**所有**元素同一类型——
  // 一个 `1ULL` 会让整条链推导失败（-Werror 下直接编译不过，且只在 Linux/macOS 暴露）。
  const auto ink_bucket = ink_compensation_ ? std::uint64_t{1} : std::uint64_t{0};
  // **笔画加墨同样进键**：它改的是位图里笔画的宽度（形变），与墨量补偿/gamma 同一类疏漏
  // ——漏了就会"开了加墨看不出变化"。
  const auto darken_bucket =
      (stem_darkening_ && face.is_cff()) ? std::uint64_t{1} : std::uint64_t{0};
  // **亚像素滤波强度也进键**：它直接改位图的子像素值（锐度与彩边的取舍），
  // 漏掉就会“改了 ST_TEXT_LCD_TAPS 看不出变化”（与 gamma/墨量补偿同一类疏漏）。
  std::uint64_t taps_bucket = 0;
  for (const float tap : lcd_taps_) {
    taps_bucket = taps_bucket * 31ULL + static_cast<std::uint64_t>(std::lround(tap * 16.0f));
  }
  // **亚像素强度同样进键**：它改的是三通道 α 的相对差（彩边强度），与滤波同一类
  // ——漏掉就会“改了 ST_TEXT_SUBPIXEL_STRENGTH 看不出变化”。
  const auto strength_bucket =
      static_cast<std::uint64_t>(std::lround(subpixel_strength_ * 100.0f));
  // **对比度（S 曲线）同样进键**：它改位图映射（与 gamma 同一类）。
  const auto contrast_bucket =
      static_cast<std::uint64_t>(std::lround(coverage_contrast_strength_ * 100.0f));
  // **字重曲线必须进键**：它按物理字号改每档的 γ/对比度，不进键会取到别的字号的位图。
  // 用采样点数量 + 每点量化值拼一个摘要（曲线变更时几乎必然不同）。
  std::uint64_t curve_bucket = static_cast<std::uint64_t>(weight_curve_.samples().size());
  for (const auto& s : weight_curve_.samples()) {
    curve_bucket = curve_bucket * 31ULL +
                   static_cast<std::uint64_t>(std::lround(s.pixel_size * 4.0f));
    curve_bucket = curve_bucket * 31ULL +
                   static_cast<std::uint64_t>(std::lround(s.gamma * 100.0f));
    curve_bucket = curve_bucket * 31ULL +
                   static_cast<std::uint64_t>(std::lround(s.contrast * 100.0f));
  }
  // **合成加粗步数必须进键**：它是同一字形的不同笔画宽度版本，
  // 混用等于把 Regular 的位图当成 SemiBold 的（症状：“字重一会儿生效一会儿不生效”）。
  // **逐字段顺序混合**（不是“移位后 XOR 拼装”）——六层嵌套的 `mix(mix(...))` 写起来
  // 极易多一个或少一个括号（改这条链时就当场出现过：多了一层）。折成列表既不可能数错括号，
  // 也让“键里到底有哪几个字段”一眼可数——而这份字段表就是缓存正确性的全部依据。
    // **亚像素相位也必须进键**：同一字形的 4 个相位是**不同位图**（边缘相位不同），
  // 混用等于把上一个相位的位图当这个用——症状是“某些字突然变模糊/变锐”。
  // 按 Skia 的 `SkPackedGlyphID` 语义：它把亚像素位置直接编进字形 ID。
  const auto subpixel_bucket = static_cast<std::uint64_t>(std::clamp(subpixel_x, 0, 3)) * 4U +
                               static_cast<std::uint64_t>(std::clamp(subpixel_y, 0, 3));
  std::uint64_t key = st::hash::fnv1a64(face.path());
  for (const std::uint64_t field :
       {static_cast<std::uint64_t>(face.face_index()), static_cast<std::uint64_t>(glyph),
        static_cast<std::uint64_t>(size_bucket), supersample_bucket, gamma_bucket,
        correct_bucket, lcd ? std::uint64_t{1} : std::uint64_t{0}, fit_bucket, fit_shift_bucket,
        ink_bucket, darken_bucket, taps_bucket, strength_bucket, contrast_bucket, curve_bucket,
        static_cast<std::uint64_t>(steps), subpixel_bucket}) {
    key = mix(key, field);
  }
  {
    const std::scoped_lock lock(cache_->mutex);
    if (const auto iterator = cache_->glyphs.find(key); iterator != cache_->glyphs.end()) {
      // 命中：提到 LRU 头部（真 LRU——被复用的字形永远不会被"周期性全清"波及）
      cache_->lru_order.splice(cache_->lru_order.begin(), cache_->lru_order,
                               iterator->second.lru);
      return iterator->second.bitmap;
    }
  }

  const FontMetrics& metrics = face.metrics();
  const float units = metrics.units_per_em > 0.0f ? metrics.units_per_em : 1000.0f;
  const float effective_size = static_cast<float>(size_bucket) / 4.0f;
  const int supersample = std::max(1, static_cast<int>(std::lround(supersample_)));
  // **降采样在 gamma 空间做**（见 `set_coverage_gamma`）：子样本平均是 gamma 空间的线性操作，
  // 若先把每个子样本拉到线性光再平均、再回 gamma 空间，两次变换的开销就落到字形栅格化的内层循环
  // （一个 CJK 字形 ss=2 时有 3×2×2 = 12 次每像素）。两种口径的差异在 α∈[0.2,0.8] 处最大约 3%，
  // 低于本校正要消的 13.6% 一个数量级，所以取便宜的那个。
  /// Skia 模式的 LUT（256 项，`[0,1]` 浮点）。逐行复刻 `skia@8643b1d`
  /// `SkTMaskGamma_build_correcting_lut`，与 `tools/skia_lut_compare.py` 同口径。
  ///
  /// 与 gama 模式的根本区别：**它是方向性的**。`dst = 1 − src` 是“对背景的猜测”，
  /// 所以黑字（src=0）走「线性反解 + 对比度补回」、白字（src=255）只走线性反解。
  /// 实测：黑字 contrast=0 时输出 31/68/119（≈ 我们的 γ=2.2）；
  /// 白字时输出 137/188/225（另一条曲线，且 contrast 完全无效）。
  const auto build_skia_lut = [](std::uint32_t argb, float contrast) noexcept
      -> std::array<float, 256> {
    // 新版路径（SkiaCorrect 模式）走独立的 `rasterize_skia`，本 LUT 只为旧的
    // `CoverageCorrect::Skia` 保留：两者语义不同（旧版不分桶、不分通道），
    // 不能共用一个实现，否则旧模式的输出会静默变样。
    const auto srgb_to_linear = [](float u) noexcept -> float {
      return u <= 0.04045f ? u / 12.92f : std::pow((u + 0.055f) / 1.055f, 2.4f);
    };
    const auto linear_to_srgb = [](float u) noexcept -> float {
      return u <= 0.0031308f ? u * 12.92f : 1.055f * std::pow(u, 1.0f / 2.4f) - 0.055f;
    };
    // 只用**绿通道**当亮度索引（SkTMaskGamma<3,3,3> 也是每通道一张小表；
    // 而覆盖率是三通道同一个标量，按亮度选表才是正确口径，见 `correct` 的说明）。
    const float src = static_cast<float>((argb >> 8) & 0xFFU) / 255.0f;
    const float lin_src = srgb_to_linear(src);
    const float dst = 1.0f - src;
    const float lin_dst = srgb_to_linear(dst);
    const float adjusted = contrast * lin_dst;   // ← 只对深字浅底生效的那一项
    std::array<float, 256> lut{};
    for (int i = 0; i < 256; ++i) {
      const float raw = static_cast<float>(i) / 255.0f;
      const float srca = raw + (1.0f - raw) * adjusted * raw;   // apply_contrast
      const float dsta = 1.0f - srca;
      const float out = linear_to_srgb(lin_src * srca + dsta * lin_dst);
      const float result = (out - dst) / (src - dst);            // 反解 blit 会做的事
      lut[static_cast<std::size_t>(i)] = std::clamp(result, 0.0f, 1.0f);
    }
    return lut;
  };
  const std::array<float, 256> skia_lut =
      coverage_correct_ == CoverageCorrect::Skia ? build_skia_lut(text_color_, coverage_contrast_)
                                                 : std::array<float, 256>{};
  const bool use_skia_lut = coverage_correct_ == CoverageCorrect::Skia;
  // **生效 gamma 的优先级**（从高到低）：
  //   1. 字形类分档（`set_class_gamma`）——“只动这一类”的窄口径修正
  //   2. **字重曲线**（`set_weight_curve`）——按实际物理字号连续查表
  //   3. 字号二档（`set_fitted_gamma`）——历史接口，已知会在边界跳变
  //   4. 全局 `coverage_gamma_`
  const float class_gamma = class_gamma_[glyph_class_index(glyph_class)];
  const WeightCurve::Value curve_value =
      weight_curve_.evaluate(effective_size, effective_gamma(effective_size),
                             coverage_contrast_strength_);
  const float glyph_gamma = class_gamma > 0.0f ? class_gamma : curve_value.gamma;
  const float contrast_strength = curve_value.contrast;
  const auto correct = [&skia_lut, use_skia_lut, glyph_gamma, contrast_strength](
                           float value) noexcept -> float {
    if (value <= 0.0f || value >= 1.0f) return value;
    if (use_skia_lut) {
      const float scaled = value * 255.0f;
      const auto index = static_cast<std::size_t>(std::clamp(scaled, 0.0f, 255.0f));
      const std::size_t next = std::min<std::size_t>(index + 1U, 255U);
      const float frac = scaled - static_cast<float>(index);
      return skia_lut[index] * (1.0f - frac) + skia_lut[next] * frac;
    }
    float result = value;
    if (glyph_gamma != 1.0f) {
      // 1 − (1−α)^(1/g)：黑字白底时码值 code' = (1−α)^(1/g)
      result = 1.0f - std::pow(1.0f - result, 1.0f / glyph_gamma);
    }
    // —— **对比度（S 曲线）层**：γ 之后的第二步 ——
    //
    // 为什么 γ 不够：γ 是单调幂函数，只能把整条曲线往一个方向拉。
    // 实测（暗色主题 15px，以 VS Code 为参照的覆盖率分布）：
    //   gamma 0.30 → 满黑 30.5%，但中段(0.2~0.4) 只剩 5.0%（目标 9.8%）
    //   gamma 0.40 → 满黑 26.5%，中段 7.7%
    // 即：**压低 γ 能把中段压死，却换不来足够的满黑像素**。
    // VS Code 的分布是“两端抬、中段压”，而幂函数做不出这个形状。
    //
    // 这条 S 曲线复刻 Skia 的 `apply_contrast`：`a' = a + (1−a)·c·a`
    // —— 它把 a∈(0,1) 整体往上推（低覆盖率推得多、满黑不动），
    // 正好补上“满黑不够”那一段，且**保留 γ 已经调好的中段位置**。
    //
    // 与 Skia 模式的区别：Skia 那条用 `contrast·lin_dst` 做方向选择，
    // 在**浅字深底**（用户编辑器场景）下 `lin_dst≈0` → 完全失效（实测 c=0~3 输出逐位相同）。
    // 这里不分方向、直接施加，所以两种主题都能用。
    if (contrast_strength > 0.0f) {
      result = result + (1.0f - result) * contrast_strength * result;
    }
    return std::clamp(result, 0.0f, 1.0f);
  };
  const float scale = effective_size * static_cast<float>(supersample) / units;
  /// 宽度量化的适用上限（**物理像素**）。
  ///
  /// 量化（把宽度取到整数像素 + 放宽远边位移预算）的收益是「整根笔画落成满黑像素」——
  /// 这只在笔画本身细到无法自己盖满一个像素时才有意义。笔画粗了之后自己就有满黑像素，
  /// 量化只剩代价（墨量偏差最大 0.5px，实测 22px CJK 会从 +0.4% 升到 +3.5%）。
  ///
  /// 边界值 21 不是拍的：UI 正文最大 14 逻辑 px × 1.5 DPI = **21 物理像素**，
  /// 而 22 以上（大标题/大数字）已经不需要量化——两个区间的实测各有依据。
  /// 宽度量化的适用上限（**物理像素**）。
  ///
  /// 量化（把宽度取到整数像素）的收益是「整根笔画落成满黑像素」——只在笔画细到
  /// 无法自己盖满一个像素时才有意义；笔画粗了之后自己就有满黑像素，量化只剩代价。
  ///
  /// ⚠ 2026-10-06 起**量化本身另有一道适用闸**（`grid_fit` 的 `kMaxQuantizeErrorPx`）：
  /// 取整误差超过 0.2 物理像素的笔画不量化。原因是实测发现量化会把"字体设计上的
  /// 宽度小差异"放大成大差异（11px 下大写竖笔 1.7→2、小写 1.5→1，比值 1.10 → 1.56，
  /// 用户看到的就是「H/1/B 比浏览器粗、a/n/l 比浏览器细」）。
  /// 有了那道闸，本阈值只需回答"哪些**字号档**值得考虑量化"，21 这个值仍成立。
  constexpr float kQuantizeBelowPx = 21.0f;
  /// **宽度量化开关的环境变量覆写**（对照实验用，`ST_TEXT_QUANTIZE=0/1`）。
  ///
  /// 为什么要这个口子：实测发现在 20.25px 上**字间墨量极差从 18%（fit=off）
  /// 涨到 34%（fit=normal）**——而本档（≤21px）正好开着宽度量化，
  /// 它是“逐条笔画各自 `round`”且**逐字独立**，因此是“字间不一致”的首要嫌疑。
  /// 用这个开关把它单独二分（其余拟合逻辑不动），而不是靠推断。
  const bool quantize_enabled = [] {
    if (const auto value = fs::read_env("ST_TEXT_QUANTIZE"); value.has_value() && !value->empty()) {
      return !(*value == "0" || *value == "false" || *value == "off");
    }
    return true;
  }();
  // Skia 完整管线模式（`CoverageCorrect::SkiaCorrect`）：采样密度、滤波、映射三层
  // 全部按 Skia 语义，两条分支（灰度/亚像素）各自走 `rasterize_skia_*`。
  const bool skia_mode = coverage_correct_ == CoverageCorrect::SkiaCorrect;
  // Skia 的参数用**量化后**的值建表（`SkScalerContextRec` 就是这么存的），
  // 否则与 Skia 差一档。默认取 Skia 的宏：gamma=0（sRGB）、contrast=0.5。
  const skia::MaskGamma skia_gamma = skia_mode
      ? skia::MaskGamma::build(skia::external_contrast(
                                   skia::internal_contrast(coverage_contrast_)),
                               skia::external_gamma(skia::kDefaultGamma))
      : skia::MaskGamma{};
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
    const int padding = 1;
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
    // **该字号下实际生效的拟合模式**（见 `set_grid_fit_max_size`）：拟合在 UI 字号段
    // 对覆盖墨量是正收益、大字号转为轻微负收益；本变量是所有拟合路径的**唯一入口**，
    // 漏改任何一处都会让"按字号闸"只对某一条分支生效。
    //
    // **有亚像素相位时关闭拟合**：拟合的职责就是“把边缘吸到网格上”，
    // 而相位的职责恰恰是“把边缘放到非网格位置”——两者直接对冲。
    // 实测：不做这个互斥，相位平移会被拟合吸回去，
    // `skia_full_subpixel_phase_changes_bitmap` 的覆盖率差异降到 0（看起来“相位没生效”）。
    // 与 Skia 的取向也一致：它没有网格拟合这一层，完全靠亚像素位置定相位。
    const bool has_phase = subpixel_x != 0 || subpixel_y != 0;
    const st::text::GridFitMode active_fit =
        has_phase ? st::text::GridFitMode::Off : effective_grid_fit(effective_size);
    st::text::GridFitOptions fit_options{.mode = active_fit,
                                               // **细笔画才量化宽度**：量化的收益（根笔画落成满黑像素）只存在于
                                               // 「宽度 < 2 物理像素」的字号区间；粗笔画自己就有满黑像素，
                                               // 量化只剩墨量偏差（实测 22px CJK 从 +2.5% 升到 +3.5%）。
                                               .quantize_width = quantize_enabled && effective_size <= kQuantizeBelowPx,
                                               // **吸附幅度上限**（物理像素）：见下方常量说明。
                                               .max_shift = fit_max_shift,
                                               .grid = static_cast<float>(supersample)};
    // 加墨在**指定初始化器之外**单独赋值：`-Werror` 下指定初始化器的顺序必须与
    // 结构体声明顺序一致，而加墨字段声明在 `grid` 之后——写在列表里就会编译失败。
    // **加墨只对 CFF 字体**（FreeType 的规则：TrueType 的指令已保证笔画不为零宽，
    // 再加墨会过粗。实测真型字体本来就比浏览器深 1.09）。
    fit_options.stem_darkening = stem_darkening_ && face.is_cff();
    // `fit_slant_ == 0` = 不覆盖，用头文件的默认值（不在两处各写一份常数）。
    st::text::GridFitOptions effective_options = fit_options;
    if (fit_slant_ > 0.0f) effective_options.max_edge_slant = fit_slant_;
    if (min_stem_coverage_ >= 0.0f) effective_options.min_stem_coverage = min_stem_coverage_;
    // **字体自带的笔画提示**（CFF `vstem`/`hstem`）——把"笔画在哪"从猜测换成权威数据。
    //
    // 按 `build_path` 的同一变换换算到拟合空间（y 翻转、乘 `scale`），
    // 并缩放到**拟合坐标空间**（`supersample`）。两条轴分开传：`vertical=true` 的
    // 横轴是 x（用 `scale * horizontal`），`false` 的横轴是 y（用 `-scale`）。
    // ⚠ **hints 只在亚像素分支（3× 横轴）注入**，见下方 `local_lcd` 处：
    //    上面这次拟合跑在 `horizontal=1` 的轮廓上，把 1× 空间的提示喂进去会与
    //    “该空间的 1 物理像素 = 3 子像素”口径冲突（`stems_from_hints` 按 `options.grid`
    //    把 hint 乘到空间单位里）；而亚像素分支会重建 3× 空间及其提示。
    const st::text::GridFitResult fit_result = st::text::grid_fit(local_unfitted, effective_options);
    const math::Path& fitted = fit_result.path;
    // 把“本可以对齐却没对”的漏网报出来（见 `GlyphBitmap::fit_rejected_stems`）：
    // 被拒笔画多的字形就是“同一字里粗细不一”的现场。
    bitmap->fit_rejected_stems = fit_result.rejected_stems;
    bitmap->fit_worst_rejected_shift = fit_result.worst_rejected_shift;
    bitmap->fit_stems = fit_result.vertical_stems + fit_result.horizontal_stems;
    bitmap->fit_hint_stems = fit_result.hint_stems;
    bitmap->fit_hint_seen = fit_result.hint_seen;
    bitmap->fit_hint_bound = fit_result.hint_bound;
    bitmap->fit_applied = fit_result.applied;
    bitmap->fit_funnel = fit_result.funnel;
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
      const std::size_t output_pixels =
          static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height);

      if (!lcd || width * kSubpixelColumns > kMaxSubpixelWidth) {
        if (lcd) {
          // 荒唐字号（子像素 scratch 会超宽）→ 退回灰度：**如实退回**，
          // 连 `format` 一起改成灰度，混合端才不会按 3 通道去读一张单通道图。
          bitmap->format = raster::CoverageFormat::Grayscale;
        }
        if (skia_mode) {
          // Skia 管线：横轴 `skia::kSamplesPerPixel` 采样（不是 `supersample`）×
          // 纵向 `supersample`。几何必须按同一比例重建，否则采样密度与轮廓尺度不匹配。
          //
          // **相位在这里也必须乘上 `kSpp`**：坐标被横向放大 `kSpp` 倍，
          // 同样的物理相位在采样空间里也就是 `kSpp` 倍。
          constexpr int kSpp = skia::kSamplesPerPixel;
          raster::Canvas skia_scratch(width * kSpp, height);
          const math::Path skia_local =
              build_path(static_cast<float>(kSpp))
                  .translated(static_cast<float>(-min_x * kSpp) +
                                  phase_x * static_cast<float>(kSpp * supersample),
                              static_cast<float>(-min_y) +
                                  phase_y * static_cast<float>(supersample));
          skia_scratch.fill_path(skia_local,
                                 raster::Paint::solid(math::Color::rgb(255, 255, 255)));
          bitmap->coverage = rasterize_skia_gray(skia_scratch, supersample, out_width, out_height,
                                                 skia_gamma);
        } else {
          // 合成加粗在**位图内按采样格平移叠填**（灰度下 1 个采样格 = 1/supersample 物理像素）
          // ——与亚像素分支同一套口径，见 `rasterize_grayscale`。
          const std::vector<float> raw =
              rasterize_grayscale(fitted, width, height, out_width, out_height, supersample, steps);
          bitmap->coverage.resize(raw.size());
          for (std::size_t index = 0; index < raw.size(); ++index) {
            bitmap->coverage[index] = correct(raw[index]);
          }
        }
      } else if (skia_mode) {
        // —— Skia 亚像素分支 ——
        // 横轴 4 采样：每个物理像素占 4 个采样列，三个子像素由 FIR 从这 4 个采样里加权而来
        // （而不是“每子像素一组采样”）。这是 Skia 与 FreeType 的结构差异：
        // FreeType 是 3 sample/px + 5-tap，Skia 是 4 sample/px + 12-tap 三组系数。
        constexpr int kSpp = skia::kSamplesPerPixel;
        raster::Canvas skia_scratch(width * kSpp, height);
        const math::Path skia_local =
            build_path(static_cast<float>(kSpp))
                .translated(static_cast<float>(-min_x * kSpp) +
                                phase_x * static_cast<float>(kSpp * supersample),
                            static_cast<float>(-min_y) +
                                phase_y * static_cast<float>(supersample));
        skia_scratch.fill_path(skia_local,
                               raster::Paint::solid(math::Color::rgb(255, 255, 255)));
        bitmap->format = raster::CoverageFormat::Lcd;
        bitmap->coverage = rasterize_skia_lcd(skia_scratch, supersample, out_width, out_height,
                                              skia_gamma);
      } else {
        // —— 亚像素（LCD）分支 ——
        // 几何按 x×3 光栅化到 **3×supersample 列 × supersample 行** 的 scratch：
        // 每个物理像素横跨 3·supersample 列，其中第 c 个子像素占连续 supersample 列。
        // 覆盖率逐子像素聚合 ⇒ 水平分辨率 3 倍（这就是 ClearType 类渲染的全部机理）。
        //
        // 包围盒**按灰度口径 ×3 推导**（而不是把 3 倍坐标重新算一遍 bounds）：
        // 两种模式的位图网格由此**逐像素重合**——开/关亚像素只改边缘合成方式，不挪字。
        raster::Canvas scratch(width * kSubpixelColumns, height);
        // **只能水平放大**：用 `build_path(horizontal=3)` 重新构一次，
        // 而不是 `Path::scaled(3)`——后者会把 x 与 y **一起**乘 3，
        // 于是字形被纵向拉到 3 倍高、只有上半部分落在画布里
        // （症状：文字像被切成两半。实测就踩到了，靠 1:1 截图对比定位）。
        // 只因为“反正是同一个轮廓”而换成 scaled 是错的：那两个函数的语义不同。
        math::Path local = build_path(static_cast<float>(kSubpixelColumns));
        // **亚像素空间里用字体自带的笔画提示重跑一次拟合**（方案 B 的落点）。
        //
        // 为什么必须在这里重跑而不是沿用上面那次：上面那次拟合跑在 `horizontal=1`
        // 的轮廓上（1 物理像素 = `supersample` 单位），而本分支的轮廓水平放大了 3 倍
        // （1 物理像素 = 3·supersample 单位）。hints 是按**物理像素**给的
        // （`stems_from_hints` 内部乘 `options.grid` 换算），在 3× 空间里必须重新换算，
        // 否则提示边缘会偏出三个子像素、`bind_hint_points` 接不上任何点
        // （实测症状：`fit_hint_seen` 恒为 0，看起来像"hint 没生效"，其实是换算口径错）。
        //
        // 位移的**水平 ×3** 由 `options.grid` 自身承担——吸附目标、宽度阈值、护栏预算
        // 全部按物理像素定义再乘 `grid`，所以这里只需换 hint 的换算与轮廓。
        // **字体自带的 hints：默认关闭（实验能力）**。
        //
        // 实测结论（2026-10-06，`docs/BACKLOG.md` P1 有完整数据）：解析、绑定、参与拟合
        // 三条链路都通了（`fit_hint_seen/bound/stems` 非零），但**收益极小**
        // （实心像素比 1.033 → 1.013），而且会破坏一条核心不变式——
        // `grid_fit_combines_with_subpixel_without_distortion` 报出「墨迹贴到位图上下边」
        // 与墨量变化 >6%：位图网格是**拟合之前**按未拟合轮廓定的、按设计不能随拟合变，
        // 而 hints 带来的额外位移把轮廓推出了那个预计算的包围盒。
        //
        // 语义错配是根因：hints 的正确用法是**先把提示吸附到网格、再让轮廓跟随**
        // （FreeType Adobe 引擎），那需要"提示 → 轮廓边"的归属并在提示后重算包围盒；
        // 当前实现是在"预计算网格 + 位移预算"的框架里复用几何法的路径。
        // 因此默认关闭，`ST_TEXT_USE_FONT_HINTS=1` 可开启（配合 `ST_TEXT_HINT_LOOSE=1`
        // 可复现上面那组缺陷，用于后续把它做对时对照）。
        const bool use_font_hints = [] {
          const auto value = fs::read_env("ST_TEXT_USE_FONT_HINTS");
          return value.has_value() && !(*value == "0" || *value == "false" || *value == "off");
        }();
        std::optional<st::text::GridFitResult> lcd_fit;
        if (active_fit != GridFitMode::Off && use_font_hints) {
          st::text::GridFitOptions lcd_options = effective_options;
          lcd_options.stem_hints.clear();
          const auto& raw_hints = face.stem_hints(glyph);
          // 传**物理像素**（`to_pixels`），`grid` 由 `options.grid` 自己承担。
          const float to_pixels = effective_size / units;
          lcd_options.stem_hints.reserve(raw_hints.size());
          for (const auto& hint : raw_hints) {
            const float factor = hint.vertical ? to_pixels : -to_pixels;
            lcd_options.stem_hints.push_back(
                StemHint{hint.lo * factor, hint.hi * factor, hint.vertical});
          }
          lcd_options.grid = static_cast<float>(supersample * kSubpixelColumns);
          // **hints 默认守几何法同一套护栏**（实测决定，不是保守起见）：
          //
          // 曾把 hints 的护栏放宽到 `max_stem_width=4 / max_shift=1 / max_drift=0.75`
          // （理由是"提示是字体设计者的权威数据，不该被猜错用的护栏拦住"），
          // 后果由回归测试当场抓住：`grid_fit_combines_with_subpixel_without_distortion`
          // 出现**墨迹贴到位图上下边**（形变把轮廓推出了预计算的包围盒——而网格是
          // 拟合**之前**定的、按设计不能随拟合变）与墨量变化 >6%。
          //
          // 根因是语义错配：hints 的"正确"用法是**先把提示吸附到网格、再让轮廓去跟随**
          // （FreeType Adobe 引擎），那需要"提示 → 轮廓边"的归属信息并在提示后重算包围盒；
          // 而我们是在"预计算的网格 + 0.5px 位移预算"下复用几何法的框架。
          // 因此这里如实退回同一套护栏（此时 Noto CJK 上多数提示会被拒，
          // 收益有限——见 `docs/BACKLOG.md` P1 的那条，别再重复调松它）。
          // `ST_TEXT_HINT_LOOSE=1` 保留宽松档，仅用于复现上面那组缺陷。
          if (fs::read_env("ST_TEXT_HINT_LOOSE").has_value()) {
            lcd_options.max_stem_width = 4.0f;
            lcd_options.max_shift = 1.0f;
            lcd_options.max_drift = 0.75f;
          }
          const math::Path local_lcd = local.translated(static_cast<float>(-min_x * kSubpixelColumns),
                                                          static_cast<float>(-min_y));
          lcd_fit = st::text::grid_fit(local_lcd, lcd_options);
          bitmap->fit_hint_stems = lcd_fit->hint_stems;
          bitmap->fit_hint_seen = lcd_fit->hint_seen;
          bitmap->fit_hint_bound = lcd_fit->hint_bound;
          bitmap->fit_stems = lcd_fit->vertical_stems + lcd_fit->horizontal_stems;
          bitmap->fit_applied = lcd_fit->applied;
          bitmap->fit_rejected_stems = lcd_fit->rejected_stems;
          bitmap->fit_worst_rejected_shift = lcd_fit->worst_rejected_shift;
          bitmap->fit_funnel = lcd_fit->funnel;
          local = lcd_fit->path;
        }
        // 网格拟合的位移是**灰度口径**的，水平放大后同步 ×3；竖直方向不动。
        // （不这么做的话，亚像素路径会把拟合后的轮廓直接放大，
        //   位移也跟着被乘 3——相位就完全错了。）
        if (active_fit != GridFitMode::Off && !lcd_fit.has_value()) {
          const auto base_points = local_unfitted.raw_points();
          const auto fitted_points = fitted.raw_points();
          if (base_points.size() == fitted_points.size() &&
              fitted_points.size() == local.raw_points().size()) {
            // `fit_dx` 是**位图局部**位移（拟合在局部坐标里做的），与轮廓坐标
            // 只差平移：delta 逐点相减后平移量自然消去。水平放大 3 倍同步。
            const float horizontal = static_cast<float>(kSubpixelColumns);
            auto scaled_points = local.raw_points();
            for (std::size_t index = 0; index < scaled_points.size(); ++index) {
              scaled_points[index].x +=
                  (fitted_points[index].x - base_points[index].x) * horizontal;
              scaled_points[index].y += fitted_points[index].y - base_points[index].y;
            }
            (void)local.set_raw_points(scaled_points);
          }
        }
        if (!lcd_fit.has_value()) {
          local = local.translated(static_cast<float>(-min_x * kSubpixelColumns),
                                   static_cast<float>(-min_y));
        }
        // **合成加粗**：把同一份轮廓沿水平正方向按**采样格**平移后重复填充。
        //
        // 为什么在**位图内**做而不是在贴图外层叠绘：位图的采样格固定（1 个 scratch 列
        // = 1 个子像素的 supersample 分之一），位移落在格点上、结果精确可缓存；
        // 而且**灰度与亚像素两条分支各做一次**，不会出现「亚像素下生效、
        // 灰度下被取整吃成 0」这类静默失效。
        scratch.fill_path(local, raster::Paint::solid(math::Color::rgb(255, 255, 255)));
        for (int step = 1; step <= steps; ++step) {
          const float shift = static_cast<float>(step);  // 采样格
          scratch.fill_path(
              local.translated(shift, 0.0f),
              raster::Paint::solid(math::Color::rgb(255, 255, 255)));
        }

        bitmap->coverage.assign(
            output_pixels * static_cast<std::size_t>(kSubpixelColumns), 0.0f);
        const float sample_count =
            static_cast<float>(supersample) * static_cast<float>(supersample);
        std::vector<float> row_subpixels(static_cast<std::size_t>(out_width) *
                                         static_cast<std::size_t>(kSubpixelColumns));
        for (int y = 0; y < out_height; ++y) {
          for (int x = 0; x < out_width; ++x) {
            for (int channel = 0; channel < kSubpixelColumns; ++channel) {
              float total = 0.0f;
              for (int sy = 0; sy < supersample; ++sy) {
                const int py = y * supersample + sy;
                for (int sx = 0; sx < supersample; ++sx) {
                  const int px = (x * kSubpixelColumns + channel) * supersample + sx;
                  total += static_cast<float>(scratch.pixel_at(px, py).a) / 255.0f;
                }
              }
              row_subpixels[static_cast<std::size_t>(x) * static_cast<std::size_t>(kSubpixelColumns) +
                            static_cast<std::size_t>(channel)] =
                  sample_count > 0.0f ? total / sample_count : 0.0f;
            }
          }
          // **gamma 校正整像素施加，且用同一个标量**（见下方说明）。
          // 标量取三通道均值而不是逐通道各自映射：逐通道会把彩边信息“各自拉直”，
          // 破坏“三通道覆盖率按同一比例缩放”的前提（而那个前提正是本模式的物理含义——
          // 一个像素只有一个几何覆盖率，R/G/B 只是同一条边的三种采样）。
          // **门禁必须把类 γ 算上**：只查 `coverage_gamma_` 时，若全局 γ=1.0（应用默认档
          // 在 γ=1 下调试、或用户显式关掉全局校正），类 γ 就**整段被跳过**——
          // 实测症状：`--gamma=1.00` 时开关 `ST_TEXT_HAN_GAMMA` 像素完全不变（两张图逐字节相同），
          // 而 `glyph_gamma` 明明已是类档值。灰度分支（1279 行）无此门禁，所以两边行为还不一致。
          if (coverage_gamma_ != 1.0f || use_skia_lut || glyph_gamma != 1.0f) {
            for (int x = 0; x < out_width; ++x) {
              const std::size_t base = static_cast<std::size_t>(x) * kSubpixelColumns;
              const float mean = (row_subpixels[base] + row_subpixels[base + 1U] +
                                  row_subpixels[base + 2U]) /
                                 3.0f;
              const float gain =
                  mean > 0.0f ? correct(mean) / mean : 0.0f;  // 0 → 保持全 0
              for (int channel = 0; channel < kSubpixelColumns; ++channel) {
                row_subpixels[base + static_cast<std::size_t>(channel)] *= gain;
              }
            }
          }
          // 滤波在**子像素轴**上做（像素边界对它无意义），所以整行 3×out_width 一起过。
          // 顺序：先 gamma 后滤波（不是相反）——滤波是“把墨在相邻子像素间摊开”的物理过程，
          // 发生在我们已经决定每个子像素该多黑的**之后**；反过来做会先把彩边摊平再映射，
          // 得到的不是任何一个真实混合空间的结果。
          if (subpixel_filter_) apply_lcd_filter(row_subpixels, lcd_taps_);
          // —— 亚像素强度（向灰度收缩）——
          //
          // 为什么需要这一步：三通道 α 直接用**几何覆盖率原样**时，彩边强度完全由字形
          // 轮廓与像素网格的相对位置决定，**没有任何可调旋钮**。实测对比：
          //   霜天原生亚像素 彩边均值 **74.4** / P90 166
          //   VS Code 实拍　 彩边均值 **43.7** / P90  80
          //   系统 ClearType 彩边均值  75.0 / P90 139
          // 即 VS Code（Chromium）用的是**弱化版的亚像素**，而我们的实现比系统 ClearType 还硬。
          //
          // 收缩公式：`α_c' = mean + (α_c − mean) · k`
          //   k = 1 → 原样（三通道完全独立，彩边最强）
          //   k = 0 → 三通道全等于 mean（退化为灰度，彩边为 0）
          // 关键性质：**逐像素均值不变**（Σα' = Σα），所以墨量与笔画粗细完全不受影响，
          // 只把“三通道的差异”按比例缩小。这正是 Chromium 的 ClearTypeLevel 做的事。
          //
          // 次序：放在滤波**之后**——滤波是物理摊墨（已在 gamma 后），
          // 而强度是“合成决策”；先摊平再收缩，才对应“先算真实覆盖率、再决定彩边多强”。
          if (subpixel_strength_ < 1.0f) {
            for (int x = 0; x < out_width; ++x) {
              const std::size_t base = static_cast<std::size_t>(x) * kSubpixelColumns;
              const float mean = (row_subpixels[base] + row_subpixels[base + 1U] +
                                  row_subpixels[base + 2U]) /
                                 3.0f;
              for (int channel = 0; channel < kSubpixelColumns; ++channel) {
                float& value = row_subpixels[base + static_cast<std::size_t>(channel)];
                value = mean + (value - mean) * subpixel_strength_;
              }
            }
          }
          std::copy(row_subpixels.begin(), row_subpixels.end(),
                    bitmap->coverage.begin() +
                        static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) *
                                                        static_cast<std::size_t>(out_width) *
                                                        static_cast<std::size_t>(kSubpixelColumns)));
        }
      }
    }
    // **拟合墨量补偿**（见 `ink_compensate` 的说明）。
    //
    // 比一次“不拟合”基准的墨量，把差用**幂次**归一化回 1.0——几何（边缘相位）不动，
    // 只改墨色深浅，所以锐度不受影响、而字间墨量一致拿回来。
    //
    // 幂次保持端点（0→0、1→1），因而**不会把背景提黑**；且与 gamma 同一口径——
    // 对亚像素也必须**整像素同一标量**（逐通道会破坏“三通道覆盖率按同一比例缩放”
    // 的物理前提，那是彩边的来源）。
    if (ink_compensate && !skia_mode && bitmap->width > 0 && bitmap->height > 0) {
      const std::vector<float> reference_raw =
          rasterize_grayscale(local_unfitted, width, height, bitmap->width, bitmap->height, supersample,
                              steps);
      double fitted_ink = 0.0;
      double reference_ink = 0.0;
      const int channels = subpixel_ ? kSubpixelColumns : 1;
      for (int y = 0; y < bitmap->height; ++y) {
        for (int x = 0; x < bitmap->width; ++x) {
          const std::size_t base_index =
              static_cast<std::size_t>(y) * static_cast<std::size_t>(bitmap->width) *
                  static_cast<std::size_t>(channels) +
              static_cast<std::size_t>(x) * static_cast<std::size_t>(channels);
          float mean_reference = 0.0f;
          for (int channel = 0; channel < channels; ++channel) {
            fitted_ink += static_cast<double>(bitmap->coverage[base_index +
                                                             static_cast<std::size_t>(channel)]);
            mean_reference +=
                correct(reference_raw[static_cast<std::size_t>(y) *
                                          static_cast<std::size_t>(bitmap->width) +
                                      static_cast<std::size_t>(x)]);
          }
          reference_ink += static_cast<double>(mean_reference) / static_cast<double>(channels);
        }
      }
      // **口径对齐**：子像素路径的覆盖率有 3 个通道，逐通道求和 ≈ 3 × 几何覆盖率，
      // 而灰度基准是 1 通道——不在同一口径上比会得到恒为 ~3 的 ratio
      // （实测踩到：ratio 全在 2.47~3.03，遂把补偿幂次算成荒唐值）。
      // 因此把主路径墨量除以通道数，与基准同口径。
      if (channels > 0) fitted_ink /= static_cast<double>(channels);
      if (fitted_ink > 0.0 && reference_ink > 0.0) {
        // 映射已发生（gamma/skia 已在其上）——幂次把**平均墨量**改回基准。
        // 界限防极端字形（如只有一根细竖）把幂次拉爆；0.01 的不敏感带避开浮点抖动。
        // **只提亮、不压暗**（`ST_TEXT_INK_DIRECTION=up`，默认）：
        // 拟合主要让字**变轻**（实测平均 −13%），把轻的补回基准即可修正观感上的
        // “有的字发灰”；而反向压暗一个**本来就对**的字，只会把另一个字弄坏——
        // 应用层实测：整向补偿让菜单栏极差从 34% 反而升到 40%，单向则站在 fit=off 的 18%。
        double ratio = fitted_ink / reference_ink;
        if (ratio > 1.0) ratio = 1.0;
        ratio = std::clamp(ratio, 0.5, 2.0);
        if (std::abs(ratio - 1.0) > 0.01) {
          // 通道均值口径：映射用同一标量 ⇒ 平均墨量 M' ≈ M^k ⇒ k = ln(M'/M) / ln(M)。
          double mean_mapped = 0.0;
          std::size_t counted = 0;
          for (const float value : bitmap->coverage) {
            if (value > 0.02f && value < 0.98f) {
              mean_mapped += static_cast<double>(value);
              ++counted;
            }
          }
          if (counted > 0) {
            mean_mapped /= static_cast<double>(counted);
            const double target = std::clamp(mean_mapped / ratio, 1.0e-3, 0.999);
            const double exponent = std::log(target) / std::log(mean_mapped);
            if (std::isfinite(exponent) && exponent > 0.0) {
              for (float& value : bitmap->coverage) {
                value = static_cast<float>(std::pow(static_cast<double>(value), exponent));
              }
              bitmap->ink_compensation = static_cast<float>(exponent);
            }
          }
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
  return bitmap;
}

auto TextRenderer::color_layers_of(char32_t codepoint, float pixel_size, FontRole role,
                                    int embolden_steps, bool bold) const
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
    layer.bitmap = glyph_bitmap(*face, source.glyph, pixel_size, embolden_steps, glyph_class);
    if (layer.bitmap == nullptr || layer.bitmap->coverage.empty()) continue;
    layers.push_back(std::move(layer));
  }
  return layers;
}

auto TextRenderer::draw(raster::Surface& surface, std::string_view utf8, math::Point origin,
                        float size, math::Color color, FontRole role, float embolden,
                        bool bold) const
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
    // 笔位是浮点，而字形位图在整数网格上。把**小数部分**量化成 2 bit（1/4 物理像素）
    // 相位，让字形按该相位栅格化，落点则取整到整像素——于是像素位置不抖，
    // 而边缘相位仍跟随真实笔位。
    //
    // 不做的影响（实测）：95% 的字形落在非整数相位，平均 0.21~0.34px 位置误差，
    // 表现为“字间疏密不匀、灰度不齐”。彩色字形同样适用，故在分支前统一算。
    const float phys_x = (origin.x + run.x) * device_scale;
    const float phys_y = baseline * device_scale;
    const auto phase_of = [](float v) noexcept -> int {
      float frac = v - std::floor(v);
      if (frac < 0.0f) frac += 1.0f;
      return static_cast<int>(std::lround(frac * 4.0f)) & 3;
    };
    const int sub_x = phase_of(phys_x);
    const int sub_y = phase_of(phys_y);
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
          const std::shared_ptr<const GlyphBitmap> layer_bitmap = glyph_bitmap(
              *run.face, source.glyph, pixel_size, embolden_steps, glyph_class, sub_x, sub_y);
          if (layer_bitmap == nullptr || layer_bitmap->coverage.empty()) continue;
          profile_pixels += static_cast<std::uint64_t>(layer_bitmap->width) *
                            static_cast<std::uint64_t>(layer_bitmap->height);
          // 与单色路径同一口径：落点用取整后的物理坐标，相位由位图承担。
          const auto layer_x = static_cast<int>(std::lround(phys_x)) + layer_bitmap->offset_x;
          const auto layer_y = static_cast<int>(std::lround(phys_y)) + layer_bitmap->offset_y;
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
        *run.face, run.glyph, pixel_size, embolden_steps, run.glyph_class, sub_x, sub_y);
    if (bitmap == nullptr || bitmap->coverage.empty()) continue;
    profile_pixels += static_cast<std::uint64_t>(bitmap->width) *
                      static_cast<std::uint64_t>(bitmap->height);
    // 落点用**取整后的**物理坐标：相位已由位图自身承担，再叠加就是重复施加
    // （表现为字形整体偏移半像素）。
    const auto x_begin =
        static_cast<int>(std::lround((origin.x + run.x) * device_scale)) + bitmap->offset_x;
    const auto y_begin = static_cast<int>(std::lround(baseline)) + bitmap->offset_y;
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
