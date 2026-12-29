// 声音锁实现：WASAPI loopback 采集 → FFT 三频段 → 会话音量动态压制。
// 能力边界与线程模型见 sound_lock.h 的文件头注释。
#include "sound_lock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// CMake 已全局定义这两个宏，这里用 #ifndef 兜住（重复定义在 /W4 下会报 C4005 警告）。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// objbase.h：CoCreateGuid / CoTaskMemFree（混音格式由 COM 任务分配器分配，必须 CoTaskMemFree 回收）。
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
// mmreg.h：WAVEFORMATEXTENSIBLE / WAVE_FORMAT_EXTENSIBLE。
// 刻意**不**引入 ksmedia.h（会拖进一大片内核音频头），PCM / IEEE_FLOAT 两个子格式 GUID
// 在下面本地定义 —— 它们只是两个常量，为此引入一个内核头不值得。
#include <mmreg.h>

#include "fft.h"
#include "sound_lock_math.h"

namespace sound_lock {
namespace {

using sound_lock_math::apply_gain_envelope;
using sound_lock_math::Band;
using sound_lock_math::band_powers;
using sound_lock_math::fast_peak;
using sound_lock_math::fused_peak_percent;
using sound_lock_math::kBandCount;
using sound_lock_math::kMaxAttackMs;
using sound_lock_math::kMaxLimitPercent;
using sound_lock_math::kMaxRecoveryMs;
using sound_lock_math::kMinAttackMs;
using sound_lock_math::kMinLimitPercent;
using sound_lock_math::kMinRecoveryMs;
using sound_lock_math::note_observed_volume;
using sound_lock_math::peak_percent;
using sound_lock_math::PeakSense;
using sound_lock_math::peak_sense_params;
using sound_lock_math::percent_from_peak;
using sound_lock_math::percent_from_power;
using sound_lock_math::recovery_tau_ms;
using sound_lock_math::resolve_base_volume;
using sound_lock_math::smooth_level;
using sound_lock_math::target_gain;
using sound_lock_math::volume_needs_write;
using sound_lock_math::volume_with_gain;
using sound_lock_math::VolumeConflict;

// ───────────────────────── 常量 ─────────────────────────

// FFT 分析间隔（hop）。20ms 一帧 = 50Hz 的表刷新率：比人眼能分辨的快，也不至于让
// 1024 点 FFT 的调用频率高到影响省电目标（实测单次约 10µs 量级）。
constexpr float kHopMs = 20.0f;

// 包络时间常数。电平「升快降慢」是为了「跟得上但不抽搐」；
// 增益的压低 / 回升时间常数不再写死在这里 —— 它们来自「响应速度」档位（见 sound_lock_math.h
// 的响应速度档位一节），由 set_response_params 写入原子量，音频线程每拍实时换算。
constexpr float kLevelAttackMs = 60.0f;
constexpr float kLevelReleaseMs = 250.0f;

// 快速检测包络（3.15.2）：限幅判定的输入口径，与上面的显示包络刻意分成两份
// （理由见 sound_lock_math::fast_peak 与 sound_lock.h 的「响应口径」）。
// 这两个常数**不随档位变**：任何档位下「判定是否超线」都必须即时，
// 档位只控制增益压低 / 回升的快慢（那是用户能听出来的部分）。
constexpr float kDetectReleaseMs = 40.0f;  // 越线消失后检测峰值的回落时间常数
constexpr int kDetectHoldHops = 2;         // max-hold 拍数（40ms：滤掉单帧抖动的目标增益抖动）

// 时域真峰值检波（3.15.3，峰值灵敏度档位开启后才参与判定）：
//   · 子块长度 1ms：每采样只做一次取绝对值与比较，子块边界处每 ~1ms 一次 fast_peak。
//     为什么不复用 20ms 的 hop？—— 那正是要绕开的延迟：FFT 一个窗就 21.3ms，
//     短瞬态被能量平均摊薄之后「发现」本身就晚了，attack 再快也没用。
//   · 释放 30ms：瞬态过去后峰值要在几十毫秒内落回门限以下，否则限幅会被拖住，
//     听感上表现为「响一下之后声音闷了一阵」。它与增益的恢复时长（recovery_ms，
//     默认 800ms）是两回事 —— 后者才是用户能听出来的那段。
//   · max-hold 2 块（2ms）：滤掉单个子块的读数抖动，避免目标增益在块边界上跳。
constexpr float kTdBlockMs = 1.0f;
constexpr float kTdReleaseMs = 30.0f;
constexpr int kTdHoldBlocks = 2;

constexpr float kSilentPercent = 3.0f;         // 峰值低于它（≈ -58dBFS）视为静音
// 「哪几个频段越线」的保持时长（hop 数）。判定本身每 20ms 做一次，不保持的话状态行文字会
// 每 20ms 在「高频越线」与「使用说明」之间闪；0.6s 既看不出滞后，也不至于把旧结论留着不撤。
constexpr int kOverHoldTicks = 30;
constexpr int kQuietTicksBeforeSlowDown = 100;  // 连续 2s 静音后降频处理
constexpr int kQuietDivisor = 5;                // 静音期每 5 个 hop 才做一次 FFT（100ms）
// 静音期的「时域唤醒门」门限（时域 RMS，线性幅度）。
// 推导：kSilentPercent=3% 对应 dB = 0.6×3-60 = -58.2dBFS，即幅度 ≈ 1.2e-3、正弦 RMS ≈ 8.7e-4；
// 取 1.0e-3 与它同量级。这个门只决定「这一拍要不要跑 FFT」，不参与任何测量口径，
// 因此宁可略灵敏（早一拍醒）也不要略迟钝（多等一个慢节拍）。
constexpr float kQuietRmsThreshold = 1.0e-3f;
// 会话下发（push_pass）的自适应节流（3.12.3 引入，3.15.2 改为**按时间**计）：
//   - 增益正在动（攻击 / 恢复中）→ 40ms：恢复期是用户最容易看出「阶梯」的地方
//     （40ms × 每步 ≤2 个音量单位，听不出台阶；250ms 就会一顿一顿）；
//   - 稳态限幅（增益已settled，但仍在压）→ 100ms；
//   - 连续几轮都没得写 → 250ms（空闲节拍）。
// 为什么必须节流：每一轮 push_pass 都要**重新枚举音频会话**（跨进程 COM，实测本机约 0.9~1.8ms/轮），
// 按音频循环的节拍（约 100 次/秒）每 5 轮做一次就是 20 轮/秒 ≈ 36% 单核 —— 而稳态限幅期间
// 往往一个值都不需要写。改为 100ms（10 轮/秒）后实测「正在限幅」约 18% → 9%；
// 不越线时走空闲节拍，实测约 4%（与关闭声音锁的基线相当）。
//
// 为什么从「循环计数」改成「毫秒」：循环频率在事件 / 轮询 / 空转三种模式下差一个数量级
// （约 100Hz ~ 1000Hz），同一份「10 轮」在不同机器、不同驱动上会变成 10ms~1s ——
// 恢复期的阶梯感与「有的机器更迟钝」正是这么来的。改成毫秒后节拍与循环频率解耦。
constexpr int kPushIntervalActiveMs = 100;
constexpr int kPushIntervalRecoverMs = 40;
constexpr int kPushIntervalIdleMs = 250;
constexpr int kPushIdlePassesBeforeBackoff = 3;
// 两次下发的**最小**间隔（即使「突然变响 / 压制结束」这类抢发路径也不越过它）。
// 依据：检测峰值每个 hop（20ms）才更新一次，比它更密的下发只是把同一个值重复写给混音器。
constexpr int kPushMinGapMs = 20;
constexpr float kPushMovingDelta = 0.01f;       // 增益与「上次下发的增益」差超过它 → 算「正在动」
constexpr float kForcePushRatio = 0.97f;        // 增益瞬降超过它 → 立刻下发（攻击不等节流）
constexpr int kAdoptMismatchPasses = 2;         // 连续两轮不符才认定「用户接管了这条会话」
constexpr int kAdoptDelta = 4;                  // 不符阈值（音量单位）：滤掉设备量化噪声
// 基准记忆的回收时长（见 prune_memory）：
//   · 不欠恢复的记 2 分钟没再碰过就忘掉（它只是「这个程序原来多大声」的缓存）；
//   · 欠着恢复的记留 30 分钟 —— 会话消失后短时间内回来还能补写回基准，再久基本不会回来，
//     留着只会让记忆表无界增长（而它的价值已经随会话消失了）。
constexpr int kMemoryTtlMs = 120000;
constexpr int kOwedMemoryTtlMs = 1800000;
constexpr uint32_t kEventWaitMs = 200;          // 事件驱动模式的等待上限
constexpr uint32_t kPollWaitMs = 10;            // 轮询回退模式的轮询间隔
constexpr int kWatchdogTimeouts = 5;            // 连续超时次数 → 认为采集已死，重建
constexpr int kRebindTicks = 100;               // 每 2s 检查一次默认端点是否被切走

// 两个音频子格式 GUID（ksmedia.h 的常量，本地定义见文件头说明）。
constexpr GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010,
                              {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kSubtypeIeeeFloat = {0x00000003, 0x0000, 0x0010,
                                    {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

bool guid_equal(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }

// ───────────────────────── 跨线程状态（唯一出入口） ─────────────────────────

std::atomic<bool> g_enabled{false};
std::atomic<int> g_limit{sound_lock_math::kDefaultLimitPercent};
// 响应速度（3.15.2）：档位 + 两个**生效**的毫秒值。音频线程每拍读它们换算包络系数，
// 因此改档位是热生效的（不需要重开采集，也不会中断正在进行的限幅）。
// 档位本身不影响压制，只用于回显与落盘；把它也放这里是为了「谁改的、现在是什么」
// 只有一个真源（UiState 里那份只是镜像）。
std::atomic<int> g_preset{static_cast<int>(sound_lock_math::kDefaultResponsePreset)};
std::atomic<int> g_attack_ms{sound_lock_math::kDefaultAttackMs};
std::atomic<int> g_recovery_ms{sound_lock_math::kDefaultRecoveryMs};
// 峰值灵敏度（3.15.3）：与上面三个档位量同款 —— 进程级原子量是唯一生效值来源。
// 默认 Off（= 判定量等价 3.15.2）：开启会改变听感（瞬态更常被压），必须由用户显式选择。
std::atomic<int> g_peak_sense{static_cast<int>(sound_lock_math::kDefaultPeakSense)};
std::atomic<bool> g_available{true};
std::mutex g_reason_mutex;
std::string g_reason;

// 电平快照：无锁发布。写入顺序 = 三个电平 → 三个标志 → seq++（release），
// 读取侧用「读 seq → 读数据 → 再读 seq」的双读校验识别撕裂，四字节原子量在 x86/ARM64
// 上都是无锁的，音频线程因此永不阻塞。
std::atomic<uint32_t> g_seq{0};
std::atomic<float> g_level_low{0.0f};
std::atomic<float> g_level_mid{0.0f};
std::atomic<float> g_level_high{0.0f};
std::atomic<bool> g_level_limiting{false};
std::atomic<bool> g_level_transient{false};
std::atomic<bool> g_level_attenuating{false};
std::atomic<bool> g_level_silent{true};
std::atomic<uint32_t> g_level_over_mask{0};
std::atomic<float> g_level_atten_db{0.0f};

std::atomic<bool> g_running{false};
// set_enabled 在 SetEvent 返回前保留句柄所有权，避免工作线程同时退出、关闭并复用句柄。
std::atomic<std::shared_ptr<void>> g_wake_event;
std::mutex g_thread_mutex;
std::jthread g_thread;

void set_reason(const std::string& text) {
  {
    std::lock_guard<std::mutex> lock(g_reason_mutex);
    g_reason = text;
  }
  g_available.store(false);
}

void clear_reason() {
  {
    std::lock_guard<std::mutex> lock(g_reason_mutex);
    g_reason.clear();
  }
  g_available.store(true);
}

// ───────────────────────── 小工具 ─────────────────────────

// 线程级 COM 初始化 RAII。音频线程用 MTA：这个线程只做「取接口 → 调方法」，
// 不需要任何公寓语义，MTA 下不会被别的进程的 STA 消息泵拖住。
class ScopedCom {
 public:
  ScopedCom() : hr_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
  ~ScopedCom() {
    if (hr_ == S_OK) CoUninitialize();
  }
  ScopedCom(const ScopedCom&) = delete;
  ScopedCom& operator=(const ScopedCom&) = delete;
  // S_OK：本线程首次初始化，析构需 CoUninitialize；S_FALSE：已初始化，不重复反初始化；
  // RPC_E_CHANGED_MODE：调用方线程已按 STA 初始化过，仍可用接口指针，同样不反初始化。
  bool usable() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

 private:
  HRESULT hr_;
};

// COM 智能指针（Release 风格），与 volume.cpp 的同名实现同款：那些类在 volume.cpp 的
// 匿名命名空间里，跨不了编译单元，这里自持一份比把内部实现提成公开 API 更干净。
template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  T** operator&() {  // NOLINT：仅用于 out 参数接收
    reset();
    return &ptr_;
  }
  T* operator->() const { return ptr_; }
  T* get() const { return ptr_; }
  bool valid() const { return ptr_ != nullptr; }

  void attach(T* p) {
    reset();
    ptr_ = p;
  }
  void reset() {
    if (ptr_ != nullptr) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

std::string wide_to_utf8(const wchar_t* text) {
  if (text == nullptr || *text == L'\0') return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return {};
  std::string out(static_cast<std::size_t>(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

// 端点 ID（用于识别「默认播放设备被切走了」）。
std::string device_id_of(IMMDevice* device) {
  if (device == nullptr) return {};
  LPWSTR raw = nullptr;
  if (FAILED(device->GetId(&raw)) || raw == nullptr) return {};
  const std::string id = wide_to_utf8(raw);
  CoTaskMemFree(raw);
  return id;
}

// 会话标识（GetSessionIdentifier 由 COM 任务分配器分配，必须 CoTaskMemFree 回收）。
std::string session_identifier(IAudioSessionControl2* control) {
  LPWSTR raw = nullptr;
  if (control == nullptr || FAILED(control->GetSessionIdentifier(&raw)) || raw == nullptr) {
    return {};
  }
  const std::string id = wide_to_utf8(raw);
  CoTaskMemFree(raw);
  return id;
}

int clamp_level(int level) { return std::clamp(level, 0, 100); }

// 单调时钟毫秒（只用于节流与 dt 测量，不参与任何音频换算，因此不需要绝对精度）。
int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 采集格式（由设备混音格式解析而来）。
struct SampleFormat {
  bool is_float = true;
  int channels = 2;
  int bytes_per_sample = 4;
  int block_align = 8;
  float sample_rate = 48000.0f;
  int hop_samples = 960;       // 一个分析间隔的样本数（FFT 节拍）
  int td_block_samples = 48;   // 一个时域峰值子块的样本数（约 1ms，见 kTdBlockMs）
};

// 一条被管辖的会话。base 是「用户设定的音量」——限幅期间它保持不变，
// 实际下发值 = base × 增益，因此松开限幅时能精确回到用户原本的音量。
struct Target {
  uint32_t pid = 0;
  bool system_sounds = false;
  std::string session_id;
  int base = 100;
  int applied = -1;   // 最近一次下发的值；-1 = 从未下发 / 已恢复
  int mismatch = 0;   // 连续「读到值与下发值不符」的轮数（判定用户接管用）
  bool user_owned = false;  // 用户自己动过 → 退出本次限幅管辖（不压、也不回升覆盖）
  uint32_t seen_pass = 0;
};

// 会话基准音量的记忆（见 sound_lock.h 的「基准音量」一节）。
// 它**必须比 Target 活得久**：Target 每轮按枚举重建，会话一消失就被 prune 掉，
// 而「用户原本设成多少」与「我们还欠谁一次恢复」恰恰要在会话消失 / 重建之后仍然记得，
// 否则就会重演 3.23.11 现场那三个症状（越压越低、调不回来、退出后不回升）。
struct VolumeMemory {
  uint32_t pid = 0;
  bool system_sounds = false;
  std::string session_id;
  int base = 100;       // 用户设定的基准音量（压制时的乘数基底）
  int applied = -1;     // 最近一次下发的值；>=0 = 我们还欠它一次恢复
  int64_t touched_ms = 0;
};

class Engine {
 public:
  void run(std::stop_token stop_token);

 private:
  bool open_capture(std::string& reason);
  void close_capture();
  bool restore_and_close();
  // 取走当前所有可用音频包；返回本次是否真的取到了数据（供「空转护栏」判断，
  // 见 run() 里 Sleep(1) 那处说明）。
  bool drain();
  void append_samples(const BYTE* data, UINT32 frames);
  void push_sample(float sample);
  void maybe_analyze();
  void update_limiter();
  bool push_pass(float gain);
  void maybe_rebind_device();
  void reset_analysis_window();
  void publish_levels(bool silent, bool limiting, bool attenuating, bool transient);
  void publish_zero();
  DWORD wait_event(uint32_t timeout_ms);
  // 最近一个 hop 的时域 RMS 是否已经越过「可闻下限」（静音降频期的唤醒门，见 maybe_analyze）。
  bool recent_activity() const;

  Target* find_target(uint32_t pid, const std::string& id, bool system_sounds);
  void prune_targets();

  // ── 基准音量 / 欠恢复记忆（见 sound_lock.h 的「基准音量」一节）──
  // 只是 (pid, session_id) → (base, applied) 的一张表，没有 COM 对象，代价可忽略。
  VolumeMemory* find_memory(uint32_t pid, const std::string& id, bool system_sounds);
  VolumeMemory& remember(uint32_t pid, const std::string& id, bool system_sounds);
  // 新会话该用哪个基准（exact 记 → 同进程欠恢复的记 → 设备当前值）。
  int remembered_base(uint32_t pid, const std::string& id, bool system_sounds, int observed);
  // 新会话是否「本来就欠一次恢复」（>=0 时随 Target 一起继承，退出/关闭时才会真的写回去）。
  int remembered_applied(uint32_t pid, const std::string& id, bool system_sounds);
  // 回收旧记：不欠恢复的 2 分钟、欠着的 30 分钟（理由见 kMemoryTtlMs / kOwedMemoryTtlMs）。
  void prune_memory();

  // 采集
  ComPtr<IMMDevice> device_;
  ComPtr<IAudioClient> client_;
  ComPtr<IAudioCaptureClient> capture_;
  ComPtr<IAudioSessionManager2> manager_;
  std::string device_id_;
  HANDLE wake_event_ = nullptr;
  HANDLE buffer_event_ = nullptr;
  bool event_mode_ = false;
  bool capture_open_ = false;
  SampleFormat format_;
  int timeouts_ = 0;

  // 分析
  dsp::Fft fft_;
  std::vector<float> ring_;        // 环形历史（长度恒为 kFftSize）
  std::vector<float> fft_input_;   // 线性化的 FFT 输入
  std::vector<float> power_;       // 单边功率谱
  float bands_[kBandCount] = {0.0f, 0.0f, 0.0f};
  float level_[kBandCount] = {0.0f, 0.0f, 0.0f};
  std::size_t ring_pos_ = 0;
  int filled_ = 0;
  int since_fft_ = 0;
  int quiet_ticks_ = 0;
  int slow_div_ = 0;
  float level_attack_ = 0.3f;
  float level_release_ = 0.08f;
  // 判定口径（FFT 侧）：快速检测峰值（瞬时攻击 + max-hold + 短释放，见 fast_peak）。
  // detect_release_ 按实际 hop 时长换算；level_ 只负责「表上显示多少」。
  float detect_peak_ = 0.0f;
  int detect_hold_left_ = 0;
  float detect_release_ = 0.3f;
  // 判定口径（时域侧，3.15.3）：~1ms 子块峰值 + 同一套 fast_peak 包络。
  // 它按**子块**节拍（约 1000Hz）驱动而不是按 hop（50Hz），因此融合必须放在
  // update_limiter 里（那里跑得比 hop 快），不能塞进 maybe_analyze。
  // 峰值灵敏度为「关闭」时这些量照旧更新（每采样一次绝对值与比较，代价可忽略），
  // 只是不参与判定 —— 这样切档是真正热生效的，不需要重开采集补历史。
  float td_peak_ = 0.0f;      // 已包络的时域真峰值（0~100，与 FFT 同一把尺子）
  int td_hold_left_ = 0;
  float td_release_ = 0.3f;
  float td_block_peak_ = 0.0f;  // 当前子块内累积的 |x| 峰值（线性幅度）
  int td_block_count_ = 0;      // 当前子块已累积的样本数
  int td_block_samples_ = 48;
  // 本拍是时域峰值（而不是 FFT 频段）把判定顶过门限的。发布给界面用于状态行文案。
  bool transient_trigger_ = false;

  // 压制
  std::vector<Target> targets_;
  // 跨会话重建存活的基准记忆；restore_and_close 恢复完才清空（那时账已经结清）。
  std::vector<VolumeMemory> memory_;
  float gain_ = 1.0f;
  float pushed_gain_ = 1.0f;
  bool attenuating_ = false;
  uint32_t over_mask_ = 0;    // 触发限幅的频段（带保持；见 kOverHoldTicks）
  int over_hold_ticks_ = 0;
  int64_t next_push_ms_ = 0;  // 下次允许下发的时间戳（now_ms 口径）
  int64_t last_push_ms_ = 0;  // 上一次真的下发的时间戳（抢发路径的最小间隔用它）
  int64_t last_limiter_ms_ = 0;  // 上一拍 update_limiter 的时间戳（用于实测 dt）
  int idle_passes_ = 0;  // 连续「没东西可写」的下发轮数（≥kPushIdlePassesBeforeBackoff 就退到慢节拍）
  uint32_t pass_counter_ = 0;
  int rebind_countdown_ = kRebindTicks;
  // 所在 worker 的停止信号（start() 的 jthread 注入，run() 开头保存）。
  std::stop_token stop_token_;
};

// ───────────────────────── 采集 ─────────────────────────

bool parse_mix_format(const WAVEFORMATEX* wf, SampleFormat& out, std::string& reason) {
  if (wf == nullptr || wf->nChannels == 0) {
    reason = "音频混音格式无效";
    return false;
  }
  out.channels = std::min<int>(wf->nChannels, 8);
  out.sample_rate = static_cast<float>(wf->nSamplesPerSec);
  if (!(out.sample_rate > 4000.0f)) {
    reason = "音频采样率异常，无法分析";
    return false;
  }

  WORD tag = wf->wFormatTag;
  if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
    const GUID sub = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->SubFormat;
    tag = guid_equal(sub, kSubtypeIeeeFloat) ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
  }

  if (tag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
    out.is_float = true;
    out.bytes_per_sample = 4;
  } else if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) {
    out.is_float = false;
    out.bytes_per_sample = 2;
  } else {
    reason = "音频混音格式不受支持（仅支持 32 位浮点 / 16 位整数）";
    return false;
  }

  const int minimum_align = out.channels * out.bytes_per_sample;
  out.block_align = std::max<int>(wf->nBlockAlign, minimum_align);
  out.hop_samples = std::max(1, static_cast<int>(out.sample_rate * kHopMs / 1000.0f + 0.5f));
  // 时域子块同样按设备实际采样率换算（44.1k / 48k / 96k 手感一致，不要写死 48k）。
  out.td_block_samples = std::max(1, static_cast<int>(out.sample_rate * kTdBlockMs / 1000.0f + 0.5f));
  return true;
}

bool Engine::open_capture(std::string& reason) {
  reason.clear();

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator.valid()) {
    reason = "音频枚举器不可用（音频服务未运行）";
    return false;
  }

  IMMDevice* raw_device = nullptr;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &raw_device)) ||
      raw_device == nullptr) {
    reason = "未检测到可用的音频播放设备";
    return false;
  }
  device_.attach(raw_device);
  device_id_ = device_id_of(device_.get());

  if (FAILED(device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(&client_))) ||
      !client_.valid()) {
    reason = "音频端点激活失败（可能被其它程序独占）";
    return false;
  }

  // 混音格式：CoTaskMemAlloc 分配，RAII 兜住所有提前 return。
  WAVEFORMATEX* mix = nullptr;
  if (FAILED(client_->GetMixFormat(&mix)) || mix == nullptr) {
    reason = "无法获取音频混音格式";
    return false;
  }
  std::string format_reason;
  if (!parse_mix_format(mix, format_, format_reason)) {
    CoTaskMemFree(mix);
    reason = format_reason;
    return false;
  }

  // 共享模式 + loopback。缓冲时长试几个候选值：不同声卡驱动对共享模式下
  // 「必须等于周期整数倍」的校验严格程度不一样，0 / 默认周期 / 两倍周期依次试，
  // 比定死一个值然后在某些机器上直接起不来要稳。
  REFERENCE_TIME default_period = 0;
  REFERENCE_TIME min_period = 0;
  if (FAILED(client_->GetDevicePeriod(&default_period, &min_period)) || default_period <= 0) {
    default_period = 100000;  // 10ms
  }
  const REFERENCE_TIME durations[] = {0, default_period, default_period * 2};

  buffer_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  bool initialized = false;
  if (buffer_event_ != nullptr) {
    for (const REFERENCE_TIME duration : durations) {
      const HRESULT hr =
          client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                              AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                              duration, 0, mix, nullptr);
      if (SUCCEEDED(hr)) {
        initialized = true;
        break;
      }
    }
    if (initialized && FAILED(client_->SetEventHandle(buffer_event_))) initialized = false;
  }

