"""霜天 Python 绑定 —— 惯用封装层。

设计取向：Python 侧只负责**业务**（数据、文件、网络、异步），UI 用 XML 描述。
所以这里的 API 面刻意窄：`App` / `Element` / 一个 `build_xml`。**没有**把 84 个
组件包装成 84 个类——那是把同一个契约复制六遍的错误做法（见 DESIGN 铁律 4）。

三条与 ctypes 打交道时必须守住的纪律（都已在此收敛，使用方不必知道）：

1. **主循环必须由 Python 拥有，且全程同一线程。**
   `run()` 会阻塞当前线程（这是对的：霜天的窗口消息需要线程亲和）。
   `asyncio` / GUI 框架要嵌入时用 `tick_once()` 自己驱动，不要用 `run()`。

2. **句柄是 64 位不透明指针，必须显式释放或交给树。**
   `Element` 用上下文管理与 `__del__` 兜底，但**不要依赖 `__del__`**——
   CPython 之外（PyPy）它不是即时的。要么 `with`，要么 `set_root`/`add_child` 交出去。

3. **`find()` 返回 `None` 不是错误。** 找不到元素是查询的正常结果；
   只有参数/状态错误才抛 `AbiError`。
"""

from __future__ import annotations

import json
import time
from typing import Any, Callable, Iterable, Iterator

from . import _ffi
from ._ffi import AbiError

__all__ = [
    "App",
    "Element",
    "AppOptions",
    "AbiError",
    "abi_version",
    "version",
    "expose_supported",
]


def version() -> str:
    """C ABI 的版本串（如 `st-c/1.0.0`）。"""
    return (_ffi._lib.st_version() or b"").decode("utf-8")


def abi_version() -> int:
    """ABI 整数版本（major*10000 + minor*100 + patch）。"""
    return _ffi._lib.st_abi_version()


def expose_supported() -> bool:
    """本 C ABI 是否支持真回调（`App.callback`）。

    为假时只能用「事件轮询 + `script_call` 回话」那条双向通道。
    这个探测函数存在的理由：宿主可能加载到旧版 DLL，而“调了一个不存在的
    行为”应该能被提前判到，而不是靠运行时 TypeError 去猜。
    """
    return _ffi._lib.st_script_expose_supported() == 1


def _encode(value: str) -> bytes:
    return value.encode("utf-8")


def _decode(raw: Any) -> str:
    if raw is None:
        return ""
    if isinstance(raw, bytes):
        return raw.decode("utf-8", "replace")
    return str(raw)


# 快捷键修饰键位标志（与 C ABI 的 ST_MOD_* 一致）。
#
# 用模块级常量而不是枚举：调用方通常会位组合（MOD_CTRL | MOD_SHIFT），
# 枚举做位运算在 Python 里要 IntFlag，而 IntFlag 在 FFI 边界上还得转 int，
# 多一道没有收益的转换。
MOD_CTRL = 1
MOD_SHIFT = 2
MOD_ALT = 4
MOD_META = 8

class AppOptions:
    """应用启动选项（对应 `st_c.h` 里 options_json 支持的键）。

    用 dataclass 而非裸 dict：拼错键名应当报错，而不是被 C 侧静默忽略。
    这是实测教训——`st_app_create` 支持向前兼容（忽略未知键），
    对跨版本友好，但对调用方的笔误同样沉默。Python 层用类型挡住这一半。
    """

    __slots__ = (
        "width",
        "height",
        "headless",
        "title",
        "scale",
        "renderer",
        "theme",
        "enable_script",
        "fill_work_area",
        "decorations",
        "screenshot_dir",
    )

    def __init__(
        self,
        *,
        width: int = 1280,
        height: int = 720,
        headless: bool = False,
        title: str = "",
        scale: float = 0.0,
        renderer: str = "",
        theme: str = "",
        enable_script: bool = False,
        fill_work_area: bool = True,
        decorations: bool = False,
        screenshot_dir: str = "",
    ) -> None:
        self.width = width
        self.height = height
        self.headless = headless
        self.title = title
        self.scale = scale
        self.renderer = renderer
        self.theme = theme
        self.enable_script = enable_script
        self.fill_work_area = fill_work_area
        self.decorations = decorations
        self.screenshot_dir = screenshot_dir

    def to_json(self) -> str:
        payload: dict[str, Any] = {
            "width": self.width,
            "height": self.height,
            "headless": self.headless,
            "fill_work_area": self.fill_work_area,
            "decorations": self.decorations,
            "enable_script": self.enable_script,
        }
        # 只在非默认时下发：让 C 侧自己的默认值继续生效（避免 Python 层面的
        # 默认值悄悄覆盖掉框架的默认值——两个默认值迟早会漂移）。
        if self.title:
            payload["title"] = self.title
        if self.scale:
            payload["scale"] = self.scale
        if self.renderer:
            payload["renderer"] = self.renderer
        if self.theme:
            payload["theme"] = self.theme
        if self.screenshot_dir:
            payload["screenshot_dir"] = self.screenshot_dir
        return json.dumps(payload, ensure_ascii=False)


