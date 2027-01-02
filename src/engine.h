#pragma once
// Thin RAII wrapper around ONNX Runtime (CPU / DirectML / CUDA) with optional
// dynamically-loaded OpenVINO C API acceleration for conv-heavy CPU models (det/cell).
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma warning(push, 0)
#include <dxgi.h>
#include "onnxruntime_cxx_api.h"
#pragma warning(pop)

#include "runtime_check.h"
#include "win_path.h"

namespace tr {

// Snapshot of the host CPU and memory used to adapt concurrency, thread budgets,
// and high-resolution limits to the user's machine without changing model precision.
struct HardwareProfile {
  int physicalCores = 2;
  int logicalCores = 2;
  int perfCores = 2;       // P-cores on hybrid CPUs (EfficiencyClass == max); == physicalCores otherwise
  uint64_t totalRamMB = 0;
  uint64_t availRamMB = 0;

  bool lowMemory = false;             // < 3 GB available RAM: avoid concurrent peaks & swap
  bool highMemory = false;            // >= 8 GB available RAM: allow higher rec concurrency
  bool allowParallelBranches = false; // OCR + table branch concurrently
  int tableBranchThreads = 2;         // intra-op threads for det/cls/struct/cell when parallel
  int recWorkers = 2;                 // session clone count for RecModel::recognizeMany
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
  const unsigned hw = std::thread::hardware_concurrency();
  hp.logicalCores = (int)std::max(1u, hw);
  if (totalPhys <= 0) {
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

  hp.lowMemory = (hp.availRamMB > 0 && hp.availRamMB < 2048ULL);
  hp.highMemory = (hp.availRamMB >= 8192ULL);
  hp.allowParallelBranches = !hp.lowMemory && hp.physicalCores >= 4;
  hp.tableBranchThreads = std::clamp(hp.perfCores, 1, 8);
  hp.detHighResLimit = 1440;

  const bool hasSmt = hp.logicalCores > hp.physicalCores;
  if (hp.lowMemory) {
    hp.recWorkers = std::clamp(hp.physicalCores, 1, 2);
    hp.onednnCacheCapacity = 50;
  } else {
    const int smtTarget = hasSmt ? (hp.perfCores + hp.perfCores / 2) : hp.perfCores;
    const int maxWorkers = hp.highMemory ? 16 : 8;
    hp.recWorkers = std::clamp(std::max(hp.physicalCores, smtTarget), 2, maxWorkers);
    hp.onednnCacheCapacity = hp.highMemory ? 200 : 100;
  }
  return hp;
}

inline int detectPhysicalCores() { return detectHardwareProfile().physicalCores; }

// Execution device preference for OCR / table models (PP-OCR / SLANet / PP-LCNet / RT-DETR):
//   Auto: prefer CUDA GPU when both the CUDA EP DLL and a CUDA device are present,
//         otherwise use the CPU hybrid path (OpenVINO FP32 for det/cell + ORT CPU EP).
//   Gpu:  use CUDA EP (NVIDIA) or DirectML EP (NVIDIA / AMD / Intel GPU).
//   Cpu:  force CPU execution (preserves exact Golden Test FP32 parity).
enum class PaddleDevice {
  Auto = 0,
  Gpu = 1,
  Cpu = 2,
};

namespace detail {

inline std::wstring exeDirPath() {
  std::wstring path(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
    if (n == 0) return L"";
    if (n < path.size()) {
      path.resize(n);
      break;
    }
    path.resize(path.size() * 2);
  }
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"" : path.substr(0, slash);
}

inline bool fileExistsNearExe(const wchar_t* name) {
  const std::wstring dir = exeDirPath();
  if (dir.empty()) return false;
  return GetFileAttributesW((dir + L"\\" + name).c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline Ort::Env& sharedOrtEnv() {
  static Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "Snap2Excel-PP");
  return env;
}

// First entry of OrtDmlApi (matches dml_provider_factory.h without pulling in <DirectML.h>).
struct OrtDmlApiPartial {
  OrtStatus*(ORT_API_CALL* SessionOptionsAppendExecutionProvider_DML)(OrtSessionOptions* options,
                                                                      int device_id);
};

inline const OrtDmlApiPartial* getOrtDmlApi() {
  static std::mutex m;
  std::lock_guard<std::mutex> lock(m);
  static bool probed = false;
  static const OrtDmlApiPartial* api = nullptr;
  if (!probed) {
    probed = true;
    const void* raw = nullptr;
    OrtStatus* st = Ort::GetApi().GetExecutionProviderApi("DML", ORT_API_VERSION, &raw);
    if (st) {
      Ort::GetApi().ReleaseStatus(st);
    } else if (raw) {
      api = reinterpret_cast<const OrtDmlApiPartial*>(raw);
    }
  }
  return api;
}

// Minimal dynamically-loaded OpenVINO C API bindings (zero link-time dependency).
// Used on CPU for conv-heavy models (det, cell) where OpenVINO FP32 is 2x-3.8x faster
// than ORT CPU EP on both Intel and AMD x86-64 CPUs.
struct OvShape {
  int64_t rank;
  int64_t* dims;
};

struct OvAvailableDevices {
  char** devices;
  size_t size;
};

struct OvDimension {
  int64_t min;
  int64_t max;
};

struct OvPartialShape {
  OvDimension rank;
  OvDimension* dims;
};

struct OvCoreOpaque;
struct OvModelOpaque;
struct OvCompiledModelOpaque;
struct OvInferRequestOpaque;
struct OvTensorOpaque;
struct OvOutputConstPortOpaque;

struct OpenVinoApi {
  using Status = int;
  static constexpr Status kOk = 0;
  static constexpr int kElemF32 = 4;   // ov_element_type_e::F32
  static constexpr int kElemI32 = 9;   // ov_element_type_e::I32
  static constexpr int kElemI64 = 10;  // ov_element_type_e::I64

  using CoreCreateFn = Status(__cdecl*)(OvCoreOpaque**);
  using CoreFreeFn = void(__cdecl*)(OvCoreOpaque*);
  using CompileFileUniFn = Status(__cdecl*)(const OvCoreOpaque*, const wchar_t*, const char*,
                                            size_t, OvCompiledModelOpaque**, ...);
  using CompiledFreeFn = void(__cdecl*)(OvCompiledModelOpaque*);
  using CompiledInputsSizeFn = Status(__cdecl*)(const OvCompiledModelOpaque*, size_t*);
  using CompiledInputByIdxFn = Status(__cdecl*)(const OvCompiledModelOpaque*, size_t,
                                                OvOutputConstPortOpaque**);
  using CompiledOutputsSizeFn = Status(__cdecl*)(const OvCompiledModelOpaque*, size_t*);
  using CompiledOutputByIdxFn = Status(__cdecl*)(const OvCompiledModelOpaque*, size_t,
                                                 OvOutputConstPortOpaque**);
  using CompiledCreateReqFn = Status(__cdecl*)(const OvCompiledModelOpaque*,
                                               OvInferRequestOpaque**);
  using PortGetNameFn = Status(__cdecl*)(const OvOutputConstPortOpaque*, char**);
  using PortFreeFn = void(__cdecl*)(OvOutputConstPortOpaque*);
  using FreeStrFn = void(__cdecl*)(const char*);
  using ReqFreeFn = void(__cdecl*)(OvInferRequestOpaque*);
  using ReqSetInByIdxFn = Status(__cdecl*)(OvInferRequestOpaque*, size_t, const OvTensorOpaque*);
  using ReqGetOutByIdxFn = Status(__cdecl*)(const OvInferRequestOpaque*, size_t, OvTensorOpaque**);
  using ReqInferFn = Status(__cdecl*)(OvInferRequestOpaque*);
  using TensorCreateHostFn = Status(__cdecl*)(int, OvShape, void*, OvTensorOpaque**);
  using TensorGetShapeFn = Status(__cdecl*)(const OvTensorOpaque*, OvShape*);
  using TensorGetElemFn = Status(__cdecl*)(const OvTensorOpaque*, int*);
  using TensorDataFn = Status(__cdecl*)(const OvTensorOpaque*, void**);
  using TensorFreeFn = void(__cdecl*)(OvTensorOpaque*);
  using ShapeCreateFn = Status(__cdecl*)(int64_t, const int64_t*, OvShape*);
  using ShapeFreeFn = Status(__cdecl*)(OvShape*);
  using CoreGetAvailDevsFn = Status(__cdecl*)(const OvCoreOpaque*, OvAvailableDevices*);
  using AvailDevsFreeFn = void(__cdecl*)(OvAvailableDevices*);
  using CoreGetPropertyFn = Status(__cdecl*)(const OvCoreOpaque*, const char*, const char*, char**);
  using CoreReadModelUniFn = Status(__cdecl*)(const OvCoreOpaque*, const wchar_t*, const wchar_t*,
                                              OvModelOpaque**);
  using ModelReshapeSingleFn = Status(__cdecl*)(const OvModelOpaque*, OvPartialShape);
  using ModelFreeFn = void(__cdecl*)(OvModelOpaque*);
  using CoreCompileModelFn = Status(__cdecl*)(const OvCoreOpaque*, const OvModelOpaque*, const char*,
                                              size_t, OvCompiledModelOpaque**, ...);
  using PartialShapeStaticFn = Status(__cdecl*)(int64_t, const int64_t*, OvPartialShape*);
  using PartialShapeFreeFn = void(__cdecl*)(OvPartialShape*);

  HMODULE dll = nullptr;
  HMODULE openclDll = nullptr;
  OvCoreOpaque* core = nullptr;
  bool ready = false;
  bool gpuProbed = false;
  bool gpuAvailable = false;
  bool gpuIsIntegrated = false;
  std::mutex gpuProbeMutex;
  std::wstring exeDir;
  std::string cacheDirUtf8;

  CoreCreateFn coreCreate = nullptr;
  CoreFreeFn coreFree = nullptr;
  CompileFileUniFn compileFileUni = nullptr;
  CompiledFreeFn compiledFree = nullptr;
  CompiledInputsSizeFn compiledInputsSize = nullptr;
  CompiledInputByIdxFn compiledInputByIdx = nullptr;
  CompiledOutputsSizeFn compiledOutputsSize = nullptr;
  CompiledOutputByIdxFn compiledOutputByIdx = nullptr;
  CompiledCreateReqFn compiledCreateReq = nullptr;
  PortGetNameFn portGetName = nullptr;
  PortFreeFn portFree = nullptr;
  FreeStrFn freeStr = nullptr;
  ReqFreeFn reqFree = nullptr;
  ReqSetInByIdxFn reqSetInByIdx = nullptr;
  ReqGetOutByIdxFn reqGetOutByIdx = nullptr;
  ReqInferFn reqInfer = nullptr;
  TensorCreateHostFn tensorCreateHost = nullptr;
  TensorGetShapeFn tensorGetShape = nullptr;
  TensorGetElemFn tensorGetElem = nullptr;
  TensorDataFn tensorData = nullptr;
  TensorFreeFn tensorFree = nullptr;
  ShapeCreateFn shapeCreate = nullptr;
  ShapeFreeFn shapeFree = nullptr;
  CoreGetAvailDevsFn coreGetAvailDevs = nullptr;
  AvailDevsFreeFn availDevsFree = nullptr;
  CoreGetPropertyFn coreGetProperty = nullptr;
  CoreReadModelUniFn coreReadModelUni = nullptr;
  ModelReshapeSingleFn modelReshapeSingle = nullptr;
  ModelFreeFn modelFree = nullptr;
  CoreCompileModelFn coreCompileModel = nullptr;
  PartialShapeStaticFn partialShapeStatic = nullptr;
  PartialShapeFreeFn partialShapeFree = nullptr;

  static OpenVinoApi& instance() {
    static OpenVinoApi api;
    return api;
  }

  void ensureGpuProbed() {
    std::lock_guard<std::mutex> lock(gpuProbeMutex);
    if (gpuProbed) return;
    gpuProbed = true;
    if (!ready || !core || !coreGetAvailDevs || !availDevsFree ||
        !fileExistsNearExe(L"openvino_intel_gpu_plugin.dll")) {
      return;
    }
    DWORD prevErrMode = 0;
    const bool errModeSet =
        SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevErrMode) != 0;
    struct ErrModeGuard {
      DWORD prev;
      bool active;
      ~ErrModeGuard() {
        if (active) SetThreadErrorMode(prev, nullptr);
      }
    } errModeGuard{prevErrMode, errModeSet};

    // Pre-load our bundled Khronos OpenCL 3.0 ICD loader next to the exe when present
    // so machines with a newer GPU driver but an outdated System32\OpenCL.dll can still
    // use OpenVINO Intel GPU. Probed lazily so pure-CPU runs never initialize OpenCL drivers.
    HMODULE hOpenCl = nullptr;
    const std::wstring localOpenCl = exeDir.empty() ? std::wstring() : exeDir + L"\\OpenCL.dll";
    if (!localOpenCl.empty() &&
        GetFileAttributesW(localOpenCl.c_str()) != INVALID_FILE_ATTRIBUTES) {
      hOpenCl = LoadLibraryExW(localOpenCl.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                   LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }
    if (!hOpenCl) {
      hOpenCl = LoadLibraryExW(L"OpenCL.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (hOpenCl && GetProcAddress(hOpenCl, "clCreateBufferWithProperties") != nullptr) {
      openclDll = hOpenCl;
      OvAvailableDevices devs{};
      if (coreGetAvailDevs(core, &devs) == kOk) {
        for (size_t i = 0; i < devs.size; ++i) {
          if (devs.devices && devs.devices[i] && std::strncmp(devs.devices[i], "GPU", 3) == 0) {
            gpuAvailable = true;
            break;
          }
        }
        availDevsFree(&devs);
      }
      if (gpuAvailable && coreGetProperty) {
        char* devType = nullptr;
        if (coreGetProperty(core, "GPU", "DEVICE_TYPE", &devType) == kOk && devType) {
          gpuIsIntegrated = (std::strcmp(devType, "integrated") == 0);
          freeStr(devType);
        }
      }
    } else if (hOpenCl) {
      FreeLibrary(hOpenCl);
    }
  }

 private:
  OpenVinoApi() {
    DWORD prevErrMode = 0;
    const bool errModeSet =
        SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevErrMode) != 0;
    struct ErrModeGuard {
      DWORD prev;
      bool active;
      ~ErrModeGuard() {
        if (active) SetThreadErrorMode(prev, nullptr);
      }
    } errModeGuard{prevErrMode, errModeSet};

    exeDir = exeDirPath();
    const std::wstring path =
        exeDir.empty() ? std::wstring(L"openvino_c.dll") : exeDir + L"\\openvino_c.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    dll = LoadLibraryExW(path.c_str(), nullptr,
                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) return;

    auto load = [&](auto& fn, const char* name) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
      return fn != nullptr;
    };
    const bool ok =
        load(coreCreate, "ov_core_create") &&
        load(coreFree, "ov_core_free") &&
        load(compileFileUni, "ov_core_compile_model_from_file_unicode") &&
        load(compiledFree, "ov_compiled_model_free") &&
        load(compiledInputsSize, "ov_compiled_model_inputs_size") &&
        load(compiledInputByIdx, "ov_compiled_model_input_by_index") &&
        load(compiledOutputsSize, "ov_compiled_model_outputs_size") &&
        load(compiledOutputByIdx, "ov_compiled_model_output_by_index") &&
        load(compiledCreateReq, "ov_compiled_model_create_infer_request") &&
        load(portGetName, "ov_port_get_any_name") &&
        load(portFree, "ov_output_const_port_free") &&
        load(freeStr, "ov_free") &&
        load(reqFree, "ov_infer_request_free") &&
        load(reqSetInByIdx, "ov_infer_request_set_input_tensor_by_index") &&
        load(reqGetOutByIdx, "ov_infer_request_get_output_tensor_by_index") &&
        load(reqInfer, "ov_infer_request_infer") &&
        load(tensorCreateHost, "ov_tensor_create_from_host_ptr") &&
        load(tensorGetShape, "ov_tensor_get_shape") &&
        load(tensorGetElem, "ov_tensor_get_element_type") &&
        load(tensorData, "ov_tensor_data") &&
        load(tensorFree, "ov_tensor_free") &&
        load(shapeCreate, "ov_shape_create") &&
        load(shapeFree, "ov_shape_free");
    if (!ok) return;
    load(coreGetAvailDevs, "ov_core_get_available_devices");
    load(availDevsFree, "ov_available_devices_free");
    load(coreGetProperty, "ov_core_get_property");
    load(coreReadModelUni, "ov_core_read_model_unicode");
    load(modelReshapeSingle, "ov_model_reshape_single_input");
    load(modelFree, "ov_model_free");
    load(coreCompileModel, "ov_core_compile_model");
    load(partialShapeStatic, "ov_partial_shape_create_static");
    load(partialShapeFree, "ov_partial_shape_free");
    if (coreCreate(&core) == kOk && core != nullptr) {
      ready = true;
      if (!exeDir.empty()) {
        const std::wstring cdir = exeDir + L"\\ov_cache";
        CreateDirectoryW(cdir.c_str(), nullptr);
        cacheDirUtf8 = narrowUtf8(cdir);
      }
    }
  }
};

struct OvModelHolder {
  OvCompiledModelOpaque* compiled = nullptr;
  OvInferRequestOpaque* req = nullptr;
  ~OvModelHolder() {
    auto& ov = OpenVinoApi::instance();
    if (req) ov.reqFree(req);
    if (compiled) ov.compiledFree(compiled);
  }
};

// SEH-safe wrappers around OpenVINO CPU plugin calls so hardware faults inside
// openvino_intel_cpu_plugin.dll (e.g. 0xc0000094 divide-by-zero on unusual CPUID
// topologies) trigger an automatic fallback to ONNX Runtime CPU instead of crashing.
// Kept free of C++ objects with destructors so MSVC allows __try/__except.
inline OpenVinoApi::Status ovCompileCpuChecked(OpenVinoApi::CompileFileUniFn fn,
                                               const OvCoreOpaque* core,
                                               const wchar_t* onnxPath,
                                               const char* precHint,
                                               const char* thrStr,
                                               OvCompiledModelOpaque** compiled,
                                               DWORD* sehException) {
  *sehException = 0;
  __try {
    return fn(core, onnxPath, "CPU", 10, compiled,
              "INFERENCE_PRECISION_HINT", precHint,
              "INFERENCE_NUM_THREADS", thrStr,
              "NUM_STREAMS", "1",
              "CPU_RUNTIME_CACHE_CAPACITY", "0",
              "ENABLE_MMAP", "YES");
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *sehException = GetExceptionCode();
    *compiled = nullptr;
    return -1;
  }
}

inline OpenVinoApi::Status ovCreateReqChecked(OpenVinoApi::CompiledCreateReqFn fn,
                                              const OvCompiledModelOpaque* compiled,
                                              OvInferRequestOpaque** req,
                                              DWORD* sehException) {
  *sehException = 0;
  __try {
    return fn(compiled, req);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *sehException = GetExceptionCode();
    *req = nullptr;
    return -1;
  }
}

inline OpenVinoApi::Status ovInferChecked(OpenVinoApi::ReqInferFn fn,
                                          OvInferRequestOpaque* req,
                                          DWORD* sehException) {
  *sehException = 0;
  __try {
    return fn(req);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *sehException = GetExceptionCode();
    return -1;
  }
}

}  // namespace detail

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

inline std::atomic<bool>& ortCudaRuntimeFaulted() {
  static std::atomic<bool> faulted{false};
  return faulted;
}

inline std::atomic<bool>& ortDmlRuntimeFaulted() {
  static std::atomic<bool> faulted{false};
  return faulted;
}

inline std::atomic<bool>& ovCpuRuntimeFaulted() {
  static std::atomic<bool> faulted{false};
  return faulted;
}

inline std::string envOcrBackendOverride() {
  static const std::string val = []() {
    const char* env = std::getenv("SNAP2EXCEL_OCR_BACKEND");
    if (!env || !*env) return std::string();
    std::string s(env);
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
  }();
  return val;
}

struct DxgiGpuInfo {
  bool hasHardwareGpu = false;
  bool isAmd = false;
  bool isIntel = false;
  bool isNvidia = false;
  bool isIntegrated = false;
  int preferredAdapterIndex = 0;
  uint32_t vendorId = 0;
  uint64_t dedicatedVramMB = 0;
  uint64_t sharedSysMemMB = 0;
  std::string description;
};

// Dynamically probes DXGI hardware adapters (zero link-time dxgi.lib dependency) so DirectML
// can detect AMD / Intel / NVIDIA GPUs, skip Microsoft WARP software renderers, and distinguish
// integrated GPUs (e.g. Ryzen 4750U Vega 7 UMA) from discrete GPUs.
inline DxgiGpuInfo probeDxgiGpu(int requestedGpuId = 0) {
  struct AdapterEntry {
    int index = 0;
    uint32_t vendorId = 0;
    uint64_t dedicatedMB = 0;
    uint64_t sharedMB = 0;
    bool isIntegrated = false;
    std::string description;
  };
  static std::mutex probeMutex;
  static bool probed = false;
  static std::vector<AdapterEntry> hwAdapters;

  std::lock_guard<std::mutex> lock(probeMutex);
  if (!probed) {
    probed = true;
    HMODULE hDxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hDxgi) {
      using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
      auto createFactory1 =
          reinterpret_cast<CreateFactory1Fn>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
      if (createFactory1) {
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(createFactory1(__uuidof(IDXGIFactory1),
                                     reinterpret_cast<void**>(&factory))) &&
            factory) {
          for (UINT idx = 0;; ++idx) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(idx, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
              const bool isSoftware =
                  ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) || (desc.VendorId == 0x1414u);
              if (!isSoftware) {
                AdapterEntry e;
                e.index = (int)idx;
                e.vendorId = desc.VendorId;
                e.dedicatedMB = (uint64_t)(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
                e.sharedMB = (uint64_t)(desc.SharedSystemMemory / (1024ULL * 1024ULL));
                // Integrated GPUs (e.g. AMD Ryzen Vega / Intel Iris Xe) report <= 1.5 GB dedicated
                // UMA carve-out with much larger shared system memory.
                e.isIntegrated =
                    (e.dedicatedMB <= 1536ULL) && (e.sharedMB >= e.dedicatedMB * 2ULL);
                e.description = narrowUtf8(desc.Description);
                hwAdapters.push_back(std::move(e));
              }
            }
            adapter->Release();
          }
          factory->Release();
        }
      }
      FreeLibrary(hDxgi);
    }
  }

  DxgiGpuInfo info;
  if (hwAdapters.empty()) return info;

  const AdapterEntry* chosen = nullptr;
  if (requestedGpuId > 0) {
    for (const auto& a : hwAdapters) {
      if (a.index == requestedGpuId) {
        chosen = &a;
        break;
      }
    }
    if (!chosen) return info;
  } else {
    // Prefer discrete GPU with largest dedicated VRAM when multiple hardware adapters exist;
    // on single-iGPU laptops (e.g. 4750U + Vega 7), this selects adapter 0 directly.
    chosen = &hwAdapters.front();
    for (const auto& a : hwAdapters) {
      if (a.dedicatedMB > chosen->dedicatedMB) chosen = &a;
    }
  }

  info.hasHardwareGpu = true;
  info.preferredAdapterIndex = chosen->index;
  info.vendorId = chosen->vendorId;
  info.isAmd = (chosen->vendorId == 0x1002u);
  info.isNvidia = (chosen->vendorId == 0x10DEu);
  info.isIntel = (chosen->vendorId == 0x8086u);
  info.isIntegrated = chosen->isIntegrated;
  info.dedicatedVramMB = chosen->dedicatedMB;
  info.sharedSysMemMB = chosen->sharedMB;
  info.description = chosen->description;
  return info;
}

