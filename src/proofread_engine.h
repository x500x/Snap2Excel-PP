#pragma once
// REV-01, REV-02, REV-04 & ARCH-01 Step 1:
// Window-independent proofreading engine shared by GUI toolbar, F8/Shift+F8 navigation,
// cell highlight, hover tooltips, status bar, and export summaries.
//
// Core invariants (PLAN.md REV-01/REV-02):
//   1. Separate modelConf (<0 = unknown), userEdited, userVerified (bound to text hash),
//      and rule/SUM conflicts. Editing a cell NEVER fakes modelConf = 1.0f.
//   2. Unknown confidence cells and 0 applicable SUM checks NEVER report "all good".
//   3. Merge-covered slave cells are never double-counted.
//   4. Multiple issues on the same cell count as ONE flagged cell while listing ALL reasons.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "financial_value.h"
#include "ooxml_common.h"

namespace tr {
namespace proofread {

constexpr float kLowConfWarnThreshold = 0.85f;
constexpr float kLowConfCritThreshold = 0.72f;

inline uint64_t fnv1a64(const std::string& s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

// Source provenance for REV-04 bidirectional image/PDF localization.
struct CellSourceOrigin {
  int sourcePage = 0;         // 0-based page index (for PDFs / cross-page merged tables)
  int sourceTableIdx = 0;     // 0-based table index on page
  CellNormRect normBox;       // [0..1] box in page/image coordinate space
  bool hasExactBox = false;   // false when non-invertible transform -> localize page/table only
  std::string transformNote;  // e.g. "direct", "pdf_norm", "non_invertible_page_only"
};

// Independent cell-level proofreading metadata (never conflates model score with human action).
struct CellProofreadMeta {
  float modelConf = -1.0f;         // < 0.0f => unknown / unscored; [0..1] => raw OCR score (read-only after recognition)
  bool userEdited = false;         // true if user modified text from original recognition
  bool userVerified = false;       // true if user explicitly confirmed this cell
  uint64_t verifiedTextHash = 0;   // FNV-1a hash of the text that was confirmed (mismatch auto-invalidates verification)
  uint64_t verifiedSourceRev = 0;  // source revision when confirmed
  bool userForceText = false;      // REV-03: user requested preserving cell as text across all exports
  bool flaggedManual = false;      // REV-04: user marked as "pending further confirmation"
  CellSourceOrigin origin;

  bool isVerificationValidFor(const std::string& currentText) const {
    return userVerified && verifiedTextHash == fnv1a64(currentText);
  }

  void markVerified(const std::string& currentText, uint64_t rev = 0) {
    userVerified = true;
    verifiedTextHash = fnv1a64(currentText);
    verifiedSourceRev = rev;
    flaggedManual = false;
  }

  void onTextModified(const std::string& newText) {
    userEdited = true;
    if (userVerified && verifiedTextHash != fnv1a64(newText)) {
      userVerified = false;
      verifiedTextHash = 0;
    }
  }

  bool operator==(const CellProofreadMeta& o) const {
    return std::fabs(modelConf - o.modelConf) < 1e-5f &&
           userEdited == o.userEdited &&
           userVerified == o.userVerified &&
           verifiedTextHash == o.verifiedTextHash &&
           verifiedSourceRev == o.verifiedSourceRev &&
           userForceText == o.userForceText &&
           flaggedManual == o.flaggedManual &&
           origin.sourcePage == o.origin.sourcePage &&
           origin.sourceTableIdx == o.origin.sourceTableIdx &&
           origin.hasExactBox == o.origin.hasExactBox &&
           std::fabs(origin.normBox.x0 - o.origin.normBox.x0) < 1e-5f &&
           std::fabs(origin.normBox.y0 - o.origin.normBox.y0) < 1e-5f &&
           std::fabs(origin.normBox.x1 - o.origin.normBox.x1) < 1e-5f &&
           std::fabs(origin.normBox.y1 - o.origin.normBox.y1) < 1e-5f;
  }
  bool operator!=(const CellProofreadMeta& o) const { return !(*this == o); }
};

enum class FlagReasonKind : uint8_t {
  LowConfidence = 0,
  VeryLowConfidence = 1,
  SumMismatch = 2,
  SumUnitOrCurrencyConflict = 3,
  FinancialRuleWarning = 4,
  UserFlagged = 5,
  SuspectedMissingCell = 6,
};

struct CellFlagItem {
  int sheetIdx = 0;
  int row = -1;
  int col = -1;
  float modelConf = -1.0f;
  bool userEdited = false;
  bool userVerified = false;
  bool hasSumMismatch = false;
  bool hasRuleConflict = false;
  std::vector<FlagReasonKind> kinds;
  std::vector<std::string> reasons;  // ALL human-readable reasons for this cell

  bool isCritical() const {
    for (FlagReasonKind k : kinds) {
      if (k == FlagReasonKind::SumMismatch || k == FlagReasonKind::VeryLowConfidence) return true;
    }
    return false;
  }
};

struct SheetProofreadReport {
  int sheetIdx = 0;
  std::string sheetName;
  int rows = 0;
  int cols = 0;

  int totalContentCells = 0;     // non-empty, non-covered cells
  int scoredCells = 0;           // content cells with modelConf >= 0
  int unscoredCells = 0;         // content cells with modelConf < 0 (unknown!)
  int verifiedCells = 0;         // content cells with active valid userVerified
  int editedCells = 0;

  int sumChecksApplicable = 0;   // Matched + Mismatch
  int sumChecksMatched = 0;
  int sumChecksMismatched = 0;
  int sumChecksSkippedConflict = 0;

  int ruleWarningsCount = 0;
  int lowConfFlaggedCount = 0;

  // Deduplicated flagged cells in stable row-major order (1 entry per cell even with multiple reasons)
  std::vector<CellFlagItem> flagged;
  // Dense lookup grid for O(1) cell rendering/tooltip lookup (-1 = not flagged, else index in `flagged`)
  std::vector<std::vector<int>> flagIndexGrid;
  // Full sum audits & rule warnings for detail inspection / export
  std::vector<fin::FinancialSumAudit> sumAudits;
  std::vector<fin::FinancialRuleWarning> ruleWarnings;

  const CellFlagItem* flagAt(int r, int c) const {
    if (r < 0 || r >= (int)flagIndexGrid.size() || c < 0 || c >= (int)flagIndexGrid[(size_t)r].size()) {
      return nullptr;
    }
    const int idx = flagIndexGrid[(size_t)r][(size_t)c];
    if (idx < 0 || idx >= (int)flagged.size()) return nullptr;
    return &flagged[(size_t)idx];
  }
};

struct WorkbookProofreadReport {
  std::vector<SheetProofreadReport> sheets;
  int totalContentCells = 0;
  int scoredCells = 0;
  int unscoredCells = 0;
  int verifiedCells = 0;
  int sumChecksApplicable = 0;
  int sumChecksMatched = 0;
  int sumChecksMismatched = 0;
  int totalFlaggedCells = 0;
};

struct SheetProofreadInput {
  int sheetIdx = 0;
  std::string sheetName;
  const std::vector<std::vector<std::string>>* grid = nullptr;
  const std::vector<std::vector<CellSpan>>* spans = nullptr;
  const std::vector<std::vector<CellProofreadMeta>>* meta = nullptr;
  // Optional legacy fallback when meta is not yet populated
  const std::vector<std::vector<float>>* legacyConf = nullptr;
  bool enableFinancialRules = true;
};

inline SheetProofreadReport analyzeSheet(const SheetProofreadInput& in) {
  SheetProofreadReport rep;
  rep.sheetIdx = in.sheetIdx;
  rep.sheetName = in.sheetName;
  if (!in.grid || in.grid->empty()) return rep;

  const auto& grid = *in.grid;
  const int R = static_cast<int>(grid.size());
  int C = 0;
  for (const auto& row : grid) C = std::max(C, static_cast<int>(row.size()));
  rep.rows = R;
  rep.cols = C;
  if (C <= 0) return rep;

  rep.flagIndexGrid.assign((size_t)R, std::vector<int>((size_t)C, -1));

  auto isCovered = [&](int r, int c) -> bool {
    return in.spans && r < (int)in.spans->size() && c < (int)(*in.spans)[(size_t)r].size() &&
           (*in.spans)[(size_t)r][(size_t)c].anchorRow >= 0;
  };
  auto metaAt = [&](int r, int c) -> CellProofreadMeta {
    if (in.meta && r < (int)in.meta->size() && c < (int)(*in.meta)[(size_t)r].size()) {
      return (*in.meta)[(size_t)r][(size_t)c];
    }
    CellProofreadMeta m;
    if (in.legacyConf && r < (int)in.legacyConf->size() &&
        c < (int)(*in.legacyConf)[(size_t)r].size()) {
      m.modelConf = (*in.legacyConf)[(size_t)r][(size_t)c];
    }
    return m;
  };

  // Run financial SUM audit & optional rules
  if (R >= 3 && C >= 2) {
    rep.sumAudits = fin::auditFinancialSums(grid, in.spans);
  }
  if (in.enableFinancialRules && R >= 2) {
    rep.ruleWarnings = fin::auditFinancialRules(grid, in.spans);
  }

  for (const auto& sa : rep.sumAudits) {
    if (sa.status == fin::SumCheckStatus::Matched) {
      ++rep.sumChecksApplicable;
      ++rep.sumChecksMatched;
    } else if (sa.status == fin::SumCheckStatus::Mismatch) {
      ++rep.sumChecksApplicable;
      ++rep.sumChecksMismatched;
    } else if (sa.status == fin::SumCheckStatus::SkippedMixedCurrency ||
               sa.status == fin::SumCheckStatus::SkippedMixedUnit) {
      ++rep.sumChecksSkippedConflict;
    }
  }
  rep.ruleWarningsCount = static_cast<int>(rep.ruleWarnings.size());

  // Build per-cell consolidated flags in stable row-major order
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) {
      if (isCovered(r, c)) continue;
      const std::string text = (c < (int)grid[(size_t)r].size()) ? grid[(size_t)r][(size_t)c] : "";
      const CellProofreadMeta m = metaAt(r, c);
      const bool nonEmpty = !text.empty();
      const bool verified = m.isVerificationValidFor(text);

      if (nonEmpty) {
        ++rep.totalContentCells;
        if (m.modelConf >= 0.0f) ++rep.scoredCells;
        else ++rep.unscoredCells;
        if (verified) ++rep.verifiedCells;
        if (m.userEdited) ++rep.editedCells;
      }

      CellFlagItem item;
      item.sheetIdx = in.sheetIdx;
      item.row = r;
      item.col = c;
      item.modelConf = m.modelConf;
      item.userEdited = m.userEdited;
      item.userVerified = verified;

      // 1. Confidence check (skipped for unknown < 0, suppressed ONLY if explicitly userVerified on current text)
      if (nonEmpty && m.modelConf >= 0.0f && m.modelConf < kLowConfWarnThreshold && !verified) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "OCR 置信度偏低 (%.0f%%)", m.modelConf * 100.0f);
        item.kinds.push_back(m.modelConf < kLowConfCritThreshold
                                 ? FlagReasonKind::VeryLowConfidence
                                 : FlagReasonKind::LowConfidence);
        item.reasons.push_back(buf);
        ++rep.lowConfFlaggedCount;
      }

