// 霜天 Go 绑定 —— 惯用封装。
//
// ## ⚠ 本包最重要的一件事：LockOSThread
//
// Go 的 runtime 会在**任意 OS 线程**上调度 goroutine。而霜天的主循环有线程亲和
// （Win32 窗口消息、绘制、事件派发都必须同一条线程）。若不锁线程，Go 会在
// 某个时刻把当前 goroutine 换到另一条 OS 线程上——**霜天主循环随即静默挂死**。
//
// 实测：不 LockOSThread 时，应用在"控制通道已启动"之后**再无进展**（等 30 秒不动）；
// 加了一行 runtime.LockOSThread() 后，同一段代码 110ms 跑完 3 帧并正常退出。
//
// 因此本包的 `Run()` / `Start()` 内部强制锁定，**不提供关闭开关**：
// 这不是一个"高级选项"，而是一个"忘了就静默坏掉"的前提。
//
// ## 主循环归 Go
//
// 与其它绑定一致：霜天提供 Tick()，Go 自己循环。这样 Go 的 goroutine 模型
// 与霜天的线程亲和才能共存——业务逻辑放在其它 goroutine 里，只把界面操作
// 通过 channel 交回锁定的主线程。
package shuangtian

/*
#cgo CFLAGS: -I${SRCDIR}/../../../include
#cgo LDFLAGS: -L${SRCDIR}/../../../build/dev/bin -lst_c
#include <stdlib.h>
#include "st/c/st_c.h"

// ── 跨语言回调的 C 侧入口（2026-12-23）──
//
// cgo 不能把 Go 函数直接当 C 函数指针传给外部库：
// //export 生成的是一个普通的 C 符号，但它的**地址**在 Go 里拿不到。
// 所以这里写一个 static 包装函数，它的地址可以（C.wrapper）取到，
// 它内部再调 Go 导出的符号。
//
// 为何不直接把 Go 函数名当 extern 用：cgo 要求所有跨语言的 Go 函数
// 都在**同一个文件的 preamble 之后**用 //export 声明，
// 而 preamble 里只能声明，不能定义——只能靠这层 static 包装。
// 为何声明成非 const：cgo 的 //export 会生成
//   char* stGoCallback(char* name, char* argsJson, void* user)
// 签名，而 C 不允许 const 与非 const 参数类型的声明共存（它们是不兼容类型）。
// 而 `st_callback_fn` 要的是 const —— 所以包装层做 const → 非 const 的转换。
// 为何这样写：cgo 的 //export 总是生成 `char* stGoCallback(char*, char*, void*)`
// （非 const 参数），而 C 不允许 const 与非 const 函数签名共存（不兼容类型）。
// 所以直接声明成 //export 生成的形状，再用 st_callback_fn_mut 这个
// 类型别名 cast 一次——语义完全相同（C 侧只读这两个串）。
//
// 不用 inline 包装函数的原因（两个都踩过）：
//   · 普通函数 → multiple definition（preamble 被包含进多个 TU）；
//   · static 函数 → 地址在 Go 侧取不到（undefined reference）。
// 直接传 //export 生成的符号地址最干净。
extern char* stGoCallback(char* name, char* args_json, void* user);
*/
import "C"

import (
	"encoding/json"
	"errors"
	"fmt"
	"runtime"
	"strings"
	"sync/atomic"
	"sync"
	"time"
	"unsafe"
)

// ── 错误码（与 st_c.h 的 enum 一致） ──
const (
	ErrArg         = -1
	ErrState       = -2
	ErrHandle      = -3
	ErrDeadHandle  = -4
	ErrOwned       = -5
	ErrNotFound    = -6
	ErrBuffer      = -7
	ErrJSON        = -8
	ErrInternal    = -9
	ErrUnsupported = -10
	ErrBusy        = -11
)

// Error 是 ABI 层失败（携带错误码与 C 侧原文）。
type Error struct {
	Code    int
	Name    string
	Message string
}

func (e *Error) Error() string {
	if e.Message != "" {
		return fmt.Sprintf("%s(%d): %s", e.Name, e.Code, e.Message)
	}
	return fmt.Sprintf("%s(%d)", e.Name, e.Code)
}

// Is 判断是否某个错误码（配合 errors.Is 使用）。
func (e *Error) Is(target error) bool {
	var other *Error
	if errors.As(target, &other) {
		return e.Code == other.Code
	}
	return false
}

func lastError() string {
	return C.GoString(C.st_last_error())
}

func errorName(code C.int) string {
	return C.GoString(C.st_error_name(code))
}

func check(code C.int, context string) error {
	if code >= 0 {
		return nil
	}
	message := lastError()
	if context != "" {
		message = context + ": " + message
	}
	return &Error{Code: int(code), Name: errorName(code), Message: message}
}

// ── 缓冲读取（严格按 st_c.h 的两段式约定） ──

// readInto 用两段式读字符串：先问长度，再按需分配。
//
// 为什么必须两段式（2026-12-23 实测踩到）：
// 本函数原先用**固定 128 KB 缓冲**，而 ABI 的 `write_out` 在 cap 不足时会
// 写 `out[0]='\0'` 并把**真实所需长度**返回。调用方的判断是 `code < 0` 才算错，
// 于是超长字符串会**静默读回空串**：
//
//     200 KB 文本 -> readback=0，err=<nil>，调用方完全不知道数据没了
//
// 两段式的代价是一次额外 FFI 调用（纳秒级）；不做的代价是**静默数据丢失**。
// 「猜一个大缓冲」不是替代方案：猜 128 KB 漏 200 KB，猜 8 MB 则每次白分配 8 MB，
// 而且猜错永远是静默的。
func readInto(call func(buf *C.char, cap C.int) C.int) (string, error) {
	// ① 只问长度（buf=NULL, cap=0 时 write_out 不写数据，只返回所需字节数）
	needed := call(nil, 0)
	if needed < 0 {
		return "", check(needed, "read")
	}
	if needed == 0 {
		return "", nil
	}

	// ② 开一个必然装得下的缓冲（needed + 1 给 NUL）
	buffer := C.malloc(C.size_t(needed + 1))
	if buffer == nil {
		return "", &Error{Code: ErrInternal, Name: "internal", Message: "malloc failed"}
	}
	defer C.free(buffer)
	written := call((*C.char)(buffer), C.int(needed+1))
	if written < 0 {
		return "", check(written, "read")
	}
	return C.GoString((*C.char)(buffer)), nil
}

// Version 返回 C ABI 的版本串。
func Version() string { return C.GoString(C.st_version()) }

// ABIVersion 返回 ABI 整数版本。
func ABIVersion() int { return int(C.st_abi_version()) }