  event_mode_ = initialized;
  if (!initialized) {
    // 事件驱动起不来（驱动不支持 / 事件句柄被拒）→ 退到轮询：语义完全一样，
    // 只是靠 10ms 超时去问「有没有新包」，多几次空转而已。
    if (buffer_event_ != nullptr) {
      CloseHandle(buffer_event_);
      buffer_event_ = nullptr;
    }
    if (FAILED(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                   10000000 /*1s*/, 0, mix, nullptr))) {
      CoTaskMemFree(mix);
      reason = "音频端点无法采集（可能被独占模式占用）";
      return false;
    }
  }
  CoTaskMemFree(mix);

  if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient),
                                 reinterpret_cast<void**>(&capture_))) ||
      !capture_.valid()) {
    reason = "音频采集接口不可用";
    return false;
  }

  // 会话管理器（与采集共用同一个端点）。拿不到不算致命：此时只是「能测不能压」，
  // 界面会通过 attenuating=false + limiting=true 明确告诉用户「超出限度但无可调音源」。
  device_->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(&manager_));

  if (FAILED(client_->Start())) {
    reason = "音频采集启动失败";
    return false;
  }

  // 分析状态与包络系数（按实际 hop 时长换算，44.1k / 48k / 96k 手感一致）。
  // 注意这里只换算**显示包络**与**检测包络回落**：增益的压低 / 回升系数在 update_limiter
  // 里按实测 dt 与用户档位实时换算（改档位不需要重开采集，也就不会打断正在进行的限幅）。
  ring_.assign(dsp::kFftSize, 0.0f);
  fft_input_.assign(dsp::kFftSize, 0.0f);
  power_.assign(dsp::kBinCount, 0.0f);
  const float hop_ms = static_cast<float>(format_.hop_samples) / format_.sample_rate * 1000.0f;
  level_attack_ = sound_lock_math::envelope_coef(hop_ms, kLevelAttackMs);
  level_release_ = sound_lock_math::envelope_coef(hop_ms, kLevelReleaseMs);
  detect_release_ = sound_lock_math::envelope_coef(hop_ms, kDetectReleaseMs);
  // 时域侧按**子块**节拍换算释放系数（不是 hop）：两者差 20 倍，混用会让「30ms 释放」
  // 实际变成 0.6 秒，表现为瞬态过后声音被闷住一阵。
  td_block_samples_ = format_.td_block_samples;
  const float td_block_ms =
      static_cast<float>(td_block_samples_) / format_.sample_rate * 1000.0f;
  td_release_ = sound_lock_math::envelope_coef(td_block_ms, kTdReleaseMs);
  reset_analysis_window();
  targets_.clear();
  gain_ = 1.0f;
  pushed_gain_ = 1.0f;
  attenuating_ = false;
  next_push_ms_ = 0;
  last_push_ms_ = 0;
  last_limiter_ms_ = 0;
  idle_passes_ = 0;
  timeouts_ = 0;
  rebind_countdown_ = kRebindTicks;
  capture_open_ = true;
  return true;
}

