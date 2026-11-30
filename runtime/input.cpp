// Controller input: Xbox controllers via XInput (same button layout as the Xbox 360), plus keyboard and mouse for
// player 1 while the game window has focus. The game only understands a pad, so keys, mouse buttons and the wheel are
// bound to pad buttons, and mouse movement drives the right stick. Two layouts (on foot / driving); F1 opens a window to
// change keys and mouse settings, saved in keybinds.ini next to the exe. Click in the window to capture the mouse, Alt
// releases it.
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
#include <mutex>
#include <thread>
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

// Two layouts, because Saints Row gives the same pad buttons different jobs on foot and in a vehicle (A reloads on
// foot but accelerates in a car). The layout switches when the enter / exit vehicle key (pad Y) is pressed, or with
// the toggle key (Caps Lock by default). What each pad button does, from the game's Xbox 360 controls:
enum { MODE_FOOT = 0, MODE_DRIVE = 1 };
static const char* kModeNames[2] = { "On foot", "Driving" };
static const char* kSections[2] = { "OnFoot", "Driving" };
static const char* kActions[2][C_COUNT] = {
    { "Reload / pick up weapon (A)", "Weapon menu, hold (B)", "Jump (X)", "Enter vehicle / action (Y)", "Kick (LB)", "Sprint (RB)",
      "Left punch / melee / block (LT)", "Fire / right punch (RT)", "Pause (Start)", "Back", "Left stick click", "Right stick click",
      "Recruit / dismiss gang (D-pad up)", "Cancel mission, press twice (D-pad down)", "Previous song (D-pad left)", "Next song (D-pad right)",
      "Move forward", "Move back", "Move left", "Move right", "Look up", "Look down", "Look left", "Look right" },
    { "Accelerate (A)", "Weapon menu, hold (B)", "Brake / reverse (X)", "Exit vehicle (Y)", "Look left (LB)", "Look right (RB)",
      "Handbrake (LT)", "Attack / drive-by (RT)", "Pause (Start)", "Back", "Horn / hydraulics (left stick click)", "Nitrous / hop (right stick click)",
      "Recruit / dismiss gang (D-pad up)", "Cancel mission, press twice (D-pad down)", "Previous station (D-pad left)", "Next station (D-pad right)",
      "Stick up (menus)", "Stick down (menus)", "Steer left", "Steer right", "Look up", "Look down", "Look left", "Look right" } };
static const char* kDefaults[2][C_COUNT] = {
    { "R, Enter", "Q, Backspace", "Space", "F", "C", "LeftShift", "MouseRight", "MouseLeft", "Escape", "Tab", "", "MouseMiddle",
      "Up, 1", "Down, 2", "Left, 3, WheelDown", "Right, 4, WheelUp", "W", "S", "A", "D", "Numpad8", "Numpad2", "Numpad4", "Numpad6" },
    { "W, Enter", "Q, Backspace", "S", "F", "Z", "C", "Space", "MouseLeft", "Escape", "Tab", "H", "LeftShift, MouseMiddle",
      "Up, 1", "Down, 2", "Left, 3, WheelDown", "Right, 4, WheelUp", "", "", "A", "D", "Numpad8", "Numpad2", "Numpad4", "Numpad6" } };

struct KeyName { const char* name; int code; };
static const KeyName kKeyNames[] = {
    { "MouseLeft", VK_LBUTTON }, { "MouseRight", VK_RBUTTON }, { "MouseMiddle", VK_MBUTTON }, { "Mouse4", VK_XBUTTON1 }, { "Mouse5", VK_XBUTTON2 },
    { "WheelUp", WHEEL_UP }, { "WheelDown", WHEEL_DOWN },
    { "Space", VK_SPACE }, { "Enter", VK_RETURN }, { "Escape", VK_ESCAPE }, { "Tab", VK_TAB }, { "Backspace", VK_BACK },
    { "LeftShift", VK_LSHIFT }, { "RightShift", VK_RSHIFT }, { "LeftCtrl", VK_LCONTROL }, { "RightCtrl", VK_RCONTROL },
    { "CapsLock", VK_CAPITAL }, { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
    { "Insert", VK_INSERT }, { "Delete", VK_DELETE }, { "Home", VK_HOME }, { "End", VK_END }, { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT },
    { "Numpad0", VK_NUMPAD0 }, { "Numpad1", VK_NUMPAD1 }, { "Numpad2", VK_NUMPAD2 }, { "Numpad3", VK_NUMPAD3 }, { "Numpad4", VK_NUMPAD4 },
    { "Numpad5", VK_NUMPAD5 }, { "Numpad6", VK_NUMPAD6 }, { "Numpad7", VK_NUMPAD7 }, { "Numpad8", VK_NUMPAD8 }, { "Numpad9", VK_NUMPAD9 },
    { "F2", VK_F2 }, { "F3", VK_F3 }, { "F4", VK_F4 }, { "F5", VK_F5 }, { "F6", VK_F6 }, { "F7", VK_F7 }, { "F8", VK_F8 },
    { "F11", VK_F11 }, { "F12", VK_F12 },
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
    if (_stricmp(n.c_str(), "Esc") == 0) return VK_ESCAPE;
    for (auto& k : kKeyNames) if (_stricmp(k.name, n.c_str()) == 0) return k.code;
    return 0;
}
static std::string KeyName(int code)
{
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) return std::string(1, (char)code);
    for (auto& k : kKeyNames) if (k.code == code) return k.name;
    char b[16]; snprintf(b, sizeof b, "Key%02X", code); return b;
}

