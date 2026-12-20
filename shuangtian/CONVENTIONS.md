# 霜天（Shuangtian）编码约定 — 全现代 C++23，禁用易错特性

本文件是霜天框架的**强制**编码契约。违反即视为缺陷，由三重机制拦截：**① 人工审阅口径（本文档）② 编译器加严警告（`-Werror`）③ 自研 `st lint` 静态扫描**。设计内容见 `DESIGN.md`。

## 0. 一句话

> 只用**现代 C++23 中可静态验证的安全子集**；凡历史上以「易错」著称的语言特性，一律禁用并由工具链强制。

## 1. 语言与工具链

| 项 | 规定 |
|---|---|
| 标准 | **C++23**（`-std=c++23`）。**唯一真源是清单 `st.pkg` 的 `cxx_standard`**（缺省 23）：构建驱动、PCH 创建与消费、自举脚本、探针脚本全从它派生；绕过构建驱动的路径由 `st/core/cxx.hpp` 的 `#error` 守卫拦住。实测基线：**GCC 13.3 / 16.2** 与 **Clang 23** |
| C++23 设施的**可用性边界** | 能力分层，**四种判据各不相同**：① 宏在（`__cpp_lib_*`）；② 头存在（`__has_include`）；③ **能链接**（还要分“不报错”与“默认就链上”）；④ **能工作**。本机实测：`<print>` 需 `-lstdc++exp`（加上就完全可用）；`<stacktrace>` 同在 `exp` 但**符号化失效**；`<move_only_function>` 无独立头（在 `<functional>` 里）；`<generator>` clang 目标下缺失。要用就查 `st::has_lib_*()` 探针（`st/core/cxx.hpp`），**不要**直接写 `#ifdef`；遇 `undefined reference` 先 `nm -A <库>.a \| grep <符号>` 再归因 |
| 编译器 | 由 `stpm` 直驱（不经 CMake/Make）：**g++ 优先，clang++ 次之**——两者是**同一条口径**（GCC 风格标志 + `-MMD` 依赖 + `-l` 链接 + libstdc++ 运行库），所以构建系统只有一套命令，不按编译器族分叉。Windows 自举用 `bootstrap.ps1`（g++ 优先，MSVC 回退；对应 `bootstrap.sh`） |
| 第三方依赖 | 框架本体**零第三方依赖**；后续引入的第三方源码一律由 `stpm` 统一管理（见 `DESIGN.md`「包管理」），不得绕过 |
| 系统能力 | 一律**运行时 `dlopen` 可选加载**（X11/Wayland/GL/Vulkan/TLS），缺失即回退或明确报错。**X11/Wayland 窗口后端即此条的最佳论据**：目标机器常常有运行库而无 `-dev` 头文件（实测 Ubuntu+GNOME 就是），编译期依赖会让"连无头都编不出来" |
| 平台分支 | 用 `#if defined(_WIN32)` 等**条件编译指令**（允许），禁止用**函数式宏**做分支 |

## 2. 禁用清单（硬红线）

| # | 禁止 | 必须替代 | 强制手段 |
|---|---|---|---|
| R1 | 裸 `new` / `delete` / `malloc` / `free` / `realloc` | `std::make_unique` / `make_shared` / `std::vector` / RAII 包装类型 | lint + 审阅 |
| R2 | 拥有所有权的裸指针 `T*`（含函数返回、成员、参数所有权） | `std::unique_ptr<T>` / `std::shared_ptr<T>` / `std::span<T>`（非拥有） | lint + 审阅 |
| R3 | C 风格数组 `T a[N]`（数据表除外，见 §3.6） | `std::array<T, N>` / `std::vector<T>` / `std::span<T>` | lint |
| R4 | 裸指针算术 `p + n` / `p[i]` | `std::span::subspan` / `.at()` / 索引受检访问 | 审阅 |
| R5 | C 风格强制转换 `(T)x` | `static_cast` / `const_cast`（禁用于去除 const 写回）/ `std::bit_cast` | `-Wold-style-cast` |
| R6 | `reinterpret_cast` | `std::bit_cast`；系统 API 边界（`void*` 上下文）集中在 `src/*/platform_*.cpp` 单点封装 | lint（白名单：`platform_` 文件） |
| R7 | 函数式宏 `#define F(x)` / 对象式宏做常量 | `constexpr` / `consteval` / `inline constexpr` / `if constexpr` / concepts / 模板 | lint |
| R8 | `goto`、`setjmp`/`longjmp` | 结构化控制流（`for`/`while`/状态机 `switch`） | lint |
| R9 | 未初始化变量、隐式窄化转换 | 统一 `{}` 初始化；显式 `static_cast`；`-Wconversion` | `-Wconversion -Werror` |
| R10 | 异常作控制流（`throw` 自有错误） | `st::Result<T>`（`std::expected`）/ `std::optional` | lint（禁 `throw`，`std::bad_alloc` 由 STL 抛出会终止进程） |
| R11 | 全局可变状态（`static` 非 const 变量、可变单例） | 显式注入 `Context&` 贯穿调用链；常量用 `inline constexpr` | lint（禁止非 const `static` 全局） |
| R12 | `detach` 线程、裸 `std::mutex` 锁/解锁 | `std::jthread` + `std::stop_token`；`std::scoped_lock` / `lock_guard` | lint |
| R13 | 多重继承、虚继承 | 单一继承的最深为「纯抽象接口 + 实现类」；组合取代多继承 | 审阅 |
| R14 | C 风格可变参（`...`）、`printf` 族 | `std::format` / 自研 `st::fmt`（格式化 API） | lint |
| R15 | `union` 与类型双关读 | `std::variant`；位转换用 `std::bit_cast` | lint |
| R16 | `const_cast` 用于写回（破坏 const 正确性） | 重新设计数据流；系统 API 边界单点封装 | 审阅 |
| R17 | 越界/未检查的下标访问（对外 API） | 对外 API 全边界检查；热路径经受控封装 + `assert`/`st::debug_assert` | 审阅 + `--san` |
| R18 | 运算符重载滥用（非数学/容器语义类型） | 仅 `math` 层数值类型与容器语义类型可重载 | 审阅 |
| R19 | 隐式类型转换构造（单参非 `explicit` 构造） | `explicit` 标注 | `-Wexplicit-…` 审阅（lint 检查单参构造） |
| R20 | `std::endl`（无谓 flush）、C 风格 `\n` 拼接大字符串 | `'\n'` + `std::format` | lint |
| R21 | 悬垂引用：`string_view` / `span` 指向临时对象 | 生命周期规则：`string_view` 只能指向具名存储或字符串字面量；`span` 只在同表达式/同函数内使用 | 审阅 + ASan |
| R22 | 无 `virtual` 的基类析构（经基类指针删除） | 多态基类 `virtual ~T() = default;` | `-Wnon-virtual-dtor` |
| R23 | `long` / `long long` 表达**数据**（字节数、毫秒、计数、偏移） | `std::int32_t` / `std::int64_t` / `std::uint64_t` / `std::size_t`（按语义选宽度）；接 C 标准库 API（`ftell`/`fseek`/`sscanf`）时**必须**接它声明的类型，随即显式转换并 `// lint-allow: L17` 说明 | lint（L17） |

## 3. 必须使用的现代特性（正向规定）

### 3.1 类型与所有权
- **整数一律定宽**：数据用 `std::intN_t` / `std::uintN_t`，尺寸用 `std::size_t`，**禁止用 `long` / `long long` 承载数据**。
  `long` 在 LP64（Linux/macOS）是 64 位、LLP64（Windows）是 32 位——用它表达字节数/毫秒/计数，
  失败形态是**只在另一个平台上才暴露**的静默截断，本地开发（Windows + MinGW 恰好 32 位 long）测不出来。
  更隐蔽的一层：`std::int64_t` 在 LP64 下**就是** `long`、LLP64 下**就是** `long long`，
  于是 `std::format("{}", int64值)` 会因平台报不同的歧义错——用 `long long` "绕过"这个错，
  等于把平台差异固化进代码（`src/ext/video.cpp` 曾这么写过）。
  接 C 标准库时**不适用本禁令**：`std::ftell` 返回 `long`、`std::fseek` 第二个参数是 `long`、
  `std::sscanf` 的 `%lld` 只认 `long long`——这些地方要（也应当）接它声明的类型，
  随即显式转换到定宽类型，并用 `// lint-allow: L17 <原因>` 就地说明。格式化 64 位用 `SCNd64`/`PRIi64`。
- 值语义优先；所有权用 `std::unique_ptr`（唯一）/ `std::shared_ptr`（共享，且只在真正共享处用）。
- 多态接口：`class Backend { virtual ~Backend() = default; ... };` + `std::unique_ptr<Backend>`。
- 非拥有视图：`std::string_view`、`std::span<const T>`。

### 3.2 错误处理
```cpp
template <class T> using Result = std::expected<T, st::Error>;
inline constexpr Result<Unit> ok();          // 无值成功
```
- 禁止抛异常表达业务错误；错误必须经 `Result` 显式向上传播（`std::unexpected` / 自研 `st::Err` 宏化写法在 lint 白名单内）。
- 错误类型：`struct Error { ErrorCode code; std::string message; }`，`ErrorCode` 为 `enum class`。

### 3.3 常量与编译期
- `constexpr` / `consteval` / `constinit` 用于所有可编译期求值的量（颜色、布局常量、设计 token、查表）。
- `static_assert` 校验不变量（如 token 表单调性、结构尺寸）。

### 3.4 泛型
- 模板约束一律用 **concepts**（`template <std::integral T>`），禁止裸 `typename` + SFINAE `enable_if` 做约束。
- 算法优先 `std::ranges`（`std::ranges::sort` / `views::transform`）。

### 3.5 并发
- 线程一律 `std::jthread`（自动 join + `stop_token` 协作取消）。
- 互斥：`std::mutex` + `std::scoped_lock`/`lock_guard`（RAII）；禁手动 `lock()`/`unlock()`。
- 共享数据封装在自带锁的类型里（`class Counter { std::mutex m_; int v_; ... }`），不裸露共享变量。

**线程契约（主线程只渲染；`st/core/async.hpp` 是实现）**：

| 线程 | 允许 | 禁止 |
|---|---|---|
| 主（UI）线程 | layout / paint / 声明式重组 / 事件派发 / `post_ui` 回调 | 业务计算、阻塞 IO、长循环 |
| 工作线程 | 计算、IO、解析——任何不碰 UI 树的东西 | 写 `State`、碰元素、调组件接口 |

- 工作线程把结果交回 UI：**只能** `Tasks::post_ui(fn)`（下一帧有序执行）。
  直接从工作线程写 `State` 是数据竞争（重组单线程，正在遍历的树与并发写互斥不了）。
- 提交方式：长任务/IO 密集 → `run_async`（独立线程，可协作取消）；短任务/并行分解 → `submit`（共享池）。
  应用侧统一经 `Application::tasks()`；声明式 `resource` 由宿主注入同一池（`set_executor`）。
- 帧首泵顺序：`Tasks::pump()`（UI 回调落地）在 `render_frame` **之前**——回调写的状态本帧生效。

### 3.6 例外：数据表与 SIMD
- **数据表**（字体表、Unicode 表、图标路径数据、关键字表）允许 `inline constexpr std::array<T, N>`，禁止裸 C 数组，除非是 `std::bit_cast` 目标。
- **SIMD**：仅 `src/raster/simd_*.cpp` 与 `src/core/hash.cpp` 可含 intrinsic 与受控指针运算；文件顶部标注 `// SIMD 边界：本文件是 §2 禁令的受控例外（范围：<说明>）`，且所有访存取 `std::span` + 显式边界。

### 3.7 字符串与格式化
- 一律 `std::string`（拥有）/ `std::string_view`（视图）；禁止 `char*` 做字符串运算（系统 API 边界除外，单点封装）。
- 格式化一律 `std::format`。
- 路径用 `st::Path`（封装 `std::filesystem::path`，隔离平台差异）。

### 3.8 JSON

**JSON 一律走 `st/core/json.hpp` 的封装面**。底层是**本仓自研实现**（`json_value.hpp` +
`json_parse.hpp` + `json.cpp`），不再依赖 nlohmann/json —— 替换动因是旧库的**接口语义**
与本框架的错误契约冲突，且冲突方式是“编译不报错、运行期炸”（四条都有实测事故，见
`include/st/core/json_value.hpp` 文件头的对照表）：

| 旧库行为 | 实测后果 |
|---|---|
| `at()` 键缺失抛 `out_of_range` | 框架无通用异常边界 → `std::terminate`（鼠标事件修饰键缺席把整个应用干掉） |
| const `operator[]` 键缺失是 **UB** | 取可选字段时崩溃/读随机内存（控制通道回包构造失败） |
| 花括号造数组 | `Json x{Json::object()}` → `[{}]`，之后按对象用即抛 `type_error.305` |
| `get<T>()` 类型不符抛 `type_error` | 用例里未捕获异常带走整个测试进程（1268 条在第 800 条处消失） |

自研实现的四条**可测承诺**（`tests/ext_json_test.cpp` 逐条钉住）：

1. **零抛出**：除内存耗尽外没有任何成员会抛。缺键/越界/类型不符一律退化为空值——
   `const operator[]` 缺键返回共享 null 节点（**不是 UB**），`as_i64()` 对字符串返回 0。
   **因此 `at()` 根本不存在**（L12 也就不再需要针对 Json 的口径）。
2. **无歧义构造**：`Json{}` = null、`Json::object()` = `{}`、`Json::array()` = `[]`、
   `Json::object({{"k", v}})` / `Json::array({1,2})` = 当场造容器。**没有**接受花括号的
   隐式构造——`Json x{...}` 现在是**编译错误**（宁可编译期报错，也不要运行期得到 `[{}]`）。
3. **保序**：对象按插入顺序存储（`vector`），因为清单/lock 是给人读、被 git diff 的产物。
4. **数字保真**：整数/无符号/浮点分开存。`2^53+1`、雪花 ID、`uint64` 最大值逐位往返；
   `1.0` 不写成 `1`、`-0.0` 保持负零（“是浮点”本身是语义）。

| 场景 | 推荐（不会抛） | 禁用（旧库抛异常接口） |
|---|---|---|
| 解析 | `st::json_parse` / `json_parse_file`（`Result` + 行/列/字节定位） | —— |
| 写盘 | `st::json_write_file`、`json_dump`、成员 `node.dump(2)` | —— |
| 读键 | `json_get_string/i64/double/bool/string_array`、`json_child`、`json_path`、成员 `node.value("k", fallback)` | —— |
| 问键在不存 | 见下方三动词对照表 | `json_child(x,"k").is_null()`（**分不清缺失与 null**，见下坑 1） |
| 遍历对象 | `for (const auto& [k, v] : node.items())`；直接迭代时 `it.key()` / `it.value()` | —— |
| 构造 | `Json::object()` / `Json::object({{"..."}})` / `Json::array({...})` / `obj["k"] = v` / `push_back` | `Json x{...}`（编译错误） |
| 类型化取值 | `as_i64/as_u64/as_double/as_bool/as_string`、`get<T>()`（类型不符给默认值） | —— |

### 取子节点的三个动词（**名字不同是因为问题不同**）

这三个函数不是“同一个东西的三种写法”，选错会静默出错：

| 你想问的 | 用 | 缺失时 | 显式 `null` 时 |
|---|---|---|---|
| “这个键**写了没**？” | `json_has(x,"k")` | `false` | **`true`** |
| “同上，且我要拿到指针” | `json_find(x,"k")` | `nullptr` | 指针 |
| “**往下走一层**，缺了就当空值继续读” | `json_child(x,"k")` | null 节点 | null 节点 |

典型用法差异：

```cpp
// 导航：每一层都可能缺，但只想拿一个“可能是空”的值 → json_child
const Json& eye = st::json_child(st::json_child(root, "camera"), "eye");
const double x = st::json_get_double(eye, "x", 0.0);

// 分支：必须知道“到底写了没” → json_has / json_has_value
if (st::json_has(root, "detail")) { /* 作者写了这个键，即使是 null */ }
if (st::json_has_value(root, "detail")) { /* 写了且给了非 null 的值 */ }
```

> 为何不叫 `json_at`：它与 `json_find` 只差一个字母，而语义差一个数量级
> （全库 241 处 `find` 对 111 处 `at`，靠记忆区分不可接受）。旧名已彻底移除，无兼容别名——
> 留着旧名就会有人继续用，而两者的错用方式是**静默**的。

五条容易踩的坑（都有实际事故或审计依据）：

1. **「键不存在」与「键存在但值为 null」必须用 `json_find` 分辨**，这是本库最容易写错的一处。
   `json_child` 对两者都返回静态 null 节点（它返回引用，没别的选择），所以
   `json_child(x,"k").is_null()` **无法**回答“这个键到底有没有”。而工程里这两种含义完全不同：

   ```jsonc
   {"detail": null}   // 作者明确写了“没有详情”，这个键要保留
   {}                  // 作者没提，应该用默认值
   ```

   判据：`json_find(x,"k") == nullptr` 是缺失；`found != nullptr && found->is_null()` 是显式 null。
   契约钉在 `json_missing_key_is_distinguishable_from_explicit_null` 用例里。
2. **`find` 返回的是指针，不是迭代器**。旧写法 `it != node.end()` 现在是编译错误；
   改为 `const Json* found = node.find("k"); if (found != nullptr)`。这是本次替换中
   **改动最多的调用点形态**（约 20 处）。
3. **不要写 `Json x{Json::object()}`**。上一个版本的坑是“变成数组”，现在直接编不过——
   但这意味着从旧代码里搬过来的花括号写法需要改成 `Json::object(...)`。
4. **`get<T>()` 不再抛**。它现在是“类型不符给默认值”。如果你的逻辑依赖“类型错就该炸”，
   请显式判断 `is_number()` / `is_string()` 再取值。
5. **字符串读取是宽松的**（数字/布尔也能按文本读）。`json_get_string(x,"n","d")` 对
   `{"n":42}` 返回 `"42"` 而不是 `"d"`。这是为了容错配置里的 `version: 1.0` 这类写法，
   但**不是**无条件的——要严格类型就用 `as_string()`（非字符串返回空串）。
