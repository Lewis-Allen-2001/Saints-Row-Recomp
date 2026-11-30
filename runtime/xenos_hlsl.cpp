// Xenos (Xbox 360 GPU) shader microcode -> HLSL (Shader Model 5) translator.
// Our own code. Format reference: Xenia's src/xenia/gpu/ucode.h (BSD licence, https://xenia.jp).
//
// Model: every invocation runs the shader as straight-line code.
//   float4 r[128]  temporaries         float ps      previous scalar result
//   bool p0        predicate           int a0, aL    address / loop registers
// Constants come from constant buffers (b0 float, b1 bool/loop, b2 fetch, b3 system values).
// Vertex fetch reads guest memory directly from a ByteAddressBuffer (t0) and decodes the format in the
// shader ("vertex pulling"); textures are bound per fetch slot (t1 + slot, s0 + slot).
#include "xenos_hlsl.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

// ---------------- formatting helpers ----------------
std::string Fmt(const char* f, ...)
{
    char buf[512];
    va_list a; va_start(a, f); vsnprintf(buf, sizeof(buf), f, a); va_end(a);
    return buf;
}
const char kComp[4] = { 'x', 'y', 'z', 'w' };
std::string MaskStr(uint32_t m) { std::string s; for (int i = 0; i < 4; i++) if (m & (1u << i)) s += kComp[i]; return s; }

struct Cf { uint32_t op, addr, count, seq, boolAddr, cond; };   // decoded control-flow instruction

class Translator
{
public:
    Translator(const uint32_t* w, uint32_t n, bool ps, const XenosOptions& o) : w_(w), n_(n), ps_(ps), opt_(o) {}
    XenosTranslation Run();

private:
    const uint32_t* w_; uint32_t n_; bool ps_; XenosOptions opt_; uint32_t traceK_ = 0;
    void Trace(uint32_t id, const std::string& v) { if (opt_.trace && ps_) Line(Fmt("XeTrace(%uu, %s);", id, v.c_str())); }
    bool usesRelConstBuffer_ = false;
    XenosTranslation out_;
    std::string body_;
    int indent_ = 2;
    // last full vertex fetch (vfetch_mini reuses its constant and stride)
    uint32_t lastVfConst_ = 0, lastVfStride_ = 0; std::string lastVfIndex_;

    void Line(const std::string& s) { body_.append(indent_ * 2, ' '); body_ += s; body_ += '\n'; }
    bool ParseCf(std::vector<Cf>& cfs, std::string& err);
    void EmitExec(const Cf& cf);
    void EmitAlu(const uint32_t* i);
    void EmitVertexFetch(const uint32_t* i);
    void EmitTextureFetch(const uint32_t* i, bool weights = false);
    std::string AluSrc(const uint32_t* i, int n);                 // src n (1..3) as float4 expression
    std::string ConstIndex(uint32_t reg, bool addressed, bool a0rel);
    std::string ConstRead(uint32_t reg, bool addressed, bool a0rel);
    std::string Dest(uint32_t reg, bool relative) { return relative ? Fmt("r[(%u + aL) & 127]", reg) : Fmt("r[%u]", reg); }
    void WriteExport(uint32_t reg, uint32_t mask, const std::string& value);
};

bool Translator::ParseCf(std::vector<Cf>& cfs, std::string& err)
{
    for (uint32_t i = 0; i + 2 < n_; i += 3)
    {
        uint64_t pair[2] = { w_[i] | (uint64_t(w_[i + 1] & 0xFFFF) << 32),
                             (w_[i + 1] >> 16) | (uint64_t(w_[i + 2]) << 16) };
        for (uint64_t c : pair)
        {
            Cf cf{};
            cf.op = uint32_t(c >> 44) & 0xF;
            cf.addr = uint32_t(c) & 0xFFF;
            cf.count = uint32_t(c >> 12) & 7;
            cf.seq = uint32_t(c >> 16) & 0xFFF;
            cf.boolAddr = uint32_t(c >> 34) & 0xFF;                       // cexec: bool constant index
            cf.cond = uint32_t(c >> 42) & 1;                              // condition bit
            switch (cf.op)
            {
            case 0: case 12: case 15: break;                              // nop, alloc, mark
            case 1: case 2: case 3: case 4: case 5: case 6: case 13: case 14:
                cfs.push_back(cf);
                if (cf.op == 2) return true;                              // exece: end of program
                break;
            default:
                err = Fmt("unsupported control flow opcode %u (loops/calls/jumps not implemented yet)", cf.op);
                return false;
            }
        }
        if (i / 3 * 2 + 2 > 512) break;
    }
    err = "no end of program found";
    return false;
}

void Translator::EmitExec(const Cf& cf)
{
    // Conditions: cexec(e) on a bool constant, cexecp(e)/cexecpc(e) on the predicate.
    bool conditional = cf.op != 1 && cf.op != 2;
    bool endsProgram = cf.op == 2 || cf.op == 4 || cf.op == 6 || cf.op == 14;
    // 13/14 (Xenia's kCondExecPredClean) are cexec on a BOOL CONSTANT, not on the predicate (see Xenia ucode.h);
    // treating them as predicated skipped whole lighting / shadow sections in the character shaders.
    if (cf.op == 3 || cf.op == 4 || cf.op == 13 || cf.op == 14)
        Line(Fmt("if (XeBool(%u) == %s) {", cf.boolAddr, cf.cond ? "true" : "false"));
    else if (conditional)
        Line(Fmt("if (p0 == %s) {", cf.cond ? "true" : "false"));
    if (conditional) indent_++;
    for (uint32_t k = 0; k < cf.count; k++)
    {
        uint32_t idx = cf.addr + k;
        if (idx * 3 + 2 >= n_) { Line("// instruction outside the shader"); break; }
        const uint32_t* ins = w_ + idx * 3;
        out_.instructionCount++;
        traceK_ = out_.instructionCount - 1;
        if (opt_.trace) Line(Fmt("// [%u]", traceK_));
        if ((cf.seq >> (2 * k)) & 1)
        {
            uint32_t fop = ins[0] & 0x1F;
            if (fop == 0) EmitVertexFetch(ins);
            else if (fop == 1) EmitTextureFetch(ins);
            else if (fop == 19) EmitTextureFetch(ins, true);          // getWeights: bilinear lerp factors (shadow PCF)
            else Line(Fmt("// fetch opcode %u (texture LOD/gradient query) not translated", fop));
        }
        else EmitAlu(ins);
    }
    // A conditional end ends the program only if its condition held (we are inside the if).
    if (endsProgram && cf.op != 2) Line("break;");
    if (conditional) { indent_--; Line("}"); }
}

