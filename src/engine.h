#pragma once
// Thin RAII wrapper around Paddle Inference (PIR / inference.json + inference.pdiparams).
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// Paddle's headers are not /W4-clean (C4251 dllexport of STL members, unused parameters
// in inline stubs, an int narrowing in AnalysisConfig). They are external, so their
// warnings are silenced rather than suppressed for our own code.
#pragma warning(push, 0)
#include "paddle_inference_api.h"
#pragma warning(pop)

#include "win_path.h"

namespace tr {

// Snapshot of the host CPU and memory used to adapt concurrency, thread budgets,
// and high-resolution limits to the user's machine without changing model precision.
struct HardwareProfile {
  int physicalCores = 2;
  int perfCores = 2;       // P-cores on hybrid CPUs (EfficiencyClass == max); == physicalCores otherwise
  uint64_t totalRamMB = 0;
  uint64_t availRamMB = 0;

  bool lowMemory = false;             // < 3 GB available RAM: avoid concurrent peaks & swap
  bool highMemory = false;            // >= 8 GB available RAM: allow higher rec concurrency
  bool allowParallelBranches = false; // OCR + table branch concurrently
  int tableBranchThreads = 2;         // intra-op threads for det/cls/struct/cell when parallel
  int recWorkers = 2;                 // predictor clone count for RecModel::recognizeMany
  int detHighResLimit = 1440;         // capped to 1280 on low-RAM machines
  int onednnCacheCapacity = 100;
};

inline HardwareProfile detectHardwareProfile() {
  HardwareProfile hp;

  int totalPhys = 0;
  int maxEffClass = -1;
  std::vector<int> effClasses;
  DWORD len = 0;
  GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
  if (len > 0) {
    std::vector<char> buf(len);
    if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                                         reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                                             buf.data()),
                                         &len)) {
      for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
          ++totalPhys;
          const int eff = (int)e->Processor.EfficiencyClass;
          effClasses.push_back(eff);
          if (eff > maxEffClass) maxEffClass = eff;
        }
        off += e->Size;
      }
    }
  }
  if (totalPhys <= 0) {
    const unsigned hw = std::thread::hardware_concurrency();
    totalPhys = (int)std::max(1u, hw / 2);
    hp.physicalCores = totalPhys;
    hp.perfCores = totalPhys;
  } else {
    hp.physicalCores = totalPhys;
    int pCount = 0;
    for (int eff : effClasses)
      if (eff == maxEffClass) ++pCount;
    hp.perfCores = pCount > 0 ? pCount : totalPhys;
  }

  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof(ms);
  if (GlobalMemoryStatusEx(&ms)) {
    hp.totalRamMB = (uint64_t)(ms.ullTotalPhys / (1024ULL * 1024ULL));
    hp.availRamMB = (uint64_t)(ms.ullAvailPhys / (1024ULL * 1024ULL));
  }

  hp.lowMemory = (hp.availRamMB > 0 && hp.availRamMB < 3072ULL);
  hp.highMemory = (hp.availRamMB >= 8192ULL);
  hp.allowParallelBranches = !hp.lowMemory && hp.physicalCores >= 4;

  // det/cell are memory-bandwidth bound past ~4 threads, and hybrid E-cores can stall
  // OpenMP barriers, so size intra-op threads from P-cores.
  if (hp.allowParallelBranches) {
    hp.tableBranchThreads = std::clamp(hp.perfCores / 2, 1, 4);
  } else {
    hp.tableBranchThreads = std::clamp(hp.perfCores, 1, 6);
  }

  // Scale RecModel predictor clones to both cores and available RAM (each clone owns
  // activation buffers while sharing weights).
  if (hp.lowMemory) {
    hp.recWorkers = std::clamp(hp.physicalCores, 1, 2);
    hp.detHighResLimit = 1280;
    hp.onednnCacheCapacity = 50;
  } else if (hp.highMemory) {
    hp.recWorkers = std::clamp(hp.physicalCores, 2, 12);
    hp.detHighResLimit = 1440;
    hp.onednnCacheCapacity = 200;
  } else {
    hp.recWorkers = std::clamp(hp.perfCores, 1, 4);
    hp.detHighResLimit = 1440;
    hp.onednnCacheCapacity = 100;
  }
  return hp;
}

