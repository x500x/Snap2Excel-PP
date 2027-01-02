#include "dl_models.h"

#include <opencv2/geometry.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

#include "logger.h"
#include "profile.h"
#include "win_path.h"
#include "yaml_lite.h"

namespace tr {
namespace {

inline uchar clampU8(float v) {
  if (v <= 0.0f) return 0;
  if (v >= 255.0f) return 255;
  return static_cast<uchar>(v + 0.5f);
}

inline bool dirHasOnnx(const std::string& dir) {
  if (dir.empty()) return false;
  const std::wstring w = widenUtf8(dir) + L"\\model.onnx";
  const DWORD attr = GetFileAttributesW(w.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Builds the standard GPT-2 / HuggingFace ByteLevel BPE reverse map: Unicode codepoint -> raw byte.
const std::unordered_map<uint32_t, uint8_t>& byteLevelReverseMap() {
  static const auto kMap = []() {
    std::unordered_map<uint32_t, uint8_t> m;
    std::vector<int> bs;
    for (int b = 33; b <= 126; ++b) bs.push_back(b);
    for (int b = 161; b <= 172; ++b) bs.push_back(b);
    for (int b = 174; b <= 255; ++b) bs.push_back(b);
    std::vector<int> cs = bs;
    int n = 0;
    for (int b = 0; b < 256; ++b) {
      if (std::find(bs.begin(), bs.end(), b) == bs.end()) {
        bs.push_back(b);
        cs.push_back(256 + n);
        ++n;
      }
    }
    for (size_t i = 0; i < bs.size(); ++i) {
      m[static_cast<uint32_t>(cs[i])] = static_cast<uint8_t>(bs[i]);
    }
    return m;
  }();
  return kMap;
}

// Decodes one UTF-8 codepoint starting at `pos` and advances `pos`.
uint32_t nextUtf8Cp(const std::string& s, size_t& pos) {
  const unsigned char b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80) {
    ++pos;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    const uint32_t cp =
        ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
    pos += 2;
    return cp;
  }
  if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    const uint32_t cp = ((b0 & 0x0Fu) << 12) |
                        ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
    pos += 3;
    return cp;
  }
  if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    const uint32_t cp = ((b0 & 0x07u) << 18) |
                        ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                        ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
    pos += 4;
    return cp;
  }
  ++pos;
  return b0;
}

std::string decodeByteLevelBpe(const std::string& rawTokens) {
  const auto& rev = byteLevelReverseMap();
  std::string out;
  out.reserve(rawTokens.size());
  size_t pos = 0;
  while (pos < rawTokens.size()) {
    const size_t start = pos;
    const uint32_t cp = nextUtf8Cp(rawTokens, pos);
    auto it = rev.find(cp);
    if (it != rev.end()) {
      out.push_back(static_cast<char>(it->second));
    } else {
      out.append(rawTokens, start, pos - start);
    }
  }
  return out;
}

std::string unquoteYamlKey(const std::string& raw) {
  if (raw.size() >= 2 && raw.front() == '\'' && raw.back() == '\'') {
    std::string out;
    out.reserve(raw.size() - 2);
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
      if (raw[i] == '\'' && i + 2 < raw.size() && raw[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else {
        out.push_back(raw[i]);
      }
    }
    return out;
  }
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    std::string out;
    out.reserve(raw.size() - 2);
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
      if (raw[i] == '\\' && i + 2 < raw.size()) {
        const char nx = raw[++i];
        switch (nx) {
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case '\\': out.push_back('\\'); break;
          case '"': out.push_back('"'); break;
          case 'x':
            if (i + 2 < raw.size() - 1) {
              char hex[3] = {raw[i + 1], raw[i + 2], '\0'};
              out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
              i += 2;
            }
            break;
          default: out.push_back(nx); break;
        }
      } else {
        out.push_back(raw[i]);
      }
    }
    return out;
  }
  return raw;
}

// Fast streaming parser for PP-FormulaNet's `vocab:` block inside `inference.yml`.
void parseFormulaVocabYaml(const std::string& ymlPath, std::vector<std::string>& idToToken) {
  std::string content;
  if (!readFileBytes(ymlPath, content) || content.empty()) return;

  bool inVocab = false;
  size_t vocabIndent = 0;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    if (nl == std::string::npos) nl = content.size();
    std::string line = content.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    pos = (nl < content.size()) ? (nl + 1) : content.size();

    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    if (indent >= line.size()) continue;

    if (!inVocab) {
      if (line.compare(indent, 6, "vocab:") == 0) {
        inVocab = true;
        vocabIndent = indent;
      }
      continue;
    }

    if (indent <= vocabIndent) break;

    const size_t colon = line.rfind(": ");
    if (colon == std::string::npos || colon <= indent) continue;
    const std::string valStr = line.substr(colon + 2);
    char* endPtr = nullptr;
    const long id = std::strtol(valStr.c_str(), &endPtr, 10);
    if (!endPtr || *endPtr != '\0' || id < 0 || id > 200000) continue;

    std::string key = line.substr(indent, colon - indent);
    key = unquoteYamlKey(key);
    if (static_cast<size_t>(id) >= idToToken.size()) {
      idToToken.resize(static_cast<size_t>(id) + 1);
    }
    idToToken[static_cast<size_t>(id)] = std::move(key);
  }
}

// Thins thick neural line bands along the perpendicular axis down to crisp ~3px centerlines.
void thinHorizontalBands(const cv::Mat& rawH, cv::Mat& outH) {
  const int H = rawH.rows, W = rawH.cols;
  outH = cv::Mat::zeros(H, W, CV_8UC1);
  for (int x = 0; x < W; ++x) {
    int y = 0;
    while (y < H) {
      if (!rawH.at<uchar>(y, x)) {
        ++y;
        continue;
      }
      const int y0 = y;
      while (y < H && rawH.at<uchar>(y, x)) ++y;
      const int runLen = y - y0;
      if (runLen <= 36) {
        const int mid = (y0 + y - 1) / 2;
        outH.at<uchar>(mid, x) = 255;
        if (mid > 0) outH.at<uchar>(mid - 1, x) = 255;
        if (mid + 1 < H) outH.at<uchar>(mid + 1, x) = 255;
      }
    }
  }
}