6. **`json_find` 的指针跨越写入就会失效**。对象/数组底层是 `std::vector`（保序的代价），
   所以插入新键、`push_back`（触发扩容时）、`erase` 都会让旧指针悬空；只读操作不影响。
   实测：插入 200 个键后，原 `find("a")` 的地址已变。纪律：**跨越任何写入时重新 `find` 一次**。

**新增头文件时必须自带 include**：旧库是个 2.5 万行的巨头，顺带提供了 `<cmath>`/`<memory>`/
`<span>` 等常用头——替换后这些**不再传递**。本次就因此暴露了三处漏 include
（`scene_describe.hpp` 缺 `<memory>`/`<cstdint>`、`script_bridge.hpp` 缺 `<memory>`、
`caiyun/schema.hpp` 缺 `<span>`、`ui_property_schema_test.cpp` 缺 `<cmath>`）。
自查：`py -3 tools/check_selfcontained.py`。

**第三方源码纪律**（`third_party/`）：

- 只准**原样引入**，不得就地修补——要改就升级版本（否则失去可追溯性）；
- 每个依赖在 `third_party/SOURCES.md` 登记版本/来源/许可/SHA-256/剔除清单，并可用 `sha256sum -c CHECKSUMS.sha256` 校验；
- 第三方翻译单元**不套本工程的告警集（`-w`）、不进 PCH、不做 sanitizer 插桩**——
  我们负责自家代码的质量，不负责上游的；混编不影响 ASan 对我们的检测能力（分配器是全局的）；
- C 源用 `-x c -std=gnu11` 编译（同一个编译器二进制，不引入第二套工具链），标志集与 C++ 分离；
- **上游大块头（SQLite）的编译期配置写在我们自己的头里**（`third_party/sqlite/st_sqlite3_config.h`），
  清单的 `c_flags` 以 `-include` 前置它——上游文件保持一字未改，
  「我们动了上游什么」因此是一份可读的 diff（见 `docs/sqlite_integration.md`）。

**脚本能力（QuickJS）的姿态**：默认关闭，须显式开启；不提供任何系统访问
（`quickjs-libc.c` 已剔除）；内存/栈/时长/转换深度四重配额在运行时层强制。

**数据库（SQLite）的姿态**：源码内置（amalgamation）；**公共头不外泄任何 `sqlite3_*` 符号**
（`include/st/ext/database.hpp` 只前置声明，实现文件是唯一包含 `sqlite3.h` 的翻译单元）；
一切失败经 `Result` 返回；错误码 → 框架错误分类的映射只有一处（`map_sqlite_code`）并由测试逐条断言；
**编译期开关集中在 `third_party/sqlite/st_sqlite3_config.h`**（经 `st.pkg` 的 `c_flags` 以 `-include` 前置）——
禁止就地修改上游三件套；**不提供运行时加载原生扩展**（`SQLITE_OMIT_LOAD_EXTENSION`），
与上述脚本层姿态一致：可执行代码入口必须显式设计。见 `docs/sqlite_integration.md`。

**脚本层（`ui::ScriptHost`）的编码约定**：

1. **不得逐属性跨语言边界**。JS 侧读写走快照 + 变更集（`$('#x').set()` 只入队，阶段末一次提交）；
   新增宿主桥函数时先问"这是一次记账还是 N 次往返"。
2. **组件操作必须走 `st/ui/core/actions.hpp`**（`element_snapshot`/`apply_properties`/`invoke_element`）——
   禁止在脚本层或协议层另写一份。三条路径语义必须一致（已因"三份实现"踩过两次）。
3. **新增组件必须实现属性面**（`get_property`/`set_property`/`property_names`）：
   `apply_properties` 声称支持的名字（`text`/`value`/`checked`/…）若组件没实现，表现是**静默无效**。
   这一条有实际教训：`Input` 长期缺属性面，协议 `set {value}` 一直无效。
4. **选择器未命中不抛异常，但必须可观测**（记日志）；
   否则拼错选择器（最常见的脚本错误）会表现为"改了没反应"。
5. 事件观察者通知一律**在元素自身处理之后**（顺序错了会让脚本写入被 C++ 处理器覆盖）。

**编译期资源嵌入（battery::embed）**：资源用真实文件编写（`assets/`），清单声明 `embed`；
不要为了"省事"把大段文本塞成 C++ 原始字符串——那正是 embed 要解决的问题。

### 3.9 交互元素：动作一律放在 `activate()`

**可激活元素（按钮、列表项、开关项……）的"动作"必须实现在 `virtual void activate()` 里**，
`on_event` 收到 `Click` 时调用 `activate()`，不要在 `on_event` 里直接写动作逻辑。

理由：`activate()` 是**所有激活路径的唯一汇聚点**——鼠标点击（`on_event`）、协议
`invoke(click)`（`Element::invoke_action`）、脚本 `ui_invoke` 全都走它。把逻辑写在 `on_event` 里
会导致"真实点击有效、`invoke(click)` 静默无效"（实测踩到：列表项点不动，而界面看起来一切正常）。
对"应用可被智能体驱动"来说这是致命的——自动化流程恰恰只能走 `invoke`。

配套约定：
- 元素若能被点击激活，就**必须**覆盖 `activate()`（`ListItem` 由此从"只在 on_event 里处理"改过来）。
- 容器类元素（如 `List`）若要"按新数据重建子项"，提供 `clear_*` + `add_*` 这类成对的接口；
  只能追加不能清空会让过滤/刷新无法实现（`List::clear_items` 由此而来）。
- 元素的自动生成 id 必须**稳定、唯一、无控制字符**：选择器、协议消费方、脚本层都依赖它
  （动态数据项的具体做法见 §3.10）。

### 3.10 元素身份：`id` 给名字，`key` 给身份

ID 是**外部引用元素的唯一凭据**（协议 `get`/`set`/`invoke`、选择器 `#id`、脚本 `$('#id')`）。
因此不准把"位置"当身份：

- 动态数据（列表、表格、标签页、树）里的一项，**必须**用 `set_key(业务身份)` 标出它是谁
  （任务 id、行主键、配置项名）；文案变了、位置变了，id 不变。
  自动 id 形如 `tasks/ListItem@task-42`；无 key 时才回退到 `Type[index]`。
- 刷新数据用容器的**按 key 同步**接口（如 `List::sync_items`），**不要**用 `clear_*` + 逐个 `add_*`
  重建：后者索引推倒重来，外部按 id 引用会错位、选中态静默丢失。
- 同一父节点下 `key` 不得重复（会告警）：撞车即自动 id 撞车，按 id 查找可能命中另一个元素。
- id 会进入选择器，而选择器在 `#`/`.`/`:`/`[`/空白 处切词；key 由框架转义成安全字符，
  但**不要**把 id 拼成依赖这些字符的样子。

### 3.11 自绘组件契约（坐标系、状态成员、焦点）

**坐标系**：`paint_content(context, canvas)` 拿到的是**视口绝对坐标系**的画布——
自绘必须从 `bounds_.x/y` 起算（`canvas.fill_rect({bounds_.x + …})`），不得按局部坐标画。
按局部坐标画会整块位移（实测：自绘树按局部坐标画 → 上移 70px 压住标题、标签画进顶栏）。
基线接口（`paint_box`/`paint_text`/子节点绘制）已按 `bounds_` 落位，只有自己的几何需手动偏移。

**状态成员**：组件**不得**声明与 `Element` 保护成员同名的成员（`style_` `bounds_` `id_` `key_`
`visible_` `enabled_` `focusable_` `hovered_` `pressed_` `focused_` `dirty_` …）——那是
**遮蔽**（shadowing），而编译器**不给任何警告**：焦点写基类、读遮蔽副本时，症状是
「功能静默失效但测试全绿」（`CodeEditor` 自带 `bool focused_{false}` → 光标永不绘制、
括号高亮失效；而直接调 `set_focused` 的组件级单测读写落在同一侧，全部通过）。
确有独立语义时**改名**并显式桥接（如行组件的显示标签叫 `label_`：基类 `key_` 是**稳定
逻辑身份**、参与自动 id，不是显示文案）。守规则：lint `L13`。

**语义标志**：`semantics_flags()` 覆写必须以 `SemanticsFlags flags = Element::semantics_flags();`
起手再覆写特有字段。以 `SemanticsFlags flags{}` 重建会丢掉基类的
visible/enabled/focused/hovered/pressed —— 焦点经 `UiRoot::set_focus` 设置时，
控制通道语义树与 `:focused` 选择器恒报 false。守规则：`L13`。

**焦点**：
- 文本编辑类（`Input`/`TextArea`/`CodeEditor`）构造函数就 `set_focusable(true)`：
  点击聚焦路径是 `hit_test → focusable() && set_focus`，而 `activate()`（Enter/Space）
  又要求先有焦点——默认 `false` 是个死循环：**点击永远聚焦不了编辑器**。
- 焦点一律经 `UiRoot::set_focus` 设置（只改元素自己的 `focused_` 标志会让后续
  `input.text`/`input.key` 无处可送）；它按 `focusable()` **严格裁决**：不可聚焦元素
  拒绝接受焦点并返回 `false`，调用方（控制通道/脚本）必须如实上报。
  `focusable()` 是「能否持有焦点」的契约，Tab 焦点环按它筛选；无条件赋值会产生
  「root 焦点指向它、键盘派发给它、Tab 环跳过它」的状态分裂。
  （例外：浮层不靠焦点拿键盘——`UiRoot` 把 KeyDown 先派给可见浮层，因此
  `SelectPanel`/`MenuPanel` 即使不可聚焦也能收键盘。）

## 4. 编译强制集（写进 `st.pkg`）

```text
-std=c++23 -fno-strict-aliasing
-Wall -Wextra -Werror -Wconversion -Wshadow -Wpedantic
-Wold-style-cast -Wnon-virtual-dtor -Wcast-align -Wnull-dereference
-Woverloaded-virtual -Wdouble-promotion -Wimplicit-fallthrough
-Wunused -Wuninitialized -Wsign-conversion -Wformat=2
```
**sanitizer 档**（`st test --san`）：追加 `-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1`。
**优化档例外（已登记）**：`dev`/`release`（优化 + 预编译头）追加 `-Wno-null-dereference`；`san` 档追加
`-Wno-null-dereference` 与 `-Wno-maybe-uninitialized`。原因：GCC 13 在「优化 + 系统头内联 + sanitizer」组合下会对
libstdc++ 内部代码（`vector::insert`、`<regex>` 的 `std::function` 控制块等）产生**误报**，与我们的代码质量无关；
真实缺陷由 `san` 档的 ASan/UBSan **运行期实测**兜住（发现 UB 即视为 bug，见 §7），且 `debug`（-O0）档这些警告仍全开。
每条例外都必须在此登记并写明理由（§9 变更流程）。
**发布档**：`-O2 -DNDEBUG`（禁 `-ffast-math`）。

## 5. 命名与文件

### 5.1 命令行参数的命名空间（框架 vs 业务）

两类参数共用一条命令行（`parse_options` 一次遍历同时识別），所以**归属必须能从名字直接看出**：

| 类别 | 前缀 | 例 | 谁登记 |
|---|---|---|---|
| 框架通用参数 | `--st-` | `--st-headless`、`--st-text-lcd`、`--st-control-port` | `parse_common_options`（框架） |
| 业务参数 | 裸 `--` | `--workspace`、`--scene`、`--dpi` | 应用自己的 `AppOption` 表 |

**硬约束**：

1. `--st-` 是框架保留前缀。应用登记以 `--st-` 开头的参数时，`validate_app_options`
   **直接报错**（不是警告）——撞名的症状是“应用自己的开关静默变成框架的”（或反之），
   那种缺陷从现象看不到命令行解析。回归：`cli_unified_validates_option_table`。
2. `--help` 输出分**两段**且标注标题（「框架通用参数」/「业务参数」），
   让“哪些是所有霜天应用都有的”不用靠猜。回归：`cli_usage_separates_app_options_from_common`。
3. 新增框架通用参数时，**三张表同时改**：`parse_common_options` 分支、
   `common_option_takes_value` 的 `kValueFlags`、`is_known_common_flag` 的 `kFlags`。
   漏登由 `cli_every_value_flag_is_declared` 拦住。
4. 渲染/调试类参数一律要有**命令行入口**（不只是 `ST_*` 环境变量）：同一台机器上残留的
   环境变量会静默盖掉命令行，而命令行是“复现实验”时唯一可写进脚本与报告的形式。
   优先级统一为 **命令行 > 环境变量 > 主题/内置默认**。

| 项 | 规范 | 例 |
|---|---|---|
| 命名空间 | `st`，分层子命名空间 | `st::json`、`st::raster`、`st::ui` |
| 类型/概念 | `PascalCase` / `PascalCase` | `Canvas`、`Framebuffer`、`FontFace` |
| 函数/变量 | `snake_case` | `fill_path`、`line_height` |
| 常量 | `snake_case`（`inline constexpr`） | `block_gap`、`radius_md` |
| 私有成员 | `name_`（尾部下划线） | `pixels_` |
| 宏 | **不存在**（`#pragma once` + 平台 `#if` 除外） | — |
| 框架通用命令行参数 | `--st-` 前缀（业务参数不得占用） | `--st-headless`、`--st-text-lcd` |
| 业务命令行参数 | 裸 `--` + 应用自己的名字 | `--workspace`、`--scene` |
| 头文件 | `include/st/<层>/<模块>.hpp`，**自包含 + `#pragma once`** | `include/st/raster/canvas.hpp` |
| 实现 | `src/<层>/<模块>.cpp`（与头同名） | `src/raster/canvas.cpp` |
| 测试 | `tests/<层>_<模块>_test.cpp`，入口 `int main()` 用自研 `st::test` | `tests/ext_json_test.cpp` |
| 枚举 | `enum class Name`，成员 `PascalCase` 或全小写蛇形（同一枚举内一致） | `enum class BlendMode { SrcOver }` |

### 5.1 “请求 → 查询 → 消费”三阶段的统一词形

同一件事的三个阶段**必须用同一套词形**（照着 `request_animation` 抄）：

| 阶段 | 词形 | 例 |
|---|---|---|
| 声明需求 | `request_xxx()` | `request_animation()` / `request_wake_at(t)` / `request_theme_refresh()` |
| 只读查询 | `xxx_requested()` / `xxx_at()` | `animation_requested()` / `wake_at()` / `theme_refresh_requested()` |
| 消费（清零） | `clear_xxx_request()` | `clear_animation_request()` / `clear_wake_request()` / `clear_theme_refresh_request()` |

⚠ **`take_` 只给“转移所有权”**（`take_content` / `take_changed_ids`）。只是消费一个标志/计数
不用 `take_`——那会让“搜 `take_` 找所有权移交”失效。

⚠ **`mark_` 只给“标脏”**（`mark_dirty` / `mark_layout_dirty`）。声明一个布尔**状态位**
（“这个值是谁写的”）用 `set_xxx_declared()`：`Style::backdrop_tint_declared`、
`PaintDeclarations::top_highlight_color_declared`。否则“搜 `mark_` 找全部标脏点”失效。

## 6. 头文件纪律

1. 每个头文件自包含（单独 include 即可编译），`#pragma once`。
   自查：`py -3 tools/check_selfcontained.py`（它连头文件一起查，见 §10.3 第 3 条）。
2. 头文件**不引入实现细节**：不 include 系统重量级头（`<windows.h>` 等）——用前向声明 + PIMPL，实现里才 include。
3. include 顺序：本模块头 → 霜天其他头（按层由下到上）→ 标准库（字母序）。
4. 公共 API 必须有 `///` 文档注释（一句话说明 + 前置条件/错误语义）；内部实现注释从简。
5. 所有公共结构体的字段顺序即内存布局约定（跨协议序列化用），变更需同步 `DESIGN.md`。
6. 每个 `.cpp`（翻译单元）**自包含**：用到哪个标准库头就 `#include` 哪个，**不得依赖** `st/pch.hpp`
   或其他头的传递包含。这不是洁癖——PCH 会把缺失暴露延迟到「首次自举」那一刻，理由与实测见 §10.3 第 3 条。

## 7. 测试纪律

- 每个模块随代码提交单测；**新代码无测试视为未完成**。
- **用例的耗时/成败若取决于环境而非代码，必须用 `ST_TEST_SLOW` 标出来**（默认不跑）：
  量帧耗时/吞吐阈值的性能门禁、需真编译真跑进程的集成用例。它们占测试壁钟近三分之一，
  且在共享机器上**两个方向都会失败**（机器慢→超阈值，机器快→余量超界）——
  实测同一个二进制相邻两轮分别是 `frame_cost_*` 与 `bench_*` 变红。
  把它们留在默认路径上，就是给每次迭代随机撒红灯（而结论几乎总是“环境”）。
  **组件功能与不变量用例不属于这里**（它们快且确定，必须留在默认路径）。
- 单测必须可在 `--san` 档（ASan + UBSan）零报错通过；发现 UB 即视为 bug（不是测试问题）。
- 测试不依赖网络/时钟漂移/外部文件（字体测试用系统字体路径探测，缺失则 skip 并打印原因）。
- 测试须可并行：不写共享临时文件（用 `mkdtemp` 等价封装 `st::fs::temp_dir()`）。

### 7.1 修缺陷时新写的回归测试：必须验证它真能抓住那个缺陷

**做法：把修复回退、看它变红，再恢复修复、看它变绿。**

不做这一步就会交付一个“恒绿的测试”——它看起像回归护栏，实际什么也拦不住。
这不是假设：修 `SplitView` 分隔线偏移时，第一版回归测试在**回退修复后依然是绿的**。

#### 7.1.1 观测必须落在**修复真正改变的东西**上（2026-11-23 新踩）

做主题重构时，我写了一版“声明活过多帧”的回归：`set top_highlight` 后读 `get`。
它 PASS——但把 `apply_declared_paint`（声明回放，被验证的核心机制）**整个删掉**，
它**依旧 PASS**。原因：`set` 本身就写进了 `Style`，而 `get` 读的就是 `Style`——
**观测路径绕过了被测机制**。

换判据的次序如下（都应记住）：

