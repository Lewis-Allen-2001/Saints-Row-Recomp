// Direct3D 12 renderer for the virtual Xenos GPU (step 6c, first version). Our own code.
//
// What it does now:
//  - render targets per EDRAM surface (RB_COLOR_INFO / RB_DEPTH_INFO base + RB_SURFACE_INFO pitch), 16-bit float
//    colour; resolves copy a target into a texture keyed by its guest destination address, which later texture
//    fetches of that address use; the swap shows the front buffer the game names (VdSwap)
//  - per draw: translated vertex/pixel shaders (xenos_hlsl.cpp), pipeline state cache, constants uploaded
//    from the GPU registers, vertex buffers copied to an upload buffer (the fetch constants are pointed at
//    the copies so the shaders' vertex pulling reads them), index buffers copied with byte swapping,
//    triangle fans / quads converted to lists, rectangle lists expanded by a geometry shader,
//    textures decoded (video.cpp) and cached
// Not yet: EDRAM aliasing between surfaces, writing resolves back to guest memory, depth resolves, texture
// sign/gamma, multisampling, stencil, point sprites.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <utility>
#include <set>
#include <atomic>
#include <map>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include "runtime.h"
#include "renderer.h"
#include "video.h"
#include "xenos_hlsl.h"

void* GetGameWindowHandle();                                           // video.cpp
bool DecodeTexture(const TexInfo& t, std::vector<uint32_t>& out);      // video.cpp

std::vector<std::pair<uint64_t, uint32_t>> g_probeShaders;   // --probe-shader HASH:N[,HASH:N]
std::vector<uint64_t> g_highlightShaders;   // --highlight-shader h1,h2: paint these pixel shaders solid colours
uint64_t g_traceShader = 0;   // --trace-shader HASH (with --pixel-log)
// Shadows run 1 (2026-12-01): every pixel shader that samples slot 15 (the shadow map) is built with the trace hooks,
// so F9 records each instruction's result at one pixel for all of them (the ground shader included) in one frame.
bool g_traceShadowShaders = false;   // run 1c done (trace found); off again - the hooks make those shaders slow to build
static std::set<uint64_t> g_tracedPs;
static std::vector<uint64_t> g_traceDrawPs;   // pixel shader of each traced draw (same order as g.traceDraws)
std::vector<uint64_t> g_logTexShaders;   // --log-textures h1,h2
std::vector<uint64_t> g_skipShaders;   // --skip-shader h1,h2: don't draw with these shaders (diagnostics)
uint32_t g_dumpFrame = 0;
uint32_t g_pixFrames = 1;
// --pixel-frames N (g_pixFrames above): pixel-log N consecutive frames (colour/depth only)
// The 2026-11-27 extra ClearDepthStencilView after clear rects - the permanent fix for the right screen tile (root
// cause not found within budget, see FINDINGS 2026-11-30). --no-depth-clear-workaround turns it off for tests.
bool g_depthClearWorkaround = true;
static int g_logNextDraws = 0;                // diagnostics: the depth target of the draws after a logged clear rect
static uint32_t g_tiledFrame = 0xFFFFFFFF;    // last frame in which a draw had a non-zero window offset (tiled rendering)
static int g_tiledClearLogs = 0;
// --pixel-log FRAME,X,Y: every draw's effect on one screen pixel; --dump-draws N: log every draw / resolve of frame N
uint32_t g_pixFrame = 0; int g_pixX = 0, g_pixY = 0, g_pixX2 = -1, g_pixY2 = -1;   // second pixel optional   // --pixel-log FRAME,X,Y: every draw's effect on one screen pixel   // --dump-draws N: log every draw / resolve of frame N (diagnostics)

bool g_asyncShaders = true;   // --sync-shaders turns background shader compiling off (main.cpp)

namespace {

constexpr UINT kWidth = 1280, kHeight = 720, kFrames = 2;
constexpr UINT64 kUploadSize = 256ull << 20;               // per frame in flight (cutscenes needed > 96 MB)
constexpr UINT kDescriptorsPerFrame = 450000;   // 42 per draw: ~10700 draws a frame (the city draws ~5600); 2 frames < the 1M heap limit
constexpr UINT kDrawTableSize = 3;                         // per draw: t0 (vertex data), t40 / t41 (constants)
constexpr UINT kTexTableSize = 32;                         // t1 .. t32 textures, shared by draws with the same textures in a frame
constexpr UINT kStaticTextureSlots = 32;
constexpr UINT kSamplerTable = 16;          // samplers per table (s0..s15); each frame gets half the 2048-sampler heap
constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;   // float / HDR colour targets
// Host format for a guest colour format (RB_COLOR_INFO bits 16-19). Fixed-point guest targets get UNORM host targets so
// that blending saturates like on the Xbox (an RGBA16F target let additive passes push alpha to 2.0, which the game's
// multi-pass skin lighting then turned into white eyebrows).
inline DXGI_FORMAT HostColorFormat(uint32_t guestFormat)
{
    switch (guestFormat)
    {
    case 0: case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;                  // 8_8_8_8, 8_8_8_8_GAMMA
    case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;              // 2_10_10_10 (+ AS_10_10_10_10)
    default: return kColorFormat;
    }
}

inline uint32_t PhysAddr(uint32_t p) { return 0xA0000000u + (p & 0x1FFFFFFFu); }
inline UINT64 AlignUp(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }
inline float RegF(const uint32_t* regs, uint32_t i) { float f; memcpy(&f, &regs[i], 4); return f; }
// Frame-rate run 2 (2026-12-01): where the GPU thread's time goes. 0 draws, 1 resolves, 2 swap (whole), 3 swap waiting
// for the graphics card, 4 shader compiles + pipeline builds (inside draws), 5 Present. Microseconds, read and reset
// every 5 s by the fps line in gpu.cpp.
static std::atomic<uint64_t> g_prof[8];   // 6 = constants + vertex/index copies (inside draws)
struct ProfScope { int i; std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
    ~ProfScope() { g_prof[i] += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t).count(); } };
inline uint32_t FloatBits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

struct Shader
{
    std::atomic<bool> ok{false};                       // compiled (set last, after blob, by a compile thread)
    bool pending = false;                              // queued for a background compile
    ID3DBlob* blob = nullptr;
    XenosTranslation info;
};

struct Texture { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE srv{}; uint32_t lastUsed = 0; };

struct State
{
    bool disabled = false, failed = false, ready = false;
    UINT64 peakUpload = 0; UINT peakDesc = 0; uint32_t psoCacheHits = 0; double shaderCompileMs = 0, psoMs = 0; uint32_t shaderCompiles = 0, shaderCacheHits = 0;   // load-time costs
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swap = nullptr;
    ID3D12Resource* backBuffers[2] = {};
    ID3D12DescriptorHeap* rtvHeap = nullptr;               // [0], [1] back buffers, then colour targets
    ID3D12DescriptorHeap* dsvHeap = nullptr;
    UINT rtvInc = 0, dsvInc = 0, rtvUsed = 2, dsvUsed = 0;
    struct ColorTarget { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE rtv{}; UINT w = 0, h = 0; DXGI_FORMAT fmt = kColorFormat; };
    struct DepthTarget { ID3D12Resource* res = nullptr; ID3D12Resource* scratch = nullptr; ID3D12Resource* pixScratch = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE dsv{}; UINT w = 0, h = 0;
                         uint32_t zWriteDraws = 0, zDraws = 0; };   // shadow diagnostic: draws into it since its last copy
    struct Resolved { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE srv{}; UINT w = 0, h = 0, bpp = 4; bool depth = false; DXGI_FORMAT fmt = kColorFormat;
                      uint32_t lastWrite = 0xFFFFFFFF; uint32_t writes = 0; };   // writes: cube maps rebuilt from changed faces   // frame of the last copy into it (lighting flicker diagnostic)
    std::unordered_map<uint64_t, ColorTarget> colorTargets;   // (EDRAM base, pitch)
    std::unordered_map<uint64_t, DepthTarget> depthTargets;   // (EDRAM base, width, height)
    std::unordered_map<uint32_t, Resolved> resolved;          // guest physical address -> copied image
    ColorTarget* lastTarget = nullptr;
    uint64_t depthResolves = 0, resolvesDone = 0, presentsFront = 0, presentsFallback = 0;
    ID3D12RootSignature* blitRoot = nullptr;
    ID3D12PipelineState* blitPso = nullptr;
    ID3D12DescriptorHeap* samplerHeap = nullptr; UINT samplerInc = 0;
    std::unordered_map<uint64_t, UINT> texTables[kFrames];      // per frame in flight: textures of a draw -> first descriptor
    uint64_t texGen = 0;                                        // bumped when a texture view is (re)created
    struct SamplerSlot { uint64_t key = 0; uint32_t lastFrame = 0; bool used = false; };
    std::vector<SamplerSlot> samplerSlots;                      // 2048 / 16 = 128 sampler tables, shared by all frames
    std::unordered_map<uint64_t, UINT> samplerIndex;            // sampler states hash -> slot
    ID3D12DescriptorHeap* srvHeap = nullptr;               // shader visible, kFrames * kDescriptorsPerFrame
    ID3D12DescriptorHeap* cpuSrvHeap = nullptr;            // non-visible: textures + null views
    UINT srvInc = 0, cpuSrvUsed = 0;
    ID3D12RootSignature* root = nullptr;
    ID3DBlob* rectGs = nullptr;
    struct Frame
    {
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12Resource* upload = nullptr;
        uint8_t* cpu = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
        UINT64 used = 0;
        UINT descUsed = 0;
        UINT64 fenceValue = 0;
        std::unordered_map<uint64_t, UINT64> vertexCopies;  // (address, size) -> offset in upload
        std::map<uint32_t, std::pair<uint32_t, UINT64>> vertexRanges;   // copied guest range start -> (bytes, offset)
        std::vector<ID3D12Resource*> tempUploads;          // texture uploads and replaced resources, released when
                                                           // this frame is reused (the GPU may still be using them)
    } frames[kFrames];
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceCounter = 0;
    UINT frame = 0;
    uint32_t frameNumber = 0;
    std::unordered_map<uint64_t, Shader> shaders;           // hash (+1 for pixel) -> compiled shader
    // pipelines by their full state. (Until 2026-11-30 the key was an XOR of shifted fields, where e.g. depthCtl << 32
    // overlapped colorMask << 52, topo << 56 and rect << 60 - two different states could share a key and get each
    // other's pipeline. Now the whole state is compared.)
    struct PsoState
    {
        uint64_t vs, ps; uint32_t topo, rect, blend, depthCtl, colorMask, cull, stencil, rtFmt; int32_t bias; uint32_t slope;
        bool operator==(const PsoState& o) const { return memcmp(this, &o, sizeof *this) == 0; }
    };
    struct PsoStateHash { size_t operator()(const PsoState& k) const { uint64_t h = 1469598103934665603ull; const uint8_t* b = (const uint8_t*)&k;
        for (size_t i = 0; i < sizeof k; i++) { h ^= b[i]; h *= 1099511628211ull; } return (size_t)h; } };
    std::unordered_map<PsoState, ID3D12PipelineState*, PsoStateHash> psos;
    std::unordered_map<uint64_t, PsoState> oldKeys;   // diagnostics: would the old key have mixed two states up?
    uint64_t psoOldKeyCollisions = 0;
    std::unordered_map<uint64_t, Texture> textures;
    struct CubeTex { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE srv{}; uint64_t stamp = ~0ull; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; UINT w = 0, h = 0; };
    std::unordered_map<uint64_t, CubeTex> cubes;   // cube maps (6 faces), from resolves (rebuilt when a face changes) or guest memory
    D3D12_CPU_DESCRIPTOR_HANDLE nullSrv2D{}, nullSrv3D{}, nullSrvCube{}, nullBuffer{};
    // statistics for the window title
    uint64_t draws = 0, drawn = 0, skipped = 0;
    uint32_t skipReasons[8] = {};
    // depth diagnostics: z-tested draws per comparison function, and resolve depth clears
    uint64_t depthFuncDraws[8] = {};
    uint64_t depthClears = 0; float lastDepthClear = 1.0f;
    // --pixel-log: after each draw of the chosen frame, the chosen pixel of its target is copied to a readback buffer
    struct PixEntry { uint64_t draw, vs, ps; uint32_t colorBase, surf, blend, depthCtl, mask, stencil; int tx, ty; bool resolve; uint32_t dest; DXGI_FORMAT fmt; bool hasDepth = false; int pix = 0; };
    ID3D12Resource* pixReadback = nullptr;
    // --trace-shader: every result of one pixel shader at the pixel-log pixel, per draw (u0)
    ID3D12Resource* traceBuf = nullptr; ID3D12Resource* traceZero = nullptr; ID3D12Resource* traceReadback = nullptr;
    std::vector<uint64_t> traceDraws;   // draw numbers, slot = index
    // --pixel-log probes: per draw over the logged pixel, an occlusion query with depth/stencil off (does it cover the
    // pixel?) and one with the real depth/stencil tests but no writes (does it pass there?)
    ID3D12QueryHeap* probeHeap = nullptr; ID3D12Resource* probeReadback = nullptr;
    struct Probe { uint64_t draw, vs, ps; uint32_t depthCtl, stencil; };
    std::vector<Probe> probes;
    bool traceCopyPending = false, probeCopyPending = false;
    struct DepthRb { ID3D12Resource* res = nullptr; UINT64 size = 0; bool pending = false; uint32_t slot = 0, frame = 0, dest = 0, w = 0, h = 0, pitch = 0, depthCtl = 0; int x0 = 0, y0 = 0; } depthRb;
    // effects diagnostic (2026-11-30 run 2): on the F9 frame, every see-through draw (depth writes off, blended) into a
    // full-size target gets an occlusion query around the real draw: 0 samples = nothing survived depth/stencil
    struct EffDraw { uint64_t draw, vs, ps; uint32_t blend, depthCtl, colorCtl; float alphaRef; uint32_t prim, count; std::string tex; uint32_t surf = 0; };
    std::vector<EffDraw> eff; ID3D12QueryHeap* effHeap = nullptr; ID3D12Resource* effReadback = nullptr; bool effCopyPending = false; uint32_t effFrame = 0;
    std::vector<PixEntry> pix;
} g;

void Fail(const char* what, HRESULT hr)
{
    HRESULT removed = g.dev ? g.dev->GetDeviceRemovedReason() : S_OK;
    Log("!! renderer: %s failed (0x%08lX, device removed reason 0x%08lX) - falling back to the texture viewer\n",
        what, (unsigned long)hr, (unsigned long)removed);
    g.failed = true;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

D3D12_CPU_DESCRIPTOR_HANDLE CpuSrv()
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)g.cpuSrvUsed++ * g.srvInc;
    return h;
}

// Geometry shader for rectangle lists: the three vertices give three corners; the fourth is opposite the
// corner between the two shorter edges.
const char* kRectGs = R"(
struct V { float4 pos : SV_Position; float4 o[16] : TEXCOORD0; };
[maxvertexcount(4)]
void main(triangle V v[3], inout TriangleStream<V> s)
{
    float2 p0 = v[0].pos.xy / v[0].pos.w, p1 = v[1].pos.xy / v[1].pos.w, p2 = v[2].pos.xy / v[2].pos.w;
    float d01 = dot(p0 - p1, p0 - p1), d12 = dot(p1 - p2, p1 - p2), d20 = dot(p2 - p0, p2 - p0);
    int c = (d12 >= d01 && d12 >= d20) ? 0 : (d20 >= d01 ? 1 : 2);   // corner = vertex opposite the longest edge
    int a = (c + 1) % 3, b = (c + 2) % 3;
    V d;
    d.pos = v[a].pos + v[b].pos - v[c].pos;
    [unroll] for (int i = 0; i < 16; i++) d.o[i] = v[a].o[i] + v[b].o[i] - v[c].o[i];
    s.Append(v[c]); s.Append(v[a]); s.Append(v[b]); s.Append(d);
}
)";

bool Init()
{
    HWND hwnd = (HWND)GetGameWindowHandle();
    if (!hwnd) return false;                                     // window not created yet: try again later
    HRESULT hr;
    if (FAILED(hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev)))) { Fail("D3D12CreateDevice", hr); return false; }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)))) { Fail("CreateCommandQueue", hr); return false; }

    IDXGIFactory4* factory = nullptr;
    if (FAILED(hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { Fail("CreateDXGIFactory1", hr); return false; }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = kWidth; sd.Height = kHeight; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(hr = factory->CreateSwapChainForHwnd(g.queue, hwnd, &sd, nullptr, nullptr, &sc1))) { Fail("CreateSwapChainForHwnd", hr); return false; }
    sc1->QueryInterface(IID_PPV_ARGS(&g.swap)); sc1->Release();
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    for (UINT i = 0; i < 2; i++) g.swap->GetBuffer(i, IID_PPV_ARGS(&g.backBuffers[i]));

    // render-target and depth descriptor heaps (targets are created when the game first draws to them)
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1024;
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtvHeap)))) { Fail("RTV heap", hr); return false; }
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 256;
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.dsvHeap)))) { Fail("DSV heap", hr); return false; }
    g.rtvInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.dsvInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    for (UINT i = 0; i < 2; i++)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * g.rtvInc;
        g.dev->CreateRenderTargetView(g.backBuffers[i], nullptr, h);
    }
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kFrames * kDescriptorsPerFrame; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(hr = g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.srvHeap)))) { Fail("descriptor heap", hr); return false; }
    hd.NumDescriptors = 65536; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.cpuSrvHeap));
    g.srvInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // null views for unused texture slots
    D3D12_SHADER_RESOURCE_VIEW_DESC nv{}; nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; nv.Texture2D.MipLevels = 1; g.nullSrv2D = CpuSrv(); g.dev->CreateShaderResourceView(nullptr, &nv, g.nullSrv2D);
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; nv.Texture3D.MipLevels = 1; g.nullSrv3D = CpuSrv(); g.dev->CreateShaderResourceView(nullptr, &nv, g.nullSrv3D);
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; nv.TextureCube.MipLevels = 1; g.nullSrvCube = CpuSrv(); g.dev->CreateShaderResourceView(nullptr, &nv, g.nullSrvCube);
    nv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; nv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; nv.Buffer.NumElements = 1; g.nullBuffer = CpuSrv(); g.dev->CreateShaderResourceView(nullptr, &nv, g.nullBuffer);

    // root signature: b0 VS floats, b0 PS floats, b1 bool/loop, b2 fetch, b3 system, table t0..t41, 32 static samplers
    D3D12_ROOT_PARAMETER rp[9] = {};
    for (int i = 0; i < 5; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; }
    rp[0].Descriptor.ShaderRegister = 0; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rp[1].Descriptor.ShaderRegister = 0; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[2].Descriptor.ShaderRegister = 1;
    rp[3].Descriptor.ShaderRegister = 2;
    rp[4].Descriptor.ShaderRegister = 3;
    // param 5: per draw, t0 + t40..t41 (3 descriptors); param 8: textures t1..t32, one table per distinct texture set
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0; ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[1].NumDescriptors = 2; ranges[1].BaseShaderRegister = 40; ranges[1].OffsetInDescriptorsFromTableStart = 1;
    rp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[5].DescriptorTable.NumDescriptorRanges = 2; rp[5].DescriptorTable.pDescriptorRanges = ranges;
    D3D12_DESCRIPTOR_RANGE trange{}; trange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; trange.NumDescriptors = kTexTableSize; trange.BaseShaderRegister = 1;
    rp[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[8].DescriptorTable.NumDescriptorRanges = 1; rp[8].DescriptorTable.pDescriptorRanges = &trange;
    // s0..s15: a sampler table built from each texture's fetch constant (filters, clamp modes, LOD range);
    // s16..s31 (rarely used): plain linear repeat static samplers
    D3D12_STATIC_SAMPLER_DESC ss[kStaticTextureSlots - kSamplerTable] = {};
    for (UINT i = 0; i < kStaticTextureSlots - kSamplerTable; i++)
    {
        ss[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[i].AddressU = ss[i].AddressV = ss[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss[i].MaxLOD = D3D12_FLOAT32_MAX; ss[i].ShaderRegister = kSamplerTable + i; ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_DESCRIPTOR_RANGE srange{}; srange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; srange.NumDescriptors = kSamplerTable; srange.BaseShaderRegister = 0;
    rp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[7].DescriptorTable.NumDescriptorRanges = 1; rp[7].DescriptorTable.pDescriptorRanges = &srange;
    {
        D3D12_DESCRIPTOR_HEAP_DESC sh{}; sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; sh.NumDescriptors = 2048; sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(hr = g.dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&g.samplerHeap)))) { Fail("sampler heap", hr); return false; }
        g.samplerInc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
    rp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; rp[6].Descriptor.ShaderRegister = 4;   // u4: --trace-shader (SM5: u0-u3 overlap the colour outputs)
    D3D12_ROOT_SIGNATURE_DESC rs{}; rs.NumParameters = 9; rs.pParameters = rp; rs.NumStaticSamplers = kStaticTextureSlots - kSamplerTable; rs.pStaticSamplers = ss;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* rsBlob = nullptr; ID3DBlob* rsErr = nullptr;
    if (FAILED(hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr)))
    {
        if (rsErr) Log("!! renderer: root signature: %s\n", (const char*)rsErr->GetBufferPointer());
        Fail("D3D12SerializeRootSignature", hr); return false;
    }
    if (FAILED(hr = g.dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&g.root)))) { Fail("CreateRootSignature", hr); return false; }
    rsBlob->Release();

    ID3DBlob* err = nullptr;
    if (FAILED(hr = D3DCompile(kRectGs, strlen(kRectGs), "rect_gs", nullptr, nullptr, "main", "gs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &g.rectGs, &err)))
    {
        if (err) Log("!! renderer: rectangle geometry shader: %s\n", (const char*)err->GetBufferPointer());
        g.rectGs = nullptr;                                     // rectangle lists will be skipped
    }

    // blit: draws one texture over the whole back buffer (presenting the game's front buffer)
    {
        D3D12_DESCRIPTOR_RANGE br{}; br.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; br.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER bp{}; bp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; bp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        bp.DescriptorTable.NumDescriptorRanges = 1; bp.DescriptorTable.pDescriptorRanges = &br;
        D3D12_STATIC_SAMPLER_DESC bs{}; bs.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        bs.AddressU = bs.AddressV = bs.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; bs.MaxLOD = D3D12_FLOAT32_MAX;
        bs.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC brs{}; brs.NumParameters = 1; brs.pParameters = &bp; brs.NumStaticSamplers = 1; brs.pStaticSamplers = &bs;
        ID3DBlob* b = nullptr; ID3DBlob* e = nullptr;
        if (SUCCEEDED(D3D12SerializeRootSignature(&brs, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)))
        { g.dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&g.blitRoot)); b->Release(); }
        static const char* kBlit = R"(
Texture2D<float4> t : register(t0);
SamplerState s : register(s0);
void vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{ uv = float2((id << 1) & 2, id & 2); pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(t.Sample(s, uv).rgb, 1); }
)";
        ID3DBlob* vsb = nullptr; ID3DBlob* psb = nullptr;
        D3DCompile(kBlit, strlen(kBlit), "blit", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, nullptr);
        D3DCompile(kBlit, strlen(kBlit), "blit", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, nullptr);
        if (vsb && psb && g.blitRoot)
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = g.blitRoot;
            d.VS = { vsb->GetBufferPointer(), vsb->GetBufferSize() }; d.PS = { psb->GetBufferPointer(), psb->GetBufferSize() };
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = 0xFFFFFFFF;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1; d.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
            g.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g.blitPso));
        }
        if (!g.blitPso) { Fail("blit pipeline", E_FAIL); return false; }
    }

    // per-frame upload buffers + command allocators
    D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kUploadSize; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (UINT f = 0; f < kFrames; f++)
    {
        if (FAILED(hr = g.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g.frames[f].upload)))) { Fail("upload buffer", hr); return false; }
        D3D12_RANGE none{ 0, 0 };
        g.frames[f].upload->Map(0, &none, (void**)&g.frames[f].cpu);
        g.frames[f].gpu = g.frames[f].upload->GetGPUVirtualAddress();
        g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.frames[f].alloc));
    }
    if (FAILED(hr = g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.frames[0].alloc, nullptr, IID_PPV_ARGS(&g.list)))) { Fail("CreateCommandList", hr); return false; }
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    g.fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);

    Log("   renderer: Direct3D 12 started (window %ux%u)\n", kWidth, kHeight);
    g.ready = true;
    return true;
}

