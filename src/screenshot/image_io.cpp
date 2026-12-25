// 截图输出实现。头文件写清了 WHY，这里记踩坑。
#include "screenshot/image_io.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windows.h>

#include <gdiplus.h>

#include <algorithm>
#include <cstring>
#include <limits>

#include "screenshot/annot.h"
#include "screenshot/dib_math.h"

static_assert(sizeof(BITMAPINFOHEADER) == screenshot::dib::kHeaderBytes,
              "dib_math.h 的头部长度必须与 Windows BITMAPINFOHEADER 一致");

namespace screenshot::image_io {
namespace {

const wchar_t* mime_of(Format format) {
  switch (format) {
    case Format::Jpg:
      return L"image/jpeg";
    case Format::Bmp:
      return L"image/bmp";
    case Format::Png:
    default:
      return L"image/png";
  }
}

bool encoder_clsid(const wchar_t* mime, CLSID& out) {
  UINT num = 0;
  UINT size = 0;
  if (Gdiplus::GetImageEncodersSize(&num, &size) != Gdiplus::Ok || size == 0) return false;
  std::vector<uint8_t> buf(size);
  auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
  if (Gdiplus::GetImageEncoders(num, size, codecs) != Gdiplus::Ok) return false;
  for (UINT i = 0; i < num; ++i) {
    if (codecs[i].MimeType != nullptr && ::wcscmp(codecs[i].MimeType, mime) == 0) {
      out = codecs[i].Clsid;
      return true;
    }
  }
  return false;
}

int clamp_quality(int q) { return std::clamp(q, 1, 100); }

}  // namespace

bool save_bgra(const std::wstring& path, const void* bgra, int w, int h, int pitch, Format format,
               int jpeg_quality, std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  CLSID clsid{};
  if (!encoder_clsid(mime_of(format), clsid)) {
    error = "系统缺少该格式的 GDI+ 编码器";
    return false;
  }

  Gdiplus::Bitmap bmp(w, h, pitch, PixelFormat32bppRGB, const_cast<BYTE*>(
                                                            static_cast<const BYTE*>(bgra)));
  if (bmp.GetLastStatus() != Gdiplus::Ok) {
    error = "包装位图失败（内存不足？）";
    return false;
  }

  Gdiplus::Status status = Gdiplus::Ok;
  if (format == Format::Jpg) {
    ULONG quality = static_cast<ULONG>(clamp_quality(jpeg_quality));
    // GDI+ 的 EncoderParameters 是「Count + 内联数组 Parameter[1]」的老式结构，
    // 没有带数量的构造函数（写成 params(1) 会编译失败，且没有 Param 成员）。
    Gdiplus::EncoderParameters params{};
    params.Count = 1;
    params.Parameter[0].Guid = Gdiplus::EncoderQuality;
    params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    params.Parameter[0].Value = &quality;
    status = bmp.Save(path.c_str(), &clsid, &params);
  } else {
    status = bmp.Save(path.c_str(), &clsid, nullptr);
  }
  if (status != Gdiplus::Ok) {
    error = "写入文件失败（目录不可写 / 磁盘已满 / 文件被占用）";
    return false;
  }
  return true;
}

bool save_region(const screenshot::Snapshot& snap, const std::vector<gui::annot_math::Shape>& shapes,
                 const RECT& region, const std::wstring& path, Format format, int jpeg_quality,
                 std::string& error) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> buf = region_to_bgra(snap, shapes, region, w, h);
  if (buf.empty()) {
    error = "选区为空，无法保存";
    return false;
  }
  return save_bgra(path, buf.data(), w, h, w * 4, format, jpeg_quality, error);
}

std::vector<uint8_t> region_to_bgra(const screenshot::Snapshot& snap,
                                    const std::vector<gui::annot_math::Shape>& shapes,
                                    const RECT& region, int& out_w, int& out_h) {
  out_w = static_cast<int>(region.right - region.left);
  out_h = static_cast<int>(region.bottom - region.top);
  if (out_w <= 0 || out_h <= 0) return {};
  std::vector<uint8_t> buf(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4u);

  RenderContext rc;
  rc.desktop = snap.bits;
  rc.desktop_pitch = snap.pitch;
  rc.vx = snap.vx;
  rc.vy = snap.vy;
  rc.vw = snap.vw;
  rc.vh = snap.vh;
  if (!render_region(rc, shapes, region, buf.data(), out_w * 4)) return {};
  return buf;
}

