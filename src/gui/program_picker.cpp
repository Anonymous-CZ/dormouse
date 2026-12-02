// 软件选择器实现：新版文件对话框 + 旧式回退 + exe 版本资源读取。
#include "gui/program_picker.h"

#include <cwchar>
#include <vector>

#include <commdlg.h>
#include <shobjidl.h>
#include <winver.h>

#include "gui/program_picker_rules.h"

namespace gui {
namespace program_picker {

namespace {

// ───────────────────────── COM 指针（局部实现） ─────────────────────────
// 与 volume.cpp / display.cpp 同款：不引 _com_ptr_t，不设全局单例 ——
// 一次模态选择用完即释放，所有提前返回路径（取消、Show 失败）都靠析构兜底。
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

  void reset() {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

// ───────────────────────── UTF-8 ↔ UTF-16 ─────────────────────────
// 只在本单元内部用：字段一律 UTF-8（与 UiState / program_store 一致），
// 路径与版本资源一律 UTF-16。禁止 A 系列 API（按 ANSI 代码页解释 UTF-8 字节，
// 中文路径会双向乱码）。

std::string to_utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

// ───────────────────────── 对话框 ─────────────────────────

// 一次选择的结果。刻意区分「用户取消」与「新版对话框不可用」：
// 前者绝不能触发回退（否则用户每点一次取消都会被再弹一个旧框）。
struct PickResult {
  bool ok = false;           // 是否拿到路径
  bool unavailable = false;  // 新版对话框不可用 → 调用方应回退旧式
  std::wstring path;
};

// 新版（Vista+）资源管理器风格选择框。返回 unavailable 表示应回退旧式实现。
PickResult pick_with_modern_dialog(HWND owner) {
  PickResult result;
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              __uuidof(IFileOpenDialog),
                              reinterpret_cast<void**>(&dialog))) ||
      !dialog.get()) {
    result.unavailable = true;
    return result;
  }

  // 默认只列 exe，但保留「所有文件」一档：有些软件的启动器没有 .exe 后缀习惯，
  // 最终合法性由 program_store::validate_profile 兜底，这里不做硬限制。
  const COMDLG_FILTERSPEC filters[] = {
      {L"可执行文件 (*.exe)", L"*.exe"},
      {L"所有文件 (*.*)", L"*.*"},
  };
  if (SUCCEEDED(dialog->SetFileTypes(ARRAYSIZE(filters), filters))) {
    dialog->SetFileTypeIndex(1);
  }
  if (SUCCEEDED(dialog->SetTitle(L"选择要管理的软件"))) {
    dialog->SetDefaultExtension(L"exe");
  }
  DWORD options = 0;
  if (SUCCEEDED(dialog->GetOptions(&options))) {
    // FOS_FORCEFILESYSTEM 是硬要求：否则用户可能选中「此电脑」等虚拟项，
    // SIGDN_FILESYSPATH 取不到真实路径。
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
  }

  const HRESULT shown = dialog->Show(owner);
  if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return result;  // 用户取消：ok=false
  if (FAILED(shown)) {
    result.unavailable = true;
    return result;
  }

  ComPtr<IShellItem> item;
  if (FAILED(dialog->GetResult(&item)) || !item.get()) {
    result.unavailable = true;
    return result;
  }
  PWSTR raw = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) {
    result.unavailable = true;
    return result;
  }
  // SIGDN_FILESYSPATH 的返回值由 COM 任务分配器分配，必须 CoTaskMemFree。
  // 先 assign 再释放：raw 可能超 MAX_PATH，用 std::wstring 自然承载。
  result.path.assign(raw);
  CoTaskMemFree(raw);
  result.ok = true;
  return result;
}

// 旧式对话框（仅回退）。缓冲区按 32K 字符开：长路径下若仍用 MAX_PATH 会被截断。
std::optional<std::wstring> pick_with_legacy_dialog(HWND owner) {
  std::vector<wchar_t> buffer(32768, L'\0');
  OPENFILENAMEW dialog = {};
  dialog.lStructSize = sizeof(dialog);
  dialog.hwndOwner = owner;
  dialog.lpstrFilter = L"可执行文件 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
  dialog.lpstrFile = buffer.data();
  dialog.nMaxFile = static_cast<DWORD>(buffer.size());
  dialog.lpstrTitle = L"选择要管理的软件";
  dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
  if (!GetOpenFileNameW(&dialog)) return std::nullopt;  // 取消或失败，两者等价
  return std::wstring(buffer.data());
}

// ───────────────────────── exe 版本资源 ─────────────────────────

// 取 \StringFileInfo\<lang><cp>\<name>；未写版本资源时返回空串。
constexpr const wchar_t* kStringFileInfoPrefix = L"\\StringFileInfo\\";

std::string query_version_string(void* block, const wchar_t* lang_cp, const wchar_t* name) {
  const std::wstring key =
      std::wstring(kStringFileInfoPrefix) + lang_cp + L"\\" + name;
  wchar_t* value = nullptr;
  UINT length = 0;
  if (!VerQueryValueW(block, key.c_str(), reinterpret_cast<void**>(&value), &length) || !value ||
      length == 0) {
    return {};
  }
  // VerQueryValue 返回的长度含结尾 NUL，直接构造会把 '\0' 一起转成字节写进字段。
  return to_utf8(std::wstring(value, static_cast<std::size_t>(length) - 1));
}

// 读 exe 的「文件说明」与「产品名称」。任一环节失败都只是留空，由回退链接手。
void read_version_strings(const std::wstring& exe_path, std::string& description,
                          std::string& product_name) {
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(exe_path.c_str(), &handle);
  if (size == 0) return;
  std::vector<unsigned char> block(size);
  if (!GetFileVersionInfoW(exe_path.c_str(), handle, size, block.data())) return;

  struct Translation {
    WORD language;
    WORD codepage;
  };
  Translation* translations = nullptr;
  UINT translations_bytes = 0;
  if (!VerQueryValueW(block.data(), L"\\VarFileInfo\\Translation",
                      reinterpret_cast<void**>(&translations), &translations_bytes) ||
      !translations || translations_bytes < sizeof(Translation)) {
    return;
  }
  // 只认第一条语言/代码页：多语言资源的软件极少，且第一条就是安装时的默认语言。
  wchar_t lang_cp[16] = {};
  std::swprintf(lang_cp, ARRAYSIZE(lang_cp), L"%04x%04x", translations[0].language,
                translations[0].codepage);
  description = query_version_string(block.data(), lang_cp, L"FileDescription");
  product_name = query_version_string(block.data(), lang_cp, L"ProductName");
}

}  // namespace

std::optional<std::wstring> pick_executable(HWND owner) {
  const PickResult modern = pick_with_modern_dialog(owner);
  if (modern.ok) return modern.path;
  if (!modern.unavailable) return std::nullopt;  // 用户主动取消
  return pick_with_legacy_dialog(owner);
}

ExeFields describe_executable(const std::wstring& exe_path) {
  ExeFields fields;
  const std::string path_utf8 = to_utf8(exe_path);
  const std::string filename = program_picker_rules::file_name(path_utf8);

  std::string description;
  std::string product_name;
  read_version_strings(exe_path, description, product_name);

  fields.name = program_picker_rules::derive_name(description, product_name, filename);
  fields.process_name = program_picker_rules::derive_process_name(filename);
  fields.working_directory = program_picker_rules::derive_working_directory(path_utf8);
  return fields;
}

}  // namespace program_picker
}  // namespace gui
