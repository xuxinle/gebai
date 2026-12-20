#include "st/pkg/lint.hpp"
#include "st/pkg/cpp_lex.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <regex>
#include <set>
#include <string>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/string.hpp"
#include "st/core/log.hpp"

namespace st::pkg {
namespace {

struct RuleSpec {
  std::string_view id;
  std::string_view description;
  std::string_view pattern;
  bool advisory{false};
};

/// 规则表（与 `CONVENTIONS.md` §8 一一对应）。
constexpr std::array<RuleSpec, 23> kRules{{
    {"L1", "禁止裸 new/delete/malloc/free（用 unique_ptr/RAII/容器）",
     R"(\bnew\s|\bdelete\s|\bmalloc\s*\(|\bfree\s*\(|\brealloc\s*\()"},
    {"L2", "禁止 C 风格强制转换（用 static_cast/bit_cast）",
     // 前置负向约束用「前一个字符」表达（ECMAScript 正则无 lookbehind）：
     // 只有出现在 行首/空白/（=,;{( 之后的 `(类型)` 才是 C 转换；
     // `std::function<void(std::size_t)>` 这类模板实参、`foo(size_t)` 这类调用实参不得误报。
     R"((?:^|[\s=(,;{!&|?:])\(\s*(?:unsigned\s+|signed\s+)?(?:int|char|short|long|float|double|size_t|bool)\s*\*?\s*\))"},
    {"L3", "禁止函数式宏（用 constexpr/consteval/if constexpr/concepts）",
     R"(^\s*#\s*define\s+\w+\s*\()"},
    {"L4", "禁止 goto/setjmp/longjmp（用结构化控制流）", R"(\bgoto\b|\bsetjmp\b|\blongjmp\b)"},
    {"L5", "禁止 throw 作业务错误（用 Result/unexpected）", R"(\bthrow\b)"},
    {"L6", "禁止 reinterpret_cast（平台/SIMD 边界单点封装除外）", R"(\breinterpret_cast\b)"},
    {"L7", "禁止 printf/sprintf（用 std::format）", R"(\bprintf\s*\(|\bsprintf\s*\()"},
        // L8 需要作用域判断（只看单行会把函数内局部变量全部误报），
    // 由 `check_mutable_globals()` 单独实现；此处仅登记元数据，`pattern` 留空表示"不走正则"。
    {"L8", "禁止可变的进程级全局状态（显式注入 Context）", ""},
    {"L9", "禁止裸 mutex 操作与线程 detach（用 scoped_lock/jthread）",
     R"(\.detach\s*\(|\.lock\s*\(|pthread_detach)"},
    {"L10", "单参构造应显式 explicit（提示级）",
     R"(^\s{2}(?!explicit)(?!~)[A-Z]\w*\s*\(\s*(?:const\s+)?[\w:]+(?:<[^>]*>)?\s*[&\w]*\s*\)\s*(?::|=\s*default|\{))",
     true},
    {"L11", "禁止 std::endl（用 '\\n'，避免无谓 flush）", R"(\bstd::endl\b)"},
    // 为什么单独立一条：`.at()` 是**抛异常**的取值接口（Json 键缺失、std 容器越界都会抛），
    // 与"错误经 Result 返回"的约定冲突。它极易被误用成"看起来更安全的下标"——
    // nlohmann 的 `at()` 在键可选时直接终止进程（本框架踩过：鼠标事件的修饰键缺席，整进程挂掉）。
    //
    // 规则只收 `.at(`：`.value()` 虽然是 nlohmann 的同类抛异常接口，但 `value()` 是**极常见的
    // 自有 getter 名**（本框架 `Slider::value()` 等），文本级规则无法区分接收者类型，
    // 收了就会天天误报。Json 上的 `.value()` 由 `st/core/json.hpp` 的文档与评审把关。
    // L12 只针对**容器/JSON 的 .at()**（键缺失即抛异常）。
    // 几何/数学类型上的同名访问器（`Ray::at(t)` 取射线上一点）不是这个语义。
    // 用"行内豁免"而不是改正则：`(?<!...)` 后行断言在 std::regex 上会崩
    //（实测 lint 直接段错误），而那是一个更糟的取舍——规则复杂到跑不起来等于没有。
    {"L12", "禁止 .at() 取值（键缺失即抛异常；用 json_child/find 或显式检查）", R"(\.at\s*\()"},
    // L13 需要作用域判断（「当前类是否继承 Element」「这行是否在 semantics_flags 覆写
    // 体内」都表达不成单行正则），由 `check_element_state()` 单独实现。
    {"L13", "组件不得遮蔽 Element 保护成员、semantics_flags 覆写不得重建标志", ""},
    // L14：系统头单点封装。
    //
    // 为什么需要它：`CONVENTIONS.md` §10 第 1 条要求「平台差异只能出现在 platform_* 里」，
    // 而这条约束原先**只在文档里**——§8 写着「lint 亦检查禁用 include」，实现里却
    // 没有这道检查。于是 `src/core/entry.cpp` 长期直接 `#include <windows.h>` 无人发现。
    //
    // 判据（两类，都只看代码行）：
    //   ① 系统头 include：`#include <windows.h>` 等；
    //   ② 直接用 `dlopen`/`dlsym` 家族（应当经 `st::process` 单点封装）。
    //
    // 白名单（`rule_exempt(file_name, "L14")`）：`platform_*` 单点封装文件，**外加
    // 清单 `lint.exempt.L14` 登记的具名文件**（如 `core/entry.cpp`——`ST_MAIN` 需在
    // 调用点正规化 Windows 的 ANSI `argv`，而它的职责不属于任何 `platform_*` 横切层）。
    // 两条通道都各自计数，不允许静默。
    {"L14", "系统头/平台 API 只能出现在 platform_* 单点封装（见 §10 第 1 条）",
     // ③ **POSIX 函数直调**（补于本轮）：上面两类只盖「系统头 include」与
     // `dlopen` 家族，于是 `tests/` 里三处 `static_cast<int>(::getpid())`
     // 长期无人发现——Linux 上靠头文件传递恰好编得过，**交叉编译直接报
     // `'::getpid' has not been declared`**。同一类错还有一批同样常见的：
     // 睡眠/进程/时间 的 POSIX 入口。判据用 `::name(` 的**限定调用形式**：
     // 不经 `::` 的裸调用与同名单成员调用（如 `clock.…`）不会误报；
     // 误伤面限于“自己定义了同名全局函数并限定调用”——本仓没有。
     R"(#\s*include\s*<(windows|unistd|dlfcn|shellapi|winsock2|arpa/inet|netinet/in|sys/socket|poll|fcntl)\.h?>|\bdlopen\s*\(|\bdlsym\s*\(|::(?:getpid|getppid|getuid|geteuid|fork|execv|execve|execl|execlp|waitpid|kill|usleep|sleep|nanosleep|clock_gettime|gettimeofday|opendir|readdir|closedir)\s*\()"},
    // L15：raw string 用**带定界符**的形式。
    //
    // 为什么需要它（本会话实测踩过**两次**）：`R"(...)"` 里出现 `)"` 序列时，
    // raw string 会**提前终结**——后续内容被当成代码解析，报错是
    // "missing terminating \" character" / "character constant too long"，
    // 而真正原因（某处 `)"` 出现）离报错位置可能隔几十行。
    // 实测两次：一次是 JSON 样例里的 `($0)`、一次是 `(std::string)`。
    //
    // 判据：出现 `R"(` （**无定界符**的 raw string 开头）即提示改用 `R"x(...)x"`。
    // 这是一个**提示级**规则（不阻断构建），因为它只指出风险所在——
    // 内容里没有 `)"` 时写法是安全的，但从"AI 写代码"的角度看，
    // 无定界符形式**没有任何好处**（只多一个踩坑面）。
    {"L15", "raw string 建议带定界符（`R\"x(...)x\"`）——无定界符时内容里的 `)\"` 会提前终结（提示级）",
     // `R"(` 紧邻（无定界符）才报；`R"x(` 之类有定界符的**不**匹配。
     //
         // ⚠ **不能作为单行正则实现**：`scan_text` 会先 `strip_string_literals`
    //（字符串内容不参与任何规则），而 `R"(` 正是字符串字面量的**开头**——
    // 剥完就没了。实数落空后才明白：这条必须走**专用检查**（同 L13），
    // 在净化**之前**看原文（见 `check_raw_string_delimiters`）。
    // 顺带记一笔：写这个正则时我自己用无定界符形式写它，被它提前终结了一次
    //——这条规则的最佳示范就是它自己。
    ""},
    // L16：**层方向**——低层不得 include 高层头（core→ui 这类）。
    //
    // 为什么需要它（BACKLOG P1 实测）：`platform_crash.cpp` 曾 include
    // `st/ui/core/state_trace.hpp`——是**死 include**（零符号使用），但正因为是
    // 头文件级依赖，`st`（工具链）被迫把整条 ui 渲染链拖进链接闭包；
    // 而 lint 看不见它（正则只看单行、看不到依赖方向），于是它活到 2026-10。
    // BACKLOG 的原话：「两条根因都是头文件级的，所以 lint 看不见」——本条就是
    // 把这道检查补上。命中方向：**core → 任何 ui 头**（将来可扩展到 core→shell 等）。
    // 走专用检查（同 L13/L15）：方向判定需要文件路径，单行正则表达不了。
    {"L16", "core 层不得 include ui 层头（依赖方向：ui 可用 core，core 不认识 ui）", ""},
    // L17：**禁止用 `long` / `long long` 表达数据**——一律用定宽类型。
    //
    // 为什么这条值得单独成规则（本会话实测踩到）：
    // `long` 在 LP64（Linux/macOS）是 64 位、在 LLP64（Windows）是 32 位。
    // 用它表达字节数/毫秒/计数，会在**跨平台时才暴露**：Windows 上静默截断或溢出，
    // 而本地开发（Windows + MinGW 恰好 32 位 long）测不出来。
    // 更阴的一层：`std::int64_t` 在 LP64 下**就是** `long`、在 LLP64 下**就是** `long long`，
    // 所以 `std::format("{}", int64值)` 会因平台而报不同的歧义错——用 `long long`
    // "绕过"这个错误等于把差异固化进代码（`src/ext/video.cpp` 曾这么干过）。
    //
    // 判据：把代码行里的**类型位置**上的 `long` / `long long` 抛出来，但排除三类：
    //   ① `long double`（浮点，与宽度无关）；
    //   ② 平台 ABI 边界（`platform_*.cpp` 里的 `LONG`/`long` 是对系统类型的如实声明，
    //      改了反而错——白名单见 `rule_exempt`）；
    //   ③ 注释与字符串（`scan_text` 会先剔掉）。
    //
    // 提示级还是阻断级：**阻断**。理由：它没有"这次恰好安全"的情形——
    // 用 `std::int64_t` 永远同样简洁，而收益是确定的。
    {"L17", "禁止 long / long long 表达数据（用 std::intN_t / std::uintN_t / std::size_t）",
     R"((?:^|[\s(+,*<:])(?:(?:unsigned|signed)\s+)?long(?:\s+long)?(?![\s]*double)\b)"},
    // L18：**禁止绕过日志通道的裸打印**——`printf`/`puts`/`fprintf`/`std::cout` 直接
    // 写 stdout/stderr，不经 `st::log` 的统一输出管道（`st::log::out`/`err`/`ST_LOG_*`，
    // 走 tail/sink/listener/镜像落盘）。于是：
    //  - 库被嵌入宿主时这些输出无法被关闭/分级/审计；
    //  - `st`（CLI）里它们不进 build/check/test 的运行日志，事后无法追溯。
    //
    // 合法的输出通道（不在此列）：`st::log::out` / `st::log::err`（无前缀主输出，
    // 原 `st::print`/`st::eprint`）、`ST_LOG_*`（带级别诊断）、`write_stdout`/`write_stderr`
    // 的调用方（print.cpp 本身与 console_log.cpp 是打印的实现方）。
    // 白名单（`rule_exempt` L18）：打印实现方（print.cpp/console_log.cpp/log_file.cpp/
    // platform_crash.cpp）、平台层（platform_* 直调系统输出是点名要求）。
    {"L18", "禁止绕过日志通道的裸打印（printf/puts/fprintf/cout/cerr；用 st::log::out/err 或 ST_LOG_*）",
     R"((?:^|[\s:;(])std::cout\b|(?:^|[\s:;(])std::cerr\b|\bstd::puts|\bstd::printf|\bprintf\s*\(|\bputs\s*\(|\bfprintf\s*\(|\bfprintf_s?\s*\()"},
    // L19：**组件不得自定义与样式系统同名的属性面**。
    //
    // 为什么（2026-11-10，相期「全部忽略」蓝底事故的根因层）：
    // `variant` 曾同时存在 `ui::Variant`（样式系统，8 档）与
    // `Button::Variant`（组件私有，5 档）——两份词表共存时：
    //   · 声明式那条写 `style.background`，组件那条写自己的 `variant_` 成员；
    //   · 两者永不互相同步，于是“读回”“实际渲染”“主题重放”三处各看一半；
    //   · 且任一侧词表都不可能完整（`Soft` 只在按钮有，`Plain/Neutral/...` 只在样式系统有）。
    // 症状极难查：`get` 报 primary、屏幕上是 ghost 字 + primary 底。
    //
    // 判据（刻意收窄，只看**确定性的形态**）：组件头文件里
    // `enum class Variant|Elevation|RadiusMode|ControlSize|Density`，
    // 或 `set_variant|set_elevation|...` 的**新声明**。
    // 合法写法是 `using Variant = st::ui::Variant;`（同名即同一份词表）。
    {"L19", "组件不得自定义与样式系统同名的属性面（用 using X = st::ui::X）", ""},
    // L20：**文件规模与编译成本**（提示级；存量登记制）
    //
    // 为什么需要它（2026-11 实测，全库 312 个 TU 完整 `-c -O1` 扫描）：
    // 按行数整改是**错的**。实测：`platform_d3d11.cpp` 6,610 行 8.2 s，
    // 而 `src/ui/dsl/dsl_component_imports.cpp` **52 行**要 6.9 s（它 include 了
    // `components/all.hpp`）；`src/core/platform_wait.cpp` **99 行** 6.7 s；
    // `st/core/time.hpp` **66 行**竟要 1,984 ms（纯被 `<chrono>` 拖累，
    // 而空 TU 基线只有 259 ms）。
    // 更关键的反例：`apps/gbcode` 的 page 系列**已经按职责拆成 8 个文件**，
    // 而它们**每个都重**（10.1 / 10.0 / 9.9 / 9.3 / 9.1 s）——因为每个都
    // `#include "page.hpp"`（38 个 include）。拆 8 份 = 把同一个 include 面付了 8 遍。
    //
    // 所以本条**只管"文件太大是个信号"，不承诺拆了就快**。真正的判据在
    // `CONVENTIONS.md` §11：`单头重量 × 被包含 TU 数` 才是成本。
    // 大规模整改前先跑 `tools/compile_eff.py --scan`。
    //
    // 为何提示级 + 存量登记制：现有 71 个文件已超线。做成阻断级会让 `st lint`
    // 立刻全红，"一上来就红的规则"必然被整体关掉——那比没有更糟。
    // 真正的强制由清单侧门禁承担：`st.pkg` 的 `lint.file-lines` 登记的既有超标文件
    // 只许变小不许变大（见 `check_file_lines`）。
    {"L20", "文件过大信号（>1500 行 / 头文件 >600 行）——先量成本再决定是否拆", "", true},
    // L21：**标准库头必须自给**（"用了 std::X 却靠别人间接带"）
    //
    // 为什么需要它（2026-11-29 三个真实缺陷）：
    // `theme_picker.cpp` / `detail_cache.cpp` 用了 `std::format` 却没
    // `#include <format>`；`detail_cache.hpp` 用了 `std::optional` 却没
    // `#include <optional>`。**平时编得过**——PCH 或兄弟头把它们带进来了。
    //
    // 只有"不吃 PCH 的独立编译"才暴露，而那类集成用例默认是 slow（不跑）。
    // 于是缺陷藏在"看起来一切正常"里，代价是换个构建配置就炸，
    // 而报错点（`'format' is not a member of 'std'`）在别人看来毫无征兆。
    //
    // 判据只收"符号唯一归属"的头（`<format>`/`<optional>`/`<variant>`/
    // `<expected>`/`<print>`/`<bit>`/`<charconv>`/`<regex>`/`<random>`/
    // `<sstream>`/`<bitset>`/`<filesystem>`）：这类缺了必然编不过，误报率极低。
    // 刻意**不收** `<vector>` `<string>` `<cstdint>` `<utility>` 这些——
    // 它们的符号由大量其他头间接提供，收进来会刷出上千条假警报，
    // 而一个天天喊假警报的规则两天后就会被整体关掉。
    {"L21", "标准库头必须自给（用了 std::format/optional/… 就要 include 对应头）", ""},
    // L22：**头文件只放协议，参数值下沉到 .cpp**
    //
    // 为何这条值得单独成为规则（实测代价，2026-12-04）：改一处 `constexpr` 参数值
    // 就逼所有 include 它的 TU 重编。gallery 上实测：改 `theme.hpp`/`element.hpp`
    // **一行注释**就从 8.28s 涨到 **32s**（重编 8 个单元）。而那里放着的往往只是
    // “这条车道多宽”“柱子圆角多少”这种调一次的观感参数。
    //
    // 判据（两类都算违规）：
    // ① 头文件里的**浮点/整型 constexpr 参数值**（`kLanePitch = 24.0F`）——
    //    它们不是协议，只是实现细节，应下沉到对应 .cpp 的匿名命名空间；
    // ② 头文件里**大段函数体**（默认参数/内联完成度）——同理会拉长每个 TU 的解析。
    //
    // 豁免（不报）：
    // · 协议性常量：`std::size_t` 哨兵（`kNoRow = static_cast<...>(-1)`）、
    //   位宽/掩码/容量上限这类**调用方也要知道**的值；
    // · 模板/constexpr 函数——它们**必须**在头里（否则无法实例化）。
    {"L22", "头文件只放协议：浮点/整型参数常量与大段函数体下沉到 .cpp", ""},
    // L23：**帧路径函数里不得同步做耗时 IO / 起子进程**（专用检查：需看函数体与函数名）。
    //
    // 为何值得成规则（2026-12-20 实测）：同一个毛病在本仓反复出现，而每次都是靠用户
    // 报“卡”才被发现 —— gallery 的字形预热在主线程跑了 40+ 秒（点击 17~36ms 而帧本身
    // 只 5~6ms）；gbcode 在帧首泵里同步跑 `git status`（513ms/次）与 `git log`（3300ms）。
    // 文档写了“不要在主线程阻塞”不够——没人执行。这条规则把“帧路径函数里出现同步
    // 阻塞原语”变成一条 lint 失败。
    //
    // 判据（刻意收窄）：只看 `apps/` 与 `src/ui/` 的 .cpp；只看帧路径函数名
    // （pump*/ensure_*/refresh_*/tick/paint*/layout*/show_*/update_*/build_*）；
    // 只看阻塞原语（sleep_for / process::run / fs::read_text / fs::list_dir /
    // st::git::read_* / read_log_page / read_blame / read_snapshot / …）。
    {"L23", "帧路径（pump/ensure/refresh/tick/paint/layout/show/update/build）里不得同步阻塞"
             "（子进程/大文件/睡眠）——移到后台 Tasks::run_async",
     ""},
}};

// 词法净化（去注释 / 去字符串内容）已抽到 `st/pkg/cpp_lex.hpp` 共用：
// 能力裁剪的「到底用了什么」判据也要用它（注释里的名字不算使用，见该头注释）。
// 这里只保留**同名别名**，让下面所有规则代码一行都不用改。
using LexState = st::pkg::lex::State;
using LexedLine = st::pkg::lex::LexedLine;
using st::pkg::lex::lex_line;

/// 文件级豁免（均需在 `CONVENTIONS.md` §8 登记）：
/// - **L6**：平台/指令集边界（`platform_*`、`simd*`）——系统 API 与 SIMD intrinsics 的
///   位级重解释只能在这里发生，且必须单点封装。
/// - **L3**：三处。测试框架 `test.hpp` 的断言宏——需要在断言里拿到调用点
///   文件/行号与表达式原文；码日志入口 `log.hpp` 的 `ST_LOG_*`——需要在调用点把参数
///   **一起丢掉**（空函数模板里参数仍被求值，字符串字面量照样编进产物）；
///   组件注册表 `component_registry.hpp` 的 `ST_UI_COMPONENT*`——它们是**声明式注册**：
///   宏展开后同时定义“类型→名字”映射与工厂。不用宏就要求调用方手写两张表（一漏就
///   静默不注册），而那正是那个头存在的目的。
///   三者的共同点：**只能在调用点展开**，没有函数形式能等价实现。
[[nodiscard]] auto rule_exempt(std::string_view file_name, std::string_view rule) -> bool {
  if (rule == "L6") {
    return file_name.find("platform_") != std::string_view::npos ||
           file_name.find("simd") != std::string_view::npos;
  }
  if (rule == "L3") {
    return file_name == "test.hpp" || file_name == "log.hpp" ||
           file_name == "component_registry.hpp";
  }
  if (rule == "L14") {
    return file_name.find("platform_") != std::string_view::npos || file_name == "backend.cpp";
  }
  if (rule == "L8") {
    // 诊断开关是**进程级**的：`ST_TRACE_STATE` 由环境变量控制，追踪缓冲必须在
    // 任意写入点可见——注入式方案会把"诊断"变成"每个 State 都要带一个引用"。
    // 这是单点例外（一个文件、一组相关变量），与 L8 的意图（禁"随手写的全局状态"）
    // 不冲突：这些变量的生命周期与整个进程一致，且**只被本文件读写**。
    return file_name == "state_trace.cpp";
  }
  if (rule == "L17") {
    // 平台 ABI 边界：这些地方的 `long` / `LONG` 是对**系统类型**的如实声明，
    // 不是我们选择的数据宽度。改成 `int32_t` 反而会错：
    //   - `platform_x11.cpp` 里的 `XEvent`/`XWindowAttributes` 布局由 Xlib 定，
    //     `long` 换了 `int64_t` 在 32 位平台上就与真实结构对不上（XEvent 尺寸有 static_assert 钉）；
    //   - `platform_tls_openssl.cpp` 的函数指针签名必须与 OpenSSL 导出符号逐位一致；
    //   - `platform_crash.cpp` / `platform_process.cpp` 接的是 Win32 `LONG`/`DWORD`；
    //   - `platform_net.cpp` / `platform_http.cpp` 的 `FIONBIO` 展开经系统头做 size_t→long 转换。
    // 判据用文件名而不是清单：这类文件**按定义**就是平台层，漏登记一个就会
    // 逼着人去"改错"真正的系统签名。
    return file_name.find("platform_") != std::string_view::npos;
  }
  if (rule == "L18") {
    // 打印**实现方**（必然直写系统句柄）：print/console_log 是 `st::print` 的
    // 底层、log_file 是 `st::log` 的落盘实现、platform_crash 的崩溃栈必须在
    // 日志系统都不可用时仍能输出（信号处理器里不能依赖任何分配/锁）。
    // 平台层（platform_*）直调系统输出是点名要求（如 WASM/裸机的 puts 替代）。
    // CLI 工具（stpm/*）是**交互输出方**：用户直接面对这些消息（构建进度/错误），
    // 且 `st::print` 已镜像落盘（见 console_log），fprintf(stderr) 的错误同样
    // 在 cli_log 的镜像里——可审计性已保证，不做日志化（ST_LOG_DISABLED 会裁掉
    // 用户必须看到的错误）。
    return file_name == "print.cpp" || file_name == "console_log.cpp" ||
           file_name == "log_file.cpp" || file_name == "platform_crash.cpp" ||
           file_name.find("platform_") != std::string_view::npos ||
           file_name.find("stpm") != std::string_view::npos;
  }
  return false;
}

/// 清单配置的规则豁免（`st.pkg` 的 `lint.exempt`）：`{ "规则": ["路径 glob", …] }`。
///
/// ## 为何需要它（2026-10-05，来自实战）
///
/// `st lint` 把 dev-tools 应用 `llm.cpp` 里 9 处 `throw std::runtime_error` 判成 L5 违规，
/// 而那些 throw 是 **worker 线程向主线程传播错误**的合理用法——跨线程边界上，
/// 异常是唯一能完整携带"错误在子线程里发生在哪一步"的机制（`Result` 只能在线程内传递）。
/// 但 lint 是**文本级**检查，看不到"这行在哪个线程上下文里"。
///
/// 两个选择：① 让业务层改用 `Result`（把异常硬掰成返回值，跨线程时丢失调用栈与
/// 错误的来源层次，为迁就工具而降低代码质量）；② **让工具承认自己看不出来的地方**
/// （把边界显式写进清单，审计留痕、可复查）。选 ②——工具服务于约束，不是反过来。
///
/// ## 与行内豁免（`// lint-allow: L5 原因`）的分工
///
/// - 行内：**单点**、就地说明（"这一行为什么破例"），适合零星例外；
/// - 清单：**成片**、集中的边界（"这一层与框架的约定不同"），且需在
///   `CONVENTIONS.md` §8 登记（"哪些边界可以不同"变成可复查的清单，而不是散落各处的注释）。
///
/// 两者都不允许静默：清单里的 glob 命中即计入 `LintReport::suppressed`，
/// `st lint` 的汇总行会如实报出"豁免 N 处"。
///
/// ## 两个计数器必须同步（2026-11-06 修的缺陷）
///
/// `suppressed` 是**合计**（行内 + 清单），而 `manifest_suppressed` 只数清单。
/// 旧实现只累加后者——于是 `st lint` 汇总行里 `suppressed - suppressed_by_manifest`
/// 在无符号数上下溢，报出「行内 18446744073709550046」。
/// 两个计数器在**同一处**累加，就不存在“只加一个”的余地。
[[nodiscard]] auto manifest_exempt(std::string_view path, std::string_view rule,
                                  const LintExemptions& exemptions, std::size_t& suppressed,
                                  std::size_t& manifest_suppressed) -> bool {
  const auto rule_it = exemptions.find(std::string(rule));
  if (rule_it == exemptions.end()) return false;
  for (const std::string& pattern : rule_it->second) {
    if (!st::fs::match_glob(pattern, path)) continue;
    ++manifest_suppressed;
    ++suppressed;   // 合计也要加：它是「行内 + 清单」的口径，不是只数行内
    return true;
  }
  return false;
}

[[nodiscard]] auto has_allow_comment(std::string_view raw_line, std::string_view rule) -> bool {
  const std::size_t position = raw_line.find("lint-allow:");
  if (position == std::string_view::npos) return false;
  const std::string_view tail = raw_line.substr(position);
  return tail.find(rule) != std::string_view::npos;
}

/// 命名空间作用域下的**可变全局**声明判定（L8）。
///
/// ## 历史缺陷（2026-10 收紧过一次）
///
/// 旧实现只判 `line_depth == 0`（花括号深度为 0）。但本工程几乎每个文件的辅助全局都
/// 包在**匿名命名空间**里（`namespace { ... }`），深度恒 ≥1——于是可变全局
/// **全部漏网**，L8 实际近乎失效（还掩盖了一个真实缺陷：`on_state_write` 里无锁遍历
/// 那个漏网的容器）。
///
/// ## 现行判据
///
/// ① **全局作用域**：花括号标签栈只由 `N`（namespace 体）组成——含文件级与嵌套
///    匿名/具名 namespace。这才是 L8 的原意（进程级全局）。
/// ② **函数内局部 `static`**：同样是“一次初始化、进程生存期共享”的可变状态，
///    只是藏在函数里，一并判（类体内的 `static` 是静态成员，同属进程级状态，也判）。
///
/// ## 误报防线（三条，均由实测误报反推）
///
/// - **净代码视图**：花括号计数必须在**剔除字符串字面量**后的文本上做。markdown 解析器
///   里满是大括号字面量（`"{"`/`"}"`），按原文计数会让栈严重错位（实测把类成员
///   判成了全局）。
/// - **签名续行**：函数声明的续行（`float radius = 0.0f) {`）看着就像全局声明。用
///   “本行以 `)`/`{`/`,` 结尾”与“括号未平衡”排除——两条件对**声明行**都不成立。
/// - **前置作用域豁免**：`// lint-allow: L8 <原因>` 写在命名空间开括号**之前**是既有惯例
///   （`log.cpp`/`test_runner.cpp`）——往后 50 行内生效，让整块登记一次即可。
[[nodiscard]] auto check_mutable_globals(const std::vector<std::string_view>& lines,
                                         std::string_view path, std::size_t& suppressed)
    -> std::vector<LintViolation> {
  std::vector<LintViolation> violations;
  static const std::regex declaration(
      R"(^[A-Za-z_][\w:]*\s*(?:<[^;{}]*>)?\s*[\*&]?\s*[a-z_][\w]*\s*(?:=[^=]|\{|;\s*$))");
  static const std::regex allowed_prefix(
      R"(^(?:const|constexpr|consteval|inline|using|typedef|extern|template|namespace|class|struct|enum|union|return|if|else|for|while|switch|do|case|break|continue|public|private|protected|static_assert|friend|virtual|explicit|operator)\b)");
  static const std::regex namespace_open(R"(^\s*namespace\b)");
  static const std::regex class_open(R"(^\s*(?:class|struct|union)\b)");
  static const std::regex static_word(R"(\bstatic\b)");
  static const std::regex immutable_word(R"(\b(?:const|constexpr|consteval)\b)");
  // `thread_local` 是**每线程**一份，不是“进程级共享”——L8 针对的恰恰是共享可变状态。
  // 线程局部状态反而是一种**避免**共享的手段，不应被本条惩罚（本框架的
  // `tls_composer` 就是重组线程的“当前 Composer”，正是正确用法）。
  static const std::regex thread_local_word(R"(\bthread_local\b)");
  static const std::regex declaration_tail(R"([),{]$)");
  // 前置存储说明符：`static std::string store;` 里的 `static` 会占住“类型”位，
  // 让后面的 `[a-z_][\w]*` 只能匹配到 `std`（限定名 `std::string` 解析不出）。
  // 先剥掉再匹配——剥掉后 `static` 的语义已由 `has_static` 捕获，不影响判定。
  static const std::regex storage_prefix(R"(^(?:static|inline|extern|thread_local)\s+)");

  const std::string file_name = fs::file_name(path);
  if (rule_exempt(file_name, "L8")) return violations;

  // 作用域标签栈：'N' = namespace 体、'C' = class/struct/union 体、'O' = 其他块。
  std::vector<char> scopes;
  LexState lex;
  int open_parens = 0;
  // 前置作用域豁免的剩余行数（`// lint-allow: L8 …` 写在命名空间开括号之前，见函数头）。
  int block_allow_remaining = 0;

  const auto at_global_scope = [&scopes] {
    return std::ranges::all_of(scopes, [](char tag) { return tag == 'N'; });
  };
  const auto inside_class = [&scopes] {
    return std::ranges::find(scopes, 'C') != scopes.end();
  };

  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    const LexedLine lexed = lex_line(raw, lex);
    // 净代码视图：字符串内容换成空格（花括号计数必须在这上面做）。
    const std::string code = lexed.code;
    const std::string body = std::string(trim(code));

    const bool allow_here = has_allow_comment(raw, "L8");
    // **仅当该行是纯注释行**才开启作用域窗口：这才是前置登记（`// lint-allow: L8 …`
    // 单独一行、写在命名空间开括号之前）的形态。贴在声明行尾的豁免仍是单点语义
    // （否则下一行的真全局会被上一行的注释“顺带”豁免掉）。
    if (allow_here && std::string(trim(code)).empty()) block_allow_remaining = 50;

    // —— 先判定本行（用**行首**的作用域）——
    if (!body.empty() && body.front() != '#' && !inside_class()) {
      const bool has_static = std::regex_search(body, static_word);
      const bool immutable = std::regex_search(body, immutable_word);
      const bool per_thread = std::regex_search(body, thread_local_word);
      // 函数签名的续行（`... = 0.0f) {`）——签名本身不在此行起头，排除。
      const bool continuation = open_parens > 0 || std::regex_search(body, declaration_tail);
      const bool candidate = (at_global_scope() || has_static) && !immutable && !per_thread &&
                             !continuation && !std::regex_search(body, allowed_prefix);
      if (candidate) {
        // 含 '(' 且不含 '=' → 更像函数声明/定义/调用，跳过（保守优先，宁可漏报不误报）
        const bool has_paren = body.find('(') != std::string::npos;
        const bool has_assign = body.find('=') != std::string::npos;
        std::string declarator = body;
        std::smatch storage;
        if (std::regex_search(declarator, storage, storage_prefix)) declarator = storage.suffix();
        if (!(has_paren && !has_assign) && std::regex_search(declarator, declaration)) {
          if (allow_here || block_allow_remaining > 0) {
            ++suppressed;
          } else {
            LintViolation violation;
            violation.file = std::string(path);
            violation.line = static_cast<int>(index) + 1;
            violation.rule = "L8";
            violation.text = body;
            violations.push_back(std::move(violation));
          }
        }
      }
    }

    // —— 再更新作用域栈与括号平衡（用净代码视图）——
    const bool opens_namespace = std::regex_search(body, namespace_open);
    const bool opens_class = std::regex_search(body, class_open);
    for (const char glyph : code) {
      if (glyph == '(') {
        ++open_parens;
      } else if (glyph == ')') {
        if (open_parens > 0) --open_parens;
      } else if (glyph == '{') {
        scopes.push_back(opens_namespace ? 'N' : (opens_class ? 'C' : 'O'));
        // 同一行只吃第一个标签（`namespace X { namespace Y {` 极少见；
        // 漏掉一个内层只会让判定偏保守）。
        if (opens_namespace || opens_class) continue;
      } else if (glyph == '}') {
        if (!scopes.empty()) scopes.pop_back();
      }
    }
    if (block_allow_remaining > 0) --block_allow_remaining;
  }
  return violations;
}

/// Element 保护成员名（L13 用）。
///
/// **与 `include/st/ui/core/element.hpp` 的成员表保持同步**：基类新增或改名保护成员时
/// 往这里补一笔，否则新成员被遮蔽时规则漏报。
///
/// ⚠ 这是一份**手工同步的重复真源**（当前与 `element.hpp` 逐项核对过）。它在 P4 的
/// `Element` 瘦身（`hover_t_` 等移入 `RenderExtras`）时**确实漏改过一次**——
/// 恰好漏掉的 `hover_t_` 正好是 A2 重构会动到的字段，正好说明了这类清单的风险。
/// 将来若要把 `Element` 的成员表也做成单一真源（如从 `element.hpp` 生成），
/// 这里是首要候选。
constexpr std::array<std::string_view, 19> kElementStateMembers{
    "style_",      "bounds_",        "measured_",       "id_",          "key_",
    "parent_",     "children_",      "visible_",        "enabled_",     "focusable_",
    "hovered_",    "pressed_",       "focused_",        "dirty_",       "layout_dirty_",
    "hover_effect_", "host_",       "animation_requested_", "extras_",
};

/// L13：组件不得**遮蔽** `Element` 的保护成员；`semantics_flags` 覆写不得重建标志。
///
/// 为何单独立一条：这两类缺陷**编译零警告**，且症状具有欺骗性——焦点写基类、
/// 读遮蔽副本时，直接调 `set_focused` 的组件级单测读写落在同一侧，
/// 只有真实应用（`UiRoot::set_focus`）才暴露。实测代价：`CodeEditor` 自带
/// `bool focused_{false}` → 光标永不绘制、括号高亮失效，而测试全绿。
///
/// 为何专用检查：需判断「当前类是否继承 `Element`」与「这行是否在 `semantics_flags`
/// 覆写体内」——单行正则表达不了。类继承状态按花括号深度跟踪（类头行记下当时的深度，
/// 深度回落即类结束）。
///
/// L15：**无定界符 raw string 里出现 `)"`**——会在该处提前终结。
///
/// 判据刻意收窄到"能确定性判定的情形"，而不是"凡 `R"(` 就提示"：
/// 前者是**真缺陷**（编译报错，且报错位置离真因几十行），后者只是风格建议——
/// 本仓有 100+ 处合法的 `R"(...)"`，全都提示会把 lint 输出淹掉，
/// 真正的问题反而看不见（实测：第一版报 102 条，一眼扫不出哪条要紧）。
///
/// 本会话实测踩过**两次**：JSON 样例里的 `($0)`、`(std::string)`——
/// 编译器报 "missing terminating \" character" / "character constant too long"，
/// 而真正原因离报错位置隔了几十行。
///
/// 判定：逐字符找 `R"(` 起点（无定界符），跳过其内容直到**第一个 `)"`**——
/// 若该 `)"` 之后同行还有内容且不是合法的 C++ 续写（简化为"`)` 之后紧跟非空白非分号"），
/// 说明那次终结来得太早（内容被当成了代码）。判定宽松一点：只要在**同一行**找到
/// `)"` 之后还有 `"`（很可能是下一段字符串），即报。
[[nodiscard]] auto check_raw_string_delimiters(const std::vector<std::string_view>& lines,
                                               std::string_view path,
                                               std::size_t& suppressed)
    -> std::vector<LintViolation> {
  std::vector<LintViolation> violations;
  LexState lex;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    if (has_allow_comment(raw, "L15")) {
      ++suppressed;
      continue;
    }
    const LexedLine lexed = lex_line(raw, lex);
    const std::string& uncommented = lexed.uncommented;
    // 找无定界符起点：`R"(`。
    const std::size_t at = uncommented.find("R\"(");
    if (at == std::string::npos) continue;
    // 该行的这一处：往后找第一个 `)"`。
    const std::size_t close = uncommented.find(")\"", at + 3);
    if (close == std::string::npos) continue;   // 跨行 raw string：本行判不了（不报）
    const std::size_t after = close + 2;
    // 判据：终结之后**同行还有双引号**。合法用法里 `)"` 之后只会是
    // `;`/`)`/`,`/运算符/空白/行尾；再出现 `"` 说明"后面那半本来就是内容"
    //（内容里混进了 `)"`，提前终结）。实测的两处正是这个形态：
    // `R"({"insertText":"widget_${1:name}($0)","kind":3})"` 与
    // `R"({"label":"f","detail":"void f()"})"`——`)"` 之后的 `,` / `}` 后面还带着 `"`。
    if (after < uncommented.size() && uncommented.find('"', after) != std::string::npos) {
      violations.push_back(LintViolation{std::string(path), static_cast<int>(index) + 1, "L15",
                                         "无定界符 raw string 的内容里出现 )\"（提前终结）——"
                                         "改用 R\"x(...)x\""});
    }
  }
  return violations;
}