void thinVerticalBands(const cv::Mat& rawV, cv::Mat& outV) {
  const int H = rawV.rows, W = rawV.cols;
  outV = cv::Mat::zeros(H, W, CV_8UC1);
  for (int y = 0; y < H; ++y) {
    const uchar* src = rawV.ptr<uchar>(y);
    uchar* dst = outV.ptr<uchar>(y);
    int x = 0;
    while (x < W) {
      if (!src[x]) {
        ++x;
        continue;
      }
      const int x0 = x;
      while (x < W && src[x]) ++x;
      const int runLen = x - x0;
      if (runLen <= 36) {
        const int mid = (x0 + x - 1) / 2;
        dst[mid] = 255;
        if (mid > 0) dst[mid - 1] = 255;
        if (mid + 1 < W) dst[mid + 1] = 255;
      }
    }
  }
}

thread_local ActiveNeuralGridMasks g_tlsNeuralMasks{};
thread_local bool g_tlsHasNeuralMasks = false;

}  // namespace

// ---------------------------------------------------------------------------
// 1. DocUnwarpModel (UVDoc)
// ---------------------------------------------------------------------------
DocUnwarpModel::DocUnwarpModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  inputName_ = eng_.inputNames().empty() ? std::string("image") : eng_.inputNames()[0];
}

cv::Mat DocUnwarpModel::unwarp(const cv::Mat& bgr, int maxLongSide) {
  if (bgr.empty() || bgr.channels() != 3) return bgr;
  cv::Mat work = bgr;
  const int longSide = std::max(bgr.rows, bgr.cols);
  if (maxLongSide > 0 && longSide > maxLongSide) {
    const double s = static_cast<double>(maxLongSide) / static_cast<double>(longSide);
    cv::resize(bgr, work,
               cv::Size(std::max(16, static_cast<int>(std::lround(bgr.cols * s))),
                        std::max(16, static_cast<int>(std::lround(bgr.rows * s)))),
               0.0, 0.0, cv::INTER_AREA);
  }

  const int H = work.rows;
  const int W = work.cols;
  const size_t plane = static_cast<size_t>(H) * static_cast<size_t>(W);

  Tensor in;
  in.shape = {1, 3, H, W};
  in.data.resize(3 * plane);
  float* dR = in.data.data();
  float* dG = dR + plane;
  float* dB = dG + plane;
  constexpr float kInv255 = 1.0f / 255.0f;
  for (int y = 0; y < H; ++y) {
    const uchar* row = work.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(W);
    for (int x = 0; x < W; ++x) {
      dR[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 2]) * kInv255;
      dG[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 1]) * kInv255;
      dB[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 0]) * kInv255;
    }
  }

  Tensor out;
  eng_.runSingleInto(in, out, /*shrinkCpuArena=*/true);
  if (out.shape.size() != 4 || out.shape[1] != 3 || out.data.empty()) return bgr;
  const int oH = out.shape[2];
  const int oW = out.shape[3];
  const size_t oPlane = static_cast<size_t>(oH) * static_cast<size_t>(oW);
  if (out.data.size() < 3 * oPlane) return bgr;

  cv::Mat res(oH, oW, CV_8UC3);
  const float* sR = out.data.data();
  const float* sG = sR + oPlane;
  const float* sB = sG + oPlane;
  for (int y = 0; y < oH; ++y) {
    uchar* dst = res.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(oW);
    for (int x = 0; x < oW; ++x) {
      dst[3 * x + 0] = clampU8(sB[off + static_cast<size_t>(x)] * 255.0f);
      dst[3 * x + 1] = clampU8(sG[off + static_cast<size_t>(x)] * 255.0f);
      dst[3 * x + 2] = clampU8(sR[off + static_cast<size_t>(x)] * 255.0f);
    }
  }
  return res;
}

// ---------------------------------------------------------------------------
// 2. TextlineOriModel (PP-LCNet_x1_0_textline_ori)
// ---------------------------------------------------------------------------
TextlineOriModel::TextlineOriModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  try {
    YamlPtr y = loadYaml(modelDir + "/inference.yml");
    if (y && y->has("PostProcess") && y->at("PostProcess").has("Topk") &&
        y->at("PostProcess").at("Topk").has("label_list")) {
      for (const auto& e : y->at("PostProcess").at("Topk").at("label_list").seq) {
        labels_.push_back(e->str());
      }
    }
  } catch (...) {
  }
  if (labels_.empty()) labels_ = {"0_degree", "180_degree"};
}

std::pair<int, double> TextlineOriModel::classify(const cv::Mat& bgrCrop) {
  auto v = classifyBatch({bgrCrop});
  return v.empty() ? std::make_pair(0, 1.0) : v[0];
}

std::vector<std::pair<int, double>> TextlineOriModel::classifyBatch(
    const std::vector<cv::Mat>& crops) {
  std::vector<std::pair<int, double>> results(crops.size(), {0, 1.0});
  if (crops.empty()) return results;

  static const auto kLut = []() {
    std::array<std::array<float, 256>, 3> lut{};
    const double mean[3] = {0.485, 0.456, 0.406};
    const double stdv[3] = {0.229, 0.224, 0.225};
    for (int c = 0; c < 3; ++c) {
      const float alpha = static_cast<float>((1.0 / 255.0) / stdv[c]);
      const float beta = static_cast<float>(-mean[c] / stdv[c]);
      for (int v = 0; v < 256; ++v) lut[static_cast<size_t>(c)][static_cast<size_t>(v)] = v * alpha + beta;
    }
    return lut;
  }();

  constexpr int kW = 160;
  constexpr int kH = 80;
  constexpr size_t kPlane = static_cast<size_t>(kW) * static_cast<size_t>(kH);
  constexpr size_t kSample = 3 * kPlane;
  constexpr size_t kMaxBatch = 32;

  std::vector<size_t> validIdx;
  validIdx.reserve(crops.size());
  for (size_t i = 0; i < crops.size(); ++i) {
    if (!crops[i].empty() && crops[i].rows >= 6 && crops[i].cols >= 6) validIdx.push_back(i);
  }

  Tensor out;
  for (size_t off = 0; off < validIdx.size(); off += kMaxBatch) {
    const size_t bs = std::min(kMaxBatch, validIdx.size() - off);
    Tensor in;
    in.shape = {static_cast<int>(bs), 3, kH, kW};
    in.data.resize(bs * kSample);

    for (size_t b = 0; b < bs; ++b) {
      const cv::Mat& src = crops[validIdx[off + b]];
      cv::Mat resized;
      cv::resize(src, resized, cv::Size(kW, kH), 0.0, 0.0, cv::INTER_LINEAR);
      float* d0 = in.data.data() + b * kSample;
      float* d1 = d0 + kPlane;
      float* d2 = d1 + kPlane;
      for (int y = 0; y < kH; ++y) {
        const uchar* row = resized.ptr<uchar>(y);
        const size_t roff = static_cast<size_t>(y) * static_cast<size_t>(kW);
        for (int x = 0; x < kW; ++x) {
          d0[roff + static_cast<size_t>(x)] = kLut[0][row[3 * x + 2]];
          d1[roff + static_cast<size_t>(x)] = kLut[1][row[3 * x + 1]];
          d2[roff + static_cast<size_t>(x)] = kLut[2][row[3 * x + 0]];
        }
      }
    }

    eng_.runSingleInto(in, out, /*shrinkCpuArena=*/(off + bs >= validIdx.size()));
    const int numCls = (out.shape.size() >= 2 && out.shape[1] > 0) ? out.shape[1] : 2;
    if (out.data.size() < bs * static_cast<size_t>(numCls)) continue;

    for (size_t b = 0; b < bs; ++b) {
      const float* row = out.data.data() + b * static_cast<size_t>(numCls);
      int best = 0;
      for (int c = 1; c < numCls; ++c) {
        if (row[c] > row[best]) best = c;
      }
      int angle = 0;
      if (static_cast<size_t>(best) < labels_.size()) {
        if (labels_[static_cast<size_t>(best)].find("180") != std::string::npos) angle = 180;
      } else if (best == 1) {
        angle = 180;
      }
      results[validIdx[off + b]] = {angle, static_cast<double>(row[best])};
    }
  }
  return results;
}

