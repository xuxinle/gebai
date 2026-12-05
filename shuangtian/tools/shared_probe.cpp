/// 最小共享库测试：一个导出函数，用来验证 `kind = "shared"` 真能产出 `.dll`。

extern "C" {
/// 一个简单可导出符号（验证能被 GetProcAddress 找到）。
__declspec(dllexport) int st_probe_add(int a, int b) { return a + b; }

/// 返回一个静态数组的地址（模拟语法表那种「大块只读数据 + 一个取址入口」的形态）。
__declspec(dllexport) const int* st_probe_table(void) {
  static const int kTable[1024] = {1, 2, 3, 4, 5};
  return kTable;
}
}