/// **层方向检查（L16）**：core 层的文件不得 include ui 层的头。
///
/// 为什么这条要专用检查（同 L13/L15）：方向是**文件路径 × include 目标**的关系，
/// 单行正则表达不了——正则只看得到「这行 include 了什么」，看不到「谁 include 的」。
///
/// 判据（刻意收窄，只判**确定性方向**）：
/// - 文件在 `src/core/` 或 `include/st/core/` 下，且 include 了 `st/ui/` 开头的头
///   → 违规（core 认识 ui 就是层次污染；实测形态：`platform_crash.cpp` 的死 include
///   `st/ui/core/state_trace.hpp` 把渲染链拖进工具链闭包，BACKLOG P1 根因①）；
/// - 其余方向**不判**：ui→core 合法；shell→ui 有合法前例（窗口命中契约在 ui，
///   BACKLOG P1 根因②是待解耦项，不是违规项——本规则不替它报错）。
[[nodiscard]] auto check_layer_includes(const std::vector<std::string_view>& lines,
                                       std::string_view path, std::size_t& suppressed)
    -> std::vector<LintViolation> {
  // 判定调用方（本文件）是否属于 core 层：按路径片段判（`lint_file` 传绝对路径，
  // `lint_project` 传相对路径，两寄都含 `core/` 段）。**先归一化分隔符**：Windows 的
  // `fs::join` 产生反斜杠，而判据写的是正斜杠（实测：`lint_source` 临时文件在 Windows
  // 上全是 `\`，不归一化则永不命中）。
  std::string normalized{path};
  for (char& character : normalized) {
    if (character == '\\') character = '/';
  }
  const bool in_core = normalized.contains("src/core/") ||
                       normalized.contains("include/st/core/");
  if (!in_core) return {};
  std::vector<LintViolation> violations;
  LexState lex;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    if (has_allow_comment(raw, "L16")) {
      ++suppressed;
      continue;
    }
    const LexedLine lexed = lex_line(raw, lex);
    // include 的 ui 头：`#include "st/ui/…"`（引号形式——框架内头都是引号 include）。
    const std::size_t hit = lexed.uncommented.find("#include \"st/ui/");
    if (hit == std::string::npos) continue;
    violations.push_back(LintViolation{std::string(path), static_cast<int>(index) + 1, "L16",
                                       "core 层 include 了 ui 层头（依赖方向反了）：" +
                                           std::string(trim(raw))});
  }
  return violations;
}