// ---------------------------------------------------------------------------
// 3. WiredLineSegModel (WiredLineUNet) & ScopedNeuralGridMasks
// ---------------------------------------------------------------------------
WiredLineSegModel::WiredLineSegModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  inputName_ = eng_.inputNames().empty() ? std::string("input") : eng_.inputNames()[0];
}

bool WiredLineSegModel::segmentLines(const cv::Mat& bgr, cv::Mat* hMask, cv::Mat* vMask,
                                     int workSize) {
  if (bgr.empty() || bgr.channels() != 3 || !hMask || !vMask) return false;
  const int sz = std::clamp((workSize / 32) * 32, 512, 1024);

  cv::Mat resized;
  cv::resize(bgr, resized, cv::Size(sz, sz), 0.0, 0.0, cv::INTER_AREA);

  static const auto kLut = []() {
    std::array<std::array<float, 256>, 3> lut{};
    const double mean[3] = {0.485, 0.456, 0.406};
    const double stdv[3] = {0.229, 0.224, 0.225};
    for (int c = 0; c < 3; ++c) {
      const float alpha = static_cast<float>((1.0 / 255.0) / stdv[c]);
      const float beta = static_cast<float>(-mean[c] / stdv[c]);
      for (int v = 0; v < 256; ++v) lut[static_cast<size_t>(c)][static_cast<size_t>(v)] = v * alpha + beta;
    }
    return lut;
  }();

  const size_t plane = static_cast<size_t>(sz) * static_cast<size_t>(sz);
  Tensor in;
  in.shape = {1, 3, sz, sz};
  in.data.resize(3 * plane);
  float* dR = in.data.data();
  float* dG = dR + plane;
  float* dB = dG + plane;
  for (int y = 0; y < sz; ++y) {
    const uchar* row = resized.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(sz);
    for (int x = 0; x < sz; ++x) {
      dR[off + static_cast<size_t>(x)] = kLut[0][row[3 * x + 2]];
      dG[off + static_cast<size_t>(x)] = kLut[1][row[3 * x + 1]];
      dB[off + static_cast<size_t>(x)] = kLut[2][row[3 * x + 0]];
    }
  }

  Tensor out;
  eng_.runSingleInto(in, out, /*shrinkCpuArena=*/true);

  cv::Mat rawH = cv::Mat::zeros(sz, sz, CV_8UC1);
  cv::Mat rawV = cv::Mat::zeros(sz, sz, CV_8UC1);
  if (out.dtype == 1 && out.raw.size() >= plane * sizeof(int64_t)) {
    const auto* cls = reinterpret_cast<const int64_t*>(out.raw.data());
    for (int y = 0; y < sz; ++y) {
      uchar* ph = rawH.ptr<uchar>(y);
      uchar* pv = rawV.ptr<uchar>(y);
      const size_t off = static_cast<size_t>(y) * static_cast<size_t>(sz);
      for (int x = 0; x < sz; ++x) {
        const int64_t c = cls[off + static_cast<size_t>(x)];
        if (c == 1) ph[x] = 255;
        else if (c == 2) pv[x] = 255;
      }
    }
  } else if (out.dtype == 2 && out.raw.size() >= plane * sizeof(int32_t)) {
    const auto* cls = reinterpret_cast<const int32_t*>(out.raw.data());
    for (int y = 0; y < sz; ++y) {
      uchar* ph = rawH.ptr<uchar>(y);
      uchar* pv = rawV.ptr<uchar>(y);
      const size_t off = static_cast<size_t>(y) * static_cast<size_t>(sz);
      for (int x = 0; x < sz; ++x) {
        const int32_t c = cls[off + static_cast<size_t>(x)];
        if (c == 1) ph[x] = 255;
        else if (c == 2) pv[x] = 255;
      }
    }
  } else {
    return false;
  }

  // Thin the ~8px dilated UNet bands to crisp 3px centerlines before resizing to full res.
  cv::Mat thinH, thinV;
  thinHorizontalBands(rawH, thinH);
  thinVerticalBands(rawV, thinV);

  // Clean tiny isolated specks while preserving full horizontal/vertical runs.
  const int hMin = std::clamp(sz / 48, 12, 24);
  const int vMin = std::clamp(sz / 48, 12, 24);
  cv::morphologyEx(thinH, thinH, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 1)));
  cv::morphologyEx(thinH, thinH, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hMin, 1)));
  cv::morphologyEx(thinV, thinV, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 7)));
  cv::morphologyEx(thinV, thinV, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vMin)));

  cv::resize(thinH, *hMask, bgr.size(), 0.0, 0.0, cv::INTER_NEAREST);
  cv::resize(thinV, *vMask, bgr.size(), 0.0, 0.0, cv::INTER_NEAREST);
  return true;
}

const ActiveNeuralGridMasks* currentNeuralGridMasks() {
  return g_tlsHasNeuralMasks ? &g_tlsNeuralMasks : nullptr;
}