inline bool ortCudaEpAvailable(int gpuId = 0) {
  const std::string ov = envOcrBackendOverride();
  if (ov == "dml" || ov == "directml" || ov == "openvino" || ov == "cpu") return false;
  return !ortCudaRuntimeFaulted().load(std::memory_order_relaxed) &&
         detail::fileExistsNearExe(L"onnxruntime_providers_cuda.dll") &&
         cudaDriverDeviceAvailable(gpuId);
}

inline bool ortDmlEpAvailable() {
  const std::string ov = envOcrBackendOverride();
  if (ov == "cpu" || ov == "openvino" || ov == "cuda") return false;
  return !ortDmlRuntimeFaulted().load(std::memory_order_relaxed) &&
         detail::getOrtDmlApi() != nullptr &&
         (detail::fileExistsNearExe(L"DirectML.dll") ||
          GetModuleHandleW(L"DirectML.dll") != nullptr);
}

inline bool ortDmlHardwareGpuAvailable(int gpuId = 0) {
  return ortDmlEpAvailable() && probeDxgiGpu(gpuId).hasHardwareGpu;
}

inline bool ortDmlGpuIsIntegrated(int gpuId = 0) {
  return probeDxgiGpu(gpuId).isIntegrated;
}

inline bool openVinoGpuAvailable() {
  const std::string ov = envOcrBackendOverride();
  if (ov == "dml" || ov == "directml" || ov == "cpu" || ov == "cuda") return false;
  if (!detail::fileExistsNearExe(L"openvino_intel_gpu_plugin.dll")) return false;
  auto& api = detail::OpenVinoApi::instance();
  api.ensureGpuProbed();
  return api.gpuAvailable;
}