std::string Translator::ConstIndex(uint32_t reg, bool addressed, bool a0rel)
{
    if (!addressed) return Fmt("%u", reg);
    const char* r = a0rel ? "a0" : "aL";
    if (opt_.relativeConstMode == 1) return Fmt("uint(%u + %s) & 255u", reg, r);
    return Fmt("(%u + %s) & 255", reg, r);
}
std::string Translator::ConstRead(uint32_t reg, bool addressed, bool a0rel)
{
    if (addressed && opt_.relativeConstMode == 2)
    {
        usesRelConstBuffer_ = true;
        return Fmt("xe_cfloat.Load(uint(%u + %s) & 255u)", reg, a0rel ? "a0" : "aL");
    }
    return "c[" + ConstIndex(reg, addressed, a0rel) + "]";
}

std::string Translator::AluSrc(const uint32_t* i, int n)
{
    uint32_t w1 = i[1], w2 = i[2];
    uint32_t reg = (w2 >> (8 * (3 - n))) & 0xFF;                       // src1 bits 16-23, src2 8-15, src3 0-7
    uint32_t swz = (w1 >> (8 * (3 - n))) & 0xFF;
    bool neg = (w1 >> (24 + (3 - n))) & 1;                              // src1 negate bit 26, src2 25, src3 24
    bool isTemp = (w2 >> (24 + 5 + (3 - n))) & 1;                       // src1 sel bit 31, src2 30, src3 29
    std::string base;
    bool absv;
    if (isTemp)
    {
        base = Dest(reg & 0x3F, (reg & 0x40) != 0);
        absv = (reg & 0x80) != 0;
    }
    else
    {
        bool src1Temp = (w2 >> 31) & 1, src2Temp = (w2 >> 30) & 1;
        bool rel0 = (w1 >> 31) & 1, rel1 = (w1 >> 30) & 1, a0rel = (w1 >> 29) & 1;
        bool addressed = n == 1 ? rel0 : n == 2 ? (src1Temp ? rel0 : rel1) : ((src1Temp && src2Temp) ? rel0 : rel1);
        base = ConstRead(reg, addressed, a0rel);
        absv = (i[0] >> 7) & 1;                                          // abs_constants
    }
    std::string sw = ".";
    for (int c = 0; c < 4; c++) sw += kComp[((swz >> (2 * c)) + c) & 3];
    std::string e = base + (sw == ".xyzw" ? "" : sw);
    if (absv) e = "abs(" + e + ")";
    if (neg) e = "-(" + e + ")";
    return e;
}

void Translator::WriteExport(uint32_t reg, uint32_t mask, const std::string& value)
{
    if (!mask) return;
    std::string m = MaskStr(mask);
    if (!ps_)
    {
        if (reg == 62) Line(Fmt("xe_pos.%s = (%s).%s;", m.c_str(), value.c_str(), m.c_str()));
        else if (reg < 16) Line(Fmt("xe_o[%u].%s = (%s).%s;", reg, m.c_str(), value.c_str(), m.c_str()));
        else { if (reg >= 32 && reg <= 37) out_.usesMemexport = true; Line(Fmt("// vertex export %u (point size / memexport) ignored", reg)); }
    }
    else
    {
        if (reg < 4) { out_.colorMask |= 1u << reg; Line(Fmt("xe_color[%u].%s = (%s).%s;", reg, m.c_str(), value.c_str(), m.c_str())); }
        else if (reg == 61) { if (mask & 1) { out_.writesDepth = true; Line(Fmt("xe_depth = (%s).x;", value.c_str())); } }
        else { if (reg >= 32 && reg <= 37) out_.usesMemexport = true; Line(Fmt("// pixel export %u (memexport) ignored", reg)); }
    }
}