| 观测 | 是否能抓住“声明回放缺失” | 为何 |
|---|---|---|
| `get` 回读同一字段 | ❌ 假绿 | `set` 与 `get` 走同一份 `Style`，回放被绕过 |
| 连跑 N 帧再 `get` | ❌ 假绿 | 主题未重算，声明本来就不会被盖 |
| **切一次主题**后看**像素** | ✅ 真红 | 切主题会让 `apply_theme` 真的重算并抹掉声明 |

**结论：断言要挂在“修复前后行为真的不同”的那条路径上。** 对本次而言那一定是
“**主题变更** + **像素**”，而不是“多帧 + 属性回读”。
实测对照（`tools/verify_theme_runtime.py`）：删回放后，橙色高光像素从 **248 → 0**。

两个具体的假绿成因（已经踩过，写测试时先自查）：

- **夹具落在“退化点”上**：被测对象在原点/默认值/空集合时，差异与无差异等价
  （`bounds_.x == 0` 时“坐标多加了一次”与“没加”完全等价）。
  测几何/坐标类问题，夹具必须把对象推到**非退化**位置。
- **观测粒度粗于被测特征**：扫一条 1px 发丝线却用 2.0 的步长，会整条跳过，
  扫出空集反而“通过”（前置断言成了帮凶）。扫描步长必须**细于特征尺寸**。

另四条相邻经验：

- **判据别用“精确等于某个常量色”**：绘制往往在底色上做过 alpha 混合，
  落盘像素不等于主题色（实测 `theme.border = D3DCE9` 而实际像素是 `D6DFEB`）。
  用“与背景不同”或“落在预期区间”更稳。
- **像素级断言先聚簇再取值**：画面里可能还有别的非背景像素，
  直接拿“首个/末个命中”的均值当特征位置会被完全带偏（实测差了 278.9px）。
- **判据要选“与被测机制同构”的那个量**：判例——验证“按墨迹居中”时，
  用“墨迹中心 vs 盒中心”：它直接对应被测的那件事。
  而“字在不在盒里”这类弱判据，把居中改成行盒居中也是绿的。
- **断言不能先读可能不存在的字段**：旧库（nlohmann）的 `operator[] const` 缺键是 **UB
  （断言崩溃）**。曾经写“先读 `reply["error"]` 再查 `ok`”，于是回退实现后
  响应里没 `error` 字段，测试**直接崩**而不是优雅变红——逆向验证脚本判它失败，
  而真正的问题是断言写法不稳。顺序永远是：先 `ST_CHECK(!ok)`，再 `if (contains(...))`。
  现实现下 `operator[]` 缺键返回 null 节点（不再是 UB），但**这条纪律仍然成立**：
  断言未提供的字段→语义上就是在赌“没给也算对”，反而掩盖真问题。

### 7.2 涉及桩/替身的契约，桩必须复现被测的那一段行为

**被测的如果是“接线”（谁把值传给谁），而桩把两者的差异抹平了，那条测试就是死的。**

实测（2026-10-06，`capture` 的 `pixel_size`）：契约是“响应的尺寸必须来自**导出结果**，
不能拿请求参数算”。测试桩的 `capture_*` 直接把 `region` 的宽高回回去，
于是**请求值恒等于实际值**——把一个“从 `region` 自己算尺寸”的错误实现（就是原缺陷）
也会判绿。回退验证当场打脸：三条断言全过。

修法是让桩**像真实实现一样夹取**（帧 64×48，与帧缓冲求交），并补上关键用例：
“请求 30×30 落在右下角 ⇒ 实际只能拿到 14×8”。
于是“算的”与“拿的”在这个夹具下**必然不等**，契约才真的被钉住。

自查口诀：**回退修复后测试变红吗？** 不变红就说明夹具把差异抹平了，
而不是“这个缺陷不值得测”。

### 7.3 逆向验证：把“回退必须变红”脚本化

`tools/theme_reverse_verify.py`：逐条把关键改动**临时回退** → 跑对应用例 →
断言它变红 → 恢复。覆盖对象：主题令牌、主题文件（`--st-theme-file`/`ST_THEME_FILE`）、
悬浮态、文字垂直居中、卡片边框像素对齐、`capture` 区域与尺寸。
**条目数不写死在文档里**（会随改动漂移）——脚本每轮自报「N 条全部通过」。

同类的模块级脚本各自建一个（按**被守的机制**命名，不按改动批次）：
`tools/style_gradient_reverse_verify.py` 守 `Style::background_gradient`
的持有方式与两个写入口的语义边界。**这类脚本一律放 `tools/`**（与逆向验证/视觉验证
的其余脚本同处），不要新建 `qa/` 之类的临时目录——产物目录会被当成仓库目录。

**改这脚本时要注意两个自陷阱**（都踩过）：

- **回退文本必须能编译过**。曾经把回退写成“注释掉赋值”，
  于是变量变成 set-but-unused，`-Werror` 把编译打断，测试跑的是**上一份二进制**
  → 得到一条假绿。回退时保留引用（`(void)var;`）或改写成等价可编译形式。
- **恢复文件不能只 `copy2`/`move`**。本仓库的增量判定是 **`(mtime, size, 内容哈希)` 三元组**
  （`build.cpp` 的 `DepsEntry` / `deps_entry_matches`），而**哈希只在 mtime 与 size
  都与记录一致时才现算**（省开销的快路径）。`copy2` 会把备份时**原有的旧 mtime 一起搬回来**，
  恰好落进这个快路径的边界——旧 mtime 让它认为"不必算哈希"。
  正确做法：**删旧文件再写新内容**（拿到当前时间），见 §7.4。

### 7.4 改完源码后拿到的测试结论不可信时，先怀疑增量构建

本仓库的增量判定是 **`(mtime, size, content-hash)` 三元组**（`build.cpp` 的
`DepsEntry` / `deps_entry_matches`）：**前两项一致时才现算内容哈希**。
所以：**内容一改、哈希必变，正常改动不会被漏编**；会出问题的是**钻进了
那个快路径边界**的操作（保留旧 mtime + 等长改动）。

> ⚠ **不要把 `重编 0` 当成"没编"**。`重编 0 / 对象复用 M` 只说明
> "对象缓存里的 .o 已由这份内容编出"（2026-11-08 前叫“命中缓存”，措辞已改：
> 那个词没说是哪一层缓存，参见 §7.4 的三层表）。要证明新代码在产物里，用两个更直接的证据：
> `.meta` 第三列哈希 = 当前内容哈希；或产物二进制里能搜到本次新加的字符串。

### 构建输出的三层“缓存”（必须分清）

`st build` 的输出里有三件**完全不同**的事，历史上都曾被称为“缓存”，
导致过一次真实歧义：**改了 `.cpp` → 编译成功 → 链接因 exe 被占用而失败**，
而输出里仍写着“命中缓存 334”，看上去像“什么都没发生”。

| 名字（现输出） | 是什么 | 判据 | 失败/异常时的表现 |
|---|---|---|---|
| **对象复用**（`units_cached`） | 不重编 .o | 源内容哈希未变（与 mtime 无关） | 只有数字，不反映链接 |
| **链接跳过**（`linked` + `link_skip_reason`） | 不重跑链接器 | 产物比参与链接的全部输入新（指纹文件 `.link`） | 产物可能旧，但输出不说“失败”——故必须看理由 |
| 内容哈希缓存（内部） | 一次构建内不重复读同一文件的哈希 | 进程内 map（每次构建入口清空） | 不可见；`st watch` 不清会“保存了却不重编” |

现在的输出样式（两行分开，各自说自己的事）：

```
构建完成 [dev] · 编译段：单元 335（重编 0 / 对象复用 335）
  编译 56.00ms · 总 206.75ms · 链接已跳过 · 对象与链接标志均未变（无需重链）
```

```
构建完成 [dev] · 编译段：单元 335（重编 1 / 对象复用 334）
  编译 3.44s · 总 5.54s · 链接 1.94s
```

**读法**：第一行的三个数只描述**编译段**；**链接是否真的发生了**只看第二行
（重链了会给耗时，跳过了会给理由）。两者**可以独立**：常见情形是
“重编 1 + 链接跳过”（改了注释级改动，但链接指纹恰好未变）或
“重编 1 + 链接 1.9s”（真有对象变了）。

三类操作会制造"源码已是修复版、二进制还是回退版"的假象：

| 操作 | 为何踩坑 | 正确做法 |
|---|---|---|
| 逆向验证脚本 `copy2` 恢复 | 把旧 mtime 搬回来，落入"mtime 一致⇒不现算哈希"的快路径 | 删旧文件再写（`os.remove` + `open(...,'w')`） |
| `git checkout`/`git stash pop` 恢复 | 同上：写入时的 mtime 可能不新于 `.o` | 同上；或改完 `touch` 一下 |
| 手改后立即跑 `st test` | 判定本身没错，但**过滤跑单个用例**会因缓存命中而看着"没重编" | 看构建日志的"重编 N / 对象复用 M" |

**`st test --force` 只强制"跑测试"，不触发重编**——想强制重编要用
**`st build <target> --profile <档> --force`**。

判据：拿到可疑结论时，先读那一轮构建日志的 **`重编 N / 对象复用 M` 两个数**
（它们是现成的，不需要推测）；改 1 个文件却"重编 3"说明另有源在变。
**同时读第二行的链接段**——只看第一行会把“链接失败”读成“全都最新”。
**两项取证（.meta 哈希 / 产物搜新字符串）都否，才上 `--force`。**

> 这一条曾经让本会话连续误判三轮（包括一次把回退值当成修复值去判“修复无效”），
> 代价远高于多跑一次全量构建。

### 7.5 验证 UI 要读**组件自报的值**，不要信旁路探针

**屏幕上看来的是应用的值**，而**探针与应用可能是两个不同版本的二进制**——
尤其当被测逻辑写在**头文件的 inline 函数**里时（本仓实测：`line_block_offset`
探针报 `4.13`，应用报 `-0.03`——两者编自**不同的对象缓存条目**）。

据此做过的错误判断：拿探针的数去断言"应用已居中"，而屏上偏 6 px。

**规则**：

* 核验界面几何 → 读**组件属性面**自报的值
  （本仓 `CodeEditor` 的 `line_height` / `text_offset` / `caret_top` /
  `ink_height` / `baseline` 就是为此加的）；
* 探针只用于**建立/校验口径**，不用于回答"应用现在是什么状态"；
* 两者矛盾时先怀疑**二进制不同源**（清 `build/<档>` 全量重建再比），
  再怀疑实现。

**推论**：改动落在 header-only 的 inline 函数上时，验证必须走**真正用到它的目标**
（应用/组件），单独重建一个探针**不足以证明应用里生效了**。

### 7.6 合成输入不一定触发交互状态；下结论前先确认**前提状态成立**

实测（2026-10-07，菜单栏悬浮）：用控制通道的 `input.mouse` 移动鼠标后，
`menubar.hovered` 仍是 `false`——**悬浮根本没触发**，我却在一个静止画面上量到了
"断口"，还据此宣布"根因确认"。是**看截图发现菜单项没有高亮**才起疑的。

**做法**：

* 涉及 hover / 焦点 / 拖拽这类**状态相关**的交互，用**真实输入**
  （`desktop_mouse_move` / `desktop_mouse_click`），不用合成 `input.*`；
* **先读组件自报的状态**确认前提（`hovered` / `focused` / `open_index`…）再量结果，
  把"前提断言"当成测量的一部分；
* 量到的数与预期矛盾时，**先怀疑状态没到位**，再怀疑实现。

**推论**：这类用例写成回归时，也要在断言前**显式建立前提**
（如"先打开面板再测切换"），否则测的是另一条路径。

### 7.7 验证输入类契约要覆盖「同一份输入的不同**配对形态**」

实测（2026-10-08，终端一字符回显两次）：契约是"一次按键产生一个字符"，
而控制通道的 `input.key` **只发 `KeyDown`**、`input.text` **只发 `TextInput`**——
**单发各自都正常**，全套测试因此全绿；**只有真窗口**才会把两者**成对**送达
（Win32 一次按键 = `WM_KEYDOWN` + `WM_CHAR`，后端消息泵调了 `TranslateMessage`）。
实际缺陷恰在"两条都当文本源"：单发看不见，成对才双份。

**做法**：

* 测输入/事件契约时，先问"**真实来源会怎么组合**"，再用夹具构造那个**组合**
  （本例：同一次按键 `KeyDown(ch)` + `TextInput(ch)` 成对），而不是只测驱动现成的那几条单独形态；
* 驱动通道（控制通道/脚本）单发事件是**方便**，不是**真实**——它不发的事件
  不代表真窗口不发；把"驱动能发什么"当成覆盖面的边界，就会漏掉成对/成对次序的缺陷；
* 结论与用户现象矛盾而测试全绿时，**先查覆盖维度**（这里缺的是"配对"这个维度），
  而不是重跑一遍同样的测试。

**附带一条量尺教训**：真窗口实测时用"**字符回显了几个**"（屏幕文本）判断并不可靠——
PowerShell 的 PSReadLine 会画一段**只有显示、不是输入**的内联预测文本（底色淡、看着像多出的字符），
叠上中文 IME 组合窗，读数会很迷惑。改用**光标列位移**这类不受重绘影响的量。

### 7.7.1 真窗口实测：用 `tools/st_win_input.py`，别自己拼 PowerShell

真窗口输入必须用真按键验证，但**怎么发按键**本身有三条通道，选错就白跑：

| 通道 | 会派生 `WM_CHAR`？ | 修饰键状态？ | 需前台？ | 适用 |
|---|---|---|---|---|
| `PostMessage`（`post_key`） | ✅（应用自己 `TranslateMessage`） | ❌ 不更新 | ❌ | **无修饰**按键的首选 |
| `keybd_event`（`press_key`） | ✅ | ✅ 真实 | ✅ | **带修饰**的组合 |
| `SendInput` | ✅ | ✅ 真实 | ✅ | 同上（更现代的等价物） |

三个已踩过的坑（都封在 `tools/st_win_input.py` 里，直接用它）：

* **别为每个按键起一个 PowerShell 子进程**：PowerShell 启动会**抢走前台焦点**，
  按键就送不到目标窗口了——现象是"完全没反应"，极容易误判成应用没处理。
  用 `ctypes` 在**当前进程内**调 user32。
* **`PostMessage` 不更新按键状态**：`GetKeyState(VK_CONTROL)` 读不到，
  所以 `Ctrl+←` 这类组合用 `post_key` **永远不生效**（实测：只左移一格）。
  这类验证必须走 `press_key` + `ensure_foreground`（后台进程可能抢不到前台——
  **失败就如实报**，别无限重试）。
* **验"一次按键"时只需发一条 `WM_KEYDOWN`**：`TranslateMessage` 会派生出 `WM_CHAR`。
  再补一条 `WM_CHAR` 就变成"一次按键两条文本事件"——
  那正是被测缺陷的原形，把它写进夹具会造出一个**恒绿的测试**（2026-10-08 踩过）。
* **`PostMessage` 打不出需要 Shift 的字符**（大写字母、`:` `?` `"` `_` …）：
  `TranslateMessage` 读的是**全局按键状态**（`GetKeyState`），而 `PostMessage`
  不更新它——把 Shift 位写进 lparam 也没用（实测：`;` + Shift 位仍得 `;`）。
  这类输入只能用 `press_key`（**需抢到前台**；抢不到就如实报，别无限重试）。

### 7.7.3 测试被控应用时，先清掉“自己留下的前台程序”

实测（2026-10-08）：上一轮探针起了一个 TUI/编辑器**没退出**，之后所有读数都是错的——
`alt_screen` 卡在 true（占用者停在备用屏），而我把它当成了框架缺陷去查。

**做法**：每个场景开头先做一次“**回到基线**”动作（发 `Ctrl+C`、跑到提示符、
确认关键标志位如 `alt_screen=false`），再做实验；**场景之间不共享状态**。
若一个现象“怎么看都不对”，先问“上一轮是不是留了东西在跑”。

### 7.7.2 量尺选择：真窗口上别用"看到了什么"，用"变了多少"

同一轮里两种量都骗过我：

* **屏幕文本不可信**：PSReadLine 的**内联预测**（灰色幽灵文本）与 **IME 组合窗**
  都会被读成"多出来的字符"；终端光标列从 102→105 才是真相（`abc` 三个字符）。
* **要选"与被测机制同构"且不受重绘影响的量**：光标列位移、元素属性面
  （`get_property`）、像素哈希/差异（`capture_hash` / `visual_diff`）。
* **前提状态先确认再量**：先读组件自报值确认有焦点（`find :focused`）、
  再量结果——否则量到的是"根本没送进去"（见 §7.6）。
* **避开周期性现象：采样间隔不要与它成整数倍**。终端光标每秒闪烁（`blink = fmod(t, 1.0) < 0.5`），
  而 `capture.hash` 会把光标算进去。实测踩到：采样间隔恰好 **1.5s = 1.5 个周期**，
  两次采样**总是同相**——“两次哈希相同”因此被读成了“画面稳定”，
  实际上是被**混叠**骗了。要么把间隔取成周期的一半，要么（更好）
  **换一个与该周期无关的量**：本例改用组件自报的 `scroll`（`偏移:总行数`），
  直接就是被测的那个数。


### 7.8 判据自己也会错：先把"什么算合格"在一个已知样本上验一遍

同一轮（2026-10-08，终端色板）中，**两处错都在判据而不是在被测代码**：

- **色相判据写得过严**：为了防“红变蓝”，我把品红写成“红与蓝都占主通道”。
  而合法的品红就是 **R≈B**（`#861f9b` 蓝略高、`#ce63ce` 红蓝相等）——
  正确的判据是“**绿最低**”（青则是“红最低”）。第一版把**合法值判成了不合格**。
- **对比度断言把库函数又写了一遍**：自己实现 `contrast_ratio`，与 `st::math` 里那一个
  同名冲突才被发现——框架**已经有** `relative_luminance` / `contrast_ratio`（WCAG 2.1）。
  两条同义实现必然漂移，而主题自检与测试**必须走同一份**。

