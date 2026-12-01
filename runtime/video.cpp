// Game window + "first light" presenter.
// Not a real renderer yet: at the end of each frame it takes the textures the frame's draw calls used,
// converts them from the Xbox 360 tiled layout and shows them (Bink video planes are combined to colour).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "runtime.h"
#include "video.h"
#include "renderer.h"

static constexpr int OUT_W = 1280, OUT_H = 720;
static std::mutex g_frameMutex;
static std::vector<uint32_t> g_frame(OUT_W * OUT_H, 0xFF101018);   // BGRA, shown by WM_PAINT
static std::string g_status = "waiting for the first frame...";
static HWND g_hwnd = nullptr;
static std::atomic<uint32_t> g_shownFrames{0};

static inline uint32_t Phys(uint32_t p) { return 0xA0000000u + (p & 0x1FFFFFFFu); }

// ---- Xenos texture untiling (2D), in elements of (1 << log2Bpp) bytes ----
static inline uint32_t TiledOuter(uint32_t y, uint32_t width, uint32_t log2Bpp)
{
    uint32_t macro = ((y >> 5) * (width >> 5)) << (log2Bpp + 7);
    uint32_t micro = ((y & 6) << 2) << log2Bpp;
    return macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 8) << (3 + log2Bpp)) + ((y & 1) << 4);
}
static inline uint32_t TiledInner(uint32_t x, uint32_t y, uint32_t log2Bpp, uint32_t base)
{
    uint32_t macro = (x >> 5) << (log2Bpp + 7);
    uint32_t micro = (x & 7) << log2Bpp;
    uint32_t off = base + (macro + ((micro & ~0xFu) << 1) + (micro & 0xF));
    return ((off & ~0x1FFu) << 3) + ((off & 0x1C0) << 2) + (off & 0x3F) + ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}
// Byte offset of element (x, y)
static thread_local uint32_t s_offElemX = 0, s_offElemY = 0;   // packed-mip offset of the level being decoded, in elements
static inline uint32_t ElementOffset(const TexInfo& t, uint32_t x, uint32_t y, uint32_t log2Bpp, uint32_t pitchElems)
{
    x += s_offElemX; y += s_offElemY;
    if (!t.tiled) return (y * pitchElems + x) << log2Bpp;
    return (TiledInner(x, y, log2Bpp, TiledOuter(y, pitchElems, log2Bpp)) >> log2Bpp) << log2Bpp;
}
static inline void EndianSwapBytes(uint8_t* p, uint32_t n, uint32_t endian)
{
    if (endian == 1) for (uint32_t i = 0; i + 1 < n; i += 2) std::swap(p[i], p[i + 1]);
    else if (endian == 2) for (uint32_t i = 0; i + 3 < n; i += 4) { std::swap(p[i], p[i + 3]); std::swap(p[i + 1], p[i + 2]); }
    else if (endian == 3) for (uint32_t i = 0; i + 3 < n; i += 4) { std::swap(p[i], p[i + 2]); std::swap(p[i + 1], p[i + 3]); }
}