ScopedNeuralGridMasks::ScopedNeuralGridMasks(const cv::Mat& img, const cv::Mat& hMask,
                                             const cv::Mat& vMask) {
  if (img.empty() || hMask.empty() || vMask.empty() || hMask.size() != img.size() ||
      vMask.size() != img.size()) {
    return;
  }
  prev_ = g_tlsNeuralMasks;
  hadPrev_ = g_tlsHasNeuralMasks;
  g_tlsNeuralMasks = ActiveNeuralGridMasks{img.rows, img.cols, &hMask, &vMask};
  g_tlsHasNeuralMasks = true;
  installed_ = true;
}

ScopedNeuralGridMasks::~ScopedNeuralGridMasks() {
  if (!installed_) return;
  g_tlsNeuralMasks = prev_;
  g_tlsHasNeuralMasks = hadPrev_;
}

// ---------------------------------------------------------------------------
// 4. SuperResModel (RealESRGAN_x4v3)
// ---------------------------------------------------------------------------
SuperResModel::SuperResModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  inputName_ = eng_.inputNames().empty() ? std::string("input") : eng_.inputNames()[0];
}

cv::Mat SuperResModel::runTile4x(const cv::Mat& tileBgr) {
  const int H = tileBgr.rows;
  const int W = tileBgr.cols;
  const size_t plane = static_cast<size_t>(H) * static_cast<size_t>(W);
  Tensor in;
  in.shape = {1, 3, H, W};
  in.data.resize(3 * plane);
  float* dR = in.data.data();
  float* dG = dR + plane;
  float* dB = dG + plane;
  constexpr float kInv255 = 1.0f / 255.0f;
  for (int y = 0; y < H; ++y) {
    const uchar* row = tileBgr.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(W);
    for (int x = 0; x < W; ++x) {
      dR[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 2]) * kInv255;
      dG[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 1]) * kInv255;
      dB[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 0]) * kInv255;
    }
  }

  Tensor out;
  eng_.runSingleInto(in, out, /*shrinkCpuArena=*/true);
  if (out.shape.size() != 4 || out.shape[1] != 3 || out.data.empty()) return {};
  const int oH = out.shape[2];
  const int oW = out.shape[3];
  const size_t oPlane = static_cast<size_t>(oH) * static_cast<size_t>(oW);
  if (out.data.size() < 3 * oPlane) return {};

  cv::Mat res(oH, oW, CV_8UC3);
  const float* sR = out.data.data();
  const float* sG = sR + oPlane;
  const float* sB = sG + oPlane;
  for (int y = 0; y < oH; ++y) {
    uchar* dst = res.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(oW);
    for (int x = 0; x < oW; ++x) {
      dst[3 * x + 0] = clampU8(sB[off + static_cast<size_t>(x)] * 255.0f);
      dst[3 * x + 1] = clampU8(sG[off + static_cast<size_t>(x)] * 255.0f);
      dst[3 * x + 2] = clampU8(sR[off + static_cast<size_t>(x)] * 255.0f);
    }
  }
  return res;
}

cv::Mat SuperResModel::upscale(const cv::Mat& bgr, double targetScale, int tileSize) {
  if (bgr.empty() || bgr.channels() != 3) return bgr;
  const double scale = std::clamp(targetScale, 1.25, 4.0);
  const int H = bgr.rows;
  const int W = bgr.cols;

  cv::Mat sr4x;
  if (H <= tileSize && W <= tileSize) {
    sr4x = runTile4x(bgr);
    if (sr4x.empty()) return bgr;
  } else {
    constexpr int kPad = 12;
    sr4x = cv::Mat::zeros(H * 4, W * 4, CV_8UC3);
    for (int y0 = 0; y0 < H; y0 += tileSize) {
      const int y1 = std::min(H, y0 + tileSize);
      const int py0 = std::max(0, y0 - kPad);
      const int py1 = std::min(H, y1 + kPad);
      for (int x0 = 0; x0 < W; x0 += tileSize) {
        const int x1 = std::min(W, x0 + tileSize);
        const int px0 = std::max(0, x0 - kPad);
        const int px1 = std::min(W, x1 + kPad);
        cv::Mat tileOut = runTile4x(bgr(cv::Rect(px0, py0, px1 - px0, py1 - py0)));
        if (tileOut.empty()) return bgr;
        const cv::Rect validSrc((x0 - px0) * 4, (y0 - py0) * 4, (x1 - x0) * 4, (y1 - y0) * 4);
        const cv::Rect validDst(x0 * 4, y0 * 4, (x1 - x0) * 4, (y1 - y0) * 4);
        tileOut(validSrc).copyTo(sr4x(validDst));
      }
    }
  }

  if (scale >= 3.95) return sr4x;
  const int outW = std::max(1, static_cast<int>(std::lround(W * scale)));
  const int outH = std::max(1, static_cast<int>(std::lround(H * scale)));
  cv::Mat down;
  cv::resize(sr4x, down, cv::Size(outW, outH), 0.0, 0.0, cv::INTER_AREA);
  return down;
}

// ---------------------------------------------------------------------------
// 5. WatermarkDetModel (WatermarkDet_YOLO11)
// ---------------------------------------------------------------------------
WatermarkDetModel::WatermarkDetModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  inputName_ = eng_.inputNames().empty() ? std::string("images") : eng_.inputNames()[0];
}