**做法**：写断言前先拿**已知合格**与**已知不合格**两个样本各跑一次——
若合格样本被判失败，那是判据错了，**不是被测对象错了**（别去调被测对象迎合判据）。

## 8. lint 规则（`st lint`，自研实现）

扫描 `src/`、`include/`、`tests/`、`apps/`、`tools/` 的 `.hpp/.cpp`，按行正则匹配，命中即失败（行内 `// lint-allow: <rule-id> 原因` 可豁免，必须写原因）：

| 规则 | 模式 | 豁免 |
|---|---|---|
| L1 | `\bnew\s`、`\bdelete\s`、`\bmalloc\s*\(`、`\bfree\s*\(` | 注释内 |
| L2 | C 风格转换：仅在「行首/空白/`=(,;{!&|?:` 之后」出现 `(类型)` 才算（模板实参与调用实参不误报） | 无 |
| L3 | `#define\s+\w+\s*\(` （函数式宏） | `#define` 在 `#if` 内且非函数式 |
| L4 | `\bgoto\b`、`setjmp`、`longjmp` | 无 |
| L5 | `\bthrow\b` | 测试内的断言宏实现 |
| L6 | `reinterpret_cast` | `platform_*.cpp`、`simd_*.cpp` |
| L7 | `\bprintf\s*\(`、`\bsprintf\s*\(` | 无（CLI/示例改用 `st::print`，见 §9） |
| L8 | 可变全局：**作用域感知**——① 全局作用域（花括号标签栈只由 namespace 组成，含匿名/嵌套）里的可变声明；② 非 const 的函数内局部 `static`（同为进程生存期共享状态）。类成员不判；含 `const`/`constexpr`/`consteval` 不判（单行正则无法区分局部变量，故该规则由专用检查实现） | ① 行内 `// lint-allow: L8 原因`；② **前置作用域豁免**：`// lint-allow: L8` 写在命名空间开括号前，往后 50 行内生效（整块登记一次，`log.cpp`/`test_runner.cpp` 的既有惯例） |
| L9 | `\.detach\s*\(`、`\.lock\s*\(`（裸互斥） | 无 |
| L10 | 单参构造缺 `explicit`（提示级，不导致失败） | `// lint-allow: L10 原因` |
| L11 | `\bstd::endl\b` | 无 |
| L12 | `\.at\s*\(`（容器键/下标缺失即抛异常，而本框架无通用异常边界） | 无（Json 用 `json_child`/`json_find`——自研 `Json` 已无 `at()`；容器用 `find`） |
| L13 | 组件**遮蔽** `Element` 保护成员（`focused_`/`key_`…）；`semantics_flags` 覆写以 `SemanticsFlags flags{}` 起手 | 无（专用检查：需判断「当前类是否继承 `Element`」与「是否在覆写体内」，单行正则表达不了；同类先例 L8） |
| L14 | `#include <windows.h>`/`<unistd.h>`/`<dlfcn.h>`/`<shellapi.h>`/`<winsock2.h>`/`<arpa/inet.h>`/`<netinet/in.h>`/`<sys/socket.h>`/`<poll.h>`/`<fcntl.h>`，以及直接用 `dlopen`/`dlsym`（§10 第 1 条：平台差异只能出现在 `platform_*`） | `platform_*.cpp`（单点封装）；`shell/backend.cpp`（需 `dlopen` 做**运行时后端探测**本身）；清单 `lint.exempt.L14` 登记的 `core/entry.cpp`（见下表） |
| L15 | raw string 无定界符（`R"(`）——内容里的 `)"` 会提前终结（提示级） | 无（改用 `R"x(…)x"`；本仓实测踩过两次） |
| L16 | **层方向**：文件在 `src/core/`、`include/st/core/` 下且 `#include "st/ui/…"`（core 不得依赖 ui——BACKLOG P1 根因①的防护栏；`check_layer_includes` 专用检查，方向判定需文件路径，单行正则表达不了） | 无（core→ui 没有合法形态；将来若真需要，走清单豁免并在此登记） |
| L17 | **禁止 `long` / `long long` 表达数据**（`-Werror` 的 `-Wconversion` 抓不到它——`long` 本身就是合法类型，错在**宽度随平台变**）。排除 `long double`、注释与字符串 | ①	extbf{平台 ABI 边界}：`platform_*` 文件按定义就是对系统类型的如实声明（X11 的 `XEvent` 布局、OpenSSL 函数指针签名、Win32 `LONG`、`FIONBIO` 宏），换了反而错——按文件名豁免；② C 标准库调用点（`ftell`/`fseek`/`sscanf`）用行内 `// lint-allow: L17` 就地说明 |
| L18 | **禁止绕过日志通道的裸打印**（`printf`/`puts`/`fprintf`/`std::cout`/`std::cerr`）——直接写 stdout/stderr，不经 `st::print`（终端+镜像落盘）也不经 `ST_LOG_*`（分级/过滤/订阅）。合法通道：`st::print`/`st::eprint`（镜像落盘）、`ST_LOG_*`（日志系统） | 打印实现方（`print.cpp`/`console_log.cpp`/`log_file.cpp`/`platform_crash.cpp`/`platform_*`）与独立工具区（`tools/**`、`tests/**`、`apps/**`——输出各有镜像/分片/捕获通道，迁移到 `ST_LOG` 是增量过程，存量先登记豁免） |
| L19 | **组件不得自定义与样式系统同名的属性面**——`include/st/ui/components/` 下出现 `enum class Variant/Elevation/RadiusMode/ControlSize/Density` 即失败。合法写法：`using Variant = st::ui::Variant;` | **无**。这条规则没有“合法例外”：两份同名词表共存时的行为不可能正确（相期按钮蓝底事故的根因层，见 DESIGN §4.2.20.2）。真需要扩展词表 → 改 `styling.hpp`、走一处 |
| L20 | **文件过大信号（提示级）**：实现文件 >1500 行 / 头文件 >600 行时在文件第 1 行报一次（附真实行数与量成本命令）。**它不阻断构建、也不承诺「拆了就快」**——成本模型见 §11 | 存量文件首 5 行写 `// lint-allow: L20 <原因>` 即登记。绝大多数情况下**不需要豁免**：提示级本来就不导致失败 |
| L21 | **标准库头必须自给**：用了 `std::format`/`std::optional`/`std::variant`/`std::expected`/`std::print`/`std::bit_cast`/`std::from_chars`/`std::regex`/`std::mt19937`/`std::ostringstream`/`std::bitset`/`std::filesystem` 却没 `#include` 对应头即失败（专用检查：判据跨行——既要"用了符号"又要"include 列表里没有"，单行正则只看得到一边）。**只收"符号唯一归属"的头**：`<vector>`/`<string>`/`<cstdint>`/`<utility>` 这些的符号由大量其他头间接提供，收进来会刷出上千条假警报（第一版实测 1047 文件 / 2656 处，几乎全误报），而假警报会让规则两天后被整体关掉 | 无。缺了必然编不过，没有"合法例外" |
| L22 | **头文件只放协议**（提示级，2026-12-04 新增）。两条判据：① 头里的**浮点参数常量**（`inline static constexpr float kLanePitch = 24.0F`）——它们是“调一下看观感”的实现参数，不是协议，应下沉到对应 `.cpp` 的匿名命名空间；② 头文件**缺 include guard**——重复包含会重复解析整份头。**为何值得成规则（实测）**：改 `theme.hpp`/`element.hpp`/`table.hpp` **一行**就从 8.28s 涨到 **32s**（gallery 重编 8 个单元）；而同一参数在 `.cpp` 里改是 **0 重编 / 8.22s**。**刻意不报**：`public:` 段的常量（协议面，调用方要读默认值/上限）、整型常量（容量上限/哨兵多为跨模块契约）、`kPi` 类数学常量、模板/`consteval`/`inline` 函数（必须在头里）、`third_party/` 与构建产物目录（第三方源码内部会 include 自己，加 guard 反而编不过） | 行内 `// lint-allow: L22 <原因>`（可在文件前 5 行或违规行）。**优先真下沉**，只在“挪不出去”（如 `mutable` 成员的类内默认值来源）时豁免 |
| L23 | **帧路径函数里不得同步阻塞**（子进程 / 大文件 / 睡眠）。判据（刻意收窄）：只看 `apps/` 与 `src/ui/` 的 `.cpp`；只看**帧路径函数名**（`pump*` / `ensure_*` / `refresh_*` / `tick` / `paint*` / `layout*` / `show_*` / `update_*` / `build_*`）；只看阻塞原语（`std::this_thread::sleep_for/until`、`process::run`、`fs::read_text` / `fs::list_dir` / `fs::walk`、`st::git::read_*`、`read_log_page` / `read_blame` / `read_snapshot` / `read_file_history` / `read_commit_summaries` / `read_content_at`）。**后台 lambda 体不算**（`run_async`/`submit` 回调本来就在工作线程上）。**为何值得成规则**（2026-12-20 实测）：同一个毛病在本仓反复出现，而且每次都是靠用户报“卡”才被发现——gallery 字形预热在主线程跑了 40+ 秒（点击 17~36ms 而帧本身只 5~6ms）、gbcode 帧首泵同步跑 `git status`（513ms/次）与 `git log`（3300ms）。文档写了“不要在主线程阻塞”不够——没人执行 | 行内 `// lint-allow: L23 <原因>`（必须与违规**同一行**）；清单 `lint.exempt.L23`。目前只有 gbcode 的“无调度器退路”（`layout_tasks_ == nullptr` 时跑，单测/嵌入式无 Tasks 可用）逐处登记 |

**扫描语义（重要）**：匹配前先做两层净化——① **注释**不参与任何规则；② **字符串字面量内容**不参与任何规则
（关键字表、规则表自身的正则字符串都不是代码，否则 linter 会对着自己的关键词表报几十条"违规"）。
只涉及**代码文本**。

**净化实现（`lex_line`，2026-11-06 重写）**：两层净化由**同一次词法扫描**产出两个视图
（`uncommented` 保留字符串内容、`code` 剔除之），不再分两道各自维护状态。

- **裸字符串的定界符必须记住**：`R"JS( … )JS"` 的终结符是 `)JS"`，不是 `)"`。
  旧实现只记 `bool in_raw_string`、终结判据写死 `)"`，于是内容里第一处 `)"`
  就提前终结——实测把 `src/raster/three_runtime.cpp` 的 381–709 行整段当成字符串
  **漏扫**（那一段一条规则都没检查过），并让 728–806 行的花括号栈错位，
  报出 9 条假的 L8（全是函数内局部变量）。**扫描器自己的词法错看起来像代码违规**，
  这是最坏的一类失效：它让人去修本来没问题的代码。
- **裸串内容里的 `//` 不是行注释**：分两道做时第一道会把那样的行截断，
  终结符若写在 `//` 之后便永不可见，状态机卡在字符串里到文件末尾。
- 回归用例在 `tests/pkg_lint_lex_test.cpp`（含"退回旧口径必然变红"的逆向验证记录）。

**豁免计数口径**：`LintReport::suppressed` 是**合计**（行内 + 清单），
`suppressed_by_manifest` 只数清单。两者必须在**同一处**累加（`manifest_exempt`），
否则汇总行的 `suppressed - suppressed_by_manifest` 会在无符号数上下溢——
实测报出过「行内 18446744073709550046」，读起来像内存损坏，实际只是少加了一个计数器。

