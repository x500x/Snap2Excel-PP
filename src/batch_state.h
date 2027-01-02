#pragma once
// SAVE-03: Resumable, idempotent batch queue state manager with collision handling,
// recursive output-dir guard, user-edited output protection, and no-replay external action guard.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "atomic_export.h"
#include "ooxml_common.h"
#include "win_path.h"
#include "workspace_io.h"

namespace tr {
namespace batch {

enum class ItemState : uint8_t {
  Queued = 0,
  Running = 1,
  NeedsUser = 2,        // password required / missing model / collision / cloud auth
  Committed = 3,
  FailedRetryable = 4,  // transient I/O / lock / network / timeout
  FailedPermanent = 5,  // corrupt input / unsupported format / unreadable
  Cancelled = 6,
  Skipped = 7,
};

enum class FailureClass : uint8_t {
  None = 0,
  Retryable = 1,
  NeedsAuth = 2,
  MissingModel = 3,
  NeedsPassword = 4,
  Permanent = 5,
  UserModifiedTarget = 6,
  ExternalSideEffectAmbiguous = 7,
};

enum class CollisionPolicy : uint8_t {
  RenameSuffix = 0,  // default safe: stem-2.xlsx
  Skip = 1,
  OverwriteUnmodified = 2,
};

struct BatchItem {
  std::string inputPath;
  std::string sourceFingerprint;
  std::string pageRange;
  std::string configKey;          // algorithm + model + export policy (NEVER contains passwords!)
  std::string outputPath;
  std::string committedOutFingerprint;
  ItemState state = ItemState::Queued;
  FailureClass failureClass = FailureClass::None;
  int completedPages = 0;
  int totalPages = 0;
  bool hasExternalSideEffect = false;  // e.g. WPS COM direct write -> NEVER auto-replay if uncertain
  std::string errorMessage;

  std::string unitKey() const {
    return sourceFingerprint + "|" + pageRange + "|" + configKey;
  }
};

struct BatchQueue {
  std::string batchId;
  std::string outputDir;
  CollisionPolicy collisionPolicy = CollisionPolicy::RenameSuffix;
  bool paused = false;
  std::vector<BatchItem> items;

