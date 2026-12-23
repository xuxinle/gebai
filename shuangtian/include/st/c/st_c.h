#pragma once

/* ════════════════════════════════════════════════════════════════════════════
 * 霜天跨语言 C ABI —— `st-c/1`
 *
 * 目标：让 Python / Node / C# / Go / Java / Rust 在**进程内**驱动霜天框架。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 六条铁律（违反任何一条这套方案就退化，改之前先读 DESIGN 文档）
 * ────────────────────────────────────────────────────────────────────────────
 *   1. 只有 C 类型。`std::string`/`std::vector`/`std::function`/模板**一律不跨边界**。
 *   2. 句柄化，禁止裸指针。句柄带**代数**：元素被销毁后旧句柄返回 ST_ERR_DEAD_HANDLE，
 *      而不是野指针崩溃。（实测教训：裸指针被调用方 GC 误回收时崩在 C++ 里没有线索）
 *   3. 返回码 + `st_last_error()`，**绝不跨语言抛异常**（C++ 异常穿过 C ABI 是 UB）。
 *   4. **加组件不改 ABI**：通用操作 + JSON 属性。84 个组件、1830 个属性槽，
 *      逐个映射不可能；类型名与属性名走 JSON，加组件零 ABI 变更。
 *   5. UI 走 XML/JSON（走组件注册表），语言侧**不需要知道组件名单**。
 *   6. 主循环由**调用方语言**拥有（start/tick/should_quit）。这样线程亲和自动成立，
 *      且不与各语言自己的事件循环（libuv / asyncio / SynchronizationContext）打架。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 线程模型（每语言都必须遵守，实测各国差异很大）
 * ────────────────────────────────────────────────────────────────────────────
 *   · `st_app_create` / `st_app_start` / `st_app_tick` / `st_app_destroy`
 *     必须在**同一条线程**上调用（通常是语言的主线程）。
 *   · 这条线程会被标记为 UI 线程；霜天的窗口消息、绘制、事件派发都在它上面。
 *   · **Go 必须 `runtime.LockOSThread()`**：否则 Go 调度器会在任意时刻把 goroutine
 *     换到另一条 OS 线程，霜天主循环随即静默挂死（实测等 30 秒无进展）。
 *   · Java 必须在 main 线程（或任何固定线程）上跑主循环；不要混用 AWT 的 EDT。
 *   · Node 建议用 setInterval 驱动 tick，避免同步死循环阻塞 libuv。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 字符串约定
 * ────────────────────────────────────────────────────────────────────────────
 *   · 输入一律 UTF-8 的 `const char*`（以 NUL 结尾）。
 *   · 输出走「写进调用方缓冲」模式：`(char* out, int cap)`，返回**所需长度**
 *     （不含 NUL）。`cap` 不足时数据被截断但返回真长度，调用方据此重试。
 *     返回负数 = 错误（用 `st_last_error()` 取详情）。
 *   · `st_last_error()` 返回**线程局部**静态缓冲，不要 free，下次调用会被覆盖。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 内存所有权（谁申请谁释放，没有例外）
 * ────────────────────────────────────────────────────────────────────────────
 *   · `st_app_create` / `st_build_xml*` / `st_element_create` / `st_element_find*`
 *     返回的句柄由调用方负责：要么交给 `st_set_root` / `st_element_add_child`
 *     转移所有权给树，要么 `st_element_release` 显式释放。
 *   · 一旦交给树，句柄变为「受树管理」；树销毁后自动失效（代数 +1）。
 *   · `st_app_destroy` 释放整个应用（包括它拥有的全部元素）。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ══════════════════════════════════════════════════════════════════════════
 * 版本
 * ══════════════════════════════════════════════════════════════════════════ */

/* 人类可读版本串，如 "st-c/1.0.0"。 */
const char* st_version(void);

/* ABI 整数版本。绑定侧**必须**在启动时校验：主版本不同即拒绝工作。
 * 编码：major * 10000 + minor * 100 + patch。
 * 新增函数只升 minor；改签名/删函数必须升 major。 */
int st_abi_version(void);

/* ══════════════════════════════════════════════════════════════════════════
 * 错误
 * ══════════════════════════════════════════════════════════════════════════ */