std::vector<WatermarkBox> WatermarkDetModel::detect(const cv::Mat& bgr, double confThresh,
                                                    double iouThresh) {
  if (bgr.empty() || bgr.channels() != 3) return {};
  constexpr int kSz = 640;
  const int H = bgr.rows;
  const int W = bgr.cols;
  const double gain = std::min(static_cast<double>(kSz) / W, static_cast<double>(kSz) / H);
  const int newW = std::max(1, static_cast<int>(std::round(W * gain)));
  const int newH = std::max(1, static_cast<int>(std::round(H * gain)));
  const int padX = (kSz - newW) / 2;
  const int padY = (kSz - newH) / 2;

  cv::Mat resized, canvas(kSz, kSz, CV_8UC3, cv::Scalar(114, 114, 114));
  cv::resize(bgr, resized, cv::Size(newW, newH), 0.0, 0.0, cv::INTER_LINEAR);
  resized.copyTo(canvas(cv::Rect(padX, padY, newW, newH)));

  const size_t plane = static_cast<size_t>(kSz) * static_cast<size_t>(kSz);
  Tensor in;
  in.shape = {1, 3, kSz, kSz};
  in.data.resize(3 * plane);
  float* dR = in.data.data();
  float* dG = dR + plane;
  float* dB = dG + plane;
  constexpr float kInv255 = 1.0f / 255.0f;
  for (int y = 0; y < kSz; ++y) {
    const uchar* row = canvas.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(kSz);
    for (int x = 0; x < kSz; ++x) {
      dR[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 2]) * kInv255;
      dG[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 1]) * kInv255;
      dB[off + static_cast<size_t>(x)] = static_cast<float>(row[3 * x + 0]) * kInv255;
    }
  }

  Tensor out;
  eng_.runSingleInto(in, out, /*shrinkCpuArena=*/true);
  // Output shape: [1, 5, N] -> row 0=cx, 1=cy, 2=w, 3=h, 4=conf
  if (out.shape.size() != 3 || out.shape[1] < 5 || out.shape[2] <= 0) return {};
  const int N = out.shape[2];
  const float* cx = out.data.data();
  const float* cy = cx + N;
  const float* bw = cy + N;
  const float* bh = bw + N;
  const float* cf = bh + N;

  std::vector<WatermarkBox> cands;
  for (int i = 0; i < N; ++i) {
    const double sc = static_cast<double>(cf[i]);
    if (sc < confThresh) continue;
    const double x1 = (static_cast<double>(cx[i]) - 0.5 * bw[i] - padX) / gain;
    const double y1 = (static_cast<double>(cy[i]) - 0.5 * bh[i] - padY) / gain;
    const double x2 = (static_cast<double>(cx[i]) + 0.5 * bw[i] - padX) / gain;
    const double y2 = (static_cast<double>(cy[i]) + 0.5 * bh[i] - padY) / gain;
    const int ix1 = std::clamp(static_cast<int>(std::floor(x1)), 0, W - 1);
    const int iy1 = std::clamp(static_cast<int>(std::floor(y1)), 0, H - 1);
    const int ix2 = std::clamp(static_cast<int>(std::ceil(x2)), ix1 + 1, W);
    const int iy2 = std::clamp(static_cast<int>(std::ceil(y2)), iy1 + 1, H);
    if (ix2 - ix1 < 8 || iy2 - iy1 < 8) continue;
    cands.push_back({cv::Rect(ix1, iy1, ix2 - ix1, iy2 - iy1), sc});
  }

  std::sort(cands.begin(), cands.end(),
            [](const WatermarkBox& a, const WatermarkBox& b) { return a.score > b.score; });

  std::vector<WatermarkBox> kept;
  for (const auto& c : cands) {
    bool dup = false;
    for (const auto& k : kept) {
      const cv::Rect inter = c.rect & k.rect;
      const double ia = static_cast<double>(inter.area());
      const double ua = static_cast<double>(c.rect.area() + k.rect.area()) - ia;
      if (ua > 0.0 && (ia / ua) > iouThresh) {
        dup = true;
        break;
      }
    }
    if (!dup) kept.push_back(c);
  }
  return kept;
}

// ---------------------------------------------------------------------------
// 6. LaMaInpaintModel (Big-LaMa FP32, 512x512 Fourier-convolution inpainting)
// ---------------------------------------------------------------------------
LaMaInpaintModel::LaMaInpaintModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  const auto& ins = eng_.inputNames();
  imgInputName_ = ins.size() >= 1 ? ins[0] : std::string("image");
  maskInputName_ = ins.size() >= 2 ? ins[1] : std::string("mask");
  for (const auto& n : ins) {
    if (n.find("mask") != std::string::npos) maskInputName_ = n;
    else if (n.find("img") != std::string::npos || n.find("image") != std::string::npos)
      imgInputName_ = n;
  }
}

cv::Mat LaMaInpaintModel::runPatch512(const cv::Mat& patchBgr, const cv::Mat& patchMask) {
  constexpr int kSz = 512;
  cv::Mat img512, mask512;
  if (patchBgr.cols == kSz && patchBgr.rows == kSz) {
    img512 = patchBgr;
    mask512 = patchMask;
  } else {
    cv::resize(patchBgr, img512, cv::Size(kSz, kSz), 0.0, 0.0, cv::INTER_AREA);
    cv::resize(patchMask, mask512, cv::Size(kSz, kSz), 0.0, 0.0, cv::INTER_NEAREST);
  }

  constexpr size_t kPlane = static_cast<size_t>(kSz) * static_cast<size_t>(kSz);
  Tensor tImg, tMask;
  tImg.shape = {1, 3, kSz, kSz};
  tImg.data.resize(3 * kPlane);
  tMask.shape = {1, 1, kSz, kSz};
  tMask.data.resize(kPlane);

  float* dR = tImg.data.data();
  float* dG = dR + kPlane;
  float* dB = dG + kPlane;
  float* dM = tMask.data.data();
  constexpr float kInv255 = 1.0f / 255.0f;

  for (int y = 0; y < kSz; ++y) {
    const uchar* iRow = img512.ptr<uchar>(y);
    const uchar* mRow = mask512.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(kSz);
    for (int x = 0; x < kSz; ++x) {
      const size_t p = off + static_cast<size_t>(x);
      dR[p] = static_cast<float>(iRow[3 * x + 2]) * kInv255;
      dG[p] = static_cast<float>(iRow[3 * x + 1]) * kInv255;
      dB[p] = static_cast<float>(iRow[3 * x + 0]) * kInv255;
      dM[p] = (mRow[x] > 0) ? 1.0f : 0.0f;
    }
  }

  auto outs = eng_.run({{imgInputName_, tImg}, {maskInputName_, tMask}});
  if (outs.empty() || outs[0].shape.size() != 4 || outs[0].data.size() < 3 * kPlane) {
    return patchBgr.clone();
  }

  // Empirically verified: Carve/LaMa-ONNX lama_fp32.onnx outputs float32 RGB in [0, 255].
  // Guard automatically in case another LaMa export outputs [0, 1].
  const Tensor& out = outs[0];
  float maxVal = 0.0f;
  for (size_t i = 0; i < 3 * kPlane; i += 64) {
    if (out.data[i] > maxVal) maxVal = out.data[i];
  }
  const float scaleOut = (maxVal <= 1.5f) ? 255.0f : 1.0f;

  cv::Mat res512(kSz, kSz, CV_8UC3);
  const float* sR = out.data.data();
  const float* sG = sR + kPlane;
  const float* sB = sG + kPlane;
  for (int y = 0; y < kSz; ++y) {
    uchar* dst = res512.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(kSz);
    for (int x = 0; x < kSz; ++x) {
      const size_t p = off + static_cast<size_t>(x);
      dst[3 * x + 0] = clampU8(sB[p] * scaleOut);
      dst[3 * x + 1] = clampU8(sG[p] * scaleOut);
      dst[3 * x + 2] = clampU8(sR[p] * scaleOut);
    }
  }
  if (patchBgr.cols == kSz && patchBgr.rows == kSz) return res512;
  cv::Mat resizedOut;
  cv::resize(res512, resizedOut, patchBgr.size(), 0.0, 0.0, cv::INTER_CUBIC);
  return resizedOut;
}

