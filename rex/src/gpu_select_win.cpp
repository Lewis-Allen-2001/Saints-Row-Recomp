// gpu_select_win.cpp - laptops with two graphics chips: run the game on the faster one.
//
// The SDK takes the first Direct3D 12 adapter that DXGI lists. On a laptop with an integrated chip (Intel / AMD) and
// a dedicated one (NVIDIA / AMD), that is usually the slow integrated chip. Two things fix it:
//  1. The NVIDIA Optimus / AMD PowerXpress exports ask the graphics driver for the dedicated chip. Since v0.15 the
//     SDK's build files add them to saintsrow.exe.
//  2. SrPickHighPerformanceAdapter (called from saintsrow_app.h before the graphics start) finds the hardware
//     adapter with the most dedicated video memory that supports Direct3D 12; if that isn't the one the SDK would
//     take anyway, the SDK's gpu.d3d12.adapter setting is pointed at it. One set by the player wins.
// Idea from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our implementation.
//
// This file includes <windows.h> and DXGI, so it stays apart from the SDK / generated headers (they clash).

#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d12.h>
#include <dxgi.h>

namespace {
std::string Narrow(const wchar_t* w) {
  std::string s;
  for (; w && *w; ++w) s += (*w < 128) ? char(*w) : '?';
  return s;
}
}  // namespace

// Returns the DXGI adapter index (counted the way the SDK counts: every adapter DXGI lists) to use, or -1 to leave
// the SDK's own choice. name_out, memory_mb_out: the chosen (or default) adapter's name and dedicated video memory;
// count_out: hardware adapters that support Direct3D 12.
int SrPickHighPerformanceAdapter(std::string* name_out, int* count_out, int* memory_mb_out) {
  if (count_out) *count_out = 0;
  if (memory_mb_out) *memory_mb_out = 0;
  HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
  HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
  if (!dxgi || !d3d12) return -1;
  using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
  auto create_factory =
      reinterpret_cast<CreateFactory1Fn>(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")));
  auto create_device = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
      reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
  if (!create_factory || !create_device) return -1;

  IDXGIFactory1* factory = nullptr;
  if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) return -1;

  int first = -1, best = -1, count = 0;
  SIZE_T best_memory = 0;
  std::string first_name, best_name;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
    DXGI_ADAPTER_DESC1 desc{};
    const bool hardware = SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
    // nullptr device: only asks whether Direct3D 12 (feature level 11_0, as the SDK asks) is supported.
    if (hardware && SUCCEEDED(create_device(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
      ++count;
      if (first < 0) {
        first = int(i);
        first_name = Narrow(desc.Description);
      }
      if (best < 0 || desc.DedicatedVideoMemory > best_memory) {
        best = int(i);
        best_memory = desc.DedicatedVideoMemory;
        best_name = Narrow(desc.Description);
      }
    }
    adapter->Release();
    adapter = nullptr;
  }
  factory->Release();

  if (count_out) *count_out = count;
  if (memory_mb_out) *memory_mb_out = int(best_memory >> 20);
  if (best < 0 || best == first) {
    if (name_out) *name_out = first_name;
    return -1;
  }
  if (name_out) *name_out = best_name;
  return best;
}
#else
int SrPickHighPerformanceAdapter(std::string* name_out, int* count_out, int* memory_mb_out) {
  (void)name_out;
  if (count_out) *count_out = 0;
  if (memory_mb_out) *memory_mb_out = 0;
  return -1;
}
#endif
