// Runs the Xenos -> HLSL translator over captured shaders and writes the HLSL next to them (local only).
// Build: g++ -std=c++17 -O1 -I../../runtime translate_test.cpp ../../runtime/xenos_hlsl.cpp -o translate_test
// Usage: translate_test <shader folder> <output folder>
#include "xenos_hlsl.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>
namespace fs = std::filesystem;
int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: translate_test <shaders> <out>\n"); return 1; }
    fs::create_directories(argv[2]);
    int ok = 0, bad = 0;
    for (auto& e : fs::directory_iterator(argv[1]))
    {
        if (e.path().extension() != ".bin") continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::vector<unsigned char> b((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> w(b.size() / 4);
        for (size_t i = 0; i < w.size(); i++) w[i] = (b[4*i] << 24) | (b[4*i+1] << 16) | (b[4*i+2] << 8) | b[4*i+3];
        bool ps = e.path().filename().string().rfind("ps_", 0) == 0;
        XenosTranslation t = TranslateXenosShader(w.data(), (uint32_t)w.size(), ps);
        if (!t.ok) { bad++; printf("FAIL %s: %s\n", e.path().filename().string().c_str(), t.error.c_str()); continue; }
        ok++;
        std::ofstream(fs::path(argv[2]) / (e.path().stem().string() + ".hlsl")) << t.hlsl;
    }
    printf("translated %d, failed %d\n", ok, bad);
    return bad ? 2 : 0;
}
