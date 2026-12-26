// 每帧绘制上下文。
//
// 承担三件事：
//   1) 把「绘制目标 / 布局 / 命中表」打包，页面模块不再依赖一堆全局变量；
//   2) 把每帧要取的数据（计划快照、唤醒定时器、设备身份、云端状态、休眠能力）
//      做成懒加载缓存 —— 原先同一帧内 app->snapshot() 被调用 2~4 次、
//      identity()/cloud_state() 各 2 次，每次都是完整拷贝或加锁争抢；
//   3) 顺带让同一帧内各区域看到的数据保持一致（原先若中途被云端指令改动，
//      一帧内上下半屏可能显示不同数据）。
//
// 生命周期严格限制在 on_paint 的栈上：绝不可存成全局或静态，
// 否则命令处理（如撤销唤醒）之后会读到上一帧的过期快照。
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "device_auth.h"
#include "gui/render/canvas.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/ui_state.h"
#include "gui/widgets.h"
#include "power.h"
#include "scheduler.h"
#include "wake_keepawake.h"

// GDI+ 前置声明：本头文件不扩散 gdiplus（与 widgets.h 的 void* 约定一致）
namespace Gdiplus {
class Graphics;
}

namespace gui {

// 内容区布局（未滚动的窗口客户区坐标系）
struct Layout {
  float x = 0, y = 0, w = 0, h = 0;  // 内容区
  float nav_w = 0;                   // 侧栏宽度
};

// 依据当前窗口尺寸与侧栏折叠状态计算布局。
// client_w / client_h 必须是「逻辑单位」客户区尺寸（物理像素 / scale），
// 由 window.cpp 在 on_paint 里把 GetClientRect 的物理像素换算后传入。
// 布局常量（kWindowW / kNavW / kContentPadX …）均以 96-DPI 逻辑单位书写，
// 全程不参与物理像素，缩放完全交给 GDI+ 世界变换。
inline Layout current_layout(float client_w_logical, float client_h_logical,
                             bool nav_collapsed) {
  Layout l;
  l.nav_w = static_cast<float>(nav_collapsed ? kNavCollapsedW : kNavW);
  l.x = l.nav_w + kContentPadX;
  l.y = kContentPadTop;
  l.w = client_w_logical - l.x - kContentPadX;
  l.h = client_h_logical - l.y - kContentPadBottom;
  return l;
}

// 命中目标：矩形 + 命令 ID + 可选悬浮提示文案。
//
// tooltip 必须跟着「目标」而不是跟着「命令 ID」走：软件控制页的整行卡片与行内「编辑」
// 按钮注册的是同一个 Cmd（kProgramRowSlotSelect），若绘制提示时按 hover_id 反查矩形，
// 会拿到错误的那个。随目标携带则矩形与绘制天然同源，不会错位。
struct HitTarget {
  RectF rect;
  Cmd id = CMD_NONE;
  std::string tooltip;  // 空 = 该目标无提示
};

// 命中表：每帧重建。
// hit_test 反向遍历 → 后注册的优先，因此「绘制顺序即命中优先级」。
// 约定绘制顺序：导航 → 页面 → 滚动条 → 对话框 → Toast（对话框与 Toast 覆盖在页面之上）。
class HitRegistry {
 public:
  void clear() { targets_.clear(); }
  void reserve(std::size_t n) { targets_.reserve(n); }
  void add(const RectF& rect, Cmd id, std::string tooltip = {}) {
    targets_.push_back(HitTarget{rect, id, std::move(tooltip)});
  }

  Cmd hit_test(float px, float py) const {
    const HitTarget* t = hit_target(px, py);
    return t ? t->id : CMD_NONE;
  }

  // 当前目标数。仅供「每帧重建」这条契约自检用（--paint-stress 会把连续多帧的目标数打出来：
  // 一旦不再每帧清空，它会随帧数线性增长，并带来「鼠标不在按钮上也能点中」的错位）。
  std::size_t size() const { return targets_.size(); }