void Translator::EmitAlu(const uint32_t* i)
{
    uint32_t w0 = i[0], w1 = i[1], w2 = i[2];
    uint32_t vDest = w0 & 0x3F, sDest = (w0 >> 8) & 0x3F;
    bool vRel = (w0 >> 6) & 1, sRel = (w0 >> 14) & 1, isExport = (w0 >> 15) & 1;
    uint32_t vMask = (w0 >> 16) & 0xF, sMask = (w0 >> 20) & 0xF;
    bool vClamp = (w0 >> 24) & 1, sClamp = (w0 >> 25) & 1;
    uint32_t sOp = (w0 >> 26) & 0x3F, vOp = (w2 >> 24) & 0x1F;
    bool predicated = (w1 >> 28) & 1, predCond = (w1 >> 27) & 1;

    // Is this the default "nothing" instruction (max r0, r0, r0 with no writes / retain_prev with no writes)?
    if (!vMask && !sMask && !isExport && vOp == 2 && sOp == 50) return;

    static const int kVecOperands[30] = { 2,2,2,2,2,2,2,2,1,1,1,3,3,3,3,2,2,3,2,1,2,2,2,2,2,2,2,2,2,2 };
    int vCount = vOp < 30 ? kVecOperands[vOp] : 2;

    if (predicated) { Line(Fmt("if (p0 == %s) {", predCond ? "true" : "false")); indent_++; }
    Line("{");
    indent_++;

    // ---- read every source before anything is written ----
    for (int n = 1; n <= vCount; n++) Line(Fmt("float4 s%d = %s;", n, AluSrc(i, n).c_str()));
    // Scalar operands: a = src3 swizzle component W, b = component X (or Z when the vector op uses src3).
    bool constOp = sOp >= 42 && sOp <= 47;
    if (constOp)
    {
        uint32_t swz = (w1 >> 0) & 0xFF, reg3 = w2 & 0xFF;
        bool neg = (w1 >> 24) & 1, absv = (w0 >> 7) & 1;
        bool src1Temp = (w2 >> 31) & 1, src2Temp = (w2 >> 30) & 1;
        bool rel0 = (w1 >> 31) & 1, rel1 = (w1 >> 30) & 1, a0rel = (w1 >> 29) & 1;
        bool addressed = (src1Temp && src2Temp) ? rel0 : rel1;
        uint32_t tempReg = (sOp & 1) | (((w2 >> 29) & 1) << 1) | (swz & 0x3C);
        std::string a = Fmt("%s.%c", ConstRead(reg3, addressed, a0rel).c_str(), kComp[((swz >> 6) + 3) & 3]);
        std::string b = Fmt("r[%u].%c", tempReg, kComp[(swz + 0) & 3]);
        if (absv) { a = "abs(" + a + ")"; b = "abs(" + b + ")"; }
        if (neg) { a = "-(" + a + ")"; b = "-(" + b + ")"; }
        Line(Fmt("float sa = %s, sb = %s;", a.c_str(), b.c_str()));
    }
    else
    {
        std::string s3 = vCount == 3 ? "s3" : AluSrc(i, 3);
        uint32_t swz = w1 & 0xFF;
        char ca = kComp[((swz >> 6) + 3) & 3];
        int bIdx = vCount == 3 ? 2 : 0;
        char cb = kComp[((swz >> (2 * bIdx)) + bIdx) & 3];
        // s3 already has the swizzle applied when it came from AluSrc, so index components directly
        if (vCount == 3) Line(Fmt("float sa = s3.w, sb = s3.%c;", kComp[bIdx]));
        else Line(Fmt("float4 s3v = %s; float sa = s3v.w, sb = s3v.%c;", s3.c_str(), kComp[bIdx]));
        (void)ca; (void)cb;
    }

    // ---- vector operation ----
    std::string v;
    switch (vOp)
    {
    case 0: v = "s1 + s2"; break;
    case 1: v = "XeMul4(s1, s2)"; break;
    case 2: v = "max(s1, s2)"; break;
    case 3: v = "min(s1, s2)"; break;
    case 4: v = "float4(s1 == s2)"; break;
    case 5: v = "float4(s1 > s2)"; break;
    case 6: v = "float4(s1 >= s2)"; break;
    case 7: v = "float4(s1 != s2)"; break;
    case 8: v = "frac(s1)"; break;
    case 9: v = "trunc(s1)"; break;
    case 10: v = "floor(s1)"; break;
    case 11: v = "XeMul4(s1, s2) + s3"; break;
    case 12: v = "(s1 == 0.0) ? s2 : s3"; break;
    case 13: v = "(s1 >= 0.0) ? s2 : s3"; break;
    case 14: v = "(s1 > 0.0) ? s2 : s3"; break;
    case 15: v = "XeDp4(s1, s2).xxxx"; break;
    case 16: v = "XeDp4(float4(s1.xyz, 0.0), float4(s2.xyz, 0.0)).xxxx"; break;
    case 17: v = "(XeMul(s1.x, s2.x) + XeMul(s1.y, s2.y) + s3.x).xxxx"; break;
    case 18: v = "XeCube(s1, s2)"; break;
    case 19: v = "max(max(s1.x, s1.y), max(s1.z, s1.w)).xxxx"; break;
    case 20: case 21: case 22: case 23:
    {
        const char* cmp = vOp == 20 ? "==" : vOp == 21 ? "!=" : vOp == 22 ? ">" : ">=";
        Line(Fmt("bool vp = s1.w %s 0.0 && s2.w == 0.0;", cmp));
        v = "vp ? float4(0.0, 0.0, 0.0, 0.0) : (s1.x + 1.0).xxxx";
        break;
    }
    case 24: case 25: case 26: case 27:
    {
        const char* cmp = vOp == 24 ? "==" : vOp == 25 ? ">" : vOp == 26 ? ">=" : "!=";
        Line(Fmt("bool vk = any(s1 %s s2);", cmp));
        if (ps_) Line("if (vk) discard;");
        v = "vk ? float4(1.0, 1.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0)";
        break;
    }
    case 28: v = "float4(1.0, XeMul(s1.y, s2.y), s1.z, s2.w)"; break;
    case 29: v = "max(s1, s2)"; break;
    default: v = "float4(0.0, 0.0, 0.0, 0.0)"; Line(Fmt("// unknown vector opcode %u", vOp)); break;
    }
    Line(Fmt("float4 vr = %s;", v.c_str()));
    if (vOp == 29) Line("int newA0 = (int)clamp(floor(s1.w + 0.5), -256.0, 255.0);");

    // ---- scalar operation ----
    std::string s;
    bool setsP0 = false;
    switch (sOp)
    {
    case 0: s = "sa + sb"; break;
    case 1: s = "sa + ps"; break;
    case 2: s = "XeMul(sa, sb)"; break;
    case 3: s = "XeMul(sa, ps)"; break;
    case 4: s = "(ps == -3.402823466e+38 || !isfinite(ps) || !isfinite(sb) || sb <= 0.0) ? -3.402823466e+38 : XeMul(sa, ps)"; break;
    case 5: s = "max(sa, sb)"; break;
    case 6: s = "min(sa, sb)"; break;
    case 7: s = "(sa == 0.0) ? 1.0 : 0.0"; break;
    case 8: s = "(sa > 0.0) ? 1.0 : 0.0"; break;
    case 9: s = "(sa >= 0.0) ? 1.0 : 0.0"; break;
    case 10: s = "(sa != 0.0) ? 1.0 : 0.0"; break;
    case 11: s = "frac(sa)"; break;
    case 12: s = "trunc(sa)"; break;
    case 13: s = "floor(sa)"; break;
    case 14: s = "(sa == 0.0) ? 1.0 : exp2(sa)"; break;
    case 15: s = "XeClampMax(sa == 1.0 ? 0.0 : log2(sa))"; break;
    case 16: s = "(sa == 1.0) ? 0.0 : log2(sa)"; break;
    case 17: s = "XeClampMax(sa == 1.0 ? 1.0 : 1.0 / sa)"; break;
    case 18: s = "XeClampZero(sa == 1.0 ? 1.0 : 1.0 / sa)"; break;
    case 19: s = "(sa == 1.0) ? 1.0 : 1.0 / sa"; break;
    case 20: s = "XeClampMax(sa == 1.0 ? 1.0 : rsqrt(sa))"; break;
    case 21: s = "XeClampZero(sa == 1.0 ? 1.0 : rsqrt(sa))"; break;
    case 22: s = "(sa == 1.0) ? 1.0 : rsqrt(sa)"; break;
    case 23: s = "max(sa, sb)"; break;
    case 24: s = "max(sa, sb)"; break;
    case 25: s = "sa - sb"; break;
    case 26: s = "sa - ps"; break;
    case 27: case 28: case 29: case 30:
    {
        const char* cmp = sOp == 27 ? "==" : sOp == 28 ? "!=" : sOp == 29 ? ">" : ">=";
        Line(Fmt("bool np0 = sa %s 0.0;", cmp)); setsP0 = true;
        s = "np0 ? 0.0 : 1.0";
        break;
    }
    case 31: Line("bool np0 = sa == 1.0;"); setsP0 = true; s = "np0 ? 0.0 : ((sa == 0.0) ? 1.0 : sa)"; break;
    case 32: Line("bool np0 = sa - 1.0 <= 0.0;"); setsP0 = true; s = "np0 ? 0.0 : sa - 1.0"; break;
    case 33: Line("bool np0 = false;"); setsP0 = true; s = "3.402823466e+38"; break;
    case 34: Line("bool np0 = sa == 0.0;"); setsP0 = true; s = "np0 ? 0.0 : sa"; break;
    case 35: case 36: case 37: case 38: case 39:
    {
        const char* c = sOp == 35 ? "sa == 0.0" : sOp == 36 ? "sa > 0.0" : sOp == 37 ? "sa >= 0.0" : sOp == 38 ? "sa != 0.0" : "sa == 1.0";
        Line(Fmt("bool sk = %s;", c));
        if (ps_) Line("if (sk) discard;");
        s = "sk ? 1.0 : 0.0";
        break;
    }
    case 40: s = "sqrt(sa)"; break;
    case 42: case 43: s = "XeMul(sa, sb)"; break;
    case 44: case 45: s = "sa + sb"; break;
    case 46: case 47: s = "sa - sb"; break;
    case 48: s = "sin(sa)"; break;
    case 49: s = "cos(sa)"; break;
    case 50: s = "ps"; break;
    default: s = "0.0"; Line(Fmt("// unknown scalar opcode %u", sOp)); break;
    }
    Line(Fmt("float sr = %s;", s.c_str()));
    if (sOp == 23) Line("int newA0s = (int)clamp(floor(sa + 0.5), -256.0, 255.0);");
    if (sOp == 24) Line("int newA0s = (int)clamp(floor(sa), -256.0, 255.0);");
    if (vClamp) Line("vr = saturate(vr);");
    if (sClamp) Line("sr = saturate(sr);");

    // ---- writes ----
    if (isExport)
    {
        uint32_t vOnly = vMask & ~sMask, sOnly = sMask & ~vMask, ones = vMask & sMask;
        uint32_t zeros = sRel ? (0xF & ~(vMask | sMask)) : 0;
        WriteExport(vDest, vOnly, "vr");
        WriteExport(vDest, sOnly, "sr.xxxx");
        WriteExport(vDest, ones, "float4(1.0, 1.0, 1.0, 1.0)");
        WriteExport(vDest, zeros, "float4(0.0, 0.0, 0.0, 0.0)");
    }
    else
    {
        if (vMask) { std::string m = MaskStr(vMask); Line(Fmt("%s.%s = vr.%s;", Dest(vDest, vRel).c_str(), m.c_str(), m.c_str())); }
        if (sMask) { std::string m = MaskStr(sMask); Line(Fmt("%s.%s = sr.xxxx.%s;", Dest(sDest, sRel).c_str(), m.c_str(), m.c_str())); }
        if (vMask) Trace(traceK_ * 2, Dest(vDest, vRel));
        if (sMask) Trace(traceK_ * 2 + 1, Dest(sDest, sRel));
    }
    Line("ps = sr;");
    if (setsP0) Line("p0 = np0;");
    if (vOp >= 20 && vOp <= 23) Line("p0 = vp;");
    if (vOp == 29) Line("a0 = newA0;");
    if (sOp == 23 || sOp == 24) Line("a0 = newA0s;");
    indent_--;
    Line("}");
    if (predicated) { indent_--; Line("}"); }
}