/* 错误码（返回码用负数，0 = 成功） */
enum {
  ST_OK = 0,
  ST_ERR_ARG = -1,           /* 参数非法（空指针/非法枚举/越界） */
  ST_ERR_STATE = -2,         /* 状态不对（未 start 就 tick / 重复 start） */
  ST_ERR_HANDLE = -3,        /* 句柄不认识（从未发放 / 已 release） */
  ST_ERR_DEAD_HANDLE = -4,   /* 句柄曾经有效，但对象已销毁（代数不匹配） */
  ST_ERR_OWNED = -5,         /* 句柄已交给树，不该再当独立对象用 */
  ST_ERR_NOT_FOUND = -6,     /* 选择器/元素/属性没找到 */
  ST_ERR_BUFFER = -7,        /* 输出缓冲不足（返回值为所需长度，可重试） */
  ST_ERR_JSON = -8,          /* JSON 解析失败 */
  ST_ERR_INTERNAL = -9,      /* C++ 侧异常（详情见 st_last_error） */
  ST_ERR_UNSUPPORTED = -10,  /* 本构建不支持该能力 */
  ST_ERR_BUSY = -11,         /* 已有实例/资源占用 */
};

/* 最近一次失败的详情（线程局部）。空串 = 没失败过。**不要 free**。 */
const char* st_last_error(void);

/* 清空本线程的 last_error。 */
void st_clear_error(void);

/* 错误码 → 稳定短名（"arg" / "handle" / "dead_handle" …）。
 * 绑定侧用它做异常类型/错误枚举，**不要**拿码值硬编码。 */
const char* st_error_name(int code);

/* ══════════════════════════════════════════════════════════════════════════
 * 应用生命周期（铁律 6：主循环归调用方语言）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 不透明句柄。0/NULL = 非法。 */
typedef struct st_app_t* st_app;
typedef struct st_element_t* st_element;

/* 建应用（尚未启动）。
 * options_json（可为 NULL）支持的键（其余键忽略，向前兼容）：
 *   {"width":1280,"height":720,"headless":false,"title":"…",
 *    "scale":0.0,"renderer":"","theme":"dark","enable_script":false,
 *    "fill_work_area":true,"decorations":false,"vsync":true}
 * 返回 NULL 时看 st_last_error()。 */
st_app st_app_create(const char* name, const char* version, const char* options_json);

/* 启动：建后端、装字体、开控制通道。
 * **必须在调用方语言的主线程上调用**，且此后整条主循环都在同一线程。
 * 重复调用返回 ST_OK（幂等）。 */
int st_app_start(st_app app);

/* 单步：处理事件 + 布局 + 绘制 + 上屏 + 保帧率。
 * 返回 >0 的帧序号。未 start 返回 ST_ERR_STATE。 */
int st_app_tick(st_app app);

/* 是否已请求退出（1=是，0=否）。NULL 句柄按 1 处理（安全侧）。 */
int st_app_should_quit(st_app app);

/* 请求退出。也可由控制通道/app.quit/关窗触发。 */
void st_app_request_quit(st_app app);

/* 销毁。幂等。传 NULL 安全。
 * 注意：它会连同整棵树、控制通道、字体缓存一起释放。 */
void st_app_destroy(st_app app);

/* ── 诊断 ── */

/* 已跑帧数。 */
int st_app_frames(st_app app);

/* 运行时指标（JSON）。字段见 control::Metrics 的 to_json。 */
int st_app_metrics(st_app app, char* out, int cap);

/* 控制通道端口（未启动 = 0）。 */
int st_app_control_port(st_app app);

/* 是否无头模式（1/0）。 */
int st_app_headless(st_app app);

/* ══════════════════════════════════════════════════════════════════════════
 * 界面构建（铁律 4+5：走 XML / 注册表，语言侧不需要组件名单）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 从 XML 文本建整棵树。
 * 84 个组件全部可用（内部走 component_registry）。
 * report（可为 NULL）写入建树诊断 JSON：
 *   {"unknown_tags":[…],"unknown_attributes":[…],"ineffective_attributes":[…],
 *    "parse_warning":"…","elements":N,"clean":true}
 * 返回 NULL 时看 st_last_error()。 */
st_element st_build_xml(st_app app, const char* xml_utf8, char* report, int cap);

/* 从 XML 文件建树（诊断同上）。 */
st_element st_build_xml_file(st_app app, const char* path_utf8, char* report, int cap);

/* 设根内容。所有权转移给应用（原根被替换并销毁）。
 * root 传 NULL = 清空界面。 */
int st_set_root(st_app app, st_element root);