void Engine::close_capture() {
  if (!capture_open_ && !client_.valid()) {
    // 仍要清掉可能残留的事件句柄（open 中途失败时 CreateEvent 已经成功）。
    if (buffer_event_ != nullptr) {
      CloseHandle(buffer_event_);
      buffer_event_ = nullptr;
    }
    return;
  }
  // 先 Stop 再释放：反过来会让驱动在已释放的客户端上回调事件。
  if (client_.valid()) client_->Stop();
  capture_.reset();
  manager_.reset();
  client_.reset();
  device_.reset();
  if (buffer_event_ != nullptr) {
    CloseHandle(buffer_event_);
    buffer_event_ = nullptr;
  }
  event_mode_ = false;
  capture_open_ = false;
  device_id_.clear();
}

bool Engine::restore_and_close() {
  const bool had_capture = capture_open_;
  if (capture_open_) {
    // 把压过的会话音量写回用户基准值。这一步绝不能省：
    // 少了它，软件退出后系统里会留下一堆「只有一半音量」的程序，用户只能自己一个个调回去。
    //
    // 判据必须带上 memory_：会话可能在压低期间消失又被 prune 出 targets_，
    // 但「欠谁一次恢复」记在 memory_ 里 —— 只判 targets_ 会让这种会话永远恢复不了
    // （现场症状正是「关闭声音锁、退出软件后音量还是低」）。
    if (manager_.valid() && (!targets_.empty() || !memory_.empty())) push_pass(1.0f);
    targets_.clear();
    memory_.clear();  // 恢复过一轮了：账结清，下次开启重新学基准
    gain_ = 1.0f;
    pushed_gain_ = 1.0f;
    attenuating_ = false;
    // 电平也要清成 0 并对外发布：关采集（切设备 / 关开关）之后旧读数已经不代表任何设备，
    // 不清的话表会**冻在最后一帧**上，看起来像「还有声音」。
    publish_zero();
  }
  close_capture();
  return had_capture;
}

