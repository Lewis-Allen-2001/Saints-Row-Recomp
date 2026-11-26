// Direct3D 12 renderer for the virtual Xenos GPU (step 6c, first version). Our own code.
//
// What it does now:
//  - one 1280x720 colour target (+ depth); every colour draw goes there; shown in the window at each swap
//  - per draw: translated vertex/pixel shaders (xenos_hlsl.cpp), pipeline state cache, constants uploaded
//    from the GPU registers, vertex buffers copied to an upload buffer (the fetch constants are pointed at
//    the copies so the shaders' vertex pulling reads them), index buffers copied with byte swapping,
//    triangle fans / quads converted to lists, rectangle lists expanded by a geometry shader,
//    textures decoded (video.cpp) and cached
// Not yet: render targets other than the main one, resolves (EDRAM copies), texture swizzles/sign,
// multisampling, scissor, stencil, point sprites.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "runtime.h"
#include "renderer.h"
#include "video.h"
#include "xenos_hlsl.h"

void* GetGameWindowHandle();                                           // video.cpp
bool DecodeTexture(const TexInfo& t, std::vector<uint32_t>& out);      // video.cpp

namespace {

constexpr UINT kWidth = 1280, kHeight = 720, kFrames = 2;
constexpr UINT64 kUploadSize = 96ull << 20;                // per frame in flight
constexpr UINT kDescriptorsPerFrame = 200000;
constexpr UINT kTableSize = 42;                            // t0 .. t41
constexpr UINT kStaticTextureSlots = 32;

inline uint32_t PhysAddr(uint32_t p) { return 0xA0000000u + (p & 0x1FFFFFFFu); }
inline UINT64 AlignUp(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }
inline float RegF(const uint32_t* regs, uint32_t i) { float f; memcpy(&f, &regs[i], 4); return f; }

struct Shader
{
    bool ok = false;
    ID3DBlob* blob = nullptr;
    XenosTranslation info;
};

struct Texture { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE srv{}; uint32_t lastUsed = 0; };

struct State
{
    bool disabled = false, failed = false, ready = false;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swap = nullptr;
    ID3D12Resource* backBuffers[2] = {};
    ID3D12Resource* scene = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;               // [0] scene
    ID3D12DescriptorHeap* dsvHeap = nullptr;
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
        std::vector<ID3D12Resource*> tempUploads;          // texture uploads, released when this frame is reused
    } frames[kFrames];
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceCounter = 0;
    UINT frame = 0;
    uint32_t frameNumber = 0;
    std::unordered_map<uint64_t, Shader> shaders;           // hash (+1 for pixel) -> compiled shader
    std::unordered_map<uint64_t, ID3D12PipelineState*> psos;
    std::unordered_map<uint64_t, Texture> textures;
    D3D12_CPU_DESCRIPTOR_HANDLE nullSrv2D{}, nullSrv3D{}, nullSrvCube{}, nullBuffer{};
    // statistics for the window title
    uint64_t draws = 0, drawn = 0, skipped = 0;
    uint32_t skipReasons[8] = {};
    // depth diagnostics: z-tested draws per comparison function, and resolve depth clears
    uint64_t depthFuncDraws[8] = {};
    uint64_t depthClears = 0; float lastDepthClear = 1.0f;
} g;