inline bool openVinoGpuIsIntegrated() {
  if (!openVinoGpuAvailable()) return false;
  return detail::OpenVinoApi::instance().gpuIsIntegrated;
}

// Compatibility name kept for recognizer.cpp / gui.cpp callers: true when the bundled
// runtime supports GPU execution (CUDA EP, OpenVINO Intel GPU, or DirectML EP).
inline bool paddleCompiledWithGpu() {
  return detail::fileExistsNearExe(L"onnxruntime_providers_cuda.dll") ||
         openVinoGpuAvailable() || ortDmlEpAvailable();
}

// Compatibility name: true when a CUDA GPU, OpenVINO Intel GPU, or DirectML hardware GPU is ready.
inline bool paddleGpuAvailable(int gpuId = 0) {
  return ortCudaEpAvailable(gpuId) || openVinoGpuAvailable() || ortDmlHardwareGpuAvailable(gpuId);
}

// Per-model engine configuration. `enableOnednn` opts a model (det/cell) into the
// OpenVINO FP32 CPU path when openvino_c.dll is present alongside the exe.
struct EngineOptions {
  int threads = 0;              // 0 = every physical core
  bool enableOnednn = false;    // true on det/cell -> prefer OpenVINO FP32 on CPU
  int onednnCacheCapacity = 100;
  PaddleDevice device = PaddleDevice::Auto;
  int gpuId = 0;
  int gpuMemMB = 200;
  // Optional static input shape (e.g. {16, 3, 48, 320}) for OpenVINO GPU fast-path.
  std::vector<int64_t> staticInputShape;
};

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
  int dtype = 0;  // 0 FLOAT32, 1 INT64, 2 INT32
  int64_t numel() const {
    int64_t n = 1;
    for (int d : shape) n *= d;
    return n;
  }
};

