// profiler_win.cpp - a small sampling profiler that names the busy game functions (R63, optimisation evidence).
//
// With profile_log = true (profiler.cpp) a background thread wakes every 4 ms, briefly stops each other thread of
// the process (SuspendThread), reads where it is (GetThreadContext -> RIP) and lets it go again. A position inside the
// recompiled code is turned back into the game function it belongs to: the generated table kPPCFuncMappings pairs
// each guest address with its host function, sorted by host address the nearest function at or below RIP is the one
// running. (Functions we override point to our code; their recompiled originals are attributed to a neighbour.)
// Anything else is named by module (ntdll / kernelbase = waiting, the exe outside the game code = SDK code such as
// the GPU command processor, d3d12 / driver DLLs, ...).
// Every 10 s the log gets: per busy thread (name, % of samples not waiting) its top functions, and the top game
// functions overall. Off by default: it costs a little (~10k thread stops a second).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct SrProfFn {
  uintptr_t host;
  uint32_t guest;
};

// This file includes <windows.h>, so it stays apart from the SDK / generated headers (they clash).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>

namespace {
using Fn = SrProfFn;
std::vector<Fn> g_fns;  // sorted by host address
void (*g_log)(const std::string&) = nullptr;
uintptr_t g_lo = 0, g_hi = 0;
std::jthread g_sampler;  // after what it uses: stopped and joined first when the program ends

struct ThreadInfo {
  HANDLE h = nullptr;
  std::string name;
  uint64_t samples = 0, waiting = 0;
  std::unordered_map<uint32_t, uint64_t> guest;   // game function -> samples
  std::map<std::string, uint64_t> other;           // module -> samples (not waiting)
  std::unordered_map<uintptr_t, uint64_t> sdk;     // SDK DLL positions, named at report time (debug symbols)
};

std::string Narrow(const wchar_t* w) {
  std::string s;
  for (; w && *w; ++w) s += (*w < 128) ? char(*w) : '?';
  return s;
}

std::string ThreadName(HANDLE h, DWORD tid) {
  using GetDesc = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  static GetDesc get = reinterpret_cast<GetDesc>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetThreadDescription")));
  std::string name;
  PWSTR desc = nullptr;
  if (get && SUCCEEDED(get(h, &desc)) && desc) {
    name = Narrow(desc);
    LocalFree(desc);
  }
  if (name.empty()) name = "thread";
  return name + " #" + std::to_string(tid);
}

// Module name for an address (cached by module base).
std::string ModuleOf(uintptr_t rip, std::unordered_map<uintptr_t, std::string>& cache) {
  HMODULE m = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(rip), &m) ||
      !m)
    return "?";
  auto it = cache.find(uintptr_t(m));
  if (it != cache.end()) return it->second;
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(m, path, MAX_PATH);
  std::string s = Narrow(path);
  const size_t slash = s.find_last_of("\\/");
  if (slash != std::string::npos) s = s.substr(slash + 1);
  for (auto& c : s) c = char(tolower(static_cast<unsigned char>(c)));
  if (m == GetModuleHandleW(nullptr)) s = "exe (SDK / our code)";
  cache[uintptr_t(m)] = s;
  return s;
}

bool IsWaitModule(const std::string& m) {
  return m == "ntdll.dll" || m == "kernelbase.dll" || m == "kernel32.dll" || m == "win32u.dll";
}

// SDK function names (R63b): with the SDK built with debug symbols (rex_setup.ps1), DbgHelp names positions in
// the SDK's DLLs (rexgpu-xenos-d3d12.dll, rexkernel.dll, ...). Loaded at run time; without it or without symbols the module name is used.
using SymInitFn = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
using SymOptFn = DWORD(WINAPI*)(DWORD);
using SymFromAddrFn = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
SymFromAddrFn g_sym_from_addr = nullptr;
bool g_symbols = false;

void InitSymbols() {
  HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
  if (!dbghelp) return;
  auto opt = reinterpret_cast<SymOptFn>(reinterpret_cast<void*>(GetProcAddress(dbghelp, "SymSetOptions")));
  auto init = reinterpret_cast<SymInitFn>(reinterpret_cast<void*>(GetProcAddress(dbghelp, "SymInitialize")));
  g_sym_from_addr = reinterpret_cast<SymFromAddrFn>(reinterpret_cast<void*>(GetProcAddress(dbghelp, "SymFromAddr")));
  if (!opt || !init || !g_sym_from_addr) return;
  opt(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS | SYMOPT_FAIL_CRITICAL_ERRORS);
  g_symbols = init(GetCurrentProcess(), nullptr, TRUE) != 0;
}

std::string SymbolOf(uintptr_t rip, const std::string& module) {
  if (g_symbols) {
    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512] = {};
    auto* info = reinterpret_cast<SYMBOL_INFO*>(buffer);
    info->SizeOfStruct = sizeof(SYMBOL_INFO);
    info->MaxNameLen = 511;
    DWORD64 displacement = 0;
    if (g_sym_from_addr(GetCurrentProcess(), rip, &displacement, info)) {
      std::string name(info->Name);
      if (name.size() > 90) name = name.substr(0, 90);
      return module.substr(0, module.find('.')) + "!" + name;
    }
  }
  return module;
}

