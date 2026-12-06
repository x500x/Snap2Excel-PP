#pragma once
// Reads and decodes an image file into BGR, independent of the process code page and of
// which codecs the bundled OpenCV was compiled with.
//
// The bundled OpenCV 5.0.0 build has only JPEG and PNG decoders (see cvconfig.h:
// HAVE_JPEG / HAVE_PNG, no HAVE_TIFF / HAVE_WEBP / HAVE_OPENJPEG). The GUI previews
// through WIC, which also reads WebP / TIFF / HEIC, so without a WIC fallback the user
// sees a perfectly good preview and then gets "无法读取图片" on recognition. Decoding
// falls back to WIC for exactly those formats; EXIF orientation is applied the same way
// cv::imdecode does it so the two paths agree.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <string>
#include <vector>

#include "win_path.h"

namespace tr {

namespace image_detail {

// WIC needs COM on the calling thread. The GUI runs recognition on a worker thread that
// never initialises it, so each decode initialises COM here. RPC_E_CHANGED_MODE means
// another part of the process already initialised COM in a different apartment; WIC
// works from either, and in that case this object must not uninitialise it.
struct ComScope {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ~ComScope() {
    if (SUCCEEDED(hr)) CoUninitialize();
  }
};

template <class T>
struct ComPtr {
  T* p = nullptr;
  ~ComPtr() { reset(); }
  ComPtr() = default;
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  T** operator&() { return &p; }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  void reset() {
    if (p) {
      p->Release();
      p = nullptr;
    }
  }
};

// Applies the EXIF orientation tag the way cv::imdecode does.
inline void applyExifOrientation(int orientation, cv::Mat& img) {
  if (orientation <= 1 || orientation > 8) return;
  cv::Mat out;
  switch (orientation) {
    case 2: cv::flip(img, out, 1); break;
    case 3: cv::rotate(img, out, cv::ROTATE_180); break;
    case 4: cv::flip(img, out, 0); break;
    case 5: cv::transpose(img, out); break;
    case 6: cv::rotate(img, out, cv::ROTATE_90_CLOCKWISE); break;
    case 7:
      cv::transpose(img, out);
      cv::flip(out, out, 1);
      break;
    case 8: cv::rotate(img, out, cv::ROTATE_90_COUNTERCLOCKWISE); break;
    default: return;
  }
  img = out;
}

// WIC's 24bppBGR format matches the channel order the pipeline expects.
inline bool decodeWithWic(const std::string& bytes, cv::Mat* bgr) {
  ComScope com;
  ComPtr<IWICImagingFactory> factory;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapDecoder> decoder;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICFormatConverter> converter;

  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&factory))) ||
      FAILED(factory->CreateStream(&stream)) ||
      FAILED(stream->InitializeFromMemory(
          const_cast<BYTE*>(reinterpret_cast<const BYTE*>(bytes.data())), (DWORD)bytes.size())) ||
      FAILED(factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand,
                                              &decoder)) ||
      FAILED(decoder->GetFrame(0, &frame)))
    return false;

  UINT w = 0, h = 0;
  if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 ||
      FAILED(factory->CreateFormatConverter(&converter)) ||
      FAILED(converter->Initialize(frame.p, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom)))
    return false;

  const UINT stride = w * 3;
  // Decode straight into the destination Mat's buffer: a temporary pixel vector plus
  // clone() would hold two full copies of the image at once.
  cv::Mat decoded((int)h, (int)w, CV_8UC3);
  if (FAILED(converter->CopyPixels(nullptr, stride, (UINT)((size_t)stride * h), decoded.data)))
    return false;
  *bgr = decoded;

  // Orientation is optional metadata; a format that lacks it simply skips this. OpenCV's
  // imdecode applies the same tag by default, so both paths produce the same pixels.
  PROPVARIANT prop;
  PropVariantInit(&prop);
  ComPtr<IWICMetadataQueryReader> reader;
  if (SUCCEEDED(frame->GetMetadataQueryReader(&reader)) &&
      SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &prop)) &&
      prop.vt == VT_UI2)
    applyExifOrientation((int)prop.uiVal, *bgr);
  PropVariantClear(&prop);
  return true;
}

}  // namespace image_detail

// Reads `utf8Path` and decodes it to BGR. `why`, when given, receives a short Chinese
// reason the caller can append to its own error message.
inline cv::Mat decodeImageFile(const std::string& utf8Path, std::wstring* why) {
  std::string bytes;
  if (!readFileBytes(utf8Path, bytes, why)) return {};
  if (bytes.empty()) {
    if (why) *why = L"文件为空（0 字节）";
    return {};
  }
  // imdecode accepts a Mat header over the encoded bytes; copying them into a separate
  // vector first would double the file's memory for the duration of the decode.
  cv::Mat encoded(1, (int)bytes.size(), CV_8U, bytes.data());
  cv::Mat bgr = cv::imdecode(encoded, cv::IMREAD_COLOR);
  if (bgr.empty()) image_detail::decodeWithWic(bytes, &bgr);
  if (bgr.empty() && why) *why = L"格式不受支持或文件已损坏";
  return bgr;
}

}  // namespace tr