class Engine {
 public:
  explicit Engine(const std::string& modelDir, EngineOptions opt = EngineOptions{})
      : opt_(opt) {
    const std::wstring dir = widenUtf8(modelDir);
    const bool directOnnx =
        dir.size() >= 5 && _wcsicmp(dir.c_str() + dir.size() - 5, L".onnx") == 0;
    onnxPath_ = directOnnx ? dir : (dir + L"\\model.onnx");
    if (GetFileAttributesW(onnxPath_.c_str()) == INVALID_FILE_ATTRIBUTES) {
      throw std::runtime_error(
          "未找到 ONNX 模型文件：" + (directOnnx ? modelDir : (modelDir + "\\model.onnx")) +
          "（请先运行 tools/export_onnx.py 导出模型，或重新下载新版模型）");
    }

    const int numThreads = opt.threads > 0 ? opt.threads : detectPhysicalCores();
    const bool isSpecialOrtOnly =
        onnxPath_.find(L"LaMa") != std::wstring::npos ||
        onnxPath_.find(L"FormulaNet") != std::wstring::npos ||
        onnxPath_.find(L"DocLayoutV") != std::wstring::npos ||
        onnxPath_.find(L"RealESRGAN") != std::wstring::npos ||
        onnxPath_.find(L"textline_ori") != std::wstring::npos;

    auto buildOpenVinoIntelGpu = [&]() {
      // Intel iGPU / Arc via OpenVINO GPU plugin + disk kernel cache (avoids DirectML's
      // slow DX12 shader recompilation on Intel drivers). Route each model to its fastest
      // lossless backend so CPU and Intel GPU run heterogeneously without stalling:
      //   - RT-DETR cell_det (static 640x640): OpenVINO GPU FP32 (lossless, ~9x faster warm load,
      //     faster infer, single static cache entry, runs in true CPU+iGPU parallel with det)
      //   - PP-OCR det (dynamic HxW): OpenVINO CPU FP32 (faster & runs parallel with GPU cell)
      //   - PP-OCR rec (dynamic width): ORT CPU multi-worker (avoids per-width GPU kernel
      //     recompilation stalls and preserves exact Golden character parity)
      //   - SLANet / SLANeXt (Loop-17) / table_cls (1.8ms) / LaMa / FormulaNet / DocLayoutV4: ORT CPU
      const bool isSlaNet = onnxPath_.find(L"SLANet") != std::wstring::npos ||
                            onnxPath_.find(L"SLANeXt") != std::wstring::npos;
      const bool isCls = onnxPath_.find(L"table_cls") != std::wstring::npos ||
                         onnxPath_.find(L"textline_ori") != std::wstring::npos;
      const bool isCell = onnxPath_.find(L"cell_det") != std::wstring::npos;
      const bool isDet = !isCell && (onnxPath_.find(L"_det\\") != std::wstring::npos ||
                                     onnxPath_.find(L"_det/") != std::wstring::npos);
      const bool isRec = onnxPath_.find(L"_rec\\") != std::wstring::npos ||
                         onnxPath_.find(L"_rec/") != std::wstring::npos;
      if (isSpecialOrtOnly) {
        session_ = buildOrtSession(numThreads, false, false);
        usingGpu_ = false;
        return;
      }
      if (!opt.staticInputShape.empty()) {
        if (tryBuildOpenVino(numThreads, true, "f16")) {
          usingGpu_ = true;
          return;
        }
      } else if (isCell) {
        // On integrated Intel GPUs (unified system RAM), dynamic RT-DETR-L on OpenCL pins
        // ~470+ MB of shared RAM and is slower than ORT CPU MLAS (~1.75s load+infer, 187 MB).
        // Reserve OpenVINO GPU cell_det for discrete Intel Arc GPUs or explicit GPU mode.
        if ((opt.device == PaddleDevice::Gpu || !openVinoGpuIsIntegrated()) &&
            tryBuildOpenVino(numThreads, true, "f32")) {
          usingGpu_ = true;
          return;
        }
      } else if (isDet) {
        if (tryBuildOpenVino(numThreads, false, "f32")) {
          usingGpu_ = false;
          return;
        }
      } else if (!isRec && !isSlaNet && !isCls) {
        if (tryBuildOpenVino(numThreads, true, "f32")) {
          usingGpu_ = true;
          return;
        }
      }
      session_ = buildOrtSession(numThreads, false, false);
      usingGpu_ = false;
    };

    auto tryBuildDirectMl = [&](bool allowStaticAndDynamic) {
      // Keep models that either trigger DirectML numerical/operator bugs or severe D3D12
      // shader-compile stalls on fast, lossless CPU:
      //   - PP-OCR rec (_rec): DirectML miscomputes SVTR attention/Reshape ops (corrupting cells)
      //   - RT-DETR cell_det: 2200+ Constants / 370+ Reshapes cause ~40-50s cold HLSL compile stalls
      //   - SLANet / SLANeXt: Loop-17 autoregressive decoder triggers per-step CPU<->D3D12 syncs
      //   - table_cls: ~1.8ms tiny classifier (faster on CPU than D3D12 init)
      // Pure CNN models (PP-OCR det, layout_det, doc_ori) run cleanly on DirectML (AMD/Intel/NVIDIA)
      // while 4750U / multi-core CPUs handle rec/cell/structure in true heterogeneous CPU+GPU mode.
      const bool isSlaNet = onnxPath_.find(L"SLANet") != std::wstring::npos ||
                            onnxPath_.find(L"SLANeXt") != std::wstring::npos;
      const bool isCls = onnxPath_.find(L"table_cls") != std::wstring::npos ||
                         onnxPath_.find(L"textline_ori") != std::wstring::npos;
      const bool isCell = onnxPath_.find(L"cell_det") != std::wstring::npos;
      const bool isRec = onnxPath_.find(L"_rec\\") != std::wstring::npos ||
                         onnxPath_.find(L"_rec/") != std::wstring::npos;
      if (isSlaNet || isCls || isRec || isCell || isSpecialOrtOnly) {
        if (isCell && opt.enableOnednn && tryBuildOpenVino(numThreads, false, "f32")) {
          usingGpu_ = false;
          usingDml_ = false;
          return;
        }
        session_ = buildOrtSession(numThreads, false, false);
        usingGpu_ = false;
        usingDml_ = false;
        return;
      }
      if (!allowStaticAndDynamic && opt.staticInputShape.empty()) {
        return;
      }
      try {
        session_ = buildOrtSession(numThreads, false, true);
        usingGpu_ = true;
        usingDml_ = true;
      } catch (...) {
        ortDmlRuntimeFaulted().store(true, std::memory_order_relaxed);
        session_.reset();
        usingGpu_ = false;
        usingDml_ = false;
      }
    };

    if (opt.device == PaddleDevice::Gpu) {
      if (ortCudaEpAvailable(opt.gpuId)) {
        try {
          session_ = buildOrtSession(numThreads, true, false);
          usingGpu_ = true;
          usingCuda_ = true;
        } catch (...) {
          ortCudaRuntimeFaulted().store(true, std::memory_order_relaxed);
          session_.reset();
          usingGpu_ = false;
          usingCuda_ = false;
        }
      }
      if (!session_ && !ov_) {
        if (openVinoGpuAvailable()) {
          buildOpenVinoIntelGpu();
        } else if (ortDmlHardwareGpuAvailable(opt.gpuId)) {
          tryBuildDirectMl(/*allowStaticAndDynamic=*/true);
        } else {
          throw std::runtime_error(
              "未检测到可用的 GPU 推理后端（需要 CUDA EP、OpenVINO Intel GPU 或支持 DirectML 的硬件显卡）。"
              "请检查显卡驱动与程序目录 DLL，或切换回 CPU / 自动模式。");
        }
      }
    } else if (opt.device == PaddleDevice::Auto) {
      if (ortCudaEpAvailable(opt.gpuId)) {
        try {
          session_ = buildOrtSession(numThreads, true, false);
          usingGpu_ = true;
          usingCuda_ = true;
        } catch (...) {
          ortCudaRuntimeFaulted().store(true, std::memory_order_relaxed);
          session_.reset();
          usingGpu_ = false;
          usingCuda_ = false;
        }
      } else {
        // Avoid probing/loading GPU drivers in Auto mode unless a static-shape GPU fast-path
        // (RecModel >= 96 boxes on Intel OpenVINO GPU, or 2D-tiled DetModel on OpenVINO/DirectML)
        // asks for it; dynamic models (det, cell_det, table_cls, SLANet) stay on fast low-RAM CPU.
        const bool wantsStaticGpu = !opt.staticInputShape.empty();
        if (wantsStaticGpu && openVinoGpuAvailable()) {
          buildOpenVinoIntelGpu();
        } else if (wantsStaticGpu && ortDmlHardwareGpuAvailable(opt.gpuId)) {
          tryBuildDirectMl(/*allowStaticAndDynamic=*/false);
        }
      }
    }

    if (!session_ && !ov_) {
      if (!isSpecialOrtOnly && opt.enableOnednn && tryBuildOpenVino(numThreads, false, "f32")) {
        usingGpu_ = false;
        return;
      }
      session_ = buildOrtSession(numThreads, false, false);
      usingGpu_ = false;
    }

    if (ov_) return;

    if (!session_) {
      throw std::runtime_error("模型加载失败：" + modelDir +
                               "（ONNX 模型文件可能已损坏或与当前运行时不兼容）");
    }

    Ort::AllocatorWithDefaultOptions alloc;
    const size_t nIn = session_->GetInputCount();
    const size_t nOut = session_->GetOutputCount();
    inputNames_.reserve(nIn);
    outputNames_.reserve(nOut);
    for (size_t i = 0; i < nIn; ++i) {
      auto name = session_->GetInputNameAllocated(i, alloc);
      inputNames_.emplace_back(name.get());
    }
    for (size_t i = 0; i < nOut; ++i) {
      auto name = session_->GetOutputNameAllocated(i, alloc);
      outputNames_.emplace_back(name.get());
    }
  }