// CheckABI 校验主版本；不匹配返回错误（绑定的启动自检）。
func CheckABI() error {
	actual := ABIVersion()
	if actual/10000 != 1 {
		return &Error{
			Code:    ErrUnsupported,
			Name:    "abi_mismatch",
			Message: fmt.Sprintf("ABI 主版本不匹配：Go 绑定要 10000，库是 %d", actual),
		}
	}
	return nil
}

// ── 选项 ──

// Options 是应用启动选项（对应 st_c.h 的 options_json）。
type Options struct {
	Width          int
	Height         int
	Headless       bool
	Title          string
	Scale          float64
	Renderer       string
	Theme          string
	EnableScript   bool
	FillWorkArea   bool
	Decorations    bool
	ScreenshotDir  string
}

// DefaultOptions 给出一份与 C 侧默认值一致的选项。
func DefaultOptions() Options {
	return Options{
		Width:        1280,
		Height:       720,
		Headless:     false,
		Title:        "",
		Scale:        0,
		Renderer:     "",
		Theme:        "",
		EnableScript: false,
		FillWorkArea: true,
		Decorations:  false,
	}
}

func (o Options) toJSON() string {
	payload := map[string]any{
		"width":          o.Width,
		"height":         o.Height,
		"headless":       o.Headless,
		"fill_work_area": o.FillWorkArea,
		"decorations":    o.Decorations,
		"enable_script":  o.EnableScript,
	}
	// 只在非默认时下发，让 C 侧默认值继续生效（避免两处默认值漂移）
	if o.Title != "" {
		payload["title"] = o.Title
	}
	if o.Scale != 0 {
		payload["scale"] = o.Scale
	}
	if o.Renderer != "" {
		payload["renderer"] = o.Renderer
	}
	if o.Theme != "" {
		payload["theme"] = o.Theme
	}
	if o.ScreenshotDir != "" {
		payload["screenshot_dir"] = o.ScreenshotDir
	}
	raw, _ := json.Marshal(payload)
	return string(raw)
}

// BuildReport 是 XML 建树诊断。
type BuildReport struct {
	UnknownTags         []string `json:"unknown_tags"`
	UnknownAttributes   []string `json:"unknown_attributes"`
	IneffectiveAttrs    []string `json:"ineffective_attributes"`
	ParseWarning        string   `json:"parse_warning"`
	Elements            int      `json:"elements"`
	Clean               bool     `json:"clean"`
}

// ── Element ──

// Element 是一个界面元素的句柄。
//
// handle 用 C.st_element（= *C.struct_st_element_t）而不是 unsafe.Pointer：
// cgo 为每个 typedef 生成**独立的 Go 类型**，混用会在调用处报类型不匹配。
// 这是 cgo 的一个固定坑，不是 ABI 的问题。
type Element struct {
	handle C.st_element
	app    *App
	owned  bool
	mu     sync.Mutex
}

// Alive 报告句柄是否仍有效（不解引用）。
func (e *Element) Alive() bool {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.handle != nil && C.st_element_is_alive(e.handle) == 1
}

func (e *Element) require() (C.st_element, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.handle == nil {
		return nil, &Error{Code: ErrHandle, Name: "handle", Message: "element handle is null"}
	}
	if C.st_element_is_alive(e.handle) != 1 {
		return nil, &Error{
			Code:    ErrDeadHandle,
			Name:    "dead_handle",
			Message: "element handle is dead (already released or transferred to a tree)",
		}
	}
	return e.handle, nil
}

// Type 返回元素类型名。
func (e *Element) Type() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_type(handle, buf, cap)
	})
}

// Text 返回元素文本。
func (e *Element) Text() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_text(handle, buf, cap)
	})
}

// ID 返回元素 id。
func (e *Element) ID() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_get_id(handle, buf, cap)
	})
}

// Snapshot 返回完整快照。
func (e *Element) Snapshot() (map[string]any, error) {
	handle, err := e.require()
	if err != nil {
		return nil, err
	}
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_get(handle, buf, cap)
	})
	if err != nil {
		return nil, err
	}
	var result map[string]any
	if raw == "" {
		return result, nil
	}
	if err := json.Unmarshal([]byte(raw), &result); err != nil {
		return nil, &Error{Code: ErrJSON, Name: "json", Message: err.Error()}
	}
	return result, nil
}

// PropertyNames 返回该元素支持的可写属性名。
func (e *Element) PropertyNames() ([]string, error) {
	handle, err := e.require()
	if err != nil {
		return nil, err
	}
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_property_names(handle, buf, cap)
	})
	if err != nil {
		return nil, err
	}
	var names []string
	if raw != "" {
		_ = json.Unmarshal([]byte(raw), &names)
	}
	return names, nil
}

// SetResult 是批量设属性的结果。
type SetResult struct {
	Changed  []string          `json:"changed"`
	Rejected []RejectedProperty `json:"rejected"`
}

// RejectedProperty 是被拒的属性。
type RejectedProperty struct {
	Name   string `json:"name"`
	Reason string `json:"reason"`
}

// Set 批量设属性。拼错的属性名会出现在 Rejected 里（不静默吞笔误）。
func (e *Element) Set(props map[string]any) (SetResult, error) {
	handle, err := e.require()
	if err != nil {
		return SetResult{}, err
	}
	raw, err := json.Marshal(props)
	if err != nil {
		return SetResult{}, &Error{Code: ErrJSON, Name: "json", Message: err.Error()}
	}
	propsC := C.CString(string(raw))
	defer C.free(unsafe.Pointer(propsC))

	const cap = 8192
	changedBuf := C.malloc(cap)
	defer C.free(changedBuf)
	rejectedBuf := C.malloc(cap)
	defer C.free(rejectedBuf)

	code := C.st_element_set(handle, propsC, (*C.char)(changedBuf), cap, (*C.char)(rejectedBuf), cap)
	if err := check(code, "set"); err != nil {
		return SetResult{}, err
	}
	result := SetResult{}
	if text := C.GoString((*C.char)(changedBuf)); text != "" {
		_ = json.Unmarshal([]byte(text), &result.Changed)
	}
	if text := C.GoString((*C.char)(rejectedBuf)); text != "" {
		_ = json.Unmarshal([]byte(text), &result.Rejected)
	}
	return result, nil
}

// SetText 是 Set({text: ...}) 的便捷形式。
func (e *Element) SetText(text string) error {
	_, err := e.Set(map[string]any{"text": text})
	return err
}