namespace {

// 剪贴板全局块 RAII：SetClipboardData 成功后所有权归系统，失败时析构负责 GlobalFree。
struct GlobalBlock {
  HGLOBAL handle = nullptr;
  GlobalBlock() = default;
  explicit GlobalBlock(HGLOBAL h) : handle(h) {}
  ~GlobalBlock() {
    if (handle != nullptr) ::GlobalFree(handle);
  }
  GlobalBlock(const GlobalBlock&) = delete;
  GlobalBlock& operator=(const GlobalBlock&) = delete;

  bool put(UINT format) {
    if (handle == nullptr) return false;
    if (::SetClipboardData(format, handle) == nullptr) return false;
    handle = nullptr;  // 成功后所有权归剪贴板，不能再 GlobalFree
    return true;
  }
};

void release_stream_global(IStream* stream) {
  if (stream == nullptr) return;
  HGLOBAL glob = nullptr;
  const HRESULT hr = ::GetHGlobalFromStream(stream, &glob);
  stream->Release();
  if (SUCCEEDED(hr) && glob != nullptr) ::GlobalFree(glob);
}

// 编码一份 PNG 到 HGLOBAL（剪贴板用的高保真格式）。流用 fDeleteOnRelease=FALSE，
// 保存完把流内部的 HGLOBAL 直接交给剪贴板：不再拷进 vector 再拷进剪贴板块，
// 4K 复制少一次整块 PNG 复制，峰值也少一份 PNG 字节。
HGLOBAL encode_png_global(const void* bgra, int w, int h, int pitch) {
  CLSID clsid{};
  if (!encoder_clsid(L"image/png", clsid)) return nullptr;
  Gdiplus::Bitmap bmp(w, h, pitch, PixelFormat32bppRGB,
                      const_cast<BYTE*>(static_cast<const BYTE*>(bgra)));
  if (bmp.GetLastStatus() != Gdiplus::Ok) return nullptr;

  IStream* stream = nullptr;
  if (FAILED(::CreateStreamOnHGlobal(nullptr, FALSE, &stream)) || stream == nullptr) return nullptr;
  if (bmp.Save(stream, &clsid, nullptr) != Gdiplus::Ok) {
    release_stream_global(stream);
    return nullptr;
  }
  HGLOBAL glob = nullptr;
  if (FAILED(::GetHGlobalFromStream(stream, &glob)) || glob == nullptr) {
    release_stream_global(stream);
    return nullptr;
  }
  stream->Release();  // fDeleteOnRelease=FALSE：HGLOBAL 不随流释放，所有权转给调用方
  return glob;
}

// CF_DIB 的位必须是**自底向上**（biHeight 为正）。我们的画布是自顶向下，
// 这里直接把头和逐行倒序的像素写进 GlobalAlloc 块 —— 不先建 vector 再拷一次。
HGLOBAL make_dib_global(const void* bgra, int w, int h, int pitch) {
  if (!screenshot::dib::dimensions_valid(w, h)) return nullptr;
  const std::size_t pixels = screenshot::dib::pixel_bytes(w, h);
  if (pixels > std::numeric_limits<DWORD>::max()) return nullptr;
  HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, screenshot::dib::total_bytes(w, h));
  if (mem == nullptr) return nullptr;
  void* raw = ::GlobalLock(mem);
  if (raw == nullptr) {
    ::GlobalFree(mem);
    return nullptr;
  }
  BITMAPINFOHEADER hdr{};
  hdr.biSize = sizeof(BITMAPINFOHEADER);
  hdr.biWidth = w;
  hdr.biHeight = h;
  hdr.biPlanes = 1;
  hdr.biBitCount = 32;
  hdr.biCompression = BI_RGB;
  hdr.biSizeImage = static_cast<DWORD>(pixels);
  std::memcpy(raw, &hdr, sizeof(hdr));
  screenshot::dib::copy_bgra_bottom_up(
      static_cast<uint8_t*>(raw) + sizeof(BITMAPINFOHEADER),
      static_cast<const uint8_t*>(bgra), w, h, pitch);
  ::GlobalUnlock(mem);
  return mem;
}

}  // namespace