void Translator::EmitVertexFetch(const uint32_t* i)
{
    out_.usesVertexFetch = true;
    uint32_t w0 = i[0], w1 = i[1], w2 = i[2];
    uint32_t src = (w0 >> 5) & 0x3F, dst = (w0 >> 12) & 0x3F;
    bool srcRel = (w0 >> 11) & 1, dstRel = (w0 >> 18) & 1;
    uint32_t constIdx = (w0 >> 20) & 0x1F, constSel = (w0 >> 25) & 3, srcSwz = (w0 >> 30) & 3;
    uint32_t dstSwz = w1 & 0xFFF;
    bool isSigned = (w1 >> 12) & 1, isInteger = (w1 >> 13) & 1, rounded = (w1 >> 15) & 1;
    uint32_t format = (w1 >> 16) & 0x3F;
    int32_t expAdj = int32_t(w1 << 2) >> 26;                             // bits 24-29, signed
    bool mini = (w1 >> 30) & 1, predicated = (w1 >> 31) & 1;
    uint32_t stride = w2 & 0xFF;
    int32_t offset = int32_t(w2 << 1) >> 9;                              // bits 8-30, signed
    bool predCond = (w2 >> 31) & 1;

    if (predicated) { Line(Fmt("if (p0 == %s) {", predCond ? "true" : "false")); indent_++; }
    Line("{");
    indent_++;
    if (!mini)
    {
        lastVfConst_ = constIdx * 3 + constSel;
        bool seen = false; for (uint32_t v : out_.vertexFetchSlots) seen |= v == lastVfConst_;
        if (!seen) out_.vertexFetchSlots.push_back(lastVfConst_);
        lastVfStride_ = stride;
        lastVfIndex_ = Fmt("%s.%c", Dest(src, srcRel).c_str(), kComp[srcSwz]);
        Line(Fmt("int vi = (int)%s(%s);", rounded ? "round" : "floor", lastVfIndex_.c_str()));
    }
    else Line(Fmt("int vi = (int)floor(%s);", lastVfIndex_.empty() ? "0.0" : lastVfIndex_.c_str()));
    Line(Fmt("float4 f = XeVertexFetch(%u, vi, %u, %d, %u, %s, %s, %d);",
             lastVfConst_, mini ? lastVfStride_ : stride, offset, format,
             isSigned ? "true" : "false", isInteger ? "true" : "false", expAdj));
    // destination swizzle: 0-3 component, 4 = 0, 5 = 1, 7 = keep
    for (int c = 0; c < 4; c++)
    {
        uint32_t sel = (dstSwz >> (3 * c)) & 7;
        if (sel == 7 || sel == 6) continue;
        std::string v = sel < 4 ? Fmt("f.%c", kComp[sel]) : sel == 4 ? "0.0" : "1.0";
        Line(Fmt("%s.%c = %s;", Dest(dst, dstRel).c_str(), kComp[c], v.c_str()));
    }
    indent_--;
    Line("}");
    if (predicated) { indent_--; Line("}"); }
}