  // 命中目标的完整信息（含提示文案与矩形）。
  // 返回的指针指向本帧命中表内部元素：只可在「本帧命中表仍有效」的窗口内读取
  // （window.cpp 在 WM_MOUSEMOVE 里读取并把文案/矩形拷贝进 UiState），不得跨帧保存。
  const HitTarget* hit_target(float px, float py) const {
    for (auto it = targets_.rbegin(); it != targets_.rend(); ++it) {
      if (it->rect.contains(px, py)) return &*it;
    }
    return nullptr;
  }

 private:
  std::vector<HitTarget> targets_;
};

class FrameContext {
 public:
  // hits：帧间共享的命中表（on_paint 每帧清空重建，鼠标事件在两帧之间查询）。
  FrameContext(Gdiplus::Graphics* gfx, scheduler::SchedulerApp* app, const UiState& st,
               HitRegistry& hits, const Layout& base, float client_w, float client_h,
               void* canvas_hdc = nullptr, int canvas_width = 0, int canvas_height = 0,
               float canvas_scale = 1.0f)
      : gfx_(gfx),
        app_(app),
        state_(&st),
        hits_(&hits),
        layout_(base),
        client_w_(client_w),
        client_h_(client_h),
        canvas_hdc_(canvas_hdc),
        canvas_width_(canvas_width),
        canvas_height_(canvas_height),
        canvas_scale_(canvas_scale) {
    content_clip_ = RectF(base.x, base.y, base.w, base.h);
  }

  Gdiplus::Graphics* gfx() const { return gfx_; }

  // 设置页和性能页默认使用 Direct2D/DirectWrite，初始化失败自动回退 GDI+。
  // 其它窗口保持 GDI+，避免把轻量弹窗和离屏截图一起引入 D2D 设备生命周期。
  render::Canvas* canvas() const {
    if (!canvas_) {
      if ((state_->page == Page::Settings || state_->page == Page::Metrics) &&
          canvas_hdc_ != nullptr) {
        canvas_ = render::make_d2d_canvas(canvas_hdc_, canvas_width_, canvas_height_,
                                          canvas_scale_);
        if (!canvas_ || !canvas_->valid()) canvas_.reset();
      }
      if (!canvas_) canvas_ = render::make_gdi_canvas(gfx_);
    }
    return canvas_.get();
  }
  const Layout& layout() const { return layout_; }
  Layout& layout() { return layout_; }
  // 整个客户区尺寸（对话框与 Toast 需相对整窗定位，内容区布局不含侧栏）
  float client_w() const { return client_w_; }
  float client_h() const { return client_h_; }
  const Palette& palette() const { return current_palette(); }
  const UiState& state() const { return *state_; }

  // 当前鼠标悬停的命令 ID（由 window.cpp 在 WM_MOUSEMOVE 里写入 UiState；
  // 模态对话框打开时已在那里被屏蔽为 CMD_NONE）。
  //
  // 快捷面板这类「第二个窗口」有自己的命中表与 hover 状态，不能借用 UiState::hover_id
  // （那是主窗口那一帧的产物）。面板绘制前调 set_hover_id 覆盖，于是 draw_command_button
  // 等复用控件一行不用改就能正确高亮；不调用覆盖时行为与从前完全一致。
  Cmd hover_id() const { return has_hover_override_ ? hover_override_ : state_->hover_id; }
  Cmd pressed_id() const { return state_->pressed_id; }
  void set_hover_id(Cmd id) {
    hover_override_ = id;
    has_hover_override_ = true;
  }

  void register_hit(const RectF& rect, Cmd id, std::string tooltip = {}) {
    hits_->add(rect, id, std::move(tooltip));
  }
  Cmd hit_test(float px, float py) const { return hits_->hit_test(px, py); }

