#pragma once
// GitHub mirror-accelerated downloads.
//
// GitHub release assets are frequently unreachable or slow from mainland China. This
// module downloads a GitHub URL through a list of public prefix proxies (the same ones
// used by sheep-programmer/mobilegh and Ray-lea/Argus) and picks the fastest by measuring
// real segments of the target file, so no separate speed-test file is needed.
//
// Trust model: a prefix proxy is a third party and may serve arbitrary bytes. Large
// binaries are therefore verified by the caller against a SHA-256 that came from a
// trusted source. Small manifests (config.json / models.json / update.json) have no such
// anchor, so they are fetched from github.com directly; only when that fails are mirrors
// used, and then only when at least two independent mirrors return byte-identical data.
#include <atomic>
#include <functional>
#include <string>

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

}  // namespace tr
