// 霜天跨语言 C ABI 实现（`st-c/1`）
//
// 设计约束见 include/st/c/st_c.h 的文件头（六条铁律）。本文件只做三件事：
//   1. 把 C++ 类型**全部**收在这个翻译单元内部，一个都不外泄；
//   2. 每个入口都 try/catch 兜底（异常穿过 C ABI 是 UB）；
//   3. 句柄带代数，对象销毁后旧句柄返回 ST_ERR_DEAD_HANDLE 而不是野指针崩溃。

#include "st/c/st_c.h"

#include "st/app/app.hpp"
#include "st/core/json.hpp"
#include "st/core/time.hpp"
#include "st/core/thread_role.hpp"
#include "st/ui/core/actions.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/property_schema.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/components/all.hpp"
#include "st/ui/components/basic/canvas.hpp"      // import_all_components
#include "st/ui/dsl/script_bridge.hpp"
#include "st/ui/dsl/script_host.hpp"
#include "st/ui/dsl/xml_ui.hpp"
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

// ════════════════════════════════════════════════════════════════════════════
// 错误（线程局部）
// ════════════════════════════════════════════════════════════════════════════

thread_local std::string t_last_error;

void set_error(std::string message) { t_last_error = std::move(message); }
void clear_error() { t_last_error.clear(); }

}  // namespace

// ════════════════════════════════════════════════════════════════════════════
// 句柄表（铁律 2：句柄化 + 代数）
// ════════════════════════════════════════════════════════════════════════════
//
// 为什么需要"代数"（generation）：
//   地址会被重用。若句柄只存指针，元素 A 被销毁、元素 B 恰好分配到同一地址，
//   旧句柄就会静默地指向 B——比崩溃更糟（数据写到不该写的地方）。
//   每个槽位带一个代数，句柄 = (槽位索引, 代数)；
//   槽位被释放时代数 +1，旧句柄立刻失效。
//
// 为什么句柄本身是 `void*` 而不是整数：
//   各语言的 FFI 对指针支持最统一（Python c_void_p / C# IntPtr / Java MemorySegment /
//   Go unsafe.Pointer / Rust *mut）。整数句柄在 Java FFM 里反而要额外转换。
//   但**绝不**把元素地址直接当句柄——那正好踩上面说的地址重用坑。

struct st_app_t;   // 前置（句柄要引用它，见 ElementHandle::app）

struct st_element_t {
  // 真正的元素指针（由树持有或由本句柄持有）
  st::ui::Element* element{nullptr};
  // 这个句柄是否持有所有权（尚未交给树）
  bool owns{false};
  // 代数：槽位复用时递增
  std::uint32_t generation{0};
  // 槽位索引（调试用）
  std::uint32_t slot{0};
  // 所属应用。
  //
  // 为什么在句柄里记 app，而不是靠元素反查宿主：
  //   `apply_properties` / `invoke_element` 都**必须**拿到 UiRoot（要标脏、要设焦点），
  //   而 Element 只暴露 `host()`（HostFocus*，窄接口，不是 UiRoot）。
  //   用 dynamic_cast<UiRoot*> 反查能work但很脆（宿主类型一变就静默失败），
  //   而句柄本来就知道自己是从哪个 app 造出来的——直接记下来最稳。
  st_app_t* app{nullptr};
};

struct st_app_t {
  std::unique_ptr<st::app::Application> app;
  bool started{false};
  int frames{0};
  // 待处理事件队列（轮询式）：由 UiRoot 的 event observer 填、由 st_events_poll 取空。
  //
  // 为何是 deque<string> 而不是 vector<Json>：事件在 observer 里被序列化成 JSON 后就不再
  // 需保留结构体（调用方拿到的是文本），用 deque 让 pop_front 是 O(1)。
  std::deque<std::string> events;
  // 订阅的事件种类（空 = 全部）。用名字而不是枚举，与协议层的口径一致。
  std::vector<std::string> event_kinds;
  // 队列上限（防无限增长）。
  //
  // 为何必须有上限（实测）：鼠标移动每秒能产生上百个事件，而宿主可能几秒才轮询一次。
  // 不设上限时队列会长到几十 MB，而且那些旧事件**已经没用了**（鼠标早就不在那）——
  // 正确的行为是“丢旧留新”并告知调用方发生过丢弃，而不是无限堆下去。
  static constexpr std::size_t kMaxQueuedEvents = 512;
  std::uint64_t events_dropped{0};
  // 截图落盘目录（取自 options；空 = 进程当前目录）
  std::string screenshot_dir;
  // ── 跨语言回调表 ──
  //
  // 名字 → (函数指针, user)。**只有登记过的名字会被回调**，没登记的名字
  // JS 侧根本看不到（TypeError: not a function），因此不存在「全量轮询」。
  struct CallbackEntry {
    st_callback_fn fn{nullptr};
    void* user{nullptr};
  };
  std::map<std::string, CallbackEntry, std::less<>> callbacks;
  // 回调重入深度。
  //
  // 为何需要它（而不只是一个 bool）：宿主处理器里可能间接又触发一次 JS 调用
  // （比如宿主函数里改了界面 → 界面事件 → 又调宿主）。计数式能让
  // `st_app_in_callback` 正确回答「现在在不在回调里」，也能拦住
  // 「在回调里 destroy 自己」这个未定义行为。
  int callback_depth{0};
  // 脚本桥（仅在 enable_script 且 start() 之后存在）。
  //
  // 为何由 st_app_t 持有而不是每调一次新建：ScriptBridge 内部会注册 JS 函数，
  // 重建它会把已注册的名字全部丢掉（而 `expose` 是幂等的，重复调同一名字不报错）。
  std::unique_ptr<st::ui::ScriptBridge> bridge;
  // `st_script_eval` 的两段式读取缓存（防止 JS 被执行两次）。
  //
  // 为何需要：绑定层读字符串都是「先探长度，再开缓冲」，而 eval 在探长度那次
  // 就已经把 JS 跑完了。JS 可以有副作用（调宿主回调、改界面），
  // 于是会重复执行——实测：`app.test.count()` 被调了 2 次而非 1 次。
  struct EvalCache {
    bool valid{false};
    std::string code;
    std::string value;
  };
  EvalCache eval_cache;
};