// Upload-buffer allocation for this frame. Returns false when the frame's buffer is full.
bool Alloc(UINT64 size, UINT64 align, UINT64& offset)
{
    auto& f = g.frames[g.frame];
    UINT64 o = AlignUp(f.used, align);
    if (o + size > kUploadSize) return false;
    f.used = o + size;
    offset = o;
    return true;
}

// FXC compile of a translated shader + write to the disk cache. Runs on the GPU thread (--sync-shaders) or on a
// compile thread; sets s.ok last.
static std::mutex g_compileStatsMutex;
bool CompileShaderBlob(Shader& s, bool pixel, uint64_t hash, const std::string& cachePathStr)
{
    const char* cachePath = cachePathStr.c_str();
    struct { uint64_t hash; } code{ hash };
    auto t0 = std::chrono::steady_clock::now();
    ID3DBlob* err = nullptr;
    ProfScope profCompile{4};
    HRESULT hr = D3DCompile(s.info.hlsl.data(), s.info.hlsl.size(), "xenos", nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &s.blob, &err);
    if (FAILED(hr))
    {   // some shaders only compile with the optimiser off (shader check 2026-11-27): try that before giving up
        if (err) { err->Release(); err = nullptr; }
        hr = D3DCompile(s.info.hlsl.data(), s.info.hlsl.size(), "xenos", nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0",
                        D3DCOMPILE_SKIP_OPTIMIZATION, 0, &s.blob, &err);
        if (SUCCEEDED(hr)) Log("   renderer: shader %016llX compiled with the optimiser off\n", (unsigned long long)code.hash);
    }
    if (FAILED(hr))
    {
        Log("!! renderer: shader %016llX does not compile: %s\n", (unsigned long long)code.hash, err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return false;
    }
    {
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        { std::lock_guard<std::mutex> lk(g_compileStatsMutex); g.shaderCompileMs += ms; g.shaderCompiles++; }
        static std::atomic<int> s_slowCompile{0};
        if (ms > 15 && s_slowCompile++ < 60) Log(">> renderer: compiling %s shader %016llX took %.0f ms (frame %u)\n", pixel ? "pixel" : "vertex", (unsigned long long)code.hash, ms, g.frameNumber);
        HANDLE f = CreateFileA(cachePath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; WriteFile(f, s.blob->GetBufferPointer(), (DWORD)s.blob->GetBufferSize(), &w, nullptr); CloseHandle(f); }
    }
    s.ok = true;
    return true;
}

// Background shader compiles: a few worker threads (FXC is safe to call from several threads)
static std::mutex g_compileMutex;
static std::condition_variable g_compileCv;
static std::deque<std::function<void()>> g_compileQueue;
static std::atomic<int> g_compileBacklog{0};
void QueueShaderCompile(std::function<void()> job)
{
    static std::once_flag once;
    std::call_once(once, [] {
        unsigned n = std::max(1u, std::min(4u, std::thread::hardware_concurrency() / 2));
        for (unsigned i = 0; i < n; i++)
            std::thread([] {
                for (;;)
                {
                    std::function<void()> j;
                    { std::unique_lock<std::mutex> lk(g_compileMutex); g_compileCv.wait(lk, [] { return !g_compileQueue.empty(); });
                      j = std::move(g_compileQueue.front()); g_compileQueue.pop_front(); }
                    j(); g_compileBacklog--;
                }
            }).detach();
        Log("   renderer: compiling new shaders on %u background threads\n", n);
    });
    g_compileBacklog++;
    { std::lock_guard<std::mutex> lk(g_compileMutex); g_compileQueue.push_back(std::move(job)); }
    g_compileCv.notify_one();
}

Shader* GetShader(XeShaderCode code, bool pixel)
{
    uint64_t key = code.hash ^ (pixel ? 0x9E3779B97F4A7C15ull : 0);
    auto it = g.shaders.find(key);
    if (it != g.shaders.end()) return it->second.ok ? &it->second : nullptr;
    Shader& s = g.shaders[key];
    if (!code.words) return nullptr;
    {
        XenosOptions opt; opt.trace = pixel && g_traceShader == code.hash;
        s.info = TranslateXenosShader(code.words->data(), (uint32_t)code.words->size(), pixel, opt);
        if (pixel && !opt.trace && g_traceShadowShaders && s.info.ok && s.info.hlsl.find("xe_tex15") != std::string::npos)
        {
            opt.trace = true;
            s.info = TranslateXenosShader(code.words->data(), (uint32_t)code.words->size(), pixel, opt);
        }
        if (opt.trace) g_tracedPs.insert(code.hash);
        if (opt.trace)
        {
            char name[64]; snprintf(name, sizeof(name), "trace_%016llX.hlsl", (unsigned long long)code.hash);
            if (FILE* f = fopen(name, "wb")) { fwrite(s.info.hlsl.data(), 1, s.info.hlsl.size(), f); fclose(f); }
            Log("tracing pixel shader %016llX (its HLSL with instruction numbers: %s)\n", (unsigned long long)code.hash, name);
        }
    }
    if (!s.info.ok) { Log("!! renderer: shader %016llX: %s\n", (unsigned long long)code.hash, s.info.error.c_str()); return nullptr; }
    if (pixel)
        for (auto& pr : g_probeShaders)
            if (pr.first == code.hash)
            {
                // --probe-shader HASH:N: output the raw result of the shader's Nth texture fetch (alpha forced to 1)
                std::string& h = s.info.hlsl;
                if (pr.second >= 1000)
                {
                    // HASH:rN -> just before the block that first writes the colour output, show register N
                    size_t at = h.find("xe_color[0].", h.find("[loop] do"));
                    size_t open = at == std::string::npos ? at : h.rfind("{\n", at);
                    if (open != std::string::npos)
                    {
                        size_t ls = h.rfind('\n', open);
                        h.insert(ls + 1, "      xe_color[0] = float4(r[" + std::to_string(pr.second - 1000) + "].xyz * (1.0 / 16.0), 1.0); break;\n");
                        Log("probing pixel shader %016llX register r%u (divided by 16) before its output\n", (unsigned long long)code.hash, pr.second - 1000);
                    }
                    continue;
                }
                size_t pos = 0; uint32_t n = 0;
                while ((pos = h.find("f = XeTexSign(f,", pos)) != std::string::npos)
                {
                    size_t eol = h.find('\n', pos);
                    if (++n == pr.second && eol != std::string::npos)
                    {
                        h.insert(eol + 1, "      xe_color[0] = float4(f.rgb, 1.0); break;\n");
                        Log("probing pixel shader %016llX texture fetch %u\n", (unsigned long long)code.hash, n);
                        break;
                    }
                    pos = eol;
                }
            }
    if (pixel)
        for (size_t i = 0; i < g_highlightShaders.size(); i++)
            if (g_highlightShaders[i] == code.hash)
            {
                // --highlight-shader: paint this pixel shader's output a solid colour (keeps alpha), to find what it draws
                static const char* kCol[6] = { "float3(1,0,1)", "float3(0,1,0)", "float3(0,0.4,1)", "float3(1,1,0)", "float3(0,1,1)", "float3(1,0,0)" };
                size_t end = s.info.hlsl.rfind('}');
                if (end != std::string::npos)
                    s.info.hlsl.insert(end, std::string("    xe_color[0].rgb = ") + kCol[i % 6] + ";\n");
                Log("highlighting pixel shader %016llX as colour %zu\n", (unsigned long long)code.hash, i + 1);
            }
    // compiled-shader cache on disk (shadercache\<hash of the HLSL>.dxbc next to the exe): FXC can take seconds on
    // big translated shaders, and every compile stalls the GPU thread (the game then waits on the GPU)
    uint64_t ckey = 1469598103934665603ull;
    for (char ch : s.info.hlsl) { ckey ^= (uint8_t)ch; ckey *= 1099511628211ull; }
    ckey ^= pixel ? 0x5053ull : 0x5653ull; ckey *= 1099511628211ull;
    static std::string cacheDir;
    if (cacheDir.empty())
    {
        char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        cacheDir = exe; cacheDir = cacheDir.substr(0, cacheDir.find_last_of("\\/") + 1) + "shadercache";
        CreateDirectoryA(cacheDir.c_str(), nullptr);
    }
    char cachePath[MAX_PATH + 64]; snprintf(cachePath, sizeof cachePath, "%s\\%016llx.dxbc", cacheDir.c_str(), (unsigned long long)ckey);
    if (HANDLE f = CreateFileA(cachePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); f != INVALID_HANDLE_VALUE)
    {
        DWORD size = GetFileSize(f, nullptr), got = 0;
        if (size && size != INVALID_FILE_SIZE && SUCCEEDED(D3DCreateBlob(size, &s.blob)) &&
            ReadFile(f, s.blob->GetBufferPointer(), size, &got, nullptr) && got == size)
        {
            CloseHandle(f); g.shaderCacheHits++; s.ok = true; return &s;
        }
        if (s.blob) { s.blob->Release(); s.blob = nullptr; }
        CloseHandle(f);
    }
    if (g_asyncShaders)
    {
        // compile on a background thread; the draws using it are skipped until it is ready (a moment of pop-in the
        // first time something new appears, instead of the whole game freezing while FXC runs)
        s.pending = true;
        std::string path = cachePath;
        uint64_t hash = code.hash;
        Shader* sp = &s;
        QueueShaderCompile([sp, pixel, hash, path] { CompileShaderBlob(*sp, pixel, hash, path); });
        return nullptr;
    }
    return CompileShaderBlob(s, pixel, code.hash, cachePath) ? &s : nullptr;
}

D3D12_BLEND XeBlend(uint32_t b)
{
    switch (b)
    {
    case 0: return D3D12_BLEND_ZERO;               case 1: return D3D12_BLEND_ONE;
    case 4: return D3D12_BLEND_SRC_COLOR;          case 5: return D3D12_BLEND_INV_SRC_COLOR;
    case 6: return D3D12_BLEND_SRC_ALPHA;          case 7: return D3D12_BLEND_INV_SRC_ALPHA;
    case 8: return D3D12_BLEND_DEST_COLOR;         case 9: return D3D12_BLEND_INV_DEST_COLOR;
    case 10: return D3D12_BLEND_DEST_ALPHA;        case 11: return D3D12_BLEND_INV_DEST_ALPHA;
    case 12: return D3D12_BLEND_BLEND_FACTOR;      case 13: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 14: return D3D12_BLEND_BLEND_FACTOR;      case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
    default: return D3D12_BLEND_ONE;
    }
}
D3D12_BLEND XeBlendAlpha(uint32_t b)
{
    D3D12_BLEND r = XeBlend(b);                                    // alpha blend factors may not use colour
    if (r == D3D12_BLEND_SRC_COLOR) return D3D12_BLEND_SRC_ALPHA;
    if (r == D3D12_BLEND_INV_SRC_COLOR) return D3D12_BLEND_INV_SRC_ALPHA;
    if (r == D3D12_BLEND_DEST_COLOR) return D3D12_BLEND_DEST_ALPHA;
    if (r == D3D12_BLEND_INV_DEST_COLOR) return D3D12_BLEND_INV_DEST_ALPHA;
    return r;
}
D3D12_BLEND_OP XeBlendOp(uint32_t o)
{
    switch (o) { case 1: return D3D12_BLEND_OP_SUBTRACT; case 2: return D3D12_BLEND_OP_MIN; case 3: return D3D12_BLEND_OP_MAX;
                 case 4: return D3D12_BLEND_OP_REV_SUBTRACT; default: return D3D12_BLEND_OP_ADD; }
}

ID3D12PipelineState* GetPso(Shader* vs, Shader* ps, uint64_t vsHash, uint64_t psHash, D3D12_PRIMITIVE_TOPOLOGY_TYPE topo,
                            bool rect, uint32_t blend, uint32_t depthCtl, uint32_t colorMask, uint32_t cull, uint32_t stencilMasks, DXGI_FORMAT rtFmt, int depthBias, float slopeBias)
{
    uint64_t key = vsHash * 0x100000001B3ull ^ psHash ^ ((uint64_t)topo << 56) ^ ((uint64_t)rect << 60)
                 ^ ((uint64_t)blend * 0x9E3779B1ull) ^ ((uint64_t)depthCtl << 32) ^ ((uint64_t)(colorMask & 0xF) << 52)
                 ^ ((uint64_t)(cull & 7) << 61) ^ ((uint64_t)(cull & 7) * 0xC2B2AE3D27D4EB4Full)
                 ^ ((uint64_t)stencilMasks * 0xFF51AFD7ED558CCDull) ^ ((uint64_t)rtFmt * 0x9FB21C651E98DF25ull)
                 ^ ((uint64_t)(uint32_t)depthBias * 0xD6E8FEB86659FD93ull) ^ ((uint64_t)FloatBits(slopeBias) * 0xA0761D6478BD642Full);
    State::PsoState st{};
    st.vs = vsHash; st.ps = psHash; st.topo = (uint32_t)topo; st.rect = rect; st.blend = blend; st.depthCtl = depthCtl;
    st.colorMask = colorMask & 0xF; st.cull = cull & 7; st.stencil = stencilMasks; st.rtFmt = (uint32_t)rtFmt; st.bias = depthBias;
    st.slope = FloatBits(slopeBias);
    auto it = g.psos.find(st);
    if (it != g.psos.end()) return it->second;
    {
        auto [ok, inserted] = g.oldKeys.try_emplace(key, st);
        if (!inserted && !(ok->second == st) && g.psoOldKeyCollisions++ < 10)
        {
            const State::PsoState& a = ok->second;
            Log(">> renderer: OLD PIPELINE KEY COLLISION %016llX: vs %016llX ps %016llX rect %u | depthctl %08X vs %08X, colour mask %X vs %X, "
                "blend %08X vs %08X, topo %u vs %u, cull %u vs %u, stencil %08X vs %08X - the old cache would have reused the wrong pipeline\n",
                (unsigned long long)key, (unsigned long long)vsHash, (unsigned long long)psHash, (unsigned)rect, a.depthCtl, st.depthCtl,
                a.colorMask, st.colorMask, a.blend, st.blend, a.topo, st.topo, a.cull, st.cull, a.stencil, st.stencil);
        }
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.root;
    d.VS = { vs->blob->GetBufferPointer(), vs->blob->GetBufferSize() };
    d.PS = { ps->blob->GetBufferPointer(), ps->blob->GetBufferSize() };
    if (rect && g.rectGs) d.GS = { g.rectGs->GetBufferPointer(), g.rectGs->GetBufferSize() };
    auto& bt = d.BlendState.RenderTarget[0];
    uint32_t cs = blend & 0x1F, cop = (blend >> 5) & 7, cd = (blend >> 8) & 0x1F;
    uint32_t as = (blend >> 16) & 0x1F, aop = (blend >> 21) & 7, ad = (blend >> 24) & 0x1F;
    bt.BlendEnable = !(cs == 1 && cd == 0 && cop == 0 && as == 1 && ad == 0 && aop == 0);
    bt.SrcBlend = XeBlend(cs); bt.DestBlend = XeBlend(cd); bt.BlendOp = XeBlendOp(cop);
    bt.SrcBlendAlpha = XeBlendAlpha(as); bt.DestBlendAlpha = XeBlendAlpha(ad); bt.BlendOpAlpha = XeBlendOp(aop);
    bt.LogicOp = D3D12_LOGIC_OP_NOOP;
    bt.RenderTargetWriteMask = (UINT8)(colorMask & 0xF);
    d.SampleMask = 0xFFFFFFFF;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // PA_SU_SC_MODE_CNTL: bit 0 cull front, bit 1 cull back, bit 2 face (0 = counter-clockwise is front), as Xenia
    d.RasterizerState.CullMode = (topo == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !rect && (cull & 2)) ? D3D12_CULL_MODE_BACK
                               : (topo == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !rect && (cull & 1)) ? D3D12_CULL_MODE_FRONT
                               : D3D12_CULL_MODE_NONE;
    // As Xenia: face 0 = counter-clockwise is front. (2026-11-27: the opposite rule culled the fronts of 3D meshes -
    // inside-out heads, missing eyes/teeth/hair; the "black screen" that suggested flipping it was the loading screen.)
    d.RasterizerState.FrontCounterClockwise = ((cull >> 2) & 1) == 0;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.RasterizerState.DepthBias = depthBias; d.RasterizerState.SlopeScaledDepthBias = slopeBias;
    bool zEnable = (depthCtl >> 1) & 1, zWrite = (depthCtl >> 2) & 1;
    static const D3D12_COMPARISON_FUNC kCmp[8] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
        D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
        D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
    d.DepthStencilState.DepthEnable = zEnable;
    d.DepthStencilState.DepthWriteMask = zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = kCmp[(depthCtl >> 4) & 7];
    // Stencil (RB_DEPTHCONTROL bit 0, funcs/ops as Xenia; masks from RB_STENCILREFMASK). The game marks the character
    // in stencil and its full-screen fog/glow passes test it, so without stencil those passes wash over the character.
    static const D3D12_STENCIL_OP kOp[8] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE,
        D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
    if (depthCtl & 1)
    {
        auto& ds = d.DepthStencilState;
        ds.StencilEnable = TRUE;
        ds.StencilReadMask = (UINT8)((stencilMasks >> 8) & 0xFF);
        ds.StencilWriteMask = (UINT8)((stencilMasks >> 16) & 0xFF);
        ds.FrontFace = { kOp[(depthCtl >> 11) & 7], kOp[(depthCtl >> 17) & 7], kOp[(depthCtl >> 14) & 7], kCmp[(depthCtl >> 8) & 7] };
        ds.BackFace = ((depthCtl >> 7) & 1)
            ? D3D12_DEPTH_STENCILOP_DESC{ kOp[(depthCtl >> 23) & 7], kOp[(depthCtl >> 29) & 7], kOp[(depthCtl >> 26) & 7], kCmp[(depthCtl >> 20) & 7] }
            : ds.FrontFace;
    }
    d.PrimitiveTopologyType = topo;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtFmt;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    // pipeline cache on disk (psocache\<key>.bin next to the exe): the driver's compiled pipeline, so a pipeline is
    // only built from scratch once per machine and driver (first-time builds took ~20 s over one mission)
    uint64_t dkey = key;
    auto mix = [&](const void* p, size_t n) { const uint8_t* b = (const uint8_t*)p; for (size_t i = 0; i < n; i++) { dkey ^= b[i]; dkey *= 1099511628211ull; } };
    mix(&st, sizeof st);   // the full state, so two states never share a cache file
    mix(d.VS.pShaderBytecode, d.VS.BytecodeLength); mix(d.PS.pShaderBytecode, d.PS.BytecodeLength);
    if (d.GS.pShaderBytecode) mix(d.GS.pShaderBytecode, d.GS.BytecodeLength);
    static std::string psoDir;
    if (psoDir.empty())
    {
        char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        psoDir = exe; psoDir = psoDir.substr(0, psoDir.find_last_of("\\/") + 1) + "psocache";
        CreateDirectoryA(psoDir.c_str(), nullptr);
    }
    char psoPath[MAX_PATH + 64]; snprintf(psoPath, sizeof psoPath, "%s\\%016llx.bin", psoDir.c_str(), (unsigned long long)dkey);
    std::vector<uint8_t> cached;
    if (HANDLE f = CreateFileA(psoPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); f != INVALID_HANDLE_VALUE)
    {
        DWORD size = GetFileSize(f, nullptr), got = 0;
        if (size && size != INVALID_FILE_SIZE) { cached.resize(size); if (!ReadFile(f, cached.data(), size, &got, nullptr) || got != size) cached.clear(); }
        CloseHandle(f);
    }
    auto tp = std::chrono::steady_clock::now();
    ProfScope profPso{4};
    HRESULT hr = E_FAIL;
    if (!cached.empty())
    {
        d.CachedPSO = { cached.data(), cached.size() };
        hr = g.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        d.CachedPSO = {};
        if (SUCCEEDED(hr)) g.psoCacheHits++; else pso = nullptr;   // e.g. a new driver: build it again below
    }
    bool fresh = FAILED(hr);
    if (fresh) hr = g.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (fresh && SUCCEEDED(hr))
    {
        ID3DBlob* blob = nullptr;
        if (SUCCEEDED(pso->GetCachedBlob(&blob)) && blob)
        {
            HANDLE f = CreateFileA(psoPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; WriteFile(f, blob->GetBufferPointer(), (DWORD)blob->GetBufferSize(), &w, nullptr); CloseHandle(f); }
            blob->Release();
        }
    }
    {
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
        g.psoMs += ms;
        g_prof[7] += (uint64_t)(ms * 1000.0);
        static int s_slowPso = 0;
        if (ms > 15 && s_slowPso < 60) { s_slowPso++; Log(">> renderer: pipeline vs %016llX ps %016llX took %.0f ms (%s, frame %u)\n",
            (unsigned long long)vsHash, (unsigned long long)psHash, ms, fresh ? "built new" : "from the pipeline cache", g.frameNumber); }
    }
    if (FAILED(hr))
    {
        static int s_logs = 0;
        if (s_logs++ < 10) Log("!! renderer: pipeline state for vs %016llX ps %016llX failed (0x%08lX)\n",
                               (unsigned long long)vsHash, (unsigned long long)psHash, (unsigned long)hr);
        pso = nullptr;
    }
    g.psos[st] = pso;
    return pso;
}

// Xenia texture_util: the level at which mips start sharing one 32x32 tile, and a packed level's offset (in texels)
uint32_t Log2Ceil(uint32_t v) { uint32_t l = 0; while ((1u << l) < v) l++; return l; }
uint32_t PackedMipLevel(uint32_t w, uint32_t h) { uint32_t l = Log2Ceil(w < h ? w : h); return l > 4 ? l - 4 : 0; }
bool PackedMipOffset(uint32_t w, uint32_t h, uint32_t mip, uint32_t& x, uint32_t& y)
{
    uint32_t lw = Log2Ceil(w), lh = Log2Ceil(h), ls = lw < lh ? lw : lh;
    x = y = 0;
    if (ls > 4 + mip) return false;
    uint32_t base = ls > 4 ? ls - 4 : 0, pm = mip - base;
    bool wide = lw > (lh > 1 ? lh : 1);
    if (pm < 3) { if (wide) y = 16 >> pm; else x = 16 >> pm; }
    else if (wide) x = (1u << (lw - base)) >> (pm - 2);
    else y = (1u << (lh - base)) >> (pm - 2);
    return true;
}

// Sampler state of a fetch constant, as one key: clamp x/y/z (dword 0 bits 10-18), mag/min/mip filter (dword 3 bits
// 19-24), anisotropy (dword 3 bits 25-27), LOD min/max (dword 4 bits 2-9), LOD bias (dword 4 bits 12-21, 5 fraction
// bits), border colour (dword 5 bits 0-1). Enums as Xenia xenos.h (ClampMode, TextureFilter, AnisoFilter, BorderColor).
uint64_t SamplerKey(const uint32_t* f)
{
    // LOD min/max/bias are left out on purpose: they vary per texture and made the tables run out (> 64 per frame);
    // the textures' own mip counts already limit the levels.
    return (uint64_t)((f[0] >> 10) & 0x1FF) | (uint64_t)((f[3] >> 19) & 0x1FF) << 9 | (uint64_t)(f[5] & 3) << 36 | 1ull << 40;
}
D3D12_SAMPLER_DESC SamplerFromKey(uint64_t k)
{
    D3D12_SAMPLER_DESC d{};
    if (!(k >> 40))   // unused slot: plain linear repeat
    {
        d.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        d.MaxLOD = D3D12_FLOAT32_MAX; return d;
    }
    static const D3D12_TEXTURE_ADDRESS_MODE kAddr[8] = { D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE };
    d.AddressU = kAddr[k & 7]; d.AddressV = kAddr[(k >> 3) & 7]; d.AddressW = kAddr[(k >> 6) & 7];
    uint32_t mag = (k >> 9) & 3, min = (k >> 11) & 3, mip = (k >> 13) & 3, aniso = (k >> 15) & 7;
    bool magL = mag == 1, minL = min == 1, mipL = mip == 1;
    d.Filter = D3D12_ENCODE_BASIC_FILTER(minL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                         magL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                         mipL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    if (aniso >= 2 && aniso <= 5) { d.Filter = D3D12_FILTER_ANISOTROPIC; d.MaxAnisotropy = 1u << (aniso - 1); }
    uint32_t minLevel = (k >> 18) & 0xF, maxLevel = (k >> 22) & 0xF;
    int32_t bias = (int32_t)(((k >> 26) & 0x3FF) << 22) >> 22;
    (void)minLevel; (void)maxLevel; (void)bias;
    d.MinLOD = 0.0f; d.MaxLOD = mip == 2 ? 0.0f : D3D12_FLOAT32_MAX;   // 2 = base map only
    float bc = ((k >> 36) & 3) == 1 ? 1.0f : 0.0f;
    d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = bc; d.BorderColor[3] = bc;
    d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    return d;
}
// GPU handle of a sampler table (s0..s15) for these states. The 2048-sampler heap holds 128 tables shared by all
// frames: a table is reused by any later draw with the same states, and a slot is only rewritten once no frame still
// in flight can be using it (least recently used first).
D3D12_GPU_DESCRIPTOR_HANDLE SamplerTable(const uint64_t keys[32])
{
    uint64_t h = 1469598103934665603ull;
    for (UINT i = 0; i < kSamplerTable; i++) { h ^= keys[i]; h *= 1099511628211ull; }
    const UINT slots = 2048 / kSamplerTable;
    if (g.samplerSlots.empty()) g.samplerSlots.resize(slots);
    UINT slot;
    auto it = g.samplerIndex.find(h);
    if (it != g.samplerIndex.end()) slot = it->second;
    else
    {
        slot = slots;
        uint32_t oldest = UINT32_MAX;
        for (UINT i = 0; i < slots; i++)
        {
            auto& e = g.samplerSlots[i];
            if (!e.used) { slot = i; break; }
            if (e.lastFrame + kFrames <= g.frameNumber && e.lastFrame < oldest) { oldest = e.lastFrame; slot = i; }
        }
        if (slot == slots)
        {
            static bool s_warned = false;
            if (!s_warned) { s_warned = true; Log("!! renderer: more than %u different sampler tables in flight - later ones reuse the first\n", slots); }
            slot = 0;
        }
        else
        {
            auto& e = g.samplerSlots[slot];
            if (e.used) g.samplerIndex.erase(e.key);
            e.key = h; e.used = true;
            g.samplerIndex[h] = slot;
            D3D12_CPU_DESCRIPTOR_HANDLE c = g.samplerHeap->GetCPUDescriptorHandleForHeapStart(); c.ptr += (SIZE_T)slot * kSamplerTable * g.samplerInc;
            for (UINT i = 0; i < kSamplerTable; i++) { D3D12_SAMPLER_DESC d = SamplerFromKey(keys[i]); g.dev->CreateSampler(&d, c); c.ptr += g.samplerInc; }
        }
    }
    g.samplerSlots[slot].lastFrame = g.frameNumber;
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g.samplerHeap->GetGPUDescriptorHandleForHeapStart(); gh.ptr += (UINT64)slot * kSamplerTable * g.samplerInc;
    return gh;
}
// Texture for a fetch slot (decoded + uploaded once, then cached).
// Lighting flicker diagnostic (2026-11-30, video: whole-scene lighting / shadows change for single frames in the
// intro cutscene). For 40 frames after F9, each frame logs which GPU-copied (resolved) images were written and which
// were sampled - sampled before this frame's copy (= last frame's image), and textures that point inside a resolved
// image (so they are read from guest memory instead). Bad frames should differ from good ones somewhere here.
static int g_resStatFrames = 0;
struct ResStat { uint32_t addr; char kind; uint32_t n; };   // kind: W written, S sampled (fresh), O sampled OLD, I inside miss
static std::vector<ResStat> g_resStats;
// Diagnostic 2 (same 40 frames): which (vertex, pixel shader) pairs were drawn how often this frame, and the skip
// reasons - logged as the change from the previous frame, so a one-frame flicker shows as a draw that is missing,
// extra or skipped in exactly that frame.
static std::map<std::pair<uint64_t, uint64_t>, uint32_t> g_drawCounts, g_drawCountsPrev;
static uint32_t g_skipPrev[8] = {};
// Effects diagnostic (2026-11-30: fire / explosion effects missing in the intro). Particles on the 360 are often point
// sprites: point lists the GPU expands to quads (size from PA_SU_POINT_SIZE or the vertex shader). We draw point
// lists as 1-pixel points. Count draws per primitive type, and log the first point-list draws in detail.
static uint64_t g_primCounts[32] = {};
// effects run 2: the particle "size" dword read 0.0 at draw time - re-read it later to see whether the game writes it
// after submitting the draw (then we read the vertex data too early)
struct LateCheck { uint64_t vs; uint32_t addr; uint32_t endian; uint32_t frame; float atDraw; };
static std::vector<LateCheck> g_lateChecks;
static int g_pointDrawLogs = 0;
static void ResStatAdd(uint32_t addr, char kind)
{
    if (g_resStatFrames <= 0) return;
    for (auto& r : g_resStats) if (r.addr == addr && r.kind == kind) { r.n++; return; }
    if (g_resStats.size() < 200) g_resStats.push_back({ addr, kind, 1 });
}
// ---- cube maps (2026-11-30) ----
// Xenos stores a cube map as 6 faces one after another, each laid out like a 2D texture of the face size, the stride
// rounded to 32x32 blocks and 4 KB (Xenia texture_util GetGuestTextureLayout, array slices). The game renders its
// reflection cube maps on the GPU (2 faces a frame round-robin + another every 12 frames), resolving each face to its
// slot - those faces live in our resolved images, so the cube is assembled from them on the GPU and rebuilt when any
// face was written again. Cube maps the game loaded from disk are decoded from guest memory once. Base level only.
static uint32_t Align32(uint32_t v) { return (v + 31) & ~31u; }
D3D12_CPU_DESCRIPTOR_HANDLE GetCubeTexture(const uint32_t* regs, uint32_t slot, bool* fromResolve)
{
    const uint32_t* f = &regs[0x4800 + slot * 6];
    if ((f[0] & 3) != 2) return g.nullSrvCube;
    TexInfo t{};
    t.slot = slot; t.tiled = (f[0] >> 31) != 0; t.pitch = ((f[0] >> 22) & 0x1FF) * 32;
    t.format = f[1] & 0x3F; t.endian = (f[1] >> 6) & 3; t.address = f[1] & 0xFFFFF000u;
    t.width = (f[2] & 0x1FFF) + 1; t.height = ((f[2] >> 13) & 0x1FFF) + 1;
    if (!t.address || t.width > 4096 || t.height > 4096) return g.nullSrvCube;
    uint32_t phys = t.address & 0x1FFFF000u;
    static std::set<uint32_t> s_logged;
    bool first = s_logged.insert(phys).second && s_logged.size() < 64;
    if (t.width != t.height)
    {   // D3D12 cube faces must be square (seen: 05B23000 768x128 DXT1 in the intro) - keep it black rather than invalid
        if (first) Log("   renderer: cube map %08X %ux%u format %u is not square - left black\n", phys, t.width, t.height, t.format);
        return g.nullSrvCube;
    }

    auto f0 = g.resolved.find(phys);
    if (f0 != g.resolved.end() && f0->second.res && !f0->second.depth)
    {
        // faces from resolves
        DXGI_FORMAT fmt = f0->second.fmt;
        uint32_t stride = (Align32(t.width) * Align32(t.height) * f0->second.bpp + 4095) & ~4095u;
        State::Resolved* face[6] = {};
        uint64_t stamp = 0; uint32_t mask = 0;
        for (uint32_t k = 0; k < 6; k++)
        {
            auto it = g.resolved.find(phys + k * stride);
            if (it == g.resolved.end() || !it->second.res || it->second.depth || it->second.fmt != fmt || it->second.w < t.width || it->second.h < t.height) continue;
            face[k] = &it->second; mask |= 1u << k;
            stamp = stamp * 1000003ull + it->second.writes + 1;
            ResStatAdd(phys + k * stride, it->second.lastWrite == g.frameNumber ? 'S' : 'O');
        }
        stamp = stamp * 64 + mask;
        if (first)
            Log("   renderer: cube map %08X %ux%u (fetch format %u) from resolved faces, stride %X, faces found %X%s\n", phys, t.width, t.height,
                t.format, stride, mask, mask == 0x3F ? "" : " (missing faces stay black)");
        if (fromResolve) *fromResolve = true;
        uint64_t key = (uint64_t)phys << 32 ^ (uint64_t)t.width << 16 ^ t.height ^ (uint64_t)fmt << 56 ^ 1ull << 63;
        auto& c = g.cubes[key];
        if (c.res && c.stamp == stamp) return c.srv;
        bool fresh = false;
        if (!c.res || c.fmt != fmt || c.w != t.width || c.h != t.height)
        {
            if (c.res) g.frames[g.frame].tempUploads.push_back(c.res);
            c.res = nullptr;
            D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = t.width; rd.Height = t.height; rd.DepthOrArraySize = 6; rd.MipLevels = 1;
            rd.Format = fmt; rd.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.res))))
            { c.res = nullptr; return g.nullSrvCube; }
            if (!c.srv.ptr) c.srv = CpuSrv();
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = fmt; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.TextureCube.MipLevels = 1;
            g.dev->CreateShaderResourceView(c.res, &sd, c.srv); g.texGen++;
            c.fmt = fmt; c.w = t.width; c.h = t.height; fresh = true;
        }
        if (!fresh)
        {
            D3D12_RESOURCE_BARRIER b = Transition(c.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            g.list->ResourceBarrier(1, &b);
        }
        for (uint32_t k = 0; k < 6; k++)
        {
            if (!face[k]) continue;
            D3D12_RESOURCE_BARRIER b = Transition(face[k]->res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            g.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = face[k]->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
            dst.pResource = c.res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = k;
            D3D12_BOX box{ 0, 0, 0, t.width, t.height, 1 };
            g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            b = Transition(face[k]->res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g.list->ResourceBarrier(1, &b);
        }
        D3D12_RESOURCE_BARRIER b = Transition(c.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        g.list->ResourceBarrier(1, &b);
        c.stamp = stamp;
        return c.srv;
    }

    // faces from guest memory (cube maps loaded with the level), decoded once
    uint64_t key = (uint64_t)phys << 32 ^ (uint64_t)t.width << 16 ^ t.height ^ (uint64_t)t.format << 56 ^ (uint64_t)t.pitch << 26 ^ ((f[3] >> 1) & 0xFFFull) << 40;
    auto it = g.cubes.find(key);
    if (it != g.cubes.end()) return it->second.res ? it->second.srv : g.nullSrvCube;
    auto& c = g.cubes[key];
    bool block = t.format == 18 || t.format == 19 || t.format == 20 || t.format == 60;
    uint32_t bw = block ? 4 : 1, bpb = t.format == 2 ? 1 : t.format == 4 ? 2 : (t.format == 18 || t.format == 60) ? 8 : (t.format == 19 || t.format == 20) ? 16 : 4;
    uint32_t rowAlign = t.tiled ? 32 : (256 / bpb > 32 ? 256 / bpb : 32);
    uint32_t pitchBlocks = ((std::max(t.pitch, t.width) + bw - 1) / bw + rowAlign - 1) / rowAlign * rowAlign;
    uint32_t stride = (pitchBlocks * bpb * Align32((t.height + bw - 1) / bw) + 4095) & ~4095u;
    std::vector<std::vector<uint32_t>> faces(6);
    for (uint32_t k = 0; k < 6; k++)
    {
        TexInfo ft = t; ft.address = t.address + k * stride;
        if (!DecodeTexture(ft, faces[k]))
        {
            if (first) Log("   renderer: cube map %08X %ux%u format %u from guest memory: format not decoded - left black\n", phys, t.width, t.height, t.format);
            return g.nullSrvCube;
        }
    }
    if (first) Log("   renderer: cube map %08X %ux%u format %u %s from guest memory, stride %X\n", phys, t.width, t.height, t.format, t.tiled ? "tiled" : "linear", stride);
    uint32_t swz = (f[3] >> 1) & 0xFFF;
    if (swz != 0x688)
        for (auto& pixels : faces)
            for (uint32_t& px : pixels)
            {
                uint8_t srcc[4] = { (uint8_t)(px >> 16), (uint8_t)(px >> 8), (uint8_t)px, (uint8_t)(px >> 24) };
                uint8_t o[4];
                for (int q = 0; q < 4; q++) { uint32_t sel = (swz >> (3 * q)) & 7; o[q] = sel < 4 ? srcc[sel] : sel == 5 ? 255 : 0; }
                px = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
            }
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = t.width; rd.Height = t.height; rd.DepthOrArraySize = 6; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1;
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.res))))
    { c.res = nullptr; return g.nullSrvCube; }
    UINT64 pitch = AlignUp((UINT64)t.width * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    UINT64 faceBytes = AlignUp(pitch * t.height, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = faceBytes * 6; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* tmp = nullptr;
    if (FAILED(g.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tmp))))
    { c.res->Release(); c.res = nullptr; return g.nullSrvCube; }
    uint8_t* dstp = nullptr; D3D12_RANGE none{ 0, 0 };
    tmp->Map(0, &none, (void**)&dstp);
    for (uint32_t k = 0; k < 6; k++)
        for (UINT y = 0; y < t.height; y++) memcpy(dstp + faceBytes * k + y * pitch, &faces[k][(size_t)y * t.width], (size_t)t.width * 4);
    tmp->Unmap(0, nullptr);
    g.frames[g.frame].tempUploads.push_back(tmp);
    for (uint32_t k = 0; k < 6; k++)
    {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = tmp; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = faceBytes * k;
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, t.width, t.height, 1, (UINT)pitch };
        dst.pResource = c.res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = k;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b = Transition(c.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    c.srv = CpuSrv();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.TextureCube.MipLevels = 1;
    g.dev->CreateShaderResourceView(c.res, &sd, c.srv); g.texGen++;
    c.fmt = DXGI_FORMAT_B8G8R8A8_UNORM; c.w = t.width; c.h = t.height; c.stamp = 0;
    return c.srv;
}

