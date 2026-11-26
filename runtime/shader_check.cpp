// --shader-check: translate every captured shader (shaders\*.bin) to HLSL and compile it with the
// Windows shader compiler (d3dcompiler_47.dll). Failures are written to shaders_hlsl\ (HLSL + error)
// so the translator can be fixed before the renderer uses it.
#include <windows.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "runtime.h"
#include "xenos_hlsl.h"

// D3DCompile inside structured exception handling: a crash in the compiler on one shader is reported
// as a failure for that shader instead of ending the check. (No C++ objects here, so __try is allowed.)
static HRESULT SafeCompile(const std::string* hlsl, const char* name, bool ps, ID3DBlob** code, ID3DBlob** err, bool* crashed)
{
    *crashed = false;
    __try
    {
        return D3DCompile(hlsl->data(), hlsl->size(), name, nullptr, nullptr, "main",
                          ps ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, code, err);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crashed = true;
        return E_FAIL;
    }
}

int RunShaderCheck()
{
    namespace fs = std::filesystem;
    int total = 0, ok = 0, failTranslate = 0, failCompile = 0, logged = 0;
    fs::create_directories("shaders_hlsl");
    if (!fs::exists("shaders")) { Log("!! shader check: no shaders folder - run the game once first\n"); return 1; }
    for (auto& e : fs::directory_iterator("shaders"))
    {
        if (e.path().extension() != ".bin") continue;
        total++;
        std::ifstream f(e.path(), std::ios::binary);
        std::vector<unsigned char> b((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> w(b.size() / 4);
        for (size_t i = 0; i < w.size(); i++) w[i] = (b[4 * i] << 24) | (b[4 * i + 1] << 16) | (b[4 * i + 2] << 8) | b[4 * i + 3];
        std::string name = e.path().stem().string();
        bool ps = name.rfind("ps_", 0) == 0;
        XenosTranslation t = TranslateXenosShader(w.data(), (uint32_t)w.size(), ps);
        if (!t.ok)
        {
            failTranslate++;
            std::ofstream("shaders_hlsl\\" + name + ".error.txt") << "translation failed: " << t.error << "\n";
            if (logged++ < 15) Log("!! shader %s: translation failed: %s\n", name.c_str(), t.error.c_str());
            continue;
        }
        Log("   checking %s (%u instructions)\n", name.c_str(), t.instructionCount);
        fflush(nullptr);
        ID3DBlob* code = nullptr; ID3DBlob* err = nullptr; bool crashed = false;
        HRESULT hr = SafeCompile(&t.hlsl, name.c_str(), ps, &code, &err, &crashed);
        if (FAILED(hr))
        {
            failCompile++;
            std::string msg = crashed ? "the shader compiler crashed on this shader"
                            : err ? std::string((const char*)err->GetBufferPointer(), err->GetBufferSize()) : "no message";
            std::ofstream("shaders_hlsl\\" + name + ".hlsl") << t.hlsl;
            std::ofstream("shaders_hlsl\\" + name + ".error.txt") << msg;
            if (logged++ < 15) Log("!! shader %s: compile failed: %s\n", name.c_str(), msg.substr(0, msg.find('\n')).c_str());
        }
        else ok++;
        if (code) code->Release();
        if (err) err->Release();
    }
    Log(">> shader check: %d shaders, %d compiled OK, %d failed to translate, %d failed to compile\n",
        total, ok, failTranslate, failCompile);
    return (failTranslate || failCompile) ? 2 : 0;
}
