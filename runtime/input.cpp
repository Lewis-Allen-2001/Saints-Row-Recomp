// Controller input: Xbox controllers via XInput (same button layout as the Xbox 360),
// plus a keyboard fallback for player 1 while the game window has focus.
//   Keyboard (player 1): Enter = Start, Esc/Backspace = Back, Space/K = A, L = B, J = X, I = Y,
//   arrows = D-pad, WASD = left stick, numpad 8/4/2/6 = right stick, Q/E = LB/RB, Z/X = LT/RT,
//   Left Shift / C = left / right stick click.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vector>
#include <chrono>
#include <atomic>
#include "runtime.h"
#include "video.h"

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

// XInput is loaded at runtime so the game still starts on PCs without it.
struct XINPUT_GAMEPAD_ { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; };
struct XINPUT_STATE_ { DWORD dwPacketNumber; XINPUT_GAMEPAD_ Gamepad; };
struct XINPUT_VIBRATION_ { WORD wLeftMotorSpeed, wRightMotorSpeed; };
typedef DWORD(WINAPI* XInputGetState_t)(DWORD, XINPUT_STATE_*);
typedef DWORD(WINAPI* XInputSetState_t)(DWORD, XINPUT_VIBRATION_*);
static XInputGetState_t pXInputGetState = nullptr;
static XInputSetState_t pXInputSetState = nullptr;
static void LoadXInput()
{
    static bool tried = false; if (tried) return; tried = true;
    const char* dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    for (auto d : dlls)
        if (HMODULE m = LoadLibraryA(d))
        {
            pXInputGetState = (XInputGetState_t)GetProcAddress(m, "XInputGetState");
            pXInputSetState = (XInputSetState_t)GetProcAddress(m, "XInputSetState");
            Log("   input: using %s for controllers; keyboard also works for player 1\n", d);
            return;
        }
    Log("   input: XInput not found - keyboard only\n");
}

enum : WORD { UP = 0x1, DOWN = 0x2, LEFT = 0x4, RIGHT = 0x8, START = 0x10, BACK = 0x20, LTHUMB = 0x40, RTHUMB = 0x80,
              LB = 0x100, RB = 0x200, A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000 };
static bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// Keyboard -> pad for player 1 (only while our window is in front)
static bool KeyboardPad(XINPUT_GAMEPAD_& g)
{
    if (!IsGameWindowFocused()) return false;
    struct { int vk; WORD bit; } map[] = {
        { VK_UP, UP }, { VK_DOWN, DOWN }, { VK_LEFT, LEFT }, { VK_RIGHT, RIGHT },
        { VK_RETURN, START }, { VK_ESCAPE, BACK }, { VK_BACK, BACK },
        { VK_SPACE, A }, { 'K', A }, { 'L', B }, { 'J', X }, { 'I', Y },
        { 'Q', LB }, { 'E', RB }, { VK_LSHIFT, LTHUMB }, { 'C', RTHUMB } };
    for (auto& m : map) if (Key(m.vk)) g.wButtons |= m.bit;
    if (Key('W')) g.sThumbLY = 32767; if (Key('S')) g.sThumbLY = -32767;
    if (Key('A')) g.sThumbLX = -32767; if (Key('D')) g.sThumbLX = 32767;
    if (Key(VK_NUMPAD8)) g.sThumbRY = 32767; if (Key(VK_NUMPAD2)) g.sThumbRY = -32767;
    if (Key(VK_NUMPAD4)) g.sThumbRX = -32767; if (Key(VK_NUMPAD6)) g.sThumbRX = 32767;
    if (Key('Z')) g.bLeftTrigger = 255; if (Key('X')) g.bRightTrigger = 255;
    return true;
}

// Automatic testing (--press): press A for 200 ms at each listed second after start-up.
std::vector<double> g_autoPressSeconds;
static const auto g_inputStart = std::chrono::steady_clock::now();
static bool AutoPressA()
{
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_inputStart).count();
    for (double p : g_autoPressSeconds)
        if (t >= p && t < p + 0.2)
        {
            static double s_logged = -1;
            if (s_logged != p) { s_logged = p; Log("   autotest: pressing A at %.0f s\n", p); }
            return true;
        }
    return false;
}

static std::atomic<uint32_t> g_packet{1};
IMPL(XamInputGetState)   // (userIndex, flags, XINPUT_STATE*) -> 0 or ERROR_DEVICE_NOT_CONNECTED
{
    ENTER(XamInputGetState);
    LoadXInput();
    uint32_t user = ctx.r3.u32, out = ctx.r5.u32;
    if (user > 3 || !out) RET(0x48F);
    XINPUT_STATE_ s{}; bool connected = false;
    if (pXInputGetState && pXInputGetState(user, &s) == 0) connected = true;
    if (user == 0)
    {
        XINPUT_GAMEPAD_ k{};
        if (KeyboardPad(k))
        {
            s.Gamepad.wButtons |= k.wButtons;
            if (k.sThumbLX) s.Gamepad.sThumbLX = k.sThumbLX; if (k.sThumbLY) s.Gamepad.sThumbLY = k.sThumbLY;
            if (k.sThumbRX) s.Gamepad.sThumbRX = k.sThumbRX; if (k.sThumbRY) s.Gamepad.sThumbRY = k.sThumbRY;
            if (k.bLeftTrigger) s.Gamepad.bLeftTrigger = k.bLeftTrigger; if (k.bRightTrigger) s.Gamepad.bRightTrigger = k.bRightTrigger;
        }
        if (AutoPressA()) s.Gamepad.wButtons |= A;
        connected = true;                         // player 1 always has at least the keyboard
    }
    if (!connected) RET(0x48F);
    static WORD lastButtons = 0;
    if (user == 0 && s.Gamepad.wButtons != lastButtons) { lastButtons = s.Gamepad.wButtons; if (s.Gamepad.wButtons) Log("   input: player 1 buttons 0x%04X\n", s.Gamepad.wButtons); }
    ST32(out + 0, g_packet++);
    ST16(out + 4, s.Gamepad.wButtons);
    GPtr(out)[6] = s.Gamepad.bLeftTrigger; GPtr(out)[7] = s.Gamepad.bRightTrigger;
    ST16(out + 8, (uint16_t)s.Gamepad.sThumbLX); ST16(out + 10, (uint16_t)s.Gamepad.sThumbLY);
    ST16(out + 12, (uint16_t)s.Gamepad.sThumbRX); ST16(out + 14, (uint16_t)s.Gamepad.sThumbRY);
    RET(0);
}
IMPL(XamInputSetState)   // (userIndex, flags, XINPUT_VIBRATION*)
{
    ENTER(XamInputSetState);
    LoadXInput();
    if (pXInputSetState && ctx.r5.u32 && ctx.r3.u32 < 4)
    {
        XINPUT_VIBRATION_ v{ LD16(ctx.r5.u32), LD16(ctx.r5.u32 + 2) };
        pXInputSetState(ctx.r3.u32, &v);
    }
    RET(0);
}
IMPL(XamInputGetKeystrokeEx) { ENTER(XamInputGetKeystrokeEx); RET(0x10D2); }   // ERROR_EMPTY: no text keystrokes queued