cv::Mat LaMaInpaintModel::inpaint(const cv::Mat& bgr, const cv::Mat& mask8u) {
  if (bgr.empty() || mask8u.empty() || bgr.size() != mask8u.size() || bgr.channels() != 3) {
    return bgr;
  }
  if (cv::countNonZero(mask8u) == 0) return bgr;

  const int H = bgr.rows;
  const int W = bgr.cols;
  cv::Mat result = bgr.clone();

  // Slightly dilate mask to cover anti-aliased fringe pixels cleanly.
  cv::Mat workMask;
  cv::dilate(mask8u, workMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));

  // Group connected mask components into compact ROI clusters so small strokes/stamps run
  // at full 1:1 pixel resolution inside a 512x512 context window.
  cv::Mat labels, stats, centroids;
  const int nComp = cv::connectedComponentsWithStats(workMask, labels, stats, centroids, 8);
  std::vector<cv::Rect> rois;
  for (int i = 1; i < nComp; ++i) {
    const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
    const int y = stats.at<int>(i, cv::CC_STAT_TOP);
    const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
    const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
    if (w <= 0 || h <= 0) continue;
    rois.emplace_back(x, y, w, h);
  }
  if (rois.empty()) return result;

  // Merge nearby ROIs whose union fits inside 384x384 to cut redundant LaMa passes.
  bool merged = true;
  while (merged && rois.size() > 1) {
    merged = false;
    for (size_t i = 0; i < rois.size() && !merged; ++i) {
      for (size_t j = i + 1; j < rois.size(); ++j) {
        const cv::Rect uni = rois[i] | rois[j];
        const cv::Rect expI(rois[i].x - 48, rois[i].y - 48, rois[i].width + 96,
                            rois[i].height + 96);
        if ((expI & rois[j]).area() > 0 && uni.width <= 384 && uni.height <= 384) {
          rois[i] = uni;
          rois.erase(rois.begin() + static_cast<std::ptrdiff_t>(j));
          merged = true;
          break;
        }
      }
    }
  }

  // Cap cluster count (e.g. dense tiled watermark) -> fall back to 512x512 overlapping tiles.
  if (rois.size() > 8) {
    cv::Rect allRoi = rois[0];
    for (size_t i = 1; i < rois.size(); ++i) allRoi |= rois[i];
    rois = {allRoi};
  }

  for (const cv::Rect& r : rois) {
    // Expand ROI with generous context around the mask so Fourier convolutions infer grid/bg.
    const int pad = std::max(64, std::min(160, std::max(r.width, r.height) / 2));
    int side = std::max({r.width + 2 * pad, r.height + 2 * pad, 512});
    // If image is smaller than 512, take full image.
    const int cx = r.x + r.width / 2;
    const int cy = r.y + r.height / 2;
    const int rx0 = std::clamp(cx - side / 2, 0, std::max(0, W - std::min(W, side)));
    const int ry0 = std::clamp(cy - side / 2, 0, std::max(0, H - std::min(H, side)));
    const int rx1 = std::min(W, rx0 + side);
    const int ry1 = std::min(H, ry0 + side);
    const cv::Rect ctx(rx0, ry0, rx1 - rx0, ry1 - ry0);

    cv::Mat patchBgr = result(ctx).clone();
    cv::Mat patchMask = workMask(ctx).clone();
    cv::Mat inpainted = runPatch512(patchBgr, patchMask);

    // Smoothly feather only the masked pixels back into `result` so unmasked text stays intact.
    cv::Mat alpha;
    cv::GaussianBlur(patchMask, alpha, cv::Size(5, 5), 1.2);
    for (int y = 0; y < ctx.height; ++y) {
      const uchar* mRow = patchMask.ptr<uchar>(y);
      const uchar* aRow = alpha.ptr<uchar>(y);
      const uchar* sRow = inpainted.ptr<uchar>(y);
      uchar* dRow = result.ptr<uchar>(ctx.y + y) + ctx.x * 3;
      for (int x = 0; x < ctx.width; ++x) {
        if (mRow[x] == 0 && aRow[x] == 0) continue;
        const float a = (mRow[x] > 0) ? 1.0f : (static_cast<float>(aRow[x]) * (1.0f / 255.0f));
        const float inv = 1.0f - a;
        dRow[3 * x + 0] = clampU8(sRow[3 * x + 0] * a + dRow[3 * x + 0] * inv);
        dRow[3 * x + 1] = clampU8(sRow[3 * x + 1] * a + dRow[3 * x + 1] * inv);
        dRow[3 * x + 2] = clampU8(sRow[3 * x + 2] * a + dRow[3 * x + 2] * inv);
      }
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// 7. FormulaRecModel (PP-FormulaNet_plus-M)
// ---------------------------------------------------------------------------
FormulaRecModel::FormulaRecModel(const std::string& modelDir, EngineOptions opt)
    : eng_(modelDir, opt) {
  inputName_ = eng_.inputNames().empty() ? std::string("x") : eng_.inputNames()[0];
  parseFormulaVocabYaml(modelDir + "/inference.yml", idToToken_);
  // Fallback special tokens if YAML omitted them.
  if (idToToken_.size() < 4) idToToken_.resize(4);
  if (idToToken_[0].empty()) idToToken_[0] = "<s>";
  if (idToToken_[1].empty()) idToToken_[1] = "<pad>";
  if (idToToken_[2].empty()) idToToken_[2] = "</s>";
  if (idToToken_[3].empty()) idToToken_[3] = "<unk>";
}

std::string FormulaRecModel::decodeTokens(const std::vector<int64_t>& ids) const {
  std::string raw;
  for (int64_t id : ids) {
    if (id == 0 || id == 1) continue;  // <s> or <pad>
    if (id == 2) break;                // </s>
    if (id < 0 || static_cast<size_t>(id) >= idToToken_.size()) continue;
    const std::string& tok = idToToken_[static_cast<size_t>(id)];
    if (tok == "<s>" || tok == "<pad>" || tok == "<unk>") continue;
    if (tok == "</s>") break;
    raw += tok;
  }
  std::string s = decodeByteLevelBpe(raw);
  // Trim leading/trailing whitespace and clean redundant spaces.
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
  return s.substr(a, b - a);
}

std::string FormulaRecModel::recognize(const cv::Mat& bgrCrop, const std::atomic<bool>* cancel,
                                       int timeoutMs, bool* timedOut) {
  if (timedOut) *timedOut = false;
  if (bgrCrop.empty() || idToToken_.size() < 16) return {};

  // UniMERNetImgDecode + UniMERNetTestTransform:
  // 1) Convert to grayscale and normalize tinted/colored textbook backgrounds to clean white
  //    paper so PP-FormulaNet_plus-M (trained on white-background crops) never enters a
  //    runaway 512-token decoder loop on shaded callout boxes.
  cv::Mat gray;
  if (bgrCrop.channels() == 3) {
    cv::cvtColor(bgrCrop, gray, cv::COLOR_BGR2GRAY);
  } else {
    gray = bgrCrop.clone();
  }
  {
    std::vector<uchar> border;
    const int bh = gray.rows;
    const int bw = gray.cols;
    border.reserve(static_cast<size_t>(2 * (bw + bh)));
    const int strip = std::min(2, std::min(bw, bh));
    for (int y = 0; y < strip; ++y) {
      const uchar* top = gray.ptr<uchar>(y);
      const uchar* bot = gray.ptr<uchar>(bh - 1 - y);
      for (int x = 0; x < bw; ++x) {
        border.push_back(top[x]);
        border.push_back(bot[x]);
      }
    }
    for (int y = strip; y < bh - strip; ++y) {
      const uchar* row = gray.ptr<uchar>(y);
      for (int x = 0; x < strip; ++x) {
        border.push_back(row[x]);
        border.push_back(row[bw - 1 - x]);
      }
    }
    if (!border.empty()) {
      const size_t mid = border.size() / 2;
      std::nth_element(border.begin(), border.begin() + static_cast<ptrdiff_t>(mid), border.end());
      int bgLum = static_cast<int>(border[mid]);
      if (bgLum < 95) {
        // Dark-background inverted math banner: invert to light background first.
        gray = 255 - gray;
        bgLum = 255 - bgLum;
      }
      if (bgLum < 242 && bgLum >= 95) {
        std::vector<uchar> sample;
        const int stepY = std::max(1, bh / 48);
        const int stepX = std::max(1, bw / 48);
        for (int y = 0; y < bh; y += stepY) {
          const uchar* row = gray.ptr<uchar>(y);
          for (int x = 0; x < bw; x += stepX) sample.push_back(row[x]);
        }
        if (sample.size() >= 16) {
          const size_t i05 = (sample.size() * 5) / 100;
          std::nth_element(sample.begin(), sample.begin() + static_cast<ptrdiff_t>(i05), sample.end());
          const int inkLo = static_cast<int>(sample[i05]);
          const int hi = std::max(inkLo + 20, bgLum - 10);
          if (bgLum - inkLo >= 24 && hi > inkLo) {
            const double scaleN = 255.0 / static_cast<double>(hi - inkLo);
            for (int y = 0; y < bh; ++y) {
              uchar* row = gray.ptr<uchar>(y);
              for (int x = 0; x < bw; ++x) {
                const int v = static_cast<int>(std::lround((static_cast<int>(row[x]) - inkLo) * scaleN));
                row[x] = static_cast<uchar>(std::clamp(v, 0, 255));
              }
            }
          }
        }
      }
    }
  }
  cv::Mat inkMask = gray < 220;
  cv::Rect bb = cv::boundingRect(inkMask);
  if (bb.width >= 4 && bb.height >= 4) {
    const int pad = 4;
    const int x0 = std::max(0, bb.x - pad);
    const int y0 = std::max(0, bb.y - pad);
    const int x1 = std::min(gray.cols, bb.x + bb.width + pad);
    const int y1 = std::min(gray.rows, bb.y + bb.height + pad);
    gray = gray(cv::Rect(x0, y0, x1 - x0, y1 - y0));
  }

  // 2) Aspect-preserving resize to fit inside inputSize_ x inputSize_, centered on white canvas.
  const int S = inputSize_;
  const double scale =
      std::min(static_cast<double>(S) / std::max(1, gray.cols),
               static_cast<double>(S) / std::max(1, gray.rows));
  const int newW = std::clamp(static_cast<int>(std::round(gray.cols * scale)), 1, S);
  const int newH = std::clamp(static_cast<int>(std::round(gray.rows * scale)), 1, S);
  cv::Mat resized;
  cv::resize(gray, resized, cv::Size(newW, newH), 0.0, 0.0,
             scale < 1.0 ? cv::INTER_AREA : cv::INTER_CUBIC);
  cv::Mat canvas(S, S, CV_8UC1, cv::Scalar(255));
  const int ox = (S - newW) / 2;
  const int oy = (S - newH) / 2;
  resized.copyTo(canvas(cv::Rect(ox, oy, newW, newH)));

  // 3) Normalize: (v / 255.0 - 0.7931) / 0.1738 -> [1, 1, 384, 384] float32.
  const size_t plane = static_cast<size_t>(S) * static_cast<size_t>(S);
  Tensor in;
  in.shape = {1, 1, S, S};
  in.data.resize(plane);
  constexpr float kAlpha = static_cast<float>((1.0 / 255.0) / 0.1738);
  constexpr float kBeta = static_cast<float>(-0.7931 / 0.1738);
  for (int y = 0; y < S; ++y) {
    const uchar* row = canvas.ptr<uchar>(y);
    const size_t off = static_cast<size_t>(y) * static_cast<size_t>(S);
    for (int x = 0; x < S; ++x) {
      in.data[off + static_cast<size_t>(x)] = static_cast<float>(row[x]) * kAlpha + kBeta;
    }
  }

  Tensor out;
  bool didTimeout = false;
  eng_.runSingleInto(in, out, /*shrinkCpuArena=*/true, timeoutMs, cancel, &didTimeout);
  if (didTimeout) {
    if (timedOut) *timedOut = true;
    return {};
  }

  std::vector<int64_t> tokenIds;
  if (out.dtype == 1 && !out.raw.empty()) {
    const size_t n = out.raw.size() / sizeof(int64_t);
    const auto* ptr = reinterpret_cast<const int64_t*>(out.raw.data());
    tokenIds.assign(ptr, ptr + n);
  } else if (out.dtype == 2 && !out.raw.empty()) {
    const size_t n = out.raw.size() / sizeof(int32_t);
    const auto* ptr = reinterpret_cast<const int32_t*>(out.raw.data());
    tokenIds.reserve(n);
    for (size_t i = 0; i < n; ++i) tokenIds.push_back(static_cast<int64_t>(ptr[i]));
  } else if (out.dtype == 0 && !out.data.empty()) {
    tokenIds.reserve(out.data.size());
    for (float v : out.data) tokenIds.push_back(static_cast<int64_t>(std::llround(v)));
  }
  return decodeTokens(tokenIds);
}

// ---------------------------------------------------------------------------
// Global Lazy-Cached Neural Cleanup & Preprocessing Service
// ---------------------------------------------------------------------------
namespace {

struct NeuralServiceState {
  std::mutex mtx;
  NeuralModelPaths paths;
  std::unique_ptr<DocUnwarpModel> uvdoc;
  std::unique_ptr<SuperResModel> superRes;
  std::unique_ptr<WatermarkDetModel> wmDet;
  std::unique_ptr<LaMaInpaintModel> lama;
  std::string uvdocDirLoaded;
  std::string srDirLoaded;
  std::string wmDirLoaded;
  std::string lamaDirLoaded;
};

NeuralServiceState& neuralService() {
  static NeuralServiceState st;
  return st;
}

}  // namespace

void setNeuralServicePaths(const NeuralModelPaths& paths) {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (st.paths.uvdoc != paths.uvdoc) {
    st.uvdoc.reset();
    st.uvdocDirLoaded.clear();
  }
  if (st.paths.superRes != paths.superRes) {
    st.superRes.reset();
    st.srDirLoaded.clear();
  }
  if (st.paths.watermarkDet != paths.watermarkDet) {
    st.wmDet.reset();
    st.wmDirLoaded.clear();
  }
  if (st.paths.lama != paths.lama) {
    st.lama.reset();
    st.lamaDirLoaded.clear();
  }
  st.paths = paths;
}

NeuralModelPaths getNeuralServicePaths() {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  return st.paths;
}

void releaseNeuralServiceModels() {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  st.uvdoc.reset();
  st.superRes.reset();
  st.wmDet.reset();
  st.lama.reset();
  st.uvdocDirLoaded.clear();
  st.srDirLoaded.clear();
  st.wmDirLoaded.clear();
  st.lamaDirLoaded.clear();
}

bool hasNeuralInpaintModel() {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  return dirHasOnnx(st.paths.lama);
}

bool hasNeuralUnwarpModel() {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  return dirHasOnnx(st.paths.uvdoc);
}

bool hasNeuralSuperResModel() {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  return dirHasOnnx(st.paths.superRes);
}

bool tryNeuralUnwarp(const cv::Mat& bgr, cv::Mat& outBgr) {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (!dirHasOnnx(st.paths.uvdoc)) return false;
  try {
    if (!st.uvdoc || st.uvdocDirLoaded != st.paths.uvdoc) {
      StageTimer lt("load_uvdoc");
      st.uvdoc = std::make_unique<DocUnwarpModel>(st.paths.uvdoc);
      st.uvdocDirLoaded = st.paths.uvdoc;
    }
    StageTimer rt("run_uvdoc");
    outBgr = st.uvdoc->unwarp(bgr);
    return !outBgr.empty();
  } catch (const std::exception& e) {
    TR_LOG_WARN("dl_models", "UVDoc unwarp failed, falling back to CV: %s", e.what());
    return false;
  } catch (...) {
    return false;
  }
}

bool tryNeuralSuperRes(const cv::Mat& bgr, double targetScale, cv::Mat& outBgr) {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (!dirHasOnnx(st.paths.superRes)) return false;
  try {
    if (!st.superRes || st.srDirLoaded != st.paths.superRes) {
      StageTimer lt("load_superres");
      st.superRes = std::make_unique<SuperResModel>(st.paths.superRes);
      st.srDirLoaded = st.paths.superRes;
    }
    StageTimer rt("run_superres");
    outBgr = st.superRes->upscale(bgr, targetScale);
    return !outBgr.empty();
  } catch (const std::exception& e) {
    TR_LOG_WARN("dl_models", "SuperRes failed, falling back to CV: %s", e.what());
    return false;
  } catch (...) {
    return false;
  }
}

bool tryNeuralDetectWatermarks(const cv::Mat& bgr, std::vector<WatermarkBox>& outBoxes,
                               double confThresh) {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (!dirHasOnnx(st.paths.watermarkDet)) return false;
  try {
    if (!st.wmDet || st.wmDirLoaded != st.paths.watermarkDet) {
      StageTimer lt("load_wmdet");
      st.wmDet = std::make_unique<WatermarkDetModel>(st.paths.watermarkDet);
      st.wmDirLoaded = st.paths.watermarkDet;
    }
    StageTimer rt("run_wmdet");
    outBoxes = st.wmDet->detect(bgr, confThresh);
    return true;
  } catch (const std::exception& e) {
    TR_LOG_WARN("dl_models", "WatermarkDet failed: %s", e.what());
    return false;
  } catch (...) {
    return false;
  }
}

bool tryNeuralInpaint(const cv::Mat& bgr, const cv::Mat& mask8u, cv::Mat& outBgr) {
  auto& st = neuralService();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (!dirHasOnnx(st.paths.lama)) return false;
  try {
    if (!st.lama || st.lamaDirLoaded != st.paths.lama) {
      StageTimer lt("load_lama");
      st.lama = std::make_unique<LaMaInpaintModel>(st.paths.lama);
      st.lamaDirLoaded = st.paths.lama;
    }
    StageTimer rt("run_lama");
    outBgr = st.lama->inpaint(bgr, mask8u);
    return !outBgr.empty();
  } catch (const std::exception& e) {
    TR_LOG_WARN("dl_models", "LaMa inpaint failed, falling back to CV: %s", e.what());
    return false;
  } catch (...) {
    return false;
  }
}

}  // namespace tr