void Report(std::unordered_map<DWORD, ThreadInfo>& threads, uint64_t ticks,
            std::unordered_map<uintptr_t, std::string>& modules) {
  for (auto& [tid, t] : threads) {  // name the SDK positions
    for (auto& [rip, n] : t.sdk) {
      t.other[SymbolOf(rip, ModuleOf(rip, modules))] += n;
    }
    t.sdk.clear();
  }
  std::vector<ThreadInfo*> busy;
  std::unordered_map<uint32_t, uint64_t> all;
  uint64_t all_busy = 0;
  for (auto& [tid, t] : threads) {
    if (t.samples == 0) continue;
    const uint64_t b = t.samples - t.waiting;
    all_busy += b;
    for (auto& [g, n] : t.guest) all[g] += n;
    if (b * 20 >= ticks) busy.push_back(&t);  // busy at least 5 % of the time
  }
  std::sort(busy.begin(), busy.end(),
            [](ThreadInfo* a, ThreadInfo* b) { return a->samples - a->waiting > b->samples - b->waiting; });
  g_log(std::format("profile (10 s, {} samples per thread): {} busy threads", ticks, busy.size()));
  for (ThreadInfo* t : busy) {
    const uint64_t b = t->samples - t->waiting;
    std::vector<std::pair<uint64_t, std::string>> top;
    for (auto& [g, n] : t->guest) top.push_back({n, std::format("{:08X}", g)});
    for (auto& [m, n] : t->other) top.push_back({n, m});
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string line;
    for (size_t i = 0; i < top.size() && i < 12; ++i)
      line += std::format("{}{} {:.1f}%", i ? ", " : "", top[i].second, 100.0 * top[i].first / t->samples);
    g_log(std::format("profile   {}: busy {:.0f}% - {}", t->name, 100.0 * b / t->samples, line));
  }
  std::vector<std::pair<uint64_t, uint32_t>> top;
  for (auto& [g, n] : all) top.push_back({n, g});
  std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
  std::string line;
  for (size_t i = 0; i < top.size() && i < 25; ++i)
    line += std::format("{}{:08X} {:.1f}%", i ? ", " : "", top[i].second,
                        all_busy ? 100.0 * top[i].first / all_busy : 0.0);
  g_log(std::format("profile   top game functions (% of all busy samples): {}", line));
}

void Sampler(std::stop_token stop) {
  std::sort(g_fns.begin(), g_fns.end(), [](const Fn& a, const Fn& b) { return a.host < b.host; });
  if (g_fns.empty()) return;
  g_lo = g_fns.front().host;
  g_hi = g_fns.back().host + 0x10000;
  InitSymbols();
  g_log(std::format("profile: sampling every 4 ms, {} game functions mapped, SDK symbols {}", g_fns.size(),
                    g_symbols ? "loading" : "unavailable"));

  const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
  std::unordered_map<DWORD, ThreadInfo> threads;
  std::unordered_map<uintptr_t, std::string> modules;
  uint64_t ticks = 0;
  auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!stop.stop_requested()) {
    if (ticks % 250 == 0) {  // refresh the thread list once a second
      HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
      if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
          if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || threads.count(te.th32ThreadID)) continue;
          HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                te.th32ThreadID);
          if (!h) continue;
          ThreadInfo& t = threads[te.th32ThreadID];
          t.h = h;
          t.name = ThreadName(h, te.th32ThreadID);
        }
        CloseHandle(snap);
      }
    }
    ++ticks;
    for (auto it = threads.begin(); it != threads.end();) {
      ThreadInfo& t = it->second;
      if (WaitForSingleObject(t.h, 0) == WAIT_OBJECT_0) {  // thread ended
        CloseHandle(t.h);
        it = threads.erase(it);
        continue;
      }
      CONTEXT c{};
      c.ContextFlags = CONTEXT_CONTROL;
      bool got = false;
      if (SuspendThread(t.h) != DWORD(-1)) {
        got = GetThreadContext(t.h, &c) != 0;
        ResumeThread(t.h);
      }
      ++it;
      if (!got) continue;
      ++t.samples;
      const uintptr_t rip = uintptr_t(c.Rip);
      if (rip >= g_lo && rip < g_hi) {
        auto f = std::upper_bound(g_fns.begin(), g_fns.end(), rip, [](uintptr_t r, const Fn& x) { return r < x.host; });
        if (f != g_fns.begin()) {
          ++t.guest[std::prev(f)->guest];
          continue;
        }
      }
      const std::string m = ModuleOf(rip, modules);
      if (IsWaitModule(m))
        ++t.waiting;
      else if (g_symbols && m.rfind("rex", 0) == 0)
        ++t.sdk[rip];
      else
        ++t.other[m];
    }
    if (std::chrono::steady_clock::now() >= next_report) {
      Report(threads, ticks, modules);
      for (auto& [tid, t] : threads) {
        t.samples = t.waiting = 0;
        t.guest.clear();
        t.other.clear();
        t.sdk.clear();
      }
      ticks = 0;
      next_report += std::chrono::seconds(10);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
  for (auto& [tid, t] : threads) CloseHandle(t.h);
}
}  // namespace

// Starts the sampler thread (profiler.cpp hands over the function table and a log function).
void SrProfilerStart(std::vector<SrProfFn> fns, void (*log)(const std::string&)) {
  g_fns = std::move(fns);
  g_log = log;
  g_sampler = std::jthread(Sampler);
}

// Ends the sampler thread, if there is one.
void SrProfilerStop() { g_sampler = {}; }