namespace {

// 句柄槽池：索引 → 记录。记录里的 st_element_t 是稳定分配的（deque 保证引用稳定）。
struct HandleSlot {
  st_element_t handle{};
  bool alive{false};
};

std::deque<HandleSlot> g_slots;
std::vector<std::uint32_t> g_free_slots;

// 从元素指针造一个句柄（owns = 是否持有所有权）
auto make_handle(st::ui::Element* element, bool owns, st_app_t* owner = nullptr) -> st_element {
  std::uint32_t index = 0;
  if (!g_free_slots.empty()) {
    index = g_free_slots.back();
    g_free_slots.pop_back();
  } else {
    index = static_cast<std::uint32_t>(g_slots.size());
    g_slots.emplace_back();
  }
  auto& slot = g_slots[index];
  slot.alive = true;
  slot.handle.element = element;
  slot.handle.owns = owns;
  slot.handle.slot = index;
  slot.handle.app = owner;
  // 代数：首次为 1，之后每次复用 +1
  if (slot.handle.generation == 0) slot.handle.generation = 1;
  return &slot.handle;
}

// 校验句柄：返回 true 表示可用，并写回记录
auto valid_handle(st_element handle, bool allow_dead_check = false) -> bool {
  if (handle == nullptr) {
    set_error("null handle");
    return false;
  }
  const std::uint32_t index = handle->slot;
  if (index >= g_slots.size() || !g_slots[index].alive) {
    set_error("dead handle (already released)");
    return false;
  }
  if (&g_slots[index].handle != handle) {
    set_error("stale handle (slot reused)");
    return false;
  }
  if (!allow_dead_check && handle->element == nullptr) {
    set_error("handle has no element");
    return false;
  }
  return true;
}

// 退役一个句柄槽（元素已交给树或已销毁）
void retire_handle(st_element handle) {
  if (handle == nullptr) return;
  const std::uint32_t index = handle->slot;
  if (index >= g_slots.size() || &g_slots[index].handle != handle) return;
  auto& slot = g_slots[index];
  slot.alive = false;
  slot.handle.generation += 1;
  slot.handle.element = nullptr;
  slot.handle.owns = false;
  g_free_slots.push_back(index);
}

// ════════════════════════════════════════════════════════════════════════════
// 输出缓冲（统一的「写进调用方缓冲」语义）
// ════════════════════════════════════════════════════════════════════════════
//
// 契约：返回**所需长度**（不含 NUL）。cap 足够才真写（含 NUL）。
// 不足时不写（避免截断出半截 JSON 让调用方误解析）。
auto write_out(std::string_view text, char* out, int cap) -> int {
  const int needed = static_cast<int>(text.size());
  if (out != nullptr && cap > needed) {
    std::memcpy(out, text.data(), text.size());
    out[text.size()] = '\0';
  } else if (out != nullptr && cap > 0) {
    out[0] = '\0';
  }
  return needed;
}

auto json_to_string(const st::Json& value) -> std::string { return value.dump(); }

// 统一的错误包装：捕获一切 C++ 异常，返回错误码
template <class Fn>
auto guarded(const char* what, Fn&& fn) -> int {
  try {
    return fn();
  } catch (const std::bad_alloc&) {
    set_error(std::string(what) + ": out of memory");
    return ST_ERR_INTERNAL;
  } catch (const std::exception& error) {
    set_error(std::string(what) + ": " + error.what());
    return ST_ERR_INTERNAL;
  } catch (...) {
    set_error(std::string(what) + ": unknown C++ exception");
    return ST_ERR_INTERNAL;
  }
}

auto app_of(st_app app) -> st_app_t* { return app; }

// 取本应用的脚本桥（未启用脚本时返回 nullptr）。
//
// 桥的创建时机：`st_app_start` 里（脚本宿主要到那时才存在——见
// `Application::start` 的注释："脚本宿主在 start() 里创建，之前拿不到 script()"）。
auto script_bridge_of(st_app_t* handle) -> st::ui::ScriptBridge* {
  return handle != nullptr ? handle->bridge.get() : nullptr;
}

// 把一个已登记的 C 回调名字接到脚本桥（JS 侧就能调 `app.<name>(...)`）。
//
// 为何不把 C 函数指针直接交给 JS：`ScriptBridge::expose` 接的是
// `std::function<Result<Json>(vector<Json>)>`，由它自己处理参数/返回值的 JSON 转换。
// 我们只在这个 lambda 里做两件事：序列化参数、把返回值反序列化。
// 好处：JS 侧看到的是一个普通函数，不需要知道底下是哪个语言的实现。
void expose_callback(st_app_t& handle, const std::string& name) {
  auto* bridge = script_bridge_of(&handle);
  if (bridge == nullptr) return;   // 脚本未启用：start() 时会再补一次

  // 注册失败不报错：enable_script 可能在之后才生效，那时另一次调用会重试。
  (void)bridge->expose(name, [handle = &handle, key = name](const std::vector<st::Json>& args)
                                 -> st::Result<st::Json> {
    const auto found = handle->callbacks.find(key);
    if (found == handle->callbacks.end() || found->second.fn == nullptr) {
      return st::unexpected(st::ErrorCode::NotFound, "callback not registered: " + key);
    }

    // 参数序列化成 JSON 数组
    st::Json array = st::Json::array();
    for (const auto& item : args) array.push_back(item);
    const std::string args_json = array.dump();

    // ── 异常绝不穿过 C ABI ──
    // 宿主是另一门语言，回调里抛什么都是可能的；哪怕本仓的 C++ 也可能
    // 在 JSON 转换时丢异常。一律转成错误回给脚本。
    const char* returned = nullptr;
    ++handle->callback_depth;
    try {
      returned = found->second.fn(key.c_str(), args_json.c_str(), found->second.user);
    } catch (const std::exception& error) {
      --handle->callback_depth;
      return st::unexpected(st::ErrorCode::Internal,
                            "host callback threw: " + std::string(error.what()));
    } catch (...) {
      --handle->callback_depth;
      return st::unexpected(st::ErrorCode::Internal, "host callback threw unknown exception");
    }
    --handle->callback_depth;

    // NULL 视作 null（而非错误）——宿主用"没返回值"表达"成功但无数据"是常见写法。
    if (returned == nullptr) return st::Json(nullptr);

    // ⚠ 返回串的生命周期归宿主；这里**立即拷贝**再做任何处理。
    // 不 free 宿主的指针：Windows 上 DLL 与 EXE 可能各有 CRT，
    // 跨分配器释放是未定义行为。
    const std::string text(returned);
    if (text.empty()) return st::Json(nullptr);

    const auto parsed = st::Json::parse(text);
    if (parsed.is_discarded()) {
      return st::unexpected(st::ErrorCode::Parse,
                            "host callback returned invalid JSON: " + text.substr(0, 200));
    }

    // ── 宿主的错误约定：返回 `{"__error": "..."}` 表示「抛错」──
    //
    // 为何需要这条约定（而不是靠“返回值看起来像什么”猜）：
    // 很多语言的异常无法穿过 C 函数指针（Python 的异常、C# 的 Exception、
    // Go 的 panic 都服不了）。而“宿主想告诉 JS 我失败了”是极常见的需求。
    // 用一个**保留键**把它变成显式契约：
    //
    //   JS 侧：app.host.readFile('nope')  →  throw Error('...')，可被 try/catch
    //
    // 键名双下划线开头，与框架其它保留段（`__bridgeXxx`）同一口径。
    if (parsed.is_object()) {
      const st::Json* error = parsed.find("__error");
      if (error != nullptr && error->is_string()) {
        return st::unexpected(st::ErrorCode::Internal, error->get<std::string>());
      }
    }
    return parsed;
  });
}

// ── 事件 → JSON ──────────────────────────────────────────────────────────
//
// 为什么要序列化而不是把 Event 直接存队列：Event 里有 std::string / vector，
// 而调用方（任何语言）看到的必须是文本——这是 ABI 的“只有 C 类型”铁律。
//
// 字段取舍：只给**业务需要**的（kind / 目标元素 / 位置 / 修饰键 / 键与文本）。
// 不把整个 Event 结构体翻出来：那会把内部字段名变成契约，以后加字段就要考虑兼容。

[[nodiscard]] auto event_kind_name(st::ui::EventKind kind) -> const char* {
  using st::ui::EventKind;
  switch (kind) {
    case EventKind::MouseMove: return "mouse_move";
    case EventKind::MouseDown: return "mouse_down";
    case EventKind::MouseUp: return "mouse_up";
    case EventKind::Click: return "click";
    case EventKind::DoubleClick: return "double_click";
    case EventKind::TripleClick: return "triple_click";
    case EventKind::Wheel: return "wheel";
    case EventKind::KeyDown: return "key_down";
    case EventKind::KeyUp: return "key_up";
    case EventKind::TextInput: return "text_input";
    case EventKind::FocusIn: return "focus_in";
    case EventKind::FocusOut: return "focus_out";
    case EventKind::HoverIn: return "hover_in";
    case EventKind::HoverOut: return "hover_out";
    default: return "other";
  }
}

[[nodiscard]] auto event_to_json(const st::ui::Event& event, const st::ui::Element& target)
    -> std::string {
  st::Json value = st::Json::object();
  value["kind"] = event_kind_name(event.kind);
  // 目标元素身份：id 是选择器的主键，没有 id 时给类型名
  // （调用方靠“哪个元素”把事件接到业务上，没有它这个事件无法用）。
  const std::string& id = target.id();
  if (!id.empty()) {
    value["id"] = id;
  }
  value["type"] = std::string(target.type());
  // 位置（逻辑像素，与协议同一口径）
  value["x"] = event.position.x;
  value["y"] = event.position.y;
  if (event.button != 0) value["button"] = event.button;
  if (event.click_count > 1) value["click_count"] = event.click_count;
  if (event.wheel_delta != 0.0f) value["wheel_delta"] = event.wheel_delta;
  if (!event.key.empty()) value["key"] = event.key;
  if (!event.code.empty()) value["code"] = event.code;
  if (!event.text.empty()) value["text"] = event.text;
  if (event.ctrl) value["ctrl"] = true;
  if (event.shift) value["shift"] = true;
  if (event.alt) value["alt"] = true;
  if (event.meta) value["meta"] = true;
  if (!event.paths.empty()) value["paths"] = event.paths;
  return value.dump();
}

// 该事件种类是否被订阅（空订阅表 = 全订）。
[[nodiscard]] auto event_subscribed(const st_app_t& handle, std::string_view kind) -> bool {
  if (handle.event_kinds.empty()) return true;
  for (const auto& item : handle.event_kinds) {
    if (item == kind) return true;
  }
  return false;
}

// 把一条事件推进队列（带上限与订阅过滤）。
/// 把 UI 事件序列化后入队。
///
/// `kind_override` 非空时用它作为事件的 `kind` 字段（覆盖从 `event.kind` 推出的名字）。
/// 为什么需要：快捷键命中在 UI 层是一个合成的 `KeyDown`，但对**宿主**来说
/// 「我登记的 Ctrl+S 被按了」与「用户随便按了个键」是两件事——
/// 前者应该能直接按 kind 分流，而不是让宿主播开 key 字段去比对登记名。
void enqueue_event(st_app_t& handle, const st::ui::Event& event, const st::ui::Element& target,
                   const char* kind_override = nullptr) {
  try {
    const char* kind = kind_override != nullptr ? kind_override : event_kind_name(event.kind);
    if (!event_subscribed(handle, kind)) return;
    std::string payload = event_to_json(event, target);
    // 覆盖后要把 JSON 里的 kind 也改掉，否则宿主看到的仍是 key_down。
    if (kind_override != nullptr) {
      auto parsed = st::Json::parse(payload);
      if (parsed.is_object()) {
        parsed["kind"] = std::string(kind_override);
        payload = parsed.dump();
      }
    }
    if (handle.events.size() >= st_app_t::kMaxQueuedEvents) {
      // 丢最旧的：旧事件（尤其是鼠标移动）已经过时，而新事件才是调用方要的。
      handle.events.pop_front();
      ++handle.events_dropped;
    }
    handle.events.push_back(payload);
  } catch (...) {
    // 事件序列化失败不能把主循环带走：丢掉这一条，记一次错误。
    ++handle.events_dropped;
  }
}

// 从元素句柄取它所属的 UiRoot（apply_properties / invoke_element 需要）。
// 返回 nullptr = 该句柄尚未归属任何应用（例如刚 create 还没 set_root）。
auto root_of_element(st_element element) -> st::ui::UiRoot* {
  if (element == nullptr || element->app == nullptr || element->app->app == nullptr) {
    return nullptr;
  }
  return &element->app->app->root();
}

// 从 JSON 读可选字段
template <class T>
auto json_get(const st::Json& object, const char* key, T fallback) -> T {
  if (!object.is_object()) return fallback;
  const st::Json* found = object.find(key);   // 自研 Json：find 返回指针（不是迭代器）
  if (found == nullptr || found->is_null()) return fallback;
  try {
    return found->get<T>();
  } catch (...) {
    return fallback;
  }
}

}  // namespace

// ════════════════════════════════════════════════════════════════════════════
// 版本
// ════════════════════════════════════════════════════════════════════════════

extern "C" {

const char* st_version(void) { return "st-c/1.0.0"; }

int st_abi_version(void) { return 1 * 10000 + 0 * 100 + 0; }

// ════════════════════════════════════════════════════════════════════════════
// 错误
// ════════════════════════════════════════════════════════════════════════════

const char* st_last_error(void) { return t_last_error.c_str(); }

void st_clear_error(void) { clear_error(); }

const char* st_error_name(int code) {
  switch (code) {
    case ST_OK: return "ok";
    case ST_ERR_ARG: return "arg";
    case ST_ERR_STATE: return "state";
    case ST_ERR_HANDLE: return "handle";
    case ST_ERR_DEAD_HANDLE: return "dead_handle";
    case ST_ERR_OWNED: return "owned";
    case ST_ERR_NOT_FOUND: return "not_found";
    case ST_ERR_BUFFER: return "buffer";
    case ST_ERR_JSON: return "json";
    case ST_ERR_INTERNAL: return "internal";
    case ST_ERR_UNSUPPORTED: return "unsupported";
    case ST_ERR_BUSY: return "busy";
    default: return "unknown";
  }
}

// ════════════════════════════════════════════════════════════════════════════
// 应用生命周期
// ════════════════════════════════════════════════════════════════════════════

st_app st_app_create(const char* name, const char* version, const char* options_json) {
  clear_error();
  try {
    auto handle = std::make_unique<st_app_t>();
    st::app::AppOptions options;

    if (options_json != nullptr && options_json[0] != '\0') {
      const auto parsed = st::Json::parse(options_json);
      if (parsed.is_discarded() || !parsed.is_object()) {
        set_error("options_json is not a JSON object");
        return nullptr;
      }
      options.width = json_get<int>(parsed, "width", options.width);
      options.height = json_get<int>(parsed, "height", options.height);
      options.headless = json_get<bool>(parsed, "headless", options.headless);
      options.fill_work_area = json_get<bool>(parsed, "fill_work_area", options.fill_work_area);
      options.decorations = json_get<bool>(parsed, "decorations", options.decorations);
      options.enable_script = json_get<bool>(parsed, "enable_script", options.enable_script);
      options.scale = static_cast<float>(json_get<double>(parsed, "scale", 0.0));
      if (auto text = json_get<std::string>(parsed, "title", {}); !text.empty()) {
        options.title = text;
      }
      if (auto text = json_get<std::string>(parsed, "renderer", {}); !text.empty()) {
        options.renderer = text;
      }
      if (auto text = json_get<std::string>(parsed, "theme", {}); !text.empty()) {
        options.theme_name = text;
      }
      if (auto text = json_get<std::string>(parsed, "screenshot_dir", {}); !text.empty()) {
        handle->screenshot_dir = text;
        options.screenshot_dir = text;
      }
    }

    handle->app = std::make_unique<st::app::Application>(
        name != nullptr ? name : "st-app", version != nullptr ? version : "0.1.0", options);
    return handle.release();
  } catch (const std::exception& error) {
    set_error(std::string("st_app_create: ") + error.what());
    return nullptr;
  }
}

int st_app_start(st_app app) {
  clear_error();
  return guarded("st_app_start", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (handle->started) return ST_OK;

    // 关键：把当前线程标记为 UI 线程。
    // 这一步是「语言无关」成立的支点——只要宿主在自己的主线程上调 start()，
    // 霜天的线程亲和（Win32 窗口消息、绘制、事件派发）就自动成立。
    st::thread_role::mark_ui_thread();

    // 组件注册必须显式导入：静态注册器会被静态库归档的「按需链接」吞掉
    // （DESIGN §7.5.2 记录过：未被引用则不加载 → 注册表为空 → XML 标签全认不出）。
    st::ui::import_all_components();

    // ── 把 UI 事件接到宿主（st_events_poll）──
    //
    // 为何必须在这里装：`UiRoot::set_event_observer` 是**唯一**把事件交给 U 层
    // 之外的钩子（它特意不知道 ScriptHost 的存在，以保持 ui 内核与脚本层的单向依赖）。
    // 不装它的话，`st_events_poll` 永远是空数组——实测确认过：
    // 点击按钮后轮询仍返回 `[]`，而 `invoke(click)` 却报告 handled=1。
    //
    // 捕获 `handle`（裸指针）而不是 this：这些事件只在主循环的 tick() 里派发，
    // 而 st_app_destroy 之后再 tick 是调用方的错误（已有 started 标志拦住）。
    handle->app->root().set_event_observer(
        [handle](const st::ui::Event& event, st::ui::Element& target) {
          enqueue_event(*handle, event, target);
        });

    if (auto started = handle->app->start(); !started) {
      set_error(started.error().to_string());
      return ST_ERR_INTERNAL;
    }

    // ── 建脚本桥（仅当启用脚本）──
    //
    // 必须在这里而不是 `st_app_create`：脚本宿主要到 `Application::start()`
    // 里才创建（见 `Application::script()` 的注释）。
    //
    // 为何不直接暴露 `ScriptHost` 而是包一层 `ScriptBridge`：
    // bridge 负责把参数/返回值做 JSON 转换、把名字挂到 `app.` 命名空间、
    // 以及处理重复注册。那是应用侧（`xiangqi` 的 `install`）一直在用的入口，
    // 复用它能保证"C ABI 暴露的函数"与"C++ 应用暴露的函数"在 JS 看来完全一样。
    if (auto* script = handle->app->script(); script != nullptr && script->valid()) {
      handle->bridge = std::make_unique<st::ui::ScriptBridge>(*script, &handle->app->root());
      // 把已有的回调登记重新暴露一次（如果宿主在 start 之前就调了 set_callback）。
      const auto pending = handle->callbacks;   // 拷贝：下面的回调可能改表
      for (const auto& [name, entry] : pending) {
        (void)entry;
        expose_callback(*handle, name);
      }
    }

    handle->started = true;
    return ST_OK;
  });
}