void Fail(const char* what, HRESULT hr)
{
    Log("!! renderer: %s failed (0x%08lX) - falling back to the texture viewer\n", what, (unsigned long)hr);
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

    // scene colour + depth
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = kWidth; rd.Height = kHeight; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cc{}; cc.Format = rd.Format;
    if (FAILED(hr = g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cc, IID_PPV_ARGS(&g.scene)))) { Fail("scene target", hr); return false; }
    rd.Format = DXGI_FORMAT_D32_FLOAT; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dc{}; dc.Format = rd.Format; dc.DepthStencil.Depth = 1.0f;
    if (FAILED(hr = g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc, IID_PPV_ARGS(&g.depth)))) { Fail("depth target", hr); return false; }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtvHeap));
    g.dev->CreateRenderTargetView(g.scene, nullptr, g.rtvHeap->GetCPUDescriptorHandleForHeapStart());
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.dsvHeap));
    g.dev->CreateDepthStencilView(g.depth, nullptr, g.dsvHeap->GetCPUDescriptorHandleForHeapStart());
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
    D3D12_ROOT_PARAMETER rp[6] = {};
    for (int i = 0; i < 5; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; }
    rp[0].Descriptor.ShaderRegister = 0; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rp[1].Descriptor.ShaderRegister = 0; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[2].Descriptor.ShaderRegister = 1;
    rp[3].Descriptor.ShaderRegister = 2;
    rp[4].Descriptor.ShaderRegister = 3;
    D3D12_DESCRIPTOR_RANGE range{}; range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = kTableSize; range.BaseShaderRegister = 0;
    rp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[5].DescriptorTable.NumDescriptorRanges = 1; rp[5].DescriptorTable.pDescriptorRanges = &range;
    D3D12_STATIC_SAMPLER_DESC ss[kStaticTextureSlots] = {};
    for (UINT i = 0; i < kStaticTextureSlots; i++)
    {
        ss[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[i].AddressU = ss[i].AddressV = ss[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss[i].MaxLOD = D3D12_FLOAT32_MAX; ss[i].ShaderRegister = i; ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC rs{}; rs.NumParameters = 6; rs.pParameters = rp; rs.NumStaticSamplers = kStaticTextureSlots; rs.pStaticSamplers = ss;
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

    // start the first frame
    float black[4] = { 0, 0, 0, 1 };
    g.list->ClearRenderTargetView(g.rtvHeap->GetCPUDescriptorHandleForHeapStart(), black, 0, nullptr);
    g.list->ClearDepthStencilView(g.dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    Log("   renderer: Direct3D 12 started (%ux%u)\n", kWidth, kHeight);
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

Shader* GetShader(XeShaderCode code, bool pixel)
{
    uint64_t key = code.hash ^ (pixel ? 0x9E3779B97F4A7C15ull : 0);
    auto it = g.shaders.find(key);
    if (it != g.shaders.end()) return it->second.ok ? &it->second : nullptr;
    Shader& s = g.shaders[key];
    if (!code.words) return nullptr;
    s.info = TranslateXenosShader(code.words->data(), (uint32_t)code.words->size(), pixel);
    if (!s.info.ok) { Log("!! renderer: shader %016llX: %s\n", (unsigned long long)code.hash, s.info.error.c_str()); return nullptr; }
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(s.info.hlsl.data(), s.info.hlsl.size(), "xenos", nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &s.blob, &err);
    if (FAILED(hr))
    {
        Log("!! renderer: shader %016llX does not compile: %s\n", (unsigned long long)code.hash, err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return nullptr;
    }
    s.ok = true;
    return &s;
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
                            bool rect, uint32_t blend, uint32_t depthCtl, uint32_t colorMask)
{
    uint64_t key = vsHash * 0x100000001B3ull ^ psHash ^ ((uint64_t)topo << 56) ^ ((uint64_t)rect << 60)
                 ^ ((uint64_t)blend * 0x9E3779B1ull) ^ ((uint64_t)depthCtl << 32) ^ ((uint64_t)(colorMask & 0xF) << 52);
    auto it = g.psos.find(key);
    if (it != g.psos.end()) return it->second;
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
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;              // first version: no culling
    d.RasterizerState.DepthClipEnable = TRUE;
    bool zEnable = (depthCtl >> 1) & 1, zWrite = (depthCtl >> 2) & 1;
    static const D3D12_COMPARISON_FUNC kCmp[8] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
        D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
        D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
    d.DepthStencilState.DepthEnable = zEnable;
    d.DepthStencilState.DepthWriteMask = zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = kCmp[(depthCtl >> 4) & 7];
    d.PrimitiveTopologyType = topo;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr))
    {
        static int s_logs = 0;
        if (s_logs++ < 10) Log("!! renderer: pipeline state for vs %016llX ps %016llX failed (0x%08lX)\n",
                               (unsigned long long)vsHash, (unsigned long long)psHash, (unsigned long)hr);
        pso = nullptr;
    }
    g.psos[key] = pso;
    return pso;
}

// Texture for a fetch slot (decoded + uploaded once, then cached).
D3D12_CPU_DESCRIPTOR_HANDLE GetTexture(const uint32_t* regs, uint32_t slot, uint32_t dim)
{
    D3D12_CPU_DESCRIPTOR_HANDLE fallback = dim == 2 ? g.nullSrv3D : dim == 3 ? g.nullSrvCube : g.nullSrv2D;
    if (dim > 1) return fallback;                                   // 3D / cube textures: not yet
    const uint32_t* f = &regs[0x4800 + slot * 6];
    if ((f[0] & 3) != 2) return fallback;
    TexInfo t{};
    t.slot = slot; t.tiled = (f[0] >> 31) != 0; t.pitch = ((f[0] >> 22) & 0x1FF) * 32;
    t.format = f[1] & 0x3F; t.endian = (f[1] >> 6) & 3; t.address = f[1] & 0xFFFFF000u;
    t.width = (f[2] & 0x1FFF) + 1; t.height = ((f[2] >> 13) & 0x1FFF) + 1;
    if (!t.address || t.width > 4096 || t.height > 4096) return fallback;
    uint64_t key = (uint64_t)t.address << 32 ^ (uint64_t)t.format << 26 ^ (uint64_t)t.width << 13 ^ t.height ^ (uint64_t)t.pitch << 40;
    auto it = g.textures.find(key);
    if (it != g.textures.end()) { it->second.lastUsed = g.frameNumber; return it->second.srv; }

    std::vector<uint32_t> pixels;
    if (!DecodeTexture(t, pixels)) { g.textures[key] = Texture{ nullptr, g.nullSrv2D, g.frameNumber }; return g.nullSrv2D; }
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = t.width; rd.Height = t.height; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1;
    Texture tex;
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex.res))))
        return fallback;
    // the texture's swizzle (fetch dword 3, bits 1-12): 3 bits per output channel, 0-3 = source channel, 4 = 0, 5 = 1
    uint32_t swz = (f[3] >> 1) & 0xFFF;
    if (swz != 0x688)
        for (uint32_t& px : pixels)
        {
            uint8_t srcc[4] = { (uint8_t)(px >> 16), (uint8_t)(px >> 8), (uint8_t)px, (uint8_t)(px >> 24) };   // R G B A
            uint8_t o[4];
            for (int c = 0; c < 4; c++) { uint32_t sel = (swz >> (3 * c)) & 7; o[c] = sel < 4 ? srcc[sel] : sel == 5 ? 255 : 0; }
            px = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
        }
    // upload through a temporary buffer of its own (released when this frame's buffers are reused)
    UINT64 rowPitch = AlignUp((UINT64)t.width * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = rowPitch * t.height; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* tmp = nullptr;
    if (FAILED(g.dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tmp))))
    { tex.res->Release(); return fallback; }
    uint8_t* dst = nullptr; D3D12_RANGE none{ 0, 0 };
    tmp->Map(0, &none, (void**)&dst);
    for (uint32_t y = 0; y < t.height; y++) memcpy(dst + y * rowPitch, &pixels[(size_t)y * t.width], (size_t)t.width * 4);
    tmp->Unmap(0, nullptr);
    g.frames[g.frame].tempUploads.push_back(tmp);
    D3D12_TEXTURE_COPY_LOCATION src{}, dstLoc{};
    src.pResource = tmp; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = 0;
    src.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, t.width, t.height, 1, (UINT)rowPitch };
    dstLoc.pResource = tex.res; dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstLoc.SubresourceIndex = 0;
    g.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b = Transition(tex.res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    tex.srv = CpuSrv();
    g.dev->CreateShaderResourceView(tex.res, nullptr, tex.srv);
    tex.lastUsed = g.frameNumber;
    g.textures[key] = tex;
    return tex.srv;
}