**文件级豁免登记（§9 变更流程要求）**：
| 规则 | 豁免对象 | 理由 | 通道 |
|---|---|---|---|
| L6 | `platform_*.cpp`、`simd*.cpp/.hpp` | 系统 API 与 SIMD intrinsics 的位级重解释只能在这里发生（单点封装） | 内置 |
| L3 | `include/st/test/test.hpp` | 断言宏需要在调用点取得文件/行号与表达式原文，是函数式宏唯一被认可的用途 | 内置 |
| L3 | `include/st/core/entry.hpp`（`ST_MAIN`）| 需在调用点生成 `main` 并正规化 `argv` 编码（Windows 的 `argv` 是 ANSI）。宏而非函数是语言限制：`main` 的签名与返回语义只能在调用点展开 | 内置 |
| L3 | `include/st/core/log.hpp`（`ST_LOG_*`）| 日志开关需在**调用点把参数一起丢掉**：空函数模板里参数仍被求值，字符串字面量照样编进产物（实测裁不掉体积）。与 `test.hpp` 断言宏同一类——只能在调用点展开 | 内置 |
| L10 | 逐行 `// lint-allow: L10 …` | `Result`/`Value` 的隐式值构造是刻意设计（与 `std::expected` 一致） | 行内 |
| L8 | `src/core/log.cpp`（日志级别/sink/listener）、`src/test/test_runner.cpp`（测试注册表） | 二者是**进程级基础设施**：日志 sink 与测试注册表按设计全局唯一，注入 Context 无处可注（调用方是整个进程）。已在命名空间开括号前用前置作用域豁免整块登记 | 行内（前置） |
| L8 | `src/core/console_log.cpp` 的 `state` | 控制台镜像的文件句柄与计数：`st::print` 是**全局输出出口**，调用方是整个进程的每一处 print，同样无 Context 可注 | 行内（前置） |
| L8 | `tools/stpm/cli_log.cpp` 的 `g_path` / `g_start_ns` | CLI 运行日志的路径与起点：要被**分发层**（`run_app` 的收尾）与**写入方**（`begin`）共享，而它们属于整个 CLI 进程而非某个业务对象（与上面 `st::log` 的 sink 同一类） | 行内（前置） |
| L8 | `src/raster/platform_d3d11.cpp` 的 `g_live_canvases` | 进程级诊断计数器（跨设备/跨线程的 GPU 画布存活数），已用 `atomic` | 行内 |
| L8 | `src/ui/dsl/dsl.cpp` 的 `active_composers` | State 写在重组之外时靠它定位订阅者，**必须跨 Composer 实例可见**；已加锁并快照遍历（见 A2 修复） | 行内 |
| L8 | `src/ui/components/editor/code_editor.cpp` 的 `editor_clipboard` | 进程级剪贴板是**刻意的跨实例共享语义**（同一应用内复制到另一处粘贴）；访问点已收敛到单一函数 | 行内 |
| L8 | `src/ui/graphics/icon.cpp` 的 `svg_registry` | 图标 sprite 表按设计全局唯一（启动时装载一次，所有 `IconView` 共享），只持有不可变源文本与位图缓存 | 行内 |
| L8 | `tests/ui_dsl_test.cpp` 的用例级计数器 | 需被 lambda 捕获并跨重组共享；作用域限于单个用例（不跨用例泄漏） | 行内（前置） |
| L14 | `src/core/entry.cpp` | `ST_MAIN` 需在调用点正规化 Windows 的 ANSI `argv`（`<windows.h>`/`<shellapi.h>`）+ POSIX 侧 `<unistd.h>`。这是**进程入口**的职责，不属于任何 `platform_*` 横切层 | **清单**（`st.pkg` 的 `lint.exempt.L14`） |
| L3 | `src/net/platform_tls_openssl.cpp`（`ST_SYM`） | dlopen 符号还原样板：11 个 `ST_SYM` 展开是同一形参表，函数化反而藏错。行内豁免在此**结构上放不下**：`#define` 首行必须以 `\` 结尾（尾随注释在 Linux g++ 判 stray `'\'` 拒编），而 `has_allow_comment` 只认同一行 | **清单**（`st.pkg` 的 `lint.exempt.L3`） |
| L3 | `tests/shard_parity_test.cpp`（`ST_SHARDPROBE_CASE`） | 哨兵生成 X 宏：12 个哨兵展开是同一段注册体，函数化反而藏错（且落片断言依赖哨兵按数值序注册，手写 12 段更容易插错位置）。行内豁免同样结构上放不下（多行宏首行以 `\` 结尾） | **清单**（`st.pkg` 的 `lint.exempt.L3`） |
| L14 | `src/shell/backend.cpp` | 需 `dlopen` 做**运行时后端探测**——而这正是 §10 第 1 条「平台后端一律运行时探测（不产生链接期依赖）」的实现处：探测本身就是平台差异的唯一判定点 | 内置 |
| L14 | `apps/st_desktop/main.cpp` | **系统任务栏守卫**（`--taskbar-guard <父pid>`）：要探父进程是否还活着（`OpenProcess`/`GetExitCodeProcess`）并操作 explorer 的 `Shell_TrayWnd`——那是“看另一个进程/另一个进程的窗口”，没有平台中立封装能表达。背景：桌面壳隐藏任务栏后，强杀/崩溃会绕过所有 C++ 收尾，实测会让用户**永久失去任务栏**（`tools/desktop_taskbar_kill_probe.py`）。 | **清单**（`st.pkg` 的 `lint.exempt.L14`） |
| L6 | `src/raster/*simd*`（NEON/SIMD 内核） | SIMD intrinsics 的位级重解释只能在单点封装里发生（与 L6 的 `platform_*` 同一纪律） | 内置 |
| L18 | `tools/**`、`tests/**`、`apps/**` | 存量输出已各有落盘通道：`tools/**`（stpm 的 `st::print`/`fprintf` 走 `cli_log` 镜像落盘 `st` 命令日志；探针/参考工具是独立实体不进框架库）、`tests/**`（测试输出进分片日志）、`apps/**`（应用入口错误经宿主 stderr 捕获）。迁移到 `ST_LOG` 是增量过程，新增代码应走 `st::print`/`ST_LOG_*` | **清单**（`st.pkg` 的 `lint.exempt.L18`） |
| L18 | `print.cpp`/`console_log.cpp`/`log_file.cpp`/`platform_crash.cpp`/`platform_*` | 打印**实现方**：`print`/`console_log` 是 `st::print` 的底层、`log_file` 是 `st::log` 的落盘实现、`platform_crash` 的崩溃栈必须在日志系统不可用时仍能输出（信号处理器里不能依赖分配/锁） | 内置 |
| L6 / L8 / L12 / L17 | `tools/window_shadow_*_probe.cpp`、`tools/present_layered_cost_probe.cpp`（窗口层探针，2026-11-01） | 它们量的是 **OS 窗口**而不是画布：要直调 Win32（`reinterpret_cast<HDC/LPARAM>` 不可避免 —— L6）；**L8 走行内单点豁免**（窗口过程无参数可传，只能靠进程级状态拿「当前这一组实验参数」，共 4 处）；**L12/L17 走清单**——L12 是**文本级误报**（探针自有的像素取值器叫 `Shot::at(x,y)`，接收者不是容器），L17 是接 Win32 `HRESULT`/`DWORD`/`long` 的 ABI 边界 | **清单**（`st.pkg` 的 `lint.exempt.L12/L17`）+ 行内（L8） |
| L1 | `src/python/mphal_port.cpp` 的 `mp_hal_alloc` / `mp_hal_free` | 这两个函数**就是**分配器的实现——MicroPython 定的 C ABI（返回裸 `void*`、不接受 RAII 类型）。L1 要防的是"随手 new/delete 泄漏"，而这里是它的反面：唯一一处**应当**直接调 `malloc`/`free` 的地方 | 行内 |
| L8 | `src/python/runtime.cpp` 的 `g_owner` | MicroPython 解释器状态（`mp_state_ctx`）是**进程级**的：同一时刻只能有一个活着的解释器。持有者标记必须被每个线程的 `Runtime` 实例看见——被约束的对象本身就活在进程里，无 Context 可注 | 行内（前置） |
| L8 | `tests/raster_scene3d_script_test.cpp` 的 `g_last_backend`、`tools/*_probe.cpp` 的 `failures` | 用例级探针量与计数器：作用域限于单个翻译单元（不跨用例泄漏），与 `tests/ui_dsl_test.cpp` 的用例级计数器同一类；探针本身是**一次性量尺**、不进任何 target 产物 | 行内 |
| L12 | `src/geom/pick.cpp` 的 `Ray::at` | **文本级误报**：接收者不是容器（`Ray::at(t)` 取射线上一点）。收窄判据需要类型信息，而本规则是行文本级的——同一形态的 `Shot::at(x,y)` 已按清单豁免（见上一行） | 行内 |

> 两条豁免通道都**各自计数**（`st lint` 汇总行报出「行内 N / 清单 M」），不允许静默。
>
> 附带一条：`thread_local` **不在** L8 判据内——它是“每线程一份”，正是**避免**共享可变状态的手段，
> 不应被惩罚（`dsl.cpp` 的 `tls_composer` 即正确用例）。

> L12 只收 `.at(` 而不收 `.value()`：`value()` 是自有组件的常见 getter 名（`Slider::value()` 等），
> 文本级规则无法区分接收者类型，收进来会天天误报。
> **JSON 替换后**：`st::Json` 上已不存在会抛的 `at()`/`value()` 语义（前者没有，后者缺键给默认值），
> L12 对 Json 的约束从“防崩溃”降为“风格一致”；但容器（`std::vector`/`std::map`）的 `.at()`
> 仍会抛，**这条规则继续有效且不应当放宽**。

`st lint --explain <rule>` 打印规则详情。lint **确实**检查**禁用 include**（L14：系统头只能出现在 `platform_*` 与已登记豁免里）——
这条自 2026-10 起由规则实现（此前仅是本节的纸面断言，见 `docs/BACKLOG.md`）。

> L8 的判据在 2026-10 收紧过一次（旧实现只判花括号深度 0，而本工程几乎每个文件的辅助全局都在
> **匿名命名空间**里，于是全部漏网——包括 `src/ui/dsl/dsl.cpp` 那个无锁遍历的 `active_composers`）。
> 收紧后同一次扫描从“0 违反”变成 6 条真问题，均已登记豁免或修复；这印证了“写着已检查、实际没检查”
> 比“不检查”更危险。

**控制台输出统一走 `st::print`（`st/core/print.hpp`）**：`std::format` 语法且**编译期校验**格式串与实参类型，
从根本上消掉 printf 的格式串缺陷（L7 因此可以全局禁止而不留后门）。

## 9. 变更流程

1. 任何新增的「例外」（如新的 SIMD 重路径）必须先在本文档登记。
2. 新增公共 API → 同步 `DESIGN.md`。
3. 改动协议/清单格式/设计 token → 先改文档再改代码，并升版本号。

### 9.0 迭代循环上的卡点（都会伪装成“代码有问题”）

**① 应用还在跑 ⇒ 链接失败 `permission denied`。**
Windows 上可执行文件被运行中的进程锁住，`st build` 重链接时会报：
`ld.lld: error: failed to write output '…gbcode.exe': permission denied`。
这**不是代码错**——先 `shuangtian_run(action=stop)` 或 `Stop-Process` 再编。
（实测本会话因此多跑了两轮；改了源码后构建报链接失败，第一反应应是查进程而不是改代码。）

**② 启动后用 `--st-headless` 才是控制通道的常规形态。**
需要真窗口时**不要**用起动工具的无头默认值：直拉二进制（不带 `--st-headless`）
——它自己后端探测、自动落到 `win32`；控制文件里 `backend=win32 / headless=false` 就是判据。
两个形态**控制通道一样可用**，差别只在有没有真实窗口可接真按键。

**③ 不要并行跑两个构建。** 构建会写 `build/<档>/obj/*.o.tmp` 再 rename，
两个构建并行时后者会以 `io: rename ... Resource device` 失败（实测踩到：把一整轮
逆向验证的结果搞乱，出现"恢复后仍红"这种自相矛盾的读数）。
跑逆向验证类脚本前，先确认没有别的构建在跑（它内部会连续 build + test）。

**④ 同域并行 worker 的构建隔离（硬约束）。** ③ 是纪律，④ 是它的**可执行形态**：
同一棵工作树只能有一个构建在跑；要并行干活，就得**各用一份构建目录**。

为什么不能靠“小心一点”：踩法有四层，**中间两层完全静默**——

| 层 | 机制（代码事实） | 症状 |
|---|---|---|
| ① 抢 `.tmp` | 临时名是 `unit->object + ".tmp"`（`src/pkg/build.cpp:1123-1124`）——**固定名、不含 PID**，两个进程抢同一个 `.tmp` | 其中一个 `rename` 失败（`src/pkg/build.cpp:1180`、`1185`，见判据 3 的两种 errno 文案） |
| ② 混代产物（静默） | 同一 `build/<档>/obj` 里两个进程各写各的 `.o`，谁后 rename 谁留 | 一次“构建成功”的产物目录里**同时含有两个源码状态的单元**；链接照样成功、零告警。实测（两进程各建 6 个同名单元）：最终 6 个 `.o` 归属 **1 / 5** 分裂 |
| ③ PCH 与链接产物直接覆写（静默） | `ensure_pch` 把 `-o <gch>` 直接写目标（`src/pkg/build.cpp:573-574`）；链接同样 `-o <bin/…>` 直写（`1406-1407`）。**都不过 `.tmp`** | 并发时读侧拿到半截 `.gch`（本仓实测 `build/dev/pch/prefix.hpp.gch` **122 MB**）——把 gch 截到 30% 后 GCC 报 `fatal error: cannot read PCH file: 没有那个文件或目录`（**文案说“不存在”，实际文件在**，极易误判成路径问题）；半截 `.o` 到链接期报 `ld: … file too short` |
| ④ 写坏共享缓存（静默，且跨构建存活） | 对象缓存 store/restore 走 `fs::copy_file`（`src/pkg/build.cpp:347-348` 读侧、`378-379` 写侧，**overwrite 而非原子 rename**），缓存键含源绝对路径（`src/pkg/build.cpp:1013`） | 读侧取到半截 `unit.o`。实测（store 覆写 4 MB 对象 × 60 轮，restore 并发读 3000 次）：**889 次读到截断（≈30%）**。坏条目随后**跨构建存活**，之后每次都“从缓存恢复”出半截对象 ⇒ “改回去了仍然红”这类自相矛盾的读数 |

**正确姿势（二选一，没有第三种）**：

1. **并行改动 ⇒ 独立工作树 + 各自的 build 目录**：
   `git worktree add <本树之外的路径> <基准提交>`，在该树里编。
   工作树**不要建在 `/tmp` 下**（会让控制通道白名单的负向用例成片假红，见 `docs/PITFALLS.md`「场景 2」）。
   代价要认：每份工作树各有一套 `build/<档>`（实测单份 dev 档 **625 MB**：obj 266 MB + pch 117 MB + bin 242 MB）；
   而共享对象缓存里**同一份框架源会按源路径各存一份**（实测缓存 1865 MB / 1903 条目，同一相对路径在主树与工作树各占一条）。
2. **非用同一棵树不可 ⇒ 串行化**，并且**把锁加在外部**（今天就能用，不需要改 `st`）：
   `mkdir -p build && flock build/.st-build.lock -c './build/bin/st test'`
   （`flock` 来自 util-linux；Windows 无同名命令，得用 `LockFileEx` 或干脆走第 1 条）。
   逆向验证类脚本自身会连续 build + test，它的**整段**都要落在同一把锁里，不能只锁第一轮。
   同时的纪律：**持有锁的那段时间不要 `st clean`**——它会把锁文件本身删掉（锁跟着 inode 走，删了就失去互斥）。

**判据（每条都可一条命令核对，不要凭感觉）**：

1. **有并行者吗**（跑构建前先做这一条）：
   `pgrep -af 'st (build|test)'` 有输出时继续查 `readlink /proc/<pid>/cwd`——
   **等于我这个工程根**就是同域构建正在跑；`git worktree list` 用来确认另一条线是否开在工作树里。
2. **我刚被污染了吗**（三个信号，任一命中就不要相信本轮读数）：
   - `find build -name '*.o.tmp' -newermt '-10 minutes'` 有输出 ⇒ 有人正在原子写（`.tmp` 只在写入窗口存在）；
   - `ls -l --time-style=full-iso build/<档>/bin/*` 的 mtime 落在我**没在构建**的时间窗里 ⇒ 产物被别人重链过；
   - `build/<档>/obj/*.o` 的 mtime 分成两个明显相隔的集群 ⇒ 目录里混了两代产物（链路②）。
   判据的**方向性**：`.o` 比源新**不能**证明“产物是这一代编的”——另一个构建刚写的 `.o` 同样比源新。
   要证明“这一代”，只能看**本轮构建自己**打印的「重编 N / 命中 M」与产物 mtime 是否落在本轮时间窗内。
3. **`rename` 报错字样**（两条都是“另一构建在同一棵树”的指纹，**不是源码错**）：
   - `io: rename '<…>.o.tmp': Device or resource busy`／`Resource device`（EBUSY，两侧同时在 rename 同一个 `.tmp`）；
   - `io: rename '<…>.o.tmp': No such file or directory`（ENOENT，对方先把共用的 `.tmp` 改名走了）。
   实测复现（两进程共享同一 `.tmp` 名、各 120 轮分块写 + 读回校验）：**85 / 94 轮异常**，
   其中 rename 失败的 errno = **2（ENOENT）**；同样的代码单进程跑 0 异常。
   **Linux 上更常见的是 ENOENT，不是 ③ 记的 `Resource device`**——只按那一句字样 grep 会漏掉它。
   见到这两条的第一反应是**查并行者**（判据 1），不是改代码、也不是重跑（重跑会再踩一次）。
4. **共享缓存里的条目是否被写坏**（症状最阴，因为跨构建存活）：
   `objdump -h ~/.shuangtian/cache/objects/<key>/unit.o` 报无法识别/截断 ⇒ 该条目是并发写的半截对象；
   删掉 `~/.shuangtian/cache/objects/<key>/` 让下一次重编重建即可（缓存是加速手段，删它不影响正确性）。
   要点：**清 `build/` 不能修它**（两个目录不同根，`st clean` 默认只删前者）——所以“删了 build 重编仍红”时先查缓存。
5. **要造高负载，绝不能用真并发 `st build`**（本条由一次真实事故换来，见下）。

   **事故（2026-10-17 10:11–10:12，本仓现场）**：为复现一个 pty 竞态，某个 worker
   在主树起了 **10 个并发 `st build <probe> --force`** 造负载（load 峰值 **55**）。后果不是
   “那个 probe 编得慢”，而是**全机共享对象缓存被写坏**：
   - `~/.shuangtian/cache/objects` 里 **13 个 `unit.o` 变成 0 字节**（mtime 全落在那两分钟，
     正常条目是前一日 23:58 的 3~8 KB），`objdump -h` 读不出；
   - 主树 `build/dev/obj` 留下 **47 个 `.tmp`** 碎屑；
   - 紧接着它自己的 A/B 报 `undefined reference to st::hash::fnv1a64`——因为 `hash.cpp.o`
     从缓存“恢复”成了一个空对象。**这就是链路 ④**，只是这次发生在真机上。

   为什么这条比 ①②③ 更该单列一档：**缓存是全机共享的**。①②③ 坏的是“我自己这棵树”的
   产物，受害者只有我；④ 坏的是**之后每一个 worker** 的构建输入——别人会在毫不相干的
   代码上收到 `undefined reference`，然后去查自己的改动（这正是“改回去了仍然红”的成因）。
   所以“造负载”这个看似无害的动作，是 ④ 最容易的触发方式，必须写死。

   **正确做法**：
   - 要**负载**（测超时、竞态、调度）⇒ 用纯 CPU 空转：`for i in $(seq N); do yes > /dev/null & done`，
     测完 `kill %1 …` / `pkill yes`。它只吃 CPU，不碰任何共享文件。
   - 要**编译压力**（测构建行为）⇒ 每份都开在**独立工作树**里（姿势 1），绝不并发同一棵树的同一档。
   - 万一已经写坏了：`find ~/.shuangtian/cache/objects -name unit.o -size 0` 定位 → 删坏条目
     整个 key 目录 → 清 `build/<档>/obj/*.tmp` → **低负载重建一次验证**
     （实测：清理后 `st build st --profile dev` 84 单元「重编 2 / 命中 82」、16.7 s、链接正常）。

> 这一条与 `docs/BACKLOG.md`「P1：测试产物缓存不重扫新增源文件 + 陈旧链接防护」是**同一根**：
> 都在问“`build/` 里这份产物是哪一代、属于谁”。隔离是这一根在**并行**下的答案。
> `st` 目前**没有**独立构建目录参数、也没有构建锁（方案见 `docs/BUILD_ISOLATION_PLAN.md`，未落地）——
> 所以今天只能靠上面的姿势与判据，不能指望工具拦住。

### 9.1 视觉改动的纪律（颜色 / 阴影 / 尺度）

颜色是唯一无法靠代码审查发现问题的领域：`#94A3B8` 与 `#64748B` 在 diff 里看不出差别，
而前者在白底上只有 2.6:1（11px 小字直接看不清）。因此：

| 项 | 规定 |
|---|---|
| 颜色字面量 | 设计令牌用 `Color::from_rgba_hex`（显式 8 位 `0xRRGGBBAA`），**不用 `from_hex`**：后者靠“数值 > 0xFFFFFF”猜格式，带前导零的 RGBA 会被静默误读（`0x0000008C` → 纯蓝不透明）。回归：`tests/math_color_test.cpp` |
| 对比度 | 文字/背景、语义色/卡片面、`on_primary`/`primary`、焦点环/各底色都必须过 `tests/ui_theme_test.cpp` 的下限（正文 4.5:1、辅助小字 4.0:1）；运行期需要兜底时用 `math::ensure_contrast` |
| 改调色板/尺度 | 先跑 `st test theme_ color_`——把“好不好看”变成可回归的断言，而不是靠评审口味 |
| 新增自绘图形 | 必须有**像素级测试**（如输入框图标槽位、焦点环、描边完整性）：只要能画出来就能数像素 |
| 阴影 | 用 `shadow_sm/md/lg` 三档（两层：关键 + 环境），不自行拼单层阴影；`Element::paint_box` 先环境后关键 |
| 只改“看着怎样”的改动 | **都要先量再改**：用户报的现象（“边缘不平滑”“文字没居中”）是现象不是诊断，先把它翻成一个可量的量（峰值覆盖率 / 墨迹中心偏移），再动手。实测三轮（悬浮态、文字居中、capture 尺寸）**每一轮都是量了才找到根因** |

#### 9.1.1 从像素里量几何：三条判据口决

回看本会话三轮里写坏又改对的量法（都是先量错、才发现量法本身有 bug）：

- **判据要自适应底色，不要写死阈值**。曾用“像素暗于 70 = 文字墨迹”找文字位置，
  而次要按钮的底色本身就是 `#15151a`（全暗）→ 整个按钮区被当成墨迹，
  量出的偏差 +6px 全是假的。改为“与该处底色差异 > 90”后才对。
  另：底色要**就地采样**（如取该行左端的填充色），不能从主题变量里推——
  组件会把主题色再混合一遍。
- **取样区必须避开自己制造的边界**。加了 6px 边距再在边距里取样 → 取到的就是底色，
  我曾据此误判“`capture` 的 region 坐标偏了”。取几何特征时先把内缩开，
  并确保取样区**全部落在目标内部**。
- **同一现象的多个实例差异应当一致**。修文字居中后，5 个按钮的改善量**都是 −2.00px**——
  这说明修的是同一个系统性偏差。若四处改善量各异，那多半是量法在不同底色/尺寸上
  失效了，而不是真有四个 bug。这是很廉价的自检。


### 9.2 观感类改动的纪律（字体渲染 / 配色 / 动画 / 手感）

**验收标准长在用户身上**，而不是测试红绿——这类改动与普通缺陷修复**不是同一种工作**。
完整方法（含四次返工换来的条目、量尺三坑、可复用循环）见
**`docs/perceptual_changes.md`**。写这类改动前必须遵守以下硬约束：

| 约束 | 理由（都是实测代价） |
|---|---|
| **至少两个正交量同向**才可宣布"更好" | 一个指标上涨时，另一个正交量可能在恶化（"更锐"与"更均匀"是两个问题，曾连做三项改进、指标全涨而用户每次都说更差） |
| **报告数字必须注明统计量**（主口径：总墨量之比；中位数作离散度并列） | 同一批数据，中位数 0.92 与总量比 0.96 会给出**相反方向**的结论 |
| **参照取用户实际那条链路** | 无头浏览器不带 GPU 合成，据此得出的方向恰好相反，被用户当场驳回 |
| **参照与待测必须同模式** | 灰度 vs 亚像素差 5%，那是模式差不是质量差 |
| **改默认值 = 产品决策，先给候选+数据由用户拍** | 默认值是所有应用的观感；拍完把依据数字写进注释 |
| **应用默认档抽成可被测试引用的常量，实现与测试走同一入口** | 曾出现"档位只接进渲染器与探针、应用没接"，而测试全绿（`st::app::ClassGammas` + `apply_class_gammas()` 即为此设） |
| **量尺先自检**：能分辨已知差异、窗口只含本行且不小于本行墨迹、各档产物文件名可区分 | 实测：紧凑行框裁掉最宽笔画（0.929 vs 真实 0.992）；大窗口吃邻行墨（整档不可用）；探针固定文件名导致后跑覆盖前跑 |
| **结论与观感冲突时先怀疑尺子** | 本仓库每一次"用户说更差"都对应一次口径缺陷，而不是用户看错 |
| **判据必须带外部参照**（"更锐/更暗/更快了"都不算结论） | **代价最大的一条**：字形网格拟合在**单指标、无参照**下验收（"边缘落整数网格比例 90.9%→21.8%，比之前锐"），据此成了默认档跑了数月。补上真窗口浏览器参照后才发现——**浏览器本身就在"不拟合"那一档**，拟合开其实**过锐**（边缘柔度 2.81 vs 参照 3.22）。"比之前好"与"达到参照"是两件事，前者不需要参照就能量，后者必须 |

### 9.3 框架/组件层的问题不在调用方修（硬约束）

**判据**：在组件/应用代码里写下 `+1` / `-2` / `±0.5px` 这类"为了让某处看起来对"
的偏移之前，先问一句——**这是不是框架该给、而当前没给的一个量？**

本轮实测（2026-10-07，代码编辑器行盒）在组件层加过的每一处偏移，
**没有一处留到了最后**，且每一处都被用户一眼看出：

| 组件里加的 | 用户看到的 | 真正缺失的框架量 |
|---|---|---|
| `text_offset`（行距增量自己分摊） | 「行间距全在行下方」 | `layout_line().origin_y` |
| `band_top`（带按墨迹算） | 「上部的背景和光标怎么没了」 | `layout_line().ink_top/ink_height` |
| `caret_top` + `band_height + 2`（想让它"看起来到底"） | 「光标线超出背景」 | 光标 = 行带，无偏移 |

**根因**：13 个组件各自调 `TextPort::draw` 并各自算垂直定位，同一件事有**三条实现**
（`Element::paint_text` / 组件直调 helper / 编辑器自己一套）⇒ 修一处不动另一处。
正解是抽出框架低级组件（`st::ui::layout_line`），组件层**零偏移**。

**这条对任何"框架 + 应用"关系都成立**：发现要在调用方补几何/补时序/补裁剪，
先判定是**框架缺陷**还是**用法错**（判据见 `docs/BACKLOG.md` 的分类表），
**框架缺陷回框架修**，不在应用里绕过。

### 9.4 两处实现不一致时：先判定哪个对，再统一

**不一致只说明"至少一个错"，不告诉你往哪边改。** 详见
`docs/perceptual_changes.md` §12（实测实例：几何侧与绘制侧各用一个"基线"量，
我把几何去迁就绘制——方向反了，真正错的是绘制）。

**自检**：只断言"两侧相等"的回归**抓不住"两边一起错"**；
要另外断言"这个量本身满足它应有的语义"。

### 9.5 障碍/屏障只能拦"点"，不能拦"移动"（指针事件的分型命中）

**障碍物（模态屏障、浮层宿主）按整块矩形吃掉点击是对的**（面板外点击不该落到下层），
但**同一块矩形不该连移动也吃掉**——宿主（菜单栏、工具栏、卡片）靠移动做悬停反馈。

实测（2026-10-07，菜单栏下拉）：屏障把 `MouseMove` 一并吞了，
于是面板开着时 `menubar.hovered` **恒为 false**，"移到另一个标题就切换菜单"形同不存在
——用户报的「点击其他按钮直接切换列表」与「面板不跟随按钮的位置」两条都由此而来。

**做法**：命中分型——`Element::hit_test`（点）与 `Element::hit_test_pointer_move`（移动）
两个入口，屏障只覆写前者为整块命中，后者返回 `hit_test_children`。

**判据**：写"吞掉某类输入"的兜底分支前，先问**这一类输入下游有没有消费者**。
注释里当时写的理由是"避免 hover 闪烁"——那是把"不想让**下层内容**闪"错当成了
"不让**宿主**收 hover"。

### 9.6 只有在测量之后才存在的几何，不能在"声明/重建"阶段拍死

声明式重建（`build()`）发生在**测量之前**。此时任何依赖**测量结果**的几何
（本例：`MenuBar::title_widths_`，`measure()` 才填）都还是空值。

实测（2026-10-07）：`bind_panel` 在重建里调 `title_rect(index)` 取锚点 → 得到
`x=栏左, width=0` → **面板永远停在最左边**（用户报「菜单激活列表要跟随菜单按钮的位置」）。

**做法**：把这类几何做成**惰性求值**（存一个"求值回调"，在 `arrange` 时才算），
而不是在重建阶段取快照。

**自检**：给组件加"定位/尺寸"这类字段时，问它依赖的是**输入**还是**布局产物**。
后者一律惰性求值。

## 10. 跨平台强制约束（写代码时逐条自查）

目标平台 **Linux / Windows / macOS**，并支持**交叉编译**。跨平台不是收尾工作：
**一处平台假设会让整个目标平台编不过或运行期出错，而在本机（Linux）完全看不出来。**
以下与 §2 的禁令同等地位（**详细版、反例与提交前自查清单：`docs/cross_platform.md`**——那份用独立编号，不与本节的 10.x 一一对应，见其开头说明）。

1. **平台差异只能出现在 `platform_*` 里**：系统头（`<windows.h>`/`<unistd.h>`/`<dlfcn.h>`…）、
   平台宏、平台 `char*` API 边界。其余代码**不得**直接 `#include <unistd.h>`、
   调 `getpid()/fork()/dlopen()`。需要这类能力时先在后端加**平台无关封装**（如
   `process::current_id()`），再在平台文件里实现两侧。
2. **路径一律 UTF-8，进出都经 `st::fs`**：不手写 `base + "/" + leaf`（Windows 用反斜杠、有盘符/UNC）；
不用 `std::ifstream(std::string)` 直接构造（Windows 上按 **ANSI** 解释，中文路径必坏）——
走 `fs::read_text/read_bytes/write_text` 或 `fs::to_path()`/`fs::to_utf8()`。
**`st::fs` 的转换函数一律不得抛异常**：路径字符串的来源极杂（PATH/环境变量/外部清单/文件名），
Windows 上 `std::filesystem::path` 的两个方向都会抛（UTF-8→宽在字节非法时、宽→窄在代码页
表达不了时），而调用点全是“查文件存不存在”这类纯查询——一抛就是 `terminate`，
表现为“工具无声崩掉、连错误信息都没有”。已在两侧加了不抛的回退，并有回归测试
（`tests/core_fs_test.cpp`）。同理：**列目录/遍历一律用 `generic_u8string()`**，
不得用 `generic_string()`（后者按本地代码页，中文名会变成 GBK 字节流，与 UTF-8 契约相抵）。
3. **进程入口用 `ST_MAIN(fn)`**（`st/core/entry.hpp`）：Windows 的 `argv` 是 ANSI
   （中文机器是 GBK），该宏在入口处转 UTF-8 并设好控制台代码页。
4. **类型与格式化**：需要定宽就用 `std::int32_t/int64_t/std::size_t`，**不用 `long` 表示字节数**；
   打印一律 `std::format`/`st::print`。
5. **系统库按目标平台解析**（`default_system_libs(platform)`）而非宿主宏：
   linux=`pthread dl m`、windows=`ws2_32`、darwin=按需声明。
   交叉编译在 `st.pkg` 的 `toolchains` 段声明，用 `st build <target> --toolchain=<名>` 启用。
6. **改了平台分支必须真的编一次**：交叉编译是唯一能发现 Windows 分支问题的途径
（实测：从未被编译过的 Windows 分支攒了 `nodiscard` 忽略返回值、未使用变量等一批 `-Werror` 问题）。

   ⚠ **这一条只在“宿主不是目标平台”时才有意义**。判据：看本机原生编译器**是不是**
   那个目标三元组（`g++ -dumpmachine` 输出 `x86_64-w64-mingw32` 即本就是 Windows 目标）。
   - **Linux 宿主**：本机编不到 Windows 分支，`--toolchain=mingw` 是必做项；
   - **Windows 宿主（本仓库当前开发机）**：原生工具链**就是** mingw64，
     每次普通 `st build` 已在编译 Windows 分支 —— 再跑 `--toolchain=mingw` 只是同一件事做第二遍，
     白花几分钟构建时间。此时真正需要交叉编译的反而是 **Linux/macOS 目标**。

   实测教训：曾反复机械套用“改平台分支就跑 mingw”三次，而三次都是空转。
   判断“该交叉编译到哪个平台”要问：**除了宿主，还有哪个平台的分支我改过却没编过？**
7. **窗口装饰一律自绘，任何平台都不得使用系统标题栏/边框**：平台后端的职责只有三件——把客户区
   像素贴上去、把输入翻译成 `ui::Event`、提供窗口控制（最小化/最大化/关闭/拖拽/边缘缩放），
   **不得**依赖窗口系统画标题栏或边框。落地方式（**已落地，可供其它平台照抄**）：
   ✅ 契约（`shell::Backend` 窗口控制接口 + `ui::WindowEdge`/`resize_edge_at` 判定）、
   ✅ 组件（`ui::TitleBar`）、✅ 装配（`st::app::Application` 同时实现 `control::Host` 与
   `ui::WindowControl`）、✅ Win32 落地（去装饰建窗 + `WM_NCCALCSIZE`/`WM_NCHITTEST` 接管）。
   理由有两条，都是硬的：
   ① **一致性**——三平台自带标题栏的字号/高度/圆角/配色各不相同，"一块代码三平台外观一致"
   这个承诺会从窗框处漏掉，且本项目 API 里根本没有系统标题栏的样式控制权；
   ② **可控性**——自绘窗框才可能与 UI 共用同一套设计令牌、同一套 DPI 口径与**同一份截图**
   （无头确定性截图是开发闭环的前提，而系统标题栏在无头下不存在，两侧画面就不可比）。
   需要平台能力时（去边框建窗、`WM_NCCALCSIZE`/`WM_NCHITTEST` 接管拖拽与八向缩放、
   最小化/最大化/关闭）**加在 `st::shell` 契约里**，由 `platform_*` 实现——应用层不得为此
   自行 `#if defined(_WIN32)` 写一套（回到第 1 条）。x11/wayland 补后端时只需实现那几个
   接口（含 `ui::resize_edge_at` 的边缘命中），**组件与应用一行不用改**。
8. **跨模块的并发策略必须集中声明，不能只写在各自的类里**：当一个进程级共享资源（如 D3D11
   立即上下文、全局句柄）被多个类同时使用时，两个类**完全可能选不同的并发模型**，
   而它们的纪律**互相冲突**。各自写在自己类注释里，读代码的人只会看到一套，
   然后把另一套的规矩套错对象。

   **规则**：
   - 在一个**醒目的集中位置**（实现文件头）列出：哪些类、各用什么策略、**判据是什么**、
     各自必须遵守什么义务；
   - 每个类注释开头**指向**那张表（一句话），不重复全文；
   - 包一层 RAII 把“必须记得做”的动作变成类型约束（例：`GpuCanvas::draw_scope()`
     构造即记账），**不要靠注释提醒**。

   实测代价（2026-10-25）：`platform_d3d11.cpp` 里同时存在两套上下文模型——
   `GpuCanvas`（每画布 deferred，读纹理前必须先提交）与 `GpuScene3d`（逐调用加锁、
   命令即时生效）。结果：
   - 在 `GpuCanvas` 里漏了 4 处提交 → 窗口全黑／文字消失／阴影看不见／残影，各一种症状；
   - 排查时又把 deferred 的纪律套到 `GpuScene3d` 头上一度，编译不过才发现套错对象。

   集中声明落点：`src/raster/platform_d3d11.cpp` 文件头「上下文策略：三个类，两套规则」。
   判据一句话：**每帧碰上下文的次数多到值得并行 → deferred；只有几次 → 加锁。**

### 10.1 编译器口径（两族：GCC 与 Clang，**同一条口径**）

**探测优先序**：`ST_CXX/CXX 显式指定 → g++（主版本 ≥ 13）→ clang++/c++`。
低于 13 的 g++ 缺关键项（`<format>` 等），会被跳过并告警。

**语言标准不在这里选**：它取自清单的 `cxx_standard`（缺省 23），两族拼法相同（`-std=c++XX`），
所以无法按族分叉，也不需要在这层留分支。

**为什么两族能共用一套构建命令**：清单恒写 GCC 风格（`-std=c++XX`/`-Ifoo`/`-DNAME`/`-Wall`），
依赖产出恒用 `-MMD -MF`（写 GCC 风格 `.d`），链接恒用 `-lfoo`，运行库恒取 libstdc++。
因此本框架**没有"标志翻译层"**：清单写什么，命令行就是什么。这消掉了一整类问题
（"哪个平台漏了哪个开关"、"翻译后的标志与缓存键不一致"）。

**唯一需要显式声明的是目标三元组**：`clang++` 的默认目标跟着**它自己的构建方式**走——
LLVM 官方 Windows 包编译成 MSVC 目标（会去要 Visual Studio 的头与库）。要让 clang 走
"GCC 风格驱动 + libstdc++"这条口径，清单里给它 `"target_triple": "x86_64-w64-windows-gnu"`。
`g++` 不需要（默认目标就是本机）。该字段同时服务交叉编译（`i686-w64-mingw32` 等）。

**Windows 目标的链接默认静态 libgcc/libstdc++**（`-static-libgcc -static-libstdc++`，
两族都认）：否则产物要求 `libgcc_s_seh-1.dll`/`libstdc++-6.dll` 在 PATH 上。
san 档需要 sanitizer 运行库，MinGW 发行版多数不带——构建前会探测并给出可行动的报错。

**跨编译器检查是常规手段**：`st check --toolchain=clang` 只做语义分析（`-fsyntax-only`），
不产出、不链接，全量 77 单元约 15 s（默认编译器全量 155 单元实测 ~38 s；
**增量模式下无变化 <1 s**，只查哈希变化的单元，`--force` 强制全量）。它与 `build` 走同一段
单元枚举与标志组装（`BuildOptions::check_only`），所以"检查过了"就是"编得过"——
而**它查不出的东西要另外补**：链接期问题（ODR 违反、符号缺失、ABI 不匹配）只有真链接才暴露，
所以 `st check` 不能替代 `st build --toolchain=clang`，两者是"高频便宜"与"低频完整"的分工。
详见 `docs/BUILD_CHECK.md`。

**clang 是第二编译器（不替默认档）**。实测对比见 `docs/BUILD_TEST_PERF.md`：

> ⚠ **2026-11-22 前提已变**：原结论是「不用 PCH 时 clang 快 7%，而日常构建（带 PCH）
> gcc 快 15%——所以默认仍是 g++」。但 PCH 已改为**默认关**（实测它是净损失，见
> `BuildOptions::use_pch`），于是“日常构建”现在就是无 PCH 口径。重测：
> **clang 快 6.2%**（4 个代表单元合计 5401ms 对 gcc 5757ms）。
> 默认编译器**仍保持 g++**，但理由要换——不再是“快”，而是：
> **它是主档位的产物来源**（所有 .o/产物验收在 g++ 下进行），且 clang 在 Windows 上
> 可能误取 MSVC 的 C++ 标准库（实测 `clang++ -std=c++23` 会 include
> `VC/Tools/MSVC/.../include/string` 而失败），环境稳定性不如 mingw g++。
> 想追编译速度可以 `st build --toolchain=clang`，但那是“快 6%”对“多一套工具链风险”。

clang 必须保留为**可选门禁**：它拓出过多处 GCC 看不到的自家代码缺陷
（死函数、未使用的 lambda 捕获、未使用的私有字段、`size_type→difference_type` 隐式变号、
系统头里的变号转换），这类差异在 GCC 上永远不会报。工具链专属的告警收敛写在清单的
`toolchains.<名>.suppressions`（**只用于 vendored 第三方头**，不往工程级 `flags` 里写——
否则等于给所有编译器统一放宽，把真检查一起丢掉）。

| 事项 | 规定 |
|---|---|
| 字符集 | 两族都按 UTF-8 读源文件，无需开关（源码一律 UTF-8，见 §1） |
| 依赖输出 | 恒 `-MMD -MF <文件>`（不解析任何"编译器专属的依赖格式"） |
| 系统库 | `pthread/dl/m` 在 `windows` 目标上自动剔除，`ws2_32/user32/gdi32/shell32` 反之；名单是**显式的**（`starts_with("win")` 那种前缀猜法会漏掉 `ws2_32` 这类主力库） |
| 目标不一致 | 编译与链接必须用**同一份** `--target`（`ResolvedToolchain::target_args()` 单点提供，两侧各写一遍是最难查的一类错） |

### 10.4 编译效率：四条**实测得出**、且与直觉相反的结论

这几条都是 2026-11-22 量的，每条都曾推翻一个“看起来对”的直觉。写在这是因为
它们决定了“该不该做某项优化”，而重测一遍要花几小时。

#### ① PCH：**原结论已推翻**（当时量到的是“被 GCC 丢弃的 PCH”），现**默认开**

> ⚠ **2026-11-23 复核结论：本节旧数据全部作废。**
> 原表格（“+1,669 ms 固定成本”、“无 PCH 快 19.4%”）建立在一个无效实验上：
> 那批测量用的标志集合**与 `.gch` 生成时的标志不一致**，GCC 因此**静默丢弃**了 PCH——
> 但丢弃前仍要先读完那个 108 MB 文件，于是量到的是“白读一遍再扔掉”的代价，
> 而不是 PCH 的收益/损失。
>
> **判据（下次别再量错）：`-Winvalid-pch`**。编译器会直接把原因说出来：
>
> ```
> cc1plus: warning: prefix.hpp.gch: not used because 'NTDDI_VERSION' not defined [-Winvalid-pch]
> ```
>
> 也可用 `-H` 看标记：`! prefix.hpp.gch` = **采纳**，`x prefix.hpp.gch` = **丢弃**。
> 只要出现 `not used because …`，这份数据就不能用来判断 PCH 的优劣。

**用真实构建标志复测（2026-11-23，每种 2~3 轮取最优）**——PCH 是**净收益**：

| 单元 | 无 PCH | 有 PCH（真采纳） | 收益 |
|---|---:|---:|---:|
| `src/math/color.cpp` | 1,613 ms | 889 ms | **+44.9%** |
| `src/core/json.cpp` | 1,705 ms | 995 ms | **+41.7%** |
| `src/raster/canvas.cpp` | 2,606 ms | 1,616 ms | **+38.0%** |
| `src/text/text.cpp` | 3,010 ms | 1,987 ms | **+34.0%** |
| `src/control/server.cpp` | 3,712 ms | 2,752 ms | **+25.9%** |
| `src/app/app.cpp` | 4,046 ms | 3,148 ms | **+22.2%** |
| `src/ui/dsl/dsl.cpp` | 3,982 ms | 3,378 ms | +15.2% |
| 空 TU（纯固定成本） | 254 ms | 846 ms | **−592 ms**（唯一为负的一项） |

**为何曾经默认关**（理由已换，不是“它更慢”）：

1. **受益面极窄**。PCH 只服务“非框架、非第三方”的 C++ 单元，而本仓自建时所有
   `src/` 都被标成框架单元（`framework_sources.insert(library_sources…)`）——
   实测 `st build gallery` 的 756 条编译命令里，**只有 4 条**真吃到 PCH。
   固定成本要按“消费它的单元数”摊销，4 个单元摊不回 592 ms。
2. 框架单元跳过 PCH 是**缓存正确性**要求（理由见 `build.cpp` 的 `framework_unit` 段）：
   让它们吃 PCH 会把工程路径带进缓存键，缓存就再也不会跨工程命中。
3. 全量构建实测（378 单元强制重建）：无 PCH 2m26s / 有 PCH 2m20s——差 4%，
   在噪声内。

#### ①-b 已落地：框架单元也吃 PCH（2026-11-23，**现默认开**）

上面第 1、2 条前提都已被拿掉，于是 233/234 个单元全部受益：

| 障碍 | 解法 |
|---|---|
| PCH 路径带工程目录 → 缓存键跨工程不稳 | `.gch` 搬到**全局缓存** `~/.shuangtian/cache/pch/<档位+编译器+三元组哈希>/`，与工程无关 |
| 能力宏（`ST_NO_WEBVIEW`/`ST_NO_SCRIPT`/`ST_NO_THREE`）逐目标不同 → PCH 被判无效 | 创建 PCH 时**剔掉这些宏**（`pch_creating_flags`），消费端保留完整标志 |

**实测（同机同轮，364 单元全部强制重编）**：

| | 编译段 | 总耗时 |
|---|---:|---:|
| PCH 开 | **1m48s** | 1m53s |
| PCH 关 | 2m10s | 2m14s |

**省 22 秒（−16.9%）**。单单元层面 6 个代表单元合计 −25.6%。

**验证 PCH 真的被采纳**（而不是静默丢弃）——这是整节最要紧的一条：

```bash
# 在真实构建命令后加这两个开关：
-Winvalid-pch   # 输出 “not used because 'X' not defined” 就是没采纳
-H              # ! prefix.hpp.gch = 采纳；x prefix.hpp.gch = 丢弃
```

实测框架单元（`markdown_view.cpp`）命令行指向
`C:/Users/<user>/.shuangtian/cache/pch/df4c33a7504067ed/pch/prefix.hpp`，
`-H` 报 `!`、`-Winvalid-pch` 无告警 —— 确实生效。

**剔宏规则不可随意改**：`pch_creating_flags` 只剔那三个能力宏。
**不能剔** `-std=` / `-O*` / `-g*` / `-f*` / `-W*` / `-I` / `-D_WIN32_WINNT`——
它们影响 PCH 里头的语义（`_WIN32_WINNT` 决定 `<windows.h>` 可见哪些 API）。
也不能用 `ST_` 前缀去猜：那会误剔 `ST_VERSION` / `ST_ENABLE_LINT` 这类全局宏。
回归：`tests/pkg_pch_creating_flags_test.cpp`。

**创建口径必须全局唯一**（2026-12-02 补）：PCH 的内容只含标准库与 `st/core/cxx.hpp`，
与“哪个工程/哪个应用在编”无关。所以创建标志固定取
`pch_creating_flags(framework_flags->flags)` —— 框架库与应用侧走**同一个表达式**。
两侧各算一套的后果是 stamp 不相等 → 互相判无效 → 108 MB 的 `.gch` 反复重建。
同理，`cache/pch/<键>` 的**目录键里不能加** `framework_scope` 这类“替谁编”的信息：
一加就变成两个目录、两个 `pch_token`（它进编译指纹）⇒ 框架单元下一轮全部重编。
详见 `docs/PITFALLS.md` 场景 20。

> ⚠ **仍然成立的一条：不要用全量构建的墙钟做这类 A/B**。实测四次全量构建：
> 10m21s / 11m42s / 12m08s / 15m05s——噪声（±30%）远大于真实差异（~10%），
> 且混着链接、自举、索引分析。
> 上表之所以可信，是因为它比的是**同一轮固定批次**（各 364 单元全强制重编）的编译段，
> 不是“随手跑一次 `build all`”。

#### ② 拆大函数**不会**让 `-O1` 变快，反而更慢

同一批工作（总代码量相同），只改“塞进一个大函数”还是“拆成 N 个小函数”：

| 块数 | 一个大函数 | N 个小函数 |
|---:|---:|---:|
| 4 | 856 ms | 888 ms |
| 8 | 845 ms | 1,052 ms（**+19.7%**） |
| 16 | 926 ms | 1,162 ms（**+20.3%**） |
| 32 | 1,134 ms | 1,724 ms（**+34.2%**） |

原因是函数级 pass 的固定开销（SSA 构建、CFG 清理）**每函数走一遍**，
大函数只走一遍。所以“拆文件让编译器快”是个错误的直觉——
**拆分的真实动机只能是可维护性/并行度，不能是编译速度**。

#### ③ 减少 include 是**真收益**（与②互补）

`src/ui/dsl/dsl.cpp` 原先 include `st/ui/components/all.hpp`（**79 个组件头**），
而它实际只用到 3 处具体类型。换成 5 个精确头后：

| | all.hpp | 5 个精确头 |
|---|---:|---:|
| 编译 | 5.90 s | **4.14 s（−30%）** |
| 预处理 | 131,723 行 | **111,611（−15.3%）** |

判据：**减 include 有效、拆函数无效**。因为前者直接减少了解析量，后者只是把
同等优化工作分成多份、每份还要重新摊销固定开销。

#### ④ PCH 会**掩盖**缺失的 include

PCH 把一批头传递进每个单元，于是 `#include <filesystem>` 写不写都能过。
关掉 PCH 后一次性暴出 7 处（全部已修）：

| 文件 | 缺失 | 备注 |
|---|---|---|
| `apps/gbcode/page_actions.cpp` | `<filesystem>` | |
| `apps/gbcode/page_dialogs.cpp` | `<filesystem>` | |
| `src/raster/simd.cpp` | `<tmmintrin.h>` | SSE2 块里用 SSSE3 指令；**MSVC 路径一直必然失败** |
| `apps/xiangqi/main.cpp` | `<cstring>` | `std::memcpy` |

所以 §10.3 第 6 条那条纪律（每个 cpp 自包含）不是洁癖——PCH 只是把缺失
**延迟到首次自举/换工具链那一刻**。自查：不带 `-include` 跑
`g++ -fsyntax-only`，或直接 `st build --force`（现在默认就是无 PCH）。

#### ⑤ 按需编译：包级依赖图（2026-11-23 新增）

「没被 import 的包不编」——这是 Go 让人体感编译快的根本原因。霜天现在也有了：
`st::pkg::PackageGraph` 从 `#include` 关系重建**包级依赖图**，构建时按目标源
算包闭包，闭包外的框架 `.cpp` 不进编译队列。默认开，`--no-auto-prune` 关。

**收益实测**（每个应用可剔除 11~14% 的框架单元；`gallery` 从 378 → 363 单元）。

四条规则是**踩坑后定下的**，改它们之前先读完理由：

| 规则 | 为何（实测反例） |
|---|---|
| 单元→包的归属**同名头优先**，且**以单元自己 include 的同名头为最强判据** | `src/geom/scene_animation.cpp` 实现的是 `st/geom/scene_animation.hpp`，而仓里**同时有** `st/ui/graphics/animation.hpp`——只按路径推断会归到 `st/geom`，于是该单元被当“不需要”裁掉，链接报 `undefined symbol: st::raster::sample_clip`（jianmu 实测） |
| 包图**头文件与实现两侧的 include 都算**（严口径） | 只看头会漏“实现依赖但头不暴露”的边（`platform_*` 那类），后果同样是误裁 |
| 循环依赖**按强连通分量收缩**，不要求零环 | 实测存在 `st/ui` ↔ `st/ui/components`（`ui_root.cpp` 要用组件，组件要用 `theme`/`icon`）。要求零环等于重排数十个文件；收缩成一点同样得到 DAG |
| 目标的**自己的 `.hpp` 也算 include 起点** | 应用常把框架头收敛在自己的头里（`apps/gbcode/page.hpp` include 了 `st/search/search.hpp`），`.cpp` 只 include 自己的 `page.hpp`。只扫 `.cpp` 会漏 ⇒ `st/search` 被裁 ⇒ `undefined symbol: st::search::enumerate`（gbcode 实测） |

**三道安全阀**（裁错时靠它们兵不血刃地退回去）：

1. 目标写了 `include_sources`（声明式白名单）→ 完全跳过推导，以清单为准；
2. 目标源读不出 / 没有任何 `st/` include / 头文件全表拿不到 → **不裁**（宁可多编）；
3. `st build --no-auto-prune` 一键闸。

判错方向的失败模式是**链接期 `undefined symbol`**（可见、可定位到符号），
不是静默错误——这正是选在黑名单方向裁剪的理由。诊断时加 `--verbose` 可看到
逐个被裁单元的清单。

**自注册是一类推不出的隐式依赖**：58 个单元靠静态初始化自注册
（`ST_UI_COMPONENT_IMPL` → `component_registry::add`），它们不进 include 图——
声明式按名创建组件时，代码里既无 include 也无符号引用。实测这 58 个**全部**落在
`st/ui` / `st/ui/components`，同属一个强连通分量且是任何 UI 应用的必经依赖，
所以按需裁剪不会误伤。**将来若在可裁位置新增自注册包，症状会是“运行期按名创建
失败”而不是编译错误**——`tests/pkg_graph_test.cpp` 钉住了这条。

#### ⑥ 减 include 的优先级：先量“include 占比”，再动手

**不要凭“文件大”去优化**。实测全库 234 个框架单元串行合计 **526 s**，
前十名里有一半根本没优化空间——它们的耗时在**系统头**上，减工程头无效：

| 单元 | 耗时 | include 占比 | 可优化？ |
|---|---:|---:|---|
| `src/ui/dsl/dsl_convenience.cpp` | 5,148 ms | **95.8%** | ✓ 已做（−30%）|
| `src/ui/dsl/dsl_component_imports.cpp` | 4,555 ms | 99.4% | ✗ 设计上就需全量组件 |
| `src/shell/platform_win32.cpp` | 5,164 ms | — | ✗ 874 个头**全是系统头** |
| `src/raster/platform_d3d11.cpp` | 5,134 ms | — | ✗ 同上 |

**方法**：造一个“只 include、无实现”的空 TU 测固定开销，占比 >90% 且含大量工程头才值得减。
工具：`python tools/compile_eff.py --unit <源>`（输出三档分解）。

**本轮已做的优化（2026-11-23）**：`dsl_convenience.cpp` 从 `components/all.hpp`
（**88 个组件头**）改成实际 `dynamic_cast` 用到的 **17 个精头**：
**5,197 → 3,644 ms（−1,553 ms / −29.9%）**。判据是 `dynamic_cast<X*>` 的目标类型
——它对 18 个类型做转换，归到 17 个头（`ContextMenu`/`MenuBar`/`MenuPanel`
同在 `menu.hpp`）。

> ⚠ 减 include 会**暴露隐式依赖**：去掉 `all.hpp` 后 `Json` 与 `geometry` 的类型
> 一度变成未定义（之前是搭 `all.hpp` 的传递包含）。这不是副作用而是收益——
> 它把“本该自己 include 的头”变成硬依赖，正是 §6 要求的自包含。
>
> ⚠ 同样暴露的还有一个头缺陷：`list_view.hpp` 用到 `ListItem` 却未 include
> `list_item.hpp`（靠调用方先 include 才编得过），已修。
> **自查工具式判据**：单独 include 每一个组件头必须能编过——
> 88 个里当时只有这 1 个不过。

### 10.2 语言层面的行为差异（比平台 API 更阴魂）

有一类跨平台问题与系统 API 无关，而是**语言本身未规定**的地方在两个编译器上落地不同。
它们不会报错、不会告警，只在某一个平台上悄悄产出错误结果——**本机根本测不出来**：

| 事项 | 规定 |
|---|---|
| **函数实参求值顺序** | **不得在同一表达式里多次调用有状态函数**，如 `f(读游标(), 读游标())`。C++ **不规定**实参求值顺序——不同编译器、不同优化档都可能不一样。实测：图标路径解析因此把 x/y 交换，**所有 72 个图标都画错方向**，而在另一个编译器上完全正常；而它又不报错（"对钩交换后仍像对钩"）。回归：`tests/ui_icon_path_test.cpp` |
| 表达式内的副作用 | 同类问题：`a[i++] = i`、`f(x, ++x)`。拆成独立语句——多一行比一个只在奇偶编译器上出现的 bug 便宜得多 |
| 位域/结构体布局 | 跨协议序列化的结构体不用位域；字段顺序即布局约定（§6.5） |
| 字符与大小写 | `std::string::npos`、UTF-8 处理一律走 `st::str_*`；不用 `tolower`（与地区相关） |

**判据**：一行里出现两次同一游标/累加器的调用，就拆开。这类缺陷的唯一防线是“把结果拿出来对比”
（而不是“看起来能跑”）。

### 10.3 构建系统的三个**静默失效**点（前两条已用测试钉住）

1. **头文件依赖只能来自编译器**，不能靠“猜”。MSVC 走 `/sourceDependencies` JSON（见 §10.1）。
依赖清单出错**不会让构建失败**：它只会变短。短到只剩源文件时，改头文件不再触发重编，
而 `.o` 还是旧的——于是结构体改了成员、依赖它的单元却按旧布局编，**运行期以随机崩溃收场**
（实测：给 `Canvas` 加一个成员，界面起来就 access violation）。因此：
`depfile_from_source_dependencies` 有专测试（v1.2 扁平 + 早期嵌套 + 带空格路径 + 坏 JSON），
**任何依赖产出方式的改动都要同时改测试**。
2. **共享对象缓存的键必须包含“依赖产出格式版本”**（`<deps:N>`）。缓存项的有效性靠它随身的 `.d` 判定，
格式一改，旧条目的 `.d` 就可能不完整，而“缓存命中”会把这个错误永久钉住。
3. **PCH 会掩盖缺失的标准库头**——`st build` 编得过，`bootstrap` 编不过。
`st build` 自动 `-include st/pch.hpp`，而 PCH 里含整套常用标准库头（`<map>`/`<format>`/`<ranges>`…），
于是某个 `.cpp` 漏写 `#include <map>` 时**日常构建完全看不出来**；直到首次自举才炸——
`bootstrap.sh`/`bootstrap.ps1` 跑的正是「还没有 PCH」的那一次编译，报错形态是
`error: 'map' is not a member of 'std'`，且行号指向**使用处**（`stats.cpp:372`）而非缺失处。
实测：`src/pkg/stats.cpp` 用了 4 处 `std::map` 却从未 `#include <map>`（`stats.hpp` 也不传递引入它），
缺陷自 `st stats` 引入起就潜伏——**所有含该文件的 `st build` 都是绿的**，只有一个全新环境自举才暴露。
防线是 §6 第 6 条（翻译单元自包含）：**PCH 是加速手段，不是契约**，编译器报错的前提是先能看见声明。
新增标准库用法后自查一句：「把这个 `.cpp` 单独丢给 `g++ -fsyntax-only`（不带 `-include`）还编得过吗」。
**改完一批后跑 `py -3 tools/check_selfcontained.py`**——它把这条自查固化下来，且覆盖比下面那条
shell 一行命令更全（头文件本身也一起查、按组补齐包含根）：

```bash
py -3 tools/check_selfcontained.py          # 全量：头文件 + 翻译单元（302 个文件 ~40 s）
py -3 tools/check_selfcontained.py --tu-only  # 只查翻译单元
```

`channel.hpp` 那次的实际形态：头里用了 `std::uint16_t` / `std::function` 却没包含
`<cstdint>` / `<functional>`——`st build`、`st check`、`st test` **三个命令全绿**，
只有 `bootstrap.ps1` 报错（它跑的正是还没有 PCH 的那一次），且报错指向 `channel.cpp:67`
而不是缺头的那一行。事件：2026-10-08。

等价的 POSIX shell 版本（只覆盖 `src/**`，且包含根写死）：

```bash
cd build/..   # 工程根
FLAGS='-std=c++23 -fsyntax-only -DST_VERSION="0.1.0" -DST_ENABLE_LINT=1 \
  -Iinclude -Ithird_party -Ithird_party/sqlite -Ibuild/dev/embed/lib/include'
for f in $(ls src/*/*.cpp src/*/*/*.cpp); do g++ $FLAGS "$f" >/dev/null || echo "FAIL $f"; done
```

实测（2026-10）：本约定落地时全量 89 个翻译单元零报错零警告；把 `stats.cpp` 的 `<map>` 回退后
同一命令报 18 个错——即这条命令对该缺陷确有判别力，不是一句空口号。

> Windows 回退：刚写完的文件可能被索引/杀毒进程短暂占用，`fs::rename` 会以
> “另一个进程正在使用此文件”失败（并行编译下偶发地把整次构建弄挂）——已在
> `fs::rename` 里对 `ERROR_SHARING_VIOLATION`/`ERROR_ACCESS_DENIED` 做短暂重试。

## 11. 文件规模与编译成本（拆文件之前先看这一节）

> 本节的每个数字都是 2026-11 在本机（28 逻辑核 / g++ 16.2.0）实测的，
> 口径写清楚——换了机器/编译器要重测，别拿旧数字推理。

### 11.1 一句话

> **行数是症状，不是成本。拆文件之前先量，且必须验证 PCH 真的被采纳。**

本节的结论经过一次**自我推翻**。最初写成「成本 = 头文件重量 × 被包含的 TU 数」，
还据此得出「构建时间几乎全是 PCH 加载」——**那个推论是错的**：那批测量用的命令行
标志集与 `st build` 不一致，GCC **静默丢弃**了 PCH，测到的其实是“无 PCH 解析全部标准库头”。

两个口径的完整数据与四次错误链见 §11.4。教训：
**同一个指标换一个口径就能得出相反方向**——这是本仓最贵的一类错（同 §5.2）。

当且仅当以下任一成立时，减头文件 include 才是真收益：
1. 它在**首轮自举**（无 PCH）或**下游工程自行编译**（不经本仓 PCH）的路径上；
2. 或它带着一个结构上可移除的重依赖（如 `time.hpp` 原本拖 `<chrono>`，只为两个**全库零使用**的别名）。

### 11.2 反例一：小文件比大文件更贵

全库 312 个 TU 跑完整 `-c -O1`（空 TU 基线 **259 ms**）：

| 源文件 | 行数 | 耗时 | 原因 |
|---|---|---|---|
| `platform_d3d11.cpp` | **6,610** | 8.2 s | — |
| `src/ui/dsl/dsl_component_imports.cpp` | **52** | **6.9 s** | include 了 `components/all.hpp` |
| `src/core/platform_wait.cpp` | **99** | 6.7 s | 系统头 |
| `src/core/platform_fs_path.cpp` | **67** | 5.7 s | 系统头 |
| `st/core/time.hpp`（单头体重） | **66** | **1.98 s** | 只因为拖了 `<chrono>` |

**结论**：行数与耗时基本不相关。拿行数排序整改，会先去拆 `d3d11`（真该拆，但理由不是行数），
同时放过 52 行的 6.9 s。

### 11.3 反例二：拆了反而更慢

**拆一个 `.cpp` 为两份，总编译量一定上升**：

1. 每个新 TU 重新解析一遍相同的 include 面。`element.cpp` 的 include 固定开销是 **2,253 ms**，
   拆两份就多付一次。
2. 小函数让优化器变慢（函数级 pass 每函数走一遍）——实测 `-O1` 下 **+20~34%**。

**唯一赚钱的场景**：拆出的 TU 的 **include 面确实收窄了**（不再是“拆行数”，而是“拆依赖”）。

最刺眼的反例就在自己家里：`apps/gbcode` 的 page 系列**已经按职责拆成 8 个文件**，
而它们**每一个都重**：

| 文件 | 行数 | 耗时 |
|---|---|---|
| `page_bottom.cpp` | 1,847 | **10.1 s** |
| `page_dialogs.cpp` | 1,303 | **10.0 s** |
| `page_actions.cpp` | 3,309 | 9.9 s |
| `page_build.cpp` | 1,749 | 9.3 s |
| `page_sidebar.cpp` | 1,069 | 9.1 s |

原因：**每个都 `#include "page.hpp"`**（那个头本身 2,492 行、38 个 include）。
拆成 8 份等于把同一个 include 面付了 8 遍。**这个目录是“按行数拆文件”的反面教材。**