/* 按类型名动态建单个元素（走同一注册表，加组件不改 ABI）。
 * props_json（可为 NULL）是初始属性，如 {"text":"hi","size":"lg"}。 */
st_element st_element_create(st_app app, const char* type_name, const char* props_json);

/* 把 child 挂到 parent 下（parent=NULL 表示挂到根内容）。
 * 所有权转移给树。 */
int st_element_add_child(st_element parent, st_element child);

/* 从树上摘下并销毁 child（若挂着）。 */
int st_element_remove_child(st_element parent, st_element child);

/* 显式释放一个**尚未交给树**的句柄。已交给树 → ST_ERR_OWNED。 */
int st_element_release(st_element element);

/* ══════════════════════════════════════════════════════════════════════════
 * 元素操作（与 C++ 侧 ui::actions 一一对应，语义不多不少）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 元素快照 JSON：{id,type,role,bounds:{x,y,width,height},text,value,visible,enabled,props:{…}} */
int st_element_get(st_element element, char* out, int cap);

/* 批量设属性。props_json 形如 {"text":"保存","enabled":true}。
 * changed / rejected 两个出参可为 NULL：
 *   changed  → JSON 数组，实际生效的属性名
 *   rejected → JSON 数组，[{name,reason}]，reason ∈ unknown_name/invalid_value/unfocusable
 * 旧的「changed 与 rejected 对偶」语义沿用 C++ 侧实现，不重新发明。 */
int st_element_set(st_element element, const char* props_json,
                   char* changed, int cap_changed,
                   char* rejected, int cap_rejected);

/* 触发动作：click / dblclick / focus / blur / toggle / select / submit /
 *           scroll_to / open / close / animate
 * 返回 ST_OK 表示已派发；动作是否被元素处理请看 st_element_invoke_handled。 */
int st_element_invoke(st_element element, const char* action, const char* argument);

/* 同上，但把「元素是否真的处理了」写进 *handled（1/0）。
 * 为何单开：霜天的口径是 handled 才是权威答复——只回 ok 会让"没发生"看着像"发生了"。 */
int st_element_invoke_handled(st_element element, const char* action, const char* argument,
                              int* handled);

/* 按选择器找首个元素（语法见 DESIGN §6.3：#id / Type / Type[attr=v] / :state）。
 * 找不到返回 NULL 且 st_last_error 为空（"没找到"不是错误）。 */
st_element st_element_find(st_app app, const char* selector);

/* 按选择器找全部，最多写 cap 个句柄进 out（返回**命中总数**，可能 > cap）。
 * 写进 out 的句柄由调用方负责释放/交给树。 */
int st_element_find_all(st_app app, const char* selector, st_element* out, int cap);

/* 读纯文本（便捷函数，等价于 get 后取 text 字段）。 */
int st_element_text(st_element element, char* out, int cap);

/* 属性名清单（JSON 数组）。含该元素支持的全部可写名。 */
int st_element_property_names(st_element element, char* out, int cap);

/* 属性强类型描述（JSON 数组）。
 * 形如 [{"name":"value","type":"number","min":0,"max":1,"step":0.01,"summary":"当前值"}]
 * ⚠ 实测只有 44/84 组件提供了 schema，其余返回空数组——这不是错误。 */
int st_element_property_schema(st_element element, char* out, int cap);

/* 句柄是否仍有效（1=有效，0=已失效）。**不解引用**，可安全用于销毁后探查。 */
int st_element_is_alive(st_element element);

/* 元素的类型名（"Text"/"Button"…）。 */
int st_element_type(st_element element, char* out, int cap);

/* 设置元素 id（选择器 `#xxx` 的定位依据）。
 *
 * 为何单开一个函数而不用 `st_element_set({"id":…})`：
 * `id` 不是 `property_names()` 里的属性（它是**身份**，不是样式/内容），
 * 所以 `apply_properties` 会把它归到 `rejected[].reason=unknown_name`。
 * 但各语言绑定都必须能设 id（否则动态建的元素无法再定位），
 * 故在 ABI 上开一个显式入口——**不是**给 ABI 开先例把每个字段都做成函数，
 * 而是“id 不是属性”这个事实本身就要求另一条路径。 */
int st_element_set_id(st_element element, const char* id_utf8);

/* 读元素的 id（没设过返回空串）。 */
int st_element_get_id(st_element element, char* out, int cap);

/* ══════════════════════════════════════════════════════════════════════════
 * 组件自省（支撑绑定自动生成与运行时校验）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 全部可用组件类型名（JSON 数组，已排序）。实测 84 个。 */