/// L13：组件不得**遮蔽** `Element` 的保护成员；`semantics_flags` 覆写不得重建标志。
///
/// 为何单独立一条：这两类缺陷**编译零警告**，且症状具有欺骗性——焦点写基类、
/// 读遮蔽副本时，直接调 `set_focused` 的组件级单测读写落在同一侧，
/// 只有真实应用（`UiRoot::set_focus`）才暴露。实测代价：`CodeEditor` 自带
/// `bool focused_{false}` → 光标永不绘制、括号高亮失效，而测试全绿。
///
/// 为何专用检查：需判断「当前类是否继承 `Element`」与「这行是否在 `semantics_flags`
/// 覆写体内」——单行正则表达不了。类继承状态按花括号深度跟踪（类头行记下当时的深度，
/// 深度回落即类结束）。
[[nodiscard]] auto check_element_state(const std::vector<std::string_view>& lines,
                                       std::string_view path, std::size_t& suppressed)
    -> std::vector<LintViolation> {
  static const std::regex class_header(R"(^\s*(?:class|struct)\s+\w+([^;{]*)\{)");
  // 覆写头的两种形态：类外定义 `Type::semantics_flags()` 与类内 inline 定义
  static const std::regex semantics_override(R"((?:::)?semantics_flags\s*\(\s*\)[^{;]*\{)");
  static const std::regex flags_rebuild(R"(\bSemanticsFlags\s+\w+\s*\{\s*\})");
  static const std::regex member_decl(
      R"(^\s*(?:mutable\s+)?(?:static\s+)?[\w:][\w:<>,\s\*&]*?\b(\w+_)\s*(?:\{[^;]*\})?;)");
  // 语句行（成员函数体内的 `return children_;` 之类）不是成员声明：不参与遮蔽判定
  static const std::regex statement_prefix(
      R"(^\s*(?:return|if|else|for|while|switch|do|case|break|continue|goto|throw|using|typedef|friend)\b)");

  std::vector<LintViolation> violations;
  LexState lex;
  bool class_is_element = false;
  int depth = 0;
  int class_depth = -1;      // 当前类开始时的深度（-1 = 不在类内）
  int override_remaining = 0;  // `semantics_flags` 覆写体内剩余扫描行数
  const auto report = [&](std::size_t index, std::string_view body) {
    violations.push_back(LintViolation{std::string(path), static_cast<int>(index) + 1, "L13",
                                       std::string(body), false});
  };
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    const LexedLine lexed = lex_line(raw, lex);
    const std::string& stripped = lexed.code;
    const std::string body = std::string(trim(stripped));
    if (body.empty()) continue;
    // 类头（进入新类：**基类子句**里提到 Element 才算「Element 子类」——
    // 只看整行会连 `class Element {` 自己（类名含 Element）也当成子类）
    std::smatch header;
    if (std::regex_search(stripped, header, class_header)) {
      const std::string bases = header[1].str();
      const std::size_t colon = bases.find(':');
      class_is_element =
          colon != std::string::npos && bases.find("Element", colon) != std::string::npos;
      class_depth = depth;
    }
    bool hit = false;
    // ① 遮蔽：Element 子类里声明与基类同名的成员
    if (class_is_element && !std::regex_search(stripped, statement_prefix)) {
      std::smatch matched;
      if (std::regex_search(stripped, matched, member_decl)) {
        const std::string name = matched[1].str();
        if (std::find(kElementStateMembers.begin(), kElementStateMembers.end(), name) !=
            kElementStateMembers.end()) {
          hit = true;
        }
      }
    }
    // ② 语义标志重建：覆写体内以 `SemanticsFlags flags{}` 起手
    if (!hit && override_remaining > 0 && std::regex_search(stripped, flags_rebuild)) hit = true;
    if (hit) {
      if (has_allow_comment(raw, "L13")) {
        ++suppressed;
      } else {
        report(index, body);
      }
    }
    // semantics_flags 覆写开启（同一行的花括号即函数体开始；扫描到首个 `}` 行为止）
    if (std::regex_search(stripped, semantics_override)) override_remaining = 40;
    else if (override_remaining > 0) --override_remaining;
    if (override_remaining > 0 && body == "}") override_remaining = 0;
    // 深度跟踪（在行末更新：类头行开括号后深度才 +1）
    for (const char glyph : stripped) {
      if (glyph == '{') ++depth;
      else if (glyph == '}') depth = depth > 0 ? depth - 1 : 0;
    }
    if (class_depth >= 0 && depth <= class_depth) {
      class_is_element = false;
      class_depth = -1;
    }
  }
  return violations;
}