### 11.4 真正的账本：头的体重 × 它的传染面

`体重` = 只 `#include` 它的空 TU 的编译耗时（含传递闭包）。
`足迹` = 体重 × 直接包含它的 TU 数。

2026-11 实测前 10（本机）：

| 头文件 | 体重 | TU 数 | 足迹 |
|---|---|---|---|
| `st/core/log.hpp` | 2,039 ms | 61 | **124 s** |
| `st/raster/paint.hpp` | 1,616 ms | 68 | 110 s |
| `st/ui/text/text_port.hpp` | 2,213 ms | 49 | 108 s |
| `st/raster/canvas.hpp` | 2,140 ms | 49 | 105 s |
| `st/core/string.hpp` | 945 ms | 89 | 84 s |
| `st/core/fs.hpp` | 1,016 ms | 80 | 81 s |
| `st/ui/style/theme.hpp` | 1,712 ms | 37 | 63 s |
| `st/core/time.hpp` | 1,984 ms | 29 | 58 s |
| `st/ui/graphics/icon.hpp` | 2,012 ms | 25 | 50 s |
| `st/ui/text/line_layout.hpp` | 2,000 ms | 24 | 48 s |
| `st/ui/core/element.hpp` | 2,178 ms | 11 | **24 s** |

**两条判据**：
- 足迹大**且**体重小 → 无害（如 `string.hpp`），别动它。
- 足迹大**且**体重大 → 优先减体重（前向声明/拆胖），**不是**拆 .cpp。

