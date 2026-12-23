/* WebView 组测试。
 *
 * 这组测试的重点**不是**"浏览器功能好不好用"（那取决于运行环境），
 * 而是**可选能力的正确降级**：
 *
 *   ① 不支持时必须如实上报（supported=0），且给得出人话原因
 *   ② 所有操作在未建 WebView / 不支持时返回 ST_ERR_UNSUPPORTED，
 *      并把原因写进 st_last_error（不是静默无效）
 *   ③ st_webview_state 无论支不支持都返回完整 JSON
 *      （调用方一次就能拿到"能不能用 + 为什么不能用"）
 *
 * 为何要专门测这个：可选能力的失败模式几乎总是"静默降级"——
 * 嵌了浏览器但空白，调用方去怀疑 HTML、怀疑路径、怀疑 CSP，
 * 却想不到是 Runtime 没装。这类故障的排查成本极高。
 */
#include "st/c/st_c.h"

#include <stdio.h>
#include <string.h>

static int g_passed = 0;
static int g_failed = 0;

static void check(int condition, const char* what) {
  if (condition) {
    g_passed++;
    printf("  [ok]   %s\n", what);
  } else {
    g_failed++;
    printf("  [FAIL] %s\n", what);
  }
}

int main(void) {
  printf("=== WebView 组测试（可选能力降级）===\n");

  char buffer[65536];
  st_app app = st_app_create("webview", "0.1.0", "{\"headless\":true}");
  if (app == NULL) {
    printf("FATAL: create failed\n");
    return 1;
  }
  st_app_start(app);

  st_element root = st_build_xml(
      app, "<Column><Text id=\"t\">webview</Text></Column>", buffer, sizeof buffer);
  st_set_root(app, root);
  st_app_tick(app);

  printf("\n[1] 能力探测（如实上报）");
  const int supported = st_webview_supported(app);
  printf("         headless 下 supported = %d\n", supported);
  check(supported == 0, "headless 下如实报告不支持");

  int rc = st_webview_unsupported_reason(app, buffer, sizeof buffer);
  check(rc >= 0, "unsupported_reason 可读");
  check(buffer[0] != '\0', "给出了人话原因");
  printf("         原因 = %s\n", buffer);

  printf("\n[2] 状态查询始终可用");
  st_webview_state(app, buffer, sizeof buffer);
  printf("         state = %s\n", buffer);
  check(strstr(buffer, "\"supported\"") != NULL, "state 含 supported 字段");
  check(strstr(buffer, "\"supported\":false") != NULL ||
            strstr(buffer, "\"supported\": false") != NULL,
        "supported=false 如实反映");
  check(strstr(buffer, "\"reason\"") != NULL, "state 里带 reason（免二次查询）");

  printf("\n[3] 不支持时每个操作都明确报错");
  struct {
    const char* name;
    int code;
  } operations[] = {
      {"create", st_webview_create(app, NULL)},
      {"navigate", st_webview_navigate(app, "https://example.com")},
      {"load_html", st_webview_load_html(app, "<h1>hi</h1>")},
      {"execute_script", st_webview_execute_script(app, "1+1")},
      {"post_message", st_webview_post_message(app, "hi")},
      {"reload", st_webview_reload(app)},
      {"stop", st_webview_stop(app)},
      {"go_back", st_webview_go_back(app)},
      {"go_forward", st_webview_go_forward(app)},
      {"set_zoom", st_webview_set_zoom(app, 150)},
      {"destroy", st_webview_destroy(app)},
  };
  const int count = (int)(sizeof operations / sizeof operations[0]);
  int all_unsupported = 1;
  for (int i = 0; i < count; ++i) {
    if (operations[i].code != ST_ERR_UNSUPPORTED) {
      printf("         %s 返回 %d（期望 %d）\n", operations[i].name, operations[i].code,
             ST_ERR_UNSUPPORTED);
      all_unsupported = 0;
    }
  }
  check(all_unsupported, "全部 11 个操作返回 ST_ERR_UNSUPPORTED");

  /* 错误信息里要有原因，而不是一句干巴巴的 "unsupported" */
  st_webview_create(app, NULL);
  check(strstr(st_last_error(), "webview") != NULL, "错误信息里写明是 webview 能力不足");

  printf("\n[4] 参数校验（在不支持之前先拦住明显错误）");
  /* 注意：不支持的检查排在参数校验之前，所以这里仍报 UNSUPPORTED——
     这是刻意的：能力不具备时，"你的参数对不对"没有意义。 */
  rc = st_webview_navigate(app, NULL);
  check(rc == ST_ERR_UNSUPPORTED, "不支持时优先报能力不足（而非参数错）");

  st_app_destroy(app);
  printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
  return g_failed;
}
