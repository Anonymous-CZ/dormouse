// 设置状态实现。
#include "gui/settings_host.h"

#include <cstring>

#include <windows.h>
#include <dwmapi.h>  // DwmSetWindowAttribute：暗色标题栏

#include "cloud_poll_config.h"
#include "config_store.h"
#include "gui/edit_fields.h"
#include "gui/hotkey_host.h"
#include "gui/screenshot_naming.h"
#include "gui/input_lock.h"
#include "gui/input_lock_math.h"
#include "keyboard_count.h"
#include "keyboard_heat_math.h"
#include "mouse_count.h"
#include "gui/overlays.h"
#include "gui/runtime.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "power_remind.h"
#include "sound_lock.h"
#include "sound_lock_math.h"
#include "wake_keepawake.h"

namespace gui::settings_host {

// ───────────────────────── 暗色标题栏（DWM 非客户区） ─────────────────────────

// 属性号只保证 Win10 20H1 / Win11 的 SDK 头里有定义，19 是 1809~1903 用的同一个属性的旧编号。
// 头文件缺失时自己补上，避免绑死某个 SDK 版本。
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1
#define DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1 19
#endif

namespace {

// UTF-8 → UTF-16（配置里的路径按 UTF-8 存，Win32 要宽字符）。
std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// 给一个窗口套用系统标题栏的深/浅色。
//
// 为什么必须做这件事：本程序的客户区是自绘 Fluent 风格（深色模式下整窗近黑），而标题栏由
// DWM 绘制，不告诉它就会一直是亮色 —— 「深色窗口 + 亮白标题栏」的割裂感正是用户反馈的问题。
// 刻意**不做缓存**：该调用幂等且开销极小（只在主题变化/建窗时发生），而缓存一旦与实际状态
// 脱节（DWM 重启、窗口重建、系统主题被其它程序改回）就会留下一个不再纠正的亮标题栏，
// 那种「偶发的、要重启程序才恢复」的 bug 比省下的几微秒贵得多。
void apply_dark_titlebar(HWND hwnd, bool dark) {
  const BOOL value = dark ? TRUE : FALSE;
  HRESULT hr = ::DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value,
                                       sizeof(value));
  if (FAILED(hr)) {
    // 老版 Win10（1809~1903）只认 19。
    hr = ::DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1, &value,
                                 sizeof(value));
    if (FAILED(hr)) return;
  }
  // 光设属性是不够的：它只更新 DWM 侧的窗口属性，**已经合成好的那帧不会自己重画**。
  // 实机表现（用户报的正是这一条）：切到深色/浅色后标题栏纹丝不动，最小化再还原
  // ——也就是 DWM 重建了窗口帧——才变过来。所以每次改完都必须主动催一次：
  //   SWP_FRAMECHANGED → 触发 WM_NCCALCSIZE，让 DWM 丢掉旧帧缓冲重建（位置/尺寸/层级不动）；
  //   RDW_FRAME|RDW_INVALIDATE → 把边框与客户区标脏，立刻重画。
  // 这两步放在同一个函数里，就不存在「某条主题变更路径忘了刷新标题栏」的可能。
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
}

// 把唤醒页「重复方式 + 定点时刻」这组**输入意图**写进已加载的配置树（调用方负责 load/save）。
// 3.10.0 起它不再是「当前生效的重复日程」—— 重复日程记在每条计划上（scheduler::Schedule::
// repeat），这两个键只决定「下次启动时唤醒页的选择器回填成什么」。
// 时刻键在非重复时也照旧写（空串或上次的 HH:MM）：配置文件是给人看的，留一个稳定的键位
// 比让用户猜「它什么时候会消失」更好，也让写入保持幂等（纯覆盖）。
void write_wake_repeat_keys(nlohmann::json& s, const UiState& st) {
  s["wakeRepeat"] = wake_repeat::to_str(wake_repeat::from_index(st.wake_repeat_sel));
  s["wakeRepeatAt"] = st.wake_at;
  // 3.14.0：唤醒页也能选「每周指定星期」与「重复次数」，这两项同样只是输入意图，
  // 一并落盘好让重启后回填成用户上次的设置（不写的话下次开机选择器回填成默认，看起来像丢了）。
  s["wakeRepeatWeekdays"] = static_cast<int>(st.wake_repeat_weekdays);
  s["wakeRepeatCount"] = st.wake_repeat_count;
}

}  // namespace

void apply_titlebar_theme() {
  // hwnd 取自跨线程共享的原子量：主题可能在窗口创建之前就被应用（settings_host::load），
  // 那时为空操作；窗口销毁后同样如此。
  const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed);
  if (!hwnd) return;
  apply_dark_titlebar(hwnd, current_is_dark());
}