bool copy_bgra(HWND owner, const void* bgra, int w, int h, int pitch, std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  // 先编码再开剪贴板：PNG 编码 4K 图要几十到一百多毫秒，占着剪贴板会让别的程序
  // 的复制操作在这期间失败（OpenClipboard 有超时）。
  GlobalBlock png(encode_png_global(bgra, w, h, pitch));
  GlobalBlock dib(make_dib_global(bgra, w, h, pitch));
  if (png.handle == nullptr && dib.handle == nullptr) {
    error = "生成剪贴板位图失败（内存不足？）";
    return false;
  }

  if (!::OpenClipboard(owner)) {
    error = "打开剪贴板失败（被其它程序占用）";
    return false;
  }
  ::EmptyClipboard();
  const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
  const bool dib_ok = dib.put(CF_DIB);
  const bool png_ok = png_format != 0 && png.put(png_format);
  ::CloseClipboard();

  if (!dib_ok && !png_ok) {
    error = "写入剪贴板失败";
    return false;
  }
  return true;
}

bool copy_region(HWND owner, const screenshot::Snapshot& snap,
                 const std::vector<gui::annot_math::Shape>& shapes, const RECT& region,
                 std::string& error) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> buf = region_to_bgra(snap, shapes, region, w, h);
  if (buf.empty()) {
    error = "选区为空，无法复制";
    return false;
  }
  return copy_bgra(owner, buf.data(), w, h, w * 4, error);
}

std::wstring ask_save_path(HWND owner, const std::wstring& suggested, Format format) {
  IFileSaveDialog* dialog = nullptr;
  if (FAILED(::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog))) ||
      dialog == nullptr) {
    return std::wstring();
  }

  COMDLG_FILTERSPEC specs[3] = {{L"PNG 图片", L"*.png"}, {L"JPG 图片", L"*.jpg"},
                                {L"BMP 图片", L"*.bmp"}};
  const int index = static_cast<int>(format);
  // 只挂当前格式一个过滤器：多格式过滤器会诱导用户改扩展名，而实际上编码器是按
  // 我们传入的格式定的 —— 出现「.jpg 里装着 PNG 数据」这种文件。
  dialog->SetFileTypes(1, &specs[index < 0 || index > 2 ? 0 : index]);
  dialog->SetDefaultExtension(gui::screenshot_naming::extension_of(format).c_str());
  dialog->SetFileName(suggested.c_str());
  dialog->SetOptions(FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_OVERWRITEPROMPT);

  std::wstring result;
  if (SUCCEEDED(dialog->Show(owner))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
        result = path;
        ::CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
}

std::wstring ask_folder(HWND owner, const std::wstring& current) {
  IFileOpenDialog* dialog = nullptr;
  if (FAILED(::CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog))) ||
      dialog == nullptr) {
    return std::wstring();
  }
  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  dialog->SetTitle(L"选择截图的默认保存目录");

  // 起点：当前目录（存在才设，否则让对话框用自己的默认位置）。
  if (!current.empty() &&
      ::GetFileAttributesW(current.c_str()) != INVALID_FILE_ATTRIBUTES) {
    IShellItem* start = nullptr;
    if (SUCCEEDED(::SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(&start))) &&
        start != nullptr) {
      dialog->SetFolder(start);
      start->Release();
    }
  }

  std::wstring result;
  if (SUCCEEDED(dialog->Show(owner))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
        result = path;
        ::CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
}

std::wstring pictures_dir() {
  PWSTR path = nullptr;
  if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path)) && path != nullptr) {
    std::wstring out(path);
    ::CoTaskMemFree(path);
    return out;
  }
  return std::wstring();
}

std::wstring default_path(const std::wstring& dir, int template_index, Format format) {
  SYSTEMTIME st{};
  ::GetLocalTime(&st);
  gui::screenshot_naming::DateTime t;
  t.year = st.wYear;
  t.month = st.wMonth;
  t.day = st.wDay;
  t.hour = st.wHour;
  t.minute = st.wMinute;
  t.second = st.wSecond;
  return gui::screenshot_naming::build_file_name(dir, template_index, t, format);
}

std::wstring unique_path(const std::wstring& path) {
  if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return path;
  std::wstring base = path;
  std::wstring ext;
  const std::size_t dot = path.find_last_of(L'.');
  const std::size_t sep = path.find_last_of(L"\\/");
  if (dot != std::wstring::npos && (sep == std::wstring::npos || dot > sep)) {
    base = path.substr(0, dot);
    ext = path.substr(dot);
  }
  for (int i = 1; i < 1000; ++i) {
    const std::wstring candidate = base + L"_" + std::to_wstring(i) + ext;
    if (::GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
  }
  return path;
}

std::wstring resolve_target(const std::wstring& dir, int template_index, Format format) {
  std::wstring base = dir;
  if (base.empty()) {
    base = pictures_dir();
  }
  return unique_path(default_path(base, template_index, format));
}

}  // namespace screenshot::image_io
