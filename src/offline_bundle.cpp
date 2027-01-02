#include "offline_bundle.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <set>
#include <utility>

#include "mineru_vlm.h"
#include "nlohmann/json.hpp"
#include "win_path.h"

#define MINIZ_NO_ZLIB_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz/miniz.h"

namespace tr {
namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* kMsvcRuntimeDlls[] = {
    L"MSVCP140.dll",
    L"MSVCP140_1.dll",
    L"VCRUNTIME140.dll",
    L"VCRUNTIME140_1.dll",
};

struct BundleEntry {
  std::wstring srcPath;   // Empty when `inlineBytes` is used
  std::string relPath;    // Forward-slash relative path inside the bundle root
  std::string inlineData; // Non-empty for generated files (settings.json, readme)
  long long size = 0;
  bool storeOnly = false; // True for incompressible weights (.onnx / .gguf)
};

bool isCancelled(const std::atomic<bool>* cancel) {
  return cancel && cancel->load();
}

std::wstring toLowerW(std::wstring s) {
  for (wchar_t& c : s) {
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  return s;
}

bool endsWithI(const std::wstring& s, const wchar_t* suffix) {
  const size_t slen = wcslen(suffix);
  if (s.size() < slen) return false;
  return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
}

long long fileSizeSafe(const std::wstring& path) {
  std::error_code ec;
  const auto sz = fs::file_size(fs::path(toWin32LongPath(path)), ec);
  return ec ? 0LL : static_cast<long long>(sz);
}

bool fileExistsSafe(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(toWin32LongPath(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool dirExistsSafe(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(toWin32LongPath(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string defaultChoiceDir(const std::vector<Choice>& list) {
  for (const auto& c : list) {
    if (c.isDefault && !c.dir.empty()) return narrowUtf8(c.dir);
  }
  if (!list.empty() && !list[0].dir.empty()) return narrowUtf8(list[0].dir);
  return "";
}

void pushUnique(std::vector<std::string>& out, const std::string& id) {
  if (id.empty()) return;
  if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
}

long long estimateModelBytes(const ModelCatalog& cat, const std::wstring& modelsDir,
                             const std::string& id, bool isReady) {
  const ModelSpec* spec = findModelSpec(cat, id);
  const std::string dir = spec ? spec->dir : id;
  if (isReady) {
    const std::wstring base = modelsDir + L"\\" + widenUtf8(dir);
    const long long sz =
        fileSizeSafe(base + L"\\model.onnx") + fileSizeSafe(base + L"\\inference.yml");
    if (sz > 0) return sz;
  }
  if (spec) {
    if (!spec->files.empty()) {
      long long sum = 0;
      for (const auto& f : spec->files) sum += f.size;
      if (sum > 0) return sum;
    }
    if (spec->size > 0) return spec->size;
  }
  return 0;
}

bool probeVlmLocal(const std::wstring& modelsDir, std::wstring& outModel,
                   std::wstring& outMmproj, long long& outBytes) {
  VlmOptions probe;
  std::string err;
  if (!mineru::resolveVlmModelFiles(narrowUtf8(modelsDir), probe, err)) return false;
  outModel = widenUtf8(probe.modelPath);
  outMmproj = widenUtf8(probe.mmprojPath);
  outBytes = fileSizeSafe(outModel) + fileSizeSafe(outMmproj);
  return fileExistsSafe(outModel) && fileExistsSafe(outMmproj);
}

long long estimateVlmDownloadBytes(const VlmCatalog& vlm) {
  if (!vlm.sources.empty()) {
    long long sum = 0;
    for (const auto& f : vlm.sources[0].files) sum += f.size;
    if (sum > 0) return sum;
  }
  return 1240000000LL;
}

void collectRuntimeFiles(const std::wstring& exeDirectory, std::vector<BundleEntry>& entries) {
  std::set<std::wstring> seenRelLower;
  auto addFile = [&](const std::wstring& srcPath, const std::string& relPath,
                     bool storeOnly = false) {
    if (!fileExistsSafe(srcPath)) return;
    const std::wstring key = toLowerW(widenUtf8(relPath));
    if (!seenRelLower.insert(key).second) return;
    BundleEntry e;
    e.srcPath = srcPath;
    e.relPath = relPath;
    e.size = fileSizeSafe(srcPath);
    e.storeOnly = storeOnly;
    entries.push_back(std::move(e));
  };

  // Core executable (GUI).
  addFile(exeDirectory + L"\\Snap2Excel-PP.exe", "Snap2Excel-PP.exe");

  // Top-level runtime DLLs + cache.json + optional config/model overrides + docs.
  std::error_code ec;
  for (const auto& it : fs::directory_iterator(fs::path(toWin32LongPath(exeDirectory)), ec)) {
    if (!it.is_regular_file(ec)) continue;
    const std::wstring name = it.path().filename().wstring();
    const std::wstring full = exeDirectory + L"\\" + name;
    const std::string name8 = narrowUtf8(name);
    if (endsWithI(name, L".dll")) {
      addFile(full, name8);
    } else if (_wcsicmp(name.c_str(), L"cache.json") == 0 ||
               _wcsicmp(name.c_str(), L"config.json") == 0 ||
               _wcsicmp(name.c_str(), L"models.json") == 0 ||
               _wcsicmp(name.c_str(), L"README.md") == 0 ||
               _wcsicmp(name.c_str(), L"LICENSE") == 0 ||
               _wcsicmp(name.c_str(), L"NOTICE") == 0 ||
               (name.size() >= 11 && _wcsnicmp(name.c_str(), L"README-CUDA", 11) == 0 &&
                endsWithI(name, L".txt"))) {
      addFile(full, name8);
    }
  }

  // Ensure MSVC runtime DLLs are present even when packaging from a dev build dir.
  wchar_t sysDirBuf[MAX_PATH]{};
  const UINT sysLen = GetSystemDirectoryW(sysDirBuf, MAX_PATH);
  if (sysLen > 0 && sysLen < MAX_PATH) {
    const std::wstring sysDir(sysDirBuf, sysLen);
    for (const wchar_t* dll : kMsvcRuntimeDlls) {
      const std::string rel = narrowUtf8(dll);
      if (seenRelLower.find(toLowerW(dll)) == seenRelLower.end()) {
        const std::wstring sysPath = sysDir + L"\\" + dll;
        if (fileExistsSafe(sysPath)) addFile(sysPath, rel);
      }
    }
  }

  // llama\ backend plugins (ggml-cpu-*.dll, ggml-vulkan.dll, optional ggml-cuda.dll + CUDA DLLs).
  const std::wstring llamaDir = exeDirectory + L"\\llama";
  if (dirExistsSafe(llamaDir)) {
    for (const auto& it : fs::directory_iterator(fs::path(toWin32LongPath(llamaDir)), ec)) {
      if (!it.is_regular_file(ec)) continue;
      const std::wstring name = it.path().filename().wstring();
      if (endsWithI(name, L".dll")) {
        addFile(llamaDir + L"\\" + name, "llama/" + narrowUtf8(name));
      }
    }
  }

  // Documentation directories (if shipped next to the exe).
  auto addSubdirByExt = [&](const wchar_t* sub, const wchar_t* ext) {
    const std::wstring dir = exeDirectory + L"\\" + sub;
    if (!dirExistsSafe(dir)) return;
    std::error_code subEc;
    for (const auto& it : fs::directory_iterator(fs::path(toWin32LongPath(dir)), subEc)) {
      if (!it.is_regular_file(subEc)) continue;
      const std::wstring name = it.path().filename().wstring();
      if (endsWithI(name, ext)) {
        addFile(dir + L"\\" + name, narrowUtf8(sub) + "/" + narrowUtf8(name));
      }
    }
  };
  addSubdirByExt(L"LICENSES", L".txt");
  addSubdirByExt(L"guides", L".md");
  addFile(exeDirectory + L"\\docs\\DEPLOY.md", "docs/DEPLOY.md");
}

std::string pickSelectedChoice(const std::vector<Choice>& list, const std::string& preferred,
                               const std::vector<std::string>& selected) {
  auto hasId = [&](const std::string& id) {
    return !id.empty() && std::find(selected.begin(), selected.end(), id) != selected.end();
  };
  if (hasId(preferred)) return preferred;
  const std::string def = defaultChoiceDir(list);
  if (hasId(def)) return def;
  for (const auto& c : list) {
    const std::string d = narrowUtf8(c.dir);
    if (hasId(d)) return d;
  }
  return "";
}

std::string buildOfflineSettingsJson(const OfflineBuildRequest& req, const OfflinePlan& plan,
                                     const AppConfig& cfg) {
  // UX-02 / PRIV-01: Fresh sanitized settings.json — NEVER copies host user secrets,
  // DPAPI tokens, window geometry, logs, crash dumps, drafts, or recent paths.
  nlohmann::json settings = {
      {"autoCheckUpdate", false},
      {"strictOfflineMode", true},
      {"ocrSource", "local"},
  };
  if (req.preset == OfflineModelPreset::CurrentSelection) {
    settings["tableAlgorithm"] = req.selection.tableAlgorithm;
    if (!req.selection.structureModel.empty())
      settings["structureModel"] = req.selection.structureModel;
    if (!req.selection.detModel.empty()) settings["detModel"] = req.selection.detModel;
    if (!req.selection.recModel.empty()) settings["recModel"] = req.selection.recModel;
  } else if (req.preset == OfflineModelPreset::Custom) {
    const std::string s =
        pickSelectedChoice(cfg.structure, req.selection.structureModel, plan.onnxModelIds);
    const std::string d = pickSelectedChoice(cfg.det, req.selection.detModel, plan.onnxModelIds);
    const std::string r = pickSelectedChoice(cfg.rec, req.selection.recModel, plan.onnxModelIds);
    const bool hasOcr = !s.empty() || !d.empty() || !r.empty();
    int alg = 4;
    if (hasOcr) {
      if ((req.selection.tableAlgorithm == 2 || req.selection.tableAlgorithm == 3) &&
          plan.includeVlm) {
        alg = req.selection.tableAlgorithm;
      } else if (req.selection.tableAlgorithm == 0 || req.selection.tableAlgorithm == 1 ||
                 req.selection.tableAlgorithm == 4) {
        alg = req.selection.tableAlgorithm;
      } else {
        alg = 4;
      }
    } else if (plan.includeVlm) {
      alg = (req.selection.tableAlgorithm == 2 || req.selection.tableAlgorithm == 3)
                ? req.selection.tableAlgorithm
                : 3;
    }
    settings["tableAlgorithm"] = alg;
    if (!s.empty()) settings["structureModel"] = s;
    if (!d.empty()) settings["detModel"] = d;
    if (!r.empty()) settings["recModel"] = r;
  } else {
    settings["tableAlgorithm"] = 4;  // auto (recommended)
    const std::string defStruct = defaultChoiceDir(cfg.structure);
    const std::string defDet = defaultChoiceDir(cfg.det);
    const std::string defRec = defaultChoiceDir(cfg.rec);
    if (!defStruct.empty()) settings["structureModel"] = defStruct;
    if (!defDet.empty()) settings["detModel"] = defDet;
    if (!defRec.empty()) settings["recModel"] = defRec;
  }
  nlohmann::json root = {
      {"version", 2},
      {"settings", std::move(settings)},
  };
  return root.dump(2) + "\n";
}

std::string buildOfflineReadmeTxt(const OfflineBuildRequest& req, const OfflinePlan& plan,
                                  const std::wstring& variantLabel,
                                  const std::wstring& vlmModelName,
                                  const std::wstring& vlmMmprojName) {
  const std::string ver = req.appVersion.empty() ? "unknown" : req.appVersion;
  std::string presetName;
  switch (req.preset) {
    case OfflineModelPreset::RecommendedOcr:
      presetName = "默认推荐 OCR 套装";
      break;
    case OfflineModelPreset::FullWithVlm:
      presetName = "含 VLM 完整离线套装";
      break;
    case OfflineModelPreset::CurrentSelection:
      presetName = "当前已选模型套装";
      break;
    case OfflineModelPreset::Custom:
      presetName = "自由勾选模型组合";
      break;
  }

  std::string txt;
  txt += "Snap2Excel-PP 离线便携版 (v" + ver + ")\n";
  txt += "========================================\n\n";
  txt += "运行时变体：" + narrowUtf8(variantLabel) + "\n";
  txt += "模型套餐：" + presetName + "\n\n";
  txt += "使用说明：\n";
  txt += "1. 若本离线版为 .zip 压缩包，请先完整解压到本地目录。\n";
  txt += "2. 双击 Snap2Excel-PP.exe 即可直接离线识别表格，无需联网、无需安装运行库。\n";
  txt += "3. 同目录 settings.json 已默认关闭启动自动检查更新，并将文本来源设为本地模型。\n";
  txt += "4. 请勿随意切换为本离线包未内置的其他模型，否则离线环境下将无法下载。\n\n";
  txt += "已内置本地模型（位于 models\\ 目录）：\n";
  for (const auto& id : plan.onnxModelIds) {
    txt += "  - " + id + "\n";
  }
  if (plan.includeVlm) {
    txt += "  - MinerU2.5-Pro-1.2B (VLM)";
    if (!vlmModelName.empty() && !vlmMmprojName.empty()) {
      txt += ": " + narrowUtf8(vlmModelName) + " + " + narrowUtf8(vlmMmprojName);
    }
    txt += "\n";
  }
  return txt;
}

bool isSameOrSubpath(const std::wstring& candidate, const std::wstring& base) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(fs::path(toWin32LongPath(candidate)), ec);
  if (ec) c = fs::path(candidate).lexically_normal();
  fs::path b = fs::weakly_canonical(fs::path(toWin32LongPath(base)), ec);
  if (ec) b = fs::path(base).lexically_normal();

  std::wstring cs = toLowerW(c.wstring());
  std::wstring bs = toLowerW(b.wstring());
  while (cs.size() > 3 && (cs.back() == L'\\' || cs.back() == L'/')) cs.pop_back();
  while (bs.size() > 3 && (bs.back() == L'\\' || bs.back() == L'/')) bs.pop_back();
  if (cs == bs) return true;
  if (cs.size() > bs.size() && cs.compare(0, bs.size(), bs) == 0 &&
      (cs[bs.size()] == L'\\' || cs[bs.size()] == L'/')) {
    return true;
  }
  return false;
}

bool writeFolderBundle(const std::vector<BundleEntry>& entries, const std::wstring& destDir,
                       long long totalBytes, int progressBase, int progressSpan,
                       const FetchProgress& progress, const std::atomic<bool>* cancel,
                       long long& outBytes, std::wstring& error) {
  std::error_code ec;
  fs::create_directories(fs::path(toWin32LongPath(destDir)), ec);
  if (ec) {
    error = L"无法创建目标离线目录：" + destDir;
    return false;
  }

  std::vector<char> buf(1u << 20);
  long long doneBytes = 0;
  for (size_t i = 0; i < entries.size(); ++i) {
    if (isCancelled(cancel)) return false;
    const auto& e = entries[i];
    std::wstring relW = widenUtf8(e.relPath);
    std::replace(relW.begin(), relW.end(), L'/', L'\\');
    const std::wstring dstPath = destDir + L"\\" + relW;
    const fs::path dstFs(toWin32LongPath(dstPath));
    fs::create_directories(dstFs.parent_path(), ec);
    if (ec) {
      error = L"无法创建子目录：" + dstFs.parent_path().wstring();
      return false;
    }

    const int pct =
        progressBase +
        (totalBytes > 0 ? static_cast<int>((doneBytes * progressSpan) / totalBytes) : 0);
    if (progress) {
      progress(std::clamp(pct, 0, 99), L"正在复制文件：" + widenUtf8(e.relPath));
    }

    HANDLE outH = CreateFileW(toWin32LongPath(dstPath).c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (outH == INVALID_HANDLE_VALUE) {
      error = L"无法写入文件：" + dstPath;
      return false;
    }

    if (e.srcPath.empty()) {
      DWORD written = 0;
      const BOOL ok = e.inlineData.empty() ||
                      WriteFile(outH, e.inlineData.data(), static_cast<DWORD>(e.inlineData.size()),
                                &written, nullptr);
      CloseHandle(outH);
      if (!ok || written != e.inlineData.size()) {
        error = L"写入配置文件失败：" + dstPath;
        return false;
      }
      doneBytes += static_cast<long long>(e.inlineData.size());
      continue;
    }

    HANDLE inH = CreateFileW(toWin32LongPath(e.srcPath).c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (inH == INVALID_HANDLE_VALUE) {
      CloseHandle(outH);
      error = L"无法读取源文件：" + e.srcPath;
      return false;
    }

    bool copyOk = true;
    while (true) {
      if (isCancelled(cancel)) {
        copyOk = false;
        break;
      }
      DWORD got = 0;
      if (!ReadFile(inH, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        copyOk = false;
        error = L"读取源文件失败：" + e.srcPath;
        break;
      }
      if (got == 0) break;
      DWORD written = 0;
      if (!WriteFile(outH, buf.data(), got, &written, nullptr) || written != got) {
        copyOk = false;
        error = L"写入目标文件失败（磁盘空间可能不足）：" + dstPath;
        break;
      }
      doneBytes += got;
      if (progress && totalBytes > 0) {
        const int curPct =
            progressBase + static_cast<int>((doneBytes * progressSpan) / totalBytes);
        progress(std::clamp(curPct, 0, 99), L"正在复制文件：" + widenUtf8(e.relPath));
      }
    }

    CloseHandle(inH);
    CloseHandle(outH);
    if (!copyOk) return false;
  }

  outBytes = doneBytes;
  return true;
}

struct ZipStreamContext {
  HANDLE file = INVALID_HANDLE_VALUE;
  const std::atomic<bool>* cancel = nullptr;
  const FetchProgress* progress = nullptr;
  std::wstring stageLabel;
  long long* doneBytes = nullptr;
  long long totalBytes = 0;
  int progressBase = 0;
  int progressSpan = 100;
  int lastPct = -1;
  bool cancelled = false;
  bool readError = false;
};

size_t zipReadCallback(void* opaque, mz_uint64 fileOfs, void* pBuf, size_t n) {
  auto* ctx = static_cast<ZipStreamContext*>(opaque);
  if (isCancelled(ctx->cancel)) {
    ctx->cancelled = true;
    return 0;
  }
  LARGE_INTEGER pos;
  pos.QuadPart = static_cast<LONGLONG>(fileOfs);
  if (!SetFilePointerEx(ctx->file, pos, nullptr, FILE_BEGIN)) {
    ctx->readError = true;
    return 0;
  }
  size_t totalRead = 0;
  auto* dst = static_cast<char*>(pBuf);
  while (totalRead < n) {
    if (isCancelled(ctx->cancel)) {
      ctx->cancelled = true;
      return 0;
    }
    const DWORD want = static_cast<DWORD>(std::min<size_t>(n - totalRead, 1u << 20));
    DWORD got = 0;
    if (!ReadFile(ctx->file, dst + totalRead, want, &got, nullptr)) {
      ctx->readError = true;
      return 0;
    }
    if (got == 0) break;
    totalRead += got;
  }
  if (ctx->doneBytes) {
    *ctx->doneBytes += static_cast<long long>(totalRead);
    if (ctx->progress && *ctx->progress && ctx->totalBytes > 0) {
      const int pct = std::clamp(
          ctx->progressBase +
              static_cast<int>((*ctx->doneBytes * ctx->progressSpan) / ctx->totalBytes),
          0, 99);
      if (pct != ctx->lastPct) {
        ctx->lastPct = pct;
        (*ctx->progress)(pct, ctx->stageLabel);
      }
    }
  }
  return totalRead;
}

bool writeZipBundle(const std::vector<BundleEntry>& entries, const std::wstring& outZipPath,
                    const std::string& arcRoot, long long totalBytes, int progressBase,
                    int progressSpan, const FetchProgress& progress,
                    const std::atomic<bool>* cancel, long long& outZipBytes,
                    std::wstring& error) {
  const fs::path targetFs(toWin32LongPath(outZipPath));
  std::error_code ec;
  if (!targetFs.parent_path().empty()) {
    fs::create_directories(targetFs.parent_path(), ec);
  }
  const std::wstring tmpPath = outZipPath + L".tmp";
  DeleteFileW(toWin32LongPath(tmpPath).c_str());

  FILE* fp = _wfopen(toWin32LongPath(tmpPath).c_str(), L"wb");
  if (!fp) {
    error = L"无法创建输出压缩包：" + outZipPath;
    return false;
  }

  mz_zip_archive zip{};
  if (!mz_zip_writer_init_cfile(&zip, fp, MZ_ZIP_FLAG_WRITE_ZIP64)) {
    fclose(fp);
    DeleteFileW(toWin32LongPath(tmpPath).c_str());
    error = L"初始化 ZIP 写入器失败。";
    return false;
  }

  auto abortZip = [&]() {
    mz_zip_writer_end(&zip);
    fclose(fp);
    DeleteFileW(toWin32LongPath(tmpPath).c_str());
  };

  long long doneBytes = 0;
  const time_t nowTime = std::time(nullptr);
  for (const auto& e : entries) {
    if (isCancelled(cancel)) {
      abortZip();
      return false;
    }
    const std::string arcName = arcRoot + "/" + e.relPath;
    const std::wstring stage = L"正在打包：" + widenUtf8(e.relPath);
    if (progress) {
      const int pct =
          totalBytes > 0
              ? std::clamp(
                    progressBase + static_cast<int>((doneBytes * progressSpan) / totalBytes), 0, 99)
              : progressBase;
      progress(pct, stage);
    }

    if (e.srcPath.empty()) {
      if (!mz_zip_writer_add_mem(&zip, arcName.c_str(), e.inlineData.data(), e.inlineData.size(),
                                 MZ_BEST_SPEED)) {
        abortZip();
        error = L"写入压缩包条目失败：" + widenUtf8(e.relPath);
        return false;
      }
      doneBytes += static_cast<long long>(e.inlineData.size());
      continue;
    }

    HANDLE inH = CreateFileW(toWin32LongPath(e.srcPath).c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (inH == INVALID_HANDLE_VALUE) {
      abortZip();
      error = L"无法读取源文件：" + e.srcPath;
      return false;
    }

    ZipStreamContext ctx;
    ctx.file = inH;
    ctx.cancel = cancel;
    ctx.progress = &progress;
    ctx.stageLabel = stage;
    ctx.doneBytes = &doneBytes;
    ctx.totalBytes = totalBytes;
    ctx.progressBase = progressBase;
    ctx.progressSpan = progressSpan;

    const mz_uint level = e.storeOnly ? MZ_NO_COMPRESSION : MZ_BEST_SPEED;
    const mz_bool ok = mz_zip_writer_add_read_buf_callback(
        &zip, arcName.c_str(), &zipReadCallback, &ctx, static_cast<mz_uint64>(e.size), &nowTime,
        nullptr, 0, level, nullptr, 0, nullptr, 0);
    CloseHandle(inH);
    if (!ok) {
      abortZip();
      if (ctx.cancelled || isCancelled(cancel)) return false;
      error = ctx.readError ? (L"读取源文件失败：" + e.srcPath)
                            : (L"打包压缩包失败（磁盘空间可能不足）：" + widenUtf8(e.relPath));
      return false;
    }
  }

  if (progress) progress(99, L"正在写入压缩包索引…");
  if (!mz_zip_writer_finalize_archive(&zip)) {
    abortZip();
    error = L"写入 ZIP 目录索引失败（磁盘空间可能不足）。";
    return false;
  }
  mz_zip_writer_end(&zip);
  if (fclose(fp) != 0) {
    DeleteFileW(toWin32LongPath(tmpPath).c_str());
    error = L"关闭压缩包文件失败。";
    return false;
  }

  if (!MoveFileExW(toWin32LongPath(tmpPath).c_str(), toWin32LongPath(outZipPath).c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
    DeleteFileW(toWin32LongPath(tmpPath).c_str());
    error = L"无法保存压缩包到目标路径（文件可能正被占用）：" + outZipPath;
    return false;
  }
  outZipBytes = fileSizeSafe(outZipPath);
  return true;
}

OfflinePlan finalizeOfflinePlan(const ModelCatalog& cat, const std::wstring& exeDirectory,
                                const std::wstring& modelsDirectory, OfflinePlan plan) {
  for (const auto& id : plan.onnxModelIds) {
    const ModelSpec* spec = findModelSpec(cat, id);
    const std::string dir = spec ? spec->dir : id;
    const bool ready = modelDirReady(modelsDirectory, dir);
    const long long sz = estimateModelBytes(cat, modelsDirectory, id, ready);
    plan.estimatedModelsBytes += sz;
    if (!ready) {
      plan.missingOnnxIds.push_back(id);
      plan.estimatedDownloadBytes += sz;
    }
  }

  if (plan.includeVlm) {
    std::wstring vlmModel, vlmMmproj;
    long long vlmBytes = 0;
    if (probeVlmLocal(modelsDirectory, vlmModel, vlmMmproj, vlmBytes)) {
      plan.estimatedModelsBytes += vlmBytes;
      plan.missingVlm = false;
    } else {
      const long long est = estimateVlmDownloadBytes(cat.vlm);
      plan.estimatedModelsBytes += est;
      plan.estimatedDownloadBytes += est;
      plan.missingVlm = true;
    }
  }

  std::vector<BundleEntry> runtimeEntries;
  collectRuntimeFiles(exeDirectory, runtimeEntries);
  for (const auto& e : runtimeEntries) plan.estimatedRuntimeBytes += e.size;

  if (plan.onnxModelIds.empty() && !plan.includeVlm) {
    plan.summaryText = L"尚未选择任何模型，请至少勾选一个模型";
    return plan;
  }

  const long long totalEst = plan.estimatedRuntimeBytes + plan.estimatedModelsBytes;
  std::wstring parts;
  if (!plan.onnxModelIds.empty() && plan.includeVlm) {
    parts = std::to_wstring(plan.onnxModelIds.size()) + L" 个 OCR 模型 + VLM";
  } else if (plan.includeVlm) {
    parts = L"MinerU2.5-Pro VLM 模型";
  } else {
    parts = std::to_wstring(plan.onnxModelIds.size()) + L" 个 OCR 模型";
  }

  if (plan.missingOnnxIds.empty() && !plan.missingVlm) {
    plan.summaryText = parts + L" · 总计约 " + formatOfflineBytes(totalEst) + L"（模型均已就绪）";
  } else {
    plan.summaryText = parts + L" · 总计约 " + formatOfflineBytes(totalEst) + L"（需先下载约 " +
                       formatOfflineBytes(plan.estimatedDownloadBytes) + L"）";
  }
  return plan;
}

}  // namespace

std::wstring formatOfflineBytes(long long bytes) {
  if (bytes <= 0) return L"0 B";
  wchar_t buf[32]{};
  if (bytes >= 1000LL * 1000 * 1000) {
    swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / 1e9);
  } else if (bytes >= 1000LL * 1000) {
    swprintf_s(buf, L"%.0f MB", static_cast<double>(bytes) / 1e6);
  } else if (bytes >= 1000LL) {
    swprintf_s(buf, L"%.0f KB", static_cast<double>(bytes) / 1e3);
  } else {
    swprintf_s(buf, L"%lld B", bytes);
  }
  return buf;
}

std::vector<OfflineModelItem> listOfflineModelItems(const AppConfig& cfg,
                                                    const ModelCatalog& cat,
                                                    const std::wstring& modelsDirectory) {
  std::vector<OfflineModelItem> items;
  std::set<std::string> seen;

  auto addOnnx = [&](const std::string& id, const std::wstring& label, OfflineModelGroup group,
                     bool isDefault) {
    if (id.empty() || !seen.insert(id).second) return;
    const ModelSpec* spec = findModelSpec(cat, id);
    const std::string dir = spec ? spec->dir : id;
    const bool ready = modelDirReady(modelsDirectory, dir);
    OfflineModelItem item;
    item.id = id;
    item.label = label.empty() ? widenUtf8(spec && !spec->display.empty() ? spec->display : id)
                               : label;
    item.group = group;
    item.isVlm = false;
    item.isDefault = isDefault;
    item.ready = ready;
    item.bytes = estimateModelBytes(cat, modelsDirectory, id, ready);
    items.push_back(std::move(item));
  };

  for (const auto& c : cfg.structure) {
    addOnnx(narrowUtf8(c.dir), c.label, OfflineModelGroup::Structure, c.isDefault);
  }
  for (const auto& c : cfg.det) {
    addOnnx(narrowUtf8(c.dir), c.label, OfflineModelGroup::Det, c.isDefault);
  }
  for (const auto& c : cfg.rec) {
    addOnnx(narrowUtf8(c.dir), c.label, OfflineModelGroup::Rec, c.isDefault);
  }
  if (!cfg.auxTableCls.empty()) {
    addOnnx(cfg.auxTableCls, L"表格有线/无线分类 · " + widenUtf8(cfg.auxTableCls),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxCellWired.empty()) {
    addOnnx(cfg.auxCellWired, L"有线单元格检测 · " + widenUtf8(cfg.auxCellWired),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxCellWireless.empty()) {
    addOnnx(cfg.auxCellWireless, L"无线单元格检测 · " + widenUtf8(cfg.auxCellWireless),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxDocOri.empty()) {
    addOnnx(cfg.auxDocOri, L"页面方向分类 · " + widenUtf8(cfg.auxDocOri),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxLayoutDet.empty()) {
    addOnnx(cfg.auxLayoutDet, L"版面与阅读顺序检测 · " + widenUtf8(cfg.auxLayoutDet),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxUvdoc.empty()) {
    addOnnx(cfg.auxUvdoc, L"文档弯曲矫正 · " + widenUtf8(cfg.auxUvdoc),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxTextlineOri.empty()) {
    addOnnx(cfg.auxTextlineOri, L"文本行方向分类 · " + widenUtf8(cfg.auxTextlineOri),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxWiredLineSeg.empty()) {
    addOnnx(cfg.auxWiredLineSeg, L"表格框线神经网络分割 · " + widenUtf8(cfg.auxWiredLineSeg),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxSuperRes.empty()) {
    addOnnx(cfg.auxSuperRes, L"低清文本超分辨率 · " + widenUtf8(cfg.auxSuperRes),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxWatermarkDet.empty()) {
    addOnnx(cfg.auxWatermarkDet, L"水印区域神经网络检测 · " + widenUtf8(cfg.auxWatermarkDet),
            OfflineModelGroup::Aux, true);
  }
  if (!cfg.auxLama.empty()) {
    addOnnx(cfg.auxLama, L"LaMa 深度学习修复/消除 · " + widenUtf8(cfg.auxLama),
            OfflineModelGroup::Aux, false);
  }
  if (!cfg.auxFormulaRec.empty()) {
    addOnnx(cfg.auxFormulaRec, L"数学公式识别 (LaTeX/OMML) · " + widenUtf8(cfg.auxFormulaRec),
            OfflineModelGroup::Aux, false);
  }

  // Include any additional ONNX models declared in models.json not listed in config.json.
  for (const auto& m : cat.models) {
    if (m.id.empty() || seen.count(m.id) != 0) continue;
    addOnnx(m.id, widenUtf8(m.display.empty() ? m.id : m.display), OfflineModelGroup::Aux, false);
  }

  // MinerU2.5-Pro VLM entry.
  OfflineModelItem vlmItem;
  vlmItem.id = cat.vlm.dir.empty() ? "MinerU2.5-Pro-1.2B" : cat.vlm.dir;
  vlmItem.label = widenUtf8(vlmItem.id) + L"（VLM 多模态大模型）";
  vlmItem.group = OfflineModelGroup::Vlm;
  vlmItem.isVlm = true;
  vlmItem.isDefault = false;
  std::wstring vlmModel, vlmMmproj;
  long long vlmBytes = 0;
  if (probeVlmLocal(modelsDirectory, vlmModel, vlmMmproj, vlmBytes)) {
    vlmItem.ready = true;
    vlmItem.bytes = vlmBytes;
  } else {
    vlmItem.ready = false;
    vlmItem.bytes = estimateVlmDownloadBytes(cat.vlm);
  }
  items.push_back(std::move(vlmItem));

  return items;
}

OfflinePlan planOfflineBundle(const AppConfig& cfg, const ModelCatalog& cat,
                              const std::wstring& exeDirectory,
                              const std::wstring& modelsDirectory,
                              OfflineModelPreset preset,
                              const OfflineSelectionContext& sel) {
  OfflinePlan plan;

  auto addSelfEnhancementModels = [&]() {
    pushUnique(plan.onnxModelIds, cfg.auxDocOri);
    pushUnique(plan.onnxModelIds, cfg.auxLayoutDet);
    pushUnique(plan.onnxModelIds, cfg.auxUvdoc);
    pushUnique(plan.onnxModelIds, cfg.auxTextlineOri);
    pushUnique(plan.onnxModelIds, cfg.auxWiredLineSeg);
    pushUnique(plan.onnxModelIds, cfg.auxSuperRes);
    pushUnique(plan.onnxModelIds, cfg.auxWatermarkDet);
    if (findModelSpec(cat, "SLANeXt_wired")) pushUnique(plan.onnxModelIds, "SLANeXt_wired");
    if (findModelSpec(cat, "SLANeXt_wireless")) pushUnique(plan.onnxModelIds, "SLANeXt_wireless");
  };

  auto addRecommendedOcr = [&]() {
    pushUnique(plan.onnxModelIds, defaultChoiceDir(cfg.structure));
    pushUnique(plan.onnxModelIds, defaultChoiceDir(cfg.det));
    pushUnique(plan.onnxModelIds, defaultChoiceDir(cfg.rec));
    pushUnique(plan.onnxModelIds, cfg.auxTableCls);
    pushUnique(plan.onnxModelIds, cfg.auxCellWired);
    pushUnique(plan.onnxModelIds, cfg.auxCellWireless);
    addSelfEnhancementModels();
  };

  if (preset == OfflineModelPreset::RecommendedOcr) {
    addRecommendedOcr();
    plan.includeVlm = false;
  } else if (preset == OfflineModelPreset::FullWithVlm) {
    addRecommendedOcr();
    pushUnique(plan.onnxModelIds, cfg.auxLama);
    pushUnique(plan.onnxModelIds, cfg.auxFormulaRec);
    plan.includeVlm = true;
  } else if (preset == OfflineModelPreset::CurrentSelection) {
    const bool isVlmAlg = (sel.tableAlgorithm == 2 || sel.tableAlgorithm == 3);
    if (isVlmAlg) {
      plan.includeVlm = true;
    } else {
      const std::string s =
          sel.structureModel.empty() ? defaultChoiceDir(cfg.structure) : sel.structureModel;
      const std::string d = sel.detModel.empty() ? defaultChoiceDir(cfg.det) : sel.detModel;
      const std::string r = sel.recModel.empty() ? defaultChoiceDir(cfg.rec) : sel.recModel;
      pushUnique(plan.onnxModelIds, s);
      pushUnique(plan.onnxModelIds, d);
      pushUnique(plan.onnxModelIds, r);
      pushUnique(plan.onnxModelIds, cfg.auxTableCls);
      pushUnique(plan.onnxModelIds, cfg.auxCellWired);
      pushUnique(plan.onnxModelIds, cfg.auxCellWireless);
      if (sel.tableAlgorithm == 0 || sel.tableAlgorithm == 4) addSelfEnhancementModels();
      plan.includeVlm = false;
    }
  }

  return finalizeOfflinePlan(cat, exeDirectory, modelsDirectory, std::move(plan));
}

OfflinePlan planOfflineBundleCustom(const AppConfig& cfg, const ModelCatalog& cat,
                                    const std::wstring& exeDirectory,
                                    const std::wstring& modelsDirectory,
                                    const OfflineCustomSelection& customSel) {
  (void)cfg;
  OfflinePlan plan;
  for (const auto& id : customSel.onnxModelIds) {
    pushUnique(plan.onnxModelIds, id);
  }
  plan.includeVlm = customSel.includeVlm;
  return finalizeOfflinePlan(cat, exeDirectory, modelsDirectory, std::move(plan));
}

OfflineBuildResult buildOfflineBundle(const AppConfig& cfg, const ModelCatalog& cat,
                                      const OfflineBuildRequest& req,
                                      const FetchProgress& progress,
                                      const std::atomic<bool>* cancel) {
  OfflineBuildResult res;
  res.outputPath = req.outputPath;

  if (req.outputPath.empty()) {
    res.error = L"未指定离线版输出路径。";
    return res;
  }
  if (!fileExistsSafe(req.exeDirectory + L"\\Snap2Excel-PP.exe")) {
    res.error = L"未找到程序本体 Snap2Excel-PP.exe。";
    return res;
  }
  if (req.format == OfflineOutputFormat::Folder) {
    if (isSameOrSubpath(req.outputPath, req.exeDirectory) ||
        isSameOrSubpath(req.outputPath, req.modelsDirectory)) {
      res.error = L"不能将离线版输出到程序自身目录或模型目录内，请选择其他文件夹。";
      return res;
    }
  }

  const OfflinePlan plan =
      (req.preset == OfflineModelPreset::Custom)
          ? planOfflineBundleCustom(cfg, cat, req.exeDirectory, req.modelsDirectory,
                                    req.customSelection)
          : planOfflineBundle(cfg, cat, req.exeDirectory, req.modelsDirectory, req.preset,
                              req.selection);
  if (plan.onnxModelIds.empty() && !plan.includeVlm) {
    res.error = L"请至少选择一个要内置的模型。";
    return res;
  }
  const bool needDownload = !plan.missingOnnxIds.empty() || plan.missingVlm;
  const int dlSpan = needDownload ? 50 : 0;
  const int packBase = dlSpan;
  const int packSpan = 100 - packBase;

  // Phase 1: Download & verify any missing models into modelsDirectory.
  if (needDownload) {
    const int onnxSpan = (!plan.missingOnnxIds.empty() && plan.missingVlm) ? 20 : dlSpan;
    const int vlmBase = (!plan.missingOnnxIds.empty()) ? onnxSpan : 0;
    const int vlmSpan = dlSpan - vlmBase;

    if (!plan.missingOnnxIds.empty()) {
      auto dlCb = [&](int pct, const std::wstring& stage) {
        if (!progress) return;
        const int scaled = pct >= 0 ? (pct * onnxSpan) / 100 : -1;
        progress(scaled, stage);
      };
      std::wstring dlErr;
      if (!ensureModels(cat, req.modelsDirectory, plan.missingOnnxIds, dlCb, cancel, dlErr)) {
        res.cancelled = isCancelled(cancel);
        res.error = res.cancelled ? L"已取消制作离线版。"
                                  : (dlErr.empty() ? L"下载缺失的 OCR 模型失败。" : dlErr);
        return res;
      }
    }

    if (plan.missingVlm) {
      auto dlCb = [&](int pct, const std::wstring& stage) {
        if (!progress) return;
        const int scaled = pct >= 0 ? vlmBase + (pct * vlmSpan) / 100 : -1;
        progress(scaled, stage);
      };
      std::wstring dlErr;
      if (!ensureVlmModels(cat.vlm, req.modelsDirectory, dlCb, cancel, dlErr)) {
        res.cancelled = isCancelled(cancel);
        res.error = res.cancelled ? L"已取消制作离线版。"
                                  : (dlErr.empty() ? L"下载 VLM 模型失败。" : dlErr);
        return res;
      }
    }
  }

  if (isCancelled(cancel)) {
    res.cancelled = true;
    res.error = L"已取消制作离线版。";
    return res;
  }

  // Phase 2: Collect all runtime, model, and generated metadata entries.
  if (progress) progress(packBase, L"正在清点程序与模型文件…");
  std::vector<BundleEntry> entries;
  collectRuntimeFiles(req.exeDirectory, entries);

  for (const auto& id : plan.onnxModelIds) {
    const ModelSpec* spec = findModelSpec(cat, id);
    const std::string dir = spec ? spec->dir : id;
    const std::wstring base = req.modelsDirectory + L"\\" + widenUtf8(dir);
    if (!modelDirReadyForSpec(cat, req.modelsDirectory, id)) {
      res.error = L"模型文件不完整：" + widenUtf8(dir);
      return res;
    }
    if (spec && !spec->files.empty()) {
      for (const auto& f : spec->files) {
        const std::wstring fPath = base + L"\\" + widenUtf8(f.name);
        if (!fileExistsSafe(fPath)) continue;
        BundleEntry e;
        e.srcPath = fPath;
        e.relPath = "models/" + dir + "/" + f.name;
        e.size = fileSizeSafe(fPath);
        e.storeOnly = endsWithI(widenUtf8(f.name), L".onnx");
        entries.push_back(std::move(e));
      }
    } else {
      const std::wstring onnxPath = base + L"\\model.onnx";
      const std::wstring ymlPath = base + L"\\inference.yml";
      BundleEntry eOnnx;
      eOnnx.srcPath = onnxPath;
      eOnnx.relPath = "models/" + dir + "/model.onnx";
      eOnnx.size = fileSizeSafe(onnxPath);
      eOnnx.storeOnly = true;
      entries.push_back(std::move(eOnnx));
      if (fileExistsSafe(ymlPath)) {
        BundleEntry eYml;
        eYml.srcPath = ymlPath;
        eYml.relPath = "models/" + dir + "/inference.yml";
        eYml.size = fileSizeSafe(ymlPath);
        entries.push_back(std::move(eYml));
      }
    }
  }

  std::wstring vlmModelName, vlmMmprojName;
  if (plan.includeVlm) {
    std::wstring vlmModelPath, vlmMmprojPath;
    long long vlmBytes = 0;
    if (!probeVlmLocal(req.modelsDirectory, vlmModelPath, vlmMmprojPath, vlmBytes)) {
      res.error = L"未找到已就绪的 MinerU2.5-Pro VLM 模型文件。";
      return res;
    }
    const std::string vlmSubdir = cat.vlm.dir.empty() ? "MinerU2.5-Pro-1.2B" : cat.vlm.dir;
    vlmModelName = fs::path(vlmModelPath).filename().wstring();
    vlmMmprojName = fs::path(vlmMmprojPath).filename().wstring();

    BundleEntry eDec;
    eDec.srcPath = vlmModelPath;
    eDec.relPath = "models/" + vlmSubdir + "/" + narrowUtf8(vlmModelName);
    eDec.size = fileSizeSafe(vlmModelPath);
    eDec.storeOnly = true;
    entries.push_back(std::move(eDec));

    BundleEntry eMm;
    eMm.srcPath = vlmMmprojPath;
    eMm.relPath = "models/" + vlmSubdir + "/" + narrowUtf8(vlmMmprojName);
    eMm.size = fileSizeSafe(vlmMmprojPath);
    eMm.storeOnly = true;
    entries.push_back(std::move(eMm));
  }

  const std::wstring variantLabel = variantDisplayName(detectInstalledVariant(req.exeDirectory));

  BundleEntry eSettings;
  eSettings.relPath = "settings.json";
  eSettings.inlineData = buildOfflineSettingsJson(req, plan, cfg);
  eSettings.size = static_cast<long long>(eSettings.inlineData.size());
  entries.push_back(std::move(eSettings));

  BundleEntry eReadme;
  eReadme.relPath = "离线使用说明.txt";
  eReadme.inlineData = buildOfflineReadmeTxt(req, plan, variantLabel, vlmModelName, vlmMmprojName);
  eReadme.size = static_cast<long long>(eReadme.inlineData.size());
  entries.push_back(std::move(eReadme));

  long long totalBytes = 0;
  for (const auto& e : entries) totalBytes += e.size;

  // Phase 3: Write the .zip archive or copy into the target directory.
  const std::string ver = req.appVersion.empty() ? "offline" : req.appVersion;
  const std::string arcRoot = "Snap2Excel-PP-" + ver + "-offline";
  bool ok = false;
  if (req.format == OfflineOutputFormat::Zip) {
    ok = writeZipBundle(entries, req.outputPath, arcRoot, totalBytes, packBase, packSpan, progress,
                        cancel, res.outputBytes, res.error);
  } else {
    ok = writeFolderBundle(entries, req.outputPath, totalBytes, packBase, packSpan, progress,
                           cancel, res.outputBytes, res.error);
  }

  if (!ok) {
    res.cancelled = isCancelled(cancel);
    if (res.cancelled) res.error = L"已取消制作离线版。";
    return res;
  }

  res.ok = true;
  res.fileCount = static_cast<int>(entries.size());
  if (progress) progress(100, L"离线版制作完成！");
  return res;
}

}  // namespace tr
