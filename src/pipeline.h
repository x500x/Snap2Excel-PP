#pragma once
// End-to-end table recognition pipeline, mirroring paddlex 3.8.0
// TableRecognitionPipelineV2 (use_layout_detection=False, no doc preprocessor).
#include <opencv2/core.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "models.h"

namespace tr {

// ---------------------------------------------------------------------------
// Table classification (PP-LCNet_x1_0_table_cls)
// ---------------------------------------------------------------------------
class ClsModel {
 public:
  ClsModel(const std::string& dir) : eng_(dir) {
    YamlPtr y = loadYaml(dir + "/inference.yml");
    const auto& pp = y->at("PostProcess").at("Topk");
    if (pp.has("label_list"))
      for (const auto& e : pp.at("label_list").seq) labels_.push_back(e->str());
  }

  // Returns the label of the argmax score.
  std::string classify(const cv::Mat& bgrIn) {
    cv::Mat bgr;
    cv::cvtColor(bgrIn, bgr, cv::COLOR_BGR2RGB);  // ReadImage(format="RGB")
    // ResizeImage resize_short=256, CropImage size=224 (center), Normalize, ToCHW.
    int h = bgr.rows, w = bgr.cols;
    double scale = 256.0 / std::min(h, w);
    int hResize = (int)pyRound(h * scale);
    int wResize = (int)pyRound(w * scale);
    cv::Mat resized;
    cv::resize(bgr, resized, cv::Size(wResize, hResize));

    int cw = 224, ch = 224;
    int x1 = std::max(0, (resized.cols - cw) / 2);
    int y1 = std::max(0, (resized.rows - ch) / 2);
    cv::Mat cropped = resized(cv::Rect(x1, y1, cw, ch)).clone();

    cv::Mat f;
    cropped.convertTo(f, CV_32FC3);
    std::vector<cv::Mat> chans;
    cv::split(f, chans);
    const double mean[3] = {0.485, 0.456, 0.406};
    const double stdv[3] = {0.229, 0.224, 0.225};
    for (int c = 0; c < 3; ++c) {
      float alpha = (float)((1.0 / 255.0) / stdv[c]);
      float beta = (float)(-mean[c] / stdv[c]);
      chans[c] = chans[c] * alpha + beta;
    }
    Tensor in;
    in.shape = {1, 3, ch, cw};
    in.data.resize((size_t)3 * ch * cw);
    for (int c = 0; c < 3; ++c)
      std::memcpy(in.data.data() + (size_t)c * ch * cw, chans[c].ptr<float>(),
                  sizeof(float) * (size_t)ch * cw);

    Tensor out = eng_.runSingle(in);
    int best = 0;
    for (int i = 1; i < (int)out.data.size(); ++i)
      if (out.data[i] > out.data[best]) best = i;
    return labels_.empty() ? std::to_string(best) : labels_[best];
  }

 private:
  Engine eng_;
  std::vector<std::string> labels_;
};

// ---------------------------------------------------------------------------
// Table cell detection (RT-DETR-L)
// ---------------------------------------------------------------------------
class CellDetModel {
 public:
  CellDetModel(const std::string& dir) : eng_(dir) {
    YamlPtr y = loadYaml(dir + "/inference.yml");
    if (y->has("label_list"))
      for (const auto& e : y->at("label_list").seq) labels_.push_back(e->str());
  }

