#pragma once

/// 构建驱动：解析清单 → 生成编译命令 → **直接调用编译器**（不经 CMake/Make）→ 增量构建 → 链接。
/// 产物布局：`<root>/build/<profile>/{obj,bin}/…`。

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <optional>

#include "st/core/error.hpp"
#include "st/core/fs.hpp"
#include "st/pkg/compiler.hpp"
#include "st/pkg/manifest.hpp"

namespace st::pkg {

struct BuildOptions {
  std::string root{};                 ///< 工程根（空=清单目录）
  std::string profile{"debug"};       ///< debug / release / san
  std::string target{};               ///< 目标名（空=库目标：只编译不链接）
  /// 产物路径覆盖（空 = 用 `build/bin/<目标><后缀>`）。
  ///
  /// ## 唯一用途：重建构建工具自身
  ///
  /// `st` 是自举产物。重建它时默认落点 `build/bin/st.exe` **正是正在运行的文件**
  /// ——Windows 上链接器会报 `failed to write output … permission denied`。
  ///
  /// 所以 `st rebuild` 先编到临时路径（本字段），再 `MoveFile` 换上去
  /// （实测：对运行中的 exe 做重命名是允许的，直接覆盖不行）。
  ///
  /// Linux 上可以直接覆盖，本字段同样可用 —— 两平台走同一条代码路径。
  std::string output_override{};
  std::size_t jobs{0};                ///< 并行编译单元数（0=按**内存预算**与硬件并发推导，见 `pkg/memory.hpp`）
  /// 超大翻译单元的并发上限（0=自动：1）。超大单元按源文件字节数判定。
  std::size_t jobs_large{0};
  /// 可用内存预算（MiB；0=自动探测 cgroup/系统上限）。推导并行度用。
  std::uint64_t max_memory_mb{0};
  /// 交叉编译工具链名（空 = 本机）。命中 `Manifest::toolchains` 中的一项：
  /// 决定编译器、目标系统库、产物后缀与平台宏，并把产物/中间目录与本地档**隔离**。
  std::string toolchain{};
  /// 测试分片数（`st test --test-jobs N`；**1 = 单进程**，与分片前逐位等价）。
  ///
  /// N > 1 时测试可执行被启动 N 次、每次带 `--shard i/N` 各跑一段用例（见 `st/test/test.hpp`）。
  /// 只对 `run_tests` 生效（`build` 忽略它）。
  std::size_t test_jobs{1};
  /// 构建结束时不顺带刷新过期的测试二进制（`st build --no-tests`）。
  ///
  /// 默认 `false`：`st build` 会在测试目标过期时把它**只构建、不运行**地更新一遍，
  /// 避免「改了测试 → 构建 → 直接跑 st_tests → 验的是旧代码」。
  /// 只想快速跑应用的人可以关掉它换取更短的构建时间。
  bool no_tests{false};
  bool verbose{false};                ///< 打印每条编译命令
  bool force{false};                  ///< 忽略增量判定，全量重编
  /// **只检查不产出**（`st check`）：编译单元全部换成 `-fsyntax-only`。
  ///
  /// 为何要在同一条路径上做：单元枚举、标志组装、框架引用、嵌入生成物、第三方放宽
  /// 这几件事在这里是**共用**的——另写一份“检查用的枚举”迟早会与构建分叉，
  /// 而“检查过了但编不过”会被归咎于编译器差异，不是两套枚举不一致（最难查的那种偏）。
  /// 检查模式下：不写 `.o`/`.d`、不查共享对象缓存、不读 PCH、不链接。
  bool check_only{false};
  /// **构建后分离调试信息**（默认 true；命令行 `--no-strip` 关闭）。
  ///
  /// 背景（2026-10-14 产物评估）：`-g1` 并没有像预期那样小——`st.exe`（dev 档）实测
  /// **76.96MB，其中 89% 是 `.debug_*`**（`.debug_info` 47.8MB + `.debug_loclists` 13.2MB），
  /// 而 `.text` 只有 4.45MB。原因是 `-g1` 对 **C++ 模板实例**（libstdc++ 头里爆炸的实例化）
  /// 仍要为每个内联/模板函数生成行号表与 DIE 骨架。
  ///
  /// 而交付物**根本不需要**它：崩溃回溯要的只是「文件名 + 行号」，链接后一份
  /// `objcopy` 就能把它们搬到隔壁的 `<产物>.debug`——产物回到 4.6MB（-94%），
  /// 调试能力一点不丢（gdb 与崩溃器的 `addr2line` 都会找分离符号）。
  ///
  /// 为何**默认开**：不分离的代价是“每个交付物白胖 70MB”，而分离的代价是“零”
  ///（同一份 DWARF 只是换了个文件，且 gdb 自动认它）。想要单文件调试时
  ///（拷一个文件到别处 gdb）用 `--no-strip`。
  bool strip_debug{true};
  /// 使用预编译头（`include/st/pch.hpp`）。
  ///
  /// ## 现在**默认开**（2026-11-23，前提已变两次，这里把完整脉络写清）
  ///
  /// **退一步：那个“PCH 是净损失 +13%”的结论是错的。**
  /// 2026-11-22 那批测量用的标志集与 `.gch` 生成时的不一致，GCC **静默丢弃**了 PCH——
  /// 但丢弃前仍要读完 108 MB，于是量到的是“白读一遍再扔掉”。判据是 `-Winvalid-pch`，
  /// 它会直接说 `not used because 'NTDDI_VERSION' not defined`。用真实构建标志复测：
  /// PCH 是**净收益**（`color.cpp` −44.9%、`json.cpp` −41.7%、`canvas.cpp` −38.0%）。
  ///
  /// **那为何当时仍关？** 因为受益面太窄：PCH 只服务“非框架、非第三方”的 C++ 单元，
  /// 而本仓自建时所有 `src/` 都是框架单元（旧逻辑对它们一律跳过）——
  /// 实测 `st build gallery` 的 756 条编译命令里**只有 4 条**真吃到 PCH，
  /// 摊不回 592 ms 的固定成本。
  ///
  /// **现在两个前提都变了**：
  /// 1. PCH 产物搬到**全局缓存**（`~/.shuangtian/cache/pch/<档位+编译器+三元组哈希>`），
  ///    不再带工程路径 → 框架单元的编译命令重新变成“与引用方工程无关”，
  ///    缓存跨工程命中不受影响；
  /// 2. 创建 PCH 时**剔掉逐目标宏**（`ST_NO_WEBVIEW`/`ST_NO_SCRIPT`/`ST_NO_THREE` 与
  ///    `--define`），于是同一份 `.gch` 能被所有目标采纳（实测三种宏组合均报 `!` 采纳）。
  ///
  /// 于是 233/234 个框架单元全部受益：6 个代表单元实测合计 **−25.6%**。
  ///
  /// 想关掉用 `st build --no-pch`（排查“PCH 与某编译器不兼容”时用）。
  ///
  /// ⚠ **验证 PCH 是否真的生效，必须用 `-Winvalid-pch`**（或 `-H` 看 `!` / `x` 标记）。
  /// 只看“构建变快了”或“没报错”是不够的：标志不匹配时 GCC **静默忽略**，
  /// 不告警也不失败，现象就是“PCH 开了但一点用没有”。这条已踩过一次（即上文那个错误结论）。
  bool use_pch{true};
  /// **框架库预构建**（默认开；`--no-framework-lib` / `ST_NO_FRAMEWORK_LIB=1` 关）。
  ///
  /// 开：框架源编成共享归档（`<框架>/build/<档位>/fwlib/{base,cap-*}.a`），
  /// 引用方工程只编自己的源，**不再各自重编 388 个框架单元**。
  /// 机制与实测见 `src/pkg/build.cpp` 的 `FrameworkLibrary` 长注释。
  ///
  /// 关：退回源码级编译（与旧版一致）——排障用（怀疑框架库陈旧/串味时二分）。
  bool no_framework_library{false};
  /// **框架的包含目录**（绝对路径；空 = 本工程即框架或无框架）。
  ///
  /// ## 只用于一件事：PCH 的创建口径
  ///
  /// PCH（`include/st/pch.hpp`）**只含标准库与 `st/core/cxx.hpp`**，不依赖引用方工程的
  /// 任何头。而 `ensure_pch` 的 stamp 里包含**包含目录**（那是必要的：`-I` 变了，
  /// PCH 里的 `#include` 可能解析到不同文件）。
  ///
  /// 矛盾就在这：独立工程的 `include_dirs` 里含 `<工程>/include`，而 PCH 内容与它无关——
  /// 于是 A 工程建成、B 工程判无效重建、A 又判无效……实测同一个 `cache/pch/<键>` 的
  /// `.gch` 被反复塌写（108 MB、~4 s，每次重新解析整套标准库头）。
  ///
  /// 修法：**PCH 一律用框架的包含目录创建**——于是全部应用与框架自身算出同一个 stamp，
  /// 一份 `.gch` 被全部复用。消费端仍带各自的完整 `-I`（额外 `-I` 不影响 PCH 被采纳）。
  ///
  /// 这与 `pch_creating_flags` 剔逐目标宏是同一个道理的第二步：都是“把与 PCH 内容无关的
  /// 东西从创建口径里剔出去”。
  std::vector<std::string> framework_include_dirs{};
  /// **本构建是否就是“框架自身的库作用域”**（由 `build_framework_archive` 置真）。
  ///
  /// 为何不能从 `root != manifest.directory` 推断：框架库那一轮的 `root` **就是**框架目录
  /// （与 `framework_manifest.directory` 相等），推断会得出“不是框架作用域”的**反结果**
  /// ——于是 PCH 创建口径又回到引用方那一套，两边 stamp 不一致、反复重建。
  /// 这是“用间接信号推断身份”的典型陷阱，所以改为显式声明。
  bool framework_scope{false};
  /// **按需编译**（基于包级依赖图自动裁剪框架单元）。默认开，`--no-auto-prune` 关。
  ///
  /// 对应 Go 的“没被 import 的包不编译”：从目标自己的源出发算包闭包，
  /// 把闭包外、且不是目标自己的框架 `.cpp` 从编译集合里剔除。
  ///
  /// 为何默认开：全量编译 + 链接期裁剪的旧口径下，编译成本与应用用量无关——
  /// 不碰 3D/LSP/打包器的应用也要先把那些源编一遍（实测每个应用可剔除
  /// 11~14% 的框架单元）。
  ///
  /// 三道安全阀（缺一不可，详见 `auto_prune_units`）：
  /// - 目标写了 `include_sources`（声明式白名单）→ 完全跳过推导，以清单为准；
  /// - 目标源读不出 / 没有任何 `st/` include / 头文件全表拿不到 → 不裁（宁可多编）；
  /// - 裁错的失败模式是**链接期 undefined reference**（可见可定位），不是静默错。
  bool auto_prune{true};
  std::vector<std::string> extra_include_dirs{};
  std::vector<std::string> extra_flags{};
  /// **命令行宏**（`st build --define NAME=VALUE`）：裸名，不加 `-D`。
  ///
  /// 为何单独一个字段而不往 `extra_flags` 里塞 `-D...`：
  /// `build_language_flags` 只把 `defines` 拼成 `-D`，`extra_flags` 是原样拼的；
  /// 两者都能做到，但把宏放进 `extra_flags` 会**按位置生效**（在清单宏之后、
  /// 包含路径之前），而在这里它跟清单宏一视同仁、位置稳定，也自然进缓存键。
  ///
  /// 用途：打包出“配置已预置”的产物（如 `--define 'XIAOBAI_MODEL="…"'`），
  /// 而不往仓库里的 `st.pkg` 写部署参数。
  std::vector<std::string> extra_defines{};
};

struct BuildStats {
  std::string artifact{};
  /// 本次是否顺手重建了过期的测试二进制。
  ///
  /// 单独记一个字段，是为了让 CLI 能**明确告诉用户「你刚才看到的构建包含测试」**——
  /// 这件事必须可见：它的整个价值就在于消除「以为验了新代码，其实跑的是旧的」。
  bool tests_rebuilt{false};
  std::size_t units_total{0};
  std::size_t units_rebuilt{0};
  std::size_t units_cached{0};
  std::int64_t elapsed_ms{0};
  std::int64_t compile_ms{0};  ///< 编译阶段耗时（不含链接）
  /// 纯链接阶段耗时。**不等同于 `elapsed - compile`**：后者还包含目标单元（应用源码）的
  /// 编译——应用单元在库编译**之后**另起一轮，两者之间还夹着链接指纹比对，
  /// 把它算成"链接"会让耗时分解失真（改一个应用 .cpp 后"链接 9 s"其实是编译 8.5 s）。
  std::int64_t link_ms{0};
  std::size_t workers{0};      ///< 并行度（按内存预算推导而来，除非显式 `--jobs`）
  /// 超大翻译单元的并发上限（源文件 ≥ `kLargeUnitBytes` 者走这道窄闸门）。
  std::size_t workers_large{0};
  /// 采用的编译内存预算（MiB；0 = 不可知，并发退回硬件数）。
  std::uint64_t memory_budget_mb{0};
  /// 并发决策的理由（直接展示给用户："为什么是这个并发数"）。
  std::string concurrency_reason{};
  bool pch_used{false};        ///< 是否用到预编译头
  bool linked{false};          ///< 本次是否真的执行了链接（产物已最新则跳过）
  /// **链接被跳过的理由**（仅 `linked == false` 时有意义）。
  ///
  /// ## 为何要单独记一句（2026-11-08）
  ///
  /// 旧输出只有一句“链接已跳过（产物最新）”，把“产物比输入新”当成唯一解释。
  /// 而读者需要区分的其实是两件事：
  ///
  /// - **编译缓存命中**：那些源文件的内容哈希未变 → 对象复用（`units_cached`）；
  /// - **链接跳过**：产物的输入（对象/库/链接标志）都没比产物新 → 不执行链接器。
  ///
  /// 两者**可以独立发生**：改了 `.cpp`（编译重建 1 个单元）但链接因 exe 被占用
  /// 而没能写产物——此时“重编 1”与“链接已跳过”同时出现，光看数字无法分辨
  /// “是真的无需链接”还是“链接失败了”。所以把理由显式记下来给 CLI 展示。
  std::string link_skip_reason{};
  /// 产物能否在宿主直接执行：交叉档里**目标平台 == 宿主平台**的产物可跑
  /// （Windows 宿主上 mingw 交叉档产出本机 PE）；目标≠宿主（Linux 宿主编 mingw）
  /// 为 false——`st run`/`st test` 拒绝执行并提示在目标平台运行。
  bool runs_on_host{false};
  /// 合成目标（`kind = "group"`）里**构建失败但被跳过**的成员：`{成员名, 失败原因}`。
  ///
  /// ## 为什么失败要“跳过”而不是“中止”（2026-10-29，用户实测需求）
  ///
  /// `st build all` 的用途是「把全部真实应用编一遍」。其中一个应用因**环境缺料**
  /// （典型：格斗的立绘是本地 AI 生成的 PNG、未入库，别的机器上没有）而建不出来时，
  /// 旧行为是**首个失败即整体中止**——于是 7 个本是好的应用一个都没编，
  /// 而使用者看到的只是格斗那条报错，很容易误判“整个工程坏了”。
  ///
  /// 改法：**继续建完其余成员**，把失败集中记在这里由 CLI 汇总报告，
  /// 并且**整体仍以非 0 退出**（少编了一个应用就是没成功——不能静默变绿，
  /// 那会让 CI 和“我全编过了”这种结论一起失真）。
  ///
  /// 注意：**清单配置错误不在此列**（成员名不存在 / 成员是嵌套 group）——
  /// 那是清单写错，必须当场硬失败：它的存在意义就是“一个应用都不漏”，
  /// 静默跳过会让 `all` 悄悄少编一个目标。两种失败的区别是
  /// 「**环境/代码**建不出来」（可跳过，继续验证其余）与
  /// 「**清单**指向不存在的目标」（配置错，跳过就是掩盖）。
  std::vector<std::pair<std::string, std::string>> skipped_members{};
};

/// profile → 编译/链接标志（debug: -O0 -g / release: -O2 -DNDEBUG / san: ASan+UBSan）。
[[nodiscard]] auto profile_flags(std::string_view profile) -> Result<std::vector<std::string>>;
/// 分离产物里的调试信息到 `<产物>.debug`（objcopy 三步：keep-debug → strip-debug → DebugLink）。
///
/// 为何导出它在头文件里：它是**构建器的一个可见行为**（默认开、可 `--no-strip` 关），
/// 而不是内部工具——直接单测它（用真产物）能钉住"产物变小且 `.debug` 有符号"这两件事，
/// 而不必跑一遍完整构建。详细背景见 `src/pkg/build.cpp` 的实现注释。
[[nodiscard]] auto separate_debug_info(const std::string& artifact, std::string_view compiler_path,
                                       std::string_view executable_suffix, bool verbose = false)
    -> Status;
/// 链接所需的系统库（按平台）。
[[nodiscard]] auto default_system_libs() -> std::vector<std::string>;

/// 检测编译器（`ST_CXX`/`CXX` 环境变量 → g++ → clang++ → c++）。
/// 探测 C++ 编译器（`ST_CXX`/`CXX` 环境变量优先，其次 g++/clang++/c++）。
/// 判断一份依赖记录是否与文件当前内容一致（**只比内容哈希**）。
///
/// 增量构建、共享对象缓存、测试二进制过期判定共用这一套：任何地方按时间戳或长度
/// 判定，“`git checkout`/`touch` 白重编”与“等长改写漏报”两个错就会在别处重现。
[[nodiscard]] auto deps_entry_matches(std::string_view path, std::uint64_t recorded_hash) -> bool;

/// 从一组编译标志里剔掉**随目标变化的宏**，得到“PCH 创建标志”。
///
/// ## 为何必须剔
///
/// GCC 对 PCH 的匹配是**严格**的：创建与消费的标志集不一致就**静默丢弃**
/// （`not used because 'ST_NO_THREE' not defined [-Winvalid-pch]`）。
/// 而本仓有一批宏**逐目标不同**：
///
/// - **能力拆链宏** `ST_NO_WEBVIEW` / `ST_NO_SCRIPT` / `ST_NO_THREE` /
///   `ST_NO_EMBEDDED_MONO` / `ST_NO_EMBEDDED_UI_FONT`：
///   由 `target_uses_*()` 根据“这个应用用不用”算出，同一个框架单元
///   在 gallery 与 xiangqi 下拿到不同的宏值；
/// - **命令行宏** `--define NAME=VALUE`：显式只作用于本次构建。
///
/// 剔除规则是**前缀 `ST_NO_`**（不是手工名单）：名单漏项的症状不是报错，而是
/// “同一份 `.gch` 在一次构建里被反复重建”（实测 2026-12-07：无改动的
/// `st build gbcode` 因 13 个语法插件 × base/cap 两轮 = 26 次建 PCH，总耗时 3 分钟）。
///
/// PCH 的内容（`include/st/pch.hpp`）**只用标准库头与 `st/core/cxx.hpp`**，
/// 它在任何宏组合下都产生同一份声明——所以剔掉这些宏**不损失正确性**，
/// 却让它能被所有目标复用。
///
/// 实测（2026-11-23）：不带能力宏创建的 `.gch`，在被 `ST_NO_WEBVIEW`+`ST_NO_THREE`、
/// 单宏、无宏三种消费端下均报 `✓ 采纳`（`-H` 标记为 `!`）。
///
/// ⚠ **不能剔的**：`-std=` / `-O*` / `-g*` / `-f*` / `-W*` / `-I` / `-D_WIN32_WINNT` 这类
/// 与平台/语言模式相关的项——它们会改变 PCH 里头的**语义**（比如 `_WIN32_WINNT`
/// 影响 `<windows.h>` 的可见 APIs），剔了就会产生错误的 PCH。
///
/// 导出供回归测试直接断言（`pkg_pch_creating_flags_test`）：这是“PCH 能否跨目标复用”
/// 的单一判据处，改错了的症状是“PCH 开了但完全不生效”（静默，见上面的静默丢弃）。
[[nodiscard]] auto pch_creating_flags(const std::vector<std::string>& flags) -> std::vector<std::string>;

/// 文件内容的 fnv1a64（读不到 → `nullopt`）。
///
/// 选 fnv1a64 而不是 sha256：这里要的是"内容变了没有"，不是抗碰撞证明（攻击者不参与构建）；
/// 实测 151 文件 / 3.9MB：fnv1a64 18.43ms、sha256 30.51ms。
///
/// **不经过缓存**：需要“现在的”内容时用它；构建内部的热路径用带缓存的 `deps_entry_matches`。
[[nodiscard]] auto file_content_hash(std::string_view path) -> std::optional<std::uint64_t>;

/// 清空进程内的内容哈希缓存。
///
/// 缓存的生命周期是**一次构建**（同一构建里同一文件会被几十个单元引用，不缓存就是 4.6 倍重复读盘）。
/// 所以每个构建入口开头清一次：`st watch` 在**同一个进程**里反复调 build，
/// 不清就会用上一轮的旧哈希——症状是“改了文件 watch 也不重编”（完全静默）。
///
/// 公开它也是为了回归测试能在同一进程里反复改写同一个文件后重新取值。
auto clear_content_hash_cache() -> void;

/// `override_compiler` 非空时直接用它（交叉编译工具链走这条路）。
[[nodiscard]] auto detect_compiler(std::string_view override_compiler = {}) -> Result<std::string>;

/// 解析 GCC/Clang 的 `.d` 依赖文件（`目标: 依赖…`，反斜杠续行；支持转义空格）。
///
/// ## 为何导出它（原本是内部函数）
///
/// 它是**增量判定的第二半**：`.d` 吐出依赖路径 → `serialize_deps_meta` 写入 `.meta`
/// → `deps_entry_matches` 拿这些路径去校验。第一步解析错，后面两步全错，
/// 而且**症状完全静默**（改了源码不重编 / 头文件改动检测失效）。
///
/// 实测事故（2026-10-26）：原实现无条件把 `:` 当分隔符，Windows 盘符 `C:` 被吃掉，
/// 所有依赖路径变成 `/Users/...`（无盘符）⇒ `tests/pkg_memory_test.cpp` 改了不重编，
/// **连 `--force` 都治不好**（`.meta` 反复写回同样的坏记录）。
/// 只有能拿到真实 `.d` 内容直接断言，才能钉住这种“解析层”缺陷——
/// 跑一遍完整构建看不出来（它只是“不重编”，不报错）。
[[nodiscard]] auto parse_depfile(std::string_view path) -> std::vector<std::string>;

/// 构建库对象与目标产物（`options.target` 为空时只编译库对象）。
[[nodiscard]] auto build(const Manifest& manifest, const BuildOptions& options) -> Result<BuildStats>;

/// 构建测试可执行文件（库源 + tests + 测试框架入口）并运行；返回退出码。
/// `list_only` = 只列出用例名（`st test --list`，仍可带 filter）；
/// `junit_path` 非空时给测试进程设 `ST_JUNIT_XML`，逐用例结果写成 JUnit XML（CI 消费）；
/// `options.test_jobs > 1` 时按分片并行跑（每片一个测试进程，JUnit 报告由父进程合并）。
/// `include_slow` = 额外跑“慢/环境敏感”用例（见 `test.hpp` 的 `ST_TEST_SLOW`）：
/// 默认 false——它们量机器性能或需真编译，占测试壁钟近三分之一，
/// 且在共享机器上会**偶发红灯**；迭代内循环默认不附这个不确定性。
///
/// `shard_log_dir` = 分片输出的落盘目录（**空 = 系统临时目录**）。
///
/// **为何分片输出一定要落盘**：分片并行时逐用例输出交错在同一个 stdout 里，
/// 而调用方往往只看得到尾部（智能体工具截断、CI 只存末尾 N 行）——
/// “到底哪条用例红了”恰好落在那段之外。实测踩过：失败详情只在 stdout、
/// `.st/logs` 只剩三行摘要，只能重跑定位。落盘后每片一份
/// `test-shard-<i>-of-<n>.log`，且**失败分片的完整输出会追加进 st 日志**。
/// `skip_build` = **直接用已构建的测试二进制，不做增量判定、不重建**。
///
/// 为何需要（实测 2026-11-19）：改一条测试后 `st test <名>` 壁钟 **10.5s**，
/// 而直跑同一个二进制只需 **0.4s**——差 10s 里**没有一点编译**，全部是
/// `build_test_binary` 的增量判定：`needs_rebuild` 对每个单元的每个依赖头调
/// `deps_entry_matches`，而后者在 mtime+size 未变时**会读内容算哈希**——
/// 362 个测试单元 × 数百个依赖头就是那几秒（同 `--list` 那条注释记录过的现象）。
/// 再加上 `st_tests.exe.debug` 实测 **202 MB**，一旦真需要重链又是几秒。
///
/// 语义边界很窄：**只算“我知道二进制是最新的”**（刚跑过 `st test` 且只改了测试
/// 断言逻辑、想反复看红绿）。改过源文件就必须回到正常路径，否则跑的是旧二进制。
[[nodiscard]] auto run_tests(const Manifest& manifest, const BuildOptions& options,
                             std::string_view filter, bool list_only = false,
                             std::string_view junit_path = {}, bool include_slow = false,
                             std::string_view shard_log_dir = {}, bool skip_build = false)
    -> Result<int>;

/// 测试二进制要链接的**工程自己的**库源（不含框架源 / 用例 / runner）。
///
/// ## 为何导出（而不藏在 build.cpp 里）
///
/// 这条规则只能靠“测试链接能不能过”暴露，而链接失败给出的是一堆
/// `undefined symbol`——完全指不到真因。做成纯函数就能单测它
/// （回归：`tests/pkg_test_sources_test.cpp`）。
///
/// ## 规则：顶层优先，顶层空才用目标级
///
/// 独立工程的代码几乎总写在目标里（`"sources": []` + `targets.X.sources`
/// 是 `st init` 的默认形态）。2026-12-01 修的真实缺口：只读顶层时，
/// 那类工程的 `st test` 把自己的实现全部漏掉，链接期报 `undefined symbol`
/// （实测：dev-tools 的 `st test chunk` 报 `undefined symbol: ChunkPaster::load`）。
///
/// 但**不能无条件合并**：框架自己的清单两侧都写（顶层 = 库，目标级 = 应用与探针），
/// 合并会把全部探针编进测试二进制（实测 23 个单元编译失败 + 两份 `main`）。
/// 判据：顶层展开后**非空**就只用它。
///
/// 排除：`src/test/`、`tools/`、以及 **`main.cpp`**（测试二进制自带 runner 的
/// `main`，两个会在链接期撞成 `multiple definition of main`）。
[[nodiscard]] auto collect_test_library_sources(const Manifest& manifest)
    -> std::vector<std::string>;

/// 链接诊断文本是否表示「产物被运行中的实例占用」（跨三套工具链的文案判定；
/// 命中时 `st build` 的报错会直接给出「结束实例再重编」的下一步）。
/// 纯函数，供 `pkg_build_lock_test` 断言三套文案各命中/不误报。
[[nodiscard]] bool artifact_locked(std::string_view diagnostics);

/// 链接命令**头部旗标**（`-static`/`--gc-sections`/`-fuse-ld=…` 这类由平台与工具链
/// 决定、与源文件无关的参数）。纯函数，只做平台/编译器族/交叉判定。
///
/// ## 为什么要导出（而不是留在 `build.cpp` 内部）
///
/// 它们是**链接指纹**的组成部分：不纳入指纹时，只改链接旗标（如 Windows 静态链
/// 运行库 `-static-libgcc -static-libstdc++` → `-static`）会出现——单元一个没变
/// ⇒ 指纹不变 ⇒ “链接已跳过” ⇒ 产物仍是旧链接方式的（实测：`libwinpthread-1.dll`
/// 一直留在导入表里），而构建输出说“完成”。这已经是**第二次**踩同一类缺陷
/// （前一次是 `system`/`icon`）。根治口径：命令行看到什么、指纹就算什么，所以
/// 两侧共用本函数，回归 `pkg_link_flag_fingerprint_test` 直接断言。
[[nodiscard]] auto link_only_flags_for(std::string_view platform, st::pkg::CompilerKind kind,
                                       bool cross,
                                       const std::vector<std::string>& extra_flags)
    -> std::vector<std::string>;

/// 链接命令**尾部**（对象之后）由平台/清单决定的参数：系统库与工具链 `extra_flags`。
///
/// 为何与头部旗标分两支：命令行位置有语义（单趟链接器必须先看到对象里的未定义符号，
/// 再扫到库才知道拉什么）；但**两支都进链接指纹**——只改清单里 `system_libs`
/// 或 `extra_flags` 一行也该重链。
[[nodiscard]] auto link_tail_flags_for(std::string_view platform,
                                       const std::vector<std::string>& system_libs,
                                       const std::vector<std::string>& extra_flags)
    -> std::vector<std::string>;

/// 目标自己的源文本里是否引用了某个标识符（按**词边界**匹配）。
///
/// 供能力级拆链的自动推导用（见 `build()` 里的 `ST_NO_WEBVIEW`）；
/// 导出供回归断言（`tests/pkg_capability_pruning_test.cpp`）。
///
/// ## 为何必须按词边界
///
/// 纯子串匹配会让 `WebViewPort` / `WebViewAdapter` / 注释里的 `WebView` 全部命中——
/// 而 `app.cpp` 的 `WebViewPortAdapter` 是**框架侧**装配件，不是“应用要用浏览器”。
/// 词边界（前一字符不是 `[A-Za-z0-9_]`）把 `class WebView`、`new WebView`、
/// `st::ui::WebView>` 这类真实引用留下，把 `XxxWebView` 排除。
[[nodiscard]] auto mentions_identifier(std::string_view text, std::string_view identifier) -> bool;

/// 档位标志是否真的到了**框架单元**的编译命令行（不变量，导出供回归断言）。
///
/// ## 为何做成一个可测的纯函数
///
/// "框架单元必须带档位标志"是**调用点**的责任（`build()` 与 `build_test_binary()`
/// 各自调 `make_framework_flags` 时传什么），而漏传是**完全静默**的：
/// 编译成功、链接成功、测试全绿，只有产物体积与帧率在变。实测代价：
/// `make_framework_flags` 的第 4 个实参被误写成 `{}` 后——
/// ① 框架代码退回 `-O0`（无任何优化开关）；
/// ② 丢 `-ffunction-sections -fdata-sections` ⇒ 链接期 `--gc-sections` 无粒度可裁，
///    未引用的框架代码整段进产物；
/// ③ 框架单元不再命中 PCH（建立侧带档位标志，消费侧不带就不兼容）；
/// 三者合计把 `xiangqi` 从 6.30 MB 撑到 10.09 MB（+60%）。
///
/// 判据用**用户能看见的事实**：给定档位标志，框架单元的命令行里必须能找到它们
/// ——而不是去比内部数据结构的赋值（那只能证明"我传了"，不能证明"它进了命令行"）。
/// 回归：`tests/pkg_framework_profile_flags_test.cpp`（回退修复必变红）。
[[nodiscard]] auto framework_flags_carry_profile(const std::vector<std::string>& framework_unit_flags,
                                                const std::vector<std::string>& profile_flags)
    -> bool;

/// 错误分类：`run_tests` 链路上哪些失败是「链接/构建失败」而非「用例断言红」。
/// 返回 true = 链接失败类（产物没出来或子进程起不来，用例根本没跑）。
/// 纯函数，供 `pkg_test_link_split_test` 断言分类边界。
[[nodiscard]] bool is_link_failure(const st::Error& error);

/// 壳层源快照：目标 `sources` 展开后的全部文件 → 内容哈希。
///
/// `st build` 把它写到 `<产物>.srcs`，`st run` 拿它判“壳层没改就能直接跑现有产物”
/// （XML/JS 应用的源码边界只有壳层 .cpp）。两边必须用**同一个函数**：各写一份
/// 必然在"盯哪几个文件"上分家，而分家的症状是“改了壳层却跑了旧产物”。
[[nodiscard]] auto target_source_stamp(const Manifest& manifest, const TargetSpec& target)
    -> std::string;

/// 测试二进制是否**过期**（需要重建）。
///
/// 判据与增量构建同一套：**比内容，不比时间**。`<binary>.srcs` 里记着这份二进制出生时
/// 各测试源的内容哈希；逐条重算现内容比对即可。时间戳在这里尤其不可用：`git checkout`
/// 会整批刷新它（白编一轮），而等长改写 + 保留时间戳又能把它完全绕过（拿旧结果当新）。
///
/// - 二进制不存在 → `false`（从没跑过测试是**正常状态**）
/// - 出生快照缺失 → `true`（无从校验，保守重建）
/// - 任一条源内容不一致 → `true`
/// - 读不到的源不参与（它不是"过期"的证据，真正的错误由构建阶段报）
///
/// `object_dir` 用来读上一轮编译的 `.d`：测试常用 `#include "apps/x/impl.cpp"`
/// 把实现编进来，这类文件改了也必须重建——否则测试会一直跑旧二进制（完全静默）。
[[nodiscard]] auto test_binary_is_stale(const std::vector<std::string>& test_files,
                                        const std::string& binary,
                                        const std::string& object_dir) -> bool;

/// 测试二进制的出生快照（`<binary>.srcs` 的内容；写与比共用这一份）。
///
/// 含被测试 `#include` 进来的实现文件（从 `object_dir` 里的 `.d` 取）。
[[nodiscard]] auto test_source_stamp(const std::vector<std::string>& test_files,
                                    const std::string& object_dir) -> std::string;
[[nodiscard]] auto test_binary_stamp_path(const std::string& binary) -> std::string;

}  // namespace st::pkg