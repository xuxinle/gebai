# 霜天多语言绑定

一句话：**一份 C ABI，六种语言进程内驱动霜天**。
UI 用 XML 描述（语言无关），业务用宿主语言写。

---

## 六种语言，同一份契约

| 语言 | FFI 方案 | 断言数 | 依赖 |
|---|---|---|---|
| **Python** | `ctypes`（标准库） | **157** | 无 |
| **C#** | `[DllImport]`（标准库） | **139** | 无 |
| **Node.js** | `koffi` | **145** | `npm install koffi` |
| **Go** | `cgo`（标准库） | **145** | 无 |
| **Rust** | `extern "C"` | **137** | 无 |
| **Java** | FFM（JDK 22+） | **146** | 无（JDK 25 实测） |

每门语言一个 `test_all` 入口，覆盖七组：自测 / 事件 / 长文本 / 回调 /
Canvas / 控制面 / 多窗口。C ABI 现有 **112 个函数**，C 侧另有 173 项断言。

全部在**进程内**运行，不走网络。
（实测：本机 TCP 往返 182 µs，是进程内 FFI 的 **4700 倍**——60fps 下几次调用就把帧预算吃光。）

---

## UI 能回调宿主代码吗？——能，用「轮询 + 分派」而非函数指针

这是多语言绑定最常被问的问题。答案是**能**，但实现方式与多数人的预期不同。

### 为什么不做跨语言函数指针回调

FFI 技术上都能做（Node napi/koffi、C# delegate、Java UpcallStub、Go //export、Rust extern "C" fn）。
但每个语言都要单独处理两件事：

1. **回调跑在霜天主循环的栈上** —— 宿主代码一旦在回调里抛异常，C++ 侧无法安全应对（穿 C ABI 是 UB），
   而语言间抛异常的语义又完全不一样；
2. **回调对象的生命周期** —— Java 的 UpcallStub 归 Arena 管，忘了保留引用就被 GC 回收 → 野指针；
   C# 的 delegate 被回收同样会让 C++ 调到已释放的内存。

结果是六份实现、六种坑，而收益很小：实测 60fps 下每帧一次轮询，Python ctypes 单次 **277 ns**。

### 实现：C 侧装 observer，绑定层做分派

```
 UiRoot::set_event_observer     ← 霜天内核唯一的跨层事件钩子
        ↓ （st_app_start 里装上）
 st_app_t::events 队列（有界 512，丢旧留新）
        ↓ st_events_poll()
 绑定层 poll → 解析 JSON → 按 kind + selector 分派给处理器
```

### 六语言用法（仅 API 外形不同，语义完全一致）

```python
app.on("click", "#save", lambda e: save())
app.on("text_input", "#name", lambda e: update(e["text"]))
app.run_events(60)
```

```csharp
app.On("click", "#save", e => Save());
app.RunEvents(60);
```

```javascript
app.on('click', '#save', (e) => save());
await app.runEvents(60);
```

```go
app.On("click", "#save", func(e string) { save() })
app.RunEvents(0, 60)
```

```rust
app.on("click", "#save", move |e| save());   // FnMut，闭包可捕可变状态
app.run_events(0, 60.0)?;
```

```java
app.on("click", "#save", e -> save());
app.runEvents(60);
```

### 事件形状

```json
{"kind":"click","id":"save","type":"Button","x":640.0,"y":17.0,"button":1}
```

`kind` 取值：`click` / `double_click` / `triple_click` / `mouse_down` / `mouse_up` /
`mouse_move` / `wheel` / `key_down` / `key_up` / `text_input` /
`focus_in` / `focus_out` / `hover_in` / `hover_out`。

### 两条必须知道的行为

**① 队列有上限 512，丢旧留新。** 为何：鼠标移动每秒上百条，而宿主可能几秒才轮询一次；
不设上限会涨到几十 MB，而且那些旧事件**已经没用**（鼠标早就不在那）。丢弃**不静默**——
下一次 poll 会回 `{"events":[...], "dropped":N}`，各绑定的 `lastDropped` 能拿到。

**② 订阅过滤在 C 侧生效。** `app.subscribe(['click'])` 让其他事件**根本不进队列**，
比“取回来再筛”省一个量级。多数应用都该先订阅自己关心的几种，尤其是
鼠标移动类。

### 一个实测踩到的 ABI 缺陷（已修）