int st_component_list(char* out, int cap);

/* 某类型的属性名清单（JSON 数组）。类型不存在返回 ST_ERR_NOT_FOUND。 */
int st_component_properties(const char* type_name, char* out, int cap);

/* 某类型的强类型 schema（JSON 数组；未提供 schema 的组件返回空数组）。 */
int st_component_schema(const char* type_name, char* out, int cap);

/* ══════════════════════════════════════════════════════════════════════════
 * 事件（第一版：轮询，不做跨语言回调）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 取一批待处理事件（JSON 数组），并清空队列。
 * 形如：[{"kind":"click","id":"save"},{"kind":"input","id":"name","text":"ab"}]
 * 主循环每帧调一次即可（实测 277 ns 量级）。
 * ⚠ 第一版不做函数指针回调：那等于「函数指针 + 线程亲和」双重复杂度，
 *   而轮询已足够（60fps 下每帧一次）。需要回调时再加，届时回调只在 tick 内触发。 */
int st_events_poll(st_app app, char* out, int cap);

/* 订阅/取消订阅事件种类（JSON 数组，如 ["click","input"]）。空数组 = 全部。 */
int st_events_subscribe(st_app app, const char* kinds_json);

/* 元素级事件绑定（JS 侧处理器 id；由脚本层实现，第一版返回 ST_ERR_UNSUPPORTED）。 */
int st_element_on(st_element element, const char* event, const char* handler_id);
int st_element_off(st_element element, const char* event);

/* ══════════════════════════════════════════════════════════════════════════
 * 主题与截图
 * ══════════════════════════════════════════════════════════════════════════ */

/* 当前主题完整快照（JSON，含 tokens）。 */
int st_theme_get(st_app app, char* out, int cap);

/* 稀疏覆盖主题 token（JSON）。形如 {"color.bg":"#111","font.base":15} */
int st_theme_set(st_app app, const char* patch_json);

/* 切主题模式：mode = "light" / "dark" / "toggle"。 */
int st_theme_mode(st_app app, const char* mode);

/* 截图到文件（PNG）。args_json 可指定 {"id":"…"} 或 {"region":{x,y,width,height}}
 * 或 {"scale":2.0}；NULL = 全屏。
 * 返回实际写入的路径长度；路径写进 out_path。 */
int st_capture(st_app app, const char* args_json, char* out_path, int cap);

/* 区域截图的便捷签名（逻辑像素）。 */
int st_capture_region(st_app app, int x, int y, int width, int height,
                      char* out_path, int cap);

/* 截图并取 FNV-1a 64 哈希（「画面变了没有」的快速判定；不需要落盘）。
 * 哈希以 16 进制字符串写进 out。 */
int st_capture_hash(st_app app, const char* args_json, char* out, int cap);

/* ══════════════════════════════════════════════════════════════════════════
 * 脚本桥（可选能力：让宿主语言把业务函数暴露给 JS）
 * ══════════════════════════════════════════════════════════════════════════ */

/* 求值一段 JS，返回最后一条表达式的值（JSON）。需 enable_script。 */
int st_script_eval(st_app app, const char* code, char* out, int cap);

/* 调用脚本里的全局函数（args_json 是参数数组）。 */
int st_script_call(st_app app, const char* function, const char* args_json,
                   char* out, int cap);

/* 读脚本侧 state（JSON）。 */
int st_script_state(st_app app, char* out, int cap);

/* 合并写脚本侧 state（JSON）。 */
int st_script_set_state(st_app app, const char* patch_json);

/* 泵一轮 Promise 微任务（异步回调不会自己跑；主循环每帧调一次）。 */
int st_script_pump(st_app app);

/* 暴露一个宿主函数给 JS（脚本里以 `app.host.<name>(...)` 调用）。
 *
 * 返回 1 = 本版本支持真正的跨语言回调（见下方 `st_app_set_callback`）；
 * 返回 0 = 不支持（旧版行为，调用方应退回「事件轮询 + st_script_call」）。 */
int st_script_expose_supported(void);

