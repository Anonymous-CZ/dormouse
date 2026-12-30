// 侧栏导航：页面入口（含计划角标、唤醒已布防提示点）。
#include "gui/pages.h"

#include <cstdio>
#include <vector>

#include "device_auth.h"
#include "gui/program_host.h"
#include "scheduler.h"

namespace gui {

namespace {

constexpr float kNavIconBox = 22.0f;
constexpr float kNavIconSize = 16.0f;
constexpr float kNavContentInset = 14.0f;
constexpr float kNavIconTextGap = 12.0f;
constexpr float kNavSelectedBarInset = 3.0f;

struct NavItem {
  const char* label = "";
  const char* icon = nullptr;
  Cmd cmd = CMD_NONE;
  Page page = Page::Home;
  float icon_size = kNavIconSize;  // 个别图标需不超过旁边文字时单独调小
};

const NavItem kNavItems[] = {
    {"主页", icons::HOME, CMD_NAV_HOME, Page::Home},
    {"计划", icons::PLANS, CMD_NAV_PLANS, Page::Plans},
    {"唤醒", icons::WAKE, CMD_NAV_WAKE, Page::Wake},
    {"软件", icons::APP, CMD_NAV_PROGRAMS, Page::Programs},
    {"屏幕", icons::MONITOR_COG, CMD_NAV_DISPLAY, Page::Display, 13.0f},
    {"音量", icons::VOLUME, CMD_NAV_VOLUME, Page::Volume},
    // 3.20.0：性能监控（实时占用 / 温度 / 风扇 + 占用前三 + 高温守卫设置）。
    {"性能监控", icons::METRICS, CMD_NAV_METRICS, Page::Metrics},
    // 3.23.0：截图（抓屏 / 标注 / 贴图 + 全部截图配置项）。
    {"截图", icons::SCREENSHOT, CMD_NAV_SCREENSHOT, Page::Screenshot},
    // 3.43.0：数据（核心指标概览 + 近期活动 + 今日按键热力分布）。默认开，可在设置页关闭。
    {"数据", icons::KEYBOARD, CMD_NAV_KEYBOARD, Page::Keyboard},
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

}  // namespace

void draw_page_nav(FrameContext& fc, const UiState& st) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  void* gfx = fc.gfx();

  // 侧栏底
  fill_rect(gfx, RectF(0, kTitlebarH, l.nav_w, l.y + l.h + 20 - kTitlebarH), p.bg_mica);

  const Page current = fc.state().page;

  float y = kTitlebarH + 24;
  for (const auto& item : kNavItems) {
    // 「性能监控」是可选页面（设置页里的「性能监控页」开关，默认关）：关着时整条入口不画，
    // 侧栏自然上提补位（continue 在 y += 48 之前，后面的项不会留空行）。
    if (item.page == Page::Metrics && !st.metrics.metrics_enabled) continue;
    // 「数据」同为可选页面（设置页的「数据页」开关，默认开）：关着时整条入口不画。
    if (item.page == Page::Keyboard && !st.keyboard.enabled) continue;
    RectF r(6, y, l.nav_w - 12, 40);
    fc.register_hit(r, item.cmd);

    const bool selected = (current == item.page);
    if (selected) {
      fill_rounded_safe(gfx, r, p.control_alt, 4);
      // 左侧选中指示条
      // 与图标留出独立间距，避免高亮条和图标、文字挤成一组。
      fill_rounded_safe(gfx, RectF(r.x + kNavSelectedBarInset, r.y + 10, 3, 20), p.accent, 1.5f);
    } else if (fc.hover_id() == item.cmd) {
      fill_rounded_safe(gfx, r, p.control_hover, 4);
    }

    const float icon_x = r.x + kNavContentInset + kNavIconBox / 2.0f;
    draw_icon(gfx, item.icon, icon_x, r.y + r.h / 2, item.icon_size,
              selected ? p.accent : p.text_secondary, 1.75f);

    {
      draw_text(gfx, item.label, r.x + kNavContentInset + kNavIconBox + kNavIconTextGap, r.y, 0,
                selected ? p.text_primary : p.text_secondary, true, r.h);

      // 计划角标：待执行计划数（**两类来源合计** —— 电源计划从本帧快照数，
      // 软件计划读 program_host 维护的原子计数，那里在每次增删改后重算，
      // 避免在这里每帧抢一次程序托管的锁）。
      if (item.page == Page::Plans) {
        const int active = power_active_count(fc.schedules()) +
                           st.programs.active_schedule_count.load(std::memory_order_relaxed);
        if (active > 0) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "%d", active);
          const float tw = measure_text(buf, 5);
          draw_chip(gfx, RectF(r.x + r.w - tw - 20, r.y + 11, tw + 12, 18),
                    Chip{buf, Tone::Accent});
        }
      }
      // 唤醒页提示点：已布防
      if (item.page == Page::Wake && fc.wake()) {
        fill_rounded_safe(gfx, RectF(r.x + r.w - 22, r.y + 14, 8, 8), p.caution, 4);
      }
    }
    y += 48;
  }
}

}  // namespace gui