struct Settings
{
    std::vector<int> keys[2][C_COUNT];
    float sensitivity = 1.0f;        // mouse look: 1.0 = about 1000 mouse counts per second turns at full speed
    bool invertY = false;
    bool mouseEnabled = true;
    int toggleKey = VK_CAPITAL;      // switch between the on-foot and driving layouts by hand (when AutoDetect = 0)
    bool autoDetect = true;          // follow the game's own in-vehicle flag
    bool driveLookHold = true;       // driving: the mouse moves the camera only while the right mouse button is held
    bool rawCamera = false;          // experimental, parked 2026-11-30 (yaw wobbles): raw pitch + yaw feedback loop on foot
};
static Settings g_set;
static std::mutex g_setMutex;        // the F1 window edits g_set from its own thread
static std::atomic<int> g_mode{MODE_FOOT};
static std::string g_bindPath;

static void ParseList(std::vector<int>& out, const std::string& list, const std::string& where)
{
    out.clear();
    size_t p = 0;
    while (p <= list.size())
    {
        size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
        std::string n = Trim(list.substr(p, q - p));
        if (!n.empty())
        {
            int code = ParseKey(n);
            if (code) out.push_back(code);
            else Log("   input: %s: unknown key name \"%s\" (ignored)\n", where.c_str(), n.c_str());
        }
        p = q + 1;
    }
}
static std::string ListText(const std::vector<int>& keys)
{
    std::string s;
    for (size_t i = 0; i < keys.size(); i++) { if (i) s += ", "; s += KeyName(keys[i]); }
    return s;
}
static void SetDefaults(Settings& s, int mode)
{
    for (int c = 0; c < C_COUNT; c++) ParseList(s.keys[mode][c], kDefaults[mode][c], "defaults");
}

static void SaveBindingsLocked()
{
    FILE* f = fopen(g_bindPath.c_str(), "w");
    if (!f) { Log("!! input: could not write %s\n", g_bindPath.c_str()); return; }
    fprintf(f, "; Saints Row PC key and mouse settings. Easiest to change in the game: press F1.\n"
               "; Each pad control takes a comma-separated list of keys: letters and digits as they are (W, 1), or\n"
               "; MouseLeft MouseRight MouseMiddle Mouse4 Mouse5 WheelUp WheelDown Space Enter Escape Tab Backspace LeftShift\n"
               "; RightShift LeftCtrl RightCtrl CapsLock Up Down Left Right Insert Delete Home End PageUp PageDown Numpad0-9\n"
               "; F2-F8 F11 F12 Comma Period Slash Semicolon Quote LeftBracket RightBracket Backslash Minus Equals Backquote.\n"
               "; Two layouts: [OnFoot] and [Driving]. AutoDetect = 1 follows the game (in a vehicle or not); with 0, the\n"
               "; enter/exit vehicle key (Y) or ToggleMode switch by hand. Alt releases the mouse, F1 opens the settings window.\n\n"
               "[General]\nVersion = 2\nAutoDetect = %d\nToggleMode = %s\n\n[Mouse]\nEnabled = %d\nSensitivity = %.2f\nInvertY = %d\n"
               "; 1: while driving, the mouse turns the camera only while the right mouse button is held\nDrivingMouseLookHold = %d\n"
               "; experimental: 1 = on foot, raw mouse up/down and a yaw feedback loop (left/right still wobbles)\nRawCameraExperimental = %d\n",
            g_set.autoDetect ? 1 : 0, KeyName(g_set.toggleKey).c_str(), g_set.mouseEnabled ? 1 : 0, g_set.sensitivity, g_set.invertY ? 1 : 0,
            g_set.driveLookHold ? 1 : 0, g_set.rawCamera ? 1 : 0);
    for (int m = 0; m < 2; m++)
    {
        fprintf(f, "\n[%s]\n", kSections[m]);
        for (int c = 0; c < C_COUNT; c++) fprintf(f, "%s = %s\n", kControlNames[c], ListText(g_set.keys[m][c]).c_str());
    }
    fclose(f);
}