// Invoke 触发动作，返回**元素是否真的处理了**（handled 才是权威答复）。
func (e *Element) Invoke(action, argument string) (bool, error) {
	handle, err := e.require()
	if err != nil {
		return false, err
	}
	actionC := C.CString(action)
	defer C.free(unsafe.Pointer(actionC))
	argC := C.CString(argument)
	defer C.free(unsafe.Pointer(argC))
	var handled C.int
	code := C.st_element_invoke_handled(handle, actionC, argC, &handled)
	if err := check(code, "invoke"); err != nil {
		return false, err
	}
	return handled == 1, nil
}

// AddChild 挂一个子元素（所有权交给树）。
func (e *Element) AddChild(child *Element) error {
	parent, err := e.require()
	if err != nil {
		return err
	}
	childHandle, err := child.require()
	if err != nil {
		return err
	}
	if err := check(C.st_element_add_child(parent, childHandle), "add_child"); err != nil {
		return err
	}
	child.markTransferred()
	return nil
}

// RemoveChild 从树上摘下子元素。
func (e *Element) RemoveChild(child *Element) error {
	parent, err := e.require()
	if err != nil {
		return err
	}
	childHandle, err := child.require()
	if err != nil {
		return err
	}
	return check(C.st_element_remove_child(parent, childHandle), "remove_child")
}

// Find 按选择器找第一个子孙。
func (e *Element) Find(selector string) (*Element, error) {
	if e.app == nil {
		return nil, &Error{Code: ErrState, Name: "state", Message: "element has no app context"}
	}
	return e.app.Find(selector)
}

// Release 显式释放（仅当还没交给树时）。

// ── 快捷键 ──
//
// 快捷键命中**不回调宿主函数**，而是推一条事件进 PollEvents。
// 这与已有的 On/Pump 同一套用法，宿主不必学第二套机制。

// 修饰键位标志（与 C ABI 的 ST_MOD_* 一致）。
const (
	ModCtrl  = 1
	ModShift = 2
	ModAlt   = 4
	ModMeta  = 8
)

// RegisterShortcut 注册全局快捷键。mods 是 Mod* 的位组合。

// ── 多窗口 ──
//
// 窗口句柄就是字符串 id（不引入新的不透明类型）。主窗口恒为 "main"，
// 且不可销毁——Tick 与宿主循环都以它为主轴。

// WindowCount 窗口总数（含主窗口，恒 >= 1）。
func (a *App) WindowCount() int {
	if a.handle == nil {
		return 0
	}
	return int(C.st_window_count(a.handle))
}

// WindowIds 全部窗口 id（JSON 数组文本，主窗口 "main" 在首位）。
func (a *App) WindowIds() (string, error) {
	if a.handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_window_list(a.handle, buf, cap)
	})
}

// CreateWindow 创建子窗口，返回实际使用的 id（id 留空时自动命名 win-N）。
func (a *App) CreateWindow(windowID, title string, width, height int) (string, error) {
	if a.handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	json := fmt.Sprintf(`{"id":"%s","title":"%s","width":%d,"height":%d}`,
		windowID, title, width, height)
	cjson := C.CString(json)
	defer C.free(unsafe.Pointer(cjson))
	// ⚠ st_window_create 返回的是**状态码**（0 = 成功），不是所需长度。
	// 不能走 readInto 那套「先探头再读」——按长度口径读会得到空串，
	// 因为成功码恰好是 0（实测踩到）。
	const capacity = 256
	buffer := (*C.char)(C.malloc(capacity))
	defer C.free(unsafe.Pointer(buffer))
	if code := C.st_window_create(a.handle, cjson, buffer, capacity); code < 0 {
		return "", check(code, "create_window")
	}
	return C.GoString(buffer), nil
}

// DestroyWindow 销毁子窗口（主窗口 "main" 不可销毁）。
func (a *App) DestroyWindow(windowID string) error {
	if a.handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	cid := C.CString(windowID)
	defer C.free(unsafe.Pointer(cid))
	if code := C.st_window_destroy(a.handle, cid); code < 0 {
		return check(code, "destroy_window")
	}
	return nil
}

// SetWindowRoot 把界面树挂到指定窗口。
func (a *App) SetWindowRoot(windowID string, root *Element) error {
	if a.handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	cid := C.CString(windowID)
	defer C.free(unsafe.Pointer(cid))
	var rootHandle C.st_element
	if root != nil {
		rootHandle = root.handle
	}
	if code := C.st_window_set_root(a.handle, cid, rootHandle); code < 0 {
		return check(code, "set_window_root")
	}
	return nil
}

// WindowState 窗口状态（JSON 文本）。
func (a *App) WindowState(windowID string) (string, error) {
	if a.handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	cid := C.CString(windowID)
	defer C.free(unsafe.Pointer(cid))
	// 同上：返回状态码而非长度。
	const capacity = 4096
	buffer := (*C.char)(C.malloc(capacity))
	defer C.free(unsafe.Pointer(buffer))
	if code := C.st_window_state(a.handle, cid, buffer, capacity); code < 0 {
		return "", check(code, "window_state")
	}
	return C.GoString(buffer), nil
}

// WindowCloseRequested 该窗口是否请求关闭。
func (a *App) WindowCloseRequested(windowID string) bool {
	if a.handle == nil {
		return false
	}
	cid := C.CString(windowID)
	defer C.free(unsafe.Pointer(cid))
	return C.st_window_close_requested(a.handle, cid) == 1
}

func (a *App) RegisterShortcut(key string, mods int, name string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	if code := C.st_shortcut_register(handle, ckey, C.int(mods), cname); code < 0 {
		return check(code, "register_shortcut")
	}
	return nil
}

// UnregisterShortcut 注销快捷键。
func (a *App) UnregisterShortcut(key string, mods int) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	if code := C.st_shortcut_unregister(handle, ckey, C.int(mods)); code < 0 {
		return check(code, "unregister_shortcut")
	}
	return nil
}

// Shortcuts 已注册的快捷键（JSON 数组文本）。
func (a *App) Shortcuts() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_shortcut_list(handle, buf, cap)
	})
}

// SimulateShortcut 模拟触发快捷键。返回是否命中。
func (a *App) SimulateShortcut(key string, mods int) (bool, error) {
	handle := a.handle
	if handle == nil {
		return false, &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	return C.st_shortcut_simulate(handle, ckey, C.int(mods)) == 1, nil
}

// ── DPI / 视口 ──
//
// 对外是 float64（1.5 倍），内部走 ABI 的 x100 整数——
// 用整数是为了消掉跨语言 ABI 的浮点传递差异。

// DeviceScale 设备缩放（DPI/96）。
func (a *App) DeviceScale() (float64, error) {
	handle := a.handle
	if handle == nil {
		return 0, &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return float64(C.st_app_device_scale_x100(handle)) / 100.0, nil
}

// SetDeviceScale 设设备缩放（1.5 = 150%）。
func (a *App) SetDeviceScale(scale float64) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	if code := C.st_app_set_device_scale_x100(handle, C.int(scale*100+0.5)); code < 0 {
		return check(code, "set_device_scale")
	}
	return nil
}

// BufferScale 缓冲倍率。
func (a *App) BufferScale() (float64, error) {
	handle := a.handle
	if handle == nil {
		return 0, &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return float64(C.st_app_buffer_scale_x100(handle)) / 100.0, nil
}

// Viewport 视口尺寸（JSON 文本 {width,height}）。
func (a *App) Viewport() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_viewport(handle, buf, cap)
	})
}