void Translator::EmitTextureFetch(const uint32_t* i, bool weights)
{
    uint32_t w0 = i[0], w1 = i[1], w2 = i[2];
    uint32_t src = (w0 >> 5) & 0x3F, dst = (w0 >> 12) & 0x3F;
    bool srcRel = (w0 >> 11) & 1, dstRel = (w0 >> 18) & 1;
    uint32_t slot = (w0 >> 20) & 0x1F;
    bool denorm = (w0 >> 25) & 1;
    uint32_t srcSwz = (w0 >> 26) & 0x3F, dstSwz = w1 & 0xFFF;
    bool predicated = (w1 >> 31) & 1, predCond = (w2 >> 31) & 1;
    uint32_t dim = (w2 >> 14) & 3;
    out_.textureMask |= 1u << slot;
    out_.textureDim[slot] = (uint8_t)dim;

    if (predicated) { Line(Fmt("if (p0 == %s) {", predCond ? "true" : "false")); indent_++; }
    Line("{");
    indent_++;
    std::string s = Dest(src, srcRel);
    std::string c3 = Fmt("float3(%s.%c, %s.%c, %s.%c)", s.c_str(), kComp[srcSwz & 3], s.c_str(), kComp[(srcSwz >> 2) & 3],
                         s.c_str(), kComp[(srcSwz >> 4) & 3]);
    Line(Fmt("float3 tc = %s;", c3.c_str()));
    const char* sample = ps_ ? "Sample" : "SampleLevel";
    const char* lod = ps_ ? "" : ", 0.0";
    switch (dim)
    {
    case 0: case 1:
    {
        // per-instruction texel offsets (word 2 bits 16-20 / 21-25, signed, in half texels), as Xenia
        float ox = (float)(int32_t(w2 << 11) >> 27) * 0.5f, oy = (float)(int32_t(w2 << 6) >> 27) * 0.5f;
        if (dim == 0) oy = 0.0f;
        Line(Fmt("float tw, th; xe_tex%u.GetDimensions(tw, th);", slot));
        if (weights)
        {
            // getWeights: fractional position between texel centres = the bilinear lerp factors (z, w = 0)
            Line(Fmt("float2 u = %s + float2(%.1f, %.1f) - 0.5;", denorm ? "tc.xy" : "tc.xy * float2(tw, th)", ox, oy));
            Line("float4 f = float4(frac(u), 0.0, 0.0);");
            break;
        }
        if (denorm) Line(Fmt("tc.xy = (tc.xy + float2(%.1f, %.1f)) / float2(tw, th);", ox, oy));
        else if (ox != 0.0f || oy != 0.0f) Line(Fmt("tc.xy += float2(%.1f, %.1f) / float2(tw, th);", ox, oy));
        Line(Fmt("float4 f = xe_tex%u.%s(xe_samp%u, tc.xy%s);", slot, sample, slot, lod));
        Line(Fmt("f = XeTexSign(f, %uu);", slot));
        break;
    }
    case 2:
        Line(Fmt("float4 f = xe_tex3d%u.%s(xe_samp%u, tc%s);", slot, sample, slot, lod));
        Line(Fmt("f = XeTexSign(f, %uu);", slot));
        break;
    default:
        Line(Fmt("float4 f = xe_texcube%u.%s(xe_samp%u, XeCubeDir(tc)%s);", slot, sample, slot, lod));
        Line(Fmt("f = XeTexSign(f, %uu);", slot));
        break;
    }
    for (int c = 0; c < 4; c++)
    {
        uint32_t sel = (dstSwz >> (3 * c)) & 7;
        if (sel == 7 || sel == 6) continue;
        std::string v = sel < 4 ? Fmt("f.%c", kComp[sel]) : sel == 4 ? "0.0" : "1.0";
        Line(Fmt("%s.%c = %s;", Dest(dst, dstRel).c_str(), kComp[c], v.c_str()));
    }
    Trace(traceK_ * 2, Dest(dst, dstRel));
    indent_--;
    Line("}");
    if (predicated) { indent_--; Line("}"); }
}