void load(UiState& st) {
  const auto s = config_store::load_settings();
  st.settings.autostart = s.value("autostart", false);
  st.settings.minimize_to_tray = s.value("minimizeToTray", true);
  st.settings.remind = s.value("remindEnabled", true);
  // 执行前提醒：生效值必须写进 power_remind 的原子量 —— 调度线程读的是它（提前量窗口的判定
  // 在调度 tick 里做），只改 UiState 等于这个开关没接线。
  const int lead_sec = power_remind::normalize_lead_sec(
      s.value("remindSec", power_remind::kDefaultLeadSec));
  st.settings.remind_lead_text = std::to_string(lead_sec);
  power_remind::set_remind_enabled(st.settings.remind);
  power_remind::set_remind_lead_sec(lead_sec);
  const int poll_interval_sec = cloud_poll_config::normalize_interval_sec(
      s.value("cloudPollIntervalSec", cloud_poll_config::kDefaultIntervalSec));
  st.settings.cloud_poll_interval_text = std::to_string(poll_interval_sec);
  st.settings.cloud_poll_interval_sec.store(poll_interval_sec);
  const int push_interval_sec = cloud_poll_config::normalize_push_interval_sec(
      s.value("cloudPushIntervalSec", cloud_poll_config::kDefaultPushIntervalSec));
  st.settings.cloud_push_interval_text = std::to_string(push_interval_sec);
  st.settings.cloud_push_interval_sec.store(push_interval_sec);
  st.settings.theme = theme_mode_parse(s.value("themeMode", "system"));
  st.settings.last_notified_update = s.value("lastNotifiedUpdate", "");
  // 保持清醒时长：手改过的配置文件可能写出负数/超大值，先钳制再落地。生效值必须写进
  // wake_keepawake 的原子量 —— 调度线程读的是它，只改 UiState 不会真的生效。
  const int keep_min = wake_keepawake::normalize_minutes(
      s.value("wakeKeepAwakeMin", wake_keepawake::kDefaultMinutes));
  st.settings.wake_keep_min_text = std::to_string(keep_min);
  wake_keepawake::set_default_minutes(keep_min);
  // 闲置检测（3.19.0）：三个键都容忍缺失与手改坏值 —— 动作退「关闭」、时长/目标钳到边界。
  st.idle_watch.action = idle_watch_math::action_from_key(s.value("idleAction", "dim"));
  st.idle_watch.minutes = idle_watch_math::normalize_minutes(
      s.value("idleMinutes", idle_watch_math::kDefaultMinutes));
  st.idle_watch.dim_percent = idle_watch_math::normalize_dim_percent(
      s.value("idleDimPercent", idle_watch_math::kDefaultDimPercent));
  apply_idle_watch(st);  // 输入框原文与生效值的归一也在这里（单一收口点）
  // 临时禁用鼠标 / 键盘（3.21.0）：只读「禁用时长」，**启用状态不落盘** —— 本功能是临时的，
  // 重启即解除。把「已禁用」写进配置会在下次启动时把用户锁在门外（那时没有任何窗口可点，
  // 只能靠紧急组合或 Ctrl+Alt+Del，是最不该由一次「配置残留」造成的事故）。
  st.input_lock.minutes = input_lock_math::normalize_minutes(
      s.value("inputLockMinutes", input_lock_math::kDefaultMinutes));
  st.input_lock.minutes_text = std::to_string(st.input_lock.minutes);
  refresh_input_lock(st);  // 启动时必然是「未禁用」，回读只为让镜像与原子量同源
  // 性能监控 / 高温守卫（3.20.0）：缺键一律退默认 —— 守卫**默认关闭**，
  // 这样老版本配置升上来不会突然在后台开始采样、更不会自动执行休眠。
  st.metrics.guard_enabled = s.value("thermalGuardEnabled", false);
  // 性能监控页开关。默认**关**：关闭时侧栏不显示「性能监控」页，也不采样（本地与云端
  // 历史都没有数据）。要看得由用户在设置页主动开启。它常驻一个 1 秒一拍的后台线程
  //（本项目已为它吃过一次心跳事故，因此独立成线程、可被这个开关按需停掉）。
  // 高温守卫默认关，两者刻意分开：前者会动电源，后者只是读个数。
  st.metrics.metrics_enabled = s.value("metricsEnabled", false);
  // 数据页（3.43.0，原「键盘页」）：默认**开**（新页面首装即可见）。缺键即默认，是迁移结果 ——
  // 老配置里没有这个键，升上来后就按「开」处理，无需迁移代码。开关写进两个计数模块的原子量：
  // 钩子线程读它决定装不装钩（只改 UiState 等于这个开关没接线）。
  st.keyboard.enabled = s.value("keyboardEnabled", true);
  keyboard_count::set_enabled(st.keyboard.enabled);
  // 鼠标统计与键盘统计共用同一个开关（需求：关闭时两个钩子都卸载）。
  mouse_count::set_enabled(st.keyboard.enabled);
  // 键盘布局档位（104 / 87 / 68% / 60）：缺键与手改坏值都退 104（默认档），由 layout_from_key 归一。
  // 3.43.1 曾把 68% 档当 65% 落盘成 "65"，那个值同样认成 68%（见 layout_from_key）。
  st.keyboard.layout =
      keyboard_heat::layout_from_key(s.value("keyboardLayout", std::string("104")));
  st.metrics.trust_acpi_cpu = s.value("thermalTrustAcpiCpu", false);
  // 贴底悬浮条与悬停占用提示（3.20.0 新增，3.20.2 起**缺键一律退「关闭」**）。
  // 这两条都是「常驻」形态的东西：悬浮条一直挂着一个贴底顶层窗口，悬停提示一直跑着一个
  // UIA 检测线程。3.20.0 曾按「默认关的话用户根本不知道它存在」反转为默认开，但常驻行为
  // 不该由一次升级替用户决定 —— 想看占用的人在性能监控页同一张卡片上打开即可。
  // 与 hotkeyEnabled / soundLockPeakSense 同一范式：缺键退关闭；**已经写过这两个键的用户
  // 按自己存的值走**（3.20.x 存过 overlayEnabled = true 的不会被这次改动改掉）。
  st.metrics.overlay_enabled = s.value("overlayEnabled", false);
  st.metrics.taskbar_tip_enabled = s.value("taskbarTipEnabled", false);
  // 通知区第三方托盘图标也弹占用（3.20.6）：同样缺键退关闭。它比任务栏按钮多一层顾虑 ——
  // 托盘图标本来就有系统自己的 tooltip，两个提示会挤在一起；因此默认不开，由用户在
  // 性能监控页那一行自己决定。系统图标不受它影响（那一类永远不弹）。
  st.metrics.tray_tip_enabled = s.value("trayIconTipEnabled", false);
  st.metrics.cpu_max_c = metrics_math::normalize_temp_limit(
      s.value("thermalCpuMaxC", metrics_math::kDefaultCpuMaxC));
  st.metrics.gpu_max_c = metrics_math::normalize_temp_limit(
      s.value("thermalGpuMaxC", metrics_math::kDefaultGpuMaxC));
  st.metrics.fan_max_rpm = metrics_math::normalize_fan_limit(
      s.value("thermalFanMaxRpm", metrics_math::kDefaultFanMaxRpm));
  st.metrics.notify_sec = metrics_math::normalize_notify_sec(
      s.value("thermalNotifySec", metrics_math::kDefaultNotifySec));
  st.metrics.guard_action = metrics_math::guard_action_from_key(s.value("thermalAction", "hibernate"));
  apply_metrics_config(st);  // 输入框原文与生效值的归一（单一收口点）
  // 唤醒页的「重复方式 + 定点时刻」只是**输入意图**（下次启动时的回填值），不是生效态：
  // 3.10.0 起重复日程记在每条计划上（scheduler::Schedule::repeat），计划本身的恢复由
  // gui/plan_host 读 plans.json 完成 —— 这里既不布防也不碰任何全局状态，因此不会因为
  // 「GUI 加载早于/晚于调度线程启动」而漏掉或重复布防。
  // 配置文件被手改坏（乱码模式 / 非法时刻）时按一次性 + 默认时刻处理，不抛异常。
  st.wake_repeat_sel = wake_repeat::index_of(wake_repeat::parse(s.value("wakeRepeat", "once")));
  // 声音锁：生效值同样落在原子量上（音频线程读它）。工作线程此时可能还没起来，
  // 也没关系 —— 原子量先写好，线程起来后第一次循环就会按它决定要不要采集。
  st.display.sound_lock_on = s.value("soundLockEnabled", false);
  st.display.sound_lock_limit = sound_lock_math::normalize_limit_percent(
      s.value("soundLockLimit", sound_lock_math::kDefaultLimitPercent));
  sound_lock::set_limit_percent(st.display.sound_lock_limit);
  sound_lock::set_enabled(st.display.sound_lock_on);
  // 响应速度（3.15.2）：档位 + 两个自定义毫秒值。
  // 缺键 / 被手改坏（乱码档位名、越界毫秒数）一律退回默认档与钳制区间 —— 旧版本的配置文件
  // 直接升上来就是「标准」档，不需要迁移代码。
  // 落地的仍是原子量（音频线程每拍读它换算包络），UiState 里那三个字段是界面镜像。
  st.display.sound_lock_preset =
      sound_lock_math::preset_from_key(s.value("soundLockSpeed", ""),
                                       sound_lock_math::kDefaultResponsePreset);
  st.display.sound_lock_attack_ms = sound_lock_math::normalize_attack_ms(
      s.value("soundLockAttackMs", sound_lock_math::kDefaultAttackMs));
  st.display.sound_lock_recovery_ms = sound_lock_math::normalize_recovery_ms(
      s.value("soundLockRecoveryMs", sound_lock_math::kDefaultRecoveryMs));
  sound_lock::set_response_params(st.display.sound_lock_preset, st.display.sound_lock_attack_ms,
                                  st.display.sound_lock_recovery_ms);
  // 回读生效值：档位表里的数（灵敏 4ms / 标准 8ms…）由这里回到界面镜像，
  // 保证「显示的数」与「音频线程实际用的数」是同一个。
  st.display.sound_lock_attack_ms = sound_lock::attack_ms();
  st.display.sound_lock_recovery_ms = sound_lock::recovery_ms();
  // 峰值灵敏度（3.15.3）：**缺键一律退「关闭」**，与响应速度的退默认档同一范式。
  // 这一条的默认值尤其重要：它决定了「老版本配置文件升上来」是否等价旧行为 ——
  // 默认开启会在用户完全没选过的情况下让瞬态 / 鼓点类声音被更频繁地压低。
  st.display.sound_lock_peak_sense =
      sound_lock_math::peak_sense_from_key(s.value("soundLockPeakSense", ""),
                                           sound_lock_math::kDefaultPeakSense);
  sound_lock::set_peak_sense(st.display.sound_lock_peak_sense);
  int repeat_minute = 0;
  if (wake_repeat::parse_hhmm(s.value("wakeRepeatAt", ""), repeat_minute)) {
    // 规范化后再回填：DTP 控件拿到不能解析的文本会静默退回 00:00，那样用户会看到
    // 一个自己从没设过的时刻。
    st.wake_at = wake_repeat::format_hhmm(repeat_minute);
  }
  // 3.14.0：周几掩码与重复次数的回填。掩码清高位（手改配置可能写进 bit7 以上），
  // 次数保留原文（它允许留空 = 不限，空串是合法输入，不能被规范化掉）。
  st.wake_repeat_weekdays = wake_repeat::normalize_weekdays(
      static_cast<uint8_t>(s.value("wakeRepeatWeekdays", static_cast<int>(wake_repeat::kWeekdaysMask))));
  st.wake_repeat_count = s.value("wakeRepeatCount", "");
  // 全局热键（3.16.0）：缺键一律退「关闭」+ 出厂绑定。
  // 这一条的默认值尤其重要：它决定了「老版本配置文件升上来」是否等价旧行为 ——
  // 默认开启会让升级后Alt+滚轮在用户完全不知情时就改变系统音量与亮度。
  // 生效值写在 hotkey_host 的原子量上（钩子线程读它），UiState 里那两个字段只是界面镜像。
  hotkey_math::Binding default_bindings[hotkey_math::kActionCount];
  hotkey_math::default_bindings(default_bindings);
  for (int i = 0; i < hotkey_math::kActionCount; ++i) {
    const hotkey_math::Action action = static_cast<hotkey_math::Action>(i);
    const std::string key = hotkey_math::action_config_key(action);
    // 「缺键」与「键存在但为空」是两种语义，必须分开处理：
    //   · 缺键 = 从没配置过 → 用**出厂绑定**（否则全新安装的截图快捷键会是「未设置」，
    //     而页面上下方的说明写着默认 Ctrl+Alt+A，用户按了却什么都不会发生）；
    //   · 键存在但为空串 = 用户显式清掉 → 保持「未设置」，不能被默认值复活。
    // 这一条对音量/亮度同样成立（缺键 → Alt+滚轮），只是过去没人注意到它一直是「未设置」。
    if (!s.contains(key)) {
      st.settings.hotkey_bindings[i] = default_bindings[i];
      continue;
    }
    hotkey_math::Binding parsed;
    // 解析失败（手改坏成乱码）→ 退回该动作的出厂绑定，而不是退成「相邻动作」或空绑定。
    st.settings.hotkey_bindings[i] = hotkey_math::parse_chord(s.value(key, ""), parsed)
                                         ? parsed
                                         : default_bindings[i];
  }
  st.settings.hotkey_step_percent = hotkey_math::normalize_step_percent(
      s.value("hotkeyStepPercent", hotkey_math::kDefaultStepPercent));
  st.settings.hotkey_enabled = s.value("hotkeyEnabled", hotkey_math::kDefaultEnabled);
  // 回读生效值，保证界面显示与钩子线程实际用的完全一致（比照声音锁「回读生效值」那一段）。
  apply_hotkey(st);
  st.settings.hotkey_enabled = hotkey_host::enabled();
  st.settings.hotkey_step_percent = hotkey_host::step_percent();
  hotkey_host::copy_bindings(st.settings.hotkey_bindings);
  // 截图（3.23.0）：全部键容忍缺失与手改坏值。坏值一律退默认 —— 老版本配置文件里
  // 根本没有这些键，缺键即默认就是迁移结果，不需要额外的迁移代码。
  {
    ScreenshotPageState& sc = st.screenshot;
    // 3.23.3：缺键默认「极速（DXGI）」（与 sniplite 的截屏方式默认值一致）。
    // 老配置里的 "auto" 仍然接受（含义=先试 DXGI、失败回退）。
    const std::string backend = s.value("screenshotBackend", "dxgi");
    sc.backend = (backend == "gdi" || backend == "dxgi") ? backend : "auto";
    // 3.35.6：默认「元素(UIA)」（与 ui_state.h 的镜像默认一致；老配置里已保存的值照读）。
    const int detect = s.value("screenshotDetect", 2);
    sc.detect_level = (detect >= 0 && detect <= 2) ? detect : 2;
    const int shot_theme = s.value("screenshotTheme", 0);
    sc.theme = (shot_theme >= 0 && shot_theme <= 2) ? shot_theme : 0;
    sc.exit_ask = s.value("screenshotExitAsk", true);
    sc.long_on_scroll = s.value("screenshotLongOnScroll", false);
    // 长截图拼接策略（3.34.0）：缺键即默认（顶部固定区开、侧栏继承关）。
    sc.stitch_sticky_top = s.value("screenshotStitchSticky", true);
    sc.stitch_side_fixed = s.value("screenshotStitchSide", false);
    sc.format = screenshot_naming::format_index_of(s.value("screenshotFormat", "png"));
    sc.jpeg_quality = std::clamp(s.value("screenshotJpegQuality", 90), 1, 100);
    sc.also_save = s.value("screenshotAlsoSave", false);
    const int tmpl = s.value("screenshotNameTemplate", 0);
    sc.name_template = (tmpl >= 0 && tmpl < screenshot_naming::kTemplateCount) ? tmpl : 0;
    sc.save_dir = s.value("screenshotSaveDir", "");
    sc.block_fullscreen = s.value("screenshotBlockFullscreen", false);
    sc.block_apps = s.value("screenshotBlockApps", "");
    sc.pin_top = s.value("screenshotPinTop", true);
    sc.pin_border = s.value("screenshotPinBorder", true);
    // 工具栏可配置（3.42.0）：缺键 = 出厂默认；坏值由 from_json 容忍并规范化。
    sc.toolbar = shot_toolbar_config::from_json(s.value("screenshotToolbar", nlohmann::json::array()));
    // 保存目录不存在就清空（回退系统「图片」）：写错的路径会让每次保存都失败，
    // 而用户从界面上看不出「为什么保存不了」。
    if (!sc.save_dir.empty()) {
      const std::wstring dir = utf8_to_wide(sc.save_dir);
      const DWORD attr = ::GetFileAttributesW(dir.c_str());
      if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        sc.save_dir.clear();
      }
    }
  }
  apply_theme(st);
}