class Element:
    """一个界面元素的句柄。

    生命周期：`build_xml` / `create` / `find` 得到它；`set_root` / `add_child`
    把所有权交给树后，本对象自动标记为已移交（再用会抛 `AbiError`）。
    """

    __slots__ = ("_handle", "_app", "_owned")

    def __init__(self, handle: int, app: "App | None" = None, owned: bool = True) -> None:
        self._handle = handle
        self._app = app
        self._owned = owned

    # ── 句柄 ──
    @property
    def handle(self) -> int:
        return self._handle

    @property
    def alive(self) -> bool:
        """句柄是否仍有效（**不解引用**，销毁后也可安全查询）。"""
        return bool(self._ffi_alive())

    def _ffi_alive(self) -> int:
        if not self._handle:
            return 0
        return _ffi._lib.st_element_is_alive(self._handle)

    def _require(self) -> int:
        if not self._handle:
            raise AbiError(_ffi.ST_ERR_HANDLE, "element handle is null", "handle")
        if not self._ffi_alive():
            raise AbiError(
                _ffi.ST_ERR_DEAD_HANDLE,
                "element handle is dead (already released or transferred to a tree)",
                "dead_handle",
            )
        return self._handle

    # ── 读 ──
    @property
    def type(self) -> str:
        return _ffi.read_string(_ffi._lib.st_element_type, self._require())

    @property
    def text(self) -> str:
        return _ffi.read_string(_ffi._lib.st_element_text, self._require())

    def snapshot(self) -> dict[str, Any]:
        """完整快照：id/type/role/bounds/text/value/props…"""
        raw = _ffi.read_string(_ffi._lib.st_element_get, self._require())
        return json.loads(raw) if raw else {}

    def properties(self) -> list[str]:
        """该元素支持的全部可写属性名。"""
        raw = _ffi.read_string(_ffi._lib.st_element_property_names, self._require())
        return json.loads(raw) if raw else []

    def schema(self) -> list[dict[str, Any]]:
        """强类型属性描述。

        实测只有 44/84 个组件提供了 schema，其余返回空列表——**这不是错误**。
        空列表意味着"该组件没有声明类型信息"，按其属性名做弱类型读写即可。
        """
        raw = _ffi.read_string(_ffi._lib.st_element_property_schema, self._require())
        return json.loads(raw) if raw else []

    # ── 写 ──
    def set(self, **props: Any) -> dict[str, Any]:
        """批量设属性。

        返回 `{"changed": [...], "rejected": [{"name","reason"}]}`。
        **拼错的属性名会出现在 rejected 里**（reason=`unknown_name`）——
        这是霜天的设计取向：不静默吞掉笔误，但也不让整批失败。
        """
        payload = json.dumps(props, ensure_ascii=False).encode("utf-8")
        changed = _ffi.read_string_2(
            _ffi._lib.st_element_set, self._require(), payload
        )
        return changed

    def invoke(self, action: str, argument: str = "") -> bool:
        """触发动作，返回**元素是否真的处理了**。

        为什么返回 handled 而不是 None：霜天的口径是"handled 才是权威答复"。
        只回成功会让"动作没发生"看着像"发生了"（实测踩过的坑）。
        """
        import ctypes

        handled = ctypes.c_int(-1)
        code = _ffi._lib.st_element_invoke_handled(
            self._require(), _encode(action), _encode(argument), ctypes.byref(handled)
        )
        _ffi.check(code, f"invoke({action})")
        return handled.value == 1

    # ── 树操作 ──
    def add_child(self, child: "Element") -> "Element":
        """挂一个子元素（child 的所有权交给树）。返回 child 以便链式。"""
        _ffi.check(_ffi._lib.st_element_add_child(self._require(), child._require()), "add_child")
        child._mark_transferred()
        return child

    def find(self, selector: str) -> "Element | None":
        """按选择器找第一个子孙（`#id` / `Type` / `Type[attr=v]` / `:state`）。"""
        if self._app is None:
            raise AbiError(_ffi.ST_ERR_STATE, "element has no app context", "state")
        return self._app.find(selector)

    def remove_child(self, child: "Element") -> None:
        """从树上摘下一个子元素（所有权回到 child，可继续用或 release）。"""
        _ffi.check(
            _ffi._lib.st_element_remove_child(self._require(), child._require()), "remove_child"
        )

    def _ffi_remove_child(self, child: "Element") -> None:
        """内部：摘下一个**已失效句柄**的子元素（绑定层自己缓存的旧行）。

        绑定层缓存行元素时存的是“交给树之前”的句柄，写回时已失效，
        所以这里按 id 重新定位后再摘。这是绑定层的职责，不污染 ABI。
        """
        if self._app is None:
            return
        target = self._app.find(f"#{child}") if isinstance(child, str) else None
        if target is not None:
            self.remove_child(target)

    # ── 所有权 ──
    def _mark_transferred(self) -> None:
        self._owned = False
        self._handle = 0



    # ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

    def focus(self) -> bool:
        """设键盘焦点。返回 False = 元素不可聚焦（焦点不变）。

        返回布尔而不是抛错：「能不能聚焦」是正常业务问题，不是失败。
        """
        return _ffi._lib.st_element_focus(self._require()) == 1

    @property
    def is_focused(self) -> bool:
        return _ffi._lib.st_element_is_focused(self._require()) == 1

    @property
    def is_focusable(self) -> bool:
        return _ffi._lib.st_element_is_focusable(self._require()) == 1

    @property
    def bounds(self) -> dict:
        """元素在窗口中的矩形 {x,y,width,height}（逻辑像素）。"""
        raw = _ffi.read_string(_ffi._lib.st_element_bounds, self._require())
        return json.loads(raw) if raw else {}

    def cursor_at(self, x: int | None = None, y: int | None = None) -> str:
        """该点应显示的光标语义名（"arrow"/"hand"/"text"/…）。

        x/y 省略 = 用元素中心点。
        """
        if x is None or y is None:
            return _ffi.read_string(_ffi._lib.st_element_cursor_at, self._require(), -2**31, -2**31)
        return _ffi.read_string(_ffi._lib.st_element_cursor_at, self._require(), x, y)

    @property
    def semantics(self) -> dict:
        """无障碍语义 {role,type,text,value,flags:{…}}。"""
        raw = _ffi.read_string(_ffi._lib.st_element_semantics, self._require())
        return json.loads(raw) if raw else {}

    def set_semantics_text(self, text: str) -> None:
        """设置无障碍描述（读屏念的那句话）。"""
        _ffi.check(
            _ffi._lib.st_element_set_semantics_text(self._require(), _encode(text)),
            "set_semantics_text",
        )

    # ── 自定义绘制（Canvas） ──
    #
    # 这些方法只对 Canvas 类型的元素有效；对其它类型会抛 AbiError（不是静默无效）。
    #
    # 指令形状（与 JS 的 onPaint 共用同一套）：
    #   {"op":"clear","color":"#111"}
    #   {"op":"rect","x":0,"y":0,"w":10,"h":10,"fill":"#f00","radius":2}
    #   {"op":"circle","cx":50,"cy":50,"r":20,"stroke":"#0ff","width":2}
    #   {"op":"line","x1":0,"y1":0,"x2":100,"y2":100,"stroke":"#fff"}
    #   {"op":"polyline","points":[[0,10],[10,20]],"stroke":"#0f0","width":2}
    #   {"op":"polygon","points":[...],"fill":"#333"}
    #   {"op":"text","x":4,"y":16,"text":"hi","size":12,"color":"#fff"}

    def set_commands(self, commands: list[dict] | str) -> None:
        """设置绘制指令。传 list 会自动序列化；传 str 原样交给 C（便于调试）。

        **单条指令不合法时跳过并记录诊断**，不影响其余——
        一条笔误不该让整张图空白。用 `canvas_diagnostics()` 查哪些被跳过了。
        """
        payload = (
            commands if isinstance(commands, str)
            else json.dumps(commands, ensure_ascii=False)
        )
        _ffi.check(
            _ffi._lib.st_canvas_set_commands(self._require(), _encode(payload)),
            "set_commands",
        )

    @property
    def commands(self) -> list[dict]:
        """当前绘制指令。"""
        raw = _ffi.read_string(_ffi._lib.st_canvas_get_commands, self._require())
        return json.loads(raw) if raw else []

    def canvas_diagnostics(self) -> list[str]:
        """绘制诊断：哪几条指令被跳过了、为什么。空列表 = 全部合法。"""
        raw = _ffi.read_string(_ffi._lib.st_canvas_diagnostics, self._require())
        return json.loads(raw) if raw else []

    def invalidate(self) -> None:
        """标记需要重绘（指令没变但外部数据变了时用）。"""
        _ffi.check(_ffi._lib.st_canvas_invalidate(self._require()), "invalidate")

    @property
    def painted_count(self) -> int:
        """本帧实际画了多少条指令（确定性断言的基础）。"""
        return _ffi._lib.st_canvas_painted_count(self._require())

    def release(self) -> None:
        """显式释放（仅当它还**没有**交给树时）。"""
        if not self._handle:
            return
        if not self._owned:
            raise AbiError(_ffi.ST_ERR_OWNED, "element already owned by a tree", "owned")
        code = _ffi._lib.st_element_release(self._handle)
        _ffi.check(code, "release")
        self._handle = 0

    def __enter__(self) -> "Element":
        return self

    def __exit__(self, *exc: object) -> None:
        # 只兜底释放"自己还持有"的；已交给树的不能也不该动。
        if self._handle and self._owned:
            try:
                self.release()
            except AbiError:
                pass   # 解释器退出等场景，静默即可

    def __repr__(self) -> str:
        if not self._handle:
            return "<Element transferred>"
        try:
            return f"<Element {self.type} text={self.text!r}>"
        except AbiError:
            return "<Element dead>"