  static std::string normalizeDirLower(const std::string& p) {
    std::string s = p;
    for (char& ch : s) {
      if (ch == '/') ch = '\\';
      else if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    while (s.size() > 3 && s.back() == '\\') s.pop_back();
    return s;
  }

  // Prevents output directory from being recursively re-ingested as input (SAVE-03).
  bool isInsideOutputDir(const std::string& candidateInput) const {
    if (outputDir.empty()) return false;
    const std::string outNorm = normalizeDirLower(outputDir);
    const std::string inNorm = normalizeDirLower(candidateInput);
    if (inNorm == outNorm) return true;
    return inNorm.size() > outNorm.size() &&
           inNorm.compare(0, outNorm.size(), outNorm) == 0 &&
           inNorm[outNorm.size()] == '\\';
  }

  // Resolves collision-safe output paths across all queued items before execution.
  void resolveOutputCollisions(const std::string& ext = ".xlsx") {
    std::set<std::string> usedLower;
    auto stemOf = [](const std::string& p) -> std::string {
      size_t sl = p.find_last_of("/\\");
      std::string base = (sl == std::string::npos) ? p : p.substr(sl + 1);
      size_t dot = base.find_last_of('.');
      return (dot == std::string::npos || dot == 0) ? base : base.substr(0, dot);
    };
    auto dirOf = [](const std::string& p) -> std::string {
      size_t sl = p.find_last_of("/\\");
      return (sl == std::string::npos) ? std::string{} : p.substr(0, sl);
    };
    auto joinP = [](const std::string& d, const std::string& f) -> std::string {
      if (d.empty()) return f;
      if (d.back() == '\\' || d.back() == '/') return d + f;
      return d + "\\" + f;
    };

    for (auto& it : items) {
      if (isInsideOutputDir(it.inputPath)) {
        it.state = ItemState::Skipped;
        it.errorMessage = "输入位于输出目录内，已跳过以防递归自吞";
        continue;
      }
      const std::string baseDir = outputDir.empty() ? dirOf(it.inputPath) : outputDir;
      const std::string stem = stemOf(it.inputPath);
      std::string cand = joinP(baseDir, stem + ext);
      std::string lower = normalizeDirLower(cand);
      if (usedLower.count(lower)) {
        if (collisionPolicy == CollisionPolicy::Skip) {
          it.state = ItemState::Skipped;
          it.errorMessage = "存在同名输出冲突，已按策略跳过";
          continue;
        }
        for (int k = 2; ; ++k) {
          cand = joinP(baseDir, stem + "-" + std::to_string(k) + ext);
          lower = normalizeDirLower(cand);
          if (!usedLower.count(lower)) break;
        }
      }
      usedLower.insert(lower);
      it.outputPath = cand;
    }
  }

  // Idempotent resume decision for an item when restarting a partially-completed batch:
  //   - Committed + output exists & matches fingerprint -> skip (already done!)
  //   - Committed + output was manually edited by user -> NEVER overwrite!
  //   - Running with external side-effect (WPS) -> mark NeedsUser, NEVER auto-replay!
  bool shouldRunOnResume(BatchItem& it) const {
    if (it.state == ItemState::Skipped || it.state == ItemState::Cancelled) return false;
    if (it.state == ItemState::Committed) {
      if (!it.outputPath.empty() && !it.committedOutFingerprint.empty()) {
        const std::string curFp = workspace_io::computeSourceFingerprint(it.outputPath);
        if (curFp == it.committedOutFingerprint) {
          return false;  // intact committed output -> idempotent skip!
        }
        if (!curFp.empty() && curFp != it.committedOutFingerprint) {
          // User manually edited this output after commit! NEVER clobber!
          it.state = ItemState::NeedsUser;
          it.failureClass = FailureClass::UserModifiedTarget;
          it.errorMessage = "输出文件在提交后已被人工修改，恢复队列时已保护未覆盖";
          return false;
        }
      }
      return true;  // committed output disappeared -> regenerate
    }
    if (it.state == ItemState::Running && it.hasExternalSideEffect) {
      it.state = ItemState::NeedsUser;
      it.failureClass = FailureClass::ExternalSideEffectAmbiguous;
      it.errorMessage = "上次写入 WPS 状态不明，已禁止自动重放以防重复写入";
      return false;
    }
    return it.state == ItemState::Queued || it.state == ItemState::Running;
  }

  // Re-queues only failed items (excluding permanent/user-modified/external-ambiguous unless reset).
  int requeueFailedOnly() {
    int n = 0;
    for (auto& it : items) {
      if (it.state == ItemState::FailedRetryable || it.state == ItemState::FailedPermanent) {
        if (it.hasExternalSideEffect &&
            it.failureClass == FailureClass::ExternalSideEffectAmbiguous) {
          continue;
        }
        it.state = ItemState::Queued;
        it.failureClass = FailureClass::None;
        it.errorMessage.clear();
        ++n;
      }
    }
    return n;
  }

  void markCommitted(BatchItem& it) {
    it.state = ItemState::Committed;
    it.failureClass = FailureClass::None;
    it.errorMessage.clear();
    if (!it.outputPath.empty()) {
      it.committedOutFingerprint = workspace_io::computeSourceFingerprint(it.outputPath);
    }
  }

  struct Counts {
    int total = 0;
    int queued = 0;
    int running = 0;
    int committed = 0;
    int needsUser = 0;
    int failed = 0;
    int skipped = 0;
    int cancelled = 0;
  };

  Counts summary() const {
    Counts c;
    c.total = static_cast<int>(items.size());
    for (const auto& it : items) {
      switch (it.state) {
        case ItemState::Queued: ++c.queued; break;
        case ItemState::Running: ++c.running; break;
        case ItemState::Committed: ++c.committed; break;
        case ItemState::NeedsUser: ++c.needsUser; break;
        case ItemState::FailedRetryable:
        case ItemState::FailedPermanent: ++c.failed; break;
        case ItemState::Skipped: ++c.skipped; break;
        case ItemState::Cancelled: ++c.cancelled; break;
      }
    }
    return c;
  }

  // Persists checkpoint atomically (NEVER persists passwords or file contents).
  bool saveCheckpoint(const std::string& pathUtf8, std::wstring* errOut = nullptr) const {
    std::string txt = "S2EBATCH v1\n";
    txt += "batch_id=" + batchId + "\n";
    txt += "output_dir=" + outputDir + "\n";
    txt += "collision=" + std::to_string(static_cast<int>(collisionPolicy)) + "\n";
    for (const auto& it : items) {
      auto esc = [](const std::string& s) {
        std::string o;
        for (char c : s) {
          if (c == '\t' || c == '\r' || c == '\n') o.push_back(' ');
          else o.push_back(c);
        }
        return o;
      };
      txt += "ITEM\t" + std::to_string(static_cast<int>(it.state)) + "\t" +
             std::to_string(static_cast<int>(it.failureClass)) + "\t" +
             std::to_string(it.completedPages) + "\t" + std::to_string(it.totalPages) + "\t" +
             (it.hasExternalSideEffect ? "1" : "0") + "\t" + esc(it.sourceFingerprint) + "\t" +
             esc(it.pageRange) + "\t" + esc(it.configKey) + "\t" + esc(it.inputPath) + "\t" +
             esc(it.outputPath) + "\t" + esc(it.committedOutFingerprint) + "\t" +
             esc(it.errorMessage) + "\n";
    }
    return atomic_io::writeFileBytesAtomic(pathUtf8, txt.data(), txt.size(), {}, errOut);
  }

  bool loadCheckpoint(const std::string& pathUtf8) {
    std::string raw;
    if (!readFileBytes(pathUtf8, raw)) return false;
    items.clear();
    size_t pos = 0;
    bool headerOk = false;
    while (pos < raw.size()) {
      size_t nl = raw.find('\n', pos);
      if (nl == std::string::npos) nl = raw.size();
      std::string line = raw.substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      pos = nl + 1;
      if (!headerOk) {
        if (line != "S2EBATCH v1") return false;
        headerOk = true;
        continue;
      }
      if (line.rfind("batch_id=", 0) == 0) batchId = line.substr(9);
      else if (line.rfind("output_dir=", 0) == 0) outputDir = line.substr(11);
      else if (line.rfind("collision=", 0) == 0) {
        collisionPolicy = static_cast<CollisionPolicy>(std::atoi(line.substr(10).c_str()));
      } else if (line.rfind("ITEM\t", 0) == 0) {
        std::vector<std::string> cols;
        size_t s = 5;
        while (s <= line.size()) {
          size_t t = line.find('\t', s);
          if (t == std::string::npos) {
            cols.push_back(line.substr(s));
            break;
          }
          cols.push_back(line.substr(s, t - s));
          s = t + 1;
        }
        if (cols.size() >= 12) {
          BatchItem it;
          it.state = static_cast<ItemState>(std::atoi(cols[0].c_str()));
          it.failureClass = static_cast<FailureClass>(std::atoi(cols[1].c_str()));
          it.completedPages = std::atoi(cols[2].c_str());
          it.totalPages = std::atoi(cols[3].c_str());
          it.hasExternalSideEffect = (cols[4] == "1");
          it.sourceFingerprint = cols[5];
          it.pageRange = cols[6];
          it.configKey = cols[7];
          it.inputPath = cols[8];
          it.outputPath = cols[9];
          it.committedOutFingerprint = cols[10];
          it.errorMessage = cols[11];
          items.push_back(std::move(it));
        }
      }
    }
    return headerOk;
  }

  std::string exportAnomalySummaryCsv() const {
    std::string csv = "index,state,failure_class,completed_pages,total_pages,source_fp,message\n";
    static const char* kStateNames[] = {
        "queued", "running", "needs_user", "committed",
        "failed_retryable", "failed_permanent", "cancelled", "skipped"};
    for (size_t i = 0; i < items.size(); ++i) {
      const auto& it = items[i];
      if (it.state == ItemState::Committed) continue;
      const int si = std::clamp(static_cast<int>(it.state), 0, 7);
      std::string msg;
      for (char ch : it.errorMessage) {
        if (ch == '"') msg += "\"\"";
        else if (ch == '\r' || ch == '\n') msg.push_back(' ');
        else msg.push_back(ch);
      }
      csv += std::to_string(i + 1) + "," + kStateNames[si] + "," +
             std::to_string(static_cast<int>(it.failureClass)) + "," +
             std::to_string(it.completedPages) + "," + std::to_string(it.totalPages) + "," +
             it.sourceFingerprint + ",\"" + msg + "\"\n";
    }
    return csv;
  }
};

}  // namespace batch
}  // namespace tr