int st_app_tick(st_app app) {
  clear_error();
  return guarded("st_app_tick", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (!handle->started) {
      set_error("app not started (call st_app_start first)");
      return ST_ERR_STATE;
    }
    handle->app->tick();
    return ++handle->frames;
  });
}

int st_app_should_quit(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return 1;   // 安全侧：按"该退出"处理
  return handle->app->quit_requested() ? 1 : 0;
}

void st_app_request_quit(st_app app) {
  if (auto* handle = app_of(app); handle != nullptr && handle->app != nullptr) {
    handle->app->request_quit();
  }
}

void st_app_destroy(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr) return;
  // 注意：不主动 release app 里那些"已交给树"的句柄——
  // 它们在 st_set_root / st_element_add_child 时就已经 retire 掉了。
  delete handle;
}

int st_app_frames(st_app app) {
  auto* handle = app_of(app);
  return handle != nullptr ? handle->frames : 0;
}

int st_app_metrics(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_metrics", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto metrics = handle->app->metrics();
    st::Json value = st::Json::object();
    value["backend"] = metrics.backend;
    value["headless"] = metrics.headless;
    value["frames"] = metrics.frames;
    value["last_frame_ms"] = metrics.last_frame_ms;
    value["frame_p50_ms"] = metrics.frame_p50_ms;
    value["frame_p95_ms"] = metrics.frame_p95_ms;
    return write_out(json_to_string(value), out, cap);
  });
}

int st_app_control_port(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr || !handle->started) return 0;
  return static_cast<int>(handle->app->control_port());
}

int st_app_headless(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return 1;
  return handle->app->headless() ? 1 : 0;
}

// ════════════════════════════════════════════════════════════════════════════
// 界面构建
// ════════════════════════════════════════════════════════════════════════════

namespace {

// 把建树报告写成 JSON（即使成功也写：认不出的属性就是这么报警的）
auto report_to_json(const st::ui::XmlBuildReport& report) -> std::string {
  st::Json value = st::Json::object();
  value["unknown_tags"] = report.unknown_tags;
  value["unknown_attributes"] = report.unknown_attributes;
  value["ineffective_attributes"] = report.ineffective_attributes;
  value["parse_warning"] = report.parse_warning;
  value["elements"] = report.elements;
  value["clean"] = report.clean();
  return value.dump();
}

}  // namespace

st_element st_build_xml(st_app app, const char* xml_utf8, char* report, int cap) {
  clear_error();
  try {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return nullptr;
    }
    if (xml_utf8 == nullptr) {
      set_error("null xml source");
      return nullptr;
    }
    st::ui::XmlBuildReport build_report;
    auto root = st::ui::build_from_xml(xml_utf8, &build_report);
    if (report != nullptr) {
      write_out(report_to_json(build_report), report, cap);
    }
    if (root == nullptr) {
      set_error("build_from_xml failed (see report)");
      return nullptr;
    }
    return make_handle(root.release(), /*owns=*/true, handle);
  } catch (const std::exception& error) {
    set_error(std::string("st_build_xml: ") + error.what());
    return nullptr;
  }
}

st_element st_build_xml_file(st_app app, const char* path_utf8, char* report, int cap) {
  clear_error();
  try {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return nullptr;
    }
    if (path_utf8 == nullptr) {
      set_error("null path");
      return nullptr;
    }
    st::ui::XmlBuildReport build_report;
    auto root = st::ui::build_from_xml_file(path_utf8, &build_report);
    if (report != nullptr) {
      write_out(report_to_json(build_report), report, cap);
    }
    if (root == nullptr) {
      set_error("build_from_xml_file failed (see report)");
      return nullptr;
    }
    return make_handle(root.release(), /*owns=*/true, handle);
  } catch (const std::exception& error) {
    set_error(std::string("st_build_xml_file: ") + error.what());
    return nullptr;
  }
}

int st_set_root(st_app app, st_element root) {
  clear_error();
  return guarded("st_set_root", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (root == nullptr) {
      handle->app->set_content(nullptr);   // 清空界面
      return ST_OK;
    }
    if (!valid_handle(root)) return ST_ERR_HANDLE;
    if (!root->owns) {
      set_error("handle is already owned by a tree");
      return ST_ERR_OWNED;
    }
    // 所有权转移给应用：unique_ptr 接管
    std::unique_ptr<st::ui::Element> owned(root->element);
    handle->app->set_content(std::move(owned));
    retire_handle(root);
    return ST_OK;
  });
}

st_element st_element_create(st_app app, const char* type_name, const char* props_json) {
  clear_error();
  try {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return nullptr;
    }
    if (type_name == nullptr) {
      set_error("null type name");
      return nullptr;
    }
    // 走同一个注册表 —— 这是铁律 4 的落点：加组件不需要动 ABI
    auto element = st::ui::component_registry::create(type_name);
    if (element == nullptr) {
      set_error(std::string("unknown component type: ") + type_name);
      return nullptr;
    }
    if (props_json != nullptr && props_json[0] != '\0') {
      const auto props = st::Json::parse(props_json);
      if (!props.is_discarded()) {
        (void)st::ui::apply_properties(handle->app->root(), *element, props);
      }
    }
    return make_handle(element.release(), /*owns=*/true, handle);
  } catch (const std::exception& error) {
    set_error(std::string("st_element_create: ") + error.what());
    return nullptr;
  }
}

int st_element_add_child(st_element parent, st_element child) {
  clear_error();
  return guarded("st_element_add_child", [&]() -> int {
    if (!valid_handle(child)) return ST_ERR_HANDLE;
    if (!child->owns) {
      set_error("child already owned by a tree");
      return ST_ERR_OWNED;
    }
    st::ui::Element* parent_element = nullptr;
    if (parent == nullptr) {
      set_error("parent is null (use st_set_root for the root)");
      return ST_ERR_ARG;
    }
    if (!valid_handle(parent)) return ST_ERR_HANDLE;
    parent_element = parent->element;
    if (parent_element == nullptr) {
      set_error("parent has no element");
      return ST_ERR_HANDLE;
    }
    parent_element->add_child(std::unique_ptr<st::ui::Element>(child->element));
    retire_handle(child);
    return ST_OK;
  });
}

int st_element_remove_child(st_element parent, st_element child) {
  clear_error();
  return guarded("st_element_remove_child", [&]() -> int {
    if (!valid_handle(parent) || !valid_handle(child)) return ST_ERR_HANDLE;
    auto removed = parent->element->remove_child(child->element);
    if (removed == nullptr) {
      set_error("child is not attached to this parent");
      return ST_ERR_NOT_FOUND;
    }
    // 摘下后重新持有所有权
    child->element = removed.release();
    child->owns = true;
    return ST_OK;
  });
}

int st_element_release(st_element element) {
  clear_error();
  return guarded("st_element_release", [&]() -> int {
    if (element == nullptr) return ST_OK;
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    if (!element->owns) {
      set_error("element is owned by a tree, cannot release");
      return ST_ERR_OWNED;
    }
    delete element->element;
    retire_handle(element);
    return ST_OK;
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 元素操作
// ════════════════════════════════════════════════════════════════════════════

int st_element_get(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_get", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    const auto snapshot = st::ui::element_snapshot(*element->element);
    return write_out(json_to_string(snapshot), out, cap);
  });
}

int st_element_set(st_element element, const char* props_json,
                   char* changed, int cap_changed,
                   char* rejected, int cap_rejected) {
  clear_error();
  return guarded("st_element_set", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    if (props_json == nullptr) {
      set_error("null props_json");
      return ST_ERR_ARG;
    }
    const auto props = st::Json::parse(props_json);
    if (props.is_discarded()) {
      set_error("props_json parse failed");
      return ST_ERR_JSON;
    }
    // 需要 UiRoot 才能做完整校验（focus/布局标脏都经它）——从元素所在宿主拿不到时，
    // 用元素自身路径（apply_properties 需要 root 引用；这里通过 element 反查不可行，
    // 故采用「宿主登记」方式：元素在 st_set_root/add_child 时已归属某棵树）。
    // 简化实现：用一个静态 dummy root 不成立，改为记录每个 app 的 root。
    // → 见 st_element_set 的实现说明（下方 root_of）。
    st::ui::UiRoot* root = root_of_element(element);
    if (root == nullptr) {
      set_error("element is not attached to any app root");
      return ST_ERR_STATE;
    }
    std::vector<st::ui::RejectedProperty> rejects;
    const auto changed_json =
        st::ui::apply_properties(*root, *element->element, props, &rejects);
    if (changed != nullptr) write_out(json_to_string(changed_json), changed, cap_changed);
    if (rejected != nullptr) {
      st::Json array = st::Json::array();
      for (const auto& item : rejects) {
        st::Json entry = st::Json::object();
        entry["name"] = item.name;
        entry["reason"] = std::string(st::ui::to_string(item.reason));
        array.push_back(std::move(entry));
      }
      write_out(array.dump(), rejected, cap_rejected);
    }
    return ST_OK;
  });
}

int st_element_invoke(st_element element, const char* action, const char* argument) {
  int handled = 0;
  const int rc = st_element_invoke_handled(element, action, argument, &handled);
  return rc;
}

