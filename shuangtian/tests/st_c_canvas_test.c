/* Canvas 自定义绘制的 C 侧测试。
 *
 * 验证的是"六种语言都能自己画东西"这条路径的每一环：
 *   ① Canvas 能被 XML 建出来
 *   ② 绘制指令能提交、能读回
 *   ③ 非法指令被**跳过并记录诊断**，而不是让整张图空白
 *   ④ 非法 JSON 时保留旧指令（不把已能正常显示的画面清掉）
 *   ⑤ 非 Canvas 元素调 canvas 接口 → 明确错误（不是静默无效）
 *   ⑥ 绘制计数随指令数变化（确定性断言的基础）
 *   ⑦ 截图哈希在改指令后发生变化（真的画出来了）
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

/* 一个最小但完整的波形图：清屏 + 底线 + 折线 + 标题 */
static const char* kWaveCommands(void) {
  static char buffer[8192];
  int written = snprintf(buffer, sizeof buffer,
                         "[{\"op\":\"clear\",\"color\":\"#101418\"},"
                         "{\"op\":\"line\",\"x1\":0,\"y1\":100,\"x2\":200,\"y2\":100,"
                         "\"stroke\":\"#334455\",\"width\":1},"
                         "{\"op\":\"polyline\",\"points\":[");
  for (int i = 0; i <= 20; ++i) {
    const float x = (float)(i * 10);
    const float y = 50.0f + 40.0f * (float)((i % 4) - 2) / 2.0f;
    written += snprintf(buffer + written, sizeof buffer - (size_t)written, "%s[%.1f,%.1f]",
                        i == 0 ? "" : ",", x, y);
  }
  snprintf(buffer + written, sizeof buffer - (size_t)written,
           "],\"stroke\":\"#00d0ff\",\"width\":2},"
           "{\"op\":\"text\",\"x\":4,\"y\":16,\"text\":\"signal\",\"size\":12,"
           "\"color\":\"#c0c8d0\"}]");
  return buffer;
}

