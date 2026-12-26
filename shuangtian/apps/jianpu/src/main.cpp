#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "player.hpp"
#include "score.hpp"
#include "score_view.hpp"
#include "video_export.hpp"

#include "st/app/app.hpp"
#include "st/app/app_icon.hpp"   // 图标两件套：PNG（窗口/任务栏）+ SVG（标题栏品牌）
#include "st/app/cli.hpp"
#include "st/core/entry.hpp"
#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "battery/embed.hpp"   // 编译期资源嵌入（stpm 生成）
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/basic/heading.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/feedback/progress_bar.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/input/slider.hpp"
#include "st/ui/components/scroll/scroll_view.hpp"
#include "st/ui/components/select/select_box.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/components/layout/title_bar.hpp"
#include "st/ui/components/layout/window_frame.hpp"

namespace {

using namespace jianpu;

constexpr float kSidebarWidth = 268.0f;

[[nodiscard]] auto format_time(double seconds) -> std::string {
  const int total = static_cast<int>(std::max(0.0, seconds));
  return std::format("{:d}:{:02d}", total / 60, total % 60);
}

/// 内置曲谱目录（顺序即下拉列表顺序；第 0 首是默认载入的 A Thousand Years）。
/// `asset` 是**相对仓库根的完整路径**（生成器按清单里的 embed 条目原样作键）。
struct SongDef {
  const char* asset;
  const char* label;
};

constexpr SongDef kSongs[] = {
    {"apps/jianpu/assets/score.json", "A Thousand Years"},
    {"apps/jianpu/assets/songs/qyiBa1mPa.json", "天空之城"},
    {"apps/jianpu/assets/songs/LmiNa1aQm.json", "女儿情"},
    {"apps/jianpu/assets/songs/LT7Ab1MQR.json", "大鱼"},
    {"apps/jianpu/assets/songs/ojcJb1POh.json", "故乡的原风景"},
    {"apps/jianpu/assets/songs/bdkKa1IPy.json", "沧海一声笑"},
    {"apps/jianpu/assets/songs/8hxIa1C6k.json", "送别"},
    {"apps/jianpu/assets/songs/S4Ypa1VGW.json", "青花瓷"},
    {"apps/jianpu/assets/songs/KCyua1xti.json", "Always With Me"},
    {"apps/jianpu/assets/songs/RwyBb1JoT.json", "小幸运"},
};

constexpr int kSongCount = static_cast<int>(sizeof(kSongs) / sizeof(kSongs[0]));

/// 按目录下标取编译期嵌入的曲谱文本（`b::embed<键>()` 的键须是字面量，所以是 switch）。
[[nodiscard]] auto song_text(int index) -> std::string {
  switch (index) {
    case 0: return b::embed<"apps/jianpu/assets/score.json">().str();
    case 1: return b::embed<"apps/jianpu/assets/songs/qyiBa1mPa.json">().str();
    case 2: return b::embed<"apps/jianpu/assets/songs/LmiNa1aQm.json">().str();
    case 3: return b::embed<"apps/jianpu/assets/songs/LT7Ab1MQR.json">().str();
    case 4: return b::embed<"apps/jianpu/assets/songs/ojcJb1POh.json">().str();
    case 5: return b::embed<"apps/jianpu/assets/songs/bdkKa1IPy.json">().str();
    case 6: return b::embed<"apps/jianpu/assets/songs/8hxIa1C6k.json">().str();
    case 7: return b::embed<"apps/jianpu/assets/songs/S4Ypa1VGW.json">().str();
    case 8: return b::embed<"apps/jianpu/assets/songs/KCyua1xti.json">().str();
    case 9: return b::embed<"apps/jianpu/assets/songs/RwyBb1JoT.json">().str();
    default: return {};
  }
}

/// 界面的全部可变状态（一个结构体；驱动元素每帧读它）。
struct AppState {
  /// 构建期缓存下来的控件句柄（按钮回调与每帧同步要用）。
  struct Handles {
    ScoreView* score_view{nullptr};
    st::ui::Text* position_text{nullptr};
    st::ui::Text* status_text{nullptr};
    st::ui::Text* bpm_label{nullptr};
    st::ui::Text* transpose_label{nullptr};
    st::ui::Text* volume_label{nullptr};
    st::ui::ProgressBar* progress{nullptr};
    st::ui::Slider* bpm_slider{nullptr};
    st::ui::Text* score_info{nullptr};
    st::ui::TitleBar* title_bar{nullptr};
    /// 播放按钮（它的文字随播放/暂停切换）。
    ///
    /// 为何要拿句柄而不是在回调里拿 `button`：按钮已经 move 进工具栏，
    /// 回调里只有构造期的裸指针可用；而**暂停可能是别处触发的**
    /// （点谱面跳转、播完自动停），那些路径拿不到这个指针。
    /// 统一在每帧同步里刷，才与“按钮文字 = 当前状态”这个事实一致。
    st::ui::Button* play_button{nullptr};
  };

