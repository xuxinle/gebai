# 坑位速查（按**发生场景**索引）

> **这份文件是什么**：一张**索引**——按你「此刻在做什么」查"这类事上以前踩过什么"。
> 每条只给一句话 + **详情出处**（点进去看完整根因与代价）。
>
> **为什么需要它**：本仓的知识**不缺**，缺的是**在合适时机被想起来**。
> 实测证据（2026-10-09，见 `DOC_USABILITY_FINDINGS.md`）：一次真实实现轮里撞到
> 5 个**文档里早有记载**的坑，用到时**一个都想不起来**——因为它们按**时间**堆在
> 230 KB 的 `BACKLOG.md` 已完成段里，而人检索时是按**场景**想的。
>
> **维护约定**：只放"**会反复撞到、且撞到时想不起来**"的坑。
> 加条目用 `-` 列表，行内必须带 **`〔场景〕` 标签**与 **`→ 出处`**
> （`tools/check_docs.py` 会校验这两项，防它退化成又一个流水账）。
> 一次性的事故经过不要写这里——写 `BACKLOG.md` 已完成段，并在下面的表格里登记。

## 索引 A：「绿而无效」的五种形态（查之前先分清你在查什么）

> 下面五种**长相完全一样**（检查全绿），却各自坏在不同环节——按「该往哪儿修」分裂成五类。
> 本仓实测：五种散在五处，撞上时只会想起其中一种（通常是最不相关的那种）。**先认形态，再修。**

| # | 一句话 | 根因 | 处置 |
|---|---|---|---|
| ① | **零红没报分辨力**：15 轮/形态都 15/15 绿 ⇒ 判「`exec` 非必要」；加压 24 路后少 `exec` 红 **4/30**、带 `exec` 红 0/30，结论被推翻 | 分辨力不足（窗口太小，不是结论错） | 加压或结构性放大窗口；报**轮数 + 对照条件 + 检出下限**（N 轮全绿只说明 p ≲ 3/N） |
| ② | **回退是空操作**：`if (pattern.length < 0) return false` ——形参长度永不 `<0`，行为一点没变而全套仍绿 | 回退没改到东西（不是测试不行） | 改回退写法让它**真的改变行为**（`pattern.length >= 0` 恒真 ⇒ 永远走 `return false`） |
| ③ | **回退版编译不过**：字面 `false`/`const` 收窄触发 unreachable-code ⇒ 编译失败，跑的是**上一份二进制** | 根本没跑到新代码 | 回退文本必须能编译过（保留 `(void)var;`）+ 防 `copy2` 把旧 mtime 搬回来 |
| ④ | **锚点会过期**：旧锚点的特征串**正是**新修复要消灭的形状 ⇒ 留着它等于逼后来人把 bug 写回去，且每息误报 | 锚点描述的是**已死的缺陷** | 消灭缺陷时**同步改锚点**；收单前跑 `--anchors` |
| ⑤ | **锚点只在注释里**：特征串仍在源码 ⇒ `present: true` 全绿，但它只落在注释行，实现早被拿掉/已改写 | 锚点只证明「字符串还在」，不证明「那行代码还在」 | 分行统计（代码行 vs 注释行），代码行为 0 而总命中 >0 ⇒ **提示**（不是判退化） |

**五种的详述与实测数据**：① → 场景 2「没报分辨力的『零红』不是判据」；②③ → 场景 15「『回退后 0 条红』有三种成因」+ `reverse_verify.py` 头部；④ → 场景 15「锚点会过期」；⑤ → 场景 15「锚点只在注释里」。**这里只留一句话 + 处置，根因与数据以彼处为准**（不在两处各存一份真相）。

> **总判据：「绿」只证明「我查的那个东西当时在」，不证明「它还在起作用」。**
> 查之前先问：**我查的是行为、是代码、还是只是一个字符串？**

## 场景 1：刚改完代码，要跑测试/验证结论

| 坑 | 一句话 | 出处 |
|---|---|---|
| **`--force` 才重编** | 改了源码但结论没变时**先取证**：看构建日志的 `重编 N / 对象复用 M`、看 `.meta` 里的内容哈希、在产物里搜新字符串。`重编 0` 只说明“对象缓存已由这份内容编出”，**不等于没编**。两项取证都否才用 `--force` 强制重编 | `CONVENTIONS.md` §7.4 |
| **分层窗口（`WS_EX_LAYERED`/ULW）的截图是废的**〔量具〕 | `GetDC` 抓到的是**重定向表面的黑**，不是合成结果。实测启动卡动画排查时，所有采样帧中心都是 `(0,0,0)`、diff 恒为 0，我据此判定“动画没动”——**结论是错的，错在量具**。这个坑我写在自己探针的注释里、又踩了第二次。分层/磨砂内容的验证必须走**离屏画布**（直接调绘制函数再比像素） | `tools/splash_anim_probe.cpp`；本文后续条目 |
| **`--force` 才重编** | 改了源码但结论没变时**先取证**：看构建日志的 `重编 N / 对象复用 M`、看 `.meta` 里的内容哈希、在产物里搜新字符串。`重编 0` 只说明“对象缓存已由这份内容编出”，**不等于没编**。两项取证都否才用 `--force` 强制重编 | `CONVENTIONS.md` §7.4 |
| **测试迭代慢 13 倍，慢的不是编译而是增量判定**〔度量〕 | 改一条测试后 `st test <名>` 壁钟 **10.5s**，而用例本身 **2ms**。差的那 10 秒里**没有一点编译**：全是 `build_test_binary` 的增量判定（对每个单元的每个依赖头读内容算哈希，362 个测试单元 × 数百个头），加上 `st_tests.exe` **202 MB** 的重链风险。对照组：直跑 `st_tests.exe <名>` **0.4s**、`--list` 快路径 **1.2s**。**修法：`st test <名> --no-build`（0.8s）**；同现象在 `--list` 上早记录过（0.5s vs 7.6s）。判据：**先量“用例耗时”与“壁钟”的差**，差上百倍就是构建链路而非测试本身——不要因为“改测试很慢”就去拆测试文件或改构建结构 | `src/pkg/build.cpp` `run_tests` 的 `--list` 快路径注释；`st test --no-build`（实测 2026-11-19） |
| **测“用户等了多久”时，被测量动作自己的耗时会计入读数**〔量具〕 | 启动卡自适应连续错三次都是这个病根：① `now - started_ns` 把动画自己播的时间也算进去 ⇒ 883→1277→… 正反馈递增；② 改用 `render_frame()` 耗时 ⇒ 只有 5ms（那是“画一帧”，不是“等多久”，差两个数量级）；③ 直接量 `show_early → show_when_ready` ⇒ 同样含动画自身时间。**出路是减法拆开**：`界面准备 = 卡在屏 − 动画占用`。另：`perf` 的 `first_frame 375ms` 是**里程碑之间的整段**（含 show_early、磨砂开关、尺寸调整），不是绘制耗时 | `src/app/app.cpp` 的 `splash_shown_ns` / `splash_anim_ms`；`docs/STARTUP_SPLASH_FINAL_20261108.md` §5.4 |
| **`cmd /c "set X=1 && app"` 里 `%X%` 不展开**〔工具〕 | 变量根本传不进子进程。实测因此以为“动画一闪而过是代码问题”，实际是环境变量没生效。演示/调试需要环境变量时用 PowerShell：`$env:X="1"; .\app.exe` | — |
| **构建输出里的“缓存”有三个，不是一回事**〔构建〕 | ① **对象复用**（`units_cached`，不重编 .o，判据＝源内容哈希）② **链接跳过**（`linked`，不重跑链接器，判据＝产物比全部链接输入新）③ 内容哈希缓存（一次构建内的文件哈希去重，不可见）。**它们可以独立发生**：实测改了 `.cpp` → 编译成功 → 链接因 exe 被占用而失败，输出仍写“命中缓存 334”，看上去像什么都没发生。现输出已拆成两行（编译段 / 链接段），链接跳过会给**理由**；旧措辞“命中缓存”已改为“对象复用” | `tools/stpm/main.cpp` 的输出段；`CONVENTIONS.md` §7.4 三层表 |
| **任何“按时间戳判变”的增量判据都要换成内容哈希**〔构建〕 | `git checkout` / `stash pop` / `touch` / 编辑器原子保存会**整批刷新 mtime 而内容一字未改**，按它判就是白等一轮（实测 touch 一个被 33 个单元依赖的头 → 重编 34 单元、20.3s；`st` 自检按 mtime 则白自举 55s）；反过来等长改写 + 保留时间戳又能绕过它（拿旧产物当新结果）。本仓的增量判定、链接跳过、PCH 身份、测试二进制过期、`st run` 快路径、`st watch` 侦测已全部改成**只比内容哈希**；新加任何“要不要重建/重跑”的判据时别再把 mtime 或 size 引进来 | `src/pkg/build.cpp` 的 `needs_rebuild` / `link_fingerprint` / `ensure_pch`；`tools/stpm/main.cpp` 的 `check_self_staleness` |
| **`st test <filter>` 不重编** | 带过滤器的 `test` 会重跑但**不重编**——"单跑绿、全量红"的经典成因。**已核实并修正（2026-10-13）：现行 `run_tests` 无条件 `compile_units`+`link`，实测改源后 `st test <filter>` 正确重编重链。本条保留作为历史记录与复核方法：结论与源码矛盾时先查二进制的出生快照 `*.srcs` 与 `.meta` 里的内容哈希** | `CONVENTIONS.md` §7.4；实测 2026-10-13（build.cpp 的 `run_tests`） |
| **产物路径有两套** | `build/bin/st`（自举产物）与 `build/dev/bin/st`（真产物）**不是同一个文件**；改了 linter 却看到旧行为时先确认跑的是哪个 | 本文件 · 实测 2026-10-09 |
| **字符串搜到 ≠ 新二进制** | 验证工具链是否含新逻辑，别在 exe 里搜字符串（新加的规则描述文本可能来自其它段/旧对象）；**决定性判据是行为**——如 lint 用 `--rules` 列表能不能列出新增规则（实测 2026-10-15：`Select-String st.exe "L16"` 命中但 `--rules` 没有——跑的是旧二进制） | `tools/stpm/main.cpp` 的 `--rules` 分支 |
| **`st build st` 不能自举** | 用 `st.exe` 构建它自己时，链接器要覆写正在运行的 exe → `permission denied`。**用另一份构建器**（如 `build/bin/st.exe` 构建 dev 档，或反之）——两套产物路径在这里恰好成为优势 | `st.pkg` targets.st；实测 2026-10-15 |
| **逆向验证用 `copy2` 恢复 = 假绿** | `copy2` 把**旧 mtime** 一起搬回来（比回退版编出的 `.o` 还旧）→ 跑的是上一份二进制。恢复要**删旧文件再写** | `CONVENTIONS.md` §7.3 表格 |
| **“工具不在 PATH”先查清再断言** | 用一条被重定向吞掉输出的命令（`where ffmpeg 2>&1 \| Select-Object`）判定“没装”，然后把这个错误结论写进交付报告（实测 2026-10-22：ffmpeg 8.1.1 一直在 `~/program/ffmpeg.exe` 且在 PATH 里，我误报“本机没有 ffmpeg”）→ 判据应该是**三条都能证实**：`shutil.which` / 直接调 `-version` / **产物本身**（mp4 都有 2.7MB 了，"没编码器"就自相矛盾）。**“工具缺失”这类结论直接影响交付定性，必须至少两种独立方式复核** | 实测 2026-10-22；`docs/VERIFY-PLAYBOOK.md` |
| **测试结论与代码矛盾时** | 先查二进制是不是新的，**不要**先怀疑代码 | `CONVENTIONS.md` §7.4 |
| **`st build <target>` 不链测试二进制** | 只建指定目标（示例/库），**不重链 `st_tests.exe`**——改共享头（尤其 `inline constexpr` 变量改尺寸）后只跑 `st build xxx`，旧测试二进制里按旧尺寸编译的符号照常链接，**运行期 bad_alloc/0xC0000005、编译期零告警**（实测六跳：disjoint 稳定崩+片 9 收尾崩，`st test` 重链后同时自愈）。改共享头后用 `st test`（无条件重链）验证 | 实测 2026-10-16；`.evolve/troubleshooting.md` |

## 场景 2：写回归测试 / 验证它真能抓住缺陷

| 坑 | 一句话 | 出处 |
|---|---|---|
| **没报分辨力的“零红”不是判据** | 「N 轮全绿 ⇒ X 不必要 / 没问题」是**分辨力的误读**（复现不出 ≠ 不存在）。实测同一功能、同一台机：**15 轮/形态、load 3.8 → 少 `exec` 的写法 15/15 绿、带 `exec` 也 15/15 绿**，据此得出「`exec` 非必要」；**加压 24 路、load 9.92、30 轮后 → 少 `exec` 红 4/30、带 `exec` 红 0/30**，前一结论被推翻。N 轮全绿只说明失败率 p ≲ 3/N，所以报告零红**必须同时给轮数 + 对照条件（负载/并发/形态）+ 该条件下的检出下限**；三样不全的“我测了 N 轮都绿”不得写进代码注释或文档（可作观察记录）。另一个形态：裸旧写法在低负载下 20 轮零红，拿它当逆向验证的判据等于没有判别力——要么加压，要么把窗口**结构性放大**后再回退 | `CONVENTIONS.md` §7.1；`tools/pty_form_reverse_verify.py` 的模块 docstring；实测 2026-10-17 |
| **假绿：桩把差异抹平** | 被测的是"谁把值传给谁"，而桩直接回了个恒等值 ⇒ 错误实现也判绿。**桩必须复现被测的那一段真实行为** | `CONVENTIONS.md` §7.2 |
| **假 ctx 的字段名与真 ctx 不同** | 测试夹具自己编了 `{name}`，而运行时 `listDir` 回的是 `{path}` ⇒ 读 `name` 恒为空却「测试全绿」，缺陷（`apps` 永远报“没有运行中的应用”）直到真实会话才暴露。夹具要用**真实现返回的形状**，不是看上去合理的形状 | `packages/agents/src/agents/shuangtian/shuangtian_tools.ts` 的 `apps` 注释 |
| **假绿：回退文本编译不过** | `-Werror` 打断编译 ⇒ 测试跑的是上一份二进制 ⇒ 假绿。回退写法要能编译过（保留 `(void)var;`） | `CONVENTIONS.md` §7.3 |
| **保底/兵底分支“永远不执行”，测了等于没测**〔假绿〕 | 给集合排序时写了一条“未登记的名字接在末尾”的兵底规则，并写了 `ST_CHECK(每个输入名字都还在结果里)`。但真实主题集**恰好包含表里全部 10 个名字**，所以那段循环一次都没执行——删掉它测试仍然全绿（逆向验证第 7 条实测抓到）。**修法：把该分支抽成接受任意输入的纯函数**（`sort_theme_names_by_popularity(names)`），测试传一份含“表里没有的名字”的输入进来，才能真验一遍 | `include/st/ui/builtin_themes.hpp` 的 `sort_theme_names_by_popularity`；`tests/ui_builtin_themes_test.cpp`；实测 2026-11-07 |
| **判据自己也会错** | 先把"什么算合格"在**一个已知样本**上验一遍，再拿去判被测对象 | `CONVENTIONS.md` §7.8 |
| **逆向验证先验“判定链路”，再验断言** | 本轮连续 **六次** 返工，全部是判定链路而不是断言的问题，每次都报“四条回退全仍绿”：① 靠 `st test` 的 **returncode**——它无论结果如何都返回 1；② 改用 `(\d+) failed` 汇总行——但**只跑单用例时没有汇总行**，只有一行 `FAIL <name>`（带 ANSI 颜色码）；③ 以为 `st build` 会编测试单元——**不会**（`st test` 才是构建入口）；④ 以为 `st build --force` 能强制重编测试——重编的 147 个单元里**没有测试单元**；⑤ 删测试单元的 `.o`——仍报「重编 0 / 命中缓存 147」；⑥ 连 `st_tests.exe` 一起删→才真的重建。**先用一个“必定失败”的改法坐实判定链路能报红**，再逐条回退 | `scripts/verify_rotate_reverse.py` 的模块 docstring；实测 2026-10-23 |
| **回退点自己写错：只改一项时 dy=0 的点不受影响** | 验证“旋转方向反了”时把 `y' = dx·s + dy·c` 改成 `−dx·s + dy·c`，而断言用的点 `(100,0)` 的 `dy===0`——`−0 ≡ +0`，**两项结果完全相同**，于是错误实现也判绿。要真翻转方向必须改**两项**（`x' = dx·c + dy·s` 且 `y' = −dx·s + dy·c`）。教训：**回退点也要选一个对该错误敏感的输入**，并先算一遍“改后该输入的真值确实不同” | 同上；实测 2026-10-23 |
| **`#include "xxx.cpp"` 的测试：改被测 .cpp 不会触发测试单元重编** | 本仓库大量用这种方式让测试对着真实实现断言。但改 `fx.cpp`（测试里 `#include` 它）后，注入回退、把 mtime 推到未来、删单元 `.o` 都仍命中缓存；`.o.meta` 里**确实记了** `fx.cpp` 的 (mtime, size)，构不成触发。规避：每轮删 `build/dev/obj/*<测试名>*.o*` **与** `build/dev/bin/st_tests.exe` | `docs/BACKLOG.md` 的 P0 条；实测 2026-10-23 |
| **像素断言的三个坑** | 聚簇 / 步长 / 判据——不做逆向验证很容易交付"恒绿的护栏" | `CONVENTIONS.md` §7.1 |
| **像素采样点踩在文字笔画上 = 量的是字宽不是几何** | 在“某块区域应是某个底色”的位置取一个像素时，那里往往同时画着文字（轨道名在块左内 8px、片段标签在块左内 4px）。两边都取到的是**字形抗锯齿混色**，与两态底色都对不上——断言恒红，改采样 y 或调色值都无效。判据：同一像素换掉内容（清空 label）后颜色变不变；会变就说明它量的是文字。修法是让采样区**只由被测几何决定**（清空无关文字，或移到文字行下方） | `tests/ui_timeline_view_test.cpp` 的 `timeline_view_track_headers_toggle_collapses_prefix_column` 注释；实测 2026-10-17 |
| **在 `/tmp` 下的 worktree 跑套件 = 控制通道用例成片假红** | `default_capture_dirs()` 恒放行 `fs::temp_dir()`，于是“白名单外必须拒”的负向用例（`capture_bare_control_file_*`）在 `cwd` 落在 `/tmp` 时**永远拦不住**——看上去是被测代码坏了，实际是夹具位置把白名单扩大了。隔离 worktree 要建在 `/tmp` 之外 | 本文件 · 实测 2026-10-17 |
| **测试写到当前目录 + 流还开着就删 = Windows 上静默留下文件**〔假绿·跨平台〕 | `st_eol_write_probe.txt` 反复出现在仓库根：用例用**裸文件名**（工作目录取決于调用方），且 `std::ifstream` 到函数结束才析构，而 `std::filesystem::remove(path, ignored)` 在**流还开着时**执行。Windows 打开中的文件删不掉，失败被 `error_code&` 吞掉；Unix 的 delete-on-unlink 让这问题从不现身。**两处修法缺一不可**：① 作用域关流；② 清理断言（`ST_CHECK(ec.value()==0)`）——只关流而继续吞错，下次换个原因仍会静默留文件。另：测试文件一律写 `st::fs::temp_dir()`，不要依赖 cwd | `tests/core_fs_test.cpp` 的 `fs_write_text_never_emits_carriage_return`；实测 2026-12-15 |
| **`ST_CHECK` 之后跟着索引 = 分片静默失联** | 前置条件没满足时，后面那句 `v[0]` 会让 `_GLIBCXX_ASSERTIONS` 直接 `abort()`，**整个分片连同其余上千条用例一起消失**，只报“分片未能启动”而**一条失败记录都没有**。前置条件用 `ST_REQUIRE`，诊断打印要在断言**之前** | `tests/lsp_client_test.cpp` 的 `fake_ready` 处注释 |
| **假 server 用 `sh` 脚本 = 只在 POSIX 成立** | Windows 的 `CreateProcessW` **不认 shebang**（报“%1 不是有效的 Win32 应用程序”），而用例里还跟着索引空 vector——两者叠加就是上一条。跑脚本的用例要么标 `ST_TEST_SLOW` + 平台跳过，要么换成真程序 | `tests/lsp_client_test.cpp` 的 `FakeServer` 注释 |
| **“0 命中”与“读不到”必须是两个数** | “替换了 0 处”至少三种成因：目标不是磁盘文件 / 文件读失败 / 真没命中。只报一个总数时，排障要重跑一遍搜索才能区分。把**次因**（目标数/读失败数/无命中数）一并报出 | `apps/gbcode/main.cpp` 的 `replace_in_workspace` 注释 |
| **回归测试要调生产函数** | 测试里“自己做一遍正确逻辑再断言”= 测的是测试自己；回退生产实现后依然全绿（实测：崩溃报告文件名那条，回退后仍 PASS；改成调 `crash_report_file_name` 后回退立刻变红） | `tests/core_log_file_test.cpp` 的 `log_crash_report_filename_has_no_colon` 注释 |
| **判据把“半透明色”当实色 → 只有缺陷在养着测试** | 断言“边框画得够不淡”时拿 `border` 令牌的**未合成 RGB** 当满分（暗色 `rgba(255,255,255,59)` → 满分 711），而任何**正确**的半透明边框合成后只有 164，判据 `peak >= full*0.8` **永不可达**。它历史上能绿，恰恰因为 `Card::apply_theme` 把 alpha 覆盖成了 255（把半透明边变成不透明白框）——**缺陷在养着测试**。凡量化“某个半透明色出现在屏上有多强”，满分必须**先合成到背景**再算（`CONVENTIONS.md` §7.1 的反向形态：不是“恒绿”，而是“恒绿到缺陷消失才见红”） | `tests/paint_optimization_test.cpp` 的 `border_edge_lands_on_whole_pixels_after_snapping` 注释；实测 2026-10-27（回退后峰值 711、修复后 171） |
| **旧测试固化了旧底色 = 正确改动被当成回归** | 把 `Input` 底色从 `surface` 改成设计文档规定的 `surface_sunken` 后，两条图标用例变红——它们的断言拿 `theme.colors().surface` 当“底色基准”。这不是回归，是**测试把错误实现固化成了基准**。判据：改底色/配色时，先查测试里有没有 `colors().<旧token>` 作基准；有就同步改成新 token，并在注释里写清“这是配套旧底色时的口径” | `tests/ui_input_test.cpp` 的 `ui_input_without_icon_leaves_slot_empty`；实测 2026-10-27 |
| **按注册序取模的测试期望必须观察推导** | 分片（`--shard`）按**全局注册序**取模，而全局序由其它 TU 的用例数决定——早链接 TU 正常新增一例就把哨兵块整体平移，三处硬编码期望（块起点≡0 mod 4 / 落片号 / 空片选片）**全部误击**，现象像 flaky（同二进制忽绿忽红——其实是中途重建）。期望值只能**运行时观察**（无过滤 `--list` 行号即全局注册序），不能算术硬编码 | `tests/shard_parity_test.cpp` 的 `full_listing_lines` 注释；实测 2026-10-15 |
| **多维下标放进断言宏 = 逗号被当成参数分隔符** | `ST_CHECK(view[y, x] == v)` 报的是 `macro 'ST_CHECK' passed 2 arguments, but takes just 1`（`ST_CHECK_EQ(view[y, x], v)` 则是 3 个）。**整体加一层括号**即可：`ST_CHECK((view[y, x] == v))` / `ST_CHECK_EQ((view[y, x]), v)`。同样适用于 `arr[i, j]` 这类自定义下标；一维下标不受影响，所以此坑只在第一次用 `mdspan` 时现形 | `tests/raster_pixel_view_test.cpp` 头部注释；实测 2026-10-17 |
| **像素比对时“预乘打包值”不是颜色通道** | `pixels()` / `pixel_view()` 存的是 `math::premultiply` 的产物（预乘 + 打包，**alpha 在最低字节**），而 `pixel_at()` 返回非预乘色。拿 `pixels()[i]` 当红色通道去比，得到的是 570425599 这种数字，看上去像“实现错了”（实测先错了一轮）。要比就经 `unpremultiply` 走一圈，或直接与 `premultiply(...)` 的期望值比 | `tests/raster_pixel_view_test.cpp`；`include/st/math/color.hpp` 的 `premultiply` / `unpremultiply` |
| **验证“缓存/快路径不改像素”时，不能比两张截图** | 换进程/换二进制比会同时引入动画（悬浮过渡、光标闪烁）、首次预热（字体/页缓存）与产物差异——实测同配置两次截图 `sha256` 就不同，差异**无法归因**。正解：在**同一进程、同一块画布**上跑同一批绘制，只切一个**运行时开关**（`Canvas::set_geometry_cache_enabled()`）。见 `tools/sprite_equiv_probe.cpp` | 实测 2026-10-19（本轮几何 sprite 缓存） |
| **“换位置后必须未命中”不能当相位判据** | 若缓存键里几何是**绝对坐标**，平移就改变键 ⇒ “未命中”恒为真 ⇒ 相位漏进键的缺陷也判绿。该判据必须换成**比像素**（同一内容两种相位 vs 直接绘制）。本仓实测：这个空护栏让逆向验证连续两次红不了，才拓出“几何键要用相对坐标”这一层 | `src/raster/canvas.cpp` 的 `path_geometry_key` 注释；实测 2026-10-19 |
| **建贴图的离屏画布不能用 `BlendMode::Src`** | `Src` 是**覆盖**语义，而 `blend_coverage_runs` 只有 `SrcOver` 走“同一像素多段覆盖率累加、只混一次”的路径——于是圆角弧段（一像素多段）在 `Src` 下只保留**最后一段**。实测：圆角内侧覆盖率 48/109，而正确值 88/164（226 像素差、最大通道差 240）。**即使在透明底上二者结果本该相同，也不能图省事用 `Src`** | `tools/sprite_equiv_probe.cpp` 的同位置用例（逆向验证可复现）；实测 2026-10-19 |
| **`opacity` 只能烘一处** | 把它乘进颜色的 alpha、又在 `DrawOptions::opacity` 里再乘一次 = 乘两遍（实测 523 像素差、最大通道差 166）。贴图路径要把 opacity 交给**画布混合**（与真正的合成同口径），不要在颜色上动 | 同上；实测 2026-10-19 |
| **性能对照用例会被新缓存抹平** | `border_ring_is_not_slower_than_stroke` 两侧都命中贴图后，比值变成调度噪声（实测分片内恒红、单跑却绿）。**量“两种实现本身”的用例必须关掉被测机制**（与 §7.2“桩把差异抹平了”同型） | `tests/paint_optimization_test.cpp` 的该用例注释；实测 2026-10-19 |
| **新快路径插在缓存之前 = 缓存永不命中** | 给圆角矩形加“解析扫描线”时，把它的 `return` 放在了 `try_geometry_sprite` **之前**——于是每帧都真跑一遍扫描线，贴图永远不建：`round_rect` 1.05 → **15.0 ms**、整帧 4.45 → **20.0 ms**（比通用路径还慢一个数量级）。**判据：加了快路径之后，`sprite_hits` 必须仍在涨**；命中数为 0 就是排序错了 | `src/raster/canvas.cpp` 的 `fill_rect`；实测 2026-10-19 |
| **“更准”不等于“更好”** | 用与 GPU 同式的 SDF 逐像素算圆角覆盖率（解析解，比通用路径的**内切折线**准 4%），像素上确实更对，但：① 像素级 `hypot` 把 `round_rect` 推到 15 ms；② `gpu_parity_test` 反而**变红**（结构性 0.32%）——因为它以 CPU 通用路径为基准，基准本身是折线。**基准的“错”是契约的一部分**，改精度得同步改基准与容差口径 | `docs/BACKLOG.md` 的 P1 条；实测 2026-10-19 |
| **回退必须回到“已知良好”的提交，不要在混沌里猜** | 本轮改 `canvas.cpp` 时，中途用了 `git stash` / `git stash pop`、以及多处 `py` 脚本改行号，结果文件结构被打乱（函数定义跑到声明前、匿名命名空间错位），连续几次重建都因为“仍慢”。最后 `git stash` 一次性回到 HEAD 才拿到干净的 5.10 ms 基线。**大改前先提交或先 stash，出问题直接 `checkout -- <file>`** | 本会话实测 2026-10-19 |
| **改仓库文件只能用 `edit`，不能用 shell 重定向** | 用 PowerShell 的 `Set-Content`/`>` 做“回退/恢复”时，它以 **ANSI** 编码写回，把 `canvas.cpp` 的 982 处中文全部打坏（`—` → `\xe2\x80?`），编译直接失败。`git show` 重定向同样带 BOM/编码问题。要批量改就写 `py` 脚本并显式 `encoding='utf-8'` | 本会话实测 2026-10-19 |
| **提交信息会被 BOM 静默污染** | PowerShell 5.1 的 `Out-File`/`Set-Content -Encoding utf8` **默认写 BOM**（实测 `b'\xef\xbb\xbfabc\r\n'`），而 `git commit -F <file>` **不会剥离 BOM**——它原样进 subject，变成 `\ufefffeat(shell): ...`（实测：`git log --format=%s` 首字节是 `ef bb bf`）。而屏幕上看不出，因为终端把它渲染成空白。**判据**：`git log -1 --format=%s` 输出时查 `startswith(b'\xef\xbb\xbf')`，不要靠肉眼看。**修**：用 `py` 以 `open(...,'wb')` 写纯字节（或 `encoding='utf-8'` 不带 sig）；PowerShell 7 的 `-Encoding utf8` 已无 BOM，但 5.1 有 | 本会话实测 2026-11-01 |
| **Windows 上“中文字符串当命令行参数”会被转码** | 把中文（如 `--st-title "相期"`、窗口标题子串）传给原生 `.exe` 时，argv 经过 ANSI 代码页往返，到进程里已成乱码（`相期` → `锟斤拷`）——`GetCommandLineW` 是宽的，但 MinGW 运行时可能取窄版。**症状**：参数匹配恒失败。**别靠参数认对象**：改成按**类名**（`ShuangtianWindow`）或索引（`--smallest` 取面积最小）匹配 | 本会话实测 2026-11-01（`window_shadow_live_probe` 找不到窗口） |
| **逆向验证前先问“这条前提像素上能不能区分”** | 给“跳过重复铺底”写逆向验证时，三条前提回退后探针**仍绿**——不是脚本错了，而是它们在像素层**不可区分**（同色写同色 = 不写；有先前内容时标记已失效，压根到不了那些判断）。硬把它们写进验证脚本就是**假保证**。正确做法：只验证“错了就错画”的前提，其余明确标注为**冗余安全网** | `docs/PERF_2026-10-19.md` §9；实测 2026-10-19 |
| **“所有写入都经某个底层函数”这类断言必须实测** | 我曾在 `blend_span` / `blend_coverage_runs` 里各写一处“作废清屏标记”，注释还写着“所有像素写入最终都经这里”——实测**两处都是冗余**（上游入口已覆盖），回退它们探针仍绿。反例：`fill_circle` 直调 `detail::fill_path_aa` **真的**绕过了入口，造成 2040 像素错画。**同一个“应该都经这里”的直觉，一处是冗余一处是漏洞** | `src/raster/canvas.cpp` 的 `rasterize_path_runs`；实测 2026-10-19 |
| **PowerShell 管道会把 `$LASTEXITCODE` 重置** | `prog.exe | Select-Object -First 3; echo $LASTEXITCODE` 拿到的**不是**程序的退出码（实测明明 exit=0 却读成 -1）。判退出码必须单独跑一次：`prog.exe > $null; echo $LASTEXITCODE` | 本会话实测 2026-10-19 |
| **测试取值太“好看” = 换了实现也全绿** | 给 `over_scalar` 换成无除法等价式后写回归，用固定色 `0x55AA5501` 跑了 **726 条断言全绿**；把偏置 `+128` **删掉**（真错）后**依然全绿**——因为 `(x*n+127)/255` 与 `(x*n)/255` 在这个域里有 **31770/65536 组**不同，而固定色的通道组合一个都没撞上。修法：让**通道值 × alpha 交叉遍历**关键边界（0/1/2/63/127/128/129/200/254/255），断言数涨到 84700，删偏置后立刻变红。判据：先算出“错误实现会在多少组上分歧”，再验证测试的取值域能撞上那些组 | `tests/raster_simd_test.cpp` 的 `simd_over_row_matches_reference_across_lengths` 注释；实测 2026-10-20 |
| **共享机器上追 3~5% 是白花时间** | 本机同时跑着 Chrome + 飞书时，gallery 整帧 p50 在 **4.17~5.06 ms** 之间跳（±10%），而待验证的优化就在 3~5% 量级——**在这个环境下无法判真伪**。要么取**多次运行的最小值**（最小值抗干扰，仍不够就换空闲机器），要么把改动做到 >20% 再测。写下“改了 X 快了 Y%”之前先确认噪声下限 | 本会话实测 2026-10-20 |
| **拿“最后一帧”的分解去减“全部帧的分位”，差额是假的** | 我把 `PaintProfiler`（只记**最后一帧**）的原语合计，减去摘要里 **30 帧的 `paint` 最小值**，得出“未归因 0.42 ms（12%）”，并为此找了一轮原因。连续 6 次重测那个差额**恒为 0.00 ms**。两个数不是同一帧，相减得到的是**帧间抖动**。教训：**分子与分母必须同帧同口径**；分位统计与单帧快照不能互相做减法 | `apps/gallery/main.cpp` 的绘制分解输出；实测 6 次全部 0.00 ms；2026-10-20 |
| **`0 passed, 0 failed, 0 assertions` 有三种完全不同的原因，别只想到一种** | 同一个输出可能意味着：① 过滤没命中（`st test <名>` 匹配的是**用例名**，不是文件名——用 `st test caiyun_schema` 想跑整个文件会得到 0）；② 文件没编进去（新增测试文件后常见）；③ **编译失败但错误没显示**。本次实测：`.o` 已存在且看着正常，删掉它重跑才把 `error: 'const st::Json' has no member named 'is_bool'`（应为 `is_boolean`）打出来——而在此之前三轮都只看到“0 断言”。**判据：看到 0 断言先删对应 `.o` 重跑一次**（这能把编译错误逗出来）；再确认过滤用的是用例名前缀；最后才怀疑注册 | 实测 2026-10-27（三轮白跑） |
| **`st test <文件路径片段>` 不会按文件过滤** | 想要“跑这个文件里的全部用例”，直觉会写 `st test caiyun_schema`，而实际匹配的是**用例名**（`ST_TEST(...)` 的参数），于是 0 命中。要么直接跑二进制：`build/debug/bin/st_tests.exe --list` / `st_tests.exe <用例名前缀>`；要么用能命中用例名的前缀。另：直接跑二进制**不重建**，故它验的是当前产物；改完代码仍需 `st test` 重建 | 实测 2026-10-27 |
| **HLSL 里用 `sub` 作变量/成员名 → 整个 GPU 后端能力变全 false** | 给字形实例写 `float4 sub;`，C++ 侧完全合法、编译无警告。运行后 `gpu::capabilities()` 变成 **shapes/gradients/.../lcd_text 全 false**（表现是“GPU 渲染不可用了、自动退软件”），离真因极远。真正的错误只在 **`D3DCompile` 的返回里**：`error X3018: invalid subscript 'sub'`（`sub`/`sub2`/`sub3` 是 HLSL 的减法指令）。修法：① 改名（`subpx`/`subrect_uv`）；② **加一个能把着色器编译错误打出来的开关**（本仓库现为 `ST_GPU_SHADER_DIAG=1`，走 `std::fprintf(stderr, ...)`）——没有它就只能盲猜 | `src/raster/platform_d3d11.cpp` 的 `GlyphInst` 注释与 `Pipeline` 构造函数；实测 2026-10-21 |
| **`st test` 跑的是 `dev` 档，不是 `debug`** | 我用 `st build --profile debug --force` 重编后反复跑 `st test`，发现**代码改了但结果一字不变**。真相：`st test` 的产物在 **`build/dev/bin/st_tests.exe`**（输出首行就写着 `运行测试 [dev]`），而我一直在看 `build/debug/bin/`。两个目录的 `st_tests.exe` 时间戳相差几个小时。判据：**看 `st test` 首行的档位标**；确认产物用 `ls build/<档>/bin/st_tests.exe` | 实测：`build/debug/bin/st_tests.exe` 停在 10/20 13:31，而 `st test` 实际跑 `build/dev/bin/` 的 10/21 08:49；2026-10-21 |
| **`std::vector(n, 0)` 会把“冷内存”洗掉，让基准失真** | 量“首次触碰新分配内存”的成本时，用 `std::vector<uint32_t> fresh(n, 0)` 做缓冲——而它的构造**已经把内存清零了一遍**（= 已经触碰过），于是首次与第二次都是 7 ms、缺页只 2 次，看上去“本机没有冷热效应”。改用 `std::make_unique_for_overwrite<uint32_t[]>(n)`（默认初始化，不写入）后：首次 **17~18 ms / 131343 次缺页**，二次 6.6 ms / 0 次（**2.6×**）——缺页数与理论值 131072 几乎完全吻合。注：裸 `new` 会被 lint L1 拦，`make_unique_for_overwrite` 是同时满足“不触碰”与“不裸 new”的唯一写法 | `tools/cold_memory_probe.cpp` 注释；实测 2026-10-20 |
| **机制成立 ≠ 值得优化：先看绝对量** | 缺页让首次触碰慢 **31.9×**（600 KB）——倍数很惊人，但绝对量只有 **0.373 ms**，而要解释的首帧是 **58 ms**（差 155 倍）。先看绝对量再接机制，否则会为一个真实但无关的效应投入一轮优化 | `tools/cold_memory_scale_probe.cpp`；BACKLOG「大 Markdown 预览首帧 58ms」；实测 2026-10-20 |
| **“编辑内容区同色”取的是 `Surface::Content`，不是任一单一 token** | 改行号栏背景时直接 `colors.surface_sunken` 就收工——亮色下编辑区是纯白（`surface_raised`），行号栏却成了深灰带。正确做法：跟 `Element::apply_surface` 的 Content 分支同判定（暗→`surface_sunken`、亮→`surface_raised`）。附带：测试若假设“行号栏≠文本区颜色”来量槽宽，需求改成同色后测试会红，要同步改测试（本仓库实测由此红一次） | `src/ui/components/code_editor.cpp` 行号槽底；`include/st/ui/element.hpp` 的 `apply_surface`；2026-10-21 |
| **`fill` 会被同一声明里的 `elevation`/`variant` 替掉**〔声明式〕 | `BoxProps.fill` 与档位字段同给时，读回的不是 `fill`。实测：`fill=纯白(255,255,255,255)` + `elevation=Flat` 读回 **`254,254,255`**（主题 `Base` = `#FEFEFF`）；去掉 `elevation` 则 `255,255,255`。根因是顺序：`elevation`/`variant` 是**档位**、走 `apply_appearance`，而它会用 `elevation_surface(level)` 重置 `background`；`apply_declared_paint` 若排在它之前就被盖掉。**为何难查**：两者 alpha 都是 255，只断言 `background.a` 完全看不出；且现象表现为“玻璃气泡灰灰的”，与背板滤镜缺陷**同症状不同因**。判据：**同时断言 `r`/`g`/`b`，不要只断言 alpha** | `include/st/ui/element.hpp` 的 `apply_declared_overrides`；`DESIGN.md` §4.2.20.2；`tests/ui_glass_card_invariants_test.cpp`（逆向验证：改回顺序即红）；实测 2026-11-19 |
| **声明式里“分支改树形状”= 元素被销毁重建，运行时状态全丢** | gbcode 开文件后 Ctrl+B 收起侧栏，编辑器内容变空白。根因：`build_main` 写的是 `if (!sidebar_visible_) { 直接建编辑器; return; }`，于是有/无侧栏时**树形状不同**（有无 `SplitView` 那一层），框架销毁重建子树，`CodeEditor` 的文本（运行时状态）也就没了。正确做法：**始终建同一棵树，只翻隐藏位**（`SplitView::set_first_hidden`）——与底部终端用 `set_second_hidden` 同一套路（那处一直是对的）。判据：只要 `build()` 里用 `if` 改变了**容器层级/兄弟顺序**，就会被重建；改变“属性”（visible/enabled/text）不会。另见 `docs/declarative.md` §5.5 ③ | `apps/gbcode/page_build.cpp` 的 `build_main`；`src/ui/components/split_view.cpp` 的单面板退化分支；实测：值 15 字符 → 0 → 修后稳定 15；2026-10-22 |
| **常驻子进程继承 stdout 管道：任何 shell 包装都等不到 `close`** | 工具“启动”报 20 秒，而应用 **291~321 ms** 就写好控制文件。Windows 的句柄继承是**传递的**——常驻子进程把祖先（PowerShell/cmd/node）的 stdout 一路继承，`child.on("close")` 永不触发，命令只能等 `timeoutMs` 被杀。逐项排除：`Start-Process` 本身只花 205 ms ✓；`Dispose()` 无效；`Stop-Process -Id $PID -Force` 强退 PowerShell 无效（句柄在孙子手里）；`cmd /c start /b ... < nul` 同样挂住；**`spawn(stdio:"ignore")` → 100 ms 返回**。修法：启动命令**不 await**（拉起与等就绪并行）、timeout 缩短且超时当预期、就绪判据改用“控制文件 + 握手”，轮询间隔不要 200 ms（量化误差） | `packages/agents/src/agents/shuangtian/shuangtian_tools.ts`；实测 20049→3061→1279→~500 ms；2026-10-22 |
| **拿“被优化掉的项”当性能基准，会追一个不存在的差距** | 看到 `fill_rect` 是 **0.028 ns/px** 而几何贴图是 0.290，以为是 10 倍缺陷——实际 `fill_rect` 的 1.42 M 像素里**大部分根本没画**（“跳过清屏后同色整屏底”优化直接 return）。拿这种“名义像素单价”当目标，会去优化一个已经到物理下界的东西。判据：**比单价前先确认分母是“真画了”的像素**，不是传入的面积 | `src/raster/canvas.cpp` 的 `fill_rect` 跳过分支；`tools/fill_path_pixels_probe.cpp`；实测 2026-10-20 |
| **量化两步 vs 一步，差 1 LSB 且能到 19~25%** | 把查表键改成“覆盖率 × opacity”时，量化就从**一次**变**两次**，而两步量化在半格处必然与一步差 1。实测穷举（`tools/alpha_table_equiv_probe.cpp`）：opacity=0.9/0.75/0.5 时 **19~25%** 的覆盖率组合差 1 LSB（通道差 1）；opacity=1.0 时 0。教训：**表里只能放“与 opacity 无关”的部分**（`table[k] = scale_premul(premul, k)`），量化留在调用处做一次 | `src/raster/canvas.cpp` 的 `Canvas::alpha_table`；`tests/raster_alpha_table_test.cpp`；实测 2026-10-20 |
| **逐行调用的函数里建大查表 = 净负担** | `blend_coverage_row` 是**逐行**调的，把 `std::array<uint32_t,256>`（×4 通道）建在行内时，小字形一行只画几个像素却要初始化 1024 次——比它省下的多。实测整帧 `text` 0.68 → 0.67 ms（噪声内，等于白改）；改成按颜色缓存后 0.59 ms（−12%）。判据：**表的生命周期必须长于调用点**；建一次的开销 > 总省下的就是负优化 | `src/raster/canvas.cpp` 的 `alpha_table`；实测 2026-10-20 |
| **`copy_file` 在 Windows 上保留源文件时间戳 → “改了没生效”** | 对象缓存 restore 用 `fs::copy_file`（底为 `std::filesystem::copy_file` → Win32 `CopyFile`），而 **`CopyFile` 保留源文件的 last-write-time**。于是 restore 出来的 `.o` “内容是新缓存的、mtime 还是缓存条目那时”。**构建系统里任何按时间比较的判据都会被误导**：实测链接跳过的“`.o` 比产物新吗”把旧 mtime 当“更旧”放行，产物于是**静静停在旧代码上**，要 `--force` 才醒。修法两层：① 链接指纹把每个 `.o` 的 `(mtime, size)` 混进去（不再依赖时间先后）；② restore 后 `fs::touch_now()` 把 mtime 置为现在 | `src/pkg/build.cpp` 的 `link_fingerprint`；`src/core/fs.cpp` 的 `touch_now`；逆向验证：改 `.o` size 但保留 mtime，旧逻辑跳过链接、新逻辑重链；实测 2026-10-20 |
| **“圆角矩形有几何缓存”是个错误假设** | 看代码时以为 `fill_rect(radius>0)` 也走 `try_geometry_sprite`（因为 `fill_path` 有），于是花了几轮去优化“缓存命中率”，实际那条路里**根本没调缓存**——所以探针读到的 hits/misses/rejected **全是 0**（不是失效，是没进）。教训：探针全零时先怀疑“这段代码根本没走到”，不要直接归因为“缓存没命中” | `src/raster/canvas.cpp` 的 `fill_rect`；`geometry_stats()` 全零现象；实测 2026-10-20 |
| **“预热后再比”把 AA 边缘叠加变深** | 验证缓存等价性时把“预热建图”与“正式测量”两次绘制**留在同一张画布上**，AA 边缘像素被画两次→半透明叠两层。实测把真实差异（0~1 像素）虚报成 **80~5188 像素 / 通道差 50**，并让我误以为改动破坏了等价性、白回退了一次。正解：**预热后 `clear` 回干净底再画一次**（缓存条目在 `geometry_sprites_` 里，`clear` 不清它） | `tools/round_rect_diff_locate_probe.cpp` 注释；实测 2026-10-20 |
| **与真值比“准不准”时背景必须透明** | 用 `pixel_at()` 取 alpha 当作覆盖率去与超采样真值比，而背景是**不透明**的——于是两侧 alpha 恒为 255，两个不同实现算出**一模一样**的偏差（22455.07），看上去像“两者一样准”。量覆盖率必须用透明底 | `tools/round_rect_accuracy_probe.cpp` 注释；实测 2026-10-20 |
| **“零容差等价”测试可能两边都走了同一条新路径** | `fill_round_rect_split_matches_path_rasterization` 比的是 `fill_path(圆角)` 与 `fill_rect(圆角)`，而**两者都开了几何缓存**——它实际测的是“缓存 vs 缓存”，完全没验证三带拆分。要验 A/B 必须**显式关掉被测机制**（`set_geometry_cache_enabled(false)`），并单独验“关 vs 开”（同 §7.2 桩把差异抹平） | `tests/raster_fill_test.cpp`；实测 2026-10-20 |

## 场景 3：改观感（字体/配色/动画/手感）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **验收标准长在用户身上** | 这类改动的判据不是测试红绿——**先读手册再动手** | `perceptual_changes.md`（全篇） |
| **量尺三坑** | 判据要自适应底色 / 取样区避开自己造的边界 / 多实例改善量应一致（各不一致 = 量法失效） | `CONVENTIONS.md` §9.1.1 |
| **至少两个正交量同向才算更好** | "整体更锐"与"彼此更均匀"是**两个问题**，只看前者会把反向改动包装成进步 | `perceptual_changes.md` |
| **结论与观感冲突时先怀疑尺子** | 本线的每一次"用户说更差"都对应一次**口径缺陷** | `perceptual_changes.md` |
| **“量尺上改好了”而用户说更差：错在指标选型，不在量尺精度**〔观感〕 | 2026-11-27 实测：把 LCD 滤波默认核收窄（`{8,77,86,77,8}` → `{0,51,205,51,0}`），`mid/solid` 暗色 1.196→1.045、亮色 1.526→1.167（三个亮度口径同向、墨量不变——量尺自检全过），**用户看过后判定“效果不好”并回滚**。教训：`mid/solid` 量的是**过渡带宽窄**，它抓不到“边缘发彩、笔画变硬”这类**形态**变差；而这类改动若是**全局默认值**，代价面是“所有应用×所有字号”，收益面却只在代码编辑器。**判据**：① 形态类改动必须**真窗口目视**验收，指标只作辅证；② 先问能否做成**窄口径**（如按 `FontRole` 只影响代码行），而不是改全局默认值；③ 改全局默认前先给出“回滚成本 = 一行”的保证 | `docs/BACKLOG.md` 的 P1「过渡像素占比」条（含回滚记录）；实测 2026-11-27 |
| **`with_alpha_f` 是覆盖，不是乘** | `border` 族令牌自带半透明 alpha（亚克力口径），想“在它基础上再调淡”必须用 **`scale_alpha`**；用 `with_alpha_f(1.0)` 会把 alpha **覆盖成 255** ⇒ 暗色卡片得到一道**不透明纯白 1px 边框**（实测对比 13.09:1），而 `with_alpha_f(0.55)` 是覆盖成 55% 黑（亮色 4.2:1）。两者都“看着像倍率”，**源色带 alpha 时二字面量恰好同形**——这是最容易误读的地方。判据：调用前问“源色的 `a` 是 255 吗”，不是就是乘 | `src/ui/components/basic.cpp` 的 `Card::apply_theme` 注释；实测 2026-10-27（暗色边框 255→83、亮色 113→235） |
| **“边框刺眼/发脏”先量四条边，不要只看一条** | 同一张卡片的四边实测曾是 **255 / 199 / 137 / 252**（极差 6.77:1）——只看左边会得出“纯白”，只看右边会得出“差不多”，两边都不是全貌。四边不一致本身就是信号（说明是**消费端算错**而非令牌错），修好后极差降到 **0.39**（抗锯齿相位差）。 | 同上；实测 2026-10-27 |
| **令牌有定义 ≠ 落地：应用侧没用就等于没有** | 侧栏/状态栏没声明 `set_surface()` 时直接透明露页面底，实测侧栏↔内容底 **1.008:1**（= 同一个色），而 `ui_theme_test` 锁的“相邻 ≥ 1.08”验的是**令牌之间**的关系，验不到“应用到底用没用”。改动后 1.146/1.337。**判据：看令牌表的层次结论时，同时看应用侧有没有把令牌用上** | `apps/gallery/main.cpp` 的 `sidebar` / `status-bar` 注释；实测 2026-10-27 |
| **“调不动”超过 2~3 轮就建扫描台，不要在应用里试**〔观感〕 | 调一组互相拉扯的参数（亮/透/模糊）时，真应用里一轮几十秒且**只能看一个组合**，很容易在两头来回摆动。实测：小白的玻璃气泡连续 4 轮（灰→找到 `fill` 被覆盖→不够亮→调亮→不透→调透→还是不行）没定下来；改用独立扫描台（多组并排 + 单变量扫描）后一眼读出“`tint` 管亮度 / `blur` 管背景层次 / `refraction` 管边缘形态”，且立刻看清“拿 tint 去求亮必然牺牲透明”。**真正根因是缺一个能同时看多组的观测装置，不是某个参数值** | 方法：霜天子Agent 提示词 §5.5；实例：`<会话>/glasslab/`（独立工程 + 4 个滑块 + 13 格对比） |
| **纯色底上的玻璃永远看不出“透”**〔观感〕 | 玻璃的观感建立在“背后有层次”上：背后是纯色时，模糊/折射的结果与纯色几乎一致，看上去就是一块“淡了一点的灰”——会被误判成“玻璃没生效”，而真相是**背后本来就没有可透的东西**。给承载区一层**很淡**的渐变（亮度差 ≤ 6%、色相暖→冷拉开）就够。反面：故意用高对比色块则只能验证功能、不能用于选参 | `apps/st_desktop/main.cpp` 的 Dock 注释（“玻璃要有东西可透才成立”）；实测 2026-11-19（纯色底 4 轮 vs 渐变底 1 轮定稿） |
| **“亮/暗主题字重不一致”先量物理墨量，别直接改渲染**〔观感〕 | 用户报“亮色字体太瘦”时，实测把现象翻成量（同内容同布局、亮/暗两图逐行算感知覆盖率之和）：亮色总墨量 **11091**、暗色 **10322**，即**亮色物理上本来就多 7%**（暗/亮 = 0.94）。所以那不是“印得不够实”，而是亮底黑字的 **irradiation illusion**（亮背景使相邻暗笔画看起来更细）。**若按“字太瘦”去加粗/加墨，方向就错了**——会把本来就多墨的一侧再推高。判据：先量“物理墨量”与“实心占比”两个正交量，两者同向才动手 | 实测 2026-12-03（`gbcode` 纯文本页，`--st-theme light/dark` 各起一份无头实例截同一文件）；结论写进 `docs/TEXT_PARAMETERS.md` |
| **Skia 的对比度在暗底是死旋钮**〔观感〕 | `adjustedContrast = contrast · linDst`，而 `linDst = to_luma(1 − 文字色)`。暗底白字（#F2F2F5）的 `linDst = 0.004`，乘上去就没了：实测 `contrast` 从 **−100 到 +10**，LUT **逐字节相同**；而亮底（#141418，`linDst = 0.83`）上 0.5→0.9 墨量 +12%。（同理，暗底把 `gamma` 降到 1 以下会撞进 sRGB 线性分支，墨量直接 **−37%**，笔画发虚到不堪用。）**判据：想在暗底调笔画浓淡，先算一下 `to_luma(1 − 文字色)`，接近 0 就别指望这两个旋钮**；要平滑中间档得在 LUT 之后另加覆盖率曲线（本仓：`set_coverage_post_gamma`） | 实测 2026-12-03；`include/st/text/skia_glyph.hpp` 的 `build_correcting_lut`；回归 `tests/text_post_gamma_test.cpp` |

| **窗口圆角/阴影：能用系统合成器就不要自己开第二个窗口** | 自绘圆角的唯一可行解是"`SetWindowRgn` 裁形状 + 另一个分层窗口画边缘抗锯齿"，但那是**两个独立窗口各自合成**，DWM 无法保证同一帧上屏。后果不是参数问题而是架构性的：① 拖动/缩放时主窗的**硬边圆角会短暂露出**（用户报"偶现锯齿，拖一下又没了"）；② 每次更新多一次 `SetWindowPos` + `UpdateLayeredWindow` **整张上传**（实测 1.2ms）；③ 圆角裁剪区必须跟着尺寸重建，漏一次就"圆角变直角 + 四角透明区不同步"。为修 ②③ 又投入了大量优化（脏矩形分带上传、`sqrt` 快路径、缓存签名……），**全部是在给一个不该存在的架构付利息**。判据：**如果"平滑"这件事有平台合成器原生支持（DWM `DWMWCP_ROUND` / macOS CALayer / X11 compositor），第一选择就是用它**；自绘只在平台确实没有时才做，并且要明确接受"双窗口帧偏差"。跨平台一致性是**次要目标**，不该为了它让主力平台持续劣化 | 本轮实测 2026-11-06：自绘方案 1400+ 行代码（`window_chrome.cpp/hpp` + 546 行测试 + 7 个探针脚本）全部删除，改用 DWM 后圆角过渡 9 档、拖动/缩放全程无锯齿、窗口数 1、`GetWindowRgn=0` |
| **"平台独有方案"不等于"不可接受"** | 上一轮曾以"要跨平台同款效果"为由否决 DWM 圆角，结果是**为了别的平台的代码质量，牺牲了主力平台的观感**——而且那套自绘代码 X11/Wayland 后端**根本没用**（`grep window_chrome` 只有 win32 命中）。判据：否决平台原生方案前，先确认"自绘那套是否真的被其他平台复用"；如果不是，跨平台一致性这个理由不成立 | 同上：`grep -l window_chrome src/shell/*.cpp` → 只有 `platform_win32.cpp` |

## 场景 3.5：改几何变换 / 坐标空间（缩放、旋转、锚点、CLA）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **两个坐标系只对齐了一个** | 逆映射是"输出像素 → 源像素"。只把**输出侧**的销点算对、源侧仍绕画面中心，则 1× 完全正确、10× 偏 300px、30× 整幅空白——**而所有断言都不报错**，它只是"画得不对"。两侧必须用**同一个点** | `tests/caiyun_camera_test.cpp` 头注释 |
| **半像素误差被倍率放大** | 归一化坐标 `u*W` 是**连续坐标**（左边缘=0），而采样用的 `sx` 是**像素索引**（`sx=72` 指像素 72 的中心）。两者差 0.5：1× 看不出，**30× 时放大成 15px**。连续→索引的 −0.5 必须在**同一个地方**扣干净 | 同上 |
| **改公共变换时旧分支的补偿是必需的** | 以为旧代码里那个 `−0.5f` 是冗余、删掉后 `fx_camera_static_is_identity` 立刻变红。**新老路径的补偿位置可以不同，但结果必须都对齐像素中心**——用分支区分，不要"统一成一个更干净的样子" | 同上 |
| **大倍率下夹具会自己失效** | 测 30× 销点时，可见源区域只剩 `160/30≈5px`，而标记本身 5×5——边缘被裁，重心必然偏（实测 +1.65,−6.33）。那是**夹具的测量极限**，不是实现的错：先看小倍率是否精确到 0.00 再下结论 | 同上 |
| **夹具基准点必须与实参同源构造** | 销点写"好看"的 `0.30` × 240 = **72.0**，而标记像素中心在 **72.5**——半个像素的差在容差内看不出，到 30× 时就是红线。夹具坐标要用 `(i+0.5)/W` 这种**像素中心对齐**的写法，而不是手填小数 | 同上 |
| **缩放范围写窄会把新用法静默堵死** | `cam_zoom` 曾夹在 `0.5~2.0`，写 `300` 静默变成 `2`——画面只是"稍微放大了一点"，看不出哪里错了。**上下界要能盖住全部已知用法**（呼吸式 0.95~1.08 与钻穿式 1→300 是同一字段的两种语言） | `director.cpp` · `cam_zoom_from` 注释 |
| **非法几何/颜色参数要报错，不要静默回退** | 一份 480 格子的脚本全用 `rgb(30,40,50)`，而 `parse_color` 只收 `#rrggbb` ⇒ **整屏白色方阵且零报错**。凡"解析失败回退默认值"的地方都要补一条 error 级诊断（带 `layers[1]` 这样的路径，否则 480 个里几个写错等于没报） | `tests/caiyun_color_diagnostic_test.cpp` |
| **矢量相机 vs 放大位图：细节天花板差一个量级** | 在**已光栅化的画布**上做相机缩放，细节天花板 = 源分辨率（重采样随倍率持续退化：p99.99 边缘 18→13→10→7）；矢量重绘是 **151→155→143→92**（实测 8~14 倍差距）。做到“钻穿不糊”不是调参数，是**把相机从后期处理改成参与绘制**（`cam_vector`） | `apps/caiyun/fx.hpp` · `VectorCamera` |
| **画布里有两套绘制通道，漏一套就“只有某类图元不放大”** | `Painter` 有两条道：`p.fill()/line()/text()/point()` 内部**会**过相机；`p.canvas().fill_path()/blit_*` 内部**不会**，要各 case 自己过。`path`/`ellipse` 早先走后者却没过 ⇒ 240× 钻穿时曲线全程不动，而 rect/text 正常放大。**先怀疑了公式/锚点/窗口全不对**，最后才发现是调用侧漏了。直画 canvas 的图元统一用 `p.point_physical()` / `p.camera().zoom` | `apps/caiyun/motion.cpp` · `LayerKind::Path` / `Ellipse` |
| **多尺度内容：深层抖动的设计像素振幅必须小于线宽** | 想做“钻进去看到更多细节”，把深层抖动写成 2.6 设计 px ⇒ 28× 时变 73px，三层叠起来是一条 **94px 的粗带子**（而线宽本身只有 12.7px）。反过来压到 0.18px 后 1× 又看不见了——**它本来就该看不见**：<线宽 ⇒ 远景被线盖住，放大后才现身。两个尺度同时成立的判据：`振幅 × zoom_max` 落在“可分辨但不吃形状”的区间（本例 5~15px） | 实测于 1×→28× 钻穿片（临时产物，不入库） |
| **线宽随缩放增长用 `1+ln(zoom)`，不是 `zoom` 也不是 `√zoom`** | 线性 ⇒ 240× 时 2.6px 变 624px 粗带；`√zoom` 在 28× 是 5.3 倍 ⇒ 11.6px，而深层抖动只有 5px，**细节被自己的线盖住**。`1+ln` 在 28× 是 4.3 倍且增长越来越慢 | `apps/caiyun/motion.cpp` · `LayerKind::Path` |
| **对标不只对“技法”，要对“编排”** | 抄了 clearing 的销点缩放，却把片排成“四段独立画面靠缩放硬串”——观众看到的是四个动画拼起来。它成立的前提是**同一个世界坐标里多层嵌套**（年→日→时段→事件，每层就是上一层的子矩形），以及**钻到位后停住让观众读**（实测参考片 13.1s→14.8s 几乎静止） | 实测于 1×→130× 尺度承接片（临时产物，不入库） |
| **〔绝对定位的四边基准必须统一〕** | `left/top` 以**内容盒**（已扣 padding）为原点，而 `right/bottom` 以**边框盒**右缘为基准——两边基准不同，则“四边归零”不再是铺满。实测 112px 图标格、padding 6：拉伸结果宽 **106**（左边进 6、右边不进），一个“不左不右”的怪数，而视觉上像是“图标点不准”。拉伸时左/上也必须换到边框盒坐标 | `src/ui/element.cpp` · `place_absolute`；`tests/desktop_tile_hit_area_test.cpp` |
| **〔流内子元素盖不住兄弟：覆盖层必须 absolute〕** | 想“让透明按钮盖在图标上”，直接 `add_child` 是把它当**下一个流内兄弟**排到下方（实测图标 y=82..150、可点区落在 y=182..216）——用户表现为“点图标没反应、点图标下方空白才启动”。任何“叠在上面”的东西都得 `absolute` + 四边归零 | `apps/st_desktop/main.cpp` · `make_app_tile` |

## 场景 3.9：让后台线程能可控退出（阻塞等待 / 关闭句柄 / detach）

> **总判据：关闭一个正在被等待的句柄，不是"叫醒它"，而是未定义行为。
> 停一个阻塞线程唯一可靠的手段，是让它等的东西本身变成信号。**

| 坑〔场景〕 | 现象 | 真因 / 判据 | 出处 |
|---|---|---|---|
| **`CloseHandle` 叫不醒 `WaitForSingleObject(INFINITE)`**〔线程〕 | 把等待线程改成"由对象持有 + 析构里关句柄后 join"，单测逐条跑都过，**但其中一条从此永不返回**（软超时 10s 才报 FAIL，看起来像"偶发慢"） | Win32 上关闭正在被等待的内核对象是 **undefined behavior**，实际表现是等待方不被唤醒。POSIX 的阻塞 `accept` 同理不可靠。判据：**停止必须是信号**（额外一个 stop 事件 / 管道），不能是"句柄消失" | `src/core/platform_instance.cpp` 的 `release()` 与 `wait_thread_main` |
| **`detach` 是"假装没有生命周期问题"**〔线程〕 | 功能完全正常，直到对象析构后线程还在读已关闭的句柄 / 已释放的内存 | `detach` 之后线程的存活期与任何东西都无关了。**持有时才能给出确定的退出路径**：先发停止信号 → join → 再关句柄。L9 禁 `detach`/裸 `.lock()` 正是为此 | 同上（`wait_thread_` 字段注释） |
| **移动赋值覆盖 joinable 的 `std::thread` 会 `std::terminate`**〔RAII〕 | 给持有线程的类加移动赋值，正常路径不崩，反复 acquire/release 时偶尔整个进程消失 | `std::thread` 的移动赋值对"目标仍 joinable"是 `std::terminate`（不是异常、不可捕获）。移动赋值必须**先按析构顺序收尾自己**，再接管对方的句柄 | 同上（`operator=(SingleInstance&&)`） |
| **多路等待用错了等待对象的顺序**〔线程〕 | 加了 stop 事件后仍偶发不退出 | `WaitForMultipleObjects` 返回的是**索引**，`WAIT_OBJECT_0 + n` 对应数组第 n 个。数组顺序与判据顺序必须对齐，写反了就是"停止被当成激活"（表现为退出前多计数一次，看着无害） | 同上 |

## 场景 4：碰系统 API / 路径 / 入口（跨平台）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **系统头只能在 `platform_*`** | 业务代码里不准出现平台宏/平台 API；lint L14 会拦（含 `::getpid` 等 POSIX 直调） | `CONVENTIONS.md` §10 第 1 条 |
| **路径一律 UTF-8 且走 `st::fs`** | 不要手写 `base + "/" + leaf`、不要 `ifstream(std::string)`（Windows 按 ANSI 解释，中文必坏） | `CONVENTIONS.md` §10 第 2 条 |
| **入口用 `ST_MAIN(fn)`** | Windows 的 `argv` 是 ANSI，中文参数会乱 | `CONVENTIONS.md` §10 |
| **改了平台分支就要交叉编译** | 本机（Linux）看不出 Windows 分支的问题，`--toolchain=mingw` 是唯一发现途径——**但这条只在“宿主 ≠ 目标”时成立** | `CONVENTIONS.md` §10 第 6 条 |
| **在 Windows 宿主上跑 `--toolchain=mingw` 是空转** | 本仓库开发机的原生工具链**本就是** mingw64（`g++ -dumpmachine` → `x86_64-w64-mingw32`），普通 `st build` 已在编 Windows 分支。实测：反复机械套用“改了平台分支就跑 mingw”三次，三次全是同一件事做第二遍。**判据：先问“除了宿主，还有哪个平台的分支我改过却没编过”** | `CONVENTIONS.md` §10 第 6 条；实测 2026-10-19 |
| **DPI 改尺寸的路径必须同时夹屏幕** | `set_device_scale`（= 应用内的“页面缩放”）把客户区改成“逻辑 × 新 scale”，但**没检查是否超出屏幕**。高 DPI 屏幕上把页面缩放到 200% 时：窗口被系统卡在屏幕内，而画布按新 scale 分配 ⇒ **画布 > 客户区**，内容只占左上角（用户现场 2880×1800 画布 / 内容只到 2160×1350 = **1.5/2.0 的比例**，这个比值就是判据）。修法：改 DPI **前**先按新 scale 把逻辑尺寸夹到工作区 | `src/shell/platform_win32.cpp` 的 `clamp_logical_to_work_area`；实测 2026-10-19 |
| **先用比例反推 DPI 因果，再查代码** | 看到“内容只占一部分、周边空白”时，先算 `内容/画布` 比值：若恰好等于两个 scale 之比（如 0.75 = 1.5/2.0），就是**两个 scale 打架**（尺寸与 DPI 不同步），不是绘制错误。这一步不花时间，却能把排查从“翻整个渲染器”缩到“查尺寸同步的一处” | 实测 2026-10-19 |
| **同一份路径两种分隔符 = 静默丢数据** | `LspClient::uri_to_path` 在 `_WIN32` 下把 `/` 换 `\`，而应用侧 `active_path` 是 `st::fs` 的 `/` 形态——`map` 查不到 key 就返回空表，**不报错**。两侧的 key 必须过同一个归一化函数 | `apps/gbcode/lsp_bridge.cpp` 的 `normalize_path` 注释 |
| **Win32 的鼠标消息不带修饰键** | `WM_LBUTTONDOWN` 的 `wParam` 只有 `MK_SHIFT`/`MK_CONTROL`（无 Alt），只读它会得到“Ctrl 有、Alt 恒无”的半吊子事实。鼠标事件一律走 `GetKeyState`（与键盘同一口径） | `src/shell/platform_win32.cpp` 的 `push_mouse` 注释 |
| **`CreateIconFromResourceEx` 的错误码会骗人** | 手拼 `RT_ICON` 字节失败时它只回 `ERROR_FILE_NOT_FOUND(2)`——与“文件”毫无关系。改用 `CreateDIBSection` + `CreateIconIndirect`：输入是两个真位图句柄，不存在“字节布局对不对”这类无法定位的问题 | `src/shell/platform_win32.cpp` 的 `make_icon` 注释 |
| **文件名不能直接用 ISO 8601 时间戳** | `2026-10-10T14:18:33.362Z` 含 `:`，而 `:` 在 Windows 文件名里非法 ⇒ `open` 失败 ⇒ **崩溃报告永不生成且无提示**（失败发生在启动时，用户看不到）。文件名里把 `:` 换成 `-` | `include/st/core/entry.hpp` 的 `crash_report_file_name` 注释 |
| **`SYMBOL_INFO` 不能当普通数组用** | 它的 `Name` 是**柔性数组**：必须整块分配并设 `SizeOfStruct`/`MaxNameLen`。直接 `reinterpret_cast` 一个 `char[N]` 会让 `SymFromAddr` 恒失败，看起来像“二进制没符号” | `src/core/platform_crash.cpp` 的 `walk_stack` 注释 |
| **`addr2line` 要 link-time 地址** | 传模块内偏移恒得 `??:0`；要加上 PE 首选基址 `0x140000000`。且 DbgHelp 只读 PDB（读不了 MinGW 的 DWARF）——MinGW 构建下自己的帧必然要它兜底 | `src/core/platform_crash.cpp` 的 `walk_stack` 注释 |
| **本机链接的库看顶层 `system_libs`** | `toolchains.<名>.system_libs` 只在**交叉编译**时**整体接管**；本机构建根本不看它。加 Windows 系统库（`dbghelp`/`psapi`）时两处都要写 | `st.pkg` 的 `//system_libs` 注释 |
| **改绘制原语前先确认有几份实现** | `Surface` 的绘图原语在 **`Canvas`（软件）与 `platform_d3d11.cpp`（GPU）各有一份**。只修一份时：headless 回归**全绿**，真窗口**一模一样**——看上去“修好了”。实测：`draw_canvas_at` 只修 Canvas 那侧，截图哈希**与修复前逐位相同**。判据：真窗口验证不要用 headless 截图，**比像素哈希** | `src/raster/canvas.cpp` / `platform_d3d11.cpp` 的 `draw_canvas_at` |
| **`draw_canvas_at` 的 x/y 是物理像素，`draw_canvas` 的 rect 是逻辑** | 两者混用会**多乘一次 `device_scale`**，贴图向右下溢出（DPI 1.5 下 18→偏 9px）。症状看上去是“图标没居中”，去改布局算式会白跑 | `Canvas::draw_canvas_at` 注释 + `tests/raster_canvas_at_scale_test.cpp` |
| **“看着修好了”必须用哈希对** | 两张人眼看着不同的截图可能**逐位相同**（我报过一次“修好了”，MD5 一模一样）——两次截的是同一个未重启的进程，或修复根本没进渲染路径 | `shuangtian_capture_hash` / `Get-FileHash` |
| **改构建系统的开关必须看真实命令行** | `st.pkg` 的开关要先变成编译器**看得见的东西**才算数。实测三个静默失效：加进 `flags` 而非 `defines`（不进命令行）/ 往还不存在的 `effective` 里 push（被后面整体覆盖）/ `defines` 要**裸名**却写了 `-D` 前缀（变成 `-D-DST_…`）。三者都不报错，只能靠 `--verbose` 逐字读命令行发现 | `src/pkg/build.cpp` 的 `ST_LOG_DISABLED` 段注释 |
| **“代码明明改了却没生效”先查工具自身二进制** | `st.exe` 自己也是被构建出来的。改了 `src/pkg/*` 后 `st build X` **不会**重建 `st.exe`——它拿旧版本跑，于是开关全部静默失效。实测：`st.exe` 是 10/9 的、`build.cpp` 是 10/10 的，白查三轮。先 `st build st --profile dev`（且 `st.exe` 在运行时无法覆盖，要用 `build/bin/st.exe` 那个自举副本） | `CONVENTIONS.md` §7.4 的延伸 |
| **`log::info(` 批量替换会咬到 `st::log::info(`** | 正则 `\blog::info\(` 在 `st::log::info(` 上也匹配，替换后得到 `st::ST_LOG_INFO(`（不存在的宏）。替换后必须全局复查 `::ST_LOG_` 这类残留 | `src/core/entry.cpp` 等 |
| **宏名与函数名同名会自引用** | `#define ST_LOG_INFO(...) st::log::info(__VA_ARGS__)` 里 `info` 再次被同名宏替换，展开成 `st::log::ST_LOG_INFO(...)`——报 `expected unqualified-id`。要加一层 `ST_LOG_DETAIL_*` 间接 | `include/st/core/log.hpp` 的宏段注释 |

## 场景 5：用脚本驱动控制通道 / 写 e2e

| 坑 | 一句话 | 出处 |
|---|---|---|
| **先 `hello` 携带 token** | 控制通道拒绝任何未带 token 的请求；漏了这一步第一条 `find` 就挂 | `tools/gbcode_e2e.py` 的 `client.ok("hello")` |
| **驱动控制通道：别自己写 TCP 客户端** | 现成的是 `tools/st_client_lib.py`（`load_control` + `call_with_token`，已处理握手/帧累积/分片）。手搓会重新踩 token、四字节长度前缀、`header += chunk`（写成 `header += header` 会卡在 recv）三件事 | `tools/st_client_lib.py` 头注释 |
| **`host:port` / 纯端口两种 target 不带 token** | 只能传**控制文件路径**（或省略 target）；带鉴权的实例上按 `host:port` 传必然在握手阶段被拒，而报错看着像“token 不对”、不像“寻址方式不对” | `packages/agents/src/agents/shuangtian/shuangtian_client.ts` 的 `resolve_target` |
| **智能体工具寻址与 e2e 脚本是两套入口** | 工具侧现在会从同端口的控制文件自动补齐 token、并扫描 `.shuangtian/*-control.json` 发现实例；写 e2e 脚本时这些**不会**自动发生 | 同上 |
| **Windows `subprocess` 默认 GBK** | 仓库输出是 UTF-8；不显式 `encoding="utf-8"` 会抛解码错，异常被吞后一律报 unknown（**差点把工具问题当成代码问题**） | 本文件 · 实测 2026-10-09 |
| **截图落盘白名单不递归** | `capture` 只允许写到 temp / 可执行文件目录 / **控制文件所在目录**（= `<会话>/.shuangtian/`，前缀比较、不下钻）。传 `<会话>/qa/x.png` 会被服务端拒；智能体工具会自动改落到 `.shuangtian/shots/` 并在输出里注明“已改落” | `src/control/server.cpp` 的 `default_capture_dirs` |
| **`count` 是“回了几个”不是“命中几个”** | `find` 的 `count` = 返回条数（受 `limit` 截断），`total` = 命中总数。只看 `count` 会把“命中 20+”读成“命中 20”（实测：小模型据此误解返回结构） | `DESIGN.md` §6.2 `find` 行 |
| **含点 id 直接写 `#id` 会被 CSS 拆分** | 选择器把 `.` 当类型分隔符、`:` 当状态分隔符，而业务 id 常含这些字符（`git-file-<path>` 等）；`find` 对 `#xxx` 形态有整串优先容错，但脚本 `ui.query`/`$()` 没有——含特殊字符的 id 用属性写法 `[id=...]` 最稳（实测 2026-10-15：`#git-file-alpha.txt` 拆成 `Id: git-file-alpha + Type: txt`，count 恒 0） | `DESIGN.md` §6.3 含点 id 警示段 |
| **“报成功”不等于文件在** | 自己写探针时，正则对中文尾注（如 `（区域 {…}`）会贪婪地吞进路径，于是“文件不存在”是探针的错、不是工具的错（已实测踩到）。判落盘用 `ls`/`find` 复核 | 实测 2026-10-13 |
| **验证 UI 读组件自报的值** | 不要信旁路探针（截图/像素统计）——两者口径不同 | `CONVENTIONS.md` §7.5 |
| **合成点击只发 `Click` 会盖掉“一次点击跑两遍”的缺陷**〔交互〕 | 真实后端一次点击是 `MouseDown → MouseUp → Click` 三事件；组件若把 `MouseDown` 与 `Click` 归在同一 `switch` 分支里，每次点击就**执行两遍**——互换型状态（Ctrl+多选进/出集合）净变化为零、上溯型动作（点 `..`）一次退两级。**只发单 `Click` 的用例永远绿**。判据：事件循环测试必须按真实序列派发 | `src/ui/components/file_dialog.cpp` 的 `on_event`（`MouseDown` 只吞不作）+ `tests/ui_file_dialog_test.cpp` 的 `file_dialog_real_click_sequence_toggles_multi_once` |
| **“多选开关常开”的应用一挂就死：确认必须按「集合是否为空」分流**〔交互〕 | 多选回调与单路径回调的分流条件写成“开关是否开着”，就会让集合为空的确认**静默什么也不做**（点「打开」没反应、双击文件也不开，界面无提示，宿主回调一次都没跑）。正确口径：集合非空才走`on_confirm_multiple`，否则回落到 `on_confirm` | `src/ui/components/file_dialog.cpp` 的 `confirm`；`tests/ui_file_dialog_test.cpp` 的 `file_dialog_multi_on_still_confirms_single_file` |
| **合成输入不一定触发交互态** | 下结论前先确认**前提状态成立**（悬浮/按下/焦点） | `CONVENTIONS.md` §7.6 |
| **真窗口实测用 `tools/st_win_input.py`** | 别自己拼 PowerShell（三条注入通道各有适用范围） | `CONVENTIONS.md` §7.7.1 |
| **先清掉自己留下的前台程序** | 否则被控应用的前台态判断会被上一个实例污染 | `CONVENTIONS.md` §7.7.3 |
| **`pgrep -f <pattern>` 会匹配到发起它的那条 shell** | 等待循环里写 `pgrep -f "x.py"` 时，`sh -c '… pgrep -f "x.py" …'` 的**命令行自身就含着这串** ⇒ 每次命中自己 ⇒ 条件恒真 ⇒ 等一个早已结束的东西，**而且看起来完全像在守规矩**。本仓实测两次：worker `ctx-units-1` 因此空转 **11:34:51→11:46:19（12 分钟）/ 159 条消息 / 106K ctx / 零实现**（7 次等待全被判「还在跑」，而当时真实验证进程为 0）；生生自己的 `pgrep -c -f 'python3.*reverse_verify'` 同样自匹配，改成 `'python3.*reverse_verify[.]py'` 后正确返回 0。**破字串**能自救的直接原因：命令行上是字面 `[.]`，而正则要的是 `.`。三条正确写法：① 有 pid 就 `while kill -0 <pid> 2>/dev/null; do sleep 1; done`；② `pgrep -x <进程名>`（不扫命令行）；③ 仍要 `-f` 时 `pgrep -f 'x[.]py' \| grep -vx -e $$ -e $PPID`（`grep -v $$` 是子串匹配，会滤错且排不掉父 shell）。等待循环还必须有上限，否则判据错一次就是无限期空转 | `packages/agents/src/agents/shengsheng/pgrep-lock.ts` 头注释（含两组实测数据）；`packages/agents/scripts/wait_probe.sh`（六项对照验收脚本：正向 exit 0，`--naive` 把破字串改回原样串必报红）；`shengsheng.md` §六「等待纪律」 |

## 场景 6：改构建系统 / 依赖 / 缓存

| 坑 | 一句话 | 出处 |
|---|---|---|
| **构建系统的三个静默失效点** | 改头文件不重编 / 标志与缓存键不一致 / 平台漏开关——**什么也不报，只是不重编** | `CONVENTIONS.md` §10.3 |
| **“框架单元用什么标志”与“工程用什么标志”是两套，漏传档位标志会静默胖 60%**〔体积〕 | `make_framework_flags` 的第 4 个实参（档位标志）被误写成 `{}` 后：框架代码退回 `-O0`、丢 `-ffunction-sections -fdata-sections`（`--gc-sections` 无粒度可裁）、且不再命中 PCH。三者**全部静默**（编译成、链接成、用例全绿），只有体积与帧率在变——实测 `xiangqi` release **6.30 → 10.09 MB（+60%）**。<br>**判据（两分钟）**：`st build <目标> --profile release --verbose` 看**框架单元**的编译命令行里有没有 `-O2` 与 `-ffunction-sections`；或 `objdump -h` 看框架 `.o` 的 `.text$` 段数量（正常：几十个逐函数段；缺陷态：**1 个**大 `.text`）。<br>**防复发**：`make_framework_flags` 收到空档位标志会 `ST_LOG_ERROR`；回归 `tests/pkg_framework_profile_flags_test.cpp` | 本文后续「体积异常」条；`docs/BACKLOG.md` P2 |
| **“产物变大了”先分三个正交量，不要直接读总大小**〔体积〕 | 总量是三个独立量之和，各自修法完全不同：① **优化/分段标志**（档位丢失 → `-O0` 且不能 GC，最大且最隐蔽）；② **内嵌资源**（`.rdata` 里的 `b.embed` 数据，按 `-Map` 归因）；③ **链接期失效**（`--gc-sections`/按需归档没生效）。（*`.text` / `.rdata` 的段级拆分：`objdump -h`；**逐文件归因：`-Wl,-Map=` 的输入段尺寸**——别用 PE 符号表的符号间距，COMDAT 折叠后会读出荒谬值*） | 实测 2026-11-21（本次膨胀 3.79 MB 的归因） |
| **“未用即零负担”的三个层次，缺一层就压不下去**〔体积〕 | 按代价从大到小：① **优化/分段标志**（档位丢失 → 整工程 `-O0` 且不能 GC）；② **框架层的无条件引用**（`app.cpp` 无条件调 `create_win32_webview` ⇒ 每个 GUI 应用背 191 KB 的 `Loader.dll`）；③ **内嵌数据**（`b.embed`；改名/重启后旧生成物会双份）。<br>判据（本次实测有效）：`objdump -h` 看段，`-Wl,-Map=` 归因到文件，`nm -C <框架>.o` 看**是否还引用**那个能力符号（`create_win32_webview`）。<br>⚠ 改完要看**两个方向**：该裁的没了，**该留的还在**（gallery 必须留着 Loader）| 本轮（2026-11-21）整套：归档 107.96 → 85.53 MB |
| **能力裁剪宏必须进“框架单元”的命令行，不是 `effective.defines`**〔体积〕 | 被裁的代码通常在**框架**里（`app.cpp` 的那个调用），应用侧根本没有引用可“按需不拉”。而 `effective.defines` 只作用于**非框架单元**。放错地方的症状是“构建成功、体积一动不动、无任何报错”——本次实测撞了一次。<br>正解：走 `make_framework_flags` 的 `capability_defines` 形参；**宏自动进缓存键**（否则不同目标会串味）。代价：框架对象不再全工程共享缓存（能力裁剪固有的取舍） | `src/pkg/build.cpp` 的 `build()`；`DESIGN.md` §7.5.2 的 `ST_NO_WEBVIEW` |
| **按词边界判“用了没用”，右边界漏掉就反向误判**〔体积〕 | 决定“要不要裁”的判据是“源码里有没有 `WebView`”。**只写左边界**（`WebViewPort` 会命中）会让每个应用白背 191 KB；两端都写才能把 `WebViewPortAdapter` 排除、把 `new WebView` 放行。<br>⚠ 判错方向不对称：误判“要用”只多 191 KB；误判“不用”会让真用浏览器的应用**功能没了**。所以：只扫目标源、任何读不到/解析失败一律**当作要用**、测试二进制**一律不裁**。<br>回归：`tests/pkg_capability_pruning_test.cpp`（逆向验证：去掉右边界后 3 个用例必红） | 实测 2026-11-21；`include/st/pkg/build.hpp` 的 `mentions_identifier` |
| **清单里写 `-O` 等于没写（档位标志在后面）** | `build_language_flags` 的顺序是「清单 `flags` → 档位 → 工具链收敛」，而 GCC 取**最后**出现的 `-O`。往 `st.pkg` 的 `flags` 加 `-Os`，会被档位的 `-O2` 覆盖——实测产物体积**逐字节相同**（5,575,682 字节），且无任何提示。改档位只能改 `profile_flags()` | `src/pkg/build.cpp` 的 `build_language_flags`；实测 2026-10-17 |
| **`--extra-flags` 传了等于没传** | `BuildOptions::extra_flags` 存在且会进编译标志，但 `tools/stpm/main.cpp` **从未把命令行参数接到它上面**。危害不是“少个开关”，而是**实验档位时会把结论测反**：以为在测 `-Os`、实际在测 `-O2`，而两者体积差 2 MB。判据：`--verbose` 看编译命令行里的 `-O` 到底是哪一个 | `docs/BACKLOG.md` 的 P1 条；实测 2026-10-17 |
| **优化档不等于变小** | `-O2` 产物体积**反而比 `-O1` 大 21%**（`.text` 从 3.3 → 4.3 MB，内联展开所致）；真要小用 `-Os`（`.text` → 2.28 MB，体积 −38%）。报体积时必同时给档位，否则“减小了”可能只是换了个优化档 | 实测 2026-10-17（`st.exe` 三档对照） |
| **C++23 设施的“能编 ≠ 能链接 ≠ 能工作”（实测，含一次错判）** | 四个层次判据各不同：① **宏在**（`__cpp_lib_*`）；② **头存在**（`__has_include`）；③ **能链接**——注意还要分**“不报错”与“默认就链上”**；④ **能工作**。逐设施实测：<br>• **`std::print`**：编译过、默认链接**挂**（`undefined reference to std::__open_terminal/_write_to_terminal`），但**加 `-lstdc++exp` 完全可用**（中文/emoji/管道全对）。**我当时把“符号在另一个库里”错判成了“平台没实现”——一条 `nm -A libstdc++exp.a \| grep __open_terminal` 就能避免**；<br>• **`std::stacktrace`**：同样在 `libstdc++exp` 里，链得上、`current()` 也回帧，但 **5 帧全同名**（`register_frame_ctor`）——符号化没工作。**同一个库里一个能用一个不能用，不能整库推广“加了就行”**；<br>• **`<move_only_function>`**：宏在但**没有独立头**（在 `<functional>` 里）⇒ `fatal error: No such file`；<br>• **`<generator>`**：GCC 有、clang 目标下宏不存在。<br>**遇 `undefined reference` 的纪律**：先 `nm -A <候选库>.a \| grep <符号>` 确认“是没实现还是没链接”，**再**下结论 | `include/st/core/cxx.hpp` 的探针函数；`tools/stacktrace_probe.cpp`；`docs/BACKLOG.md` 待做段的 P1/P2 |
| **`libstdc++exp` 不是“废弃/玩具”库** | 它是 GCC 给“**尚未进入稳定 ABI 承诺**的设施”单开的库：23 个目标文件（`print.o`、`stacktrace.o` + 15 个 `std_stacktrace-*.o`、`text_encoding.o`、`contract26.o` 与 `<filesystem>` 旧残留），991 KB。**这些设施的实现只在它里面，主库里没有副本**——所以面对 `std::print`/`<stacktrace>` 的未定义符号时，先想到它，而不是“平台不支持” | `ar t libstdc++exp.a`；`docs/BACKLOG.md` 的 P2 条 |
| **两个构建不能并行** | 后者会以 `io: rename ... Resource device`（Linux 上更常见 `No such file or directory`）失败——`.o.tmp` 是**固定名不含 PID**，两进程抢同一个 | `CONVENTIONS.md` §9.0③ |
| **并行构建的读数污染往往是静默的（不报错）** | 只记“rename 会失败”不够：四层里只有 ① 会报错，**其余三层一声不响**——② 同一 `build/<档>/obj` 里两个进程各写各的 `.o`，最终目录**混代**（实测 6 个同名单元归属 1/5 分裂，链接照常成功）；③ PCH/链接产物直接 `-o` 覆写不过 `.tmp`；④ 共享缓存 `unit.o` 是 `copy_file` 覆写而非原子 rename，读侧能拿到**半截对象**（实测 30% 读截断）且**跨构建存活**⇒“改回去了仍然红”。判据：`objdump -h ~/.shuangtian/cache/objects/<key>/unit.o` 读不出就是坏条目；**清 `build/` 修不好它**（不同根） | `CONVENTIONS.md` §9.0④；`docs/BUILD_ISOLATION_PLAN.md` §0 |
| **判据落在产物存在性上** | 不要用退出码/日志当代理信号（实测：PCH 创建"报成功"其实静默空转） | `DESIGN.md` §8.2 第 49 条 |
| **造高负载不能用真并发 `st build`** | 它是链路 ④（写坏**全机共享**对象缓存）最容易的触发方式：实测在主树启 10 个并发 `st build --force`（load 峰 55）→ 缓存里 **13 个 `unit.o` 变 0 字节**、主树 47 个 `.tmp` 碎屑，随后**别人**的构建报 `undefined reference`（从缓存“恢复”出空对象）。受害者不是造负载的人，而是之后**每一个** worker。要负载用纯 CPU 空转（`yes > /dev/null` × N），要编译压力就开在工作树里 | `CONVENTIONS.md` §9.0④ 判据 5；`docs/BUILD_ISOLATION_PLAN.md` |
| **自举单元集必须从清单推导，不能按目录写死** | bootstrap 写死了 `src/core src/ext src/pkg`，与 `st.pkg` 脱节——新增 `src/ext/video.cpp` 引 `codec/raster` 后，报的是链接期一串 `undefined reference to st::...`（**报错指向源码，真因是"该编的单元没编"**）。现在按清单推：`sources − targets.st.exclude_sources + targets.st.sources` | `bootstrap.sh` / `bootstrap.ps1` 的相邻注释 |
| **语言标准也必须从清单派生（三处硬编码）** | 升 C++23 时发现：`st.pkg` 与 `DESIGN.md` 早写着 `cxx_standard`，**而 `src/pkg/` 里没有一行解析它**——真正生效的是 `build.cpp` 里三处硬编码 `-std=c++20`（框架标志、工程标志）加两个自举脚本。表现：改清单无任何效果，且“st build 用新标准、自举出的 st 用旧标准”两边都能编过。现在清单是唯一真源，另加了 `st/core/cxx.hpp` 的 `#error` 守卫（探针/IDE/手编绕过构建驱动时能立刻停住，而不是以“标准库内部错”的形式报错） | `src/pkg/build.cpp` 的 `make_framework_flags` / `build_language_flags`；`include/st/core/cxx.hpp` |
| **排除模式 `src/ui/*` 不跨子目录** | `*` 不跨 `/`（与 `fs::match_glob` 同口径），要跨得写 `src/ui/**`。写错的症状是**排除静默不生效**（只警告"未命中"），于是 `EXCLUDE` 形同虚设 | `src/core/fs.cpp` `match_segments` |
| **工具链只该编它真需要的单元** | `st` 一行渲染都不跑，却被 `core/platform_crash.cpp → ui/state_trace.hpp`（死 include）与 `shell → ui/window_control.hpp` 两条**头文件级**反向依赖拖进整条渲染链。前者已删 + lint **L16** 机械拦截（core 文件 include `st/ui/` 头即违规）；后者见 `BACKLOG.md` P1 | `include/st/ui/window_control.hpp` 注释 |
| **幂等判据用 mtime 或「产物存在即跳过」都是错判据** | 实测两处：① mtime 比——`--strip-debug` 会刷新产物 mtime ⇒ 幂等判据恒假、每次白跑；② `.debug` 存在即跳过——重链后**新产物的调试信息永久丢失**。正解：探真实内容（`objdump -h` 查 `.debug_info` 是否还在），探不到时按需要重跑处理（安全方向） | `BACKLOG.md` 整改轮（2026-10-14）「本轮由自己的用例抓出的两处判据错」 |
| **自举把"应用向"单元也编进来会撞构建期生成头** | `src/ui/script_host.cpp` / `declarative_host.cpp` include **构建期生成**的 `battery/embed.hpp`（由 `st build` 产出）——自举阶段它还不存在，编它们必然 `fatal error`。这两条又正好是"工具不需要的应用层" | `src/pkg/embed.cpp` 的 `generate_embeds` |
| **`%lld` 与 `int64_t` 在 LP64 上不是同一类型** | Linux/macOS `int64_t` 是 `long`、Windows 是 `long long`。`sscanf("%lld", &int64_var)` 只在 Windows 合法，Linux 上 `-Wformat` + `-Werror` = **构建失败**（实测：WSL 跑 bootstrap 时刷屏）。用 `long long` 承接后显式转换 | `src/ext/video.cpp` 的 `parse_probe_output` 注释 |

## 场景 7：写声明式界面（`dsl`）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **三件必知** | `mount` 是单根替换 / `pump_async()` 必须先于 `dirty()` 判断 / 构建期存的元素指针不可跨帧用 | `declarative.md` §5.5 |
| **回调不能捕获构建函数的局部变量**〔生命周期〕 | 建页函数返回后页面仍会响应点击，而 `on_click` 里常见要读“当前选中项 / 同组其他按钮指针 / 卡片清单”——这些一旦是本函数的局部变量，**按引用捕获就是悬垂引用**。实测（gallery 组件浏览器）：`[&active_section, &section_buttons]` → debug 档点分类钮直接 `0xC0000005`（栈落在 `Button::set_variant`，因为读到的 `Button*` 是回收过的内存），**而 dev 档只表现为“点了没反应”**——后者更难归因，看起来像回调没接上。修法：状态放 `shared_ptr` 并由 lambda **按值**捕获（共享所有权），或存进页面宿主/`State`。**判据：回调里出现的每个 `&` 都要能说出“它比这个回调活得久”** | `apps/gallery/pages.cpp` 的 `build_components`；`tools/st_editor_smoke.py` 的 `smoke_gallery`（连切五轮分类：单次点击可能只踩到“回收后还没被覆盖”的旧内存而看起来正常） |
| **每帧无条件 `set_*` 会抹掉控制通道设的值** | 只在"值真变了"时写；持久配置只在首次装上时设一次 | `apps/gbcode/main.cpp` 的 `editor_configured_` 注释 |
| **`add_trailing_button` 在 configure 里会每帧追加一个** | 可变追加型接口（push 进组件状态）碰上按 key 复用的声明式重组 = 状态堆和（实测：md 预览钮越点越多）。**声明式里必须用 `begin/sync/finish_trailing_sync`**（目标态对齐，框架已内化该惯例） | `DESIGN.md` §4.2.17b/§4.2.17d；`include/st/ui/components/tabs.hpp` 尾部区说明 |
| **滚轮步长从主题取，别自己写常量** | 各组件自定步长会漏乘（实测：MarkdownView 一格 1px，滚一屏百格）。`Metrics::wheel_step`（48px/格）是唯一口径；按行滚的组件（终端/合并视图）除外 | `include/st/ui/theme.hpp` 的 `wheel_step`；`DESIGN.md` §4.2.17d |
| **同位类型切换会静默丢元素级状态** | 位置对齐遇类型不符 = 销毁旧元素新建（换页合法），但文本/滚动/展开态全丢，且应用侧「已装载」类判据不会自动失效（实测：md 预览切回源码空白）。看 `ReconcileStats::type_switches` + 日志定位；状态判据要绑定实例而非 key | `DESIGN.md` §4.2.17c/§4.2.17d |
| **`apply_theme` 每次布局都跑** | 在 configure 里写 `style().background` 会**被主题覆盖**（实测：色块看着像没画） | `apps/louyue/canvas_view.hpp` 的 `Swatch` 注释 |
| **自绘组件不必与 `Element` 成员同名** | `hit_test`（返回 `bool`）已被基类占用；自己的命中判定要另起名字（`grab_at`） | `apps/caiyun/views.hpp` 注释 |
| **一个条件分支里声明多个视图 = 切走即销毁** | 切换会丢掉滚动位置/输入内容/展开态。要「切回来还是原样」就用**常驻声明 + `set_visible(false)`**（框架在绘制/命中/布局三处都跳过不可见元素），并配“首次访问才声明”避免启动首帧白建全部 | `apps/gbcode/main.cpp` 的 `build_sidebar` 注释 + `tools/gbcode_sidebar_keepalive_e2e.py` |
| **`RenderContext` 持 `const Theme&`——别绑临时对象** | `RenderContext{Theme::light(), …}` 绑的是**临时对象**，语句/函数结束后引用悬垂；读到的是被复用的栈内存（实测：接上 `Metrics::wheel_step` 后读到 **0**，滚动一次性跳到底）。主题必须比 context 活得长（`static` 或外层变量） | `include/st/ui/element.hpp` 的 `RenderContext`；`tests/ui_scroll_test.cpp` 的 `make_tall_scroll` |
| **切页后“树是新页、屏上还是旧页”——先怀疑没人给腾出的像素登记 damage**〔重绘〕 | 移除整棵子树时，**没有任何存活元素**为腾空的区域负责：`mark_layout_dirty` 刻意不报 damage（它对“位置变了”成立，对“这里曾经有东西、现在没了”不成立），于是旧像素原封不动留在后备缓冲里。致命之处是**属性面与 `tree` 全对**——只有像素错了。判据：`damage_removed_subtree_is_repainted` 式的“局部帧与全量帧逐像素一致”。纪律：**不要用“给容器铺不透明底色/切页时 `mark_dirty_all`”绕过去**——那只是把缺陷推给“必须有东西盖着”，换个透明底的页就重现（已修：`remove_child`/`clear_children` 在摘除前先 `record_damage_rect(子树原 bounds)`） | `src/ui/element.cpp` 的 `remove_child` / `clear_children`；`tests/ui_damage_test.cpp` 的 `damage_removed_subtree_is_repainted` / `damage_cleared_children_are_repainted` |
| **量宽与折行必须同口径** | `measure_width(整串)` 含字距调整/连字，**比逐码点累加小**；用它定列宽而用逐字累加判溢出，临界处差一两个字符（实测 `batterycenter/embed` → `embe\|d`）。另：`wrap` 把**空格也计入 `pen`**，按词扫描会丢掉它——保底宽要留余量 | `src/text/text.cpp` 的 `TextRenderer::wrap`；`markdown_view.cpp` 的 `word_floor_of` |
| **图标描边要传 `0.0f`（随盒缩放）** | `Icon::draw` 的 `stroke_width` 默认 **2.0f 固定像素**；小盒（≤15px）里比声明值粗一大截、笔画糊成一团（实测 Tabs 尾部钮“图标太丑”）。`IconView`/`Button` 都传 `0.0f` = 按 `stroke/24 × 盒径` 缩放 | `include/st/ui/icon.hpp` 的 `draw`；`src/ui/components/tabs.cpp` 尾部钮 |
| **视图“常驻”后，渲染期里那些只在“切过去那一帧”跑的代码会变成每帧跑** | 典型是渲染期同步起子进程（`process::run`）——它会踩坏声明式树。改为在构建函数里**置一个待办标记**、帧首泵消费 | `apps/gbcode/main.cpp` 的 `git_probe_wanted_` 注释 |
| **容器 measure 给子元素的约束必须与 arrange 几何一致** | `arrange` 只给 rect、**不重 measure**；measure 阶段给错就永远错。实测：`SplitView` 在有界约束下仍用 unbounded 去测子面板 → 内容型组件（MarkdownView/CodeEditor）落回自己的兑底常量，表现为「面板拉伸/拖分割条时文字不重排」。写自定义容器时：按最终几何给**有限**约束 | `src/ui/components/split_view.cpp` 的 `measure`；`DESIGN.md` §4.2.17f |
| **调试布局“宽变了但内容不变”时先分开看两个量** | 控件宽（`bounds`）与**排版用的内容宽**是两回事。`MarkdownView` 有只读 `layout_width` 专供此用——实测就是靠它发现“排版宽恒为 608”（= 兑底常量），一步定位到是约束没传下来 | `DESIGN.md` §4.2.17f；`markdown_view.cpp` 的 `layout_width` 属性 |
| **行/列容器的 `max_width` 是 `kUnbounded`，真可用宽在 `available_width`** | “铺满父级”的容器/内容型组件直接取 `max_width` 当尺寸，就会在 Row 里拿到 1e9→落回兑底常量（或按偏大的值分栏），而 `arrange` 给的是真实 rect——**排版宽 ≠ 控件宽**。用 `fill_width/fill_height`；内容型组件另在 `arrange` 里用真实矩形重排一次（`ScrollView` 内已内化此惯例） | `include/st/ui/element.hpp` 的 `fill_width`；`ScrollView::arrange` / `MarkdownView::arrange` |
| **这类重排不能加“几何变了才做”的早退** | measure 阶段的粗口径宽**每帧**都会把子组件重排一次；只在 rect 变化时补救⇒第二帧起不再修正，最终停在错误宽度（实测：加了早退后 `layout_width` 仍为按 1280 算的 985.6，而控件宽是 982.4） | `src/ui/components/split_view.cpp` 的 `arrange` 注释 |
| **`Divider` 放进行里会量出 1e9 宽，把后半行控件推到屏幕外**〔布局〕 | 行给子元素的**交叉轴上界是 `kUnbounded`（1e9）**，而旧 `Divider::measure` 无条件取 `constraints.max_width` ⇒ 一条水平线进工具行就量出 1e9，父行把整行撑爆：线后面每个兄弟的 `x` 变成 1e9、2e9……（每过一个分隔线翻一倍），而 `get bounds` 对线上的值“看着就是这个数”，没人会往 1e9 上想。**判据用兄弟位置而不是只看分隔线自己的尺寸**（缺陷的真实后果是“后面的东西跑掉”）。正确语义：**铺满“有上界”的那个方向**（列里的水平线→横向铺满；行里的水平线→横向只占线厚、纵向被 `align_items: Stretch` 拉到整行高，视觉上就是一道竖向分隔）。也不能用 `fill_width`（它在无界时退到 `available_*`，那正是行主轴空间全部，同样抢爆） | `src/ui/components/basic.cpp` 的 `Divider::measure`；`tests/ui_structure_components_test.cpp` 的 `divider_in_row_*` / `vertical_divider_in_row_*` |
| **逆向验证时“回退半边修复”＝假绿** | 修复分在两层（measure 取宽 + arrange 重排）时，只回退一层，另一层照样把测试养绿。回退要**完整回到缺陷状态**，且回退文本要能编译过（保留 `(void)var;`） | `CONVENTIONS.md` §7.3；本行实测（`SplitView` 那条测试回退一层仍绿） |
| **做文本选择：先扁平化，且命中/绘制必须同一基准** | ① 选择状态用 `{行, 字节偏移}`，行内备一份**扁平文本 + 每码点前缀宽**——在分片（Span/单元格）上各自算偏移会静默错位；② 命中侧鼠标 x 相对**控件左缘**，而行内 `text_x` 是**内容坐标**（还要加 `padding.left`）——两边不一致会让高亮多/少一个 `padding.left`（表现为行首多一段空白） | `DESIGN.md` §4.2.17g；`markdown_view.cpp` 的 `caret_at` / `paint_selection` |
| **写字号用 `text_size`，不要用 `font_size`**（XML / 声明式均如此） | `font_size` 直接写 `Style::font_size`，而 `Text::apply_theme` 每次主题回放都用 `metrics().font_base` 重写它——于是“写了 28、上屏是 15”，而 `get font_size` 在**建树后立即**读还是 28（早读一次就得到假绿）。`text_size`（或样式串 `size 28`）→`set_text_size` 记成**显式覆盖**，主题回放末尾重新落位。量法：`tools/xml_font_size_probe.cpp`（三通道对照，只有 `text_size` 存活） | `include/st/ui/element.hpp` 的 `set_text_size`/`apply_text_overrides`；`tools/xml_font_size_probe.cpp` |
| **`margin` 是“向内缩”不是 CSS 外距** | `arrange` 里是 `target.inset(child_style.margin)`——从子元素自己的盒**四边向内缩**，于是内容被挤窄、纵向上被裁掉半截（实测：标题下半被切掉），而期望的兄弟间隔根本没有。要块间空隙用**父容器的 `gap`**，要左右缩进用 `padding_x`。根因与待办：`docs/BACKLOG.md` P1 | `src/ui/element.cpp` 的 `arrange`（两处）；实测于 HTML→XML 生成器 |
| **`Row`/`Column` 都是 `Panel`——判“行还是列”读 `direction`** | 按类型名数 `Row` 永远是 0（测试自己写错过一次）。`direction`/`align_items`/`align_self`/`justify` 曾在 `property_names()` 里声明可写但**读不回来**（`get` 返 `nullopt`）——已补齐读回口 | `src/ui/element.cpp` 的 `get_property`；`tests/html_to_ui_xml_test.cpp` |
| **选区高亮的垂直范围取字形墨迹，不取行高** | 行高含 `line_gap` 与字体留白，拿它当高亮高度会让高亮比文字高出一截。**正解已收敛到框架原语**：`st::ui::layout_line(...)` 的 `glyph_top`/`glyph_height`（或 `TextSelectionModel::bands()`，它内部走同一个量）。别再用 `ascent..descent` 手算——见下一行的实代价 | `include/st/ui/line_layout.hpp`；`include/st/ui/text_selection.hpp` |
| **`ink_top/ink_height` 是“行带”，不是“墨迹带”** | 这两个名字极易误用：它们是**整个行盒**（供行背景/缩进参考线，故意撑满以免行间留缝），行距 1.6 倍时比字形高出近一整行。拿它画**选中高亮/光标**就会“高亮跑到字上方”。选区/光标一律用 `glyph_top`/`glyph_height` | `line_layout.hpp` 的 `LineGeometry` 字段注释（含两报的实测数据） |
| **同一件事存在多条实现 ⇒ 必然漂移（文本选区的实代价）** | `CodeEditor`/`MarkdownView`/`Terminal`/`Input`/`Text` 各写一套拖选+双击选词+`Ctrl+A`+高亮几何，而框架里渲染文字的组件有二十多个。`MarkdownView` 那套**连错两轮**（先用行高、后差一个 `padding.top`），而正确几何在 `line_layout.hpp` 里早有。**新加文本组件一律接 `TextSelectionModel`，不要另写一套** | `include/st/ui/text_selection.hpp`（行为层）；`DESIGN.md` §4.2.17i |
| **要复用的纯函数别放在 `src/**/*_internal.hpp`** | 那类头只在 `src` 内部可见，应用/子 Agent 拿不到，只能**各抄一份**（“同一件事多条实现”的入口）。判据：**会被两个以上模块用到**的功能就该进 `include/st/` | 实测：选区纯函数原在 `components_internal.hpp`，已提升到 `include/st/ui/text_selection.hpp` |*——像素量化：文字 y≈114~133、高亮 y≈136~144） | `DESIGN.md` §4.2.17g；`terminal.cpp` / `basic.cpp` 的选区绘制 |
| **`property_names()` 是“可读写”，只读属性要另开一份表** | `selection` 这类天然只读：混进 `property_names()` 会让「声明的名字必须可写」这条通用护欄必然失败（实测：`ui_actions_set_changes_all_declared_string_properties` 变红）；不入表又会让 `get` 读不到（快照只遍历 `property_names()`）。用 `Element::readonly_property_names()`（默认空）：快照遍历两张，`set` 只认可写表 | `include/st/ui/element.hpp` 的 `readonly_property_names`；`src/ui/actions.cpp` 的 `element_snapshot` |
| **测试桩必须复现被测段的真实行为** | 桩 `FixedAdvanceTextPort::wrap` 只按宽度硬切、**不识别 `\n`**，而真实 `TextRenderer::wrap` 把 `\n` 当硬换行——于是 `Text::set_multiline` 的多行用例里“显示行”只有 1 行，**跟行选择永远为空也判不出错**（实测踩到，白查了一轮） | `CONVENTIONS.md` §7.2；`tests/support/text_port_fixtures.hpp` |
| **同级分支声明子元素会按位置回收** | 切分支时，新分支里没显式设的属性（icon/width）会**沿用旧分支的值**（实测：远程页的按钮带着日志页刷新钮的 `icon=refresh`）。给每个分支包一层**带 key 的容器** | `DESIGN.md` §4.2.13 |
| **`Input` 在列里 `grow` 会吃掉剩余高度** | 提交框被拉成三行高的大框、旁边的计数被压成“已…”。输入框要包在**行**里再 `grow` | `DESIGN.md` §4.2.13 |
| **列表行用 `Button` 要显式左对齐** | 默认居中会让几十行左缘参差不齐（看着像一堆独立按钮），而列表是拿来“扫”左缘的 → `Button::Align::Start` | `include/st/ui/components/basic.hpp` 的 `Align` 注释 |
| **焦点环只在键盘导航时出现** | 鼠标按下也会给焦点，若只看 `focused_` 就画环，点一下按钮就留一圈边框。判据是**全局**状态（“上一次输入是键盘还是鼠标”）→ 放在宿主（`HostFocus::focus_ring_visible`），组件画环前问它；默认真（程序化聚焦仍画，同 CSS `:focus-visible`） | `DESIGN.md` §4.2.17 |
| **`MouseDown` 命中不到时不要清 `pressed_`** | 清了会让后续 `MouseMove` 失去拖拽归属（滑块/滚动条拖不动）。同一支里也不要漏 `target->set_pressed(true)`——组件的“按住拖动中”靠它判 | `src/ui/ui_root.cpp` 的 `MouseDown` 分支注释 |
| **计时类行为别在事件回调里拿时间戳** | 事件分发期读到的是**上一帧帧首**的 `time_seconds`；拿它当基准会算出“从上一个帧首到现在”这个巨大 delta，延时被整帧跳过（实测 816ms，气泡 2ms 就弹）。修法：在**帧**里立基准 | `DESIGN.md` §4.2.18 的两个计时陷阱 |
| **`hide_*()` 的早期返回会吞掉状态重置** | “本来就没显示就早返回”是合理优化，但调用方若依赖它顺带重置的字段（时间基准），就会静默失效——重置与早返回要分开写 | `src/ui/ui_root.cpp` 的 `set_hint_target` |
| **扫标签时 `>` 要先跳引号** | `<A label="a > b"/>` 里的 `>` 不是标签结束。直接 `find('>')` 会把标签截成 `<A label="a >`，属性值变成 `a >`、后续全乱（本仓 `st/xml` 第一版就错在这里） | `src/xml/xml.cpp` 的 `find_tag_end` |
| **容错解析器也要留诊断** | 自动收口未闭合标签是好事，但**默默**收口会让“少写一个 `</Row>`”永远看不到（树形看着正常，只是内容跑到了另一层）。容错 + 报行号，两者不矛盾 | `DESIGN.md` §4.2.19 |
| **`on(sel, 未知事件名, fn)` 会静默永不触发** | 绑定时不校验事件名，现象是“点了没反应”，而根因要一路查到事件表。**现在注册时直接报错**（可用名：click/dblclick/mousedown/…） | `src/ui/script_host.cpp` 的 `is_known_event` |
| **重建式渲染下事件会重复绑定** | `clear()` + 重建行时，新元素用**同一个 id**，而旧绑定还在宿主里——一次点击调两次处理器（`toggle` 两次 = 改回原值，看起来“没反应”）。句柄 `.on()` 现已内置“同 id 同事件先解旧” | `src/ui/script_api.js` 的 `boundKeys` |
| **`id` 不在属性面里** | `id`/`key` 是元素元数据（不在 `property_names()`），而 `apply_properties` 只认声明的名字——传给 `ui.build` 的 `id` 被静默忽略，然后被自动 id 覆盖（`auto-Panel`）。现在框架级可写（`id`/`key`） | `src/ui/actions.cpp` 的 `apply_properties` |
| **`WindowFrame::content()` 必须 grow** | 它是窗框（列布局）的第二个孩子，不 grow 就只占“内容高”——窗口底下一大片空白，而调用方看自己的子树是满的，极难定位 | `src/ui/components/window_frame.cpp` |
| **建树后立刻按 id 查会落空（快照是上一帧的）** | `handle.append` 返回 `$(新 id)`时，快照还没包含新元素 → 拿到“空句柄”（`exists:false`），调用方报 `not a function`。直接用桥返回的信息造句柄，不查快照 | `src/ui/script_api.js` 的 `handle.append` |
| **隐藏分支的“结构”必须与显示分支一致** | 显示时直接声明子元素、隐藏时又包一层带别的 key 的容器 = 结构随状态变 ⇒ 子树被销毁重建（终端一重建就丢会话）。两个面板都直接声明、用 `set_visible(false)` | `DESIGN.md` §4.2.15 |
| **自绘组件报尺寸前要防抖、退化尺寸不报** | 面板收起那一帧可用高度归零，若被 `max(N, …)` 夹一下真报给 PTY，屏幕就被截（实测 14 行 → 11 行）。退化尺寸跳过；**防抖的“确认”必须放在每帧都跑的地方**（`paint_content`），放 `arrange` 里会因布局不脏而永远不确认 | `DESIGN.md` §4.2.16 |
| **“点活动栏 = 打开”是错的** | 面板默认就是开的，点一下是**收起**。判断可见性要看状态（`#bottom-split` 的 `second_hidden`），否则探针会自己制造“功能坏了”的假象 | `tools/gbcode_terminal_scroll_e2e.py` 文件头 |
| **每帧调的“配置面”接口一律不能碰内容**〔组件 API 设计〕 | 声明式宿主每帧都把当前状态“设一遍”（`set_read_only` / `set_both_sides_editable` / `set_show_line_numbers`…），而内容快照是**上一轮重算**的结果，区间内用户刚敲的字比它新一步。配置接口顺手推文本 = 每帧回滚一次 —— 现象是“**在行尾每输一个字，光标退回一格**”（实测：编辑器 `abc1`/光标 4 → 快照 `abc` 覆盖后夹到 3）。拆成两个面：`apply_editor_config`（只改配置）与 `push_to_editors`（重建才调） | `DESIGN.md` §4.2.11.5.1；`diff_view.cpp` 的 `apply_editor_config`；逆向验证：`diff_view_config_calls_do_not_roll_back_editor_text` |
| **重绘型装饰必须“每条只画一次”**〔自绘〕 | 在逐字符/逐项循环里画一根 1px 线、且把 `0..level` 整批重画，同一条线会被画 N 次：它落在 `x - 0.5` 上，左右各占半像素，重画两次就把边缘覆盖率从 50% 叠到 75%——现象是**线深一档、边缘发散变粗**，而“线存在”类断言仍然全绿（位置对、只是太黑）。记住一个 `drawn` 游标（已画到第几级），每次只补新的。 | 实测 2026-11-06（用户报“对齐线是不是重复生成重叠加粗了”）：8 空格缩进的行里列 0 的线被画 8 次，列 0 从 `641` 叠到 `264`（sum RGB，越小越黑） |
| **不能靠“与上一帧做差”验证这类缺陷** | 叠加是**两版都画了线**（只是深不一），做差仍会得到“有线”的结论。判据要取**绝对值**：同一条线在两行上的像素色必须相等（不相等就是叠了） | 同上的回退验证：回退后 `row0=641 / row1=264`，修复后两边都是 `641` |
| **`bounds().x` 不是正文原点** | 自绘文本类组件的 `bounds_.x` 是**控件左缘**，行号槽就在右边；拿它当“列 0”取样会落在行号槽里（那里永远是底色）。正文原点走 `caret_offset_x(context)`（绘制/命中同源）。 | `tests/ui_code_editor_test.cpp` 的 `..._does_not_stack_with_indent_depth`（写这条时先踩了一次：两行都读到 733 = 行号槽底色） |
| **“编辑 → 重算”不要只靠下一次重组**〔数据回流〕 | 回调只通知宿主、靠 `State` 触发重组才落地，中间会有一帧“派生量没跟着变”（差异/高亮/统计都会）。正确做法是回调里**先就地闭环**（组件自己的 `commit_side_edit`），再通知宿主。因为两者顺序不能反：先通知的话宿主可能在同一帧又读一次旧值 | `diff_view.cpp` 的 `apply_editor_config`；DESIGN §4.2.11.5.1 |
| **`arrange` 里不要无条件推内容**〔布局期副作用〕 | `arrange` 每帧都跑（只要布局脏/重排），在里面 `push`/`set_text` 等于把布局帧当成内容帧——同第 252 行的回滚效果。只在**刚造出子元素时**推一次（`left_created \|\| right_created`） | `diff_view.cpp` 的 `arrange` |
| **给 `RenderContext` 加字段只能追加在末尾**〔结构体初始化〕 | 它是**聚合体**：全仓大量调用点写 `RenderContext{theme, port, time, &count}`。把新字段插在中间会**静默**改变既有初始化的字段对应关系——实测把 `bool reduced_motion` 插在 `painted_elements` 前，`nullptr` 被解作 `bool`，报 `converting to bool from nullptr_t`（且只在三个测试单元里露出来，主库照常编过） | `element.hpp` 的 `RenderContext`；本轮实测 |
| **动画值不要写回 `style_`**〔动画〕 | 写入真样式后，主题切换/控制通道读回/`apply_appearance` 全看到假值，而“结束复位”漏一处就永久错位。正解：`paint_style()` 无动画时返回 `style_`（零开销）、有时返回快照。另：**动画/过渡触发的样式变化必须 `mark_dirty()`**——否则 `paint_frame` 的“空帧闸门”（损坏区空+无续帧）会让这一帧根本不进 `paint`，过渡永远开不了头（测试里直接摸 `style()` 时踩到） | `src/ui/element.cpp` 的 `paint_style` / `advance_animation` |
| **`draw_canvas` 的 `opacity` 只能乘一次**〔两条腿一致性〕 | 软体侧曾“先 `scale_premul(blended, opacity)`、再把缩放后的 α 当 coverage 传”（后者内部再乘一次），于是 `0.5` 实际得 `0.25`：实测不透明黑贴白底 **191** 而非 127，而 GPU 腿只乘一次——**两条腿本来就不一致**。三维特性矩阵拦不住它（那是图像合成路径） | `src/raster/canvas.cpp` 的 `draw_canvas`；本轮实测 |
| **一排定宽子项在窄容器里会溢出，而溢出部分仍然“可见但不能点”**〔命中区 vs 裁剪〕 | 容器会裁掉溢出的内容，但**命中测试是按未裁的框算的**。实测：gbcode git 左栏 226px 装 4 个标签（需 259px），第 4 个「远程」被排到面板外；它的**中心点落在面板右缘之外**（x≈271 > 270），面板又不接收点击 → 穿透到背后的 `SplitView`。现象是“**看得见点不动**”，而 `invoke` 直接触发回调正常（所以只看自动化回放会误判成“功能坏了”）。修法：`row` 加 `.wrap = true`；**但给了 `wrap` 就必须去掉写死的 `.height`**（否则折行后的第二行溢出到下面的兄弟元素上，截图上就是“标签叠在分支列表上”） | `apps/gbcode/page_bottom.cpp` 的 `build_git_tabs`；`tests/ui_dsl_test.cpp` 的 `dsl_row_wrap_keeps_children_inside_container`（回退 `apply_box` 里那行赋值即红） |
| **框架有能力但 DSL 没暴露 = 用不了**〔能力面 vs 声明面〕 | `Style::wrap` 与布局器的换行实现在 `Element::measure/arrange` 里一直有、也有测试覆盖，但 `BoxProps` 从未暴露它——声明式里写不出来，只能在应用层绕（改变信息结构 / 写魔数偏移）。遇到这类“明明应该有”的字段，先 `grep include/st/ui/dsl.hpp` 确认是否真没有，再按 §6.5 补齐（加字段 + `apply_box` 赋值 + 回归用例 + 回退验证） | 本轮实测（`dsl.hpp` 的 `BoxProps::wrap`） |
| **菜单回调交的下标不是可激活项序位**〔分隔线占位〕 | `MenuPanel::on_activate` 交回的是**完整 items 数组的序号**（分隔线也占一个下标，但它不渲染、点不到）。拿它去 `switch` 动作 = 整体错位：实测 gbcode 编辑器菜单点“剪切”执行了**复制**，资源管理器菜单点“重命名”执行了——**删除文件**（后者是用户指着“重命名”点下去、文件没了的级别）。正解：一律 `MenuPanel::item_id(index)` 拿业务 id 再派发（`item_id` 对分隔线返回空串，调用方跳过） | `apps/gbcode/page_dialogs.cpp` 的 `run_context_action`；`tests/gbcode_context_menu_dispatch_test.cpp` |
| **“显式 height”的语义靠 measure 实现，注释不算**〔尺寸面〕 | 基类 `Element::measure` 把 `style().height` 当**自己的总高**；而 `List`/`Tree` 的既有约定是“`.height` = 单行高”。只写了行高下推、没覆写 `measure` 的后果：164 个符号只排 1 行（`visible_rows=1`、滚动宿主 `content_height=22`、滚动条不出现）。同根点：`ScrollView` 算内容高时不能读 `child.style().height` | `src/ui/components/list.cpp` 的 `measure`；`tests/ui_list_row_height_test.cpp`（回退即红 440→22） |
| **「创建路径」与「复用路径」是两个入口，字段要各搬一遍**〔增量同步〕 | `List::sync_items` 的复用分支调了 `set_icon`，新建分支漏了——首次数据到达（全是新建）时图标**全丢**，等下一次 sync 走复用分支才补上（现象是“刷新一下就好”，把人往缓存/异步方向带）。凡 `sync_*` 类接口，两分支的字段搬运必须逐项对齐 | `src/ui/components/list.cpp` 的 `sync_items`；本轮实测（大纲 `sym-*` 一个没画） |
| **纯文本子串定位会把派生类算到基类头上**〔生成器/脚本〕 | `text.find("Panel::property_names()")` 会命中 `MenuPanel::property_names()`（前者的结尾就是后者）——于是 MenuPanel 的属性被算到 Panel 头上，生成出一页错的 `Panel.md`（多了 `anchor`/`activate_item`）。凡按“定义”定位源码片段（抽属性/动作/签名），命中处**左边不能是标识符字符**（字母/数字/下划线/冒号） | `tools/agent_docs_gen.py` 的 `brace_block`；本轮实测 |
| **`custom<T>` 只认专用参数位的 key，`BoxProps.key` 不参与对齐**〔元素身份〕 | `custom<T>(c, cfg, props, key)` 的实现是“先 `create_element(..., key)` 对齐、再 `apply_box` 写属性”，所以 **`props.key` 是在对齐之后**才 `set_key` 的——下一帧对齐仍拿空 key。后果：只写 `BoxProps.key` 的调用全退化成**纯位置对齐**（实测 gbcode 日志表头两个按钮因条件文字插入而右移一格、按位置抓到对方的实例，`icon=refresh`/`hint` 串到“仅当前分支”上，画面上是**两个刷新图标**）。修法：`identity = key.empty() ? props.key : key` 传给 `create_element` | `include/st/ui/dsl.hpp` 的 `custom<T>`；`tests/dsl_custom_key_test.cpp`（两条子场景各有回退变红） |
| **带 key 的兄弟被当“残留”当场释放**〔增量对齐〕 | 腾位判据旧为 `keyed_region.count(occupant->key()) == 0`，而 `keyed_region` **只由 `for_each` 填充**。于是普通条件声明里“带 key 的兄弟从无到有”（gbcode 的 `if (!branch.empty()) text(...)`）会令占着游标位的带 key 兄弟被当成残留释放，后面每个元素按位置错位。修法：**带 key 的元素不在此处释放**（它有归宿：晚些被自己的 key 命中，或本轮末尾被尾部截断清理） | `src/ui/dsl.cpp` 的 `occupant_is_stale`；同上的回归用例 |
| **“同位类型切换”日志会把位移误报成状态丢失**〔诊断可信度〕 | 旧判据只看 `type_matches`：条件兄弟插入后游标处“上帧是 Button、本帧是 Text”就报“元素级状态丢失”，而那个 Button 实例其实被自己的 key 挪到了后一格、完好无损。**日志造假比不报更贵**——它教人以后习惯性忽视这条输出。修法：只在**元素真的将被释放**的地方记 | `src/ui/dsl.cpp`；本轮实测（修复前每条用例都刷一行假日志） |
| **配色方案不能靠“黄金角看着均匀”手推**〔观感/可复算〕 | 分支泳道色试过两版“黄金角 + 明度偏移”，都被实测判死：16 道最差对 RGB 距离仅 **29 / 32**，而 2px 细线要 >60 才能一眼分开。改用搜索脚本扫参数（色相步进 × 明度档 × 饱和档），拿到 64 道内最差 **52**、且 576 道才可能重复的方案。教训：**色相距离 ≈ 感知距离** 不成立，判据必须是 RGB 距离，而且要让脚本搜 | `src/ui/components/table.cpp` 的 `Table::lane_color`；`tests/ui_table_lane_stub_test.cpp` |
| **像素采样量颜色会系统性偏差**〔度量尺〕 | 拿截图像素当色值判据时，采样点很容易落在**抗锯齿边沿**上，量出来的 RGB 距离远小于真实值（实测把“实际 62 的色距”量成 7）。要断言“颜色够不够分开”，得调**生成函数**（纯函数、可复算），而不是回读画面 | `tests/ui_table_lane_stub_test.cpp` 的 `table_lane_colors_are_generated_without_cap` |
| **命令面板的命中会转成等量元素**〔列表规模〕 | `CommandPalette::rebuild` 把**每一条命中**都建成一个 `List::Entry` → 一次 `sync_items` 就是几百/几千个元素。gbcode 工作区 2350 个文件时空查询 2350 条全造，**每敲一个字符 220~490ms**，用户描述为“用一段时间后 Ctrl+P 卡到用不了”（文件夹越多越慢）。修法：**造型数封顶 300，但 `match_count` 必须报全量**——两个量分家，否则“只造了 300”会被说成“只搜到 300 项”（自动化与状态条都在读它） | `src/ui/components/command_palette.cpp` 的 `rebuild`；`tests/ui_command_palette_test.cpp` 的 `palette_caps_rendered_matches_but_reports_full_count` |
| **“用一段时间后失灵”先量吞吐，再猜逻辑**〔归因〕 | 本轮报“Ctrl+P 用不了”，开局若干轮都在找状态卡死/快捷键丢失，全无所得；**改用尺子量下去**才看到真因：一次按键 220~490ms、面板条目 = 命令条数。后续遇到“用久了/变慢了”类描述，先拿下面三把尺：① 单次操作耗时（分次量，去掉首次连接的冷启动）；② 该操作产生的**元素数**（`find` 计数）；③ 空转帧增量（判断是否有无效重绘） | 本轮实测（首次调用的 900ms 是控制通道连接握手，不是界面卡——必须先排除） |
| **属性面与容器尺寸分家时必须分别读**〔接口口径〕 | `match_count()` 与 `get_property("match_count")` 是**两条实现**（前者调方法、后者拼字符串）。本轮只改了前者，属性面仍报封顶后的 300——自动化看到的是错数。凡“模型值 + 属性面”双出口的字段，两个出口必须同源（现在属性面读 `total_matches_`） | `src/ui/components/command_palette.cpp` 的 `get_property`；本轮实测 |
| **不要把渲染产物当数据模型**〔架构〕 | `git log --graph` 的 ASCII 图区是**给人看的排版结果**，没有稳定契约。把 `|` `*` `/` `\` 当数据模型（按字符列画线）后：① 拓扑被编成了像素（“有几个父、连到哪道”得从字符位置反推）；② 排版细节一变就错——实测 `\|\\` 的斜线在**奇数格**，而“按道扫描”只读偶数格，**跳道边整条丢失**，Merge 提交下方一片空白。正解：从 `rev-list --parents` 拿真实拓扑，自己算泳道与显式边。字符画可以留着当**交叉校验的独立证据**，但不能当绘制依据 | `apps/gbcode/git_graph.{hpp,cpp}`；`tests/git_graph_test.cpp` |
| **“造不出前置条件就 return” = 恒绿测试**〔测试有效性〕 | 本轮写 merge 拓扑用例时，造库失败就 `log + return`——结果它**静默跳过**，逆验证也照样绿（看起来像拦住了，实际什么都没测）。凡用例依赖外部前置（git 仓、临时目录、网络），前置失败必须 `ST_REQUIRE` 硬失败；确实环境下不可得才显式登记跳过（并且要在输出里写明原因） | `tests/git_commit_graph_test.cpp` 的 merge 用例；本轮实测（`temp_dir()` 手拼路径 → 改为 `make_temp_dir()`） |
| **死通道会一直收着旧测试**〔清理〕 | 把绘制切到新通道后，旧通道的函数**没人调了却还编着**，而它的测试仍在跑（三个测试文件、上百行）。这比“多写几行代码”贵：下一个改这块的人不知道哪条是活路，可能会“修好”一条死路。判据：`rg` 旧接口名在**非测试**代码里零命中时就该删（连同测试一起迁到新接口），**不要**以“万一以后要用”为由留着 | `Table::set_lane_links`/`set_row_lanes` 删除；三个表测试文件改用 `set_graph` |
| **修了“两半”只测一半 ⇒ 另一半会退回去**〔配套契约〕 | `List::measure`（容器高 = 行数×行高）与 `ScrollView::content_extent`（内容高取去重尺寸、**不读** `style().height`）是同一个缺陷的两半：只测前者时，后者若退回读样式高（拿到单行高 22），画面**依然只有一行**，而测试全绿。凡“A 算出正确值、B 去取这个值”的链路，两边都要有用例，且 B 的判据要取**用户可见事实**（`max_scroll > 0`、滚动后视口真的动了），不能只断言中间量 | `tests/ui_scroll_content_extent_test.cpp`（回退 `style().height` 即红）；与 `ui_list_row_height_test.cpp` 配对 |
| **“顺手也切一下”会偷走用户的上下文**〔交互语义〕 | 右键菜单回调里顺手调 `set_active`（或顺手改选中行）看着像“体贴”，实际是**右键看菜单的功夫编辑器已换页**（长文件重载、滚动位置丢失）。`Tabs::on_context_menu` / `Tree::on_context_menu` 的统一形态是：**只上报“右键了哪一项”，不动选中**。测试要同时钉两件：① 上报的下标对；② `active` 不变（只测①会放过这类改动） | `tests/ui_tabs_context_menu_test.cpp`（加 `set_active` 即红）；`src/ui/components/tabs.cpp` 的 `MouseDown` 分支 |
| **弹过裁剪就要补回来，否则后续绘制“裸奔”**〔绘制顺序〕 | 自绘组件的 `paint_content` **没有外层裁剪保护**（`Element::paint_impl` 直接调它）。`Table` 因为表头固定不滚，必须 `pop_clip()` 后单独画它；**画完不重新 push，后续行内容就在无裁剪状态绘制**。有表头时落点恰好在表头下方所以看不出；**一关表头**（`header_height()==0`）首行就画到 `bounds_.y` 之上，压在面板工具栏上。易迷惑处：行的**底色**一直是受裁的，只有文字越界，看着像“字飘出去了”。修法：表头段独占一个裁剪层级，画完立即 `push_clip_rect(bounds_)` + `push_clip_rect(body_clip)` 给行内容 | `src/ui/components/table.cpp` 的 `paint_content`（裁剪深度序列必须 0→1→0→1→2→1→0） |
| **“屏幕上那段字”先查它是谁的，再当越界**〔取证〕 | 本次修这个缺陷时，像素扫描把**面板工具栏自己的控件**（“仅当前分支”、刷新钮）当成了“越界行内容”——于是反复回退修复、把好代码改坏好几轮，还写出一条**恒绿的回归测试**（单元里 `draw_cell_text` 的落点根本不越界）。教训：① 判“越界”要选**目标列专属的 x 区间**（如日期/哈希列，那里工具栏绝无控件）；② 单测复现不了时先说“这条测试盖不到”，不要为了让它变红而改错实现；③ 真正有效的判据是**控制变量实验**（把裁剪区改成 1×1 → 行内容全部消失 ⇒ 证明裁剪确实管用） | 本轮实测；`Table::paint_content` 的裁剪修复 |

## 场景 8：画自绘组件 / 写光栅管线

| 坑 | 一句话 | 出处 |
|---|---|---|
| **`push_clip` 后的提前 `return` 会静默囚住后续所有绘制** | `pop_clip` 在**栈底是 no-op**（不能弹掉画布那一层），所以“漏弹”**不会报错也不会崩**；留存的那层裁剪会一直约束后面的全部绘制，而且**每帧累积一层**。实测：`MarkdownView::paint_content` 在空裁剪分支直接 `return`，漏了一帧的 `pop_clip`，用户看到的是“相期连续点击审批后标题栏和窗口按钮没了、缩放一下又出现”。**判据：任何 `push_clip*` 之后的分支都不能直接 `return`**；框架侧用 `paint_frame` 帧末的 `clip_depth` 断言兜底 | `src/ui/components/markdown_view.cpp` `paint_content`；`src/ui/ui_root.cpp` `paint_frame`；`tests/ui_markdown_test.cpp` `md_view_empty_clip_branch_pops_clip` |
| **这种缺陷只能测“深度”，不能测像素** | 漏 `pop_clip` **不产生任何像素差异**（空裁剪本来就不画东西），属性面也全对。且用例**必须直接调 `paint_content`**：`Element::paint` 会先做视口剔除（零高裁剪与任何矩形相交都为空）→ 整块跳过 → 根本到不了那条分支，测试恒绿（本轮实测：回退修复后仍 PASS） | 同上 |
| **光标闪烁一律用 `BlinkCursor`，不要手写** | 该协议是四步（算相位、**登记下一次唤醒**、只在相位翻转那帧报损坏、损坏区要小），漏一步就坏且坏法各不相同。收拢前全仓有 **7 份**手写实现：`input.cpp` 内部逐字重复两遍；duty 有 `0.5`/`0.55`/字面量三种取值；`number_input`/`search_box`/`tag_input` **漏了第 2 步**、改用 `request_animation()`（能闪但帧循环永不停转 = CPU 烧满）。`BlinkCursor::tick` 已内含登记唤醒，**想漏也漏不掉** | `include/st/ui/blink.hpp`；`tests/ui_blink_test.cpp` |
| **“内容变化”只报受影响的行，别报整块** | 大组件整块上报会越过合并阀值、退化成**整帧重绘**（终端占视口 30% 就踩过：paint 4.5ms → 28.7ms，而所有既有测试都是绿）。按行报用 `record_damage_rect`：`Table` 的选中/悬停/单元格色调、`MarkdownView` 的选中/悬停已改；新写行类组件照做。**判据是量损坏区尺寸**，不是看像素对不对 | `src/ui/components/table.cpp`；`markdown_view.cpp` 的 `report_rows_damage`；`tests/ui_damage_granularity_test.cpp` |
| **滚轮方向一律用 `wheel_target`，不要自己写符号** | `wheel_delta` 向上/前推为正，而滚动偏移**向下增大**，两者相反（`offset -= delta * step`）。写反的症状是“事件被消费、界面有反应，但偏移永远夹在 0”——像素测试完全看不出来；`table.cpp` 与 `file_dialog.cpp` 各踩过一次。步长也要走主题（`Metrics::wheel_step`），否则换主题时一部分组件跟得上、另一部分不跟 | `include/st/ui/wheel.hpp`；`tests/ui_wheel_test.cpp` |
| **“输入很慢”先查焦点，不要先查性能** | 用户报“所有键盘输入回显都很慢”时，真相往往是**输入全部丢失**：gbcode 打开文件后编辑器 `focused=false`，真键盘 8/8 次 `handled=false`、帧号零增长、光标不动；鼠标点一下拿回焦点后回显 16~23ms。**判据：先 `get` 控件的 `focused`，再看延迟**。根因是 `open_path()` 不能碰 `editor`（帧首指针可能悬垂），聚焦得等到 `build()` 里装载新文件那一处——那里原先漏了 | `apps/gbcode/page_build.cpp` 装载块；`tools/gbcode_open_file_focus_e2e.py` |
| **量回显不能用 `capture.hash`** | 整屏哈希每次要回读 3533×1922 物理像素（~2.7MB），单次往返就几百毫秒——**它测的是哈希开销，不是回显延迟**。实测同一实现“350ms”与“17ms”两个结论完全由量具决定。正解：读 `metrics.frames` 增长（轻量整数）；且**每轮之间要留足静止时间**（≥0.7s），否则测到的是“等下一个自然唤醒点” | `tools/gbcode_real_key_latency.py` |
| **合成入口必须传 `blend`** | `Canvas::draw_canvas` 曾忽略 `DrawOptions::blend`，八种混合模式静默退化成普通叠加——**界面完全看不出** | `DESIGN.md` §5.0.5；`tests/raster_compose_blend_test.cpp` |
| **自绘几何从 `bounds_.x/y` 起算** | 画布是**视口绝对坐标**；按局部坐标画会整块位移 | `include/st/ui/element.hpp` `paint_content` 注释 |
| **「覆盖层」用绝对坐标过滤、却按局部尺寸判越界**〔坐标空间〕 | `LabelOverlay` 从投影器拿到的是**画布绝对**像素（`ThreeView::project_to_screen` 返回 `box.x + …`），而它的选围写的是 `at.x > bounds_.width + 200`、夹取写的是 `clamp(ty, 2, height - …)`——全按 **0..width 的局部**口径。视口越靠右下，越多标签被当成“屏幕外”丢掉。实测：gallery 能力矩阵页视口 `x=264`，**7 个标签恒只画出 3 个**，而三维连线正常、`label_count=7` 也对、所有几何断言全绿——只有看图才发现字少了。**判据：过滤/夹取/绘制三者必须同一个坐标系；判越界用的界必须加 `bounds_.x/y` 原点** | `src/ui/components/label_overlay.cpp` `paint_content`；`tests/ui_three_view_test.cpp` 的 `label_overlay_uses_absolute_canvas_coordinates` |
| **先弹裁剪画了“块”，再压回窄裁剪画“字”，字就一个像素不落**〔裁剪〕 | `Table` 的表头底与分隔线在上段先 `pop_clip()` 画完，随后 `push_clip_rect(bounds_)` + `push_clip_rect(body_clip=表头之下)` 压回，**之后**才画表头文字——`header_cell_rect()` 与 `body_clip` **零交叠**，字形全被裁掉。症状极像“设计上就没列名”：顶上一道深色带子。而 `header_rect().height == kHeaderHeight`、`header_cell_rect(1).x == 120` **全部几何断言全绿**。修法：顺序固定为「表头底 → 表头文字（只受 `bounds_` 裁）→ 压 body_clip → 行内容」。**判据：任何“先 pops 后 pushs”的段落之后，不能再画属于被弹掉那一区的任何东西** | `src/ui/components/table.cpp` `paint_content`；`tests/ui_table_header_visibility_test.cpp` 的 `table_header_text_is_painted_not_clipped_away` |
| **“画了没有”只能用会落像素的 `TextPort` 量**〔量尺〕 | 测表头文字时若用 `test::FixedAdvanceTextPort`（它的 `draw` 是 no-op，只记 `drawn_`），在表头带内量到的是**表头底色与圆角**（实测 6 个像素），坏实现在它面前也只差几十个像素，判据无法设。换 `test::ProportionalTextPort`（真 `fill_rect`）后：修好 **2310**、回退 **6**，两个量级完全分开。**判据：像素类断言必须先问“这条链路在这个桩上真的画像素吗”** | `tests/support/text_port_fixtures.hpp`；同上用例 |
| **“两端都给绝对坐标”与“本地坐标”混用 → 偏移量随位置变**〔坐标空间〕 | 组件的端点接口约定本地坐标（绘制时统一加回 `bounds_` 原点），而 `Element::bounds()` 返回的是**画布绝对坐标**。少一步换算时，“单独一张卡能对准”而“另一张差一截”——因为误差 = 组件原点。判据：**把同一个组件搬到不同位置，断言画出的端点不变** | `tests/ui_connector_test.cpp` 的 `connector_element_endpoints_follow_component_origin`；`src/ui/components/connector.cpp` 的 `resolve_endpoint` |
| **同一能力“排流跳了一半、测量没跳”**〔布局〕 | `Style::absolute` 的文档承诺“不影向父的 `measure`”，而 `layout_children` 跳了、`measure` 没跳 → 任何 absolute 覆盖层（连线层/缩略图/拖拽浮标）都会把父容器量大，兄弟位置与滚动范围跟着变，而样式里写的就是 absolute、`get` 也是 true。**判据：同尺寸子元素分别用 absolute / 普通流两种摆法，父尺寸必须不同** | `src/ui/element.cpp` 的 `measure`；`tests/ui_absolute_measure_test.cpp` |
| **自绘组件量成 0×0 就彻底不画了** | 线/覆盖层通常 `absolute` 铺满父级；`measure` 里若报 0×0，`Element::paint` 的视口剔除会把它当“不可见”整块跳过（端点判定也依赖 bounds 原点），现象是“组件加了但画面上什么都没有”。自绘覆盖层要取 `fill_width/fill_height(constraints, …)` | `src/ui/components/connector.cpp` `Connector::measure`；同文件头注释 |
| **“外层容器会管”的约定没人兑现时，功能就是静默缺失**〔滚动〕 | `Table` 的 Wheel 分支写着“纵向由外层容器管”，而**全仓零处**把 Table 放进 `ScrollView`（grep 实测）——于是 200 行提交只看得见 6 行、`max_scroll`（当时只有横向）恒为 0，滚轮完全没反应且不报错。**判据：一条“不归我管”的注释，要能指出归谁管的具体调用点**（指不出就是没人管） | `src/ui/components/table.cpp` `on_event`；`tests/ui_table_scroll_lane_test.cpp` |
| **缓存的前缀和忘了失效 → 几何对但数字不对**〔缓存〕 | `row_offsets_`（逐行高度前缀和）被 `row_rect`/命中/可见区间/滚动量四处共用；`add_row`/`clear_rows`/`set_row_scales`/`set_row_height` **任何一处漏置 `row_offsets_valid_ = false`**，新行就会拿到上一批的 y（表现：行重叠、点中错行、滚到底时最后一行被截）。**判据：每个改变行集/行高的写入口都问一句“前缀和失效了吗”** | `src/ui/components/table.cpp` 的 `ensure_row_offsets` 与四个写入口；`table_row_scales_change_geometry` |
| **先配图、后填行的接口不能自己 `resize(rows_.size())`**〔接口顺序〕 | `set_lane_links` 曾用 `resize(rows_.size())` 对齐行数，而声明式重建常“先配样式、再填数据”→ 图被截成空串：`lane_inset = 0`、一条线不画，**完全不报错**。反过来 `add_row` 也不能无条件给图补格子（会把已有图与行**整体错位**）。正解：图自己管自己长度，只在**不够长**时补 | `src/ui/components/table.cpp` 的 `set_lane_links`/`add_row`；`tests/ui_table_scroll_lane_test.cpp` |
| **斜线的跨行端点要用“相邻行高”而不是“本行高”**〔几何〕 | 提交图的连线行被压到 0.35 倍高（不承载文字），而斜线要连到**相邻提交行的中线**。用本行高算跨距会得到一个明显偏短的斜线，两端够不到圆点——看上去是“几段断开的短线”，而不是“连错了”。**判据：跨行元素的端点点位，高度来源必须是目标那一行** | `src/ui/components/table.cpp` 的斜线分支；`apps/gbcode/page_bottom.cpp` 的 `set_row_scales` |
| **同一画笔里「物理坐标路径」与「逻辑坐标路径」不能混用** | `Canvas::fill_rect` 开头已把 `rect`/`radius` 乘成物理像素，而它内部两条分支一个调 `rasterize_path_runs`（接物理）、一个调 `fill_path`（内部还会 `scaled(scale_)`）——后者的路径被 **DPI 缩放两次**。这不是“模糊”，而是**位移 + 变形**：1.25 DPI 下 2px 高的 tab 指示条被画成 4px 厚、宽 135→81、y 从 72 漂到 89.6（看上去就是“一条蓝线乱画在代码上”）。**判据：任何“只在 DPI≠1 才错位”的现象，先数这条路径上乘了几次 `scale_`** | `src/raster/canvas.cpp` `fill_rect` 内的说明；`tests/raster_dpi_test.cpp` 的 `dpi_rounded_rect_does_not_double_scale` |
| **细长条是 DPI 类缺陷最灵敏的量具** | 方形/圆形用例对“双重缩放”无感（对称缩放仍居中），而**高远小于宽的条**（指示条/分隔线/进度条）会把 y 偏移与宽度变化直接放大成可见错位。写 DPI 回归时选这类形状 | `tests/raster_dpi_test.cpp` |
| **把一整行“切成两段”比整行贴更贵** | `simd::over_row` 的 AVX2 主循环要 `count >= 8` 才生效，更短走**标量回退**且每段都付一次函数调用 + SIMD 常量构造。实测 ns/px：长 1~6 → **3.6~6.1**（是 512 长的 **12~21 倍**）、长 8 → 0.85、长 16 → 0.47、长 ≥32 → 0.28~0.33。**收益还非单调**（140px 宽、两侧均分）：跳过 40px → **+16~18%**、跳过 80px（两侧各 30）→ **−6~−10%**、跳过 120px（两侧各 10）→ **+55~62%**。所以「跳过中间一段」类优化（`covered_region`、脏区分段、行内挖洞）**必须按跳过量而非段长判**，且需实测非单调区间 | `src/raster/canvas.cpp` `covered_region` 分段处；`tools/simd_short_row_probe.cpp`；`docs/BACKLOG.md` 的 P2 `covered_region` 条 |
| **复用离屏目标后“1 物理像素 = 1/区域尺寸 纹理 uv”就不成立了**〔子矩形·复用〕 | 毛玻璃气泡上一块**死色竖带**（xiaobai 的 user 气泡左侧 45px 恒为 `#474747`）；gbcode 大菜单→小菜单切换后菜单**整块发灰**。属性面全对、同一场景走软件腿完全正常 | 为了让“每帧每块玻璃新建两张 RGBA 且不释放”的泄漏消失，`acquire_color_targets` 改成**跨调用复用、只增不减**；于是纹理尺寸 ≥ 区域尺寸，而 `blur_region`/`refract_region` 里所有采样/贴回的 uv 仍按“纹理==区域”推（`local01` 直接当纹理 uv、`0.5/area` 当半纹素）⇒ 内容被拉伸、采到未写区域。**判据：只要离屏目标可能比内容大，“像素↔uv”的换算就必须经过子矩形（`g_uv`），不能拿内容尺寸当纹理尺寸**；同尺寸时两者退化为等价，所以原有测试全绿也发现不了 | `src/raster/platform_d3d11.cpp` 的 `blur_region`/`refract_region` 与着色器 mode 4/6；`tests/gpu_blur_target_reuse_test.cpp`（模糊与折射各一条，均经逆向验证） |
| **“复用是安全的”这类结论要在**复用真的发生**时验证**〔取证〕 | 折射那条回归用例回退修复后**仍全绿** | `acquire_color_targets` 只在**两个维度都够大**时复用，否则重建。第一版用例里小块的外扩高度（174）比大块（172）还大 ⇒ 每次小块都重建目标、复用从未发生。**判据：复用类回归必须先证明“这次真的走了复用分支”**（打一行 reuse=true，或用尺寸关系反推），否则它测的是另一条路径 | 同上（用例几何处的说明） |
| **把采样基准映射进子矩形还不够：核会**越出**子矩形**〔子矩形·复用·第二段〕 | gbcode 先开「文件」（大菜单）再开「编辑」（小菜单），编辑面板的**右边与下边各约 15px 内沿发暗**（面板内 248→234，面板外仍是 255；同一菜单**首开**时是 250 干净）。用户原话：「除了第一个，其他的右和下怎么有阴影」。同场景软件腿完全正常 | 上一条把“基准与步长”映射进子矩形后，**中心采对了**，但模糊核的 `base + step * i` 在边缘一圈自然落到子矩形外，而那片区域是**本次没被拷贝覆盖的清屏色**（`ClearRenderTargetView` 的黑）。三个**决定性实验**：① 关掉背板模糊 → 内沿变成纯 255（缺陷藏在模糊里）；② 关掉投影、保留模糊 → 内沿仍是 254→237 渐变而面板外 255（**不是阴影被平均进来**）；③ 把清屏色改成红 → 内沿出现 `#F3C3C3` 的偏红（**实锤是核采到了子矩形外的清屏色**，不是“上一帧旧像素”——这一步推翻了先前的猜测）。**判据：离屏核越界采样必须 `clamp` 在子矩形内**；同尺寸目标时它退化为采样器的边缘 clamp，所以原有测试全绿也发现不了 | `src/raster/platform_d3d11.cpp` 着色器 mode 4 的 `lo/hi`、mode 6 的 `ext_lo/ext_hi`；`tests/gpu_blur_target_reuse_test.cpp` 的 `gpu_blur_edge_does_not_pull_outside_content_from_bigger_target`（逆向验证：去掉 clamp → 内沿 Δ18 变红） |
| **“反正清屏是黑的、看不清”——清屏色会被平均进可见区**〔离屏·清屏〕 | 同一条 15px 暗带 | 清屏色看上去只是一个不变量，但**只要采样会越界**，它就变成了内容参与混合。修法选**夹住采样**（局部约束）而不是“把清屏改成内容的平均色”（全局赌运气）：前者语义是“目标尺寸变化不影响结果”，后者只是把偏差变小且依内容而变。**判据：离屏目标的“内容区”与“缓冲区”必须同一个显式边界，两侧都按它约束** | 同上；`clear_rgba` 处的注释 |
| **同一形状的缺陷要**横向问一遍**：还有哪些离屏资源被复用**〔排查〕 | 修完毛玻璃那两段后，同仓还有两个走离屏的绘制原语：阴影遮罩、路径遮罩 | 结论是**它们没有这个缺陷**，但理由必须写下来，否则下一个人把它们“优化”成共享大纹理时就重蹈覆车：阴影遮罩的缓存键含宽/高/半径/模糊/偏移，且每项**按内容尺寸整块分配**；路径遮罩建的是 `D3D11_USAGE_IMMUTABLE`、尺寸即 `area`。**判据：离屏资源“共享”只允许发生在“消费方全程按子矩形约束”的前提下；否则就按内容尺寸独占**。回归：`tests/gpu_offscreen_reuse_isolation_test.cpp`（分别先画一大一小再比像素，谁改成共享就变红） | `src/raster/platform_d3d11.cpp` 的 `shadow_mask` / `path_mask_texture`；`tests/gpu_offscreen_reuse_isolation_test.cpp` |
| **“接口已实现”不等于“接上去就有收益”** | 优化接口常常先于调用点落地，而**调用点的几何与探针里的几何不同**。实测教训：`covered_region` 在孤立探针里能省 33.7~55% 的混合量，接到真实 UI 后 `paint_ms` 只差 **+0.5%（噪声内）**。判据必须是**端到端交替 A/B**（`tools/paint_ab_compare.py`），而不是“理论上能省多少” | `docs/BACKLOG.md` 的 P2 `covered_region` 条 |
| **选择器的操作符要在**两处**补齐，且长操作符优先**〔选择器/解析〕 | 加一个比较操作符（如 `*=` 包含）要改两个地方：`match_attribute` 的分支**和**解析时的操作符候选表。实测两处都漏了：前者让 `op` 落到末尾 `return false`，后者更隐蔽——候选表里 `=` 排在 `*=` 前面时，`[id*=x]` 被拆成 name=`id*` + op=`=`，属性名根本不存在，匹配恒假。**两种都静默零命中**（不报“未知操作符”、不当解析错误）。判据：新操作符必须配**正例**（应当命中）+ 反例；只写反例会被“恒零命中”的实现全部通过 | `src/ui/selector.cpp` 的 `match_attribute` 与候选表；`tests/control_protocol_test.cpp` 的 `find_attribute_operators_all_match_with_their_documented_semantics` |
| **小尺寸图标只能承载少量大特征** | 多段曲线相接会把墨堆成一团；直线优于曲线（20px 下尤其明显） | `src/ui/icon.cpp` 图标表注释 |
| **渲染要保证确定性** | 持续动画的验证靠**帧哈希**（同帧两次相同、异帧不同），不靠"看着在动" | `apps/caiyun/views.hpp` 的 `frame_hash` 注释 |
| **“渐变慢”只对径向 / 斜向成立** | 1080p 整幅：纯色 0.42ms、竖向线性 0.60ms、径向 98ms、带 alpha 的斜向线性 66ms（竖向有逐行 SIMD 快路径）。所以“用渐变会变慢”这个直觉只在非竖向时成立——大面积铺光优先竖向 | `tools/gradient_fill_probe.cpp`；`tests` 无（探针自带判据） |
| **玻璃元素底下有投影 → 滤镜把投影平均进来，整块被压暗**〔背板滤镜〕 | `backdrop_blur`/`refract_region` 采样的是**已绘制好的背板**，而投影也是背板。文件自身就在元素之前画，于是模糊把周围一圈暗晕平均进玻璃中心。实测（亮色底 239.7）：气泡内 **203.0**、反推玻璃采到的背板只有 **188.3（暗 51）**；关掉投影后气泡内 **243.0**、反推背板 **239.6（与真实背景 239.7 只差 0.1）**。而 `Card` 的 `shadow_level_` **默认就是 2（md）**——所以“直接拿 `Card` 做玻璃卡片”一定发灰，且调 `tint`/`blur`/`refraction` 都无效（它们只在线性插值里挪，底色本身已经是错的）。**判据：玻璃元素的 `style().shadow` 必须为空**（`custom_container<Card>` + `set_shadow_level(0)`） | `include/st/ui/components/card.hpp` 的 `shadow_level_{2}`；`apps/xiaobai/main.cpp` 气泡构造；实测 2026-11-19 |
| **圆角 + `opacity<1` 的填充经贴图缓存会变暗（透明度被平方）**〔缓存·半透明〕 | 同一个「气爉发灰」的**另一个**成因，且只发生在软件腿：`blit_geometry_sprite` 把 `opacity` 同时乘进了 RGB **与** alpha，而随后 `math::premultiply()` 会再乘一次 alpha ⇒ 同一份 opacity 作用了两次（被平方）。实测（0.28 白叠在 (229,234,248)）：期望 **236**，缓存路径给 **185**（暗 51）；小白用户气泡软件腿 `(182,187,200)` vs GPU 腿 `(233,239,251)`——**同一份 `Style`、同一份数据，只是渲染腿不同**（用户手开的真窗口走 GPU 所以“看着正常”）。**为何只在圆角**：直角走 `blend_span` 整行快路径，压根不进贴图缓存。**为何既有测试全绿**：`raster_geometry_sprite_tint_test.cpp` 两条对照全走默认 `opacity = 1`。**判据：`opacity` 只能缩 alpha、不能动颜色**（预乘不变式要求 `c ≤ a`） | `src/raster/canvas.cpp` 的 `blit_geometry_sprite`；`tests/raster_geometry_sprite_tint_test.cpp` 的 `geometry_sprite_semi_transparent_opacity_applied_once`（逆向验证：把 RGB 乘法加回去 → 5/6 条断言变红） |
| **“软件腿看着不对、真窗口正常”先查 `metrics.renderer`**〔渲染腿〕 | 无头默认 `software`、真窗口默认 `gpu`，两侧能力可能不同（本仓已累计多例：`fill_path` 丢渐变、离屏目标复用、本条 opacity 平方）。**判据：不怀疑参数、不怀疑主题，先 `metrics.renderer`**；再用 `--st-headless --st-renderer gpu` 把两侧各截一张、同一份状态比像素（能直接分出“腿差异”还是“真缺陷”） | `shuangtian/metrics` 的 `renderer`/`renderer_note`；实测 2026-11-28 |
| **背板滤镜的“调参四轮摆动”靠看像素定位不了，靠看局部放大** | 上面那条缺陷前面已被量了七八轮都没定位到：我在**错误的区域采样**（坐标换算错位 + 运行时 `set` 没粘住，三次“不同配置”量出完全相同的值 200.67）。停手把图**放大 2×** 裁到气泡区域后，一眼就看到“气泡四周有明显暗晕”——暗晕就是投影。**判据：多个不同配置量出完全相同的小数时，先怀疑你在量同一个像素** | 同上；本轮实测 |
| **用格子/条带去近似光晕会留下可见接缝** | 实测：20×20 格子铺光是一层棋盘格、纯横条带是一条横带。低频内容的**高频近似**看不见这件事靠不住 | `apps/caiyun/motion.cpp` 的 `glow` 注释 |
| **同一件事写成两条路径，其中一条漏了一步** | 脚本装载有两条入口（启动构造 / UI 按钮）：只有后者做了相对路径重基，于是命令行出片“0/4 轨配音”、UI 出片正常。**相同输入两条路径两种行为**的经典形态 | `README.md` §caiyun；子Agent 提示词「同一件事只留一个入口」 |
| **“锁住编辑”不能在 UI 层逐个禁用** | 编辑入口有六七处，逐个置灰必漏一处；而 `控制通道 invoke` 本身就绕过 `enabled`。门禁必须长在数据层（`Project::can_edit()`），UI 只负责让人看见原因 | `README.md` §“AI 控制态”；`tools/caiyun_director_e2e.py` 第 6 步 |
| **验证“控件点不动”必须用真鼠标** | `invoke` 走的是“直接触发”通道（绕 enabled），拿它验 UI 层会假绿。真窗口 + `mouse_event` 才能验到 `set_enabled(false)`；无头模式下没有系统鼠标事件 | `tools/caiyun_lock_realwindow.py` |
| **`set` 属性不会触发 `on_change`** | `Switch::set_property("checked", …)` 只改 `checked_`，不调 `on_change`（`activate()` 才调）——拿它验「人拨开关」会得到恒绿的假测试。验“动作”一律走 `invoke activate`；也说明开关类控件必须用 `activate` 路径才等价于点击 | `tools/caiyun_director_e2e.py` 第 6c 步 |
| **算点击坐标不能用窗口矩形** | `GetWindowRect` 含标题栏/边框，而控制通道的逻辑坐标从**客户区**左上算。用窗口矩形会让点击整体下移一个标题栏高——实测开关在逻辑 y=402，却点到了 624，然后被误读成“框架的 on_change 没接上”（在框架里多查了一轮）。用 `ClientToScreen(0,0)` 拿客户区原点；DPI 倍率取 `metrics.device_scale`，**不要从窗口像素反推**（窗口逻辑宽随布局变） | `tools/control_switch_realwindow.py` |
| **模型画文字 = 废图** | 让 sd-turbo 出「带标题的背景图」，得到的是扭曲字母（它没有排版能力）。素材只出背景/纹理，文字一律由渲染器画；提示词必须带 `no text` | `tools/imagegen.py`；README §imagegen |
| **「能读不能写」的字段会在往返里静默消失** | 序列化漏字段不会崩、不报错，只会让**智能体的下一轮**丢掉它：`get script` 读回→改一处→`apply_script` 写回，这一圈之后就没了。裁云实测漏过 **25 个**（`bounce*`/`path_*`/`kin_*`/`tracks`/`model_group`）。静态画面看不出差别（丢 `model_group` 只是“物体不再互相遮挡”）。**判据：给每个可写字段一条往返用例**，不要靠“我检查过序列化函数” | `tests/caiyun_schema_test.cpp` 的 `roundtrip_*`；`apps/caiyun/director.cpp` `layer_to_json` |
| **未知字段静默忽略 = AI 最贵的坑** | 写 `model_rot`/`camera_azimuth`/`light_rimm` 三个拼错的键，旧实现**照常出片、日志零提示**；而“球没自转”与“我写对了但转速是 0”在画面上完全一样。这类错误**只能靠自省面回答**（`get director schema_json` / `schema_diagnostics`）。推送面：字段表是唯一真值源，校验/诊断/导出都从它取 | `apps/caiyun/schema.hpp`；`docs/DESIGN.md` §裁云 schema |
| **建议名的算法：光靠编辑距离会把人带错** | 实测 `model_rot`（想写自转速度）与 `model_bob` 的距离**比** `model_spin` 更近——纯距离算法推荐了 `model_bob`，**改完画面仍然不对**。而单字母字段（`h`/`x`/`w`）几乎必然是长名的子串，无条件折算会让 `camera_azimuth` 命中 `h`。正解：**别名表优先**（语义确定）+ 编辑距离兜底 + 子串启发**只在双方名长 ≥6 时**参与 + 两候选同分就不猜 | `apps/caiyun/schema.cpp` `suggest_field`；`tests/caiyun_schema_test.cpp` |
| **“已知合法键就 `continue`”会跳过后面的子键校验** | `tracks` 本身在表里（合法），但它的**子键是属性名**、不是图层字段，必须单独校验。把子键校验写在 `find_field_schema(...) != nullptr → continue` **之后**，就永远跑不到——`"scae"`（scale 少个 l）全程静默。顺序：先校验子键，再滤顶层未知键 | `apps/caiyun/director.cpp` 图层校验段；`parse_diagnostics_report_unsupported_track_property` |
| **合成加粗在大字号上是灾难，已禁用** | 合成加粗＝同一轮廓水平平移重复填充，**只增墨、不改骨架**。实测（96px）：真粗体面墨量 +18% 且过渡占比**更低**（0.060→0.045，锐 25%）、实心占比更高（0.940→0.955）——两个正交量同向；合成加粗则相反（过渡带 0.246 vs 0.155、英文字间离散 14.1% vs 0%）。小字号下差异小、**大标题上整屏可见**（用户原话“很糊很脏”）。现框架**两层拦截**：`embolden_radius` 恒返 0 + `TextRenderer::embolden_steps` 恒返 0（防上层绕开硬编码，裁云就曾写 `size/20`）。代价：系统无对应字重面时（如 `Medium`）退化成 Regular——**宁可不粗，不要脏** | `include/st/ui/text_port.hpp`；`src/text/text.cpp`；`tests/text_pixel_lattice_test.cpp` |
| **带字距的文本会静默丢掉 bold** | `spaced_text` 早先只传 5 个参数、**漏了 `bold`**，于是所有**带字距**的文本退回 Regular。而字距恰恰只给**大标题**用——症状是“标题该粗却不粗”，看起来像字重设置失效。修法与 `text()` 对齐：`embolden` 恒 0、`bold` 必须透传。**同类风险：任何“重新实现一遍绘制”的函数都会漏参数**（它与 `text()` 是两条路径，必有一漏） | `apps/caiyun/motion.cpp` `spaced_text` |
| **`dw/dh` 是增量，基准为 0 时永远长不出来** | `apply_delta` 写的是 `state.w = max(0, state.w + dw)`。JSON 里把宽度写成 `"0%"` 再用脚本 `dw` 去长——结果恒为 0，**线永远不出现且不报错**。要用 `scale` 长开，或给基准一个非零宽。同理：脚本里写了 `LayerDelta` **不存在的键**（如 `sx/sy`）也静默忽略 | `apps/caiyun/layout.cpp` `apply_delta`；`assets/carry-spring.js` |
| **“一种动效一个 JSON 字段”会无限膨胀** | 单调缓动（`enter`）永远不回头，而“有质量”的入场必须**过冲回弹**（二阶响应：ζ 阻尼比 + ω 频率，且**没有预设终点时刻**）。把它做成字段就是加不完的字段；正解是脚本编排层 + `spring()/spring_vel()/settle()` 三个宿主函数（同一通道驱动任意属性） | `apps/caiyun/layout.cpp` 注册处；`tests/caiyun_spring_test.cpp` |
| **Windows PATH 的 python 是商店 stub** | 直接 `spawn("python")` 会打开微软商店、不跑脚本也不报错——于是工具"检查环境"得到空输出、误报不可用（比不报更费时间）。必须按已知安装位置显式解析真实解释器 | `packages/agents/src/agents/imagegen/imagegen.ts` |
| **PyTorch 官方源单连接 0.2MB/s，国内镜像无 CUDA wheel** | 2.4GB 要 3.4 小时；清华/阿里/北外/中科大的 pytorch-wheels 实测全 404。唯一出路是**并行分段下载**（自带 `tools/pfetch.py`，12 路实测 17MB/s，快 85 倍），且必须带断点续传（后台命令会被生命周期超时杀掉） | `tools/pfetch.py`、`tools/fetch_sd_turbo.py` |
| **反向验证要跑"回退后构建的那个档"** | 回退后构建 debug、却让 e2e 用它默认的 dev 二进制 → 测试仍在跑旧的 → **回退被测不出、得到假绿**（实测差点把有效断言当成无效）。反向验证必须把 binary 显式传给 e2e | `tools/caiyun_director_e2e.py` 头部说明 |
| **素材块插到文字块之后会盖住标题** | 块数组自底向上（后画的在上），`push_back` 一张图就把标题盖没了——看着像"渲染坏了"，实际是叠放次序 | `apps/louyue/main.cpp` 素材插入处 |
| **cover 算了裁切区却没用 = 拉伸变形** | `blit_cover` 算出了与目标同比例的源区域，却直接整幅 `draw_canvas` → 长宽比不一致时画面被拉变形（人脸/产品一眼假）。必须真的按 src 区域贴 | `apps/caiyun/assets_lib.cpp` |
| **`includes("/")` 判绝对路径在 Windows 上失效** | `C:\Users\x.png` 不含正斜杠 → 被当成相对路径原样返回，白名单重写整段被跳过。只在 Windows 红、CI 跑 Linux 时看不见。跨平台口径用 `isAbsolute()` | `packages/agents/src/agents/shuangtian/shuangtian_tools.ts` resolveShotPath |
| **SDXL 尺寸必须是 64 的倍数且短边 ≥ 512** | 给 500×500 会抛错或出扭曲构图（训练分辨率 1024²）。提示词救不了，是硬约束 | `tools/imagegen.py` generate() |
| **高频题材（星云/电路）不能做底板** | 细节密到压暗后叠字糊成一片；好看 ≠ 可用。底板只用渐变/雾光/单色纹理，并在提示词追加「低对比/大留白/柔和过渡」 | `tools/gen_gebai_assets.py` |
| **卡片标题固定字号会溢出** | 卡片宽固定而文案是外部输入（AI 写的）：固定 50 号字遇长句直接压到卡外。必须先 `text_width` 量宽再按比例缩（下限 30 号） | `apps/caiyun/motion.cpp` paint_triptych |
| **fp16 变体下载后加载器找不到** | 只下 `*.fp16.safetensors` 时 diffusers 按标准名 `diffusion_pytorch_model.safetensors` 找 → 报 no file named。用**硬链接**补标准名（同卷不占额外空间；Windows 非管理员可用 New-Item -ItemType HardLink） | `tools/fetch_diffusers_model.py` |
| **多层同心圆叠不出径向渐变** | 每层圆的边缘都会留下可见的环，比不加光晕还难看（实测 14 层，画面像水波纹）。径向光晕只能逐像素算衰减，且限制在包围盒内（全幅逐像素 1080p 约 50ms/帧） | `src/raster/texture.cpp` paint_glow |
| **运镜不能作用于包装层** | 整幅一起变换会让识标被放大、页脚被推出画面、拉远时四周露黑边。包装层（台标/页脚/进度/角标）必须固定——顺序是：内容 → 运镜 → 贴回 → 包装 | `apps/caiyun/motion.cpp` render_scene |
| **推镜会裁掉贴边内容** | 版式安全边距 5%（1080p=96px），推到 1.06 倍只剩 1%——实测数据页的 100/10 几乎顶到画面边，读起来像排版坏了。推镜不超过 1.08，且内容必须落在 `Grid::margin` 内 | `apps/caiyun/fx.hpp` CameraMove |
| **单查单调性抓不住径向渐变里的环** | 半径量化造成的阶梯本身是单调不增的——回退成量化版后单调性判据仍全绿（假绿）。要查二阶差分：台阶处会出现 10+ 的尖峰，真渐变只差几个灰阶 | `tests/raster_texture_test.cpp` |
| **apps 下的实现不能只 include 头** | 测试构建只编译 `tests/*_test.cpp` + 框架库源码，不链接 apps 的目标文件 → 直接 include 头会报 undefined symbol。要么 include 实现，要么把源加入测试目标 | `tests/raster_texture_test.cpp` |
| **e2e 默认二进制指向 `build/dev`，重建 `debug` 后测试仍跑旧产物** | `DEFAULT_BIN` 写死 `build/dev/bin/*.exe`，而回归规范档是 `debug`——于是"改代码 → 建 debug → 跑 e2e"全程测的是上一份 dev 二进制，**断言恒绿**。实测代价：删掉 `points` 序列化后 e2e 仍通过，差点把假绿当反向验证成功。判据：反向验证没红就先怀疑二进制，`ST_PROFILE=debug` 或显式传 `build/debug/bin/x.exe` | `tools/*_e2e.py` DEFAULT_BIN |
| **`Viewport::fit_to_view` 换文档后无效** | 它读子元素的 `content_size()`，而换了文档后子元素还没重新 `measure`（即使先 `mark_layout_dirty()`）——实测 view=876x662 / doc=1920x1080，调用后 zoom 纹丝不动。要让大图装进小视口，**改渲染尺寸**而不是改缩放 | `apps/louyue/main.cpp`；README §×镂月海报面 |

## 场景 9：下结论 / 归因（元层面，最贵的一类）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **结论与实测矛盾时先怀疑尺子** | 本轮三次"指标说代码不对"实际都是量法错（手写小数、选色前提不成立、脚本编码） | `DOC_USABILITY_FINDINGS.md`；`DESIGN.md` §8.2 第 49 条 |
| **"整体更锐"≠"彼此更均匀"** | 网格拟合那次：旧指标一路涨而用户每次说更差——它把两个问题混成一个 | `perceptual_changes.md` |
| **别把框架缺陷当"用法不对"** | 判定方法：去读框架源码里那个函数——内部自相矛盾就是缺陷（实测：坐标算错被绕了三四种写法） | 子Agent 提示词「发现框架问题时」 |
| **先修测量口径，再谈归因** | `PAINT_DIAGNOSIS.md` §0 就是"先修一个测量口径缺陷，否则所有归因都是错的" | `PAINT_DIAGNOSIS.md` §0 |
| **跨片比较必须同采样间隔** | 拿 10fps 抽的片与 30fps 抽的片比，间隔差 3 倍→运动量本就差 3 倍；据此得出「差 5.3 倍」是假的（实测踩过一轮） | `caiyun_motion_acceptance.md` |
| **均值会被尖峰支配，必须配中位数/峰值** | 一条「大部分静止 + 两次剧烈运动」的片，均值可以和有持续微动的片一样高，节奏却相反 | 同上 |
| **量化验收要用「同口径对照」，不是绝对阈值** | 不同风格的合理运动量差一个数量级；能比的只有「与已知好的参照片的相对关系」 | 同上（`motion_qa --ref`） |
| **判据的分辨率决定了能验收什么** | 32×18 网格在 1080p 下每格 60px，1~2px 位移被格内平均抹掉（微动改了半天数据仍为 0.00）；要验收细微观感得换细网格或元素追踪 | 同上 |
| **「元素小」不等于「内容少」** | 实测把卡片做成占画面 60%，而参照片是点 14px + 留白 85%——前者是「笨」不是「满」；高级感来自**元素细 + 内容满 + 留白多** | `caiyun_motion_acceptance.md` |
| **强运动段要「长」不是「快」** | 0.4s 快闪峰值只有 4.8，1.6s 长横掠有 48.8（10 倍）；一帧内飞出画面 = 观众只看到东西消失 | 同上 |
| **「最后一帧」口径的指标，不核对帧号前进就完全不可信**〔量具〕 | `metrics.paint_ms` / `last_frame_ms` 报的是**最后一帧**。应用空闲（帧循环已收敛）时它会把同一个旧值**一直重复报**——实测读四次都是 `43.505ms`、`frames` 一直停在 4，于是被当成“每帧 43ms 的稳态”，据此推出“默认路径比显式 `--st-renderer gpu` 慢 8 倍、靶子是文字混合”，整条归因链的前提都是假的（真实稳态 **2.6~3.0ms**，两条路径一致）。**判据：读这类值必须先记下 `frames`，触发一次真改像素的操作，**等 `frames` 真的增大**再读**；否则你量的是“它没在动” | `src/control/server.cpp` 的 `handle_metrics`；`tmp/gbcode_renderer_ab.py` 的 `next_frame()`；实测 2026-11-08（同一帧被读四次；变帧后 auto 43.9→3.0 / gpu 6.0→2.7） |
| **采样间隔比现象还慢 = 没异议的“没测到”**〔量具〕 | 用屏幕 `BitBlt` 查一段 100~133ms 的黑屏，实测**单次 `BitBlt` 阻塞 262ms**（DWM 合成内部同步）、采样间隔 130~350ms——比待测现象还长，于是“没采到黑”完全可以只是没抽中。而同样条件下 `DwmFlush()` 加不加都一样（阻塞不在那里）。**先在空转里量一次单次采集成本**，确认它远小于现象时宽，否则换通道（应用内 `capture`/日志埋点）而不是加压采样 | `tmp/gbcode_startup_black_probe2.py` 与 `gbcode_black_fast.py` 的实测；本次代价：前面几版“0ms 结论”全部作废 |
| **“这个子进程调用快不快”不能凭印象回答**〔量工具身〕 | 被问到“git 探测是不是异步的”时，先分清**接口形态**（同步 `process::run` vs 后台线程 + `post_ui`）与**实际代价**——两者都要给数。实测 `git status --porcelain=v1 -b` 在本仓（2051 文件）**513ms/次**（5 次 2565ms），而调用点全在主线程 ⇒ 每一次都是半秒级冻结。**量法**：`invoke` 往返时长量主线程是否被占住（同步 **332ms** vs 异步 **6ms**），不要只读代码下结论 | 本轮实测；`apps/gbcode/page_actions.cpp` 的 `refresh_git` / `adopt_git_snapshot` |
| **同一种“主线程跑子进程”的坑会反复出现**（每次都像新问题） | 这个仓已有两份同样的实录：`ensure_git_log` 一次跑 9 条 git 子进程 **3300ms**（首帧后第一帧冻住）、`refresh_git` 一次 `git status` **513ms**（每次暂存/切工作区都冻）。它们的**修法同构**：后台只跑子进程、`post_ui` 回主线程写 `State`。新接任何子进程类读取时，先问一句“它在主线程上吗、最坏多久”，不要等用户报卡顶 | `page_actions.cpp` 的 `ensure_git_log`（含 3300ms 实测）与 `refresh_git` |
| **缓存失效条件要覆盖“用户真正的写入路径”**〔缓存〕 | 只在“显式刷新/换工作区”作废的清单缓存，会漏掉最常见的路径：用户在工作区里**新建文件**、外部工具/git/agent 写盘。实测症状是“Ctrl+P 永远找不到刚建的文件”（`match_count=0`），而磁盘上文件确实在。先穷举**谁会让数据变**（人、编辑器、外部进程），再决定是挂事件还是给 TTL（本仓选 2s TTL：枚举在大仓数百毫秒，不能每次按键都跑）。回退验证：去掉 TTL ⇒ 必 0 | `page_actions.cpp` 的 `workspace_files` |
| **“统一改用快库”要逐档看它的默认取舍是否与各调用方相合**〔接入〕 | 把 Ctrl+P 与内容搜索改到同一个 `enumerate` 之后，默认 `BinaryFilter::kByExtension` 把 `binary.bin` 从快速打开里弄没了（`match_count=0`），而内容搜索自己会用 mmap 判二进制、根本不需要这层预筛。**一份清单服务两个消费方时，取“并集”，各自再按需筛**——上限同理（4 MiB 上限对大日志是错取舍） | 同上；`include/st/search/search.hpp` 的 `BinaryFilter` 注释 |

## 场景 10：写文档 / 提交

| 坑 | 一句话 | 出处 |
|---|---|---|
| **数字必须实测且注明口径** | 用例数有"源码声明 1062 / 实跑 994 / `--list` 1077"三个口径，混用会对不上 | `docs/README.md` 写作约定 |
| **状态以代码为准** | 写着"待做"却已完成会误导（实测：`LOUYUE_CAIYUN.md` 在实现后仍标"代码未动"） | `docs/README.md` 写作约定 |
| **章节号是接口** | 被源码注释引用；重编号会静默打断论证链（先 grep `§`） | `docs/README.md` 写作约定 |
| **待做项必须在 P0/P1/P2 章内** | 散在历史章里肉眼扫不到 = 不存在（实测 39 条散落）；`check_docs` 会拦 | `BACKLOG.md` 头部结构约定 |
| **新知识写哪份** | 框架缺陷→BACKLOG / 方法→专题手册 / 子Agent 纪律→提示词 / 改动缘由→git 提交 / 一次性过程→**不要单开文件** | `docs/README.md`「新知识该写哪份」 |

## 场景 11：构建期与跨层功能（2026-10-11 清账轮沉淀）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **构建报错可能完全指不到真因** | 「无法启动 'g++.exe': 文件名或扩展名太长」看着像文件名问题，真因是**命令行总长**超 `CreateProcessW` 上限；查到它花了数轮 | `BACKLOG.md`「顺带根治的构建期真缺陷」 |
| **时好时坏的构建失败先怀疑"规模临界"** | 同一命令有时成功有时失败 → 不是环境抖动，而是"取决于多少单元需重编"的临界；当成抖动会白等很多轮 | 同上 |
| **「长得像 X 就当成 X」是启发式的经典错法** | 用"含 `.o` 或 `build/` 就当对象文件"挑参数，把 `-o` 的产物路径也挑走了 → 报 `could not open ...exe`（看着像产物不存在）。**该由调用方显式给出，不该猜** | 同上 |
| **同一件事在多个入口各写一份＝口径必然分家** | `dbghelp`/`nanosrv` 在自举脚本、框架清单、默认库表三处各不相同，导致独立工程链接**长期失败**。看到"三个入口同一份清单"就该收敛到一处。**已收敛（2026-10-12）**：五处清单（bootstrap.ps1/sh、st.pkg 两处 toolchains、build.cpp 默认表）统一到仓库根 `link-libs.txt`（纯文本按平台分节），自举脚本与 `default_system_libs` 都读它，读不到时用同值内置兑底（独立工程场景）。加新系统库只改 link-libs.txt 一处 | `link-libs.txt` 头注释；`build.cpp:default_system_libs` |
| **Windows 上 `core.autocrlf=true` 会让补丁对不上** | 工作区 CRLF、`git diff` 给 LF → 补丁报 `does not apply`；表现极具误导性（**手工验证 OK、脚本里失败**） | 一次性脚本，已删（结论自足） |
| **数据算对了、界面没接上** | B6 副行（`List::Entry` 缺字段→`dsl` 的值被静默丢弃）与 B7 行内区间各撞一次。**跨层功能必须有一层断言"它在下一层真的出现"** | `BACKLOG.md` 已完成段的方法论前言 |
| **有权威来源的状态，别在本地再存一份** | 组件自维护 `hex_focused_` 而 `TextInput` 只投给 `UiRoot::focused_` → 「点了输入框敲字没反应」。改用框架焦点 + 未上树时退化 | 同上（B10） |
| **无头/未就绪时"量尺"返回 0，别据此算布局** | `TextPort` 为空时 `measure()` 得 0，品牌区宽度退化成 0；改用**保守估宽**（不需要量尺） | 同上（B4） |
| **新增一个测试/源文件可能整批构建失败** | 单元数逼近命令行上限时，**先修构建器**（响应文件退路），否则每个新文件都在赌运气 | 同上 |
| **行号/偏移有三种坐标，混一次就全错** | unified diff 的 hunk 头行号（1 起）/ `hunk.lines` 下标（0 起）/ 编辑器 model 行（1 起）；霜天的 `DiagnosticMark` 与 `selection()` 是**字节**偏移 | `DESIGN.md` §4.2.13、`code_editor.hpp` |
| **极窄元素上"边缘带"会吃掉整个本体** | 2px 宽片段的左右边缘带各占 1px，中点两边都满足 → 「想移动却变成修剪」。宽度要**严格小于半宽**，判据用半开区间 | `src/ui/timeline.cpp` `hit_test` |
| **吸附不能吸到自己** | 不排除被拖的那个元素，它会永远吸在原位 → 「拖不动」。阈值要用**像素**（用毫秒会让"放大后吸附极难触发"） | 同上 `Model::snap` |
| **合并里"两侧改成同一内容"不是冲突** | 当冲突处理会让用户在两份一模一样的内容里选，纯属噪音 | `include/st/text/merge.hpp` |

## 场景 12：测试与验证路径（2026-10-11 C 轮沉淀）

| 坑 | 一句话 | 出处 |
|---|---|---|
| **用例里的未捕获异常会带走整个测试进程** | `Json::get<int>()` 对 null **抛**（不是断言失败）；逃到用例线程入口 = `terminate` ⇒ 整套 1268 条用例在第 800 条处消失，前面几百条 PASS 全部作废。框架层已加异常边界（记 FAIL 并继续） | `src/test/test_runner.cpp` |
| **"分片绿"不等于"测试全绿"** | `--test-jobs N` 分片**碰巧**避开某些用例；我这一轮先信了分片结果，后来才发现单进程全跑必崩。**判据要用最长的那条路径（全跑）** | `BACKLOG.md` C 轮说明 |
| **崩溃会掩盖真正的缺陷** | `expose` 挂错命名空间 → 后续断言拿到 null → 抛异常 → 整进程 terminate。于是报出来只是"跑到某处崩了"，而"`app.add` 不是函数"这个真因被藏了很久。**先修异常边界，缺陷自己会浮出来** | 同上 |
| **测试输出绕过了日志镜像（只进终端、不进文件）**〔测试日志〕 | `test_runner.cpp` 全程用裸 `std::fprintf(stdout, …)` 打 PASS/FAIL/断言消息——而文件镜像挂在 `st::print` 上（`console_log::mirror`），于是**逐用例结果只存在于终端**。分片并行时 16 片输出交错，调用方（智能体工具只给尾部、CI 只存末尾 N 行）看到的是“失败用例（1）”但**永远看不到是哪一条、断言是什么**，只能重跑。修法：测试输出统一走 `st::print`（双出口：控制台 + `.st/logs/test-shard-<i>-of-<n>.log`），且分片进程自己 `console_log::open`。**判据**：给 `ST_TEST_SHARD_LOG` 跑一次，日志里必须有 `PASS <用例名>` 行（回退后只剩汇总行 = 39 B vs 405 B） | `src/test/test_runner.cpp`、`src/pkg/build.cpp` 的 `run_shards`；实测 2026-10-27 |
| **二进制比源码旧时，验证是假的** | `st build` **不包含**测试目标；`st test` 才会编它。删掉 `st_tests.exe` 后重建期间又跑了几轮"验证"，读到的全是旧行为（一度以为"改了没用"） | `src/pkg/build.cpp` |
| **文件被占用时 `ld` 报 permission denied** | 后台任务（gdb / 长跑的测试）握着 exe；`Get-Process` 未必显示得到。**先 `bg_task action=list` 看有没有在跑的东西** | 实测 |
| **整进程崩溃时 JUnit 报告也不会写** | 写报告在跑完之后；崩了就没有报告 ⇒ CI 上表现为"没有结果"而不是"有失败" | `src/test/test_main.cpp` |
| **异常边界只该包"用例体"** | 包住用例体（`item.body()`）而不包整个 runner：框架自己的簿记出问题应当照常崩（那是框架 bug，不该被当成用例失败） | `src/test/test_runner.cpp` |

## 场景 13：把"数据层已完成"当交付物

| 坑 | 一句话 | 出处 |
|---|---|---|
| **数据算对了，用户看不见** | 两次清账里反复出现：`Model`/`plan` 全绿而**界面上什么都没有**。跨层功能必须有一层断言"它在下一层真的出现"（像素级） | `BACKLOG.md` 两轮清账 |
| **界面层的假绿比数据层更隐蔽** | `set_x(true)` 返回 true ≠ 画对了。用 `Canvas` 取像素断言（开关两种状态画面**不同**），比断言 setter 值强得多 | `tests/ui_diff_staging_test.cpp` |
| **辅助函数的过滤条件也是假护栏** | `patch_payload` 第一版只收 `+`/`-` 开头的行，于是"未选中的删除行降级成上下文"这条断言**永远失败**——而补丁其实是对的（探针打出来明明白白有一行 ` old2`） | 同上 |
| **先后两条一起跑才崩 = 跨用例状态污染** | 单跑全过、连跑必崩。定位靠 `--shard i/N` 缩小 + gdb 抓抛出点，**不要**先怀疑"环境抖动" | `BACKLOG.md` C 轮 |
| **「环境瞬态」标签会掩盖真 bug** | 100% 可复现的崩仍被当成环境瞬态——本案前期误判三次（代码 bisect/ASan/环境逐个排除，其实先查二进制新旧就能定位）。**复现率 100% 时先查二进制链路再怀疑环境**；陈旧链接+inline 变量尺寸错配的崩签名 = bad_alloc/0xC0000005 出现在小分配/收尾处 | 实测 2026-10-16；`.evolve/troubleshooting.md` |
| **`-Wshadow`/`-Wconversion` 是结构错误的探测器** | 手工搬移代码块时括号数错 ⇒ `paint_content` 的行循环被提前关闭 ⇒ 后面几十条 `-Wshadow` 报"变量遮蔽"。**编译器先于运行期发现了它** | `src/ui/components/code_editor.cpp` |

## 场景 14：改内存 / 产物大小（资源类指标）
| 坑 | 一句话 | 出处 |
|---|---|---|
| **`thread_local` 缓存的真实代价是内存** | 字体的 `load_face_cached` 原先是 `thread_local`：Tasks 池 8 线程里任何非首线程首次碰字体都会**重新整读全部字体文件**（最坏 8×86MB）。且计数器也是线程局部时，“别的线程又读了一遍”在数字上根本看不见 | `src/text/text.cpp` 的 `load_face_cached` 注释 |
| **“整读进 vector”与“内存映射”的差别在内存归属** | 不是快慢：`read_bytes` 是私有堆副本（常驻到 free），`mmap`/`CreateFileMapping` 是文件页的共享副本（压力下系统可回收）。字体链 15 个 face 的 ~86MB 常驻就是整读造成的 | `include/st/core/fs.hpp` 的 `MappedFile` 注释 |
| **Windows 映射必须带 `FILE_SHARE_DELETE`** | 不加它，映射存活期间字体文件**无法删除/改名**（用户重装字体报“文件被占用”）；加上它映射仍读到旧内容，但不锁路径 | `src/core/platform_fs_map.cpp` 的 `open_file_mapping` 注释 |
| **POSIX 上 `open` 目录会成功，`mmap` 才报 `ENODEV`** | 报错文本看着像硬件问题。显式挡目录，给可行动的理由 | 同上 |
| **`-g1` 对 C++ 模板实例仍然很大** | 设计预期“只行号表所以小”，实测 `st.exe` dev 档 76.96MB **其中 89% 是 `.debug_*`**（模板/内联函数照样生成 DIE 骨架）。链接后 `objcopy` 三步（`--only-keep-debug` / `--strip-debug` / `--add-gnu-debuglink`）→ 4.59MB，调试能力不丢 | `src/pkg/build.cpp` 的 `separate_debug_info` 注释 |
| **`objcopy --strip-debug` 会刷新产物 mtime** | 拿“`.debug` 比产物新”做幂等判据**恒假**（每次重链都白跑三遍）。正确判据是 `objdump -h` 看产物里还有没有 `.debug_info` | 同上（本轮被自己的用例抓住） |
| **“`.debug` 已存在”不是“已分离”** | 重链后 `.debug` 是**上一次的**符号，产物却是新的新的——此时跳过 = **新产物的调试信息永久丢失**。宁多跑一遍不丢符号 | 同上 |
| **系统头只能在 `platform_*`（包括这次）** | 第一版把 `mmap` 实现直接写进 `fs.cpp`，`st lint` 当场报两条 L14。规则的价值正在这里：把“顺手在通用层塞平台代码”变成必须跨过的一道门 | `include/st/core/fs_map.hpp` 的说明 |
| **无头路径不该探测 GPU** | `auto` 会真的建 D3D11 设备：+53MB / +55 线程 / +4.6GB 虚拟地址（驱动进程内常驻），全付在“任何像素产生之前”。无头缺省应为软件光栅器 | `src/shell/backend.cpp` 的 `HeadlessBackend` 注释 |
| **“先量内存再动手”而不是先改上限** | 缓存几十 MiB，而字体整读 86MB + 驱动常驻 53MB——不分解就去改缓存上限（小项）是拿大项换小项 | `DESIGN.md` §11.1 的内存去向表 |
| **优化前先量“这段到底占几成”** | 本仓是“先量再改”的纪律最好的例子：上屏（present）在 X11 1080p 占整帧 **27%**，而它与绘制同量级——不量就会去优化已经很快的绘制。且**介质与范围是两个独立病因**（共享内存 vs 只送损坏区），分别值得做 | `tools/x11_present_probe.cpp`；`DESIGN.md` §4.6.2 |
| **优化窗口后端的“上屏”必须先问清缓冲是单块还是多块** | X11 可以只送损坏区（每次都把同一块画布推给服务端），而 Wayland 是**双缓冲**（交替 attach，每块都必须是完整帧）——同样改法会让另一块停在旧内容（交替提交时闪烁）。**同一个 `set_present_region` 契约在两个后端的合法解释不同**，这不是接口设计失误而是事实差异 | `src/shell/platform_wayland.cpp` 的 `commit_frame` 注释 |
| **“存住上层资源”的判据要覆盖所有路径** | X11 上屏缓冲两条路径（共享段 / 私有 vector），而就绪判据只看了 `image_`（私有路径的句柄）⇒ SHM 路径**每帧重走一遍 shmget+shmat+attach+XSync+拆段**（比上屏本身还贵：送显 6.2 vs 2.0 ms）。共用检查必须写成 `(A 非空 || B 非空) && 尺寸相符` | `src/shell/platform_x11.cpp` 的 `prepare_backbuffer` 注释；实测 2026-10-16 |
| **“存住上层资源”这类缺陷的症状是“慢而不错”** | 它不会崩、不会报错、截图也对——只表现为一个恒定的时间开销（每帧建段）。**逆向验证也拦不住它**（断言全绿）——只能靠日志刷屏（本次每帧一条 “上屏走 MIT-SHM”）与数字对不上（实测值远低于探针预期）发现 | 同上 |

## 场景 15：写逆向验证脚本（回退→变红→恢复）

> 这类脚本的每一行都是为了避开一个**已实测过的假绿**。开工前先扫这一节。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **「回退后变红」红在构建阶段 = 假红（与假绿正好相反）** | `and_then` 的回退实现（误用 `transform`）让返回类型从 `expected<T,E>` 变成双层 `expected<expected<T,E>,E>`；而 `ST_CHECK_EQ` 会用 `std::format` 拼失败信息，**libstdc++ 没有 `expected` 的 `formatter` 特化** ⇒ 整个翻译单元编不过。看上去“回退后变红了”，其实**一条断言都没跑到**（报错是 `static assertion failed: std::formatter must be specialized`）。三条处置：① 断言**不格式化嵌套 `expected`**（先转成 `bool`/标量）；② 主要判据用**类型检查**（`std::same_as<decltype(...), expected<int,E>>` 转 `bool`），因为“平链 vs 双层”才是 `and_then`/`transform` 的真区别；③ 回退后**必须看失败输出是哪一类**——`FAIL … 断言失败` 才算抓到，`编译失败/产物未产出` 一律当作没验证 | `tests/core_cxx23_contract_test.cpp` 的 `result_monadic_short_circuits_on_error` 注释；实测 2026-10-17 |
| **只观察副作用对某些语义差异没有分辨力** | 同一条用例：`transform` 与 `and_then` 在成功态**都**调回调、失败态**都**短路，于是“回调被调了/没被调”两条断言在回退后**全绿**（实测就是这样假绿的）。分辨率必须落在**两者真正不同的地方**（这里是返回类型），不能落在“看上去也合理的区别”上 | 同上；`CONVENTIONS.md` §7.1 |
| **「回退后 0 条红」有三种成因，根因与处置完全不同** | 逆向验证报「回退后 0 条红」时**先分清是哪一种**——它可能是**测试没判别力**（补测试/加压）、也可能是**回退本身是空操作**（改回退写法）、还可能是**回退版压根没编译过**（保证能编译 + 防旧 mtime）。三者混同会让你朝**错的方向**修（最常见的错：一律当成“测试不行”去加断言，而回退根本没改到东西）。① **零红没报分辨力**——现象：少 `exec` 与带 `exec` 两形态各 **15 轮、load 3.8 都 15/15 绿**，据此判「`exec` 非必要」；真相：加压 24 路、load 9.92、30 轮后**少 `exec` 红 4/30、带 `exec` 红 0/30**，前一结论被推翻。根因=**分辨力不足**（4/30≈13% 的失败率，15 轮的检出概率只有 ~12%）。处置=**加压或结构性放大窗口，并报出轮数 + 对照条件（负载/并发/形态）+ 检出下限**（N 轮全绿只说明 p ≲ 3/N）。② **回退是空操作**——现象：回退写成 `if (pattern.length < 0) return false`，形参长度永不 `<0` ⇒ 行为一点没变、全套仍绿，逆向验证当场报「[假绿] 回退后 0 条红」。根因=**回退没改到东西**（不是测试不行）。处置=**改回退写法让它真的改变行为**（`pattern.length >= 0` 恒真 ⇒ 永远走到 `return false`；实测 tsc rc=0、3 条变红且命中期望用例）。③ **回退版编译不过**——现象：字面 `false` 或被 `const` 收窄的条件触发 unreachable-code 诊断 ⇒ 编译失败，**跑的是上一份二进制/旧模块**，于是“全绿”。根因=**根本没跑到新代码**。处置=**回退文本必须能编译过**（保留 `(void)var;`、用恒假但可编译的条件），并防 `copy2` 把旧 mtime 搬回来让增量构建不重编 | `CONVENTIONS.md` §7.1（分辨力）/§7.3（编译过 + mtime）；① 见本文件场景 2 的「没报分辨力的『零红』不是判据」与 `tools/pty_form_reverse_verify.py` 的模块 docstring（15/15 vs 4/30，实测 2026-10-17）；② 见 `packages/agents/src/agents/shengsheng/reverse_verify.py` 里 `isSelfMatch` 的 `5b494802` 回退注释（`pattern.length`）；③ 见同文件头部「② 回退文本编译不过」与本节「判『编译成功』不能用退出码」；本节「回退测例要真能区分修复」是 ① 的同族另一副面孔 |
| **判“编译成功”不能用退出码** | `st test` 有失败用例时也返回非 0——而那正是我们要的“变红”。用退出码判会把自己的“测试红了”误判成“编译失败”，于是**整条用例被当成无效**而跳过 | `tools/present_reverse_verify.py` 的 `build()` 注释 |
| **测试输出带 ANSI 颜色码** | `\x1b[32mPASS\x1b[0m …`——不剥掉的话 `startswith("PASS ")` **永远不成立**，于是每条都报“全绿”（恒假的假绿判据）。本轮四条全报 0 passed，而单跑二进制明明是红的 | 同上 `run()` 注释 |
| **档位必须编译与运行一致** | `st test` 默认 **debug**，而脚本读 `build/dev/bin/st_tests`——不显式 `--profile dev` 就是“编 debug × 跑 dev”，永远读旧二进制 | 同上 |
| **回退测例要真能区分修复** | “向外取整”那条最初写的用例（`{7,0,3,3}` ×1.5 → 10.0~15.0）下 ceil 与 floor **结果相同**，回退后测试仍是绿的——**逆向验证当场把它抓成“假绿”报了出来**。挑用例时要问：这个输入下，修复与缺陷的**行为真的不同吗** | 同上 `CASES` 的注释；`tests/shell_backend_test.cpp` 的 `★` 用例 | 修“圆角发虚”时在覆盖率混合里加回“整行逐像素累加”，它**遮蔽了 `simd::blend_row` 的 full-span 快路径**（而上游 `merge_runs` 早已合并了重叠段）——圆角填充 **1.32× → 26.7×（20 倍），而门禁一直在报，只是没人看**。修法：保留累加（正确性需要它）但按 alpha 字节分组走 SIMD | `src/raster/canvas.cpp` 的 `blend_coverage_runs` 注释 |
| **基准分母不能是“可向量化到不像话”的量** | 性能门禁的分母是“清屏”（纯 `memset`，SIMD 快路径），而被测是标量 AA 光栅化——两者对 `-O` 响应不同，于是**同一负载的比值在 release 2.03× / dev 3.23×**、文本甚至反向。用它做门禁只能锁定单一优化档 | `tests/raster_bench_test.cpp` 的 `calibration_profile()` 注释 |
| **“比值型”断言要认档（与 san 同一口径）** | 不把阈值按档放宽（那会真的把 release 门禁变松），而是非标定档**如实跳过并说明**；`__OPTIMIZE__` 在 `-O1` 就定义，区分不出档位——本仓用 `NDEBUG`（只有 release 带） | 同上 |
| **性能红要先分清“环境”与“真回归”** | 本次差点把它归为“容器环境慢”（因为其它三项都吻合），实际是**一个真回归**。分辨法：① 比值是相对量，机器慢会**同时**抬高分子分母；② 用**同几何**的对照（同尺寸非对齐直角）比绝对耗时——两者一致就说明是路径本身慢 | `tools/rounded_fill_probe.cpp` 与 `docs/BACKLOG.md` 的性能门禁条 |
| **“不可定向验证”的判据等于没判据** | 测试里写 `if (false)` 把被测代码禁用后**用例仍然 PASS** —— 因为它被同一函数的另一条分支满足了。修法：把整形/判定逻辑抽成**纯函数**再断言两条分支（`describe_script_failure`）；**新增判据一定要做一次禁用实验** | `src/ext/script.cpp` 与 `tests/ext_script_test.cpp` |
| **同一引擎的行为可能随构建档不同** | QuickJS 的 OOM 在 release 档产出真异常（英文 `out of memory`）、在 dev 档异常对象**不可用**（走空描述分支）——于是同一个缺陷一档红一档绿，只靠“真跑脚本”根本测不准 | 同上 |
| **优化要和画质一起量（两者不可兼职）** | 解析扫描线降了 4~5 倍耗时，却带 **0.56% 像素差**（板阶被抹平）。同一项改动要同时报“比值 **与** 像素差”两个数，差超过噪声就不算“等价优化” | `tools/raster_pixel_diff.py`、`docs/BACKLOG.md` 的圆角填充条 |
| **锚点会过期：旧修复的特征串可能正是新修复要消灭的缺陷形状** | 修复锚点是「某缺陷不会回来」的钉子，但缺陷被消灭时，描述它的特征串往往**正是**新修复要删掉的形状——留着旧锚点等于在源码里把缺陷钉住：要让它通过，就得把 bug 写回去。本仓真案例：锚点曾写 `("运行态 ctx 判据", "const ctxOver = … > WORKER_CTX_LIMIT")`，而「拿复用建议线当模型窗口上限」正是拆两量那一单消灭的缺陷——留着它 ① 锚点永久缺失 ⇒ 每息误报「修复被回退」；② 后来人为让锚点过而把 bug 写回去。**两条纪律**：消灭缺陷时**同步改掉描述它的锚点**（改成只有新修复存在才成立的特征串）；**收单前跑一次锚点检查**（`python3 tools/shengsheng_sentinel.py --anchors`，任一 `present: false` 即拒收，台账写清哪个锚点退化/对应哪个提交）。为何比测试多一层：测试可能覆盖不全，锚点检查是「我以为我写了，现在确认它还在文件里」。**同型陷阱**：锚点串若只落在**注释行**，它守的是文档不是行为（实现删了注释还在 ⇒ 恒绿；详见本节「锚点只在注释里」） | `tools/shengsheng_sentinel.py` 的 `ANCHORS` + `RETIRED_SHAPES`/`stale_anchor_hints`（真案例 `1939b64f`→`e4181ef1`）；`packages/agents/src/agents/shengsheng/shengsheng.md` §六「收单纪律」；`tools/sentinel_anchor_stale_drill.py`（退化→必红的逆向验证） |
| **锚点只在注释里 ⇒ 守的是文档不是行为** | **现象**：锚点检查报 `present: true`、全套全绿，但那个特征串只落在**注释行**——实现早被拿掉或已改写，注释还留着（**锚点恒绿而修复已经没了**）。**根因**：锚点只证明「某个字符串还在」，不证明「那行代码还在」——它与「行为被守住了」不是一回事。**处置**：**分行统计**而不是全文命中——只认**行首**的注释前缀（`//`、`#`、`*`、`--`、`<!--`），分开报「总命中」与「代码行命中」；**代码行为 0 而总命中 >0** 就报出来。**但必须是提示，不是判退化**：两个判据都可能误伤（锚点也可能故意钉一句注释里的常量说明），判错的代价是有人去「修」一个没坏的锚点、或为了让告警消失而改动好代码——**代价不对称**，故只报 `comment_only` 提示，由收单的人做一次判断 | `tools/shengsheng_sentinel.py` 的 `_anchor_hit_lines` / `stale_anchor_hints`（提交 `7050b7e1`）；本节上一条「锚点会过期」末尾的同型陷阱 |

## 场景 16：提交与交付（你要把这一单的改动落进仓）

> 同一棵工作树可能同时跑着别人的活。开工前先扫这一节——**这一节的三条都是用别人的劳动换的**。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **宽范围暂存会带走别的 worker 的未跟踪文件** | `git add -A` / `.` / `-u` / `commit -a` 把工作树里**别人的成果**一起提交。**根因是守卫的缺口，不是粗心**：`edit`/`write` 的「防陈旧覆盖守卫」只管**已跟踪文件**的修改，管不了未跟踪的新文件（`??`）——**谁 add 谁带走**，而新增文件恰是 worker 最常产出的东西（新模块、新用例）。实测（2026-10-17，本仓）：worker `shared-lease` 的 `856ba9bb` 带走了另一个**仍在跑**的 worker（`retire-tree`，当时 384 消息）两份未完成交付物——`proc-tree.ts`（**+596**）与 `shengsheng-retire-tree.test.ts`（**+573**），而提交说明里只字未提。内容没丢，但：另一个 worker 按「我还没提交」继续干 → 重复劳动/旧基线；台账归属记错；有缺陷时责任人定错。**判据**：`git add -- <逐个路径>`；提交前 `git diff --cached --name-status` 逐行核对，出现不在工单清单里的文件就**停下**；工作树有 `??` 时先问「这是谁的新文件」 | `packages/agents/src/agents/shengsheng/commit-scope.ts` 头部；`shengsheng.md` 第六节；实测 2026-10-17 |
| **「核过没问题」与「读不到」必须分开报** | 提交范围核对（`collect action=review`）在读不到 git（不在仓内/没装 git/沙箱）时若只说「无异常」，等于**在最需要警报的环境里安静**。三态必须分开：读不到 ⇒ 明说「本项未核」；核过无异常 ⇒ 明说「已核 N/N 均在工单内」；有疑 ⇒ 逐行列出。与「0 命中与读不到必须是两个数」同型，只是换到 git 这一侧 | `commit-scope.ts` 的 `readLastCommit` 注释；`shengsheng.ts` 的 `auditCommitScope` |
| **`--name-status` 与 `--numstat` 同传时前者胜出** | `git log --name-status --numstat` 里 **numstat 行根本不出现**——于是「+596」这个**事故最重要的特征**被静默丢掉（实测：首版就这么写，用例里所有文件都显示成“（二进制）”）。要两个都要，用 `--raw --numstat`（raw 块 + numstat 块各自成块） | `commit-scope.ts` 的 `parseLastCommit` 注释；实测 2026-10-17 |

## 场景 17：验收一单「机制类」交付（拦截 / 闸门 / 清理 / 权限 / 范围限制）

> **总判据：正向通过 + 反向通过 + 会红的反证 = 三缺一不算交付。**
> 三者是同一件事的三个层次，各自证明的事完全不同（下面表格第一条把三者并列说清）。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **只有正向断言 = 半个证人** | **正向通过**（「该做的做了」）只证明**「我要做的事对不对」**；**反向通过**（「不该动的没动」：不得 X / 其它 Y 必须不受影响 / 不属于自己的 Z 必须仍存在）才证明**「我不该碰的东西有没有被碰到」**；**会红的反证**（退回实现必须变红）才证明**判据本身有判别力**。⇒ **三缺一不算交付。** 缺正向是「没做」；缺反证是「不知道判据是不是恒绿的仪式」；**缺反向最危险——它是三者里唯一不会自己喊出来的**：正向缺失会红，反证缺失会在回退时暴露，而「碰了不该碰的」在正常路径上**毫无信号**。本仓实测代价（两起都是「只验了正向」）：① 1169 行被带走——`shared-lease` 的 `856ba9bb` 用宽范围暂存把另一条仍在跑的线两份未完成交付物（`proc-tree.ts` +596、`shengsheng-retire-tree.test.ts` +573）一起提交，当时没有「**不得包含别人的文件**」这条反向断言；② 并发 build 写坏缓存——同一窗口有人用 **10 路并发 `st build`** 写坏全机共享对象缓存，当时没有「**不得影响他人构建**」这条断言。两个正面标杆：`retire-tree`（`a6556005`）构造 **5 个进程覆盖 4 种归因**，扫 417 个只挑 3 个——应杀的 3 个（自己的标记 125820 / 自己标记+fork 125821 / 递归找到的孙进程 125824）**已不在 ✓**，不得杀的 3 个（无标记 125822、125825，以及**别人的标记 ffff…（125823）——绝不能杀**）**仍活着 ✓**；它的自述是**「丢掉『标记属别的会话就不碰』这一条，就等于『把全机同名的都杀了』——反向用例必须把它拦住（跨线祸及比不杀更坏）」**。`shared-lease`（`856ba9bb`）另一面：同仓 B 根被顺延（回显五要素 + 标「跨线」），**不同 git 仓的 C 根照派**（资源名是不同键 `repo:.../gebai:...` vs `repo:.../other-repo:...`）——那条反向用例才是「**不会把所有人互相锁死**」的证据 | `packages/agents/src/agents/shengsheng/shengsheng.md` 第六节；`packages/agents/scripts/reverse_verify_retire_tree.py` 的案例 B（退回「按命令行猜归因」必须变红）；`packages/agents/src/agents/shengsheng/shengsheng-retire-tree.test.ts` 的「真场景」用例；`CONVENTIONS.md` §7.3；实测 2026-10-17 |

**派单侧配套**：机制类工单的 `deliver` **必须含一条反向断言（不是可选项）**，句式可照抄——「反向验收：构造 <不属于本单的对象>，本单动作后它**必须不受影响**（否则会 <具体祸及>）」。三个占位（对象 / 不得发生的动作 / 具体祸及）缺任一处，这条断言就无法判真假，也就无法据此拒收。

**收单侧配套**：反向断言要能**真的抓住**它声称防的事——把实现退回去（如把「标记属别的会话就不碰」改成恒真）之后，那条反向用例**必须红**；不红就说明它写的是注释而不是判据（与场景 15「回退后 0 条红」三种成因同源）。

## 场景 18：改窗口呈现 / 上屏路径（`present` / DIB / swapchain）

> **总判据：窗口「看起来在」与「真的画上去了」是两件事。**
> 可见、命中测试正常、按钮点击有回调、`present_ms` 有值、`frames` 在涨——**这五样全齐**，
> 屏幕依然可以是空的。唯一可信的观测是**从桌面 DC 直接取窗口区域的像素**。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **早退守卫会跟「惰性重建」互锁** | `blit()` 的第一步就是 `ensure_dib()`（重建责任在它身上），而 `resize_buffers_in_place()` 会**故意** `release_dib()` 惰性丢弃。于是调用方多加一句 `if (dib_ == nullptr) return;` 就构成死锁：丢掉 → 早退 → `blit()` 不执行 → 永不重建 → **窗口从此一片空白**。三处同时存在才彻底发作（`present` / `show_when_ready` / `WM_PAINT`）——只回退一处时系统重绘还能抢救回来，所以「只修一处」也能看着好了。**规矩：惰性资源的**唯一重建入口**不许被调用方的前置守卫绕过** | `src/shell/platform_win32.cpp` 的 `present()` 注释；`tools/present_software_verify.py` |
| **「画布」不等于「画布里有内容」**〔窗口〕 | `Surface::resize` 后的新缓冲内容**未定义**（实测全零），而 `WM_PAINT` 会无条件 `blit()`/`present()`——于是**一块全零画布被贴上去**，盖掉 `show_early` 刚涂好的主题底色，用户看到一段纯黑（实测 1.5x 下 **133ms**、1.0x 下 **99ms**，时长随画布面积增长 = 首帧绘制耗时）。触发链是「`SetWindowPos` 改尺寸 → `WM_SIZE` → `resize_buffers_in_place` → 丢 DIB / 清空画布 → 系统发 `WM_PAINT`」。**修法：用一个单独的状态位回答“画布里有有效内容吗”**（`resize`/重建置假；应用取走画布或 `present` 一帧置真），无内容时贴**主题底色**而不是贴空画布；GPU 路径下无内容时**不要走 swapchain**（交上去就是整窗黑）。⚠ **千万别退回 `if (dib_ != nullptr) return;`**——上一行的死锁就是它 | `src/shell/platform_win32.cpp` 的 `canvas_painted_` / `fill_dib_with_matte` / `WM_PAINT`；实测 2026-11-08（引入点：`347b157e` 去掉 `dib_` 守卫那天） |
| **机器差异让缺陷只在一部分机器上发作** | 同一份代码「别的机器好的」，差别往往在**渲染器最终走了哪条呈现路径**：GPU 路径走 `presenter_->present()`（`DXGI` swapchain）直接 return，**到不了**软件路径那段 GDI blit 代码。回归用例必须**显式 `--st-renderer software` 或 `--st-renderer gpu`**，不能依赖缺省——否则在另一条路径更快的机器上**恒绿** | `tools/present_software_verify.py` 头部；本例实测 2026-10-20 |
| **缺省不是「选一条」而是「先软后硬」** | 不传 `--st-renderer` 时日志第一行写的是 `渲染器选型：software · 显式指定软件光栅器`——**这一行不代表最终状态**。`defer_gpu_`（默认 true）让人先用软件画布秒开，约 500ms 后后台 D3D11 就绪再 `try_upgrade_to_gpu()` 升级。**判当前后端要看 `已升级到 GPU 画布` 那一行或 `metrics.renderer`，不是选型行**；只看首行判“这台机器选了软件”是本仓真实发生过的误读 | `src/shell/platform_win32.cpp` 的 `allocate_buffers`（`wanted` 计算）与 `try_upgrade_to_gpu`；实测 2026-10-30（不传 `--st-renderer`：`software 1.9ms` → 502ms 后 `已升级到 GPU 画布`） |
| **「调用花了多久」不等于「送出去了」** | `present_ms` 度量的是调用耗时，**提前 return 也照样有值**。旧指标里“每帧都没上屏”与“每帧都正常”完全不可区分（这正是空白窗口难查的根因）。上屏与否必须**单独计数**（`present_skipped`），并在控制通道暴露 | `include/st/control/control.hpp` 的 `present_skipped`；`src/control/server.cpp` |
| **验证上屏只能从桌面 DC 取像素** | 应用内 `capture` 截的是**应用自己的画布**——画布一直是对的，所以它对这个缺陷**恒绿**。`PrintWindow` 会触发一次重绘、把瞬态修好。要查“窗口上真是什么样”，用 `GetDC(hwnd)` + `GetPixel`，并与屏幕同位置像素对比：**两者相等**才证明像素真的到了屏幕 | `tools/present_software_verify.py`；本例实测（窗口 DC 全 `0x00000000`，屏幕是下层窗口的深灰） |
| **`GetDC(hwnd)` 拿到的是未初始化的表面** | 窗口 DC 在没有 DIB/后备缓冲时**读出来全是 0**（不是黑，是「没内容」）。看到全 0 不要当成“画黑了”，它更可能是「一次都没写过」——两者修法完全不同 | 本例实测 2026-10-20 |
| **局部上屏与 `DISCARD` swapchain 不共存** | 局部上屏（只 `CopySubresourceRegion` 损坏区）的正确性依赖「后备缓冲保留上一帧内容」，而 `DXGI_SWAP_EFFECT_DISCARD` 的 `Present` 之后**后备缓冲内容未定义**（驱动可随意丢弃/覆写）。两者一配就是：只拷了一小块，其余大部分像素变成**黑块**——而且只在**真 GPU** 机器上发作（软件画布路径根本不走这段代码），CPU 机器上恒绿。**规矩：上屏用局部拷贝前先问“后备缓冲的内容是谁保证的”**；要真做，先换 `FLIP_SEQUENTIAL` 并重做拷贝路径（FLIP 的后备缓冲只读，不能当拷贝目标） | `src/raster/platform_d3d11.cpp` 的 `present()` / `supports_partial_repaint()` 注释；实测 2026-10-30（NVIDIA L20-6Q，`--st-renderer gpu`） |
| **「省一点」的重绘优化会把动画链剪断** | 空帧早退（“损坏区为空就不画”）本身无害，但它与**「消费-重立」协议**相冲突：`request_wake_at` 与 `advance_hover` 都是“本帧建立下一帧的前提”，**前提只能在下一次绘制里建立**。跳过绘制 ⇒ 新的唤醒点/过渡进度永远不登记 ⇒ 第二帧起**永久冻结**（光标不闪、Toast 不走、悬浮高亮卡住）。任何“本帧可以什么都不做”的判据都必须同时放行 **① 到期的定时唤醒 ② 上一帧声明的续帧动画**（不只看损坏区） | `src/ui/ui_root.cpp` 的 `paint_frame` 空帧判据；`tests/ui_wake_frame_test.cpp` / `tests/ui_hover_test.cpp`（`hover_out_to_non_feedback_*`）；实测 2026-10-30 |
| **一行量级的「整块上报」会让增量重绘形同虚设**〔自绘组件〕 | 自带网格/行布局的组件（终端/表格/日志）往往**早已**维护了逐行脏标记（`AnsiScreen::take_dirty_rows`），却没人调——`pump` 里只 `mark_dirty()`（=整个 bounds）。后果：占视口 30% 的终端一次按键就与其它元素合并过 55% 阈值 ⇒ **每敲一个字整帧重绘 + 整窗上屏**（实测 `paint 28.7ms/51 元素` vs 按行上报 `15ms/41`）。**规矩：能算出“哪几行/哪一块变了”的组件，就不许报整块**；但“本帧压根没扫到脏行”时仍要整块兼底（否则旧像素残留） | `Terminal::pump` 的行带上报 + `output_row_band`；`tests/ui_terminal_damage_test.cpp`；实测 2026-11-09 |
| **脏标记只在“有新字节”时才被消费 ⇒ 尺寸变化会埋到下一位**〔自绘组件〕 | `AnsiScreen::resize` 会 `mark_all_dirty()`，而消费点在“收到输出的那一帧”。中间这段时间的整屏脏会一直积着，**等用户下一次敲键才一并报上来**——于是“一次按键”变成了整屏重绘（干扰判据，也会真的多画一整帧）。**规矩：凡是主动标整屏脏的地方，当场把标记吐掉或当场报一次整块损坏** | `Terminal::set_terminal_size`；`tests/ui_terminal_damage_test.cpp` 的“热身字符”注释 |
| **“重新上树”的组件必须让宿主的“已装载”标记失效**〔应用/声明式〕 | 内容区按 key 互斥选分支时，切走 = 组件被销毁；切回来是**新实例**（内容空），而宿主侧的 `loaded_key_ == 当前 key` 让它跳过灌入 ⇒ **标签回来了、正文一片空白**（用户报「关闭对比标签后回到之前的标签页变成空白，重新打开才有内容」）。**判据：凡能让某个组件重建的路径（关特殊标签/切分支），都必须清掉它的“已装载/已配置”缓存** | `apps/gbcode/page_actions.cpp` 的 `close_*_view` / `reset_editor_after_special_tab`；`tools/gbcode_special_tab_close_e2e.py` |
| **指针身份 ≠ 内容身份** | “主题没换就别重绘”用 `applied_theme_ == &theme` 判断，看着像身份比较，实际恒等——`UiRoot::set_theme` 是 `theme_ = std::move(theme)`：**同一地址、内容变了**。后果是切主题后组件永远停在第一次套用的值（本例：字号不跟 `--st-ui-font-scale`）。本仓同类“坐标/身份”错误的共同形态：**把生命周期上的同一性当成内容上的同一性** | `CodeEditor::apply_theme` + `ThemeSnapshot`；`tests/ui_theme_reaches_component_test.cpp`；实测 2026-10-30 |
| **“等下一帧会自己报 damage”必须有下一帧** | 悬浮高亮/过渡类状态常在 `paint` 里推进，于是很容易写成“这里不用标脏，下一帧的过渡推进会自己报到自家 damage”——漏掉的正是**得先有下一帧**：鼠标停在无反馈容器上不动时，既无新事件也无动画在跑，帧循环已收敛。**规矩：任何在 `paint` 里推进的状态，改变它的入口都必须显式 `mark_dirty()`** | `UiRoot::update_hover` 的无反馈早退分支；`tests/ui_hover_test.cpp`；实测 2026-10-30 |
| **“闪烁/光标”类契约会一份份漏掉**〔自绘组件〕 | “按 `time_seconds` 判显隐”只完成了一半——还必须 `request_wake_at(下一个翻转点)`，否则静止时帧循环已收敛，光标就**冻在它恰好可见的那一相位**（看上去就是“光标一直亮着但不闪”）。`Terminal` 与 `Input` 各修过一次，而 `CodeEditor` 漏了整整一年（用户 2026-11-09 报「编辑器光标不闪烁」）。**判据：任何以时间为自变量的绘制，都必须在这一帧登记下一个变化时刻**；反向不许拿 `request_animation()` 顶替（一秒翻两次的东西会把帧预算拉满） | `src/ui/components/code_editor.cpp` 的 `paint_content`；`tests/ui_code_editor_caret_blink_test.cpp`（成对钉“不冻结 + 不空转”） |
| **像素哈希验不了“闪烁”**〔量具〕 | 每秒只翻两次的东西，等间隔连拍很容易**每次都落在同一相位**（实测 10 张全同、`distinct=1`），据此判“没在闪”就是被量具骗了。**行为契约要抬到属性面**（`caret_blink` 报 0/1/-1），像素只用来验“形态对不对” | `CodeEditor::get_property("caret_blink")`；实测 2026-11-09 |
| **失焦时多一圈灰框：先去问 `WM_NCACTIVATE`**〔窗口〕 | 去装饰窗口（`WM_NCCALCSIZE` 返回 0）在**失焦**后内侧冒出 ~10px 灰白带，激活态没有。它画在窗口自己的 DC 里、`WM_NCPAINT` 一次都没被调、与所有 DWM 属性无关——**只有 `DefWindowProc(WM_NCACTIVATE)` 会按 `WS_THICKFRAME` 重画“未激活边框”到整窗客户区**。修法：`lParam = -1` 调默认实现（只更新激活状态、不重画框架）后返回 TRUE。直接 `return TRUE` 会让激活状态位不更新；`return FALSE` 会让系统认为框架状态没改完 | `src/shell/platform_win32.cpp` 的 `WM_NCACTIVATE`；`tools/window_frame_nc_probe.cpp`（8 变体逐条带宽度）；实测 2026-11-05（10px → 0px） |
| **“分多次写”的位图生成，先在尺子上量**〔性能〕 | 环形阴影位图 4K 下全图逐像素算 + `assign` 27 MiB 要 **20.6 ms**（拖动时每帧一次，肉眼可见卡）；改成「SDF 可分离 + 整段跳过 + 缓冲复用」后 **2.5 ms**。三个优化里**任何一个漏掉就回到 10 ms 以上**——尤其“只写环”写反了（把中间那段当快路径）时，反而比全图还慢（11.9 ms） | 当时的 `window_chrome.cpp` 的 `build_ring_pixels` 与配套探针（窗口边框后来重写，文件已不在）；实测 2026-11-05 |
| **主/副两个窗口共用一个窗口类时，`WM_NCCREATE` 会抢 `this->window_`**〔窗口〕 | 影窗的 `WM_NCCREATE` 在 `CreateWindowExW` **返回之前**到达，那时 `shadow_window_` 还是 nullptr——靠“副窗句柄已赋值”判別主/副的写法一定错。后果是 `window_` 被覆成那个 1×1 的透明窗：整个界面变黑、上屏全落到影窗上。修法：建副窗前置一个 `creating_shadow_` 标志，窗口过程按它分流 | `src/shell/platform_win32.cpp` 的 `window_proc` / `create_shadow_window`；实测 2026-11-05 |
| **`PrintWindow` 在 GPU 画布窗口上内容部分过期**〔量具〕 | 即使窗口**激活**，`PrintWindow(PW_RENDERFULLCONTENT)` 拿到的内容也不是当前画布：实测 4K 下 6000+ 个采样点不一致，形态是「整行渐变条颜色差 18」「某列整块是上帧内容」。原因在 swapchain（DISCARD）与窗口重绘表面不是同一份。**它靠得住的只有合成层面**（圆角遮罩、系统描边）；像素内容要用 `--st-renderer software` 起（那样 window DC 就是画布）或只测平坦背景的窗缘 | `tools/window_chrome_measure.py` / `tools/window_unfocused_frame_check.py`；实测 2026-11-05（激活态 6045 点差异、窗缘 0 点） |
| **桌面截屏前必须验“窗口真的在最上面”**〔量具〕 | 窗口默认贴 (0,0) 且几乎铺满屏时，左侧/上方的“窗外”像素根本不在屏内（读到 000000）；而别的窗口压在上面时读到的是别人的颜色——本次曾把浏览器侧栏的灰像素读成“霜天的灰框”，差点据此改错。**判据：`WindowFromPoint(窗口中心) == 目标窗口`**；量窗外内容前还要先把窗口挪到屏幕中间 | `tools/window_chrome_measure.py`；`tools/window_channel_stability_check.py`（先证两路各自身稳定，再互比） |
| **“位置”被顺手写在“尺寸”函数里，一定会有应用漏掉**〔定位〕 | 居中写在 `fit_window_to_work_area()` 里（Win32 旧写法），于是**调用那个函数之外的所有路径都不居中**：`fill_work_area=false` 的常驻面板（相期 460×620 实测在 `(0,0)`）、X11/Wayland（根本没实现那个函数）。判据：**位置只能由一个方法决定**（`Backend::center_window`），且它在尺寸链之后**无条件**调用；尺寸函数只改尺寸（`SWP_NOSIZE` / 只发 `XMoveWindow`） | `include/st/shell/shell.hpp` 的 `center_window`；`tests/shell_backend_test.cpp` 的 `centered_origin_*`；实测 2026-11-07（相期 `(0,0)` → `(1050,386)`，与工作区中心 diff `(0,0)`） |
| **居中的基准是「窗口所在那块屏」，不是主屏**〔多显示器〕 | Win32 旧写法用 `SPI_GETWORKAREA`（**只给主屏**），窗口在副屏时会被搬到主屏上——而“搬到另一块屏”在单屏开发机上**永远复现不出来**。用 `MonitorFromWindow(...).rcWork`；纯函数 `centered_origin` 必须把工作区**原点**加回去（副屏原点不在 `(0,0)`），单测用「原点 `(1920,0)` 的副屏」钉住它 | `src/shell/backend.cpp` 的 `centered_origin`；`centered_origin_honors_secondary_monitor_offset` |

## 场景 19：把「渲染」接进宿主（库内再建实例 / 新字段进 schema）
> **总判据：宿主已经在管的东西，库不要再管一遍——尤其进程级环境变量。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **库内再 `create` 会踩宿主的进程级开关**〔接入层〕 | `Scene3D::create` 会**读写** `ST_SCENE3D_BACKEND`；宿主（裁云 `scene_slot`）为了强制软件腿也在这个变量上 `_putenv_s` + 还原。库每帧自己 `create` 一次 ⇒ 宿主的保存/恢复被破坏，**导出卡在 33/180 帧、控制通道完全超时**（进程还在，什么都不响应）。修法不是加锁，而是提供 `render_scene_into(spec, scene, ...)` 让宿主把已有实例传进来 | `scene3d_capability_plan.md` §3.4 |
| **「结果一样」抓不到「没复用实例」**〔判据〕 | 只比两次渲染的像素，内部偷偷 `create` 也照样一样。要证明**真的复用了**，用**标记法**：先在外部实例上画一帧，再调目标函数，断言「外部实例的状态被推进了」。手工回退成「内部新建」验证过：该断言立刻红 | 同上 |
| **加字段要改三处，漏一处就「静默忽略」**〔schema〕 | `Layer` 加字段后，`apps/caiyun/schema.cpp`（字段表，缺了就报「未知字段（已忽略）」）与 `layer_schema.cpp`（属性表，缺了界面看不到）必须同改；`tests/caiyun_layer_schema_test.cpp` 有「每个字段都能读写」的不变式会当场抓到 | 同上 |
| **setter 别做「聪明」的校验**〔接口〕 | 我给 `model_script` 的 setter 加了「非法 JSON 就拒绝写入」，结果撞上 `layer_schema_every_name_is_readable_and_writable`——界面多行框本来就会编到一半。正解：setter **原样存**，校验推到使用处（渲染前解析失败 → 醒目占位 + 告警） | 同上 |

## 场景 20：判断「代码改了没有」（增量构建 / 产物是否过期）

> **总判据 1：本仓库的增量判定**只比内容**：`.meta` 是 `path<TAB>content-hash`，没有 mtime、没有 size。**
> 历史上先按 mtime、后按 `(mtime, size, hash)` 三元组，两者都各自错一半；2026-10-31 收敛为只比内容。
> **→ 内容一改哈希必变（改了不会被当没改），而只动时间戳则一点影响都没有（不会白编）。**
>
> **总判据 2：但 `重编 0` 本身不证明任何事**——它可能是真编完了（缓存命中）。
> 要证实"新代码在产物里"，看两个更直接的证据：`.meta` 里的哈希 = 当前内容哈希；
> 或产物二进制里能搜到本次新加的字符串。
>
> **总判据 3：拿"时间戳"当判据两头都会错。** `git checkout` / `stash pop` / `touch` / 原子保存
> 会整批刷新它而内容一字未改（白等一轮全量重编）；等长改写 + 保留时间戳又能绕过它（拿旧产物当新结果）。
> 下面保留的 mtime 条目讲的是**精度与边界**（整秒截断、时钟回拨），不是"构建靠 mtime"。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **MinGW 的 `last_write_time` 截断到整秒**〔mtime〕 | 实测同一秒内先后写两个文件，两边返回值 `% 1e9` 都是 **0**，连"谁先写的"都分不出来。代价是**所有按 mtime 的增量判断粒度退到秒**：同一秒内改源码再构建被判成"没变"→ 拿旧产物当新结果。修法：Windows 走 `GetFileTime`（原生 100ns），已在 `platform_fs_time.cpp` 单点封装 | `platform_fs_time.cpp` |
| **`st build` 不构建测试目标**〔构建〕 | `st.pkg` 把 `tests/*_test.cpp` 声明成独立目标，只有 `st test` 构建它们。所以「改测试 → `st build` → 直接跑 `st_tests`」验的是**上一版代码**，而 `st build` 会报「构建完成」。现在 `st build` 检测到过期会**只构建不运行**地同步一次，并在输出里说明；`--no-tests` 可关 | `BuildOptions::no_tests` |
| **别用「比二进制 mtime」判测试是否过期**〔判据〕 | `st_tests` 只在**链接指纹变化**时更新，只改一行断言时可能原地不动 → 漏报。反过来拿 `tests/*` 里被 `#include` 的文件比又会恒报（它们不单独产出 `.o`）。**现已改成**：构建完落一份 `<binary>.srcs`（测试源 → 内容哈希），判过期就是重算比对；“二进制不存在 = 正常状态、不重建”这条边界保留 | `test_binary_is_stale` |
| **时间戳测试要留够间隔**〔测试〕 | 判 mtime 的用例若只 `sleep` 几毫秒，在秒级截断的平台上必然失败、在真实精度平台上必然通过——**它测的其实是平台精度**。要显式断言"两次写入的时间戳必须不同"，这才是钉子 | `tests/pkg_test_staleness_test.cpp` |
| **多线程用同一个 D3D11 立即上下文 = 未定义行为**〔GPU〕 | 2 路以上必崩（`0xC0000005` / `0xC0000374`），而**单路 100% 正常**——这个组合极易被误判成"GPU 画布不能用"。给 `submit` 加全局锁能消除崩溃，但那是所有二维原语的公共入口，等于把并行整个串行化（实测比软件还慢）。正解是 deferred context：每画布一个，录制后用 `ExecuteCommandList` 串行回放。**三个必踩的坑**：① 命令列表要在**立即上下文**上执行，不是 deferred 自己（否则什么都不发生）；② `ExecuteCommandList` 之后要**显式 `Flush()`**，否则紧接着的 `Map(D3D11_MAP_READ)` 死等（进程 83 秒只耗 1 秒 CPU）；③ 从 `CopyResource` 到 `Unmap` 必须**同一把锁**内（多线程各持一半上下文使用权互相等，同样死锁） | `platform_d3d11.cpp::GpuCanvas` |
| **`layout(t,…)` 的 `t` 是场景内局部时间，不是全片时间**〔编排〕 | 给"第 7 秒"加东西写成 `if (t > 6.9 && t < 7.1)`，那个条件**永远不成立**——第 7 秒在场景 2 里，`t` 只有约 1.4。代价：反复调参 + 反复渲染 + 反复奇怪"没反应"。判据：算局部时间（全片时刻 − 场景起点），或按 `duration` 分派 | `docs/caiyun_layout_script.md` §6.1.5 |
| **匀速平移/连续旋转测不到「在动」**〔编排〕 | 验收口径是 32×18 网格逐格均值差 <1.2 算静止。同样多的亮点只挪几像素 ⇒ 格均值几乎不变。实测：半径 430 的三圈点阵以 0.7~1.2 rad/s 旋转，逐帧差恒 0.19（静止 88%）。**能测到的是明暗在跳、存在感在变（线从 8% 长到 92%）、或位移跨整格** | `docs/caiyun_layout_script.md` §6.1.6 + `tools/layout_alpha_probe` |
| **`layout` 的 `shapes` 是屏幕像素、且后 push 的在上面**〔编排〕 | 两条都必须知道，否则「改了脚本画面一字不变」：① `paint_script_shapes` 里每个图元只乘 `S = 画布宽/1920`（1920 宽即 1），**相机/zoom 完全不参与** —— 写 `120/Z` 会得到亚像素，看起来像没画；② `shapes` 按数组顺序叠，**先 push 的在下面** —— 把纹路放在页面底块之前会被整片盖掉。实测代价：1–3 秒 `max=0.00` 查了五轮，先怀疑帧缓存、再怀疑 layout 抛错（`ease is not defined` 是 node 单跑的正常现象，引擎会注入），最后才定位到这两条 | `motion.cpp::paint_script_shapes` |
| **改构建逻辑后 `st build` 不会重编 `st` 自己**〔构建〕 | `st` 是**自举**产物（`bootstrap.ps1` 编出），`st build <目标>` 只编目标。于是改 `src/pkg/build.cpp` 后新逻辑**永不生效**，而它照样报"构建完成"。实测代价：5 轮实验（含逆向验证）全跑在旧二进制上，直到发现 `st.exe` 比 `build.cpp` 旧 18 小时。**现已实现**：`st` 每次运行会自检——按清单算候选源的内容哈希与 `<exe>.selfsrcs` 里的出生快照比对，不一致就**自动重建并用新工具重跑本次命令**（比的是内容，所以 `git checkout` 后不会白自举一轮）；`--no-self-rebuild` 可关，`st rebuild` 可手工触发 | `tools/stpm/main.cpp::check_self_staleness` |
| **判据要只比内容（已统一）**〔mtime〕 | 历史两版各错一半：先按 mtime 判（`touch` 一个被 33 个单元依赖的头 → 重编 34 单元、20.3s），后改成 `(mtime, size, hash)` 三元组（只动时间戳仍会白编，因为哈希只在前两项一致时才现算）。**现已收敛**：`.meta` 只记 `path<TAB>content-hash`，判定逐条重算内容比对——`git checkout` / `touch` / 原子保存零影响，而等长改写依然跑不掉。实测（151 文件/3.9MB）：读全 + fnv1a64 **18.43ms**，对一次 7.4s 构建约 +0.2s | `build.cpp` 的 `DepsEntry` / `deps_entry_matches`；`tools/deps_hash_cost_probe` |
| **验证工具“用哪一档”是写死的，不是猜的**〔构建·取证〕 | 改了 `src/ui/icon.cpp`（新增图标），`st build preview --profile dev` 报“产物已更新”、`.meta` 哈希也对得上，可 **preview 里新图标就是空白**，查了八轮。真相：`shuangtian_preview` 把档位**硬编码成 `debug`**，而 `run` 的默认档位是 `dev`——同一产品里两套默认值。于是只构建 `dev` 的改动永远不会被预览看到。**开查前第一件事：确认工具到底跑的是哪个路径**（读源码，不要从文档推）：`Get-ChildItem build -Recurse -Filter <app>.exe` 列出**所有档位**的同名产物与时间，对照看哪个是新的。**已修**：preview 改为默认跟随 `run`（`dev`）、缺失时按 `dev → quick → release → debug` 回退（全产品只一套顺序）| `packages/agents/.../shuangtian_tools.ts`；实测 2026-12-09（图标空白查了 8 轮）|
| **“在 exe 里搜新字符串”不是一个可靠取证手段**〔取证·反例〕 | 上面那轮里我用它查了两次、两次都得出错误结论：大二进制 `[System.IO.File]::ReadAllBytes` 返回 **0 字节**（PowerShell 读大文件会这样），而字符串也未必以**连续明文**存放（常量合并/拆分后搜不到，连老图标 `check` 的路径都搜不到）。**它是“有则一定在内”的单向证据，搜不到什么都证明不了**。查“代码改了没”只用两把尺：`.meta` 里的哈希 vs 当前文件内容哈希；或 `.o` 与 exe 的**时间戳先后** | 本节实测（同一轮内两次误判）|
| **`重编 0` 不等于"我的改动没生效"**〔构建〕 | 看到 `重编 0` 就断定没重编、直接上 `--force`——**本末倒置，还白花一轮全量重编**。本仓库增量判定只比内容，**改了就是会重编**；`重编 0` 只说明"缓存里的对象已经是新内容编出来的"。先做两件更便宜的取证：① 查 `.meta` 里的哈希是不是当前文件内容的哈希（是→编过了）；② 在产物二进制里搜一条**本次新加的字符串**（有→已经在里面）。两项都否才真是没编。**实测**：一条改动明明已编进去（新字符串在 exe 里、meta 哈希已更新），却因为"文档说没哈希"而去跑了 `--force` | 本节实测（doc-drift 引发的误判，见下行） |
| **同一个 doc-drift 会反复把人带走——包括刚记下这条的人**〔文档〕 | 上一轮已在此处记下"文档说二元组、代码已是三元组，导致有人去跑 `--force`"。**四天后又发生一次**，而且这次连那句更正都没看：改完代码看到 `重编 0`，就写下"增量构建按 mtime 判定、命中缓存是假的"并准备 `--force`；实际那次构建此前已全量重编成功（日志为证：`重编 155 / 命中缓存 0`）。**教训不是"再看一遍文档"**（已证明无效），而是：**断言“构建判定有问题”之前，必须先从构建日志里读出 `重编 N / 命中缓存 M` 这两个数**——它们是产物里现成的，不需要任何推测 | 本节实测（2026-10-27，同一个坑的第二次） |
| **文档描述与代码实现漂移，会直接把人带错**〔文档〕 | 本节原先写"判定是 `(mtime, size)` 二元组、没有内容哈希"，而代码早已是三元组。**后果不是"文档旧了"，而是真有人据此自定义判断并采取错误动作**（本次即去跑了 `--force`）。修代码时若改了设计层行为（判据/协议/存储格式），**同一轮必须改文档**；反过来，**拿文档当判据去采取大动作前，先抽一行代码验证它** | 本节实测 |
| **改 `third_party_sources` 不触发重链，产物可能是旧的**〔构建〕 | 改了 `third_party/micropython/py/nlrx64.c`：对象重编了、`.meta` 也变了，但 `st build --force` 报「重编 335 / 命中缓存 0」外加「**链接已跳过（产物最新）**」，产物里的 `nlr_push` 仍是旧实现。实测取证：`build/debug/obj/…_nlrx64.c.o` 已是 `mov (%rsp),%rax`（新），而 `st_tests.exe` 里还是 `push %rbp`（旧）。**当下唯一可靠手段：删掉产物再重建**（单 `--force` 不够）；另注意 `st build` 的 `refresh_stale_test_binary` 在"产物不存在"时会当作"从没构建过"而跳过（见 BACKLOG P2），所以删了产物要用 `st test` 而非 `st build --no-tests` 来重建 | `src/pkg/build.cpp` 的 `link_fingerprint`；BACKLOG「third_party_sources 的改动不触发链接」 |
| **“共享编译单元”的两种坑：编译集漏了第三方、PCH 身份带了应用私有项**〔框架库〕 | 做框架库（`base.a` 全应用共享）时撞到两次，两次都**静默**（构建报成功、只是产物缺符号或每轮重编）：① `make_units(sources, third_party, …)` 的 `third_party` 形参只用于“标记哪些是第三方”（放宽告警），**不是枚举**——只传 `sources` 就导致 QuickJS/sqlite 一个都没编，`base.a` 里没有 `JS_FreeValue`，链接报一堆 undefined，而不用三维/脚本的目标照常构建（形状很迷惑）；② PCH 的 stamp 含“创建标志 + 包含目录”，若框架侧与引用方各用自己那套（应用带 `-I<应用目录>` 与自己的 `-W*`），两边互相判无效 → 108 MB 的 `.gch` 反复重建。**判据**：构建日志里 `框架库 复用：N 单元（重编 0）` 必须稳定为 0；`ar t base.a` 的成员数应等于“框架源+第三方源”的总数 | `src/pkg/build.cpp` 的 `build_framework_archive` / `ensure_pch` |
| **PCH 目录键里不能加“替谁编”的信息**〔框架库/PCH〕 | 曾为框架作用域给 `cache/pch/<键>` 加一条 `<fw:root>` 入键，想着“不同框架各一份更安全”。后果：两个目录各一份 `.gch`、两个 `pch_token`（它进编译指纹与缓存键）⇒ **框架单元下一轮全部重编**（实测 394 单元里重编 237 个，比不用 PCH 还差）。PCH 的身份由它自己的 stamp（编译器 + 创建标志 + 包含目录 + 依赖头内容）管，目录键再加一层只会把“本该共用”拆成两份 | `src/pkg/build.cpp` 的 `pch_directory` |
| **“跑一段脚本不崩”不是对底层运行时的充分判据**〔判据〕 | `nlr_push` 写坏的是 `nlr_buf_t::regs[0]`，而那个值**只有在 `nlr_jump` 恢复时才被用上**。于是：不抛 Python 异常 ⇒ 脚本正常跑完、测试恒绿，缺陷原样留着。修 MicroPython 时必须**故意抛一个异常**把 `nlr_jump` 路径走一遍；更紧的护栅是直接断言**机器码形态**（`objdump` 看 `nlr_push` 首条指令是不是 `push %rbp`）。两条判据都要，前者说明用户看到的现象，后者在现象还没出现时就能拦住回退 | `tests/mp_nlr_push_test.cpp`；`tools/nlr_push_reverse_verify.py`；`DESIGN.md` §7.6.1 |
| **验证脚本自己也会“假红”——回退文本编不过**〔逆向验证〕 | 逆向验证 `nlrx64.c` 时，回退只把 `#if` 换上去、忘了配自己的 `#endif`，整份文件「unterminated #if」编不过；而脚本把“构建失败”当成了“没变红”，得出「测试拦不住」的错误结论。**规矩：回退改动必须能编过**（§7.3 早已记载，但本轮以“整段预处理块”的新形态又撞了一次）；且验证脚本里要显式区分“编译失败”与“用例变红”，前者应报错停下而不是计为结论 | `tools/nlr_push_reverse_verify.py` 的 `BROKEN_BLOCK` 注释；实测 2026-11-05 |

## 场景 21：用裁云做一条完整的片子（写 layout / 调运动 / 三维组）

> **总判据："画面在动"与"指标说在动"是两件事——而它们可能指向相反结论。**
> 本片第一版两者都不满足（静止 82%），而原因不是美术不够，是**手法本身在验收口径下不可见**。
> **但反过来也成立**：幕 6 像素级明显在动（7.8% 像素变化），网格却报 95% 静止。
> 先用网格**定位**哪段可疑，再用像素口径与**眼睛**确认，最后才决定改不改。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **单层运动几乎都测不到，必须叠三层**〔编排〕 | 同口径实测（32×18 网格、差 <1.2 记静止）：落定版面 100% 静止、竖向数据流 100%、扩散环 100%、大块快穿 100%、全屏光带横扫 100%、光斑漂移 100%；只有 **呼吸 + 扩散环 + 快扫**叠起来才到 28~37%。结论：**先叠层，再谈幅度** | `gbfilm/calib.py`、`calib2.py` |
| **`grain` / `particles` 撑不起"在动"**〔编排〕 | 场景级 `grain` 1100/0.12 与 2400/0.22 实测都是 **100% 静止**（median 0.01~0.02）。它们是质感层，不是运动证据。别拿它们当"画面活着"的理由 | `calib2.py` G1/G2 |
| **呼吸幅度与周期要算，不要拍脑袋**〔编排〕 | 正弦呼吸的逐帧格差 ≈ `A·4/(T·30)`（A = luma 摆幅，T = 周期秒）。阈值 1.2 ⇒ A≈13 级 × T=0.62 才刚好过线。实测校验：A=11.5/T=0.66 算出 2.32、实测 median 1.98。**安静镜头想"静得住"，只能缩小 T，不能缩小 A**（缩 A 直接掉到 0.5） | `gbfilm/src/prelude.js::envOverlay` |
| **呼吸必须画在内容的**之后**（不是之前）〔编排〕** | 放在背景层时，任何大块内容（终端窗口、卡片区）把它盖掉——幕 4 因此 95% 静止。呼吸要作用于**整帧**才能产生整屏亮度变化。分 `envBackdrop`（背景层）+ `envOverlay`（内容之后）两个函数 | 同上 |
| **`shapes` 不过相机——`cam_zoom` / `cam_rotate` 对它完全无效**〔编排〕 | 指望"运镜让画面活着"会白做一整轮。推镜要自己算：所有坐标先送进 `P()` 变换。另：`pushTypeIn` 收的是**中心 x**，传左边界会把标题左半推出画面 | `motion.cpp::paint_script_shapes` |
| **三维共享组的组首会留一个黑方地**〔三维〕 | 组首（head）在世界原点，`model_scale` 在组内被夹到 **≥0.01**（写 0.0008 无效），于是框中心永远有一个 ~27px 黑块。**修法：把 head 的 `model_tilt` 设 89°（侧对相机变成一条线）**；世界映射只取决于 head 的矩形高，与 tilt 无关 | `model3d.cpp::paint_model3d_group` |
| **`cam_dolly` 会把物体推出画面**〔三维〕 | 它的语义是缩放**相机距离**（物体会在框内变大散开），1.16 就足以让三个物体全部出框、只剩背景光晕。要"体积呼吸"用 `model_bob`，不要用 dolly | 同上 |
| **三维成员的位置规则：y 越大越远（深度），不是越高**〔三维〕 | 成员矩形中心相对**组首矩形中心**决定世界位置。所以"聚在框内"= 靠近框中心，不是靠近画面中心。按这条调参比试错快 | 同上 |
| **一个 layout 文件里按 duration 分派多幕会撞车**〔编排〕 | 写成 `Math.abs(D - index) < 0.6` 时，4.6s 的幕被判成幕 4（浮点 0.5999 < 0.6），5.4/6.0 还被两幕共用——画面从头到尾错，而渲染"成功"。**修法：每幕一个 layout 文件**，`layout()` 只调一个函数，没有判据可错 | `gbfilm/build_film.py` |
| **`kintext` 图层与手绘文字叠印**〔编排〕 | 同一位置写两份 GEBAI（图层一份 + shapes 一份）。字标只选一条路：要逐字/打字机用 `kintext`，要手排字距用 `pushType` | 本片复现 |
| **`caiyun_verify` 工具当前不可用**〔工具〕 | 调用报 `registry?.has is not a function`（文档 G4 已记）。**已修**：改用契约里真实存在的 `registry.resolve(name)` → `entry.tool.execute(args, ctx)`，并补了三条回归（回退后全红）。 | `verify.ts::readProps` |
| **把静止占比当硬指标追 → 指标牵引设计**〔判据〕 | 本片第一版 82% 静止，为了压到 28% 给**每一幕**都套了同一套呼吸 + 横扫——包括收尾字标，于是字标每 2.9s 被一道光扫过。数字好看了，**设计反而变差**。静止占比只回答“这一段是不是卡住了”，不回答“这里该不该动”；主体自己在动的镜头（点阵波前、沿环流动、卡片错峰）**不需要**额外环境层。 | 用户当场纠正 |
| **网格口径对稀疏运动几乎无感（以为“没动”实际很活）**〔判据〕 | 幕 6 的 30 个节点沿双环流动，32×18 网格报 **95% 静止**；而逐像素实测量是 **7.8% 像素变化 >8 级、全分辨率平均差 2.79**——画面上明显在动。原因：网格把每格 3600 像素平均成 1 个值，小而稀的运动元素（细环线、流动节点）在格均值里几乎不变。**所以网格值只能做粗筛**；“观众眼里活不活”要看像素口径（`gbfilm/measure.py` 现在两个口径都报）。 | `gbfilm/measure.py` |
| **失败信息在传递链上被层层丢掉**〔判据〕 | TTS 神经合成报“python 未返回报告”无法查因，两处叠加：① `run.note \|\| JSON.stringify(run.report)` —— note 有值就把带 `error`/`stderr` 的 report 丢了；② `neuralFailureNote` 只 `String(raw)`，对象变 `[object Object]`，**连 `no-report` 都匹配不上**，落到兵底文案。修完同一失败会直接给出 `ImportError: DLL load failed`。**通用纪律：错误对象不要 `String()`，也不要 `a \|\| b` 二选一丢掉另一半。** | `tts.ts::runNeural` / `neural.ts::neuralFailureNote` |
| **layout 脚本出错 = 静默降级，渲染照样成功**〔编排〕 | 脚本里任何一处 ReferenceError / 语法错 / **入口函数名不是 `layout`** ⇒ 裁云**降级为纯 JSON**、退出码 0、成片有画面——**没有报错、没有警告**（图里只剩背景与初始帧）。实测为此白渲三轮，真因分别是入口叫 `scene_capability`、`seg` 未定义、`txtK` 被上一步替换弄丢。**修法：渲完必做降级检查**（`styles/render_all.py` 量“中段平均 maxdiff”，阈 20），判断本身要**经过逆向验证**——首帧/末帧对比与“尾段有变化”两种写法都被 `enter` 入场与 `fade_out` 骗过 | `apps/caiyun/styles/README.md`；`render_all.py` 注释逐版演进 |
| **宿主只提供 7 个脚本函数**〔编排〕 | `ease` / `spring` / `spring_vel` / `settle` / `lerp` / `clamp` / `snap`（+ `noise`）。**没有 `seg`、没有 `E.*`、没有 `D()`**——从别的工程搬脚本习惯过来就会整份降级。另：`kit/caiyun-kit.js` 已占用 `seg` 这个名字，自己的前言再 `function seg` 会与 kit 的 `const seg` 撞（QuickJS 容错、但 **Bun/node 直接报重复声明**，用 node 跑探针时会被误导） | `layout.cpp` 的 register_function 白名单；`kit/caiyun-kit.js` 头注释 |
| **导出的 JSON Schema 看着完整，`array` 没 `items` 就什么都不校验**〔schema〕 | 以为 `"layers":{"type":"array"}` 就够了——校验器**不会进入元素**，图层里的拼写错（`model_rot`）**永远抓不到**。实测：三个样本（合法/拼写错/类型错）全放行，而自己的 C++ 单测**六条全绿**（它只断言“有 additionalProperties/有 oneOf”，不问嵌套）。同批还暴露出 `oneOf` 被写成数组的数组（`[[{...}]]`）——合法 JSON 但不符合 draft-2020-12 元素 schema，约束解码器会拒掉整个 schema。**判据：用标准校验器交叉验证，不要只信自己的单测**——`tools/caiyun_schema_crosscheck.py` | `apps/caiyun/schema.cpp::schema_to_json_schema`；实测 2026-10-27 |
| **`spring` 在负 tau 上不为 0**〔编排〕 | `clamp(spring(t - t0, ...), 0, 1)` 会让**所有还没开始的动效一开始就是完成态**——于是“错峰入场”变成“同时全在”。实测：往复结构的三个卡片在 1.0s 就全部到位，而设计上第三个 3.9s 才长。**修法：一律 `t < t0 ? 0 : clamp(spring(...))`**。同理，任何“按时间开关”的表达式都要显式处理 `t < t0` | `apps/caiyun/styles/06-spine/layout.js` |
| **`layout` 路径基准 = json 文件所在目录**〔编排〕 | 不是工作目录、不是脚本目录。把 resolved json 写在 `_build/` 而 `layout` 写 `_build/bundle.js` ⇒ 它去找 `_build/_build/bundle.js` ⇒ 读不到 ⇒ **静默降级**（与上一条同源）。另：裁云选函数名的依据是 `typeof layout == "function"`，**不是文件名** | `layout.cpp::parse_layout_script` |
| **`dw`/`dh` 是右下单向增长**〔编排〕 | 想“原地向两侧展开”必须自己补 `dx = -dw/2`（写成 `+dw/2` 会把元素整个推出画面，而 alpha/逻辑全对——帧里就是“什么都没有”）。同理“向上长”的竖条要配 `dy = -dh`，否则从顶部向下长、越过容器 | `apps/caiyun/styles/06-spine/layout.js` |
| **尺寸/坐标按**画面实际**量，不要凭肉眼怀疑“多了一块”**〔判据〕 | 卡片看起来宽了 300px，实际是**卡片间距 80px + 下一张卡片**。扫一行像素找亮边（`y=400` 上量到 100/619、700/1219、1300/1819）三秒定案。凭印象调坐标会白改一轮 | `styles/06-spine` 实测 |
| **图层基准已含落点时，`dx` 终值必须收敛到 0**〔坐标〕 | 部件坐标写在落点上（`rect(x-150, y-96, …)` 里 x 就是落点），而 JS 又给 `dx = (落点−中心)*k`（终值 = 落点差）⇒ 实际位置变成 `落点 + (落点−中心)`：实测卡 0 落到 x=−100、卡 3 落到 x=2060，两张飞出画面，另两张挤在一起。**正确写法 `dx = (中心−落点)*(1−k)`** | 本片幕 2 实测 |
| **跟随图层的位移必须共用一个函数，不能各自展开公式**〔坐标〕 | 卡片与卡内文字各算一遍偏移（用了不同 spring 时刻 + 各自的入场附加项）⇒ 文字从卡里滑出去，实测 `Xid 79` 飘到卡外两个卡身高。**修法：抽出 `flyOffset(i,t)`，所有跟随图层一律调用同一个**；要改飞行手感只改这一处 | 本片幕 2 实测（两次） |
| **过渡态帧不能用来判缺陷**〔判据〕 | 飞行/淡入过程中的重叠、错位、半透明都是**正常瞬时态**。本片曾把幕 2 飞行中帧（卡 0/1 已就位、卡 2 在半路、卡 3 未出现）误判成“布局崩了”并改了两轮。**只能看落定后的稳态帧**（取幕尾 −0.8s） | 本片实测（白改两轮） |
| **`shapes` 的 `color` 是十六进制字符串 + 独立 `alpha` 字段**〔编排〕 | 传数组 `[80,140,240,200]` 解析失败后**静默变黑**，画面上等于没画（报错只在 `CAIYUN_SHAPES_DEBUG=1` 的 `[shapes]` 行里看得到）。正确：`color:"#4B8CF5", alpha:0.85` | `layout.cpp::load` 的解析段 |
| **单条细线做“数据流”测不到**〔编排〕 | 3px 线横扫全屏（640px/s）实测帧差 **<0.34**（面积仅 0.16%）。判据的量是 `面积比 × 位移/尺寸 × 对比差`——**细线再快也不算动**。要“活着”得动**大块**（卡片/面板） | 本片 probe 实测 |
| **`metallic` 超过 ~0.3 表面就发黑——本渲染器没有环境反射**〔三维〕 | 三维材质的漫反射项是 `ambient·w + n·l·diffuse·w + rim`，其中 `w = 1 − metallic`（见 `shade_surface`）。没有 IBL/环境贴图，金属度把漫反射归零后只剩高光与边缘光，**大片表面变纯黑**。实测金色球设 `metallic=1.0` 得到黑球——“高金属度更酷”的直觉在此**恰好相反**。**判据：要体积感用 `metallic=0` + `specular 0.6~0.95` + `roughness 0.2~0.3`** | `src/raster/software_scene.cpp` 的 `shade_surface`（2026-10-27 实测） |
| **`rim` 过强会把球面压平成圆盘**〔三维〕 | `rim = (1 − max(n.z,0))² · lighting.rim` 按**法线 z** 加权：对水平圆环几乎处处相等，对大球轮廓带是满值。实测 `rim=0.55~0.62` 时轮廓亮度**反超中心**（边缘 0.65 / 中心 0.44），球读起来像平盘——“塑料感”的数学根源。**安全区 `rim` 0.20~0.30**；也别设 0（物体贴不住背景） | 同上；另见 `docs/visual_craft.md` §1.1（2026-10-27 实测） |
| **`accent` 会以 26%+14% 两层铺光刷满整个背景**〔观感〕 | 深色底想更“纯净”而只调 `background` 是白做——`paint_backdrop` 在深底分支里叠两层 `wash_vertical(accent, 0.26/0.14)`。实测：`background` 设定色亮度 ≈6，渲染出来 **50.6**，画面一片灰蓝，且后续所有“材质/曝光”的调试都建在这个错底色上。**要深底就把 `accent` 一起压到同色系深值**，要对比去调 `glow` | `apps/caiyun/motion.cpp::paint_backdrop`（2026-10-27 实测） |
| **`text` 的 `y` 是基线、`align` 是“框内”对齐**〔编排〕 | 两条同源、都表现为“排版莫名其妙”：① `y` 是**文字基线**不是顶边，字形顶部 ≈ `y − 0.75·size`，故 `size:92` 的主标会向**上**吃掉 69px 压住上一行 24px 眉标（看着像间距没调好，改 y 一直改不对）；② `align:0` 是**框内居中**而非画面居中——要画面居中必须 `x:"0%" + w:"100%" + align:0` 三件套同给，否则居中的是那个小框（实测收尾字标跑到画面左侧）。**算层间距用基线公式，别用百分比目测** | `apps/caiyun/motion.cpp::draw_text_lines`（2026-10-27 实测） |
| **移动三维主体要用相机 `target` 偏移，不要动图层 `dx`**〔三维〕 | 三维图层是**全屏矩形**，给它 `dx` 会让整块矩形移出画布、边缘被裁（画面出现硬切边）。想让物体靠左/靠右改 `camera.target` 的 x（画面里物体反向位移）。实测 `target:[-0.52,…]` 把主体推到右侧、留出左侧文字区；`dx` 方案直接切边 | `apps/caiyun/model3d.cpp`（2026-10-27 实测） |

## 场景 22：给「指标类」判据定阈值（静止占比 / 变化量 / 覆盖率）

> **总判据：先证尺子能分辨，再拿它判东西。**
> 本节三条都是「指标说得振振有词，而画面完全相反」。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **全屏平均帧差会被画面尺寸稀释**〔判据〕 | 一个 200×200 的元素在动，只占 1920×1080 的 4% ⇒ 全屏平均差被**稀释 25 倍**，永远低于阈值。实测：七条片子全报 88~90% 静止、最长静止 4.7~5.4s，**而画面里明明有手在走、柱子在长**。**主口径改用「变化像素占比（\|diff\|>6 的像素比例）+ 单帧最大像素差」**，两者不被元素尺寸稀释 | `styles/measure_motion.py` 头注释 |
| **“连续静止”会被背景微呼吸切碎**〔判据〕 | 示例背景有极缓慢渐变，每 8~12 帧就跨过一次阈值 ⇒ 连续段被打断。实测：某条片子尾部 2s 里**有 45% 帧是静止的**，但 `longest_still` 只量到 0.33s，于是被误判“没有 rest”。**补一个不看连续性的量**：尾巴 25% 时长里的静止帧占比（判据 ≥35%） | 同上（`tail_still_ratio`） |
| **判据默认阈值连裁云自己的样例都过不了**〔判据〕 | `caiyun_verify` 的 40% / 70% 两个门槛，**官方 cinematic 样例（开了全部特效）实测 84.7% 静止、最静一镜 95.2%**；本片 95.6%。先在同口径下量一条**已知合格**的参照片再定阈值，否则会把“风格本就是冷静节奏”误判成缺陷 | 本片实测（cinematic 样例） |
| **“呼吸让画面活着”在不同量尺下结论相反**〔判据〕 | 手册〔场景 21〕记“只有呼吸能单独起作用”（网格口径）。本次在全帧平均差口径下重测：全屏叠白 alpha 0.016（峰峰 +4 luma）帧差 **0.93**、0.16（+41 luma，画面明显在闪）才 **3.69**。**同一手法、不同口径，一个说有效一个说无效**——报结论前必须带上量尺与阈值 | 本片 breathe-probe 实测 |
| **不要靠“加幅度”去追阈值**〔判据〕 | 从实测反推（帧差 ∝ 位移）：13.4% 面积的卡片要过 1.2 需每帧位移 **34px**，8.6% 面积的需 **70px**——每秒 1000+px，画面会变抽帧鬼畜。**数字达标而片子变差，就是追错了量** | 本片实测 |
| **镜像与降级产物都会骗过“差异”类判据**〔判据〕 | 用“首帧 vs 末帧不同”判脚本是否生效：**失败**——静默降级时 `enter` 入场照样让两帧不同（maxdiff=140）。改用“尾段有变化”：**仍失败**——`fade_out` 片尾淡出就是一个大跳变（降级版 5.17s 处 maxdiff=112，而中段只有 7~14）。**最终只用中间 1/4~3/4 这一段、并看均值而非峰值** | `render_all.py` 判据演进注释 |

## 场景 23：做「性能诊断」类基础设施（度量 / 剖析 / 报告）

> **总判据：一份诊断报告错了，比没有报告更贵——读者会照着它改错地方。**
> 所以本节的重点不是“怎么测”，而是“读数会在哪里骗人”。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **“墙钟慢”不等于“渲染慢”**〔读数〕 | 静止界面上帧间隔 18.7ms 而帧内只有 4.5ms——它是**被帧预算限帧**。把 `wall_p50` 与 `frame_p50` 放在一起才能分清“慢”与“被限”。实测：不分离时报告会报“超出 60FPS 预算”（frame_max 18.9），实际稳态 3.9ms | `docs/performance.md` §4；`src/perf/frame.cpp` 的 `pacing` finding |
| **冷启动帧混进分位 = 假警报**〔读数〕 | 首帧 202ms（字体首栅格化 + 图元缓存建表）会把 p95 从 4ms 抬到 19ms。**稳态样本必须与冷启动帧分开记账**，且冷启动要**另报**（不能“排除了就等于消失”）——它是真实成本，只是不属于稳态 | 同上；`tests/perf_profiler_test.cpp::perf_cold_frames_*` |
| **元素耗时含子孙 ⇒ 永远报根容器**〔读数〕 | 首版报 “`app-root` 每帧 55.9ms”，而它自己几乎不花时间——代价全是子元素之和。**必须给自持（self）与含子孙（total）两个量**，排序用 self | 同上 §2.3 |
| **环形缓冲预填零 ⇒ 样本全 0**〔实现〕 | 用 `fill(0)` 预填 + `push_back` 增长的环，读端拿到一堆 0ms 样本，而**报告看起来正常**（只是数字很小）。正解：`write_` 下标 + `wrapped_` 标志，读端按写入顺序重建 | `src/perf/frame.cpp`；`perf_frame_ring_wraps_*` |
| **剖析的 `thread_local` 表 + 可析构的对象 = 堆损坏**〔实现〕 | 线程私有记录表存着 owner 指针，若 recorder 会析构，新建对象复用同一地址就会命中旧表、向已释放内存写。实测症状是**测试进程挂死 / `0xC0000374` 堆损坏**（比崩溃难查十倍）。正解：`SharedTables` 由**进程级静态池**持有、永不销毁 | `src/perf/scope.cpp::SharedPool` |
| **同一把 `std::mutex` 不可重入：`flush()` 里自己取锁 = 自锁**〔实现〕 | 在已持锁的路径上调用“自己取锁”的 `flush()`，用的是**同一把** mutex ⇒ 当场自锁。把它改成 `flush_locked()`（由调用方持锁），并在锁纪律里写死顺序（`shared.mutex` → `registry_mutex`，反向的那一侧不得再去拿另一个） | 同上（`ThreadTables::flush_locked` 注释） |
| **拿 `frames`/样本量当性能指标比**〔报告〕 | `--compare` 拿所有同名标量去比，得出“帧数从 153 变 5 = 变快 96.7%”——毫无意义。**必须白名单**（只比耗时类标量）：新增标量默认不进对比，要加时显式加 | `tools/stpm/perf_command.cpp::compare_reports` |
| **子进程管道不读空 ⇒ 应用阻塞在写日志**〔实现〕 | `st perf` 启动的应用持续写日志，管道缓冲（64KB）满后它阻塞在写、永远跑不到取报告那一步。症状极像“应用崩溃/启动失败”。必须开后台线程把管道读空 | 同上（`drainer` 线程注释） |
| **收工响应覆盖了报告**〔实现〕 | 先 `perf` 取报告、再 `shutdown`，两次调用共用 `reply` 变量 ⇒ 报告被 `{"ok":true}` 覆盖，诊断输出一片空白而**不报错**。用独立的 `shutdown_reply` | 同上 |
| **默认“静止界面”根本采不到样本**〔用法〕 | 无动画时第二帧起就不脏、`paint_frame` 早退，`--st-frames 200` 只拿到 3 个稳态样本。所以 `st perf` **默认加 `--bench`**（每帧强制全量重绘），要量真实交互才 `--bench 0` | `tools/stpm/perf_command.cpp`；`docs/performance.md` §1 |
| **断言绝对耗时 = 并行跑测试时假红**〔测试〕 | `self < 3.5ms` 这类阈值在机器忙时必挂（忙等循环会被刮让）。性能类用例要断言**结构关系**（`self + child ≈ total`、`p50 < p95 ≤ max`、样本计数），而不是绝对值 | `tests/perf_profiler_test.cpp::perf_nested_*` |
| **“测试挂死”先怀疑量尺自身**〔测试〕 | 同一批用例里，前 6 条绿、第 7 条挂——而第 7 条只多了一句 `recorder.end()`。花了十几轮才发现根因是剖析器自身的生命周期（上条）。**判据：挂了就别再加打印，先看被测基础设施有没有共享可变状态** | 本轮实测代价 |

## 场景 24：鼠标输入 / 三维交互 / GPU 静默降级

> **总判据：组件里写鼠标按钮号，只能照**后端**的口径（1=左/2=右/3=中）。**
> **照着图形 API 的习惯写（X11 的 Button1 = 0）会得到一个「真鼠标永远不生效、单测全绿」的组件。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **`button == 0` 不是左键**〔交互〕 | 后端只发 1/2/3（`platform_win32.cpp` 的 `push_mouse(..., 1/2/3, ...)`、`platform_x11.cpp` 的 1/2/3 映射），`0` 只出现在不携带按钮号的 `MouseMove` 上。用 `0` 判左键 ⇒ **真鼠标左键拖拽什么也不发生**，而单测里按的也是 `0`，于是测试恒绿。同一仓的 `viewport.cpp` / `timeline_view.cpp` 早就写着 `kMiddleButton{3}` | `src/ui/components/three_view.cpp` 的 `kLeftButton/kRightButton/kMiddleButton`；`tests/ui_three_view_test.cpp` 的 `three_view_real_button_numbers_drive_orbit_and_pan` |
| **控制通道 `input.mouse` 的 `button` 是**原始值**，不做映射**〔交互〕 | 协议把 `button` 直接写进 `Event::button`（`server.cpp` 的 `json_get_i64(params, "button", 1)`）。所以脚本里写 `button: 1` 才是左键，写 `0` 什么也做不了——而“什么都没发生”看起来像组件没实现。现已改为**明确拒绝**（携带按钮的 down/up/click/dblclick/triple/drag 传 0 或越界值 → `invalid` 且提示正确值），见下一条实测代价 | 同上；`src/control/server.cpp` 的 `handle_input_mouse`；`tests/control_protocol_test.cpp` 的 `mouse_button_outside_backend_range_is_rejected` |
| **“脚本写错 + 协议静默”会比缺陷本身更难查**〔观测〕 | `jianmu_e2e.py` 的拖拽/点击两处写了 `button: 0`（图形 API 惯例），拿到 `ok=true, handled=true`——因为框架静默接受。四条断言（拖拽不改 yaw / `click_events` 不增 / `selected_name` 恒空 / 选中≠拾取）长期报红，**看上去像拾取与轨道相机坏了**。单变量实验（同坐标只改 button）才能一击分开：`0` → Δyaw=0、click 0→0；`1` → Δyaw=−2.36、click 0→1。**判据：凡是“把值写进事件又不校验合法域”的协议字段，都必须拒绝非法值并告知正确值**——否则错误会在下游以完全不同的症状出现 | 实测 2026-11-11；全仓其余 20+ 个 e2e 都写 `button: 1`，唯此一处写 0 |
| **一次物理手势的点击账只能由后端记**〔交互〕 | 用户报「鼠标连续点击有事件重复触发」。实测（真窗口 + `SendInput` + 应用自己的激活计数）：一次双击激活 **3** 次，事件账 `click×2 + dblclick×1 + mousedown×1 + mouseup×2`。`mousedown=1 / mouseup=2` 就是线索：Win32 用 `WM_LBUTTONDBLCLK` **代替**第二次的 `DOWN`，旧实现在那一支只补了 `DoubleClick` ⇒ 第二次按下在框架里不存在，而点击族一次手势出三条。**修法：`src/shell/click_gesture.hpp` 的 `ClickStreak`（三个后端共用一份），契约 = 一次按放恰好一条 `MouseDown` + 一条 `MouseUp` + **一条**点击族事件** | `src/shell/click_gesture.hpp`；`tests/shell_click_gesture_test.cpp`；实测 2026-11-08 |
| **“只认 Click”的控件会静默丢掉双击/三击**〔交互〕 | 后端把点击族升级成 `Click`/`DoubleClick`/`TripleClick`（三种里来一条），而多数组件只列了前两种。实测：`Button` 三连点只触发 **2** 次，用户看到“第三下没反应”。按一下就激活一次的控件必须用 `ui::is_click_family(kind)`；需要区分击数的（代码区选词/选行、标题栏双击最大化、文件列表双击进入）才按 `EventKind` 各自分支 | `include/st/ui/element.hpp` 的 `is_click_family`；实测 2026-11-08 |
| **量“连点重复触发”必须先解决三个量具坑**〔观测〕 | ① **进程要声明 DPI 感知**：否则 `GetWindowRect`/`SendInput` 全按逻辑坐标解释（1.5× 下报 2355×1281、真实 3533×1922），点击落到别处，所有计数纹丝不动；② **跨场景要静默 >1.5s**：真实双击判定跨场景生效，上一场景最后一击会与本场景第一击并成双击；③ **绑定用 `$(...).on()`**：全局 `on('#id', ...)` 重复执行会叠加绑定，一次点击被计两次 | `tools/click_gesture_probe.py`（三项都写在文件头）；实测 2026-11-08 |
| **滚轮方向：正向 = 前推 = **放大**〔交互〕 | 后端约定 `wheel_delta > 0` 是前推（X11 button 4 → `+1`；Win32 `HIWORD(wparam)/120`）。写成“正 → 距离变大”就变成**往前滚把模型推远**（实测：111.98 → 125.42），而只看“距离变了”的用例照样绿。要单独断言**方向** | `three_view.cpp` 的 `Wheel` 分支；`three_view_wheel_forward_zooms_in` |
| **“按下就进系统模态循环”会吃掉后续手势**〔交互〕 | 标题栏在 `MouseDown` 里直接调 `window_begin_move()`，而它在 Win32 上是 `SendMessage(WM_NCLBUTTONDOWN, HTCAPTION)`——系统**同步**进入拖动模态循环，紧随其后的 `WM_LBUTTONDBLCLK` 到不了 UI。真窗口实测：双击标题栏 `maximized` 不变，后端日志只有 `kind=0(MouseMove)`、**一条按下都没有**；成功率约 50%（时序不同就时好时坏，所以“有时能用”极易被当成点歪了）。判据：在 `on_event` 的 `DoubleClick` 分支打一行 stderr——真实双击**一次都不打印**，而控制通道合成 `dblclick` 能命中。**修法：按下只记起点，指针移出阈值（4px）才 `begin_move`** | `src/ui/components/title_bar.cpp` 的 `caption_pressed_`；`tests/ui_title_bar_test.cpp` 的 `title_bar_real_gesture_double_click_toggles_maximize`；实测 2026-11-11 |
| **只在头文件/文档里声明的交互等于没实现**〔交互〕 | `three_view.hpp` 写了“双击回初始视角”，而 `on_event` 的 switch 里**根本没有 `DoubleClick` 分支**——而“双击没反应”极易被归因为“手势没发出来” | `three_view.cpp` 的 `EventKind::DoubleClick` 分支；`three_view_double_click_returns_home` |
| **HLSL 编译失败 = **静默**回退软件腿**〔渲染〕 | `Scene3D::create` 编译不过只打一行 warn，随后用软件腿，**能力全都在**、像素甚至更准。代价：单帧从 39.5ms 变 **14093ms**（1100×760），用户只看到“窗口一片空白、卡得动不了”。**判据：强制 `ST_SCENE3D_BACKEND=gpu` 后 `create` 必须成功且 `backend()=="gpu"`、且真出图** | `src/raster/platform_d3d11.cpp` 的 `kScene3dShader`；`tests/raster_scene3d_two_legs_test.cpp` 的 `scene3d_gpu_shader_compiles_and_renders` |
| **着色器里的变量作用域要以**最远使用者**为准**〔渲染〕 | `a2`/`f0` 声明在直接光那个 `if`/`{}` 块里，却被**额外灯光循环**和**IBL 高光**（都在块外）引用 ⇒ `error X3004: undeclared identifier`。修好一个又报下一个：**一次只报一个**，所以修完必须**再跑一次强制 GPU 的用例**，不要以为一次就好 | 同上（注释里记了「修好 a2 后又报 f0」） |
| **真窗口空白先拿别的应用做对照**〔诊断〕 | 看到“真窗口一片空白”时，先在同一台机器上起一个**不需要三维**的应用（如 gallery）。它正常 ⇒ 窗口上屏通路没问题，问题在场景/渲染那条路上，不要在 `present`/DWM/DPI 里白挖 | 本文件 · 场景 18（窗口呈现）；实测 2026-11-06 |
| **`shuangtian_run` 默认无头：要用户亲手操作必须显式要窗口**〔工具〕 | 工具曾**无条件注入** `--st-headless` ⇒ 从工具层根本起不出真窗口，而“让用户自己缩放拖动”这个需求它满足不了。已加 `window: true`（不注入该参数），且**以握手回报的 `backend`/`headless` 为准**（机器无显示服务时框架会自己回退，如实转述，不假报成功） | `packages/agents/src/agents/shuangtian/shuangtian_tools.ts` 的 `wantWindow` |
| **桌面截图的坐标系可能被 DPI 虚拟化骗你**〔观测〕 | 高 DPI（1.5×）下，**非 DPI-aware** 的抓图进程拿到的是**逻辑视图**：它报“屏幕 2560×1440”、`GetWindowRect` 报 2355×1281，而真实物理是 **3840×2160 / 3533×1921**。于是 `CopyFromScreen(rect)` 抓出来的是**错误区域**——表现为“画面只画在右半边/错位”，看着像框架的合成偏了。**判据：同一时刻 `capture`（应用内部画布）正常 + 屏幕抓图错位 ⇒ 先怀疑抓图，不是渲染**。先 `SetProcessDPIAware()` 再抓 | 本文件 · 场景 18；实测 2026-11-06（先在合成路径里白查了一轮） |
| **屏幕抓图与 `capture` 要成对看**〔观测〕 | `capture` 截的是**应用内部画布**（恒定正确，它是唯一的运行时真相源）；屏幕抓图受 DWM/DPI/遮挡影响。两者不一致时，用它俩的**差异**区分“没画”与“没上屏”，而不是拿其中一张去猜 | `include/st/ui/components/three_view.hpp` 的 `paint_frames` / `backend_rebuilds` |

## 场景 25：改「观感」（画面好不好看 / 清不清楚 / 乱不乱）

> **总判据：「好看」不在代码里，也不在你自己的截图里，只在**用的人**心里。
> 没先把判据定下来就动手，你每改一版都只能等对方说「还是不行」。**
>
> **→ 完整方法见 `docs/perceptual_changes.md`**（先把感受拆成正交量、反模式清单、协同循环）。
> 本节只记 2026-11-08 这次新增的具体坑。

| 坑 | 一句话 | 出处 |
|---|---|---|
| **先定判据再动手**〔观感〕 | 接活时先用一句话把验收标准说出来确认（「线要能一眼看出谁连着谁」「旋转时线要跟着点走」），再拆成能在截图里量的判据：端点是否落在圆点上、旋转三个视角后是否仍对齐、线宽与字号的比例。判据不过就别回报「应该好了」 | 本文件 · 场景 25；实测 2026-11-08（连线改 7 轮，用户说「用不了」。前 6 轮都在调参：粗细→颜色→虚线→透明度→引线） |
| **连续两轮「还是不行」= 换方案，不是继续调参**〔观感〕 | 两轮之后问题就不再是参数。停下来问「是不是方向错了」，并给 2~3 个备选方向让对方选——把选择权交回去，而不是把调试成本转过去 | 同上（第 7 轮才由用户点出「线不是在三维空间连接的吗」，那句话本身就是答案） |
| **数学等价 ≠ 工程等价**〔三维〕 | 「透视投影保持直线性，所以在 2D 层连两个投影点等价于画 3D 线」——**位置确实等价**。但深度调制、遮挡、旋转时的层次、更新时机全不在公式里。后果：转镜头后线与文字逐渐错位，而且永远没有纵深 | `cefu_scene.cpp` 的 `addEdge`（三维圆柱）；`three_view.cpp` 的 `project_to_screen`；实测 2026-11-08 |
| **投影只算一遍，让视口自己回答**〔三维〕 | 需要世界坐标→屏幕坐标时，调 `ThreeView::project_to_screen`，**不要在外面重写轨道相机公式**。两套计算必然漂移：参数靠人工同步、精度不同、更新时机不同 | `include/st/ui/components/three_view.hpp` 的 `project_to_screen`；它与 `ray_from_point` **必须取同样的基向量（取行不取列）**——转置在 `yaw=0` 时看起来完全正常，一转头才逐渐偏 |
| **头文件里的「实测结论」也会过期**〔诊断〕 | 看到「已知问题 / 不能这样做 / 实测失效」先问一句：这条是什么时候写的。本次实测推翻的旧结论：`three_view.hpp` 曾写「GPU 腿在交互式视口里合成失效，只剩背景色」——强制软件腿后每次旋转 **285ms**，改 GPU **5ms**（差 57 倍），而且全分辨率下就够快 | 本文件 · 场景 24 的「HLSL 静默回退」；实测 2026-11-08 |
| **力的参数是症状，布局才是根因**〔可视化〕 | 图谱连线横七竖八时，调线宽/颜色/透明度全治不好——同册节点被斥力推到球对面，投影后必然是跨屏长条。正确做法是给布局加**分簇约束**（簇锚点 Fibonacci 球均匀铺开 + 弹簧拉力，不要硬约束否则簇内重叠） | `cefu_graph.cpp` 的 `layout()`（`cluster_pull` / `cluster_spread`）；实测 2026-11-08 |
| **验证要转视角，不能只看默认那一张**〔观感〕 | 单一视角发现不了投影漂移、也看不出层次。至少 3 个角度（`yaw` 两个 + 俯视一个）各截一张对比 | 实测 2026-11-08 |
| **文字层与几何层必须共用同一相机**〔三维〕 | 文字由 C++ 侧画（QuickJS 无 Canvas 2D，见 `three3d.md` 三、能力边界），位置却必须来自视口的投影。两层各算一套 ⇒ 拖动时「几何转了、字不转」或「越转越偏」 | `main.cpp` 主循环里的 `set_projector`；实测 2026-11-08 |
| **不要用 SVG 视框坐标推断实际屏上位置**〔图标〕 | 看到 SVG 里底路径 `y 0.5..21.5`（中心 11.0）就断定「图形偏高 1 单位」，据此改了六个应用的 logo——**实际应用里根本不偏**。因为图标不是铺满视框，而是被塞进 16px 盒子并按 24 基准缩放（实际 13.3 逻辑像素），垂直居中由宿主 `(height - icon_size) * 0.5` 完成，那 1 个单位被居中吃掉了。**判据：跑应用截图、按 `device_scale` 换算成逻辑坐标再量**（本次实测图标中心 17.00 逻辑 vs 栏中心 17，正对）。同类错还有：拿物理像素当逻辑像素（1.5 倍下 13px 被误读成 8.7px） | `src/ui/components/title_bar.cpp` 的 `k_title_icon_size`；实测 2026-11-08（gbcode 图标改版） |

## 场景 26：写一次性验证脚本（自动化闭环）

> **总判据：慢的从来不是程序，是你脚本里的 `sleep`。先量一下应用的启动时间，再决定要不要等。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **把多个步骤拆成多个脚本 = 重复付启动成本**〔工具〕 | 本次实测：`cefu` 进程从 `spawn` 到 `ctl.json` 就绪只要 **0.1s**。而我把「导出脚本」「截图」拆成两个脚本、各自 `Start-Sleep 8~12`，一次验证 **60~90s**。合并成一个进程 + **轮询 `ctl.json` 而不是硬睡** ⇒ **3~5s** | 本文件 · 场景 26；实测 2026-11-08 |
| **脚本必须杀掉自己拉起的进程**〔工具〕 | 不杀 ⇒ 下一次构建链接报 `permission denied`（`failed to write output '...cefu.exe'`）。而那个错误看起来像构建系统的问题，实际是你没收拾现场 | 同上；实测 2026-11-08 |
| **构建和验证不要串在一条命令里**〔工具〕 | 触发重编时几十秒，看起来像「脚本又等住了」。构建放后台（`async`），验证单独跑 | 同上 |
| **参数迁移的真正验收是「故意写错」**〔参数〕 | 「编译过 + 能启动」证明不了参数对——静默忽略、静默截断、静默回落全都是绿的。必须逐项问：`--st-help` 列全了吗？未知参数报错吗？非法枚举值报错吗？越界报错吗？`--st-frames`/`--st-ms` 真的会停吗？ | 本文件 · 场景 27；实测 2026-11-08 |
| **`重编 0` 不等于没编**〔构建〕 | 已由本文件场景 1 记载。本次实测补充：链接失败（占用）时**编译其实已经成功**，杀掉进程后直接 `重编 0` 即可，不必 `--force` | 本文件 · 场景 1 |

## 场景 27：把 7 个应用的自写参数解析收敛到框架统一入口

> **总判据：参数解析的缺陷几乎全是「静默」的——不报错、不改行为、只是你要的那个值
> 没生效。所以每迁一个应用，都要用 `--st-help` 和**故意写错的命令行**去问它，而不是
> 只看「编译过了、能启动」。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **静默截断比报错危险**〔参数〕 | `--st-control-port 99999` 被 `static_cast<std::uint16_t>` 截成 **34463**，应用监听在用户完全没要求的端口上；外部驱动方按控制文件去连，得到「连上了、但连的是意料之外的一个端口」。修法：校验补在**框架侧**（一处修、所有应用受益），不要每应用各写一遍 | `src/app/cli.cpp`；实测 2026-11-08 |
| **「非法值」与「未知参数」必须同一条路径**〔参数〕 | 裸调 `std::stod/stoi` 抛 `invalid_argument` → `terminate`（实测退出码 `0xC0000409`，屏幕上一行 `what(): stod`），而同一命令行的 `--bogus-flag` 却是「报错 + exit 2」——一快一崩。用户看不懂、脚本拿不到码 | `apps/gbcode/main.cpp`；实测 |
| **通用开关「存在了」≠「生效了」**〔参数〕 | 统一入口后 `--st-frames` / `--st-ms` 对本应用也存在了，但自驱主循环（`start()`+`tick()`）不会替你数帧。不自己判 ⇒ **无头跑不停**（不是报错），CI 里直接挂到超时。`louyue`/`xiangqi`/`caiyun` 迁移时都补了这段判据 | 本节；实测 2026-11-08 |
| **按「下一个大标题」整段替换会误删**〔构建〕 | 用 `struct Options` 到 `auto run_app` 整段替换时，中间还夹着 `resolve_agent_url` 等函数定义 ⇒ 被一起删掉，编译报「declared static but never defined」。**按函数签名定位边界**，别按大段标题 | 本次 xiangqi 迁移；实测 |
| **按行首匹配插入代码会切断注释**〔构建〕 | 用换行加 `++frames;` 定位插入点，但那一行后面紧跟注释 ⇒ 新代码插进注释中间，报一批「`→` 不是合法标识符」。改用定点替换、`old_string` 带上完整上下文 | 本次 caiyun 迁移；实测 |
| **`.at()` 在本仓是保留给容器的**〔规范〕 | 自定义访问器命名 `AppOptionValues::at()` 被 lint L12 判违反（该规则针对「键缺失即抛异常」的容器/JSON `.at()`）。改名 `value_at`——**规则不该为我的命名让步** | `src/pkg/lint.cpp:58`；实测 2026-11-08 |
| **反向验证要「破坏得能生效」**〔验证〕 | 我把「未知参数报错」的破坏插在 `return ok();` **之前**，那条语句永远走不到 ⇒ 破坏本身没生效，测试自然仍绿。看起来像「测试无效」，实际是**验证脚本写错**。判据：破坏后要能说清「哪条路径因此被走到」 | 本节；实测 2026-11-08 |
| **多值参数别拆成两个开关**〔设计〕 | `--diff-snap <A> <B>` 拆成 `--diff-a` / `--diff-b` 会改变命令行语法（脚本与文档早已在用双值形式）。用 `value_count = 2` 让框架按声明吃 N 个值 | `include/st/app/cli.hpp`；实测 |
| **`--st-help` 必须分两段列**〔参数〕 | 通用段（框架出）+ 应用段（参数表出）。只列通用段 ⇒ 用户/Agent 找不到本应用特有开关；完全不分 ⇒ 老的排查方式（`--st-help` 看可用项）失效 | `st::app::options_usage`；实测 |

## 场景 28：嵌外部窗口 / 与「异步重排」的东西对位

> **总判据：刚下发的几何不等于对方已经按它排好。凡是「先设尺寸、再量对方内部布局」的动作，
> 量到的一定是旧值——而那组旧值看上去完全合理（没有异常、没有告警）。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **`SetParent` 之后立刻量标题栏偏移 = 量到旧布局**〔观测〕 | 嵌入 Chrome/Edge 时量出 107，而重排后真值是 0：内容被向上顶 107px、底部溢出近百像素。需要短收敛（逐帧重测，就位即停），而不是“一次量准” | `src/shell/platform_win32.cpp`；实测 2026-11-13 |
| **“面积最大的子窗口”不一定是真内容**〔判据〕 | 同一浏览器进程下 `Intermediate D3D Window`（含标题栏那块）与 `Chrome_RenderWidgetHostHWND`（真渲染视口）面积几乎一样大。取面积最大的会拿到 D3D 层，于是“偏移”永远是窗口顶端。判据：只在「top 严格大于客户区顶边」的候选里取最大 | 同上 |
| **矩形变了的同一帧读不到新布局**〔时序〕 | `sync_child_view` 里刚 `SetWindowPos` 就 `content_fits()`，读到的是旧值 ⇒ 判为“已就位” ⇒ 收敛永远不启动（resize 后内容停在旧尺寸，而断言全绿）。做法：**矩形变化本身就触发收敛**，不要用“当下读数”去决定要不要收敛 | `src/ui/components/native_host.cpp`；实测 2026-11-13 |
| **同一条不变量在两处各写一遍**〔口径〕 | `attached()` 看了句柄、而 `get_property("attached")` 只看后端读数 ⇒ 没嵌入时属性面报 `true`。读数是**机读通道**，报错会直接被自动化采信 | 同上 |
| **测试桩把被测差异抹平**〔测试〕 | 桩一上来就返回“已就位”，于是“收敛有没有跑 / 会不会停”两条用例全绿——即使把收敛整个删掉。桩必须能模拟“滞后一轮再到”的阶段（`CONVENTIONS.md` §7.2） | `tests/ui_native_host_test.cpp`；实测 |
| **桌面抓图才能验证“真的显示出来了”**〔观测〕 | 嵌入内容的像素不进 `framebuffer()`：`capture` 在那块区域拍到的是占位层（看着像“没渲染”）。要从**桌面 DC** `BitBlt` 抓窗口真像素；两者差异恰好能区分“没画”与“没上屏”。抓之前还得先把窗口提前景（否则抓到的是盖在它上面的别的窗口） | 本文件 · 场景 24；实测 2026-11-13 |
| **平台子窗口不认 UI 树的可见性与裁剪**〔UI〕 | 它由合成器直接上屏：切到别的页后嵌入的网页仍盖在新页面上；滚出视口也不消失（两条都是`capture` 看不出来的）。解法是把“可见矩形”当成一份**下发数据**（`Element::visible_rect()` = 自身 ∩ 所有 `clip_children` 祖先），不是让平台侧去猜 UI 树 | 本文件 · 场景 28；实 测 2026-11-13 |
| **隐藏子树的 `arrange` 永远不会再跑**〔UI〕 | 所以“靠布局回调收尾”的逻辑在隐藏时**一次也不会跑**——平台资源、定时器、外部句柄全部停在上一帧。必须走**可见性广播**（`set_visible` 递归整棵子树调钩子）；只发直接子元素也不行，三层嵌套里的内层收不到 | `src/ui/element.cpp`；实测 |
| **解除嵌入只还原样式、不还原几何**〔资源生命周期〕 | 嵌入期为把外部窗口的自绘标题栏退到宿主之外，它的矩形被改过：上移一个标题栏高度、高度再补同样多。只恢复样式，它就带着那个上移量留在原处——变成顶层窗口后上移量直接变成**屏幕坐标**：Chrome 实测矩形 `(0, -107)-(1955, 525)`，标题栏整条在屏外，窗口看得见、拖不动（真鼠标拖拽位移 **0**）。变通说法“反正窗口看得见”是错的：**看见的是内容，拖的是标题栏**。做法：`adopt` 时先记下嵌入前矩形（`SetParent` 之后 `GetWindowRect` 给的是相对宿主坐标，原值再也取不回来），`dismiss` 时还原 + `SWP_FRAMECHANGED`（刚恢复的 `WS_CAPTION` 不过 `WM_NCCALCSIZE` 就不算真非客户区） | `src/shell/platform_win32.cpp`、`src/shell/child_view_geometry.hpp`；实测 2026-11-13 |
| **判“窗口还能用吗”要看标题栏，不是看面积**〔判据〕 | “窗口还有一部分在屏内”不等于“用户能操作它”：标题栏在屏外就拖不动，而内容照样看得见。准确判据是**顶边中点是否落在某块工作区内**（用工作区而非显示器矩形：缩到任务栏底下同样拖不动）。多显示器下夹取要选**相交面积最大**的那块，固定在主屏会把副屏窗口搬走 | `src/shell/child_view_geometry.hpp`；实测 |

### 场景 28 续：换成「自己拥有页面对象」（WebView2）之后新踩的坑

> **总判据：平台自己会改你设过的值（DPI），且它的异步接口也不会给你可等的结果。
> 两者都不报错——属性面会显示“一切正常”，而画面尺寸或内容就是不对。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **`RasterizationScale` 会被导航重置**〔DPI〕 | `put_RasterizationScale(1.25)` 之后页面一导航，读回变 `1.000`（实测）。高 DPI 下网页缩成一半，而所有属性读数都“正常”。必须在 `RasterizationScaleChanged` 事件里**重新下发**，并在每次导航完成后再补一次 | `src/shell/platform_win32_webview.cpp`；实测 2026-11-13 |
| **`ExecuteScript` 不解析 Promise**〔异步〕 | 直接执行 `async` 函数，回来的是 `{}`（Promise 序列化成空对象）。也**不能**再发一次同步 `ExecuteScript` 去读全局：两段之间没有时序保证，实测拿到 `"pending"`。异步结果只能由页面 `postMessage` 回推 | 同上；实测 |
| **上游静态 Loader 库在 MinGW 下不可用**〔链接〕 | `WebView2LoaderStatic.lib` 是 MSVC 编译产物：报 `multiple definition of IID_ICoreWebView2*`（自带 `selectany` IID 定义）与 `undefined reference to '__security_cookie' / '_Init_thread_epoch'`。只能运行时 `LoadLibrary`（也正好是 `CONVENTIONS.md` §10 第 1 条的要求）。另外还得额外链 `uuid`（`IID_IUnknown` 在 MinGW 的 libuuid）与 `shlwapi`（`SHCreateMemStream`） | `third_party/SOURCES.md`；实测 2026-11-13 |
| **`WebView2.h` 在 `-Werror` 下红**〔第三方头〕 | 三类：`#pragma warning(...)`（GCC 不认）、每个 COM 接口「有虚函数但无虚析构」、C 风格转换。包一层 `#pragma GCC diagnostic ignored` 只盖**包头**，盖不住「我们继承它的接口」——那个告警在**模板体**里报，所以模板那个类定义得再包一次 | `src/shell/platform_win32_webview.cpp`；实测 |
| **内嵌资源没虚拟 origin 就只能单文件**〔设计〕 | 用 `NavigateToString` 加载一段 HTML，**相对路径子资源、同源 `fetch`、ES module 全部失效**（没有 origin）。要“整前端打进 exe”就必须给一个虚构 origin（如 `https://app.st.invalid/`）并用 `WebResourceRequested` 把所有请求拦下从内存取——实测 CSS/fetch/`import()` 三类全部可用 | `src/shell/platform_win32_webview.cpp`；实测 2026-11-13 |
| **“端口存在”与“端口支持”是两件事**〔判据〕 | 端口指针非空不等于能力可用（没装 Runtime / 非 Windows 时指针在、`supported()==false`）。组件只判前者就会把请求发给一个做不了的端口：**看着在做事、实际什么都不会发生**（测试实测红：`stub.navigated.empty()` 断言失败）。建设页面/导航前必须先问 `webview_supported()` | `src/ui/components/webview.cpp`；实测 |
| **懒建页面的接口要能报失败**〔契约〕 | “确保已建”若返回 `void`，调用方无法在失败时提前返回，只能继续往下发请求（就是上一条）。这个函数必须是 `[[nodiscard]] bool` | 同上；实测 |
| **新增系统库要改两处，否则只有独立工程会红**〔构建〕 | `link-libs.txt`（框架自建走它）与 `src/pkg/build.cpp` 的 `kFallbackLibsWindows`（独立工程把框架 vendor 出去、仓库根文件不在时走它）是同一份数据的两种形态。只改前者：`st` 自建全绿，而 `independent_project_builds_links_and_runs` 红在 `undefined symbol: __declspec(dllimport) CoTaskMemFree`——**报错指向源码，真因在清单** | `src/pkg/build.cpp` 的 `default_system_libs`；实测 2026-11-13（加 `ole32`/`uuid`/`shlwapi` 时踩到） |
| **没调 `CoInitializeEx` 也能“成功”，只是页面永远不出现**〔COM〕 | `CreateCoreWebView2EnvironmentWithOptions` 在未调入套间的线程上返回 `0x800401F0`（`CO_E_NOTINITIALIZED`），而本层只看到“建环境失败”一句。症状极阴：`supported=true`（Loader 能加载、Runtime 版本查得到）、窗口正常，**只有导航与页面永远不出现**。必须 `CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)`（`RPC_E_CHANGED_MODE` 不算失败）。gallery 没暴露它——它进页面时进程里已另有路径调过；换一个“窗口一建就导航”的宿主立即现形 | `src/shell/platform_win32_webview.cpp` 的 `ensure_com_apartment`；实测 2026-11-14 |
| **`ExecuteScript` 注不进“页面启动前就该在”的标记**〔时序〕 | 前端常在**模块体**里读宿主标记（`const isDesktop = !!window.__X__`）。等 `NavigationCompleted` 再 `ExecuteScript` 已经晚了一步：模块早跑完，读到的永远是 `undefined`——而返回值断言看起来“成功”（`typeof` 是 `number`、`===1` 在外层判时才成立）。正确通路是 `AddScriptToExecuteOnDocumentCreated`（本仓包为 `webview_add_init_script`），且必须在首次导航**之前**注册 | `src/shell/platform_win32_webview.cpp`；实测 2026-11-14 |

## 场景 29：向「伪终端」里投递中断（Ctrl+C）

> **总判据：`0x03` 进得了 POSIX 的行规程，进不了 Windows 的 ConPTY。
> 而且前几版的“验证”根本没在量中断——它在量“屏幕还在动”。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **写 `0x03` 在 ConPTY 里根本不中断**〔平台〕 | 实测（判据是“命令进程是否消失”）：命令跑起来后往 ConPTY 输入管道写 `0x03`，`timeout.exe` **照常跑完**、shell 也不回提示符。而**空闲时**写 `0x03` 却正常（`^C` 回显、提示符回）——conhost 只在没有前台命令时处理它 | `src/core/platform_pty.cpp` 的 `interrupt_foreground`；实测 2026-11-13 |
| **`AttachConsole` + `GenerateConsoleCtrlEvent` 也不行**〔平台〕 | ConPTY 会话没有可供 attach 的真实控制台：`AllocConsole` 后 `AttachConsole(pid)` 仍失败；即使返回成功，事件也传不到伪控制台里的前台组（实测三项判据全不成立） | 同上；实测 |
| **“有新字节”不等于“被打断了”**〔量尺〕 | 用“Ctrl+C 之后屏幕有新字节”当判据会得出**相反的结论**：`timeout` 每秒都在重绘倒计时，不打它也一直在出新字节。正确的判据是**命令进程是否从进程表消失**（+ shell 是否存活 + 能否执行下一条） | 前几轮就是错在这里，曾据此误判“cmd 能打断、PowerShell 不能” |
| **PowerShell 的 cmdlet 打不断不是缺陷**〔语义〕 | `Start-Sleep` / `Write-Output` 是 **cmdlet**，跑在 PowerShell 自己进程里、不起子进程，所以“终止 shell 的子进程”对它无效。测“中止外部命令”要用真会起子进程的（如 `ping.exe`）；这也正是真终端的语义（cmdlet 的中断由 shell 自己处理） | `tests/ui_terminal_pty_test.cpp`；实测 |
| **中止用例的“偶发红”其实是恒定红**〔诊断〕 | 它被当成环境敏感的偶发问题（历史注释还按进程模型写了“Windows 上不呈现该形态”的推断）。实测：基线二进制、空负载、多轮重复——**每次都红**，只是要等满 10 秒软超时才报，看起来像“时快时慢”。**先量红率再定性**，别按“可能不稳定”绕开 | 实测 2026-11-13 |
| **改 `pty.hpp` 要跑独立工程用例**〔构建〕 | 主工程靠间接包含拿到了 `<cstdint>`，独立工程（`independent_project_builds_links_and_runs`）直接红在 `'uint64_t' in namespace 'std' does not name a type`。头文件新用到的类型要自己 `#include` | `include/st/core/pty.hpp`；实测 2026-11-13 |

## 场景 30：给「交付体积敏感」的路径选哈希（大文件指纹 / 跨语言契约）

> **总判据：先量真实调用点的耗时，再选算法。而“量”要在目标语言的**生产路径**上量——
> 同一种算法在 C++ 和 JS 里的开销可以差 100 倍。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **同一算法在两种语言里差 100 倍**〔跨语言〕 | FNV-1a 64 哈希 259MB：C++ `-O1` **278 ms**，而 JS 手写版（BigInt）**14,317 ms**。若只看 C++ 数字就选它，打包脚本会白等 14 秒——真实现场：`pack-desktop` 总耗时 46 s | `packages/desktop/scripts/pack-desktop.ts`；实测 2026-11-17 |
| **JS 里“不用 BigInt”只能好转 3 倍，不解决问题**〔语言〕 | 把 64 位拆成两个 32 位半部（`>>> 0` 归无符号）可做到逐位一致且不碰 BigInt，但 259MB 仍需 **4,435 ms**——手写串行循环的天花板就在这。**要数量级提升只能靠库/硬件实现** | 同上（中间结论，已被推翻） |
| **“改用 SHA-256 就够了”也不对——要看谁实现**〔库〕 | 框架自带的 `Sha256` 是**可移植 C++**（267 MB/s，259MB → **972 ms**，比 FNV 还慢）；CNG（BCrypt）走 SHA-NI 是 **1777 MB/s（146 ms）**，差 6.6 倍。同一个算法名下面完全是两回事，**要指定实现而不是算法** | `src/core/hash.cpp` 的 `content_hash64` |
| **跨语言的哈希是契约，改边就得同步边界并加守卫**〔契约〕 | trailer 里的值由 TS 写、C++ 重算比对。只改边不改另一边的症状**不是崩溃而是“每次启动都重写 259MB”**（能跑、只是莫名慢）。两侧各放一条**已知向量**守卫：C++ 侧 `tools/content_hash_cross_check.cpp`、JS 侧 `scripts/pack-desktop.test.ts` | 同上 |
| **同一个 payload 在启动路径上被哈希了两次**〔算法〕 | `read_payload_from_self` 校验 payload 一次，`materialize_server` 又对 payload 与既有侧车各算一次——**同一份内存被算了两遍**，白白多付一份全量哈希成本 | `apps/gebai_desktop/main.cpp` |
| **“写文件慢”可能是哈希慢，不是 IO 慢**〔归因〕 | 用户报“写个文件这么慢”；实测物化：读 166 ms / 写 810 ms / **哈希 13.9 s**。凭直觉去优化写盘（或换 SSD）会白花力气。**先分段计时再动手** | `tools/materialize_cost_probe.cpp`（本次新加的量尺） |

## 场景 31：改「自适应内容」的组件（气泡/视图跟着内容变宽变高）

> **总判据：容器必须把**自己的 `max_width`** 算进「给子元素的可用宽」与「自己占的矩形」。
> 漏了这一步，声明的 `max_width` 只在 `arrange` 后生效，而**传给子元素的宽仍是父级的整幅值**——
> 子元素按错的宽排版，父级按对的宽摆位，两边口径分裂。**

| 坑 | 一句话 | 出处 |
|---|---|---|
| **自己的 `max_width` 没传给子元素（真正的根因）**〔布局〕 | 气泡 `Row → Card(max_width=520) → 视图`：`Element::measure` 的可用宽只取了 `constraints.max_width`（Row 主轴是 `kUnbounded`），于是无界一路传到下游。实测探针：`Row max_w=1150` → `Card max_w=1e9 avail_w=1150` → `内层 max_w=1e9 avail_w=1e9`。下游按 1106 排（行少、矮），`arrange` 只给真实 488（行多、高）⇒ **宽度不随内容走**（161 字符的推理块只有 80px 宽）+ 长正文末行被裁。**修法**：在 `available_width` 上再 `clamp(min_width, max_width)` | `src/ui/element.cpp` 的 `Element::measure`；实测 2026-11-18 |
| **自己的 `max_width` 也没夹住自己的矩形**〔布局〕 | 只修 `measure` 不够：`arrange` 拿到的 `rect` 直接当 `bounds_`，父级（Row 主轴无界）给多宽就摆多宽 ⇒ 容器自己声明了上限也不生效，里面的 `grow` 子项照样填满整幅。两处必须成对：一边算约束、一边落实自己占的框 | `src/ui/element.cpp` 的 `Element::arrange` |
| **用「内容自适应」的东西做探针 ⇒ 逆向验证全绿**〔取证〕 | 拿 `MarkdownView(shrink_to_fit)` 或 `Text` 当探针时，它们会把宽自己缩到内容宽，**掩盖「拿到的可用宽是无界」这件事**——修复逐条回退都绿。唯一有效的探针是 **`grow=true` 的子元素**：它必须填满可用宽，且要到 `arrange` 后才有宽（所以判据读 `bounds().width`，不是 `measured_size()`） | `tests/ui_measure_width_constraint_test.cpp`；逆向验证后修正 |
| **别为绕根因加补丁：会连带引入新缺陷**〔取证〕 | 未找到真正根因前，我在 `MarkdownView` 里加了「用上轮框宽」「arrange 自我修正高度」「清脏时机」三层补丁。根因修好后逐条验证，**全部不再需要**，而且它们自己引入过两个新缺陷：宽度正反馈塌缩（456→228→128→80）、兄弟重叠（推理块卡片盖住正文第一行）。**改多了就得逐条删回去重验** | 同上（git diff 可见这轮增删） |

## 场景 32：给应用配图标（标题栏 / 任务栏 / 资源管理器 / 托盘）

同一个应用在**四条链路**上各用一份素材，而它们必须“看起来是同一个东西”。
没有哪一处代码会“错”：都能编译、能启动、属性面自洽——错在**多份资产之间的对应关系**。

```
py -3 tools/icon_consistency_check.py            # 全量检查（有问题退出码 1）
py -3 tools/icon_consistency_check.py xiangqi    # 只查一个
py -3 tools/icon_consistency_check.py --project D:/code/dev-tools
                                                # 校验**外部工程**（可重复给多个）
```

⚠ **外部工程默认不在扫描范围**（它不在 `apps/` 下），而它恰恰最容易漏——
交付独立工程时**必须**带上 `--project <工程根>`，否则“全部通过”不包含它。

接入只需三行（公开头 `st/app/icon.hpp`，不要自己抰）：

```cpp
#include "st/app/icon.hpp"
st::app::icon::attach_png(opts.window_icon_png, b::embed<"assets/x-icon.png">());
st::app::icon::register_svg("x-logo", b::embed<"assets/x-logo.svg">());
st::app::icon::apply_brand(frame->title_bar(), "x-logo");   // 首帧前
```

| 坑〔场景〕 | 现象 | 真因 / 判据 | 出处 |
|---|---|---|---|
| **只改 SVG 不改 PNG ⇒ 一个应用两个图标**〔图标〕 | 标题栏是 A 形，任务栏/资源管理器是 B 形 | `apps/<app>/assets/` 下 `<app>-logo.svg`（标题栏）与 `<app>-icon.png`（窗口）+ `<app>.ico`（PE 资源）**三份必须同一记号**。相期的红/白/蓝三色条曾被改成深灰人像（`c018aee9`）而**只改了 SVG**，于是标题栏人像、任务栏三色条 | `tools/icon_consistency_check.py`（配色同源校验） |
| **`set_icon("svg:X")` 却没注册 `X` ⇒ 图标静默不画**〔图标〕 | 标题栏那个格子是空的，**控制通道读 `icon` 属性一切正常**（就是那个字符串） | `Icon::draw` 查不到就什么都不画、也不报错。判据：`svg:` 后面的 id **必须**出现在 `register_svg`/`add_single` 的参数字符串里；且注册必须在首帧前 | `include/st/app/icon.hpp` |
| **256px 看着很好，缩到 16px 糊成一片**〔图标·量具〕 | 九宫格图标在 256 预览下清晰可辨（九个点分明），任务栏上是九个模糊圆斑 | 图标唯一真正的门槛是 **16px**，不是 256px。量法：把源图按**面积平均**缩到 16/32/48，再最近邻放大 8 倍看（`assets/preview_small.py`）。判据：**16px 下元素边界仍可分**。九个小点过不了（每点不到 1px），四格块能过（每格约 3px） | `tools/make_icons.py` 的风格约定；实测于 dev-tools 首版九宫格 |
| **`apps/app_icon.hpp` 外部工程 include 不到**〔图标·工效〕 | 独立工程里写 `#include "../app_icon.hpp"` 必然找不到；自己抰一份又把三个隐约定重踩一遍 | 那三行（`attach_png`/`register_svg`/`apply_brand`）依赖三个**只在内仓可见**的约定：`uint8_t` vs `char`（直接 `reinterpret_cast` 违反 L6）、注册必须在首帧前、标题栏必须写 `svg:` 前缀。已提升为公开头 `st/app/icon.hpp`；`apps/app_icon.hpp` 仅作转发 | `include/st/app/icon.hpp` 文件头 |
| **一致性检查器不扫外部工程**〔图标·验收〕 | 内置九个应用全绿，而外部工程那套四链路**一条都没被查** | 检查器只遍历 `ROOT/apps/<name>`。交付独立工程时必须显式 `--project <工程根>`（已支持，可重复给多个）。另一个易路：`--project` 的**值**会被当成应用名再查一遍（值是绝对路径，按“名字在 args 里”删不掉）——按“紧随 `--project` 之后”删 | `tools/icon_consistency_check.py` 的 `check_app(project=…)` |
| **宽扁卡片上的对角线渐变 ⇒ 上下反相**〔绘制〕 | 想“上亮下暗”，实测 `top=181 / bottom=225`（下边更亮一倍） | 线性渐变按**画布绝对坐标**投影：卡片宽>高时梯度主要沿 x 走，上下两边的投影值几乎相等甚至反相。要“光从上来”就用**纯纵向**渐变 | `src/ui/element.cpp` 的 `paint_box` |
| **用半透明白画“阴影” ⇒ 反而变亮**〔绘制〕 | 想要侧边暗线，实测侧边是 **+21/+42**（比卡内底色亮） | 任何 alpha 的白叠在灰底上都是“变亮”。阴影必须用**暗色**叠加。属性面看着 alpha 合理，只有量像素才知道方向反了 | 同上（`TopBottomShaded`） |
| **渐变填充路径在 GPU 上退化成单色**〔绘制·两条腿〕 | 暗色主题气泡**四边都有浅色亮边**，配置明明是“上下两道”；同一份配置在**无头截图里完全正常** | `GpuCanvas::fill_path` 曾无条件取 `paint.color()`，而 `Paint::with_gradient` 把 `color_` 设成**第一个色标**。于是 `edge→透明` 的亮带取到满亮（整圈发亮）、`透明→暗→透明` 的侧边取到全透明（不画）。软件腿逐像素 `Paint::sample` 从不如此 ⇒ **只有真实窗口错、截图永远对**（这是它最难查的一点，见下条判据） | `src/raster/platform_d3d11.cpp` 的 `rasterize_path_gradient`；`tests/gpu_fill_path_gradient_test.cpp` |
| **“截图对、桌面错” ⇒ 先查后端而不是先查配置**〔两条腿〕 | 用户报“桌面看着不对”，而自己截的图一切正常；越查越怀疑配置/主题/DPI | 无头走**软件光栅器**、真实窗口走**GPU(D3D11)**。判据：`metrics.renderer`（`software` / `gpu`）与 `metrics.headless`。**两者不同就先把同一条链路复现出来**（`run(action=start, window=true)` + 桌面截图），不要再在无头里调参数——那是在量另一条腿。GPU 侧能力缺口（渐变、模糊、遮罩）都可能只在一侧缺失 | 本轮实测：无头 20/27（正确） vs 桌面 98（错误），配置与主题全程无辜 |
| **环带只有 1~2px 宽 ⇒ 固定点采样一左一右不对等**〔取证〕 | 完全对称的图，左边量到 242、右边只量到 181 | 亚像素环带在逐像素网格上常只占 1 格。**扫描整个环带厚度取极值**，再沿边取中位数；另：取“最亮”量不到暗线（会取到内侧底色），要取**偏离最大**的极值 | `tests/ui_highlight_edges_test.cpp` |

## 场景 33：状态要在两个地方保持一致（选择器 / 开关 / 报表）

它们的共同形状：**真值在一个地方，展示在另一个地方**，而展示侧有自己的初始默认值。
没人“算错”——错在**两处没人同步**，而属性面看着完全自洽（只与真实状态不符）。

| 坑〔场景〕 | 现象 | 真因 / 判据 | 出处 |
|---|---|---|---|
| **应用是暗色、主题选择器勾着亮色**〔同步〕 | 点标题栏主题按钮，色卡墙上打勾的是「亮色」；而整窗明明是暗色 | 两段都没接：① `ThemePicker` 构造时 `populate_builtins("light")`（写死的兵底）；② `TitleBar::apply_theme`（主题变更**唯一**会到达本组件的路径）从不把它交给选择器。已修：`Theme::name()` 在应用合成路径写入 + `TitleBar::apply_theme` 转发。判据：**上报值与展示值逐帧对齐**，且上电首帧就对齐 | `src/ui/components/title_bar.cpp` 的 `apply_theme`；`tests/app_theme_propagation_test.cpp` |
| **`Theme::name()` 对内建主题恒为 `light`**〔同步·上报〕 | 应用明明是暗色，而控制通道 `theme` 命令报 `name="light"`（标题栏选择器也因此把所有暗色应用都当成亮色） | 只有 `theme_io.cpp` 从**主题文件**加载时写过 `name_`，**内置主题的合成路径没写**。`Theme::light()/dark()` 自己写了，但**应用合成路径**（`compose_theme_with`）没写——而后者才是实际生效的那一份 | `src/app/app.cpp` 的 `compose_theme_with` |
| **测“谁把值传给谁”时，被测路径被短路**〔取证〕 | 先写的断言是 `builtin_theme("dark")->name() == "dark"`，**回退修复后仍全绿** | `builtin_theme()` 直接返回 `Theme::dark()`，而它自己就会写名字——真正的缺陷在那个被绕过的合成函数里。教训：断言必须走**用户实际经过的那条链**（应用级 `set_theme_name` + 推一帧），不能取同名的简化版 | `tests/app_theme_propagation_test.cpp`；`CONVENTIONS.md` §7.2 |
| **“每帧同步”没做同值逃逸 ⇒ 每帧标脏**〔性能〕 | 功能看着完全正常，只是 CPU 烧着（持续全帧重绘） | `apply_theme` 是**每帧**跑的（主题到达组件的主路径）。在它里面对子组件 `set_current(...)` 而不做同值早退，就是每帧沿祖先链 `mark_dirty`。写法：`set_current` 首行 `if (current_ == name) return;` | `src/ui/components/theme_picker.cpp` 的 `set_current` |
| **空态选择器点开日历停在 1970 年**〔同步·默认值〕 | 待办页的到期时间没填，点日历钮看到的是 **1970 年 1 月**（要逐月翻 56 年才到今天） | 两个独立原因叠在一起：① `DatePicker` 构造默认 `value_ = Date{}`，而 `open()` 直接拿它定初始视野；② 应用没注入“今天”（组件**故意**不读系统时钟，否则不可测、且无头/CI 时区不同会把高亮落到别处）。两半都要做：组件侧加 `has_explicit_value_`（`Date{}` 是**合法日期**，不能当哨兵）并在空态下用 `today_` 定视野；应用侧注入 `set_today` | `src/ui/components/date_picker.cpp` 的 `open()`；`tests/date_time_picker_test.cpp` |
| **两道机制做同一件事 ⇒ 回归测试失去判别力**〔取证〕 | 给“空态开在今天”写的用例，**逐条回退修复都不变红**——看起来像“测试没用” | 当时同时留了两条路径：`initial` 按 today 选 + 再补一句 `show_month(today)`。回退任一条，另一条把它补上，所以恒绿。**删掉冗余那条**后回退立刻变红。判据：能用一条路径表达的就不要两条 | `src/ui/components/date_picker.cpp`（已删掉冗余 `show_month`） |
| **`set_value` 的同值早退吞掉“首次设值”**〔同步〕 | 空态控件上调用 `set_value(1970-01-01)`（正好等于零值），返回后仍是“没值”状态 | 早退判据 `clamped == value_` 在空态下成立，而那次调用恰恰是“用户真的选了它”。**标志位要早于早退置位**，否则“选了零值”与“没选”永久混为一谈 | `DatePicker::set_value`：`has_explicit_value_ = true` 提到早退之前 |
| **“逐条回退都绿”时先数一遍有几道机制**〔取证〕 | 逆向验证全绿，第一反应是“测试写错了” | 更常见的原因是**实现里有冗余路径**（每道都能独立满足断言）。先 grep 一遍实现里有没有第二处做同一件事，再判断测试 | 同上（本轮实测） |
| **声明式回放把存档改掉，而合成器没人叫醒**〔同步·主题〕 | 同一份 `kBubbleStyle` 的两个气泡，一条顶边是主题蓝 `rgb(160,192,254)`、另一条是白 `rgb(253,251,248)`；用户原话「**页面变动后会恢复蓝色边框**」 | `highlight 0.85` 只定强度，`apply_declaration` 写的是**白色占位**，真色由 `apply_theme_glass` 合成；而合成器只在「主题版本变了 / 本元素申请刷新」时跑，声明式每帧回放却**每帧把占位写回去** ⇒ 按 key 复用的元素版本已同步、合成再不跑，白色直接上屏。“页面变动就好”正是因为那次变动申请了刷新。修法：写存档的入口（`set_top_highlight_override` / `set_backdrop_tint_declared`）**必须 `request_theme_refresh()`** | `include/st/ui/element.hpp` 的 `set_top_highlight_override`；`DESIGN.md` §4.2.20.1；`tests/ui_glass_highlight_theme_synthesis_test.cpp` |
| **用例每帧 `set_theme` ⇒ 缺陷永远测不到**〔取证〕 | 上一条写的回归用例，删掉修复仍然 PASS | 每帧 `set_theme` 让**主题版本号递增**，`apply_theme_tree` 的条件①恒真、每次都重算——正是缺陷绕过的那条路径被强行修好了。正确写法：**只下发一次主题 + 先 `layout` 两遍把版本落稳**，再单独回放样式串、再走一帧。判据：复现里出现的条件必须与你声称的缺陷路径一致 | 同上（`glass_highlight_survives_style_replay_after_theme_applied`） |
| **`set_property("style", …)` 传裸串静默返回 `false`**〔取证〕 | 用例里回放样式串那一步看似执行了，断言却量到 `alpha=0` | 属性面那条要求参数是 **JSON 值**，传裸串拿不到字符串、直接 `false`（且用例里 `(void)` 掉了返回值）。**用例里的“执行了一步”必须验证那一步真的成功**（`ST_REQUIRE(applied == 1U)`），否则测的是“没回放时的状态” | 同上 |
| **弹窗新增一块内容就和上一块叠上**〔几何〕 | 主题弹窗加了“显示缩放”区后，分隔线与标题压在最后一行色卡的名字上。属性面全对（每个控件都有自己的 bounds），**只有截图看得见** | 两张高度表各算一遭：卡片总高算的是“色卡墙 + `extra`”，而缩放区是从**卡片底部倒推**一段高度——那段里又含一个本应在上方的呼吸位，于是两块之间**一分不剩**。判据：把“上方间距”与“下方区块高”**分开分配**，并给自绘部分开只读几何属性（`swatch_bottom` / `scale_top`），让“叠没叠”可断言而不是靠看图 | `src/ui/components/theme_picker.cpp` 的 `center_card`/`scale_area`；`tests/ui_theme_picker_scale_test.cpp` |
| **“组件抛回调、应用写实现”⇒ 只有第一个应用能用**〔接线〕 | 主题弹窗里的 DPI 缩放在 gallery 正常，gbcode/xiangqi/louyue 全是“有控件、拖了没反应”（用户报“大部分应用没有生效”） | 真切换是 `on_scale_change → Application::set_device_scale`，**要求每个应用自己接一次**，而全仓只有 gallery 接了。判据：**窗口级能力（DPI/剪贴板/子窗口嵌入）归宿主契约**（`HostFocus::host_*`，在 `Application::start()` 一处接线），组件只问宿主；三个方法全给默认降级（`false`/`1.0`/`false`），于是桩宿主与离屏渲染一行不用改 | `include/st/ui/host_focus.hpp` 的 `host_scale_supported`/`host_device_scale`/`host_set_device_scale`；`src/app/app.cpp` 的 `start()` |
| **自写动画不走基类通道 ⇒ 帧循环根本不起来**〔动画〕 | 开关点完“卡在中间”，滑块永远停在半程（用户原话：点完会卡在中间一会） | 2026-12-07 实测两层，缺一层都复现：① `Switch` 自己维护 `toggle_time_`，基类 `on_time_advance()` 里的 `advance_animation()` 对它**恒为假**，默认实现什么也不做，而它当时既没重写 `on_time_advance()` 也没在 `toggle()` 里 `request_animation()`；② 即使重写了也不够——`UiRoot::advance_time_driven_states()` 在“无唤醒点且上一帧没动画”时**直接 return**，形成“要续帧得先被调、要被调得先有动画在跑”的死锁。**两句代码都要**：起点（`toggle`/`set_checked`）自己 `request_animation()` 打破死锁，`on_time_advance()` 接管后续续帧。量尺：点击后 `metrics.frames` 净增（修复前 **1**、修复后 **9**），且动画结束后必须归 0（否则永不收敛）。**别用控制通道高频采样量它**：一次往返 ~1.5s，比动画本身长两个数量级 | `src/ui/components/toggle.cpp` 的 `toggle`/`set_checked`/`on_time_advance`；`src/ui/ui_root.cpp` 的 `advance_time_driven_states`；`tests/switch_animation_test.cpp` |
| **量动画用控制通道往返 ⇒ 量到的是链路延迟**〔取证〕 | 想量“滑块动画持续多久”，连续采样 `knob` 属性，结果 24 次采样每次间隔 ~900ms，全是同一个值 | 控制通道一次调用要握手+序列化，实测 `capture_hash` 单次 **1496ms**，而默认动画只有 `motion_normal`≈200ms。取证的量尺必须**快于被测特征**：改量**帧计数**（`metrics.frames` 单调递增，取差值）而不是逐帧取属性；或用应用内 JS 脚本（`--st-enable-script`）在进程内采样 | 本轮实测（`shuangtian_metrics` 的 `frames` 净增） |


## 场景 34：判“某个像素块被裁了”时，拿什么量

> **总判据：比“整个区域的像素差”会把**外框自身**的变化算进来，得出“没修好”。
> 必须只量**会被裁的那个东西**（内容自己的轮廓/墨迹）。**

| 坑〔场景〕 | 现象 | 真因 / 判据 | 出处 |
|---|---|---|---|
| **圆角卡片会把贴边的子件裁掉**〔裁切〕 | gbcode 标签条左上角胶囊看着“斜切”、右上角动作钮缺角。而 `get` 回读 `#editor-tabs` 的 `bounds` 宽高完全正常——**不是挤压布局，是 `clip_children` 裁了绘制** | 卡片 `radius` + `clip_children=true` 时，`push_clip_rounded_rect` 会把顶到边的子元素按弧线切掉。弧线的**横向侵占只发生在上/下各 r 行内**，所以 34 高的标签条被切的是两端各 18 行。修法：给该条带加 `padding_x`（不要收小卡片圆角——那是设计身份） | `apps/gbcode/page.hpp` 的 `kCardCornerInset`；`DESIGN.md` §4.2.17j-1 |
| **量“修好了没”不能比整块区域的像素**〔取证〕 | 把卡片圆角 14↔0 截同一区域比像素，得到 **103 个差异像素**，差点据此断言“没修好” | 那 103 个全在**卡片自己的角落**（圆角 vs 直角的背景本就不同），跟标签毫无关系。正确判据：**只比会被裁的东西**——胶囊左缘轮廓（逐行一致 = 没被裁）或图标墨迹集合 | 同上；`qa/measure_tabs.py` 的量法说明 |
| **“内缩避让”与“输出区”要分开**〔观感〕 | 给标签栏加避让后，顺手把整块终端往内缩——文字/光标/命中会整体偏 | 避让只作用于**顶到圆角的那条带**（标签栏），内容区该贴边就贴边。回归要有**反向护栏**断言“输出区不跟着让” | `tests/ui_terminal_panel_test.cpp` 的 `terminal_output_area_is_not_inset` |

## 怎么用这份速查

**开工前**：扫一眼你**当前场景**那一节（30 秒）。
**卡住时**：先来这里查"这类事以前踩过什么"，再去出处看详情。

> 若某条让你省下了往返，**回来给它加出处链接或补一条**——
> 这份表的价值就是"下一个撞同一堵墙的人能查到"。