  std::vector<Tensor> run(const std::map<std::string, Tensor>& inputs) {
    if (ov_) return runOpenVino(inputs);

    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<const char*> inNames;
    std::vector<Ort::Value> inVals;
    std::vector<std::vector<int64_t>> inShapes;
    inNames.reserve(inputs.size());
    inVals.reserve(inputs.size());
    inShapes.reserve(inputs.size());

    for (const auto& kv : inputs) {
      inNames.push_back(kv.first.c_str());
      inShapes.emplace_back(kv.second.shape.begin(), kv.second.shape.end());
      const auto& shp = inShapes.back();
      if (kv.second.dtype == 1) {
        const size_t n = kv.second.raw.size() / sizeof(int64_t);
        inVals.push_back(Ort::Value::CreateTensor<int64_t>(
            memInfo, reinterpret_cast<int64_t*>(const_cast<char*>(kv.second.raw.data())), n,
            shp.data(), shp.size()));
      } else if (kv.second.dtype == 2) {
        const size_t n = kv.second.raw.size() / sizeof(int32_t);
        inVals.push_back(Ort::Value::CreateTensor<int32_t>(
            memInfo, reinterpret_cast<int32_t*>(const_cast<char*>(kv.second.raw.data())), n,
            shp.data(), shp.size()));
      } else {
        inVals.push_back(Ort::Value::CreateTensor<float>(
            memInfo, const_cast<float*>(kv.second.data.data()), kv.second.data.size(), shp.data(),
            shp.size()));
      }
    }

    std::vector<const char*> outNames;
    outNames.reserve(outputNames_.size());
    for (const auto& n : outputNames_) outNames.push_back(n.c_str());

    Ort::RunOptions runOpts{nullptr};
    if (!usingGpu_) {
      runOpts = Ort::RunOptions{};
      runOpts.AddConfigEntry("memory.enable_memory_arena_shrinkage", "cpu:0");
    }
    std::vector<Ort::Value> ortOuts;
    try {
      ortOuts = session_->Run(runOpts, inNames.data(), inVals.data(),
                              inVals.size(), outNames.data(), outNames.size());
    } catch (const Ort::Exception&) {
      if (usingCuda_) {
        fallbackFromCuda();
      } else if (usingDml_) {
        fallbackFromDml();
      } else {
        throw;
      }
      if (ov_) return runOpenVino(inputs);
      Ort::RunOptions cpuRunOpts{nullptr};
      if (!usingGpu_) {
        cpuRunOpts = Ort::RunOptions{};
        cpuRunOpts.AddConfigEntry("memory.enable_memory_arena_shrinkage", "cpu:0");
      }
      ortOuts = session_->Run(cpuRunOpts, inNames.data(), inVals.data(),
                              inVals.size(), outNames.data(), outNames.size());
    }

    std::vector<Tensor> out;
    out.reserve(ortOuts.size());
    for (auto& ov : ortOuts) {
      Tensor r;
      extractOrtTensor(ov, r);
      out.push_back(std::move(r));
    }
    return out;
  }

