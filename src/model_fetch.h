#pragma once
// GUI/CLI configuration + on-demand model downloading.
//
// Two embedded resources provide defaults: resources/config.json (dropdown choices,
// OCR sources, aux model roles) and resources/models.json (per-model URL/size/sha256,
// plus MinerU2.5-Pro VLM GGUF multi-source mirrors). Either may be overridden by a newer
// copy placed next to the exe, which the GUI refreshes from the repo's latest GitHub
// Release.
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

// One directly-downloaded file inside a MinerU VLM source pack (e.g. GGUF decoder or mmproj).
struct VlmFileSpec {
  std::string name;               // target filename under models/<vlm.dir>/
  std::string display;            // human-readable label for progress display
  long long size = 0;             // exact byte size (0 = unknown)
  std::string sha256;             // 64-char hex SHA-256 (empty = not recorded)
  std::vector<std::string> urls;  // byte-identical mirror URLs in priority order
};

// One coherent VLM source pack (all files in `files` belong to the same quantization build).
struct VlmSourceSpec {
  std::string id;       // e.g. "modelscope", "hf-mirror"
  std::string display;  // human-readable source name
  std::vector<VlmFileSpec> files;
};

struct VlmCatalog {
  std::string dir = "MinerU2.5-Pro-1.2B";  // subfolder under modelsDir
  std::vector<VlmSourceSpec> sources;      // tried in priority order (China-first)
};

struct ModelCatalog {
  int version = 0;          // manifest version (for update comparison)
  std::string urlTemplate;  // contains {name}
  std::vector<ModelSpec> models;
  VlmCatalog vlm;           // optional MinerU2.5-Pro VLM GGUF catalog
};

// A dropdown item: `label` is shown, `dir` is the folder / source value it maps to.
struct Choice {
  std::wstring label;
  std::wstring dir;
  bool isDefault = false;
};

struct AppConfig {
  int version = 0;
  std::string githubOwner;
  std::string githubRepo;
  std::vector<std::string> updateAssets;
  std::string softwareManifest;  // release asset describing the exe/dll package
  std::vector<Choice> structure, det, rec, ocrSources, tableAlgorithms;
  std::string auxTableCls, auxCellWired, auxCellWireless;
};

// Load the effective config/manifest: a valid file next to the exe if present and at
// least as new as the embedded one, otherwise the embedded RCDATA copy.
bool loadAppConfig(AppConfig& out);
bool loadModelCatalog(ModelCatalog& out);

const ModelSpec* findModelSpec(const ModelCatalog& cat, const std::string& id);

// True when `id` identifies the MinerU VLM model bundle (e.g. "MinerU2.5-Pro-1.2B").
bool isVlmModelId(const ModelCatalog& cat, const std::string& id);

// Directory containing the running exe (no trailing slash).
std::wstring exeDir();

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

// Ensure MinerU2.5-Pro VLM GGUF weights (decoder + mmproj) are present under
// `modelsDir\<vlm.dir>`, downloading with 4-thread segmented multi-source mirrors
// (China-first: ModelScope -> HF-Mirror -> Hugging Face, plus optional HF_ENDPOINT) and
// verifying size + SHA-256 before atomically moving into place.
bool ensureVlmModels(const VlmCatalog& vlm, const std::wstring& modelsDir,
                     const FetchProgress& progress, const std::atomic<bool>* cancel,
                     std::wstring& error);

// Check the repo's latest GitHub Release for config.json / models.json assets newer than
// the given versions and save them next to the exe. `error` receives a short Chinese
// reason when a download/validation/write fails; it stays empty when everything is simply
// up to date (or when `cancel` stopped the check). Returns whether anything was written.
bool updateConfigFromRelease(const std::string& owner, const std::string& repo,
                             const std::vector<std::string>& assets,
                             int currentConfigVersion, int currentModelsVersion,
                             const std::wstring& dir, const std::atomic<bool>* cancel,
                             bool& updated, std::wstring& error);

// Metadata describing a newer software release parsed from `<manifestAsset>` (update.json).
struct SoftwareUpdateInfo {
  std::string version;  // e.g. "1.2.0"
  std::string tag;      // optional GitHub release tag, e.g. "v1.2.0" (defaults to "v"+version)
  std::string zip;      // release asset basename, e.g. "Snap2Excel-PP-win64.zip"
  std::string sha256;   // 64-char hex SHA-256 of the zip archive
  std::string notes;    // optional release summary (empty when omitted in update.json)
};

// Compare two dotted numeric version strings (<0 if a < b, 0 if equal, >0 if a > b).
int compareVersions(const std::string& a, const std::string& b);

// Check the latest release's `<manifestAsset>` (update.json) without downloading the zip.
// Returns true and fills `outInfo` when a version newer than `currentVersion` is found;
// returns false with empty `error` when already up to date or cancelled.
bool checkSoftwareUpdate(const std::string& owner, const std::string& repo,
                         const std::string& manifestAsset, const std::string& currentVersion,
                         const std::wstring& dir, const std::atomic<bool>* cancel,
                         SoftwareUpdateInfo& outInfo, std::wstring& error);

// Download, SHA-256 verify, and extract a previously discovered `info` package into
// dir\update\staging, reporting progress via `progress`. Returns true if staged.
bool downloadAndStageSoftwareUpdate(const std::string& owner, const std::string& repo,
                                    const SoftwareUpdateInfo& info, const std::wstring& dir,
                                    const FetchProgress& progress,
                                    const std::atomic<bool>* cancel,
                                    std::wstring& stagedVersion, std::wstring& error);

// Convenience wrapper that checks and immediately stages a newer exe+DLL package.
bool stageSoftwareUpdate(const std::string& owner, const std::string& repo,
                         const std::string& manifestAsset, const std::string& currentVersion,
                         const std::wstring& dir, const std::atomic<bool>* cancel,
                         std::wstring& stagedVersion, std::wstring& error);

// True when a verified update is staged and waiting to be applied.
bool hasStagedSoftwareUpdate(const std::wstring& dir);

// Remove a staged update if it is corrupt or already <= `currentVersion`, preventing an
// infinite self-overwrite loop after a manual upgrade or partial cleanup.
void cleanupObsoleteStagedUpdate(const std::wstring& dir, const std::string& currentVersion);

// Version string of the staged update (empty when nothing is staged), so the UI can say
// "v1.2.3 已就绪" instead of a generic "新版本".
std::wstring stagedSoftwareVersion(const std::wstring& dir);

// Spawn a detached helper that waits for `pid` to exit, copies the staged files over
// `dir`, then removes the staging area (and optionally relaunches the updated exe when
// `relaunch` is true). Call just before the app exits.
bool applyStagedUpdateOnExit(const std::wstring& dir, unsigned long pid, bool relaunch = false);

}  // namespace tr