DWORD Engine::wait_event(uint32_t timeout_ms) {
  if (event_mode_ && buffer_event_ != nullptr) {
    HANDLE handles[2] = {wake_event_, buffer_event_};
    return WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
  }
  // 轮询模式：只等自己的唤醒事件（音频数据靠超时醒来主动去问）。
  return WaitForSingleObject(wake_event_, timeout_ms) == WAIT_OBJECT_0 ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

bool Engine::drain() {
  if (!capture_.valid()) return false;
  // 单帧合法上限：10 秒的样本量。设备报出超过它的帧数只可能是元数据坏了，
  // 直接放弃这一批（宁可丢 10 秒音频，也不越界读）。
  const UINT32 sane_max = static_cast<UINT32>(format_.sample_rate * 10.0f) + 1;

  bool got = false;
  while (!stop_token_.stop_requested()) {
    UINT32 packet = 0;
    if (FAILED(capture_->GetNextPacketSize(&packet)) || packet == 0) break;

    BYTE* data = nullptr;
    UINT32 frames = 0;
    DWORD flags = 0;
    if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;

    got = true;
    if (frames > 0 && frames <= sane_max) {
      // DATA_DISCONTINUITY：设备重启 / 格式切换导致历史样本失效 → 丢弃分析窗与包络历史，
      // 否则新旧样本拼在一起会在频谱上造出一堆并不存在的频率成分。
      if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) reset_analysis_window();
      const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
      append_samples(silent ? nullptr : data, frames);
    }

    // 与成功的 GetBuffer 严格配对：本函数只有一个出口，不存在漏调 ReleaseBuffer 的分支。
    capture_->ReleaseBuffer(frames);
  }
  return got;
}

void Engine::append_samples(const BYTE* data, UINT32 frames) {
  const int channels = format_.channels;
  const int bytes = format_.bytes_per_sample;
  // 边界复核：数据来自设备，格式元数据也来自设备 —— 两者都可能因为驱动异常而不自洽，
  // 因此这里再判一次，不自洽就整批丢弃（绝不按错误的跨度去读内存）。
  if (channels <= 0 || bytes <= 0 || format_.block_align < channels * bytes) return;

  for (UINT32 f = 0; f < frames; ++f) {
    float sample = 0.0f;
    if (data != nullptr) {
      const BYTE* frame = data + static_cast<std::size_t>(f) *
                                     static_cast<std::size_t>(format_.block_align);
      float acc = 0.0f;
      for (int c = 0; c < channels; ++c) {
        const BYTE* p = frame + static_cast<std::size_t>(c) * static_cast<std::size_t>(bytes);
        if (format_.is_float) {
          float v = 0.0f;
          std::memcpy(&v, p, sizeof(v));  // memcpy 而非强转：不假设缓冲对齐
          acc += v;
        } else {
          std::int16_t v = 0;
          std::memcpy(&v, p, sizeof(v));
          acc += static_cast<float>(v) / 32768.0f;
        }
      }
      sample = acc / static_cast<float>(channels);  // 多声道下混为单声道供频谱分析
    }
    push_sample(sample);
  }
}