  // Zero-allocation single-input/single-output path: reuses `out.data` capacity across calls.
  // Optional `timeoutMs` / `cancel` attaches a race-free Ort::RunOptions::SetTerminate() watchdog
  // so autoregressive ONNX models (e.g. PP-FormulaNet_plus-M) can never hang indefinitely.
  void runSingleInto(const Tensor& in, Tensor& out, bool shrinkCpuArena = false,
                     int timeoutMs = 0, const std::atomic<bool>* cancel = nullptr,
                     bool* timedOut = nullptr) {
    if (timedOut) *timedOut = false;
    if (inputNames_.size() != 1) throw std::runtime_error("model expects != 1 input");
    if (outputNames_.size() != 1) throw std::runtime_error("model expects != 1 output");
    if (ov_) {
      auto res = runOpenVino({{inputNames_[0], in}});
      out = std::move(res.front());
      return;
    }

    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<int64_t> shp(in.shape.begin(), in.shape.end());
    Ort::Value inVal = Ort::Value::CreateTensor<float>(
        memInfo, const_cast<float*>(in.data.data()), in.data.size(), shp.data(), shp.size());
    const char* inName = inputNames_[0].c_str();
    const char* outName = outputNames_[0].c_str();
    const bool needWatchdog = (timeoutMs > 0 || cancel != nullptr);
    Ort::RunOptions runOpts{nullptr};
    if ((shrinkCpuArena && !usingGpu_) || needWatchdog) {
      runOpts = Ort::RunOptions{};
      if (shrinkCpuArena && !usingGpu_) {
        runOpts.AddConfigEntry("memory.enable_memory_arena_shrinkage", "cpu:0");
      }
    }

    std::mutex wdMtx;
    std::condition_variable wdCv;
    bool wdDone = false;
    std::atomic<bool> wdTimedOut{false};
    std::atomic<bool> wdCancelled{false};
    std::thread wdThread;
    struct WatchdogGuard {
      std::mutex& mtx;
      std::condition_variable& cv;
      bool& done;
      std::thread& thr;
      void stop() {
        if (!thr.joinable()) return;
        {
          std::lock_guard<std::mutex> lk(mtx);
          done = true;
        }
        cv.notify_all();
        thr.join();
      }
      ~WatchdogGuard() { stop(); }
    } wdGuard{wdMtx, wdCv, wdDone, wdThread};

    if (needWatchdog) {
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 3600000);
      wdThread = std::thread([&]() {
        std::unique_lock<std::mutex> lk(wdMtx);
        while (!wdDone) {
          if (cancel && cancel->load(std::memory_order_relaxed)) {
            wdCancelled.store(true, std::memory_order_relaxed);
            try {
              runOpts.SetTerminate();
            } catch (...) {
            }
            break;
          }
          if (timeoutMs > 0 && std::chrono::steady_clock::now() >= deadline) {
            wdTimedOut.store(true, std::memory_order_relaxed);
            try {
              runOpts.SetTerminate();
            } catch (...) {
            }
            break;
          }
          wdCv.wait_for(lk, std::chrono::milliseconds(40));
        }
      });
    }

