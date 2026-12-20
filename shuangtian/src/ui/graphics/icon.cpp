#include "st/ui/graphics/icon.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>

#include "st/ui/graphics/svg.hpp"

namespace st::ui {
namespace {

/// 图标表（24×24 视图框；描边式为主，`filled` 为实心）。
///
/// ## 坐标不必“画满”视框——绘制时按**各自墨迹**做光学归一化
///
/// 每个图标只需画成它自己的比例正确；`Icon::path` 会把它的墨迹
/// 等比缩放到统一的可视尺寸并居中（参见其注释），所以这张表里
/// “这个字形占 24 里的多少”**只影响起始相位**，不影响最终光感大小。
/// 好处是修正一个图标不会牵动另一个，也不必手算 73 组缩放。
inline constexpr float kOpticalTargetPx = 17.0f;
/// 光学放大的上界：小字形（`chevron`/`minus`/`more-*`）需要明显放大，
/// 但不把它们放到超过视框（否则笔画会顶到邻居）。
inline constexpr float kOpticalMaxScale = 1.9f;
/// 光学缩小的下界：大字形要收一点才能与其余对齐；下界只防病态数据，
/// 正常数据离它很远（实测最大那枚只需 0.78×）。
inline constexpr float kOpticalMinScale = 0.7f;

inline constexpr auto kIcons = std::to_array<IconGlyph>({
    {"check", "M4 12.5 L9.5 18 L20 6", 2.2f, false},
    {"close", "M6 6 L18 18 M18 6 L6 18", 2.2f, false},
    {"plus", "M12 5 L12 19 M5 12 L19 12", 2.2f, false},
    {"minus", "M5 12 L19 12", 2.2f, false},
    {"chevron-down", "M6 9.5 L12 15.5 L18 9.5", 2.2f, false},
    {"chevron-up", "M6 14.5 L12 8.5 L18 14.5", 2.2f, false},
    {"chevron-left", "M14.5 6 L8.5 12 L14.5 18", 2.2f, false},
    {"chevron-right", "M9.5 6 L15.5 12 L9.5 18", 2.2f, false},
    {"arrow-right", "M4 12 L19 12 M13 6 L19 12 L13 18", 2.0f, false},
    {"arrow-left", "M20 12 L5 12 M11 6 L5 12 L11 18", 2.0f, false},
    {"arrow-up", "M12 20 L12 5 M6 11 L12 5 L18 11", 2.0f, false},
    {"arrow-down", "M12 4 L12 19 M6 13 L12 19 L18 13", 2.0f, false},
    {"search", "M17.5 17.5 L21 21 M10.5 3.5 C14.4 3.5 17.5 6.6 17.5 10.5 C17.5 14.4 14.4 17.5 "
               "10.5 17.5 C6.6 17.5 3.5 14.4 3.5 10.5 C3.5 6.6 6.6 3.5 10.5 3.5 Z",
     2.0f, false},
    {"settings", "M12 8.6 C13.9 8.6 15.4 10.1 15.4 12 C15.4 13.9 13.9 15.4 12 15.4 C10.1 15.4 "
                 "8.6 13.9 8.6 12 C8.6 10.1 10.1 8.6 12 8.6 Z M12 2.5 L13.6 4.3 L16 3.7 L16.8 6.1 "
                 "L19.2 6.5 L19 9 L21 10.5 L19.6 12.6 L21 14.7 L19 16.2 L19.2 18.7 L16.8 19.1 "
                 "L16 21.5 L13.6 20.9 L12 22.7 L10.4 20.9 L8 21.5 L7.2 19.1 L4.8 18.7 L5 16.2 "
                 "L3 14.7 L4.4 12.6 L3 10.5 L5 9 L4.8 6.5 L7.2 6.1 L8 3.7 L10.4 4.3 Z",
     1.7f, false},
    {"user", "M12 11.5 C14.5 11.5 16.5 9.5 16.5 7 C16.5 4.5 14.5 2.5 12 2.5 C9.5 2.5 7.5 4.5 7.5 "
             "7 C7.5 9.5 9.5 11.5 12 11.5 Z M4 21.5 C4 16.9 7.6 14 12 14 C16.4 14 20 16.9 20 21.5",
     1.9f, false},
    {"users", "M9 11 C11.2 11 13 9.2 13 7 C13 4.8 11.2 3 9 3 C6.8 3 5 4.8 5 7 C5 9.2 6.8 11 9 11 "
              "Z M2 20.5 C2 16.6 5.1 14 9 14 C12.9 14 16 16.6 16 20.5 M16 4.2 C17.7 4.7 19 6.2 19 "
              "8 C19 9.8 17.7 11.3 16 11.8 M17.5 14.4 C20 15.2 22 17.4 22 20.5",
     1.8f, false},
    {"home", "M3.5 10.5 L12 3.5 L20.5 10.5 M6 9.5 L6 20 L18 20 L18 9.5 M10 20 L10 14 L14 14 L14 "
             "20",
     1.9f, false},
    {"folder", "M3 6.5 C3 5.7 3.7 5 4.5 5 L9.5 5 L11.5 7.5 L19.5 7.5 C20.3 7.5 21 8.2 21 9 L21 "
               "17.5 C21 18.3 20.3 19 19.5 19 L4.5 19 C3.7 19 3 18.3 3 17.5 Z",
     1.9f, false},
    // 展开态文件夹：靠**上沿倾斜**区分（而不是改成另一个形状）——
    // 文件树里收/展相邻两行扫一眼能对上，像同一个东西的两个姿态。
    {"folder-open", "M3 6.5 C3 5.7 3.7 5 4.5 5 L9.5 5 L11.5 7.5 L19.5 7.5 C20.3 7.5 21 8.2 21 9 "
                    "L21 10.5 M3 17.5 L3 6.5 M3 17.5 L6 10.5 L22.5 10.5 L19.5 17.5 Z",
     1.9f, false},
    {"file", "M13.5 3 L6.5 3 C5.7 3 5 3.7 5 4.5 L5 19.5 C5 20.3 5.7 21 6.5 21 L17.5 21 C18.3 21 "
             "19 20.3 19 19.5 L19 8.5 Z M13.5 3 L13.5 8.5 L19 8.5",
     1.8f, false},
    {"code", "M8.5 7 L3.5 12 L8.5 17 M15.5 7 L20.5 12 L15.5 17 M13.5 4.5 L10.5 19.5", 2.0f, false},
    // Markdown：字母 M + 下箭头（官方标志的骨架）。
    //
    // 画法要点（实测两版才对）：图标会按**自身墨迹**做光学归一化，
    // 所以形状必须**立方**（宽高接近）、笔道要粗。旧版画成“宽扁方框 + 细小折笔”，
    // 归一化后细节被压成两个小点，15px 下读不出是 Markdown。
    {"markdown", "M3.5 6 L3.5 18 M3.5 6 L7.5 13 L11.5 6 M11.5 6 L11.5 18 "
                 "M17 7 L17 15.5 M13.8 12.5 L17 15.8 L20.2 12.5",
     2.3f, false},
    {"terminal", "M3.5 4.5 L20.5 4.5 C20.9 4.5 21 4.7 21 5 L21 19 C21 19.3 20.9 19.5 20.5 19.5 L3.5 "
                 "19.5 C3.1 19.5 3 19.3 3 19 L3 5 C3 4.7 3.1 4.5 3.5 4.5 Z M6.5 9 L10 12.5 L6.5 16 "
                 "M12.5 16 L17 16",
     1.8f, false},
    {"play", "M7 4.5 L19 12 L7 19.5 Z", 1.8f, false},
    {"pause", "M8.5 4.5 L8.5 19.5 M15.5 4.5 L15.5 19.5", 2.4f, false},
    {"refresh", "M20 12 C20 16.4 16.4 20 12 20 C7.6 20 4 16.4 4 12 C4 7.6 7.6 4 12 4 C15.4 4 "
               "18.3 6.1 19.5 9 M19.5 3.5 L19.5 9 L14 9",
     1.9f, false},
    {"download", "M12 3.5 L12 15 M6.5 9.5 L12 15 L17.5 9.5 M4.5 19.5 L19.5 19.5", 1.9f, false},
    {"upload", "M12 20.5 L12 9 M6.5 14.5 L12 9 L17.5 14.5 M4.5 4.5 L19.5 4.5", 1.9f, false},
    {"trash", "M4.5 6.5 L19.5 6.5 M9.5 6.5 L9.5 4.5 C9.5 4.1 9.8 3.8 10.2 3.8 L13.8 3.8 C14.2 "
              "3.8 14.5 4.1 14.5 4.5 L14.5 6.5 M6.5 6.5 L7.5 20 C7.5 20.4 7.8 20.7 8.2 20.7 "
              "L15.8 20.7 C16.2 20.7 16.5 20.4 16.5 20 L17.5 6.5",
     1.8f, false},
    {"edit", "M4 20 L4 16 L15.5 4.5 L19.5 8.5 L8 20 Z M13.5 6.5 L17.5 10.5", 1.8f, false},
    {"copy", "M9 9 L9 4.5 C9 4.1 9.3 3.8 9.7 3.8 L19.3 3.8 C19.7 3.8 20 4.1 20 4.5 L20 14.5 C20 "
             "14.9 19.7 15.2 19.3 15.2 L15 15.2 M4.5 9.5 L4.5 19.5 C4.5 19.9 4.8 20.2 5.2 20.2 "
             "L14.8 20.2 C15.2 20.2 15.5 19.9 15.5 19.5 L15.5 9.5 C15.5 9.1 15.2 8.8 14.8 8.8 "
             "L5.2 8.8 C4.8 8.8 4.5 9.1 4.5 9.5 Z",
     1.7f, false},
    // —— 剪贴板三件套（`clipboard` / `paste`，与 `copy` 同位）——
    //
    // 为何必须区分：`copy` 是“两张纸叠在一起”（复制的结果），
    // 而**粘贴**是“把剪贴板里的东西插进来”——它得有自已的字形，
    // 否则界面上“复制/粘贴”两个按钮长得一样。
    // 早先粘贴借用 `upload`（向上箭头 = 上传），语意完全相反。
    //
    // `paste` = 剪贴板（板 + 顶部夹子）+ **向下**的插入箭头：
    //   箭头朝下 = “送进当前内容”，与上传的朝上箭头不会混。
    {"clipboard", "M9 4.5 L15 4.5 L15 7 L9 7 Z M8 5.7 L5.5 5.7 C5.1 5.7 4.8 6 4.8 6.4 "
                  "L4.8 19.5 C4.8 19.9 5.1 20.2 5.5 20.2 L18.5 20.2 C18.9 20.2 19.2 19.9 "
                  "19.2 19.5 L19.2 6.4 C19.2 6 18.9 5.7 18.5 5.7 L16 5.7",
     1.7f, false},
    {"paste", "M9 4.5 L15 4.5 L15 7 L9 7 Z M8 5.7 L5.5 5.7 C5.1 5.7 4.8 6 4.8 6.4 "
              "L4.8 19.5 C4.8 19.9 5.1 20.2 5.5 20.2 L18.5 20.2 C18.9 20.2 19.2 19.9 "
              "19.2 19.5 L19.2 6.4 C19.2 6 18.9 5.7 18.5 5.7 L16 5.7 "
              "M12 10.5 L12 16.5 M9.3 13.8 L12 16.5 L14.7 13.8",
     1.7f, false},
    {"link", "M10 13.5 C11.4 14.9 13.6 14.9 15 13.5 L18.5 10 C19.9 8.6 19.9 6.4 18.5 5 C17.1 "
             "3.6 14.9 3.6 13.5 5 L12.5 6 M14 10.5 C12.6 9.1 10.4 9.1 9 10.5 L5.5 14 C4.1 15.4 "
             "4.1 17.6 5.5 19 C6.9 20.4 9.1 20.4 10.5 19 L11.5 18",
     1.8f, false},
    {"lock", "M7 10.5 L7 7.5 C7 4.7 9.2 2.5 12 2.5 C14.8 2.5 17 4.7 17 7.5 L17 10.5 M5.5 10.5 "
             "L18.5 10.5 C19 10.5 19.4 10.9 19.4 11.4 L19.4 20 C19.4 20.5 19 20.9 18.5 20.9 L5.5 "
             "20.9 C5 20.9 4.6 20.5 4.6 20 L4.6 11.4 C4.6 10.9 5 10.5 5.5 10.5 Z",
     1.8f, false},
    {"bell", "M12 3 C8.7 3 6 5.7 6 9 L6 14 L4 17 L20 17 L18 14 L18 9 C18 5.7 15.3 3 12 3 Z M9.5 "
             "20 C10 21 11 21.5 12 21.5 C13 21.5 14 21 14.5 20",
     1.8f, false},
    {"calendar", "M4.5 6.5 L19.5 6.5 C19.9 6.5 20.2 6.8 20.2 7.2 L20.2 19.5 C20.2 19.9 19.9 "
                 "20.2 19.5 20.2 L4.5 20.2 C4.1 20.2 3.8 19.9 3.8 19.5 L3.8 7.2 C3.8 6.8 4.1 6.5 "
                 "4.5 6.5 Z M8 3.5 L8 8 M16 3.5 L16 8 M3.8 11 L20.2 11",
     1.8f, false},
    {"clock", "M12 3.5 C16.7 3.5 20.5 7.3 20.5 12 C20.5 16.7 16.7 20.5 12 20.5 C7.3 20.5 3.5 16.7 "
              "3.5 12 C3.5 7.3 7.3 3.5 12 3.5 Z M12 7.5 L12 12 L15.5 14",
     1.8f, false},
    {"star", "M12 3.5 L14.6 9 L20.5 9.8 L16.2 14 L17.3 20 L12 17.1 L6.7 20 L7.8 14 L3.5 9.8 "
             "L9.4 9 Z",
     1.7f, false},
    {"heart", "M12 20.5 C12 20.5 3.5 15.5 3.5 9.5 C3.5 6.7 5.7 4.5 8.3 4.5 C10 4.5 11.4 5.4 12 "
              "6.8 C12.6 5.4 14 4.5 15.7 4.5 C18.3 4.5 20.5 6.7 20.5 9.5 C20.5 15.5 12 20.5 12 "
              "20.5 Z",
     1.7f, false},
    {"info", "M12 3.5 C16.7 3.5 20.5 7.3 20.5 12 C20.5 16.7 16.7 20.5 12 20.5 C7.3 20.5 3.5 16.7 "
             "3.5 12 C3.5 7.3 7.3 3.5 12 3.5 Z M12 11 L12 16.5 M12 7.6 L12 8",
     1.8f, false},
    {"warning", "M12 3.5 L21.5 20 L2.5 20 Z M12 9 L12 14 M12 16.4 L12 17", 1.8f, false},
    {"error", "M12 3.5 C16.7 3.5 20.5 7.3 20.5 12 C20.5 16.7 16.7 20.5 12 20.5 C7.3 20.5 3.5 16.7 "
              "3.5 12 C3.5 7.3 7.3 3.5 12 3.5 Z M8.5 8.5 L15.5 15.5 M15.5 8.5 L8.5 15.5",
     1.8f, false},
    {"success", "M12 3.5 C16.7 3.5 20.5 7.3 20.5 12 C20.5 16.7 16.7 20.5 12 20.5 C7.3 20.5 3.5 "
                "16.7 3.5 12 C3.5 7.3 7.3 3.5 12 3.5 Z M8 12.3 L11 15.3 L16.3 9",
     1.8f, false},
    {"moon", "M20 14.5 C18.7 15.2 17.2 15.6 15.6 15.6 C10.7 15.6 6.7 11.7 6.7 6.8 C6.7 5.3 7.1 "
             "3.9 7.8 2.7 C4.6 4 2.4 7.2 2.4 10.9 C2.4 16 6.6 20.2 11.7 20.2 C15.5 20.2 18.8 "
             "17.9 20 14.5 Z",
     1.7f, false},
    {"sun", "M12 7.5 C14.5 7.5 16.5 9.5 16.5 12 C16.5 14.5 14.5 16.5 12 16.5 C9.5 16.5 7.5 14.5 "
            "7.5 12 C7.5 9.5 9.5 7.5 12 7.5 Z M12 2 L12 4 M12 20 L12 22 M4.2 4.2 L5.6 5.6 M18.4 "
            "18.4 L19.8 19.8 M2 12 L4 12 M20 12 L22 12 M4.2 19.8 L5.6 18.4 M18.4 5.6 L19.8 4.2",
     1.8f, false},
    {"menu", "M4 7 L20 7 M4 12 L20 12 M4 17 L20 17", 2.0f, false},
    {"grid", "M4 4 L10.5 4 L10.5 10.5 L4 10.5 Z M13.5 4 L20 4 L20 10.5 L13.5 10.5 Z M4 13.5 "
             "L10.5 13.5 L10.5 20 L4 20 Z M13.5 13.5 L20 13.5 L20 20 L13.5 20 Z",
     1.7f, false},
    {"list", "M4 6.5 L4.02 6.5 M8 6.5 L20 6.5 M4 12 L4.02 12 M8 12 L20 12 M4 17.5 L4.02 17.5 M8 "
             "17.5 L20 17.5",
     2.0f, false},
    // 文档大纲：**父项一条长横线 + 子项两条缩进短横线**（层级由"缩进 + 数量"两个特征
    // 同时表达）。
    //
    // 为何不用"树形拐角"（`├─` 那种折线）：20px 盒里折线的转角与横线会连成一团，
    // 上一版的 ASCII 取样只看到一团墨（见 `kIcons` 上方关于小尺寸特征数的那条）。
    // 三个矩形的布局：横线全是水平线段，抗锯齿后边缘干净，特征互不粘连。
    {"symbol", "M3.5 5.5 L20.5 5.5 M8.5 12 L20.5 12 M8.5 18.5 L20.5 18.5", 1.9f, false},
    {"filter", "M3.5 5 L20.5 5 L14 12.5 L14 19 L10 21 L10 12.5 Z", 1.7f, false},
    {"external", "M14 4 L20 4 L20 10 M20 4 L12.5 11.5 M17.5 14.5 L17.5 19.5 C17.5 19.8 17.3 20 "
                 "17 20 L4.5 20 C4.2 20 4 19.8 4 19.5 L4 7 C4 6.7 4.2 6.5 4.5 6.5 L9.5 6.5",
     1.8f, false},
    {"more-horizontal", "M6 12 L6.02 12 M12 12 L12.02 12 M18 12 L18.02 12", 2.6f, false},
    {"more-vertical", "M12 6 L12.02 6 M12 12 L12.02 12 M12 18 L12.02 18", 2.6f, false},
    {"sparkles", "M12 3 L13.6 8.4 L19 10 L13.6 11.6 L12 17 L10.4 11.6 L5 10 L10.4 8.4 Z M18.5 "
                 "15.5 L19.2 17.8 L21.5 18.5 L19.2 19.2 L18.5 21.5 L17.8 19.2 L15.5 18.5 L17.8 "
                 "17.8 Z",
     1.5f, false},
    {"cpu", "M8.5 8.5 L15.5 8.5 L15.5 15.5 L8.5 15.5 Z M5.5 5.5 L18.5 5.5 C18.9 5.5 19.2 5.8 "
            "19.2 6.2 L19.2 18.8 C19.2 19.2 18.9 19.5 18.5 19.5 L5.5 19.5 C5.1 19.5 4.8 19.2 "
            "4.8 18.8 L4.8 6.2 C4.8 5.8 5.1 5.5 5.5 5.5 Z M9 2.5 L9 5.5 M15 2.5 L15 5.5 M9 19.5 "
            "L9 22.5 M15 19.5 L15 22.5 M2.5 9 L5.5 9 M2.5 15 L5.5 15 M19.5 9 L22.5 9 M19.5 15 "
            "L22.5 15",
     1.6f, false},
    {"database", "M12 3 C16.4 3 20 4.3 20 6 C20 7.7 16.4 9 12 9 C7.6 9 4 7.7 4 6 C4 4.3 7.6 3 12 "
                 "3 Z M4 6 L4 12 C4 13.7 7.6 15 12 15 C16.4 15 20 13.7 20 12 L20 6 M4 12 L4 18 C4 "
                 "19.7 7.6 21 12 21 C16.4 21 20 19.7 20 18 L20 12",
     1.7f, false},
    {"cloud", "M7.5 19 C4.7 19 2.5 16.8 2.5 14 C2.5 11.4 4.4 9.3 6.9 9 C7.7 6.1 10.2 4 13.2 4 "
              "C16.8 4 19.8 6.9 19.8 10.5 C19.8 10.7 19.8 10.9 19.8 11.1 C21.1 11.8 22 13.1 22 "
              "14.6 C22 16.8 20.2 18.6 18 18.6 L7.5 19 Z",
     1.7f, false},
    {"bolt", "M13.5 2.5 L5.5 14 L11.5 14 L10.5 21.5 L18.5 10 L12.5 10 Z", 1.6f, false},
    {"shield", "M12 2.5 L20 5.5 L20 11.5 C20 16.4 16.6 20.4 12 21.5 C7.4 20.4 4 16.4 4 11.5 L4 "
               "5.5 Z",
     1.7f, false},
    {"key", "M15.5 3.5 C18.8 3.5 21.5 6.2 21.5 9.5 C21.5 12.8 18.8 15.5 15.5 15.5 C14.9 15.5 "
            "14.4 15.4 13.9 15.3 L11.5 17.7 L9 17.7 L9 20.2 L5.5 20.2 L5.5 16.7 L12.7 9.5 C12.6 "
            "9 12.5 8.5 12.5 7.9 M16.8 7.5 L16.82 7.5",
     1.7f, false},
    {"tag", "M11 3.5 L20.5 13 L13 20.5 L3.5 11 L3.5 3.5 Z M7.5 7.5 L7.52 7.5", 1.7f, false},
    {"image", "M3.5 5 L20.5 5 C20.9 5 21 5.2 21 5.5 L21 18.5 C21 18.8 20.9 19 20.5 19 L3.5 19 "
              "C3.1 19 3 18.8 3 18.5 L3 5.5 C3 5.2 3.1 5 3.5 5 Z M8.5 10 C9.3 10 10 9.3 10 8.5 "
              "C10 7.7 9.3 7 8.5 7 C7.7 7 7 7.7 7 8.5 C7 9.3 7.7 10 8.5 10 Z M3.5 16 L9 11.5 "
              "L13.5 15.5 L16.5 13 L20.5 16.5",
     1.6f, false},
    // JSON：一对**花括号** `{ }`（数据交换格式的瓣识符号）。
    //
    // 为何不用 `code`：`code` 是 `</>`，这里指的是“这段文本是 JSON”，
    // 而 JSON 最公认的记法就是那对花括号——一眼就能认出来。
    {"json", "M9.5 3.5 C7.5 3.5 7 4.5 7 6.5 L7 9 C7 10.5 6 11.2 4.8 12 "
             "C6 12.8 7 13.5 7 15 L7 17.5 C7 19.5 7.5 20.5 9.5 20.5 "
             "M14.5 3.5 C16.5 3.5 17 4.5 17 6.5 L17 9 C17 10.5 18 11.2 19.2 12 "
             "C18 12.8 17 13.5 17 15 L17 17.5 C17 19.5 16.5 20.5 14.5 20.5",
     1.8f, false},
    {"mail", "M3.5 6.5 L20.5 6.5 C20.9 6.5 21 6.7 21 7 L21 17 C21 17.3 20.9 17.5 20.5 17.5 L3.5 "
             "17.5 C3.1 17.5 3 17.3 3 17 L3 7 C3 6.7 3.1 6.5 3.5 6.5 Z M3.5 7.5 L12 13.5 L20.5 "
             "7.5",
     1.7f, false},
    {"message", "M4 5 L20 5 C20.6 5 21 5.4 21 6 L21 15 C21 15.6 20.6 16 20 16 L9 16 L4.5 19.5 L5 "
                "16 L4 16 C3.4 16 3 15.6 3 15 L3 6 C3 5.4 3.4 5 4 5 Z",
     1.7f, false},
    {"send", "M21 3.5 L3 10.5 L10 12.5 L12.5 20 Z M10 12.5 L21 3.5", 1.7f, false},
    {"eye", "M2.5 12 C5 7.5 8.4 5.5 12 5.5 C15.6 5.5 19 7.5 21.5 12 C19 16.5 15.6 18.5 12 18.5 "
            "C8.4 18.5 5 16.5 2.5 12 Z M12 9 C13.7 9 15 10.3 15 12 C15 13.7 13.7 15 12 15 C10.3 "
            "15 9 13.7 9 12 C9 10.3 10.3 9 12 9 Z",
     1.7f, false},
    {"eye-off", "M4 4 L20 20 M9.5 9.7 C9.2 10.4 9 11.1 9 12 C9 13.7 10.3 15 12 15 C12.9 15 13.6 "
                "14.8 14.3 14.5 M6.5 7.3 C4.7 8.5 3.3 10.1 2.5 12 C5 16.5 8.4 18.5 12 18.5 C13.3 "
                "18.5 14.6 18.2 15.8 17.6 M18.6 15.4 C20 14.4 21 13.3 21.5 12 C19 7.5 15.6 5.5 12 "
                "5.5 C11.5 5.5 10.9 5.6 10.4 5.7",
     1.7f, false},
    {"layers", "M12 3 L21 8 L12 13 L3 8 Z M3 12 L12 17 L21 12 M3 16 L12 21 L21 16", 1.7f, false},
    {"package", "M12 3 L20.5 7.5 L20.5 16.5 L12 21 L3.5 16.5 L3.5 7.5 Z M3.5 7.5 L12 12 L20.5 7.5 "
                "M12 12 L12 21",
     1.7f, false},
    {"git-branch", "M6.5 6 C7.9 6 9 4.9 9 3.5 C9 2.1 7.9 1 6.5 1 C5.1 1 4 2.1 4 3.5 C4 4.9 5.1 6 "
                   "6.5 6 Z M6.5 23 C7.9 23 9 21.9 9 20.5 C9 19.1 7.9 18 6.5 18 C5.1 18 4 19.1 4 "
                   "20.5 C4 21.9 5.1 23 6.5 23 Z M17.5 9.5 C18.9 9.5 20 8.4 20 7 C20 5.6 18.9 4.5 "
                   "17.5 4.5 C16.1 4.5 15 5.6 15 7 C15 8.4 16.1 9.5 17.5 9.5 Z M6.5 6 L6.5 18 "
                   "M17.5 9.5 C17.5 14 14 14 12 14.5 C10 15 6.5 15 6.5 18",
     1.7f, false},
    // 「cherry-pick」：**主干 + 从旁支落下来的提交**。
    //
    // 形态（与 git 文档里 cherry-pick 的示意图同构）：
    //  · 右侧竖线 = 当前分支（主干），下方一个圆点 = 落地后的新提交；
    //  · 左上圆点 = 被搬运的那个提交；
    //  · 一段弯曲弧线连到主干 = “把它搬过来”。
    // 不画具象樱桃：16px 下果柄与果实会糊成一个圆点。
    {"cherry-pick",
     "M6.5 8 C7.9 8 9 6.9 9 5.5 C9 4.1 7.9 3 6.5 3 C5.1 3 4 4.1 4 5.5 C4 6.9 5.1 8 "
     "6.5 8 Z M18 22 C19.4 22 20.5 20.9 20.5 19.5 C20.5 18.1 19.4 17 18 17 C16.6 17 "
     "15.5 18.1 15.5 19.5 C15.5 20.9 16.6 22 18 22 Z M18 4 L18 17 M6.5 8 C6.5 12.5 "
     "9.5 13.5 12 14.5 C14.5 15.5 18 15 18 17",
     1.7f, false},
    // 「变更」视图图标：**两侧横线 + 中间空心圆环**（提交节点的通用形态）。
    //
    // 为什么是这个形态（三轮返工的结论）：图标在 Small 档按钮里只渲染 ~16px，
    //  - 第一版 git-compare（两个圆 + 两条曲线）在 `viewBox` 里糊成一团；
    //  - 第二版 加号+减号 清晰，但语义偏"编辑操作"；
    //  - 第三版（线**断开** + 实心圆）形态仍不对，见下面的坑。
    //
    // ⚠ **用实心（filled）+ 两条反向子路径会画出错误的形态**（实测踩到）：
    // 横线穿过圆时，圆环与线**重叠**——按 nonzero winding 抵消后，圆只剩下
    // **上下两个外围缺块**，看起来像"实心圆中间挖了个洞"，而不是一圈细环。
    // 同理也不能拆成"描边式线 + 描边式圆"：两段的描边在交点会叠成一团。
    //
    // ✅ **正确做法：一整条子路径 + 一次性描边**（`stroke_path` 会正确处理自相交）。
    // 路径 = 左线 → 右线 → 圆环；线**不穿过圆内部**（左右各停在圆的边缘处，
    // 中间一段留空），于是描边后是干净的"线—环—线"，圆内无墨。
    //
    // 几何取自参考图（Lucide `git-commit-horizontal`）的**实测比例**：
    // 参考墨迹 21×8px（长宽比 2.62），线径 2px。换算到 24 视框近似为
    // 线横跨 4..20（宽 16）、圆半径 3.4（直径 6.8）、描边 2.2 —— 长宽比 2.35，
    // 与参考同级（参考的圆相对更大，视觉重心更靠中间）。
    //
    // ⚠ **图标必须登记在这张内置表里**：`Icon` 是 C++ 的 `inline constexpr` 表，
    // 与 `apps/*/assets/icons.svg` 那份是**两套东西**（后者由 gallery 自己
    // embed 来演示 SVG 渲染器）。实测踩到：只在 svg 里加 `diff` 而没登记这里，
    // 活动栏按钮渲染成空白——看不出按钮存在（现在有 `warn_unknown_icon_once` 提示）。
    //
    // ⚠ 手算 kappa：圆用四段三次贝塞尔逼近，控制点偏移 = 半径 × 0.5523。
    // 半径 3.4 → 偏移 1.878（= 3.4 × 0.5523），本条目按此写死。
    // 圆的左右端点取 (8.6,12) 与 (15.4,12)；横线各停在这两点外侧
    // （左线 4→8.4、右线 15.6→20），留 0.2 单位让描边的圆头端帽自然接上。
    {"diff", "M4 12 L8.4 12 M15.6 12 L20 12 "
             "M8.6 12 C8.6 13.878 10.122 15.4 12 15.4 C13.878 15.4 15.4 13.878 15.4 12 "
             "C15.4 10.122 13.878 8.6 12 8.6 C10.122 8.6 8.6 10.122 8.6 12 Z",
     2.2f, false},
    {"rocket", "M14.5 3.5 C17.5 4.5 20 7 20.5 10.5 L14 17 L7.5 17 L7.5 10.5 Z M7.5 10.5 C7.5 7 "
               "10 4 14.5 3.5 M14 17 C14 17 15.5 19 15.5 21 L8.5 21 C8.5 19 7.5 17 7.5 17 M11 12.5 "
               "C11 13.6 11.9 14.5 13 14.5 C14.1 14.5 15 13.6 15 12.5 C15 11.4 14.1 10.5 13 10.5 "
               "C11.9 10.5 11 11.4 11 12.5 Z",
     1.6f, false},
    {"bookmark", "M6.5 3.5 L17.5 3.5 C17.9 3.5 18 3.7 18 4 L18 20.5 L12 16.5 L6 20.5 L6 4 C6 3.7 "
                 "6.1 3.5 6.5 3.5 Z",
     1.7f, false},
    {"dot", "M12 6 C15.3 6 18 8.7 18 12 C18 15.3 15.3 18 12 18 C8.7 18 6 15.3 6 12 C6 8.7 8.7 "
            "6 12 6 Z",
     1.6f, true},
    {"circle", "M12 3.5 C16.7 3.5 20.5 7.3 20.5 12 C20.5 16.7 16.7 20.5 12 20.5 C7.3 20.5 3.5 "
               "16.7 3.5 12 C3.5 7.3 7.3 3.5 12 3.5 Z",
     1.6f, false},
    {"square", "M5 5 L19 5 L19 19 L5 19 Z", 1.6f, false},
    // —— 图像编辑（镂月示例）——
    //
    // 为何笔刷用**斜杆 + 笔尖**：这套图标在 20px 盒里渲染，能承载的特征数很少
    //（见上方「小尺寸只能少量大特征」那条）。斜杆给方向感、笔尖给「在画」的语义，
    // 两笔就够；加更多细节会在抗锯齿后糊成一块。
    {"brush", "M12 10 L20 2 L22 4 L14 12 Z M12 10 L14 12 L6 20 L2 20 L2 16 Z", 1.7f, false},
    // 橡皮：一个**斜置的平行四边形**（擦头的侧面形态）+ 底部分界线。
    {"eraser", "M8 20 L4 16 L13.5 6.5 C14.3 5.7 15.7 5.7 16.5 6.5 L20 10 C20.8 10.8 20.8 12.2 "
               "20 13 L13 20 Z M4 20 L20 20",
     1.7f, false},
    // 油漆桶：桶身（斜靠）+ **右侧独立液滴**。
    // ⚠ 桶身与液滴必须留出 >2 单位间隙：上一版把液滴压在桶身右侧，
    // 20px 渲染下两者粘成一块（ASCII 取样认不出是两个东西）。
    {"bucket", "M7 5 L14.5 12.5 L9 18 C8.2 18.8 6.8 18.8 6 18 L2.5 14.5 C1.7 13.7 1.7 12.3 "
                "2.5 11.5 Z M19.5 13 C19.5 13 22 16 22 17.5 C22 19 20.9 20 19.5 20 C18.1 20 17 19 "
                "17 17.5 C17 16 19.5 13 19.5 13 Z",
     1.6f, false},
    // 吸管：**圆球头 + 直管**——两笔就够（圆 = 吸球，斜线 = 管）。
    // ⚠ 不要试图把“头、管、尖”画成一条完整轮廓：那需要多段曲线相接，
    // 20px 下相接处的墨会堆成一团（实测两版都是这个毛病）。
    {"eyedropper", "M14 3.5 C15.38 3.5 16.5 4.62 16.5 6 C16.5 7.38 15.38 8.5 14 8.5 C12.62 8.5 11.5 "
                   "7.38 11.5 6 C11.5 4.62 12.62 3.5 14 3.5 Z M12.2 7.8 L4 16",
     1.8f, false},
    // 裁切：两根**折角线**（左上 / 右下）——这是裁切的通用记号。
    {"crop", "M6 2 L6 16 C6 17.1 6.9 18 8 18 L18 18 M2 6 L16 6 C17.1 6 18 6.9 18 8 L18 22",
     1.7f, false},
    // 撤销 / 重做：**左/右向箭头 + 一段回环曲线**。
    //
    // ⚠ 不用“整圆 + 箭头”：在 20px 盒里圆的开口与箭头会挤到一起，
    // 上一版的 ASCII 取样是一个带缺口的圆、看不出箭头。
    // 「箭头在前、曲线拖尾」特征数更少，且两个方向天然镜像分明。
    {"undo", "M8.5 5 L3 10.5 L8.5 16 M3 10.5 L13 10.5 C17.4 10.5 21 14.1 21 18.5", 1.8f, false},
    {"redo", "M15.5 5 L21 10.5 L15.5 16 M21 10.5 L11 10.5 C6.6 10.5 3 14.1 3 18.5", 1.8f, false},
    // 还原（窗口已最大化时"最大化"按钮的形态）：**两个叠放的方框**。
    // 之前它复用 `square`，于是"最大化"与"还原"两种形态在像素上**完全一样**——
    // 用户看不出这个按钮此刻是哪个动作。图形与名字并排的图标墙（gallery）才能看出这类问题。
    //
    // ⚠ 后窗（`4,4`–`16,16`）被前窗（`8,8`–`20,20`）遮住的部分**不能画**：
    // 旧写法 `M4 4 L16 4 L16 16` 把后窗右边缘一路画到 `y=16`——那已经在前窗**内部**，
    // 于是多出一截“插进窗里”的竖线（用户截图报的就是它）。
    // 正确收尾点是后窗右边缘与前窗上缘的交点 `y=8`（再往下就进了前窗内部）。
    {"restore", "M16 8 L16 4 L4 4 L4 16 L8 16 M8 8 L20 8 L20 20 L8 20 Z", 1.6f, false},
    {"triangle", "M12 4.5 L20.5 19.5 L3.5 19.5 Z", 1.6f, false},

    // —— 符号类型图标（LSP `SymbolKind` 用，2026-10-19）——
    //
    // 大纲视图原先用「名字后跟 `[func]` 小字」标类型，用户反馈要**图标**。
    // 图标在 16px 档要能一眼分辨，所以统一取「一个几何骨架 + 一条区分线」的形态：
    // 类/结构体是方块，接口是空心圆角框，函数是 `f` 形折线，方法是带横杠的方块，
    // 变量是箭头，常量是实心方块，枚举是三横点，字段是圆点，命名空间/模块是包裹框。
    // 这些形状与 VSCode/IDEA 的符号图标同族（用户已形成的阅读习惯）。
    {"sym-class", "M4.5 4.5 L19.5 4.5 L19.5 19.5 L4.5 19.5 Z M9 9 L15 9 M9 12.5 L15 12.5",
     1.7f, false},
    {"sym-struct", "M4.5 4.5 L19.5 4.5 L19.5 19.5 L4.5 19.5 Z M4.5 9.5 L19.5 9.5 M12 9.5 L12 19.5",
     1.7f, false},
    {"sym-interface", "M5.5 6.5 C5.5 5.4 6.4 4.5 7.5 4.5 L16.5 4.5 C17.6 4.5 18.5 5.4 18.5 6.5 "
                      "L18.5 17.5 C18.5 18.6 17.6 19.5 16.5 19.5 L7.5 19.5 C6.4 19.5 5.5 18.6 5.5 "
                      "17.5 Z M12 4.5 L12 8.5 M12 15.5 L12 19.5",
     1.7f, false},
    {"sym-function", "M14.5 4.5 L12 4.5 C10.9 4.5 10.2 5.2 10.2 6.3 L10.2 10 L8 10 M10.2 10 L10.2 "
                     "19.5 M14 12.5 L8 12.5",
     1.8f, false},
    {"sym-method", "M4.5 6.5 L19.5 6.5 L19.5 17.5 L4.5 17.5 Z M8 12 L12 12 M15.5 9.5 L15.5 14.5 "
                   "M13 12 L18 12",
     1.6f, false},
    {"sym-constructor", "M4.5 6.5 L19.5 6.5 L19.5 17.5 L4.5 17.5 Z M12 9 L12 15 M9 12 L15 12",
     1.7f, false},
    {"sym-variable", "M3.5 12 L20.5 12 M14.5 5.5 L20.5 12 L14.5 18.5", 1.9f, false},
    {"sym-field", "M12 5.5 C15.6 5.5 18.5 8.4 18.5 12 C18.5 15.6 15.6 18.5 12 18.5 C8.4 18.5 "
                  "5.5 15.6 5.5 12 C5.5 8.4 8.4 5.5 12 5.5 Z",
     1.8f, false},
    {"sym-constant", "M5 5 L19 5 L19 19 L5 19 Z", 1.8f, false},
    {"sym-enum", "M3 5.5 L21 5.5 M3 12 L21 12 M3 18.5 L21 18.5", 1.9f, false},
    {"sym-module", "M4.5 4.5 L10.5 4.5 L10.5 10.5 L4.5 10.5 Z M13.5 13.5 L19.5 13.5 L19.5 19.5 "
                   "L13.5 19.5 Z M10.5 7.5 L13.5 7.5 L13.5 16.5",
     1.6f, false},
    {"sym-namespace", "M3.5 6.5 L20.5 6.5 L20.5 19.5 L3.5 19.5 Z M3.5 10.5 L20.5 10.5", 1.7f,
     false},
    {"sym-array", "M9 3.5 L4.5 3.5 L4.5 20.5 L9 20.5 M15 3.5 L19.5 3.5 L19.5 20.5 L15 20.5", 1.9f,
     false},
    {"sym-boolean", "M4.5 6 L10.5 18 M10.5 6 L4.5 18 M13.5 6 L19.5 18 M19.5 6 L13.5 18", 1.7f,
     false},
    // ── 编程语言专属图形（身份色见 `file_icon_color`）──
    {"lang-python", "M12 3 C8.5 3 7 4.2 7 6.5 L7 9 L12 9 L12 10.5 L5.5 10.5 C3.2 10.5 2 12 2 15 C2 18 3.2 19.5 5.5 19.5 L7 19.5 L7 17 C7 14.8 8.2 13.5 10.5 13.5 L14.5 13.5 C16.6 13.5 17.5 12.4 17.5 10.5 L17.5 6.5 C17.5 4.2 15.5 3 12 3 Z", 1.7f, false},
    {"lang-rust", "M12 6.8 A5.2 5.2 0 1 0 12 17.2 A5.2 5.2 0 1 0 12 6.8 Z M12 9.8 A2.2 2.2 0 1 0 12 14.2 A2.2 2.2 0 1 0 12 9.8 Z M12 3.2 L12 6.8 M12 17.2 L12 20.8 M4.4 8.4 L7.5 10.2 M16.5 13.8 L19.6 15.6 M4.4 15.6 L7.5 13.8 M16.5 10.2 L19.6 8.4", 1.7f, false},
    {"lang-go", "M3 12 L9 12 M4 15 L9 15 M5 18 L9 18 M12.5 9.5 A4 4 0 0 1 20.5 9.5 L20.5 13 A4 4 0 0 1 12.5 13 Z M15 8 L14 4 M18 8 L19 4", 1.6f, false},
    {"lang-java", "M6 13 L18 13 L16.5 21 L7.5 21 Z M9.5 13 L9.5 10 M14.5 13 L14.5 10 M8 8 C8 6 10 5 10 3 M13 8 C13 6 15 5 15 3", 1.7f, false},
    {"lang-js", "M6 6 L18 6 L18 18 L6 18 Z M6 13.5 L18 13.5 M10 13.5 L10 16 M14 13.5 L14 14.5 L13 14.5 L13 16", 1.7f, false},
    {"lang-csharp", "M6 6 L18 6 L18 18 L6 18 Z M8 11 L12 11 M8 14 L12 14 M16 9 L16 16 M14 12 L18 12", 1.6f, false},
    {"lang-kotlin", "M5 4 L19 4 L12 11 L19 20 L5 20 Z", 1.7f, false},
    {"lang-swift", "M4 6 C9 6 14 9 16 13 C17.5 16 17 19 15 19 C12 19 8 15 6 11 C5.2 9.3 4.6 7.5 4 6 Z M7 18 L16 18", 1.7f, false},
    {"lang-shell", "M4 6 L10 12 L4 18 M12 18 L20 18", 2.0f, false},
    {"lang-html", "M5 3 L19 3 L17.5 19 L12 21 L6.5 19 Z M8 7 L16 7 M8.5 11 L15.5 11 M9 15 L15 15", 1.6f, false},
    {"lang-css", "M5 3 L19 3 L17.5 19 L12 21 L6.5 19 Z M8 7 L16 7 M9 7 L10 17 M15 7 L14 17", 1.6f, false},
    // ── C / C++ 专属（字母字形几何化：C 为开口弧，C++ 为弧 + 两个加号）──
    {"lang-c", "M18.69 5.98 A9 9 0 1 0 18.69 18.02 L15.42 15.08 A4.6 4.6 0 1 1 15.42 8.92 Z", 1.0f, true},
    {"lang-cpp", "M15.70 7.05 A7.4 7.4 0 1 0 15.70 16.95 L12.95 14.57 A3.9 3.9 0 1 1 12.95 9.43 Z M14.0 11.35 L17.5 11.35 L17.5 12.65 L14.0 12.65 Z M15.25 10.10 L16.25 10.10 L16.25 13.90 L15.25 13.90 Z M18.3 11.35 L21.8 11.35 L21.8 12.65 L18.3 12.65 Z M19.55 10.10 L20.55 10.10 L20.55 13.90 L19.55 13.90 Z", 1.0f, true},
});


}  // namespace

auto Icon::names() -> std::vector<std::string_view> {
  std::vector<std::string_view> out;
  out.reserve(kIcons.size());
  for (const auto& glyph : kIcons) out.push_back(glyph.name);
  return out;
}

auto Icon::find(std::string_view name) noexcept -> const IconGlyph* {
  for (const auto& glyph : kIcons) {
    if (glyph.name == name) return &glyph;
  }
  return nullptr;
}

namespace {

/// 每个内置图标的**一次解析结果**（惰性缓存）。
///
/// ## 为何必须有（2026-12-20 实测）
///
/// 未缓存时：`Icon::draw` → `Icon::path` → `view_bounds` → `optical_fit` →
/// `view_bounds`（又一次），每层都调 `svg::parse_path(整段 d)`——**一个图标
/// 每帧 3 次全文解析**。`tools/icon_probe.cpp` 实测全表一轮：
/// `Icon::path` **3.65 ms**、`Icon::view_bounds` **1.19 ms**。
/// gallery `components` 页有 115 个 `IconCell` + 18 个 `SvgIconCell`，
/// GPU 路径下它们每帧占 **16 ms**（该页整帧 13.4 ms 里的一半以上），
/// 而描边原语只占 0.22 ms——钱的流向了重复解析。
///
/// 图标表是 `constexpr`（不可变、进程生存期），所以「按 glyph 算一次」
/// 完全安全；存的是**归一化前**的路径命令，缩放/归一化仍按 box 当场算。
struct ParsedIcon {
  bool ok{false};                    ///< `parse_path` 是否成功
  std::vector<math::PathCommand> commands;  ///< 原 24×24 视框命令（未归一化）
  math::Rect view_bounds{0.0f, 0.0f, 24.0f, 24.0f};
  float optical_fit{1.0f};
};

[[nodiscard]] auto parsed_icon(const IconGlyph& glyph) -> const ParsedIcon& {
  // 惰性、一次性：图标表在编译期就固定（`inline constexpr`），
  // 之后不会变——缓存与表同生命周期。`kIcons` 是 `std::array`，
  // 下标由指针算出来（同一进程内稳定）。
  // lint-allow: L8 进程级图标解析缓存（按设计跨实例共享，持有不可变数据）
  static std::vector<ParsedIcon> cache;
  if (cache.empty()) {
    cache.resize(kIcons.size());
    for (std::size_t index = 0; index < kIcons.size(); ++index) {
      const IconGlyph& item = kIcons[index];
      ParsedIcon& entry = cache[index];
      const auto parsed = svg::parse_path(item.data);
      if (!parsed.has_value()) continue;
      entry.ok = true;
      entry.commands.assign(parsed->commands().begin(), parsed->commands().end());
      // view_bounds：与旧实现同口径（`raw_points()` 的包围盒；圆弧已由解析器转贝塞尔）
      auto points = parsed->raw_points();
      if (!points.empty()) {
        float min_x = points.front().x, min_y = points.front().y;
        float max_x = min_x, max_y = min_y;
        for (const auto& point : points) {
          min_x = std::min(min_x, point.x);
          min_y = std::min(min_y, point.y);
          max_x = std::max(max_x, point.x);
          max_y = std::max(max_y, point.y);
        }
        entry.view_bounds = math::Rect::from_ltrb(min_x, min_y, max_x, max_y);
      }
      const float stroke_units = item.filled ? 0.0f : item.stroke;
      const float geometry = std::max(entry.view_bounds.width, entry.view_bounds.height);
      entry.optical_fit = geometry <= 0.0f
                              ? 1.0f
                              : std::clamp((kOpticalTargetPx - stroke_units) / geometry,
                                           kOpticalMinScale, kOpticalMaxScale);
    }
  }
  const std::size_t index = static_cast<std::size_t>(&glyph - kIcons.data());
  if (index >= cache.size()) return cache.front();
  return cache[index];
}

}  // namespace

auto Icon::view_bounds(std::string_view name) -> math::Rect {
  const IconGlyph* glyph = find(name);
  if (glyph == nullptr) return math::Rect{0.0f, 0.0f, 24.0f, 24.0f};
  // **与 `Icon::path` 走同一个缓存**（`parsed_icon`）：两处各算一份的话
  //“画多大”与“占多宽”会静默脱钩。
  const ParsedIcon& parsed = parsed_icon(*glyph);
  if (!parsed.ok) return math::Rect{0.0f, 0.0f, 24.0f, 24.0f};
  return parsed.view_bounds;
}

namespace {

/// 光学归一化的**缩放因子**（把图标墨迹最长边归一到 `kOpticalTargetPx`）。
///
/// 为何抽成一个函数：`Icon::path`（实际绘制）与 `Icon::ink_size`（排版占位）
/// 必须用**同一个因子**。两处各算一份的话，“占多宽”与“画多宽”会静默脱钩——
/// 而这类脱钩正是“内容看着不居中”那类缺陷的来源。
///
/// 描边式图标用 `stroke_path` 画，线宽**跨在路径上**（两侧各外扩半个线宽），
/// 所以实际墨迹 = 几何 × fit + 描边；实心图标无这层外扩。
[[nodiscard]] auto optical_fit(const IconGlyph& glyph) -> float {
  // 与 `view_bounds` 用同一份缓存（旧实现这里又调了一次 `view_bounds`，
  // 于是 `Icon::path` 一次就解析了 3 遍 `svg::parse_path`）。
  return parsed_icon(glyph).optical_fit;
}

}  // namespace

auto Icon::ink_size(std::string_view name, math::Size box) -> math::Size {
  const IconGlyph* glyph = find(name);
  if (glyph == nullptr || !(box.width > 0.0f) || !(box.height > 0.0f)) return math::Size{};
  const math::Rect ink = view_bounds(name);
  const float fit = optical_fit(*glyph);
  const float scale = std::min(box.width, box.height) / 24.0f;
  // 与 `path` 同一算式：几何 × scale × fit，再加上描边外扩。
  //
  // ⚠ 描边项**不乘 fit**：线宽是画布像素量，`Icon::draw` 按
  // `stroke/24 × 盒径` 算它（不经过光学归一化的 `fit`）。乘上 fit 会让
  // 描边图标的声明值比实际小一档（实测 64px 盒里差 ~2px）。
  const float stroke_extent = glyph->filled ? 0.0f : glyph->stroke * scale;
  return math::Size{ink.width * scale * fit + stroke_extent,
                    ink.height * scale * fit + stroke_extent};
}

auto Icon::path(std::string_view name, math::Rect box, float stroke_width) -> math::Path {
  math::Path path;
  const IconGlyph* glyph = find(name);
  if (glyph == nullptr || box.is_empty()) return path;
  (void)stroke_width;

  // **光学归一化**：把每个图标的墨迹等比缩放并居中到统一的视觉尺寸。
  //
  // 为何要做：一套图标里各图标的**光感大小**必须一致——“看着一样大”是图标库的基本要求。
  // 而真实图标不可能用同一个 24×24 盒：方形、三角形、圆形按包围盒等高对齐时
  // （“几何居中”）**视觉大小不同**（圆形/三角形看起来明显偏小）。实测这套表：
  // 最大/最小光感尺寸相差 **2.2 倍**（`list` 0.42 对 `git-branch` 0.78），
  // 同一排里有的像实心有的像发丝，是“不精致”的首要来源。
  //
  // 归一化按**各自墨迹范围**做（`view_bounds`，即排版对齐用的同一份几何），
  // 于是“画多大”与“占多宽”永远一致。
  //
  // ⚠ 描边不跟着缩放：`Icon::draw` 传的是**绝对线宽**，一缩放它就会让
  // 小字形（`chevron` 等）的笔画变粗、破坏笔画粗细的一致性——那是另一个正交量。
  const math::Rect ink = view_bounds(name);
  // 归一化的缩放因子走 `optical_fit`（与 `Icon::ink_size` **同一个入口**）：
  // 两处各算一份的话，“占多宽”（排版）与“画多宽”（绘制）会静默脱钩。
  //
  // ⚠ 用**较大边**而不是要求两边都为正：`minus`/`more-horizontal` 这类
  // **零高度**字形（一条横线）的 `view_bounds.height` 恰为 0，
  // 要求两边都 > 0 会让它们**完全跳过归一化**（实测踩到：其余图标都归到 0.604，
  // 只有它们停在 0.500/0.438）——该判据在 `optical_fit` 里。
  const float fit = optical_fit(*glyph);
  // 先按 24 视框映射，再在**同一坐标系**里围绕墨迹中心做光学缩放。
  const float scale = std::min(box.width, box.height) / 24.0f;
  const float offset_x = box.x + (box.width - 24.0f * scale) * 0.5f;
  const float offset_y = box.y + (box.height - 24.0f * scale) * 0.5f;
  // 归一化后的落点：把**墨迹中心**对齐到**视框中心**。
  //
  // 为何要居中而不是保持原位置：① 光感大小一致之后，位置也得一致——
  // 否则同一排里有的图标偏上、有的偏下；② 它同时是一个**护栏**：
  // 目标尺寸 17px 居中到 24 视框后，墨迹必然落在 `[3.5, 20.5]`，
  // 永远不会被放大推到视框之外（否则会与邻居视觉重叠）。
  const float box_cx = offset_x + 12.0f * scale;
  const float box_cy = offset_y + 12.0f * scale;
  const float ink_cx = (ink.x + ink.width * 0.5f) * scale;
  const float ink_cy = (ink.y + ink.height * 0.5f) * scale;
  const auto map = [scale, box_cx, box_cy, fit, ink_cx, ink_cy](float x, float y) -> math::Point {
    return math::Point{box_cx + (x * scale - ink_cx) * fit, box_cy + (y * scale - ink_cy) * fit};
  };

  // —— 变换 ——
  //
  // 路径数据已由 `parsed_icon` 预解析（每个图标一次，跨帧复用）：
  // 旧实现这里每帧都跑 `svg::parse_path`（圆弧转贝塞尔很贵），
  // 且前面 `view_bounds`/`optical_fit` 又各解析了一遍。
  const ParsedIcon& parsed = parsed_icon(*glyph);
  if (!parsed.ok) return path;

  // 把 viewBox 空间的路径点按光学归一化的 `map` 变换到目标 box：
  // 逐命令重建（`Path` 只接受构造式写入，没有原地改点的公开入口）。
  for (const auto& command : parsed.commands) {
    const math::Point p1 = map(command.p1.x, command.p1.y);
    switch (command.kind) {
      case math::PathCommand::Kind::MoveTo:
        path.move_to(p1);
        break;
      case math::PathCommand::Kind::LineTo:
        path.line_to(p1);
        break;
      case math::PathCommand::Kind::QuadTo:
        path.quad_to(p1, map(command.p3.x, command.p3.y));
        break;
      case math::PathCommand::Kind::CubicTo:
        path.cubic_to(p1, map(command.p2.x, command.p2.y), map(command.p3.x, command.p3.y));
        break;
      case math::PathCommand::Kind::Close:
        path.close();
        break;
    }
  }
  return path;
}

auto Icon::effective_stroke(std::string_view name, float box_size, float stroke_width) -> float {
  const IconGlyph* glyph = find(name);
  if (glyph == nullptr || !(box_size > 0.0f)) return 0.0f;
  if (stroke_width > 0.0f) return stroke_width;   // 调用方显式覆盖
  // 下限 1.0 逻辑 px：小盒图标（Tabs 尾部钮 15px / 行内图标 12~14px）描边随盒径
  // 等比缩小，13px 盒下 eye 只剩 0.92px——抗锯齿一摊就「细弱发灰看不清」
  //（用户报「预览图标不清晰」）。`draw` 与本函数共用这一算式（单一事实源）。
  return std::max(glyph->stroke * (box_size / 24.0f), 1.0f);
}

void Icon::draw_filled(raster::Surface& canvas, std::string_view name, math::Rect box,
                       math::Color color) {
  if (box.is_empty() || color.a == 0U) return;
  math::Path path = Icon::path(name, box, 0.0f);
  if (path.is_empty()) return;
  canvas.fill_path(path, raster::Paint::solid(color));
}

namespace {

/// 图标名解包：`svg:name` → (true, name)；裸名 → (false, name)。
auto unpack_svg_name(std::string_view name) -> std::pair<bool, std::string_view> {
  if (name.size() > 4 && name.substr(0, 4) == "svg:") {
    return {true, name.substr(4)};
  }
  return {false, name};
}

}  // namespace

// —— SVG 图标注册表 ——

bool Icon::has(std::string_view name) noexcept {
  const auto [is_svg, id] = unpack_svg_name(name);
  if (is_svg) return svg_registry().has(id);
  if (find(name) != nullptr) return true;
  return svg_registry().has(name);
}

auto svg_registry() -> SvgIconRegistry& {
  // 图标 sprite 表按设计全局唯一（应用启动时装载一次，所有 IconView 共享）。
  // 只持有不可变源文本与位图缓存，退出期无跨 TU 引用。
  // lint-allow: L8 进程级图标 sprite 表（按设计跨实例共享），持有不可变数据
  static SvgIconRegistry instance;  // NOLINT(cppcoreguidelines-avoid-non-const-global-vars)
  return instance;
}

auto SvgIconRegistry::load_sprite(std::string_view source) -> bool {
  return set_->load(source);
}

auto SvgIconRegistry::add_single(std::string_view id, std::string_view source) -> bool {
  return set_->load_single(id, source);
}

auto SvgIconRegistry::has(std::string_view id) const -> bool {
  return set_->has(id);
}

auto SvgIconRegistry::ids() const -> std::vector<std::string> {
  return set_->ids();
}

auto SvgIconRegistry::draw(raster::Surface& canvas, std::string_view id, math::Rect box,
                           math::Color color) const -> bool {
  // **先查存在性再画**：`IconSetPainter::draw` 的返回面是 `void`（它不关心命中与否），
  // 而本函数的契约是"返回 false = id 不存在"。旧实现把两者当成一回事
  //（`return painter_.draw(...), true`）——**恒真**，于是 `Icon::draw` 的回退逻辑
  //（"内置表没有且 SVG 也没有 → 兜底"）永远不会触发，一个没注册的图标名
  // 就是一块静默的空白（既无告警也无兜底）。查表代价是一次 `ids()` 线扫，
  // 只在真正要走 SVG 回退时才发生（内置表命中不经过这里）。
  if (!set_->has(id)) return false;
  painter_.draw(canvas, id, box, color);
  return true;
}

void SvgIconRegistry::clear_cache() const { painter_.clear_cache(); }

auto SvgIconRegistry::cache_entries() const -> std::size_t {
  return painter_.cache_stats().entries;
}


void Icon::draw(raster::Surface& canvas, std::string_view name, math::Rect box, math::Color color,
                float stroke_width) {
  const IconGlyph* glyph = find(name);
  if (glyph == nullptr) {
    // 回退：SVG 注册表（裸名无 `svg:` 前缀也查——内置表优先，SVG 补位）
    const auto [is_svg, id] = unpack_svg_name(name);
    if (is_svg || !id.empty()) {
      if (svg_registry().draw(canvas, id, box, color)) return;
    }
  }
  if (glyph == nullptr || box.is_empty() || color.a == 0U) return;
  // 线宽走 `effective_stroke`（**单一事实源**）：声明值 × 盒径/24，且 ≥ 1.0 逻辑 px
  // 下限（小盒图标不「细弱发灰」，见该函数的说明）；显式传值的调用方不受影响。
  const float width = Icon::effective_stroke(name, std::min(box.width, box.height), stroke_width);
  math::Path path = Icon::path(name, box, width);
  if (path.is_empty()) return;
  if (glyph->filled) {
    canvas.fill_path(path, raster::Paint::solid(color));
    return;
  }
  // 描边样式：**圆角连接 + 圆头端帽**（不用 raster 缺省的 miter/butt）。
  //
  // 为何必须在这里指定：缺省 miter/butt 下，**折线转角是尖角、线段两端是平切**，
  // 观感偏硬；更实际的是，两端平切让**零长度风格的圆点完全画不出来**——
  // `more-horizontal`/`more-vertical` 用 `M6 12 L6.02 12` 这类 0.02 长的线段当圆点，
  // 截面虽被补圆覆盖，但带的**矩形两端仍与端点平齐**，外侧那半个圆被切掉，
  // 再经抗锯齿平摊到几乎不可见（接触印相实测：两格墨迹 **完全为空**）。
  // 圆头端帽把带外扩到端点之外，那半个圆才真的存在，圆点自然显现。
  //
  // 顶点的转角补圆是**几何必需**（见 `stroke_to_path` 的缺口深度判据），
  // 与这里选圆角/尖角是两件事：`join` 只决定补出来的形状。
  static constexpr raster::StrokeStyle kIconStroke{raster::LineCap::Round, raster::LineJoin::Round};
  canvas.stroke_path(path, raster::Paint::solid(color), width, kIconStroke);
}


// ─────────────────────────────────────────────────────────────────────────────
// 文件/语言图标的身份色
// ─────────────────────────────────────────────────────────────────────────────
//
// 见 `icon.hpp` 的 `file_icon_color`：这些是**语言身份色**，不属于主题调色板。
// 色相参考 VSCode Seti 图标主题（认知度最高的一套），明度按深色背景补偿过——
// Seti 原色为浅色底设计，原样搬到深色主题上会发脏。
//
// 表里没有的名字返回 `nullopt`，调用方回落到 `text_faint`（保持原有观感）。
namespace {

struct FileIconColor {
  std::string_view name;
  std::uint32_t rgba;
};

// 命名口径与 gbcode 的 `icon_for_file` 返回值一致（改那边记得同步这里）。
// `from_rgba_hex` 收 `0xRRGGBBAA`。
constexpr FileIconColor kFileIconColors[] = {
    // —— 代码：按语言 ——
    {"lang-c", 0x5C6BC0FFU},       // C —— 靛蓝（与 C++ 的紫区分）
    {"lang-cpp", 0x9068B0FFU},     // C++ —— 紫（对齐 VSCode Material 图标主题）
    {"code", 0x519ABAFFU},         // C 家族兜底 —— 钢蓝（Seti 招牌色）
    {"lang-python", 0xFFD43BFFU},         // Python —— 明黄
    {"lang-rust", 0xDEA584FFU},        // Rust —— 锈橙
    {"lang-go", 0x00ADD8FFU},      // Go —— 天青
    {"lang-js", 0xCB9F4CFFU},      // JS/TS —— 金褐
    {"lang-java", 0xCC3E44FFU},      // Java/Kotlin/Swift/C# —— 朱红
    {"lang-shell", 0x89E051FFU},    // shell —— 终端绿
    {"lang-html", 0xE37933FFU},        // HTML/CSS —— 橙
    {"database", 0xF5C242FFU},    // SQL/DB —— 数据库黄

    // —— 文档 ——
    {"markdown", 0x519ABAFFU},    // Markdown —— 与 C 同蓝族（Seti 同款）
    {"list", 0xA9B7C6FFU},        // 纯文本/日志 —— 中性浅灰蓝
    {"bookmark", 0xE06C75FFU},    // PDF/Office —— 柔红

    // —— 配置 ——
    {"settings", 0x6D8086FFU},    // JSON/YAML/TOML/ini —— 石板灰
    {"layers", 0x8BD5CAFFU},      // Docker/Make —— 青瓷
    {"lock", 0xD4B181FFU},        // 锁文件 —— 沙金
    {"key", 0xC678DDFFU},         // 密钥/证书 —— 紫

    // —— 资源 ——
    {"image", 0xA074C4FFU},       // 图片 —— 紫（Seti 同款）
    {"play", 0x56B6C2FFU},        // 音视频 —— 青

    // —— 产物 ——
    {"package", 0xD19A66FFU},     // 可执行/归档 —— 褐

    // —— 元信息 ——
    {"shield", 0x98C379FFU},      // LICENSE —— 草绿
    {"git-branch", 0xE06C75FFU},  // .gitignore 等 —— 柔红

    // 通用 `file` 刻意不配色：它是"什么都不是"的兜底，
    // 给显眼色反而让无关文件抢注意力。
};

}  // namespace

auto Icon::file_icon_color(std::string_view name) -> std::optional<math::Color> {
  for (const auto& entry : kFileIconColors) {
    if (entry.name != name) continue;
    return math::Color::from_rgba_hex(entry.rgba);
  }
  return std::nullopt;
}

}  // namespace st::ui