void Engine::push_sample(float sample) {
  ring_[ring_pos_] = sample;
  ring_pos_ = (ring_pos_ + 1) % static_cast<std::size_t>(dsp::kFftSize);
  if (filled_ < dsp::kFftSize) ++filled_;

  // 时域真峰值检波（3.15.3）：每个采样只做一次取绝对值与比较，子块边界处才走一次包络。
  // 这里是**纯算术**：绝不在这里做任何 COM 调用（会话枚举实测约 1.5ms/轮，放进来会拖住
  // 采集缓冲的回收）。判定、融合与下发全部留在主循环的 update_limiter 里。
  // NaN 样本按 0：它只可能让峰值回落，不可能把峰值顶高。
  const float magnitude = (sample == sample) ? std::fabs(sample) : 0.0f;
  if (magnitude > td_block_peak_) td_block_peak_ = magnitude;
  if (++td_block_count_ >= td_block_samples_) {
    const float block_percent = percent_from_peak(td_block_peak_);
    td_peak_ = fast_peak(td_peak_, block_percent, td_hold_left_, kTdHoldBlocks, td_release_);
    td_block_peak_ = 0.0f;
    td_block_count_ = 0;
  }

  if (++since_fft_ >= format_.hop_samples) {
    since_fft_ = 0;
    maybe_analyze();
  }
}

bool Engine::recent_activity() const {
  // 只看最近一个 hop 的样本（环形历史里最新的一段）。约 960 次乘加 ≈ 微秒级，
  // 与它省下的一整次 1024 点 FFT 相比可以忽略。
  const int span = std::min<int>(format_.hop_samples, dsp::kFftSize);
  if (span <= 0) return false;
  double acc = 0.0;
  for (int i = 0; i < span; ++i) {
    // ring_pos_ 指向「最老」的那一格，因此最新样本要从它往前数。
    const std::size_t idx =
        (ring_pos_ + dsp::kFftSize - 1 - static_cast<std::size_t>(i)) % dsp::kFftSize;
    const float v = ring_[idx];
    if (v == v) acc += static_cast<double>(v) * static_cast<double>(v);  // NaN 不计入
  }
  const double rms = std::sqrt(acc / static_cast<double>(span));
  return rms > static_cast<double>(kQuietRmsThreshold);
}

void Engine::reset_analysis_window() {
  std::fill(ring_.begin(), ring_.end(), 0.0f);
  std::fill(level_, level_ + kBandCount, 0.0f);
  filled_ = 0;
  since_fft_ = 0;
  quiet_ticks_ = 0;
  slow_div_ = 0;
  over_mask_ = 0;  // 分析窗重置（设备重建 / 数据不连续）：旧的越线结论不能再挂在界面上
  over_hold_ticks_ = 0;
  // 判定峰值同样要清：它是 max-hold 语义，留着旧峰值会让重建后的头几百毫秒平白压住音量。
  detect_peak_ = 0.0f;
  detect_hold_left_ = 0;
  // 时域峰值同理（max-hold 语义），另外瞬态触发标记也要撤下 —— 否则设备重建之后
  // 状态行还挂着「瞬时峰值越线」，而那条结论早已不代表任何设备。
  td_peak_ = 0.0f;
  td_hold_left_ = 0;
  td_block_peak_ = 0.0f;
  td_block_count_ = 0;
  transient_trigger_ = false;
}

void Engine::maybe_analyze() {
  if (filled_ < dsp::kFftSize) return;  // 历史还没填满：等下一帧再说

  // 长期静音时降频省电，但先过一道「时域唤醒门」：静音期突然出声时，若还要等慢节拍
  // （每 5 个 hop = 100ms）的下一拍才做 FFT，首次压低就会再晚最多一个慢节拍 ——
  // 这正是「静音之后第一次响尤其慢」的来源。这里用最近一个 hop 的 RMS 预判一下
  // （约 960 次乘加，可忽略）：一旦有声就按满速分析。
  // 它只是「这一拍要不要算」的门，不是测量口径 —— 判定与显示仍然全部来自 FFT。
  if (quiet_ticks_ >= kQuietTicksBeforeSlowDown && !recent_activity()) {
    if (++slow_div_ < kQuietDivisor) return;
    slow_div_ = 0;
  }

  // 把环形历史按时间顺序线性化（最老 → 最新）。每 20ms 拷 4KB，代价可忽略。
  for (int i = 0; i < dsp::kFftSize; ++i) {
    fft_input_[static_cast<std::size_t>(i)] =
        ring_[(ring_pos_ + static_cast<std::size_t>(i)) % static_cast<std::size_t>(dsp::kFftSize)];
  }
  fft_.power_spectrum(fft_input_.data(), power_.data());
  band_powers(power_.data(), dsp::kBinCount, format_.sample_rate, bands_);

  float raw[kBandCount] = {0.0f, 0.0f, 0.0f};
  for (int i = 0; i < kBandCount; ++i) {
    raw[i] = percent_from_power(bands_[i]);
    level_[i] = smooth_level(level_[i], raw[i], level_attack_, level_release_);
  }

  // 限幅判定专用口径：瞬时攻击 + max-hold + 短释放（见 sound_lock_math::fast_peak）。
  // 它**不经过**上面那条 60ms 攻击的显示包络 —— 那正是「首次压低慢半拍」的根因。
  detect_peak_ =
      fast_peak(detect_peak_, peak_percent(raw), detect_hold_left_, kDetectHoldHops, detect_release_);

  // 「哪几个频段越了线」（界面状态行要写清楚是谁在触发压制）。判据与保持都在纯逻辑层，
  // 那边有单测钉死顺序 / 容差 / 保持时长 / 脏掩码；这里只负责喂数据。
  {
    const float limit =
        static_cast<float>(std::clamp(g_limit.load(), kMinLimitPercent, kMaxLimitPercent));
    over_mask_ = sound_lock_math::hold_over_mask(
        over_mask_, sound_lock_math::over_band_mask(raw, limit), over_hold_ticks_, kOverHoldTicks);
  }

  if (peak_percent(raw) > kSilentPercent) {
    quiet_ticks_ = 0;
    slow_div_ = 0;
  } else if (quiet_ticks_ < kQuietTicksBeforeSlowDown) {
    ++quiet_ticks_;
  }

  // 电平发布放在**分析节拍**上（每个 hop 一次，约 50Hz），而不是每个音频缓冲事件一次
  // （那会到 100Hz：白做一倍的原子写与序号自增，而界面最多也只按 10Hz 画一次表）。
  // 增益/衰减标志取自当前增益快照 —— 比 update_limiter 里的值最多旧一拍（≤20ms），
  // 远比界面刷新间隔小。
  publish_levels(peak_percent(level_) <= kSilentPercent, gain_ < 0.999f, attenuating_,
                 transient_trigger_);
}

// ───────────────────────── 压制 ─────────────────────────

Target* Engine::find_target(uint32_t pid, const std::string& id, bool system_sounds) {
  for (auto& t : targets_) {
    if (t.system_sounds == system_sounds && t.pid == pid && t.session_id == id) return &t;
  }
  return nullptr;
}

void Engine::prune_targets() {
  targets_.erase(std::remove_if(targets_.begin(), targets_.end(),
                                [this](const Target& t) { return t.seen_pass != pass_counter_; }),
                 targets_.end());
}

// ── 基准音量 / 欠恢复记忆 ──
// 三条约定（改这里之前先读 sound_lock.h 的「基准音量」一节）：
//   1) 这里只存 (pid, session_id) → (base, applied)，不持任何 COM 对象；
//   2) applied >= 0 的记录是「还欠用户一次恢复」的待办，只有长时间不再出现才回收
//      （kOwedMemoryTtlMs），不随会话消失立刻丢 —— 那正是「退出后音量回不来」的成因；
//   3) 恢复完成（restore_and_close）后整表清空：账结清了，下次开启重新学基准。

VolumeMemory* Engine::find_memory(uint32_t pid, const std::string& id, bool system_sounds) {
  for (auto& m : memory_) {
    if (m.system_sounds == system_sounds && m.pid == pid && m.session_id == id) return &m;
  }
  return nullptr;
}

VolumeMemory& Engine::remember(uint32_t pid, const std::string& id, bool system_sounds) {
  if (VolumeMemory* existing = find_memory(pid, id, system_sounds)) return *existing;
  VolumeMemory fresh;
  fresh.pid = pid;
  fresh.system_sounds = system_sounds;
  fresh.session_id = id;
  fresh.touched_ms = now_ms();
  memory_.push_back(std::move(fresh));
  return memory_.back();
}

