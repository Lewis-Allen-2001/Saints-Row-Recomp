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
//
// Who called (R74): "in the graphics driver" or "waiting" says little on its own. For the two threads that make a
// frame, the game's main thread and the SDK's GPU command thread, the sampler takes a copy of the stack along and then
// walks it up to the SDK function and the game function behind the call. And when the SDK reports a slow frame
// (sdk-patches/0017), the log gets what the threads did during that frame.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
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
double (*g_slow_frame)() = nullptr;  // ms of a slow frame that ended since the last call, or 0
uintptr_t g_lo = 0, g_hi = 0;
std::jthread g_sampler;  // after what it uses: stopped and joined first when the program ends

struct ThreadInfo {
  HANDLE h = nullptr;
  std::string name;
  bool frame = false;  // one of the two threads that make a frame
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
// the SDK's DLLs (rexgpu-xenos-d3d12.dll, rexkernel.dll, ...). Loaded at run time; without it or without symbols the
// module name is used.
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

// The game function a host address belongs to, or 0.
uint32_t GuestFunction(uintptr_t rip) {
  if (rip < g_lo || rip >= g_hi) return 0;
  auto f = std::upper_bound(g_fns.begin(), g_fns.end(), rip, [](uintptr_t r, const Fn& x) { return r < x.host; });
  return f == g_fns.begin() ? 0 : std::prev(f)->guest;
}

// Where a thread was: in the game function `guest`, or at `rip` outside the game's code, called by the SDK (or our own
// code) at `sdk` and by the game function `guest` (0 = not known).
struct Where {
  uintptr_t rip = 0, sdk = 0;
  uint32_t guest = 0;
};

// The stack of a stopped thread, copied so that it can be walked when the thread runs again: the system's unwinder
// takes locks that the stopped thread may hold.
class StackCopy {
 public:
  StackCopy()
      : copy_(static_cast<char*>(VirtualAlloc(nullptr, kRegion, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {}
  ~StackCopy() { VirtualFree(copy_, 0, MEM_RELEASE); }
  StackCopy(const StackCopy&) = delete;
  StackCopy& operator=(const StackCopy&) = delete;

  // While the thread is stopped (so nothing here may allocate or lock). c: its registers.
  void Take(const CONTEXT& c) {
    context_ = c;
    const size_t before = size_;
    size_ = 0;
    MEMORY_BASIC_INFORMATION m;
    if (copy_ && VirtualQuery(reinterpret_cast<void*>(c.Rsp), &m, sizeof(m)) && m.State == MEM_COMMIT &&
        m.Protect == PAGE_READWRITE) {
      size_ = std::min<size_t>(uintptr_t(m.BaseAddress) + m.RegionSize - uintptr_t(c.Rsp), kCopied);
      std::memcpy(copy_, reinterpret_cast<void*>(c.Rsp), size_);
    }
    if (before > size_) std::memset(copy_ + size_, 0, before - size_);
  }

  // Who called what the thread was doing. ours(image base): the SDK's DLLs and the exe.
  template <typename Ours>
  Where Walk(Ours ours) {
    Where at{.rip = uintptr_t(context_.Rip)};
    const uintptr_t stack = uintptr_t(context_.Rsp), copy = uintptr_t(copy_);
    if (size_ < 8) return at;
    context_.Rsp = copy;
    for (int frame = 0; frame < 100; ++frame) {
      DWORD64* const registers = &context_.Rax;  // in the order the unwind data numbers them
      for (int r : {3, 5, 6, 7, 12, 13, 14, 15})  // saved ones that point into the stack: into the copy instead
        if (registers[r] - stack < size_) registers[r] += copy - stack;
      DWORD64 image = 0;
      const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(context_.Rip, &image, nullptr);
      if (frame) {
        if (const uint32_t guest = GuestFunction(uintptr_t(context_.Rip) - 1)) {
          at.guest = guest;
          break;
        }
        if (!at.sdk && f && ours(uintptr_t(image))) at.sdk = uintptr_t(context_.Rip) - 1;
      }
      if (f) {
        if (const int r = FrameRegister(image, f); r && registers[r] - copy >= size_) break;
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context_.Rip, f, &context_, &handler_data, &establisher, nullptr);
      } else {  // a function without a frame: the return address is on top
        context_.Rip = *reinterpret_cast<DWORD64*>(context_.Rsp);
        context_.Rsp += 8;
      }
      if (!context_.Rip || context_.Rsp - copy >= size_) break;
    }
    return at;
  }

 private:
  static constexpr size_t kCopied = 64 * 1024;
  static constexpr size_t kRegion = 8 * 1024 * 1024;  // zeros after the copy, so that a big frame reads zeros

  // The register a function keeps its frame in, 0 = none (UNWIND_INFO, byte 3).
  static int FrameRegister(DWORD64 image, PRUNTIME_FUNCTION f) {
    return (f->UnwindData & 1) ? 0 : reinterpret_cast<const uint8_t*>(image + f->UnwindData)[3] & 15;
  }

  char* copy_;
  size_t size_ = 0;
  CONTEXT context_{};
};

// The last 10 s, for the callers and the slow frames: the two frame threads always, others only when busy.
struct Sample {
  int64_t time = 0;  // us
  DWORD thread = 0;
  Where where;
  uint64_t cycles = 0;  // the processor time a frame thread has used so far
};
using Samples = std::deque<Sample>;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// The processor's clock in cycles per us, measured since the first call.
double CyclesPerUs() {
  static const int64_t time = Now();
  static const uint64_t clock = __rdtsc();
  const int64_t passed = Now() - time;
  return passed > 0 ? double(__rdtsc() - clock) / double(passed) : 0.0;
}

std::string NameOf(const Where& w, std::unordered_map<uintptr_t, std::string>& modules) {
  std::string name;
  auto add = [&](std::string part) {
    if (!name.empty()) name += " < ";
    if (const size_t dll = part.find('!'); dll != std::string::npos) part = part.substr(dll + 1);
    for (const char* space : {"rex::", "gpu::", "d3d12::", "kernel::"})
      for (size_t i; (i = part.find(space)) != std::string::npos;) part.erase(i, std::strlen(space));
    name += part;
  };
  if (w.rip) {
    const std::string m = ModuleOf(w.rip, modules);
    add(m.rfind("rex", 0) == 0 || m.rfind("exe", 0) == 0 ? SymbolOf(w.rip, m) : m);
  }
  if (w.sdk) add(SymbolOf(w.sdk, ModuleOf(w.sdk, modules)));
  if (w.guest) add(std::format("{:08X}", w.guest));
  return name;
}

// What a thread did between two times.
struct Summary {
  size_t samples = 0;
  std::string line;     // "a 40.0%, b 20.0%, ..."
  std::string running;  // ", running 90% of the time": how long it was on a processor (else it waited, or Windows ran
                        // something else); "" when not known
};

Summary Summarize(const Samples& samples, DWORD thread, int64_t from, int64_t to, size_t count,
                  std::unordered_map<uintptr_t, std::string>& modules) {
  Summary result;
  std::map<std::string, size_t> names;
  const Sample *first = nullptr, *last = nullptr;
  for (auto s = samples.rbegin(); s != samples.rend() && s->time >= from; ++s) {
    if (s->thread != thread || s->time > to) continue;
    ++names[NameOf(s->where, modules)];
    ++result.samples;
    first = &*s;
    if (!last) last = first;
  }
  std::vector<std::pair<size_t, std::string>> top;
  for (auto& [name, n] : names) top.push_back({n, name});
  std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < top.size() && i < count; ++i)
    result.line += std::format("{}{} {:.1f}%", i ? ", " : "", top[i].second,
                               100.0 * double(top[i].first) / double(result.samples));
  if (const double clock = CyclesPerUs(); clock > 0 && first && first->cycles && last->time > first->time)
    result.running = std::format(", running {:.0f}% of the time", 100.0 * double(last->cycles - first->cycles) /
                                                                      double(last->time - first->time) / clock);
  return result;
}

// A slow frame ended between `from` and `to` (the last two looks); its samples are the ones before that.
void ReportSlowFrame(double ms, int64_t from, int64_t to, const Samples& samples,
                     const std::unordered_map<DWORD, ThreadInfo>& threads,
                     std::unordered_map<uintptr_t, std::string>& modules) {
  from -= int64_t(ms * 1000.0);
  std::vector<std::pair<size_t, std::string>> others;
  g_log(std::format("profile: slow frame, {:.1f} ms", ms));
  for (auto& [tid, t] : threads) {
    const Summary did = Summarize(samples, tid, from, to, t.frame ? 10 : 2, modules);
    if (t.frame)
      g_log(std::format("profile   slow frame, {} ({} samples{}): {}", t.name.substr(0, 12), did.samples, did.running,
                        did.line));
    else if (did.samples)
      others.push_back({did.samples, std::format("{} ({} samples): {}", t.name, did.samples, did.line)});
  }
  std::sort(others.begin(), others.end(), [](auto& a, auto& b) { return a.first > b.first; });
  std::string line;
  for (size_t i = 0; i < others.size() && i < 4; ++i) line += (i ? " | " : "") + others[i].second;
  g_log("profile   slow frame, others: " + line);
}

void Report(std::unordered_map<DWORD, ThreadInfo>& threads, uint64_t ticks, const Samples& samples,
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
  for (auto& [tid, t] : threads) {
    if (!t.frame || !t.samples) continue;
    const Summary did = Summarize(samples, tid, 0, INT64_MAX, 24, modules);
    g_log(std::format("profile   {} with callers ({} samples{}): {}", t.name.substr(0, 12), did.samples, did.running,
                      did.line));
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
  std::unordered_map<uintptr_t, bool> ours;  // image base -> the SDK's or the exe
  Samples samples;
  StackCopy stack;
  CyclesPerUs();  // starts measuring
  uint64_t ticks = 0;
  int64_t looked = Now();  // for slow frames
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
          t.frame = t.name.rfind("Main XThread", 0) == 0 || t.name.rfind("GPU Commands", 0) == 0;
        }
        CloseHandle(snap);
      }
    }
    ++ticks;
    for (const int64_t old = Now() - 10'000'000; !samples.empty() && samples.front().time < old;) samples.pop_front();
    for (auto it = threads.begin(); it != threads.end();) {
      ThreadInfo& t = it->second;
      const DWORD tid = it->first;
      if (WaitForSingleObject(t.h, 0) == WAIT_OBJECT_0) {  // thread ended
        CloseHandle(t.h);
        it = threads.erase(it);
        continue;
      }
      CONTEXT c{};
      c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
      bool got = false;
      if (SuspendThread(t.h) != DWORD(-1)) {
        got = GetThreadContext(t.h, &c) != 0;
        if (got && t.frame) stack.Take(c);
        ResumeThread(t.h);
      }
      ++it;
      if (!got) continue;
      ++t.samples;
      const uintptr_t rip = uintptr_t(c.Rip);
      const int64_t time = Now();
      ULONG64 cycles = 0;
      if (t.frame) QueryThreadCycleTime(t.h, &cycles);
      if (const uint32_t guest = GuestFunction(rip)) {
        ++t.guest[guest];
        samples.push_back({time, tid, {.guest = guest}, cycles});
        continue;
      }
      const std::string m = ModuleOf(rip, modules);
      if (t.frame)
        samples.push_back({time, tid,
                           stack.Walk([&](uintptr_t image) {
                             auto [known, added] = ours.try_emplace(image);
                             if (added) known->second = ModuleOf(image, modules).rfind("rex", 0) == 0 ||
                                                        image == uintptr_t(GetModuleHandleW(nullptr));
                             return known->second;
                           }),
                           cycles});
      else if (!IsWaitModule(m))
        samples.push_back({time, tid, {.rip = rip}});
      if (IsWaitModule(m))
        ++t.waiting;
      else if (g_symbols && m.rfind("rex", 0) == 0)
        ++t.sdk[rip];
      else
        ++t.other[m];
    }
    const int64_t look = Now();
    if (const double ms = g_slow_frame(); ms > 0) ReportSlowFrame(ms, looked, look, samples, threads, modules);
    looked = look;
    if (std::chrono::steady_clock::now() >= next_report) {
      Report(threads, ticks, samples, modules);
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

// Starts the sampler thread (profiler.cpp hands over the function table, a log function and the slow frames).
void SrProfilerStart(std::vector<SrProfFn> fns, void (*log)(const std::string&), double (*slow_frame)()) {
  g_fns = std::move(fns);
  g_log = log;
  g_slow_frame = slow_frame;
  g_sampler = std::jthread(Sampler);
}

// Ends the sampler thread, if there is one.
void SrProfilerStop() { g_sampler = {}; }