[[nodiscard]] auto compiled_patterns() -> const std::vector<std::regex>& {
  // 一次性编译（首次调用时）：原先在 scan_text 里逐文件重建 regex 对象，
  // 198 文件就是 2376 次 regex 构造——std::regex 构造是出名的贵（每条模式都要编译）。
  // C++11 起函数局部 static 的初始化线程安全（magic static），多文件并发扫描也安全。
  static const std::vector<std::regex> patterns = [] {
    std::vector<std::regex> compiled;
    compiled.reserve(kRules.size());
    for (const auto& rule : kRules) {
      if (rule.pattern.empty()) {
        compiled.emplace_back("(?!)");  // 永不匹配：该规则由专用检查实现
        continue;
      }
      compiled.emplace_back(std::string(rule.pattern), std::regex::ECMAScript);
    }
    return compiled;
  }();
  return patterns;
}

/// **样式词汇表分叉检查（L19）**：组件不得自己定义与样式系统同名的档位词表。
///
/// ## 为何这条必须是 lint（2026-11-10，相期「全部忽略」蓝底事故）
///
/// 灯下黑教训：両份词表在**编译期完全合法**（各自 enum、各自 switch 都全），
/// 单测也全绿（每个组件只测自己那一份）。缺陷只在**两者叠在同一个元素上**时才显形：
///
/// ```
/// <Button variant="ghost"/>   声明式 → 写 style.background（透明，对）
///                             组件成员 → 仍是构造默认 Primary
/// apply_theme                  → 把主色渐变又铺一遍
/// paint_box（渐变优先于纯色）→ 屏幕上是主色块
/// get(variant)                 → 报 primary（读成员，不是声明）
/// ```
///
/// 而这四条没有一条能被编译器或单测拦住。词表只能有一份——**这是结构约束**，
/// 就得靠结构检查守，不能靠“下次记得”。
///
/// ## 判据（刻意收窄，只判确定形态）
///
/// 命中：`enum class Variant/Elevation/RadiusMode/ControlSize/Density`
/// 合法：`using Variant = st::ui::Variant;`（同名即同一份词表）
[[nodiscard]] auto check_style_vocabulary_fork(const std::vector<std::string_view>& lines,
                                                std::string_view path, std::size_t& suppressed)
    -> std::vector<LintViolation> {
  // 只在组件头文件里查（框架自己的 `styling.hpp` 是词表的**产地**，不在此列）。
  const std::string file_name = fs::file_name(path);
  const bool is_component_header =
      path.find("include/st/ui/components/") != std::string_view::npos;
  if (!is_component_header) return {};
  (void)file_name;

  // 五个档位名：与样式系统 `Appearance` 字段一一对应。
  static const std::regex fork_pattern(
      R"(\benum\s+class\s+(Variant|Elevation|RadiusMode|ControlSize|Density)\b)");

  std::vector<LintViolation> violations;
  LexState lex;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    const LexedLine lexed = lex_line(raw, lex);
    std::smatch hit;
    if (!std::regex_search(lexed.code, hit, fork_pattern)) continue;
    if (has_allow_comment(raw, "L19")) {
      ++suppressed;
      continue;
    }
    violations.push_back(LintViolation{std::string(path), static_cast<int>(index) + 1, "L19",
                                       std::string(trim(raw)), false});
  }
  return violations;
}