static void LoadBindings()
{
    static bool loaded = false; if (loaded) return; loaded = true;
    std::lock_guard<std::mutex> lk(g_setMutex);
    for (int m = 0; m < 2; m++) SetDefaults(g_set, m);
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    g_bindPath = exe; g_bindPath = g_bindPath.substr(0, g_bindPath.find_last_of("\\/") + 1) + "keybinds.ini";
    FILE* f = fopen(g_bindPath.c_str(), "r");
    int version = 0, section = -1;   // -1 general / mouse, 0 on foot, 1 driving
    if (f)
    {
        char line[512]; int lineNo = 0;
        while (fgets(line, sizeof(line), f))
        {
            lineNo++;
            std::string t = Trim(line);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;
            if (t[0] == '[') { section = _stricmp(t.c_str(), "[OnFoot]") == 0 ? 0 : _stricmp(t.c_str(), "[Driving]") == 0 ? 1 : -1; continue; }
            size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            std::string name = Trim(t.substr(0, eq)), value = Trim(t.substr(eq + 1));
            std::string where = "keybinds.ini line " + std::to_string(lineNo);
            if (section < 0)
            {
                if (_stricmp(name.c_str(), "Version") == 0) version = atoi(value.c_str());
                else if (_stricmp(name.c_str(), "Sensitivity") == 0) g_set.sensitivity = std::clamp((float)atof(value.c_str()), 0.05f, 10.0f);
                else if (_stricmp(name.c_str(), "InvertY") == 0) g_set.invertY = atoi(value.c_str()) != 0;
                else if (_stricmp(name.c_str(), "Enabled") == 0) g_set.mouseEnabled = atoi(value.c_str()) != 0;
                else if (_stricmp(name.c_str(), "ToggleMode") == 0) { int k = ParseKey(value); if (k) g_set.toggleKey = k; }
                else if (_stricmp(name.c_str(), "AutoDetect") == 0) g_set.autoDetect = atoi(value.c_str()) != 0;
                else if (_stricmp(name.c_str(), "DrivingMouseLookHold") == 0) g_set.driveLookHold = atoi(value.c_str()) != 0;
                else if (_stricmp(name.c_str(), "RawCameraExperimental") == 0) g_set.rawCamera = atoi(value.c_str()) != 0;
                continue;
            }
            if (version < 2) continue;
            int c = 0; while (c < C_COUNT && _stricmp(kControlNames[c], name.c_str()) != 0) c++;
            if (c == C_COUNT) { Log("   input: %s: unknown control \"%s\" (ignored)\n", where.c_str(), name.c_str()); continue; }
            ParseList(g_set.keys[section][c], value, where);
        }
        fclose(f);
    }
    if (!f || version < 2)
    {
        // no file, or the old single-layout file: write the two-layout defaults (mouse settings are kept)
        SaveBindingsLocked();
        Log("   input: wrote %s key bindings to %s\n", f ? "new two-layout" : "default", g_bindPath.c_str());
    }
    else Log("   input: key bindings from %s (mouse %s, sensitivity %.2f%s)\n", g_bindPath.c_str(), g_set.mouseEnabled ? "on" : "off",
             g_set.sensitivity, g_set.invertY ? ", Y inverted" : "");
}

const char* InputModeName() { return kModeNames[g_mode.load()]; }   // shown in the window title (video.cpp)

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
static bool ControlDown(int mode, Control c) { for (int k : g_set.keys[mode][c]) if (CodeDown(k)) return true; return false; }

static SHORT StickAxis(bool neg, bool pos) { return (SHORT)((pos ? 32767 : 0) - (neg ? 32767 : 0)); }