// WorkArea 工作区尺寸（JSON 文本）。
func (a *App) WorkArea() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_work_area(handle, buf, cap)
	})
}

// ── 焦点 / 命中 / 无障碍（App 级） ──

// FocusedID 当前持有键盘焦点的元素 id（无 = 空串）。
func (a *App) FocusedID() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_focused_id(handle, buf, cap)
	})
}

// HitTest 屏幕坐标处最内层命中的元素 id。未命中 = 空串。
func (a *App) HitTest(x, y int) (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_hit_test(handle, C.int(x), C.int(y), buf, cap)
	})
}

// SemanticsTree 整棵界面树的语义快照（JSON 文本）。
func (a *App) SemanticsTree() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_semantics_tree(handle, buf, cap)
	})
}

// ── WebView ──
//
// 全部走「先问 Supported」的模式：不支持时给得出人话原因，
// 而不是让调用方在面对空白 WebView 时去猜。

// WebViewSupported 本应用能否嵌入 WebView。
func (a *App) WebViewSupported() bool {
	if a.handle == nil {
		return false
	}
	return C.st_webview_supported(a.handle) == 1
}

// WebViewUnsupportedReason 不支持时的原因。
func (a *App) WebViewUnsupportedReason() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_webview_unsupported_reason(handle, buf, cap)
	})
}

// WebViewState WebView 状态（始终可读；含 supported 与 reason）。
func (a *App) WebViewState() (string, error) {
	handle := a.handle
	if handle == nil {
		return "", &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_webview_state(handle, buf, cap)
	})
}

// WebViewCreate 创建 WebView。boundsJSON 传空串 = 铺满整窗。
func (a *App) WebViewCreate(boundsJSON string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	var ptr *C.char
	if boundsJSON != "" {
		cbounds := C.CString(boundsJSON)
		defer C.free(unsafe.Pointer(cbounds))
		ptr = cbounds
	}
	if code := C.st_webview_create(handle, ptr); code < 0 {
		return check(code, "webview_create")
	}
	return nil
}

// WebViewDestroy 销毁 WebView。
func (a *App) WebViewDestroy() error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	if code := C.st_webview_destroy(handle); code < 0 {
		return check(code, "webview_destroy")
	}
	return nil
}

// WebViewNavigate 导航到 URL。
func (a *App) WebViewNavigate(url string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	curl := C.CString(url)
	defer C.free(unsafe.Pointer(curl))
	if code := C.st_webview_navigate(handle, curl); code < 0 {
		return check(code, "webview_navigate")
	}
	return nil
}

// WebViewLoadHTML 直接装载一段 HTML 文本。
func (a *App) WebViewLoadHTML(html string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	chtml := C.CString(html)
	defer C.free(unsafe.Pointer(chtml))
	if code := C.st_webview_load_html(handle, chtml); code < 0 {
		return check(code, "webview_load_html")
	}
	return nil
}

// WebViewExecuteScript 在页面里执行 JS。
func (a *App) WebViewExecuteScript(script string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	cscript := C.CString(script)
	defer C.free(unsafe.Pointer(cscript))
	if code := C.st_webview_execute_script(handle, cscript); code < 0 {
		return check(code, "webview_execute_script")
	}
	return nil
}

// WebViewPostMessage 向页面发一条消息。
func (a *App) WebViewPostMessage(text string) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	ctext := C.CString(text)
	defer C.free(unsafe.Pointer(ctext))
	if code := C.st_webview_post_message(handle, ctext); code < 0 {
		return check(code, "webview_post_message")
	}
	return nil
}

// WebViewSetZoom 缩放（1.5 = 150%）。
func (a *App) WebViewSetZoom(zoom float64) error {
	handle := a.handle
	if handle == nil {
		return &Error{Code: ErrHandle, Name: "handle", Message: "app not created"}
	}
	if code := C.st_webview_set_zoom(handle, C.int(zoom*100+0.5)); code < 0 {
		return check(code, "webview_set_zoom")
	}
	return nil
}


// ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

// Focus 设键盘焦点。返回 false = 元素不可聚焦（焦点不变）。
func (e *Element) Focus() (bool, error) {
	handle, err := e.require()
	if err != nil {
		return false, err
	}
	return C.st_element_focus(handle) == 1, nil
}

// IsFocused 该元素当前是否持有键盘焦点。
func (e *Element) IsFocused() (bool, error) {
	handle, err := e.require()
	if err != nil {
		return false, err
	}
	return C.st_element_is_focused(handle) == 1, nil
}

// IsFocusable 该元素能否接受焦点（只读，不改状态）。
func (e *Element) IsFocusable() (bool, error) {
	handle, err := e.require()
	if err != nil {
		return false, err
	}
	return C.st_element_is_focusable(handle) == 1, nil
}

// Bounds 元素在窗口中的矩形（JSON 文本 {x,y,width,height}）。
func (e *Element) Bounds() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_bounds(handle, buf, cap)
	})
}

// CursorAt 该点应显示的光标语义名。x/y 传 math.MinInt32 = 元素中心。
func (e *Element) CursorAt(x, y int) (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_cursor_at(handle, C.int(x), C.int(y), buf, cap)
	})
}

// Semantics 无障碍语义（JSON 文本 {role,type,text,value,flags}）。
func (e *Element) Semantics() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_element_semantics(handle, buf, cap)
	})
}

// SetSemanticsText 设置无障碍描述（读屏念的那句话）。
func (e *Element) SetSemanticsText(text string) error {
	handle, err := e.require()
	if err != nil {
		return err
	}
	ctext := C.CString(text)
	defer C.free(unsafe.Pointer(ctext))
	if code := C.st_element_set_semantics_text(handle, ctext); code < 0 {
		return check(code, "set_semantics_text")
	}
	return nil
}

// ── 自定义绘制（Canvas） ──