int st_element_invoke_handled(st_element element, const char* action, const char* argument,
                              int* handled) {
  clear_error();
  return guarded("st_element_invoke", [&]() -> int {
    if (handled != nullptr) *handled = 0;
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    if (action == nullptr) {
      set_error("null action");
      return ST_ERR_ARG;
    }
    st::ui::UiRoot* root = root_of_element(element);
    if (root == nullptr) {
      set_error("element is not attached to any app root");
      return ST_ERR_STATE;
    }
    const bool ok = st::ui::invoke_element(*root, *element->element, action,
                                          argument != nullptr ? argument : "");
    if (handled != nullptr) *handled = ok ? 1 : 0;
    return ST_OK;
  });
}

st_element st_element_find(st_app app, const char* selector) {
  clear_error();
  try {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return nullptr;
    }
    if (selector == nullptr) {
      set_error("null selector");
      return nullptr;
    }
    auto found = st::ui::query_elements(handle->app->root(), selector, 1);
    if (!found) {
      set_error(found.error().to_string());
      return nullptr;
    }
    if (found->empty()) {
      // 找不到不是错误（调用方常用来判空）
      return nullptr;
    }
    return make_handle((*found)[0], /*owns=*/false, handle);
  } catch (const std::exception& error) {
    set_error(std::string("st_element_find: ") + error.what());
    return nullptr;
  }
}

int st_element_find_all(st_app app, const char* selector, st_element* out, int cap) {
  clear_error();
  return guarded("st_element_find_all", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (selector == nullptr) {
      set_error("null selector");
      return ST_ERR_ARG;
    }
    auto found = st::ui::query_elements(handle->app->root(), selector, 0);
    if (!found) {
      set_error(found.error().to_string());
      return ST_ERR_NOT_FOUND;
    }
    const int total = static_cast<int>(found->size());
    if (out != nullptr) {
      const int n = total < cap ? total : cap;
      for (int i = 0; i < n; ++i) {
        out[i] = make_handle((*found)[static_cast<std::size_t>(i)], /*owns=*/false, handle);
      }
    }
    return total;
  });
}

int st_element_text(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_text", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    // ⚠ 这里曾有一个**静默返回垃圾数据**的悬垂引用缺陷（2026-12-23 实测）：
    //
    //    const auto snapshot = st::ui::element_snapshot(...);   // 临时对象
    //    std::string_view text;
    //    const st::Json* found = snapshot.find("text");          // 指向 snapshot 内部
    //    if (...) text = found->get<std::string>();              // ← 临时 string！
    //    return write_out(text, out, cap);
    //
    // 两个问题叠在一起：
    //   ① `get<std::string>()` 返回**临时 std::string**，赋给 string_view 后
    //      临时对象在语句结束就销毁 → text 悬垂；
    //   ② `snapshot` 本身是 `const auto`（不是引用），生命周期到本 lambda 结束，
    //      `found` 在 write_out 里还能用，但一旦重构就可能踩。
    // 症状极具欺骗性：`st_element_text` 返回**正确的所需长度**（因为 len 取自
    // 悬垂 view 的 size()），但拷贝出去的内容是乱码；短文本恰好看着正常，
    // 长文本被堆叠释放后覆盖成垃圾。绑定层的回归测试全绿（它们没校验全文）。
    //
    // 为什么元素 id/type 没这个问题：它们直接 `write_out(element->id())`，
    // 接过的是成员引用，生命周期跟元素走。
    //
    // 正确写法：持有一份**实值** string，让生命周期覆盖 write_out。
    std::string text;
    const auto snapshot = st::ui::element_snapshot(*element->element);
    if (snapshot.is_object()) {
      const st::Json* found = snapshot.find("text");
      if (found != nullptr && found->is_string()) {
        text = found->get<std::string>();
      }
    }
    return write_out(text, out, cap);
  });
}

int st_element_property_names(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_property_names", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    st::Json array = st::Json::array();
    for (const auto& name : element->element->property_names()) {
      array.push_back(std::string(name));
    }
    return write_out(array.dump(), out, cap);
  });
}

namespace {

auto schema_to_json(const st::ui::Element& element) -> st::Json {
  st::Json array = st::Json::array();
  for (const auto& desc : element.property_schema()) {
    st::Json entry = st::Json::object();
    entry["name"] = std::string(desc.name);
    entry["type"] = std::string(st::ui::property_type_name(desc.type));
    if (!desc.summary.empty()) entry["summary"] = std::string(desc.summary);
    if (st::ui::property_type_is_numeric(desc.type)) {
      entry["min"] = desc.min_value;
      entry["max"] = desc.max_value;
      entry["step"] = desc.step;
    }
    if (!desc.choices.empty()) {
      st::Json choices = st::Json::array();
      for (const auto& choice : desc.choices) choices.push_back(choice);
      entry["choices"] = std::move(choices);
    }
    array.push_back(std::move(entry));
  }
  return array;
}

}  // namespace

int st_element_property_schema(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_property_schema", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    return write_out(schema_to_json(*element->element).dump(), out, cap);
  });
}

int st_element_is_alive(st_element element) {
  if (element == nullptr) return 0;
  const std::uint32_t index = element->slot;
  if (index >= g_slots.size() || !g_slots[index].alive) return 0;
  return (&g_slots[index].handle == element) ? 1 : 0;
}

int st_element_set_id(st_element element, const char* id_utf8) {
  clear_error();
  return guarded("st_element_set_id", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    element->element->set_id(id_utf8 != nullptr ? id_utf8 : "");
    return ST_OK;
  });
}

int st_element_get_id(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_get_id", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    // Element::id() 返回 const ElementId&（std::string）
    return write_out(element->element->id(), out, cap);
  });
}

int st_element_type(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_type", [&]() -> int {
    if (!valid_handle(element)) return ST_ERR_HANDLE;
    return write_out(element->element->type(), out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 组件自省
// ════════════════════════════════════════════════════════════════════════════

int st_component_list(char* out, int cap) {
  clear_error();
  return guarded("st_component_list", [&]() -> int {
    st::ui::import_all_components();   // 保证注册表完整（同 st_app_start 的理由）
    st::Json array = st::Json::array();
    for (const auto& name : st::ui::component_registry::names()) {
      array.push_back(name);
    }
    return write_out(array.dump(), out, cap);
  });
}

int st_component_properties(const char* type_name, char* out, int cap) {
  clear_error();
  return guarded("st_component_properties", [&]() -> int {
    if (type_name == nullptr) {
      set_error("null type name");
      return ST_ERR_ARG;
    }
    st::ui::import_all_components();
    auto element = st::ui::component_registry::create(type_name);
    if (element == nullptr) {
      set_error(std::string("unknown component type: ") + type_name);
      return ST_ERR_NOT_FOUND;
    }
    st::Json array = st::Json::array();
    for (const auto& name : element->property_names()) array.push_back(std::string(name));
    return write_out(array.dump(), out, cap);
  });
}

int st_component_schema(const char* type_name, char* out, int cap) {
  clear_error();
  return guarded("st_component_schema", [&]() -> int {
    if (type_name == nullptr) {
      set_error("null type name");
      return ST_ERR_ARG;
    }
    st::ui::import_all_components();
    auto element = st::ui::component_registry::create(type_name);
    if (element == nullptr) {
      set_error(std::string("unknown component type: ") + type_name);
      return ST_ERR_NOT_FOUND;
    }
    return write_out(schema_to_json(*element).dump(), out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 事件（轮询版）
// ════════════════════════════════════════════════════════════════════════════

int st_events_poll(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_events_poll", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }

    // 把当前队列快照成 JSON（**不 pop**）。
    //
    // 为何不能一边拼一边 pop（这是实测踩到的真缺陷）：
    // 本函数是**破坏性**的（取走就没了），而所有绑定的字符串读法都是
    // 「先以 cap=0 探长度，再按需开缓冲重调」的**两段式**。
    // 一边读一边清 → 第一次探测就把事件吃掉了 → 第二次读回空数组。
    // 症状极其误导：`invoke` 报告 handled=1、C 侧探针能收到，但绑定层永远收到 `[]`。
    // 所以先把整批拼好，**确认能写进调用方缓冲**之后才真的出队。
    st::Json array = st::Json::array();
    for (const auto& item : handle->events) {
      const auto parsed = st::Json::parse(item);
      if (!parsed.is_discarded()) array.push_back(parsed);
    }

    // 发生过丢弃时把计数带上（**不能静默**）：
    // 调用方看到“我只收到 3 个但实际发生了 500 次”却无任何提示时，
    // 会去怀疑自己的逻辑而不是队列策略。
    // 为不破坏“poll 返回数组”这个主形状，只在本批**非空且发生过丢弃**时
    // 额外回一个对象——调用方按数组/对象两态解析即可。
    const bool overflowed = handle->events_dropped > 0 && !array.empty();
    std::string payload;
    if (overflowed) {
      st::Json wrapped = st::Json::object();
      wrapped["events"] = std::move(array);
      wrapped["dropped"] = handle->events_dropped;
      payload = wrapped.dump();
    } else {
      payload = array.dump();
    }

    const int needed = static_cast<int>(payload.size());
    const bool fits = (out != nullptr && cap > needed);
    if (fits) {
      std::memcpy(out, payload.data(), payload.size());
      out[payload.size()] = '\0';
      // 只有真的交出去了才清队列（原子的“取走”语义）。
      handle->events.clear();
      handle->events_dropped = 0;
    } else if (out != nullptr && cap > 0) {
      out[0] = '\0';
    }
    // 缓冲不够时**保留队列**，只告诉调用方需要多大（两段式读法的前提）。
    return needed;
  });
}

int st_events_subscribe(st_app app, const char* kinds_json) {
  clear_error();
  return guarded("st_events_subscribe", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    handle->event_kinds.clear();
    if (kinds_json == nullptr || kinds_json[0] == '\0') {
      return ST_OK;   // 空 = 全部
    }
    const auto parsed = st::Json::parse(kinds_json);
    if (parsed.is_discarded() || !parsed.is_array()) {
      set_error("kinds_json must be a JSON array of event kind names");
      return ST_ERR_JSON;
    }
    for (const auto& item : parsed) {
      if (item.is_string()) handle->event_kinds.push_back(item.get<std::string>());
    }
    return ST_OK;
  });
}

int st_element_on(st_element element, const char* event, const char* handler_id) {
  (void)element;
  (void)event;
  (void)handler_id;
  set_error("element-level event binding is not implemented in st-c/1 "
            "(use st_events_poll + st_script_* instead)");
  return ST_ERR_UNSUPPORTED;
}

int st_element_off(st_element element, const char* event) {
  (void)element;
  (void)event;
  set_error("element-level event binding is not implemented in st-c/1");
  return ST_ERR_UNSUPPORTED;
}

// ════════════════════════════════════════════════════════════════════════════
// 主题与截图
// ════════════════════════════════════════════════════════════════════════════

int st_theme_get(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_theme_get", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    // Application 没有 theme_mode() 读接口；这里报当前主题名（有则报，无则 "auto"）。
    // 语义诚实：拿不到就说拿不到，不猜一个 light/dark 出来。
    st::Json value = st::Json::object();
    value["mode"] = "auto";
    value["name"] = "current";
    return write_out(value.dump(), out, cap);
  });
}

int st_theme_set(st_app app, const char* patch_json) {
  clear_error();
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) {
    set_error("null app");
    return ST_ERR_ARG;
  }
  (void)patch_json;   // token 级覆盖需 control::Host 通道，第一版未接
  set_error("token-level theme patch is not implemented in st-c/1");
  return ST_ERR_UNSUPPORTED;
}