void persist(UiState& st) {
  auto s = config_store::load_settings();
  s["autostart"] = st.settings.autostart;
  s["minimizeToTray"] = st.settings.minimize_to_tray;
  // 写生效值（原子量）而不是 UI 镜像字段：用户改了输入框但还没点「应用」时不该落盘脏值，
  // 与 wakeKeepAwakeMin 的处理一致。
  s["remindEnabled"] = power_remind::remind_enabled();
  s["remindSec"] = power_remind::remind_lead_sec();
  s["themeMode"] = theme_mode_str(st.settings.theme);
  s["cloudPollIntervalSec"] = st.settings.cloud_poll_interval_sec.load();
  s["cloudPushIntervalSec"] = st.settings.cloud_push_interval_sec.load();
  s["lastNotifiedUpdate"] = st.settings.last_notified_update;
  // 写生效值而不是输入框原文：用户输入了非法内容但还没点「应用」时，不该把脏值落盘。
  s["wakeKeepAwakeMin"] = wake_keepawake::default_minutes();
  // 声音锁同理：读原子量（生效值），不读 UiState 的镜像字段。
  s["soundLockEnabled"] = sound_lock::enabled();
  s["soundLockLimit"] = sound_lock::limit_percent();
  // 响应速度：档位与两个毫秒值全部读原子量。键名用英文小写 —— 配置文件是给人看的，
  // 中文键在 JSON 里既难打也容易因编码出错（与 wakeRepeat 等既有键同一风格）。
  s["soundLockSpeed"] = sound_lock_math::preset_key(sound_lock::response_preset());
  s["soundLockAttackMs"] = sound_lock::attack_ms();
  s["soundLockRecoveryMs"] = sound_lock::recovery_ms();
  // 峰值灵敏度（3.15.3）：同样读原子量。「关闭」也照样写出去（键值 off），
  // 这样用户能显式表达「我知道有这功能但不开」，与「缺键」在语义上就不必区分了。
  s["soundLockPeakSense"] = sound_lock_math::peak_sense_key(sound_lock::peak_sense());
  // 全局热键（3.16.0）：同样读原子量（生效值）。「关闭」也照样写出键值false，
  // 这样用户能显式表达「我知道有这功能但不开」，与「缺键」在语义上就不必区分了。
  s["hotkeyEnabled"] = hotkey_host::enabled();
  s["hotkeyStepPercent"] = hotkey_host::step_percent();
  // 闲置检测（3.19.0）：写**生效值**，不是用户还没点「应用」的输入框原文。
  s["idleAction"] = idle_watch_math::action_key(st.idle_watch.action);
  s["idleMinutes"] = st.idle_watch.minutes;
  s["idleDimPercent"] = st.idle_watch.dim_percent;
  // 临时禁用鼠标 / 键盘（3.21.0）：只写「禁用时长」这一项（生效值，不是输入框原文）。
  // **刻意不写启用状态**：重启即解除是本功能的语义之一（见 settings_host.h）。
  s["inputLockMinutes"] = st.input_lock.minutes;
  // 性能监控 / 高温守卫（3.20.0）：同样写生效值（st.metrics 那一份就是生效值 ——
  // 阈值判定全在 UI 线程，没有跨线程副本，不需要再落一份原子量）。
  // 「关闭」也照样写出键值，这样用户能显式表达「我知道有这功能但不开」。
  s["thermalGuardEnabled"] = st.metrics.guard_enabled;
  s["metricsEnabled"] = st.metrics.metrics_enabled;
  // 数据页开关（3.43.0，原「键盘页」）：UI 上那份就是生效值（钩子线程读的是 keyboard_count
  // 与 mouse_count 的原子量，每次切换已实时写入），直接写。
  s["keyboardEnabled"] = st.keyboard.enabled;
  // 键盘布局档位（104 / 87 / 60）：需求要求「重启保留用户选的档位」，因此必须落盘。
  s["keyboardLayout"] = keyboard_heat::layout_key(st.keyboard.layout);
  s["thermalTrustAcpiCpu"] = st.metrics.trust_acpi_cpu;
  s["overlayEnabled"] = st.metrics.overlay_enabled;
  s["taskbarTipEnabled"] = st.metrics.taskbar_tip_enabled;
  s["trayIconTipEnabled"] = st.metrics.tray_tip_enabled;
  s["thermalCpuMaxC"] = st.metrics.cpu_max_c;
  s["thermalGpuMaxC"] = st.metrics.gpu_max_c;
  s["thermalFanMaxRpm"] = st.metrics.fan_max_rpm;
  s["thermalNotifySec"] = st.metrics.notify_sec;
  s["thermalAction"] = metrics_math::guard_action_key(st.metrics.guard_action);
  for (int i = 0; i < hotkey_math::kActionCount; ++i) {
    const hotkey_math::Action action = static_cast<hotkey_math::Action>(i);
    s[hotkey_math::action_config_key(action)] =
        hotkey_math::binding_to_key(hotkey_host::binding_at(action));
  }
  // 截图（3.23.0）：这些字段没有跨线程副本，UiState 里那份就是生效值，直接写。
  s["screenshotBackend"] = st.screenshot.backend;
  s["screenshotDetect"] = st.screenshot.detect_level;
  s["screenshotTheme"] = st.screenshot.theme;
  s["screenshotExitAsk"] = st.screenshot.exit_ask;
  s["screenshotLongOnScroll"] = st.screenshot.long_on_scroll;
  s["screenshotStitchSticky"] = st.screenshot.stitch_sticky_top;
  s["screenshotStitchSide"] = st.screenshot.stitch_side_fixed;
  // 格式存 ASCII 串（png/jpg/bmp）：配置文件是给人看的，写 0/1/2 没人看得懂。
  static const char* kFormatKeys[3] = {"png", "jpg", "bmp"};
  s["screenshotFormat"] = kFormatKeys[std::clamp(st.screenshot.format, 0, 2)];
  s["screenshotJpegQuality"] = st.screenshot.jpeg_quality;
  s["screenshotAlsoSave"] = st.screenshot.also_save;
  s["screenshotNameTemplate"] = st.screenshot.name_template;
  s["screenshotSaveDir"] = st.screenshot.save_dir;
  s["screenshotBlockFullscreen"] = st.screenshot.block_fullscreen;
  s["screenshotBlockApps"] = st.screenshot.block_apps;
  s["screenshotPinTop"] = st.screenshot.pin_top;
  s["screenshotPinBorder"] = st.screenshot.pin_border;
  s["screenshotToolbar"] = shot_toolbar_config::to_json(st.screenshot.toolbar);
  write_wake_repeat_keys(s, st);
  config_store::save_settings(s);
}

