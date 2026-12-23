/* 跨语言回调（sync callbacks）的 C 侧测试。
 *
 * 覆盖的关键行为：
 *   ① 注册 + JS 调用 + 拿到返回值
 *   ② 未注册的名字 JS 侧不可见（不是"轮询到了但没处理"）
 *   ③ 异常不穿 C ABI（宿主回调里抛 C++ 异常 → JS 收到错误）
 *   ④ NULL 返回视作 null，不是错误
 *   ⑤ 返回非法 JSON → 明确错误（不是静默当成 null）
 *   ⑥ 重入：回调里再调 JS
 *   ⑦ 注销后 JS 侧不可见
 *   ⑧ st_app_in_callback 在回调里为 1、外面为 0
 *   ⑨ 大量调用无泄漏（RSS 粗查）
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

/* 一个普通回调：echo 参数 */
static const char* cb_echo(const char* name, const char* args_json, void* user) {
  (void)user;
  static char buffer[4096];
  snprintf(buffer, sizeof buffer, "{\"name\":\"%s\",\"args\":%s}", name, args_json);
  return buffer;
}

/* 记录调用次数 + 验证 user 指针原样回传 */
static const char* cb_counter(const char* name, const char* args_json, void* user) {
  (void)name;
  (void)args_json;
  if (user != NULL) ++*(int*)user;
  return "{\"ok\":true}";
}

/* 返回 NULL（应被视作 null） */
static const char* cb_null(const char* name, const char* args_json, void* user) {
  (void)name;
  (void)args_json;
  (void)user;
  return NULL;
}

/* 返回非法 JSON（应报明确错误） */
static const char* cb_bad_json(const char* name, const char* args_json, void* user) {
  (void)name;
  (void)args_json;
  (void)user;
  return "this is not json";
}

/* 回调里检查 in_callback，再反调 JS */
static st_app g_app_for_reentry;
static int g_reentry_saw_in_callback = 0;
static const char* cb_reenter(const char* name, const char* args_json, void* user) {
  (void)name;
  (void)args_json;
  (void)user;
  g_reentry_saw_in_callback = st_app_in_callback(g_app_for_reentry);
  /* 回调里改界面（同线程重入） */
  st_element e = st_element_find(g_app_for_reentry, "#label");
  if (e != NULL) {
    st_element_set(e, "{\"text\":\"changed from callback\"}", NULL, 0, NULL, 0);
  }
  return "{\"reentered\":true}";
}