// SetCommands 设置绘制指令（JSON 数组文本）。
//
// 单条指令不合法时**跳过并记录诊断**，不影响其余——
// 一条笔误不该让整张图空白。用 CanvasDiagnostics 查哪些被跳过了。
func (e *Element) SetCommands(commandsJSON string) error {
	handle, err := e.require()
	if err != nil {
		return err
	}
	cjson := C.CString(commandsJSON)
	defer C.free(unsafe.Pointer(cjson))
	if code := C.st_canvas_set_commands(handle, cjson); code < 0 {
		return check(code, "set_commands")
	}
	return nil
}

// Commands 当前绘制指令（JSON 数组文本）。
func (e *Element) Commands() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_canvas_get_commands(handle, buf, cap)
	})
}

// CanvasDiagnostics 绘制诊断（JSON 数组文本；"[]" = 全部合法）。
func (e *Element) CanvasDiagnostics() (string, error) {
	handle, err := e.require()
	if err != nil {
		return "", err
	}
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_canvas_diagnostics(handle, buf, cap)
	})
}

// Invalidate 标记需要重绘。
func (e *Element) Invalidate() error {
	handle, err := e.require()
	if err != nil {
		return err
	}
	if code := C.st_canvas_invalidate(handle); code < 0 {
		return check(code, "invalidate")
	}
	return nil
}

// PaintedCount 本帧实际画了多少条指令。
func (e *Element) PaintedCount() (int, error) {
	handle, err := e.require()
	if err != nil {
		return 0, err
	}
	count := C.st_canvas_painted_count(handle)
	if count < 0 {
		return 0, check(count, "painted_count")
	}
	return int(count), nil
}

func (e *Element) Release() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.handle == nil {
		return nil
	}
	if !e.owned {
		return &Error{Code: ErrOwned, Name: "owned", Message: "element owned by a tree"}
	}
	if err := check(C.st_element_release(e.handle), "release"); err != nil {
		return err
	}
	e.handle = nil
	return nil
}

func (e *Element) markTransferred() {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.owned = false
	e.handle = nil
}

// ── App ──

// App 是一个霜天应用。主循环由 Go 拥有。
type App struct {
	handle    C.st_app
	name      string
	started   bool
	frames    int
	// LastBuildReport 是最近一次 BuildXML* 的建树诊断（别忽略它）。
	LastBuildReport BuildReport
	// handlers 是事件处理器表：kind -> 条目列表。
	// 懒初始化（多数应用不用事件，不白分离一个 map）。
	handlers map[string][]handlerEntry
	mu       sync.Mutex
}

// NewApp 创建应用（尚未启动）。
func NewApp(name, version string, options Options) (*App, error) {
	nameC := C.CString(name)
	defer C.free(unsafe.Pointer(nameC))
	versionC := C.CString(version)
	defer C.free(unsafe.Pointer(versionC))
	optionsC := C.CString(options.toJSON())
	defer C.free(unsafe.Pointer(optionsC))

	handle := C.st_app_create(nameC, versionC, optionsC)
	if handle == nil {
		return nil, &Error{Code: ErrInternal, Name: "internal", Message: lastError()}
	}
	return &App{handle: handle, name: name}, nil
}

// ⚠ Start 必须与后续所有 Tick 在同一条 OS 线程上。
//
// 本方法内部调用 runtime.LockOSThread()，**且不提供解锁**：
// 解锁后会再次暴露"Go 把 goroutine 换线程 → 霜天静默挂死"的问题。
// 退出应用时由 Destroy 解锁。
func (a *App) Start() error {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.started {
		return nil
	}
	// LockOSThread 是整个 Go 绑定能成立的前提
	//（实测：不写它，应用在“控制通道已启动”之后**再无进展**，等 30 秒不动。）
	//
	// 但这里有一个只能锁一次的约束（2026-12-23 实测踩到）：
	//
	//	LockOSThread 是可重入计数语义——每调一次计数 +1，必须配平一次
	//	UnlockOSThread 才真正解锁。而同一个 goroutine 上创建**两个 App** 时，
	//	第二次 Start() 会把计数加到 2，但两个 Destroy() 只跑到一处 Unlock
	//	（每个 App 只 Unlock 自己那一次，先 Destroy 的那个把计数降到 1 —— 
	//	 而真正需要的配平次数已经错了）。
	//	实测症状：Go 运行时在 GC 扫描栈时报 fatal error: unknown caller pc，
	//	整个进程崩掉 —— 而崩溃点离真正的起因（多建一个 App）非常远。
	//
	// 修法：按 goroutine 记号——本 goroutine 是否已经锁过。
	// 已锁过就不再重复锁（一个 goroutine 只能绑一条 OS 线程，重复锁没有意义）。
	ensureUIThread()
	if err := check(C.st_app_start(a.handle), "start"); err != nil {
		return err
	}
	a.started = true
	return nil
}

// Tick 推进一帧，返回帧序号。
func (a *App) Tick() (int, error) {
	if err := a.Start(); err != nil {
		return 0, err
	}
	frame := C.st_app_tick(a.handle)
	if err := check(frame, "tick"); err != nil {
		return 0, err
	}
	a.mu.Lock()
	a.frames = int(frame)
	a.mu.Unlock()
	return int(frame), nil
}

// ShouldQuit 报告是否已请求退出。
func (a *App) ShouldQuit() bool { return C.st_app_should_quit(a.handle) == 1 }

// RequestQuit 请求退出。
func (a *App) RequestQuit() { C.st_app_request_quit(a.handle) }

// Frames 返回已跑帧数。
func (a *App) Frames() int {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.frames
}

// ControlPort 返回控制通道端口（未启动 = 0）。
func (a *App) ControlPort() int { return int(C.st_app_control_port(a.handle)) }

// Headless 报告是否无头模式。
func (a *App) Headless() bool { return C.st_app_headless(a.handle) == 1 }

// Metrics 返回运行时指标。
func (a *App) Metrics() (map[string]any, error) {
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_metrics(a.handle, buf, cap)
	})
	if err != nil {
		return nil, err
	}
	var result map[string]any
	if raw != "" {
		_ = json.Unmarshal([]byte(raw), &result)
	}
	return result, nil
}

// Run 阻塞跑主循环。maxFrames > 0 时跑满即退出（CI 用）。
func (a *App) Run(maxFrames int, fps float64) (int, error) {
	if err := a.Start(); err != nil {
		return 0, err
	}
	var interval time.Duration
	if fps > 0 {
		interval = time.Duration(float64(time.Second) / fps)
	}
	frames := 0
	for !a.ShouldQuit() {
		if _, err := a.Tick(); err != nil {
			return frames, err
		}
		frames++
		if maxFrames > 0 && frames >= maxFrames {
			break
		}
		if interval > 0 {
			time.Sleep(interval)
		}
	}
	a.mu.Lock()
	a.frames = frames
	a.mu.Unlock()
	return frames, nil
}