// Decodes a texture to BGRA (width x height). Supports k_8, k_8_8_8_8, k_5_6_5, DXT1/3/5.
static bool Decode(const TexInfo& t, std::vector<uint32_t>& out)
{
    out.assign((size_t)t.width * t.height, 0xFF000000);
    const uint8_t* src = GPtr(Phys(t.address));
    uint32_t pitchTexels = t.pitch ? t.pitch : ((t.width + 31) & ~31u);
    {
        bool block = t.format == 18 || t.format == 19 || t.format == 20 || t.format == 60 || t.format == 49 || t.format == 58 || t.format == 59;
        s_offElemX = block ? t.offX / 4 : t.offX; s_offElemY = block ? t.offY / 4 : t.offY;
    }
    switch (t.format)
    {
    case 2: // k_8
        for (uint32_t y = 0; y < t.height; y++) for (uint32_t x = 0; x < t.width; x++)
        { uint8_t v = src[ElementOffset(t, x, y, 0, pitchTexels)]; out[y * t.width + x] = 0xFF000000 | v << 16 | v << 8 | v; }
        return true;
    case 4: // k_5_6_5
        for (uint32_t y = 0; y < t.height; y++) for (uint32_t x = 0; x < t.width; x++)
        {
            uint8_t b[2]; memcpy(b, src + ElementOffset(t, x, y, 1, pitchTexels), 2); EndianSwapBytes(b, 2, t.endian);
            uint16_t v = b[0] | b[1] << 8;
            uint32_t r = (v >> 11) * 255 / 31, g = ((v >> 5) & 63) * 255 / 63, bl = (v & 31) * 255 / 31;
            out[y * t.width + x] = 0xFF000000 | r << 16 | g << 8 | bl;
        }
        return true;
    case 6: // k_8_8_8_8
        for (uint32_t y = 0; y < t.height; y++) for (uint32_t x = 0; x < t.width; x++)
        {
            uint8_t b[4]; memcpy(b, src + ElementOffset(t, x, y, 2, pitchTexels), 4); EndianSwapBytes(b, 4, t.endian);
            out[y * t.width + x] = 0xFF000000 | b[2] << 16 | b[1] << 8 | b[0];
        }
        return true;
    case 18: case 19: case 20: // DXT1 / DXT2_3 / DXT4_5 (colour part only)
    {
        uint32_t blockBytes = t.format == 18 ? 8 : 16, log2 = t.format == 18 ? 3 : 4;
        uint32_t bw = (t.width + 3) / 4, bh = (t.height + 3) / 4, pitchBlocks = pitchTexels / 4;
        for (uint32_t by = 0; by < bh; by++) for (uint32_t bx = 0; bx < bw; bx++)
        {
            uint8_t blk[16]; memcpy(blk, src + ElementOffset(t, bx, by, log2, pitchBlocks), blockBytes);
            EndianSwapBytes(blk, blockBytes, t.endian);
            const uint8_t* c = blk + (blockBytes - 8);
            // alpha: DXT3 = 4 bits per texel, DXT5 = two endpoints + 3-bit indices, DXT1 = from the colour mode
            uint8_t alpha[16];
            for (int k = 0; k < 16; k++) alpha[k] = 255;
            if (t.format == 19)
                for (int k = 0; k < 16; k++) { uint8_t v = (blk[k / 2] >> ((k & 1) * 4)) & 0xF; alpha[k] = v * 17; }
            else if (t.format == 20)
            {
                uint8_t a0 = blk[0], a1 = blk[1], pal[8] = { a0, a1 };
                if (a0 > a1) for (int k = 1; k < 7; k++) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
                else { for (int k = 1; k < 5; k++) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5); pal[6] = 0; pal[7] = 255; }
                uint64_t bitsA = 0; for (int k = 0; k < 6; k++) bitsA |= (uint64_t)blk[2 + k] << (8 * k);
                for (int k = 0; k < 16; k++) alpha[k] = pal[(bitsA >> (3 * k)) & 7];
            }
            uint16_t c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8; uint32_t bits = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            auto rgb = [](uint16_t v, int& r, int& g, int& b) { r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; };
            int r[4], g[4], b[4]; rgb(c0, r[0], g[0], b[0]); rgb(c1, r[1], g[1], b[1]);
            if (c0 > c1 || t.format != 18) { for (int k = 0; k < 3; k++) {} r[2] = (2 * r[0] + r[1]) / 3; g[2] = (2 * g[0] + g[1]) / 3; b[2] = (2 * b[0] + b[1]) / 3;
                                              r[3] = (r[0] + 2 * r[1]) / 3; g[3] = (g[0] + 2 * g[1]) / 3; b[3] = (b[0] + 2 * b[1]) / 3; }
            else { r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; b[2] = (b[0] + b[1]) / 2; r[3] = g[3] = b[3] = 0;
                   if (t.format == 18) for (int k = 0; k < 16; k++) if (((bits >> (2 * k)) & 3) == 3) alpha[k] = 0; }   // DXT1 punch-through
            for (int py = 0; py < 4; py++) for (int px = 0; px < 4; px++)
            {
                uint32_t x = bx * 4 + px, y = by * 4 + py; if (x >= t.width || y >= t.height) continue;
                int i = (bits >> (2 * (py * 4 + px))) & 3;
                out[y * t.width + x] = (uint32_t)alpha[py * 4 + px] << 24 | r[i] << 16 | g[i] << 8 | b[i];
            }
        }
        return true;
    }
    case 60: // CTX1: 2-channel normal-map compression (8:8 endpoints + DXT-style 2-bit indices) -> R = x, G = y
    {
        uint32_t bw = (t.width + 3) / 4, bh = (t.height + 3) / 4, pitchBlocks = pitchTexels / 4;
        for (uint32_t by = 0; by < bh; by++) for (uint32_t bx = 0; bx < bw; bx++)
        {
            uint8_t blk[8]; memcpy(blk, src + ElementOffset(t, bx, by, 3, pitchBlocks), 8);
            EndianSwapBytes(blk, 8, t.endian);
            uint32_t d0 = blk[0] | blk[1] << 8 | blk[2] << 16 | (uint32_t)blk[3] << 24;
            uint32_t d1 = blk[4] | blk[5] << 8 | blk[6] << 16 | (uint32_t)blk[7] << 24;
            int ex[4] = { (int)((d0 >> 8) & 0xFF), (int)(d0 >> 24), 0, 0 }, ey[4] = { (int)(d0 & 0xFF), (int)((d0 >> 16) & 0xFF), 0, 0 };
            ex[2] = (2 * ex[0] + ex[1]) / 3; ey[2] = (2 * ey[0] + ey[1]) / 3;
            ex[3] = (ex[0] + 2 * ex[1]) / 3; ey[3] = (ey[0] + 2 * ey[1]) / 3;
            for (int py = 0; py < 4; py++) for (int px = 0; px < 4; px++)
            {
                uint32_t x = bx * 4 + px, y = by * 4 + py; if (x >= t.width || y >= t.height) continue;
                int i = (d1 >> (2 * (py * 4 + px))) & 3;
                out[y * t.width + x] = 0xFF000000 | (uint32_t)ex[i] << 16 | (uint32_t)ey[i] << 8;
            }
        }
        return true;
    }
    default: return false;
    }
}