/* ══════════════════════════════════════════════════════════════════════════
 * 跨语言回调（sync callbacks）
 * ══════════════════════════════════════════════════════════════════════════
 *
 * ## 只有注册过的函数会被回调，不做全量轮询
 *
 * 宿主调 `st_app_set_callback(app, "fs.read", fn, user)` 登记一个名字之后，
 * JS 里 `app.host.fs.read(...)` 会**同步**调到 `fn` 并拿到返回值。
 * 没注册的名字在 JS 侧本来就不可见（`TypeError: not a function`），
 * 所以不存在「未注册函数也被轮询」的情形。
 *
 * ## 回调签名：纯 C 类型（铁律 1）
 *
 *   typedef const char* (*st_callback_fn)(const char* name,
 *                                         const char* args_json,
 *                                         void* user);
 *
 * · `name`：宿主注册时的名字（带命名空间，如 "fs.read"）
 * · `args_json`：JS 传入的参数，**JSON 数组**
 * · `user`：宿主注册时传的 user 指针，原样回传
 * · 返回：JSON 文本，**所有权归宿主**。C 侧用完立即拷贝，不 free
 *   （避免跨 allocator 释放：Windows 上 DLL 与 EXE 可能各有 CRT）。
 *   返回 NULL 视作返回 `null`。
 *
 * ## 线程：回调在霜天的 UI 线程（主循环线程）上同步执行
 *
 * 这意味着宿主若在别的线程调 `st_app_tick`，回调就在那条线程上。
 * 各语言封装负责保证「宿主代码能在那条线程上跑」：
 *   · Go：Start() 已 LockOSThread；
 *   · C#/Java：调用方在 `start()` 的同一线程上跑主循环（封装层校验）；
 *   · Node：koffi 从 C 线程回调 JS 需实测（不成立时该语言降级为轮询）。
 *
 * ## 异常绝不穿 C ABI（铁律 3）
 *
 * C 侧对回调整体 `try/catch(...)` 包住，异常转成 `{"_error":"..."}` 返回，
 * JS 侧表现为抛出。宿主函数里**不要**调 `st_app_destroy` —— 那是未定义行为，
 * 会被标志位拦下并返回错误。
 */

typedef const char* (*st_callback_fn)(const char* name, const char* args_json, void* user);

/* 供需要「非 const 参数」的绑定使用（如 Go 的 cgo //export：它总是生成
 * `char* f(char*, char*, void*)`，而 C 不允许 const 与非 const 签名共存）。
 *
 * 语义完全相同（C 侧只读这两个串），仅参数定符不同。
 * 用法：绑定层把它自己的函数指针 cast 成这个类型再传给 st_app_set_callback。 */
typedef const char* (*st_callback_fn_mut)(char* name, char* args_json, void* user);

/* 登记（或替换）一个可被 JS 调用的宿主函数。
 * `fn == NULL` 等价于 `st_app_remove_callback`。
 * 返回 ST_OK / ST_ERR_ARG / ST_ERR_STATE。 */
int st_app_set_callback(st_app app, const char* name, st_callback_fn fn, void* user);

/* 注销一个宿主函数。返回 ST_OK 或 ST_ERR_NOT_FOUND。 */
int st_app_remove_callback(st_app app, const char* name);

/* 列出已登记的回调名（JSON 数组，诊断与自测用）。 */
int st_app_callbacks_list(st_app app, char* out, int cap);

/* 回调当前是否正在执行（宿主可用它在回调里避免重入危险操作）。 */
int st_app_in_callback(st_app app);

/* ══════════════════════════════════════════════════════════════════════════
 * 自定义绘制（Canvas 组件）
 * ══════════════════════════════════════════════════════════════════════════
 *
 * ## 为什么要这一组
 *
 * 84 个内建组件盖不住所有需求：波形图、图表、甘特图、流程图、进度环……
 * 这些必须“自己画”。在 C++ 里写一个 `Element` 子类容易；但六个语言的使用者
 * 不能要求他们写 C++。`Canvas` 把这件事降级成“发一串绘制指令”。
 *
 * ## 为何是指令列表而不是跨语言 paint 回调
 *
 * 跨语言虚函数要在光栅化循环里**每帧每元素**被调用（一帧几十次）。
 * 不只是开销：宿主一旦在 paint 里分配内存/抛异常，会直接毁掉帧时间与稳定性。
 * 指令列表是**一次性提交**、C++ 侧自己消化。
 *
 * ## 指令形状（与 JS 的 `onPaint` 共用同一套）
 *
 * | op | 字段 |
 * |---|---|
 * | `clear` | `color` |
 * | `rect` | `x,y,w,h,fill,radius,stroke,width` |
 * | `circle` | `cx,cy,r,fill,stroke,width` |
 * | `line` | `x1,y1,x2,y2,stroke,width` |
 * | `polyline` | `points:[[x,y],…],stroke,width` |
 * | `polygon` | `points:[[x,y],…],fill,stroke,width` |
 * | `text` | `x,y,text,size,color,align` |
 *
 * 单条指令不合法时**跳过它并记录诊断**，不影响其余——
 * 一条笔误不该让整张图空白。
 */