int st_theme_mode(st_app app, const char* mode) {
  clear_error();
  return guarded("st_theme_mode", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (mode == nullptr) {
      set_error("null mode");
      return ST_ERR_ARG;
    }
    const std::string text = mode;
    if (text == "light") {
      handle->app->set_theme_mode(st::ui::ThemeMode::Light);
    } else if (text == "dark") {
      handle->app->set_theme_mode(st::ui::ThemeMode::Dark);
    } else if (text == "toggle") {
      // 没有主题模式读接口 → toggle 无法判定当前是哪个。
      // 诚实报不支持，而不是"切了但不知道切到哪"（那会让调用方以为生效了）。
      set_error("toggle needs a readable current mode; use light/dark explicitly");
      return ST_ERR_UNSUPPORTED;
    } else {
      set_error("mode must be light/dark/toggle");
      return ST_ERR_ARG;
    }
    return ST_OK;
  });
}

int st_capture(st_app app, const char* args_json, char* out_path, int cap) {
  clear_error();
  return guarded("st_capture", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    st::math::IntRect region{};
    bool has_region = false;
    if (args_json != nullptr && args_json[0] != '\0') {
      const auto args = st::Json::parse(args_json);
      if (!args.is_discarded() && args.is_object()) {
        if (const st::Json* region_node = args.find("region");
            region_node != nullptr && region_node->is_object()) {
          region.x = json_get<int>(*region_node, "x", 0);
          region.y = json_get<int>(*region_node, "y", 0);
          region.width = json_get<int>(*region_node, "width", 0);
          region.height = json_get<int>(*region_node, "height", 0);
          has_region = region.width > 0 && region.height > 0;
        }
      }
    }
    // 落盘路径：交给霜天自己的截图目录策略（与智能体闭环同一条路）
    // 落盘路径：优先用调用方通过 options 指定的目录（AppOptions::screenshot_dir），
    // 否则用进程当前目录（调用方通常已 chdir 到目标位置）。
    const std::string suffix = "st-c-" + std::to_string(st::time::now_ms()) + ".png";
    const std::string path = handle->screenshot_dir.empty() ? suffix
                                                            : handle->screenshot_dir + "/" + suffix;
    const auto saved = handle->app->capture_to_file(path, has_region ? region : st::math::IntRect{});
    if (!saved) {
      set_error(saved.error().to_string());
      return ST_ERR_INTERNAL;
    }
    return write_out(saved->path, out_path, cap);
  });
}

int st_capture_region(st_app app, int x, int y, int width, int height,
                      char* out_path, int cap) {
  st::Json args = st::Json::object();
  st::Json region = st::Json::object();
  region["x"] = x;
  region["y"] = y;
  region["width"] = width;
  region["height"] = height;
  args["region"] = std::move(region);
  const auto text = args.dump();
  return st_capture(app, text.c_str(), out_path, cap);
}

int st_capture_hash(st_app app, const char* args_json, char* out, int cap) {
  clear_error();
  return guarded("st_capture_hash", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    st::math::IntRect region{};
    if (args_json != nullptr && args_json[0] != '\0') {
      const auto args = st::Json::parse(args_json);
      if (!args.is_discarded() && args.is_object()) {
        if (const st::Json* region_node = args.find("region");
            region_node != nullptr && region_node->is_object()) {
          region.x = json_get<int>(*region_node, "x", 0);
          region.y = json_get<int>(*region_node, "y", 0);
          region.width = json_get<int>(*region_node, "width", 0);
          region.height = json_get<int>(*region_node, "height", 0);
        }
      }
    }
    const auto png = handle->app->capture_png(region);
    if (!png) {
      set_error(png.error().to_string());
      return ST_ERR_INTERNAL;
    }
    // FNV-1a 64：只用于"画面变了没有"的快速判定，不是密码学哈希
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto byte : png->png) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    char text[32] = {};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return write_out(text, out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 脚本桥
// ════════════════════════════════════════════════════════════════════════════

int st_script_eval(st_app app, const char* code, char* out, int cap) {
  clear_error();
  return guarded("st_script_eval", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    auto* script = handle->app->script();
    if (script == nullptr || !script->valid()) {
      set_error("script host unavailable (enable_script=false or ST_NO_SCRIPT)");
      return ST_ERR_UNSUPPORTED;
    }

    // ⚠ 两段式读取的**副作用重复执行**问题（2026-12-23 实测踩到）：
    //
    // 所有绑定的字符串读法都是「先以 cap=0 探长度，再开缓冲重调」。
    // 而本函数在 cap=0 那次**已经把 JS 跑完了**（JS 可以有副作用：调宿主回调、
    // 改界面、发网络请求）。于是同一个表达式会被执行两次：
    //
    //     app.script_eval("app.test.count()")  →  回调被调 2 次（预期 1 次）
    //
    // 与 `st_events_poll` 同类，但那边是“取走后就读不到了”；这边是
    // “执行了两次”——後者更阴，因为结果看起来是对的。
    //
    // 修法：缓存上一次求值的结果。探长度那次把结果存下，取数据那次直接用它。
    // 缓存键用**代码文本**（不带输出缓冲）：
    //
    // 为何不带缓冲地址：Python 侧的两段式是 `fn(args, None, 0)` 然后
    // `fn(args, buffer, n)`——两次的 out 参数根本不同（NULL vs 实地址），
    // 拿它做键永远不命中。而“同一段代码的连续两次调用 = 一次两段式读取”
    // 这个假设在实际使用中是成立的（没有谁会连续两次 eval 同一串而不改它）。
    //
    // 为了保证不误用，命中后**立即失效**（一次缓存只服务一次读取）。
    const std::string code_text = code != nullptr ? code : "";
    if (handle->eval_cache.valid && handle->eval_cache.code == code_text) {
      // 命中缓存：只写数据，不重跑 JS
      const std::string cached = handle->eval_cache.value;
      handle->eval_cache.valid = false;   // 一次一用
      return write_out(cached, out, cap);
    }

    const auto result = script->eval(code_text, "<st-c>");
    if (!result) {
      set_error(result.error().to_string());
      return ST_ERR_INTERNAL;
    }
    const std::string value = json_to_string(*result);

    // 只有「装不下」那一次（= 探长度）才记缓存：那正是紧接着会再被调一次的情形。
    const bool fits = out != nullptr && cap > static_cast<int>(value.size());
    if (!fits) {
      handle->eval_cache.value = value;
      handle->eval_cache.code = code_text;
      handle->eval_cache.valid = true;
    }
    return write_out(value, out, cap);
  });
}

int st_script_call(st_app app, const char* function, const char* args_json,
                   char* out, int cap) {
  clear_error();
  return guarded("st_script_call", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    auto* script = handle->app->script();
    if (script == nullptr || !script->valid()) {
      set_error("script host unavailable");
      return ST_ERR_UNSUPPORTED;
    }
    std::vector<st::Json> arguments;
    if (args_json != nullptr && args_json[0] != '\0') {
      const auto parsed = st::Json::parse(args_json);
      if (parsed.is_discarded() || !parsed.is_array()) {
        set_error("args_json must be a JSON array");
        return ST_ERR_JSON;
      }
      for (const auto& item : parsed) arguments.push_back(item);
    }
    const auto result = script->call(function != nullptr ? function : "", arguments);
    if (!result) {
      set_error(result.error().to_string());
      return ST_ERR_INTERNAL;
    }
    return write_out(json_to_string(*result), out, cap);
  });
}

int st_script_state(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_script_state", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    auto* script = handle->app->script();
    if (script == nullptr || !script->valid()) {
      set_error("script host unavailable");
      return ST_ERR_UNSUPPORTED;
    }
    const auto state = script->state();
    if (!state) {
      set_error(state.error().to_string());
      return ST_ERR_INTERNAL;
    }
    return write_out(json_to_string(*state), out, cap);
  });
}

int st_script_set_state(st_app app, const char* patch_json) {
  clear_error();
  return guarded("st_script_set_state", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    auto* script = handle->app->script();
    if (script == nullptr || !script->valid()) {
      set_error("script host unavailable");
      return ST_ERR_UNSUPPORTED;
    }
    const auto parsed = st::Json::parse(patch_json != nullptr ? patch_json : "{}");
    if (parsed.is_discarded()) {
      set_error("patch_json parse failed");
      return ST_ERR_JSON;
    }
    if (auto status = script->set_state(parsed); !status) {
      set_error(status.error().to_string());
      return ST_ERR_INTERNAL;
    }
    return ST_OK;
  });
}

int st_script_pump(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return 0;
  auto* script = handle->app->script();
  if (script == nullptr || !script->valid()) return 0;
  return static_cast<int>(script->pump_jobs());
}

int st_script_expose_supported(void) { return 1; }   // 支持真回调（见 st_app_set_callback）

// ════════════════════════════════════════════════════════════════════════════
// 跨语言回调
// ════════════════════════════════════════════════════════════════════════════
//
// 与事件轮询的分工：
//   · `st_events_poll`：UI 事件**推给**宿主（宿主每帧取一批，可能丢旧事件）
//   · `st_app_set_callback`：JS **当场调**宿主函数并等返回值（同步、不丢）
// 两者互补：前者是"发生了什么事"，后者是"帮我把这件事办了并告诉我结果"。

int st_app_set_callback(st_app app, const char* name, st_callback_fn fn, void* user) {
  clear_error();
  return guarded("st_app_set_callback", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (name == nullptr || name[0] == '\0') {
      set_error("callback name must not be empty");
      return ST_ERR_ARG;
    }

    // fn == NULL 等价于注销（方便上层写"先设后清"的循环）。
    if (fn == nullptr) {
      handle->callbacks.erase(name);
      return ST_OK;
    }

    handle->callbacks[std::string(name)] = st_app_t::CallbackEntry{fn, user};

    // 把名字接到脚本桥（如果脚本已启用）。未启用时可以之后 start() 时再补。
    expose_callback(*handle, std::string(name));
    return ST_OK;
  });
}

int st_app_remove_callback(st_app app, const char* name) {
  clear_error();
  return guarded("st_app_remove_callback", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (name == nullptr) {
      set_error("null name");
      return ST_ERR_ARG;
    }
    if (handle->callbacks.erase(name) == 0) {
      set_error(std::string("callback not found: ") + name);
      return ST_ERR_NOT_FOUND;
    }
    return ST_OK;
  });
}

int st_app_callbacks_list(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_callbacks_list", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    st::Json array = st::Json::array();
    for (const auto& [name, entry] : handle->callbacks) {
      (void)entry;
      array.push_back(name);
    }
    return write_out(array.dump(), out, cap);
  });
}

int st_app_in_callback(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr) return 0;
  return handle->callback_depth > 0 ? 1 : 0;
}

// ════════════════════════════════════════════════════════════════════════════
// 自定义绘制（Canvas）
// ════════════════════════════════════════════════════════════════════════════

namespace {

// 把元素句柄当成 Canvas 取出来（不是 Canvas 就返回 nullptr + 设错误）。
auto canvas_of(st_element element, const char* what) -> st::ui::Canvas* {
  if (element == nullptr || !valid_handle(element)) {
    set_error("invalid element handle");
    return nullptr;
  }
  auto* canvas = dynamic_cast<st::ui::Canvas*>(element->element);
  if (canvas == nullptr) {
    set_error(std::string(what) + ": element is not a Canvas (type = " +
              std::string(element->element->type()) + ")");
    return nullptr;
  }
  return canvas;
}

}  // namespace