  // Returns cell boxes [x1,y1,x2,y2] filtered by score, in original image coordinates.
  std::vector<Box> detect(const cv::Mat& bgrIn, double threshold) {
    cv::Mat bgr;
    cv::cvtColor(bgrIn, bgr, cv::COLOR_BGR2RGB);  // ReadImage(format="RGB")
    int h = bgr.rows, w = bgr.cols;
    const int target = 640;
    // Resize (keep_ratio=False) -> (640, 640); Normalize none; Permute.
    cv::Mat resized;
    cv::resize(bgr, resized, cv::Size(target, target), 0, 0, cv::INTER_CUBIC);

    Tensor img;
    img.shape = {1, 3, target, target};
    img.data.resize((size_t)3 * target * target);
    std::vector<cv::Mat> chans;
    cv::split(resized, chans);
    for (int c = 0; c < 3; ++c) {
      const uint8_t* src = chans[c].ptr<uint8_t>();
      float* dst = img.data.data() + (size_t)c * target * target;
      for (size_t k = 0; k < (size_t)target * target; ++k) dst[k] = (float)src[k] * (1.0f / 255.0f);
    }

    Tensor imShape;
    imShape.shape = {1, 2};
    imShape.data = {(float)target, (float)target};
    // ToBatch reverses scale_factors -> [h_scale, w_scale].
    Tensor scaleFactor;
    scaleFactor.shape = {1, 2};
    scaleFactor.data = {(float)target / h, (float)target / w};

    auto outs = eng_.run({{"im_shape", imShape}, {"image", img}, {"scale_factor", scaleFactor}});
    const Tensor& boxes = outs[0];  // (N, 6) [cls, score, x1, y1, x2, y2]
    std::vector<Box> result;
    int n = boxes.shape[0];
    for (int i = 0; i < n; ++i) {
      double cls = boxes.data[(size_t)i * 6 + 0];
      double score = boxes.data[(size_t)i * 6 + 1];
      if (!(score > threshold) || !(cls > -1)) continue;
      double x1 = boxes.data[(size_t)i * 6 + 2];
      double y1 = boxes.data[(size_t)i * 6 + 3];
      double x2 = boxes.data[(size_t)i * 6 + 4];
      double y2 = boxes.data[(size_t)i * 6 + 5];
      x1 = std::max(0.0, x1);
      y1 = std::max(0.0, y1);
      x2 = std::min((double)w, x2);
      y2 = std::min((double)h, y2);
      if (x2 <= x1 || y2 <= y1) continue;
      result.push_back({x1, y1, x2, y2});
    }
    return result;
  }

 private:
  Engine eng_;
  std::vector<std::string> labels_;
};

// ---------------------------------------------------------------------------
// OCR pipeline (detect -> sort -> crop -> recognize)
// ---------------------------------------------------------------------------
struct OcrBox {
  std::vector<cv::Point> poly;  // 4 int points
  Box rect;                     // bounding rect (int)
  std::string text;
  double score = 0;
};

// SortQuadBoxes: sort by (y of first point, x of first point), then bubble neighbouring
// boxes whose first-point y differ by < 10 to the left.
inline std::vector<std::vector<cv::Point>> sortQuadBoxes(std::vector<std::vector<cv::Point>> polys) {
  std::stable_sort(polys.begin(), polys.end(),
                   [](const std::vector<cv::Point>& a, const std::vector<cv::Point>& b) {
                     if (a[0].y != b[0].y) return a[0].y < b[0].y;
                     return a[0].x < b[0].x;
                   });
  int n = (int)polys.size();
  for (int i = 0; i < n - 1; ++i) {
    for (int j = i; j >= 0; --j) {
      if (std::abs(polys[j + 1][0].y - polys[j][0].y) < 10 && polys[j + 1][0].x < polys[j][0].x)
        std::swap(polys[j], polys[j + 1]);
      else
        break;
    }
  }
  return polys;
}

class OcrPipeline {
 public:
  OcrPipeline(const std::string& detDir, const std::string& recDir)
      : det_(detDir), rec_(recDir) {
    // Effective params from table_recognition_v2.yaml GeneralOCR TextDetection.
    det_.config().limitSideLen = 960;
    det_.config().limitType = "max";
    det_.config().maxSideLimit = 4000;
    det_.config().thresh = 0.3;
    det_.config().boxThresh = 0.4;
    det_.config().unclipRatio = 1.5;
  }

  std::vector<OcrBox> run(const cv::Mat& bgr) {
    std::vector<double> scores;
    auto polys = det_.run(bgr, &scores);
    polys = sortQuadBoxes(polys);

    // Crop every poly, sort crops by aspect ratio, recognize, then map back.
    struct Item { int idx; double ratio; };
    std::vector<Item> order;
    std::vector<cv::Mat> crops(polys.size());
    for (int i = 0; i < (int)polys.size(); ++i) {
      crops[i] = cropByQuad(bgr, polys[i]);
      double ratio = (double)crops[i].cols / (double)crops[i].rows;
      order.push_back({i, ratio});
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const Item& a, const Item& b) { return a.ratio < b.ratio; });

