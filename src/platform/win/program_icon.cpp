// A program's icon from the shell: the same picture Explorer shows.
#include "../../engine/program_icon.h"

#include <algorithm>

#include <windows.h>
#include <shobjidl.h>

namespace bx {

bool program_icon(const std::string& path_utf8, int box, std::vector<uint8_t>& bgra, int& width, int& height) {
  const int wide_len = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, nullptr, 0);
  if (wide_len <= 1) return false;
  std::wstring path(static_cast<size_t>(wide_len), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, path.data(), wide_len);
  path.resize(static_cast<size_t>(wide_len - 1));
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  bool ok = false;
  IShellItemImageFactory* factory = nullptr;
  if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(factory->GetImage(SIZE{box, box}, SIIGBF_ICONONLY, &bitmap)) && bitmap) {
      BITMAP info{};
      if (GetObject(bitmap, sizeof(info), &info) && info.bmWidth > 0 && info.bmHeight > 0) {
        BITMAPINFO header{};
        header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        header.bmiHeader.biWidth = info.bmWidth;
        header.bmiHeader.biHeight = -info.bmHeight;  // top-down
        header.bmiHeader.biPlanes = 1;
        header.bmiHeader.biBitCount = 32;
        header.bmiHeader.biCompression = BI_RGB;
        bgra.assign(static_cast<size_t>(info.bmWidth) * static_cast<size_t>(info.bmHeight) * 4, 0);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bitmap, 0, static_cast<UINT>(info.bmHeight), bgra.data(), &header, DIB_RGB_COLORS) != 0;
        ReleaseDC(nullptr, dc);
        width = info.bmWidth;
        height = info.bmHeight;
        // The shell hands back premultiplied alpha; the interface blends straight alpha.
        if (ok) {
          for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            const unsigned a = bgra[i + 3];
            if (a > 0 && a < 255)
              for (int c = 0; c < 3; ++c) bgra[i + c] = static_cast<uint8_t>(std::min(255u, (bgra[i + c] * 255u + a / 2) / a));
          }
        }
      }
      DeleteObject(bitmap);
    }
    factory->Release();
  }
  if (SUCCEEDED(com)) CoUninitialize();
  return ok;
}

}  // namespace bx
