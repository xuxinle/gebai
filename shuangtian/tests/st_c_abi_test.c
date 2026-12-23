// st_c ABI 自测（纯 C：故意用 C 编译器编，确保头文件真的是 C 兼容的）
//
// 这是 P0 的验收门：覆盖六条铁律里能自动断言的部分。
// 每一项失败都打印 [FAIL]，退出码 = 失败数。

#include "st/c/st_c.h"

#include <stdio.h>
#include <string.h>

static int g_passed = 0;
static int g_failed = 0;

static void check(int condition, const char* what) {
  if (condition) {
    ++g_passed;
    printf("  [ok]   %s\n", what);
  } else {
    ++g_failed;
    printf("  [FAIL] %s   (last_error: %s)\n", what, st_last_error());
  }
}

static void check_eq_int(int actual, int expected, const char* what) {
  if (actual == expected) {
    ++g_passed;
    printf("  [ok]   %s\n", what);
  } else {
    ++g_failed;
    printf("  [FAIL] %s   (got %d, want %d; last_error: %s)\n", what, actual, expected,
           st_last_error());
  }
}

// 读一段输出到调用方缓冲：先问长度，再按需分配（这就是 ABI 约定的用法）
static char g_buffer[65536];

static int read_out(int (*fn)(char*, int), char* out, int cap) { return fn(out, cap); }

