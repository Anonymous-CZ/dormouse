// 单元测试：自研 radix-2 FFT 与三频段划分（src/fft.h + src/sound_lock_math.h 的频段部分）。
// 该头刻意不 include <windows.h>，也不依赖 GDI+，因此本测试可独立链接运行。
//
// 覆盖点：归一化约定（幅度 1.0 的正弦 = 0dBFS）、直流分量、静音、脏值（NaN）自愈、
// 频段 bin 区间在多种采样率下的首尾相接与退化行为、以及「单频落在哪个频段」的端到端一致性。
// 这些是全链路最底层的契约：归一化一错，表上的百分比与背后的压制强度会整体偏掉，
// 而且偏得很「像正常」（表照样在动），只能靠断言钉死。
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "fft.h"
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

#define CHECK_NEAR_TOL(actual, expected, tol, name)                           \
  do {                                                                        \
    const double a_ = static_cast<double>(actual);                            \
    const double e_ = static_cast<double>(expected);                          \
    if (std::fabs(a_ - e_) <= static_cast<double>(tol)) {                     \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=%.6f expected=%.6f)\n", name, a_, e_);   \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

#define CHECK_NEAR(actual, expected, name) CHECK_NEAR_TOL(actual, expected, 1e-4, name)

using dsp::Fft;
using dsp::kBinCount;
using dsp::kFftSize;
using sound_lock_math::Band;
using sound_lock_math::BandRange;
using sound_lock_math::band_powers;
using sound_lock_math::band_range;

constexpr double kPi = 3.14159265358979323846;

// 生成「恰好落在 bin k0 上」的正弦：频率 = k0 * 采样率 / N，因此窗函数不会把能量摊到隔壁 bin 之外。
void fill_sine_at_bin(std::vector<float>& out, int k0, float amplitude) {
  out.assign(kFftSize, 0.0f);
  for (int i = 0; i < kFftSize; ++i) {
    out[static_cast<std::size_t>(i)] =
        amplitude * static_cast<float>(std::sin(2.0 * kPi * k0 * i / kFftSize));
  }
}

// 归一化契约：幅度 A 的整 bin 正弦 → 该 bin 功率 == A²（即 0dBFS 对应 A=1.0）。
void test_sine_normalization() {
  Fft fft;
  std::vector<float> input;
  std::vector<float> power(kBinCount, 0.0f);

  fill_sine_at_bin(input, 64, 1.0f);
  fft.power_spectrum(input.data(), power.data());
  CHECK_NEAR_TOL(power[64], 1.0, 1e-3, "满幅正弦在自身 bin 上功率 = 1.0（0dBFS）");
  // 周期性 Hann 窗的主瓣恰好摊到相邻 bin，各占 1/4 功率 —— 这是窗函数的定义决定的，
  // 不是泄漏误差；把它写进断言是为了防止将来「顺手换个窗」时没人察觉归一化口径变了。
  CHECK_NEAR_TOL(power[63], 0.25, 1e-3, "Hann 窗主瓣左邻 bin 功率 = 1/4");
  CHECK_NEAR_TOL(power[65], 0.25, 1e-3, "Hann 窗主瓣右邻 bin 功率 = 1/4");

  fill_sine_at_bin(input, 64, 0.5f);
  fft.power_spectrum(input.data(), power.data());
  CHECK_NEAR_TOL(power[64], 0.25, 1e-3, "半幅正弦功率 = 0.25（-6dB）");
}

// 静音与直流：静音必须全零；直流偏置的能量只应落在 bin 0（且会被频段排除）。
void test_silence_and_dc() {
  Fft fft;
  std::vector<float> input(kFftSize, 0.0f);
  std::vector<float> power(kBinCount, 0.0f);

  fft.power_spectrum(input.data(), power.data());
  float max_power = 0.0f;
  for (float v : power) max_power = std::max(max_power, v);
  CHECK_NEAR_TOL(max_power, 0.0, 1e-9, "静音输入 → 全谱 0（不产生 NaN/-inf）");

  // 直流 0.25：X[0] = Σw*x = 0.25*Σw，归一化后功率 = (2x)² = 0.25。
  input.assign(kFftSize, 0.25f);
  fft.power_spectrum(input.data(), power.data());
  CHECK_NEAR_TOL(power[0], 0.25, 1e-3, "直流 0.25 → bin 0 功率 = 0.25");

  // 频段必须把 bin 0 排除掉，否则直流偏置会把低频段顶在满格。
  const BandRange low = band_range(Band::Low, 48000.0f);
  CHECK(low.first >= 1, "低频段起点不含直流 bin 0");
}

// 脏值自愈：NaN / Inf 样本按 0 处理，输出必须是有限值。
void test_dirty_samples() {
  Fft fft;
  std::vector<float> input(kFftSize, 0.1f);
  input[3] = std::nanf("");
  input[7] = std::numeric_limits<float>::infinity();
  input[11] = -std::numeric_limits<float>::infinity();
  std::vector<float> power(kBinCount, 0.0f);

  fft.power_spectrum(input.data(), power.data());
  bool all_finite = true;
  for (float v : power) {
    if (!(v == v) || v > 1e30f) all_finite = false;
  }
  CHECK(all_finite, "NaN/Inf 样本被当 0 处理，功率谱保持有限（不污染整条分析链）");
}

// 频段划分：三段首尾相接、互不重叠、并集恰好覆盖 [1, N/2]。
void test_band_partition() {
  const auto partition_ok = [](float sample_rate, const char* label) {
    const BandRange low = band_range(Band::Low, sample_rate);
    const BandRange mid = band_range(Band::Mid, sample_rate);
    const BandRange high = band_range(Band::High, sample_rate);
    const bool contiguous = (low.first == 1) && (mid.first == low.last + 1) &&
                            (high.first == mid.last + 1) &&
                            (high.last == kFftSize / 2 || (mid.empty() && high.empty()));
    std::printf("%s：低[%d,%d] 中[%d,%d] 高[%d,%d]\n", label, low.first, low.last, mid.first,
                mid.last, high.first, high.last);
    return contiguous;
  };

  CHECK(partition_ok(48000.0f, "48kHz"), "48kHz 三段首尾相接且覆盖到 Nyquist");
  CHECK(partition_ok(44100.0f, "44.1kHz"), "44.1kHz 三段首尾相接");
  CHECK(partition_ok(96000.0f, "96kHz"), "96kHz 三段首尾相接");
  CHECK(partition_ok(8000.0f, "8kHz"), "8kHz 三段首尾相接");

  // 48kHz 的分界点由 bin 宽 46.875Hz 决定：250Hz → bin 5，2000Hz → bin 43。
  const BandRange low48 = band_range(Band::Low, 48000.0f);
  const BandRange mid48 = band_range(Band::Mid, 48000.0f);
  CHECK(low48.last == 5, "48kHz 低/中分界落在 bin 5（≈234Hz）");
  CHECK(mid48.last == 43, "48kHz 中/高分界落在 bin 43（≈2016Hz）");

  // 采样率过低（2000Hz 也超过 Nyquist）时：中/高频段退化为空，低频段仍必须有效。
  const BandRange low1k = band_range(Band::Low, 1000.0f);
  const BandRange mid1k = band_range(Band::Mid, 1000.0f);
  const BandRange high1k = band_range(Band::High, 1000.0f);
  CHECK(!low1k.empty(), "1kHz 采样率下低频段仍有效");
  CHECK(mid1k.empty() || mid1k.first == low1k.last + 1, "1kHz 下中频段不与低频段重叠");
  CHECK(high1k.empty(), "1kHz 采样率下高频段退化为空（2000Hz 已超 Nyquist）");

  // 退化参数：采样率 0 → 三段全空（调用方按零电平展示，不得崩）。
  const BandRange bad = band_range(Band::Low, 0.0f);
  CHECK(bad.empty(), "采样率 0 → 频段为空（不除零、不产生 ub）");
}

// 端到端：单频正弦的能量只应落在它所属的频段里。
void test_band_energy_routing() {
  Fft fft;
  std::vector<float> input;
  std::vector<float> power(kBinCount, 0.0f);
  float bands[3] = {0.0f, 0.0f, 0.0f};

  // bin 2 @48kHz ≈ 93.75Hz → 低频段。
  fill_sine_at_bin(input, 2, 1.0f);
  fft.power_spectrum(input.data(), power.data());
  band_powers(power.data(), kBinCount, 48000.0f, bands);
  CHECK(bands[static_cast<int>(Band::Low)] > 0.5f, "93.75Hz 正弦的能量落在低频段");
  CHECK_NEAR_TOL(bands[static_cast<int>(Band::Mid)], 0.0, 1e-6, "93.75Hz 正弦不进中频段");
  CHECK_NEAR_TOL(bands[static_cast<int>(Band::High)], 0.0, 1e-6, "93.75Hz 正弦不进高频段");

  // bin 64 @48kHz = 3000Hz → 高频段。
  fill_sine_at_bin(input, 64, 1.0f);
  fft.power_spectrum(input.data(), power.data());
  band_powers(power.data(), kBinCount, 48000.0f, bands);
  CHECK(bands[static_cast<int>(Band::High)] > 0.5f, "3000Hz 正弦的能量落在高频段");
  CHECK_NEAR_TOL(bands[static_cast<int>(Band::Low)], 0.0, 1e-6, "3000Hz 正弦不进低频段");

  // bin 12 @48kHz = 562.5Hz → 中频段。
  fill_sine_at_bin(input, 12, 1.0f);
  fft.power_spectrum(input.data(), power.data());
  band_powers(power.data(), kBinCount, 48000.0f, bands);
  CHECK(bands[static_cast<int>(Band::Mid)] > 0.5f, "562.5Hz 正弦的能量落在中频段");
}

}  // namespace

int main() {
  test_sine_normalization();
  test_silence_and_dc();
  test_dirty_samples();
  test_band_partition();
  test_band_energy_routing();
  if (g_fail == 0) {
    std::printf("\n全部 FFT / 频段划分测试通过\n");
    return 0;
  }
  std::printf("\n%d 项 FFT / 频段划分测试失败\n", g_fail);
  return 1;
}