> ⚠ `element.hpp`（1,990 → **1,759 行**，其中 1,605 行是类声明）只排第 11。
> 它是**职责设计**问题，不是编译效率问题——两件事分开谈，
> 别用「能提速」给重构找理由（那个理由不成立，一看数据就破）。
>
> 2026-11 已做的职责拆分（**理由是内聚性，不是提速**）：
> `HostFocus`（115 行嵌套类，11 个虚函数）与 `ChildViewProbe` 抽到 `st/ui/core/host_focus.hpp`。
> 真正的好处是合约层面：① 它**唯一实现方是 `UiRoot`**，却住在被 **78 个 TU** 包含的基类头里；
> ② 嵌套类**无法前向声明**（必须先有完整宿主类），所以不抽出去就永远只能钉在那里；
> ③ 改宿主能力不再触碰 UI 基类头。
>
> 同时把 `element.hpp` / `text_port.hpp` 的 `#include "st/raster/canvas.hpp"` 换成
> `st/raster/surface.hpp`——两者都只用 `raster::Surface&`（具名引用）。
> **端到端实测：全量 `--force` 构建 109 s → 101 s（−8 s / −7.3%）**。
> ⚠ 这是**单次对照**（改动前/后各一次 `--force`），且跨批次噪声很大（同一批 TU
> 三次扫描可差 50%）。方向与预期一致（减了传染），但幅度在噪声边缘——
> 不要引用成“稳定提速 7%”。

