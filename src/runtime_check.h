#pragma once
// Preflight check for the local Paddle Inference runtime.
//
// Both exes delay-load paddle_inference.dll (/DELAYLOAD), so a CPU without AVX, a missing
// vcomp140.dll, or an enterprise policy that blocks the unsigned DLL no longer kills the
// process inside the loader (0xc0000142 / 0xc000001d) before main/wWinMain runs. Instead
// the first local recognition calls checkLocalRuntime(): it verifies AVX, then loads the
// DLL chain itself under SEH and turns the failure into a message the UI can show.
// Tencent's backend needs no local DLL and skips the check; the cloud OCR source only
// offloads det/rec, so it still needs the local structure/classification/cell models.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <functional>
#include <string>

namespace tr {

// True when the CPU advertises AVX and the OS has enabled XMM/YMM state saving
// (CPUID.1:ECX.AVX / OSXSAVE plus XCR0), which the x86-64_avx Paddle build requires.
inline bool cpuHasAvx() {
  int regs[4] = {0, 0, 0, 0};
  __cpuid(regs, 0);
  if (regs[0] < 1) return false;
  __cpuid(regs, 1);
  constexpr int kOsxsave = 1 << 27;
  constexpr int kAvx = 1 << 28;
  if ((regs[2] & kOsxsave) == 0 || (regs[2] & kAvx) == 0) return false;
  return (_xgetbv(0) & 0x6) == 0x6;
}

// Directory of the running exe (no trailing slash).
inline std::wstring moduleDir() {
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

// SEH-safe LoadLibraryExW: a DllMain that faults (e.g. an illegal instruction on a CPU
// without AVX) surfaces as `exception` here instead of terminating the process. Kept
// free of C++ objects so the compiler can use __try in it.
inline HMODULE loadDllChecked(const wchar_t* path, DWORD* error, DWORD* exception) {
  *error = 0;
  *exception = 0;
  HMODULE module = nullptr;
  __try {
    // Search the DLL's own directory for its dependencies instead of the CWD, so a
    // restrictive enterprise CWDIllegalInDllSearch cannot redirect the load.
    module = LoadLibraryExW(
        path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exception = GetExceptionCode();
    return nullptr;
  }
  if (module == nullptr) *error = GetLastError();
  return module;
}

// Returns an empty string when the local Paddle runtime is usable; otherwise a Chinese
// message naming the failing component and the likely cause.
inline std::wstring checkLocalRuntime(
    const std::function<void(const std::wstring&)>& onLoadingDll = nullptr,
    const std::atomic<bool>* cancel = nullptr) {
  const wchar_t* const kAvxMessage =
      L"当前 CPU 或虚拟机未启用 AVX 指令集，本地识别引擎无法运行。"
      L"请改用腾讯云表格识别；或在支持 AVX 的设备上运行"
      L"（虚拟机 / 云桌面需在宿主机开启 AVX 透传）。";
  if (!cpuHasAvx()) return kAvxMessage;

  // Dependency order of the prebuilt Paddle chain: mkldnn needs vcomp140, phi needs
  // common + (optional mkldnn/libiomp5md on MKL builds, plus CUDA/cuDNN on GPU builds),
  // and paddle_inference needs all of them. MKL/OpenMP DLLs are preloaded when present
  // so both CPU/MKL builds and non-MKL GPU builds work seamlessly.
  struct DllSpec {
    const wchar_t* name;
    bool required;
  };
  const DllSpec kDlls[] = {
      {L"vcomp140.dll", false}, {L"libiomp5md.dll", false}, {L"common.dll", true},
      {L"mkldnn.dll", false},   {L"phi.dll", true},         {L"paddle_inference.dll", true},
  };
  const std::wstring dir = moduleDir();
  for (const DllSpec& spec : kDlls) {
    if (cancel && cancel->load()) return L"";
    const wchar_t* name = spec.name;
    const std::wstring path = dir.empty() ? std::wstring(name) : dir + L"\\" + name;
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
      if (!spec.required) continue;
      return std::wstring(L"程序目录缺少本地推理组件 ") + name +
             L"。请完整解压发布包（不要只复制 exe），或重新下载后再试。";
    }
    if (onLoadingDll) onLoadingDll(name);
    DWORD error = 0;
    DWORD exception = 0;
    if (loadDllChecked(path.c_str(), &error, &exception) != nullptr) continue;

    if (exception == 0xC000001D) return kAvxMessage;  // STATUS_ILLEGAL_INSTRUCTION
    if (exception != 0) {
      wchar_t code[16];
      swprintf_s(code, L"0x%08X", (unsigned)exception);
      return std::wstring(L"本地推理组件 ") + name + L" 加载时崩溃（异常码 " + code +
             L"）。请更新显卡 / 芯片组驱动后重试，并把程序目录加入安全软件白名单。";
    }
    if (error == ERROR_MOD_NOT_FOUND || error == ERROR_DLL_NOT_FOUND) {
      return std::wstring(L"本地推理组件 ") + name +
             L" 的依赖文件缺失（错误 126）。若使用 CUDA GPU 版 Paddle，请确认对应版本的 "
             L"CUDA / cuDNN 运行时 DLL 已位于程序目录或系统 PATH 中；否则请完整解压发布包后重试。";
    }
    if (error == ERROR_DLL_INIT_FAILED) {
      return std::wstring(L"本地推理组件 ") + name +
             L" 初始化失败（0xc0000142），通常是企业安全策略（AppLocker / WDAC、杀毒软件、"
             L"EDR）拦截了未签名 DLL，或下载锁定（MotW）未解除。请把程序目录加入信任白名单，"
             L"或右键 zip → 属性 → 解除锁定后重新解压。";
    }
    if (error == ERROR_ACCESS_DENIED) {
      return std::wstring(L"本地推理组件 ") + name +
             L" 被系统拒绝加载（错误 5），可能被安全软件隔离或文件权限受限。"
             L"请检查杀毒软件的隔离记录与目录权限。";
    }
    if (error == ERROR_BAD_EXE_FORMAT) {
      return std::wstring(L"本地推理组件 ") + name +
             L" 与当前程序架构不符（错误 193）。请使用 win64 发布包。";
    }
    return std::wstring(L"本地推理组件 ") + name + L" 加载失败（错误 " +
           std::to_wstring(error) + L"）。请重新解压发布包后重试。";
  }
  return L"";
}

}  // namespace tr