// ---- raw mouse camera (on foot) ----
// Found with the F11 / F8 camera searches (2026-11-30): the on-foot camera angles live at fixed addresses, in radians.
//   yaw   0x83B92CC8: -pi..pi, grows when turning right (0x8370E438 moves the opposite way - a derived copy)
//   pitch 0x827D98D8: grows when looking down; writes to it stick (F7/F6 test: the game kept the value)
// Each poll we add the mouse movement to these instead of sending a stick. Every write is checked on the next poll: if
// the game overwrote an axis on most polls (it keeps its own copy elsewhere), that axis falls back to the stick.
namespace rawcam {
constexpr uint32_t kYaw = 0x83B92CC8, kPitch = 0x827D98D8;
constexpr float kRadPerCount = 0.0025f;     // at sensitivity 1.0: about 2500 counts for a full turn
constexpr float kPi = 3.14159265f;
struct Axis { uint32_t addr; const char* name; bool written = false; float last = 0; int writes = 0, kept = 0, lost = 0; bool failed = false; };
// Run 2026-11-30 12:45: pitch works. Yaw writes were "kept" but the camera did not turn - 0x83B92CC8 is a copy the
// game writes from the real heading (it sat at -0.785 = -pi/4), not the source. Yaw stays on the stick for now.
static Axis s_axis[2] = { { kYaw, "yaw" }, { kPitch, "pitch" } };
static bool s_init = (s_axis[0].failed = true);
static float Read(uint32_t a) { uint32_t v = LD32(a); float f; memcpy(&f, &v, 4); return f; }
static void Write(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); ST32(a, v); }
// returns true when this axis was turned by the mouse (so the stick for it stays at 0)
static bool Turn(Axis& ax, float delta)
{
    if (ax.failed) return false;
    float cur = Read(ax.addr);
    if (!std::isfinite(cur) || std::fabs(cur) > 7.0f) { ax.written = false; return false; }   // not set up / not this camera
    if (ax.written)
    {
        // between polls the game itself may move the camera a little (auto-centre, aim assist); a big jump means it
        // replaced our value with its own
        if (std::fabs(cur - ax.last) < 0.25f) ax.kept++; else ax.lost++;
        if (ax.kept + ax.lost >= 60 && ax.lost * 2 > ax.kept + ax.lost)
        {
            ax.failed = true;
            Log("   input: raw camera - the game overwrites %s (kept %d, overwritten %d) - that axis is back on the stick\n", ax.name, ax.kept, ax.lost);
            return false;
        }
    }
    float v = cur + delta;
    if (ax.addr == kYaw) { while (v > kPi) v -= 2 * kPi; while (v < -kPi) v += 2 * kPi; }
    else v = std::clamp(v, -1.30f, 1.30f);
    if (delta != 0.0f) { Write(ax.addr, v); ax.writes++; ax.last = v; ax.written = true; }
    else { ax.last = cur; ax.written = true; }
    return true;
}
// Yaw: the real heading could not be found (two heading searches, 2026-11-30), but 0x83B92CC8 reliably follows it.
// So the mouse moves a target heading 1:1 and the right stick X is steered each poll to close the gap between the
// target and where the camera actually faces (a feedback loop). The game's own turn speed limit still applies, so a
// very fast flick catches up over a few frames instead of instantly.
struct YawLoop
{
    bool active = false;
    float target = 0, lastCopy = 0, vel = 0;      // vel: measured camera turn rate (rad/s), smoothed
    float stuckTime = 0;                          // stick held but the copy not moving (aiming, cutscene, menu)
    float sinceChange = 0;                        // time since the copy last changed (the game updates it once a frame)
    // stats for the log
    int polls = 0, saturated = 0, flips = 0, lastSign = 0; float errSum = 0, errMax = 0, velMax = 0;
};
static YawLoop s_yaw;
static float WrapPi(float x) { while (x > kPi) x -= 2 * kPi; while (x < -kPi) x += 2 * kPi; return x; }
// returns the stick X value to send
static SHORT YawStep(float dx, float dt)
{
    YawLoop& y = s_yaw;
    float copy = Read(kYaw);
    if (!std::isfinite(copy) || std::fabs(copy) > 3.2f) { y.active = false; return 0; }
    if (!y.active) { y.active = true; y.target = copy; y.lastCopy = copy; y.vel = 0; y.stuckTime = 0; y.sinceChange = 0; }
    float step = WrapPi(copy - y.lastCopy);
    y.lastCopy = copy;
    if (std::fabs(step) > 0.6f) { y.target = copy; y.vel = 0; step = 0; }   // camera was reset (cutscene, respawn): follow it
    // turn rate per game frame: the game polls the pad several times a frame, so per-poll steps are mostly 0 then
    // one jump (the 30-60 rad/s "fastest turn" readings were that noise, and fed the wobble)
    y.sinceChange += dt;
    if (step != 0.0f)
    {
        float v = step / std::max(y.sinceChange, 1.0f / 120.0f);
        y.vel += (v - y.vel) * 0.5f;
        y.sinceChange = 0;
    }
    else if (y.sinceChange > 0.1f) y.vel = 0;                         // not moving
    y.target = WrapPi(y.target + dx);
    float err = WrapPi(y.target - copy);
    const float maxLag = 1.5f;                                        // never more than ~85 degrees behind
    if (err > maxLag) { y.target = WrapPi(copy + maxLag); err = maxLag; }
    if (err < -maxLag) { y.target = WrapPi(copy - maxLag); err = -maxLag; }
    // damping: aim at where the camera will be ~120 ms from now (the game reacts to the stick a frame or two late),
    // so it does not overshoot and swing back
    float e = err - y.vel * 0.12f;
    SHORT out = 0;
    if (std::fabs(e) > 0.01f)                                         // closer than ~0.6 degrees: leave it
    {
        const float dead = 0.27f, full = 0.6f;                        // full stick when 0.6 rad (35 degrees) behind
        float m = std::min(1.0f, dead + (1.0f - dead) * std::fabs(e) / full);
        out = (SHORT)(std::copysign(m, e) * 32767.0f);
        if (m >= 1.0f) y.saturated++;
    }
    // stick pushed but the copy not moving for 0.4 s: the copy is not this camera right now - stop chasing
    if (out && std::fabs(step) < 1e-5f) y.stuckTime += dt; else y.stuckTime = 0;
    if (y.stuckTime > 0.4f) { y.target = copy; y.stuckTime = 0; out = 0; }
    int sign = out > 0 ? 1 : out < 0 ? -1 : 0;
    if (sign && y.lastSign && sign != y.lastSign) y.flips++;          // stick reversed: the wobble measure
    if (sign) y.lastSign = sign;
    y.polls++; y.errSum += std::fabs(err); y.errMax = std::max(y.errMax, std::fabs(err)); y.velMax = std::max(y.velMax, std::fabs(y.vel));
    return out;
}

