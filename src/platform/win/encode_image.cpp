#include "../../engine/screenshot.h"

#include <windows.h>
#include <wincodec.h>

#include "../../shared/files.h"
#include "../../shared/fs.h"

namespace bx {
namespace {

template <typename T>
void safe_release(T*& object) {
  if (object) {
    object->Release();
    object = nullptr;
  }
}

}  // namespace

bool encode_image(const uint8_t* bgra, int width, int height, const std::string& path, bool jpeg,
                      std::string& error) {
  if (!bgra || width <= 0 || height <= 0) {
    error = "no image data";
    return false;
  }
  // WIC is COM, and the threads that reach this are not all COM-aware: the pipe worker and the CLI
  // never initialised an apartment. S_FALSE means "already initialised by this thread" and still needs
  // a matching CoUninitialize; RPC_E_CHANGED_MODE means another apartment is in place, which WIC
  // accepts as it is.
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool uninitialize = SUCCEEDED(com);
  struct ComGuard {
    bool active;
    ~ComGuard() {
      if (active) CoUninitialize();
    }
  } guard{uninitialize};

  IWICImagingFactory* factory = nullptr;
  HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(result) || !factory) {
    error = "Windows imaging component unavailable";
    return false;
  }
  IWICStream* stream = nullptr;
  IWICBitmapEncoder* encoder = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  IPropertyBag2* properties = nullptr;
  bool ok = false;
  do {
    const std::wstring wide = wide_path(path);
    if (FAILED(factory->CreateStream(&stream))) { error = "could not create the output stream"; break; }
    if (FAILED(stream->InitializeFromFilename(wide.c_str(), GENERIC_WRITE))) { error = "could not open the output file"; break; }
    const GUID format = jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng;
    if (FAILED(factory->CreateEncoder(format, nullptr, &encoder))) { error = "no encoder for that format"; break; }
    if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) { error = "could not initialise the encoder"; break; }
    if (FAILED(encoder->CreateNewFrame(&frame, &properties))) { error = "could not create a frame"; break; }
    if (FAILED(frame->Initialize(properties))) { error = "could not initialise the frame"; break; }
    if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) { error = "could not set the frame size"; break; }
    WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pixel_format))) { error = "could not set the pixel format"; break; }
    const UINT stride = static_cast<UINT>(width) * 4;
    const UINT bytes = stride * static_cast<UINT>(height);
    if (IsEqualGUID(pixel_format, GUID_WICPixelFormat32bppBGRA)) {
      if (FAILED(frame->WritePixels(static_cast<UINT>(height), stride, bytes, const_cast<BYTE*>(bgra)))) {
        error = "could not write the image data";
        break;
      }
    } else {
      // The encoder chose its own layout (the JPEG encoder often wants 24bppBGR). Handing it BGRA
      // bytes anyway is how a screenshot comes out as stripes; convert instead.
      IWICBitmap* bitmap = nullptr;
      IWICFormatConverter* converter = nullptr;
      if (FAILED(factory->CreateBitmapFromMemory(static_cast<UINT>(width), static_cast<UINT>(height),
                                                 GUID_WICPixelFormat32bppBGRA, stride, bytes,
                                                 const_cast<BYTE*>(bgra), &bitmap))) {
        error = "could not stage the image data";
        break;
      }
      const HRESULT created = factory->CreateFormatConverter(&converter);
      const HRESULT initialized =
          SUCCEEDED(created)
              ? converter->Initialize(bitmap, pixel_format, WICBitmapDitherTypeNone, nullptr, 0.0,
                                      WICBitmapPaletteTypeCustom)
              : created;
      const HRESULT written = SUCCEEDED(initialized) ? frame->WriteSource(converter, nullptr) : initialized;
      safe_release(converter);
      safe_release(bitmap);
      if (FAILED(written)) {
        error = "could not write the converted image data";
        break;
      }
    }
    if (FAILED(frame->Commit())) { error = "could not finalise the frame"; break; }
    if (FAILED(encoder->Commit())) { error = "could not finalise the image"; break; }
    ok = true;
  } while (false);

  safe_release(properties);
  safe_release(frame);
  safe_release(encoder);
  safe_release(stream);
  safe_release(factory);
  if (!ok) fs::remove_file(path);
  return ok;
}

}  // namespace bx
