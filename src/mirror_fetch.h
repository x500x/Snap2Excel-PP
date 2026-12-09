#pragma once
// GitHub & multi-source mirror-accelerated downloads.
//
// GitHub release assets and Hugging Face GGUF weights are frequently unreachable or slow
// from mainland China. This module downloads URLs through domestic mirrors / public prefix
// proxies and picks the fastest by measuring real segments of the target file, so no
// separate speed-test file is needed.
//
// Trust model: a third-party mirror/proxy may serve arbitrary bytes. Large binaries and
// model weights are therefore verified by the caller against a SHA-256 that came from a
// trusted source. Small manifests (config.json / models.json / update.json) have no such
// anchor, so they are fetched from github.com directly; only when that fails are mirrors
// used, and then only when at least two independent mirrors return byte-identical data.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace tr {

// Download `url` to `destPath`.
//
// * Non-GitHub URLs (for example the Paddle model host) are downloaded directly, exactly
//   as before.
// * `quick` selects the short-timeout path used for small manifests. github.com and the
//   mirrors are fetched concurrently: the direct copy is authoritative, while a mirror
//   copy is accepted only when two independent mirrors return identical bytes.
// * Otherwise the file is downloaded in parallel HTTP ranges: every mirror first fetches
//   one small range of the real file (which doubles as its speed test), the fastest mirror
//   then downloads the remaining ranges over several connections. A failing mirror is
//   retried on the next one, and finished ranges survive cancellation so a later attempt
//   resumes instead of starting over.
//
// `onPct` receives 0..100 (or -1 when the total is unknown) and may be called from worker
// threads. `cancel` is polled while reading; a cancelled transfer keeps its partial data
// when `resumable` is set. Returns false and fills `error` with a short Chinese reason.
bool httpDownloadAccelerated(const std::wstring& url, const std::wstring& destPath,
                             const std::atomic<bool>* cancel,
                             const std::function<void(int)>& onPct, std::wstring& error,
                             bool quick = false, bool resumable = false);

// Download a large binary file from an explicit list of byte-identical candidate URLs
// (for example ModelScope + HF-Mirror + Hugging Face for a GGUF weight). Probes all
// candidates with a 256 KiB Range request to measure throughput and verify Range support,
// then downloads in 4-thread segmented HTTP ranges with automatic mirror failover and
// `.partNNN` resume support (falling back to single-stream download if no candidate
// honours Range).
bool httpDownloadFromCandidates(const std::vector<std::wstring>& urls,
                                const std::wstring& destPath,
                                const std::atomic<bool>* cancel,
                                const std::function<void(int)>& onPct, std::wstring& error,
                                bool resumable = true);

}  // namespace tr