D3D12_CPU_DESCRIPTOR_HANDLE GetTexture(const uint32_t* regs, uint32_t slot, uint32_t dim, bool* fromResolve = nullptr)
{
    if (fromResolve) *fromResolve = false;
    D3D12_CPU_DESCRIPTOR_HANDLE fallback = dim == 2 ? g.nullSrv3D : dim == 3 ? g.nullSrvCube : g.nullSrv2D;
    if (dim == 3) return GetCubeTexture(regs, slot, fromResolve);
    if (dim == 2)
    {   // 3D textures: not yet - log what the game uses (once per address) to decide whether they matter
        const uint32_t* f = &regs[0x4800 + slot * 6];
        static std::set<uint32_t> s_seen3d;
        if ((f[0] & 3) == 2 && s_seen3d.insert(f[1] & 0x1FFFF000u).second && s_seen3d.size() < 32)
            Log("   renderer: 3D texture %08X %ux%ux%u format %u %s - not supported yet (black)\n", f[1] & 0x1FFFF000u, (f[2] & 0x7FF) + 1,
                ((f[2] >> 11) & 0x7FF) + 1, (f[2] >> 22) + 1, f[1] & 0x3F, (f[0] >> 31) ? "tiled" : "linear");
        return fallback;
    }
    const uint32_t* f = &regs[0x4800 + slot * 6];
    if ((f[0] & 3) != 2) return fallback;
    TexInfo t{};
    t.slot = slot; t.tiled = (f[0] >> 31) != 0; t.pitch = ((f[0] >> 22) & 0x1FF) * 32;
    t.format = f[1] & 0x3F; t.endian = (f[1] >> 6) & 3; t.address = f[1] & 0xFFFFF000u;
    t.width = (f[2] & 0x1FFF) + 1; t.height = ((f[2] >> 13) & 0x1FFF) + 1;
    if (!t.address || t.width > 4096 || t.height > 4096) return fallback;
    // Mip chain layout as Xenia's GetGuestTextureLayout / GetPackedMipOffset (texture_util.cc):
    // - packed mips (dword 5 bit 11): once the shorter side is <= 16 texels, that level and all smaller ones share one
    //   32x32 tile, each at its own offset (the base level too, if it is that small);
    // - levels >= 1 start at the mip address (dword 5 bits 12-31), each level's size taken from the power-of-two
    //   rounded base, pitch and height aligned to 32 blocks, every level aligned to 4 KB.
    bool packedMips = ((f[5] >> 11) & 1) != 0;
    uint32_t packedLevel = packedMips ? PackedMipLevel(t.width, t.height) : 99;
    if (packedLevel == 0) PackedMipOffset(t.width, t.height, 0, t.offX, t.offY);
    {
        auto rit = g.resolved.find(t.address & 0x1FFFF000u);             // an image the GPU copied there (resolve)
        if (rit != g.resolved.end() && rit->second.res)
        {
            if (fromResolve) *fromResolve = true;
            ResStatAdd(rit->first, rit->second.lastWrite == g.frameNumber ? 'S' : 'O');
            return rit->second.srv;
        }
        if (g_resStatFrames > 0)
            for (auto& kv : g.resolved)
            {
                uint32_t size = ((kv.second.w + 31) & ~31u) * ((kv.second.h + 31) & ~31u) * kv.second.bpp, phys = t.address & 0x1FFFF000u;
                if (phys > kv.first && phys < kv.first + size) { ResStatAdd(phys, 'I'); break; }
            }
    }
    uint64_t key = (uint64_t)t.address << 32 ^ (uint64_t)t.format << 26 ^ (uint64_t)t.width << 13 ^ t.height ^ (uint64_t)t.pitch << 40 ^ (uint64_t)(t.offX | t.offY) << 58 ^ (uint64_t)f[5] * 0x9E3779B97F4A7C15ull ^ (uint64_t)((f[4] >> 6) & 0xF) << 61;
    auto it = g.textures.find(key);
    if (it != g.textures.end()) { it->second.lastUsed = g.frameNumber; return it->second.srv; }

    uint32_t mipAddress = f[5] & 0xFFFFF000u;
    uint32_t maxLevel = (f[4] >> 6) & 0xF, maxDim = t.width > t.height ? t.width : t.height, dimLevels = 0;
    while ((2u << dimLevels) <= maxDim) dimLevels++;
    if (maxLevel > dimLevels) maxLevel = dimLevels;
    if (!mipAddress) maxLevel = 0;
    std::vector<std::vector<uint32_t>> levels(1);
    if (!DecodeTexture(t, levels[0])) { g.textures[key] = Texture{ nullptr, g.nullSrv2D, g.frameNumber }; return g.nullSrv2D; }
    {
        bool block = t.format == 18 || t.format == 19 || t.format == 20 || t.format == 60;
        uint32_t bw = block ? 4 : 1, bpb = t.format == 2 ? 1 : t.format == 4 ? 2 : (t.format == 18 || t.format == 60) ? 8 : (t.format == 19 || t.format == 20) ? 16 : 4;
        auto np2 = [](uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; };
        auto align = [](uint32_t v, uint32_t a) { return (v + a - 1) / a * a; };
        auto levelPitchTexels = [&](uint32_t l) {
            uint32_t w = np2(t.width) >> l; if (!w) w = 1;
            uint32_t rowAlign = t.tiled ? 32 : (256 / bpb > 32 ? 256 / bpb : 32);
            return align(align(w, bw) / bw, rowAlign) * bw; };
        auto levelBytes = [&](uint32_t l) {
            uint32_t h = np2(t.height) >> l; if (!h) h = 1;
            return align(levelPitchTexels(l) / bw * bpb * align(align(h, bw) / bw, 32), 4096); };
        for (uint32_t l = 1; l <= maxLevel; l++)
        {
            TexInfo m = t;
            m.width = t.width >> l ? t.width >> l : 1; m.height = t.height >> l ? t.height >> l : 1;
            m.offX = m.offY = 0;
            uint32_t storeLevel = l < packedLevel ? l : (packedLevel ? packedLevel : 1);
            uint32_t levelOffset = 0;
            for (uint32_t k = 1; k < storeLevel; k++) levelOffset += levelBytes(k);
            m.address = mipAddress + levelOffset;
            m.pitch = levelPitchTexels(packedLevel == 0 ? 0 : storeLevel);   // a level-0 mip tail uses level-0 sizes (Xenia)
            if (l >= packedLevel) PackedMipOffset(t.width, t.height, l, m.offX, m.offY);
            std::vector<uint32_t> px;
            if (!DecodeTexture(m, px)) break;
            levels.push_back(std::move(px));
        }
    }
    // (decoded above: levels[0] = base, then each mip level)
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = t.width; rd.Height = t.height; rd.DepthOrArraySize = 1;
    rd.MipLevels = (UINT16)levels.size(); rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1;
    Texture tex;
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex.res))))
        return fallback;
    // the texture's swizzle (fetch dword 3, bits 1-12): 3 bits per output channel, 0-3 = source channel, 4 = 0, 5 = 1
    uint32_t swz = (f[3] >> 1) & 0xFFF;
    if (swz != 0x688)
        for (auto& pixels : levels)
            for (uint32_t& px : pixels)
            {
                uint8_t srcc[4] = { (uint8_t)(px >> 16), (uint8_t)(px >> 8), (uint8_t)px, (uint8_t)(px >> 24) };   // R G B A
                uint8_t o[4];
                for (int c = 0; c < 4; c++) { uint32_t sel = (swz >> (3 * c)) & 7; o[c] = sel < 4 ? srcc[sel] : sel == 5 ? 255 : 0; }
                px = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
            }
    // upload all levels through one temporary buffer of its own (released when this frame's buffers are reused)
    std::vector<UINT64> offsets(levels.size()), pitches(levels.size());
    UINT64 total = 0;
    for (size_t l = 0; l < levels.size(); l++)
    {
        UINT lw = t.width >> l ? t.width >> l : 1, lh = t.height >> l ? t.height >> l : 1;
        pitches[l] = AlignUp((UINT64)lw * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        offsets[l] = total; total = AlignUp(total + pitches[l] * lh, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    }
    D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* tmp = nullptr;
    if (FAILED(g.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tmp))))
    { tex.res->Release(); return fallback; }
    uint8_t* dst = nullptr; D3D12_RANGE none{ 0, 0 };
    tmp->Map(0, &none, (void**)&dst);
    for (size_t l = 0; l < levels.size(); l++)
    {
        UINT lw = t.width >> l ? t.width >> l : 1, lh = t.height >> l ? t.height >> l : 1;
        for (UINT y = 0; y < lh; y++) memcpy(dst + offsets[l] + y * pitches[l], &levels[l][(size_t)y * lw], (size_t)lw * 4);
    }
    tmp->Unmap(0, nullptr);
    g.frames[g.frame].tempUploads.push_back(tmp);
    for (size_t l = 0; l < levels.size(); l++)
    {
        UINT lw = t.width >> l ? t.width >> l : 1, lh = t.height >> l ? t.height >> l : 1;
        D3D12_TEXTURE_COPY_LOCATION src{}, dstLoc{};
        src.pResource = tmp; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = offsets[l];
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, lw, lh, 1, (UINT)pitches[l] };
        dstLoc.pResource = tex.res; dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstLoc.SubresourceIndex = (UINT)l;
        g.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b = Transition(tex.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    tex.srv = CpuSrv();
    g.dev->CreateShaderResourceView(tex.res, nullptr, tex.srv); g.texGen++;
    tex.lastUsed = g.frameNumber;
    g.textures[key] = tex;
    return tex.srv;
}