`st_events_poll` 最初是“边拼 JSON 边 pop 队列”。但它是**破坏性**的，而所有绑定的
字符串读法都是「先以 `cap=0` 探长度，再按需开缓冲重调」的**两段式**——
第一次探测就把事件吃掉了，第二次读回 `[]`。

症状极具误导性：`invoke` 报告 `handled=1`、C 侧探针能收到，但绑定层永远收到 `[]`。

修法：先拼好整批并**确认能写进调用方缓冲才真的出队**。后来敷设到任何新的破坏性
读取接口时，都要先问一句“它能不能两段式读”。

---

---

## 自己跑起来

**一个入口**：`run.bat`。

```bat
cd D:\code\gebai-pro\shuangtian\bindings

run.bat                        :: 跑六语言全部测试（约 1000 项断言）
run.bat --rebuild              :: 先重建 st_c.dll
run.bat --only go              :: 只跑一门

run.bat --examples D:\out      :: 跑示例，图存到 D:\out
run.bat --examples --window    :: 跑真窗口示例（每个 120 帧自动关）
```

脚本自己把 `mingw / cargo / jdk` 加进 `PATH`、把 `st_c.dll` 拷到各绑定目录，
**不需要先配环境**。唯一前提是 `st_c.dll` 构建过（`--rebuild` 会代劳）。

改了 C ABI 之后，先跑 `python tools/gen_bindings.py --sync` 同步 Python/Node
的声明（另四个语言需手改，原因见「绑定生成器」章节）。

### 目录结构

```
bindings/
  run.bat                      唯一入口（测试 / 示例 / 真窗口 / 重建）
  README.md
  tools/
    gen_bindings.py            从 st_c.h 生成六语言 FFI 声明 + .def

  python/
    shuangtian/_ffi.py         原生 FFI 声明（可被生成器覆盖）
    shuangtian/__init__.py     惯用封装（App / Element / AppOptions）
    test_all.py                测试入口（单文件，七组断言合并）
    test_*.py                  各组测试（供 test_all 内部调用）
    example.py                 示例分派器
    example_demo.py            headless 示例（离屏 → PNG）
    example_window.py          真窗口示例

  csharp/
    Native.cs                  DllImport 声明（C# 5 兼容）
    Shuangtian.cs              App / Element / SimpleJson
    TestAll.cs                 测试入口
    *Test.cs                   各组测试
    Example.cs / ExampleDemo.cs / ExampleWindow.cs   示例（分派器 + 两种模式）
    build.bat                  一键构建（csc，无需 MSBuild）

  node/
    ffi.js                     koffi 声明
    shuangtian.js              App / Element（含 runWithTimer）
    test_all.js                测试入口
    test_*.js                  各组测试
    example.js / example_demo.js / example_window.js

  go/
    shuangtian/shuangtian.go   绑定（强制 LockOSThread）
    cmd/testall/main.go        测试入口
    cmd/{selftest,events,longtext,callback,canvas,stage3,windowtest}/
    cmd/example/main.go        示例分派器
    cmd/{demo,window}/         两种示例模式

  rust/
    src/ffi.rs                 extern "C" 声明
    src/lib.rs                 安全封装（Drop + !Send）
    src/bin/testall.rs         测试入口
    src/bin/{selftest,events,longtext,callback,canvas,stage3,windowtest}.rs
    src/bin/example.rs         示例分派器
    src/bin/{demo,window}.rs   两种示例模式

  java/
    shuangtian/Shuangtian.java  FFM 声明 + JSON 辅助
    shuangtian/App.java         应用 + 线程校验
    shuangtian/Element.java     元素 + AutoCloseable
    shuangtian/TestAll.java     测试入口（子进程，因各组 main 会 System.exit）
    shuangtian/*Test.java       各组测试
    shuangtian/Example*.java    示例（分派器 + 两种模式）
```

---

## 绑定生成器

```bat
python tools/gen_bindings.py --check      :: 校验 .def 与 st_c.h 一致
python tools/gen_bindings.py --emit-def   :: 重写 src/c/st_c_exports.def
python tools/gen_bindings.py --print python   :: 打印某语言声明（查看用）
python tools/gen_bindings.py --sync       :: 就地更新 FFI 声明块
```

### `--sync`：两个文件可自动同步，四个不行

112 个函数要在六种语言里各声明一遍。改 ABI 时忘改某一个，症状是
运行期 `function 'st_xxx' not found`——报错指向最远的地方。