// Destroy 释放应用（幂等）。
//
// 注意：**不在这里 UnlockOSThread**。解锁的时机不是“某个 App 销毁”，
// 而是“这个 goroutine 不再需要 UI 线程亲和”。同一个 goroutine 可能先后建多个 App，
// 提前解锁会让后续调用落到别的线程上——而霜天的窗口消息与绘制有线程亲和，
// 那样会**静默失效**（不报错、只是不动）。
//
// 普通应用（一个 App 跑到退出）不需要手动解锁——进程结束即回收。
// 驻留型 goroutine 若要交还线程，显式调 ReleaseThread()。
func (a *App) Destroy() {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.handle != nil {
		C.st_app_destroy(a.handle)
		a.handle = nil
		a.started = false
	}
}

// ── UI 线程绑定状态 ──
//
// LockOSThread 是可重入计数语义：同一 goroutine 上每调一次 +1，必须配平一次 Unlock。
// 而同一个 goroutine 建两个 App 时会锁两次、却只跑到一次 Unlock，计数就永久错了
//（实测症状：GC 扫栈时 fatal error: unknown caller pc）。
//
// 修法：**进程内只锁一次**（uiThreadLocked）。这对霜天的使用形态是充分的：
// 一个进程的 UI 只能跑在一条线程上（thread_local 的 UI 角色标记就是按这个前提写的），
// 多个 App 共用一条 UI 线程完全成立——它们各自的窗口消息都由这条线程泵。
//
// ⚠ 这里刻意**不用 channel / map 记 goroutine**：Go 的 channel 在 GC 栈扫描时
// 会走 gopark，而 UI 线程被 LockOSThread 固定住之后，那类路径曾在本机触发
// fatal error（实测）。用一个 atomic bool 是最轻且无分配的做法。
var uiThreadLocked atomic.Bool

func ensureUIThread() {
	if uiThreadLocked.CompareAndSwap(false, true) {
		runtime.LockOSThread()
	}
}

// ReleaseThread 显式解除 UI 线程绑定（确认之后不再碰霜天时才调）。
//
// 普通应用不需要：进程结束即回收。
func ReleaseThread() {
	if uiThreadLocked.CompareAndSwap(true, false) {
		runtime.UnlockOSThread()
	}
}

// ══════════════════════════════════════════════════════════════════════════
// 脚本桥 + 跨语言回调
// ══════════════════════════════════════════════════════════════════════════

// ScriptEval 求值一段 JS，返回最后一条表达式的值（JSON 原文）。需 EnableScript。
//
// 注意：返回的是 JSON 文本（如 `"hello"` 带引号、`42` 不带）。
// 需要结构化值请自行 json.Unmarshal——本绑定不替调用方选 JSON 库。
func (a *App) ScriptEval(code string) (string, error) {
	codeC := C.CString(code)
	defer C.free(unsafe.Pointer(codeC))
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_script_eval(a.handle, codeC, buf, cap)
	})
}

// ScriptCall 调脚本里的全局函数（args 会被序列化成 JSON 数组）。
func (a *App) ScriptCall(function string, args ...any) (string, error) {
	functionC := C.CString(function)
	defer C.free(unsafe.Pointer(functionC))
	argsJSON, err := json.Marshal(args)
	if err != nil {
		return "", err
	}
	argsC := C.CString(string(argsJSON))
	defer C.free(unsafe.Pointer(argsC))
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_script_call(a.handle, functionC, argsC, buf, cap)
	})
}

// ── 跨语言回调（JS 当场调 Go 函数并拿到返回值）──
//
// 与 On/Pump 的分工：On/Pump 是 UI 事件**推给**宿主（每帧一批，可丢旧事件）；
// Callback 是 JS **当场调**宿主并等返回值（同步、不丢）。
// 只有注册过的名字会被回调——未注册的名字在 JS 侧根本看不到。

// callbackRegistry 保存所有已注册的回调。
//
// ⚠ 必须留强引用：Go 侧传给 C 的是 trampoline 地址，trampoline 通过名字查 handler。
// handler 若被回收，查到的就是 nil（不崩，但回调静默失效——同样是难查的故障）。
var callbackRegistry = struct {
	sync.Mutex
	byName map[string]func(string) string
}{byName: make(map[string]func(string) string)}

// Callback 注册一个能被 JS 调用的函数（JS 侧名字是 `app.<name>`）。
//
// handler 接收 JS 传来的参数（JSON 数组文本），返回要交回 JS 的 JSON 文本。
// 若想表达错误，返回 `{"__error":"..."}`，JS 侧即可 try/catch 到。
func (a *App) Callback(name string, handler func(string) string) error {
	callbackRegistry.Lock()
	callbackRegistry.byName[name] = handler
	callbackRegistry.Unlock()

	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	// cgo 不能直接传 Go 函数的地址（//export 生成的符号在 Go 侧不可寻址），
	// 但可以在 preamble 里声明它、在 C 侧取地址。
	code := C.st_app_set_callback(a.handle, cname,
		C.st_callback_fn(C.st_callback_fn_mut(C.stGoCallback)), nil)
	if code < 0 {
		return check(code, "callback")
	}
	return nil
}

// RemoveCallback 注销一个回调。
func (a *App) RemoveCallback(name string) error {
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	if code := C.st_app_remove_callback(a.handle, cname); code < 0 {
		return check(code, "remove_callback")
	}
	callbackRegistry.Lock()
	delete(callbackRegistry.byName, name)
	callbackRegistry.Unlock()
	return nil
}

// Callbacks 已注册的回调名。
func (a *App) Callbacks() ([]string, error) {
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_app_callbacks_list(a.handle, buf, cap)
	})
	if err != nil {
		return nil, err
	}
	if raw == "" || raw == "[]" {
		return nil, nil
	}
	var names []string
	if err := json.Unmarshal([]byte(raw), &names); err != nil {
		return nil, err
	}
	return names, nil
}

// InCallback 当前是否正处在某个回调里。
func (a *App) InCallback() bool { return C.st_app_in_callback(a.handle) == 1 }

// ExposeSupported 本 ABI 是否支持真回调。
func ExposeSupported() bool { return C.st_script_expose_supported() == 1 }