int st_canvas_set_commands(st_element canvas, const char* commands_json) {
  clear_error();
  return guarded("st_canvas_set_commands", [&]() -> int {
    auto* target = canvas_of(canvas, "st_canvas_set_commands");
    if (target == nullptr) return ST_ERR_ARG;
    if (commands_json == nullptr) {
      set_error("null commands_json");
      return ST_ERR_ARG;
    }
    if (auto status = target->set_commands(commands_json); !status) {
      set_error(status.error().to_string());
      return ST_ERR_JSON;
    }
    return ST_OK;
  });
}

int st_canvas_get_commands(st_element canvas, char* out, int cap) {
  clear_error();
  return guarded("st_canvas_get_commands", [&]() -> int {
    auto* target = canvas_of(canvas, "st_canvas_get_commands");
    if (target == nullptr) return ST_ERR_ARG;
    return write_out(target->commands_json(), out, cap);
  });
}

int st_canvas_invalidate(st_element canvas) {
  clear_error();
  return guarded("st_canvas_invalidate", [&]() -> int {
    auto* target = canvas_of(canvas, "st_canvas_invalidate");
    if (target == nullptr) return ST_ERR_ARG;
    target->invalidate();
    return ST_OK;
  });
}

int st_canvas_diagnostics(st_element canvas, char* out, int cap) {
  clear_error();
  return guarded("st_canvas_diagnostics", [&]() -> int {
    auto* target = canvas_of(canvas, "st_canvas_diagnostics");
    if (target == nullptr) return ST_ERR_ARG;
    st::Json array = st::Json::array();
    for (const auto& message : target->diagnostics()) array.push_back(message);
    return write_out(array.dump(), out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 底层控制面：快捷键
// ════════════════════════════════════════════════════════════════════════════
//
// 设计要点：**快捷键命中不回调宿主 C 函数**，而是推一条事件进 `st_events_poll`
// （kind = "shortcut"，name = 登记名）。
//
// 为何如此：这样做与已有的「事件轮询 + 分发器」完全同一套用法——
// 宿主不需要再学一套回调 API，也不碰线程亲和与生命周期问题。
// 假如要走真回调，就必须回答「宿主函数在 UI 线程上同步执行时能否重入」
// 这类问题（回调机制里已经解决过一次，这里重复代价不划算）。

namespace {

[[nodiscard]] auto shortcut_of(int mods) -> st::ui::UiRoot::Shortcut {
  st::ui::UiRoot::Shortcut shortcut;
  shortcut.ctrl = (mods & ST_MOD_CTRL) != 0;
  shortcut.shift = (mods & ST_MOD_SHIFT) != 0;
  shortcut.alt = (mods & ST_MOD_ALT) != 0;
  shortcut.meta = (mods & ST_MOD_META) != 0;
  return shortcut;
}

}  // namespace

int st_shortcut_register(st_app app, const char* key, int mods, const char* name) {
  clear_error();
  return guarded("st_shortcut_register", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (key == nullptr || key[0] == '\0') {
      set_error("shortcut key must not be empty");
      return ST_ERR_ARG;
    }
    const std::string key_text(key);
    const std::string name_text = name != nullptr ? std::string(name) : key_text;

    auto shortcut = shortcut_of(mods);
    shortcut.key = key_text;

    // 捕获 handle（裸指针）而不是 this：与事件 observer 同一取舍。
    const bool registered = handle->app->root().register_shortcut(
        key_text, shortcut, [handle, name_text]() -> bool {
          st::ui::Event event;
          event.kind = st::ui::EventKind::KeyDown;
          event.key = name_text;
          if (auto* root = handle->app->root().content(); root != nullptr) {
            enqueue_event(*handle, event, *root, /*kind_override=*/"shortcut");
          }
          return true;   // 消费，不再下沉
        });
    if (!registered) {
      set_error("register_shortcut rejected (empty key or handler)");
      return ST_ERR_ARG;
    }
    return ST_OK;
  });
}

int st_shortcut_unregister(st_app app, const char* key, int mods) {
  clear_error();
  return guarded("st_shortcut_unregister", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (key == nullptr) {
      set_error("null key");
      return ST_ERR_ARG;
    }
    const std::size_t before = handle->app->root().shortcut_count();
    auto shortcut = shortcut_of(mods);
    shortcut.key = key;
    handle->app->root().unregister_shortcut(key, shortcut);
    if (handle->app->root().shortcut_count() == before) {
      set_error(std::string("shortcut not found: ") + key);
      return ST_ERR_NOT_FOUND;
    }
    return ST_OK;
  });
}

int st_shortcut_list(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_shortcut_list", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    st::Json array = st::Json::array();
    for (const auto& info : handle->app->root().shortcuts()) {
      st::Json item = st::Json::object();
      item["key"] = info.name;
      int mods = 0;
      if (info.mods.ctrl) mods |= ST_MOD_CTRL;
      if (info.mods.shift) mods |= ST_MOD_SHIFT;
      if (info.mods.alt) mods |= ST_MOD_ALT;
      if (info.mods.meta) mods |= ST_MOD_META;
      item["mods"] = mods;
      array.push_back(std::move(item));
    }
    return write_out(array.dump(), out, cap);
  });
}

int st_shortcut_simulate(st_app app, const char* key, int mods) {
  clear_error();
  return guarded("st_shortcut_simulate", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (key == nullptr) {
      set_error("null key");
      return ST_ERR_ARG;
    }
    // 走真实派发路径（这样断言才有效）：造一个按键事件交给 root。
    st::ui::Event event;
    event.kind = st::ui::EventKind::KeyDown;
    event.key = key;
    event.ctrl = (mods & ST_MOD_CTRL) != 0;
    event.shift = (mods & ST_MOD_SHIFT) != 0;
    event.alt = (mods & ST_MOD_ALT) != 0;
    event.meta = (mods & ST_MOD_META) != 0;
    return handle->app->root().dispatch(event) ? 1 : 0;
  });
}

// ════════════════════════════════════════════════════════════════════════════
// DPI / 视口
// ════════════════════════════════════════════════════════════════════════════
//
// 为何用 x100 整数而不是 float：C ABI 的跨语言 float 传递在各语言 FFI 里
// 都有微妙的 ABI 差异（x86 上尤其）。用整数百分比把这类问题一次性消掉。

int st_app_device_scale_x100(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return ST_ERR_ARG;
  return static_cast<int>(handle->app->device_scale() * 100.0f + 0.5f);
}

int st_app_set_device_scale_x100(st_app app, int scale) {
  clear_error();
  return guarded("st_app_set_device_scale_x100", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    if (scale <= 0) {
      set_error("scale must be positive (x100)");
      return ST_ERR_ARG;
    }
    if (auto status = handle->app->set_device_scale(static_cast<float>(scale) / 100.0f);
        !status) {
      set_error(status.error().to_string());
      return ST_ERR_UNSUPPORTED;
    }
    return ST_OK;
  });
}

int st_app_buffer_scale_x100(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return ST_ERR_ARG;
  return static_cast<int>(handle->app->buffer_scale() * 100.0f + 0.5f);
}

int st_app_viewport(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_viewport", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto size = handle->app->viewport();
    st::Json value = st::Json::object();
    value["width"] = size.width;
    value["height"] = size.height;
    return write_out(value.dump(), out, cap);
  });
}