/* 设置 canvas 的绘制指令（JSON 数组）。
 * `canvas` 必须是 Canvas 元素（其它类型返回 ST_ERR_ARG）。
 * 解析失败时**保留旧指令**并返回错误（把能正常显示的画面因为一次笔误清空是更坏的结果）。 */
int st_canvas_set_commands(st_element canvas, const char* commands_json);

/* 读回当前绘制指令（JSON 数组，自省与测试用）。 */
int st_canvas_get_commands(st_element canvas, char* out, int cap);

/* 标记 canvas 需要重绘（指令没变但外部数据变了时用；改了指令则自动标记）。 */
int st_canvas_invalidate(st_element canvas);

/* 取绘制诊断（跳过了哪几条指令、为什么）。JSON 数组，空数组 = 全部指令合法。 */
int st_canvas_diagnostics(st_element canvas, char* out, int cap);

/* 本帧实际画了多少条指令（确定性计数，供测试断言）。 */
int st_canvas_painted_count(st_element canvas);

/* ══════════════════════════════════════════════════════════════════════════
 * 底层控制面（快捷键 / DPI / 视口 / 焦点 / 命中 / 光标 / 无障碍）
 * ══════════════════════════════════════════════════════════════════════════
 *
 * 这组接口都是**纯参数化**的：不涉及回调、不涉及线程亲和、不需要拿 C++ 对象。
 * 它们是把“C++ 应用能做而六语言用户做不到”的那部分补齐。
 *
 * ## 快捷键
 *
 * `st_shortcut_register(app, "s", mods, name)` 登记 Ctrl+S。
 * 命中时**不会回调宿主的 C++ 函数**（那是跨语言回调的另一种形态）——
 * 而是推一条事件进 `st_events_poll`，`kind = "shortcut"`，`name` 是登记名。
 * 这样与已有的“事件轮询 + 分发器”同一套用法，不需要再学一套。
 */

/* 修饰键位标志（与 st_shortcut_register 的 mods 参数一致）。 */
#define ST_MOD_CTRL 1
#define ST_MOD_SHIFT 2
#define ST_MOD_ALT 4
#define ST_MOD_META 8

/* 注册全局快捷键。
 * `key`：主键（"s" / "F5" / "Escape" 等，大小写不敏感）。
 * `mods`：ST_MOD_* 的位组合（0 = 无修饰）。
 * `name`：登记名（事件里回传这个名，建议用业务语义如 "file.save"）。
 * 已存在同名同键时**替换**（后注册者优）。 */
int st_shortcut_register(st_app app, const char* key, int mods, const char* name);

/* 注销快捷键。返回 ST_ERR_NOT_FOUND 表示未登记录。 */
int st_shortcut_unregister(st_app app, const char* key, int mods);

/* 列出已注册的快捷键（JSON 数组：[{key,mods,name}]）。 */
int st_shortcut_list(st_app app, char* out, int cap);

/* 模拟触发一个快捷键（无头测试与自动化用）。返回 1 = 命中并处理。 */
int st_shortcut_simulate(st_app app, const char* key, int mods);

/* ── DPI / 视口 ── */

/* 设备缩放（DPI/96）。无头下为 1.0（除非显式设置过）。 */
int st_app_device_scale_x100(st_app app);

/* 设设备缩放（传 150 = 1.5 倍）。返回 ST_OK / ST_ERR_UNSUPPORTED。 */
int st_app_set_device_scale_x100(st_app app, int scale);

/* 缓冲倍率（每逻辑像素多少缓冲像素，×100）。与 device_scale 不等（高 DPI 上后者含系统缩放）。 */
int st_app_buffer_scale_x100(st_app app);

/* 视口尺寸（逻辑像素，JSON：{"width":W,"height":H}）。 */
int st_app_viewport(st_app app, char* out, int cap);

/* 工作区尺寸（逻辑像素，JSON；无头下 = 视口）。 */
int st_app_work_area(st_app app, char* out, int cap);

/* ── 焦点 ── */

