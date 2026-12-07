#pragma once
// Thin RAII wrapper around Paddle Inference (PIR / inference.json + inference.pdiparams).
#include <algorithm>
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

// Physical core count. Hyperthreads do not help Paddle's OMP pool on the CPUs this
// targets (a 4-core/8-thread laptop), and oversubscribing it only adds contention.
inline int detectPhysicalCores() {
  DWORD len = 0;
  GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
  if (len > 0) {
    std::vector<char> buf(len);
    if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                                         reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                                             buf.data()),
                                         &len)) {
      int count = 0;
      for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) ++count;
        off += e->Size;
      }
      if (count > 0) return count;
    }
  }
  const unsigned hw = std::thread::hardware_concurrency();
  return (int)std::max(1u, hw / 2);
}

// Per-model engine configuration. `enableOnednn` is opt-in per model so a model whose
// FP32 output drifts under oneDNN's reordered accumulation can be left on the reference
// path; threads = 0 means "use every physical core".
struct EngineOptions {
  int threads = 0;              // 0 = every physical core
  bool enableOnednn = false;
  int onednnCacheCapacity = 100;  // dynamic-shape primitives kept before re-JIT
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
    paddle_infer::Config cfg;
    cfg.SetProgFile(toActiveCodePage(jsonPath));
    cfg.SetParamsFile(toActiveCodePage(paramsPath));
    cfg.DisableGpu();
    const int numThreads = opt.threads > 0 ? opt.threads : detectPhysicalCores();
    cfg.SetCpuMathLibraryNumThreads(numThreads);
    if (opt.enableOnednn) {
      cfg.EnableONEDNN();
      cfg.SetOnednnCacheCapacity(opt.onednnCacheCapacity);
    } else {
      cfg.DisableONEDNN();
    }
    cfg.SwitchIrOptim(true);
    cfg.EnableNewIR(true);
    cfg.EnableNewExecutor(true);
    cfg.SetOptimizationLevel(3);
    cfg.DisableGlogInfo();
    // Paddle's PIR op registry is process-global and not thread-safe: two predictors
    // built at the same time abort with "Interface: id is already registered. inset
    // failed". Concurrent branches may each load a model, so construction is serialized.
    {
      static std::mutex createMutex;
      std::lock_guard<std::mutex> lock(createMutex);
      pred_ = paddle_infer::CreatePredictor(cfg);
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

 private:
  std::shared_ptr<paddle_infer::Predictor> pred_;
};

}  // namespace tr
