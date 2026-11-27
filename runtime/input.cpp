// Controller input: Xbox controllers via XInput (same button layout as the Xbox 360), plus keyboard and mouse for
// player 1 while the game window has focus. The game only understands a pad, so keys, mouse buttons and the wheel are
// bound to pad buttons, and mouse movement drives the right stick. Bindings live in keybinds.ini next to the exe
// (written with the defaults on first run; edit and restart). Click in the window to capture the mouse, Alt releases it.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vector>
#include <chrono>
#include <atomic>
#include <string>
#include <cmath>
#include <cstdio>
#include <algorithm>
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
            Log("   input: using %s for controllers; keyboard and mouse also work for player 1\n", d);
            return;
        }
    Log("   input: XInput not found - keyboard only\n");
}

enum : WORD { UP = 0x1, DOWN = 0x2, LEFT = 0x4, RIGHT = 0x8, START = 0x10, BACK = 0x20, LTHUMB = 0x40, RTHUMB = 0x80,
              LB = 0x100, RB = 0x200, A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000 };
static bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// ---- bindings ----
// Pad controls that inputs can be bound to: the 14 buttons, the two triggers, and the 8 stick directions.
enum Control { C_A, C_B, C_X, C_Y, C_LB, C_RB, C_LT, C_RT, C_START, C_BACK, C_LTHUMB, C_RTHUMB,
               C_DUP, C_DDOWN, C_DLEFT, C_DRIGHT, C_LUP, C_LDOWN, C_LLEFT, C_LRIGHT, C_RUP, C_RDOWN, C_RLEFT, C_RRIGHT, C_COUNT };
static const char* kControlNames[C_COUNT] = { "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "Start", "Back", "LeftStickClick", "RightStickClick",
    "DPadUp", "DPadDown", "DPadLeft", "DPadRight", "LeftStickUp", "LeftStickDown", "LeftStickLeft", "LeftStickRight",
    "RightStickUp", "RightStickDown", "RightStickLeft", "RightStickRight" };
static const WORD kControlBits[C_COUNT] = { A, B, X, Y, LB, RB, 0, 0, START, BACK, LTHUMB, RTHUMB, UP, DOWN, LEFT, RIGHT };
enum { WHEEL_UP = 0x1000, WHEEL_DOWN = 0x1001 };   // pseudo key codes for the mouse wheel

// default bindings (PC-style)
static const char* kDefaults[C_COUNT] = {
    "Space, Enter",            // A
    "Backspace, C",            // B
    "R",                       // X
    "F",                       // Y
    "Q",                       // LB
    "E",                       // RB
    "MouseRight",              // LT
    "MouseLeft",               // RT
    "Escape",                  // Start
    "Tab",                     // Back
    "LeftShift",               // left stick click
    "MouseMiddle, V",          // right stick click
    "Up, 1, WheelUp",          // D-pad up
    "Down, 2, WheelDown",      // D-pad down
    "Left, 3",                 // D-pad left
    "Right, 4",                // D-pad right
    "W", "S", "A", "D",        // left stick
    "Numpad8", "Numpad2", "Numpad4", "Numpad6" };   // right stick (the mouse also moves it)