    std::vector<RecModel::Result> results(polys.size());
    for (const auto& it : order) results[it.idx] = rec_.recognize(crops[it.idx]);

    std::vector<OcrBox> out;
    for (int i = 0; i < (int)polys.size(); ++i) {
      // text_rec_score_thresh = 0: keep everything (including empty text with score 0).
      if (results[i].score < 0.0) continue;
      OcrBox b;
      b.poly = polys[i];
      int x1 = b.poly[0].x, x2 = b.poly[0].x, y1 = b.poly[0].y, y2 = b.poly[0].y;
      for (const auto& p : b.poly) {
        x1 = std::min(x1, p.x); x2 = std::max(x2, p.x);
        y1 = std::min(y1, p.y); y2 = std::max(y2, p.y);
      }
      b.rect = {(double)x1, (double)y1, (double)x2, (double)y2};
      b.text = results[i].text;
      b.score = results[i].score;
      out.push_back(std::move(b));
    }
    return out;
  }

 private:
  DetModel det_;
  RecModel rec_;
};

// ---------------------------------------------------------------------------
// Table post-processing (mirrors table_recognition_post_processing_v2.py)
// ---------------------------------------------------------------------------
struct CellBox {
  double x1, y1, x2, y2;
};

inline double computeInter(const CellBox& a, const CellBox& b) {
  double xl = std::max(a.x1, b.x1);
  double yt = std::max(a.y1, b.y1);
  double xr = std::min(a.x2, b.x2);
  double yb = std::min(a.y2, b.y2);
  double iw = std::max(0.0, xr - xl);
  double ih = std::max(0.0, yb - yt);
  double inter = iw * ih;
  double bArea = (b.x2 - b.x1) * (b.y2 - b.y1);
  if (bArea == 0) return 0;
  return inter / bArea;
}

// sort_table_cells_boxes: group into rows (tolerance 10 on y1), sort each row by x1.
inline void sortTableCellsBoxes(const std::vector<CellBox>& boxes, std::vector<CellBox>* sorted,
                                std::vector<int>* flag) {
  std::vector<CellBox> byY = boxes;
  std::stable_sort(byY.begin(), byY.end(), [](const CellBox& a, const CellBox& b) { return a.y1 < b.y1; });
  std::vector<std::vector<CellBox>> rows;
  std::vector<CellBox> currentRow;
  bool haveY = false;
  double currentY = 0;
  for (const auto& box : byY) {
    if (!haveY) { currentRow.push_back(box); currentY = box.y1; haveY = true; }
    else if (std::fabs(box.y1 - currentY) <= 10) currentRow.push_back(box);
    else {
      std::stable_sort(currentRow.begin(), currentRow.end(),
                       [](const CellBox& a, const CellBox& b) { return a.x1 < b.x1; });
      rows.push_back(currentRow);
      currentRow = {box};
      currentY = box.y1;
    }
  }
  if (!currentRow.empty()) {
    std::stable_sort(currentRow.begin(), currentRow.end(),
                     [](const CellBox& a, const CellBox& b) { return a.x1 < b.x1; });
    rows.push_back(currentRow);
  }
  sorted->clear();
  flag->clear();
  flag->push_back(0);
  for (size_t i = 0; i < rows.size(); ++i) {
    sorted->insert(sorted->end(), rows[i].begin(), rows[i].end());
    flag->push_back(flag->back() + (int)rows[i].size());
  }
}

inline std::vector<int> findRowStartIndex(const std::vector<std::string>& html) {
  std::vector<int> rowStart;
  int current = 0;
  bool insideRow = false;
  for (const auto& kw : html) {
    if (kw == "<tr>") insideRow = true;
    else if (kw == "</tr>") insideRow = false;
    else if ((kw == "<td></td>" || kw == "</td>") && insideRow) {
      rowStart.push_back(current);
      insideRow = false;
    }
    if (kw == "<td></td>" || kw == "</td>") current++;
  }
  return rowStart;
}