static void Report()
{
    static auto s_last = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (now - s_last < std::chrono::seconds(10)) return;
    s_last = now;
    YawLoop& y = s_yaw;
    Log("   input: raw camera - yaw loop: %d polls, lag avg %.3f max %.3f rad, full stick %d%%, stick reversals %d, fastest turn %.2f rad/s; "
        "pitch %.3f (writes %d, kept %d, overwritten %d%s)\n",
        y.polls, y.polls ? y.errSum / y.polls : 0.0f, y.errMax, y.polls ? y.saturated * 100 / y.polls : 0, y.flips, y.velMax,
        Read(kPitch), s_axis[1].writes, s_axis[1].kept, s_axis[1].lost, s_axis[1].failed ? ", OFF" : "");
    y.polls = y.saturated = y.flips = 0; y.errSum = y.errMax = y.velMax = 0;
}
} // namespace rawcam

static bool KeyboardMousePad(XINPUT_GAMEPAD_& g)
{
    LoadBindings();
    if (!IsGameWindowFocused()) { int dx, dy, w; TakeMouseInput(dx, dy, w); return false; }
    std::lock_guard<std::mutex> lk(g_setMutex);

    // mouse wheel: each notch holds its binding for 3 polls (the game must see it pressed and released)
    int dx = 0, dy = 0, wheel = 0; TakeMouseInput(dx, dy, wheel);
    if (g_wheelUpHold > 0) g_wheelUpHold--; if (g_wheelDownHold > 0) g_wheelDownHold--;
    if (g_wheelUpHold == 0 && g_wheelDownHold == 0)
    {
        if (wheel > 0) g_wheelUpHold = 3; else if (wheel < 0) g_wheelDownHold = 3;
    }

    // layout switching. Automatic: the game keeps "player is in a vehicle" at fixed addresses in its data section
    // (found with the F10 memory search, 2026-11-30: 0x82911A84 and 0x8372CDBC both 0 on foot, 1 in a vehicle, over
    // 8 snapshots). We follow 0x82911A84 and log once if the two ever disagree. Values other than 0 / 1 (before the
    // game has set them up) leave the layout alone. With AutoDetect = 0: the enter / exit key or Caps Lock switch it.
    int mode = g_mode.load();
    static bool s_yWas = false, s_toggleWas = false;
    bool yNow = ControlDown(mode, C_Y), toggleNow = Key(g_set.toggleKey);
    if (g_set.autoDetect)
    {
        uint32_t a = LD32(0x82911A84), b = LD32(0x8372CDBC);
        if (a <= 1)
        {
            static bool s_warned = false;
            if (a != b && b <= 1 && !s_warned) { s_warned = true; Log("   input: the two in-vehicle flags disagree (%u / %u) - following 0x82911A84\n", a, b); }
            int want = a ? MODE_DRIVE : MODE_FOOT;
            if (want != mode) { g_mode = want; Log("   input: %s - %s layout\n", want ? "in a vehicle" : "on foot", kModeNames[want]); }
            mode = want;
        }
    }
    else if ((yNow && !s_yWas) || (toggleNow && !s_toggleWas))
    {
        g_mode = mode ^ 1;
        Log("   input: keys switched to the %s layout (%s)\n", kModeNames[mode ^ 1], toggleNow && !s_toggleWas ? "toggle key" : "enter / exit vehicle");
    }
    s_yWas = yNow; s_toggleWas = toggleNow;

    for (int c = 0; c < C_COUNT; c++) if (kControlBits[c] && ControlDown(mode, (Control)c)) g.wButtons |= kControlBits[c];
    if (ControlDown(mode, C_LT)) g.bLeftTrigger = 255;
    if (ControlDown(mode, C_RT)) g.bRightTrigger = 255;
    g.sThumbLX = StickAxis(ControlDown(mode, C_LLEFT), ControlDown(mode, C_LRIGHT));
    g.sThumbLY = StickAxis(ControlDown(mode, C_LDOWN), ControlDown(mode, C_LUP));
    g.sThumbRX = StickAxis(ControlDown(mode, C_RLEFT), ControlDown(mode, C_RRIGHT));
    g.sThumbRY = StickAxis(ControlDown(mode, C_RDOWN), ControlDown(mode, C_RUP));

    // mouse movement -> right stick. The game reads a stick as a turn rate, so the mouse's speed (counts per second)
    // becomes the deflection. Light smoothing (~15 ms) so it responds at once but does not jitter between polls; small
    // movements are lifted past the game's dead zone so they register; the response is linear above it.
    static auto last = std::chrono::steady_clock::now();
    static float vx = 0, vy = 0;
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last).count(); last = now;
    if (dt <= 0.0f || dt > 0.25f) dt = 1.0f / 30.0f;
    // driving: by default the mouse only looks around while the right button is held (moving the camera while
    // driving was turning the car - see the log line below)
    bool mouseLook = g_set.mouseEnabled && IsMouseCaptured();
    if (mode == MODE_DRIVE && g_set.driveLookHold && !Key(VK_RBUTTON)) mouseLook = false;
    bool rawX = false, rawY = false;
    if (mouseLook && mode == MODE_FOOT && g_set.rawCamera)
    {
        extern void PatchCameraTunables(); PatchCameraTunables();
        float k = rawcam::kRadPerCount * g_set.sensitivity;
        g.sThumbRX = rawcam::YawStep(dx * k, dt) ?: g.sThumbRX;    // keys bound to the right stick still work when idle
        rawX = true;
        rawY = rawcam::Turn(rawcam::s_axis[1], (g_set.invertY ? -dy : dy) * k);   // mouse up = look up unless inverted
        rawcam::Report();
        if (rawX && rawY) { dx = 0; dy = 0; }
        else { if (rawX) dx = 0; if (rawY) dy = 0; }
    }
    else { for (auto& a : rawcam::s_axis) a.written = false; rawcam::s_yaw.active = false; }
    if (mode == MODE_DRIVE)
    {   // for the next step: do the on-foot angles still move in a vehicle? (every 10 s)
        static auto s_lastDrive = std::chrono::steady_clock::time_point{};
        if (now - s_lastDrive > std::chrono::seconds(10))
        { s_lastDrive = now; Log("   input: driving - on-foot camera values: yaw %.3f pitch %.3f\n", rawcam::Read(rawcam::kYaw), rawcam::Read(rawcam::kPitch)); }
    }
    if (mouseLook && !(rawX && rawY))
    {
        float tx = dx / dt, ty = dy / dt;            // counts per second
        float k = std::min(1.0f, dt / 0.015f);
        vx += (tx - vx) * k; vy += (ty - vy) * k;
        auto toStick = [&](float v) -> SHORT
        {
            float m = std::fabs(v) * g_set.sensitivity / 1000.0f;
            if (m < 0.01f) return 0;
            const float dead = 0.27f;                // XInput's right-stick dead zone is 8689/32767
            float out = std::min(1.0f, dead + (1.0f - dead) * m);
            return (SHORT)(std::copysign(out, v) * 32767.0f);
        };
        SHORT mx = toStick(vx), my = toStick(g_set.invertY ? vy : -vy);   // mouse down = stick down unless inverted
        if (mx && !rawX) g.sThumbRX = mx;
        if (my && !rawY) g.sThumbRY = my;
    }
    else { vx = vy = 0; }
    // diagnostics: while driving, what we send for both sticks (once a second while the right stick is moved)
    if (mode == MODE_DRIVE && (g.sThumbRX || g.sThumbRY))
    {
        static auto s_last = std::chrono::steady_clock::time_point{};
        if (now - s_last > std::chrono::seconds(1))
        {
            s_last = now;
            Log("   input: driving, sticks sent: left %d,%d right %d,%d (left-stick keys %s)\n", g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY,
                (g.sThumbLX || g.sThumbLY) ? "held" : "not held");
        }
    }
    return true;
}