      // 2. Independent SUM check (user editing a cell does NOT suppress an active arithmetic mismatch!)
      for (const auto& sa : rep.sumAudits) {
        if (sa.row == r && sa.col == c) {
          if (sa.status == fin::SumCheckStatus::Mismatch) {
            item.hasSumMismatch = true;
            item.hasRuleConflict = true;
            item.kinds.push_back(FlagReasonKind::SumMismatch);
            item.reasons.push_back(sa.detail);
          } else if (sa.status == fin::SumCheckStatus::SkippedMixedCurrency ||
                     sa.status == fin::SumCheckStatus::SkippedMixedUnit) {
            item.hasRuleConflict = true;
            item.kinds.push_back(FlagReasonKind::SumUnitOrCurrencyConflict);
            item.reasons.push_back(sa.detail);
          }
        }
      }

      // 3. Independent financial business rules
      for (const auto& rw : rep.ruleWarnings) {
        if (rw.row == r && rw.col == c) {
          // Ambiguous format or OCR confusion can be dismissed once explicitly verified;
          // active running-balance mismatch stays visible until resolved!
          const bool suppressible =
              (rw.kind == fin::RuleWarningKind::AmbiguousValueFormat ||
               rw.kind == fin::RuleWarningKind::OcrDigitConfusion ||
               rw.kind == fin::RuleWarningKind::IdLengthAnomaly);
          if (suppressible && verified) continue;
          item.hasRuleConflict = true;
          item.kinds.push_back(FlagReasonKind::FinancialRuleWarning);
          item.reasons.push_back(rw.message);
        }
      }