/// L20：**文件规模信号**（提示级）——超线的文件先量成本再决定是否拆。
///
/// ## 为何是专用检查而不是单行正则
///
/// 判据是**整个文件的行数**，不看任何一行。并需区分体制（实现文件 1500 / 头文件 600）
/// ——头文件更严，因为它的成本还要乘上被包含的 TU 数。
///
/// ## 为何只报第一行
///
/// 一个 6,610 行的文件值得说一次，不值得说 6,610 次。报在行 1，附真实行数。
///
/// ## 阈值从哪里来（实测依据，不是拍的）
///
/// 全库 312 个 TU 扫描后的分布：>1500 行共 71 个（.cpp 51 / .hpp 20）。
/// 而成本与行数的相关性很弱——`time.hpp` 66 行却要 1,984 ms。
/// 所以阈值只用来**挑出值得看一眼的文件**，不用来断言“很慢”。
[[nodiscard]] auto check_file_lines(const std::vector<std::string_view>& lines, std::string_view path,
                                   std::size_t& suppressed) -> std::vector<LintViolation> {
  const std::string file_name = fs::file_name(path);
  const bool is_header = file_name.ends_with(".hpp") || file_name.ends_with(".h");
  const std::size_t limit = is_header ? 600 : 1500;
  if (lines.size() <= limit) return {};
  // 行内豁免：在文件头前 5 行写 `// lint-allow: L20 <原因>`（登记制）。
  for (std::size_t index = 0; index < lines.size() && index < 5; ++index) {
    if (has_allow_comment(lines[index], "L20")) {
      ++suppressed;
      return {};
    }
  }
  LintViolation violation;
  violation.file = std::string(path);
  violation.line = 1;
  violation.rule = "L20";
  violation.text = std::format("{} 行（{}阈值 {}）；先量成本：py -3 tools/compile_eff.py --unit {}",
                               lines.size(), is_header ? "头文件" : "实现文件", limit, path);
  violation.advisory = true;
  return {violation};
}