// ---- render targets (one per EDRAM surface) and resolved images ----
State::ColorTarget* GetColorTarget(uint32_t base, uint32_t pitch, UINT w, UINT h, DXGI_FORMAT fmt)
{
    uint64_t key = (uint64_t)base | (uint64_t)pitch << 16 | (uint64_t)fmt << 32;
    auto& t = g.colorTargets[key];
    if (t.res && t.w >= w && t.h >= h) return &t;
    if (t.res) { w = w > t.w ? w : t.w; h = h > t.h ? h : t.h; g.frames[g.frame].tempUploads.push_back(t.res); t.res = nullptr; }   // grow (contents lost)
    else { t.rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart(); t.rtv.ptr += (SIZE_T)g.rtvUsed++ * g.rtvInc; }
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{}; cv.Format = fmt;
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&t.res))))
    { t.res = nullptr; return nullptr; }
    g.dev->CreateRenderTargetView(t.res, nullptr, t.rtv);
    float zero[4] = { 0, 0, 0, 0 };
    g.list->ClearRenderTargetView(t.rtv, zero, 0, nullptr);
    t.w = w; t.h = h; t.fmt = fmt;
    Log("   renderer: colour target EDRAM %u pitch %u format %d -> %ux%u (%zu targets)\n", base, pitch, (int)fmt, w, h, g.colorTargets.size());
    return &t;
}
State::DepthTarget* GetDepthTarget(uint32_t base, UINT w, UINT h, float clear)
{
    uint64_t key = (uint64_t)base | (uint64_t)w << 16 | (uint64_t)h << 32;
    auto& t = g.depthTargets[key];
    if (t.res) return &t;
    t.dsv = g.dsvHeap->GetCPUDescriptorHandleForHeapStart(); t.dsv.ptr += (SIZE_T)g.dsvUsed++ * g.dsvInc;
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32G8X24_TYPELESS; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv{}; cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; cv.DepthStencil.Depth = clear;
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&t.res))))
    { t.res = nullptr; return nullptr; }
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{}; dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.dev->CreateDepthStencilView(t.res, &dv, t.dsv);
    g.list->ClearDepthStencilView(t.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, clear, 0, 0, nullptr);
    t.w = w; t.h = h;
    return &t;
}
// PA_SC_WINDOW_OFFSET (signed 15-bit x / y). Tiled rendering shifts each tile to the EDRAM origin with it.
void WindowOffset(const uint32_t* regs, int& wx, int& wy)
{
    uint32_t v = regs[0x2080];
    wx = (int)(v << 17) >> 17; wy = (int)((v >> 16) << 17) >> 17;
}
// Scissor in EDRAM coordinates: PA_SC_WINDOW_SCISSOR_TL/BR, plus the window offset unless TL bit 31 disables it.
void Scissor(const uint32_t* regs, int& x0, int& y0, int& x1, int& y1)
{
    uint32_t tl = regs[0x2081], br = regs[0x2082];
    x0 = tl & 0x7FFF; y0 = (tl >> 16) & 0x7FFF; x1 = br & 0x7FFF; y1 = (br >> 16) & 0x7FFF;
    if (!(tl >> 31)) { int wx, wy; WindowOffset(regs, wx, wy); x0 += wx; x1 += wx; y0 += wy; y1 += wy; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
}
// Size of the surface the game is drawing to: its pitch (or the scissor if wider), height from the scissor.
void TargetSize(const uint32_t* regs, UINT& w, UINT& h)
{
    uint32_t pitch = regs[0x2000] & 0x3FFF;
    int sx0, sy0, sx1, sy1; Scissor(regs, sx0, sy0, sx1, sy1);
    UINT bx = (UINT)sx1, by = (UINT)sy1;
    w = pitch > bx ? pitch : bx; h = by;
    if (!w) w = kWidth;
    if (!h) h = kHeight;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
}

void Skip(int reason) { g.skipped++; if (reason >= 0 && reason < 8) g.skipReasons[reason]++; }

// Xenos 24-bit float depth (20e4: 4-bit exponent, bias 15, 20-bit mantissa, no sign) -> float
float Float20e4ToFloat(uint32_t v)
{
    uint32_t e = (v >> 20) & 0xF, m = v & 0xFFFFF;
    if (!e) return (float)m / (float)(1u << 20) * ldexpf(1.0f, -14);
    return (1.0f + (float)m / (float)(1u << 20)) * ldexpf(1.0f, (int)e - 15);
}

// A resolve (RB_MODECONTROL copy mode): copy the source surface into an image for the guest destination
// address (RB_COPY_DEST_BASE), which later texture fetches of that address use; then apply the requested
// colour / depth clears to the source surface.
// F9 in the game window: pixel-log the screen pixel under the mouse for the next 6 frames (set from the window thread)
static std::atomic<int> g_pixRequestX{-1}, g_pixRequestY{-1};
// effects census frames: the F9 frame, plus automatically every 200 frames from 2400 to 4400 (the intro's car fire and
// explosion fall in there) - two runs lost their F9 presses, so this one needs no key
static bool EffCensusFrame() { return (g_pixFrame && g.frameNumber == g_pixFrame) || (g.frameNumber >= 2400 && g.frameNumber <= 4400 && g.frameNumber % 200 == 0); }
static bool PixLogFrame() { return g_pixFrame && g.frameNumber >= g_pixFrame && g.frameNumber < g_pixFrame + g_pixFrames; }

void Resolve(const uint32_t* regs)
{
    ProfScope profResolve{1};
    uint32_t copyCtl = regs[0x2318];
    if (PixLogFrame() && g.pix.size() < 8192)
        g.pix.push_back(State::PixEntry{ g.draws, 0, 0, regs[0x2001] & 0x1FFF, regs[0x2000], copyCtl, regs[0x2002], 0, 0, -1, -1, true, regs[0x2319], kColorFormat });
    if (g_dumpFrame && g.frameNumber == g_dumpFrame)
        Log("  [dump] resolve: copy control %08X colour base %X depth base %X surface %08X dest base %08X clear colour %08X depth %08X\n",
            copyCtl, regs[0x2001] & 0x1FFF, regs[0x2002] & 0x1FFF, regs[0x2000], regs[0x2319], regs[0x231E], regs[0x231D]);
    {   // diagnostics: the first distinct resolve settings
        static uint64_t seen[16]; static int nSeen = 0;
        uint64_t sig = (uint64_t)copyCtl << 32 ^ regs[0x231D] ^ ((uint64_t)regs[0x2002] << 7) ^ ((uint64_t)regs[0x231B] << 17);
        bool known = false; for (int i = 0; i < nSeen; i++) known |= seen[i] == sig;
        if (!known && nSeen < 16)
        {
            seen[nSeen++] = sig;
            Log(">> renderer resolve: RB_COPY_CONTROL %08X (clear colour %u depth %u, command %u, source %u) RB_DEPTH_CLEAR %08X RB_COLOR_CLEAR %08X "
                "RB_DEPTH_INFO %08X RB_COLOR_INFO %08X RB_COPY_DEST_INFO %08X RB_COPY_DEST_BASE %08X RB_COPY_DEST_PITCH %08X RB_SURFACE_INFO %08X\n",
                copyCtl, (copyCtl >> 8) & 1, (copyCtl >> 9) & 1, (copyCtl >> 20) & 3, copyCtl & 7, regs[0x231D], regs[0x231E],
                regs[0x2002], regs[0x2001], regs[0x231B], regs[0x2319], regs[0x231A], regs[0x2000]);
        }
    }
    UINT tw, th; TargetSize(regs, tw, th);
    uint32_t pitch = regs[0x2000] & 0x3FFF;
    uint32_t src = copyCtl & 7, command = (copyCtl >> 20) & 3;
    State::ColorTarget* ct = nullptr;
    if (src < 4)
    {
        static const uint32_t kInfo[4] = { 0x2001, 0x2003, 0x2004, 0x2005 };
        ct = GetColorTarget(regs[kInfo[src]] & 0x1FFF, pitch, tw, th, HostColorFormat((regs[kInfo[src]] >> 16) & 0xF));
    }
    // copy (commands 0 raw / 1 convert); 2 = constant, 3 = null (clear only)
    uint32_t destRaw = regs[0x2319] & 0x1FFFFFFFu, dw = regs[0x231A] & 0x3FFF, dh = (regs[0x231A] >> 16) & 0x3FFF;
    // the rectangle: the resolve draw's three vertices (vertex fetch constant 0, 3 x float2) + window offset,
    // clamped to the scissor, aligned to 8 pixels (as Xenia)
    int rx0 = 0, ry0 = 0, rx1 = (int)tw, ry1 = (int)th;
    {
        uint32_t f0 = regs[0x4800], f1 = regs[0x4801];
        if ((f0 & 3) == 3 && ((f1 >> 2) & 0xFFFFFF) == 6)
        {
            const uint8_t* p = GPtr(PhysAddr(f0 & 0x1FFFFFFCu));
            float v[6];
            for (int i = 0; i < 6; i++)
            {
                uint32_t u; memcpy(&u, p + 4 * i, 4);
                uint32_t e = f1 & 3;
                if (e == 1) u = ((u & 0x00FF00FFu) << 8) | ((u >> 8) & 0x00FF00FFu);
                else if (e == 2) u = _byteswap_ulong(u);
                else if (e == 3) u = (u << 16) | (u >> 16);
                memcpy(&v[i], &u, 4);
            }
            float minx = fminf(fminf(v[0], v[2]), v[4]), maxx = fmaxf(fmaxf(v[0], v[2]), v[4]);
            float miny = fminf(fminf(v[1], v[3]), v[5]), maxy = fmaxf(fmaxf(v[1], v[3]), v[5]);
            rx0 = (int)floorf(minx + 0.5f); rx1 = (int)floorf(maxx + 0.5f);
            ry0 = (int)floorf(miny + 0.5f); ry1 = (int)floorf(maxy + 0.5f);
            if ((regs[0x2205] >> 16) & 1) { int wx, wy; WindowOffset(regs, wx, wy); rx0 += wx; rx1 += wx; ry0 += wy; ry1 += wy; }
        }
        int sx0, sy0, sx1, sy1; Scissor(regs, sx0, sy0, sx1, sy1);
        rx0 = rx0 < sx0 ? sx0 : rx0; ry0 = ry0 < sy0 ? sy0 : ry0; rx1 = rx1 > sx1 ? sx1 : rx1; ry1 = ry1 > sy1 ? sy1 : ry1;
        rx0 &= ~7; ry0 &= ~7; rx1 = (rx1 + 7) & ~7; ry1 = (ry1 + 7) & ~7;
    }
    if (ct)
    {
        if (rx1 > (int)ct->w) rx1 = (int)ct->w;
        if (ry1 > (int)ct->h) ry1 = (int)ct->h;
    }
    // Direct3D advances RB_COPY_DEST_BASE to the 32x32 macro tile of the destination point, so a tile's copy can
    // point inside a texture another copy created: find that texture and turn the offset back into x / y.
    static const uint8_t kBpp[64] = { 4,1,2,2,2,2,4,4,1,1,2,4,4,4,2,2, 4,4,4,4,4,4,4,4,2,4,8,2,4,8,4,4, 8,4,8,4,4,8,16,4,4,4,4,4,4,4,4,4,
                                      4,4,4,4,4,4,4,4,4,16,4,4,4,4,4,4 };
    uint32_t bpp = kBpp[(regs[0x231B] >> 7) & 0x3F];
    uint32_t dest = destRaw & ~0xFFFu;
    int dx = 0, dy = 0;
    if (g.resolved.find(dest) == g.resolved.end())
        for (auto& kv : g.resolved)
        {
            uint32_t pitchA = (kv.second.w + 31) & ~31u, heightA = (kv.second.h + 31) & ~31u;
            uint32_t size = pitchA * heightA * kv.second.bpp;
            if (destRaw > kv.first && destRaw < kv.first + size)
            {
                // Only a later tile of the SAME image: same pitch and same kind (depth / colour). Without this check
                // (until 2026-12-01) the scene's depth copy, whose destination lies inside the 960x960 shadow map's
                // memory, was redirected INTO the shadow map image every frame - shaders then compared against camera
                // depth and found everything lit (no character shadows).
                bool sameImage = pitchA == ((dw + 31) & ~31u) && kv.second.depth == (src == 4);
                static int s_remapLogs = 0;
                if (s_remapLogs < 20 && g.frameNumber > 600)
                {
                    s_remapLogs++;
                    Log(">> resolve to %08X lies inside image %08X (%ux%u %s): dest pitch %u, source %u -> %s\n", destRaw, kv.first, kv.second.w, kv.second.h,
                        kv.second.depth ? "depth" : "colour", dw, src, sameImage ? "treated as a tile of it" : "NOT the same image - kept separate");
                }
                if (!sameImage) continue;
                uint32_t tileBytes = 32 * 32 * kv.second.bpp, idx = (destRaw - kv.first) / tileBytes, perRow = pitchA / 32;
                dx = (int)(idx % perRow) * 32; dy = (int)(idx / perRow) * 32;
                dest = kv.first;
                break;
            }
        }
    if (ct && command < 2 && dest && dw && dh && rx1 > rx0 && ry1 > ry0)
    {
        auto& r = g.resolved[dest];
        r.bpp = bpp; r.lastWrite = g.frameNumber; r.writes++; ResStatAdd(dest, 'W');
        if (!r.res || r.w < dw || r.h < dh || r.depth || r.fmt != ct->fmt)
        {
            if (r.res) g.frames[g.frame].tempUploads.push_back(r.res);    // freed once the GPU is done with this frame
            D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = dw; rd.Height = dh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = ct->fmt; rd.SampleDesc.Count = 1;
            r.res = nullptr;
            if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                      nullptr, IID_PPV_ARGS(&r.res))))
            { g.resolved.erase(dest); return; }
            if (!r.srv.ptr) r.srv = CpuSrv();
            g.dev->CreateShaderResourceView(r.res, nullptr, r.srv); g.texGen++;
            r.w = dw; r.h = dh; r.depth = false; r.fmt = ct->fmt;
        }
        D3D12_RESOURCE_BARRIER b[2] = {
            Transition(ct->res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(r.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST) };
        g.list->ResourceBarrier(2, b);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = ct->res; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = r.res; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        // source rectangle in the EDRAM surface -> destination point (macro-tile position + rectangle origin)
        int tx = dx + rx0, ty = dy + ry0;
        UINT cw = (UINT)(rx1 - rx0), ch = (UINT)(ry1 - ry0);
        if (tx + (int)cw > (int)r.w) cw = tx < (int)r.w ? r.w - tx : 0;
        if (ty + (int)ch > (int)r.h) ch = ty < (int)r.h ? r.h - ty : 0;
        if (cw && ch)
        {
            D3D12_BOX box{ (UINT)rx0, (UINT)ry0, 0, (UINT)rx0 + cw, (UINT)ry0 + ch, 1 };
            g.list->CopyTextureRegion(&to, (UINT)tx, (UINT)ty, 0, &from, &box);
        }
        D3D12_RESOURCE_BARRIER b2[2] = {
            Transition(ct->res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(r.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) };
        g.list->ResourceBarrier(2, b2);
        g.resolvesDone++;
    }
    // depth resolve (source 4): e.g. the shadow map, later sampled as k_24_8_FLOAT. Depth planes can only be copied
    // whole, so copy into a full-size R32 scratch first, then the rectangle into the destination image (R32_FLOAT).
    if (src == 4)
    {   // shadow diagnostic run 3: EVERY depth resolve after frame 600 (first 40), taken or not, with what it would copy
        static int s_all = 0;
        if (g.frameNumber > 600 && s_all < 40)
        {
            s_all++;
            State::ColorTarget* sr = (command < 2 && dest && dw && dh) ? GetColorTarget(regs[0x2001] & 0x1FFF, pitch, tw, th, HostColorFormat((regs[0x2001] >> 16) & 0xF)) : nullptr;
            State::DepthTarget* d2 = sr ? GetDepthTarget(regs[0x2002] & 0x1FFF, sr->w, sr->h, 0.0f) : nullptr;
            Log(">> depth resolve (frame %u): surface %08X colour info %08X depth info %08X -> dest %08X %ux%u, command %u, rect %d,%d-%d,%d, size ref %ux%u, depth target %p (%ux%u, %u z-draws / %u z-writes since its copy) %s\n",
                g.frameNumber, regs[0x2000], regs[0x2001], regs[0x2002], dest, dw, dh, command, rx0, ry0, rx1, ry1, sr ? sr->w : 0, sr ? sr->h : 0,
                (void*)d2, d2 ? d2->w : 0, d2 ? d2->h : 0, d2 ? d2->zDraws : 0, d2 ? d2->zWriteDraws : 0,
                (command < 2 && dest && dw && dh && rx1 > rx0 && ry1 > ry0 && d2) ? "copied" : "SKIPPED");
        }
    }
    if (src == 4 && command < 2 && dest && dw && dh && rx1 > rx0 && ry1 > ry0)
    {
        State::ColorTarget* sizeRef = GetColorTarget(regs[0x2001] & 0x1FFF, pitch, tw, th, HostColorFormat((regs[0x2001] >> 16) & 0xF));   // the size draws used
        State::DepthTarget* dt = sizeRef ? GetDepthTarget(regs[0x2002] & 0x1FFF, sizeRef->w, sizeRef->h, 0.0f) : nullptr;
        if (dt)
        {
            if (rx1 > (int)dt->w) rx1 = (int)dt->w;
            if (ry1 > (int)dt->h) ry1 = (int)dt->h;
            if (!dt->scratch)
            {
                D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = dt->w; rd.Height = dt->h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_R32_TYPELESS; rd.SampleDesc.Count = 1;
                if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dt->scratch))))
                    dt->scratch = nullptr;
            }
            auto& r = g.resolved[dest];
            r.lastWrite = g.frameNumber; ResStatAdd(dest, 'D');   // depth copy
            {
                static int s_dl = 0;
                if (g.frameNumber > 600 && s_dl < 16)
                {
                    s_dl++;
                    Log(">> depth copy -> %08X (frame %u): depth target %p %ux%u base %u, since its last copy: %u depth-tested draws, %u depth-writing draws; rect %d,%d-%d,%d\n",
                        dest, g.frameNumber, (void*)dt, dt->w, dt->h, regs[0x2002] & 0x1FFF, dt->zDraws, dt->zWriteDraws, rx0, ry0, rx1, ry1);
                }
                dt->zDraws = dt->zWriteDraws = 0;
            }
            r.bpp = 4;
            if (dt->scratch && (!r.res || r.w < dw || r.h < dh || !r.depth))
            {
                if (r.res) g.frames[g.frame].tempUploads.push_back(r.res);
                D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = dw; rd.Height = dh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_R32_FLOAT; rd.SampleDesc.Count = 1;
                r.res = nullptr;
                if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                          nullptr, IID_PPV_ARGS(&r.res))))
                { g.resolved.erase(dest); return; }
                if (!r.srv.ptr) r.srv = CpuSrv();
                g.dev->CreateShaderResourceView(r.res, nullptr, r.srv); g.texGen++;
                r.w = dw; r.h = dh; r.depth = true;
            }
            if (dt->scratch && r.res)
            {
                D3D12_RESOURCE_BARRIER b[1] = { Transition(dt->res, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE) };
                g.list->ResourceBarrier(1, b);
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = dt->res; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; from.SubresourceIndex = 0;   // depth plane
                to.pResource = dt->scratch; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                D3D12_RESOURCE_BARRIER b2[3] = {
                    Transition(dt->res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                    Transition(dt->scratch, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    Transition(r.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST) };
                g.list->ResourceBarrier(3, b2);
                int tx = dx + rx0, ty = dy + ry0;
                UINT cw = (UINT)(rx1 - rx0), ch = (UINT)(ry1 - ry0);
                if (tx + (int)cw > (int)r.w) cw = tx < (int)r.w ? r.w - tx : 0;
                if (ty + (int)ch > (int)r.h) ch = ty < (int)r.h ? r.h - ty : 0;
                if (cw && ch)
                {
                    D3D12_TEXTURE_COPY_LOCATION s2{}, d2{};
                    s2.pResource = dt->scratch; s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    d2.pResource = r.res; d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box{ (UINT)rx0, (UINT)ry0, 0, (UINT)rx0 + cw, (UINT)ry0 + ch, 1 };
                    g.list->CopyTextureRegion(&d2, (UINT)tx, (UINT)ty, 0, &s2, &box);
                    static int s_rb = 0;
                    if (s_rb < 6 && !g.depthRb.pending && g.frameNumber > 600 && dest == 0x112FA000)
                    {   // shadow diagnostic: read back this depth copy (values the game will compare against)
                        s_rb++;
                        D3D12_RESOURCE_DESC sd = dt->scratch->GetDesc();
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0;
                        g.dev->GetCopyableFootprints(&sd, 0, 1, 0, &fp, nullptr, nullptr, &total);
                        if (!g.depthRb.res || g.depthRb.size < total)
                        {
                            if (g.depthRb.res) g.frames[g.frame].tempUploads.push_back(g.depthRb.res);
                            D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
                            D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
                            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                            g.depthRb.res = nullptr;
                            g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.depthRb.res));
                            g.depthRb.size = total;
                        }
                        if (g.depthRb.res)
                        {
                            D3D12_TEXTURE_COPY_LOCATION rs{}, rd2{};
                            rs.pResource = dt->scratch; rs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            rd2.pResource = g.depthRb.res; rd2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; rd2.PlacedFootprint = fp;
                            rd2.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
                            g.list->CopyTextureRegion(&rd2, 0, 0, 0, &rs, nullptr);
                            g.depthRb.pending = true; g.depthRb.slot = g.frame; g.depthRb.frame = g.frameNumber; g.depthRb.dest = dest;
                            g.depthRb.w = (UINT)(rx1 - rx0); g.depthRb.h = (UINT)(ry1 - ry0); g.depthRb.x0 = rx0; g.depthRb.y0 = ry0;
                            g.depthRb.pitch = fp.Footprint.RowPitch; g.depthRb.depthCtl = regs[0x2200];
                        }
                    }
                }
                D3D12_RESOURCE_BARRIER b3[2] = {
                    Transition(dt->scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                    Transition(r.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) };
                g.list->ResourceBarrier(2, b3);
                g.resolvesDone++; g.depthResolves++;
            }
        }
    }
    // clears
    if (ct && (copyCtl & (1u << 8)))
    {
        uint32_t c = regs[0x231E];                                         // ARGB, 8 bits each
        float col[4] = { ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, (c >> 24) / 255.0f };
        g.list->ClearRenderTargetView(ct->rtv, col, 0, nullptr);
    }
    if (copyCtl & (1u << 9))
    {
        uint32_t raw = regs[0x231D] >> 8;                                  // depth in the upper 24 bits
        bool floatDepth = (regs[0x2002] >> 16) & 1;                      // RB_DEPTH_INFO depth_format
        float d = floatDepth ? Float20e4ToFloat(raw) : (float)raw / (float)0xFFFFFF;
        if (d < 0.0f) d = 0.0f; if (d > 1.0f) d = 1.0f;
        if (State::DepthTarget* dt = GetDepthTarget(regs[0x2002] & 0x1FFF, ct ? ct->w : tw, ct ? ct->h : th, d))
            g.list->ClearDepthStencilView(dt->dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, d, (UINT8)(regs[0x231D] & 0xFF), 0, nullptr);
        g.depthClears++; g.lastDepthClear = d;
    }
}