class App:
    """一个霜天应用。

    典型用法（主循环归 Python）：

        app = App("myapp", options=AppOptions(headless=False))
        app.set_root(app.build_xml('<Column><Text id="t">hi</Text></Column>'))
        app.run(max_frames=0)          # 阻塞直到退出
    """

    __slots__ = (
        "_handle",
        "_name",
        "_started",
        "_frames",
        "last_build_report",
        "_handlers",
        "last_dropped",
        "_callbacks",
    )

    def __init__(self, name: str, version: str = "0.1.0", options: AppOptions | None = None) -> None:
        options = options or AppOptions()
        handle = _ffi._lib.st_app_create(
            _encode(name), _encode(version), _encode(options.to_json())
        )
        if not handle:
            raise AbiError(_ffi.ST_ERR_INTERNAL, _ffi.last_error() or "create failed", "internal")
        self._handle = handle
        self._name = name
        self._started = False
        self._frames = 0
        # 最近一次 build_xml* 的建树诊断（认不出的标签/属性）。
        # 初始化为空 dict 而不是 None：调用方常直接 `report.get("clean")`。
        self.last_build_report: dict[str, Any] = {}
        # 事件处理器表：kind -> [(selector, handler)]
        self._handlers: dict[str, list[tuple[str, Any]]] = {}
        # 最近一次队列溢出丢弃的条数（0 = 没丢）
        self.last_dropped = 0
        # 跨语言回调的强引用表：name -> ctypes CFUNCTYPE 实例。
        #
        # ⚠ 不能让它被 GC：ctypes 回调对象被回收后，C 侧持有的就是一个野指针。
        self._callbacks: dict[str, Any] = {}

    # ── 生命周期 ──
    def start(self) -> "App":
        """建后端 / 装字体 / 开控制通道。

        ⚠ 必须在**将要跑主循环的那条线程**上调用（ctypes 不会替你保证这点）。
        """
        if not self._started:
            _ffi.check(_ffi._lib.st_app_start(self._handle), "start")
            self._started = True
        return self

    def tick_once(self) -> int:
        """推进一帧，返回帧序号。

        给需要嵌入自身事件循环的场景（asyncio / 已有 GUI 框架）。
        自己驱动时**必须自己控节拍**——下面的 `run()` 会替你做 pace。
        """
        self.start()
        frame = _ffi._lib.st_app_tick(self._handle)
        _ffi.check(frame, "tick")
        self._frames = frame
        return frame

    def run(self, max_frames: int = 0, fps: float = 60.0) -> int:
        """阻塞跑主循环，返回总帧数。

        为什么是阻塞而非回调：霜天的窗口消息与绘制有**线程亲和**，
        必须始终在同一条线程上。让 Python 拥有循环是最简单的正确做法。

        `max_frames > 0` 时跑满即退出（CI / 冒烟用）。
        """
        self.start()
        interval = 1.0 / fps if fps > 0 else 0.0
        frames = 0
        try:
            while not self.should_quit:
                self.tick_once()
                frames += 1
                if max_frames > 0 and frames >= max_frames:
                    break
                if interval:
                    time.sleep(interval)
        finally:
            self._frames = frames
        return frames

    @property
    def should_quit(self) -> bool:
        return bool(_ffi._lib.st_app_should_quit(self._handle))

    def request_quit(self) -> None:
        _ffi._lib.st_app_request_quit(self._handle)

    def destroy(self) -> None:
        if self._handle:
            _ffi._lib.st_app_destroy(self._handle)
            self._handle = 0
            self._started = False

    # ── 界面 ──
    def build_xml(self, xml: str, strict: bool = False) -> Element:
        """从 XML 建整棵树。

        返回的元素所有权在本对象手上；用 `set_root` 或 `add_child` 交出去。
        建树诊断（认不出的标签/属性）通过 `last_build_report` 取——**别忽略它**：
        拼错的标签只会让界面上"少一个按钮"，没有任何其他症状。
        """
        report_buffer = __import__("ctypes").create_string_buffer(1 << 16)
        handle = _ffi._lib.st_build_xml(
            self._handle, _encode(xml), report_buffer, len(report_buffer)
        )
        self.last_build_report = self._parse_report(report_buffer.value)
        if not handle:
            raise AbiError(_ffi.ST_ERR_INTERNAL, _ffi.last_error() or "build_xml failed", "internal")
        if strict and not self.last_build_report.get("clean", False):
            _ffi._lib.st_element_release(handle)
            raise AbiError(
                _ffi.ST_ERR_JSON,
                f"XML 建树不干净（strict 模式）：{self.last_build_report}",
                "json",
            )
        return Element(handle, self, owned=True)

    def build_xml_file(self, path: str, strict: bool = False) -> Element:
        report_buffer = __import__("ctypes").create_string_buffer(1 << 16)
        handle = _ffi._lib.st_build_xml_file(
            self._handle, _encode(path), report_buffer, len(report_buffer)
        )
        self.last_build_report = self._parse_report(report_buffer.value)
        if not handle:
            raise AbiError(_ffi.ST_ERR_INTERNAL, _ffi.last_error() or "build_xml_file failed", "internal")
        if strict and not self.last_build_report.get("clean", False):
            _ffi._lib.st_element_release(handle)
            raise AbiError(_ffi.ST_ERR_JSON, f"XML 建树不干净（strict）：{self.last_build_report}", "json")
        return Element(handle, self, owned=True)

    @staticmethod
    def _parse_report(raw: bytes) -> dict[str, Any]:
        if not raw:
            return {}
        try:
            return json.loads(raw.decode("utf-8", "replace"))
        except json.JSONDecodeError:
            return {}

    def set_root(self, root: Element | None) -> None:
        """设根内容（所有权转移；`None` 清空）。"""
        if root is None:
            _ffi.check(_ffi._lib.st_set_root(self._handle, None), "set_root")
            return
        _ffi.check(_ffi._lib.st_set_root(self._handle, root._require()), "set_root")
        root._mark_transferred()

    def create(self, type_name: str, **props: Any) -> Element:
        """按类型名动态建单个元素（走同一个组件注册表）。

        `id` 特殊处理：它不是属性（不在 `property_names()` 里），而是元素身份，
        所以单独走 `st_element_set_id`。不处理它的话 `create("Text", id="x")`
        会被归到 `rejected[].reason=unknown_name`——而调用方后面就再也找不到它了。
        """
        element_id = props.pop("id", None)
        payload = json.dumps(props, ensure_ascii=False).encode("utf-8") if props else None
        handle = _ffi._lib.st_element_create(
            self._handle, _encode(type_name), payload
        )
        if not handle:
            raise AbiError(
                _ffi.ST_ERR_NOT_FOUND, _ffi.last_error() or f"unknown component: {type_name}", "not_found"
            )
        element = Element(handle, self, owned=True)
        if element_id:
            _ffi.check(_ffi._lib.st_element_set_id(handle, _encode(str(element_id))), "set_id")
        return element

    # ── 查询 ──
    def find(self, selector: str) -> Element | None:
        """按选择器找首个元素。**找不到返回 None，不抛异常。**"""
        handle = _ffi._lib.st_element_find(self._handle, _encode(selector))
        if not handle:
            return None
        return Element(handle, self, owned=False)

    def find_all(self, selector: str, limit: int = 0) -> list[Element]:
        """按选择器找全部（`limit=0` 不限）。"""
        import ctypes

        # 先问总数：两次调用是 ABI 的既定用法（第一次拿总数、第二次填句柄）。
        total = _ffi._lib.st_element_find_all(self._handle, _encode(selector), None, 0)
        _ffi.check(total, "find_all")
        if total == 0:
            return []
        count = total if limit <= 0 else min(total, limit)
        array = (ctypes.c_void_p * count)()
        written = _ffi._lib.st_element_find_all(
            self._handle, _encode(selector), array, count
        )
        _ffi.check(written, "find_all")
        return [Element(array[i], self, owned=False) for i in range(min(count, written))]

    # ── 自省 ──
    @staticmethod
    def components() -> list[str]:
        """全部可用组件类型名（实测 84 个）。"""
        raw = _ffi.read_string(_ffi._lib.st_component_list)
        return json.loads(raw) if raw else []

    @staticmethod
    def component_properties(type_name: str) -> list[str]:
        raw = _ffi.read_string(_ffi._lib.st_component_properties, _encode(type_name))
        return json.loads(raw) if raw else []

    @staticmethod
    def component_schema(type_name: str) -> list[dict[str, Any]]:
        raw = _ffi.read_string(_ffi._lib.st_component_schema, _encode(type_name))
        return json.loads(raw) if raw else []

    # ── 诊断 ──
    def metrics(self) -> dict[str, Any]:
        raw = _ffi.read_string(_ffi._lib.st_app_metrics, self._handle)
        return json.loads(raw) if raw else {}

    @property
    def frames(self) -> int:
        return _ffi._lib.st_app_frames(self._handle)

    @property
    def control_port(self) -> int:
        return _ffi._lib.st_app_control_port(self._handle)

    @property
    def headless(self) -> bool:
        return bool(_ffi._lib.st_app_headless(self._handle))

    # ── 截图 ──
    def capture(self, region: tuple[int, int, int, int] | None = None) -> str:
        """截图落盘，返回路径。`region=(x, y, w, h)` 为逻辑像素。"""
        if region is None:
            return _ffi.read_string(_ffi._lib.st_capture, self._handle, None)
        x, y, w, h = region
        return _ffi.read_string(_ffi._lib.st_capture_region, self._handle, x, y, w, h)

    def capture_hash(self, region: tuple[int, int, int, int] | None = None) -> str:
        """画面哈希（"变了没有"的快速判定，不落盘）。"""
        if region is None:
            return _ffi.read_string(_ffi._lib.st_capture_hash, self._handle, None)
        args = json.dumps(
            {"region": {"x": region[0], "y": region[1], "width": region[2], "height": region[3]}}
        ).encode("utf-8")
        return _ffi.read_string(_ffi._lib.st_capture_hash, self._handle, args)

    # ── 主题 ──
    def theme_mode(self, mode: str) -> None:
        _ffi.check(_ffi._lib.st_theme_mode(self._handle, _encode(mode)), "theme_mode")

    def theme(self) -> dict[str, Any]:
        raw = _ffi.read_string(_ffi._lib.st_theme_get, self._handle)
        return json.loads(raw) if raw else {}

    # ── 事件（UI 回调宿主代码的通道） ──
    #
    # 设计取向：**不用跨语言函数指针回调**，而用「宿主轮询 + 分派器」。
    #
    # 为什么不做真回调（函数指针）：
    #   · 跨语言函数指针要求每个语言各自处理 ABI 与生命周期，六份实现六种坑；
    #   · 回调会在霜天主循环的栈上执行宿主代码——宿主一旦在回调里抛异常或重入
    #     tick()，C++ 侧无法安全应对。
    # 轮询 + 分派把这两件事都变成普通函数调用，且实测开销可忽略
    # （60fps 下每帧一次 poll，Python ctypes 单次 277ns）。
    #
    # 用法：
    #     app.on("click", "#save", lambda e: save())
    #     app.on("text_input", "#name", lambda e: update(e["text"]))
    #     while not app.should_quit:
    #         app.tick_once()
    #         app.pump()          # 取事件并分派给已注册的处理器

    def poll_events(self) -> list[dict[str, Any]]:
        """取一批待处理事件。

        正常返回 list[dict]。**发生过队列溢出时** C 侧回的是
        一个带 events/dropped 两键的对象——这里统一成 list，
        但把 dropped 记在 `self.last_dropped` 上，避免调用方被两种形状绊住。
        """
        raw = _ffi.read_string(_ffi._lib.st_events_poll, self._handle)
        if not raw:
            self.last_dropped = 0
            return []
        parsed = json.loads(raw)
        if isinstance(parsed, dict):
            self.last_dropped = int(parsed.get("dropped", 0))
            return list(parsed.get("events", []))
        self.last_dropped = 0
        return list(parsed)

    def subscribe(self, kinds: Iterable[str] | None = None) -> None:
        """只收指定种类的事件（None / 空 = 全部）。

        为什么要有它：鼠标移动类事件每秒上百条，而多数应用只关心 click。
        订阅过滤在 C 侧生效（事件根本不进队列），比“取回来再筛”省一个量级。
        """
        # 注意：ctypes 的 `c_char_p` 不接受 None 以外的 Python None 作为“空串”——
        # 传 None 会报 `ArgumentError: wrong type`（实测踩到）。
        # C 侧把 NULL 与空串同义处理，所以统一传 b""。
        payload = b"" if not kinds else json.dumps(list(kinds), ensure_ascii=False).encode("utf-8")
        _ffi.check(_ffi._lib.st_events_subscribe(self._handle, payload), "subscribe")

    def on(self, kind: str, selector: str, handler: Any) -> None:
        """注册一个事件处理器。`selector` 与 `find` 同语法；写 `"*"` 表示不过滤。

        处理器签名为 `handler(event: dict) -> None`。
        """
        self._handlers.setdefault(kind, []).append((selector, handler))

    def off(self, kind: str, selector: str | None = None) -> int:
        """注销处理器；`selector=None` 表示该种类的全部。返回移除个数。"""
        items = self._handlers.get(kind)
        if not items:
            return 0
        if selector is None:
            count = len(items)
            self._handlers[kind] = []
            return count
        kept = [item for item in items if item[0] != selector]
        removed = len(items) - len(kept)
        self._handlers[kind] = kept
        return removed

    def pump(self) -> int:
        """取事件并分派给已注册的处理器，返回处理条数。

        主循环里每帧调一次即可（放在 `tick_once()` **之后**：先出帧再处理事件，
        这样回调里改界面会在下一帧生效，不会让处理器看到半帧状态）。
        """
        events = self.poll_events()
        dispatched = 0
        for event in events:
            kind = event.get("kind", "")
            element_id = event.get("id", "")
            element_type = event.get("type", "")
            for selector, handler in self._handlers.get(kind, []):
                if selector != "*" and selector not in (
                    element_id,
                    f"#{element_id}",
                    element_type,
                ):
                    continue
                handler(event)
                dispatched += 1
        return dispatched

    def run_events(self, fps: float = 60.0, max_frames: int = 0) -> int:
        """带事件分派的主循环（大多数应用用这个就够）。"""
        self.start()
        interval = 1.0 / fps if fps > 0 else 0.0
        frames = 0
        while not self.should_quit:
            self.tick_once()
            self.pump()
            frames += 1
            if max_frames > 0 and frames >= max_frames:
                break
            if interval:
                time.sleep(interval)
        return frames

    # ── 跨语言回调（JS 当场调宿主函数并拿到返回值） ──
    #
    # 与前面 `on()/pump()` 的分工：
    #   · `on/pump`：UI 事件**推给**宿主（每帧取一批，可能丢旧事件）
    #   · `callback`：JS **当场调**宿主函数并等返回值（同步、不丢）
    # 典型用法：UI 上一个“保存”按钮 → JS 里 `app.host.fs.write(path, text)`
    # → 直接调到这里的 Python 函数 → 返回结果给 JS。
    #
    # 为什么这里用真回调（而不像事件那样轮询）：
    # 因为宿主函数需要**返回值**——轮询无法把结果交回 JS 的调用点。
    # 而且只有**注册过的名字**会被回调（未注册的 JS 侧看不到），
    # 所以不存在“全量轮询”的开销。

    def callback(self, name: str, handler: Callable[..., Any]) -> "App":
        """注册一个能被 JS 调用的函数（JS 侧名字是 `app.<name>`）。

        `handler` 接收一个参数：JS 传来的参数列表（list）。
        返回值会被 JSON 序列化后交回 JS；抛异常则在 JS 侧表现为 throw。

        注意：回调运行在霜天主循环线程（即调 `start()`/`tick_once()` 的那条）。
        本绑定通过 ctypes 调 C 函数，GIL 由 Python 自动处理，不需要手动 acquire。
        """

        def dispatch(_name: bytes, args_json: bytes, _user: int) -> bytes:
            try:
                raw = args_json.decode("utf-8") if args_json else "[]"
                args = json.loads(raw) if raw else []
                result = handler(args)
                if result is None:
                    # C 侧把 NULL 与空串都当作 null；这里统一走空串（避免返回 NULL
                    # 时 Python 侧还要多处理一种情。这两者语义相同）。
                    return b"null"
                return json.dumps(result, ensure_ascii=False).encode("utf-8")
            except Exception as error:  # noqa: BLE001 - 必须捕获一切
                # 异常绝不能穿 C ABI：宿主是 Python，抛什么都是可能的。
                #
                # 用保留键 `__error` 把它变成**显式错误**（而不是错误的消息文本）：
                # C 侧看到这个键就把结果转成 Error 交给 JS，于是 JS 里能 try/catch。
                #
                # 为何不用“直接返回错误文本”：那样 JS 会把它当普通字符串返回值，
                # `try { ... } catch` 根本不会触发——实测踩过。
                payload = {"__error": f"{type(error).__name__}: {error}"}
                return json.dumps(payload, ensure_ascii=False).encode("utf-8")

        c_callback = _ffi.callback_type()(dispatch)
        # ⚠ 必须留住引用：ctypes 回调对象的生命周期归 Python，
        # 不给强引用就会被 GC 回收 → C 侧持着野指针（最恶的一类崩溃）。
        self._callbacks[name] = c_callback
        _ffi.check(
            _ffi._lib.st_app_set_callback(
                self._handle, _encode(name), c_callback, None
            ),
            f"callback({name})",
        )
        return self

    def remove_callback(self, name: str) -> None:
        """注销一个回调（之后 JS 调它会报错）。"""
        _ffi.check(
            _ffi._lib.st_app_remove_callback(self._handle, _encode(name)),
            f"remove_callback({name})",
        )
        self._callbacks.pop(name, None)

    def callbacks(self) -> list[str]:
        """已注册的回调名。"""
        raw = _ffi.read_string(_ffi._lib.st_app_callbacks_list, self._handle)
        return json.loads(raw) if raw else []

    def in_callback(self) -> bool:
        """当前是否正在执行某个回调（宿主可用它避开重入危险操作）。"""
        return _ffi._lib.st_app_in_callback(self._handle) == 1

    # ── 脚本 ──
    def script_eval(self, code: str) -> Any:
        raw = _ffi.read_string(_ffi._lib.st_script_eval, self._handle, _encode(code))
        return json.loads(raw) if raw else None

    def script_call(self, function: str, *args: Any) -> Any:
        payload = json.dumps(list(args), ensure_ascii=False).encode("utf-8")
        raw = _ffi.read_string(
            _ffi._lib.st_script_call, self._handle, _encode(function), payload
        )
        return json.loads(raw) if raw else None


    # ── 快捷键 ──
    #
    # 快捷键命中**不回调宿主函数**，而是推一条事件进 `poll_events()`
    # （kind = "shortcut"，`key` 是登记名）。这样与已有的 on/pump 同一套用法。
    #
    # 修饰键常量：ST_MOD_CTRL / ST_MOD_SHIFT / ST_MOD_ALT / ST_MOD_META（位组合）


    # ── 多窗口 ──
    #
    # 窗口句柄就是字符串 id（不引入新的不透明类型）：窗口 id 本来就是语言无关的
    # 字符串，跨语言传零成本；宿主最常做的事是"遍历窗口 → 对每个做同样的事"，
    # 字符串直接可用。引入句柄还得设计它的失效语义，而那套问题在元素句柄上
    # 已经解过一遍。
    #
    # 主窗口恒为 "main"，且**不可销毁**——tick 与宿主循环都以它为主轴。

    @property
    def window_count(self) -> int:
        """窗口总数（含主窗口，恒 >= 1）。"""
        return _ffi._lib.st_window_count(self._handle)

    @property
    def window_ids(self) -> list[str]:
        """全部窗口 id（主窗口 "main" 在首位）。"""
        raw = _ffi.read_string(_ffi._lib.st_window_list, self._handle)
        return json.loads(raw) if raw else []

    def create_window(
        self,
        window_id: str = "",
        title: str = "",
        width: int = 480,
        height: int = 320,
        resizable: bool = True,
        decorations: bool = True,
    ) -> str:
        """创建子窗口，返回实际使用的 id（`window_id` 留空时自动命名 "win-N"）。

        `window_id` 不可为 "main" 或与现有窗口重复——重复会让后续
        `set_window_root` 落到歧义窗口上，而症状（界面挂到旧窗口）与原因隔得很远。
        """
        options = {
            "id": window_id,
            "title": title,
            "width": width,
            "height": height,
            "resizable": resizable,
            "decorations": decorations,
        }
        # ⚠ st_window_create 的返回值是**状态码**（0 = 成功），不是所需长度。
        # 所以不能走 `read_string` 那套「先探头再读」——用固定缓冲一次读完。
        # （实测踩到：按长度口径读会得到空串，因为成功码恰好是 0。）
        payload = _encode(json.dumps(options, ensure_ascii=False))
        capacity = 256     # 窗口 id 不会长过这个；固定即可，省一次往返
        buffer = _ffi.ctypes.create_string_buffer(capacity)
        code = _ffi._lib.st_window_create(self._handle, payload, buffer, capacity)
        _ffi.check(code, "create_window")
        return buffer.value.decode("utf-8", "replace")

    def destroy_window(self, window_id: str) -> None:
        """销毁子窗口（主窗口 "main" 不可销毁，会抛错）。"""
        _ffi.check(
            _ffi._lib.st_window_destroy(self._handle, _encode(window_id)),
            f"destroy_window({window_id})",
        )

    def set_window_root(self, window_id: str, root) -> None:
        """把界面树挂到指定窗口。"""
        _ffi.check(
            _ffi._lib.st_window_set_root(
                self._handle, _encode(window_id), root._handle if root else None
            ),
            f"set_window_root({window_id})",
        )

    def window_find(self, window_id: str, selector: str):
        """在指定窗口里找元素（找不到返回 None，与 Element.find 同语义）。"""
        handle = _ffi._lib.st_window_find_ptr(
            self._handle, _encode(window_id), _encode(selector)
        )
        if not handle:
            return None
        return Element(handle, self, False)

    def window_state(self, window_id: str) -> dict:
        """窗口状态 {id,title,visible,width,height,close_requested}。"""
        # 同 create_window：返回**状态码**而非长度，用固定缓冲一次读完。
        capacity = 4096
        buffer = _ffi.ctypes.create_string_buffer(capacity)
        code = _ffi._lib.st_window_state(
            self._handle, _encode(window_id), buffer, capacity
        )
        _ffi.check(code, "window_state")
        raw = buffer.value.decode("utf-8", "replace")
        return json.loads(raw) if raw else {}

    def window_close_requested(self, window_id: str) -> bool:
        """该窗口是否请求关闭（宿主循环据此收尾）。"""
        return _ffi._lib.st_window_close_requested(self._handle, _encode(window_id)) == 1

    @property
    def focused_window(self) -> str:
        """当前有键盘焦点的窗口 id（无 = 空串）。"""
        return _ffi.read_string(_ffi._lib.st_window_focused, self._handle)

    def register_shortcut(self, key: str, mods: int, name: str) -> None:
        """注册全局快捷键。`mods` 是 ST_MOD_* 的位组合（0 = 无修饰）。"""
        _ffi.check(
            _ffi._lib.st_shortcut_register(self._handle, _encode(key), mods, _encode(name)),
            f"register_shortcut({key})",
        )

    def unregister_shortcut(self, key: str, mods: int) -> None:
        """注销快捷键。"""
        _ffi.check(
            _ffi._lib.st_shortcut_unregister(self._handle, _encode(key), mods),
            f"unregister_shortcut({key})",
        )

    def shortcuts(self) -> list[dict]:
        """已注册的快捷键（[{key, mods}]）。"""
        raw = _ffi.read_string(_ffi._lib.st_shortcut_list, self._handle)
        return json.loads(raw) if raw else []

    def simulate_shortcut(self, key: str, mods: int) -> bool:
        """模拟触发快捷键（无头测试与自动化用）。返回是否命中。"""
        return _ffi._lib.st_shortcut_simulate(self._handle, _encode(key), mods) == 1

    # ── DPI / 视口 ──
    #
    # 对外是 float（1.5 倍），内部走 ABI 的 x100 整数——
    # 用整数是为了消掉跨语言 ABI 的浮点传递差异（x86 上尤其）。

    @property
    def device_scale(self) -> float:
        """设备缩放（DPI/96）。"""
        return _ffi._lib.st_app_device_scale_x100(self._handle) / 100.0

    def set_device_scale(self, scale: float) -> None:
        """设设备缩放（1.5 = 150%）。"""
        _ffi.check(
            _ffi._lib.st_app_set_device_scale_x100(self._handle, round(scale * 100)),
            "set_device_scale",
        )

    @property
    def buffer_scale(self) -> float:
        """缓冲倍率（每逻辑像素多少缓冲像素）。"""
        return _ffi._lib.st_app_buffer_scale_x100(self._handle) / 100.0

    @property
    def viewport(self) -> dict:
        """视口尺寸 {width, height}（逻辑像素）。"""
        raw = _ffi.read_string(_ffi._lib.st_app_viewport, self._handle)
        return json.loads(raw) if raw else {"width": 0.0, "height": 0.0}

    @property
    def work_area(self) -> dict:
        """工作区尺寸 {width, height}（逻辑像素；无头下 = 视口）。"""
        raw = _ffi.read_string(_ffi._lib.st_app_work_area, self._handle)
        return json.loads(raw) if raw else {"width": 0.0, "height": 0.0}

    # ── 焦点 / 命中 / 无障碍（App 级） ──

    @property
    def focused_id(self) -> str:
        """当前持有键盘焦点的元素 id（无 = 空串）。"""
        return _ffi.read_string(_ffi._lib.st_app_focused_id, self._handle)

    def hit_test(self, x: int, y: int) -> str:
        """屏幕坐标（逻辑像素）处最内层命中的元素 id。未命中 = 空串。"""
        return _ffi.read_string(_ffi._lib.st_app_hit_test, self._handle, x, y)

    @property
    def semantics_tree(self) -> dict:
        """整棵界面树的语义快照（供无障碍工具与自动化使用）。"""
        raw = _ffi.read_string(_ffi._lib.st_app_semantics_tree, self._handle)
        return json.loads(raw) if raw else {}

    # ── WebView ──
    #
    # 全部走「先问 supported()」的模式：不支持时给得出人话原因，
    # 而不是让调用方在面对空白 WebView 时去猜是 HTML 错还是 Runtime 没装。

    @property
    def webview_supported(self) -> bool:
        """本应用能否嵌入 WebView。"""
        return _ffi._lib.st_webview_supported(self._handle) == 1

    @property
    def webview_unsupported_reason(self) -> str:
        """不支持时的原因（"没装 WebView2 Runtime" / "非 Windows" / …）。"""
        return _ffi.read_string(_ffi._lib.st_webview_unsupported_reason, self._handle)

    @property
    def webview_state(self) -> dict:
        """WebView 状态（始终可读；含 supported 与 reason）。"""
        raw = _ffi.read_string(_ffi._lib.st_webview_state, self._handle)
        return json.loads(raw) if raw else {}

    def webview_create(self, bounds: dict | None = None) -> None:
        """创建 WebView。`bounds` 省略 = 铺满整窗。"""
        payload = json.dumps(bounds, ensure_ascii=False) if bounds else None
        _ffi.check(_ffi._lib.st_webview_create(self._handle, payload), "webview_create")

    def webview_destroy(self) -> None:
        _ffi.check(_ffi._lib.st_webview_destroy(self._handle), "webview_destroy")

    def webview_navigate(self, url: str) -> None:
        _ffi.check(_ffi._lib.st_webview_navigate(self._handle, _encode(url)), "webview_navigate")

    def webview_load_html(self, html: str) -> None:
        _ffi.check(
            _ffi._lib.st_webview_load_html(self._handle, _encode(html)), "webview_load_html"
        )

    def webview_execute_script(self, script: str) -> None:
        _ffi.check(
            _ffi._lib.st_webview_execute_script(self._handle, _encode(script)),
            "webview_execute_script",
        )

    def webview_post_message(self, text: str) -> None:
        _ffi.check(
            _ffi._lib.st_webview_post_message(self._handle, _encode(text)),
            "webview_post_message",
        )

    def webview_reload(self) -> None:
        _ffi.check(_ffi._lib.st_webview_reload(self._handle), "webview_reload")

    def webview_stop(self) -> None:
        _ffi.check(_ffi._lib.st_webview_stop(self._handle), "webview_stop")

    def webview_go_back(self) -> None:
        _ffi.check(_ffi._lib.st_webview_go_back(self._handle), "webview_go_back")

    def webview_go_forward(self) -> None:
        _ffi.check(_ffi._lib.st_webview_go_forward(self._handle), "webview_go_forward")

    def webview_set_zoom(self, zoom: float) -> None:
        _ffi.check(
            _ffi._lib.st_webview_set_zoom(self._handle, round(zoom * 100)), "webview_set_zoom"
        )

    # ── 上下文管理 ──
    def __enter__(self) -> "App":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.destroy()

    def __repr__(self) -> str:
        state = "started" if self._started else "created"
        return f"<App {self._name!r} {state} frames={self._frames}>"
