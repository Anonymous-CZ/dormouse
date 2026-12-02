// 声音锁：分频段实时检测 + 宽带动态压制（WASAPI loopback 采集）。
//
// 能力边界（必须先读，否则会把「做不到」当成 bug）：
//   loopback 采集是**只读**的 —— 拿到的是系统混音后的副本，无法回写同一个端点。
//   因此本模块做的是「**分频段检测 + 宽带压制**」：FFT 把信号拆成低/中/高三段分别测量，
//   任一段越线就整体压低活动会话的音量。低频超标时中高频会被一并压低（不是分频段独立压限）。
//   真·分频段压限必须让音频流经过本进程（虚拟声卡）或注册系统级 APO，两条路都已明确不做。
//   详见 hibernate-ctl/docs/display-control-feasibility.md 的「声音锁」一节。
//
// 为什么压制的是**会话音量**而不是主音量：
//   IAudioEndpointVolume 是用户看得见、会自己调的那个滑块；限幅时让它自己上下浮动，
//   用户会以为程序在抢他的音量。改为按活动会话（含「系统声音」会话）压低，
//   主音量滑块保持纹丝不动 —— 代价是会话数量多时要靠写入节流压住混音器的写入频率。
//
// 线程模型（与 display_host / updater 同款「唯一跨线程出入口」）：
//   音频线程：COM 初始化 → 打开默认渲染端点的 loopback 采集 → 事件驱动取样本 →
//             加窗 + FFT + 三频段求功率 → 包络平滑 → 无锁发布电平快照 → 按需压低会话音量；
//   UI 线程：只做两件事 —— set_enabled / set_limit_percent / set_response_params 写原子量，
//             take_levels 读快照。
//   **音频线程绝不触碰 UiState / FrameContext / 任何 GDI+ 对象**；UI 线程绝不持锁等音频线程。
//
// 开关语义：关闭时不采集、不压制（默认就是关闭）。关掉的瞬间把之前压过的会话音量写回基准值，
// 绝不留下一堆「被压过一半」的会话在系统里。
//
// 响应口径（3.15.2，改之前先读 sound_lock_math.h 的「响应速度档位」一节）：
//   ① 判定用**快速检测包络**（瞬时攻击 + max-hold + 短释放），与「表上显示的电平」分成两份：
//      改造前两者共用 60ms 攻击的显示包络，于是首次超线要等 100~200ms 才压得下去。
//   ② 恢复用**总时长**口径（sound_lock_math::recovery_tau_ms），不再是裸的时间常数 ——
//      原来 400ms 的时间常数配 0.995 吸附，实际要 2 秒才回到原值。
//   ③ 越线消失后增益一开始回升就按更密的节拍下发（不然 250ms 一次的下发会让回升呈阶梯）。
//   ④ 静音降频期加「时域唤醒门」：声音一响立刻恢复满速分析，首次压低不再多等一个慢节拍。
//   档位只改变快慢，不改变能力边界：任何档位下检测都是瞬时的。
//
// 响应口径（3.15.3 补充：峰值灵敏度 / 时域真峰值）：
//   ① FFT 判定读的是「一个窗（21.3ms）内的**能量平均**」，短瞬态被系统性低估 ——
//      2ms 的满幅 click 只剩约 40% 读数，够不到门限就不触发，attack 调多小都没用。
//      采样路径上因此并行做一条 ~1ms 子块的**时域真峰值**检波（同一把尺子，见
//      sound_lock_math::percent_from_peak），与 FFT 判定峰值取较大者参与门限比较。
//   ② 时域检波没有频段归属，所以**不参与**「谁越线」（over_mask 仍只由 FFT 产出）；
//      「本拍是瞬态峰值触发」由 Levels::transient 单独告诉界面，状态行据此换文案。
//   ③ 「峰值灵敏度」档位只调时域读数参与取大前减掉的 dB 裕量；**默认关闭**，
//      关闭时判定量与 3.15.2 逐位一致（回归基线）。
//   ④ 首次越线的那一拍**直达目标增益**（sound_lock_math::apply_gain_envelope），
//      不再走一阶 attack 软化；之后各拍仍按用户档位曲线，恢复侧完全不受影响。
//
// 基准音量与「欠恢复」记忆（3.23.11，改之前先读 sound_lock_math.h 的
// resolve_base_volume / note_observed_volume；现场症状见 3.23.10 的三条反馈）：
//   ① 会话的基准音量必须跨「会话重建」记住，不能把设备当前值当基准 —— Windows 的逐程序
//      音量是按程序持久化的，播放器换曲 / 浏览器换流 / 进程重启后的新会话会继承我们刚压过的
//      值；拿它当基准等于每重建一次再乘一次增益（100 → 30 → 9…），表现为「过几秒又自己
//      低一截、怎么调都调不回来」。
//   ② 「欠一次恢复」也必须记在会话之外（Engine::memory_）：Target 每轮按枚举重建、
//      会话一消失就被 prune，只靠 targets_ 会让恢复在那一刻永久丢失 —— 这正是
//      「关闭声音锁 / 退出软件后音量还是低」的成因。
//   ③ 观察值与上次下发值不符时，**这一拍不要写**，攒够确认轮数才认「用户接管」。旧实现
//      一边计数一边照旧覆盖，观察值立刻被抹平，确认轮数永远攒不够 —— 用户在混音器或面板里
//      怎么调都会在 20~100ms 内被压回去。
//   ④ 恢复轮允许写「暂停中」的会话（平时只压正在发声的）：欠的账要结清，否则它下次一播放
//      就是被压过的音量。
#pragma once

#include <cstdint>
#include <string>