// Physical core count. Hyperthreads do not help Paddle's OMP pool on the CPUs this
// targets (a 4-core/8-thread laptop), and oversubscribing it only adds contention.
inline int detectPhysicalCores() { return detectHardwareProfile().physicalCores; }

// Execution device preference for Paddle Inference (PP-OCR / SLANet / PP-LCNet / RT-DETR):
//   Auto: prefer CUDA GPU when both a GPU-enabled Paddle runtime and a CUDA device are
//         present, automatically falling back to CPU otherwise.
//   Gpu:  require CUDA GPU execution (fails with a clear error if unavailable).
//   Cpu:  force CPU execution (preserves exact Golden Test FP32 parity and CPU threading).
enum class PaddleDevice {
  Auto = 0,
  Gpu = 1,
  Cpu = 2,
};

// Probes the NVIDIA CUDA driver DLL dynamically (zero link-time CUDA SDK dependency)
// to verify at least one CUDA-capable GPU is present for `gpuId`.
inline bool cudaDriverDeviceAvailable(int gpuId = 0) {
  if (gpuId < 0) return false;
  static std::mutex probeMutex;
  std::lock_guard<std::mutex> lock(probeMutex);
  static bool probed = false;
  static int deviceCount = 0;
  if (!probed) {
    probed = true;
    HMODULE mod = LoadLibraryW(L"nvcuda.dll");
    if (mod) {
      using CuInitFn = int(__stdcall*)(unsigned int);
      using CuDevCountFn = int(__stdcall*)(int*);
      auto cuInit = reinterpret_cast<CuInitFn>(GetProcAddress(mod, "cuInit"));
      auto cuDeviceGetCount =
          reinterpret_cast<CuDevCountFn>(GetProcAddress(mod, "cuDeviceGetCount"));
      if (cuInit && cuDeviceGetCount && cuInit(0) == 0) {
        int count = 0;
        if (cuDeviceGetCount(&count) == 0 && count > 0) deviceCount = count;
      }
      FreeLibrary(mod);
    }
  }
  return gpuId < deviceCount;
}

// Inspects paddle_infer::GetVersion() to check whether the linked paddle_inference.dll
// was built with CUDA support (WITH_GPU: ON). Safe to call on CPU-only builds.
inline bool paddleCompiledWithGpu() {
  static std::mutex verMutex;
  std::lock_guard<std::mutex> lock(verMutex);
  static bool checked = false;
  static bool hasGpu = false;
  if (!checked) {
    checked = true;
    try {
      std::string ver = paddle_infer::GetVersion();
      for (char& c : ver) c = (char)std::tolower((unsigned char)c);
      const size_t pos = ver.find("with_gpu");
      if (pos != std::string::npos) {
        const size_t end = ver.find('\n', pos);
        const std::string line =
            ver.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        hasGpu = (line.find("on") != std::string::npos || line.find("true") != std::string::npos ||
                  line.find(": 1") != std::string::npos || line.find(":1") != std::string::npos);
      }
    } catch (...) {
      hasGpu = false;
    }
  }
  return hasGpu;
}

inline bool paddleGpuAvailable(int gpuId = 0) {
  return paddleCompiledWithGpu() && cudaDriverDeviceAvailable(gpuId);
}

// Per-model engine configuration. `enableOnednn` is opt-in per model so a model whose
// FP32 output drifts under oneDNN's reordered accumulation can be left on the reference
// path; threads = 0 means "use every physical core".
struct EngineOptions {
  int threads = 0;              // 0 = every physical core
  bool enableOnednn = false;
  int onednnCacheCapacity = 100;  // dynamic-shape primitives kept before re-JIT
  PaddleDevice device = PaddleDevice::Auto;
  int gpuId = 0;
  int gpuMemMB = 200;           // initial CUDA memory pool size (MB)
};