void Skip(int reason) { g.skipped++; if (reason >= 0 && reason < 8) g.skipReasons[reason]++; }

// Xenos 24-bit float depth (20e4: 4-bit exponent, bias 15, 20-bit mantissa, no sign) -> float
float Float20e4ToFloat(uint32_t v)
{
    uint32_t e = (v >> 20) & 0xF, m = v & 0xFFFFF;
    if (!e) return (float)m / (float)(1u << 20) * ldexpf(1.0f, -14);
    return (1.0f + (float)m / (float)(1u << 20)) * ldexpf(1.0f, (int)e - 15);
}

// A resolve (RB_MODECONTROL copy mode). The copy itself is not done yet; its depth clear is applied
// (games commonly clear depth to 0 for "reversed" depth, which our fixed clear to 1.0 would break).
// Colour clears are not applied: the frame's last resolve often clears colour right before the swap.
void Resolve(const uint32_t* regs)
{
    uint32_t copyCtl = regs[0x2318];
    {   // diagnostics: the first distinct resolve settings
        static uint64_t seen[16]; static int nSeen = 0;
        uint64_t sig = (uint64_t)copyCtl << 32 ^ regs[0x231D] ^ ((uint64_t)regs[0x2002] << 7) ^ ((uint64_t)regs[0x231B] << 17);
        bool known = false; for (int i = 0; i < nSeen; i++) known |= seen[i] == sig;
        if (!known && nSeen < 16)
        {
            seen[nSeen++] = sig;
            Log(">> renderer resolve: RB_COPY_CONTROL %08X (clear colour %u depth %u, command %u, source %u) RB_DEPTH_CLEAR %08X RB_COLOR_CLEAR %08X "
                "RB_DEPTH_INFO %08X RB_COLOR_INFO %08X RB_COPY_DEST_INFO %08X RB_COPY_DEST_BASE %08X RB_SURFACE_INFO %08X\n",
                copyCtl, (copyCtl >> 8) & 1, (copyCtl >> 9) & 1, (copyCtl >> 20) & 3, copyCtl & 7, regs[0x231D], regs[0x231E],
                regs[0x2002], regs[0x2001], regs[0x231B], regs[0x2319], regs[0x2000]);
        }
    }
    if (copyCtl & (1u << 9))
    {
        uint32_t raw = regs[0x231D] >> 8;                                  // depth in the upper 24 bits
        bool floatDepth = (regs[0x2002] >> 16) & 1;                      // RB_DEPTH_INFO depth_format
        float d = floatDepth ? Float20e4ToFloat(raw) : (float)raw / (float)0xFFFFFF;
        if (d < 0.0f) d = 0.0f; if (d > 1.0f) d = 1.0f;
        g.list->ClearDepthStencilView(g.dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, d, 0, 0, nullptr);
        g.depthClears++; g.lastDepthClear = d;
    }
}

} // namespace

