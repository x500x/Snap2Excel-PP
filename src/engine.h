#pragma once
// Thin RAII wrapper around Paddle Inference (PIR / inference.json + inference.pdiparams).
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "paddle_inference_api.h"

namespace tr {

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
  Engine(const std::string& modelDir, int threads = 10) {
    // Paddle reports a missing model as a raw JSON parse error, so fail with a
    // message that says which directory is missing.
    std::ifstream json(modelDir + "/inference.json", std::ios::binary);
    std::ifstream params(modelDir + "/inference.pdiparams", std::ios::binary);
    if (!json || json.peek() == std::char_traits<char>::eof() || !params) {
      throw std::runtime_error(
          "未找到模型文件：" + modelDir +
          "（请先运行 tools/fetch_models.py 下载模型，或在模型下拉框中选择已下载的模型）");
    }

    paddle_infer::Config cfg;
    cfg.SetModel(modelDir + "/inference.json", modelDir + "/inference.pdiparams");
    cfg.DisableGpu();
    cfg.DisableONEDNN();
    cfg.SetCpuMathLibraryNumThreads(threads);
    cfg.SwitchIrOptim(true);
    cfg.EnableNewIR(true);
    cfg.EnableNewExecutor(true);
    cfg.SetOptimizationLevel(3);
    cfg.DisableGlogInfo();
    pred_ = paddle_infer::CreatePredictor(cfg);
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

 private:
  std::shared_ptr<paddle_infer::Predictor> pred_;
};

}  // namespace tr