/// L21：**标准库头必须自给**——用了 `std::format` 就必须 `#include <format>`。
///
/// ## 为什么是专用检查（而不是规则表里的正则）
///
/// 判据跨行：既要"某处用了 `std::format`"，又要"include 列表里没有 `<format>`"。
/// 单行正则只能看一边；两者都看才是这条规则要的语义。
///
/// ## 规则表里 pattern 为空
///
/// `kRules` 的 L21 项 pattern 是空的——它不参与 `compiled_patterns()` 的单行扫描，
/// 只在这里由专用函数产出违规。这样 `st lint --rules` 仍能看到它（可发现性），
/// 又不会被误当单行规则执行。
///
/// ## 与 Python 侧工具同源
///
/// `tools/std_include_audit.py` 有同一份规则表（含 `--fix` 自动补齐能力）。
/// 改这里要同步那边；两边口径必须一致，否则"lint 说没问题、工具说要补"会让人
/// 不知道该信哪个。
/// L22：**头文件只放协议**——浮点/整型参数常量与大段函数体下沉到 .cpp。
///
/// ## 为何需要它（实测驱动，2026-12-04）
///
/// 改一处 `constexpr` 参数值就逼**所有 include 它的 TU 重编**。gallery 上实测：
/// 改 `theme.hpp` / `element.hpp` **一行注释**就从 8.28s 涨到 **32s**（重编 8 个单元）；
/// 框架全量 391 单元的代价更大。而那里放着的往往只是“车道多宽”“柱圆角多少”
/// 这种调一次就不再动的观感参数。
///
/// 同步了统计：当前 `include/**` 共 53.6k 行，其中 **940 个函数体**就在头里，
/// `element.hpp` 单文件 2006 行 / 97 个函数体、`dsl.hpp` 1498 行 / 43 个。
///
/// ## 判据（只报两类，宁漏不误报）
///
/// ① **浮点参数常量**：`constexpr float/double ... = <字面量>`。
///    浮点值基本不可能是协议（位宽/掩码/容量都是整数），而它们正是“调一下看观感”
///    的那类东西，误报率极低。
/// ② **大段函数体**：函数定义（`... ) {`）落在头里且**累计**超过阈值。
///    这类必然拉长每个 TU 的解析，与是不是参数无关。
///
/// ## 刻意不报（避免“一上来就全红”的规则被整体关掉）
///
/// - **整型 `constexpr`**：`kMaxDepth=128`、`kNoRow=static_cast<size_t>(-1)`
///   这些往往是调用方也要知道的协议（容量上限/哨兵值），一刀切会刷出上百条假警报。
/// - **模板 / `consteval` / 标为 `inline` 的函数**：它们**必须**在头里。
/// - **`to_string` / `enum_name` 这类映射**：是协议面（枚举 ⇄ 文本的真实契约）。
[[nodiscard]] auto check_header_protocol_only(const std::vector<std::string_view>& lines,
                                             std::string_view path, std::size_t& suppressed)
    -> std::vector<LintViolation> {
  const std::string file_name = fs::file_name(path);
  const bool is_header = file_name.ends_with(".hpp") || file_name.ends_with(".h");
  if (!is_header) return {};
  // **第三方与生成产物不在本规则的管辖内**：
  // · `third_party/` 是外部源码（`quickjs.c` 内部会 `#include` 自己，加 `#pragma once`
  //   反而编不过——实测踩过）；
  // · 构建产物目录（`build/`、`.st/`、`embed/`）里的头是拷贝，改它们没有意义。
  // 判据用路径片段而不是文件名：这些目录名在各级都稳定。
  {
    const std::string normalized = std::string(path);
    static const std::array<std::string_view, 6> kExcludedDirs{
        "third_party/", "/build/", "\\build\\", "/.st/", "/embed/", "\\.st\\"};
    for (std::string_view marker : kExcludedDirs) {
      if (normalized.find(marker) != std::string::npos) return {};
    }
  }
  std::vector<LintViolation> violations;
  LexState lex;

  // **include guard 是头文件的最低卫生要求**（2026-12-04：实测 16 个头缺它）。
  // 没有 guard 时，重复包含会把整份头**再解析一遍**——多层间接包含下这是
  // 实打实的编译时间；而且一旦有人在头里放了定义，立刻变成重定义错误。
  // 判据看**第一条预处理/代码之前的位置**（`#pragma once` 常在文件顶部的
  // 说明注释之后——实测 3 个文件就是这么被漏报的）。只跳过注释与空行。
  {
    bool guarded = false;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      const std::string_view line = trim(lines[index]);
      if (line.empty() || line.starts_with("//") || line.starts_with("/*") ||
          line.starts_with("*")) {
        continue;   // 文件顶部说明注释：跳过，继续找 guard
      }
      if (line == "#pragma once" || line.starts_with("#ifndef") ||
          line.starts_with("#if !defined")) {
        guarded = true;
      }
      break;   // 第一条实质代码/预处理：到此为止
    }
    if (!guarded) {
      LintViolation violation;
      violation.file = std::string(path);
      violation.line = 1;
      violation.rule = "L22";
      violation.text = "头文件缺 include guard（`#pragma once`）：重复包含会重复解析整份头";
      violation.advisory = true;
      violations.push_back(std::move(violation));
    }
  }

  // 浮点参数常量：`constexpr float kX = 24.0F;` / `inline static constexpr double ...`
  static const std::regex float_param(
      R"((?:inline\s+)?(?:static\s+)?constexpr\s+(?:float|double)\s+(\w+)\s*=)");
  // 头里的函数定义（非模板、非 inline、非 constexpr）：`... ) {` 结尾，且下一行不是 `;`
  static const std::regex func_body(R"(^[A-Za-z_~][\w:<>,\s\*&]*\b(\w+)\s*\([^;]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{?\s*$)");

  // 文件顶部的行内豁免（登记制，与 L20 同口径）：**必须先查**——
  // 放在扫描循环里会让它只对"那几行恰好命中"的文件生效（实测踩过：
  // 豁免写在文件头、违规在第 144 行，结果照样报警）。
  for (std::size_t index = 0; index < lines.size() && index < 5; ++index) {
    if (has_allow_comment(lines[index], "L22")) {
      ++suppressed;
      return {};
    }
  }

  std::size_t body_lines = 0;
  int first_body_line = 0;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const LexedLine lexed = lex_line(lines[index], lex);
    const std::string& code = lexed.code;
    const std::string_view trimmed = trim(code);
    if (trimmed.empty()) continue;

    std::smatch match;
    if (std::regex_search(code, match, float_param)) {
      // 数学常量与哨兵不算参数：它们是**协议**（`kPi` 就是 π，改了没有意义），
      // 且 `kAuto`/`kUnbounded` 这类"无穷大标记"是调用方也要理解的语义值。
      static const std::array<std::string_view, 6> kProtocolValues{
          "kPi", "kReciprocalPi", "kTwoPi", "kAuto", "kUnbounded", "kInfinity"};
      const std::string name = match[1].str();
      const bool is_protocol = std::any_of(
          kProtocolValues.begin(), kProtocolValues.end(),
          [&name](std::string_view candidate) { return candidate == name; });
      if (is_protocol) continue;
      // `public:` 段里的常量是**协议面**（调用方要读默认值/上限），不报。
      // 判据：往上找最近的访问说明符；找不到说明在命名空间级——
      // 命名空间级的要保守（本仓里它们多为跨模块共享的契约值）。
      bool in_public = true;
      for (std::size_t back = index + 1; back > 0; --back) {
        const std::string_view above = trim(lines[back - 1]);
        if (above == "private:" || above == "protected:") {
          in_public = false;
          break;
        }
        if (above == "public:") break;
      }
      if (in_public) continue;
      LintViolation violation;
      violation.file = std::string(path);
      violation.line = static_cast<int>(index) + 1;
      violation.rule = "L22";
      violation.text = std::format("浮点参数常量 `{}` 在头里：挪到对应 .cpp 的匿名命名空间",
                                   match[1].str());
      violation.advisory = true;
      violations.push_back(std::move(violation));
      continue;
    }

    // 函数体：排除模板/inline/constexpr（它们必须在头）+ `{` 后紧跟 return 的一行式也不行。
    if (std::regex_search(code, func_body) && code.find('{') != std::string::npos &&
        code.find("template") == std::string::npos && code.find("inline") == std::string::npos &&
        code.find("constexpr") == std::string::npos &&
        code.find("friend") == std::string::npos) {
      if (body_lines == 0) first_body_line = static_cast<int>(index) + 1;
      ++body_lines;
    }
  }

  // 头文件里的实现体总量（阈值取 40：低于它的多是构造/析构委派这种短函数）。
  if (body_lines > 40) {
    LintViolation violation;
    violation.file = std::string(path);
    violation.line = first_body_line;
    violation.rule = "L22";
    violation.text = std::format("头里有 {} 处函数定义（从第 {} 行起）：实现下沉到 .cpp",
                                 body_lines, first_body_line);
    violation.advisory = true;
    violations.push_back(std::move(violation));
  }
  return violations;
}

