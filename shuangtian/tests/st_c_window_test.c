/* 多窗口（st_window_*）C 侧测试。
 *
 * ## 这组测试要守住的约定
 *
 * ① 主窗口恒为 "main" 且在 id 列表首位 —— 宿主的循环以它为主轴
 * ② 子窗口各持独立的界面树 —— 在一个窗口里 find 不到另一个的元素
 * ③ 单次 tick 驱动全部窗口 —— 宿主循环仍是一行 while (running) tick()
 * ④ 主窗口不可销毁（明确报错，不是静默成功）—— 销毁它等于把应用抽掉
 * ⑤ id 重复要拒绝 —— 否则 set_root 会挂到歧义窗口上，症状与原因隔得很远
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
  printf("=== 多窗口 C 侧测试 ===\n");

  char buffer[65536];
  st_app app = st_app_create("multiwindow", "0.1.0", "{\"headless\":true}");
  if (app == NULL) {
    printf("FATAL: create failed\n");
    return 1;
  }
  st_app_start(app);

  st_element root = st_build_xml(
      app, "<Column><Text id=\"main-label\">主窗口</Text></Column>", buffer, sizeof buffer);
  st_set_root(app, root);
  st_app_tick(app);

  /* ── 1. 初始状态 ── */
  printf("\n[1] 初始状态");
  check(st_window_count(app) == 1, "只有主窗口（count == 1）");

  st_window_list(app, buffer, sizeof buffer);
  printf("         窗口列表 = %s\n", buffer);
  check(strstr(buffer, "main") != NULL, "列表含 main");

  st_window_state(app, "main", buffer, sizeof buffer);
  check(strstr(buffer, "\"id\":\"main\"") != NULL, "main 的 state 可读");

  /* ── 2. 创建子窗口 ── */
  printf("\n[2] 创建子窗口");
  char palette_id[64];
  int rc = st_window_create(app, "{\"id\":\"palette\",\"title\":\"调色板\","
                                 "\"width\":320,\"height\":240}",
                            palette_id, sizeof palette_id);
  check(rc == ST_OK, "创建 palette 成功");
  check(strcmp(palette_id, "palette") == 0, "回传的 id 是 palette");
  check(st_window_count(app) == 2, "窗口数变成 2");

  /* 自动命名 */
  char auto_id[64];
  rc = st_window_create(app, "{\"width\":200,\"height\":150}", auto_id, sizeof auto_id);
  check(rc == ST_OK, "不带 id 也能创建");
  check(strncmp(auto_id, "win-", 4) == 0, "自动生成的 id 以 win- 开头");
  printf("         自动命名 = %s\n", auto_id);
  check(st_window_count(app) == 3, "窗口数变成 3");

  /* ── 3. id 校验 ── */
  printf("\n[3] id 校验");
  rc = st_window_create(app, "{\"id\":\"palette\"}", buffer, sizeof buffer);
  check(rc != ST_OK, "重复 id 被拒绝");
  check(st_last_error()[0] != '\0', "拒绝原因可读");

  rc = st_window_create(app, "{\"id\":\"main\"}", buffer, sizeof buffer);
  check(rc != ST_OK, "保留名 main 被拒绝");

  /* ── 4. 各窗口独立的界面树 ── */
  printf("\n[4] 独立的界面树");
  st_element palette_root = st_build_xml(
      app, "<Column><Text id=\"palette-label\">色板</Text></Column>", buffer, sizeof buffer);
  check(palette_root != NULL, "为 palette 建树成功");
  rc = st_window_set_root(app, "palette", palette_root);
  check(rc == ST_OK, "把树挂到 palette 上");

  st_app_tick(app);

  st_element found_palette = NULL;
  rc = st_window_find(app, "palette", "#palette-label", &found_palette);
  check(rc == ST_OK && found_palette != NULL, "在 palette 里找得到 palette-label");

  /* 关键断言：主窗口的树里不该有 palette 的元素 */
  st_element cross = NULL;
  rc = st_window_find(app, "main", "#palette-label", &cross);
  check(rc != ST_OK, "在主窗口里找不到 palette 的元素（树是独立的）");

  st_element main_label = NULL;
  rc = st_window_find(app, "main", "#main-label", &main_label);
  check(rc == ST_OK && main_label != NULL, "主窗口自己的元素仍在");

  /* ── 5. 单次 tick 驱动全部窗口 ── */
  printf("\n[5] 单次 tick 驱动全部窗口");
  /* 在子窗口里放一个 Canvas，验证它被真的驱动了（painted_count 反映本帧绘制） */
  st_element sub_root = st_build_xml(
      app,
      "<Column><Canvas id=\"sub-viz\" width=\"100\" height=\"50\" /></Column>",
      buffer, sizeof buffer);
  (void)st_window_set_root(app, "palette", sub_root);
  st_app_tick(app);

  st_element sub_viz = NULL;
  rc = st_window_find(app, "palette", "#sub-viz", &sub_viz);
  check(rc == ST_OK && sub_viz != NULL, "子窗口里的 Canvas 就位");

  st_canvas_set_commands(sub_viz,
                         "[{\"op\":\"clear\",\"color\":\"#000\"},"
                         "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50,"
                         "\"stroke\":\"#fff\"}]");
  st_app_tick(app);   /* 一次 tick 应同时驱动主窗口与子窗口 */
  const int painted = st_canvas_painted_count(sub_viz);
  check(painted == 2, "子窗口的 Canvas 在同一 tick 里被绘制");

  /* ── 6. 主窗口不可销毁 ── */
  printf("\n[6] 主窗口保护");
  rc = st_window_destroy(app, "main");
  check(rc != ST_OK, "销毁 main 被拒绝");
  check(st_window_count(app) == 3, "拒绝后窗口数不变");

  rc = st_window_destroy(app, "nosuchwindow");
  check(rc == ST_ERR_NOT_FOUND, "销毁不存在的窗口返回 NOT_FOUND");

  /* ── 7. 销毁子窗口 ── */
  printf("\n[7] 销毁子窗口");
  rc = st_window_destroy(app, "palette");
  check(rc == ST_OK, "销毁 palette 成功");
  check(st_window_count(app) == 2, "窗口数回到 2");

  st_window_list(app, buffer, sizeof buffer);
  check(strstr(buffer, "palette") == NULL, "列表里不再有 palette");

  /* 销毁后原 id 可复用（这是「关一个开一个」的正常用法） */
  rc = st_window_create(app, "{\"id\":\"palette\"}", buffer, sizeof buffer);
  check(rc == ST_OK, "销毁后同名 id 可复用");

  /* ── 8. 找不到窗口时明确报错 ── */
  printf("\n[8] 找不到窗口的处理");
  st_element nothing = NULL;
  rc = st_window_find(app, "nosuchwindow", "#x", &nothing);
  check(rc == ST_ERR_NOT_FOUND, "find 报 NOT_FOUND（不是静默返回空）");

  rc = st_window_set_root(app, "nosuchwindow", NULL);
  check(rc == ST_ERR_NOT_FOUND, "set_root 报 NOT_FOUND");

  st_window_state(app, "nosuchwindow", buffer, sizeof buffer);
  printf("         未知窗口的 state = %s\n", buffer);
  check(strstr(buffer, "\"id\":\"nosuchwindow\"") != NULL,
        "state 仍返回结构化信息（便于排障）");

  /* ── 9. 关闭请求查询 ── */
  printf("\n[9] 关闭请求查询");
  const int main_close = st_window_close_requested(app, "main");
  check(main_close == 0, "主窗口未请求关闭");
  check(st_window_close_requested(app, "nosuchwindow") == 0, "未知窗口不算请求关闭");

  st_app_destroy(app);
  printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
  return g_failed;
}