int main(void) {
  printf("=== Canvas 自定义绘制 C 侧测试 ===\n");

  char buffer[65536];
  st_app app = st_app_create("canvastest", "0.1.0", "{\"headless\":true}");
  if (app == NULL) {
    printf("FATAL: create failed\n");
    return 1;
  }

  // ⚠ **必须先 start() 再 build_xml()**（2026-12-23 实测踩到）：
  //
  // headless 下的布局要到后端就绪后才跑。若在 start() 之前建树，
  // 首次 tick 之后所有元素的 bounds 都是 0×0——包括内建的 Text/Button，
  // 不是 Canvas 的问题。后果：画了也看不见（裁剪到 0 尺寸区域），
  // 而且症状报在“绘制计数为 0”上，很容易去怀疑绘制实现。
  if (st_app_start(app) != ST_OK) {
    printf("FATAL: start failed: %s\n", st_last_error());
    return 1;
  }

  printf("\n[1] Canvas 能被 XML 建出来");
  st_element root = st_build_xml(
      app,
      "<Column gap=\"8\">"
      "<Text id=\"title\">Canvas demo</Text>"
      "<Canvas id=\"wave\" width=\"200\" height=\"100\" label=\"signal waveform\" />"
      "<Canvas id=\"blank\" width=\"100\" height=\"40\" />"
      "</Column>",
      buffer, sizeof buffer);
  if (root == NULL) {
    printf("FATAL: build failed: %s\n", st_last_error());
    return 1;
  }
  check(root != NULL, "XML 建树成功");
  /* 建树诊断必须干净：标签拼错只让界面少一块，是最难查的一类 */
  check(strstr(buffer, "\"clean\":true") != NULL || strstr(buffer, "\"clean\": true") != NULL,
        "建树诊断干净（无未知标签）");

  st_set_root(app, root);
  st_app_tick(app);

  st_element wave = st_element_find(app, "#wave");
  st_element blank = st_element_find(app, "#blank");
  check(wave != NULL, "找到 #wave");
  check(blank != NULL, "找到 #blank");

  printf("\n[2] 提交绘制指令");
  int rc = st_canvas_set_commands(wave, kWaveCommands());
  check(rc == ST_OK, "set_commands 成功");

  int needed = st_canvas_get_commands(wave, buffer, sizeof buffer);
  check(needed > 0, "get_commands 返回指令");
  check(strstr(buffer, "polyline") != NULL, "读回的指令含 polyline");
  check(strstr(buffer, "signal") != NULL, "读回的指令含文本");

  printf("\n[3] 绘制计数（确定性断言的基础）");
  st_app_tick(app);
  int painted = st_canvas_painted_count(wave);
  check(painted == 4, "本帧画了 4 条指令（clear/line/polyline/text）");
  check(st_canvas_painted_count(blank) == 0, "空 canvas 画 0 条");

  printf("\n[4] 非法指令被跳过并记录诊断");
  rc = st_canvas_set_commands(
      wave,
      "[{\"op\":\"clear\",\"color\":\"#000\"},"
      "{\"op\":\"nosuchop\",\"x\":1},"
      "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":10,\"y2\":10,\"stroke\":\"#fff\"},"
      "{\"op\":\"rect\",\"x\":0,\"y\":0,\"w\":10,\"h\":10}]");
  check(rc == ST_OK, "含非法指令时整体仍成功（部分容忍）");
  const char* diags = NULL;
  char diag_buffer[4096];
  st_canvas_diagnostics(wave, diag_buffer, sizeof diag_buffer);
  diags = diag_buffer;
  check(strstr(diags, "nosuchop") != NULL, "诊断指出未知 op");
  check(strstr(diags, "fill") != NULL || strstr(diags, "stroke") != NULL,
        "诊断指出 rect 缺 fill/stroke");
  st_app_tick(app);
  painted = st_canvas_painted_count(wave);
  // 4 条指令里：clear OK / nosuchop 跳过 / line OK / rect 缺 fill+stroke 跳过
  // ⇒ 实际画 2 条。这个数字本身也是"部分容忍"的证据：
  // 一条笔误没有让整张图空白，也没有把坏指令当合法指令算进去。
  check(painted == 2, "合法指令照画（2 条：clear/line）");

  printf("\n[5] 非法 JSON 保留旧指令");
  const char* before = NULL;
  char before_buffer[4096];
  st_canvas_get_commands(wave, before_buffer, sizeof before_buffer);
  before = before_buffer;
  rc = st_canvas_set_commands(wave, "this is not json");
  check(rc == ST_ERR_JSON, "非法 JSON 返回 ST_ERR_JSON");
  char after_buffer[4096];
  st_canvas_get_commands(wave, after_buffer, sizeof after_buffer);
  check(strcmp(before, after_buffer) == 0, "旧指令被保留（没被清空）");

  printf("\n[6] 非 Canvas 元素调 canvas 接口 → 明确错误");
  st_element title = st_element_find(app, "#title");
  rc = st_canvas_set_commands(title, "[]");
  check(rc == ST_ERR_ARG, "对 Text 调 set_commands 返回 ST_ERR_ARG");
  check(strstr(st_last_error(), "not a Canvas") != NULL, "错误信息说明原因");

  printf("\n[7] 改指令后画面真的变了（截图哈希）");
  st_canvas_set_commands(wave, "[{\"op\":\"clear\",\"color\":\"#000000\"}]");
  st_app_tick(app);
  char hash_a[64];
  st_capture_hash(app, NULL, hash_a, sizeof hash_a);

  st_canvas_set_commands(
      wave, "[{\"op\":\"clear\",\"color\":\"#ffffff\"}]");
  st_app_tick(app);
  char hash_b[64];
  st_capture_hash(app, NULL, hash_b, sizeof hash_b);
  check(strcmp(hash_a, hash_b) != 0, "改指令后截图哈希变化（真的画出来了）");

  printf("\n[8] 空指令是合法的（清空画布）");
  rc = st_canvas_set_commands(wave, "[]");
  check(rc == ST_OK, "空数组被接受");
  st_app_tick(app);
  check(st_canvas_painted_count(wave) == 0, "清空后画 0 条");

  printf("\n[9] 重绘标记");
  check(st_canvas_invalidate(wave) == ST_OK, "invalidate 成功");

  st_app_destroy(app);
  printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
  return g_failed;
}