int Engine::remembered_base(uint32_t pid, const std::string& id, bool system_sounds, int observed) {
  const VolumeMemory* exact = find_memory(pid, id, system_sounds);
  const VolumeMemory* owing = nullptr;
  for (const auto& m : memory_) {
    if (m.system_sounds == system_sounds && m.pid == pid && m.applied >= 0) {
      owing = &m;
      break;
    }
  }
  return resolve_base_volume(observed, exact != nullptr, exact != nullptr ? exact->base : 0,
                             owing != nullptr, owing != nullptr ? owing->base : 0);
}

int Engine::remembered_applied(uint32_t pid, const std::string& id, bool system_sounds) {
  if (const VolumeMemory* exact = find_memory(pid, id, system_sounds)) return exact->applied;
  for (const auto& m : memory_) {
    if (m.system_sounds == system_sounds && m.pid == pid && m.applied >= 0) return m.applied;
  }
  return -1;
}

void Engine::prune_memory() {
  const int64_t now = now_ms();
  memory_.erase(std::remove_if(memory_.begin(), memory_.end(),
                               [now](const VolumeMemory& m) {
                                 const int64_t ttl = m.applied >= 0 ? kOwedMemoryTtlMs : kMemoryTtlMs;
                                 return now - m.touched_ms > ttl;
                               }),
                memory_.end());
}

bool Engine::push_pass(float gain) {
  if (!manager_.valid()) return false;
  ++pass_counter_;

  // 一次压制过程结束（增益回到 1.0）：解除「用户接管」标记，下一轮限幅可以重新接管这些会话；
  // 否则用户随手调过一次音量，这条会话就永久脱离声音锁管辖了。
  const bool full_release = gain >= 0.999f;
  if (full_release) {
    for (auto& t : targets_) {
      t.user_owned = false;
      t.mismatch = 0;
    }
  }

  ComPtr<IAudioSessionEnumerator> enumerator;
  if (FAILED(manager_->GetSessionEnumerator(&enumerator)) || !enumerator.valid()) return false;
  int count = 0;
  if (FAILED(enumerator->GetCount(&count)) || count <= 0) {
    prune_targets();
    return false;
  }

  // 本进程自己的会话必须跳过：loopback 采集会在默认渲染端点上创建一条属于本进程的会话
  // （Windows 把它列进音量混音器），而我们**正在**采集，所以它一直是 Active 的。
  // 不跳过的话：① 它会被当成「正在发声的程序」写音量（我们在压自己，与听到的内容无关）；
  // ② 只有它在响时 attenuating_ 仍为真，状态行会假报「正在限幅」；
  // ③ 退出时还会往它写一次基准值。它与 volume.cpp 的过滤是同一条约定。
  const uint32_t self_pid = GetCurrentProcessId();

  bool wrote = false;
  for (int i = 0; i < count; ++i) {
    ComPtr<IAudioSessionControl> base;
    if (FAILED(enumerator->GetSession(i, &base)) || !base.valid()) continue;

    ComPtr<IAudioSessionControl2> control;
    if (FAILED(base->QueryInterface(__uuidof(IAudioSessionControl2),
                                    reinterpret_cast<void**>(&control))) ||
        !control.valid()) {
      continue;
    }

    AudioSessionState state = AudioSessionStateExpired;
    if (FAILED(control->GetState(&state)) || state == AudioSessionStateExpired) continue;

    const bool system_sounds = control->IsSystemSoundsSession() == S_OK;
    uint32_t pid = 0;
    if (!system_sounds) {
      // 系统声音会话的 GetProcessId 不可信（报的是调用方自己），因此按标志匹配、pid 恒 0。
      DWORD process_id = 0;
      if (FAILED(control->GetProcessId(&process_id)) || process_id == 0) continue;
      if (process_id == self_pid) continue;  // 自己的采集会话：不是音源
      pid = process_id;
    }
    const std::string session_id = session_identifier(control.get());

    ComPtr<ISimpleAudioVolume> volume;
    if (FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume),
                                       reinterpret_cast<void**>(&volume))) ||
        !volume.valid()) {
      continue;
    }

    float scalar = 1.0f;
    if (FAILED(volume->GetMasterVolume(&scalar))) continue;
    const int observed = clamp_level(static_cast<int>(scalar * 100.0f + 0.5f));

    Target* target = find_target(pid, session_id, system_sounds);
    if (target == nullptr) {
      // 基准与「欠恢复」状态都从记忆里继承（见 sound_lock.h 的「基准音量」一节）：
      // 直接拿 observed 当基准，会让「会话重建后继承了被压过的音量」被当成用户设定值，
      // 于是每重建一次再乘一次增益 —— 用户看到的就是「过几秒又自动调低一截」。
      const int inherited_base = remembered_base(pid, session_id, system_sounds, observed);
      const int inherited_applied = remembered_applied(pid, session_id, system_sounds);
      Target fresh;
      fresh.pid = pid;
      fresh.system_sounds = system_sounds;
      fresh.session_id = session_id;
      fresh.base = inherited_base;
      // 继承下来的 applied >= 0 表示「我们仍欠这条会话一次恢复」：带着它，本轮（乃至
      // 退出时的 full_release）才不会被「从未下发过」那条短路判据跳过。
      fresh.applied = inherited_applied;
      targets_.push_back(fresh);
      target = &targets_.back();
      // 这里**只读**记忆不写：真正要记的是「我们写了它多少」，落在下面每次成功下发的
      // 记账里。否则一串只是路过（从未被压过）的会话会把记忆表撑大却毫无价值。
    } else if (target->applied < 0 && !full_release) {
      // 从未下发过（且本轮不是恢复轮）：基准跟着设备真值走 —— 用户在这期间自己调过音量，
      // 要以他调后的值为准。恢复轮刻意不刷新：那一轮的 base 就是要写回去的目标。
      target->base = observed;
    }
    // 标记「本轮见过」要放在 Active 判断**之前**：暂停中的会话照样登记，
    // 否则「暂停 → 继续播放」会让它被当成新会话，基准音量被当成「已压过的值」而逐次往下漂。
    target->seen_pass = pass_counter_;

    // 只压正在发声的会话：暂停中的会话不产生声音，动它只会让用户下次播放时发现音量被改过。
    // 恢复轮例外：欠着的账必须结清，暂停中的会话同样要写回基准（否则它下次一播放就变小）。
    if (state != AudioSessionStateActive && !full_release) continue;

    // 与上次下发的值对照（三态裁决见 sound_lock_math::note_observed_volume）。
    // Pending 这一拍**不写**是刻意的：旧实现在计数的同时照旧把自己算好的值写回去，
    // 观察值立刻被抹平，确认轮数永远攒不够 —— 「用户接管」形同虚设，用户在混音器里
    // 怎么调都会在 20~100ms 内被压回去（症状：「怎么调都调不回来」）。
    if (!full_release) {
      switch (note_observed_volume(observed, target->applied, target->mismatch,
                                   kAdoptMismatchPasses, kAdoptDelta)) {
        case VolumeConflict::Pending:
          continue;
        case VolumeConflict::Adopt: {
          target->user_owned = true;
          target->base = observed;
          target->applied = -1;
          VolumeMemory& mem = remember(pid, session_id, system_sounds);
          mem.base = observed;
          mem.applied = -1;  // 用户接管 = 这笔账由他自己结清，不再替他写回
          mem.touched_ms = now_ms();
          continue;
        }
        case VolumeConflict::None:
        default:
          break;
      }
    } else {
      target->mismatch = 0;
    }

    if (target->user_owned) continue;
    // 从未下发过 + 本轮无需压制（含恢复轮）：什么都不用做 —— 免得把同一个值写回去刷混音器，
    // 也别给记忆表记上一笔根本不存在的「欠恢复」。
    if (target->applied < 0 && gain >= 0.999f) continue;

    const int next = volume_with_gain(target->base, gain);
    if (!volume_needs_write(target->applied, next)) continue;

    // 每次写入用新的上下文 GUID：混音器里能区分「谁改的」，也避免设备把同值重复写入当成同一事件忽略。
    GUID event_ctx{};
    CoCreateGuid(&event_ctx);
    if (SUCCEEDED(volume->SetMasterVolume(static_cast<float>(next) / 100.0f, &event_ctx))) {
      target->applied = next;
      wrote = true;
      // 记账：写下去的是多少、还欠不欠恢复。恢复轮写回的就是 base 本身 → applied 归 -1。
      VolumeMemory& mem = remember(pid, session_id, system_sounds);
      mem.base = target->base;
      mem.applied = full_release ? -1 : next;
      mem.touched_ms = now_ms();
    }
  }
  prune_targets();
  prune_memory();
  return wrote;
}