/* 设键盘焦点。返回 1 = 已应用；0 = 元素不可聚焦（焦点不变）。
 * `element` 传 NULL = 清除焦点。 */
int st_element_focus(st_element element);

/* 该元素当前是否持有键盘焦点。 */
int st_element_is_focused(st_element element);

/* 该元素能否接受焦点（只是读 `focusable()`，不做任何状态变更）。 */
int st_element_is_focusable(st_element element);

/* 当前持有焦点的元素 id（无 = 空串）。 */
int st_app_focused_id(st_app app, char* out, int cap);

/* ── 命中测试 / 几何 ── */

/* 屏幕坐标（逻辑像素）处最内层命中的元素 id。未命中 = 空串。 */
int st_app_hit_test(st_app app, int x, int y, char* out, int cap);

/* 元素在窗口中的矩形（逻辑像素，JSON：{x,y,width,height}）。 */
int st_element_bounds(st_element element, char* out, int cap);

/* ── 光标 ── */

/* 元素在该点应显示的光标语义名（"arrow"/"hand"/"text"/…）。
 * x/y 传 INT_MIN 表示“用元素中心点”。 */
int st_element_cursor_at(st_element element, int x, int y, char* out, int cap);

/* ── 无障碍 ──
 *
 * Canvas 这类自绘控件的内容对读屏不可见，需要语义描述补上。
 * `canvas 的 label` 就走这条路径（见 `st_element_semantics`）。
 */

/* 元素的无障碍语义（JSON：{role,text,value,flags:{visible,enabled,focused,…}}）。 */
int st_element_semantics(st_element element, char* out, int cap);

/* 设置元素的无障碍描述文本（读屏念的那句话）。 */
int st_element_set_semantics_text(st_element element, const char* text);

/* 整棵界面树的语义快照（JSON 数组，供无障碍工具与自动化使用）。 */
int st_app_semantics_tree(st_app app, char* out, int cap);

/* ══════════════════════════════════════════════════════════════════════════
 * WebView（可选能力：嵌入可编程浏览器）
 * ══════════════════════════════════════════════════════════════════════════
 *
 * ## 为何这组要「如实上报不支持」而不是静默降级
 *
 * WebView 依赖 Win32 + WebView2 Runtime，**无头 / 非 Windows / 未装 Runtime 时不具备**。
 * 而「嵌了浏览器但显示空白」是最难查的一类故障——调用方会去怀疑 HTML、
 * 怀疑路径、怀疑 CSP，却想不到是 Runtime 没装。
 *
 * 所以先问 st_webview_supported()，不支持时用
 * st_webview_unsupported_reason() 拿一句人话。
 *
 * ## 与 child_view 的分工
 *
 * child_view 是「把别人的窗口摆进来」（贴别人的 HWND）；
 * 这个是**自己拥有**一个可导航 / 执行脚本 / 双向消息的浏览器。
 */

/* 本应用能否嵌入 WebView（无头 / 非 Windows / 未装 Runtime 时为 0，如实上报）。 */
int st_webview_supported(st_app app);

/* 不支持时的人话原因（"没装 WebView2 Runtime" / "非 Windows" / "应用未启动"）。 */
int st_webview_unsupported_reason(st_app app, char* out, int cap);

/* 在当前窗口内创建 WebView。
 * bounds_json 形如 {"x":0,"y":0,"width":800,"height":600}；NULL = 铺满整窗。 */
int st_webview_create(st_app app, const char* bounds_json);

/* 销毁 WebView。 */
int st_webview_destroy(st_app app);

/* 导航到一个 URL。 */
int st_webview_navigate(st_app app, const char* url);

/* 直接装载一段 HTML 文本（无需起服务器）。 */
int st_webview_load_html(st_app app, const char* html);

/* 在页面里执行一段 JS。 */
int st_webview_execute_script(st_app app, const char* script);

/* 向页面发一条消息（页面侧监听 message 事件）。 */
int st_webview_post_message(st_app app, const char* text);

/* 导航控制。 */
int st_webview_reload(st_app app);
int st_webview_stop(st_app app);
int st_webview_go_back(st_app app);
int st_webview_go_forward(st_app app);

/* 缩放（100 = 100%）。 */
int st_webview_set_zoom(st_app app, int zoom_x100);

/* 取 WebView 状态（JSON：{supported, url, loading, can_go_back, can_go_forward, ...}）。 */
int st_webview_state(st_app app, char* out, int cap);