    std::vector<Ort::Value> ortOuts;
    try {
      ortOuts = session_->Run(runOpts, &inName, &inVal, 1, &outName, 1);
      wdGuard.stop();
    } catch (const Ort::Exception&) {
      wdGuard.stop();
      if (wdTimedOut.load(std::memory_order_relaxed)) {
        if (timedOut) *timedOut = true;
        out = Tensor{};
        return;
      }
      if (wdCancelled.load(std::memory_order_relaxed)) {
        throw;
      }
      if (usingCuda_) {
        fallbackFromCuda();
      } else if (usingDml_) {
        fallbackFromDml();
      } else {
        throw;
      }
      if (ov_) {
        auto res = runOpenVino({{inputNames_[0], in}});
        out = std::move(res.front());
        return;
      }
      ortOuts = session_->Run(Ort::RunOptions{nullptr}, &inName, &inVal, 1, &outName, 1);
    }
    extractOrtTensor(ortOuts[0], out);
  }

  Tensor runSingle(const Tensor& in) {
    if (inputNames_.size() != 1) throw std::runtime_error("model expects != 1 input");
    if (outputNames_.size() == 1) {
      Tensor out;
      runSingleInto(in, out);
      return out;
    }
    return run({{inputNames_[0], in}}).front();
  }

  static int64_t numel(const std::vector<int>& shape) {
    int64_t n = 1;
    for (int d : shape) n *= d;
    return n;
  }

  // Creates an independent inference session for concurrent worker execution (e.g. RecModel).
  // Separate 1-thread ORT sessions avoid CPU memory-arena mutex contention across workers while
  // sharing prepacked weights across all clones via `prepacked_`.
  Engine clone() const {
    if (ov_) {
      Engine e(*this);
      auto& ov = detail::OpenVinoApi::instance();
      detail::OvInferRequestOpaque* req = nullptr;
      if (ov.compiledCreateReq(ov_->compiled, &req) == detail::OpenVinoApi::kOk && req) {
        auto holder = std::make_shared<detail::OvModelHolder>();
        holder->req = req;  // compiled lifetime kept alive by parent's ov_ via ovParentRef_
        e.ovParentRef_ = ov_;
        e.ov_ = std::move(holder);
        return e;
      }
    }
    if (usingGpu_) {
      return *this;
    }
    Engine e(*this);
    Ort::SessionOptions so;
    so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    so.SetInterOpNumThreads(1);
    const int numThreads = opt_.threads > 0 ? opt_.threads : detectPhysicalCores();
    so.SetIntraOpNumThreads(numThreads);
    so.AddConfigEntry("session.intra_op.allow_spinning", "0");
    so.AddConfigEntry("session.inter_op.allow_spinning", "0");
    so.AddConfigEntry("session.use_device_allocator_for_initializers", "1");
    if (e.prepacked_) {
      e.session_ = std::make_shared<Ort::Session>(detail::sharedOrtEnv(), onnxPath_.c_str(), so,
                                                  *e.prepacked_);
    } else {
      e.session_ = std::make_shared<Ort::Session>(detail::sharedOrtEnv(), onnxPath_.c_str(), so);
    }
    return e;
  }

  bool usingGpu() const { return usingGpu_; }
  bool usingDml() const { return usingDml_; }
  bool usingOpenVino() const { return ov_ != nullptr; }
  const std::vector<std::string>& inputNames() const { return inputNames_; }
  const std::vector<std::string>& outputNames() const { return outputNames_; }

 private:
  std::shared_ptr<Ort::Session> buildOrtSession(int numThreads, bool tryCuda, bool tryDml) const {
    Ort::SessionOptions so;
    so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    so.SetInterOpNumThreads(1);
    if (tryCuda) {
      OrtCUDAProviderOptionsV2* cudaOpts = nullptr;
      OrtStatus* st = Ort::GetApi().CreateCUDAProviderOptions(&cudaOpts);
      if (!st && cudaOpts) {
        const std::string devStr = std::to_string(std::max(0, opt_.gpuId));
        const char* keys[] = {"device_id"};
        const char* vals[] = {devStr.c_str()};
        OrtStatus* st2 = Ort::GetApi().UpdateCUDAProviderOptions(cudaOpts, keys, vals, 1);
        if (st2) Ort::GetApi().ReleaseStatus(st2);
        OrtStatus* st3 =
            Ort::GetApi().SessionOptionsAppendExecutionProvider_CUDA_V2(so, cudaOpts);
        Ort::GetApi().ReleaseCUDAProviderOptions(cudaOpts);
        if (st3) {
          std::string msg = Ort::GetApi().GetErrorMessage(st3);
          Ort::GetApi().ReleaseStatus(st3);
          throw std::runtime_error(msg);
        }
      } else {
        if (st) Ort::GetApi().ReleaseStatus(st);
        throw std::runtime_error("CUDA EP 初始化失败");
      }
    } else if (tryDml) {
      const auto* dml = detail::getOrtDmlApi();
      if (!dml || !dml->SessionOptionsAppendExecutionProvider_DML) {
        throw std::runtime_error("DirectML EP 不可用");
      }
      so.DisableMemPattern();
      const DxgiGpuInfo dxgi = probeDxgiGpu(opt_.gpuId);
      const int effectiveGpuId =
          (opt_.gpuId > 0) ? opt_.gpuId : (dxgi.hasHardwareGpu ? dxgi.preferredAdapterIndex : 0);
      OrtStatus* st = dml->SessionOptionsAppendExecutionProvider_DML(so, effectiveGpuId);
      if (st) {
        std::string msg = Ort::GetApi().GetErrorMessage(st);
        Ort::GetApi().ReleaseStatus(st);
        throw std::runtime_error(msg);
      }
    } else {
      so.SetIntraOpNumThreads(numThreads);
      so.AddConfigEntry("session.intra_op.allow_spinning", "0");
      so.AddConfigEntry("session.inter_op.allow_spinning", "0");
      so.AddConfigEntry("session.force_spinning_stop", "1");
      so.AddConfigEntry("session.use_device_allocator_for_initializers", "1");
      if (!prepacked_) {
        prepacked_ = std::make_shared<Ort::PrepackedWeightsContainer>();
      }
      return std::make_shared<Ort::Session>(detail::sharedOrtEnv(), onnxPath_.c_str(), so,
                                            *prepacked_);
    }
    return std::make_shared<Ort::Session>(detail::sharedOrtEnv(), onnxPath_.c_str(), so);
  }

  bool tryBuildOpenVino(int numThreads, bool useGpu = false, const char* precHint = "f32") {
    if (!useGpu &&
        (ovCpuRuntimeFaulted().load(std::memory_order_relaxed) || !cpuSupportsOpenVinoCpu())) {
      return false;
    }
    auto& ov = detail::OpenVinoApi::instance();
    if (!ov.ready || !ov.core) return false;
    if (useGpu) {
      ov.ensureGpuProbed();
      if (!ov.gpuAvailable) return false;
    }
    static std::mutex ovCompileMutex;
    std::lock_guard<std::mutex> lock(ovCompileMutex);
    detail::OvCompiledModelOpaque* compiled = nullptr;
    int st = -1;
    if (useGpu) {
      if (!opt_.staticInputShape.empty() && ov.coreReadModelUni && ov.modelReshapeSingle &&
          ov.modelFree && ov.coreCompileModel && ov.partialShapeStatic && ov.partialShapeFree) {
        detail::OvModelOpaque* model = nullptr;
        if (ov.coreReadModelUni(ov.core, onnxPath_.c_str(), nullptr, &model) ==
                detail::OpenVinoApi::kOk &&
            model) {
          detail::OvPartialShape ps{};
          if (ov.partialShapeStatic((int64_t)opt_.staticInputShape.size(),
                                    opt_.staticInputShape.data(),
                                    &ps) == detail::OpenVinoApi::kOk) {
            if (ov.modelReshapeSingle(model, ps) == detail::OpenVinoApi::kOk) {
              const char* perfHint =
                  opt_.staticInputShape[0] == 1 ? "LATENCY" : "THROUGHPUT";
              if (!ov.cacheDirUtf8.empty()) {
                st = ov.coreCompileModel(ov.core, model, "GPU", 6, &compiled,
                                         "INFERENCE_PRECISION_HINT", precHint,
                                         "PERFORMANCE_HINT", perfHint,
                                         "CACHE_DIR", ov.cacheDirUtf8.c_str());
              } else {
                st = ov.coreCompileModel(ov.core, model, "GPU", 4, &compiled,
                                         "INFERENCE_PRECISION_HINT", precHint,
                                         "PERFORMANCE_HINT", perfHint);
              }
            }
            ov.partialShapeFree(&ps);
          }
          ov.modelFree(model);
        }
      } else if (!ov.cacheDirUtf8.empty()) {
        st = ov.compileFileUni(ov.core, onnxPath_.c_str(), "GPU", 4, &compiled,
                               "INFERENCE_PRECISION_HINT", precHint,
                               "CACHE_DIR", ov.cacheDirUtf8.c_str());
      } else {
        st = ov.compileFileUni(ov.core, onnxPath_.c_str(), "GPU", 2, &compiled,
                               "INFERENCE_PRECISION_HINT", precHint);
      }
    } else {
      const std::string thrStr = std::to_string(numThreads);
      DWORD sehEx = 0;
      st = detail::ovCompileCpuChecked(ov.compileFileUni, ov.core, onnxPath_.c_str(), precHint,
                                       thrStr.c_str(), &compiled, &sehEx);
      if (sehEx != 0) {
        ovCpuRuntimeFaulted().store(true, std::memory_order_relaxed);
        return false;
      }
    }
    if (st != detail::OpenVinoApi::kOk || !compiled) return false;
    detail::OvInferRequestOpaque* req = nullptr;
    DWORD reqSehEx = 0;
    const int reqSt = detail::ovCreateReqChecked(ov.compiledCreateReq, compiled, &req, &reqSehEx);
    if (reqSehEx != 0) {
      if (!useGpu) ovCpuRuntimeFaulted().store(true, std::memory_order_relaxed);
      return false;
    }
    if (reqSt != detail::OpenVinoApi::kOk || !req) {
      ov.compiledFree(compiled);
      return false;
    }
    auto holder = std::make_shared<detail::OvModelHolder>();
    holder->compiled = compiled;
    holder->req = req;

    size_t nIn = 0, nOut = 0;
    if (ov.compiledInputsSize(compiled, &nIn) != detail::OpenVinoApi::kOk ||
        ov.compiledOutputsSize(compiled, &nOut) != detail::OpenVinoApi::kOk) {
      return false;
    }
    std::vector<std::string> inNames;
    std::vector<std::string> outNames;
    inNames.reserve(nIn);
    outNames.reserve(nOut);
    for (size_t i = 0; i < nIn; ++i) {
      detail::OvOutputConstPortOpaque* port = nullptr;
      char* name = nullptr;
      if (ov.compiledInputByIdx(compiled, i, &port) == detail::OpenVinoApi::kOk && port) {
        if (ov.portGetName(port, &name) == detail::OpenVinoApi::kOk && name) {
          inNames.emplace_back(name);
          ov.freeStr(name);
        }
        ov.portFree(port);
      }
    }
    for (size_t i = 0; i < nOut; ++i) {
      detail::OvOutputConstPortOpaque* port = nullptr;
      char* name = nullptr;
      if (ov.compiledOutputByIdx(compiled, i, &port) == detail::OpenVinoApi::kOk && port) {
        if (ov.portGetName(port, &name) == detail::OpenVinoApi::kOk && name) {
          outNames.emplace_back(name);
          ov.freeStr(name);
        }
        ov.portFree(port);
      }
    }
    if (inNames.size() != nIn || outNames.size() != nOut) return false;
    inputNames_ = std::move(inNames);
    outputNames_ = std::move(outNames);
    ov_ = std::move(holder);
    return true;
  }

  // Fallback when CUDA EP fails lazily during first Run() (e.g. cuDNN frontend
  // heuristic failure on an unsupported GPU/driver or asymmetric-padding Conv).
  void fallbackFromCuda() {
    ortCudaRuntimeFaulted().store(true, std::memory_order_relaxed);
    usingCuda_ = false;
    session_.reset();
    ov_.reset();
    ovParentRef_.reset();
    const int numThreads = opt_.threads > 0 ? opt_.threads : detectPhysicalCores();
    if (opt_.device == PaddleDevice::Gpu && ortDmlHardwareGpuAvailable(opt_.gpuId)) {
      const bool isSlaNet = onnxPath_.find(L"SLANet") != std::wstring::npos ||
                            onnxPath_.find(L"SLANeXt") != std::wstring::npos;
      const bool isCls = onnxPath_.find(L"table_cls") != std::wstring::npos;
      const bool isCell = onnxPath_.find(L"cell_det") != std::wstring::npos;
      const bool isRec = onnxPath_.find(L"_rec\\") != std::wstring::npos ||
                         onnxPath_.find(L"_rec/") != std::wstring::npos;
      if (!isSlaNet && !isCls && !isCell && !isRec) {
        try {
          session_ = buildOrtSession(numThreads, false, true);
          usingGpu_ = true;
          usingDml_ = true;
          return;
        } catch (...) {
          ortDmlRuntimeFaulted().store(true, std::memory_order_relaxed);
          session_.reset();
        }
      }
    }
    if (opt_.enableOnednn && tryBuildOpenVino(numThreads, false, "f32")) {
      usingGpu_ = false;
      usingDml_ = false;
      return;
    }
    session_ = buildOrtSession(numThreads, false, false);
    usingGpu_ = false;
    usingDml_ = false;
  }

  // Fallback when DirectML EP fails lazily during Run() (e.g. DXGI device removed,
  // driver TDR, or unsupported op on an AMD/Intel iGPU) so recognition completes on CPU.
  void fallbackFromDml() {
    ortDmlRuntimeFaulted().store(true, std::memory_order_relaxed);
    usingDml_ = false;
    usingGpu_ = false;
    session_.reset();
    ov_.reset();
    ovParentRef_.reset();
    const int numThreads = opt_.threads > 0 ? opt_.threads : detectPhysicalCores();
    if (opt_.enableOnednn && tryBuildOpenVino(numThreads, false, "f32")) {
      return;
    }
    session_ = buildOrtSession(numThreads, false, false);
  }

  // Fallback when OpenVINO CPU faults at runtime (e.g. SEH 0xc0000094 inside
  // openvino_intel_cpu_plugin.dll) so recognition seamlessly completes on ORT CPU.
  void fallbackFromOpenVinoCpu() {
    ovCpuRuntimeFaulted().store(true, std::memory_order_relaxed);
    ov_.reset();
    ovParentRef_.reset();
    const int numThreads = opt_.threads > 0 ? opt_.threads : detectPhysicalCores();
    session_ = buildOrtSession(numThreads, false, false);
    usingGpu_ = false;
    usingCuda_ = false;
    if (session_) {
      Ort::AllocatorWithDefaultOptions alloc;
      const size_t nIn = session_->GetInputCount();
      const size_t nOut = session_->GetOutputCount();
      inputNames_.clear();
      outputNames_.clear();
      inputNames_.reserve(nIn);
      outputNames_.reserve(nOut);
      for (size_t i = 0; i < nIn; ++i) {
        auto name = session_->GetInputNameAllocated(i, alloc);
        inputNames_.emplace_back(name.get());
      }
      for (size_t i = 0; i < nOut; ++i) {
        auto name = session_->GetOutputNameAllocated(i, alloc);
        outputNames_.emplace_back(name.get());
      }
    }
  }

  static void extractOrtTensor(const Ort::Value& val, Tensor& out) {
    auto info = val.GetTensorTypeAndShapeInfo();
    auto shp64 = info.GetShape();
    out.shape.resize(shp64.size());
    for (size_t i = 0; i < shp64.size(); ++i) out.shape[i] = (int)shp64[i];
    const size_t n = info.GetElementCount();
    const auto elemType = info.GetElementType();
    if (elemType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
      out.dtype = 0;
      out.data.resize(n);
      if (n) std::memcpy(out.data.data(), val.GetTensorData<float>(), n * sizeof(float));
    } else if (elemType == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
      out.dtype = 1;
      out.raw.resize(n * sizeof(int64_t));
      if (n) std::memcpy(out.raw.data(), val.GetTensorData<int64_t>(), n * sizeof(int64_t));
    } else if (elemType == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32) {
      out.dtype = 2;
      out.raw.resize(n * sizeof(int32_t));
      if (n) std::memcpy(out.raw.data(), val.GetTensorData<int32_t>(), n * sizeof(int32_t));
    } else {
      out.dtype = 3;
      out.raw.clear();
    }
  }

  std::vector<Tensor> runOpenVino(const std::map<std::string, Tensor>& inputs) {
    auto& ov = detail::OpenVinoApi::instance();
    std::vector<detail::OvTensorOpaque*> inTensors;
    inTensors.reserve(inputNames_.size());

    auto cleanupInputs = [&]() {
      for (auto* t : inTensors)
        if (t) ov.tensorFree(t);
    };

    for (size_t i = 0; i < inputNames_.size(); ++i) {
      auto it = inputs.find(inputNames_[i]);
      if (it == inputs.end()) {
        cleanupInputs();
        throw std::runtime_error("OpenVINO missing input: " + inputNames_[i]);
      }
      std::vector<int64_t> dims(it->second.shape.begin(), it->second.shape.end());
      detail::OvShape shp{};
      if (ov.shapeCreate((int64_t)dims.size(), dims.data(), &shp) != detail::OpenVinoApi::kOk) {
        cleanupInputs();
        throw std::runtime_error("OpenVINO ov_shape_create failed");
      }
      detail::OvTensorOpaque* t = nullptr;
      const int st = ov.tensorCreateHost(detail::OpenVinoApi::kElemF32, shp,
                                         const_cast<float*>(it->second.data.data()), &t);
      ov.shapeFree(&shp);
      if (st != detail::OpenVinoApi::kOk || !t) {
        cleanupInputs();
        throw std::runtime_error("OpenVINO ov_tensor_create_from_host_ptr failed");
      }
      inTensors.push_back(t);
      if (ov.reqSetInByIdx(ov_->req, i, t) != detail::OpenVinoApi::kOk) {
        cleanupInputs();
        throw std::runtime_error("OpenVINO ov_infer_request_set_input_tensor_by_index failed");
      }
    }

    DWORD inferSehEx = 0;
    const int inferSt = detail::ovInferChecked(ov.reqInfer, ov_->req, &inferSehEx);
    cleanupInputs();
    if (inferSehEx != 0) {
      if (!usingGpu_) {
        fallbackFromOpenVinoCpu();
        return run(inputs);
      }
      throw std::runtime_error("OpenVINO ov_infer_request_infer crashed (SEH)");
    }
    if (inferSt != detail::OpenVinoApi::kOk) {
      throw std::runtime_error("OpenVINO ov_infer_request_infer failed");
    }

    std::vector<Tensor> out;
    out.reserve(outputNames_.size());
    for (size_t i = 0; i < outputNames_.size(); ++i) {
      detail::OvTensorOpaque* t = nullptr;
      if (ov.reqGetOutByIdx(ov_->req, i, &t) != detail::OpenVinoApi::kOk || !t) {
        throw std::runtime_error("OpenVINO ov_infer_request_get_output_tensor_by_index failed");
      }
      detail::OvShape shp{};
      ov.tensorGetShape(t, &shp);
      Tensor r;
      r.shape.resize((size_t)shp.rank);
      for (int64_t k = 0; k < shp.rank; ++k) r.shape[(size_t)k] = (int)shp.dims[k];
      ov.shapeFree(&shp);

      int elemType = 0;
      ov.tensorGetElem(t, &elemType);
      void* rawPtr = nullptr;
      ov.tensorData(t, &rawPtr);
      const int64_t n = r.shape.empty() ? 0 : numel(r.shape);
      if (elemType == detail::OpenVinoApi::kElemF32) {
        r.dtype = 0;
        r.data.resize((size_t)n);
        if (n && rawPtr) std::memcpy(r.data.data(), rawPtr, (size_t)n * sizeof(float));
      } else if (elemType == detail::OpenVinoApi::kElemI64) {
        r.dtype = 1;
        r.raw.resize((size_t)n * sizeof(int64_t));
        if (n && rawPtr) std::memcpy(r.raw.data(), rawPtr, (size_t)n * sizeof(int64_t));
      } else if (elemType == detail::OpenVinoApi::kElemI32) {
        r.dtype = 2;
        r.raw.resize((size_t)n * sizeof(int32_t));
        if (n && rawPtr) std::memcpy(r.raw.data(), rawPtr, (size_t)n * sizeof(int32_t));
      }
      ov.tensorFree(t);
      out.push_back(std::move(r));
    }
    return out;
  }

  std::wstring onnxPath_;
  EngineOptions opt_;
  mutable std::shared_ptr<Ort::PrepackedWeightsContainer> prepacked_;
  std::shared_ptr<Ort::Session> session_;
  std::shared_ptr<detail::OvModelHolder> ov_;
  std::shared_ptr<detail::OvModelHolder> ovParentRef_;
  std::vector<std::string> inputNames_;
  std::vector<std::string> outputNames_;
  bool usingGpu_ = false;
  bool usingCuda_ = false;
  bool usingDml_ = false;
};

}  // namespace tr