// for the Direct3D 12 renderer
void* GetGameWindowHandle() { return g_hwnd; }
bool DecodeTexture(const TexInfo& t, std::vector<uint32_t>& out) { return Decode(t, out); }

static const char* FormatName(uint32_t f)
{
    switch (f) { case 2: return "8"; case 4: return "565"; case 6: return "8888"; case 18: return "DXT1";
                 case 19: return "DXT3"; case 20: return "DXT5"; case 60: return "CTX1"; default: return "other"; }
}

// Called by the GPU command processor at the end of each frame with the textures its draws used.
void PresentFrame(const std::vector<TexInfo>& texs, uint32_t frame, uint64_t draws)
{
    static std::set<std::pair<uint32_t, uint32_t>> seen;
    for (auto& t : texs)
        if (seen.insert({ t.address, t.format << 24 | t.width << 12 | t.height }).second && seen.size() < 400)
            Log("   texture: slot %u format %u (%s) %ux%u %s pitch %u at phys 0x%08X endian %u\n", t.slot, t.format, FormatName(t.format),
                t.width, t.height, t.tiled ? "tiled" : "linear", t.pitch, t.address, t.endian);

    // Choose what to show: Bink-style Y + two half-size planes > biggest supported texture
    const TexInfo* Y = nullptr; const TexInfo* U = nullptr; const TexInfo* V = nullptr; const TexInfo* best = nullptr;
    for (auto& t : texs) if (t.format == 2 && (!Y || t.width * t.height > Y->width * Y->height)) Y = &t;
    if (Y) for (auto& t : texs)
        if (&t != Y && t.format == 2 && t.width * 2 >= Y->width - 2 && t.width * 2 <= Y->width + 2 && t.height * 2 >= Y->height - 2 && t.height * 2 <= Y->height + 2)
        { if (!U) U = &t; else if (!V) V = &t; }
    for (auto& t : texs)
        if ((t.format == 6 || t.format == 4 || (t.format >= 18 && t.format <= 20)) && (!best || t.width * t.height > best->width * best->height)) best = &t;

    std::vector<uint32_t> img; uint32_t w = 0, h = 0; std::string what;
    if (Y && U && V)
    {
        std::vector<uint32_t> y, u, v; Decode(*Y, y); Decode(*U, u); Decode(*V, v);
        w = Y->width; h = Y->height; img.resize((size_t)w * h);
        for (uint32_t j = 0; j < h; j++) for (uint32_t i = 0; i < w; i++)
        {
            float L = (float)(y[j * w + i] & 0xFF) - 16.f;
            uint32_t ci = (j / 2) * U->width + std::min(i / 2, U->width - 1);
            float Cr = (float)(u[ci] & 0xFF) - 128.f, Cb = (float)(v[ci] & 0xFF) - 128.f;
            auto clamp = [](float f) { return (uint32_t)std::max(0.f, std::min(255.f, f)); };
            uint32_t R = clamp(1.164f * L + 1.596f * Cr), G = clamp(1.164f * L - 0.813f * Cr - 0.391f * Cb), B = clamp(1.164f * L + 2.018f * Cb);
            img[j * w + i] = 0xFF000000 | R << 16 | G << 8 | B;
        }
        what = "video planes " + std::to_string(w) + "x" + std::to_string(h);
    }
    else if (Y && (!best || Y->width * Y->height >= best->width * best->height)) { Decode(*Y, img); w = Y->width; h = Y->height; what = "8-bit texture"; }
    else if (best) { if (Decode(*best, img)) { w = best->width; h = best->height; what = std::string(FormatName(best->format)) + " texture"; } }

    {
        std::lock_guard<std::mutex> lk(g_frameMutex);
        if (w && h)
        {
            for (int j = 0; j < OUT_H; j++) for (int i = 0; i < OUT_W; i++)
                g_frame[j * OUT_W + i] = img[(size_t)(j * h / OUT_H) * w + (i * w / OUT_W)];
            g_status = what + " (" + std::to_string(w) + "x" + std::to_string(h) + ")";
            if (g_shownFrames++ == 0) Log(">> WINDOW: first image shown - %s\n", g_status.c_str());
        }
        else g_status = std::to_string(texs.size()) + " textures, none displayable";
    }
    if (g_hwnd)
    {
        char title[256];
        if (RendererEnabled())
        {
            char rs[128]; RendererStatus(rs, sizeof rs);
            extern const char* InputModeName();
            snprintf(title, sizeof title, "Saints Row (recompiled) - keys: %s (F1 to change) - frame %u - %s", InputModeName(), frame, rs);
            SetWindowTextA(g_hwnd, title);
        }
        else
        {
            snprintf(title, sizeof title, "Saints Row (recompiled) - frame %u - %llu draws - showing: %s", frame, (unsigned long long)draws, g_status.c_str());
            SetWindowTextA(g_hwnd, title);
            InvalidateRect(g_hwnd, nullptr, FALSE);
        }
    }
}

