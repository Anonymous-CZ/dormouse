// 声音锁的纯逻辑：频段划分、功率→幅度百分比、配色档位、包络、目标增益与会话音量映射，
// 响应速度档位（压低 / 恢复快慢的参数表，3.15.2），以及峰值灵敏度档位与「时域真峰值」口径
// （3.15.3：短瞬态不再被 FFT 能量平均低估而漏判）。
//
// 与 slider_math.h / display_page_math.h 同一约定：刻意不 include <windows.h>、
// 不依赖任何 Win32 / GDI+ / GUI 状态，因此绘制、音频线程与单测共用同一份换算 ——
// 「表上显示多少」与「按什么强度压制」不会各算一套。
//
// 口径说明（改这里之前先想清楚这三条）：
//  1) 幅度百分比是**dB 口径**：percent = (db + 60) / 60 * 100，即 0% = -60dBFS、100% = 0dBFS。
//     用 dB 而不是线性幅度，是因为人耳与电平表的观感都是对数的（线性口径下 90% 与 100%
//     在听感上几乎没区别，红线就失去了意义）。
//  2) 由此反推：db = 0.6 * percent - 60，所以「超线 x% 需要压多少 dB」= 0.6x dB，
//     线性增益 = 10^(-0.6x/20) = 10^(-0.03x) —— 见 target_gain。
//  3) 频段功率是**能量求和**（Σ|X|²），不是取最大 bin：宽频噪声的能量本就分散在多个 bin 上，
//     取最大 bin 会让噪声在表上显得比同响度的单频低得多。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "fft.h"