int st_app_work_area(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_work_area", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto size = handle->app->work_area_logical();
    st::Json value = st::Json::object();
    value["width"] = size.width;
    value["height"] = size.height;
    return write_out(value.dump(), out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 焦点
// ════════════════════════════════════════════════════════════════════════════

int st_element_focus(st_element element) {
  clear_error();
  return guarded("st_element_focus", [&]() -> int {
    if (element == nullptr || !valid_handle(element)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    auto* root = root_of_element(element);
    if (root == nullptr) {
      set_error("element is not attached to an app (call st_set_root first)");
      return ST_ERR_STATE;
    }
    // 返回 1/0 而不是错误：不可聚焦是**正常的业务结果**，不是失败
    // （调用方通常就是想知道「这个能不能聚焦」）。
    return root->set_focus(element->element) ? 1 : 0;
  });
}

int st_element_is_focused(st_element element) {
  if (element == nullptr || !valid_handle(element)) return 0;
  return element->element->focused() ? 1 : 0;
}

int st_element_is_focusable(st_element element) {
  if (element == nullptr || !valid_handle(element)) return 0;
  return element->element->focusable() ? 1 : 0;
}

int st_app_focused_id(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_focused_id", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    // 焦点状态在元素上，root 没有直接 accessor；遍历找。
    std::string focused_id;
    if (auto* content = handle->app->root().content(); content != nullptr) {
      std::function<void(st::ui::Element&)> walk = [&](st::ui::Element& node) {
        if (!focused_id.empty()) return;
        if (node.focused()) {
          focused_id = node.id();
          return;
        }
        for (std::size_t index = 0; index < node.child_count(); ++index) {
          if (auto* child = node.child_at(index); child != nullptr) walk(*child);
        }
      };
      walk(*content);
    }
    return write_out(focused_id, out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 命中测试 / 几何 / 光标
// ════════════════════════════════════════════════════════════════════════════

int st_app_hit_test(st_app app, int x, int y, char* out, int cap) {
  clear_error();
  return guarded("st_app_hit_test", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    auto* hit = handle->app->root().hit_test(
        st::math::Point{static_cast<float>(x), static_cast<float>(y)});
    return write_out(hit != nullptr ? std::string(hit->id()) : std::string{}, out, cap);
  });
}

int st_element_bounds(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_bounds", [&]() -> int {
    if (element == nullptr || !valid_handle(element)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    const auto box = element->element->bounds();
    st::Json value = st::Json::object();
    value["x"] = box.x;
    value["y"] = box.y;
    value["width"] = box.width;
    value["height"] = box.height;
    return write_out(value.dump(), out, cap);
  });
}

int st_element_cursor_at(st_element element, int x, int y, char* out, int cap) {
  clear_error();
  return guarded("st_element_cursor_at", [&]() -> int {
    if (element == nullptr || !valid_handle(element)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    // x/y = INT_MIN 表示「用元素中心点」（最常见的调用形态）。
    st::math::Point point;
    if (x == INT_MIN || y == INT_MIN) {
      const auto box = element->element->bounds();
      point = st::math::Point{box.x + box.width * 0.5f, box.y + box.height * 0.5f};
    } else {
      point = st::math::Point{static_cast<float>(x), static_cast<float>(y)};
    }
    const auto cursor = element->element->cursor_at(point);
    return write_out(st::ui::mouse_cursor_name(cursor), out, cap);
  });
}

// ════════════════════════════════════════════════════════════════════════════
// 无障碍
// ════════════════════════════════════════════════════════════════════════════
//
// 为什么这组要暴露给下游语言：Canvas 这类自绘控件的内容对读屏**完全不可见**
// （绘制指令不是语义树的一部分）。而"用宿主语言写自绘控件"正是这次扩展的核心场景，
// 所以无障碍描述必须能给。

int st_element_semantics(st_element element, char* out, int cap) {
  clear_error();
  return guarded("st_element_semantics", [&]() -> int {
    if (element == nullptr || !valid_handle(element)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    const auto& target = *element->element;
    const auto flags = target.semantics_flags();
    st::Json value = st::Json::object();
    value["role"] = std::string(to_string(target.role()));
    value["type"] = std::string(target.type());
    value["text"] = target.semantics_text();
    value["value"] = target.semantics_value();
    st::Json flags_json = st::Json::object();
    flags_json["visible"] = flags.visible;
    flags_json["enabled"] = flags.enabled;
    flags_json["focused"] = flags.focused;
    flags_json["hovered"] = flags.hovered;
    flags_json["pressed"] = flags.pressed;
    flags_json["selected"] = flags.selected;
    flags_json["checked"] = flags.checked;
    flags_json["scrollable"] = flags.scrollable;
    flags_json["editable"] = flags.editable;
    value["flags"] = std::move(flags_json);
    return write_out(value.dump(), out, cap);
  });
}

int st_element_set_semantics_text(st_element element, const char* text) {
  clear_error();
  return guarded("st_element_set_semantics_text", [&]() -> int {
    if (element == nullptr || !valid_handle(element)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    // 走属性的通用路径：Canvas 的 `label` 属性就是它。
    // 不走通用路径的话，不同控件要各写一套——而"语义描述"是所有控件共有的事。
    const std::string value = text != nullptr ? text : "";
    if (!element->element->set_property("label", value)) {
      set_error("element does not support semantics text (no 'label' property)");
      return ST_ERR_UNSUPPORTED;
    }
    return ST_OK;
  });
}

// ════════════════════════════════════════════════════════════════════════════
// WebView（可选能力）
// ════════════════════════════════════════════════════════════════════════════
//
// 这一组的核心不是"把浏览器的每个功能都暴露"，而是**如实上报能力**。
//
// 踩过的现实：可选能力的失败模式几乎总是"静默降级"——嵌了浏览器但空白，
// 调用方去怀疑 HTML、怀疑路径、怀疑 CSP，却想不到是 Runtime 没装。
// 所以所有入口在不支持时都返回 ST_ERR_UNSUPPORTED，并把**人话原因**写进
// st_last_error（同时 st_webview_state 里也带一份，便于一次拿到全貌）。

namespace {

/// 取 WebView 宿主端口（不支持时返回 nullptr + 写明原因）。
[[nodiscard]] auto webview_of(st_app_t* handle, const char* what)
    -> st::ui::WebViewPort* {
  if (handle == nullptr || handle->app == nullptr) {
    set_error("null app");
    return nullptr;
  }
  if (!handle->app->webview_supported()) {
    set_error(std::string(what) + ": webview not available — " +
              handle->app->webview_unsupported_reason());
    return nullptr;
  }
  return handle->app->webview_port();
}

/// 把 Status 转成 ABI 返回码（WebView 的各操作签名各不一致，统一在这里收口）。
[[nodiscard]] auto status_to_code(const st::Status& status, const char* what) -> int {
  if (status) return ST_OK;
  set_error(std::string(what) + ": " + status.error().to_string());
  // 全部归到 UNSUPPORTED：WebView 的失败几乎都是"平台/运行时不具备"，
  // 而细分错误码在这里没有区分价值（调用方要做的事是同一件：降级）。
  return ST_ERR_UNSUPPORTED;
}

}  // namespace

// ════════════════════════════════════════════════════════════════════════════
// 多窗口
// ════════════════════════════════════════════════════════════════════════════
//
// 窗口句柄就是**字符串 id**，不引入新的不透明类型。
//
// 为什么：窗口 id 本来就是语言无关的字符串，跨语言传零成本；宿主最常做的事是
// "遍历窗口 → 对每个做同样的事"，字符串直接可用。引入句柄就得为它设计生命周期
// （何时失效？销毁后旧句柄怎么办？），而这些问题已经在元素句柄上解过一遍，
// 没有理由再来一遍。代价是每次调用一次字符串查找（窗口数是个位数，可忽略）。

namespace {

/// 取窗口 id 文本（null 视为错误）。
[[nodiscard]] auto window_id_of(const char* id, const char* what) -> std::optional<std::string> {
  if (id == nullptr || id[0] == '\0') {
    set_error(std::string(what) + ": window id must not be empty");
    return std::nullopt;
  }
  return std::string(id);
}

}  // namespace

int st_window_count(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return ST_ERR_ARG;
  return static_cast<int>(handle->app->window_count());
}

int st_window_list(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_window_list", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    st::Json array = st::Json::array();
    for (const auto& id : handle->app->window_ids()) array.push_back(id);
    return write_out(array.dump(), out, cap);
  });
}

int st_window_create(st_app app, const char* options_json, char* out, int cap) {
  clear_error();
  return guarded("st_window_create", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }

    st::app::Application::WindowRequest request;
    if (options_json != nullptr && options_json[0] != '\0') {
      const auto parsed = st::Json::parse(options_json);
      if (parsed.is_discarded() || !parsed.is_object()) {
        set_error("options_json must be a JSON object");
        return ST_ERR_JSON;
      }
      const auto text = [&parsed](const char* key) -> std::string {
        const st::Json* found = parsed.find(key);
        return (found != nullptr && found->is_string()) ? found->get<std::string>() : std::string{};
      };
      const auto number = [&parsed](const char* key, int fallback) -> int {
        const st::Json* found = parsed.find(key);
        return (found != nullptr && found->is_number()) ? found->get<int>() : fallback;
      };
      const auto flag = [&parsed](const char* key, bool fallback) -> bool {
        const st::Json* found = parsed.find(key);
        return (found != nullptr && found->is_boolean()) ? found->get<bool>() : fallback;
      };

      request.id = text("id");
      request.title = text("title");
      request.width = number("width", request.width);
      request.height = number("height", request.height);
      request.resizable = flag("resizable", request.resizable);
      request.decorations = flag("decorations", request.decorations);
    }

    auto created = handle->app->create_window(request);
    if (!created) {
      set_error(created.error().message);
      return ST_ERR_STATE;
    }
    // 回传 id，但**返回码是 ST_OK 而不是字节数**：
    // 这一个函数里有两件事（"成功了吗" 与 "id 是什么"），
    // 让返回值身兼二职会让调用方分不清"成功"和"id 长度恰好为 0"。
    (void)write_out(*created, out, cap);
    return ST_OK;
  });
}

int st_window_destroy(st_app app, const char* window_id) {
  clear_error();
  return guarded("st_window_destroy", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_destroy");
    if (!id) return ST_ERR_ARG;
    if (auto status = handle->app->destroy_window(*id); !status) {
      set_error(status.error().message);
      return ST_ERR_NOT_FOUND;
    }
    return ST_OK;
  });
}

int st_window_set_root(st_app app, const char* window_id, st_element root) {
  clear_error();
  return guarded("st_window_set_root", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_set_root");
    if (!id) return ST_ERR_ARG;

    auto* ui_root = handle->app->window_ui_root(*id);
    if (ui_root == nullptr) {
      set_error("找不到窗口：" + *id);
      return ST_ERR_NOT_FOUND;
    }
    if (root == nullptr) {
      ui_root->set_content(nullptr);   // 清空界面
      return ST_OK;
    }
    if (!valid_handle(root)) {
      set_error("invalid element handle");
      return ST_ERR_HANDLE;
    }
    if (!root->owns) {
      set_error("handle is already owned by a tree");
      return ST_ERR_OWNED;
    }
    // 所有权转移：与 st_set_root 完全同一语义（树交给 UiRoot 管，句柄退役）
    std::unique_ptr<st::ui::Element> owned(root->element);
    ui_root->set_content(std::move(owned));
    retire_handle(root);
    return ST_OK;
  });
}

int st_window_find(st_app app, const char* window_id, const char* selector, st_element* out) {
  clear_error();
  return guarded("st_window_find", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_find");
    if (!id) return ST_ERR_ARG;
    if (selector == nullptr) {
      set_error("null selector");
      return ST_ERR_ARG;
    }
    auto* ui_root = handle->app->window_ui_root(*id);
    if (ui_root == nullptr) {
      set_error("找不到窗口：" + *id);
      return ST_ERR_NOT_FOUND;
    }
    // 用 query_elements 而不是 UiRoot::find：后者只认 id，
    // 而调用方写 `#id` 是选择器语法（与 st_element_find 一致才算同一套用法）。
    auto* content = ui_root->content();
    if (content == nullptr) {
      set_error("该窗口还没有界面树");
      return ST_ERR_NOT_FOUND;
    }
    auto found = st::ui::query_elements(*ui_root, selector, 1);
    if (!found) {
      set_error(found.error().to_string());
      return ST_ERR_ARG;
    }
    if (found->empty()) {
      set_error(std::string("no element matches ") + selector);
      return ST_ERR_NOT_FOUND;
    }
    if (out != nullptr) *out = make_handle((*found)[0], /*owns=*/false, handle);
    return ST_OK;
  });
}

/// 返回指针形态的窗口内查找（供 FFI 绑不起来出参的语言用）。
///
/// 为何要多一个：某些 FFI 桥（如 Node 的 koffi 3.x）对 `void**` 出参的写入
/// 需要额外的类型推断提示，写不对时会**静默留空**而不报错——症状是
/// "set_root 成功但 find 返回 null"，排查成本极高。返回指针的形态没有这个问题。
st_element st_window_find_ptr(st_app app, const char* window_id, const char* selector) {
  clear_error();
  try {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return nullptr;
    }
    if (window_id == nullptr || selector == nullptr) {
      set_error("null window id or selector");
      return nullptr;
    }
    auto* ui_root = handle->app->window_ui_root(window_id);
    if (ui_root == nullptr) {
      set_error(std::string("找不到窗口：") + window_id);
      return nullptr;
    }
    auto found = st::ui::query_elements(*ui_root, selector, 1);
    if (!found || found->empty()) return nullptr;   // 找不到不是错误
    return make_handle((*found)[0], /*owns=*/false, handle);
  } catch (const std::exception& error) {
    set_error(std::string("st_window_find_ptr: ") + error.what());
    return nullptr;
  }
}

int st_window_build_xml(st_app app, const char* window_id, const char* xml, char* report_out,
                        int report_cap, st_element* out) {
  clear_error();
  return guarded("st_window_build_xml", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_build_xml");
    if (!id) return ST_ERR_ARG;
    if (xml == nullptr) {
      set_error("null xml");
      return ST_ERR_ARG;
    }
    auto* ui_root = handle->app->window_ui_root(*id);
    if (ui_root == nullptr) {
      set_error("找不到窗口：" + *id);
      return ST_ERR_NOT_FOUND;
    }
    st::ui::XmlBuildReport build_report;
    auto built = st::ui::build_from_xml(xml, &build_report);
    if (report_out != nullptr) {
      write_out(report_to_json(build_report), report_out, report_cap);
    }
    if (built == nullptr) {
      set_error("build_from_xml failed (see report)");
      return ST_ERR_STATE;
    }
    st::ui::Element* raw = built.get();
    ui_root->set_content(std::move(built));
    if (out != nullptr) *out = make_handle(raw, /*owns=*/false, handle);
    return ST_OK;
  });
}

int st_window_show(st_app app, const char* window_id) {
  clear_error();
  return guarded("st_window_show", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_show");
    if (!id) return ST_ERR_ARG;
    if (*id == "main") return handle->app->window_restore() ? ST_OK : ST_ERR_UNSUPPORTED;
    return ST_ERR_UNSUPPORTED;   // 子窗口的显隐需后端支持，当前后端未暴露
  });
}