int main(void) {
  printf("=== st_c ABI self-test ===\n");

  // ── 1. 版本与错误码（绑定的第一道校验） ──
  printf("\n[1] version & error names\n");
  check(st_version() != NULL && strlen(st_version()) > 0, "st_version non-empty");
  check_eq_int(st_abi_version(), 10000, "st_abi_version == 1.0.0");
  check(strcmp(st_error_name(ST_ERR_DEAD_HANDLE), "dead_handle") == 0, "error_name(dead_handle)");
  check(strcmp(st_error_name(ST_ERR_HANDLE), "handle") == 0, "error_name(handle)");
  st_clear_error();
  check(strlen(st_last_error()) == 0, "clear_error empties last_error");

  // ── 2. 应用生命周期 ──
  printf("\n[2] app lifecycle\n");
  st_app app = st_app_create("abi-test", "0.1.0", "{\"headless\":true}");
  check(app != NULL, "create headless app");
  if (app == NULL) {
    printf("\nFATAL: cannot continue without app\n");
    return 1;
  }
  check_eq_int(st_app_headless(app), 1, "headless flag reported");

  // 未 start 就 tick 必须拒绝（铁律 3：状态错误要说清楚，不静默成功）
  int before_start = st_app_tick(app);
  check(before_start < 0, "tick before start is rejected");
  check(strlen(st_last_error()) > 0, "tick-before-start sets last_error");

  check_eq_int(st_app_start(app), ST_OK, "start returns OK");
  check_eq_int(st_app_start(app), ST_OK, "start is idempotent");
  check(st_app_control_port(app) > 0, "control port assigned");

  // ── 3. 组件自省（铁律 4 的地基） ──
  printf("\n[3] component introspection\n");
  int list_len = read_out(st_component_list, g_buffer, (int)sizeof(g_buffer));
  check(list_len > 0, "component_list returns data");
  if (list_len > 0 && list_len < (int)sizeof(g_buffer)) {
    printf("         components: %.120s…\n", g_buffer);
    check(strstr(g_buffer, "Text") != NULL, "component_list contains Text");
    check(strstr(g_buffer, "Button") != NULL, "component_list contains Button");
  }
  st_clear_error();
  int props_len = st_component_properties("Text", g_buffer, (int)sizeof(g_buffer));
  check(props_len > 0, "Text has properties");
  if (props_len > 0 && props_len < (int)sizeof(g_buffer)) {
    check(strstr(g_buffer, "text") != NULL, "Text properties include 'text'");
  }
  st_clear_error();
  check_eq_int(st_component_properties("NoSuchComponent", g_buffer, (int)sizeof(g_buffer)),
               ST_ERR_NOT_FOUND, "unknown component -> NOT_FOUND");

  // schema 只有 44/84 有；没有不是错误，必须是空数组
  st_clear_error();
  int schema_len = st_component_schema("Switch", g_buffer, (int)sizeof(g_buffer));
  check(schema_len >= 2, "Switch has schema (measured: 2 entries)");

  // ── 4. XML 建树（铁律 5：语言侧不需要组件名单） ──
  printf("\n[4] XML build\n");
  const char* xml =
      "<Column gap=\"8\" padding=\"12\">\n"
      "  <Text id=\"title\">Mutable title</Text>\n"
      "  <Button id=\"ok\" variant=\"primary\">OK</Button>\n"
      "</Column>\n";
  char report[8192];
  st_element root = st_build_xml(app, xml, report, (int)sizeof(report));
  check(root != NULL, "build_xml returns a root element");
  if (root != NULL) {
    printf("         report: %.160s…\n", report);
    check(strstr(report, "\"clean\":true") != NULL || strstr(report, "\"clean\": true") != NULL,
          "build report is clean");
    check_eq_int(st_element_is_alive(root), 1, "root handle is alive");

    // 重要：**必须先 set_root 再 find**。
    // 元素只有挂进树才叫得上「在树上」——`query_elements` 是遍历 UiRoot 的树，
    // 游离的元素（只是 unique_ptr 持有）根本不在遍历范围里。
    // 这是各语言绑定必须遵守的调用顺序，写进文档。
    check_eq_int(st_set_root(app, root), ST_OK, "set_root takes ownership");
    check_eq_int(st_element_is_alive(root), 0, "root handle retired after set_root");

    // ── 5. 查元素 + 改属性（铁律 4：属性走 JSON，无组件专用函数） ──
    printf("\n[5] find / set / get\n");
    st_element title = st_element_find(app, "#title");
    check(title != NULL, "find('#title') after set_root");
    if (title != NULL) {
      char text[256];
      int n = st_element_text(title, text, (int)sizeof(text));
      check(n > 0 && strcmp(text, "Mutable title") == 0, "read initial text");

      const char* props = "{\"text\":\"Changed by ABI\"}";
      char changed[1024];
      char rejected[1024];
      int rc = st_element_set(title, props, changed, (int)sizeof(changed), rejected,
                              (int)sizeof(rejected));
      check_eq_int(rc, ST_OK, "set properties returns OK");
      printf("         changed: %s\n", changed);
      printf("         rejected: %s\n", rejected);

      st_element_text(title, text, (int)sizeof(text));
      check(strcmp(text, "Changed by ABI") == 0, "text actually changed");

      // 拼错属性名必须被如实拒绝（rejected 的 reason 要可区分）
      rc = st_element_set(title, "{\"textt\":\"typo\"}", changed, (int)sizeof(changed), rejected,
                          (int)sizeof(rejected));
      check_eq_int(rc, ST_OK, "set with typo still returns OK");
      check(strstr(rejected, "unknown_name") != NULL, "typo lands in rejected[].reason");

      // 快照
      char snapshot[8192];
      int snap_len = st_element_get(title, snapshot, (int)sizeof(snapshot));
      check(snap_len > 0, "element_get returns snapshot");
      check(strstr(snapshot, "\"type\"") != NULL, "snapshot has type field");

      // invoke + handled（handled 才是权威答复）
      //
      // 断言口径：**不假设某个组件一定处理某动作**，而是断言
      //   「handled 能如实区分处理与未处理」——实测 Text 对 click 返回 1、对 submit 返回 0。
      // 这才是要钉住的性质：调用方靠 handled 区分"发生了"与"没发生"，它必须是真的。
      int handled = -1;
      rc = st_element_invoke_handled(title, "click", "", &handled);
      check_eq_int(rc, ST_OK, "invoke returns OK");
      printf("         Text.invoke(click)  handled=%d\n", handled);
      check(handled == 0 || handled == 1, "handled is a definite 0 or 1 for click");

      handled = -1;
      rc = st_element_invoke_handled(title, "submit", "", &handled);
      check_eq_int(rc, ST_OK, "invoke(submit) returns OK");
      printf("         Text.invoke(submit) handled=%d\n", handled);
      check(handled == 0, "unhandled action reports handled=0 (submit on Text)");
    }

    // 正面用例：诊断必须真的抓得住写错的东西（否则"报告一片祥和"＝没有任何保护）
    printf("\n[4b] diagnostics catch typos\n");
    {
      char bad_report[8192];
      // 用一个确定不存在的属性名（实测 `Text.size` 本身也不属于 Text，同样会被抓到；
      // 这里用 bogus 表达"纯拼写错误"这个最典型的形态）
      st_element bad = st_build_xml(
          app, "<Column><Text id=\"x\" bogus=\"1\">t</Text></Column>\n", bad_report,
          (int)sizeof(bad_report));
      check(bad != NULL, "build still succeeds with a bad attribute (tolerant by default)");
      check(strstr(bad_report, "unknown_attributes") != NULL, "report has unknown_attributes key");
      check(strstr(bad_report, "bogus") != NULL,
            "bad attribute name is reported (not silently ignored)");
      if (bad != NULL) st_element_release(bad);
    }

    // ── 6. 句柄代数（铁律 2：销毁后旧句柄必须明确失效） ──
    printf("\n[6] handle generations\n");
    st_element temp = st_element_create(app, "Text", "{\"text\":\"temp\"}");
    check(temp != NULL, "create element by type name");
    if (temp != NULL) {
      check_eq_int(st_element_is_alive(temp), 1, "temp handle alive");
      check_eq_int(st_element_release(temp), ST_OK, "release temp element");
      check_eq_int(st_element_is_alive(temp), 0, "temp handle dead after release");
      st_clear_error();
      char dummy[64];
      int dead = st_element_get(temp, dummy, (int)sizeof(dummy));
      check(dead < 0, "using dead handle returns error (not a crash)");
      printf("         dead-handle error: %s\n", st_last_error());
    }

    // 交所有权后不能再用（铁律 1：所有权必须唯一）
    printf("\n[7] ownership transfer\n");
    // 用 id 定位（与类型名无关）。注意 XML 的 <Column> 实测映射成 Panel 类型，
    // 所以不能按 "Column" 这个类型名去找——这类映射差异正是"按 id 定位"更稳的原因。
    st_element host_col = st_element_find(app, "#title");
    check(host_col != NULL, "find('#title') as transfer target");
    st_element moved = st_element_create(app, "Text", "{\"text\":\"owned\"}");
    if (moved != NULL && host_col != NULL) {
      check_eq_int(st_element_add_child(host_col, moved), ST_OK, "add_child transfers ownership");
      check_eq_int(st_element_is_alive(moved), 0, "handle retired after transfer");
      check_eq_int(st_element_release(moved), ST_ERR_HANDLE, "release on retired handle fails");
    }
  }

  // ── 8. 主循环（铁律 6） ──
  printf("\n[8] main loop\n");
  int ran = 0;
  while (!st_app_should_quit(app) && ran < 3) {
    int frame = st_app_tick(app);
    check(frame > 0, "tick returns a positive frame number");
    ++ran;
  }
  check(ran == 3, "ran exactly 3 frames");

  int metrics_len = st_app_metrics(app, g_buffer, (int)sizeof(g_buffer));
  check(metrics_len > 0, "metrics returns JSON");

  // ── 9. 截图（无头闭环的落点） ──
  printf("\n[9] capture\n");
  char path[1024];
  int cap_rc = st_capture(app, NULL, path, (int)sizeof(path));
  check(cap_rc > 0, "capture returns a path");
  if (cap_rc > 0) printf("         captured: %s\n", path);

  char hash1[64];
  char hash2[64];
  st_capture_hash(app, NULL, hash1, (int)sizeof(hash1));
  st_capture_hash(app, NULL, hash2, (int)sizeof(hash2));
  check(strlen(hash1) > 0, "capture_hash returns a hash");
  check(strcmp(hash1, hash2) == 0, "same frame -> same hash (stable)");

  // ── 10. 缓冲不足必须报所需长度（各语言都靠它重试） ──
  printf("\n[10] buffer contract\n");
  st_clear_error();
  int small = st_app_metrics(app, g_buffer, 4);
  check(small > 4, "insufficient buffer still reports needed length");
  printf("         needed=%d, given cap=4\n", small);

  // ── 11. 销毁幂等 ──
  printf("\n[11] destroy\n");
  st_app_request_quit(app);
  check_eq_int(st_app_should_quit(app), 1, "quit flag set");
  st_app_destroy(app);
  st_app_destroy(NULL);   // 幂等 + NULL 安全
  ++g_passed;
  printf("  [ok]   destroy is idempotent and NULL-safe\n");

  printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
  return g_failed;
}