/* ══════════════════════════════════════════════════════════════════════════
 * 多窗口
 * ══════════════════════════════════════════════════════════════════════════
 *
 * ## 为什么是一个 App 管多个窗口，而不是"同进程建多个 App"
 *
 * 实测确认多 App 能工作（各自的 HWND、界面树、事件队列互不干扰）。
 * 但它有三个实际代价：
 *
 *   1. 每个 App 跑一遍完整后端初始化（注册窗口类、探测 GPU、加载字体表、
 *      起控制通道端口）——开第 N 个窗口要付一次完整启动开销；
 *   2. 事件循环变成 N 个 tick() 的轮询，宿主要自己处理"哪个窗口要关"；
 *   3. 共享状态立刻分裂：主题、字体缩放、快捷键表、DPI 都是应用级的，
 *      多 App 就变成多份互不相认的配置。
 *
 * 所以这里做的是「一个 App 管多个窗口」：共享后端上下文与主题，
 * 各自持有一棵界面树。st_app_tick 一次驱动**全部**窗口
 * （同一次调用里按序布局 + 绘制 + 送显），宿主循环仍是
 * `while (running) st_app_tick(app);` 一行。
 *
 * 多 App 仍然可用，留给"要完全隔离"的场景（如并排对比两个版本）。
 *
 * ## 窗口句柄的获取顺序
 *
 * 主窗口的 id 恒为 `"main"`（`st_app_tick` 作用于它，行为与以前完全一致）。
 * 子窗口用 `st_window_create` 返回的 id 寻址。
 */

/* 当前存在的窗口数（含主窗口，所以恒 >= 1）。 */
int st_window_count(st_app app);

/* 列出全部窗口的 id（JSON 数组文本，主窗口在首位）。 */
int st_window_list(st_app app, char* out, int cap);

/* 创建一个子窗口。`options_json` 形如
 *   {"id":"palette","title":"调色板","width":320,"height":240,
 *    "x":100,"y":100,"resizable":true,"decorations":true}
 * `id` 必须唯一且非空；省缺时自动生成 "win-N"。
 * 返回的 id 通过 `out` 回传（便于调用方用自动生成的名字）。 */
int st_window_create(st_app app, const char* options_json, char* out, int cap);

/* 关闭并销毁子窗口（主窗口不可销毁，返回 ST_ERR_ARG）。 */
int st_window_destroy(st_app app, const char* window_id);

/* 给子窗口设界面树。root 为 NULL 时清空。 */
int st_window_set_root(st_app app, const char* window_id, st_element root);

/* 返回指针形态的窗口内查找。找不到 = NULL（不是错误）。
 *
 * 为何除了 st_window_find 还要这个：某些 FFI 桥（如 Node 的 koffi 3.x）
 * 对 `void**` 出参的写入需要额外类型推断提示，写不对时会**静默留空**
 * 且不报错——症状是"set_root 成功但 find 返回 null"，排查成本极高。
 * 返回指针的形态没有这个问题，各语言优先用它。
 */
st_element st_window_find_ptr(st_app app, const char* window_id, const char* selector);

/* 按选择器在指定窗口里找元素（`"main"` = 主窗口）。 */
int st_window_find(st_app app, const char* window_id, const char* selector, st_element* out);

/* 用 XML 在指定窗口里建树。 */
int st_window_build_xml(st_app app, const char* window_id, const char* xml,
                        char* report_out, int report_cap, st_element* out);

/* 窗口可见性 / 位置 / 尺寸 / 标题。 */
int st_window_show(st_app app, const char* window_id);
int st_window_hide(st_app app, const char* window_id);
int st_window_set_title(st_app app, const char* window_id, const char* title);
int st_window_set_bounds(st_app app, const char* window_id, int x, int y, int width, int height);

/* 窗口状态（JSON：{id, title, visible, focused, width, height, x, y}）。 */
int st_window_state(st_app app, const char* window_id, char* out, int cap);

/* 截指定窗口的图（返回文件路径）。 */
int st_window_capture(st_app app, const char* window_id, const char* args_json,
                      char* out, int cap);

/* 该窗口是否请求关闭（宿主循环据此收尾）。 */
int st_window_close_requested(st_app app, const char* window_id);

/* 当前有键盘焦点的窗口 id（无 = 空串）。 */
int st_window_focused(st_app app, char* out, int cap);

#ifdef __cplusplus
}  /* extern "C" */
#endif