      // 4. Explicit user pending flag
      if (m.flaggedManual) {
        item.kinds.push_back(FlagReasonKind::UserFlagged);
        item.reasons.push_back("已手动标记待确认");
      }

      if (!item.kinds.empty()) {
        rep.flagIndexGrid[(size_t)r][(size_t)c] = static_cast<int>(rep.flagged.size());
        rep.flagged.push_back(std::move(item));
      }
    }
  }

  return rep;
}

inline WorkbookProofreadReport analyzeWorkbook(const std::vector<SheetProofreadInput>& sheetsIn) {
  WorkbookProofreadReport wb;
  wb.sheets.reserve(sheetsIn.size());
  for (const auto& s : sheetsIn) {
    SheetProofreadReport sr = analyzeSheet(s);
    wb.totalContentCells += sr.totalContentCells;
    wb.scoredCells += sr.scoredCells;
    wb.unscoredCells += sr.unscoredCells;
    wb.verifiedCells += sr.verifiedCells;
    wb.sumChecksApplicable += sr.sumChecksApplicable;
    wb.sumChecksMatched += sr.sumChecksMatched;
    wb.sumChecksMismatched += sr.sumChecksMismatched;
    wb.totalFlaggedCells += static_cast<int>(sr.flagged.size());
    wb.sheets.push_back(std::move(sr));
  }
  return wb;
}