bool RendererEnabled() { return !g.disabled && !g.failed; }
void RendererSetDisabled() { g.disabled = true; }

void RendererDraw(const uint32_t* regs, const XeDraw& draw, XeShaderCode vsCode, XeShaderCode psCode)
{
    if (g.disabled || g.failed) return;
    if (!g.ready && !Init()) return;
    g.draws++;
    auto& fr = g.frames[g.frame];

    // EDRAM mode (RB_MODECONTROL): 4 = colour + depth, 5 = depth only, 6 = copy (resolve). Resolves are not done yet.
    uint32_t mode = regs[0x2208] & 7;
    if (mode == 6) { Resolve(regs); Skip(0); return; }
    if (mode == 0) { Skip(0); return; }
    Shader* vs = GetShader(vsCode, false);
    Shader* ps = GetShader(psCode, true);
    if (!vs || !ps) { Skip(1); return; }

    // primitive type -> topology (+ index conversion for fans / quads)
    uint32_t prim = draw.primType;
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
            if (!Alloc(bytes + 16, 16, off)) { Skip(4); return; }
            memcpy(fr.cpu + off, GPtr(PhysAddr(addr)), bytes);
            fr.vertexCopies[key] = off;
        }
        fetch[slot * 2] = (uint32_t)off | (d0 & 3);                 // offset inside this frame's upload buffer
    }

    // ---- constants ----
    UINT64 cVs, cPs, cBool, cFetch, cSys;
    if (!Alloc(4096, 256, cVs) || !Alloc(4096, 256, cPs) || !Alloc(256, 256, cBool) || !Alloc(768, 256, cFetch) || !Alloc(256, 256, cSys)) { Skip(4); return; }
    memcpy(fr.cpu + cVs, &regs[0x4000], 4096);
    memcpy(fr.cpu + cPs, &regs[0x4400], 4096);
    memcpy(fr.cpu + cBool, &regs[0x4900], 40 * 4);
    memcpy(fr.cpu + cFetch, fetch, sizeof(fetch));
    {
        // viewport: Xenos screen = ndc * scale + offset (when enabled in PA_CL_VTE_CNTL); map to our target's NDC
        uint32_t vte = regs[0x2206];
        float xs = (vte & 1) ? RegF(regs, 0x210F) : 1.0f, xo = (vte & 2) ? RegF(regs, 0x2110) : 0.0f;
        float ys = (vte & 4) ? RegF(regs, 0x2111) : 1.0f, yo = (vte & 8) ? RegF(regs, 0x2112) : 0.0f;
        float zs = (vte & 16) ? RegF(regs, 0x2113) : 1.0f, zo = (vte & 32) ? RegF(regs, 0x2114) : 0.0f;
        float hw = kWidth * 0.5f, hh = kHeight * 0.5f;
        float sys[16] = { xs / hw, -ys / hh, zs, 1.0f,
                          xo / hw - 1.0f, 1.0f - yo / hh, zo, 0.0f };
        uint32_t colorCtl = regs[0x2202];
        uint32_t flags[4] = { (colorCtl & 7) | (((colorCtl >> 3) & 1) << 3), 0, 0, 0 };
        memcpy(&sys[8], flags, 16);
        sys[12] = RegF(regs, 0x210E);                                // RB_ALPHA_REF
        memcpy(fr.cpu + cSys, sys, sizeof(sys));
    }

    // ---- descriptors: t0 vertex data, t1..t32 textures, t40/t41 constants for relative reads ----
    if (fr.descUsed + kTableSize > kDescriptorsPerFrame) { Skip(5); return; }
    UINT base = g.frame * kDescriptorsPerFrame + fr.descUsed;
    fr.descUsed += kTableSize;
    D3D12_CPU_DESCRIPTOR_HANDLE tbl = g.srvHeap->GetCPUDescriptorHandleForHeapStart(); tbl.ptr += (SIZE_T)base * g.srvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE tblGpu = g.srvHeap->GetGPUDescriptorHandleForHeapStart(); tblGpu.ptr += (UINT64)base * g.srvInc;
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = tbl; h.ptr += (SIZE_T)i * g.srvInc; return h; };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{}; v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.Buffer.FirstElement = 0; v.Buffer.NumElements = (UINT)(kUploadSize / 4); v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        g.dev->CreateShaderResourceView(fr.upload, &v, at(0));
        v.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE; v.Buffer.NumElements = 256;
        v.Buffer.FirstElement = cVs / 16; g.dev->CreateShaderResourceView(fr.upload, &v, at(40));
        v.Buffer.FirstElement = cPs / 16; g.dev->CreateShaderResourceView(fr.upload, &v, at(41));
    }
    for (UINT slot = 0; slot < 32; slot++)
    {
        uint32_t used = (vs->info.textureMask | ps->info.textureMask) & (1u << slot);
        uint32_t dim = (ps->info.textureMask & (1u << slot)) ? ps->info.textureDim[slot] : vs->info.textureDim[slot];
        D3D12_CPU_DESCRIPTOR_HANDLE s = used ? GetTexture(regs, slot, dim) : g.nullSrv2D;
        g.dev->CopyDescriptorsSimple(1, at(1 + slot), s, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    for (UINT i = 33; i < 40; i++) g.dev->CopyDescriptorsSimple(1, at(i), g.nullBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // ---- pipeline + draw ----
    uint32_t colorMask = mode == 5 ? 0 : (regs[0x2104] & 0xF);
    if ((regs[0x2200] >> 1) & 1) g.depthFuncDraws[(regs[0x2200] >> 4) & 7]++;
    ID3D12PipelineState* pso = GetPso(vs, ps, vsCode.hash, psCode.hash, topoType, rect, regs[0x2201], regs[0x2200], colorMask);
    if (!pso) { Skip(6); return; }
    ID3D12DescriptorHeap* heaps[] = { g.srvHeap };
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetGraphicsRootSignature(g.root);
    g.list->SetGraphicsRootConstantBufferView(0, fr.gpu + cVs);
    g.list->SetGraphicsRootConstantBufferView(1, fr.gpu + cPs);
    g.list->SetGraphicsRootConstantBufferView(2, fr.gpu + cBool);
    g.list->SetGraphicsRootConstantBufferView(3, fr.gpu + cFetch);
    g.list->SetGraphicsRootConstantBufferView(4, fr.gpu + cSys);
    g.list->SetGraphicsRootDescriptorTable(5, tblGpu);
    g.list->SetPipelineState(pso);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart(), dsv = g.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    D3D12_VIEWPORT vp{ 0, 0, (float)kWidth, (float)kHeight, 0.0f, 1.0f };
    D3D12_RECT sc{ 0, 0, (LONG)kWidth, (LONG)kHeight };
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    float bf[4] = { RegF(regs, 0x2105), RegF(regs, 0x2106), RegF(regs, 0x2107), RegF(regs, 0x2108) };
    g.list->OMSetBlendFactor(bf);
    g.list->IASetPrimitiveTopology(topo);
    D3D12_INDEX_BUFFER_VIEW ibv{ fr.gpu + ibOff, (UINT)(idx.size() * 4), DXGI_FORMAT_R32_UINT };
    g.list->IASetIndexBuffer(&ibv);
    g.list->DrawIndexedInstanced((UINT)idx.size(), 1, 0, 0, 0);
    g.drawn++;
}

void RendererSwap()
{
    if (!g.ready || g.failed) return;
    auto& fr = g.frames[g.frame];
    UINT bb = g.swap->GetCurrentBackBufferIndex();
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(g.scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(g.backBuffers[bb], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST) };
    g.list->ResourceBarrier(2, b);
    g.list->CopyResource(g.backBuffers[bb], g.scene);
    D3D12_RESOURCE_BARRIER b2[2] = {
        Transition(g.scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        Transition(g.backBuffers[bb], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT) };
    g.list->ResourceBarrier(2, b2);
    HRESULT hr = g.list->Close();
    if (FAILED(hr)) { Fail("command list Close", hr); return; }
    ID3D12CommandList* lists[] = { g.list };
    g.queue->ExecuteCommandLists(1, lists);
    hr = g.swap->Present(0, 0);
    if (FAILED(hr)) { Fail("Present", hr); return; }
    fr.fenceValue = ++g.fenceCounter;
    g.queue->Signal(g.fence, fr.fenceValue);

    // next frame: wait until the GPU has finished with its buffers
    g.frame = (g.frame + 1) % kFrames;
    g.frameNumber++;
    auto& nf = g.frames[g.frame];
    if (g.fence->GetCompletedValue() < nf.fenceValue)
    {
        g.fence->SetEventOnCompletion(nf.fenceValue, g.fenceEvent);
        WaitForSingleObject(g.fenceEvent, 2000);
    }
    nf.used = 0; nf.descUsed = 0; nf.vertexCopies.clear();
    for (ID3D12Resource* r : nf.tempUploads) r->Release();
    nf.tempUploads.clear();
    nf.alloc->Reset();
    g.list->Reset(nf.alloc, nullptr);
    float black[4] = { 0, 0, 0, 1 };
    g.list->ClearRenderTargetView(g.rtvHeap->GetCPUDescriptorHandleForHeapStart(), black, 0, nullptr);
    // Start-of-frame depth clear: the game's last resolve clear if it gave one, otherwise whatever suits the
    // comparisons it uses ("reversed" depth: mostly GREATER/GEQUAL -> clear to 0).
    float startDepth = g.lastDepthClear;
    if (!g.depthClears)
    {
        uint64_t reversed = g.depthFuncDraws[4] + g.depthFuncDraws[6], normal = g.depthFuncDraws[1] + g.depthFuncDraws[3];
        startDepth = reversed > normal ? 0.0f : 1.0f;
    }
    g.list->ClearDepthStencilView(g.dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, startDepth, 0, 0, nullptr);

    // log a short report now and then
    if (g.frameNumber == 1 || g.frameNumber % 300 == 0)
        Log(">> renderer: frame %u, draws %llu, drawn %llu, skipped %llu (resolve %u, shader %u, primitive %u, immediate %u, buffer full %u, descriptors %u, pipeline %u), %zu shaders, %zu pipelines, %zu textures\n",
            g.frameNumber, (unsigned long long)g.draws, (unsigned long long)g.drawn, (unsigned long long)g.skipped,
            g.skipReasons[0], g.skipReasons[1], g.skipReasons[2], g.skipReasons[3], g.skipReasons[4], g.skipReasons[5], g.skipReasons[6],
            g.shaders.size(), g.psos.size(), g.textures.size());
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