// stGoCallback 是所有 Go 回调的统一入口（对应 preamble 里的 extern 声明）。
//
// 为何所有名字共用一个入口：cgo 的 //export 要求函数名在编译期确定，
// 无法为运行期才知道的名字生成函数体。用 name 参数分派即可。
//
//export stGoCallback
func stGoCallback(name, argsJSON *C.char, user unsafe.Pointer) *C.char {
	_ = user
	goName := C.GoString(name)
	goArgs := C.GoString(argsJSON)

	callbackRegistry.Lock()
	handler := callbackRegistry.byName[goName]
	callbackRegistry.Unlock()

	if handler == nil {
		return C.CString(`{"__error":"callback not registered: ` + goName + `"}`)
	}

	// ── panic 绝不穿 C ABI ──
	// Go 的 panic 穿过 cgo 边界是未定义行为（实测：直接 abort 整个进程，
	// 且报错信息完全看不出是回调里出的问题）。
	var result string
	func() {
		defer func() {
			if recovered := recover(); recovered != nil {
				result = fmt.Sprintf(`{"__error":"go panic: %v"}`, recovered)
			}
		}()
		result = handler(goArgs)
	}()
	if result == "" {
		result = "null"
	}

	// ⚠ 内存：C.CString 分配的内存**故意不释放**。
	//
	// C 侧承诺“用完立即拷贝”，但那个拷贝发生在回调返回**之后**，
	// 我们无法知道那个时刻——释放早了就是 use-after-free。
	// 宁可泄漏这几百字节，也不返回已释放的指针。
	//
	// 缓解：正常应用的回调频率是“用户点一次按钮”级别。
	return C.CString(result)
}

func (a *App) parseReport(buffer unsafe.Pointer) BuildReport {
	var report BuildReport
	text := C.GoString((*C.char)(buffer))
	if text != "" {
		_ = json.Unmarshal([]byte(text), &report)
	}
	return report
}

// BuildXML 从 XML 建整棵树。
func (a *App) BuildXML(xml string) (*Element, error) {
	xmlC := C.CString(xml)
	defer C.free(unsafe.Pointer(xmlC))
	const cap = 1 << 16
	report := C.malloc(cap)
	defer C.free(report)
	handle := C.st_build_xml(a.handle, xmlC, (*C.char)(report), cap)
	a.LastBuildReport = a.parseReport(report)
	if handle == nil {
		return nil, &Error{Code: ErrInternal, Name: "internal", Message: lastError()}
	}
	return &Element{handle: C.st_element(handle), app: a, owned: true}, nil
}

// BuildXMLFile 从文件建树。
func (a *App) BuildXMLFile(path string) (*Element, error) {
	pathC := C.CString(path)
	defer C.free(unsafe.Pointer(pathC))
	const cap = 1 << 16
	report := C.malloc(cap)
	defer C.free(report)
	handle := C.st_build_xml_file(a.handle, pathC, (*C.char)(report), cap)
	a.LastBuildReport = a.parseReport(report)
	if handle == nil {
		return nil, &Error{Code: ErrInternal, Name: "internal", Message: lastError()}
	}
	return &Element{handle: C.st_element(handle), app: a, owned: true}, nil
}

// SetRoot 设根内容（所有权转移）。
func (a *App) SetRoot(root *Element) error {
	if root == nil {
		return check(C.st_set_root(a.handle, nil), "set_root")
	}
	handle, err := root.require()
	if err != nil {
		return err
	}
	if err := check(C.st_set_root(a.handle, handle), "set_root"); err != nil {
		return err
	}
	root.markTransferred()
	return nil
}

// Create 按类型名动态建元素。id 为空表示不设。
func (a *App) Create(typeName string, props map[string]any, id string) (*Element, error) {
	typeC := C.CString(typeName)
	defer C.free(unsafe.Pointer(typeC))
	var propsC *C.char
	if props != nil && len(props) > 0 {
		raw, err := json.Marshal(props)
		if err != nil {
			return nil, &Error{Code: ErrJSON, Name: "json", Message: err.Error()}
		}
		propsC = C.CString(string(raw))
		defer C.free(unsafe.Pointer(propsC))
	}
	handle := C.st_element_create(a.handle, typeC, propsC)
	if handle == nil {
		return nil, &Error{Code: ErrNotFound, Name: "not_found", Message: lastError()}
	}
	element := &Element{handle: handle, app: a, owned: true}
	if id != "" {
		idC := C.CString(id)
		defer C.free(unsafe.Pointer(idC))
		if err := check(C.st_element_set_id(handle, idC), "set_id"); err != nil {
			return nil, err
		}
	}
	return element, nil
}

// Find 按选择器找首个元素。**找不到返回 (nil, nil)**。
func (a *App) Find(selector string) (*Element, error) {
	selectorC := C.CString(selector)
	defer C.free(unsafe.Pointer(selectorC))
	handle := C.st_element_find(a.handle, selectorC)
	if handle == nil {
		return nil, nil
	}
	return &Element{handle: C.st_element(handle), app: a, owned: false}, nil
}

// Components 返回全部可用组件类型名。
func Components() ([]string, error) {
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_component_list(buf, cap)
	})
	if err != nil {
		return nil, err
	}
	var names []string
	if raw != "" {
		_ = json.Unmarshal([]byte(raw), &names)
	}
	return names, nil
}

// ComponentProperties 返回某类型的属性名。
func ComponentProperties(typeName string) ([]string, error) {
	typeC := C.CString(typeName)
	defer C.free(unsafe.Pointer(typeC))
	raw, err := readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_component_properties(typeC, buf, cap)
	})
	if err != nil {
		return nil, err
	}
	var names []string
	if raw != "" {
		_ = json.Unmarshal([]byte(raw), &names)
	}
	return names, nil
}

// ComponentSchema 返回某类型的强类型 schema（JSON 原文）。
func ComponentSchema(typeName string) (string, error) {
	typeC := C.CString(typeName)
	defer C.free(unsafe.Pointer(typeC))
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_component_schema(typeC, buf, cap)
	})
}

// ThemeMode 切主题（light/dark）。
func (a *App) ThemeMode(mode string) error {
	modeC := C.CString(mode)
	defer C.free(unsafe.Pointer(modeC))
	return check(C.st_theme_mode(a.handle, modeC), "theme_mode")
}

// Capture 截图落盘，返回路径。
func (a *App) Capture() (string, error) {
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_capture(a.handle, nil, buf, cap)
	})
}

// CaptureHash 返回画面哈希（"变了没有"）。
func (a *App) CaptureHash() (string, error) {
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_capture_hash(a.handle, nil, buf, cap)
	})
}

// PollEvents 取一批事件（JSON 原文）。
func (a *App) PollEvents() (string, error) {
	return readInto(func(buf *C.char, cap C.int) C.int {
		return C.st_events_poll(a.handle, buf, cap)
	})
}

// ── 事件（UI 回调宿主代码的通道） ──
//
// 设计取向与其他绑定一致：**不用跨语言函数指针回调**，用「轮询 + 分派」。
// 理由见 bindings/README.md 的「为什么不做真回调」。
//
// 用法：
//     app.On("click", "#save", func(e string) { save() })
//     for !app.ShouldQuit() { app.TickOnce(); app.Pump() }
//
// 注：Go 里 `Action` 用 `func(string)` 而非闭包接口——这样调用方不用包装。