  Score score{};
  Player player{};
  std::string status{"就绪"};
  /// 当前曲谱在 `kSongs` 里的下标。
  int song_index{0};

  // 导出（工作线程只写原子量与自己的字符串，主循环搬到界面）
  std::atomic<bool> exporting{false};
  std::atomic<bool> export_done{false};
  std::atomic<int> export_frame{0};
  std::atomic<int> export_total{0};
  std::string export_message{};
  std::string export_output{};

  /// 控件句柄（按钮回调要直接驱动谱面视图：见 `set_animating` 的自锁说明）。
  std::shared_ptr<Handles> handles{std::make_shared<Handles>()};
};

/// 把当前曲谱的元信息写进侧栏信息块与标题栏。
void sync_song_texts(AppState& state) {
  if (state.handles->score_info != nullptr) {
    const auto& meta = state.score.meta();
    const auto text = std::format("{}\n{} · {}\n{}", meta.title, meta.keynote, meta.tag,
                                  meta.arranger);
    if (state.handles->score_info->content() != text) {
      state.handles->score_info->set_content(text);
    }
  }
  if (state.handles->title_bar != nullptr) {
    const auto& meta = state.score.meta();
    if (state.handles->title_bar->title() != meta.title) {
      state.handles->title_bar->set_title(meta.title);
    }
  }
}

/// 载入内置曲谱 `index`（编译期嵌入）：换谱、重置播放器与谱面视图、刷同步的控件。
void load_song(AppState& state, int index) {
  if (index < 0 || index >= kSongCount) return;
  const auto loaded = Score::from_json(song_text(index));
  if (!loaded) {
    state.status = std::format("内置曲谱载入失败：{}", loaded.error().message);
    return;
  }
  state.song_index = index;
  state.score = *loaded;
  state.player.stop();
  state.player.set_score(state.score);
  if (state.handles->score_view != nullptr) state.handles->score_view->set_score(state.score);
  // BPM 跟着曲谱走（`set_score` 已把播放参数对齐到本曲的建议速度）。
  if (state.handles->bpm_slider != nullptr) {
    state.handles->bpm_slider->set_value(
        static_cast<float>((state.player.options().bpm - 40.0) / 200.0), false);
  }
  sync_song_texts(state);
  const auto issues = state.score.validate_issue_count();
  state.status = issues == 0
                     ? std::format("已载入 {} · {} 个音 · {} 小节", state.score.meta().title,
                                   state.score.note_count(), state.score.measures().size())
                     : std::format("已载入 {} · {} 个音 · {} 小节（{} 处拍数待校）",
                                   state.score.meta().title, state.score.note_count(),
                                   state.score.measures().size(), issues);
}

/// 载入默认曲谱（第 0 首：A Thousand Years）。
void reset_score_from_embed(AppState& state) { load_song(state, 0); }

/// 根据播放器状态写按钮文字（“文字 = 当前状态”的唯一出口）。
///
/// 为何单独抽一个函数：有三条路径会改变它——点按钮、点谱面跳转（会暂停）、
/// 播完自动停。任何一条漏刷，界面上就出现“说在播放、实际停了”的矛盾。
/// 抽出来之后三条路调同一个函数，不存在“某一处忘了改”。
void sync_play_button(AppState& state) {
  auto* button = state.handles->play_button;
  if (button == nullptr) return;
  const auto want = state.player.playing() ? std::string("❚❚ 暂停") : std::string("▶ 播放");
  if (button->label() != want) button->set_label(want);
}

/// 立即把状态里的文字写到控件上。
///
/// 为何需要“立即”：`Driver::on_time_advance` 只在**有帧被驱动**时才跑，
/// 而静态界面（没播放、没导出）根本不会有帧——用户的每一次点按钮如果只改
/// `state.status`，界面就一直停在旧文字（实测：“点停止后状态栏不变”，
/// 看起来像按钮坏了）。所以事件回调里先调一次本函数，再靠帧刷新后续变化。
void flush_texts(AppState& state) {
  sync_play_button(state);
  if (state.handles->status_text != nullptr &&
      state.handles->status_text->content() != state.status) {
    state.handles->status_text->set_content(state.status);
  }
  if (state.handles->position_text != nullptr) {
    const auto line = std::format("{} / {}", format_time(state.player.position()),
                                  format_time(state.player.total_seconds()));
    if (state.handles->position_text->content() != line) {
      state.handles->position_text->set_content(line);
    }
  }
  // 这三个标签也必须在事件回调里**立即**同步：静态界面（未播放）不走帧，
  // 只靠 `Driver::on_time_advance` 的话，切曲后界面会停在旧曲的 BPM/移调/音量。
  if (state.handles->bpm_label != nullptr) {
    const auto line = std::format("速度 {:.0f} BPM", state.player.options().bpm);
    if (state.handles->bpm_label->content() != line) state.handles->bpm_label->set_content(line);
  }
  if (state.handles->transpose_label != nullptr) {
    const auto line = std::format("移调 {:+d} 半音", state.player.options().transpose);
    if (state.handles->transpose_label->content() != line) {
      state.handles->transpose_label->set_content(line);
    }
  }
  if (state.handles->volume_label != nullptr) {
    const auto line = std::format("音量 {:.0f}%", state.player.options().volume * 100.0f);
    if (state.handles->volume_label->content() != line) {
      state.handles->volume_label->set_content(line);
    }
  }
}

/// 驱动元素：每帧推进播放器、把状态搬到界面。
///
/// 为什么放在 `on_time_advance` 而不是 `paint_content`：那是框架的"帧首时间推进"钩子，
/// 在损坏区收集**之前**运行——本帧的高亮变化能被当帧看到。写在绘制里会晚一帧，
/// 表现就是"音乐比高亮快一点点"（`Element::on_time_advance` 的注释记着这个坑）。
class Driver : public st::ui::Panel {
 public:
  explicit Driver(std::shared_ptr<AppState> state)
      : st::ui::Panel(st::ui::FlexDirection::Column), state_(std::move(state)) {
    style().padding = st::math::Insets::all(0.0f);
    // **必须 grow**：`WindowFrame` 的 content 槽是列布局，子元素不 grow
    // 就只占“内容高”，窗口底下一大片空白。
    //
    // 实测：不写这行时 driver 高 693px、content 槽 982px——空的 289px
    // 就在谱面下方（看起来像“谱面没铺满窗口”）。
    style().grow = true;
  }