// Deterministic circular F8 / Shift+F8 navigation across flagged cells (1 visit per cell).
// Returns index into rep.flagged, or -1 if no flagged cells exist.
inline int findNextFlaggedIndex(const SheetProofreadReport& rep, int curRow, int curCol,
                                bool reverse = false) {
  const int n = static_cast<int>(rep.flagged.size());
  if (n <= 0) return -1;
  const int C = std::max(1, rep.cols);

  for (int i = 0; i < n; ++i) {
    if (rep.flagged[(size_t)i].row == curRow && rep.flagged[(size_t)i].col == curCol) {
      return reverse ? ((i - 1 + n) % n) : ((i + 1) % n);
    }
  }
  if (curRow < 0 || curCol < 0) return reverse ? (n - 1) : 0;

  const int curKey = curRow * C + curCol;
  if (!reverse) {
    for (int i = 0; i < n; ++i) {
      if (rep.flagged[(size_t)i].row * C + rep.flagged[(size_t)i].col > curKey) return i;
    }
    return 0;
  } else {
    for (int i = n - 1; i >= 0; --i) {
      if (rep.flagged[(size_t)i].row * C + rep.flagged[(size_t)i].col < curKey) return i;
    }
    return n - 1;
  }
}

// Conservative, truthful Chinese summary banner (REV-01):
// NEVER claims "所有单元格置信度良好" or "合计校验通过" when cells are unscored or 0 sums checked.
inline std::string formatSheetSummaryUtf8(const SheetProofreadReport& rep,
                                          int workbookTotalFlagged = -1,
                                          int workbookSheetCount = 1) {
  std::string out;
  if (rep.flagged.empty()) {
    out = "未发现已检查项目中的异常";
  } else {
    out = "当前表待复核 " + std::to_string(rep.flagged.size()) + " 格";
    if (rep.sumChecksMismatched > 0) {
      out += "（含合计异常 " + std::to_string(rep.sumChecksMismatched) + " 项）";
    }
  }

  out += "｜置信度已评估 " + std::to_string(rep.scoredCells) + "/" +
         std::to_string(rep.totalContentCells) + " 格";
  if (rep.unscoredCells > 0) {
    out += "（未评估 " + std::to_string(rep.unscoredCells) + " 格）";
  }
  if (rep.verifiedCells > 0) {
    out += "，已人工核对 " + std::to_string(rep.verifiedCells) + " 格";
  }

  if (rep.sumChecksApplicable == 0) {
    out += "｜合计检查：未找到可校验合计";
    if (rep.sumChecksSkippedConflict > 0) {
      out += "（跳过 " + std::to_string(rep.sumChecksSkippedConflict) + " 处单位/币种混排）";
    }
  } else if (rep.sumChecksMismatched == 0) {
    out += "｜合计检查：已核验 " + std::to_string(rep.sumChecksMatched) + "/" +
           std::to_string(rep.sumChecksApplicable) + " 项一致";
  } else {
    out += "｜合计检查：" + std::to_string(rep.sumChecksMismatched) + "/" +
           std::to_string(rep.sumChecksApplicable) + " 项不一致";
  }

  if (workbookSheetCount > 1 && workbookTotalFlagged >= 0) {
    out += "｜全工作簿待复核 " + std::to_string(workbookTotalFlagged) + " 格";
  }
  return out;
}