inline std::vector<int> mapAndGetMax(const std::vector<int>& tableCellsFlag,
                                     const std::vector<int>& rowStartIndex) {
  std::vector<int> maxValues;
  int i = 0;
  bool haveMax = false;
  int maxValue = 0;
  for (size_t j = 0; j < rowStartIndex.size(); ++j) {
    while (i < (int)tableCellsFlag.size() && tableCellsFlag[i] <= rowStartIndex[j]) {
      if (!haveMax || tableCellsFlag[i] > maxValue) { maxValue = tableCellsFlag[i]; haveMax = true; }
      i++;
    }
    maxValues.push_back(haveMax ? maxValue : rowStartIndex[j]);
  }
  return maxValues;
}

inline std::vector<std::map<int, std::vector<int>>> matchTableAndOcr(
    const std::vector<CellBox>& cells, const std::vector<CellBox>& ocrBoxes,
    const std::vector<int>& flags, const std::vector<int>& rowStart) {
  std::vector<std::map<int, std::vector<int>>> allMatched;
  for (int k = 0; k < (int)flags.size() - 1; ++k) {
    std::map<int, std::vector<int>> matched;
    for (int i = 0; i < flags[k + 1] - flags[k]; ++i) {
      const CellBox& tb = cells[flags[k] + i];
      for (int j = 0; j < (int)ocrBoxes.size(); ++j) {
        if (computeInter(tb, ocrBoxes[j]) > 0.7) matched[i].push_back(j);
      }
    }
    int realLen = matched.empty() ? 0 : (matched.rbegin()->first + 1);
    if (flags[k + 1] < rowStart[k + 1]) {
      for (int s = 0; s < rowStart[k + 1] - flags[k + 1]; ++s) matched[realLen + s] = {};
    } else if (flags[k + 1] > rowStart[k + 1]) {
      for (int s = 0; s < flags[k + 1] - rowStart[k + 1]; ++s) {
        // Python appends the (possibly missing) list object itself; replicate faithfully.
        auto it = matched.find(realLen + s);
        if (it != matched.end()) matched[realLen - 1].insert(matched[realLen - 1].end(),
                                                             it->second.begin(), it->second.end());
      }
    }
    allMatched.push_back(matched);
  }
  return allMatched;
}

inline std::string getHtmlResult(const std::vector<std::map<int, std::vector<int>>>& allMatched,
                                 const std::vector<std::string>& ocrTexts,
                                 const std::vector<std::string>& structure,
                                 const std::vector<int>& tableCellsFlag) {
  std::string predHtml;
  int tdIndex = 0, tdCount = 0, matchedListIndex = 0;
  for (int i = 0; i < 3; ++i) predHtml += structure[i];
  std::vector<std::string> tableStructure(structure.begin() + 3, structure.end() - 3);
  for (const auto& tag : tableStructure) {
    const auto& matchedIndex = allMatched[matchedListIndex];
    if (tag.find("</td>") != std::string::npos) {
      if (tag == "<td></td>") predHtml += "<td>";
      auto it = matchedIndex.find(tdIndex);
      if (it != matchedIndex.end()) {
        if (it->second.empty()) continue;
        bool bWith = false;
        const std::string& firstContent = ocrTexts[it->second[0]];
        if (firstContent.find("<b>") != std::string::npos && it->second.size() > 1) {
          bWith = true;
          predHtml += "<b>";
        }
        for (size_t k = 0; k < it->second.size(); ++k) {
          std::string content = ocrTexts[it->second[k]];
          if (it->second.size() > 1) {
            if (content.empty()) continue;
            if (content[0] == ' ') content = content.substr(1);
            if (content.find("<b>") != std::string::npos) content = content.substr(3);
            if (content.find("</b>") != std::string::npos) content = content.substr(0, content.size() - 4);
            if (content.empty()) continue;
            if (k != it->second.size() - 1 && (content.empty() || content.back() != ' ')) content += " ";
          }
          predHtml += content;
        }
        if (bWith) predHtml += "</b>";
      }
      if (tag == "<td></td>") predHtml += "</td>";
      else predHtml += tag;
      tdIndex++;
      tdCount++;
      if (tdCount >= tableCellsFlag[matchedListIndex + 1] &&
          matchedListIndex < (int)allMatched.size() - 1) {
        matchedListIndex++;
        tdIndex = 0;
      }
    } else {
      predHtml += tag;
    }
  }
  for (int i = (int)structure.size() - 3; i < (int)structure.size(); ++i) predHtml += structure[i];
  return predHtml;
}

}  // namespace tr