// Shared HLSL: constant buffers and helpers.
const char* kPrologue = R"(// Generated from Xbox 360 shader microcode by the Saints Row PC runtime (xenos_hlsl.cpp).
cbuffer XeFloatConsts : register(b0) { float4 c[256]; };
// Xenos multiplication follows the Direct3D 9 "legacy" rule: 0 * anything (inf, NaN) = +0, in mul, mad, dp and the
// scalar muls (see Xenia ucode.h). Games rely on it when normalising zero vectors (rsq(0) = inf, then * 0); plain
// IEEE multiplication gives NaN / inf there -> white specular on the characters.
float XeMul(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
float4 XeMul4(float4 a, float4 b) { float4 m = a * b; return float4((a.x == 0.0 || b.x == 0.0) ? 0.0 : m.x, (a.y == 0.0 || b.y == 0.0) ? 0.0 : m.y,
                                                                    (a.z == 0.0 || b.z == 0.0) ? 0.0 : m.z, (a.w == 0.0 || b.w == 0.0) ? 0.0 : m.w); }
float XeDp4(float4 a, float4 b) { float4 m = XeMul4(a, b); return m.x + m.y + m.z + m.w; }
cbuffer XeBoolLoopConsts : register(b1) { uint4 xe_bool[2]; uint4 xe_loop[8]; };
cbuffer XeFetchConsts : register(b2) { uint4 xe_fetch[48]; };
cbuffer XeSystem : register(b3) { float4 xe_ndc_scale; float4 xe_ndc_offset; uint4 xe_flags; float4 xe_alpha_ref; uint4 xe_tex_sign[2]; uint4 xe_trace; };
// xe_flags.x: alpha test (bits 0-2 function, bit 3 enable), alpha to mask (bit 4, offsets in bits 8-15); xe_flags.y bit 0: colour target 0 is a gamma target
// xe_tex_sign: per texture slot 8 bits = 2 bits per channel (0 unsigned, 1 signed, 2 biased *2-1, 3 gamma)
float XeGammaToLinear(float v) { return pow(saturate(v), 2.2); }
float XeLinearToGamma(float v) { return pow(saturate(v), 1.0 / 2.2); }
float XeSignChannel(float v, uint m)
{
    if (m == 1u) { float b = round(v * 255.0); if (b > 127.5) b -= 256.0; return max(b / 127.0, -1.0); }
    if (m == 2u) return v * 2.0 - 1.0;
    if (m == 3u) return XeGammaToLinear(v);
    return v;
}
float4 XeTexSign(float4 f, uint slot)
{
    uint bits = (xe_tex_sign[slot >> 4][(slot >> 2) & 3] >> ((slot & 3) * 8)) & 0xFFu;
    if (bits == 0u) return f;
    return float4(XeSignChannel(f.x, bits & 3u), XeSignChannel(f.y, (bits >> 2) & 3u),
                  XeSignChannel(f.z, (bits >> 4) & 3u), XeSignChannel(f.w, (bits >> 6) & 3u));
}

bool XeBool(uint i) { return ((xe_bool[i >> 7][(i >> 5) & 3] >> (i & 31)) & 1) != 0; }
uint XeFetchDword(uint i) { return xe_fetch[i >> 2][i & 3]; }
float XeClampMax(float t) { return isinf(t) ? (t < 0.0 ? -3.402823466e+38 : 3.402823466e+38) : t; }
float XeClampZero(float t) { return isinf(t) ? (t < 0.0 ? -0.0 : 0.0) : t; }
float4 XeCube(float4 s1, float4 s2)
{
    // Cube face selection: returns (t, s, 2 * major axis, face) like the Xenos cube instruction.
    float3 d = float3(s1.z, s1.y, s1.x);   // the operands arrive as (x, y, z) in src0 .zyx (Xenos convention)
    float3 a = abs(d);
    float face, ma, sc, tc;
    if (a.z >= a.x && a.z >= a.y) { face = d.z < 0.0 ? 5.0 : 4.0; ma = d.z; sc = d.z < 0.0 ? -d.x : d.x; tc = -d.y; }
    else if (a.y >= a.x)           { face = d.y < 0.0 ? 3.0 : 2.0; ma = d.y; sc = d.x; tc = d.y < 0.0 ? -d.z : d.z; }
    else                           { face = d.x < 0.0 ? 1.0 : 0.0; ma = d.x; sc = d.x < 0.0 ? d.z : -d.z; tc = -d.y; }
    return float4(tc, sc, 2.0 * abs(ma), face);
}
float3 XeCubeDir(float3 tc)
{
    // Inverse of XeCube for sampling: tc = (s, t, face) with s, t in [0, 1] after the shader's own scale/bias.
    float s = tc.x * 2.0 - 1.0, t = tc.y * 2.0 - 1.0;
    uint f = (uint)tc.z;
    if (f == 0) return float3(1.0, -t, -s);
    if (f == 1) return float3(-1.0, -t, s);
    if (f == 2) return float3(s, 1.0, t);
    if (f == 3) return float3(s, -1.0, -t);
    if (f == 4) return float3(s, -t, 1.0);
    return float3(-s, -t, -1.0);
}
)";