// Per-model engine settings, filled in by the recognizer.
struct ModelEngineOptions {
  EngineOptions det;
  EngineOptions rec;
  EngineOptions cls;
  EngineOptions structure;
  EngineOptions cell;
};

struct Tensor {
  std::vector<int> shape;
  std::vector<float> data;
  // Non-float outputs (e.g. RT-DETR's box-count) are kept as raw bytes plus their type.
  std::vector<char> raw;
  int dtype = 0;  // paddle_infer::DataType: 0 FLOAT32, 2 INT64, 3 INT32 ...
  int64_t numel() const {
    int64_t n = 1;
    for (int d : shape) n *= d;
    return n;
  }
};

class Engine {
 public:
  explicit Engine(const std::string& modelDir, EngineOptions opt = EngineOptions{}) {
    // Paddle reports a missing model as a raw JSON parse error, so fail with a
    // message that says which directory is missing. Existence is checked through the
    // wide API so a non-ASCII directory such as "E:\表\..." is not mistaken for a
    // missing one.
    const std::wstring dir = widenUtf8(modelDir);
    const std::wstring jsonPath = dir + L"\\inference.json";
    const std::wstring paramsPath = dir + L"\\inference.pdiparams";
    if (GetFileAttributesW(jsonPath.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(paramsPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
      throw std::runtime_error(
          "未找到模型文件：" + modelDir +
          "（请先运行 tools/fetch_models.py 下载模型，或在模型下拉框中选择已下载的模型）");
    }

    // Paddle opens these paths with the *process* code page, so they are converted to
    // CP_ACP rather than passed as UTF-8. With the app manifest active ACP is 65001
    // (UTF-8) and this is a no-op; on a system that ignores <activeCodePage> it is CP936
    // and the path still resolves.
    //
    // SetProgFile/SetParamsFile are used instead of the two-argument SetModel: that
    // overload probes the path itself and crashes (fastfail, not catchable) when the
    // path is non-ASCII in the ANSI code page. SetModelBuffer would avoid paths entirely
    // but segfaults in this Paddle build for PIR models.
    const std::string progFile = toActiveCodePage(jsonPath);
    const std::string paramsFile = toActiveCodePage(paramsPath);
    const int numThreads = opt.threads > 0 ? opt.threads : detectPhysicalCores();

    auto buildPredictor = [&](bool useGpu) -> std::shared_ptr<paddle_infer::Predictor> {
      paddle_infer::Config cfg;
      cfg.SetProgFile(progFile);
      cfg.SetParamsFile(paramsFile);
      if (useGpu) {
        cfg.EnableUseGpu(static_cast<uint64_t>(std::max(64, opt.gpuMemMB)),
                         std::max(0, opt.gpuId));
        cfg.DisableONEDNN();
      } else {
        cfg.DisableGpu();
        cfg.SetCpuMathLibraryNumThreads(numThreads);
        if (opt.enableOnednn) {
          cfg.EnableONEDNN();
          cfg.SetOnednnCacheCapacity(opt.onednnCacheCapacity);
        } else {
          cfg.DisableONEDNN();
        }
      }
      cfg.SwitchIrOptim(true);
      cfg.EnableNewIR(true);
      cfg.EnableNewExecutor(true);
      cfg.SetOptimizationLevel(3);
      cfg.DisableGlogInfo();
      // Paddle's PIR op registry is process-global and not thread-safe: two predictors
      // built at the same time abort with "Interface: id is already registered. inset
      // failed". Concurrent branches may each load a model, so construction is serialized.
      static std::mutex createMutex;
      std::lock_guard<std::mutex> lock(createMutex);
      return paddle_infer::CreatePredictor(cfg);
    };

    if (opt.device == PaddleDevice::Gpu) {
      if (!paddleCompiledWithGpu()) {
        throw std::runtime_error(
            "当前程序内置的是 CPU 版 Paddle Inference，无法启用 PP-OCR GPU（CUDA）模式。"
            "请替换为 CUDA GPU 版 paddle_inference 预编译包重新构建，或切换回 CPU / 自动模式。");
      }
      if (!cudaDriverDeviceAvailable(opt.gpuId)) {
        throw std::runtime_error(
            "未检测到可用的 NVIDIA CUDA GPU（设备 #" + std::to_string(opt.gpuId) +
            "），无法启用 PP-OCR GPU 模式。请检查显卡驱动，或切换回 CPU / 自动模式。");
      }
      pred_ = buildPredictor(true);
      if (!pred_)
        throw std::runtime_error("GPU（CUDA）模型加载失败：" + modelDir +
                                 "（请检查显存、CUDA/cuDNN 版本或切换回 CPU 模式）");
      usingGpu_ = true;
    } else if (opt.device == PaddleDevice::Auto && paddleGpuAvailable(opt.gpuId)) {
      try {
        pred_ = buildPredictor(true);
      } catch (...) {
        pred_.reset();
      }
      if (pred_) {
        usingGpu_ = true;
      } else {
        pred_ = buildPredictor(false);
        usingGpu_ = false;
      }
    } else {
      pred_ = buildPredictor(false);
      usingGpu_ = false;
    }
    // Paddle reports an unloadable model by returning nullptr (and logging), not by
    // throwing; without this check the next run() dereferences a null predictor.
    if (!pred_)
      throw std::runtime_error("模型加载失败：" + modelDir +
                               "（模型文件可能已损坏或与当前程序不兼容）");
  }

  // Runs the model. Output tensors are returned in GetOutputNames() order.
  std::vector<Tensor> run(const std::map<std::string, Tensor>& inputs) {
    for (const auto& kv : inputs) {
      auto t = pred_->GetInputHandle(kv.first);
      std::vector<int> shape(kv.second.shape.begin(), kv.second.shape.end());
      t->Reshape(shape);
      t->CopyFromCpu(kv.second.data.data());
    }
    if (!pred_->Run()) throw std::runtime_error("paddle Run() failed");
    std::vector<Tensor> out;
    for (const auto& name : pred_->GetOutputNames()) {
      auto t = pred_->GetOutputHandle(name);
      Tensor r;
      r.shape = t->shape();
      r.dtype = (int)t->type();
      int64_t n = t->shape().empty() ? 0 : numel(r.shape);
      if (r.dtype == 0) {  // FLOAT32
        r.data.resize((size_t)n);
        if (n) t->CopyToCpu(r.data.data());
      } else if (r.dtype == 1) {  // INT64
        r.raw.resize((size_t)n * 8);
        if (n) t->CopyToCpu(reinterpret_cast<int64_t*>(r.raw.data()));
      } else {  // INT32 / UINT8
        r.raw.resize((size_t)n * 4);
        if (n) t->CopyToCpu(reinterpret_cast<int32_t*>(r.raw.data()));
      }
      out.push_back(std::move(r));
    }
    return out;
  }

  Tensor runSingle(const Tensor& in) {
    auto names = pred_->GetInputNames();
    if (names.size() != 1) throw std::runtime_error("model expects != 1 input");
    return run({{names[0], in}}).front();
  }

  static int64_t numel(const std::vector<int>& shape) {
    int64_t n = 1;
    for (int d : shape) n *= d;
    return n;
  }

  // Shares the loaded model weights with this predictor and allocates its own activation
  // buffers, so several clones can run concurrently. The clone inherits this predictor's
  // intra-op thread count (Paddle exposes no per-predictor override), so the caller
  // splits the core budget when it constructs the original.
  Engine clone() const {
    Engine e(*this);
    e.pred_ = pred_->Clone();
    return e;
  }

  bool usingGpu() const { return usingGpu_; }

 private:
  std::shared_ptr<paddle_infer::Predictor> pred_;
  bool usingGpu_ = false;
};

}  // namespace tr