struct KeyName { const char* name; int code; };
static const KeyName kKeyNames[] = {
    { "MouseLeft", VK_LBUTTON }, { "MouseRight", VK_RBUTTON }, { "MouseMiddle", VK_MBUTTON }, { "Mouse4", VK_XBUTTON1 }, { "Mouse5", VK_XBUTTON2 },
    { "WheelUp", WHEEL_UP }, { "WheelDown", WHEEL_DOWN },
    { "Space", VK_SPACE }, { "Enter", VK_RETURN }, { "Escape", VK_ESCAPE }, { "Esc", VK_ESCAPE }, { "Tab", VK_TAB }, { "Backspace", VK_BACK },
    { "LeftShift", VK_LSHIFT }, { "RightShift", VK_RSHIFT }, { "LeftCtrl", VK_LCONTROL }, { "RightCtrl", VK_RCONTROL },
    { "CapsLock", VK_CAPITAL }, { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
    { "Insert", VK_INSERT }, { "Delete", VK_DELETE }, { "Home", VK_HOME }, { "End", VK_END }, { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT },
    { "Numpad0", VK_NUMPAD0 }, { "Numpad1", VK_NUMPAD1 }, { "Numpad2", VK_NUMPAD2 }, { "Numpad3", VK_NUMPAD3 }, { "Numpad4", VK_NUMPAD4 },
    { "Numpad5", VK_NUMPAD5 }, { "Numpad6", VK_NUMPAD6 }, { "Numpad7", VK_NUMPAD7 }, { "Numpad8", VK_NUMPAD8 }, { "Numpad9", VK_NUMPAD9 },
    { "F1", VK_F1 }, { "F2", VK_F2 }, { "F3", VK_F3 }, { "F4", VK_F4 }, { "F5", VK_F5 }, { "F6", VK_F6 }, { "F7", VK_F7 }, { "F8", VK_F8 },
    { "F9", VK_F9 }, { "F11", VK_F11 }, { "F12", VK_F12 },
    { "Comma", VK_OEM_COMMA }, { "Period", VK_OEM_PERIOD }, { "Slash", VK_OEM_2 }, { "Semicolon", VK_OEM_1 }, { "Quote", VK_OEM_7 },
    { "LeftBracket", VK_OEM_4 }, { "RightBracket", VK_OEM_6 }, { "Backslash", VK_OEM_5 }, { "Minus", VK_OEM_MINUS }, { "Equals", VK_OEM_PLUS },
    { "Backquote", VK_OEM_3 } };

static std::string Trim(std::string t)
{
    size_t a = t.find_first_not_of(" \t\r\n"), b = t.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
}
static int ParseKey(const std::string& n)
{
    if (n.size() == 1 && ((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= '0' && n[0] <= '9'))) return n[0];
    if (n.size() == 1 && n[0] >= 'a' && n[0] <= 'z') return n[0] - 32;
    for (auto& k : kKeyNames) if (_stricmp(k.name, n.c_str()) == 0) return k.code;
    return 0;
}

struct Bindings
{
    std::vector<int> keys[C_COUNT];
    float mouseSensitivity = 1.0f;   // 1.0: about 1000 mouse counts per second = full stick
    bool invertY = false;
    bool mouseEnabled = true;
};
static Bindings g_bind;

static void ParseList(Control c, const std::string& list, const std::string& where)
{
    g_bind.keys[c].clear();
    size_t p = 0;
    while (p <= list.size())
    {
        size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
        std::string n = Trim(list.substr(p, q - p));
        if (!n.empty())
        {
            int code = ParseKey(n);
            if (code) g_bind.keys[c].push_back(code);
            else Log("   input: %s: unknown key name \"%s\" (ignored)\n", where.c_str(), n.c_str());
        }
        p = q + 1;
    }
}

static void LoadBindings()
{
    static bool loaded = false; if (loaded) return; loaded = true;
    for (int c = 0; c < C_COUNT; c++) ParseList((Control)c, kDefaults[c], "defaults");
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string path = exe; path = path.substr(0, path.find_last_of("\\/") + 1) + "keybinds.ini";
    FILE* f = fopen(path.c_str(), "r");
    if (!f)
    {
        if ((f = fopen(path.c_str(), "w")))
        {
            fprintf(f, "; Saints Row PC keyboard and mouse bindings. Edit and restart the game.\n"
                       "; Each pad control takes a comma-separated list of keys. Letters and digits are written as they are (W, 1);\n"
                       "; other names: MouseLeft MouseRight MouseMiddle Mouse4 Mouse5 WheelUp WheelDown Space Enter Escape Tab Backspace\n"
                       "; LeftShift RightShift LeftCtrl RightCtrl CapsLock Up Down Left Right Insert Delete Home End PageUp PageDown\n"
                       "; Numpad0-Numpad9 F1-F9 F11 F12 Comma Period Slash Semicolon Quote LeftBracket RightBracket Backslash Minus\n"
                       "; Equals Backquote. Leave a control empty to unbind it. (Alt is reserved: it releases the mouse.)\n\n"
                       "[Mouse]\n"
                       "; mouse movement moves the right stick (camera). Sensitivity 1.0 = default; higher turns faster.\n"
                       "Enabled = 1\nSensitivity = 1.0\nInvertY = 0\n\n[Bindings]\n");
            for (int c = 0; c < C_COUNT; c++) fprintf(f, "%s = %s\n", kControlNames[c], kDefaults[c]);
            fclose(f);
            Log("   input: wrote default key bindings to %s\n", path.c_str());
        }
        return;
    }
    char line[512]; int lineNo = 0;
    while (fgets(line, sizeof(line), f))
    {
        lineNo++;
        std::string t = Trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string name = Trim(t.substr(0, eq)), value = Trim(t.substr(eq + 1));
        std::string where = "keybinds.ini line " + std::to_string(lineNo);
        if (_stricmp(name.c_str(), "Sensitivity") == 0) { g_bind.mouseSensitivity = (float)atof(value.c_str()); continue; }
        if (_stricmp(name.c_str(), "InvertY") == 0) { g_bind.invertY = atoi(value.c_str()) != 0; continue; }
        if (_stricmp(name.c_str(), "Enabled") == 0) { g_bind.mouseEnabled = atoi(value.c_str()) != 0; continue; }
        int c = 0; while (c < C_COUNT && _stricmp(kControlNames[c], name.c_str()) != 0) c++;
        if (c == C_COUNT) { Log("   input: %s: unknown control \"%s\" (ignored)\n", where.c_str(), name.c_str()); continue; }
        ParseList((Control)c, value, where);
    }
    fclose(f);
    Log("   input: key bindings from %s (mouse %s, sensitivity %.2f%s)\n", path.c_str(), g_bind.mouseEnabled ? "on" : "off",
        g_bind.mouseSensitivity, g_bind.invertY ? ", Y inverted" : "");
}

// ---- keyboard + mouse -> pad for player 1 (only while our window is in front) ----
static int g_wheelUpHold = 0, g_wheelDownHold = 0;   // polls left to hold the wheel "button" down
static bool CodeDown(int code)
{
    if (code == WHEEL_UP) return g_wheelUpHold > 0;
    if (code == WHEEL_DOWN) return g_wheelDownHold > 0;
    if (code == VK_LBUTTON || code == VK_RBUTTON || code == VK_MBUTTON || code == VK_XBUTTON1 || code == VK_XBUTTON2)
        return IsMouseCaptured() && Key(code);   // the click that captures the mouse does not count
    return Key(code);
}
static bool ControlDown(Control c) { for (int k : g_bind.keys[c]) if (CodeDown(k)) return true; return false; }

static SHORT StickAxis(bool neg, bool pos) { return (SHORT)((pos ? 32767 : 0) - (neg ? 32767 : 0)); }

static bool KeyboardMousePad(XINPUT_GAMEPAD_& g)
{
    LoadBindings();
    if (!IsGameWindowFocused()) { int dx, dy, w; TakeMouseInput(dx, dy, w); return false; }

    // mouse wheel: each notch holds its binding for 3 polls (the game must see it pressed and released)
    int dx = 0, dy = 0, wheel = 0; TakeMouseInput(dx, dy, wheel);
    if (g_wheelUpHold > 0) g_wheelUpHold--; if (g_wheelDownHold > 0) g_wheelDownHold--;
    if (g_wheelUpHold == 0 && g_wheelDownHold == 0)
    {
        if (wheel > 0) g_wheelUpHold = 3; else if (wheel < 0) g_wheelDownHold = 3;
    }

    for (int c = 0; c < C_COUNT; c++) if (kControlBits[c] && ControlDown((Control)c)) g.wButtons |= kControlBits[c];
    if (ControlDown(C_LT)) g.bLeftTrigger = 255;
    if (ControlDown(C_RT)) g.bRightTrigger = 255;
    g.sThumbLX = StickAxis(ControlDown(C_LLEFT), ControlDown(C_LRIGHT));
    g.sThumbLY = StickAxis(ControlDown(C_LDOWN), ControlDown(C_LUP));
    g.sThumbRX = StickAxis(ControlDown(C_RLEFT), ControlDown(C_RRIGHT));
    g.sThumbRY = StickAxis(ControlDown(C_RDOWN), ControlDown(C_RUP));

    // mouse movement -> right stick. The game reads a stick as a turn rate, so the mouse's speed (counts per second)
    // becomes the deflection, smoothed over a few polls, and lifted past the game's dead zone so small moves register.
    static auto last = std::chrono::steady_clock::now();
    static float vx = 0, vy = 0;
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last).count(); last = now;
    if (dt <= 0.0f || dt > 0.25f) dt = 1.0f / 30.0f;
    if (g_bind.mouseEnabled && IsMouseCaptured())
    {
        float tx = dx / dt, ty = dy / dt;            // counts per second
        float k = std::min(1.0f, dt * 25.0f);        // smoothing (~40 ms)
        vx += (tx - vx) * k; vy += (ty - vy) * k;
        auto toStick = [&](float v) -> SHORT
        {
            float m = std::fabs(v) * g_bind.mouseSensitivity / 1000.0f;
            if (m < 0.02f) return 0;
            const float dead = 0.27f;                // XInput's right-stick dead zone is 8689/32767
            float out = std::min(1.0f, dead + (1.0f - dead) * m);
            return (SHORT)(std::copysign(out, v) * 32767.0f);
        };
        SHORT mx = toStick(vx), my = toStick(g_bind.invertY ? vy : -vy);   // mouse down = stick down unless inverted
        if (mx) g.sThumbRX = mx;
        if (my) g.sThumbRY = my;
    }
    else { vx = vy = 0; }
    return true;
}