inline const char* flagReasonCode(FlagReasonKind k) {
  switch (k) {
    case FlagReasonKind::LowConfidence: return "low_confidence";
    case FlagReasonKind::VeryLowConfidence: return "very_low_confidence";
    case FlagReasonKind::SumMismatch: return "sum_mismatch";
    case FlagReasonKind::SumUnitOrCurrencyConflict: return "sum_unit_or_currency_conflict";
    case FlagReasonKind::FinancialRuleWarning: return "financial_rule_warning";
    case FlagReasonKind::UserFlagged: return "user_flagged";
    case FlagReasonKind::SuspectedMissingCell: return "suspected_missing_cell";
  }
  return "unknown";
}

// REV-04: Optional anonymized local exception checklist (excludes ALL raw cell text & amounts by default).
inline std::string exportAnonymizedExceptionCsv(const WorkbookProofreadReport& wb,
                                                const std::string& fileAnonId,
                                                uint64_t snapshotRevision) {
  std::string csv = "file_anon_id,snapshot_rev,sheet_idx,cell_ref,model_conf,user_edited,user_verified,reason_codes\n";
  for (const auto& s : wb.sheets) {
    for (const auto& f : s.flagged) {
      std::string joined;
      for (size_t i = 0; i < f.kinds.size(); ++i) {
        if (i > 0) joined += "|";
        joined += flagReasonCode(f.kinds[i]);
      }
      char confBuf[32];
      if (f.modelConf >= 0.0f) std::snprintf(confBuf, sizeof(confBuf), "%.3f", f.modelConf);
      else std::snprintf(confBuf, sizeof(confBuf), "unknown");

      csv += fileAnonId + "," + std::to_string(snapshotRevision) + "," +
             std::to_string(f.sheetIdx + 1) + "," +
             ooxml::colName(f.col) + std::to_string(f.row + 1) + "," +
             confBuf + "," + (f.userEdited ? "1" : "0") + "," +
             (f.userVerified ? "1" : "0") + "," + joined + "\n";
    }
  }
  return csv;
}

}  // namespace proofread
}  // namespace tr