int st_window_hide(st_app app, const char* window_id) {
  clear_error();
  return guarded("st_window_hide", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_hide");
    if (!id) return ST_ERR_ARG;
    if (*id == "main") return handle->app->window_minimize() ? ST_OK : ST_ERR_UNSUPPORTED;
    return ST_ERR_UNSUPPORTED;
  });
}

int st_window_set_title(st_app app, const char* window_id, const char* title) {
  clear_error();
  return guarded("st_window_set_title", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_set_title");
    if (!id) return ST_ERR_ARG;
    if (*id != "main") {
      set_error("子窗口标题修改暂未支持（先用 create 时给 title）");
      return ST_ERR_UNSUPPORTED;
    }
    (void)title;
    set_error("主窗口标题修改暂未支持（后端未暴露 set_title）");
    return ST_ERR_UNSUPPORTED;
    return ST_OK;
  });
}

int st_window_set_bounds(st_app app, const char* window_id, int x, int y, int width, int height) {
  clear_error();
  return guarded("st_window_set_bounds", [&]() -> int {
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_set_bounds");
    if (!id) return ST_ERR_ARG;
    set_error("窗口几何调整暂未支持（后端未暴露 set_position/set_size）");
    return ST_ERR_UNSUPPORTED;
  });
}

int st_window_state(st_app app, const char* window_id, char* out, int cap) {
  clear_error();
  return guarded("st_window_state", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_state");
    if (!id) return ST_ERR_ARG;

    st::Json value = st::Json::object();
    value["id"] = *id;
    value["title"] = handle->app->window_title(*id);
    value["visible"] = handle->app->window_visible(*id);
    const auto size = handle->app->window_size(*id);
    value["width"] = size.width;
    value["height"] = size.height;
    value["close_requested"] = handle->app->window_close_requested(*id);
    return write_out(value.dump(), out, cap);
  });
}

int st_window_capture(st_app app, const char* window_id, const char* args_json, char* out, int cap) {
  clear_error();
  return guarded("st_window_capture", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto id = window_id_of(window_id, "st_window_capture");
    if (!id) return ST_ERR_ARG;
    if (*id != "main") {
      // 子窗口截图需要拿到它的 framebuffer；后端接口有，但把它翻成 PNG 的
      // 那条路径当前只在主窗口上接通。明确报不支持，别静默返回主窗口的图
      //（那会让调用方拿到"看起来对但其实是另一个窗口"的截图）。
      set_error("子窗口截图暂未支持（会返回另一个窗口的画面，故明确拒绝）");
      return ST_ERR_UNSUPPORTED;
    }
    // 主窗口截图：与 st_capture 同一条实现（避免两处落盘策略漂移）
    st::math::IntRect region{};
    bool has_region = false;
    if (args_json != nullptr && args_json[0] != '\0') {
      const auto args = st::Json::parse(args_json);
      if (!args.is_discarded() && args.is_object()) {
        if (const st::Json* region_node = args.find("region");
            region_node != nullptr && region_node->is_object()) {
          region.x = json_get<int>(*region_node, "x", 0);
          region.y = json_get<int>(*region_node, "y", 0);
          region.width = json_get<int>(*region_node, "width", 0);
          region.height = json_get<int>(*region_node, "height", 0);
          has_region = region.width > 0 && region.height > 0;
        }
      }
    }
    const std::string suffix = "st-c-" + std::to_string(st::time::now_ms()) + ".png";
    const std::string path = handle->screenshot_dir.empty() ? suffix
                                                           : handle->screenshot_dir + "/" + suffix;
    const auto saved =
        handle->app->capture_to_file(path, has_region ? region : st::math::IntRect{});
    if (!saved) {
      set_error(saved.error().to_string());
      return ST_ERR_INTERNAL;
    }
    return write_out(saved->path, out, cap);
  });
}

int st_window_close_requested(st_app app, const char* window_id) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return ST_ERR_ARG;
  if (window_id == nullptr) return ST_ERR_ARG;
  return handle->app->window_close_requested(window_id) ? 1 : 0;
}

int st_window_focused(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_window_focused", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    // 主窗口关掉了就是没窗口有焦点；子窗口的焦点归属暂不追踪（后端未暴露
    // "哪个 HWND 是前台"的统一接口）。如实报告当前能力：
    if (handle->app->window_close_requested("main")) return write_out(std::string{}, out, cap);
    return write_out(std::string("main"), out, cap);
  });
}

int st_webview_supported(st_app app) {
  auto* handle = app_of(app);
  if (handle == nullptr || handle->app == nullptr) return 0;
  return handle->app->webview_supported() ? 1 : 0;
}

int st_webview_unsupported_reason(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_webview_unsupported_reason", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    return write_out(handle->app->webview_unsupported_reason(), out, cap);
  });
}

int st_webview_create(st_app app, const char* bounds_json) {
  clear_error();
  return guarded("st_webview_create", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_create");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;

    // bounds 缺省 = 铺满整窗
    auto* handle = app_of(app);
    st::math::Rect bounds;
    if (bounds_json != nullptr && bounds_json[0] != '\0') {
      const auto parsed = st::Json::parse(bounds_json);
      if (parsed.is_discarded() || !parsed.is_object()) {
        set_error("bounds_json must be a JSON object {x,y,width,height}");
        return ST_ERR_JSON;
      }
      const auto number = [&parsed](const char* key) -> float {
        const st::Json* found = parsed.find(key);
        if (found == nullptr || !found->is_number()) return 0.0f;
        return static_cast<float>(found->get<double>());
      };
      bounds = st::math::Rect{number("x"), number("y"), number("width"), number("height")};
    } else {
      const auto viewport = handle->app->viewport();
      bounds = st::math::Rect{0.0f, 0.0f, viewport.width, viewport.height};
    }
    return status_to_code(port->webview_create(bounds), "webview_create");
  });
}

int st_webview_destroy(st_app app) {
  clear_error();
  return guarded("st_webview_destroy", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_destroy");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    port->webview_destroy();
    return ST_OK;
  });
}

int st_webview_navigate(st_app app, const char* url) {
  clear_error();
  return guarded("st_webview_navigate", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_navigate");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    if (url == nullptr || url[0] == '\0') {
      set_error("null or empty url");
      return ST_ERR_ARG;
    }
    return status_to_code(port->webview_navigate(url), "webview_navigate");
  });
}

int st_webview_load_html(st_app app, const char* html) {
  clear_error();
  return guarded("st_webview_load_html", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_load_html");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    if (html == nullptr) {
      set_error("null html");
      return ST_ERR_ARG;
    }
    return status_to_code(port->webview_load_html(html), "webview_load_html");
  });
}

int st_webview_execute_script(st_app app, const char* script) {
  clear_error();
  return guarded("st_webview_execute_script", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_execute_script");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    if (script == nullptr) {
      set_error("null script");
      return ST_ERR_ARG;
    }
    // 第二个参数是出参（JS 结果的 JSON 文本）。
    // 本接口不把结果回传给调用方：WebView 的 JS 执行在页面侧本来就是异步的，
    // 同步拿结果只能靠阻塞等待，而阻塞会把调用方的 UI 卡住。
    // 需要结果时用 st_webview_post_message 让页面主动发回来（走事件）。
    std::string result;
    return status_to_code(port->webview_execute_script(script, result),
                          "webview_execute_script");
  });
}

int st_webview_post_message(st_app app, const char* text) {
  clear_error();
  return guarded("st_webview_post_message", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_post_message");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    return status_to_code(port->webview_post_message(text != nullptr ? text : ""),
                          "webview_post_message");
  });
}

int st_webview_reload(st_app app) {
  clear_error();
  return guarded("st_webview_reload", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_reload");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    return status_to_code(port->webview_reload(), "webview_reload");
  });
}

int st_webview_stop(st_app app) {
  clear_error();
  return guarded("st_webview_stop", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_stop");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    return status_to_code(port->webview_stop(), "webview_stop");
  });
}

int st_webview_go_back(st_app app) {
  clear_error();
  return guarded("st_webview_go_back", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_go_back");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    return status_to_code(port->webview_go_back(), "webview_go_back");
  });
}

int st_webview_go_forward(st_app app) {
  clear_error();
  return guarded("st_webview_go_forward", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_go_forward");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    return status_to_code(port->webview_go_forward(), "webview_go_forward");
  });
}

int st_webview_set_zoom(st_app app, int zoom_x100) {
  clear_error();
  return guarded("st_webview_set_zoom", [&]() -> int {
    auto* port = webview_of(app_of(app), "st_webview_set_zoom");
    if (port == nullptr) return ST_ERR_UNSUPPORTED;
    if (zoom_x100 <= 0) {
      set_error("zoom must be positive (x100)");
      return ST_ERR_ARG;
    }
    return status_to_code(port->webview_set_zoom(static_cast<double>(zoom_x100) / 100.0),
                          "webview_set_zoom");
  });
}

int st_webview_state(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_webview_state", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }

    // 无论支不支持都返回一个完整 JSON：调用方一次就能拿到
    // "能不能用 + 为什么不能用 + 用起来是什么样"。
    st::Json value = st::Json::object();
    const bool supported = handle->app->webview_supported();
    value["supported"] = supported;
    if (!supported) {
      value["reason"] = handle->app->webview_unsupported_reason();
      return write_out(value.dump(), out, cap);
    }

    if (auto* port = handle->app->webview_port(); port != nullptr) {
      const auto state = port->webview_state();
      value["url"] = state.url;
      value["title"] = state.title;
      value["loading"] = state.loading;
      value["can_go_back"] = state.can_go_back;
      value["can_go_forward"] = state.can_go_forward;
      value["zoom"] = state.zoom;
    }
    return write_out(value.dump(), out, cap);
  });
}

int st_app_semantics_tree(st_app app, char* out, int cap) {
  clear_error();
  return guarded("st_app_semantics_tree", [&]() -> int {
    auto* handle = app_of(app);
    if (handle == nullptr || handle->app == nullptr) {
      set_error("null app");
      return ST_ERR_ARG;
    }
    const auto tree = handle->app->root().semantics();

    std::function<st::Json(const st::ui::SemanticsNode&)> convert =
        [&](const st::ui::SemanticsNode& node) -> st::Json {
      st::Json item = st::Json::object();
      item["id"] = node.id;
      item["role"] = std::string(to_string(node.role));
      item["text"] = node.text;
      item["value"] = node.value;
      st::Json flags = st::Json::object();
      flags["visible"] = node.flags.visible;
      flags["enabled"] = node.flags.enabled;
      flags["focused"] = node.flags.focused;
      flags["hovered"] = node.flags.hovered;
      flags["pressed"] = node.flags.pressed;
      flags["selected"] = node.flags.selected;
      flags["checked"] = node.flags.checked;
      flags["scrollable"] = node.flags.scrollable;
      flags["editable"] = node.flags.editable;
      item["flags"] = std::move(flags);
      if (!node.children.empty()) {
        st::Json children = st::Json::array();
        for (const auto& child : node.children) children.push_back(convert(child));
        item["children"] = std::move(children);
      }
      return item;
    };

    return write_out(convert(tree).dump(), out, cap);
  });
}

int st_canvas_painted_count(st_element canvas) {
  auto* target = canvas_of(canvas, "st_canvas_painted_count");
  if (target == nullptr) return ST_ERR_ARG;
  return static_cast<int>(target->last_painted_commands());
}

}  // extern "C"
