#pragma once
// On-demand download of the PaddleX inference models used by the GUI.
//
// The model list (URL template, size, sha256) is the embedded resources/models.json.
// Downloads are verified against that manifest and extracted with the system tar.exe.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace tr {

struct ModelSpec {
  std::string id;       // e.g. "SLANet_plus" (also the folder name)
  std::string dir;      // folder name under the models root
  std::string display;  // human-readable label
  long long size = 0;   // archive size in bytes (0 = unknown)
  std::string sha256;   // archive sha256 hex (empty = not recorded)
};

struct ModelCatalog {
  std::string urlTemplate;  // contains {name}
  std::vector<ModelSpec> models;
};

// Parse the embedded models.json (RCDATA). False if the resource is missing/bad.
bool loadEmbeddedModelCatalog(ModelCatalog& out);

const ModelSpec* findModelSpec(const ModelCatalog& cat, const std::string& id);

// True when modelsDir\<dir> already holds inference.json/pdiparams/yml.
bool modelDirReady(const std::wstring& modelsDir, const std::string& dir);

// Progress callback: percent of the current archive (0..100, or -1 for an
// indeterminate stage) plus a human-readable stage label.
using FetchProgress = std::function<void(int percent, const std::wstring& stage)>;

// Ensure every id in `ids` is present under `modelsDir`, downloading + verifying
// + extracting any that are missing. Returns false and fills `error` on failure.
bool ensureModels(const ModelCatalog& cat, const std::wstring& modelsDir,
                  const std::vector<std::string>& ids, const FetchProgress& progress,
                  const std::atomic<bool>* cancel, std::wstring& error);

}  // namespace tr
