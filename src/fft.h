// 自研 radix-2 迭代 FFT（声音锁的三频段分析用）。
//
// 为什么自研：本工程的依赖只有 vendored 的 nlohmann/json（见 CMakeLists 的「零第三方」取向），
// 为一次 1024 点频谱分析拉进 FFTW / KissFFT 不划算，也与「手工 FFI、静态链接」的风格不符。
//
// 设计约束（本头只被实时音频线程使用）：
//  - 旋转因子表、Hann 窗、位反转表、工作缓冲**全部在构造期一次性分配**，power_spectrum()
//    运行期**零堆分配** —— 实时线程里 malloc 会抖动，甚至因持堆锁被别的线程拖住而丢样本；
//  - 一个实例只允许一个线程使用（内部有 scratch 复用缓冲），音频线程独占一个实例即可；
//  - 不 include <windows.h>，也不依赖任何 GUI 类型，可由 test_fft_math 独立链接回归。
//
// 归一化约定（sound_lock_math.h 的 dB 换算依赖它，改这里必须同步改那里）：
//     power_out[k] = |X[k]|² / (Σw/2)²
// 于是「幅度 1.0 的正弦」落在它所在 bin 上的功率 ≈ 1.0，也就是 0 dBFS。
// 注意周期性 Hann 窗会把单频能量摊到相邻 3 个 bin 上（主瓣两侧各 1/4 功率），
// 按频段求和时单个正弦会比真值高约 1.76 dB —— 作为电平表完全可接受，
// 但要清楚「频段功率之和」是能量口径、不是瞬时幅度口径。
#pragma once

#include <cmath>
#include <cstddef>
#include <vector>

namespace dsp {

// FFT 点数。1024 @48kHz = 21.3ms 窗、46.9Hz bin 宽：
// 低频段（20~250Hz）只有 5 个 bin，再小就分不出低/中频的界；再大一帧跨度变长、表更迟钝。
inline constexpr int kFftSize = 1024;

// 单边谱 bin 数（含直流 bin 0 与 Nyquist bin N/2）。
inline constexpr int kBinCount = kFftSize / 2 + 1;

class Fft {
 public:
  Fft() { reset_tables(); }

  // 内部持有 scratch 缓冲：禁止拷贝（拷贝出来的实例各自持有表，白白多占内存）。
  Fft(const Fft&) = delete;
  Fft& operator=(const Fft&) = delete;

  // 实数输入（kFftSize 个样本，幅度约定 [-1,1]）→ 单边功率谱（kBinCount 个 bin）。
  // input 至少 kFftSize 个元素，power_out 至少 kBinCount 个元素；本函数不分配内存、不加锁。
  // 非有限样本（NaN/Inf）按 0 处理：一帧脏数据不该把整条分析链污染成 NaN 并一路传到 UI。
  void power_spectrum(const float* input, float* power_out) {
    // 1) 加窗 + 位反转置换，一次遍历写进工作缓冲
    for (int i = 0; i < kFftSize; ++i) {
      const float raw = input[i];
      const float x = (raw == raw && raw > -1e30f && raw < 1e30f) ? raw : 0.0f;
      const int j = bit_rev_[static_cast<std::size_t>(i)];
      re_[static_cast<std::size_t>(j)] = x * window_[static_cast<std::size_t>(i)];
      im_[static_cast<std::size_t>(j)] = 0.0f;
    }

    // 2) 迭代蝶形（就地 Cooley-Tukey，DIT）
    for (int len = 2; len <= kFftSize; len <<= 1) {
      const int half = len >> 1;
      const int step = kFftSize / len;
      for (int base = 0; base < kFftSize; base += len) {
        for (int j = 0; j < half; ++j) {
          const int tw = j * step;  // 0 .. kFftSize/2 - 1
          const float wr = cos_[static_cast<std::size_t>(tw)];
          const float wi = -sin_[static_cast<std::size_t>(tw)];  // 正变换取 e^{-i2πk/N}
          const int a = base + j;
          const int b = a + half;
          const float ur = re_[static_cast<std::size_t>(a)];
          const float ui = im_[static_cast<std::size_t>(a)];
          const float br = re_[static_cast<std::size_t>(b)];
          const float bi = im_[static_cast<std::size_t>(b)];
          const float vr = br * wr - bi * wi;
          const float vi = br * wi + bi * wr;
          re_[static_cast<std::size_t>(a)] = ur + vr;
          im_[static_cast<std::size_t>(a)] = ui + vi;
          re_[static_cast<std::size_t>(b)] = ur - vr;
          im_[static_cast<std::size_t>(b)] = ui - vi;
        }
      }
    }

    // 3) 单边功率谱 + 归一化
    const float denom = half_sum_ * half_sum_;
    const float norm = (denom > 0.0f) ? 1.0f / denom : 0.0f;
    for (int k = 0; k < kBinCount; ++k) {
      const float re = re_[static_cast<std::size_t>(k)];
      const float im = im_[static_cast<std::size_t>(k)];
      power_out[k] = (re * re + im * im) * norm;
    }
  }

  // 窗函数的「相干增益一半」Σw/2。频段功率换算是按这个值归一化的，
  // 暴露出来是为了让调用方/单测不必自己再算一遍（两处各写一遍必然漂移）。
  float window_half_sum() const { return half_sum_; }

 private:
  static constexpr double kPi = 3.14159265358979323846;

  void reset_tables() {
    window_.resize(kFftSize);
    cos_.resize(kFftSize / 2);
    sin_.resize(kFftSize / 2);
    bit_rev_.resize(kFftSize);
    re_.resize(kFftSize);
    im_.resize(kFftSize);

    // 周期性 Hann 窗 w[i] = 0.5 * (1 - cos(2πi/N))，Σw = N/2。
    // 刻意不用「对称版」(2πi/(N-1))：那会让首尾两个样本各为 0、整窗能量略小，
    // 且与「按 N 分辨率做 DFT」的常规推导对不上，归一化就得多一个修正因子。
    double sum = 0.0;
    for (int i = 0; i < kFftSize; ++i) {
      const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / kFftSize));
      window_[static_cast<std::size_t>(i)] = static_cast<float>(w);
      sum += w;
    }
    half_sum_ = static_cast<float>(sum * 0.5);

    for (int k = 0; k < kFftSize / 2; ++k) {
      const double angle = 2.0 * kPi * static_cast<double>(k) / kFftSize;
      cos_[static_cast<std::size_t>(k)] = static_cast<float>(std::cos(angle));
      sin_[static_cast<std::size_t>(k)] = static_cast<float>(std::sin(angle));
    }

    // 位反转置换表：log2(N) 位逐位倒序。
    int bits = 0;
    while ((1 << bits) < kFftSize) ++bits;
    for (int i = 0; i < kFftSize; ++i) {
      int rev = 0;
      for (int b = 0; b < bits; ++b) {
        if ((i >> b) & 1) rev |= 1 << (bits - 1 - b);
      }
      bit_rev_[static_cast<std::size_t>(i)] = rev;
    }
  }

  std::vector<float> window_;  // Hann 窗表
  std::vector<float> cos_;     // cos(2πk/N)，k = 0..N/2-1
  std::vector<float> sin_;     // sin(2πk/N)，k = 0..N/2-1
  std::vector<int> bit_rev_;   // 位反转置换表
  std::vector<float> re_;      // 工作缓冲（实部）
  std::vector<float> im_;      // 工作缓冲（虚部）
  float half_sum_ = 1.0f;      // Σw/2（归一化用）
};

}  // namespace dsp
