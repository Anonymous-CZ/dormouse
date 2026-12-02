// 可复用的 COM / WMI RAII 小件（header-only inline）。
//
// 为什么单独抽这个头：display.cpp / volume.cpp / sound_lock.cpp / program_picker.cpp 各自
// 抄了一份 ScopedCom + ComPtr（那是历史包袱），本模块不再抄第五份。同时也**刻意不去改动
// 那几个文件** —— 本期只做加法，避免把回归面铺到亮度 / 音量这两条已经稳定的链路上。
//
// 两个必须遵守的点（都是本项目实测踩过的）：
//   1) CoInitializeEx 必须与 IWbemServices 代理**同生命周期**。函数内局部 CoInitialize、
//      返回前 CoUninitialize、调用方随后继续用 IWbemServices，等价于在已关闭的 COM 公寓上
//      调用代理对象，属于「有时能用、有时莫名失败」的经典坑（display.cpp 3.7.6 修过一次）。
//   2) 成员声明顺序保证析构时**先释放代理、再反初始化 COM**（见 Session 的成员顺序）。
//
// 本文件的函数全部可能阻塞（WMI 走 COM 代理），只允许在工作线程调用。
#pragma once

#include <windows.h>

#include <oleauto.h>
#include <wbemidl.h>

#include <string>

namespace wmi_lite {

// COM 公寓初始化 RAII。
class ScopedCom {
 public:
  ScopedCom() : hr_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
  ~ScopedCom() {
    // 只有本对象真正完成了初始化才反初始化：RPC_E_CHANGED_MODE 表示当前线程
    // 已由别人以别的公寓模型初始化过，此时不能替它反初始化。
    if (hr_ == S_OK) CoUninitialize();
  }
  ScopedCom(const ScopedCom&) = delete;
  ScopedCom& operator=(const ScopedCom&) = delete;

  bool usable() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

 private:
  HRESULT hr_;
};

// 极简 COM 智能指针（只支持「取地址时先释放」这一种用法，够本模块使）。
template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  T** operator&() {
    reset();
    return &ptr_;
  }
  T* operator->() const { return ptr_; }
  T* get() const { return ptr_; }
  void reset() {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

// 一次 WMI 会话（连接 root\wmi）。
class Session {
 public:
  Session() {
    if (!com_.usable()) return;
    ComPtr<IWbemLocator> locator;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWbemLocator, reinterpret_cast<void**>(&locator));
    if (FAILED(hr) || !locator.get()) return;

    BSTR path = SysAllocString(L"root\\wmi");
    hr = locator->ConnectServer(path, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services_);
    SysFreeString(path);
    if (FAILED(hr) || !services_.get()) {
      services_.reset();
      return;
    }
    hr = CoSetProxyBlanket(services_.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (FAILED(hr)) services_.reset();
  }
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  bool usable() const { return services_.get() != nullptr; }
  IWbemServices* services() const { return services_.get(); }

 private:
  // 声明顺序即析构顺序：com_ 先声明 → 后析构 → 「先释放代理、再反初始化 COM」。
  ScopedCom com_;
  ComPtr<IWbemServices> services_;
};

// 枚举一个类的所有实例，对每个实例调用一次 fn(obj)。
// 类不存在 / 枚举失败时安静返回：本模块的查询全部是「有则更好」的补充信息，
// 缺任何一类都不该影响其余指标。
//
// timeout_ms 用**有限值**：WMI 走 COM 代理，机器上 WMI 服务异常时可能长时间不返回，
// 而调用它的是每秒都在跑的采样线程，不能被拖住。
template <typename Fn>
void for_each_instance(IWbemServices* services, const wchar_t* class_name, long timeout_ms, Fn&& fn) {
  if (services == nullptr) return;
  ComPtr<IEnumWbemClassObject> enumerator;
  BSTR cls = SysAllocString(class_name);
  const HRESULT hr = services->CreateInstanceEnum(cls, WBEM_FLAG_FORWARD_ONLY, nullptr, &enumerator);
  SysFreeString(cls);
  if (FAILED(hr) || !enumerator.get()) return;

  IWbemClassObject* obj = nullptr;
  ULONG returned = 0;
  while (enumerator->Next(timeout_ms, 1, &obj, &returned) == S_OK && returned) {
    fn(obj);
    obj->Release();  // Next() 交出的是 AddRef 过的裸指针，归还后才能安全进入下一轮
  }
}

// 取整数字段。同一语义在不同驱动上会报成不同的 vt，这里一并接受；
// 取不到或类型不认识一律返回 -1，由调用方决定「显示未知」还是「跳过」。
inline long long int_field(IWbemClassObject* obj, const wchar_t* field) {
  if (obj == nullptr) return -1;
  VARIANT v;
  VariantInit(&v);
  long long out = -1;
  if (SUCCEEDED(obj->Get(field, 0, &v, nullptr, nullptr))) {
    switch (v.vt) {
      case VT_I1:
        out = v.cVal;
        break;
      case VT_UI1:
        out = v.bVal;
        break;
      case VT_I2:
        out = v.iVal;
        break;
      case VT_UI2:
        out = v.uiVal;
        break;
      case VT_I4:
        out = v.lVal;
        break;
      case VT_UI4:
        out = v.ulVal;
        break;
      case VT_INT:
        out = v.intVal;
        break;
      case VT_UINT:
        out = v.uintVal;
        break;
      case VT_I8:
        out = v.llVal;
        break;
      case VT_UI8:
        out = static_cast<long long>(v.ullVal);
        break;
      case VT_R4:
        out = static_cast<long long>(v.fltVal);
        break;
      case VT_R8:
        out = static_cast<long long>(v.dblVal);
        break;
      case VT_BSTR:
        if (v.bstrVal) {
          try {
            out = std::stoll(std::wstring(v.bstrVal));
          } catch (...) {
            out = -1;  // 非数字字符串：当作取不到，不抛给采样线程
          }
        }
        break;
      default:
        break;
    }
  }
  VariantClear(&v);
  return out;
}

}  // namespace wmi_lite