  // 内容可视区（未滚动的窗口客户区坐标系）。子控件（EDIT）不参与 GDI+ 裁剪，
  // 需自行判断是否在可视区内，避免滚动时飘到卡片外面。
  // 默认取整个内容区；需要裁剪时由 on_paint 收窄。
  const RectF& content_clip() const { return content_clip_; }
  void set_content_clip(const RectF& r) { content_clip_ = r; }

  // ── 每帧只取一次的数据（懒加载） ──

  const std::vector<scheduler::ScheduleOut>& schedules() const {
    if (!schedules_cached_) {
      schedules_ = app_ ? app_->snapshot() : std::vector<scheduler::ScheduleOut>{};
      schedules_cached_ = true;
    }
    return schedules_;
  }

  // 当前唤醒定时器信息：(due_at_ms, schedule_id)。只回答「有没有布防、最近一条什么时候」，
  // 需要重复方式等信息时用 wake_status()。
  std::optional<std::pair<int64_t, std::string>> wake() const {
    if (!wake_cached_) {
      wake_ = app_ ? app_->wake_info() : std::nullopt;
      wake_cached_ = true;
    }
    return wake_;
  }

  // 最近一条已布防唤醒的完整信息（含重复方式）。多定时器并存后唤醒页状态条展示的是
  // 「最近一条」，它的重复徽章只能从这里取 —— 不再有全局生效态可读。
  const std::optional<scheduler::WakeStatus>& wake_status() const {
    if (!wake_status_cached_) {
      wake_status_ = app_ ? app_->wake_status() : std::nullopt;
      wake_status_cached_ = true;
    }
    return wake_status_;
  }

  // 已布防唤醒条数（唤醒页「共 N 条」）。与 wake() 同款懒加载：同一帧内多处读取一致。
  int armed_wake_count() const {
    if (!armed_wake_cached_) {
      armed_wake_count_ = app_ ? app_->armed_wake_count() : 0;
      armed_wake_cached_ = true;
    }
    return armed_wake_count_;
  }

  // 「唤醒后保持清醒」窗口剩余秒数（0 = 未激活/已结束）。
  // 与 wake() 同款懒加载：同一帧内多处读取要看到同一份值（调度线程每 500ms 可能刚好把
  // 窗口切到已结束）。ceil 换算复用 wake_keepawake::remaining_seconds，避免页面里再写一份。
  int keep_awake_remaining_sec() const {
    if (!keep_awake_cached_) {
      keep_awake_until_ = app_ ? app_->keep_awake_until_ms() : std::nullopt;
      keep_awake_cached_ = true;
    }
    if (!keep_awake_until_) return 0;
    return wake_keepawake::remaining_seconds(
        wake_keepawake::Window{true, *keep_awake_until_}, now_ms());
  }

  const device_auth::DeviceIdentity& identity() const {
    if (!identity_cached_) {
      identity_ = device_auth::identity();
      identity_cached_ = true;
    }
    return identity_;
  }

  device_auth::CloudState cloud_state() const {
    if (!cloud_state_cached_) {
      cloud_state_ = device_auth::cloud_state();
      cloud_state_cached_ = true;
    }
    return cloud_state_;
  }

  bool hibernate_allowed() const {
    if (!hibernate_allowed_cached_) {
      hibernate_allowed_ = power::hibernate_allowed();
      hibernate_allowed_cached_ = true;
    }
    return hibernate_allowed_;
  }

  // 调度器的修订号（3.14.0）。计划中心用它 + 软件计划的修订号判断「聚合缓存要不要重建」：
  // 两者都没变时，连一个字符串都不重拼。数值本身只用于比较，没有外部含义。
  uint64_t power_revision() const {
    if (!power_revision_cached_) {
      power_revision_ = app_ ? app_->revision() : 0;
      power_revision_cached_ = true;
    }
    return power_revision_;
  }

