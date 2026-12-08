#pragma once
// Reusable end-to-end table recognition pipeline shared by the CLI and the GUI.
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "xlsx.h"

namespace tr {

// Resolved model directories (each contains inference.json / .pdiparams / .yml).
struct ModelDirs {
  std::string structure;   // SLANet family
  std::string det;         // PP-OCRv6_*_det
  std::string rec;         // PP-OCRv6_*_rec
  std::string tableCls;    // PP-LCNet_x1_0_table_cls
  std::string wiredCell;   // RT-DETR-L_wired_table_cell_det
  std::string wirelessCell;  // RT-DETR-L_wireless_table_cell_det

  // Optional cloud OCR (PP-OCRv5 / PP-OCRv6). When enabled, det/rec are not loaded
  // and the OCR stage calls the PaddleOCR AI Studio API instead.
  bool useCloudOcr = false;
  std::string cloudToken;
  std::string cloudModel = "PP-OCRv6";

  // Optional Tencent Cloud table-recognition backend (v1/v2/v3). When enabled the
  // whole table comes from the Tencent API; no local model is loaded.
  bool useTencentOcr = false;
  std::string tencentVersion = "v3";
  std::string tencentSecretId;
  std::string tencentSecretKey;
  std::string tencentRegion;

  // Opt-in capture enhancements: margin crop, dark-mode inversion, deskew, and the
  // low-confidence re-recognition pass. Off by default because they can change the
  // recognised text; the Golden Test's references were produced without them.
  bool enhance = false;

  // The GUI keeps one Recognizer alive between runs; a difference in any field means the
  // user changed a model or the backend and the cached models must be rebuilt.
  bool operator==(const ModelDirs& o) const {
    return structure == o.structure && det == o.det && rec == o.rec &&
           tableCls == o.tableCls && wiredCell == o.wiredCell &&
           wirelessCell == o.wirelessCell && useCloudOcr == o.useCloudOcr &&
           cloudToken == o.cloudToken && cloudModel == o.cloudModel &&
           useTencentOcr == o.useTencentOcr && tencentVersion == o.tencentVersion &&
           tencentSecretId == o.tencentSecretId && tencentSecretKey == o.tencentSecretKey &&
           tencentRegion == o.tencentRegion && enhance == o.enhance;
  }
  bool operator!=(const ModelDirs& o) const { return !(*this == o); }
};

struct TableResult {
  std::vector<std::vector<std::string>> grid;  // UTF-8 cell text
  // Same shape as `grid`: merged ranges from the structure model. Empty when no spans.
  std::vector<std::vector<CellSpan>> spans;
  // Column widths / row heights in pixels, measured from the structure model's cell
  // boxes so the sheet keeps the proportions of the source image.
  std::vector<double> colPx;
  std::vector<double> rowPx;
  std::string html;                            // pred_html before empty-row stripping
  std::string tableCls;                        // "wired_table" / "wireless_table"
};

// Progress is reported as 0..100 plus a short human-readable stage name.
using ProgressFn = std::function<void(int percent, const std::wstring& stage)>;

class Cancelled {};

// Loads each model only for the stage that uses it and frees it afterwards, so the
// predictors never overlap (the cell detector alone is ~123 MB). Constructing is cheap;
// the first run pays the model-load time.
class Recognizer {
 public:
  // Optional: provision a model folder on demand. The GUI uses it to download the
  // cell-detection model after the table type (wired/wireless) is known, so only the
  // one actually needed is fetched. Return false and set `error` on failure.
  using ProvisionFn = std::function<bool(const std::string& modelDir, std::string& error)>;
  // `reuseModels` keeps each stage's predictor alive between run() calls, so a batch
  // caller pays the model-load time once instead of per image. All predictors then stay
  // resident (only one cell detector at a time), which raises steady-state memory; the
  // single-shot GUI leaves it false.
  explicit Recognizer(const ModelDirs& dirs, ProvisionFn provision = nullptr,
                      bool reuseModels = false);

  // Runs the full pipeline on one image. `cancel` may be null. Throws Cancelled or
  // std::runtime_error. Returns one entry per detected table (local pipeline yields one;
  // the Tencent backend can yield several), each with cell text as a rectangular grid.
  std::vector<TableResult> run(const std::string& imagePath, const ProgressFn& progress,
                               const std::atomic<bool>* cancel) const;

  // Frees every predictor held by a reuseModels instance (det/rec/cls/structure/cell).
  // Safe to call between runs; the next run() reloads them. No-op otherwise.
  void releaseModels() const;

  // Replaces the on-demand model provisioner. The GUI uses this so a long-lived
  // recognizer picks up the current run's download callback instead of a stale one.
  void setProvision(ProvisionFn provision);

  // The directory set this recognizer was constructed with.
  const ModelDirs& dirs() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

// Parses pred_html into a rectangular grid, applying rowspan/colspan. `spans`, when
// given, receives one CellSpan per grid cell; merged ranges are marked on the anchor
// and every covered cell points back at it.
std::vector<std::vector<std::string>> htmlToGrid(const std::string& html,
                                                 std::vector<std::vector<CellSpan>>* spans = nullptr);

}  // namespace tr