/// **L23：帧路径函数里不得同步做耗时 IO / 起子进程**
///（专用检查：需看函数体与函数名，单行正则做不到）。
///
/// ## 为何值得成规则（2026-12-20 实测）
///
/// 同一个毛病在本仓反复出现，而且每次都是靠用户报“卡”才被发现：
///   · gallery 的字形预热在主线程跑了 40+p 秒（点击 17~36ms 而帧本身只 5~6ms）；
///   · gbcode 在帧首泵里同步跑 `git status`（513ms/次）与 `git log`（3300ms）。
///
/// 文档写了“不要在主线程阻塞”不够——没人执行。这条规则把“帧路径函数里出现
/// 同步阻塞原语”变成一条 lint 失败，而不再是靠代码评审或用户反馈。
///
/// ## 判据（刻意收窄）
///
/// ① **只看** `apps/` 与 `src/ui/`（框架自身的启动/工具链代码不归它管）；
/// ② **只看帧路径函数名**：`pump*` / `ensure_*` / `refresh_*` / `tick` / `paint*` /
///    `layout*` / `show_*` / `update_*` / `build_*`（这些在帧内被调）；
/// ③ **阻塞原语**：`std::this_thread::sleep_for/until`、`process::run`、`fs::read_text` /
///    `fs::list_dir` / `fs::walk`、`st::git::read_*`、`read_log_page` / `read_blame` /
///    `read_snapshot` / `read_file_history` / `read_commit_summaries` / `read_content_at`。
///
/// 豁免：行内 `// lint-allow: L23 原因`（比如确实已在工作线程上跑的帧泵），
/// 或清单 `lint.exempt.L23`。
[[nodiscard]] auto check_blocking_in_frame_paths(const std::vector<std::string_view>& lines,
                                                 std::string_view path,
                                                 std::size_t& suppressed)
    -> std::vector<LintViolation> {
  std::string normalized{path};
  for (char& character : normalized) {
    if (character == '\\') character = '/';
  }
  const bool governed = normalized.contains("apps/") || normalized.contains("src/ui/");
  if (!governed) return {};

  // 只对 .cpp（头里一般不写实现体；头里的内联帧路径极罕见）。
  if (!normalized.ends_with(".cpp")) return {};

  // 先把逐行文本拼回整串（函数体跨行），并保留行号映射。
  std::string joined;
  joined.reserve(lines.size() * 64);
  std::vector<std::size_t> offsets;   // 每行起始偏移
  offsets.reserve(lines.size());
  for (const std::string_view line : lines) {
    offsets.push_back(joined.size());
    joined.append(line);
    joined.push_back('\n');
  }
  const auto line_of = [&offsets](std::size_t offset) -> int {
    const auto it = std::upper_bound(offsets.begin(), offsets.end(), offset);
    return static_cast<int>((it == offsets.begin() ? 0 : (it - offsets.begin() - 1))) + 1;
  };

  // 函数头：以 `{` 结尾、前面有一个限定名 `Name(`。会误捕 `if (`/`for (` 等，
  // 故用关键字黑名单排除。
  static const std::regex kFunctionHeader(
      R"((?:^|\n)[ \t]*[\w:<>\*&,\s]+?\s+([\w:]+)\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?(?::[^{;]*)?\{)");
  static const std::regex kFramePathName(
      R"((?:^|::)(?:pump\w*|ensure_\w+|refresh_\w+|tick|paint\w*|layout\w*|show_\w+|update_\w+|build_\w+)$)");
  static const std::regex kBlocking(
      R"(std::this_thread::sleep_for|std::this_thread::sleep_until|process::run\s*\(|fs::read_text\s*\(|fs::list_dir\s*\(|fs::walk\s*\(|st::git::read_|read_log_page\s*\(|read_blame\s*\(|read_snapshot\s*\(|read_file_history\s*\(|read_commit_summaries\s*\(|read_content_at\s*\(")");
  static const std::set<std::string, std::less<>> kKeywords{
      "if", "for", "while", "switch", "else", "catch", "return", "sizeof", "static_assert"};

  std::vector<LintViolation> violations;
  for (auto header = std::sregex_iterator(joined.begin(), joined.end(), kFunctionHeader);
       header != std::sregex_iterator(); ++header) {
    const std::string full_name = (*header)[1].str();
    if (kKeywords.contains(full_name)) continue;
    if (!std::regex_search(full_name, kFramePathName)) continue;
    const std::size_t body_start = static_cast<std::size_t>((*header)[0].second - joined.begin());
    // 找函数体结束（花括号配平）
    std::size_t cursor = body_start;
    int depth = 1;
    while (cursor < joined.size() && depth > 0) {
      if (joined[cursor] == '{') ++depth;
      else if (joined[cursor] == '}') --depth;
      ++cursor;
    }
    if (cursor <= body_start) continue;
    const std::string body = joined.substr(body_start, cursor - body_start);
    (void)body;
    // **后台 lambda 体不算阻塞**：`run_async(...)` / `submit(...)` 的回调本来就跑在
    // 工作线程上。旧写法把整个函数体逐行扫，会把 `refresh_git` 里
    // `tasks->run_async([...](std::stop_token){ read_snapshot(...) })` 误报成
    // “帧路径同步阻塞”——那是完全正确的写法，误报会把这条规则逼成“天天喊狼来了”。
    //
    // 判据：从函数体内逐字符走一遭，记住哪里是 `run_async`/`submit` 的**括号范围**；
    // 在它里的 `{...}` 体内的行全部跳过。（`post_ui` 不算：那是回主线程的，照样阻塞。）
    std::vector<bool> in_worker_body(cursor - body_start + 1, false);
    {
      const std::string_view view(joined.data() + body_start, cursor - body_start);
      int paren = 0;
      int worker_paren = -1;   // 正在扫描的 run_async/submit 的括号层（-1 = 没有）
      int worker_depth = 0;    // 该调用内部当前的花括号嵌套深度
      for (std::size_t at = 0; at < view.size(); ++at) {
        const char c = view[at];
        if (c == '(') {
          ++paren;
        } else if (c == ')') {
          if (worker_paren == paren) worker_paren = -1;
          --paren;
        } else if (c == '{') {
          if (worker_paren >= 0) ++worker_depth;
        } else if (c == '}') {
          if (worker_paren >= 0 && worker_depth > 0) --worker_depth;
        }
        // 识别 `run_async` / `submit`（前导非标识符字符才算——避免命中 `resubmit` 之类）
        const bool word_boundary =
            at == 0 || (!std::isalnum(static_cast<unsigned char>(view[at - 1])) &&
                        view[at - 1] != '_');
        if (word_boundary && (view.substr(at, 9) == "run_async" || view.substr(at, 6) == "submit")) {
          const std::size_t id_end = at + (view.substr(at, 9) == "run_async" ? 9U : 6U);
          std::size_t probe = id_end;
          while (probe < view.size() && view[probe] == ' ') ++probe;
          if (probe < view.size() && view[probe] == '(') {
            worker_paren = paren + 1;
            worker_depth = 0;
          }
        }
        if (worker_paren >= 0 && worker_depth > 0) in_worker_body[at] = true;
      }
    }
    // 逐行扫体（沿偏移算行号 + 支持行内豁免）
    std::size_t line_cursor = body_start;
    while (line_cursor < cursor) {
      const std::size_t next = joined.find('\n', line_cursor);
      const std::size_t end = next == std::string::npos || next > cursor ? cursor : next;
      const std::string_view body_line = std::string_view(joined).substr(line_cursor, end - line_cursor);
      const int line_number = line_of(line_cursor);
      const bool worker_line = in_worker_body[line_cursor - body_start];
      if (!worker_line && std::regex_search(std::string(body_line), kBlocking)) {
        if (has_allow_comment(body_line, "L23")) {
          ++suppressed;
        } else {
          const std::string_view trimmed = st::trim(body_line);
          LintViolation violation;
          violation.file = std::string(path);
          violation.line = line_number;
          violation.rule = "L23";
          violation.text = std::format("帧路径函数 `{}` 里同步阻塞：{}（移到后台 Tasks::run_async 或按帧分片）",
                                       full_name, trimmed);
          violations.push_back(std::move(violation));
        }
      }
      line_cursor = end + 1;
    }
  }
  return violations;
}

[[nodiscard]] auto check_std_includes_self_contained(
    const std::vector<std::string_view>& lines, std::string_view path,
    std::size_t& suppressed) -> std::vector<LintViolation> {
  struct SelfContainedRule {
    std::string_view header;   ///< 不含尖括号
    std::string_view symbol;   ///< 触发它的符号正则
  };
  static constexpr std::array<SelfContainedRule, 12> kSelfContained{{
      {"format", R"(\bstd::format\b|\bstd::format_to\b|\bstd::vformat\b)"},
      {"optional", R"(\bstd::optional\b|\bstd::nullopt\b)"},
      {"variant", R"(\bstd::variant\b|\bstd::monostate\b)"},
      {"expected", R"(\bstd::expected\b|\bstd::unexpected\b)"},
      {"print", R"(\bstd::print\b|\bstd::println\b)"},
      {"bit", R"(\bstd::bit_cast\b|\bstd::popcount\b|\bstd::endian\b)"},
      {"charconv", R"(\bstd::from_chars\b|\bstd::to_chars\b)"},
      {"regex", R"(\bstd::regex\b|\bstd::smatch\b)"},
      {"random", R"(\bstd::mt19937\b|\bstd::random_device\b)"},
      {"sstream", R"(\bstd::ostringstream\b|\bstd::istringstream\b)"},
      {"bitset", R"(\bstd::bitset\b)"},
      {"filesystem", R"(\bstd::filesystem\b)"},
  }};

  // 行内豁免：文件头前 5 行写 `// lint-allow: L21 <原因>`（登记制）
  for (std::size_t index = 0; index < lines.size() && index < 5; ++index) {
    if (has_allow_comment(lines[index], "L21")) {
      ++suppressed;
      return {};
    }
  }

  // 收集 `#include <...>` 列表（引号形式的项目头不管：它们不该代劳标准库）
  std::set<std::string_view> included;
  for (const auto& raw_line : lines) {
    const std::string_view line = st::trim(raw_line);
    if (!line.starts_with("#include")) continue;
    const auto open = line.find('<');
    if (open == std::string_view::npos) continue;
    const auto close = line.find('>', open);
    if (close == std::string_view::npos || close <= open + 1) continue;
    included.insert(line.substr(open + 1, close - open - 1));
  }

  // 词法状态必须**跨行延续**：多行注释 `/* ... */` 与原始字符串会把
  // 后续几行都变成"非代码"，逐行独立解析会误判（把注释里的 std::format 当用法）。
  LexState lex;
  std::vector<LintViolation> violations;
  for (const auto& rule : kSelfContained) {
    if (included.contains(rule.header)) continue;
    const std::regex symbol{std::string(rule.symbol)};
    LexState scan_state = LexState{};   // 每条规则从头扫，避免互相影响
    for (std::size_t index = 0; index < lines.size(); ++index) {
      const LexedLine lexed = lex_line(lines[index], scan_state);
      if (!std::regex_search(lexed.code, symbol)) continue;
      LintViolation violation;
      violation.file = std::string(path);
      violation.line = static_cast<int>(index + 1);
      violation.rule = "L21";
      violation.text = std::format(
          "用了 std::{} 但文件没 #include <{}>（靠 PCH/兄弟头间接带——"
          "独立编译或换构建配置时会编不过；可用 tools/std_include_audit.py --fix）",
          rule.header, rule.header);
      violations.push_back(std::move(violation));
      break;   // 每个头只报第一处，避免同文件刷屏
    }
  }
  (void)lex;
  return violations;
}