// --pixel-log: copy the screen pixel (g_pixX, g_pixY), as it lands in this target (window offset applied), to the readback buffer
void PixelLogCopyOne(const uint32_t* regs, State::ColorTarget* ct, State::DepthTarget* dt, uint64_t vs, uint64_t ps, bool resolve, int pixIndex, int sx, int sy)
{
    if (!ct || !ct->res || g.pix.size() >= 8192) return;
    if (!g.pixReadback)
    {
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 2 * 8192 * 512; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.pixReadback))))
        { g.pixReadback = nullptr; return; }
    }
    int wx = 0, wy = 0;
    if ((regs[0x2205] >> 16) & 1) WindowOffset(regs, wx, wy);
    {   // reduced-size targets (effects buffers, 2026-11-30): map the screen pixel by the surface pitch
        uint32_t pitch = regs[0x2000] & 0x3FFF;
        if (pitch && pitch < 1280 && !resolve) { sx = sx * (int)pitch / 1280; sy = sy * (int)pitch / 1280; }
    }
    int tx = sx + wx, ty = sy + wy;
    State::PixEntry e{ g.draws, vs, ps, regs[0x2001] & 0x1FFF, regs[0x2000], regs[0x2201], regs[0x2200], regs[0x2104] & 0xF, regs[0x210D], tx, ty, resolve, regs[0x2319], ct->fmt };
    e.pix = pixIndex;
    if (tx < 0 || ty < 0 || tx >= (int)ct->w || ty >= (int)ct->h) { e.tx = -1; g.pix.push_back(e); return; }
    D3D12_RESOURCE_BARRIER b = Transition(ct->res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = ct->res; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = g.pixReadback; to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Offset = (UINT64)g.pix.size() * 512;
    to.PlacedFootprint.Footprint = { ct->fmt, 1, 1, 1, 256 };
    D3D12_BOX box{ (UINT)tx, (UINT)ty, 0, (UINT)tx + 1, (UINT)ty + 1, 1 };
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    b = Transition(ct->res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    // the depth there too: a depth plane can only be copied whole, so via a full-size R32 scratch
    if (dt && dt->res && tx < (int)dt->w && ty < (int)dt->h)
    {
        if (!dt->pixScratch)
        {
            D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = dt->w; rd.Height = dt->h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R32_TYPELESS; rd.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dt->pixScratch))))
                dt->pixScratch = nullptr;
        }
        if (dt->pixScratch)
        {
            D3D12_RESOURCE_BARRIER d1 = Transition(dt->res, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            g.list->ResourceBarrier(1, &d1);
            D3D12_TEXTURE_COPY_LOCATION df{}, dto{};
            df.pResource = dt->res; df.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; df.SubresourceIndex = 0;
            dto.pResource = dt->pixScratch; dto.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            g.list->CopyTextureRegion(&dto, 0, 0, 0, &df, nullptr);
            D3D12_RESOURCE_BARRIER d2[2] = { Transition(dt->res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                                             Transition(dt->pixScratch, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE) };
            g.list->ResourceBarrier(2, d2);
            D3D12_TEXTURE_COPY_LOCATION sf{}, st{};
            sf.pResource = dt->pixScratch; sf.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            st.pResource = g.pixReadback; st.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            st.PlacedFootprint.Offset = (UINT64)(8192 + g.pix.size()) * 512;
            st.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_TYPELESS, 1, 1, 1, 256 };
            D3D12_BOX dbox{ (UINT)tx, (UINT)ty, 0, (UINT)tx + 1, (UINT)ty + 1, 1 };
            g.list->CopyTextureRegion(&st, 0, 0, 0, &sf, &dbox);
            D3D12_RESOURCE_BARRIER d3 = Transition(dt->pixScratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            g.list->ResourceBarrier(1, &d3);
            e.hasDepth = true;
        }
    }
    g.pix.push_back(e);
}
void PixelLogCopy(const uint32_t* regs, State::ColorTarget* ct, State::DepthTarget* dt, uint64_t vs, uint64_t ps, bool resolve)
{
    PixelLogCopyOne(regs, ct, dt, vs, ps, resolve, 0, g_pixX, g_pixY);
    if (g_pixX2 >= 0) PixelLogCopyOne(regs, ct, dt, vs, ps, resolve, 1, g_pixX2, g_pixY2);
}
float HalfToFloat(uint16_t h)
{
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
    float v = exp == 0 ? ldexpf((float)man, -24) : exp == 31 ? (man ? NAN : INFINITY) : ldexpf((float)(man | 0x400), (int)exp - 25);
    return sign ? -v : v;
}

// --trace-shader buffers (1 MB: 64 draws x 512 results x 32 bytes); cleared before the traced frame's first use
static constexpr uint32_t kTraceBytes = 16u << 20;   // 16 KB per traced draw -> up to 1024 draws in the trace frame
bool TraceReady()
{
    if (!g.traceBuf)
    {
        D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kTraceBytes; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RESOURCE_DESC ud = bd; ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.traceBuf)))) { g.traceBuf = nullptr; return false; }
        g.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g.traceZero));
        g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.traceReadback));
        if (!g.traceZero || !g.traceReadback) return false;
        void* p = nullptr; g.traceZero->Map(0, nullptr, &p); memset(p, 0, kTraceBytes); g.traceZero->Unmap(0, nullptr);
        g.list->CopyBufferRegion(g.traceBuf, 0, g.traceZero, 0, kTraceBytes);
        D3D12_RESOURCE_BARRIER b = Transition(g.traceBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->ResourceBarrier(1, &b);
    }
    return true;
}

} // namespace
// outside the anonymous namespace so gpu.cpp can link to it
void RendererProfileTake(uint64_t out[8]) { for (int i = 0; i < 8; i++) out[i] = g_prof[i].exchange(0); }

void RequestPixelLog(int x, int y) { g_pixRequestY = y; g_pixRequestX = x; g_resStatFrames = 40; }   // F9 (video.cpp)

bool g_noDepthBias = false;   // --no-depth-bias (diagnostics)
bool g_noCull = false;   // --no-cull: draw both faces (diagnostics)
bool RendererEnabled() { return !g.disabled && !g.failed; }
void RendererSetDisabled() { g.disabled = true; }