void Engine::update_limiter() {
  const int64_t now = now_ms();
  // dt 实测，而不是假设「一拍 = 一个 hop（20ms）」：update_limiter 在事件 / 轮询 / 空转
  // 三种模式下的调用频率差一个数量级（约 100Hz ~ 1000Hz）。写死 dt 会让「压低 8ms」在不同
  // 机器上变成 8ms ~ 80ms，档位也就失去了可比性。钳到 [0.5, 50]ms 兜住调度抖动与首拍。
  float dt_ms = last_limiter_ms_ > 0 ? static_cast<float>(now - last_limiter_ms_) : 0.0f;
  last_limiter_ms_ = now;
  dt_ms = std::clamp(dt_ms, 0.5f, 50.0f);

  // 用户档位：每拍读原子量（改档位因此是热生效的，不会打断正在进行的限幅）。
  // 脏值先规范化，免得一个越界的时间常数把包络系数算成 0（永不响应）或 1（瞬变爆音）。
  const int attack_ms = std::clamp(g_attack_ms.load(), kMinAttackMs, kMaxAttackMs);
  const int recovery_ms = std::clamp(g_recovery_ms.load(), kMinRecoveryMs, kMaxRecoveryMs);
  const float attack_coef = sound_lock_math::envelope_coef(dt_ms, static_cast<float>(attack_ms));
  const float release_coef = sound_lock_math::envelope_coef(dt_ms, recovery_tau_ms(recovery_ms));

  const float limit =
      static_cast<float>(std::clamp(g_limit.load(), kMinLimitPercent, kMaxLimitPercent));
  // 判定用**检测口径**（瞬时快速包络，见 maybe_analyze），不是显示电平：
  // 显示电平带 60ms 攻击平滑，拿它当判定就等于把首次压低推迟 100~200ms。
  // 3.15.3 起再与**时域真峰值**取大：FFT 读的是一个窗（21.3ms）内的能量平均，短瞬态被
  // 摊薄之后够不到门限；时域检波专补这一段，把「发现」从 20~40ms 压到 ~1ms 量级。
  // 融合放在这里（而不是 maybe_analyze）是刻意的：这里跑得比 20ms 的 hop 密得多，
  // 时域侧每 ~1ms 就更新一次，不必再等一个 FFT 节拍。
  const sound_lock_math::PeakSenseParams sense = peak_sense_params(peak_sense());
  const float fused = fused_peak_percent(detect_peak_, td_peak_, sense);
  // 「本拍是谁在压」：时域项赢了才算瞬态触发（关闭档恒为 false）。
  // 界面靠它区分两种「over_mask 为空却在压」：真瞬态越线（如实说「瞬时峰值越线」）
  // 与越线已过、增益还在回升（说「正在恢复音量」）—— 混成一句就自相矛盾。
  transient_trigger_ = sense.enabled && fused > detect_peak_ + 0.01f;

  const float target = target_gain(fused, limit);
  // 新一次越线的**首拍直达**（engaging）：目标值本身就是「让峰值回到门限」所需的那个
  // 增益，首拍再走一阶 attack 等于白送几个毫秒的过冲。
  //
  // 判据刻意只看「本拍还是满增益（= 上一次压制已经结束、增益已回到基准）而本拍已有压制
  // 目标」：**只有从「完全不压」跨到「要压」的那一拍才直达**。抑制「抽气」靠的正是恢复期
  // 的斜率，若把「增益正在回升时的再次越线」也做成直达，等于把 attack 档位整个架空
  // （每一次回升中的瞬态都变成阶跃，听感是硬邦邦的泵动）。连续鼓点这类密集瞬态想要更跟手，
  // 交给「灵敏」档（4ms）或自定义下限（2ms）—— 那是用户显式选择，而不是这里替他决定。
  const bool engaging = gain_ >= 0.999f && target < 1.0f;
  gain_ = apply_gain_envelope(gain_, target, attack_coef, release_coef, engaging);
  // 收尾吸附：指数包络永远差一点点，不吸附的话「恢复」永远差 0.x%，基准音量就写不回去。
  if (gain_ > 0.995f) gain_ = 1.0f;

  // 下发判据：节拍到（due）或需要抢下发（spike / released）。
  // 抢下发仍受「最小间隔」保护：增益每拍都在算（轮询模式下能到 1000Hz），比 kPushMinGapMs
  // 更密的下发只是把同一个值重复写给混音器，却要重新枚举一遍会话（约 1.5ms/轮）。
  const bool due = now >= next_push_ms_;
  const bool spike = gain_ < pushed_gain_ * kForcePushRatio;      // 突然变响：立刻压
  const bool released = pushed_gain_ < 0.999f && gain_ >= 0.999f;  // 压制结束：把基准写回去
  const bool moving = std::abs(gain_ - pushed_gain_) >= kPushMovingDelta;  // 增益正在动（回升中）
  const bool urgent = (spike || released) && (now - last_push_ms_) >= kPushMinGapMs;
  if (due || urgent) {
    attenuating_ = push_pass(gain_);
    pushed_gain_ = gain_;
    last_push_ms_ = now;
    // 自适应节流：写了值就保持快节拍，连续几轮无事可做就退到慢节拍（省下重新枚举会话的开销）。
    idle_passes_ = attenuating_ ? 0 : (idle_passes_ + 1);
    int interval_ms = idle_passes_ >= kPushIdlePassesBeforeBackoff ? kPushIntervalIdleMs
                                                                  : kPushIntervalActiveMs;
    // 增益正在回升（或刚回到基准）：走密节拍，否则每 100~250ms 一次的下发会让回升一听就是台阶。
    if (moving || released) interval_ms = kPushIntervalRecoverMs;
    next_push_ms_ = now + interval_ms;
  }
  // 电平发布不在这里（每拍都有、约 100Hz 太浪费），见 maybe_analyze 末尾的说明。
}

void Engine::maybe_rebind_device() {
  if (--rebind_countdown_ > 0) return;
  rebind_countdown_ = kRebindTicks;

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator.valid()) {
    return;
  }
  IMMDevice* raw = nullptr;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &raw)) || raw == nullptr) {
    return;
  }
  const std::string current = device_id_of(raw);
  raw->Release();
  // 默认播放设备被切走（插耳机 / 蓝牙连接 / HDMI 热插拔）：loopback 挂在旧端点上会一直采到
  // 静音，表现为「声音锁开着但表一直是 0」。下一轮重开会自动挂到新端点。
  if (!current.empty() && !device_id_.empty() && current != device_id_) restore_and_close();
}

// ───────────────────────── 电平发布 ─────────────────────────

void Engine::publish_levels(bool silent, bool limiting, bool attenuating, bool transient) {
  g_level_low.store(level_[0], std::memory_order_relaxed);
  g_level_mid.store(level_[1], std::memory_order_relaxed);
  g_level_high.store(level_[2], std::memory_order_relaxed);
  g_level_silent.store(silent, std::memory_order_relaxed);
  g_level_limiting.store(limiting, std::memory_order_relaxed);
  g_level_transient.store(transient, std::memory_order_relaxed);
  g_level_attenuating.store(attenuating, std::memory_order_relaxed);
  g_level_over_mask.store(over_mask_, std::memory_order_relaxed);
  g_level_atten_db.store(sound_lock_math::attenuation_db(gain_), std::memory_order_relaxed);
  g_seq.fetch_add(1, std::memory_order_release);  // release：上面的写入对读侧可见
}

void Engine::publish_zero() {
  level_[0] = 0.0f;
  level_[1] = 0.0f;
  level_[2] = 0.0f;
  publish_levels(true, false, false, false);
}

// ───────────────────────── 主循环 ─────────────────────────

