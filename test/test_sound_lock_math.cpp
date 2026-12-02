// 单元测试：声音锁纯逻辑（src/sound_lock_math.h）。
// 该头刻意不 include <windows.h>，也不依赖 GDI+，因此本测试可独立链接运行。
//
// 覆盖点：dB↔百分比口径、配色档位、包络方向（电平「升快降慢」/ 增益「降快升慢」）、
// 目标增益推导、门限规范化、会话基准音量 × 增益的映射与写入节流、频段功率求和的脏值防护、
// 越线频段掩码与保持、衰减 dB、「表头需不需要重画」的像素快照比对（3.12.3 省电判据）、
// 响应速度档位的参数表 / 钳制 / 配置键与「恢复总时长」口径（3.15.2）、
// 峰值灵敏度档位 / 时域真峰值口径 / 首拍直达增益包络（3.15.3），
// 以及会话基准音量裁决与「用户接管」三态（3.23.12，音量棘轮与压不回来的那两个根因）。
// 这些都是「表上看到的」与「实际压下去的」之间的一致性契约：任一条错掉，界面都仍像在工作。
#include <cmath>
#include <cstdio>
#include <limits>

#include "sound_lock_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

#define CHECK_NEAR(actual, expected, name)                                    \
  do {                                                                        \
    const double a_ = static_cast<double>(actual);                            \
    const double e_ = static_cast<double>(expected);                          \
    if (std::fabs(a_ - e_) <= 1e-4) {                                         \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=%.6f expected=%.6f)\n", name, a_, e_);   \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using namespace sound_lock_math;

// dB ↔ 百分比口径：0dBFS = 100%，-60dBFS = 0%，两端钳制。
void test_percent_mapping() {
  CHECK_NEAR(percent_from_db(0.0f), 100.0f, "0dBFS → 100%");
  CHECK_NEAR(percent_from_db(-60.0f), 0.0f, "-60dBFS → 0%");
  CHECK_NEAR(percent_from_db(-30.0f), 50.0f, "-30dBFS → 50%（线性于 dB）");
  CHECK_NEAR(percent_from_db(-70.0f), 0.0f, "低于下限钳到 0%");
  CHECK_NEAR(percent_from_db(6.0f), 100.0f, "高于 0dBFS 钳到 100%");

  CHECK_NEAR(db_from_power(1.0f), 0.0f, "功率 1.0 → 0dB");
  CHECK_NEAR(db_from_power(0.25f), -6.0206f, "功率 0.25 → 约 -6dB");
  CHECK_NEAR(db_from_power(0.0f), kMinDb, "功率 0 → 下限（不产生 -inf）");
  CHECK_NEAR(db_from_power(-1.0f), kMinDb, "负功率 → 下限");
  CHECK_NEAR(db_from_power(std::nanf("")), kMinDb, "NaN 功率 → 下限");
  CHECK_NEAR(percent_from_db(std::nanf("")), 0.0f, "NaN dB → 0%");

  CHECK_NEAR(percent_from_power(1.0f), 100.0f, "功率 1.0 → 100%");
  CHECK_NEAR(percent_from_power(0.25f), 89.9656f, "功率 0.25 ≈ 90%（-6dB 处）");
}

// 配色档位：低=0（浅绿）、中=1（浅黄）、高=2（浅红），超界钳制、NaN 归 0。
void test_color_stop() {
  CHECK_NEAR(color_stop(0.0f), 0.0f, "0% → 色标 0（浅绿）");
  CHECK_NEAR(color_stop(25.0f), 0.5f, "25% → 绿黄中间");
  CHECK_NEAR(color_stop(50.0f), 1.0f, "50% → 色标 1（浅黄）");
  CHECK_NEAR(color_stop(75.0f), 1.5f, "75% → 黄红中间");
  CHECK_NEAR(color_stop(100.0f), 2.0f, "100% → 色标 2（浅红）");
  CHECK_NEAR(color_stop(180.0f), 2.0f, "超过 100% 钳到红端");
  CHECK_NEAR(color_stop(-5.0f), 0.0f, "负值钳到绿端");
  CHECK_NEAR(color_stop(std::nanf("")), 0.0f, "NaN → 绿端（不产生 NaN 颜色）");
}

// 包络系数与方向：电平「升快降慢」，增益「降快升慢」。
void test_envelope() {
  CHECK_NEAR(envelope_coef(20.0f, 0.0f), 1.0f, "tau=0 → 瞬时系数 1");
  CHECK_NEAR(envelope_coef(0.0f, 50.0f), 0.0f, "dt=0 → 系数 0（不跳变）");
  const float c20_100 = envelope_coef(20.0f, 100.0f);
  CHECK(c20_100 > 0.15f && c20_100 < 0.25f, "20ms/100ms 时间常数 → 系数约 0.18");

  // 电平：目标更高 → 用 attack；目标更低 → 用 release。
  CHECK_NEAR(smooth_level(0.0f, 100.0f, 0.5f, 0.0f), 50.0f, "电平上升走 attack 系数");
  CHECK_NEAR(smooth_level(100.0f, 0.0f, 0.0f, 0.5f), 50.0f, "电平回落走 release 系数");

  // 增益：目标更低（要压下去）→ 用 attack；回升 → 用 release。方向与电平相反。
  CHECK_NEAR(smooth_gain(1.0f, 0.5f, 0.5f, 0.0f), 0.75f, "增益下降走 attack 系数");
  CHECK_NEAR(smooth_gain(0.5f, 1.0f, 0.0f, 0.5f), 0.75f, "增益回升走 release 系数");

  CHECK_NEAR(smooth_toward(std::nanf(""), 42.0f, 0.5f), 42.0f, "current 为 NaN → 直接跳到目标（自愈）");
  CHECK_NEAR(smooth_toward(10.0f, std::nanf(""), 0.5f), 10.0f, "target 为 NaN → 保持原值");
}

// 目标增益：不超线 = 1.0；超线 x% 压 0.6x dB。
void test_target_gain() {
  CHECK_NEAR(target_gain(50.0f, 80.0f), 1.0f, "未超线 → 增益 1.0");
  CHECK_NEAR(target_gain(80.0f, 80.0f), 1.0f, "恰好贴线 → 增益 1.0");
  // 超线 20% = 12dB → 10^(-0.6) ≈ 0.2512
  CHECK_NEAR(target_gain(100.0f, 80.0f), 0.2512f, "超线 20% → 增益约 0.251（-12dB）");
  // 超线 10% = 6dB → 10^(-0.3) ≈ 0.5012
  CHECK_NEAR(target_gain(60.0f, 50.0f), 0.5012f, "超线 10% → 增益约 0.501（-6dB）");
  CHECK_NEAR(target_gain(std::nanf(""), 80.0f), 1.0f, "峰值 NaN → 不压（保守给 1.0）");

  CHECK(!is_limiting(80.0f, 80.0f), "贴线不算限幅中（避免提示闪烁）");
  CHECK(is_limiting(81.0f, 80.0f), "越过容差才算限幅中");
}

// 三频段峰值：取最大的一段，NaN 不参与。
void test_peak() {
  const float bands[3] = {10.0f, 90.0f, 30.0f};
  CHECK_NEAR(peak_percent(bands), 90.0f, "峰值取三频段最大者");
  const float nan_bands[3] = {std::nanf(""), 42.0f, std::nanf("")};
  CHECK_NEAR(peak_percent(nan_bands), 42.0f, "NaN 频段不参与峰值比较");
  CHECK_NEAR(peak_percent(nullptr), 0.0f, "空指针安全返回 0");
}

// 门限规范化：下限 10%（0 会把所有声音压成静音，显然是误拖），上限 100%。
void test_limit_normalize() {
  CHECK(normalize_limit_percent(80) == 80, "默认门限 80 保持不变");
  CHECK(normalize_limit_percent(0) == kMinLimitPercent, "0 被钳到下限（不静音全系统）");
  CHECK(normalize_limit_percent(-30) == kMinLimitPercent, "负值钳到下限");
  CHECK(normalize_limit_percent(150) == 100, "超过 100 钳到 100");
  CHECK_NEAR(static_cast<float>(kDefaultLimitPercent), 80.0f, "默认门限常量 = 80");
}

// 会话音量映射与写入节流。
void test_volume_mapping() {
  CHECK(volume_with_gain(50, 1.0f) == 50, "增益 1.0 → 基准音量原样下发");
  CHECK(volume_with_gain(50, 0.5f) == 25, "增益 0.5 → 音量减半");
  CHECK(volume_with_gain(50, 0.0f) == 0, "增益 0 → 静音");
  CHECK(volume_with_gain(50, std::nanf("")) == 0, "增益 NaN → 静音（宁可压过头）");
  CHECK(volume_with_gain(50, 2.0f) == 50, "增益 >1 被钳到 1.0（限幅只压不抬）");
  CHECK(volume_with_gain(150, 1.0f) == 100, "基准音量越界按 100 处理");
  CHECK(volume_with_gain(-10, 1.0f) == 0, "基准音量负值按 0 处理");
  // 0.5 * 37 = 18.5 → 四舍五入 19
  CHECK(volume_with_gain(37, 0.5f) == 19, "半值四舍五入");

  CHECK(!volume_needs_write(50, 50), "同值不写设备");
  CHECK(volume_needs_write(50, 49), "变化 1 个音量单位即写");
  CHECK(volume_needs_write(50, 40, 2), "min_delta=2 时变化 10 也写");
  CHECK(!volume_needs_write(50, 49, 2), "min_delta=2 时变化 1 不写");
  CHECK(!volume_needs_write(50, 50, 0), "min_delta 为 0 视为 1");
}

// 频段功率求和的脏值防护。
void test_band_power_defensive() {
  float power[8] = {0.5f, 1.0f, std::nanf(""), 2.0f, -3.0f, 4.0f,
                    std::numeric_limits<float>::max(), 0.0f};
  BandRange r;
  r.first = 0;
  r.last = 7;
  CHECK_NEAR(band_power(power, 8, r), 7.5f, "求和跳过 NaN / 负值 / 超大脏值");
  CHECK_NEAR(band_power(nullptr, 8, r), 0.0f, "空指针安全返回 0");

  BandRange empty;
  empty.first = 5;
  empty.last = 4;
  CHECK(empty.empty(), "first > last 视为空区间");
  CHECK_NEAR(band_power(power, 8, empty), 0.0f, "空区间求和为 0");

  // 越界区间：只累加落在 [0, bin_count) 内的 bin，不越界读。
  BandRange over;
  over.first = -5;
  over.last = 100;
  CHECK_NEAR(band_power(power, 8, over), 7.5f, "越界区间只累加有效下标（不越界读）");
}

// 频段标签：界面直接用它，不允许为空。
void test_band_labels() {
  CHECK(band_label(Band::Low) != nullptr, "低频段有标签");
  CHECK(band_label(Band::Mid) != nullptr, "中频段有标签");
  CHECK(band_label(Band::High) != nullptr, "高频段有标签");
  CHECK(kBandCount == 3, "频段数恒为 3（几何按它等分）");
}

// 越线频段列举：状态行「正在限幅：中/高频越线」的全部措辞契约 ——
// 顺序固定（低→中→高）、分隔符固定、空掩码给空串（调用方自行退化），
// 且越界 bit（bit3+）一律忽略（脏数据不该造出一个不存在的频段名）。
void test_over_bands_label() {
  CHECK(over_bands_label(0) == "", "空掩码 → 空串（由调用方决定退化文案）");
  CHECK(over_bands_label(1u << 0) == band_label(Band::Low), "只有低频越线");
  CHECK(over_bands_label(1u << 1) == band_label(Band::Mid), "只有中频越线");
  CHECK(over_bands_label(1u << 2) == band_label(Band::High), "只有高频越线");
  CHECK(over_bands_label((1u << 0) | (1u << 1)) ==
            std::string(band_label(Band::Low)) + "/" + band_label(Band::Mid),
        "低/中越线：按低→中顺序、用 / 分隔");
  CHECK(over_bands_label((1u << 1) | (1u << 2)) ==
            std::string(band_label(Band::Mid)) + "/" + band_label(Band::High),
        "中/高越线");
  CHECK(over_bands_label(0x7u) ==
            std::string(band_label(Band::Low)) + "/" + band_label(Band::Mid) + "/" +
                band_label(Band::High),
        "三段全越线");
  CHECK(over_bands_label(0xF8u) == "", "越界 bit 不产生任何频段名");
  CHECK(over_bands_label(0xFFFFFFFFu) == over_bands_label(0x7u), "脏掩码只认低三位");

  CHECK(over_bands_count(0) == 0, "空掩码计数 0");
  CHECK(over_bands_count(1u << 2) == 1, "单段计数 1");
  CHECK(over_bands_count(0x7u) == 3, "三段计数 3");
  CHECK(over_bands_count(0xFFFFFFFFu) == 3, "脏掩码计数不超过频段数");
}

// 逐段越线判定 → 掩码：容差与 is_limiting 一致（贴着门限 +0.4% 不算越线），NaN 不算。
void test_over_band_mask() {
  const float under[3] = {10.0f, 20.0f, 30.0f};
  CHECK(over_band_mask(under, 80.0f) == 0, "三段都在门限之下 → 无掩码");
  const float high_only[3] = {10.0f, 20.0f, 85.0f};
  CHECK(over_band_mask(high_only, 80.0f) == (1u << 2), "只有高频越线 → bit2");
  const float mid_high[3] = {10.0f, 95.0f, 90.0f};
  CHECK(over_band_mask(mid_high, 80.0f) == ((1u << 1) | (1u << 2)), "中/高越线 → bit1|bit2");
  const float all[3] = {99.0f, 99.0f, 99.0f};
  CHECK(over_band_mask(all, 80.0f) == 0x7u, "三段全越线 → 低三位全置");
  const float edge[3] = {80.0f, 80.4f, 79.9f};
  CHECK(over_band_mask(edge, 80.0f) == 0, "贴着门限（含容差内）不算越线");
  const float over_edge[3] = {80.6f, 0.0f, 0.0f};
  CHECK(over_band_mask(over_edge, 80.0f) == 1u, "刚越过容差就算越线");
  const float nan_bands[3] = {std::nanf(""), std::nanf(""), std::nanf("")};
  CHECK(over_band_mask(nan_bands, 80.0f) == 0, "NaN 不产生越线");
  CHECK(over_band_mask(nullptr, 80.0f) == 0, "空指针不崩（返回无掩码）");
}

// 掩码保持：新判定立刻采用并重置计数；旧掩码只在计数耗尽的那一拍撤下。
void test_hold_over_mask() {
  int ticks = 0;
  const uint32_t high = 1u << 2;
  CHECK(hold_over_mask(0, high, ticks, 3) == high, "新越线立刻采用");
  CHECK(ticks == 3, "采用时重置保持计数");
  CHECK(hold_over_mask(high, 0, ticks, 3) == high, "第 1 拍无新判定：仍保持");
  CHECK(ticks == 2, "保持计数递减");
  CHECK(hold_over_mask(high, 0, ticks, 3) == high, "第 2 拍仍保持");
  CHECK(ticks == 1, "保持计数继续递减");
  CHECK(hold_over_mask(high, 0, ticks, 3) == 0, "计数耗尽的那一拍撤下掩码");
  CHECK(hold_over_mask(0, 0, ticks, 3) == 0, "已撤下且无新判定：保持为 0（不复活）");
  // 保持期内出现更高优先级的判定：立刻换成新的（掩码是「现在谁越线」，不是历史集合）。
  ticks = 1;
  CHECK(hold_over_mask(high, 1u, ticks, 3) == 1u, "保持期内出现新判定 → 立刻采用新掩码");
  CHECK(ticks == 3, "新判定重新起算保持");
}

// 衰减 dB：1.0 = 没压；0.2512 ≈ 12dB；0 封顶 80dB；NaN 视为没压。
void test_attenuation_db() {
  CHECK_NEAR(attenuation_db(1.0f), 0.0f, "增益 1.0 → 0dB");
  CHECK_NEAR(attenuation_db(0.999f), 0.0f, "接近 1.0 也算没压（吸附阈值同源）");
  const float db_half = attenuation_db(0.5f);
  CHECK(db_half > 6.0f && db_half < 6.05f, "增益 0.5 → 约 6dB");
  // 超线 20% 的稳态增益就是 10^-0.6 ≈ 0.2512，这里必须给出 ≈12dB —— 与 target_gain 闭环一致。
  const float db_over20 = attenuation_db(target_gain(100.0f, 80.0f));
  CHECK(db_over20 > 11.9f && db_over20 < 12.1f, "超线 20% 的稳态衰减 ≈ 12dB");
  CHECK_NEAR(attenuation_db(0.1f), 20.0f, "增益 0.1 → 20dB");
  CHECK_NEAR(attenuation_db(0.0f), 80.0f, "增益 0 → 封顶 80dB（不给 -inf）");
  CHECK_NEAR(attenuation_db(-1.0f), 80.0f, "负增益同样封顶");
  CHECK_NEAR(attenuation_db(std::nanf("")), 0.0f, "NaN 视为没压（不显示成限幅 80dB）");
}

// 表头「需不需要重画」的判定：只有真正影响像素的字段变化才算变了。
// 这条判据直接决定「开着锁但没放声音时会不会白画」（实测整窗重绘约 8ms/帧，10Hz = ~8% 单核），
// 因此既要钉死「什么都不变就不重画」，也要钉死「任何一个影响像素的字段变了都必须重画」——
// 少算一个字段的表现是表停在旧值上，比费电更难发现。
void test_same_meter_pixels() {
  const MeterPixels base;  // 默认：三频段 0、门限 80、无限幅、未读到数据
  CHECK(same_meter_pixels(base, MeterPixels{}),
        "两个默认快照相同 → 不重画（静止时零重绘的根据）");

  const auto differs = [&base](const MeterPixels& p) { return !same_meter_pixels(base, p); };
  MeterPixels p = base;
  p.bands[0] = 1;
  CHECK(differs(p), "低频幅度变了 → 要重画");
  p = base;
  p.bands[2] = 7;
  CHECK(differs(p), "高频幅度变了 → 要重画");
  p = base;
  p.limit_percent = 60;
  CHECK(differs(p), "门限变了（红线要挪）→ 要重画");
  p = base;
  p.atten_db = 3;
  CHECK(differs(p), "状态行的 dB 变了 → 要重画");
  p = base;
  p.over_mask = 0x2u;
  CHECK(differs(p), "状态行的「谁越线」变了 → 要重画");
  p = base;
  p.limiting = true;
  CHECK(differs(p), "限幅标志变了 → 要重画");
  p = base;
  p.attenuating = true;
  CHECK(differs(p), "「已施加压制」标志变了 → 要重画");
  p = base;
  p.transient_trigger = true;
  CHECK(differs(p), "「瞬态峰值越线」标志变了（状态行文案不同）→ 要重画");
  p = base;
  p.silent = true;
  CHECK(differs(p), "静音标志变了 → 要重画");
  p = base;
  p.levels_seen = true;
  CHECK(differs(p), "「读到过电平」变了（文案从「正在读取」切走）→ 要重画");
  p = base;
  p.available = false;
  CHECK(differs(p), "采集可用性变了（整块降级）→ 要重画");
  p = base;
  p.available = false;
  p.reason = "未检测到可用的音频播放设备";
  CHECK(differs(p), "降级原因文案变了 → 要重画");
  CHECK(same_meter_pixels(p, p), "同一条降级快照自身比较为相同");
}

// 响应速度档位（3.15.2）：档位 → 生效参数的契约。
//
// 界面把档位翻译成中文文案、音频线程按参数换算包络，两侧共用这一份表；任一处私自写死数值，
// 都会表现为「选了灵敏却压得更慢」这种在界面上完全看不出来的问题。因此这里钉死三件事：
//   ① 三档之间的大小关系（灵敏 < 标准 < 舒缓，压低与恢复各自单调）；
//   ② 自定义值的钳制边界（0 / 超大值 / 负值都不能变成荒谬的时间常数）；
//   ③ 「恢复时长」的口径 —— 它是**总时长**而不是时间常数，必须能用包络迭代算回来。
void test_response_presets() {
  const ResponseParams sensitive = preset_params(ResponsePreset::Sensitive);
  const ResponseParams standard = preset_params(ResponsePreset::Standard);
  const ResponseParams smooth = preset_params(ResponsePreset::Smooth);

  CHECK(kDefaultResponsePreset == ResponsePreset::Standard, "默认档位是「标准」");
  CHECK(standard.attack_ms == kDefaultAttackMs, "标准档的压低响应 = 默认值");
  CHECK(standard.recovery_ms == kDefaultRecoveryMs, "标准档的恢复时长 = 默认值");
  CHECK(preset_params(ResponsePreset::Custom).attack_ms == kDefaultAttackMs,
        "自定义档没有表项 → 退化为默认值（真正的取值走 resolve_params）");

  CHECK(sensitive.attack_ms < standard.attack_ms, "灵敏档比标准档压得更快");
  CHECK(smooth.attack_ms > standard.attack_ms, "舒缓档比标准档压得更慢");
  CHECK(sensitive.recovery_ms < standard.recovery_ms, "灵敏档比标准档恢复更快");
  CHECK(smooth.recovery_ms > standard.recovery_ms, "舒缓档比标准档恢复更慢");
  CHECK(sensitive.recovery_ms < smooth.recovery_ms, "灵敏 < 标准 < 舒缓（恢复时长单调）");
  // 档位只该改变「快慢」，任何一档都必须落在自定义的钳制区间内，否则界面上显示不出来。
  for (int i = 0; i < kResponsePresetCount; ++i) {
    const ResponseParams p = preset_params(preset_at(i));
    CHECK(p.attack_ms == normalize_attack_ms(p.attack_ms), "预设的攻击时间常数本身合法");
    CHECK(p.recovery_ms == normalize_recovery_ms(p.recovery_ms), "预设的恢复时长本身合法");
  }
}

// 自定义档：档位 + 两个用户值 → 生效参数（钳制 + 非自定义档忽略自定义值）。
void test_response_resolve() {
  const ResponseParams custom =
      resolve_params(ResponsePreset::Custom, 15, 1200);
  CHECK(custom.attack_ms == 15, "自定义档采用用户填的压低响应");
  CHECK(custom.recovery_ms == 1200, "自定义档采用用户填的恢复时长");

  const ResponseParams lo = resolve_params(ResponsePreset::Custom, -100, -100);
  CHECK(lo.attack_ms == kMinAttackMs, "压低响应下限钳制");
  CHECK(lo.recovery_ms == kMinRecoveryMs, "恢复时长下限钳制");
  const ResponseParams hi = resolve_params(ResponsePreset::Custom, 100000, 100000);
  CHECK(hi.attack_ms == kMaxAttackMs, "压低响应上限钳制");
  CHECK(hi.recovery_ms == kMaxRecoveryMs, "恢复时长上限钳制");

  // 选中具体档位时，用户上次的自定义值一律不生效（否则「切回标准」会看着像没生效）。
  const ResponseParams std_with_custom =
      resolve_params(ResponsePreset::Standard, 15, 1200);
  CHECK(std_with_custom.attack_ms == preset_params(ResponsePreset::Standard).attack_ms,
        "非自定义档忽略自定义压低响应");
  CHECK(std_with_custom.recovery_ms == preset_params(ResponsePreset::Standard).recovery_ms,
        "非自定义档忽略自定义恢复时长");
}

// 「恢复时长」的口径：用户填的是**从满压制（增益 0）回升到写回基准值所需的总时长**，
// 因此不能用指数时间尾巴的 5τ 近似糊过去 —— 那个数会随吸附阈值漂移。
// 这里用包络迭代把口径算回来：按 20ms 一拍逼近，直到越过 0.999（音频线程此时把
// 基准音量写回）所用的时间必须落在 recovery_ms 附近。
void test_recovery_total_time() {
  CHECK_NEAR(recovery_tau_ms(kDefaultRecoveryMs), kDefaultRecoveryMs / 7.0f,
             "恢复时间常数 = 恢复时长 / 7（ln(1000) ≈ 6.9）");
  CHECK_NEAR(recovery_tau_ms(0), static_cast<float>(kMinRecoveryMs) / 7.0f,
             "不合法的恢复时长先规范化再换算（不产生 0 / 负的时间常数）");

  const auto total_ms_to = [](int recovery_ms, float target_gain_value) {
    const float coef = envelope_coef(20.0f, recovery_tau_ms(recovery_ms));
    float gain = 0.0f;  // 满压制
    int ms = 0;
    while (gain < target_gain_value && ms < 100000) {
      gain = smooth_gain(gain, 1.0f, 0.0f, coef);
      ms += 20;
    }
    return ms;
  };
  const int standard_total = total_ms_to(kDefaultRecoveryMs, 0.999f);
  CHECK(standard_total >= kDefaultRecoveryMs - 100 && standard_total <= kDefaultRecoveryMs + 100,
        "标准档：满压制回升到写回基准 ≈ 800ms（口径可预期）");
  const int sensitive_total = total_ms_to(preset_params(ResponsePreset::Sensitive).recovery_ms,
                                         0.999f);
  CHECK(sensitive_total < standard_total, "灵敏档确实比标准档先恢复完");
  CHECK(total_ms_to(4000, 0.999f) < 100000, "上限档位也能在有限拍数内收敛（不会永远回升不完）");
}

// 档位 ↔ 配置键 / 界面下标：三处（界面分段控件、配置文件、单测）必须指同一个枚举。
void test_preset_keys_and_labels() {
  for (int i = 0; i < kResponsePresetCount; ++i) {
    const ResponsePreset p = preset_at(i);
    CHECK(preset_index(p) == i, "下标 → 档位 → 下标 往返一致");
    const std::string key = preset_key(p);
    CHECK(!key.empty(), "每个档位都有非空的配置键");
    CHECK(preset_from_key(key, ResponsePreset::Smooth) == p, "配置键往返一致");
    CHECK(preset_label(p) != nullptr && preset_label(p)[0] != '\0', "每个档位都有界面文案");
  }
  CHECK(std::string(preset_key(ResponsePreset::Sensitive)) !=
            std::string(preset_key(ResponsePreset::Standard)),
        "档位的配置键互不相同（否则配置读回来永远是同一个档）");

  // 配置缺键 / 被手改坏：退回调用方给的默认档，而不是崩或退化成随机档位。
  CHECK(preset_from_key("", ResponsePreset::Standard) == ResponsePreset::Standard,
        "空串按默认档处理");
  CHECK(preset_from_key("fastest", ResponsePreset::Standard) == ResponsePreset::Standard,
        "无法识别的键按默认档处理");
  CHECK(preset_at(-1) == ResponsePreset::Standard, "下标越界（负）退回默认档");
  CHECK(preset_at(99) == ResponsePreset::Standard, "下标越界（超上界）退回默认档");
}

// 快速检测包络（3.15.2）：限幅判定用的峰值口径 —— 瞬时攻击 + max-hold + 短释放。
// 它与「表上显示的电平」（升快降慢的显示包络）刻意是两份：判定要的是「现在到底超没超线」，
// 晚几十毫秒就等于用户已经听到那一下爆音；显示要的是「别在数字间抽搐」。
// 混用一份平滑值的话，为了让表好看就得牺牲响应速度 —— 那正是改造前的状态。
void test_fast_peak() {
  int hold = 0;
  float peak = 0.0f;

  peak = fast_peak(peak, 90.0f, hold, 2, 0.5f);
  CHECK_NEAR(peak, 90.0f, "瞬时攻击：超线读数立刻成为判定峰值（不等任何平滑）");
  CHECK(hold == 2, "新高重置保持计数");

  peak = fast_peak(peak, 10.0f, hold, 2, 0.5f);
  CHECK_NEAR(peak, 90.0f, "保持期内不回落（滤掉单帧抖动）");
  CHECK(hold == 1, "保持计数递减");
  peak = fast_peak(peak, 10.0f, hold, 2, 0.5f);
  CHECK_NEAR(peak, 90.0f, "保持最后一拍仍不回落");
  CHECK(hold == 0, "保持计数归零");

  peak = fast_peak(peak, 10.0f, hold, 2, 0.5f);
  CHECK_NEAR(peak, 50.0f, "保持耗尽后按 release 系数回落（不抽气也不拖着）");
  peak = fast_peak(peak, 100.0f, hold, 2, 0.5f);
  CHECK_NEAR(peak, 100.0f, "再次超线立刻顶到新峰值");

  // 脏值自愈：判定峰值一旦变成 NaN 会永久顶住限幅（或永久失效），两种都不能接受。
  int hold2 = 0;
  CHECK_NEAR(fast_peak(std::nanf(""), 50.0f, hold2, 2, 0.5f), 50.0f,
             "current 为 NaN → 被新读数覆盖（自愈）");
  hold2 = 0;
  CHECK_NEAR(fast_peak(80.0f, std::nanf(""), hold2, 2, 0.0f), 80.0f,
             "raw 为 NaN 按 0 处理：只会回落，绝不把峰值顶高");
  CHECK(hold2 == 0, "NaN 读数不重置保持计数");
  hold2 = 0;
  CHECK_NEAR(fast_peak(0.0f, std::nanf(""), hold2, 2, 0.5f), 0.0f,
             "无历史 + NaN 读数 → 峰值 0（不是 NaN）");

  int hold3 = 0;
  CHECK_NEAR(fast_peak(0.0f, 60.0f, hold3, 0, 1.0f), 60.0f, "hold=0 也能瞬时采用");
  CHECK_NEAR(fast_peak(60.0f, 0.0f, hold3, 0, 1.0f), 0.0f,
             "hold=0 时无保持，按系数直接回落（系数 1 = 瞬时）");
}

// 时域真峰值 → 百分比（3.15.3）：必须与 FFT 口径落在**同一把尺子**上。
//
// FFT 判定读的是一个窗（1024 点 @48k = 21.3ms）内的功率（能量）平均，Hann 窗还把两端压掉，
// 于是 2ms 的满幅 click 被摊薄到只有约 40% 读数 —— 够不到门限，压根不触发压制。
// 时域检波补的就是这一段。但两条口径若不同源，门限红线的语义就会漂（用户拖到 80% 却
// 在 70% 就开始压），因此这里钉死一致性：
//   正弦的功率 = 峰值² ⇒ percent_from_peak(p) 必须逐点等于 percent_from_power(p²)。
void test_percent_from_peak() {
  CHECK_NEAR(percent_from_peak(1.0f), 100.0f, "满幅正弦的时域峰值 → 100%");
  CHECK_NEAR(percent_from_peak(1.0f), percent_from_power(1.0f),
             "满幅读点上两条口径同值（门限红线语义不漂）");

  bool consistent = true;
  for (int i = 1; i <= 50; ++i) {
    const float peak = static_cast<float>(i) / 50.0f;  // 0.02 .. 1.00
    if (std::fabs(percent_from_peak(peak) - percent_from_power(peak * peak)) > 1e-3f) {
      consistent = false;
    }
  }
  CHECK(consistent, "两条口径逐点一致：percent_from_peak(p) ≡ percent_from_power(p²)");

  CHECK_NEAR(percent_from_peak(0.0f), 0.0f, "静音 → 0%");
  CHECK_NEAR(percent_from_peak(-0.5f), 0.0f, "负峰值 → 0%（不产生负数读数）");
  CHECK_NEAR(percent_from_peak(std::nanf("")), 0.0f, "NaN → 0%");
  CHECK_NEAR(percent_from_peak(std::numeric_limits<float>::infinity()), 0.0f,
             "Inf 视为脏值 → 0%（绝不显示成满幅并触发全量压制）");
  CHECK_NEAR(percent_from_peak(0.001f), 0.0f, "-60dBFS 的峰值 → 0%（与表的下限口径一致）");
  CHECK_NEAR(percent_from_peak(1e-4f), 0.0f, "更低的峰值 → 仍 0%（不产生负百分比）");
}

// 峰值灵敏度档位（3.15.3）：档位 → 生效参数的契约。
//
// 默认必须是「关闭」：这条决定了「用户没选过就绝不会被新算法改变听感」，也决定了
// 升级上来时的回归基线是唯一的（关闭档 = 旧版行为）。谁把默认值改成开启，
// 都会在没有用户察觉的情况下让鼓点类声音被更频繁地压低 —— 必须在断言里钉死。
void test_peak_sense_presets() {
  CHECK(kPeakSenseCount == 4, "峰值灵敏度共四档：关闭 / 保守 / 标准 / 激进");
  CHECK(kDefaultPeakSense == PeakSense::Off, "默认档是「关闭」（不在用户未察觉时改变既有听感）");
  CHECK(!peak_sense_params(PeakSense::Off).enabled, "关闭档：时域项完全不参与判定");
  CHECK(!peak_sense_params(static_cast<PeakSense>(99)).enabled,
        "脏档位退化为「关闭」，绝不退化成最激进的档");

  const PeakSenseParams conservative = peak_sense_params(PeakSense::Conservative);
  const PeakSenseParams standard = peak_sense_params(PeakSense::Standard);
  const PeakSenseParams aggressive = peak_sense_params(PeakSense::Aggressive);
  CHECK(conservative.enabled && standard.enabled && aggressive.enabled, "三个开启档都参与判定");
  CHECK(conservative.offset_db > standard.offset_db, "保守档的裕量大于标准档（更不容易触发）");
  CHECK(standard.offset_db > aggressive.offset_db, "标准档的裕量大于激进档");
  CHECK_NEAR(aggressive.offset_db, 0.0f, "激进档无裕量：时域读数直接参与取大");
  CHECK(conservative.offset_db > 0.0f, "开启档的裕量非负（偏移只会收紧时域项，不放宽门限）");
}

// 档位 ↔ 配置键 / 界面下标 / 文案：四处（分段控件、配置文件、状态行、单测）必须指同一个枚举。
void test_peak_sense_keys_and_labels() {
  for (int i = 0; i < kPeakSenseCount; ++i) {
    const PeakSense s = peak_sense_at(i);
    CHECK(peak_sense_index(s) == i, "下标 → 档位 → 下标 往返一致");
    const std::string key = peak_sense_key(s);
    CHECK(!key.empty(), "每个档位都有非空的配置键");
    CHECK(peak_sense_from_key(key, PeakSense::Aggressive) == s, "配置键往返一致");
    CHECK(peak_sense_label(s) != nullptr && peak_sense_label(s)[0] != '\0', "每个档位都有界面文案");
    const char* hint = peak_sense_cost_hint(s);
    CHECK(hint != nullptr && hint[0] != '\0', "每个档位都有代价提示文案（用户必须能读到）");
  }
  CHECK(std::string(peak_sense_key(PeakSense::Off)) !=
            std::string(peak_sense_key(PeakSense::Conservative)),
        "档位的配置键互不相同（否则配置读回来永远是同一个档）");

  // 缺键 / 被手改坏：退回调用方给的默认档，而不是崩或退化成随机档位。
  CHECK(peak_sense_from_key("", PeakSense::Off) == PeakSense::Off, "空串按默认档处理");
  CHECK(peak_sense_from_key("maximum", PeakSense::Off) == PeakSense::Off,
        "无法识别的键退回调用方给的默认档");
  CHECK(peak_sense_at(-1) == kDefaultPeakSense, "下标越界（负）退回默认档");
  CHECK(peak_sense_at(99) == kDefaultPeakSense, "下标越界（超上界）退回默认档");
}

// 判定融合（3.15.3）：FFT 判定峰值（已带 max-hold）与 时域真峰值（减掉档位裕量）取较大者。
//
// 两个入参都是**已经各自做过包络**的判定量（FFT 侧按 20ms hop 驱动、时域侧按 1ms 子块驱动）——
// 融合本身不做时间换算，因此可以放在比分析节拍快得多的节拍上执行（音频线程每 ~1ms 就能
// 拿到新的时域读数，不必再等一个 20ms 的 FFT 节拍）。
//
// 关键契约有三条：
//   ① 关闭档必须**逐位**等价旧行为（时域读数再高也不参与）—— 这是回归基线的根据；
//   ② 时域项只能提前触发、不能放宽门限（它低于 FFT 读数时一律取 FFT）；
//   ③ 裕量按 dB 计，换算成百分比就是 dB / kDbPerPercent。
void test_fused_peak_percent() {
  const PeakSenseParams off = peak_sense_params(PeakSense::Off);
  const PeakSenseParams conservative = peak_sense_params(PeakSense::Conservative);
  const PeakSenseParams aggressive = peak_sense_params(PeakSense::Aggressive);

  CHECK_NEAR(fused_peak_percent(80.0f, 100.0f, off), 80.0f,
             "关闭档：时域读数无论多高都不参与（等价旧行为）");
  CHECK_NEAR(fused_peak_percent(80.0f, 0.0f, off), 80.0f, "关闭档：时域读数为 0 也只看 FFT");
  CHECK_NEAR(fused_peak_percent(80.0f, 100.0f, aggressive), 100.0f,
             "激进档：时域高于 FFT 时取时域（瞬态不再被能量平均低估）");
  CHECK_NEAR(fused_peak_percent(80.0f, 30.0f, aggressive), 80.0f,
             "时域低于 FFT 时取 FFT（时域项只提前触发，绝不放宽门限）");

  const float offset_percent = conservative.offset_db / kDbPerPercent;
  CHECK_NEAR(fused_peak_percent(80.0f, 100.0f, conservative), 100.0f - offset_percent,
             "保守档：时域读数先减掉 dB 裕量再与 FFT 取大");
  CHECK_NEAR(fused_peak_percent(80.0f, 90.0f, conservative), 80.0f,
             "保守档：时域读数不够高时不参与（鼓点类瞬态不会被误压）");

  CHECK_NEAR(fused_peak_percent(0.0f, 95.0f, aggressive), 95.0f, "FFT 读数为 0 时只看时域项");
  CHECK_NEAR(fused_peak_percent(80.0f, std::nanf(""), aggressive), 80.0f,
             "时域读数为 NaN 时退回 FFT 口径（脏值不放宽也不收紧门限）");
  CHECK_NEAR(fused_peak_percent(std::nanf(""), std::nanf(""), aggressive), 0.0f,
             "两边都是脏值时给 0（不产生 NaN 判定）");
  CHECK_NEAR(fused_peak_percent(-5.0f, 0.0f, off), 0.0f, "负的 FFT 读数归一化成 0");
  CHECK_NEAR(fused_peak_percent(120.0f, 0.0f, off), 100.0f,
             "FFT 读数越界时钳到 100（不把 >100 的判定量交给目标增益）");
}

// 首拍直达的增益包络（3.15.3）：新一次越线的**第一拍**直接压到目标值，其后仍走一阶曲线。
//
// 为什么：压制目标值本身就是「让峰值回到门限」所需的那一个增益，首拍再走 8ms 一阶逼近
// 等于白送几个毫秒的过冲 —— 而 attack 档位越小、用户越期望「当下就压住」。
// 抽气抑制依赖的是**恢复期**斜率，与首拍无关，因此这里必须钉死「恢复侧完全不受影响」。
void test_apply_gain_envelope() {
  CHECK_NEAR(apply_gain_envelope(1.0f, 0.25f, 0.1f, 0.0f, true), 0.25f,
             "首拍直达：超线的那一拍直接压到目标增益（不等 attack 系数）");
  CHECK_NEAR(apply_gain_envelope(1.0f, 0.5f, 0.5f, 0.0f, false), 0.75f,
             "非首拍：目标更低时走 attack 系数（与 smooth_gain 同源）");
  CHECK_NEAR(apply_gain_envelope(0.5f, 1.0f, 0.0f, 0.5f, false), 0.75f,
             "非首拍：目标更高时走 release 系数（恢复斜率不受首拍直达影响）");
  CHECK_NEAR(apply_gain_envelope(0.25f, 0.1f, 0.5f, 0.0f, false), 0.175f,
             "首拍直达之后的拍仍走曲线（档位手感不被架空）");

  // 异常输入：engaging 却给出更高的目标 → 绝不上跳（限幅只压不抬）。
  CHECK_NEAR(apply_gain_envelope(0.5f, 0.8f, 0.5f, 0.5f, true), 0.65f,
             "engaging 但目标更高：按曲线走，不把增益抬上去");
  CHECK_NEAR(apply_gain_envelope(0.5f, std::nanf(""), 0.5f, 0.5f, true), 0.5f,
             "目标为 NaN：保持原值（首拍直达也不接受脏目标值）");
  CHECK_NEAR(apply_gain_envelope(std::nanf(""), 0.25f, 0.5f, 0.5f, true), 0.25f,
             "当前增益为 NaN：由首拍直达自愈（不让脏值永久卡住限幅）");
}

// 会话基准音量的裁决（3.23.12 修「音量棘轮」）：同会话旧记 > 同进程欠恢复的记 > 设备当前值。
void test_base_volume_resolve() {
  // 第一次见到这个程序（没有任何记忆）：设备当前值就是用户设定值。
  CHECK(resolve_base_volume(73, false, 0, false, 0) == 73, "无记忆 → 以设备当前值为基准");
  // 同一条会话的旧记优先：哪怕设备值被我们压过，也要回到记忆里的基准。
  CHECK(resolve_base_volume(30, true, 100, false, 0) == 100,
        "同会话旧记优先（被压过的设备值不当基准）");
  // 棘轮的核心：同进程换了会话（播放器换曲 / 浏览器换流）且我们还欠恢复 →
  // 新会话继承的是被压过的音量，基准必须沿用记忆里的 100，而不是 30。
  CHECK(resolve_base_volume(30, false, 0, true, 100) == 100,
        "同进程欠恢复 → 新会话沿用原基准（不再逐次相乘）");
  // 两者都有时以同会话旧记为准（它是更精确的那一条）。
  CHECK(resolve_base_volume(30, true, 90, true, 100) == 90, "同会话旧记优先于同进程欠恢复记");
  // 脏值兜底：记忆与观察值都钳到 0~100，绝不把越界值交给 volume_with_gain。
  CHECK(resolve_base_volume(150, false, 0, false, 0) == 100, "观察值越界 → 钳到 100");
  CHECK(resolve_base_volume(30, true, -5, false, 0) == 0, "记忆里的负基准 → 钳到 0");
}

// 用户接管的三态裁决：Pending 那一拍必须「不写」，否则计数永远攒不够（旧缺陷）。
void test_volume_conflict() {
  int mismatch = 0;
  CHECK(note_observed_volume(100, -1, mismatch) == VolumeConflict::None,
        "从未下发过：不构成冲突");
  CHECK(mismatch == 0, "从未下发过：计数为 0");

  // 设备量化噪声不算冲突（阈值 4 个音量单位）。
  mismatch = 1;
  CHECK(note_observed_volume(52, 50, mismatch) == VolumeConflict::None, "差 2 个音量单位 → 不算冲突");
  CHECK(mismatch == 0, "差值在阈值内：把计数清回 0");

  // 用户把音量从 30 拉到 100：第一轮 Pending（这一拍不写，观察值得以保留）。
  mismatch = 0;
  CHECK(note_observed_volume(100, 30, mismatch) == VolumeConflict::Pending,
        "第一轮不符 → Pending（不覆盖）");
  CHECK(mismatch == 1, "Pending 后计数为 1");
  // 第二轮仍然不符 → 认定用户接管。
  CHECK(note_observed_volume(100, 30, mismatch) == VolumeConflict::Adopt,
        "连续两轮不符 → 判定用户接管");
  CHECK(mismatch == 2, "Adopt 后计数为 2");
  // 恢复到一致后计数归零（下次限幅可以重新接管）。
  CHECK(note_observed_volume(30, 30, mismatch) == VolumeConflict::None, "重新一致 → 解除接管判定");
  CHECK(mismatch == 0, "一致时计数清 0");
}

}  // namespace

int main() {
  test_percent_mapping();
  test_color_stop();
  test_envelope();
  test_target_gain();
  test_peak();
  test_limit_normalize();
  test_volume_mapping();
  test_band_power_defensive();
  test_band_labels();
  test_over_bands_label();
  test_over_band_mask();
  test_hold_over_mask();
  test_attenuation_db();
  test_same_meter_pixels();
  test_fast_peak();
  test_response_presets();
  test_response_resolve();
  test_recovery_total_time();
  test_preset_keys_and_labels();
  test_percent_from_peak();
  test_peak_sense_presets();
  test_peak_sense_keys_and_labels();
  test_fused_peak_percent();
  test_apply_gain_envelope();
  test_base_volume_resolve();
  test_volume_conflict();
  if (g_fail == 0) {
    std::printf("\n全部声音锁数学测试通过\n");
    return 0;
  }
  std::printf("\n%d 项声音锁数学测试失败\n", g_fail);
  return 1;
}