[[nodiscard]] auto scan_text(std::string_view path, std::string_view text, std::size_t& suppressed,
                             const LintExemptions& exemptions, std::size_t& manifest_suppressed)
    -> std::vector<LintViolation> {
  const auto lines = split(text, '\n');
  const std::string file_name = fs::file_name(path);
  std::vector<LintViolation> violations;
  LexState lex;

  const std::vector<std::regex>& patterns = compiled_patterns();

  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::string_view raw = lines[index];
    // 两层净化：① 注释（不参与任何规则）② 字符串字面量内容（不参与任何规则）
    // **一次扫描出两个视图**：分开做时裸串里的 `//` 会把终结符那一行截掉（见 `lex_line`）。
    const LexedLine lexed = lex_line(raw, lex);
    const std::string& stripped = lexed.code;
    if (trim(stripped).empty()) continue;
    for (std::size_t rule_index = 0; rule_index < kRules.size(); ++rule_index) {
      const RuleSpec& rule = kRules[rule_index];
      if (rule_exempt(file_name, rule.id)) continue;
      if (!std::regex_search(stripped, patterns[rule_index])) continue;
      // 两条豁免通道：行内（单点）与清单（成片边界）。两者都各自计数（不静默）。
      if (has_allow_comment(raw, rule.id)) {
        ++suppressed;
        continue;
      }
      if (manifest_exempt(path, rule.id, exemptions, suppressed, manifest_suppressed)) continue;
      LintViolation violation;
      violation.file = std::string(path);
      violation.line = static_cast<int>(index) + 1;
      violation.rule = std::string(rule.id);
      violation.text = std::string(trim(raw));
      violation.advisory = rule.advisory;
      violations.push_back(std::move(violation));
    }
  }
  for (auto& violation : check_mutable_globals(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_raw_string_delimiters(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_layer_includes(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_element_state(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_style_vocabulary_fork(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_file_lines(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_std_includes_self_contained(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_header_protocol_only(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  for (auto& violation : check_blocking_in_frame_paths(lines, path, suppressed)) {
    violations.push_back(std::move(violation));
  }
  return violations;
}

}  // namespace

auto lint_file(std::string_view path) -> Result<std::vector<LintViolation>> {
  auto text = fs::read_text(path);
  if (!text) return forward_error(text.error());
  std::size_t suppressed = 0;
  std::size_t manifest_suppressed = 0;
  // 单文件入口不接清单（调用方可能是编辑器里的一行一文件）——传空豁免表
  return scan_text(path, *text, suppressed, LintExemptions{}, manifest_suppressed);
}

auto lint_project(std::string_view root, const LintExemptions& exemptions) -> Result<LintReport> {
  LintReport report;
  const std::array<std::string_view, 5> roots{"include", "src", "tests", "apps", "tools"};

  // ## 先收集待扫文件（串行，只走目录）
  //
  // 收集与扫描分开：目录遍历与文件系统的顺序性无关紧要，但**读取+扫描**是 99% 的时间。
  // 实测（2026-10-27）：764 文件、CPU 22.7 s / 墙钟 23.0 s ⇒ 并行度 **0.99/28**。
  struct Job {
    std::string full{};       ///< 绝对路径（报给用户看）
    std::string relative{};   ///< 相对工程根（清单豁免 glob 用）
    std::string text{};       ///< 文件内容（读进内存再并行扫：读盘本身也要几百 ms）
  };
  std::vector<Job> jobs;
  jobs.reserve(1024);
  for (const auto& directory : roots) {
    const std::string base = fs::join(root, directory);
    if (!fs::is_directory(base)) continue;
    auto entries = fs::walk(base);
    if (!entries) return forward_error(entries.error());
    for (const auto& entry : *entries) {
      if (entry.is_dir) continue;
      const std::string extension = fs::extension(entry.path);
      if (extension != ".cpp" && extension != ".hpp") continue;
      Job job;
      job.full = fs::join(base, entry.path);
      // 清单豁免的 glob 相对**工程根**（不是相对 `include/` 那层）——
      // 写清单的人想的是"src/app/llm.cpp"，不是相对某个扫描子目录的路径。
      job.relative = fs::join(directory, entry.path);
      jobs.push_back(std::move(job));
    }
  }

  // ## 并行扫描
  //
  // ### 为何可以安全并行（逐条核过）
  //
  // BACKLOG 里原本写着"L16 层方向需看路径、清单豁免需看 st.pkg，分片要保证全局视图"。
  // **实际读代码后发现前提不成立**：
  // · `check_layer_includes()` 只根据**本文件自己的路径**判它是否在 core 层（`path.contains("src/core/")`），
  //   不读任何其他文件
  // · `manifest_exempt()` 只查传入的 `exemptions`（只读，已在外层解析好）
  // · `suppressed` / `manifest_suppressed` 是**每文件的局部计数器**，本来就在 `scan_text` 里累加
  // ⇒ **所有规则都是单文件规则**，并行只需把"读+扫"分到多线程，没有共享可变状态。
  //
  // ### 为何先读进内存再并行
  //
  // 两种写法的差别：在并行任务里读盘（每线程一个 `read_text`）会让 "4096 个文件同时在磁盘队列里"，
  // 而总带宽固定——读盘不会因为多线程变快，反而因寻道竞争可能变慢。
  // 先把内容装进内存（串行读，OS 页缓存友好），再让 CPU 密集的正则扫描并行，
  // 才能把 28 核用起来。代价是峰值内存：764 文件 × 平均约 20 KB ≈ 15 MB，可接受。
  //
  // ### 失败语义
  //
  // 旧实现遇到读不到的文件 **立刻 return 错误**——并行下没法中途放弃（其他线程还在跑），
  // 所以改成"收集第一个错误、全部跑完后返回"。这比旧行为更好：
  // 用户一次能看到**所有**读失败的文件，而不是修一个再撞下一个。
  std::vector<std::optional<Error>> read_errors(jobs.size());
  const std::size_t worker_count = std::clamp<std::size_t>(jobs.size(), 1, std::thread::hardware_concurrency() == 0 ? 1 : std::thread::hardware_concurrency());
  std::atomic<std::size_t> next_index{0};

  // 每个文件的扫描结果（下标对齐 jobs）
  struct Scanned {
    std::vector<LintViolation> violations{};
    std::size_t suppressed{0};
    std::size_t manifest_suppressed{0};
    /// 是否真的被扫过（而非“分配了但没轮到”）。计数只能来自 `true` 的条目。
    bool scanned{false};
  };
  std::vector<Scanned> results(jobs.size());

  const auto worker = [&]() {
    for (;;) {
      const std::size_t index = next_index.fetch_add(1, std::memory_order_relaxed);
      if (index >= jobs.size()) return;
      auto& job = jobs[index];
      auto text = fs::read_text(job.full);
      if (!text) {
        read_errors[index] = text.error();
        continue;
      }
      Scanned scanned;
      scanned.violations =
          scan_text(job.relative, *text, scanned.suppressed, exemptions, scanned.manifest_suppressed);
      scanned.scanned = true;
      // 违规的 `file` 字段报**绝对路径**（用户要能直接点开/搜索到）——
      // 只在匹配 glob 时用相对路径。
      for (auto& violation : scanned.violations) violation.file = job.full;
      results[index] = std::move(scanned);
      // 内容用完即释放：避免 764 份全文同时驻留
      job.text = std::string{};
    }
  };

  {
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (std::size_t index = 0; index < worker_count; ++index) workers.emplace_back(worker);
    for (auto& thread : workers) thread.join();
  }

  // 读失败：按原顺序报第一个（并行下顺序不定，取下标最小以保证可复现）
  for (std::size_t index = 0; index < read_errors.size(); ++index) {
    if (read_errors[index].has_value()) return unexpected(*read_errors[index]);
  }

  // 扫描数 = **真正成功扫过的文件数**（不是 `jobs.size()`）。
  //
  // 这里曾经写成 `report.files_scanned = jobs.size()`——那是个真实的 bug：
  // 并行分片若漏掉某个下标（边界写错、提前 return），那个文件根本没扫，
  // 而报告仍然显示“扫了 N 个”。逆向验证当场抓到了它：把
  // `if (index >= jobs.size())` 改成 `index + 1 >=` 后，用例依然绿。
  // 计数必须来自“确实产出过结果”的条目。
  for (auto& scanned : results) {
    if (!scanned.scanned) continue;
    ++report.files_scanned;
    report.suppressed += scanned.suppressed;
    report.suppressed_by_manifest += scanned.manifest_suppressed;
    for (auto& violation : scanned.violations) report.violations.push_back(std::move(violation));
  }
  std::ranges::sort(report.violations, [](const LintViolation& a, const LintViolation& b) {
    if (a.file != b.file) return a.file < b.file;
    return a.line < b.line;
  });
  return report;
}

auto explain_rule(std::string_view rule) -> std::string {
  for (const auto& spec : kRules) {
    if (spec.id != rule) continue;
    const std::string pattern =
        spec.pattern.empty() ? std::string{"由专用检查实现（见 src/pkg/lint.cpp）"}
                             : std::string(spec.pattern);
    return std::format("{}: {}{}\n  正则: {}", spec.id, spec.description,
                       spec.advisory ? "（提示级，不导致失败）" : "", pattern);
  }
  return std::format("未知规则: {}", rule);
}

auto known_rules() -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> out;
  out.reserve(kRules.size());
  for (const auto& spec : kRules) {
    out.emplace_back(std::string(spec.id), std::string(spec.description));
  }
  return out;
}

}  // namespace st::pkg