// Automatic testing (--press): press a button for 200 ms at each listed second after start-up ("25" = A, "25Y" = Y).
std::vector<double> g_autoPressSeconds;
std::vector<char> g_autoPressButtons;
static const auto g_inputStart = std::chrono::steady_clock::now();
static WORD AutoPress()
{
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_inputStart).count();
    // a press starts at the first poll at or after its time (the game may not poll while loading) and lasts 200 ms
    static std::vector<double> started;
    if (started.size() != g_autoPressSeconds.size()) started.assign(g_autoPressSeconds.size(), -1.0);
    for (size_t i = 0; i < g_autoPressSeconds.size(); i++)
    {
        double p = g_autoPressSeconds[i];
        if (t >= p && started[i] < 0) { started[i] = t; break; }
    }
    for (size_t i = 0; i < g_autoPressSeconds.size(); i++)
    {
        double p = g_autoPressSeconds[i];
        if (started[i] >= 0 && t < started[i] + 0.2)
        {
            char c = i < g_autoPressButtons.size() ? g_autoPressButtons[i] : 'A';
            WORD bit = c == 'B' ? B : c == 'X' ? X : c == 'Y' ? Y : c == 'S' ? START : A;
            static double s_logged = -1;
            if (s_logged != p) { s_logged = p; Log("   autotest: pressing %c at %.0f s\n", c, p); }
            return bit;
        }
    }
    return 0;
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
        if (KeyboardMousePad(k))
        {
            s.Gamepad.wButtons |= k.wButtons;
            if (k.sThumbLX) s.Gamepad.sThumbLX = k.sThumbLX; if (k.sThumbLY) s.Gamepad.sThumbLY = k.sThumbLY;
            if (k.sThumbRX) s.Gamepad.sThumbRX = k.sThumbRX; if (k.sThumbRY) s.Gamepad.sThumbRY = k.sThumbRY;
            if (k.bLeftTrigger) s.Gamepad.bLeftTrigger = k.bLeftTrigger; if (k.bRightTrigger) s.Gamepad.bRightTrigger = k.bRightTrigger;
        }
        s.Gamepad.wButtons |= AutoPress();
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