  void on_time_advance(const st::ui::RenderContext& context) override {
    st::ui::Panel::on_time_advance(context);
    auto& state = *state_;
    const bool note_changed = state.player.tick();

    if (auto* view = state_->handles->score_view; view != nullptr) {
      // 续帧条件 = **播放中或导出中**。
      //
      // 只按 `playing` 算的实测代价：导出时 `playing` 为假 → 续帧被关 →
      // 界面零帧 → 进度永远停在“导出中 0/0 帧”，而后台线程其实早已导完。
      view->set_animating(state.player.playing() || state.exporting.load());
      view->set_current(state.player.current_note());
      if (note_changed && state.player.playing()) view->follow_cursor();
    }
    // 导出进度刷新靠上面的续帧（`set_animating` 已含导出条件），
    // 这里只负责把原子量搬到界面文字。
    if (state.exporting.load()) {
      if (state.export_done.load()) {
        state.exporting.store(false);
        state.status = state.export_message;
        if (auto* bar = state_->handles->progress; bar != nullptr) bar->set_value(0.0f);
        // 导出结束：关掉续帧（若同时在播放，则由下面那行重新打开）。
        if (auto* view = state_->handles->score_view; view != nullptr && !state.player.playing()) {
          view->set_animating(false);
        }
      } else {
        const int frame = state.export_frame.load();
        const int total = state.export_total.load();
        if (auto* bar = state_->handles->progress; bar != nullptr && total > 0) {
          bar->set_value(static_cast<float>(frame) / static_cast<float>(total));
        }
        state.status = std::format("导出中 {}/{} 帧", frame, total);
      }
    }

    if (auto* text = state_->handles->status_text; text != nullptr && text->content() != state.status) {
      text->set_content(state.status);
    }
    if (auto* text = state_->handles->position_text; text != nullptr) {
      const auto line = std::format("{} / {}", format_time(state.player.position()),
                                    format_time(state.player.total_seconds()));
      if (text->content() != line) text->set_content(line);
    }
    if (auto* label = state_->handles->bpm_label; label != nullptr) {
      const auto line = std::format("速度 {:.0f} BPM", state.player.options().bpm);
      if (label->content() != line) label->set_content(line);
    }
    if (auto* label = state_->handles->transpose_label; label != nullptr) {
      const auto line = std::format("移调 {:+d} 半音", state.player.options().transpose);
      if (label->content() != line) label->set_content(line);
    }
    if (auto* label = state_->handles->volume_label; label != nullptr) {
      const auto line = std::format("音量 {:.0f}%", state.player.options().volume * 100.0f);
      if (label->content() != line) label->set_content(line);
    }
    // 按钮文字也在每帧同步：点谱面跳转、播完自动停这两条路都不经过按钮回调。
    sync_play_button(state);
  }