void schedule_persist(UiState& st) {
  st.settings.persist_dirty = true;
  st.settings.persist_deadline_ms = now_ms() + 2000;  // 2s 防抖窗口
}

void flush_persist(UiState& st) {
  if (!st.settings.persist_dirty) return;
  st.settings.persist_dirty = false;
  persist(st);
}

bool apply_cloud_poll_interval(UiState& st) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）
  if (auto text = edit_fields::text_of("poll_interval")) {
    st.settings.cloud_poll_interval_text = *text;
  }

  int interval_sec = 0;
  if (!cloud_poll_config::parse_interval_sec(st.settings.cloud_poll_interval_text,
                                             interval_sec)) {
    toast_queue().push("请输入不小于 10 的整数秒数", Tone::Danger);
    runtime::invalidate();
    return false;
  }

  st.settings.cloud_poll_interval_sec.store(interval_sec);
  persist(st);
  toast_queue().push("指令拉取间隔已更新", Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_cloud_push_interval(UiState& st) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）
  if (auto text = edit_fields::text_of("push_interval")) {
    st.settings.cloud_push_interval_text = *text;
  }

  int interval_sec = 0;
  if (!cloud_poll_config::parse_push_interval_sec(st.settings.cloud_push_interval_text,
                                               interval_sec)) {
    toast_queue().push("请输入不小于 5 的整数秒数", Tone::Danger);
    runtime::invalidate();
    return false;
  }

  st.settings.cloud_push_interval_sec.store(interval_sec);
  persist(st);
  toast_queue().push("能力上报间隔已更新", Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_wake_keep_min(UiState& st) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）
  if (auto text = edit_fields::text_of("wake_keep_min")) {
    st.settings.wake_keep_min_text = *text;
  }

  int minutes = 0;
  if (!wake_keepawake::parse_minutes(st.settings.wake_keep_min_text, minutes)) {
    toast_queue().push("请输入 0~720 的整数分钟（0 = 关闭）", Tone::Danger);
    runtime::invalidate();
    return false;
  }

  wake_keepawake::set_default_minutes(minutes);
  // 把输入框规范化（例如用户填了 " 10 "）：显示值与生效值保持一致
  st.settings.wake_keep_min_text = std::to_string(wake_keepawake::default_minutes());
  edit_fields::set_text("wake_keep_min", st.settings.wake_keep_min_text);
  persist(st);
  // 只影响之后布防的唤醒：在途窗口的结束时刻在启动时就冻结了，不会被这条命令延长。
  toast_queue().push(minutes == wake_keepawake::kOffMinutes
                         ? "已关闭唤醒后保持清醒"
                         : "唤醒后将保持清醒 " + std::to_string(minutes) + " 分钟",
                     Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_remind_lead(UiState& st) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）
  if (auto text = edit_fields::text_of("remind_lead")) {
    st.settings.remind_lead_text = *text;
  }

  int lead_sec = 0;
  if (!power_remind::parse_lead_sec(st.settings.remind_lead_text, lead_sec)) {
    toast_queue().push("请输入 0 或 5~600 的整数秒（0 = 关闭）", Tone::Danger);
    runtime::invalidate();
    return false;
  }

  power_remind::set_remind_lead_sec(lead_sec);
  // 把输入框规范化（例如用户填了 " 60 "）：显示值与生效值保持一致
  st.settings.remind_lead_text = std::to_string(power_remind::remind_lead_sec());
  edit_fields::set_text("remind_lead", st.settings.remind_lead_text);
  persist(st);
  toast_queue().push(lead_sec == power_remind::kOffLeadSec
                         ? std::string("已关闭执行前提醒")
                         : ("计划执行前 " + std::to_string(lead_sec) + " 秒提醒"),
                     Tone::Success);
  runtime::invalidate();
  return true;
}

// ───────────────────────── 性能监控 / 高温守卫（3.20.0）─────────────────────────

namespace {

// 四条阈值「输入框 + 应用」的共用流程：显式读输入框 → 解析（不静默钳制）→ 写生效值 +
// 回填规范化文本 + 落盘。失败时由调用方给各自的 Toast 文案，这里只负责报错。
bool apply_metrics_number(UiState& st, const char* field, std::string& text, int min_value,
                          int max_value, const char* error_text, int& out_value) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）。
  if (auto input = edit_fields::text_of(field)) text = *input;
  int value = 0;
  if (!metrics_math::parse_int_in_range(text, min_value, max_value, value)) {
    toast_queue().push(error_text, Tone::Danger);
    runtime::invalidate();
    return false;
  }
  out_value = value;
  // 回填规范化后的文本（例如用户填了 " 85 "）：显示值与生效值保持一致。
  text = std::to_string(value);
  edit_fields::set_text(field, text);
  persist(st);
  runtime::invalidate();
  return true;
}

}  // namespace

void apply_metrics_config(UiState& st) {
  auto& m = st.metrics;
  m.cpu_max_c = metrics_math::normalize_temp_limit(m.cpu_max_c);
  m.gpu_max_c = metrics_math::normalize_temp_limit(m.gpu_max_c);
  m.fan_max_rpm = metrics_math::normalize_fan_limit(m.fan_max_rpm);
  m.notify_sec = metrics_math::normalize_notify_sec(m.notify_sec);
  m.cpu_max_text = std::to_string(m.cpu_max_c);
  m.gpu_max_text = std::to_string(m.gpu_max_c);
  m.fan_max_text = std::to_string(m.fan_max_rpm);
  m.notify_sec_text = std::to_string(m.notify_sec);
  // 输入框存在时才回填（启动期的 load() 发生在控件创建之前；text_of 在控件不存在时
  // 返回 nullopt，是判定「建没建」最省事的口径 —— 与 apply_idle_watch 同款）。
  if (edit_fields::text_of("metrics_cpu_max")) {
    edit_fields::set_text("metrics_cpu_max", m.cpu_max_text);
  }
  if (edit_fields::text_of("metrics_gpu_max")) {
    edit_fields::set_text("metrics_gpu_max", m.gpu_max_text);
  }
  if (edit_fields::text_of("metrics_fan_max")) {
    edit_fields::set_text("metrics_fan_max", m.fan_max_text);
  }
  if (edit_fields::text_of("metrics_notify_sec")) {
    edit_fields::set_text("metrics_notify_sec", m.notify_sec_text);
  }
}

bool apply_metrics_cpu_max(UiState& st) {
  auto& m = st.metrics;
  if (!apply_metrics_number(st, "metrics_cpu_max", m.cpu_max_text, 0, metrics_math::kMaxTempLimitC,
                            "请输入 0~150 的整数摄氏度（0 = 关闭该项）", m.cpu_max_c)) {
    return false;
  }
  toast_queue().push(m.cpu_max_c == 0 ? std::string("已关闭 CPU 温度预警")
                                      : ("CPU 温度预警：" + std::to_string(m.cpu_max_c) + "℃"),
                     Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_metrics_gpu_max(UiState& st) {
  auto& m = st.metrics;
  if (!apply_metrics_number(st, "metrics_gpu_max", m.gpu_max_text, 0, metrics_math::kMaxTempLimitC,
                            "请输入 0~150 的整数摄氏度（0 = 关闭该项）", m.gpu_max_c)) {
    return false;
  }
  toast_queue().push(m.gpu_max_c == 0 ? std::string("已关闭 GPU 温度预警")
                                      : ("GPU 温度预警：" + std::to_string(m.gpu_max_c) + "℃"),
                     Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_metrics_fan_max(UiState& st) {
  auto& m = st.metrics;
  if (!apply_metrics_number(st, "metrics_fan_max", m.fan_max_text, 0, metrics_math::kMaxFanLimitRpm,
                            "请输入 0~20000 的整数转速（0 = 关闭该项）", m.fan_max_rpm)) {
    return false;
  }
  toast_queue().push(m.fan_max_rpm == 0
                         ? std::string("已关闭风扇转速预警")
                         : ("风扇转速预警：" + std::to_string(m.fan_max_rpm) + " RPM"),
                     Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_metrics_notify_sec(UiState& st) {
  auto& m = st.metrics;
  if (!apply_metrics_number(st, "metrics_notify_sec", m.notify_sec_text, metrics_math::kMinNotifySec,
                            metrics_math::kMaxNotifySec, "请输入 5~300 的整数秒",
                            m.notify_sec)) {
    return false;
  }
  toast_queue().push("越线提醒倒计时：" + std::to_string(m.notify_sec) + " 秒", Tone::Success);
  runtime::invalidate();
  return true;
}

// 闲置检测的配置收口点：规范化 + 输入框回填 + 探测记账作废。幂等。
//
// 刻意**不**碰 dimmed / pre_dim：那代表「屏幕此刻正被我们调低」，必须由
// idle_watch::set_action 的「先恢复再改档」流程收尾 —— 在这里清掉标记而不写回亮度，
// 会让屏幕永久停在暗处（本工程最不希望出现的那类缺陷）。
void apply_idle_watch(UiState& st) {
  auto& iw = st.idle_watch;
  iw.minutes = idle_watch_math::normalize_minutes(iw.minutes);
  iw.dim_percent = idle_watch_math::normalize_dim_percent(iw.dim_percent);
  // minutes == 0 是「手改配置的显式关闭值」：输入框回填默认值，别显示 0 让人以为控件坏了。
  iw.minutes_text =
      std::to_string(iw.minutes == 0 ? idle_watch_math::kDefaultMinutes : iw.minutes);
  iw.dim_percent_text = std::to_string(iw.dim_percent);
  // 输入框存在时才回填（启动期的 load() 发生在控件创建之前；text_of 在控件不存在时
  // 返回 nullopt，是判定「建没建」最省事的口径）。
  if (edit_fields::text_of("idle_minutes")) {
    edit_fields::set_text("idle_minutes", iw.minutes_text);
  }
  if (edit_fields::text_of("idle_dim_percent")) {
    edit_fields::set_text("idle_dim_percent", iw.dim_percent_text);
  }
  // 探测记账作废：阈值 / 目标变了，拿旧结论去关屏就是拿旧标准做决定。
  // powercfg_available 同样不动（那是「这台机器能不能用第 3 层」的结论，与本次改动无关）。
  iw.probing = false;
  iw.probing_since_ms = 0;
  iw.have_verdict = false;
  iw.verdict_active = false;
  iw.verdict_at_ms = 0;
  iw.probe_reason.clear();
}

// ── 临时禁用鼠标 / 键盘（3.21.0）──

void refresh_input_lock(UiState& st) {
  const input_lock::State s = input_lock::state();
  st.input_lock.mouse = s.mouse;
  st.input_lock.keyboard = s.keyboard;
  st.input_lock.until_ms = s.until_epoch_ms;
}

bool apply_input_lock_minutes(UiState& st) {
  // 显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）
  if (auto text = edit_fields::text_of("input_lock_min")) {
    st.input_lock.minutes_text = *text;
  }

  int minutes = 0;
  if (!input_lock_math::parse_minutes(st.input_lock.minutes_text, minutes)) {
    toast_queue().push("请输入 1~120 的整数分钟", Tone::Danger);
    runtime::invalidate();
    return false;
  }

  const bool was_locked =
      input_lock_math::any_locked(st.input_lock.mouse, st.input_lock.keyboard);
  st.input_lock.minutes = minutes;
  st.input_lock.minutes_text = std::to_string(minutes);
  edit_fields::set_text("input_lock_min", st.input_lock.minutes_text);

  if (was_locked) {
    // 锁定中改时长 = 以新时长重新计时（等价延长 / 缩短）。这也是远程「延长」的语义，
    // 本机与云端走同一条落地路径，避免两边各有一套「剩余时间怎么算」。
    input_lock::apply(st.input_lock.mouse, st.input_lock.keyboard, minutes);
    toast_queue().push("键鼠禁用已按新时长重新计时（" + std::to_string(minutes) + " 分钟）",
                       Tone::Caution);
  }
  refresh_input_lock(st);
  persist(st);
  runtime::invalidate();
  return true;
}

// ── 全局热键（3.16.0）──

void apply_hotkey(UiState& st) {
  // 界面镜像 → 生效值。hotkey_host::apply_config 内部会做幂等的差量装 / 卸钩子，
  // 因此这里每次改动（含载入时那一次）都可以无条件调。
  hotkey_host::apply_config(st.settings.hotkey_enabled, st.settings.hotkey_step_percent,
                            st.settings.hotkey_bindings);
}

void reset_hotkey_defaults(UiState& st) {
  hotkey_math::default_bindings(st.settings.hotkey_bindings);
  st.settings.hotkey_step_percent = hotkey_math::kDefaultStepPercent;
  apply_hotkey(st);
  // 回读生效值再落盘：万一某条出厂绑定被 normalize 改写（当前不会，但接口允许），
  // 落盘的就是真正在跑的那份，而不是我们以为写进去的那份。
  st.settings.hotkey_step_percent = hotkey_host::step_percent();
  hotkey_host::copy_bindings(st.settings.hotkey_bindings);
  persist(st);
  toast_queue().push("已恢复默认快捷键（音量上下 = Alt + 滚轮上下）", Tone::Caution);
  runtime::invalidate();
}

int set_hotkey_step(UiState& st, int percent) {
  const int step = hotkey_math::normalize_step_percent(percent);
  st.settings.hotkey_step_percent = step;
  apply_hotkey(st);
  persist(st);
  runtime::invalidate();
  return step;
}

void toggle_hotkey(UiState& st) {
  const bool next = !st.settings.hotkey_enabled;
  st.settings.hotkey_enabled = next;
  apply_hotkey(st);
  persist(st);
  if (next && !hotkey_host::running()) {
    // 钩子线程没起来（--screenshot 等不建窗口的路径）：界面照样显示开关已开，
    // 但热键不会生效。不弹提示会让人以为「按了没反应是软件坏了」。
    toast_queue().push("当前运行方式不支持全局快捷键", Tone::Caution);
  }
  // 这里**刻意不**同步检查「钩子是否装上了」。
  //
  // apply_hotkey → hotkey_host::apply_config 只做两件事：写进程级原子量，然后
  // PostThreadMessage(kMsgHookSync)。真正的 SetWindowsHookExW 发生在**钩子线程**的
  // sync_hooks() 里，而 hook_installed() 读的 published_* 只在 sync_hooks() 末尾才写。
  // UI 线程此刻还没让出消息循环 → published_* 必然仍是 false → 任何同步的失败检查都会
  // 100% 误判，于是开关刚打开就被自己弹回关闭（并弹一句「安装失败」）。
  // 这正是 3.16.0 热键完全不生效的根因。
  //
  // 装钩失败的判定只有一个地方：commands.cpp 的 handle_hotkey_status，由钩子线程在
  // sync_hooks() 末尾经 kMsgHotkeyStatus 投递 —— 那才是装卸真正完成的时机。
  // **别把检查加回这里。**
  runtime::invalidate();
}

void apply_autostart(bool enable) {
  HKEY key;
  const LONG r = RegOpenKeyExW(
      HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
      KEY_SET_VALUE, &key);
  if (r != ERROR_SUCCESS) return;
  if (enable) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --tray";
    RegSetValueExW(key, L"dormouse", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(cmd.c_str()),
                   static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
  } else {
    RegDeleteValueW(key, L"dormouse");
  }
  RegCloseKey(key);
}

void apply_theme(const UiState& st) {
  bool dark = false;
  if (st.settings.theme == ThemeMode::Dark) {
    dark = true;
  } else if (st.settings.theme == ThemeMode::Light) {
    dark = false;
  } else {
    // 跟随系统：注册表 AppsUseLightTheme
    DWORD light = 1;
    DWORD size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light,
                     &size) == ERROR_SUCCESS) {
      dark = (light == 0);
    }
  }
  set_current_dark(dark);
  // 输入框的文字/底色由父窗口的 WM_CTLCOLOREDIT 现场应答，而子窗口不会随父窗口重绘
  // 自动刷新 —— 不在这里显式重绘，切主题后输入框会停在上一套配色。
  edit_fields::refresh_colors();
  // 客户区之外还有一块不归我们画的地方：系统标题栏由 DWM 绘制，必须显式告诉它深浅色，
  // 否则深色模式下窗口是黑的、标题栏还是白的。窗口尚未创建时这一步是空操作。
  apply_titlebar_theme();
}

void copy_to_clipboard(HWND hwnd, const std::string& text) {
  if (OpenClipboard(hwnd)) {
    EmptyClipboard();
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1)) {
      if (char* ptr = static_cast<char*>(GlobalLock(h))) {
        std::memcpy(ptr, text.data(), text.size());
        ptr[text.size()] = 0;
        GlobalUnlock(h);
        SetClipboardData(CF_TEXT, h);
      }
    }
    CloseClipboard();
  }
  toast_queue().push("已复制到剪贴板", Tone::Neutral);
  runtime::invalidate();
}

}  // namespace gui::settings_host
