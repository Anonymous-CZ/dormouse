// 侧栏导航：折叠按钮 + 页面入口（含计划中心角标、唤醒已布防提示点）。
#include "gui/pages.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "device_auth.h"
#include "gui/program_host.h"
#include "scheduler.h"

namespace gui {

namespace {

struct NavItem {
  const char* label = "";
  const char* icon = nullptr;
  Cmd cmd = CMD_NONE;
  Page page = Page::Home;
};

const NavItem kNavItems[] = {
    {"主页", icons::HOME, CMD_NAV_HOME, Page::Home},
    // 3.14.0：原「计划」页升级为「计划中心」（电源计划 + 软件计划统一管理）。
    {"计划中心", icons::PLANS, CMD_NAV_PLANS, Page::Plans},
    {"唤醒", icons::WAKE, CMD_NAV_WAKE, Page::Wake},
    {"软件控制", icons::SHIELD, CMD_NAV_PROGRAMS, Page::Programs},
    {"显示与音量", icons::VOLUME, CMD_NAV_DISPLAY, Page::Display},
    // 3.20.0：性能监控（实时占用 / 温度 / 风扇 + 占用前三 + 高温守卫设置）。
    {"性能监控", icons::METRICS, CMD_NAV_METRICS, Page::Metrics},
    // 3.23.0：截图（抓屏 / 标注 / 贴图 + 全部截图配置项）。
    {"截图", icons::SCREENSHOT, CMD_NAV_SCREENSHOT, Page::Screenshot},
    {"设置", icons::SETTINGS, CMD_NAV_SETTINGS, Page::Settings},
};

// 待执行计划数（scheduled / armed）
int power_active_count(const std::vector<scheduler::ScheduleOut>& snap) {
  int n = 0;
  for (const auto& s : snap) {
    if (s.status == "scheduled" || s.status == "armed") ++n;
  }
  return n;
}

float nav_item_y(Page page, bool metrics_enabled) {
  float y = kWindowChromeH + 72.0f;
  for (const auto& item : kNavItems) {
    if (item.page == Page::Metrics && !metrics_enabled) continue;
    if (item.page == page) return y;
    y += 48.0f;
  }
  return -1.0f;
}

float ease_out_cubic(float t) {
  const float clamped = std::clamp(t, 0.0f, 1.0f);
  const float inverse = 1.0f - clamped;
  return 1.0f - inverse * inverse * inverse;
}

}  // namespace

void draw_page_nav(FrameContext& fc, const UiState& st) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  render::Canvas* canvas = fc.canvas();
  const auto cr = [](const RectF& r) {
    return render::CanvasRect(r.x, r.y, r.w, r.h);
  };

  // 侧栏底
  canvas->fill_rect(cr(RectF(0, kWindowChromeH, l.nav_w,
                            l.y + l.h + 20.0f - kWindowChromeH)), p.bg_mica);

  // 折叠按钮（先画图标再叠 hover 底色，与既有观感一致）
  RectF btn(12, kWindowChromeH + 16.0f, 32, 32);
  fc.register_hit(btn, CMD_NAV_TOGGLE);
  canvas->draw_icon(icons::MENU, btn.x + 16, btn.y + 16, 18, p.text_primary);
  if (fc.hover_id() == CMD_NAV_TOGGLE) {
    canvas->fill_rounded_rect(cr(btn), p.control_hover, 4);
  }

  const bool collapsed = fc.state().nav_collapsed;
  const Page current = fc.state().page;
  const int64_t transition_left = st.page_transition_until_ms - now_ms();
  const bool transition_active = st.settings.animations && transition_left > 0 && st.page_transition_from != current;
  const float transition_t =
      transition_active
          ? ease_out_cubic(1.0f - static_cast<float>(transition_left) / 280.0f)
          : 1.0f;

  // 选中背景沿导航行滑动，文字和命中区域保持原位。短暂状态只在换页时存在，
  // 不会把侧栏变成常驻动画或增加空闲重绘。
  if (transition_active) {
    float from_y = nav_item_y(st.page_transition_from, st.metrics.metrics_enabled);
    const float to_y = nav_item_y(current, st.metrics.metrics_enabled);
    if (from_y < 0.0f) from_y = to_y;
    if (to_y >= 0.0f) {
      const float y_now = from_y + (to_y - from_y) * transition_t;
      const RectF moving(8.0f, y_now, l.nav_w - 16.0f, 40.0f);
      canvas->fill_rounded_rect(cr(moving), p.control_alt, 8.0f);
      canvas->fill_rounded_rect(cr(RectF(moving.x, moving.y + 8.0f, 3.0f, 24.0f)), p.accent,
                                1.5f);
    }
  }

  float y = kWindowChromeH + 72.0f;
  for (const auto& item : kNavItems) {
    // 「性能监控」是可选页面（设置页里的「性能监控页」开关，默认关）：关着时整条入口不画，
    // 侧栏自然上提补位（continue 在 y += 48 之前，后面的项不会留空行）。
    if (item.page == Page::Metrics && !st.metrics.metrics_enabled) continue;
    RectF r(8, y, l.nav_w - 16, 40);
    fc.register_hit(r, item.cmd);

    const bool selected = (current == item.page);
    if (selected && !transition_active) {
      canvas->fill_rounded_rect(cr(r), p.control_alt, 8);
      // 左侧选中指示条
      canvas->fill_rounded_rect(cr(RectF(r.x, r.y + 8, 3, 24)), p.accent, 1.5f);
    } else if (fc.hover_id() == item.cmd) {
      canvas->fill_rounded_rect(cr(r), p.control_hover, 8);
    }

    const float icon_x = collapsed ? r.x + r.w / 2 : r.x + 22;
    canvas->draw_icon(item.icon, icon_x, r.y + r.h / 2, 20,
                      selected ? p.accent : p.text_secondary);

    if (!collapsed) {
      canvas->draw_text(item.label, r.x + 58, r.y, render::FontRole::Body,
                        selected ? p.text_primary : p.text_secondary, true, r.h);

      // 计划中心角标：待执行计划数（**两类来源合计** —— 电源计划从本帧快照数，
      // 软件计划读 program_host 维护的原子计数，那里在每次增删改后重算，
      // 避免在这里每帧抢一次程序托管的锁）。
      if (item.page == Page::Plans) {
        const int active = power_active_count(fc.schedules()) +
                           st.programs.active_schedule_count.load(std::memory_order_relaxed);
        if (active > 0) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "%d", active);
          const float tw = canvas->measure_text(buf, render::FontRole::Small).width;
          const RectF chip_rect(r.x + r.w - tw - 20, r.y + 11, tw + 12, 18);
          canvas->fill_rounded_rect(cr(chip_rect), p.tone_soft(Tone::Accent),
                                    chip_rect.h / 2);
          canvas->draw_text(buf, chip_rect.x + 10, chip_rect.y, render::FontRole::Small,
                            p.tone_fg(Tone::Accent), true, chip_rect.h);
        }
      }
      // 唤醒页提示点：已布防
      if (item.page == Page::Wake && fc.wake()) {
        canvas->fill_rounded_rect(cr(RectF(r.x + r.w - 22, r.y + 14, 8, 8)), p.caution, 4);
      }
    }
    y += 48;
  }
}

}  // namespace gui