 private:
  std::shared_ptr<AppState> state_{};
};

}  // namespace

auto run_app(int argc, char** argv) -> int {
  // 通用命令行必须解析：控制通道端口与控制文件来自这里。
  st::app::CommonOptions common;
  if (const auto parsed = st::app::parse_common_options(argc, argv, common); !parsed) {
    std::fprintf(stderr, "%s\n", parsed.error().to_string().c_str());
    return 1;
  }
  if (common.show_help) {
    std::fputs(st::app::common_options_usage("jianpu").c_str(), stdout);
    return 0;
  }
  // 应用自己的窗口标题。
  //
  // 这段曾经写成“兼容默认值”的丑陋形式（`empty() || == "霜天应用"`）：
  // 当时 `AppOptions::title` 的默认值**非空**，所以空判永远不生效。
  // 根因已在框架侧修掉（默认值改为空串 + 后端统一回落，见 `AppOptions::title`），
  // 这里就回到正常写法——**不要在应用里打默认值的补丁**：
  // 那会让“默认值是什么”变成一件应用必须知道的事。
  if (common.app.title.empty()) common.app.title = "动态简谱 · Jianpu";
  if (common.app.width <= 0) common.app.width = 1180;
  if (common.app.height <= 0) common.app.height = 760;
  common.app.max_frames = common.max_frames;

  // Linux 桌面的「图标身份」：反向域名，必须与 `.desktop` 文件名、hicolor 图标名
  // **逐字一致**（合成器按 app_id 反查同名 .desktop 取其 Icon=）。
  // 不设就回退到公共值 `shuangtian`，于是 dock 里所有霜天应用挤成同一个图标。
  if (common.app.app_id.empty()) common.app.app_id = "dev.shuangtian.Jianpu";

  // —— 图标两件套 ——
  //
  // 两份素材不是重复（见 `st/app/app_icon.hpp`）：
  //   PNG 给窗口系统（`WM_SETICON` 只收位图，尺寸由系统给 16/32/48 缩放）；
  //   SVG 给自绘标题栏（200% DPI 下要重新光栅化，位图会糊）。
  // 两者必须是**同一记号**，否则用户看到“两个东西”。
  //
  // ⚠ 注册必须早于首帧：`svg_registry()` 是显式装载的（无静态初始化器），
  // `TitleBar` 只在重绘时取图形——晚一步不报错，只表现为图标不出现。
  st::app::icon::attach_png(common.app.window_icon_png,
                            b::embed<"apps/jianpu/assets/jianpu-icon.png">());
  st::app::icon::register_svg("jianpu-logo",
                              b::embed<"apps/jianpu/assets/jianpu-logo.svg">());

  st::app::Application app("jianpu", "0.1.0", common.app);

  auto state = std::make_shared<AppState>();
  auto handles = state->handles;
  reset_score_from_embed(*state);

  auto driver = std::make_unique<Driver>(state);
  driver->set_id("root");

  // —— 工具栏 ——
  auto toolbar = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
  toolbar->set_id("toolbar");
  toolbar->style().padding = st::math::Insets::all(10.0f);
  toolbar->style().gap = 8.0f;

  {
    auto button = std::make_unique<st::ui::Button>("▶ 播放");
    button->set_id("btn-play");
    handles->play_button = button.get();
    button->on_click = [state] {
      if (state->player.playing()) {
        state->player.pause();
        state->status = "已暂停";
        if (state->handles->score_view != nullptr) state->handles->score_view->set_animating(false);
        flush_texts(*state);
        return;
      }
      if (const auto status = state->player.play(); !status) {
        state->status = std::format("播放失败：{}", status.error().message);
      } else {
        const auto backend = state->player.audio_backend();
        state->status =
            backend.empty() ? "播放中（无音频设备，仅高亮跟随）" : std::format("播放中（{}）", backend);
        // **立即**打开续帧：不靠 `on_time_advance`（它只在已有续帧时才被调）。
        if (state->handles->score_view != nullptr) state->handles->score_view->set_animating(true);
      }
      flush_texts(*state);
    };
    toolbar->add_child(std::move(button));
  }
  {
    auto button = std::make_unique<st::ui::Button>("■ 停止", st::ui::Variant::Neutral);
    button->set_id("btn-stop");
    button->on_click = [state] {
      state->player.stop();
      state->status = "已停止";
      if (state->handles->score_view != nullptr) state->handles->score_view->set_animating(false);
      flush_texts(*state);
    };
    toolbar->add_child(std::move(button));
  }
  {
    auto button = std::make_unique<st::ui::Button>("⤓ 导出视频", st::ui::Variant::Neutral);
    button->set_id("btn-export");
    button->on_click = [state, tasks = &app.tasks()] {
      if (state->exporting.load()) {
        state->status = "已经在导出中";
        flush_texts(*state);
        return;
      }
      if (!video_export_available()) {
        state->status = "未找到 ffmpeg，无法导出视频";
        flush_texts(*state);
        return;
      }
      state->exporting.store(true);
      state->export_done.store(false);
      state->export_frame.store(0);
      state->export_total.store(0);
      state->status = "开始导出…";
      if (state->handles->score_view != nullptr) state->handles->score_view->set_animating(true);
      flush_texts(*state);
      VideoExportOptions options{};
      options.width = 1280;
      options.height = 720;
      options.fps = 30;
      const Score score = state->score;
      const std::string output = st::fs::join(st::fs::temp_dir(), "jianpu-export.mp4");
      // 后台导出：用框架的 `run_async`（`std::jthread`，RAII 自动 join），
      // **不用**裸 `std::thread` + `detach()`（CONVENTIONS L9 禁）：
      // detach 的线程在应用退出时还在写 `state`——而 `state` 是
      // `shared_ptr`，看着“不会悬空”，实际上退出时后台还在跑导出、
      // 进程已经开始拆全局对象，崩溃堆栈会指到无关的地方。
      //
      // 进度怎么回到界面（这是本应用最容易写错的一处）：
      // 不能只靠“界面自己续帧把原子量搬上来”——实测那样只能跑一百多帧就断
      // （`metrics.frames` 不再增长），而后台线程其实仍在正常干活（mp4 完整落盘）。
      // 正确做法是**把界面更新作为任务投回主线程**：`Tasks::post_ui` 的积压在
      // 每帧 `tick()` 开头都会被泵一次（`app.cpp` 的 `tasks.pump()`），
      // 所以它的执行不依赖“上一帧有没有人物脏”。
      (void)tasks->run_async([state, score, options, output, tasks](std::stop_token) {
        const auto result = export_video(
            score, options, output, [state, tasks](int frame, int total) {
              // 每 10 帧投一次（每帧投会变成几万次队列操作）。
              if (frame % 10 != 0 && frame != total) return;
              tasks->post_ui([state, frame, total] {
                if (auto* bar = state->handles->progress; bar != nullptr && total > 0) {
                  bar->set_value(static_cast<float>(frame) / static_cast<float>(total));
                }
                state->status = std::format("导出中 {}/{} 帧", frame, total);
                flush_texts(*state);
              });
            });
        std::string message;
        if (result) {
          message = result->warning.empty()
                        ? std::format("导出完成：{} 帧 / {:.1f} 秒 → {}", result->frames,
                                      result->seconds, result->output)
                        : std::format("导出完成（{}）→ {}", result->warning, result->output);
        } else {
          message = std::format("导出失败：{}", result.error().message);
        }
        tasks->post_ui([state, message] {
          state->status = message;
          state->exporting.store(false);
          if (auto* bar = state->handles->progress; bar != nullptr) bar->set_value(0.0f);
          if (auto* view = state->handles->score_view; view != nullptr) {
            view->set_animating(false);
          }
          flush_texts(*state);
        });
      });
    };
    toolbar->add_child(std::move(button));
  }
  {
    auto position = std::make_unique<st::ui::Text>("0:00 / 0:00");
    position->set_id("position");
    handles->position_text = position.get();
    toolbar->add_child(std::move(position));
  }
  driver->add_child(std::move(toolbar));

  // —— 主体：左谱面（可滚动）+ 右侧栏 ——
  auto body = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
  body->set_id("body");
  body->style().grow = true;
  body->style().gap = 0.0f;

  auto view = std::make_unique<ScoreView>();
  view->set_id("score-view");
  view->set_score(state->score);
  view->set_on_note_clicked([state](std::size_t index) {
    // 回调只在**真的点中音符**时触发（点空白处不会进来），
    // 所以这里不需要再判 `index >= note_count`。
    state->player.pause();
    state->player.seek_to_note(index);
    if (auto* sv = state->handles->score_view; sv != nullptr) {
      sv->set_current(index);
      sv->follow_cursor();
    }
    state->status = std::format("跳到第 {} 个音", index + 1);
    flush_texts(*state);
  });
  state->handles->score_view = view.get();
  // **不要包 `ScrollView`**：`ScoreView` 自己就管滚动（自己维护 `scroll_`、
  // 自己处理 `Wheel` 事件、自己按内容高算 `max_scroll`）。
  //
  // 两层滚动的实际后果：外层的 `ScrollView` 先吃掉 `Wheel`，于是
  // 内层的 `score_` 永远收不到——鼠标滚轮/触控板**完全没反应**。
  // 而且两层各自的可滚高度还会互相干扰（外层以为内容只有一屏）。
  view->style().grow = true;
  body->add_child(std::move(view));

  auto sidebar = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  sidebar->set_id("sidebar");
  sidebar->style().width = kSidebarWidth;
  sidebar->style().padding = st::math::Insets::all(14.0f);
  sidebar->style().gap = 10.0f;

  auto heading = std::make_unique<st::ui::Heading>("播放参数", 3);
  sidebar->add_child(std::move(heading));

  // 曲谱选择（下拉）：切歌时停播、重谱面、重对齐 BPM 与侧栏信息。
  {
    auto label = std::make_unique<st::ui::Text>("曲谱");
    sidebar->add_child(std::move(label));
    auto select = std::make_unique<st::ui::Select>();
    select->set_id("song-select");
    select->style().width = kSidebarWidth - 28.0f;
    select->set_placeholder("选择曲谱…");
    for (int i = 0; i < kSongCount; ++i) {
      select->add_option(std::to_string(i), kSongs[i].label);
    }
    select->set_selected_index(static_cast<std::size_t>(state->song_index));
    // 面板是叠加层：挂到 UiRoot 上（不占内容布局、事件优先命中）。
    select->overlay_host = [&app](std::unique_ptr<st::ui::Element> panel) {
      app.root().add_overlay(std::move(panel), st::ui::OverlayLayout::FillViewport);
    };
    select->overlay_remove = [&app](st::ui::Element* panel) { app.root().remove_overlay(panel); };
    select->on_change = [state](std::string_view value) {
      int index = 0;
      try {
        index = std::stoi(std::string(value));
      } catch (...) {
        index = 0;
      }
      load_song(*state, index);
      flush_texts(*state);
    };
    sidebar->add_child(std::move(select));
  }

  {
    auto label = std::make_unique<st::ui::Text>(
        std::format("速度 {:.0f} BPM", state->player.options().bpm));
    label->set_id("bpm-label");
    handles->bpm_label = label.get();
    sidebar->add_child(std::move(label));
    auto slider = std::make_unique<st::ui::Slider>(
        static_cast<float>((state->player.options().bpm - 40.0) / 200.0));
    slider->set_id("bpm-slider");
    handles->bpm_slider = slider.get();
    slider->on_change = [state](float value) {
      const double bpm = 40.0 + static_cast<double>(std::clamp(value, 0.0f, 1.0f)) * 200.0;
      state->player.set_bpm(bpm);
      state->status = std::format("速度 {:.0f} BPM", bpm);
      flush_texts(*state);
    };
    sidebar->add_child(std::move(slider));
  }

  {
    auto label = std::make_unique<st::ui::Text>("音色");
    sidebar->add_child(std::move(label));
    auto segmented = std::make_unique<st::ui::SegmentedControl>();
    segmented->set_id("tone");
    segmented->set_options({"陶笛", "正弦", "三角", "拨弦"});
    segmented->set_index(0, false);
    segmented->on_change = [state](int index) {
      const st::media::synth::Tone tones[4] = {
          st::media::synth::Tone::Ocarina, st::media::synth::Tone::Sine,
          st::media::synth::Tone::Triangle, st::media::synth::Tone::Pluck};
      state->player.set_tone(tones[std::clamp(index, 0, 3)]);
      state->status =
          std::format("音色：{}", st::media::synth::to_string(state->player.options().tone));
    };
    sidebar->add_child(std::move(segmented));
  }

  {
    auto label = std::make_unique<st::ui::Text>("移调 +0 半音");
    label->set_id("transpose-label");
    handles->transpose_label = label.get();
    sidebar->add_child(std::move(label));
    auto slider = std::make_unique<st::ui::Slider>(0.5f);
    slider->set_id("transpose-slider");
    slider->on_change = [state](float value) {
      const int semitones =
          static_cast<int>(std::lround((std::clamp(value, 0.0f, 1.0f) - 0.5f) * 24.0f));
      state->player.set_transpose(semitones);
      state->status = std::format("移调 {:+d} 半音", semitones);
      flush_texts(*state);
    };
    sidebar->add_child(std::move(slider));
  }

  {
    auto label = std::make_unique<st::ui::Text>(
        std::format("音量 {:.0f}%", state->player.options().volume * 100.0f));
    label->set_id("volume-label");
    handles->volume_label = label.get();
    sidebar->add_child(std::move(label));
    auto slider = std::make_unique<st::ui::Slider>(state->player.options().volume);
    slider->set_id("volume-slider");
    slider->on_change = [state](float value) {
      state->player.set_volume(value);
      state->status = std::format("音量 {:.0f}%", value * 100.0f);
      flush_texts(*state);
    };
    sidebar->add_child(std::move(slider));
  }

  {
    auto row = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
    row->style().gap = 8.0f;
    auto label = std::make_unique<st::ui::Text>("节拍器");
    row->add_child(std::move(label));
    auto toggle = std::make_unique<st::ui::Switch>();
    toggle->set_id("metronome");
    toggle->on_change = [state](bool on) {
      state->player.set_metronome(on);
      state->status = on ? "节拍器开" : "节拍器关";
    };
    row->add_child(std::move(toggle));
    sidebar->add_child(std::move(row));
  }
  {
    auto row = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
    row->style().gap = 8.0f;
    auto label = std::make_unique<st::ui::Text>("循环");
    row->add_child(std::move(label));
    auto toggle = std::make_unique<st::ui::Switch>();
    toggle->set_id("loop");
    toggle->on_change = [state](bool on) {
      state->player.set_loop(on);
      state->status = on ? "循环开" : "循环关";
    };
    row->add_child(std::move(toggle));
    sidebar->add_child(std::move(row));
  }
  {
    auto label = std::make_unique<st::ui::Text>("歌词");
    sidebar->add_child(std::move(label));
    auto segmented = std::make_unique<st::ui::SegmentedControl>();
    segmented->set_id("lyrics");
    segmented->set_options({"关", "一段", "两段"});
    segmented->set_index(2, false);
    segmented->on_change = [state](int index) {
      if (state->handles->score_view != nullptr) state->handles->score_view->set_lyric_verses(index);
    };
    sidebar->add_child(std::move(segmented));
  }

  sidebar->add_child(std::make_unique<st::ui::Divider>());
  {
    auto info = std::make_unique<st::ui::Text>(
        std::format("{}\n{} · {}\n{}", state->score.meta().title, state->score.meta().keynote,
                    state->score.meta().tag, state->score.meta().arranger));
    info->set_id("score-info");
    handles->score_info = info.get();
    sidebar->add_child(std::move(info));
  }
  body->add_child(std::move(sidebar));
  driver->add_child(std::move(body));

  // —— 状态栏 ——
  {
    auto bar = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
    bar->set_id("status-bar");
    bar->style().padding = st::math::Insets::all(10.0f);
    bar->style().gap = 12.0f;
    auto status = std::make_unique<st::ui::Text>(state->status);
    status->set_id("status");
    handles->status_text = status.get();
    bar->add_child(std::move(status));
    auto progress = std::make_unique<st::ui::ProgressBar>(0.0f);
    progress->set_id("export-progress");
    progress->style().width = 180.0f;
    handles->progress = progress.get();
    bar->add_child(std::move(progress));
    driver->add_child(std::move(bar));
  }

  // —— 窗口外框（自绘标题栏） ——
  //
  // 为何要包一层 `WindowFrame`：本应用自己的品牌标记 + 标题栏控钮（最小化/
  // 最大化/关闭）都由它托管。不包就用系统默认框：能跑，但看不到自己那枚图标，
  // 而且高 DPI 下标题栏与内容区字体不一致（两个坐标系）。
  // 构造参数是**窗口标题**（当前打开的对象），不是应用名——应用名走 `set_brand`。
  // 本应用没有“打开文件”概念，谱面是内置的，所以标题留空。
  auto frame = std::make_unique<st::ui::WindowFrame>("");
  frame->set_id("window-frame");
  // 控件接管窗控动作（拖动/最小化/关闭）必须交出 Application：
  // 不接就是一个“点不动”的标题栏。
  frame->set_window_control(&app);
  if (auto* title_bar = frame->title_bar(); title_bar != nullptr) {
    title_bar->set_id("titlebar");
    // 品牌标记 = 我们自己的 SVG 记号（`svg:` 前缀不能省，否则会被当成内置名查、
    // 查不到就静默不画）。
    st::app::icon::apply_brand(title_bar, "jianpu-logo");
    title_bar->set_brand("动态简谱");
    // 标题槽写当前曲谱名（随切歌刷新：`sync_song_texts`）。
    title_bar->set_title(state->score.meta().title);
    handles->title_bar = title_bar;
  }
  if (frame->content() != nullptr) frame->content()->add_child(std::move(driver));

  auto outcome = app.run(std::move(frame));
  if (!outcome) {
    std::fprintf(stderr, "运行失败: %s\n", outcome.error().to_string().c_str());
    return 1;
  }
  return *outcome;
}

ST_MAIN(run_app)