void RendererDraw(const uint32_t* regs, const XeDraw& draw, XeShaderCode vsCode, XeShaderCode psCode)
{
    ProfScope profDraw{0};
    if (g.disabled || g.failed) return;
    if (!g.ready && !Init()) return;
    g.draws++;
    auto& fr = g.frames[g.frame];

    // EDRAM mode (RB_MODECONTROL): 4 = colour + depth, 5 = depth only, 6 = copy (resolve). Resolves are not done yet.
    uint32_t mode = regs[0x2208] & 7;
    if (g_dumpFrame && g.frameNumber == g_dumpFrame && mode != 6)
    {
        int dwx = 0, dwy = 0, sx0, sy0, sx1, sy1; WindowOffset(regs, dwx, dwy); Scissor(regs, sx0, sy0, sx1, sy1);
        Log("  [dump] draw %llu: mode %u prim %u n %u vs %016llX ps %016llX colour %X depth %X surf %08X blend %08X depthctl %08X mask %X cull %X colorctl %08X window %d,%d scissor %d,%d-%d,%d vport x %g+%g\n",
            (unsigned long long)g.draws, mode, draw.primType, draw.indexCount, (unsigned long long)vsCode.hash, (unsigned long long)psCode.hash,
            regs[0x2001] & 0x1FFF, regs[0x2002] & 0x1FFF, regs[0x2000], regs[0x2201], regs[0x2200], regs[0x2104] & 0xF, regs[0x2205], regs[0x2202],
            dwx, dwy, sx0, sy0, sx1, sy1, RegF(regs, 0x2110), RegF(regs, 0x210F));
        if (draw.primType == 8)
        {
            // rectangle draws (clears, copies): the viewport z mapping and the first vertices, to see what depth they write
            uint32_t f0 = regs[0x4800], f1 = regs[0x4801];
            float v[12] = {};
            if ((f0 & 3) == 3)
            {
                const uint8_t* vp = GPtr(PhysAddr(f0 & 0x1FFFFFFCu));
                for (int k = 0; k < 12; k++) { uint32_t u; memcpy(&u, vp + 4 * k, 4); uint32_t e = f1 & 3;
                    if (e == 1) u = ((u & 0x00FF00FFu) << 8) | ((u >> 8) & 0x00FF00FFu); else if (e == 2) u = _byteswap_ulong(u); else if (e == 3) u = (u << 16) | (u >> 16);
                    memcpy(&v[k], &u, 4); }
            }
            Log("  [dump]   rect: VTE %08X zscale %g zoffset %g clip %08X depth info %08X; vertex data %g %g %g %g | %g %g %g %g | %g %g %g %g\n",
                regs[0x2206], RegF(regs, 0x2113), RegF(regs, 0x2114), regs[0x2204], regs[0x2002],
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
        }
    }
    if (mode == 6) { Resolve(regs); Skip(0); return; }
    if (mode == 0) { Skip(0); return; }
    for (uint64_t h : g_skipShaders) if (h == vsCode.hash || h == psCode.hash) { Skip(1); return; }
    Shader* vs = GetShader(vsCode, false);
    Shader* ps = GetShader(psCode, true);
    if (!vs || !ps) { Skip(1); return; }

    // primitive type -> topology (+ index conversion for fans / quads)
    uint32_t prim = draw.primType;
    g_primCounts[prim & 31]++;
    static std::set<std::pair<uint64_t, uint64_t>> s_pointPairs;   // run 1 only logged the first 24 (all one pair): log each new pair
    if (prim == 1 && s_pointPairs.insert({ vsCode.hash, psCode.hash }).second && g_pointDrawLogs < 24)
    {
        g_pointDrawLogs++;
        Log(">> point list draw (frame %u): vs %016llX ps %016llX, %u points, point size reg %08X minmax %08X cntl %08X, blend %08X depthctl %08X colour mask %X, reg 2180 %08X\n",
            g.frameNumber, (unsigned long long)vsCode.hash, (unsigned long long)psCode.hash, draw.indexCount, regs[0x2280], regs[0x2281], regs[0x2282],
            regs[0x2201], regs[0x2200], regs[0x2104] & 0xF, regs[0x2180]);
    }
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topoType; D3D_PRIMITIVE_TOPOLOGY topo;
    bool rect = false, fan = false, quads = false;
    switch (prim)
    {
    case 1: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; topo = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; break;
    case 2: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; topo = D3D_PRIMITIVE_TOPOLOGY_LINELIST; break;
    case 3: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
    case 4: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
    case 5: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; fan = true; break;
    case 6: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
    case 8: if (!g.rectGs) { Skip(2); return; }
            topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; rect = true; break;
    case 13: topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; quads = true; break;
    default: Skip(2); return;
    }
    if (draw.sourceSelect == 1) { Skip(3); return; }               // immediate indices: not yet

    // ---- indices: read the game's (or 0, 1, 2, ...), convert fans / quads, upload as 32-bit ----
    uint32_t n = draw.indexCount;
    if (!n) return;
    auto tCopy0 = std::chrono::steady_clock::now();
    std::vector<uint32_t> src(n);
    if (draw.sourceSelect == 0)
    {
        const uint8_t* p = GPtr(PhysAddr(draw.indexAddress));
        for (uint32_t i = 0; i < n; i++)
        {
            uint32_t v;
            if (draw.index32) { memcpy(&v, p + i * 4, 4); if (draw.indexEndian == 2) v = _byteswap_ulong(v); else if (draw.indexEndian == 3) v = (v << 16) | (v >> 16); }
            else { uint16_t h; memcpy(&h, p + i * 2, 2); if (draw.indexEndian == 1 || draw.indexEndian == 2) h = _byteswap_ushort(h); v = h; }
            src[i] = v;
        }
    }
    else for (uint32_t i = 0; i < n; i++) src[i] = i;
    {   // effects vertex diagnostic (2026-11-30): raw vertex data of the effect draws that cover no pixels, and one
        // working effect for comparison - first 2 draws of each vertex shader
        static std::map<uint64_t, int> s_vd;
        const uint64_t want[] = { 0xCC84C997BC86BA01ull, 0x4B3528FF73AEF15Dull, 0x41F6E4441A5AFDA9ull, 0x2FFE0249BCF75CC3ull,
                                  0x3C982A2BCB29339Dull, 0xAC5F5CA5A741BE41ull, 0x73ECCC8FC767E9FEull };
        bool hit = false; for (uint64_t h : want) hit |= h == vsCode.hash;
        if (hit && s_vd[vsCode.hash]++ < 2)
        {
            const uint32_t* fc = &regs[0x4800 + 31 * 6 + 4];   // vertex fetch slot 95 (group 31, third pair)
            uint32_t base = fc[0] & 0x1FFFFFFCu, endian = fc[1] & 3, stride = 8;
            if (vsCode.hash == 0xCC84C997BC86BA01ull || vsCode.hash == 0x41F6E4441A5AFDA9ull || vsCode.hash == 0x2FFE0249BCF75CC3ull ||
                vsCode.hash == 0x3C982A2BCB29339Dull || vsCode.hash == 0x73ECCC8FC767E9FEull) stride = 6;
            else if (vsCode.hash == 0x4B3528FF73AEF15Dull) stride = 7;
            Log(">> effect vertices vs %016llX (frame %u draw %llu): prim %u count %u, fetch %08X %08X (base %08X endian %u), alpha test %u func %u ref %.3f, vte %08X\n",
                (unsigned long long)vsCode.hash, g.frameNumber, (unsigned long long)g.draws, draw.primType, n, fc[0], fc[1], base, endian,
                (regs[0x2202] >> 3) & 1, regs[0x2202] & 7, RegF(regs, 0x210E), regs[0x2206]);
            const int cs[] = { 4, 5, 6, 7, 10, 11, 12, 13, 14, 255 };
            std::string cl; char b[96];
            for (int c : cs) { snprintf(b, sizeof b, " c%d(%.3g %.3g %.3g %.3g)", c, RegF(regs, 0x4000 + c * 4), RegF(regs, 0x4001 + c * 4), RegF(regs, 0x4002 + c * 4), RegF(regs, 0x4003 + c * 4)); cl += b; }
            Log(">>   vs constants:%s\n", cl.c_str());
            std::string il; for (uint32_t i = 0; i < n && i < 12; i++) { snprintf(b, sizeof b, " %u", src[i]); il += b; }
            Log(">>   indices:%s\n", il.c_str());
            const uint8_t* vp = GPtr(PhysAddr(base));
            {
                uint32_t sizeDword = vsCode.hash == 0x4B3528FF73AEF15Dull ? 5 : 4;
                if (vsCode.hash != 0x3C982A2BCB29339Dull && vsCode.hash != 0xAC5F5CA5A741BE41ull && vsCode.hash != 0x73ECCC8FC767E9FEull)
                {
                    uint32_t a = base + (src[0] * stride + sizeDword) * 4, w; memcpy(&w, GPtr(PhysAddr(a)), 4);
                    if (endian == 2) w = _byteswap_ulong(w);
                    float f; memcpy(&f, &w, 4);
                    g_lateChecks.push_back({ vsCode.hash, a, endian, g.frameNumber, f });
                }
            }
            for (uint32_t k = 0; k < 6 && k < n; k++)
            {
                uint32_t vi = src[k];
                std::string line;
                for (uint32_t d = 0; d < stride; d++)
                {
                    uint32_t w; memcpy(&w, vp + (vi * stride + d) * 4, 4);
                    if (endian == 1) w = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu); else if (endian == 2) w = _byteswap_ulong(w); else if (endian == 3) w = (w << 16) | (w >> 16);
                    float f; memcpy(&f, &w, 4);
                    snprintf(b, sizeof b, " %08X(%.4g)", w, (double)f); line += b;
                }
                Log(">>   vertex %u:%s\n", vi, line.c_str());
            }
        }
    }
    std::vector<uint32_t> idx;
    if (fan) { for (uint32_t i = 2; i < n; i++) { idx.push_back(src[0]); idx.push_back(src[i - 1]); idx.push_back(src[i]); } }
    else if (quads) { for (uint32_t i = 0; i + 3 < n; i += 4) { uint32_t q[6] = { 0, 1, 2, 0, 2, 3 }; for (uint32_t k : q) idx.push_back(src[i + k]); } }
    else idx.swap(src);
    if (idx.empty()) return;
    UINT64 ibOff;
    if (!Alloc(idx.size() * 4, 16, ibOff)) { Skip(4); return; }
    memcpy(fr.cpu + ibOff, idx.data(), idx.size() * 4);

    // ---- vertex buffers: copy each one the vertex shader reads; point its fetch constant at the copy ----
    uint32_t fetch[192];
    memcpy(fetch, &regs[0x4800], sizeof(fetch));
    for (uint32_t slot : vs->info.vertexFetchSlots)
    {
        uint32_t d0 = fetch[slot * 2], d1 = fetch[slot * 2 + 1];
        uint32_t addr = d0 & 0x1FFFFFFCu, bytes = ((d1 >> 2) & 0xFFFFFF) * 4;
        if (!bytes || bytes > (32u << 20)) { fetch[slot * 2] = (d0 & 3); continue; }
        uint64_t key = (uint64_t)addr << 32 | bytes;
        UINT64 off;
        auto it = fr.vertexCopies.find(key);
        if (it != fr.vertexCopies.end()) off = it->second;
        else
        {
            // a range inside one already copied this frame (meshes sharing a big vertex pool) reuses that copy
            bool found = false;
            auto r = fr.vertexRanges.upper_bound(addr);
            if (r != fr.vertexRanges.begin())
            {
                --r;
                if ((uint64_t)addr + bytes <= (uint64_t)r->first + r->second.first) { off = r->second.second + (addr - r->first); found = true; }
            }
            if (!found)
            {
                if (!Alloc(bytes + 16, 16, off)) { Skip(4); return; }
                memcpy(fr.cpu + off, GPtr(PhysAddr(addr)), bytes);
                auto& e = fr.vertexRanges[addr];
                if (bytes > e.first) e = { bytes, off };
            }
            fr.vertexCopies[key] = off;
        }
        fetch[slot * 2] = (uint32_t)off | (d0 & 3);                 // offset inside this frame's upload buffer
    }

    g_prof[6] += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tCopy0).count();
    // ---- the surface being drawn to ----
    UINT tw, th; TargetSize(regs, tw, th);
    State::ColorTarget* ct = GetColorTarget(regs[0x2001] & 0x1FFF, regs[0x2000] & 0x3FFF, tw, th, HostColorFormat((regs[0x2001] >> 16) & 0xF));
    if (!ct) { Skip(6); return; }
    float startDepth = 1.0f;
    {
        uint64_t reversed = g.depthFuncDraws[4] + g.depthFuncDraws[6], normal = g.depthFuncDraws[1] + g.depthFuncDraws[3];
        if (g.depthClears) startDepth = g.lastDepthClear; else if (reversed > normal || (((regs[0x2200] >> 4) & 7) >= 4)) startDepth = 0.0f;
    }
    State::DepthTarget* dt = GetDepthTarget(regs[0x2002] & 0x1FFF, ct->w, ct->h, startDepth);
    if (!dt) { Skip(6); return; }
    g.lastTarget = ct;

    // ---- constants ----
    UINT64 cVs, cPs, cBool, cFetch, cSys;
    {   // Frame-rate fix (2026-12-01): the 4 KB vertex / pixel constant blocks were written to the (write-combined)
        // upload buffer on every draw (~16 MB a frame). Most draws don't change them: reuse this frame's last copy
        // when the block is identical (compared against a CPU-side copy, never by reading the upload buffer).
        ProfScope profConst{6};
        static uint32_t s_lastC[2][1024]; static UINT64 s_lastOff[2] = {}; static uint32_t s_lastFrame[2] = { ~0u, ~0u };
        UINT64* outs[2] = { &cVs, &cPs };
        for (int k = 0; k < 2; k++)
        {
            const uint32_t* src = &regs[k ? 0x4400 : 0x4000];
            if (s_lastFrame[k] == g.frameNumber && memcmp(src, s_lastC[k], 4096) == 0) { *outs[k] = s_lastOff[k]; continue; }
            if (!Alloc(4096, 256, *outs[k])) { Skip(4); return; }
            memcpy(fr.cpu + *outs[k], src, 4096);
            memcpy(s_lastC[k], src, 4096); s_lastOff[k] = *outs[k]; s_lastFrame[k] = g.frameNumber;
        }
    }
    if (!Alloc(256, 256, cBool) || !Alloc(768, 256, cFetch) || !Alloc(256, 256, cSys)) { Skip(4); return; }
    memcpy(fr.cpu + cBool, &regs[0x4900], 40 * 4);
    memcpy(fr.cpu + cFetch, fetch, sizeof(fetch));
    {
        // viewport: Xenos screen = ndc * scale + offset (when enabled in PA_CL_VTE_CNTL); map to our target's NDC
        uint32_t vte = regs[0x2206];
        float xs = (vte & 1) ? RegF(regs, 0x210F) : 1.0f, xo = (vte & 2) ? RegF(regs, 0x2110) : 0.0f;
        float ys = (vte & 4) ? RegF(regs, 0x2111) : 1.0f, yo = (vte & 8) ? RegF(regs, 0x2112) : 0.0f;
        float zs = (vte & 16) ? RegF(regs, 0x2113) : 1.0f, zo = (vte & 32) ? RegF(regs, 0x2114) : 0.0f;
        float hw = ct->w * 0.5f, hh = ct->h * 0.5f;
        if ((regs[0x2205] >> 16) & 1) { int wx, wy; WindowOffset(regs, wx, wy); xo += (float)wx; yo += (float)wy; }   // vtx_window_offset_enable
        // PA_SU_VTX_CNTL (0x2302) bit 0 pix_center: 0 = Direct3D 9 pixel centres at integer positions, so shift by half a
        // pixel to Direct3D 12's .5 centres (as Xenia's half_pixel_offset). Without it everything sat half a pixel off,
        // and post passes that read the two screen tiles back showed a seam where the tiles meet.
        if ((regs[0x2302] & 1) == 0) { xo += 0.5f; yo += 0.5f; }
        float sys[16] = { xs / hw, -ys / hh, zs, 1.0f,
                          xo / hw - 1.0f, 1.0f - yo / hh, zo, 0.0f };
        uint32_t colorCtl = regs[0x2202];
        uint32_t rtFormat = (regs[0x2001] >> 16) & 0xF;                // RB_COLOR_INFO colour format
        // bit 0: gamma target; bit 1: fixed-point target (8_8_8_8, 8_8_8_8_GAMMA, 2_10_10_10, its AS_10_10_10_10) -> clamp
        // to 0..1; bit 2: 2_10_10_10_FLOAT (7e3) target -> clamp to 0..31.875. Our targets are all RGBA16F, which would
        // otherwise keep values the Xbox could never store (e.g. over-bright eyebrows feeding the glow passes).
        uint32_t rtFlags = (rtFormat == 1 ? 1u : 0u) | ((rtFormat == 0 || rtFormat == 1 || rtFormat == 2 || rtFormat == 10) ? 2u : 0u)
                         | ((rtFormat == 3 || rtFormat == 12) ? 4u : 0u) | ((rtFormat == 4 || rtFormat == 5) ? 8u : 0u);   // bit 3: 16-bit fixed -32..32
        // xe_flags.z: PA_CL_VTE_CNTL vtx_w0_fmt (bit 10) -> 1, vtx_xy_fmt (bit 8) -> 2, vtx_z_fmt (bit 9) -> 4
        uint32_t vteFlags = ((vte >> 10) & 1) | (((vte >> 8) & 1) << 1) | (((vte >> 9) & 1) << 2);
        // x: alpha test (bits 0-3) and alpha-to-mask (bit 4 enable, bits 8-15 the four 2-bit dither offsets)
        uint32_t a2m = ((colorCtl >> 4) & 1) ? (16u | ((colorCtl >> 24) << 8)) : 0u;
        uint32_t flags[4] = { (colorCtl & 7) | (((colorCtl >> 3) & 1) << 3) | a2m, rtFlags, vteFlags, (regs[0x2002] >> 16) & 1 };   // w: float24 depth
        memcpy(&sys[8], flags, 16);
        sys[12] = RegF(regs, 0x210E);                                // RB_ALPHA_REF
        memcpy(fr.cpu + cSys, sys, sizeof(sys));
    }

    // ---- descriptors: per draw t0 vertex data + t40/t41 constants for relative reads; textures t1..t32 in a
    // separate table shared by every draw of the frame with the same textures (the city repeats a few hundred sets
    // over ~5600 draws, so this needs a fraction of the old 42 descriptors per draw) ----
    if (fr.descUsed + kDrawTableSize + kTexTableSize > kDescriptorsPerFrame) { Skip(5); return; }
    UINT base = g.frame * kDescriptorsPerFrame + fr.descUsed;
    fr.descUsed += kDrawTableSize;
    D3D12_CPU_DESCRIPTOR_HANDLE tbl = g.srvHeap->GetCPUDescriptorHandleForHeapStart(); tbl.ptr += (SIZE_T)base * g.srvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE tblGpu = g.srvHeap->GetGPUDescriptorHandleForHeapStart(); tblGpu.ptr += (UINT64)base * g.srvInc;
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = tbl; h.ptr += (SIZE_T)i * g.srvInc; return h; };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{}; v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.Buffer.FirstElement = 0; v.Buffer.NumElements = (UINT)(kUploadSize / 4); v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        g.dev->CreateShaderResourceView(fr.upload, &v, at(0));
        v.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE; v.Buffer.NumElements = 256;
        v.Buffer.FirstElement = cVs / 16; g.dev->CreateShaderResourceView(fr.upload, &v, at(1));   // t40
        v.Buffer.FirstElement = cPs / 16; g.dev->CreateShaderResourceView(fr.upload, &v, at(2));   // t41
    }
    uint32_t texSign[8] = {};
    uint64_t samplerKeys[32] = {};
    std::string texSummary;   // effects diagnostic: textures of draws into reduced-size targets
    D3D12_CPU_DESCRIPTOR_HANDLE texSrv[32];
    for (UINT slot = 0; slot < 32; slot++)
    {
        uint32_t used = (vs->info.textureMask | ps->info.textureMask) & (1u << slot);
        uint32_t dim = (ps->info.textureMask & (1u << slot)) ? ps->info.textureDim[slot] : vs->info.textureDim[slot];
        bool fromResolve = false;
        D3D12_CPU_DESCRIPTOR_HANDLE s = used ? GetTexture(regs, slot, dim, &fromResolve) : g.nullSrv2D;
        if (used && fromResolve)
        {   // shadow diagnostic (2026-12-01): every distinct (pixel shader, slot) that samples a DEPTH copy (shadow maps)
            const uint32_t* f = &regs[0x4800 + slot * 6];
            auto it = g.resolved.find(f[1] & 0x1FFFF000u);
            static std::set<std::pair<uint64_t, uint32_t>> s_shadowUsers;
            if (it != g.resolved.end() && it->second.depth && s_shadowUsers.size() < 24 && s_shadowUsers.insert({ psCode.hash, slot }).second)
                Log(">> shadow map sampled: ps %016llX vs %016llX slot %u image %08X %ux%u fetch %08X %08X %08X %08X %08X %08X (format %u, clamp %u/%u, filter mag %u min %u) bool128 %u, c254 %.4f\n",
                    (unsigned long long)psCode.hash, (unsigned long long)vsCode.hash, slot, it->first, it->second.w, it->second.h,
                    f[0], f[1], f[2], f[3], f[4], f[5], f[1] & 0x3F, (f[0] >> 10) & 7, (f[0] >> 13) & 7, (f[3] >> 19) & 3, (f[3] >> 21) & 3,
                    regs[0x4904] & 1, RegF(regs, 0x4400 + 254 * 4));
        }
        if (used) samplerKeys[slot] = SamplerKey(&regs[0x4800 + slot * 6]);
        if (used && EffCensusFrame())
        {
            char tb[48]; const uint32_t* f = &regs[0x4800 + slot * 6];
            snprintf(tb, sizeof tb, " t%u:%08X%s%ux%u", slot, f[1] & 0x1FFFF000u, fromResolve ? "(R)" : dim == 3 ? "(cube)" : "", (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1);
            texSummary += tb;
        }
        if (used && PixLogFrame() && psCode.hash == 0x73D0D14BF0A5714Full)
        {
            // sleeve flicker diagnostic (2026-11-30): during the F9 pixel-log frames, every texture of the clothing
            // shader: where it comes from (exact resolve / inside a resolved image / guest memory) and a checksum of
            // its first 4 KB of guest memory, to compare frames where the sleeve is blue with frames where it is black
            const uint32_t* f = &regs[0x4800 + slot * 6];
            uint32_t addr = f[1] & 0xFFFFF000u, phys = addr & 0x1FFFF000u;
            const char* src = fromResolve ? "RESOLVED (exact)" : "guest memory";
            uint32_t inside = 0;
            if (!fromResolve)
                for (auto& kv : g.resolved)
                {
                    uint32_t size = ((kv.second.w + 31) & ~31u) * ((kv.second.h + 31) & ~31u) * kv.second.bpp;
                    if (phys > kv.first && phys < kv.first + size) { src = "INSIDE a resolved image (not used)"; inside = kv.first; break; }
                }
            uint32_t sum = 0, nonzero = 0;
            if (const uint8_t* p = GPtr(phys))
                for (uint32_t i = 0; i < 4096; i += 4) { uint32_t w; memcpy(&w, p + i, 4); sum = sum * 31 + w; nonzero += w != 0; }
            char insideTxt[16] = ""; if (inside) snprintf(insideTxt, sizeof insideTxt, " %08X", inside);
            Log(">> sleeve tex (frame %u draw %llu vs %016llX): slot %u addr %08X fmt %u %ux%u %s %s%s mem sum %08X nonzero %u/1024\n",
                g.frameNumber, (unsigned long long)g.draws, (unsigned long long)vsCode.hash, slot, addr, f[1] & 0x3F,
                (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, (f[0] >> 31) ? "tiled" : "linear", src,
                insideTxt, sum, nonzero);
        }
        if (used && !g_logTexShaders.empty())
        {
            // --log-textures: what each texture slot of the chosen shaders points at (once per address)
            static std::set<uint64_t> s_texSeen;
            for (uint64_t h : g_logTexShaders)
                if (h == psCode.hash || h == vsCode.hash)
                {
                    const uint32_t* f = &regs[0x4800 + slot * 6];
                    uint64_t k = h ^ ((uint64_t)(f[1] & 0xFFFFF000u) << 20) ^ slot;
                    if (s_texSeen.size() < 200 && s_texSeen.insert(k).second)
                        Log(">> textures of %016llX: slot %u address %08X format %u %ux%u %s swizzle %03X sign %02X%s\n", (unsigned long long)h, slot,
                            f[1] & 0xFFFFF000u, f[1] & 0x3F, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1,
                            (f[0] >> 31) ? "tiled" : "linear", (f[3] >> 1) & 0xFFF, (f[0] >> 2) & 0xFF,
                            fromResolve ? " = a resolved (GPU-drawn) image" : "");
                }
        }
        if (used && (s.ptr == g.nullSrv2D.ptr || s.ptr == g.nullSrv3D.ptr || s.ptr == g.nullSrvCube.ptr))
        {
            // diagnostics: which textures a draw wanted but got a blank (black) stand-in for, once per kind
            static std::set<uint64_t> s_missing;
            const uint32_t* f = &regs[0x4800 + slot * 6];
            uint64_t k = (uint64_t)(f[1] & 0x3F) << 40 ^ (uint64_t)dim << 48 ^ psCode.hash;
            if (s_missing.size() < 60 && s_missing.insert(k).second)
                Log(">> renderer: no texture for vs %016llX ps %016llX slot %u: format %u, dimension %u (0 1D, 1 2D, 2 3D, 3 cube), fetch type %u, %ux%u\n",
                    (unsigned long long)vsCode.hash, (unsigned long long)psCode.hash, slot, f[1] & 0x3F, dim, f[0] & 3,
                    (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1);
        }
        texSrv[slot] = s;
        if (used)
        {
            // per channel sign (fetch dword 0 bits 2-9), following the swizzle the CPU decode already applied
            const uint32_t* f = &regs[0x4800 + slot * 6];
            uint32_t signs = (f[0] >> 2) & 0xFF, swz = fromResolve ? 0x688 : ((f[3] >> 1) & 0xFFF), bits = 0;
            for (int c = 0; c < 4; c++)
            {
                uint32_t sel = (swz >> (3 * c)) & 7;
                uint32_t m = sel < 4 ? (signs >> (2 * sel)) & 3 : 0;
                bits |= m << (2 * c);
            }
            texSign[slot >> 2] |= bits << ((slot & 3) * 8);
        }
    }
    memcpy(fr.cpu + cSys + 64, texSign, sizeof(texSign));                  // xe_tex_sign[2]
    D3D12_GPU_DESCRIPTOR_HANDLE texGpu;
    {
        uint64_t th = 1469598103934665603ull ^ g.texGen;
        for (UINT i = 0; i < 32; i++) { th ^= (uint64_t)texSrv[i].ptr; th *= 1099511628211ull; }
        auto& cache = g.texTables[g.frame];
        UINT first;
        if (auto it = cache.find(th); it != cache.end()) first = it->second;
        else
        {
            first = g.frame * kDescriptorsPerFrame + fr.descUsed;
            fr.descUsed += kTexTableSize;
            D3D12_CPU_DESCRIPTOR_HANDLE c = g.srvHeap->GetCPUDescriptorHandleForHeapStart(); c.ptr += (SIZE_T)first * g.srvInc;
            for (UINT i = 0; i < 32; i++) { g.dev->CopyDescriptorsSimple(1, c, texSrv[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); c.ptr += g.srvInc; }
            cache[th] = first;
        }
        texGpu = g.srvHeap->GetGPUDescriptorHandleForHeapStart(); texGpu.ptr += (UINT64)first * g.srvInc;
    }
    {
        uint32_t tr[4] = { 0, 0, 0, 0 };                                    // xe_trace: pixel x, y, byte offset, enabled
        if (((g_traceShader && g_traceShader == psCode.hash) || g_tracedPs.count(psCode.hash)) && g_pixFrame && g.frameNumber == g_pixFrame && TraceReady() && g.traceDraws.size() < kTraceBytes / 16384)
        {
            int wx = 0, wy = 0;
            if ((regs[0x2205] >> 16) & 1) WindowOffset(regs, wx, wy);
            // same screen -> surface mapping as the pixel log: the scene surfaces are 800 wide (pitch 800), so
            // screen pixel (640, 612) is surface pixel (400, 382). The first trace used the screen pixel as-is and hit nothing.
            int sx = g_pixX, sy = g_pixY; uint32_t pitch = regs[0x2000] & 0x3FFF;
            if (pitch && pitch < 1280) { sx = sx * (int)pitch / 1280; sy = sy * (int)pitch / 1280; }
            tr[0] = (uint32_t)(sx + wx); tr[1] = (uint32_t)(sy + wy); tr[2] = (uint32_t)g.traceDraws.size() * 16384u; tr[3] = 1;
            g.traceDraws.push_back(g.draws); g_traceDrawPs.push_back(psCode.hash);
        }
        memcpy(fr.cpu + cSys + 96, tr, sizeof(tr));
    }
    for (UINT i = 33; i < 40; i++) g.dev->CopyDescriptorsSimple(1, at(i), g.nullBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // ---- pipeline + draw ----
    uint32_t colorMask = mode == 5 ? 0 : (regs[0x2104] & 0xF);
    if ((regs[0x2200] >> 1) & 1) g.depthFuncDraws[(regs[0x2200] >> 4) & 7]++;
    uint32_t cull = g_noCull ? 0 : (regs[0x2205] & 7);
    if ((cull & 3) == 3 && topoType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !rect) { Skip(2); return; }   // both faces culled
    // Polygon offset (depth bias), as Xenia: PA_SU_SC_MODE_CNTL bit 11 front / 12 back / 13 non-triangle enable,
    // PA_SU_POLY_OFFSET_* scale (1/16 subpixel units) and offset; prefer the front values. Decals such as the
    // eyebrows rely on it to stay in front of the skin when the skin is redrawn for each light.
    int depthBias = 0; float slopeBias = 0.0f;
    {
        uint32_t mc = regs[0x2205];
        float scale = 0.0f, offset = 0.0f;
        if (topoType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE)
        {
            if (((mc >> 11) & 1) && !(mc & 1)) { scale = RegF(regs, 0x2380); offset = RegF(regs, 0x2381); }
            if (((mc >> 12) & 1) && !(mc & 2) && scale == 0.0f && offset == 0.0f) { scale = RegF(regs, 0x2382); offset = RegF(regs, 0x2383); }
        }
        else if ((mc >> 13) & 1) { scale = RegF(regs, 0x2380); offset = RegF(regs, 0x2381); }
        if (offset != 0.0f)
        {
            bool float24 = (regs[0x2002] >> 16) & 1;
            int32_t n = (int32_t)ceilf(fabsf(offset) * (float24 ? (float)(1u << 24) / 8.0f : (float)((1u << 24) - 1)));
            if (float24) n <<= 3;
            depthBias = offset < 0.0f ? -n : n;
        }
        slopeBias = scale * (1.0f / 16.0f);
        if ((depthBias || slopeBias != 0.0f))
        {
            static std::set<uint64_t> s_seen;
            if (s_seen.size() < 30 && s_seen.insert(psCode.hash ^ ((uint64_t)FloatBits(offset) << 32)).second)
                Log(">> renderer: polygon offset for ps %016llX: offset %g scale %g -> depth bias %d, slope %g\n",
                    (unsigned long long)psCode.hash, offset, scale, depthBias, slopeBias);
        }
        if (g_noDepthBias) { depthBias = 0; slopeBias = 0.0f; }
    }
    // Alpha to mask (RB_COLORCONTROL bit 4): the Xbox draws this frame with 4x MSAA, turns alpha into a sample
    // coverage mask, and the resolve averages the samples - soft hair / foliage edges. We render one sample, so the
    // shader turns alpha into the same coverage fraction (0, 1/4 .. 4/4, Xenia's thresholds and dither offsets) and
    // writes it as alpha, and an opaque draw blends with it (SRC_ALPHA / INV_SRC_ALPHA) - the averaged result.
    uint32_t blendCtl = regs[0x2201];
    bool a2m = (regs[0x2202] >> 4) & 1;
    if (a2m)
    {
        bool opaque = (blendCtl & 0x1FFF1FFF) == 0x00010001;
        if (opaque) blendCtl = 0x07060706;
        static std::set<uint64_t> s_seen;
        if (s_seen.size() < 24 && s_seen.insert(psCode.hash).second)
            Log(">> renderer: alpha-to-mask draw, ps %016llX, colorcontrol %08X, %s\n", (unsigned long long)psCode.hash,
                regs[0x2202], opaque ? "opaque -> blended by coverage" : "game blend kept");
    }
    {   // Lighting run 2 (2026-12-01): the ground's sun term came out 0 (N.L = -0.73) where the shadow test said "lit".
        // The light vector comes from the ground vertex shaders: tangent-space (c2 - position), view vector from c10.
        // Log those constants every 30 frames so looking down (lit) and looking ahead (grey) can be compared.
        static uint32_t s_lastLog[2] = { ~0u, ~0u };
        int which = vsCode.hash == 0xA18F7D666DCBB1E7ull ? 0 : vsCode.hash == 0x19E83850624041FAull ? 1 : -1;
        // run 4: every ground draw of two whole frames - does c2 (sun) change per object the way c10 (camera) does?
        // c10 is object-space (it differs per object); if c2 stays the same world value for every object, the sun
        // is never brought into the object's space and rotated objects (z-up terrain pieces) get it from the side.
        static int s_frameDraws = 0;
        if (which >= 0 && (g.frameNumber == 1800 || g.frameNumber == 3600) && s_frameDraws < 300)
        {
            s_frameDraws++;
            Log(">> ground draw (frame %u, vs %d): c2 %.1f %.1f %.1f | c10 %.2f %.2f %.2f | c4 %.3f %.3f %.3f %.2f | c20 %.4f %.4f %.4f %.3f\n",
                g.frameNumber, which, RegF(regs, 0x4000 + 8), RegF(regs, 0x4000 + 9), RegF(regs, 0x4000 + 10),
                RegF(regs, 0x4000 + 40), RegF(regs, 0x4000 + 41), RegF(regs, 0x4000 + 42),
                RegF(regs, 0x4000 + 16), RegF(regs, 0x4000 + 17), RegF(regs, 0x4000 + 18), RegF(regs, 0x4000 + 19),
                RegF(regs, 0x4000 + 80), RegF(regs, 0x4000 + 81), RegF(regs, 0x4000 + 82), RegF(regs, 0x4000 + 83));
        }
        if (which >= 0 && g.frameNumber % 30 == 0 && s_lastLog[which] != g.frameNumber)
        {
            s_lastLog[which] = g.frameNumber;
            auto C = [&](uint32_t base, int i, char* b, size_t n) { snprintf(b, n, "(%.3f %.3f %.3f %.3f)", RegF(regs, base + i * 4), RegF(regs, base + i * 4 + 1), RegF(regs, base + i * 4 + 2), RegF(regs, base + i * 4 + 3)); };
            char v2[64], v10[64], v4[64], v5[64], v6[64], v7[64], p5[64], p40[64], p254[64];
            C(0x4000, 2, v2, 64); C(0x4000, 10, v10, 64); C(0x4000, 4, v4, 64); C(0x4000, 5, v5, 64); C(0x4000, 6, v6, 64); C(0x4000, 7, v7, 64);
            C(0x4400, 5, p5, 64); C(0x4400, 40, p40, 64); C(0x4400, 254, p254, 64);
            Log(">> ground light consts (frame %u, vs %016llX ps %016llX): vs c2 %s c10 %s | vs c4-7 %s %s %s %s | ps c5 %s c40 %s c254 %s\n",
                g.frameNumber, (unsigned long long)vsCode.hash, (unsigned long long)psCode.hash, v2, v10, v4, v5, v6, v7, p5, p40, p254);
            if (which == 0)
            {   // run 2 found: tangent-space sun vector (L.T, L.B, L.N) = (-0.07, 0.76, -0.64) on flat ground with the sun
                // high above -> the fetched "normal" (2_10_10_10 at dword 3) looks horizontal and the binormal vertical.
                // Log the raw vertex dwords and our decode, to see whether the data or our decode is wrong.
                uint32_t d0 = regs[0x4800 + 95 * 2], d1 = regs[0x4800 + 95 * 2 + 1], endian = d1 & 3;
                const uint8_t* vp = GPtr(PhysAddr(d0 & 0x1FFFFFFCu));
                auto sw = [&](uint32_t u) { return endian == 1 ? (((u & 0x00FF00FFu) << 8) | ((u >> 8) & 0x00FF00FFu)) : endian == 2 ? _byteswap_ulong(u) : endian == 3 ? ((u << 16) | (u >> 16)) : u; };
                auto s10 = [](uint32_t v) { int x = (int)(v << 22) >> 22; float f = x / 511.0f; return f < -1.0f ? -1.0f : f; };
                for (int vtx = 0; vtx < 3; vtx++)
                {
                    uint32_t w[8]; for (int k = 0; k < 8; k++) { uint32_t u; memcpy(&u, vp + (vtx * 8 + k) * 4, 4); w[k] = sw(u); }
                    float px, py, pz; memcpy(&px, &w[0], 4); memcpy(&py, &w[1], 4); memcpy(&pz, &w[2], 4);
                    Log(">>   vertex %d (endian %u): raw %08X %08X %08X %08X %08X %08X %08X %08X | pos %.2f %.2f %.2f | dword3 as signed 10:10:10 %.3f %.3f %.3f (w %u) | dword4 %.3f %.3f %.3f (w %u)\n",
                        vtx, endian, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], px, py, pz,
                        s10(w[3] & 0x3FF), s10((w[3] >> 10) & 0x3FF), s10((w[3] >> 20) & 0x3FF), w[3] >> 30,
                        s10(w[4] & 0x3FF), s10((w[4] >> 10) & 0x3FF), s10((w[4] >> 20) & 0x3FF), w[4] >> 30);
                }
            }
        }
    }
    ID3D12PipelineState* pso = GetPso(vs, ps, vsCode.hash, psCode.hash, topoType, rect, blendCtl, regs[0x2200], colorMask, cull, regs[0x210D], ct->fmt, depthBias, slopeBias);
    if (!pso) { Skip(6); return; }
    D3D12_GPU_DESCRIPTOR_HANDLE samplers = SamplerTable(samplerKeys);
    ID3D12DescriptorHeap* heaps[] = { g.srvHeap, g.samplerHeap };
    g.list->SetDescriptorHeaps(2, heaps);
    g.list->SetGraphicsRootSignature(g.root);
    g.list->SetGraphicsRootDescriptorTable(7, samplers);
    g.list->SetGraphicsRootConstantBufferView(0, fr.gpu + cVs);
    g.list->SetGraphicsRootConstantBufferView(1, fr.gpu + cPs);
    g.list->SetGraphicsRootConstantBufferView(2, fr.gpu + cBool);
    g.list->SetGraphicsRootConstantBufferView(3, fr.gpu + cFetch);
    g.list->SetGraphicsRootConstantBufferView(4, fr.gpu + cSys);
    g.list->SetGraphicsRootDescriptorTable(5, tblGpu);
    g.list->SetGraphicsRootDescriptorTable(8, texGpu);
    if (g.traceBuf) g.list->SetGraphicsRootUnorderedAccessView(6, g.traceBuf->GetGPUVirtualAddress());
    g.list->SetPipelineState(pso);
    g.list->OMSetRenderTargets(1, &ct->rtv, FALSE, &dt->dsv);
    D3D12_VIEWPORT vp{ 0, 0, (float)ct->w, (float)ct->h, 0.0f, 1.0f };
    int sx0, sy0, sx1, sy1; Scissor(regs, sx0, sy0, sx1, sy1);
    D3D12_RECT sc{ (LONG)sx0, (LONG)sy0, (LONG)sx1, (LONG)sy1 };
    if (sc.right <= sc.left || sc.bottom <= sc.top) sc = { 0, 0, (LONG)ct->w, (LONG)ct->h };
    if (sc.right > (LONG)ct->w) sc.right = (LONG)ct->w;
    if (sc.bottom > (LONG)ct->h) sc.bottom = (LONG)ct->h;
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    float bf[4] = { RegF(regs, 0x2105), RegF(regs, 0x2106), RegF(regs, 0x2107), RegF(regs, 0x2108) };
    g.list->OMSetBlendFactor(bf);
    g.list->OMSetStencilRef(regs[0x210D] & 0xFF);
    g.list->IASetPrimitiveTopology(topo);
    D3D12_INDEX_BUFFER_VIEW ibv{ fr.gpu + ibOff, (UINT)(idx.size() * 4), DXGI_FORMAT_R32_UINT };
    g.list->IASetIndexBuffer(&ibv);
    {
        static int s_smallLogs = 0; static uint32_t s_smallFrame = 0;
        uint32_t pitch = regs[0x2000] & 0x3FFF;
        if (g_pixFrame && g.frameNumber == g_pixFrame && pitch && pitch < 1280)
        {
            if (s_smallFrame != g.frameNumber) { s_smallFrame = g.frameNumber; s_smallLogs = 0; }
            if (s_smallLogs++ < 150)
                Log(">> small-target draw #%llu (frame %u): surface %08X %ux%u vs %016llX ps %016llX prim %u count %u blend %08X depthctl %08X mask %X stencil %08X alpha test %u/%u%s |%s\n",
                    (unsigned long long)g.draws, g.frameNumber, regs[0x2000], ct->w, ct->h, (unsigned long long)vsCode.hash, (unsigned long long)psCode.hash,
                    draw.primType, draw.indexCount, regs[0x2201], regs[0x2200], colorMask, regs[0x210D], (regs[0x2202] >> 3) & 1, regs[0x2202] & 7,
                    dt ? "" : " (no depth)", texSummary.c_str());
        }
    }
    if (g_pixFrame && g.frameNumber == g_pixFrame && g.probes.size() < 4000)
    {
        int pwx = 0, pwy = 0;
        if ((regs[0x2205] >> 16) & 1) WindowOffset(regs, pwx, pwy);
        int px0 = g_pixX2 >= 0 ? g_pixX2 : g_pixX, py0 = g_pixX2 >= 0 ? g_pixY2 : g_pixY;
        { uint32_t pitch = regs[0x2000] & 0x3FFF; if (pitch && pitch < 1280) { px0 = px0 * (int)pitch / 1280; py0 = py0 * (int)pitch / 1280; } }
        int px = px0 + pwx, py = py0 + pwy;
        if (px >= sc.left && px < sc.right && py >= sc.top && py < sc.bottom)
        {
            if (!g.probeHeap)
            {
                D3D12_QUERY_HEAP_DESC qd{}; qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qd.Count = 8000;
                g.dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g.probeHeap));
                D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 8000 * 8; bd.Height = 1;
                bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.probeReadback));
            }
            ID3D12PipelineState* cover = GetPso(vs, ps, vsCode.hash, psCode.hash, topoType, rect, regs[0x2201], 0, 0, cull, 0, ct->fmt, 0, 0.0f);
            ID3D12PipelineState* test = GetPso(vs, ps, vsCode.hash, psCode.hash, topoType, rect, regs[0x2201], regs[0x2200] & ~4u, 0, cull,
                                               regs[0x210D] & 0x0000FFFFu, ct->fmt, depthBias, slopeBias);
            if (g.probeHeap && g.probeReadback && cover && test)
            {
                UINT q = (UINT)g.probes.size() * 2;
                D3D12_RECT one{ px, py, px + 1, py + 1 };
                g.list->RSSetScissorRects(1, &one);
                g.list->SetPipelineState(cover);
                g.list->BeginQuery(g.probeHeap, D3D12_QUERY_TYPE_OCCLUSION, q);
                g.list->DrawIndexedInstanced((UINT)idx.size(), 1, 0, 0, 0);
                g.list->EndQuery(g.probeHeap, D3D12_QUERY_TYPE_OCCLUSION, q);
                g.list->SetPipelineState(test);
                g.list->BeginQuery(g.probeHeap, D3D12_QUERY_TYPE_OCCLUSION, q + 1);
                g.list->DrawIndexedInstanced((UINT)idx.size(), 1, 0, 0, 0);
                g.list->EndQuery(g.probeHeap, D3D12_QUERY_TYPE_OCCLUSION, q + 1);
                g.list->SetPipelineState(pso);
                g.list->RSSetScissorRects(1, &sc);
                g.probes.push_back({ g.draws, vsCode.hash, psCode.hash, regs[0x2200], regs[0x210D] });
            }
        }
    }
    if (dt)
    {
        uint32_t dc = regs[0x2200];
        if ((dc >> 1) & 1) { dt->zDraws++; if ((dc >> 2) & 1) dt->zWriteDraws++; }
    }
    bool effQuery = false;
    {
        uint32_t pitch = regs[0x2000] & 0x3FFF, dc = regs[0x2200], bl = regs[0x2201];
        // run 3 (broader): anything that does not write depth, OR blends, OR uses alpha test - any target size
        bool alphaTest = (regs[0x2202] >> 3) & 1;
        bool seeThrough = colorMask && (((dc >> 2) & 1) == 0 || bl != 0x00010001 || alphaTest);
        (void)pitch;
        if (EffCensusFrame() && seeThrough && g.eff.size() < 2000)
        {
            if (!g.effHeap)
            {
                D3D12_QUERY_HEAP_DESC qd{}; qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qd.Count = 4000;
                g.dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g.effHeap));
                D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 4000 * 8; bd.Height = 1;
                bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.effReadback));
            }
            // coverage first (same draw, depth / stencil off, colour writes off): pixels it covers at all
            ID3D12PipelineState* cover = g.effHeap ? GetPso(vs, ps, vsCode.hash, psCode.hash, topoType, rect, regs[0x2201], 0, 0, cull, 0, ct->fmt, 0, 0.0f) : nullptr;
            if (g.effHeap && g.effReadback && cover)
            {
                UINT qc = 2000 + (UINT)g.eff.size();
                g.list->SetPipelineState(cover);
                g.list->BeginQuery(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, qc);
                g.list->DrawIndexedInstanced((UINT)idx.size(), 1, 0, 0, 0);
                g.list->EndQuery(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, qc);
                g.list->SetPipelineState(pso);
                effQuery = true;
                g.list->BeginQuery(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, (UINT)g.eff.size());
                g.eff.push_back({ g.draws, vsCode.hash, psCode.hash, bl, dc, regs[0x2202], RegF(regs, 0x210E), draw.primType, draw.indexCount, texSummary, regs[0x2000] });
            }
        }
    }
    g.list->DrawIndexedInstanced((UINT)idx.size(), 1, 0, 0, 0);
    if (effQuery) g.list->EndQuery(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, (UINT)g.eff.size() - 1);
    { int wx = 0, wy = 0; WindowOffset(regs, wx, wy); if (wx || wy) g_tiledFrame = g.frameNumber; }
    if (g_resStatFrames > 0) g_drawCounts[{ vsCode.hash, psCode.hash }]++;
    if (g_logNextDraws > 0 && !rect)
    {
        g_logNextDraws--;
        int wx = 0, wy = 0; WindowOffset(regs, wx, wy);
        Log(">>   next draw %llu: mode %u depthctl %08X depth target %p %ux%u base %u window %d,%d vs %016llX\n", (unsigned long long)g.draws, mode,
            regs[0x2200], (void*)dt, dt->w, dt->h, regs[0x2002] & 0x1FFF, wx, wy, (unsigned long long)vsCode.hash);
    }
    // Depth clears drawn as a rectangle (depth ALWAYS + write): the pixel log showed the clear between the two screen
    // tiles writing colour but leaving depth untouched on our side, so the right tile kept the left tile's depths and
    // its far buildings failed the depth test. Until the root cause is found, also apply such a rectangle's depth with
    // a real depth clear over its scissor: z comes from the rectangle's vertices (x, y, z floats at the start of each
    // vertex in fetch slot 0, as the game's clear shader reads them), mapped like the vertex epilogue does.
    if (rect && ((regs[0x2200] >> 1) & 1) && ((regs[0x2200] >> 2) & 1) && ((regs[0x2200] >> 4) & 7) == 7 && vsCode.hash == 0x1443297898A19A6Dull)
    {
        static int s_diag = 0;
        bool tiled = g_tiledFrame + 1 >= g.frameNumber && g_tiledFrame != 0xFFFFFFFF && g.frameNumber > 300;
        if (tiled && g_tiledClearLogs < 16)
        {   // diagnostic run 2: the clear rects of tiled frames - where the rectangle's corners land vs its scissor
            g_tiledClearLogs++;
            g_logNextDraws = 2;
            uint32_t f0 = regs[0x4800], f1 = regs[0x4801], vte = regs[0x2206];
            float v[3][3] = {};
            if ((f0 & 3) == 3)
            {
                const uint8_t* vp = GPtr(PhysAddr(f0 & 0x1FFFFFFCu));
                for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++)
                {
                    uint32_t u; memcpy(&u, vp + 4 * (7 * i + k), 4); uint32_t e = f1 & 3;
                    if (e == 1) u = ((u & 0x00FF00FFu) << 8) | ((u >> 8) & 0x00FF00FFu); else if (e == 2) u = _byteswap_ulong(u); else if (e == 3) u = (u << 16) | (u >> 16);
                    memcpy(&v[i][k], &u, 4);
                }
            }
            int wx = 0, wy = 0, sx0, sy0, sx1, sy1; WindowOffset(regs, wx, wy); Scissor(regs, sx0, sy0, sx1, sy1);
            bool vtxWin = (regs[0x2205] >> 16) & 1;
            float xs = (vte & 1) ? RegF(regs, 0x210F) : 1.0f, xo = (vte & 2) ? RegF(regs, 0x2110) : 0.0f;
            float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
            float ys = (vte & 4) ? RegF(regs, 0x2111) : 1.0f, yo = (vte & 8) ? RegF(regs, 0x2112) : 0.0f;
            for (int i = 0; i < 3; i++)
            {
                float x = v[i][0] * xs + xo + (vtxWin ? wx : 0), y = v[i][1] * ys + yo + (vtxWin ? wy : 0);
                minx = std::min(minx, x); maxx = std::max(maxx, x); miny = std::min(miny, y); maxy = std::max(maxy, y);
            }
            bool overlap = maxx > sx0 && minx < sx1 && maxy > sy0 && miny < sy1;
            Log(">> renderer: TILED clear rect (frame %u, draw %llu): mode %u mask %X depthctl %08X window %d,%d (vertex window offset %s, scissor TL bit31 %u) "
                "scissor %d,%d-%d,%d | vte %08X verts (%g,%g,%g) (%g,%g,%g) (%g,%g,%g) -> rect %g,%g-%g,%g %s | depth target %p %ux%u\n",
                g.frameNumber, (unsigned long long)g.draws, mode, colorMask, regs[0x2200], wx, wy, vtxWin ? "on" : "OFF", regs[0x2081] >> 31,
                sx0, sy0, sx1, sy1, vte, v[0][0], v[0][1], v[0][2], v[1][0], v[1][1], v[1][2], v[2][0], v[2][1], v[2][2],
                minx, miny, maxx, maxy, overlap ? "inside scissor" : "OUTSIDE THE SCISSOR - draws nothing", (void*)dt, dt->w, dt->h);
        }
        if (s_diag < 12)
        {
            g_logNextDraws = 3;   // diagnostics (2026-11-30): everything that decides whether this rectangle can write depth
            s_diag++;
            int wx = 0, wy = 0, sx0, sy0, sx1, sy1; WindowOffset(regs, wx, wy); Scissor(regs, sx0, sy0, sx1, sy1);
            uint32_t cc = regs[0x2202];
            Log(">> renderer: clear rect (frame %u, draw %llu): mode %u colour mask %X depthctl %08X alpha test %s func %u a2m %u | "
                "colour target %p %ux%u depth target %p %ux%u base %u float24 %u | window %d,%d scissor %d,%d-%d,%d | ps %016llX pso %p | %s\n",
                g.frameNumber, (unsigned long long)g.draws, mode, colorMask, regs[0x2200], (cc >> 3) & 1 ? "on" : "off", cc & 7, (cc >> 4) & 1,
                (void*)ct, ct->w, ct->h, (void*)dt, dt->w, dt->h, regs[0x2002] & 0x1FFF, (regs[0x2002] >> 16) & 1, wx, wy, sx0, sy0, sx1, sy1,
                (unsigned long long)psCode.hash, (void*)pso, g_depthClearWorkaround ? "workaround ON" : "workaround off");
        }
    }
    if (g_depthClearWorkaround && rect && ((regs[0x2200] >> 1) & 1) && ((regs[0x2200] >> 2) & 1) && ((regs[0x2200] >> 4) & 7) == 7 && vsCode.hash == 0x1443297898A19A6Dull)
    {
        uint32_t f0 = regs[0x4800], f1 = regs[0x4801];
        if ((f0 & 3) == 3)
        {
            const uint8_t* vp = GPtr(PhysAddr(f0 & 0x1FFFFFFCu));
            auto rd = [&](uint32_t i) { uint32_t u; memcpy(&u, vp + 4 * i, 4); uint32_t e = f1 & 3;
                if (e == 1) u = ((u & 0x00FF00FFu) << 8) | ((u >> 8) & 0x00FF00FFu); else if (e == 2) u = _byteswap_ulong(u); else if (e == 3) u = (u << 16) | (u >> 16);
                float v; memcpy(&v, &u, 4); return v; };
            float z0 = rd(2), z1 = rd(7 + 2), z2 = rd(14 + 2);
            if (z0 == z1 && z1 == z2)
            {
                uint32_t vte = regs[0x2206];
                float z = z0 * ((vte & 16) ? RegF(regs, 0x2113) : 1.0f) + ((vte & 32) ? RegF(regs, 0x2114) : 0.0f);
                z = z < 0.0f ? 0.0f : z > 1.0f ? 1.0f : z;
                g.list->ClearDepthStencilView(dt->dsv, D3D12_CLEAR_FLAG_DEPTH, z, 0, 1, &sc);
                static int s_logged = 0;
                if (s_logged < 4) { s_logged++; Log(">> renderer: rectangle depth clear -> also cleared depth to %g over %d,%d-%d,%d\n", z, (int)sc.left, (int)sc.top, (int)sc.right, (int)sc.bottom); }
            }
        }
    }
    if (PixLogFrame()) PixelLogCopy(regs, ct, dt, vsCode.hash, psCode.hash, false);
    if (g_pixFrame && g.frameNumber == g_pixFrame)
        for (uint64_t h : g_logTexShaders)
            if (h == psCode.hash)
            {
                // with --pixel-log + --log-textures: the pixel shader's float constants for each of its draws in that frame
                Log(">> ps %016llX draw #%llu constants:", (unsigned long long)h, (unsigned long long)g.draws);
                for (uint32_t c = 0; c < 256; c++)
                {
                    float v[4] = { RegF(regs, 0x4400 + c * 4), RegF(regs, 0x4401 + c * 4), RegF(regs, 0x4402 + c * 4), RegF(regs, 0x4403 + c * 4) };
                    if (c > 40 && c < 248) continue;
                    if (v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 0) continue;
                    Log(" c%u=(%g %g %g %g)", c, v[0], v[1], v[2], v[3]);
                }
                Log(" bool0=%08X\n", regs[0x4900]);
            }
    g.drawn++;
}