`--sync` 用标记注释界定声明区，只替换两个标记之间的内容：

```python
# <st-abi:begin> 由 tools/gen_bindings.py --sync 生成，勿手改
_sig("st_version", S, [])
...
# <st-abi:end>
```

| 语言 | 可同步 | 原因 |
|---|---|---|
| Python | ✅ | 声明是连续单一的 `_sig(...)` 列表 |
| Node | ✅ | 声明是连续单一的 `bind(...)` 映射 |
| C# | ❌ | 零参函数与带参函数分两处写（复用同一个 DllImport 形式），生成器只发一份连续清单 → 同步后重复定义（CS0111），`CallbackFn` 委托也会丢 |
| Rust | ❌ | 生成器产出的参数名 `fn` 是关键字（`fn: st_callback_fn` 编译不过）；extern 块层级也不同 → 重复定义（E0428） |
| Java | ❌ | 手写版把 `MethodHandle` 声明与 `bind()` 调用写在不同位置，生成器只发一种 → 重复定义 |
| Go | ❌ | 没有独立声明层（cgo 直接 `C.st_xxx`），无从同步 |

**不可同步不等于会静默出错**：漏加函数时测试立刻报 `function not found`。

### 生成器要处理的两个关键字陷阱

写生成器时，参数名是按 C 头文件原样抄的，而 C 里合法的名字可能是目标语言的保留字：

| 语言 | 撞车的参数名 | 症状 | 处理 |
|---|---|---|---|
| C# | `out`（`st_app_callbacks_list` 的参数） | `CS1041: 应输入标识符；"out" 是关键字` | 加 `@` 前缀 → `@out` |
| Rust | `fn`（`st_app_set_callback` 的参数） | `expected identifier, found keyword 'fn'` | 需手改（同步已排除 Rust） |

C# 侧已在生成器里处理（`csharp_name()`）；Rust 因为整体不同步，仍需手写时留意。

---

## 导出表（不能省）

`-shared` 链接静态库时，GNU ld 会把**归档里所有被拉进来的成员**的全局符号全导出。

实测：`st_c.dll` 只写了 54 个 `extern "C"` 函数，实际导出 **7589 个**
（`std::`、`st::ui::`、Win32 GUID 全在里面）。

三个后果：
1. **体积**：8.3 MB vs 32 MB（导出表本身约 250 KB 纯浪费）；
2. **符号污染**：调用方再链接同名符号时行为不可预测；
3. **ABI 失守**：整个 C++ 内部面暴露给外部，"只有 C ABI 是契约"当场作废。

所以 `st.pkg` 有 `exports` 字段，指向 `st_c_exports.def`（用生成器产出）。

---

## 新增语言要做什么

七步，前四步在 C 侧不动：

1. **写 FFI 声明**——跑 `gen_bindings.py --print <lang>` 拿起点（或手写）；
2. **写惯用封装**——`App` / `Element`，约 200~400 行；
   重点处理该语言的**生命周期习惯**（RAII/IDisposable/AutoCloseable/GC）；
3. **写自测**——照抄任一现有语言的 14 个分组（版本/自省/生命周期/建树/
   读写/handled/快照/句柄/主循环/截图/主题/错误/销毁 + 该语言专属项）；
4. **找出该语言的"专属坑"**（主循环阻塞谁？GC 会打断什么？线程模型如何？）
   并写进封装层——**照抄别的语言一定会踩**；
5. 加进 `bindings/tools/gen_bindings.py` 的类型映射表；
6. `gen_bindings.py --check` 通过；
7. 示例进 CI。

**判断绑定的唯一标准**：那 14 组自测全绿，且 `--check` 通过。

---

## 实测数据速查

| 项 | 数字 |
|---|---|
| 组件类型 | 84 个（`st_component_list()` 可查） |
| 属性槽总数 | 1830 个 |
| 有强类型 schema 的组件 | 44 / 84（故不做组件类生成） |
| C ABI 函数数 | 54 |
| 错误码 | 12 |
| DLL 导出符号 | 54（不加导出表是 7589） |
| DLL 体积 | 8.3 MB（不加导出表 32 MB） |
| FFI 单次调用 | Python 277 ns / Go cgo 39 ns |
| TCP 往返（对照） | 182,000 ns（4700 倍） |
| 冷启动到首帧 | 110~350 ms（各语言，含字体装载） |