// ---- F1: the key bindings window ----
// A plain Windows window on its own thread: pick a layout, select an action, "Set key" and press any key or mouse
// button (or roll the wheel). Changes apply at once; "Save" writes keybinds.ini. Mouse sensitivity and invert Y too.
namespace bindui {
enum { ID_FOOT = 100, ID_DRIVE, ID_LIST, ID_SET, ID_ADD, ID_CLEAR, ID_DEFAULTS, ID_SENS_DOWN, ID_SENS_UP, ID_INVERT, ID_SAVE, ID_STATUS, ID_SENS, ID_DRIVELOOK, ID_RAWCAM };
static HWND s_wnd = nullptr, s_list = nullptr, s_status = nullptr, s_sens = nullptr, s_invert = nullptr, s_driveLook = nullptr, s_rawCam = nullptr;
static int s_mode = MODE_FOOT, s_capture = 0;          // capture: 0 off, 1 replace, 2 add
static bool s_was[256];

static void Fill()
{
    int sel = (int)SendMessageA(s_list, LB_GETCURSEL, 0, 0);
    SendMessageA(s_list, LB_RESETCONTENT, 0, 0);
    std::lock_guard<std::mutex> lk(g_setMutex);
    for (int c = 0; c < C_COUNT; c++)
    {
        std::string keys = ListText(g_set.keys[s_mode][c]);
        std::string row = std::string(kActions[s_mode][c]) + "\t" + (keys.empty() ? "(none)" : keys);
        SendMessageA(s_list, LB_ADDSTRING, 0, (LPARAM)row.c_str());
    }
    if (sel >= 0) SendMessageA(s_list, LB_SETCURSEL, sel, 0);
    char b[64]; snprintf(b, sizeof b, "Mouse sensitivity: %.2f", g_set.sensitivity);
    SetWindowTextA(s_sens, b);
    SendMessageA(s_invert, BM_SETCHECK, g_set.invertY ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(s_driveLook, BM_SETCHECK, g_set.driveLookHold ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(s_rawCam, BM_SETCHECK, g_set.rawCamera ? BST_CHECKED : BST_UNCHECKED, 0);
}
static void Status(const char* t) { SetWindowTextA(s_status, t); }
static void FinishCapture(int code)
{
    int c = (int)SendMessageA(s_list, LB_GETCURSEL, 0, 0);
    KillTimer(s_wnd, 1);
    if (c >= 0 && code)
    {
        std::lock_guard<std::mutex> lk(g_setMutex);
        auto& v = g_set.keys[s_mode][c];
        if (s_capture == 1) v.clear();
        if (std::find(v.begin(), v.end(), code) == v.end()) v.push_back(code);
    }
    s_capture = 0;
    Status(code ? "Key set. Select an action and press Set key, or Save when done." : "Cancelled.");
    Fill();
}
static void StartCapture(int how)
{
    if (SendMessageA(s_list, LB_GETCURSEL, 0, 0) < 0) { Status("Select an action in the list first."); return; }
    s_capture = how;
    for (int k = 0; k < 256; k++) s_was[k] = (GetAsyncKeyState(k) & 0x8000) != 0;
    SetFocus(s_wnd);
    SetTimer(s_wnd, 1, 15, nullptr);
    Status("Press a key or mouse button, or roll the wheel... (Escape cancels)");
}
static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_TIMER:
        if (s_capture)
        {
            static const int extra[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
            for (int k = 1; k < 256; k++)
            {
                bool down = (GetAsyncKeyState(k) & 0x8000) != 0;
                if (down && !s_was[k])
                {
                    if (k == VK_ESCAPE) { FinishCapture(0); return 0; }
                    bool known = (k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9');
                    for (int e : extra) if (e == k) known = true;
                    for (auto& n : kKeyNames) if (n.code == k) known = true;
                    if (known) { FinishCapture(k); return 0; }
                }
                s_was[k] = down;
            }
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (s_capture) { FinishCapture((SHORT)HIWORD(wp) > 0 ? WHEEL_UP : WHEEL_DOWN); return 0; }
        break;
    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case ID_FOOT: s_mode = MODE_FOOT; Fill(); return 0;
        case ID_DRIVE: s_mode = MODE_DRIVE; Fill(); return 0;
        case ID_SET: StartCapture(1); return 0;
        case ID_ADD: StartCapture(2); return 0;
        case ID_LIST: if (HIWORD(wp) == LBN_DBLCLK) StartCapture(1); return 0;
        case ID_CLEAR:
        {
            int c = (int)SendMessageA(s_list, LB_GETCURSEL, 0, 0);
            if (c >= 0) { std::lock_guard<std::mutex> lk(g_setMutex); g_set.keys[s_mode][c].clear(); }
            Fill(); return 0;
        }
        case ID_DEFAULTS: { std::lock_guard<std::mutex> lk(g_setMutex); SetDefaults(g_set, s_mode); } Fill(); Status("This layout is back to the defaults."); return 0;
        case ID_SENS_DOWN: case ID_SENS_UP:
        {
            std::lock_guard<std::mutex> lk(g_setMutex);
            float s = g_set.sensitivity, step = s < 1.0f ? 0.05f : 0.1f;
            g_set.sensitivity = std::clamp(LOWORD(wp) == ID_SENS_UP ? s + step : s - step, 0.05f, 10.0f);
        }
            Fill(); return 0;
        case ID_INVERT: { std::lock_guard<std::mutex> lk(g_setMutex); g_set.invertY = SendMessageA(s_invert, BM_GETCHECK, 0, 0) == BST_CHECKED; } return 0;
        case ID_DRIVELOOK: { std::lock_guard<std::mutex> lk(g_setMutex); g_set.driveLookHold = SendMessageA(s_driveLook, BM_GETCHECK, 0, 0) == BST_CHECKED; } return 0;
        case ID_RAWCAM: { std::lock_guard<std::mutex> lk(g_setMutex); g_set.rawCamera = SendMessageA(s_rawCam, BM_GETCHECK, 0, 0) == BST_CHECKED; } return 0;
        case ID_SAVE: { std::lock_guard<std::mutex> lk(g_setMutex); SaveBindingsLocked(); } Status("Saved to keybinds.ini."); return 0;
        }
        break;
    case WM_CLOSE:
        { std::lock_guard<std::mutex> lk(g_setMutex); SaveBindingsLocked(); }
        DestroyWindow(h); return 0;
    case WM_DESTROY: s_wnd = nullptr; PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, msg, wp, lp);
}
static void Thread()
{
    HINSTANCE inst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{}; wc.lpfnWndProc = Proc; wc.hInstance = inst; wc.lpszClassName = "SRKeyBindings";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassA(&wc);
    s_wnd = CreateWindowA("SRKeyBindings", "Saints Row - key bindings and mouse", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
                          CW_USEDEFAULT, CW_USEDEFAULT, 640, 690, nullptr, nullptr, inst, nullptr);
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    auto make = [&](const char* cls, const char* text, DWORD style, int x, int y, int w, int hgt, int id) {
        HWND c = CreateWindowA(cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, hgt, s_wnd, (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageA(c, WM_SETFONT, (WPARAM)font, TRUE); return c; };
    make("BUTTON", "On foot", BS_AUTORADIOBUTTON | WS_GROUP, 12, 10, 100, 22, ID_FOOT);
    make("BUTTON", "Driving", BS_AUTORADIOBUTTON, 120, 10, 100, 22, ID_DRIVE);
    SendMessageA(GetDlgItem(s_wnd, s_mode == MODE_FOOT ? ID_FOOT : ID_DRIVE), BM_SETCHECK, BST_CHECKED, 0);
    make("STATIC", "The game picks the layout itself: on foot or in a vehicle. Edit both here.", 0, 230, 8, 390, 30, 0);
    s_list = make("LISTBOX", "", WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_USETABSTOPS | LBS_NOINTEGRALHEIGHT, 12, 42, 600, 400, ID_LIST);
    int tabs[1] = { 170 }; SendMessageA(s_list, LB_SETTABSTOPS, 1, (LPARAM)tabs);
    make("BUTTON", "Set key", BS_PUSHBUTTON, 12, 450, 100, 28, ID_SET);
    make("BUTTON", "Add another key", BS_PUSHBUTTON, 118, 450, 120, 28, ID_ADD);
    make("BUTTON", "Clear", BS_PUSHBUTTON, 244, 450, 80, 28, ID_CLEAR);
    make("BUTTON", "Defaults for this layout", BS_PUSHBUTTON, 330, 450, 170, 28, ID_DEFAULTS);
    s_sens = make("STATIC", "", 0, 12, 496, 170, 22, ID_SENS);
    make("BUTTON", "-", BS_PUSHBUTTON, 186, 492, 32, 26, ID_SENS_DOWN);
    make("BUTTON", "+", BS_PUSHBUTTON, 222, 492, 32, 26, ID_SENS_UP);
    s_invert = make("BUTTON", "Invert mouse Y", BS_AUTOCHECKBOX, 280, 494, 140, 22, ID_INVERT);
    s_driveLook = make("BUTTON", "Driving: mouse looks around only while right button held", BS_AUTOCHECKBOX, 12, 574, 420, 22, ID_DRIVELOOK);
    s_rawCam = make("BUTTON", "Experimental: raw mouse camera on foot (left/right wobbles)", BS_AUTOCHECKBOX, 12, 600, 420, 22, ID_RAWCAM);
    make("BUTTON", "Save", BS_DEFPUSHBUTTON, 512, 530, 100, 30, ID_SAVE);
    s_status = make("STATIC", "Select an action and press Set key (or double-click it). Changes work at once.", 0, 12, 530, 490, 40, ID_STATUS);
    Fill();
    MSG m;
    while (GetMessageA(&m, nullptr, 0, 0) > 0)
    {
        if (s_capture && (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN || m.message == WM_CHAR)) continue;   // keys go to the capture, not the list
        TranslateMessage(&m); DispatchMessageA(&m);
    }
    UnregisterClassA("SRKeyBindings", inst);
}
} // namespace bindui

void OpenBindingsWindow()   // F1 in the game window (video.cpp)
{
    LoadBindings();
    if (bindui::s_wnd) { SetForegroundWindow(bindui::s_wnd); return; }
    bindui::s_mode = g_mode.load();
    std::thread(bindui::Thread).detach();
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