type handlerEntry struct {
	selector string
	handler  func(string)
}

// Subscribe 只收指定种类的事件（空 = 全部）。在 C 侧过滤，不进队列。
func (a *App) Subscribe(kinds ...string) error {
	payload := ""
	if len(kinds) > 0 {
		parts := make([]string, len(kinds))
		for i, k := range kinds {
			parts[i] = `"` + escapeJSON(k) + `"`
		}
		payload = "[" + strings.Join(parts, ",") + "]"
	}
	cpayload := C.CString(payload)
	defer C.free(unsafe.Pointer(cpayload))
	if code := C.st_events_subscribe(a.handle, cpayload); code < 0 {
		return check(code, "subscribe")
	}
	return nil
}

// On 注册事件处理器。selector 与 Find 同语法；写 "*" 表示不过滤。
func (a *App) On(kind, selector string, handler func(string)) {
	if a.handlers == nil {
		a.handlers = make(map[string][]handlerEntry)
	}
	a.handlers[kind] = append(a.handlers[kind], handlerEntry{selector, handler})
}

// Off 注销处理器；selector == "" 表示该种类全部。返回移除个数。
func (a *App) Off(kind, selector string) int {
	list, ok := a.handlers[kind]
	if !ok || len(list) == 0 {
		return 0
	}
	if selector == "" {
		n := len(list)
		a.handlers[kind] = nil
		return n
	}
	kept := list[:0]
	for _, item := range list {
		if item.selector != selector {
			kept = append(kept, item)
		}
	}
	removed := len(list) - len(kept)
	a.handlers[kind] = kept
	return removed
}

// Pump 取事件并分派给已注册的处理器，返回处理条数，
// 第二返回值是本次因队列溢出而丢弃的条数（0 = 没丢）。
func (a *App) Pump() (int, int, error) {
	raw, err := a.PollEvents()
	if err != nil {
		return 0, 0, err
	}
	if raw == "" || raw == "[]" {
		return 0, 0, nil
	}

	body := raw
	dropped := 0
	// 溢出时 C 侧回的是 {events:[...], dropped:N}——在这里拆开，
	// 让调用方只面对「事件列表」一种形状。
	trimmed := strings.TrimSpace(raw)
	if strings.HasPrefix(trimmed, "{") {
		if start := strings.Index(raw, `"events":`); start >= 0 {
			arrayStart := strings.IndexByte(raw[start:], '[')
			arrayEnd := strings.LastIndexByte(raw, ']')
			if arrayStart >= 0 && arrayEnd > start+arrayStart {
				body = raw[start+arrayStart : arrayEnd+1]
			}
		}
		if idx := strings.Index(raw, `"dropped":`); idx >= 0 {
			valueStart := idx + len(`"dropped":`)
			valueEnd := valueStart
			for valueEnd < len(raw) && raw[valueEnd] >= '0' && raw[valueEnd] <= '9' {
				valueEnd++
			}
			if valueEnd > valueStart {
				fmt.Sscanf(raw[valueStart:valueEnd], "%d", &dropped)
			}
		}
	}

	dispatched := 0
	for _, object := range splitJSONObjects(body) {
		kind := extractJSONString(object, "kind")
		id := extractJSONString(object, "id")
		typeName := extractJSONString(object, "type")
		for _, item := range a.handlers[kind] {
			if item.selector != "*" && item.selector != id &&
				item.selector != "#"+id && item.selector != typeName {
				continue
			}
			item.handler(object)
			dispatched++
		}
	}
	return dispatched, dropped, nil
}

// RunEvents 带事件分派的主循环。
func (a *App) RunEvents(maxFrames int, fps float64) (int, error) {
	if err := a.Start(); err != nil {
		return 0, err
	}
	interval := time.Duration(0)
	if fps > 0 {
		interval = time.Duration(float64(time.Second) / fps)
	}
	frames := 0
	for !a.ShouldQuit() {
		if _, err := a.Tick(); err != nil {
			return frames, err
		}
		if _, _, err := a.Pump(); err != nil {
			return frames, err
		}
		frames++
		if maxFrames > 0 && frames >= maxFrames {
			break
		}
		if interval > 0 {
			time.Sleep(interval)
		}
	}
	return frames, nil
}

// splitJSONObjects 把 JSON 数组切成一个个对象文本（只处理本 ABI 的事件形状）。
func splitJSONObjects(arrayText string) []string {
	var result []string
	depth := 0
	start := -1
	inString := false
	for i := 0; i < len(arrayText); i++ {
		c := arrayText[i]
		if inString {
			if c == '\\' {
				i++
				continue
			}
			if c == '"' {
				inString = false
			}
			continue
		}
		if c == '"' {
			inString = true
			continue
		}
		if c == '{' {
			if depth == 0 {
				start = i
			}
			depth++
		} else if c == '}' {
			depth--
			if depth == 0 && start >= 0 {
				result = append(result, arrayText[start:i+1])
				start = -1
			}
		}
	}
	return result
}

// extractJSONString 从对象文本里取一个字符串字段（不存在返回空串）。
func extractJSONString(objectText, key string) string {
	needle := `"` + key + `":`
	index := strings.Index(objectText, needle)
	if index < 0 {
		return ""
	}
	quote := strings.IndexByte(objectText[index+len(needle):], '"')
	if quote < 0 {
		return ""
	}
	quote += index + len(needle)
	var sb strings.Builder
	for i := quote + 1; i < len(objectText); i++ {
		c := objectText[i]
		if c == '\\' && i+1 < len(objectText) {
			i++
			sb.WriteByte(objectText[i])
			continue
		}
		if c == '"' {
			break
		}
		sb.WriteByte(c)
	}
	return sb.String()
}

// escapeJSON 转义一个字符串值（拼请求 JSON 用）。
func escapeJSON(text string) string {
	var sb strings.Builder
	for _, c := range text {
		switch c {
		case '"':
			sb.WriteString(`\"`)
		case '\\':
			sb.WriteString(`\\`)
		case '\n':
			sb.WriteString(`\n`)
		case '\r':
			sb.WriteString(`\r`)
		case '\t':
			sb.WriteString(`\t`)
		default:
			sb.WriteRune(c)
		}
	}
	return sb.String()
}

func init() {
	// 启动自检：ABI 主版本不符时让问题在 import 阶段就暴露，
	// 而不是等到某次调用返回了看不懂的结果。
	if err := CheckABI(); err != nil {
		panic("shuangtian: " + err.Error())
	}
}