namespace sound_lock_math {

// ───────────────────────── 频段 ─────────────────────────

inline constexpr int kBandCount = 3;

enum class Band { Low = 0, Mid = 1, High = 2 };

// 分界频率：低 20~250Hz / 中 250~2000Hz / 高 2000Hz~Nyquist。
// 20Hz 以下不算人耳可闻，且直流偏置（bin 0）会整体抬高低频段，因此低频下界取 20Hz、
// 并把 bin 0 永远排除在频段之外。
inline constexpr float kLowLoHz = 20.0f;
inline constexpr float kLowHiHz = 250.0f;
inline constexpr float kMidHiHz = 2000.0f;

inline const char* band_label(Band band) {
  switch (band) {
    case Band::Low:
      return "低频";
    case Band::Mid:
      return "中频";
    default:
      return "高频";
  }
}

// 频段对应的 bin 闭区间（first..last，含两端）。
// empty() == true 表示当前采样率下该频段没有可用 bin（采样率过低或参数退化），
// 调用方按「零电平」处理 —— 不要把它当成错误抛出去。
struct BandRange {
  int first = 0;
  int last = -1;
  bool empty() const { return last < first; }
  int count() const { return last < first ? 0 : last - first + 1; }
};

// 采样率与 FFT 点数 → 三段的 bin 区间。
//
// 必须按设备实际上报的 nSamplesPerSec 换算（44.1k / 48k / 96k 都常见），
// 写死 48kHz 会让 96kHz 设备上的分界整体错一倍（低频段跑到中频去）。
// 三段首尾相接、互不重叠：低 [1..cut1]、中 [cut1+1..cut2]、高 [cut2+1..N/2]。
inline BandRange band_range(Band band, float sample_rate, int fft_size = dsp::kFftSize) {
  BandRange r;
  const int nyquist_bin = fft_size / 2;  // 单边谱最高 bin
  // 参数退化（采样率未知 / 点数过小）：三段都返回空，调用方按零电平展示。
  if (!(sample_rate > 0.0f) || nyquist_bin < 3) return r;

  const float scale = static_cast<float>(fft_size) / sample_rate;
  const auto to_bin = [scale, nyquist_bin](float hz) {
    int b = static_cast<int>(hz * scale + 0.5f);
    // bin 0（直流）永远排除：直流偏置不是声音，却会稳稳顶在高电平上。
    b = std::max(b, 1);
    return std::min(b, nyquist_bin);
  };

  const int cut1 = to_bin(kLowHiHz);
  int cut2 = to_bin(kMidHiHz);
  // 采样率低到 2000Hz 也被钳到 Nyquist 时，中/高频段退化为空（不能反过来把低频段挤掉）。
  if (cut2 <= cut1) cut2 = cut1;

  switch (band) {
    case Band::Low:
      r.first = 1;
      r.last = cut1;
      break;
    case Band::Mid:
      r.first = cut1 + 1;
      r.last = cut2;
      break;
    default:  // Band::High
      r.first = cut2 + 1;
      r.last = nyquist_bin;
      break;
  }
  return r;
}

// 频段能量：区间内功率谱求和。越界 / 空区间 / 脏值（非有限、负数）一律当 0 累加，
// 单帧脏数据不该让整段电平变成 NaN 并一路传到界面。
inline float band_power(const float* power, int bin_count, const BandRange& range) {
  if (power == nullptr || range.empty()) return 0.0f;
  float sum = 0.0f;
  for (int k = range.first; k <= range.last; ++k) {
    if (k < 0 || k >= bin_count) continue;
    const float v = power[k];
    if (v > 0.0f && v < 1e30f) sum += v;
  }
  return sum;
}

// 三频段一次算完，避免调用方写三遍同样的循环。
inline void band_powers(const float* power, int bin_count, float sample_rate, float* out_three,
                        int fft_size = dsp::kFftSize) {
  if (out_three == nullptr) return;
  for (int i = 0; i < kBandCount; ++i) {
    out_three[i] = band_power(power, bin_count, band_range(static_cast<Band>(i), sample_rate, fft_size));
  }
}

// ───────────────────────── 幅度换算 ─────────────────────────

// 表的下限：-60dBFS 记 0%。再往下（-80dB）在小音箱上与底噪无从区分。
inline constexpr float kMinDb = -60.0f;
// log10 的零值保护：小于它的功率一律按 kMinDb 处理，避免 -inf 流进后续运算。
inline constexpr float kMinPower = 1e-12f;

inline float db_from_power(float power) {
  if (!(power > 0.0f) || !(power < 1e30f)) return kMinDb;  // NaN / Inf / 0 / 负 → 下限
  const float db = 10.0f * std::log10(std::max(power, kMinPower));
  return std::max(db, kMinDb);
}

// dB → 0~100 百分比（见文件头口径 1）。
inline float percent_from_db(float db) {
  if (!(db > kMinDb)) return 0.0f;  // NaN 也走这一支
  const float percent = (db - kMinDb) / (-kMinDb) * 100.0f;
  return std::clamp(percent, 0.0f, 100.0f);
}

inline float percent_from_power(float power) { return percent_from_db(db_from_power(power)); }

// 时域（样本域）峰值 → 与上面两条口径**同一把尺子**的 0~100%（3.15.3）。
//
// 为什么需要它：FFT 判定读的是「一个窗（1024 点 @48k = 21.3ms）内的功率平均」，Hann 窗还
// 把两端压掉 —— 短瞬态因此被系统性低估：2ms 的满幅 click 摊进 21.3ms 后只剩约 40% 读数，
// 够不到门限，压根不触发压制。时域检波补的就是这一段。
//
// 口径对齐（改这里必须先改 fft.h 的归一化约定）：power 口径下「幅度 1.0、bin 居中的正弦」
// 是 100%，而它的**时域峰值恰好也是 1.0**，所以 20log10(peak) 与 dB 口径同源：
//   percent_from_peak(p) ≡ percent_from_power(p²)   （正弦的功率 = 峰值²）
// 门限红线因此不会漂（用户拖到 80%，两条口径都在 80% 处判越线）。
// 低于 kMinDb（-60dBFS）按 0% 处理：与表的显示下限一致，不把 1e-9 的底噪画成读数。
inline float percent_from_peak(float peak) {
  // NaN / Inf / 0 / 负 → 0%：Inf 尤其不能当成满幅，否则一帧脏数据会让全系统被压到门限之下。
  if (!(peak > 0.0f) || !(peak < 1e30f)) return 0.0f;
  return percent_from_db(20.0f * std::log10(peak));
}

// 每 1 个百分点的 dB 数：percent = (db+60)/60*100 的一次式系数。
inline constexpr float kDbPerPercent = -kMinDb / 100.0f;  // 0.6

// 配色插值位置：0 = 最低（浅绿）、1 = 中间（浅黄）、2 = 最高（浅红）。
// 只给出「在哪两个色标之间、混多少」，具体 RGB 由主题提供（深/浅两套色值不同）——
// 把配色**判断**留在纯逻辑里，单测才能钉死「低=绿、高=红」这条契约。
inline float color_stop(float percent) {
  if (!(percent > 0.0f)) return 0.0f;  // NaN 也走这一支
  return std::clamp(percent / 50.0f, 0.0f, 2.0f);
}

// ───────────────────────── 包络（平滑） ─────────────────────────

// 一阶包络系数：dt_ms 内按 tau_ms 时间常数逼近目标。tau <= 0 视为瞬时（系数 1）。
// 用指数式而不是「固定步进」：后者在不同刷新率下的手感会不一致。
inline float envelope_coef(float dt_ms, float tau_ms) {
  if (!(dt_ms > 0.0f)) return 0.0f;
  if (!(tau_ms > 0.0f)) return 1.0f;
  const float c = 1.0f - std::exp(-dt_ms / tau_ms);
  return std::clamp(c, 0.0f, 1.0f);
}

// 一阶逼近。current 为 NaN 时直接跳到 target（自愈：不要让脏值永久卡住包络）。
inline float smooth_toward(float current, float target, float coef) {
  if (!(current == current)) return target;
  if (!(target == target)) return current;
  return current + (target - current) * std::clamp(coef, 0.0f, 1.0f);
}

// 电平包络：上升快（attack）、回落慢（release）—— 表跟得上，又不会在数字间抽搐。
inline float smooth_level(float current, float target, float attack_coef, float release_coef) {
  return smooth_toward(current, target, target > current ? attack_coef : release_coef);
}

// 增益包络：下降快（attack，超线立刻压下去）、回升慢（release，避免「抽气」似的音量呼吸）。
// 注意方向与 smooth_level 相反：增益是「降=attack」。
inline float smooth_gain(float current, float target, float attack_coef, float release_coef) {
  return smooth_toward(current, target, target < current ? attack_coef : release_coef);
}

// 快速检测包络（3.15.2）：**瞬时攻击 + max-hold + 回落**，供限幅判定使用。
//
// 它刻意与「表上显示的电平」（smooth_level，升快降慢）分成两份口径：
//   判定要的是「现在到底有没有超线」—— 晚几十毫秒就等于用户已经听到那一下爆音；
//   显示要的是「别在数字之间抽搐」—— 表抽动会被当成故障。
// 改造前两者共用一条 60ms 攻击的显示包络，于是为了让表好看就必须牺牲响应速度，
// 表现为「第一次超线要等零点几秒才压下去」。分成两份后，表的手感完全不变，
// 判定却是即时的。
//
// 三个语义：
//   ① 新高立刻采用（不等任何平滑）—— 攻击零延迟；
//   ② hold_hops 拍内不回落 —— 滤掉单帧抖动造成的目标增益抖动（那是「抽气」的来源）；
//   ③ 保持耗尽后按 release_coef 回落 —— 越线一消失就能迅速抬回，恢复不被拖着。
//
// 脏值防护：current / raw 为 NaN 都不能把判定峰值锁死（锁高就永久限幅，锁 NaN 就永久失效）。
inline float fast_peak(float current, float raw, int& hold_left, int hold_hops,
                       float release_coef) {
  if (!(current == current)) current = 0.0f;  // NaN 自愈：由下一次读数重新建立
  if (!(raw == raw)) raw = 0.0f;              // NaN 读数按 0：只可能回落，不可能顶高
  if (raw >= current) {
    hold_left = hold_hops;  // 新高：立刻采用并重新起算保持
    return raw;
  }
  if (hold_left > 0) {
    --hold_left;
    return current;  // 保持期内无视更低读数
  }
  return smooth_toward(current, raw, release_coef);
}

// ───────────────────────── 增益与音量映射 ─────────────────────────

// 门限：峰值达到或低于它就不压（返回 1.0）。
inline bool is_limiting(float peak_percent, float limit_percent) {
  // +0.5 的容差：包络与刷新都有抖动，贴着红线来回跳会让「限幅中」提示闪个不停。
  return peak_percent > limit_percent + 0.5f;
}

// 让峰值恰好回到门限所需的**线性增益**（1.0 = 不压）。
// 推导：db = 0.6 * percent - 60 ⇒ Δdb = 0.6 * (limit - peak)（负数），
//       增益 = 10^(Δdb/20) = 10^(-0.03 * (peak - limit))。
// 例：超线 20% ⇒ 10^-0.6 ≈ 0.251（约 -12dB）。
inline float target_gain(float peak_percent, float limit_percent) {
  if (!(peak_percent > limit_percent)) return 1.0f;  // 含 NaN 防护：NaN 比较为 false 即不压
  const float over_percent = peak_percent - limit_percent;
  const float over_db = over_percent * kDbPerPercent;
  const float gain = std::pow(10.0f, -over_db / 20.0f);
  return std::clamp(gain, 0.0f, 1.0f);
}

// 三频段峰值（用于「任一频段超线就压」）。
inline float peak_percent(const float* percents) {
  if (percents == nullptr) return 0.0f;
  float peak = 0.0f;
  for (int i = 0; i < kBandCount; ++i) {
    const float v = percents[i];
    if (v == v && v > peak) peak = v;  // NaN 不参与比较
  }
  return peak;
}

// 门限百分比规范化：0 会让所有声音被压成静音（显然是误拖），下限取 10%。
inline constexpr int kDefaultLimitPercent = 80;
inline constexpr int kMinLimitPercent = 10;
inline constexpr int kMaxLimitPercent = 100;

// 越线频段掩码（bit0 低 / bit1 中 / bit2 高）→ 中文列举。
// 状态行要写清楚「谁越了线」（宽带压制下用户最容易困惑的正是「到底是谁在压制」），
// 而按频段名拼字符串这种活放在纯逻辑里才能单测：措辞、顺序、空掩码的退化都由断言钉死。
inline std::string over_bands_label(uint32_t mask) {
  std::string out;
  for (int i = 0; i < kBandCount; ++i) {
    if ((mask & (1u << i)) == 0) continue;
    if (!out.empty()) out += "/";
    out += band_label(static_cast<Band>(i));
  }
  return out;  // mask == 0 → 空串（调用方自行决定退化文案）
}

// 越线频段掩码 → bit 数（0..3）。
inline int over_bands_count(uint32_t mask) {
  int n = 0;
  for (int i = 0; i < kBandCount; ++i) {
    if ((mask & (1u << i)) != 0) ++n;
  }
  return n;
}

// 逐段判定「谁越了线」：bit i = 第 i 段超过门限（含与 is_limiting 相同的容差）。
// 传入的应当是**未平滑**的瞬时百分比：平滑值滞后几十毫秒，会得出「低频越线」而实际早已过去。
inline uint32_t over_band_mask(const float* percents, float limit_percent) {
  if (percents == nullptr) return 0;
  uint32_t mask = 0;
  for (int i = 0; i < kBandCount; ++i) {
    if (is_limiting(percents[i], limit_percent)) mask |= (1u << i);
  }
  return mask;
}

// 掩码保持：新判定非 0 时重置保持计数并采用它；否则每拍递减，归零才把掩码撤下。
// 判定每 20ms 一次，不保持的话界面文案会每 20ms 闪一次；保持又不能无限长，
// 否则「已经不越线了」还挂着旧结论。hold_ticks 由调用方持有（每拍传入）。
inline uint32_t hold_over_mask(uint32_t previous, uint32_t fresh, int& hold_ticks,
                               int hold_ticks_max) {
  if (fresh != 0) {
    hold_ticks = hold_ticks_max;
    return fresh;
  }
  if (hold_ticks > 0 && --hold_ticks == 0) return 0;
  return previous;
}

// 线性增益 → 施加了多大的衰减（dB，0 = 没压）。gain <= 0 按 80dB 封顶（不把 -inf 交给界面），
// NaN 走「没压」那一支（脏数据不该显示成「正在限幅 80dB」）。
inline float attenuation_db(float gain) {
  if (!(gain < 0.999f)) return 0.0f;
  if (!(gain > 1e-4f)) return 80.0f;
  return -20.0f * std::log10(gain);
}

// ───────────────────────── 表头「需不需要重画」的判定 ─────────────────────────

// 一次「表上画了什么」的快照：**只含真正影响像素的字段**。
//
// 它是「电平没变就一个像素都不重画」这条优化的判据（3.12.3）：开着声音锁但没放声音
// （电平表最常待的状态）时，每 100ms 一次整窗 GDI+ 重绘是纯浪费 —— 实测约 8ms/帧，
// 10Hz 就是 ~8% 单核。判定口径必须与绘制严格一致：多算一个不影响像素的字段只会白重绘，
// 少算一个就会漏画（表停在旧值上）。
struct MeterPixels {
  int bands[kBandCount] = {0, 0, 0};  // 三条条的幅度（**取整**：绘制用的就是这个整数）
  int limit_percent = kDefaultLimitPercent;  // 门限红线位置
  int atten_db = 0;                   // 状态行里显示的整数 dB
  uint32_t over_mask = 0;             // 状态行的「谁越线」
  // 本拍是**时域真峰值**（而不是 FFT 频段）触发压制的（3.15.3）。
  // 它必须进这份快照：状态行的文案由它决定（没有它就只能把这种合法情形说成
  // 「正在恢复音量」，与「明明在压」自相矛盾），而文案属于像素。
  bool transient_trigger = false;
  bool limiting = false;
  bool attenuating = false;
  bool silent = false;
  bool levels_seen = false;
  bool available = true;
  std::string reason;  // 降级原因（不可用时状态行直接展示它）
};

inline bool same_meter_pixels(const MeterPixels& a, const MeterPixels& b) {
  for (int i = 0; i < kBandCount; ++i) {
    if (a.bands[i] != b.bands[i]) return false;
  }
  return a.limit_percent == b.limit_percent && a.atten_db == b.atten_db &&
         a.over_mask == b.over_mask && a.transient_trigger == b.transient_trigger &&
         a.limiting == b.limiting && a.attenuating == b.attenuating && a.silent == b.silent &&
         a.levels_seen == b.levels_seen && a.available == b.available && a.reason == b.reason;
}

inline int normalize_limit_percent(int percent) {
  return std::clamp(percent, kMinLimitPercent, kMaxLimitPercent);
}

// 会话基准音量（用户设定的 0~100）× 增益 → 实际该下发的音量（0~100）。
// gain 为 NaN / 非正时直接给 0（静音）：宁可压过头，也不要把超线的声音原样放出去。
inline int volume_with_gain(int base_volume, float gain) {
  const int base = std::clamp(base_volume, 0, 100);
  if (!(gain > 0.0f)) return 0;
  const float scaled = static_cast<float>(base) * std::min(gain, 1.0f);
  return std::clamp(static_cast<int>(scaled + 0.5f), 0, 100);
}

// 是否需要真的写一次设备。会话写入虽是轻量 COM 调用，但 20ms 一次 × N 条会话也会把混音器刷爆，
// 因此只有变化达到 min_delta（音量单位）才写。
inline bool volume_needs_write(int applied, int next, int min_delta = 1) {
  return std::abs(next - applied) >= std::max(min_delta, 1);
}

// ───────── 会话基准音量 / 用户接管裁决（3.23.11）─────────
//
// 这两件判定必须由纯逻辑定义：它们一旦退回旧行为，症状都是「音量被悄悄改坏」而不是崩溃，
// 现场只能靠用户描述，任何一处漂移都无法从界面上看出来。
//
// resolve_base_volume 修的是「音量棘轮」：Windows 的逐程序音量是**按程序持久化**的，
// 会话被重建（播放器换曲、浏览器换流、进程重启）之后，新会话直接继承我们刚压过的音量。
// 旧实现把「首次见到的设备值」当基准，于是每重建一次就再乘一次增益：100 → 30 → 9 → 2…
// 表现就是「过几秒自己又低一截、怎么调都调不回来、退出后也回不去」。
//   exact（同一 (pid, session_id) 的旧记）优先 —— 那是同一条会话的真基准；
//   owing（同一进程的另一条会话还欠着恢复）次之 —— 新会话继承的正是我们压低后的值；
//   两者都没有，才把设备当前值当基准（第一次见到这个程序，我们确实没动过它）。
inline int resolve_base_volume(int observed, bool has_exact, int exact_base, bool has_owing,
                               int owing_base) {
  if (has_exact) return std::clamp(exact_base, 0, 100);
  if (has_owing) return std::clamp(owing_base, 0, 100);
  return std::clamp(observed, 0, 100);
}

// 观察值 vs 上次下发值的三态裁决：
//   None    —— 一致（或我们从没写过这条会话）→ 按正常流程继续压制；
//   Pending —— 不一致但还没到确认轮数 → **这一拍绝对不要写**。关键就在这个「不写」：
//              旧实现在计数的同时照旧把自己算好的值写回去，观察值立刻被抹平，计数
//              永远到不了阈值，于是「用户接管」形同虚设 —— 用户在混音器里怎么调都会
//              在 20~100ms 内被压回去（症状：「怎么调都调不回来」）；
//   Adopt   —— 连续 confirm_rounds 轮都不符 → 认定用户接管：退出管辖，不再压、
//              也不在回升时覆盖他的值。
enum class VolumeConflict { None, Pending, Adopt };

inline VolumeConflict note_observed_volume(int observed, int applied, int& mismatch,
                                           int confirm_rounds = 2, int delta = 4) {
  if (applied < 0 || std::abs(observed - applied) < std::max(delta, 1)) {
    mismatch = 0;
    return VolumeConflict::None;
  }
  if (++mismatch >= std::max(confirm_rounds, 1)) return VolumeConflict::Adopt;
  return VolumeConflict::Pending;
}

// ───────────────────────── 门限红线几何 ─────────────────────────
//
// 放在纯逻辑层而不是各页面各写一份：红线的「画在哪」（widgets / 页面绘制）与
// 「拖到哪」（window.cpp / quick_panel 的鼠标换算）必须同源，否则会漂移成
// 「鼠标与红线差几十像素，怎么拖都对不准」。
//
// 尺度约定：三条平行条**各自独立**，每条的红线都落在**它自己**的 0~100% 上
// （低频条 80% 与高频条 80% 是同一比例、不同像素位置）。因此换算一律按单条传参。
inline constexpr float kLimitLineW = 3.0f;  // 红线粗细（逻辑像素）

// 百分比 → 红线中心 x。0% 贴条左缘内侧、100% 贴右缘内侧（线不退到条外去）。
inline float limit_line_x(float bar_x, float bar_w, int percent) {
  const int p = normalize_limit_percent(percent);
  const float inner = std::max(bar_w - kLimitLineW, 0.0f);
  return bar_x + kLimitLineW * 0.5f + inner * (static_cast<float>(p) / 100.0f);
}

// 像素 x → 百分比（按同一条的尺度换算并钳制）。
// 条宽不足以容纳红线（bar_w <= kLimitLineW）时退回下限：宁可不改，也不要除出一个荒谬值。
inline int limit_percent_from_x(float px, float bar_x, float bar_w) {
  const float inner = bar_w - kLimitLineW;
  if (!(inner > 0.0f)) return kMinLimitPercent;
  const float t = (px - bar_x - kLimitLineW * 0.5f) / inner;
  return normalize_limit_percent(static_cast<int>(std::lround(t * 100.0f)));
}

// ───────────────────────── 响应速度档位（3.15.2） ─────────────────────────
//
// 为什么要有这一节：声音锁的「压低」与「恢复」是两条独立的包络，过去两者的一阶时间常数
// 写死在 sound_lock.cpp 的常量里（增益攻击 8ms、释放 400ms），用户嫌「第一次压低慢半拍、
// 恢复更慢」时只能改代码重编。这里把两者变成**用户可选的档位 + 自定义值**，并让
// 「界面显示什么」与「音频线程按什么压」共用同一份表（本头不依赖 Win32，可单测）。
//
// 口径（改之前先读）：
//   · attack_ms：**增益攻击时间常数** —— 增益由当前值向目标值下降时的一阶时间常数。
//     越小压得越急（瞬态更早被压住，但更容易听出「抽一下」）；越大越像慢慢拧小音量。
//   · recovery_ms：**总恢复时长**，不是时间常数。语义是「从满压制（增益 0）回升到音量
//     写回基准值（增益 0.999）所需的毫秒数」，内部按 tau = recovery_ms / 7 换算
//     （见 recovery_tau_ms 的推导）。用「总时长」而不是「时间常数」是因为后者在界面上
//     没法解释：用户看到 400ms 会以为半秒就回来了，实际指数尾巴要拖到 2 秒。
//
// 约定：档位只决定「快慢」，不改变能力边界 —— 任何档位下检测都是瞬时的（见
// sound_lock.cpp 的检测包络），档位只作用于增益的压低与回升曲线。
enum class ResponsePreset { Sensitive = 0, Standard = 1, Smooth = 2, Custom = 3 };

inline constexpr int kResponsePresetCount = 4;
inline constexpr ResponsePreset kDefaultResponsePreset = ResponsePreset::Standard;

// 默认档（标准）的参数。写在这里而不是散在界面与音频线程里：下面是单测的断言基准。
inline constexpr int kDefaultAttackMs = 8;
inline constexpr int kDefaultRecoveryMs = 800;

// 自定义值的合法区间。下限存在是因为「0 或 1ms」在听感上等于瞬变（增益一拍跳完，
// 那就是爆音）；上限存在是因为超过几秒的恢复已经不像「音量恢复」而像「音量被人偷偷
// 调小了再慢慢拧回来」。区间同时是配置读入的钳制口径（手改坏配置文件不会得到荒谬值）。
inline constexpr int kMinAttackMs = 2;
inline constexpr int kMaxAttackMs = 200;
inline constexpr int kMinRecoveryMs = 150;
inline constexpr int kMaxRecoveryMs = 4000;

struct ResponseParams {
  int attack_ms = kDefaultAttackMs;
  int recovery_ms = kDefaultRecoveryMs;
};

inline int normalize_attack_ms(int ms) { return std::clamp(ms, kMinAttackMs, kMaxAttackMs); }
inline int normalize_recovery_ms(int ms) {
  return std::clamp(ms, kMinRecoveryMs, kMaxRecoveryMs);
}

// 档位 ↔ 分段控件下标（界面按 0..3 排列）。越界一律退默认档：
// 「差一位」读到相邻档只是手感差异，但读到不存在的档位会让参数表取到随机值。
inline ResponsePreset preset_at(int index) {
  switch (index) {
    case 0:
      return ResponsePreset::Sensitive;
    case 1:
      return ResponsePreset::Standard;
    case 2:
      return ResponsePreset::Smooth;
    case 3:
      return ResponsePreset::Custom;
    default:
      return kDefaultResponsePreset;
  }
}

inline int preset_index(ResponsePreset preset) {
  switch (preset) {
    case ResponsePreset::Sensitive:
      return 0;
    case ResponsePreset::Smooth:
      return 2;
    case ResponsePreset::Custom:
      return 3;
    case ResponsePreset::Standard:
    default:
      return 1;
  }
}

// 档位 → 参数。Custom 没有表项（取值由用户给），这里退化为默认档的值；
// 真正要拿「生效参数」的调用方一律走 resolve_params。
inline ResponseParams preset_params(ResponsePreset preset) {
  switch (preset) {
    case ResponsePreset::Sensitive:
      return ResponseParams{4, 400};
    case ResponsePreset::Smooth:
      return ResponseParams{20, 1500};
    case ResponsePreset::Standard:
    case ResponsePreset::Custom:
    default:
      return ResponseParams{};
  }
}

// 生效参数：非自定义档用档位表（**忽略**用户上次的自定义值 —— 否则「切回标准」看着像没生效），
// 自定义档用用户值并钳制。
inline ResponseParams resolve_params(ResponsePreset preset, int custom_attack_ms,
                                     int custom_recovery_ms) {
  if (preset != ResponsePreset::Custom) return preset_params(preset);
  return ResponseParams{normalize_attack_ms(custom_attack_ms),
                        normalize_recovery_ms(custom_recovery_ms)};
}

// 恢复时间常数：总时长 / 7。
// 推导：增益从 0 指数回升到 0.999（音频线程在跨过它时把基准音量写回）需要
// ln(1/0.001) = 6.9078 个时间常数，取 7 让「设置里填多长，实际就多长」。
// 想让这条口径继续成立，就不要再在别处叠一层释放平滑（会二次拖长尾巴）。
inline float recovery_tau_ms(int recovery_ms) {
  return static_cast<float>(normalize_recovery_ms(recovery_ms)) / 7.0f;
}

// 档位 ↔ 配置键（config.toml 的 soundLockSpeed）。键名刻意用英文小写：
// 配置文件会被用户直接打开看，中文键在 TOML 里既难打也容易因编码而出错。
inline const char* preset_key(ResponsePreset preset) {
  switch (preset) {
    case ResponsePreset::Sensitive:
      return "sensitive";
    case ResponsePreset::Smooth:
      return "smooth";
    case ResponsePreset::Custom:
      return "custom";
    case ResponsePreset::Standard:
    default:
      return "standard";
  }
}

// 配置键 → 档位。缺键 / 被手改坏 → 退回调用方给的默认档（不退化成相邻档）。
inline ResponsePreset preset_from_key(const std::string& key, ResponsePreset fallback) {
  for (int i = 0; i < kResponsePresetCount; ++i) {
    const ResponsePreset candidate = preset_at(i);
    if (key == preset_key(candidate)) return candidate;
  }
  return fallback;
}

// 界面文案（分段控件与状态行共用一份，避免两处各写一套措辞而漂移）。
inline const char* preset_label(ResponsePreset preset) {
  switch (preset) {
    case ResponsePreset::Sensitive:
      return "灵敏";
    case ResponsePreset::Smooth:
      return "舒缓";
    case ResponsePreset::Custom:
      return "自定义";
    case ResponsePreset::Standard:
    default:
      return "标准";
  }
}

// ───────────────────────── 峰值灵敏度（时域真峰值，3.15.3） ─────────────────────────
//
// 为什么要有这一节：判定量原来只有「FFT 三频段在 21.3ms 窗内的**功率平均**」一条口径，
// 短瞬态被系统性低估（2ms 的满幅 click 只剩约 40% 读数），于是**根本不触发**压制 ——
// attack 时间常数调得再小也救不回「根本没触发」这一档。
//
// 这里补一条**时域真峰值**检波（采样路径上按约 1ms 的子块取 |x| 峰值，见 sound_lock.cpp），
// 与 FFT 判定取**较大者**参与门限比较：
//   · 时域检波没有频段归属，因此**不参与**「谁越线」（over_mask 仍只由 FFT 产出），
//     只负责「更早触发」；触发了什么由 Levels::transient_trigger 单独告诉界面；
//   · 「关闭」档（**默认**）让时域项完全不参与 —— 行为与 3.15.2 逐位一致，作为回归基线。
//
// 「关闭」作为默认值是刻意的：开启后鼓点 / 打击类瞬态会比现在更常被压低，那属于改变听感，
// 必须由用户自己选，而不是升级上来就被改。代价（CPU 略增、瞬态更常被压）写在
// peak_sense_cost_hint 里，由界面常驻展示，不靠用户去翻文档。
enum class PeakSense { Off = 0, Conservative = 1, Standard = 2, Aggressive = 3 };

inline constexpr int kPeakSenseCount = 4;
inline constexpr PeakSense kDefaultPeakSense = PeakSense::Off;

// 档位 → 生效参数。
//   enabled    = 时域项是否参与判定（仅 Off 为 false）；
//   offset_db  = 时域读数参与取大**之前先减掉**的 dB 裕量。用「一个 dB 数」而不是第二根
//                门限线：用户只需要理解一根红线，档位只是它的灵敏度。裕量越大，时域读数
//                要明显高过 FFT 读数才算数（越保守）；激进档为 0 = 直接取 max。
// 偏移只会**收紧**时域项（不会放宽门限）：时域读数低于 FFT 时一律取 FFT，这一点由
// fused_peak_percent 保证，与这里的正负号约定配套。
struct PeakSenseParams {
  bool enabled = false;
  float offset_db = 0.0f;
};

inline PeakSenseParams peak_sense_params(PeakSense sense) {
  switch (sense) {
    case PeakSense::Conservative:
      return PeakSenseParams{true, 10.0f};  // ≈17% 偏移：只有明显高于 FFT 读数才赢
    case PeakSense::Standard:
      return PeakSenseParams{true, 5.0f};   // ≈8% 偏移
    case PeakSense::Aggressive:
      return PeakSenseParams{true, 0.0f};   // 直接取 max，最不容易放过瞬态
    case PeakSense::Off:
    default:
      // 脏档位退化为「关闭」而不是最激进的档：宁可少压，也不要因为一个越界值把
      // 用户的系统压得比原版更狠。
      return PeakSenseParams{false, 0.0f};
  }
}

// 档位 ↔ 界面分段控件下标。越界一律退默认档（读到不存在的档位会让参数表取到随机值）。
inline PeakSense peak_sense_at(int index) {
  switch (index) {
    case 0:
      return PeakSense::Off;
    case 1:
      return PeakSense::Conservative;
    case 2:
      return PeakSense::Standard;
    case 3:
      return PeakSense::Aggressive;
    default:
      return kDefaultPeakSense;
  }
}

inline int peak_sense_index(PeakSense sense) {
  switch (sense) {
    case PeakSense::Conservative:
      return 1;
    case PeakSense::Standard:
      return 2;
    case PeakSense::Aggressive:
      return 3;
    case PeakSense::Off:
    default:
      return 0;
  }
}

// 档位 ↔ 配置键（config.toml 的 soundLockPeakSense）。与预设档同一约定：英文小写，
// 配置文件会被用户直接打开看。「off」也写成键而不是「缺键」，这样用户能显式表达
// 「我知道有这功能，但我不开」，与「缺键」在语义上就不需要区分了。
inline const char* peak_sense_key(PeakSense sense) {
  switch (sense) {
    case PeakSense::Conservative:
      return "conservative";
    case PeakSense::Standard:
      return "standard";
    case PeakSense::Aggressive:
      return "aggressive";
    case PeakSense::Off:
    default:
      return "off";
  }
}

// 配置键 → 档位。缺键 / 被手改坏 → 退回调用方给的默认档（不退化成相邻档）。
// 注意默认档是「关闭」：老配置文件没有这个键，读上来必须等价旧版行为。
inline PeakSense peak_sense_from_key(const std::string& key, PeakSense fallback) {
  for (int i = 0; i < kPeakSenseCount; ++i) {
    const PeakSense candidate = peak_sense_at(i);
    if (key == peak_sense_key(candidate)) return candidate;
  }
  return fallback;
}

// 界面文案（分段控件每格 + 状态行共用一份，避免两处各写一套措辞而漂移）。
inline const char* peak_sense_label(PeakSense sense) {
  switch (sense) {
    case PeakSense::Conservative:
      return "保守";
    case PeakSense::Standard:
      return "标准";
    case PeakSense::Aggressive:
      return "激进";
    case PeakSense::Off:
    default:
      return "关闭";
  }
}

// 代价提示（档位行下方常驻小字，**必须如实**且必须入界面，不能只写在文档里）。
//
// 实测口径：本功能不新增堆分配、不新增线程、不新增锁，增量是「每采样一次取绝对值与比较 +
// 每 ~1ms 一次包络更新」（@48k 约 9.6 万次/秒标量算术），相对既有的每秒十余次跨进程会话
// 枚举与 1024 点 FFT 属于噪声量级。因此 CPU 说「略增」、内存说「几乎不变」——
// 夸大开销会让用户不敢开，隐瞒影响则会让他莫名其妙地觉得「声音变小了」。
// 唯一需要用户认真权衡的是对声音的影响：短瞬态（鼓点 / 打击类）会更常被压低。
inline const char* peak_sense_cost_hint(PeakSense sense) {
  return sense == PeakSense::Off
             ? "开启后：CPU 略增、内存几乎不变；鼓点等短瞬态会更常被压低"
             : "已开启：CPU 略增；鼓点等短瞬态会更常被压低，长音不受影响";
}

// 判定融合：FFT 判定峰值 与 时域真峰值 取较大者。
//
// 两个入参都是**已经各自做过包络**的判定量：FFT 侧是 detect_peak_（按 20ms hop 驱动，
// 带 max-hold 滤抖动），时域侧是子块包络（按 ~1ms 驱动）。融合本身不做任何时间换算，
// 因此可以放在比分析节拍快得多的节拍上执行 —— 这正是「时域检波能提前几十毫秒触发」的关键：
// 若把融合塞进 20ms 的 FFT 节拍里，时域检波再快也要等一个 hop。
//
// 语义边界（三条都不能破）：
//   ① params.enabled == false → 直接返回 FFT 峰值，**逐位**等价旧行为（回归基线）；
//   ② 时域项只可能**提前触发**，不可能放宽门限（低于 FFT 时一律取 FFT）；
//   ③ 任何一边是脏值（NaN / 负 / 越界）都归一化，不产生 NaN 或 >100 的判定量 ——
//      NaN 会让 target_gain 走「不压」那一支，等于一帧脏数据就放开限幅。
inline float fused_peak_percent(float fft_peak_percent, float td_peak_percent,
                                const PeakSenseParams& params) {
  const bool fft_usable = (fft_peak_percent == fft_peak_percent) && fft_peak_percent > 0.0f;
  const float fft_peak = fft_usable ? fft_peak_percent : 0.0f;
  // 关闭档 / 时域读数脏：只用 FFT 口径。上限钳在 100（peak_percent 已保证，这里是覆盖标量入口）。
  if (!params.enabled || !(td_peak_percent == td_peak_percent)) {
    return std::min(fft_peak, 100.0f);
  }
  // 负数裕量视为 0：偏移只能收紧时域项，不能反过来把门限偷偷调低。
  const float offset_percent = std::max(params.offset_db, 0.0f) / kDbPerPercent;
  const float td_peak = td_peak_percent - offset_percent;
  return std::clamp(td_peak > fft_peak ? td_peak : fft_peak, 0.0f, 100.0f);
}

// 增益包络（3.15.3）：新一次越线的**第一拍直达目标值**，其后才按一阶曲线逼近。
//
// 为什么首拍要直达：压制目标值本身就是「让峰值回到门限」所需的那一个增益，首拍再走
// attack 一阶逼近，等于白送几个毫秒的过冲 —— 而 attack 档位越小，用户越期望「当下就压住」。
// 抽气抑制依赖的是**恢复期**斜率，与首拍无关，因此这里对回升方向完全不插手。
//
// engaging = 「上一拍还是满增益（≥0.999）而本拍目标已经低于 1」= 新一次越线的首拍，
// 由调用方判定后传入 —— 纯逻辑层不持有任何历史状态，便于单测钉死这条语义。
inline float apply_gain_envelope(float current, float target, float attack_coef,
                                 float release_coef, bool engaging) {
  if (!(target == target)) return current;  // 脏目标值：保持现状（首拍直达也不接受它）
  // 首拍直达只在「要往下压」时生效：engaging 传错而目标更高时必须退回曲线，
  // 否则限幅就成了「抬音量」——那比压得慢危险得多。
  if (engaging && (!(current == current) || target < current)) return target;
  return smooth_gain(current, target, attack_coef, release_coef);
}

}  // namespace sound_lock_math