const char* kVertexFetchHelpers = R"(
ByteAddressBuffer xe_mem : register(t0);
uint XeSwap(uint v, uint e)
{
    if (e == 1) return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    if (e == 2) return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
    if (e == 3) return (v << 16) | (v >> 16);
    return v;
}
float XeNorm(uint v, uint bits, bool isSigned, bool isInteger)
{
    if (isSigned)
    {
        int s = (int)(v << (32 - bits)) >> (32 - bits);
        return isInteger ? (float)s : max((float)s / (float)((1u << (bits - 1)) - 1u), -1.0);
    }
    return isInteger ? (float)v : (float)v / (float)((bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1u));
}
float4 XeVertexFetch(uint slot, int index, uint stride, int offset, uint format, bool isSigned, bool isInteger, int expAdjust)
{
    uint d0 = XeFetchDword(slot * 2), d1 = XeFetchDword(slot * 2 + 1);
    uint endian = d1 & 3;
    uint addr = (d0 & 0x1FFFFFFCu) + (uint)((int)stride * index + offset) * 4u;
    uint w0 = XeSwap(xe_mem.Load(addr), endian);
    float4 f = float4(0.0, 0.0, 0.0, 1.0);
    if (format == 6)       { f = float4(XeNorm(w0 & 0xFF, 8, isSigned, isInteger), XeNorm((w0 >> 8) & 0xFF, 8, isSigned, isInteger),
                                        XeNorm((w0 >> 16) & 0xFF, 8, isSigned, isInteger), XeNorm(w0 >> 24, 8, isSigned, isInteger)); }
    else if (format == 7)  { f = float4(XeNorm(w0 & 0x3FF, 10, isSigned, isInteger), XeNorm((w0 >> 10) & 0x3FF, 10, isSigned, isInteger),
                                        XeNorm((w0 >> 20) & 0x3FF, 10, isSigned, isInteger), XeNorm(w0 >> 30, 2, isSigned, isInteger)); }
    else if (format == 16) { f.xyz = float3(XeNorm(w0 & 0x7FF, 11, isSigned, isInteger), XeNorm((w0 >> 11) & 0x7FF, 11, isSigned, isInteger),
                                            XeNorm(w0 >> 22, 10, isSigned, isInteger)); }
    else if (format == 17) { f.xyz = float3(XeNorm(w0 & 0x3FF, 10, isSigned, isInteger), XeNorm((w0 >> 10) & 0x7FF, 11, isSigned, isInteger),
                                            XeNorm(w0 >> 21, 11, isSigned, isInteger)); }
    else if (format == 25) { f.xy = float2(XeNorm(w0 & 0xFFFF, 16, isSigned, isInteger), XeNorm(w0 >> 16, 16, isSigned, isInteger)); }
    else if (format == 26) { uint w1 = XeSwap(xe_mem.Load(addr + 4), endian);
                             f = float4(XeNorm(w0 & 0xFFFF, 16, isSigned, isInteger), XeNorm(w0 >> 16, 16, isSigned, isInteger),
                                        XeNorm(w1 & 0xFFFF, 16, isSigned, isInteger), XeNorm(w1 >> 16, 16, isSigned, isInteger)); }
    else if (format == 31) { f.xy = float2(f16tof32(w0 & 0xFFFF), f16tof32(w0 >> 16)); }
    else if (format == 32) { uint w1 = XeSwap(xe_mem.Load(addr + 4), endian);
                             f = float4(f16tof32(w0 & 0xFFFF), f16tof32(w0 >> 16), f16tof32(w1 & 0xFFFF), f16tof32(w1 >> 16)); }
    else if (format == 33) { f.x = isSigned ? (float)(int)w0 : (float)w0; }
    else if (format == 34 || format == 35)
    {
        uint n = format == 34 ? 2 : 4;
        for (uint k = 0; k < n; k++) { uint v = XeSwap(xe_mem.Load(addr + 4 * k), endian); f[k] = isSigned ? (float)(int)v : (float)v; }
    }
    else if (format == 36) { f.x = asfloat(w0); }
    else if (format == 37 || format == 38 || format == 57)
    {
        uint n = format == 37 ? 2 : format == 38 ? 4 : 3;
        for (uint k = 0; k < n; k++) f[k] = asfloat(XeSwap(xe_mem.Load(addr + 4 * k), endian));
    }
    if (expAdjust != 0 && format != 36 && format != 37 && format != 38 && format != 57) f *= exp2((float)expAdjust);
    return f;
}
)";