void RendererSwap(uint32_t frontBuffer, uint32_t fbW, uint32_t fbH)
{
    ProfScope profSwap{2};
    if (!g.ready || g.failed) return;
    auto& fr = g.frames[g.frame];
    UINT bb = g.swap->GetCurrentBackBufferIndex();
    // what to show: the image the game copied to its front buffer, else the surface drawn to most recently
    D3D12_CPU_DESCRIPTOR_HANDLE srcSrv{};
    ID3D12Resource* srcRes = nullptr;
    bool srcIsTarget = false;
    auto rit = g.resolved.find(frontBuffer & 0x1FFFF000u);
    if (rit != g.resolved.end() && rit->second.res) { srcSrv = rit->second.srv; srcRes = rit->second.res; g.presentsFront++; }
    else if (g.lastTarget && g.lastTarget->res)
    {
        static D3D12_CPU_DESCRIPTOR_HANDLE targetSrv{};
        if (!targetSrv.ptr) targetSrv = CpuSrv();
        g.dev->CreateShaderResourceView(g.lastTarget->res, nullptr, targetSrv);
        srcSrv = targetSrv; srcRes = g.lastTarget->res; srcIsTarget = true; g.presentsFallback++;
    }
    (void)fbW; (void)fbH;
    D3D12_CPU_DESCRIPTOR_HANDLE bbRtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart(); bbRtv.ptr += (SIZE_T)bb * g.rtvInc;
    D3D12_RESOURCE_BARRIER b = Transition(g.backBuffers[bb], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    float black[4] = { 0, 0, 0, 1 };
    g.list->ClearRenderTargetView(bbRtv, black, 0, nullptr);
    if (srcRes && fr.descUsed + 1 <= kDescriptorsPerFrame)
    {
        if (srcIsTarget)
        {
            D3D12_RESOURCE_BARRIER t = Transition(srcRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            g.list->ResourceBarrier(1, &t);
        }
        UINT base = g.frame * kDescriptorsPerFrame + fr.descUsed++;
        D3D12_CPU_DESCRIPTOR_HANDLE c = g.srvHeap->GetCPUDescriptorHandleForHeapStart(); c.ptr += (SIZE_T)base * g.srvInc;
        D3D12_GPU_DESCRIPTOR_HANDLE gh = g.srvHeap->GetGPUDescriptorHandleForHeapStart(); gh.ptr += (UINT64)base * g.srvInc;
        g.dev->CopyDescriptorsSimple(1, c, srcSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ID3D12DescriptorHeap* heaps[] = { g.srvHeap };
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetGraphicsRootSignature(g.blitRoot);
        g.list->SetPipelineState(g.blitPso);
        g.list->SetGraphicsRootDescriptorTable(0, gh);
        g.list->OMSetRenderTargets(1, &bbRtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{ 0, 0, (float)kWidth, (float)kHeight, 0.0f, 1.0f };
        D3D12_RECT sc{ 0, 0, (LONG)kWidth, (LONG)kHeight };
        g.list->RSSetViewports(1, &vp); g.list->RSSetScissorRects(1, &sc);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.list->DrawInstanced(3, 1, 0, 0);
        if (srcIsTarget)
        {
            D3D12_RESOURCE_BARRIER t = Transition(srcRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.list->ResourceBarrier(1, &t);
        }
    }
    b = Transition(g.backBuffers[bb], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    g.list->ResourceBarrier(1, &b);
    HRESULT hr = g.list->Close();
    if (FAILED(hr)) { Fail("command list Close", hr); return; }
    ID3D12CommandList* lists[] = { g.list };
    g.queue->ExecuteCommandLists(1, lists);
    { ProfScope profPresent{5}; hr = g.swap->Present(0, 0); }
    if (FAILED(hr)) { Fail("Present", hr); return; }
    fr.fenceValue = ++g.fenceCounter;
    g.queue->Signal(g.fence, fr.fenceValue);
    if (PixLogFrame() && g.pixReadback)
    {
        g.fence->SetEventOnCompletion(fr.fenceValue, g.fenceEvent);
        WaitForSingleObject(g.fenceEvent, 5000);
        uint8_t* p = nullptr; D3D12_RANGE all{ 0, 2 * 8192 * 512 };
        if (SUCCEEDED(g.pixReadback->Map(0, &all, (void**)&p)))
        {
            for (int pixIndex = 0; pixIndex < (g_pixX2 >= 0 ? 2 : 1); pixIndex++)
            {
            Log(">> pixel log: frame %u, screen pixel (%d, %d), %zu draws / resolves; showing the ones that changed it\n", g.frameNumber,
                pixIndex ? g_pixX2 : g_pixX, pixIndex ? g_pixY2 : g_pixY, g.pix.size());
            std::unordered_map<uint64_t, uint64_t> last;   // (target base, surface) -> last value
            for (size_t k = 0; k < g.pix.size(); k++)
            {
                auto& e = g.pix[k];
                if (!e.resolve && e.pix != pixIndex) continue;
                if (e.resolve)
                {
                    Log("   #%llu resolve: copy control %08X colour base %X surface %08X dest %08X\n", (unsigned long long)e.draw, e.blend, e.colorBase, e.surf, e.dest);
                    continue;
                }
                if (e.tx < 0) continue;
                uint64_t raw; memcpy(&raw, p + k * 512, 8);
                if (e.fmt != kColorFormat) raw &= 0xFFFFFFFFull;
                if (e.hasDepth) { uint32_t db; memcpy(&db, p + (8192 + k) * 512, 4); raw ^= (uint64_t)db * 0x9E3779B97F4A7C15ull; }
                uint64_t key = (uint64_t)e.colorBase << 32 | e.surf;
                auto it = last.find(key);
                if (it != last.end() && it->second == raw) continue;
                last[key] = raw;
                memcpy(&raw, p + k * 512, 8);
                float v[4];
                if (e.fmt == DXGI_FORMAT_R8G8B8A8_UNORM) for (int c = 0; c < 4; c++) v[c] = ((raw >> (8 * c)) & 0xFF) / 255.0f;
                else if (e.fmt == DXGI_FORMAT_R10G10B10A2_UNORM) { for (int c = 0; c < 3; c++) v[c] = ((raw >> (10 * c)) & 0x3FF) / 1023.0f; v[3] = ((raw >> 30) & 3) / 3.0f; }
                else for (int c = 0; c < 4; c++) v[c] = HalfToFloat((uint16_t)(raw >> (16 * c)));
                float depth = -1.0f;
                if (e.hasDepth) memcpy(&depth, p + (8192 + k) * 512, 4);
                Log("   #%llu vs %016llX ps %016llX target %X surf %08X fmt %d at (%d,%d) blend %08X depthctl %08X mask %X stencil %08X -> %.3f %.3f %.3f %.3f depth %.7f\n",
                    (unsigned long long)e.draw, (unsigned long long)e.vs, (unsigned long long)e.ps, e.colorBase, e.surf, (int)e.fmt, e.tx, e.ty,
                    e.blend, e.depthCtl, e.mask, e.stencil, v[0], v[1], v[2], v[3], depth);
            }
            }
            D3D12_RANGE none{ 0, 0 };
            g.pixReadback->Unmap(0, &none);
        }
        g.pix.clear();
    }
    if (g_pixFrame && g.frameNumber == g_pixFrame && !g.probes.empty()) g.probeCopyPending = true;
    if (EffCensusFrame() && !g.eff.empty()) { g.effCopyPending = true; g.effFrame = g.frameNumber; }
    if (g_pixFrame && g.frameNumber == g_pixFrame && g.traceBuf && !g.traceDraws.empty())
    {
        // copy the trace out (the frame's list is already submitted: use the next frame's list after the wait below)
        g.traceCopyPending = true;
    }

    // next frame: wait until the GPU has finished with its buffers
    g.frame = (g.frame + 1) % kFrames;
    if (g_resStatFrames > 0)
    {
        std::string line; char b[48];
        std::sort(g_resStats.begin(), g_resStats.end(), [](const ResStat& a, const ResStat& c) { return a.addr != c.addr ? a.addr < c.addr : a.kind < c.kind; });
        for (auto& r : g_resStats) { snprintf(b, sizeof b, " %08X%c%u", r.addr, r.kind, r.n); line += b; }
        Log(">> resolves frame %u:%s\n", g.frameNumber, line.c_str());
        {
            std::string diff; char d[96]; int shown = 0, changed = 0; uint64_t total = 0;
            for (auto& kv : g_drawCounts) total += kv.second;
            auto note = [&](const std::pair<uint64_t, uint64_t>& k, uint32_t was, uint32_t now) {
                changed++;
                if (shown++ < 16) { snprintf(d, sizeof d, " %08X/%08X:%u->%u", (uint32_t)(k.first >> 32), (uint32_t)(k.second >> 32), was, now); diff += d; } };
            for (auto& kv : g_drawCounts) { auto it = g_drawCountsPrev.find(kv.first); uint32_t was = it == g_drawCountsPrev.end() ? 0 : it->second; if (was != kv.second) note(kv.first, was, kv.second); }
            for (auto& kv : g_drawCountsPrev) if (!g_drawCounts.count(kv.first)) note(kv.first, kv.second, 0);
            std::string sk;
            for (int r = 1; r < 8; r++) { uint32_t n = g.skipReasons[r] - g_skipPrev[r]; g_skipPrev[r] = g.skipReasons[r]; if (n) { snprintf(d, sizeof d, " skip%d:%u", r, n); sk += d; } }
            Log(">> draws frame %u: %llu drawn, %d shader pairs changed%s |%s\n", g.frameNumber, (unsigned long long)total, changed, sk.c_str(), diff.c_str());
            g_drawCountsPrev.swap(g_drawCounts); g_drawCounts.clear();
        }
        g_resStats.clear();
        g_resStatFrames--;
    }
    for (size_t i = 0; i < g_lateChecks.size();)
    {
        auto& c = g_lateChecks[i];
        uint32_t w; memcpy(&w, GPtr(PhysAddr(c.addr)), 4);
        if (c.endian == 2) w = _byteswap_ulong(w);
        float f; memcpy(&f, &w, 4);
        Log(">> effect size re-read vs %016llX at %08X: %.4g at draw time (frame %u), %.4g at the end of frame %u\n",
            (unsigned long long)c.vs, c.addr, c.atDraw, c.frame, f, g.frameNumber);
        if (g.frameNumber >= c.frame + 2) g_lateChecks.erase(g_lateChecks.begin() + i); else i++;
    }
    g.frameNumber++;
    // Shadows run 1b: the F9 press was missed last run, so the trace also runs by itself every 450 frames from frame
    // 1500 to 6000 (10 traces), on the ground in front of the player (lower middle of the screen).
    if (g_traceShadowShaders && g.frameNumber >= 1800 && g.frameNumber <= 4500 && g.frameNumber % 900 == 0 && g_pixRequestX.load() < 0)
    {
        Log(">> automatic shadow trace (frame %u)\n", g.frameNumber);
        RequestPixelLog(640, 612);
    }
    if (int rx = g_pixRequestX.exchange(-1); rx >= 0 && g.pix.empty() && g.probes.empty())
    {
        g_pixX = rx; g_pixY = g_pixRequestY; g_pixX2 = -1; g_pixY2 = -1;
        g_pixFrame = g.frameNumber + 1; g_pixFrames = 6;
        Log(">> pixel log requested (F9) at screen pixel (%d, %d): frames %u-%u\n", g_pixX, g_pixY, g_pixFrame, g_pixFrame + 5);
    }
    auto& nf = g.frames[g.frame];
    if (g.fence->GetCompletedValue() < nf.fenceValue)
    {
        ProfScope profWait{3};
        g.fence->SetEventOnCompletion(nf.fenceValue, g.fenceEvent);
        WaitForSingleObject(g.fenceEvent, 2000);
    }
    if (g.frames[(g.frame + kFrames - 1) % kFrames].descUsed > g.peakDesc) g.peakDesc = g.frames[(g.frame + kFrames - 1) % kFrames].descUsed;
    if (g.frames[(g.frame + kFrames - 1) % kFrames].used > g.peakUpload) g.peakUpload = g.frames[(g.frame + kFrames - 1) % kFrames].used;
    nf.used = 0; nf.descUsed = 0; nf.vertexCopies.clear(); nf.vertexRanges.clear(); g.texTables[g.frame].clear();
    for (ID3D12Resource* r : nf.tempUploads) r->Release();
    nf.tempUploads.clear();
    nf.alloc->Reset();
    g.list->Reset(nf.alloc, nullptr);
    if (g.depthRb.pending && g.depthRb.slot == g.frame)
    {   // the frame that copied it has finished on the GPU (fence waited above)
        g.depthRb.pending = false;
        float* p = nullptr; D3D12_RANGE all{ 0, (SIZE_T)g.depthRb.size };
        if (SUCCEEDED(g.depthRb.res->Map(0, &all, (void**)&p)))
        {
            auto at = [&](int x, int y) { return *(const float*)((const uint8_t*)p + (size_t)y * g.depthRb.pitch + (size_t)x * 4); };
            float mn = 1e30f, mx = -1e30f; double sum = 0; uint64_t n = 0, zeros = 0, ones = 0;
            for (UINT y = 0; y < g.depthRb.h; y += 2)
                for (UINT x = 0; x < g.depthRb.w; x += 2)
                {
                    float v = at(g.depthRb.x0 + x, g.depthRb.y0 + y);
                    mn = std::min(mn, v); mx = std::max(mx, v); sum += v; n++; zeros += v == 0.0f; ones += v == 1.0f;
                }
            std::string row; char b[24];
            for (int k = 0; k < 9; k++) { snprintf(b, sizeof b, " %.4f", at(g.depthRb.x0 + (int)(g.depthRb.w * (k + 0.5f) / 9), g.depthRb.y0 + (int)g.depthRb.h / 2)); row += b; }
            Log(">> shadow map depth copy %08X (frame %u, %ux%u, depthctl of its draws %08X): min %.5f max %.5f mean %.5f, exactly 0: %llu%%, exactly 1: %llu%% | middle row:%s\n",
                g.depthRb.dest, g.depthRb.frame, g.depthRb.w, g.depthRb.h, g.depthRb.depthCtl, mn, mx, n ? sum / n : 0.0,
                n ? zeros * 100 / n : 0, n ? ones * 100 / n : 0, row.c_str());
            D3D12_RANGE none{ 0, 0 }; g.depthRb.res->Unmap(0, &none);
        }
    }
    if (g.effCopyPending)
    {
        g.effCopyPending = false;
        g.list->ResolveQueryData(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, 0, (UINT)g.eff.size(), g.effReadback, 0);
        g.list->ResolveQueryData(g.effHeap, D3D12_QUERY_TYPE_OCCLUSION, 2000, (UINT)g.eff.size(), g.effReadback, 2000 * 8);
        g.list->Close();
        ID3D12CommandList* l2[] = { g.list };
        g.queue->ExecuteCommandLists(1, l2);
        UINT64 fv = ++g.fenceCounter; g.queue->Signal(g.fence, fv);
        g.fence->SetEventOnCompletion(fv, g.fenceEvent); WaitForSingleObject(g.fenceEvent, 5000);
        nf.alloc->Reset(); g.list->Reset(nf.alloc, nullptr);
        uint64_t* q = nullptr; D3D12_RANGE all{ 0, 4000 * 8 };
        if (SUCCEEDED(g.effReadback->Map(0, &all, (void**)&q)))
        {
            Log(">> see-through draws on frame %u (depth writes off, OR blended, OR alpha-tested; any target): %zu - samples that survived depth/stencil\n", g.effFrame, g.eff.size());
            for (size_t k = 0; k < g.eff.size(); k++)
            {
                auto& e = g.eff[k];
                Log("   #%llu surf %08X vs %016llX ps %016llX prim %u count %u blend %08X depthctl %08X alpha test %s func %u ref %.3f -> covers %llu, drawn %llu samples |%s\n",
                    (unsigned long long)e.draw, e.surf, (unsigned long long)e.vs, (unsigned long long)e.ps, e.prim, e.count, e.blend, e.depthCtl,
                    (e.colorCtl >> 3) & 1 ? "on" : "off", e.colorCtl & 7, e.alphaRef, (unsigned long long)q[2000 + k], (unsigned long long)q[k], e.tex.c_str());
            }
            D3D12_RANGE none{ 0, 0 }; g.effReadback->Unmap(0, &none);
        }
        g.eff.clear();
    }
    if (g.probeCopyPending)
    {
        g.probeCopyPending = false;
        g.list->ResolveQueryData(g.probeHeap, D3D12_QUERY_TYPE_OCCLUSION, 0, (UINT)g.probes.size() * 2, g.probeReadback, 0);
        g.list->Close();
        ID3D12CommandList* l2[] = { g.list };
        g.queue->ExecuteCommandLists(1, l2);
        UINT64 fv = ++g.fenceCounter; g.queue->Signal(g.fence, fv);
        g.fence->SetEventOnCompletion(fv, g.fenceEvent); WaitForSingleObject(g.fenceEvent, 5000);
        nf.alloc->Reset(); g.list->Reset(nf.alloc, nullptr);
        uint64_t* q = nullptr; D3D12_RANGE all{ 0, g.probes.size() * 16 };
        if (SUCCEEDED(g.probeReadback->Map(0, &all, (void**)&q)))
        {
            Log(">> pixel probes at screen pixel (%d, %d), frame %u: draws that cover it (depth/stencil off) and whether they pass the real tests\n",
                g_pixX2 >= 0 ? g_pixX2 : g_pixX, g_pixX2 >= 0 ? g_pixY2 : g_pixY, g_pixFrame);
            for (size_t k = 0; k < g.probes.size(); k++)
            {
                if (!q[2 * k]) continue;
                auto& p = g.probes[k];
                Log("   #%llu vs %016llX ps %016llX depthctl %08X stencil %08X: covers, %s\n", (unsigned long long)p.draw,
                    (unsigned long long)p.vs, (unsigned long long)p.ps, p.depthCtl, p.stencil, q[2 * k + 1] ? "passes" : "REJECTED by depth/stencil");
            }
            D3D12_RANGE none{ 0, 0 }; g.probeReadback->Unmap(0, &none);
        }
        g.probes.clear();
    }
    if (g.traceCopyPending)
    {
        g.traceCopyPending = false;
        D3D12_RESOURCE_BARRIER b = Transition(g.traceBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &b);
        g.list->CopyBufferRegion(g.traceReadback, 0, g.traceBuf, 0, kTraceBytes);
        // clear it again for the next trace (old entries would otherwise show up as hits in later traces)
        b = Transition(g.traceBuf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        g.list->ResourceBarrier(1, &b);
        g.list->CopyBufferRegion(g.traceBuf, 0, g.traceZero, 0, kTraceBytes);
        b = Transition(g.traceBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->ResourceBarrier(1, &b);
        g.list->Close();
        ID3D12CommandList* l2[] = { g.list };
        g.queue->ExecuteCommandLists(1, l2);
        UINT64 fv = ++g.fenceCounter; g.queue->Signal(g.fence, fv);
        g.fence->SetEventOnCompletion(fv, g.fenceEvent); WaitForSingleObject(g.fenceEvent, 5000);
        nf.alloc->Reset(); g.list->Reset(nf.alloc, nullptr);
        uint8_t* p = nullptr; D3D12_RANGE all{ 0, kTraceBytes };
        if (SUCCEEDED(g.traceReadback->Map(0, &all, (void**)&p)))
        {
            Log(">> shader trace at screen pixel (%d, %d), frame %u: %zu traced draws (instruction numbers: trace_<ps hash>.hlsl)\n",
                g_pixX, g_pixY, g_pixFrame, g.traceDraws.size());
            for (size_t d = 0; d < g.traceDraws.size(); d++)
            {
                const uint8_t* base = p + d * 16384;
                bool any = false;
                for (uint32_t id = 0; id < 512; id++)
                {
                    uint32_t flag; memcpy(&flag, base + id * 32 + 16, 4);
                    if (flag != 1) continue;
                    if (!any) { Log("   draw #%llu, ps %016llX:\n", (unsigned long long)g.traceDraws[d], (unsigned long long)(d < g_traceDrawPs.size() ? g_traceDrawPs[d] : 0)); any = true; }
                    float v[4]; memcpy(v, base + id * 32, 16);
                    Log("     [%u] %s = %g %g %g %g\n", id / 2, (id & 1) ? "scalar" : "vector", v[0], v[1], v[2], v[3]);
                }
            }
            D3D12_RANGE none{ 0, 0 }; g.traceReadback->Unmap(0, &none);
        }
        g.traceDraws.clear(); g_traceDrawPs.clear();
    }
    // log a short report now and then
    if (g.frameNumber == 1 || g.frameNumber % 300 == 0)
        Log(">> renderer: frame %u, draws %llu, drawn %llu, skipped %llu (resolve %u, shader %u, primitive %u, immediate %u, buffer full %u, descriptors %u, pipeline %u), %zu shaders, %zu pipelines, %zu textures\n",
            g.frameNumber, (unsigned long long)g.draws, (unsigned long long)g.drawn, (unsigned long long)g.skipped,
            g.skipReasons[0], g.skipReasons[1], g.skipReasons[2], g.skipReasons[3], g.skipReasons[4], g.skipReasons[5], g.skipReasons[6],
            g.shaders.size(), g.psos.size(), g.textures.size());
    if (g.frameNumber % 300 == 0)
    {
        std::string pc; char b[32];
        for (int k = 0; k < 32; k++) if (g_primCounts[k]) { snprintf(b, sizeof b, " %d:%llu", k, (unsigned long long)g_primCounts[k]); pc += b; }
        Log(">> renderer: draws by primitive type (1 points, 2/3 lines, 4 triangles, 5 fan, 6 strip, 8 rect, 13 quads):%s\n", pc.c_str());
    }
    if (g.frameNumber % 300 == 0)
        Log(">> renderer time: %u shaders compiled in %.1f s total, %u loaded from the shader cache; pipelines created in %.1f s total (%u from the pipeline cache); most upload space one frame used %.0f MB of %.0f, most descriptors %u of %u\n",
            g.shaderCompiles, g.shaderCompileMs / 1000, g.shaderCacheHits, g.psoMs / 1000, g.psoCacheHits, g.peakUpload / 1048576.0, kUploadSize / 1048576.0, g.peakDesc, kDescriptorsPerFrame);
    if (g.frameNumber == 1 || g.frameNumber % 300 == 0)
        Log(">> renderer targets: %zu colour, %zu depth, %zu resolved images, %llu copies done (%llu of depth); frames shown from the front buffer %llu, fallback %llu\n",
            g.colorTargets.size(), g.depthTargets.size(), g.resolved.size(), (unsigned long long)g.resolvesDone, (unsigned long long)g.depthResolves,
            (unsigned long long)g.presentsFront, (unsigned long long)g.presentsFallback);
    if (g.frameNumber % 300 == 0)
        Log(">> renderer depth: z-tested draws by function never %llu less %llu equal %llu lequal %llu greater %llu notequal %llu gequal %llu always %llu; resolve depth clears %llu (last value %.3f)\n",
            (unsigned long long)g.depthFuncDraws[0], (unsigned long long)g.depthFuncDraws[1], (unsigned long long)g.depthFuncDraws[2],
            (unsigned long long)g.depthFuncDraws[3], (unsigned long long)g.depthFuncDraws[4], (unsigned long long)g.depthFuncDraws[5],
            (unsigned long long)g.depthFuncDraws[6], (unsigned long long)g.depthFuncDraws[7], (unsigned long long)g.depthClears, g.lastDepthClear);
}

void RendererStatus(char* buf, size_t n)
{
    if (g.disabled) snprintf(buf, n, "renderer off");
    else if (g.failed) snprintf(buf, n, "renderer failed - see log");
    else if (!g.ready) snprintf(buf, n, "renderer starting");
    else snprintf(buf, n, "Direct3D 12: %llu of %llu draws", (unsigned long long)g.drawn, (unsigned long long)g.draws);
}