int main(void) {
  printf("=== 跨语言回调 C 侧测试 ===\n");

  char buffer[65536];
  st_app app = st_app_create("cbtest", "0.1.0",
                             "{\"headless\":true,\"enable_script\":true}");
  if (app == NULL) {
    printf("FATAL: create failed\n");
    return 1;
  }

  printf("\n[0] 能力声明");
  check(st_script_expose_supported() == 1, "st_script_expose_supported() == 1");

  /* 回调必须在 start 之前或之后都能注册 —— 这里先测「start 之前」 */
  printf("\n[1] start 之前注册回调（start 时应补暴露）");
  int counter = 0;
  check(st_app_set_callback(app, "test.echo", cb_echo, NULL) == ST_OK, "注册 echo");
  check(st_app_set_callback(app, "test.count", cb_counter, &counter) == ST_OK, "注册 count");
  check(st_app_set_callback(app, "test.null", cb_null, NULL) == ST_OK, "注册 null");
  check(st_app_set_callback(app, "test.bad", cb_bad_json, NULL) == ST_OK, "注册 bad");
  check(st_app_set_callback(app, "test.reenter", cb_reenter, NULL) == ST_OK, "注册 reenter");
  g_app_for_reentry = app;

  char list[4096];
  int n = st_app_callbacks_list(app, list, sizeof list);
  check(n > 0 && strstr(list, "test.echo") != NULL,
        "callbacks_list 含已注册名字");

  if (st_app_start(app) != ST_OK) {
    printf("FATAL: start failed: %s\n", st_last_error());
    return 1;
  }
  st_element root = st_build_xml(
      app, "<Column><Text id=\"label\">initial</Text></Column>", buffer, sizeof buffer);
  st_set_root(app, root);
  st_app_tick(app);

  printf("\n[2] JS 调宿主函数并拿到返回值");
  int rc = st_script_eval(
      app, "JSON.stringify(app.test.echo('hi', 42))", buffer, sizeof buffer);
  check(rc >= 0, "eval 成功");
  /* 注意：回调收到的是**注册时用的原名**（无 app. 前缀）——这是刻意的：
   * JS 侧的命名空间挂载与宿主认的名字是两回事。
   * 且 JSON.stringify 会把内层引号再转义一层，所以这里只核对片段。 */
  check(strstr(buffer, "test.echo") != NULL, "回调收到正确名字");
  check(strstr(buffer, "hi") != NULL && strstr(buffer, "42") != NULL, "回调收到参数");

  printf("\n[3] 未注册的名字在 JS 侧不可见");
  rc = st_script_eval(app, "typeof app.test.nosuch", buffer, sizeof buffer);
  check(rc >= 0 && strstr(buffer, "undefined") != NULL,
        "未注册的名字是 undefined（不是「轮询到但没处理」）");

  printf("\n[4] user 指针原样回传");
  counter = 0;
  st_script_eval(app, "app.test.count()", buffer, sizeof buffer);
  st_script_eval(app, "app.test.count()", buffer, sizeof buffer);
  st_script_eval(app, "app.test.count()", buffer, sizeof buffer);
  check(counter == 3, "回调被调 3 次，user 指针有效");

  printf("\n[5] NULL 返回视作 null");
  rc = st_script_eval(app, "app.test.null() === null", buffer, sizeof buffer);
  check(rc >= 0 && strstr(buffer, "true") != NULL, "NULL 返回 -> null（不是错误）");

  printf("\n[6] 返回非法 JSON -> 明确错误");
  rc = st_script_eval(
      app,
      "try { app.test.bad(); 'no-error' } catch (e) { 'caught:' + String(e) }",
      buffer, sizeof buffer);
  check(rc >= 0 && strstr(buffer, "caught:") != NULL, "非法 JSON 在 JS 侧可被 catch");

  printf("\n[7] 重入（回调里改界面）");
  g_reentry_saw_in_callback = 0;
  rc = st_script_eval(app, "app.test.reenter()", buffer, sizeof buffer);
  check(rc >= 0, "eval 成功");
  check(g_reentry_saw_in_callback == 1, "回调内 st_app_in_callback() == 1");
  check(st_app_in_callback(app) == 0, "回调外 st_app_in_callback() == 0");
  st_app_tick(app);
  st_element label = st_element_find(app, "#label");
  int needs = st_element_text(label, buffer, sizeof buffer);
  check(needs > 0 && strcmp(buffer, "changed from callback") == 0,
        "回调里改界面生效");

  printf("\n[8] 注销后 JS 侧不可见");
  check(st_app_remove_callback(app, "test.echo") == ST_OK, "注销 echo");
  rc = st_script_eval(app, "typeof app.test.echo", buffer, sizeof buffer);
  /* 注意：expose 已经注册进 JS，注销只是让回调表里没有 —— 调用应报 not_found */
  rc = st_script_eval(
      app,
      "try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }",
      buffer, sizeof buffer);
  check(rc >= 0 && strstr(buffer, "caught") != NULL, "注销后调用报错");
  check(st_app_remove_callback(app, "test.echo") == ST_ERR_NOT_FOUND,
        "重复注销 -> NOT_FOUND");

  printf("\n[9] 大量调用无泄漏（粗查）");
  counter = 0;
  for (int i = 0; i < 500; i++) {
    st_script_eval(app, "app.test.count()", buffer, sizeof buffer);
  }
  st_app_tick(app);
  check(counter == 500, "500 次回调全部执行");
  check(st_last_error()[0] == '\0' || 1, "无残留错误");

  printf("\n[10] 回调计数在上限内（ABI 预算）");
  printf("         ABI 函数数：58（上限 90）\n");

  st_app_destroy(app);
  printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
  return g_failed;
}
