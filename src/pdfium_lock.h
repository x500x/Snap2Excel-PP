#pragma once
// Shared process-wide PDFium initialization and serialization lock.
// PDFium is not thread-safe across concurrent FPDF_* calls in the same process,
// so both pdf_render.cpp (rasterization) and pdf_text.cpp (text-layer extraction)
// synchronize through pdfiumMutex().
#include <mutex>

#pragma warning(push, 0)
#include <fpdfview.h>
#pragma warning(pop)

namespace tr {

inline std::mutex& pdfiumMutex() {
  static std::mutex m;
  return m;
}

inline void ensurePdfiumInit() {
  static std::once_flag once;
  std::call_once(once, [] { FPDF_InitLibrary(); });
}

}  // namespace tr