// ---- mouse capture / raw mouse input (read by input.cpp) ----
static std::atomic<bool> g_mouseCaptured{false};
static std::atomic<int> g_mouseDX{0}, g_mouseDY{0}, g_mouseWheel{0};
static void SetMouseCapture(HWND hwnd, bool on)
{
    if (on)
    {
        RECT rc; GetClientRect(hwnd, &rc);
        POINT a{ rc.left, rc.top }, b{ rc.right, rc.bottom }; ClientToScreen(hwnd, &a); ClientToScreen(hwnd, &b);
        RECT clip{ a.x, a.y, b.x, b.y }; ClipCursor(&clip);
        if (!g_mouseCaptured) { while (ShowCursor(FALSE) >= 0) {} }
        g_mouseCaptured = true;
    }
    else if (g_mouseCaptured)
    {
        ClipCursor(nullptr);
        while (ShowCursor(TRUE) < 0) {}
        g_mouseCaptured = false;
    }
    g_mouseDX = 0; g_mouseDY = 0; g_mouseWheel = 0;
}
bool IsMouseCaptured() { return g_mouseCaptured && IsGameWindowFocused(); }
void TakeMouseInput(int& dx, int& dy, int& wheel) { dx = g_mouseDX.exchange(0); dy = g_mouseDY.exchange(0); wheel = g_mouseWheel.exchange(0); }

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        if (RendererEnabled()) { ValidateRect(hwnd, nullptr); return 0; }   // Direct3D 12 draws the window
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = OUT_W; bi.bmiHeader.biHeight = -OUT_H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        { std::lock_guard<std::mutex> lk(g_frameMutex);
          SetStretchBltMode(dc, COLORONCOLOR);
          StretchDIBits(dc, 0, 0, rc.right, rc.bottom, 0, 0, OUT_W, OUT_H, g_frame.data(), &bi, DIB_RGB_COLORS, SRCCOPY); }
        EndPaint(hwnd, &ps); return 0;
    }
    case WM_CLOSE: Log("-- window closed by user\n"); ExitProcess(0);
    // Mouse: a click in the window captures the mouse (hidden, kept inside the window); Left Alt or leaving the
    // window releases it. While captured, raw mouse movement and the wheel go to input.cpp.
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        if (!g_mouseCaptured) SetMouseCapture(hwnd, true);
        return 0;
    case WM_SYSKEYDOWN: case WM_KEYDOWN:
        if (wp == VK_F1 && !(lp & (1 << 30)))   // F1: key bindings and mouse settings window (input.cpp)
        {
            if (g_mouseCaptured) SetMouseCapture(hwnd, false);
            extern void OpenBindingsWindow();
            OpenBindingsWindow();
            return 0;
        }
        if ((wp == VK_F7 || wp == VK_F6) && !(lp & (1 << 30)))    // F7 / F6: camera pitch write test (memscan.cpp)
        {
            extern void HeadingSearchWriteTest();
            if (wp == VK_F7) HeadingSearchWriteTest();   // F7: heading write test (memscan.cpp)
            return 0;
        }
        if ((wp == VK_F11 || wp == VK_F8) && !(lp & (1 << 30)))   // F11 / F8: camera angle search (memscan.cpp)
        {
            extern void CameraSearchSnapshot(int which);
            extern void HeadingSearchSnapshot();
            if (wp == VK_F11) HeadingSearchSnapshot(); else CameraSearchSnapshot(1);   // F11: heading search
            return 0;
        }
        if (wp == VK_F10 && !(lp & (1 << 30)))  // F10: memory search snapshot (memscan.cpp, diagnostics)
        {
            extern void MemorySearchSnapshot();
            MemorySearchSnapshot();
            return 0;
        }
        if (wp == VK_F12 && !(lp & (1 << 30)))  // F12: frame-rate test - VdSwap pacing sleep on/off (gpu.cpp)
        {
            extern void ToggleSwapPacing();
            ToggleSwapPacing();
            return 0;
        }
        if (wp == VK_F9 && !(lp & (1 << 30)))   // F9: log every draw at the pixel under the mouse (diagnostics)
        {
            POINT pt; GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
            RECT rc; GetClientRect(hwnd, &rc);
            if (rc.right > 0 && rc.bottom > 0)
            {
                // outside the window (or mouse captured elsewhere): use the centre, the per-frame logs still run
                if (pt.x < 0 || pt.y < 0 || pt.x >= rc.right || pt.y >= rc.bottom) { pt.x = rc.right / 2; pt.y = rc.bottom / 2; }
                // while playing (mouse captured) the cursor is parked in the middle, on the player: use the ground in front
                // of them instead - lower middle of the screen (shadows run 1)
                if (g_mouseCaptured) { pt.x = rc.right / 2; pt.y = rc.bottom * 85 / 100; }
                extern void RequestPixelLog(int x, int y);
                RequestPixelLog(pt.x * 1280 / rc.right, pt.y * 720 / rc.bottom);
                Log(">> F9 pressed: pixel log at %ld,%ld and 40 frames of resolve stats\n", pt.x * 1280 / rc.right, pt.y * 720 / rc.bottom);
            }
            return 0;
        }
        if (wp == VK_MENU && g_mouseCaptured) { SetMouseCapture(hwnd, false); return 0; }
        if (msg == WM_SYSKEYDOWN && wp != VK_F4) return 0;   // keep Alt / F10 from opening the window menu
        break;
    case WM_SYSKEYUP: if (wp == VK_MENU || wp == VK_F10) return 0; break;
    case WM_KILLFOCUS: SetMouseCapture(hwnd, false); return 0;
    case WM_SIZE: case WM_MOVE: if (g_mouseCaptured) SetMouseCapture(hwnd, true); break;   // re-clip to the new window rect
    case WM_INPUT:
    {
        RAWINPUT ri; UINT size = sizeof(ri);
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE && g_mouseCaptured)
        {
            if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) { g_mouseDX += ri.data.mouse.lLastX; g_mouseDY += ri.data.mouse.lLastY; }
            if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) g_mouseWheel += (SHORT)ri.data.mouse.usButtonData;
        }
        break;   // DefWindowProc must still see WM_INPUT
    }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

bool IsGameWindowFocused() { return g_hwnd && GetForegroundWindow() == g_hwnd; }

void StartWindow()
{
    std::thread([] {
        WNDCLASSA wc{}; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "SaintsRowPC";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassA(&wc);
        RECT r{ 0, 0, OUT_W, OUT_H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        g_hwnd = CreateWindowA("SaintsRowPC", "Saints Row (recompiled) - starting...", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        RAWINPUTDEVICE rid{ 0x01, 0x02, 0, g_hwnd };   // generic desktop / mouse: WM_INPUT with raw movement
        if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) Log("   input: raw mouse input unavailable\n");
        MSG m; while (GetMessageA(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageA(&m); }
    }).detach();
}