#### 口径 B：带 PCH（= 日常 `st build`）

**结论：PCH 精简在本仓没有证实收益（实测 −0.2%）。** 详见 `docs/BUILD_TEST_PERF.md` §7.4.2。

一个必须记住的测量陷阱：GCC 对 PCH 的匹配是**严格的**——创建与消费的标志集不一致就
**静默丢弃**（不报错、只是变慢）。手工拼 `g++ -I<pch> -include prefix.hpp` 几乎一定
触发它（缺 `NTDDI_VERSION` 等平台宏）。自查：加 `-Winvalid-pch`，应看到 `!` 而非 `x`。

正确做法：用 `tools/pch_trim_experiment.py`（它用**与消费端完全同一套标志**生成 PCH），
或直接看端到端 `st build --force` 墙钟。

| 口径（同一套标志，已验采纳） | 完整 PCH（38 头） | 中度 PCH（33 头） |
|---|---|---|
| 空 TU | 777 ms | 769 ms |
| 10 个真实 TU 合计 | 20,218 ms | 20,174 ms（**−0.2%**） |

为什么无收益：删掉的 `<regex>`/`<flat_map>`/`<mdspan>` 等本身不大；而真正贵的
`<format>`/`<filesystem>`/`<algorithm>` **被绝大多数 TU 真用到**，删了每个 TU 得自己解析，得不偿失。

⇒ 本仓 PCH 的内容（只收标准库、不收项目头）**已经接近合理**。提速方向不是减 PCH 头，而是：
减少 TU 数（共享对象缓存、避免无谓拆分）、调并行度与内存预算（见 `docs/BUILD_TEST_PERF.md` §3）。

> 本节曾记过一个“−14%”的结论——**那个是错的**（PCH 未被采纳）。修正过程完整保留在
> `docs/BUILD_TEST_PERF.md` §7.4.2，包含四次错误链。同一个指标换一个口径就能得出相反方向。

### 11.5 标准库单头的代价（**仅无 PCH 口径**，空 TU 基线 259 ms）

| 头 | 单独成本 |  | 头 | 单独成本 |
|---|---|---|---|---|
| `<chrono>` | **1,488 ms** |  | `<iostream>` | 1,205 ms |
| `<filesystem>` | **1,433 ms** |  | `<regex>` | 1,075 ms |
| `<thread>` | 1,272 ms |  | `<ranges>` | 845 ms |
| `<format>` | **1,209 ms** |  | `<string>` | 635 ms |

**但日常构建走 PCH（`-include st/pch.hpp`），这些头已经在 PCH 里，不重复付费。**
上表真正解释的是三件事：
1. 为什么**首轮自举**（无 PCH）那么慢；
2. 为什么下游工程不经本仓 PCH 而自行编译时慢；
3. 为什么 `time.hpp` 这种 66 行的头会有 1.98 s 体重。

> **不要拿上表去推“日常构建能省多少”**——那是 §11.4 口径 B 的问题，答案是「几乎不省」。
> 实测踩过：我一度按这张表去减 `log.hpp` 的 `<format>`、减 `time.hpp` 的 `<chrono>`，
> 而 `<format>` **本来就在 PCH 里**（PCH 包含 40 个标准库头，含 `<format>`/`<filesystem>`/`<regex>`）。
> `time.hpp` 减 `<chrono>` 仍值得（自举 + 下游 + 删了两个**全库零使用**的死别名），
> 但**不能当成“全库构建快了 74%”去汇报**。

### 11.6 拆文件的操作纪律（做之前逐条过）

1. **先量，别猜**：`py -3 tools/compile_eff.py --unit <源>`。看两行——`只 include`（拆的固定开销）
   与 `完整 -c -O1`。若 `只 include` 已经占了大头，拆它**必亏**。
2. **拆依赖，不拆行数**。新 TU 必须少 include 东西。做不到就别拆。
3. **拆完必须用实测说话**：全量并行墙钟 + 改公共头的增量耗时，写进 `docs/BUILD_TEST_PERF.md`。
   没变快就**回退**，不要留一个“看起来更整齐”的目录。
4. **`tests/` 下的 TU 不拆**：分片是按 TU 原子的，拆了会导致并行分片随机误伤
   （教训见 `docs/BACKLOG.md`「git_service 家族分片并行随机误伤」）。
5. **巨类另议**：C++ 类声明**不能跨头文件续写**，所以千行类不能“切成几个文件”。
   能做的只有两件：抽出**独立协作类**（如把 `HostFocus` 从前置宿主类里拿出去）、
   把**可选状态**收到单独头里（`unique_ptr<State>` 只需前向声明）。
   改成 mixin/CRTP 拆类会动到全部 66+ 组件与虚表布局——收益/风险比很差，不做。

### 11.7 三份实测审计：为什么这三个“超大 .cpp”**不该拆**

工具：`py -3 tools/tu_split_audit.py <源>`。判据：净成本 = N × include 固定开销
+ 实现体/N + 拆函数惩罚（小函数让 `-O1` 慢 20%，取下沿）。

| 文件 | 行数 | 空 TU | 只 include | 完整 -O1 | **实现体占比** | 拆 2 份 | 拆 3 份 |
|---|---|---|---|---|---|---|---|
| `platform_d3d11.cpp` | 6,610 | 252 ms | **5,045 ms** | 5,678 ms | **11%** | **+4,792 ms** | +9,710 ms |
| `platform_win32.cpp` | 4,252 | 257 ms | **5,112 ms** | 5,565 ms | **8%** | **+4,931 ms** | +9,952 ms |
| `pkg/build.cpp` | 4,669 | 261 ms | 2,531 ms | 3,761 ms | 33% | **+2,039 ms** | +4,324 ms |

**读法**：`platform_d3d11.cpp` 的 6,610 行代码只值 **633 ms（11%）**，
而它的 27 个 include 值 **4,793 ms（89%）**。拆它 = 把 4,793 ms 再付一遍，
换来的是把一个 633 ms 的实现切成两半——**净亏 4.8 秒**。

#### 谁在拖后腿（逐个 include 的单独成本）

| 文件 | 罪魅 |
|---|---|
| `d3d11.cpp` | `windows.h` 2,402 ms · `d3d11.h` 2,227 ms · `dxgi.h` 2,203 ms |
| `win32.cpp` | `dwmapi.h` 2,041 ms · `windows.h` 2,006 ms · `shell.hpp` 1,803 ms |
| `build.cpp` | `thread_pool.hpp` 1,926 ms · `<thread>` 1,537 ms · `log.hpp` 1,450 ms |

这些全是**平台头/系统头**，而 `CONVENTIONS` §10 要求它们**只能出现在 `platform_*` 里**
——所以“把这个 include 移出去”在架构上是**不允许**的。这是一个真实的两难，正确答案是承认它。

#### 所以正确的做法是什么

1. **不拆**。这三个文件的“大”是**必需的聚合**（一个平台后端的完整实现），不是设计失误。
2. 真要提速，唯一不亏的方向是**减少并行关键路径上的等待**：
   这三个 TU 本来已经是并行的，拆了反而多两份同样慢的活。
3. **接受 6,610 行 ≠ 问题**这个结论。`L20` 对它们报的是“信号”不是“缺陷”。

> 这一节的结论是：**用户最初提的“按行数拆大文件”在这个仓库里不成立**。
> 不是拆分没用，而是这三个具体的文件拆了必亏——
> 而真正该拆的地方（传染面广的**头文件**）与行数无关。

#### 附：应用层同样结论（`apps/gbcode`）

| 文件 | 行数 | 只 include | 完整 -O1 | 实现体占比 | 拆 2 份 |
|---|---|---|---|---|---|
| `page_actions.cpp` | 3,309 | **5,580 ms** | 6,504 ms | **14%** | **+5,210 ms** |
| `page.hpp`（头） | 2,492 | 4,702 ms | 5,641 ms | 17% | +4,326 ms |

`page_actions.cpp` 的 include 面里，**单个 `page.hpp` 就占 5,107 ms**（占固定开销的 96%）。
这就是为什么该目录“已拆 8 个文件、每个都 9~10 s”——**它们都在付同一笔账**。

`page.hpp` 里最贵的几个（各自单独成本）：`markdown_view.hpp` 3,311 ms、
`slow_content.hpp` 2,917 ms、`lsp_bridge.hpp` 2,893 ms、`terminal.hpp` 2,662 ms。

#### 已做：`page.hpp` 拆依赖（2026-11，**端到端实测 −12.5%**）

做法：把 14 个在 `page.hpp` 里**零使用或只用指针**的组件头移出去，按“谁用谁付”落位。

| 类型 | 处置 |
|---|---|
| 只用指针（`MarkdownView*`/`Terminal*`/`WindowFrame*`） | `page.hpp` 里**前向声明** |
| `page.hpp` 零使用（`slow_content`/`file_dialog`/`tabs`/`split_view`/`tree`/`list`/`icon`/`completion_popup`） | 移到真正用的那个 `page_*.cpp` |

**端到端对照**（`st build gbcode --profile quick --force`，改动前后各一次）：

| | 编译段 | 总墙钟 |
|---|---|---|
| 改动前 | 1m58s | **128 s** |
| 改动后 | 1m43s | **112 s** |
| 差 | **−15 s** | **−16 s（−12.5%）** |

`page.hpp` 自身固定开销：**4,457 → 4,291 ms**（只降 166 ms，因为最重的 `dsl.hpp`/`lsp_bridge.hpp`
是 `page.hpp` 真正需要的）。真正的收益来自**六个 `page_*.cpp` 不再各付 14 个头**。

> ⚠ 一个踩过的坑（真缺陷，已记入注释）：在 `namespace gbcode_ui` 内前向声明
> `class Terminal;` 会声明出 `gbcode_ui::Terminal`，它**遮蔽** `st::ui::Terminal`
>（因为 `using namespace st::ui`），于是 .cpp 里 `Terminal*` 指向一个永不完整的类型，
> 报 `invalid use of incomplete type 'class gbcode_ui::Terminal'`。
> **前向声明必须写在 `namespace gbcode_ui` 外面（放进 `namespace st::ui`）。**

### 11.8 判据表（可执行，不靠记忆）

| 监测量 | 阀值 | 含义 / 该做什么 |
|---|---|---|
| 单文件行数 | .cpp >1500 / .hpp >600 | **仅信号**（`st lint` L20，提示级）。**不是缺陷** |
| **实现体占比**（完整 − 只 include） | <25% | **不允许拆**：拆了必亏（三个平台文件全是 8~11%） |
| 实现体占比 | >50% 且单调函数 | 也不建议拆（小函数让 `-O1` 慢 20~34%） |
| 头文件被包含 TU 数 | >50 | “传染头”：只放声明，不得带重依赖 |
| 头文件体重（不带 PCH） | >2 s | 只影响自举与下游工程，**不影响日常构建** |

**执行方式**：行数阈值由 `st lint` L20 报（提示级）；其余靠工具量：

```bash
py -3 tools/tu_cost.py scan        # 全库 TU 耗时 + 头传染数
py -3 tools/tu_cost.py headers     # 头体重 × 传染面
py -3 tools/tu_split_audit.py <源>  # 单文件：include 明细 + 拆分盈亏平衡
```

> **一句话总结本节**：先量「实现体占比」与「include 固定开销」两个数。
> 固定开销大、实现体小 ⇒ **不拆**；固定开销小、实现体大且多簇 ⇒ 才有讨论余地。
> 行数从来不是判据。