  // ── 软件计划相关快照（3.14.0 计划中心聚合用） ──
  // 一律「锁内拷贝纯数据 + 锁外使用」：st.programs 的容器由 UI 线程与云端线程共享，
  // 页面直接遍历它就会构成数据竞争（而且每次遍历都要抢那把 recursive_mutex）。
  const std::vector<program_store::ProgramProfile>& program_profiles() const {
    if (!program_profiles_cached_) {
      std::lock_guard<std::recursive_mutex> lock(state_->programs.mutex);
      program_profiles_ = state_->programs.store.profiles;
      program_profiles_cached_ = true;
    }
    return program_profiles_;
  }

  const std::vector<program_store::ProgramSchedule>& program_schedules() const {
    if (!program_schedules_cached_) {
      std::lock_guard<std::recursive_mutex> lock(state_->programs.mutex);
      program_schedules_ = state_->programs.store.schedules;
      program_schedules_cached_ = true;
    }
    return program_schedules_;
  }

  // 软件 id → 展示名（查不到返回空串，调用方负责回退文案）。
  std::string program_display_name(const std::string& program_id) const {
    for (const auto& profile : program_profiles()) {
      if (profile.id == program_id) return profile.name;
    }
    return {};
  }

 private:
  Gdiplus::Graphics* gfx_;
  mutable std::unique_ptr<render::Canvas> canvas_;
  scheduler::SchedulerApp* app_;
  const UiState* state_;
  HitRegistry* hits_;
  Layout layout_;
  RectF content_clip_;
  float client_w_ = 0;
  float client_h_ = 0;
  void* canvas_hdc_ = nullptr;
  int canvas_width_ = 0;
  int canvas_height_ = 0;
  float canvas_scale_ = 1.0f;
  Cmd hover_override_ = CMD_NONE;
  bool has_hover_override_ = false;

  mutable std::vector<scheduler::ScheduleOut> schedules_;
  mutable std::optional<std::pair<int64_t, std::string>> wake_;
  mutable std::optional<scheduler::WakeStatus> wake_status_;
  mutable int armed_wake_count_ = 0;
  mutable std::optional<int64_t> keep_awake_until_;
  mutable device_auth::DeviceIdentity identity_;
  mutable device_auth::CloudState cloud_state_ = device_auth::CloudState::Unknown;
  mutable bool hibernate_allowed_ = false;
  mutable bool schedules_cached_ = false;
  mutable bool wake_cached_ = false;
  mutable bool wake_status_cached_ = false;
  mutable bool armed_wake_cached_ = false;
  mutable bool keep_awake_cached_ = false;
  mutable bool identity_cached_ = false;
  mutable bool cloud_state_cached_ = false;
  mutable bool hibernate_allowed_cached_ = false;
  mutable uint64_t power_revision_ = 0;
  mutable bool power_revision_cached_ = false;
  mutable std::vector<program_store::ProgramProfile> program_profiles_;
  mutable std::vector<program_store::ProgramSchedule> program_schedules_;
  mutable bool program_profiles_cached_ = false;
  mutable bool program_schedules_cached_ = false;
};

// 从快照里挑出下一个待执行事件（scheduled / armed 中最早到期的）。
//
// 刻意保持为自由函数、由调用方自带快照：UI（主页 hero）、云端（心跳上报）、
// 托盘（tooltip）三个线程都会用它，而 FrameContext 严格属于 UI 线程的单帧，
// 塞进去会让另外两个线程触碰 UI 专属状态。
inline std::optional<scheduler::ScheduleOut> next_active_from(
    const std::vector<scheduler::ScheduleOut>& snap) {
  std::optional<scheduler::ScheduleOut> best;
  for (const auto& s : snap) {
    if (s.status != "scheduled" && s.status != "armed") continue;
    if (!best || s.due_at_ms < best->due_at_ms) best = s;
  }
  return best;
}

}  // namespace gui