XenosTranslation Translator::Run()
{
    std::vector<Cf> cfs;
    if (!ParseCf(cfs, out_.error)) return out_;
    for (const Cf& cf : cfs) EmitExec(cf);

    std::string h = kPrologue;
    if (ps_)
        h += "// 32-bit float -> 20e4 (round to nearest even) -> 32-bit float, from Xenia's XeFloat32To20e4 / XeFloat20e4To32\n"
             "float XeF24Round(float z) {\n"
             "    uint f = asuint(z); f = min(f <= 0x7FFFFFFFu ? f : 0u, 0x3FFFFFF8u);\n"
             "    uint den = ((f & 0x7FFFFFu) | 0x800000u) >> min(113u - (f >> 23u), 24u);\n"
             "    uint f24 = f < 0x38800000u ? den : f + 0xC8000000u;\n"
             "    f24 += 3u + ((f24 >> 3u) & 1u); f24 = (f24 >> 3u) & 0xFFFFFFu;\n"
             "    uint m = f24 & 0xFFFFFu, e = f24 >> 20u;\n"
             "    if (e == 0u) return (float)m * 5.8207660913467407e-11;   // denormal: m * 2^-34\n"
             "    return asfloat(((e + 112u) << 23u) | (m << 3u));\n"
             "}\n";
    if (opt_.trace && ps_)
        h += "RWByteAddressBuffer xe_trace_buf : register(u4);   // u0-u3 share slots with the 4 colour outputs in SM5\nstatic float2 xe_tpos;\n"
             "void XeTrace(uint id, float4 v) { if (xe_trace.w != 0u && all(uint2(xe_tpos) == xe_trace.xy)) {\n"
             "    uint o = xe_trace.z + id * 32u; xe_trace_buf.Store4(o, asuint(v)); xe_trace_buf.Store4(o + 16u, uint4(1u, 0u, 0u, 0u)); } }\n";
    if (usesRelConstBuffer_) h += ps_ ? "Buffer<float4> xe_cfloat : register(t41);   // same values as c[], for relative reads\n"
                                      : "Buffer<float4> xe_cfloat : register(t40);   // same values as c[], for relative reads\n";
    if (out_.usesVertexFetch) h += kVertexFetchHelpers;
    for (uint32_t slot = 0; slot < 32; slot++)
    {
        if (!(out_.textureMask & (1u << slot))) continue;
        uint32_t d = out_.textureDim[slot];
        if (d <= 1) h += Fmt("Texture2D<float4> xe_tex%u : register(t%u);\n", slot, slot + 1);
        else if (d == 2) h += Fmt("Texture3D<float4> xe_tex3d%u : register(t%u);\n", slot, slot + 1);
        else h += Fmt("TextureCube<float4> xe_texcube%u : register(t%u);\n", slot, slot + 1);
        h += Fmt("SamplerState xe_samp%u : register(s%u);\n", slot, slot);
    }
    if (!ps_)
    {
        h += "\nvoid main(uint xe_vid : SV_VertexID, out float4 xe_pos : SV_Position, out float4 xe_o[16] : TEXCOORD0)\n{\n";
        h += "    float4 r[128]; [unroll] for (int ri = 0; ri < 128; ri++) r[ri] = 0.0;\n";
        h += "    xe_pos = float4(0.0, 0.0, 0.0, 1.0); [unroll] for (int oi = 0; oi < 16; oi++) xe_o[oi] = 0.0;\n";
        h += "    r[0].x = (float)xe_vid;   // the vertex index arrives in r0.x\n";
    }
    else
    {
        h += "\nvoid main(float4 xe_fragpos : SV_Position, float4 xe_i[16] : TEXCOORD0, out float4 xe_color[4] : SV_Target0";
        h += ", out float xe_depth : SV_Depth)\n{\n";   // always: float24 depth is rounded per pixel (see the epilogue)
        h += "    float4 r[128]; [unroll] for (int ri = 0; ri < 128; ri++) r[ri] = 0.0;\n";
        h += "    [unroll] for (int ii = 0; ii < 16; ii++) r[ii] = xe_i[ii];   // interpolators arrive in r0..r15\n";
        h += "    [unroll] for (int ci = 0; ci < 4; ci++) xe_color[ci] = 0.0;\n";
        h += "    xe_depth = xe_fragpos.z;\n";
        if (opt_.trace) h += "    xe_tpos = xe_fragpos.xy;\n";
    }
    h += "    float ps = 0.0; bool p0 = false; int a0 = 0; int aL = 0;\n";
    h += "    [loop] do\n    {\n";
    h += body_;
    h += "    } while (false);\n";
    if (!ps_) h += "    // PA_CL_VTE_CNTL bits 10 / 8 / 9 (as Xenia): W given as 1/W, XY and Z already divided by W\n"
                   "    if ((xe_flags.z & 1u) == 0u) xe_pos.w = 1.0 / xe_pos.w;\n"
                   "    if (xe_flags.z & 2u) xe_pos.xy *= xe_pos.w;\n"
                   "    if (xe_flags.z & 4u) xe_pos.z *= xe_pos.w;\n"
                   "    xe_pos.xyz = xe_pos.xyz * xe_ndc_scale.xyz + xe_ndc_offset.xyz * xe_pos.w;\n";
    else h += "    // the render target's range (as the Xbox stores it): fixed-point targets hold 0..1, 7e3 float targets 0..31.875\n"
              "    // the Xbox stores depth as 20e4 float (RB_DEPTH_INFO bit 16): round to it, as Xenia's rounding mode, so values\n"
              "    // that are equal on the Xbox stay equal here (the far buildings were failing GEQUAL by a hair against the clear)\n"
              "    if (xe_flags.w & 1u) xe_depth = XeF24Round(xe_depth);\n"
              "    if (xe_flags.y & 2u) xe_color[0] = saturate(xe_color[0]);\n"
              "    else if (xe_flags.y & 4u) xe_color[0] = clamp(xe_color[0], 0.0, float4(31.875, 31.875, 31.875, 1.0));\n"
              "    else if (xe_flags.y & 8u) xe_color[0] = clamp(xe_color[0], -32.0, 32.0);\n"
              "    if (xe_flags.y & 1u) xe_color[0].rgb = float3(XeLinearToGamma(xe_color[0].r), XeLinearToGamma(xe_color[0].g), XeLinearToGamma(xe_color[0].b));\n"
              "    if (xe_flags.x & 8u) { uint af = xe_flags.x & 7u; float al = xe_color[0].a, rf = xe_alpha_ref.x;\n"
              "        bool xe_pass = af == 1u ? al < rf : af == 2u ? al == rf : af == 3u ? al <= rf : af == 4u ? al > rf :\n"
              "                    af == 5u ? al != rf : af == 6u ? al >= rf : af == 7u;\n"
              "        if (!xe_pass) discard; }\n"
              "    // alpha to mask: 4x MSAA coverage from alpha (Xenia's per-sample thresholds; dither offset per 2x2 pixel),\n"
              "    // written as the coverage fraction - the renderer blends it like the Xbox's MSAA resolve averages samples\n"
              "    if (xe_flags.x & 16u) { uint2 xe_p = uint2(xe_fragpos.xy); uint xe_k = ((xe_p.x & 1u) << 1) | (xe_p.y & 1u);\n"
              "        float xe_off = float((xe_flags.x >> (8u + xe_k * 2u)) & 3u) / 16.0, al = xe_color[0].a;\n"
              "        float xe_n = (al >= 0.75 - xe_off ? 1.0 : 0.0) + (al >= 0.25 - xe_off ? 1.0 : 0.0) + (al >= 0.5 - xe_off ? 1.0 : 0.0) + (al >= 1.0 - xe_off ? 1.0 : 0.0);\n"
              "        if (xe_n <= 0.0) discard;\n"
              "        xe_color[0].a = xe_n * 0.25; }\n";
    h += "}\n";
    out_.hlsl = h;
    out_.ok = true;
    return out_;
}

} // namespace

XenosTranslation TranslateXenosShader(const uint32_t* words, uint32_t count, bool pixelShader,
                                      const XenosOptions& options)
{
    Translator t(words, count, pixelShader, options);
    return t.Run();
}