#include "sound_lock_math.h"  // ResponsePreset / ResponseParams（响应速度档位）

namespace sound_lock {

// 一次电平快照（值语义，UI 线程拷贝走）。
struct Levels {
  float low = 0.0f;        // 低频幅度 0~100（已做攻击/释放平滑）
  float mid = 0.0f;        // 中频幅度 0~100
  float high = 0.0f;       // 高频幅度 0~100
  bool limiting = false;   // 峰值越过门限（含容差）
  // 本拍判定是**时域真峰值**（而不是 FFT 频段）顶过门限的（3.15.3）。
  // 界面据此区分两种「在压但 over_mask 为空」：真瞬态触发（如实说「瞬时峰值越线」）
  // 与越线已过、增益还在回升（说「正在恢复音量」）。关掉峰值灵敏度后恒为 false。
  bool transient = false;
  bool attenuating = false;  // 本拍真的压了至少一条会话；false 且 limiting = 越线但无可控音源
  bool silent = true;      // 三频段都低于可闻下限（界面据此显示「静音」而不是「读取失败」）
  // 触发限幅的是哪几个频段（bit0 低 / bit1 中 / bit2 高，含约 0.6s 保持 —— 瞬时判定每 20ms
  // 一次，不保持的话状态行文字会每 20ms 闪一次）。界面据此写「正在限幅：中/高频越线」。
  // 注意它是**未平滑的瞬时判定**，与上面三个平滑读数不必一致（平滑值要滞后几十毫秒）。
  uint32_t over_mask = 0;
  // 当前施加的**整体**衰减（dB，0 = 没压）。宽带压制下三条频段是一起降的，
  // 这个数只是「降了多少」，不是「哪一段降了多少」（分频段独立压制需要分频环节，见文档）。
  float attenuation_db = 0.0f;
  uint32_t seq = 0;        // 递增序号：0 = 尚无任何数据，调用方据此区分「还没读到」与「读到零」
};

// 频段序号（0=低 1=中 2=高）→ 四舍五入后的整数百分比（界面直接显示用）。
// 越界返回 0；NaN 归 0（脏值不该让读数显示成 -2147483648）。
// 放在这里而不是各页面各写一份：显示页与快捷面板两个窗口必须显示同一个数。
inline int band_percent(const Levels& levels, int band) {
  const float value = (band == 0) ? levels.low : (band == 1) ? levels.mid
                        : (band == 2) ? levels.high
                                      : 0.0f;
  if (!(value == value)) return 0;
  const float clamped = value < 0.0f ? 0.0f : (value > 100.0f ? 100.0f : value);
  return static_cast<int>(clamped + 0.5f);
}

// 启动 / 停止工作线程。两者都幂等（重复调用无副作用）。
// 线程常驻：是否采集与压制由 set_enabled 的原子开关决定，避免频繁起停线程。
void start();
void stop();
bool running();

// 无锁读取最新电平快照。返回 false = 还没有任何数据（线程未起 / 尚无第一帧）。
// 本函数不上锁、不阻塞，可以在绘制路径里直接调用。
bool take_levels(Levels& out);

// ── 开关与门限（进程级原子量：唯一生效值来源，UI 侧不要另存一份副本造成漂移）──

void set_enabled(bool on);
bool enabled();

// 门限百分比，内部 clamp 到 [kMinLimitPercent, kMaxLimitPercent]（见 sound_lock_math.h）。
// 门限越低压得越狠，因此下限不是 0 而是 10%：0 会把整个系统压成静音，显然是误拖。
void set_limit_percent(int percent);
int limit_percent();

// ── 响应速度（压低 / 恢复快慢：档位 + 自定义值）──
//
// 一次写三样东西（档位、生效的压低响应、生效的恢复时长），因为它们必须同时生效：
// 分开写会让音频线程在两次写入之间读到「新档位 + 旧数值」的组合，表现为一拍异常。
// 生效值仍然只在这里（进程级原子量）：UiState 里的档位/数值只是界面镜像，
// 两个窗口（显示页与将来的设置页）共用同一个真源。
//
// 非自定义档会**忽略**传入的两个自定义值（一律取档位表），因此调用方可以无脑把
// 「当前界面上的数值」传进来，不必自己判断档位。
void set_response_params(sound_lock_math::ResponsePreset preset, int custom_attack_ms,
                         int custom_recovery_ms);
// 当前档位（脏值自动退默认档）。
sound_lock_math::ResponsePreset response_preset();
// 当前**生效**的压低响应 / 恢复时长（毫秒）。自定义档与档位表都经由这里读回，
// 落盘时写的是它俩而不是界面上的输入值。
int attack_ms();
int recovery_ms();

// ── 峰值灵敏度（时域真峰值参与判定的程度，3.15.3）──
//
// 与上面三个档位原子量同款：进程级原子量是唯一生效值来源，UiState 里的字段只是界面镜像。
// 热生效（音频线程每拍读它，改档位不重开采集、不打断正在进行的限幅）。
// **默认 Off**：不设这个档位时判定量与 3.15.2 逐位一致（见 sound_lock_math.h 的
// 「峰值灵敏度」一节）。脏值自动退默认档（Off），绝不退化成最激进的档。
void set_peak_sense(sound_lock_math::PeakSense sense);
sound_lock_math::PeakSense peak_sense();

// ── 可用性（供界面降级展示）──

// false = 当前无法采集（无渲染端点 / COM 不可用 / 端点被独占 / 格式不支持）。
// 关闭开关时恒返回 true：开关没开就谈不上「不可用」，界面不该在这种状态下报错。
bool available();

// 不可用原因（中文，供界面直接展示）。可用时返回空串。
std::string unavailable_reason();

}  // namespace sound_lock