void Engine::run(std::stop_token stop_token) {
  stop_token_ = std::move(stop_token);
  ScopedCom com;
  if (!com.usable()) {
    set_reason("音频子系统不可用（COM 初始化失败）");
    publish_zero();
    g_running.store(false);
    return;
  }
  wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!wake_event_) {
    const DWORD error = GetLastError();
    set_reason("无法创建音频唤醒事件，请重启程序重试（错误码 " + std::to_string(error) + "）");
    publish_zero();
    g_running.store(false);
    return;
  }
  const std::shared_ptr<void> wake(wake_event_, CloseHandle);
  g_wake_event.store(wake);
  // 包括 jthread 析构和注册前已请求停止的情形。回调先于 wake 析构，不取线程管理锁。
  std::stop_callback on_stop(stop_token_, [this] { SetEvent(wake_event_); });

  while (!stop_token_.stop_requested()) {
    if (!g_enabled.load()) {
      // 关闭态：不采集、不压制。之前压过的一律写回基准值后再释放采集，
      // 免得「关掉声音锁」之后系统里还留着一堆半音量的会话。
      if (!restore_and_close()) {
        clear_reason();
        publish_zero();
      }
      // 只等开关或停止。自动复位事件保留检查开关至进入等待之间到达的信号，不能 ResetEvent。
      WaitForSingleObject(wake_event_, INFINITE);
      continue;
    }

    if (!capture_open_) {
      std::string reason;
      if (!open_capture(reason)) {
        set_reason(reason);
        wait_event(1000);  // 退避：没有设备时不要 200ms 一次地空转重试
        continue;
      }
      clear_reason();
    }

    const DWORD wait = wait_event(event_mode_ ? kEventWaitMs : kPollWaitMs);
    if (wait == WAIT_OBJECT_0) continue;  // 停止 / 开关变化：回到循环头重新判断
    if (wait == WAIT_TIMEOUT) {
      if (event_mode_) {
        // 事件驱动下拿不到事件 = 端点已死（设备拔出 / 被独占 / 驱动挂起）：
        // 连续几次都没事件就重建采集，而不是永远等下去。
        if (++timeouts_ >= kWatchdogTimeouts) {
          timeouts_ = 0;
          restore_and_close();
        }
      } else {
        // 轮询模式：超时醒来就主动取一次。
        if (!drain()) Sleep(1);  // 没数据就让出 CPU（见下方「空转护栏」）
        update_limiter();
        maybe_rebind_device();
      }
      continue;
    }

    // WAIT_OBJECT_0 + 1：有新数据
    timeouts_ = 0;
    // 空转护栏（3.12.3）：某些设备/驱动组合下 buffer 事件会被**持续置位**（引擎在每个
    // 周期都重新点亮它，即使我们刚刚把数据取空），此时 WaitForMultipleObjects 立刻返回，
    // 循环就在没有数据可取的条件下空转 —— 实测这类机器上音频线程会白烧约 12% 单核，
    // 而它跟限幅是否生效完全无关（只要在放声音就有）。让出一毫秒把空转节流到 ≤1000 次/秒，
    // 分析节拍是 20ms 一个 hop，这点延迟看不出来。
    if (!drain()) Sleep(1);
    update_limiter();
    maybe_rebind_device();
  }

  restore_and_close();
  g_wake_event.store(nullptr);
  g_running.store(false);
}

}  // namespace

// ───────────────────────── 对外接口 ─────────────────────────

void start() {
  std::lock_guard<std::mutex> lock(g_thread_mutex);
  if (g_running.load()) return;
  g_running.store(true);
  try {
    g_thread = std::jthread([](std::stop_token stop_token) {
      Engine engine;
      engine.run(stop_token);
    });
  } catch (...) {
    // 线程创建失败（资源耗尽）：降级为「不可用」，绝不让异常冒到 UI 线程把程序带走。
    g_running.store(false);
    set_reason("音频工作线程启动失败");
  }
}

void stop() {
  std::lock_guard<std::mutex> lock(g_thread_mutex);
  if (!g_running.load() && !g_thread.joinable()) return;
  if (g_thread.joinable()) g_thread.request_stop();
  if (g_thread.joinable()) g_thread.join();
  g_running.store(false);
}

bool running() { return g_running.load(); }

bool take_levels(Levels& out) {
  // seqlock：读 seq → 读数据 → 再读 seq，两次一致才算读到一个完整快照。
  // 音频线程因此完全不用等 UI（写侧只做 store，读侧最坏多试几次）。
  for (int attempt = 0; attempt < 4; ++attempt) {
    const uint32_t before = g_seq.load(std::memory_order_acquire);
    if (before == 0) return false;  // 还没有任何一帧数据

    Levels snapshot;
    snapshot.low = g_level_low.load(std::memory_order_relaxed);
    snapshot.mid = g_level_mid.load(std::memory_order_relaxed);
    snapshot.high = g_level_high.load(std::memory_order_relaxed);
    snapshot.silent = g_level_silent.load(std::memory_order_relaxed);
    snapshot.limiting = g_level_limiting.load(std::memory_order_relaxed);
    snapshot.transient = g_level_transient.load(std::memory_order_relaxed);
    snapshot.attenuating = g_level_attenuating.load(std::memory_order_relaxed);
    snapshot.over_mask = g_level_over_mask.load(std::memory_order_relaxed);
    snapshot.attenuation_db = g_level_atten_db.load(std::memory_order_relaxed);
    snapshot.seq = before;

    if (g_seq.load(std::memory_order_acquire) == before) {
      out = snapshot;
      return true;
    }
    // 第 4 次仍不巧被打断：一帧电平的轻微撕裂无伤大雅，直接采信，别让界面白等一帧。
    if (attempt == 3) {
      out = snapshot;
      return true;
    }
  }
  return false;
}

void set_enabled(bool on) {
  if (g_enabled.exchange(on) == on) return;
  // 事件发布在工作线程首次读开关之前。尚未发布时，首次读取就会看到新状态。
  if (const auto event = g_wake_event.load()) SetEvent(event.get());
}

bool enabled() { return g_enabled.load(); }

void set_limit_percent(int percent) {
  g_limit.store(sound_lock_math::normalize_limit_percent(percent));
}

int limit_percent() { return g_limit.load(); }

void set_response_params(sound_lock_math::ResponsePreset preset, int custom_attack_ms,
                         int custom_recovery_ms) {
  // 档位 → 生效参数（非自定义档忽略传入的两个自定义值）由纯逻辑层决定：界面、配置读入与
  // 音频线程三方看到的是同一份表，不会出现「界面显示 4ms、实际按 8ms 压」。
  const sound_lock_math::ResponseParams params =
      sound_lock_math::resolve_params(preset, custom_attack_ms, custom_recovery_ms);
  // 写入顺序无关紧要（音频线程每拍读一次并各自 clamp），但档位放最前：读侧若只读到一半，
  // 最坏情况是「新档位 + 旧数值」一拍，而数值本身合法，不会产生荒谬的包络系数。
  g_preset.store(static_cast<int>(preset));
  g_attack_ms.store(params.attack_ms);
  g_recovery_ms.store(params.recovery_ms);
  // 刻意不 SetEvent 唤醒音频线程：它在每一拍循环里都会读这三个原子量（事件 / 轮询两条路径
  // 都会调 update_limiter），因此改档位最迟一个等待超时（≤200ms）就生效。为了省这一次
  // 往返去唤醒，反而会在静音期制造一次没有音频要处理的空转。
}

sound_lock_math::ResponsePreset response_preset() {
  // preset_at 对越界值退默认档：原子量理论上只由 set_response_params 写，
  // 但界面不该因为一个脏值而显示出不存在的档位。
  return sound_lock_math::preset_at(g_preset.load());
}

int attack_ms() { return g_attack_ms.load(); }

int recovery_ms() { return g_recovery_ms.load(); }

void set_peak_sense(sound_lock_math::PeakSense sense) {
  // 只写原子量：音频线程每拍读它（融合与包络都在 update_limiter 里），因此改档是热生效的，
  // 不会重开采集、也不会打断正在进行的限幅。档位表（dB 裕量、是否参与）由纯逻辑层解释，
  // 这里只存枚举 —— 两处各存一份数值必然漂移。
  g_peak_sense.store(static_cast<int>(sense));
  // 与 set_response_params 同样的取舍：刻意不 SetEvent 唤醒音频线程。它最迟一个等待超时
  // （≤200ms）就会读到新档位，为省这一次往返去唤醒反而会在静音期制造一次空转。
  // 时域峰值本身每采样都在更新，所以**拿到新档位的那一刻就已经有可用的读数**，
  // 不存在「刚开启要等几毫秒才有效」的窗口。
}

sound_lock_math::PeakSense peak_sense() {
  // peak_sense_at 对越界值退默认档（Off）：原子量理论上只由 set_peak_sense 写，
  // 但界面不该因为一个脏值就显示出不存在的档位，更不该退化成最激进的档。
  return sound_lock_math::peak_sense_at(g_peak_sense.load());
}

bool available() {
  // 开关没开就谈不上「不可用」：界面不该在关闭状态下先报一句读取失败。
  if (!g_enabled.load()) return true;
  return g_available.load();
}

std::string unavailable_reason() {
  std::lock_guard<std::mutex> lock(g_reason_mutex);
  return g_reason;
}

}  // namespace sound_lock
