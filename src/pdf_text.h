#pragma once
// PDF text-layer table extraction via Google PDFium.
//
// Bank statements exported by online-banking apps are "electronic" PDFs whose
// transaction tables are real text (with an embedded ToUnicode/CID font layer),
// not pixels. OCR-ing a rasterised page loses full-width punctuation, exact
// spacing and line-wrapping, so for such documents we read the text layer
// directly and reconstruct the table geometry. Scanned/printed statements have
// no text layer and return `false` here so the caller falls back to OCR.
#include <string>
#include <vector>

namespace tr {

// One reconstructed, clean transaction table (header row + data rows, repeated
// page headers / page footers / watermarks already removed across pages).
struct PdfTextTable {
  std::vector<std::vector<std::string>> grid;
  std::vector<double> colPx;  // column widths (page points) for XLSX layout
  int pageStart = 0;          // 1-based first source page
  int pageEnd = 0;            // 1-based last source page
};

// Attempts to build clean tables from the PDF text layer. `pageRange` uses the
// same 1-based syntax as the OCR path ("1-5,8", "2-", empty = all pages).
// Returns true only when at least one text-layer table was reconstructed; on
// false the caller must fall back to rendering + OCR (e.g. scanned PDFs).
bool extractPdfTextTables(const std::string& utf8Path, const std::string& password,
                          const std::string& pageRange, std::vector<PdfTextTable>* out,
                          std::wstring* why);

}  // namespace tr
