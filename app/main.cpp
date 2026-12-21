// DeskLoupe app: hold a modifier (Win by default) and turn the mouse wheel to
// zoom the monitor under the pointer. Lives in the notification area.
//
// Settings live in %APPDATA%\DeskLoupe\settings.ini (written on first run,
// changed from the tray menu). Command-line options override it for one run:
//
//   --log <file>                 diagnostics (frame times while zoomed)
//   --settings <file>            use another settings file
//   --modifier win|ctrl+alt|win+ctrl|win+shift|alt+shift|ctrl+shift
//   --hotkey <combo>|none        toggle zoom, e.g. win+alt+z (default)
//   --magnify-cursor             draw a magnified cursor (hides the system cursor while zoomed)
//   --pan proportional|edge|center   how the view follows the pointer (edge/center need --magnify-cursor)
//   --presenter                  open the presenter window (share it in Teams/Zoom/OBS)
//   --pixels | --smooth          nearest-neighbour or smooth (default) magnification
//   --sharpness <0..1>  --linear  --invert  --grayscale  --no-hdr
//   --capture auto|duplication|wgc
//   --no-follow-focus  --no-follow-pointer
//   --step <f>  --max-zoom <z>  --zoom-response <s>  --pan-response <s>
//   --demo                       zoom the pointer's monitor to 2x for 2.5 s, then exit
//   --selftest <dir> [--at x,y] [--zoom z]   offscreen check, draws nothing on screen
//   --probe-focus <seconds>      log where the keyboard focus / caret is (needs --log)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "deskloupe/deskloupe.h"
#include "focus.hpp"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

const UINT WM_TRAY = WM_APP + 1;
const UINT WM_WHEEL = WM_APP + 2;
const UINT WM_HOOK_KEYS = WM_APP + 3;   // to the hook thread: wParam 1 = install keyboard hook, 0 = remove
const UINT kDemoTimer = 7, kMaskTimer = 8;
const int kHotkeyId = 1;
const UINT kMaskVk = 0xE8;              // unassigned virtual key

enum Menu : UINT
{
    kReset = 1, kToggle, kPresenter, kFocus, kFollow,
    kSmooth, kPixels, kSharpen, kLinear, kColorNone, kColorInvert, kColorGray, kHdr,
    kCursor, kPanProp, kPanEdge, kPanCenter,
    kCapAuto, kCapDup, kCapWgc,
    kModFirst = 100,                     // + index into kModifiers
    kOpenSettings = 200, kAutostart, kExit,
};

// Modifier keys, as flags.
enum : unsigned { M_WIN = 1, M_CTRL = 2, M_ALT = 4, M_SHIFT = 8 };
struct ModChoice { const wchar_t* name; unsigned mods; const wchar_t* label; };
const ModChoice kModifiers[] = {
    { L"win", M_WIN, L"Win" },
    { L"ctrl+alt", M_CTRL | M_ALT, L"Ctrl + Alt" },
    { L"win+ctrl", M_WIN | M_CTRL, L"Win + Ctrl" },
    { L"win+shift", M_WIN | M_SHIFT, L"Win + Shift" },
    { L"alt+shift", M_ALT | M_SHIFT, L"Alt + Shift" },
    { L"ctrl+shift", M_CTRL | M_SHIFT, L"Ctrl + Shift" },
};

struct Settings
{
    dl_config cfg{};
    unsigned mods = M_WIN;
    double step = 1.25;
    std::wstring hotkey = L"win+alt+z";
    double toggleZoom = 2.0;
};

FILE* g_logFile;
HWND g_tray;
DWORD g_hookTid;
dl_engine* g_engine;
Settings g_s;
std::wstring g_settingsPath;
std::atomic<unsigned> g_mods{ M_WIN };
bool g_masked;
HANDLE g_focusEvent;                    // a key was pressed: look for the caret
std::atomic<bool> g_focusRun{ true };

void LogLine(void*, const char* line)
{
    if (!g_logFile) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_logFile, "%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
    fflush(g_logFile);
}

void Logf(const char* fmt, ...)
{
    if (!g_logFile) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LogLine(nullptr, buf);
}

bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool ModsDown(unsigned mods)
{
    if ((mods & M_WIN) && !(Down(VK_LWIN) || Down(VK_RWIN))) return false;
    if ((mods & M_CTRL) && !Down(VK_CONTROL)) return false;
    if ((mods & M_ALT) && !Down(VK_MENU)) return false;
    if ((mods & M_SHIFT) && !Down(VK_SHIFT)) return false;
    return mods != 0;
}

// ---------------------------------------------------------------- settings

std::wstring Lower(std::wstring s)
{
    for (auto& ch : s) ch = (wchar_t)towlower(ch);
    return s;
}

const wchar_t* ModName(unsigned mods)
{
    for (auto& m : kModifiers)
        if (m.mods == mods) return m.name;
    return L"win";
}

unsigned ParseMods(const std::wstring& v)
{
    std::wstring l = Lower(v);
    for (auto& m : kModifiers)
        if (l == m.name) return m.mods;
    unsigned mods = 0;
    size_t start = 0;
    while (start <= l.size())
    {
        size_t end = l.find(L'+', start);
        std::wstring t = l.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (t == L"win") mods |= M_WIN;
        else if (t == L"ctrl" || t == L"control") mods |= M_CTRL;
        else if (t == L"alt") mods |= M_ALT;
        else if (t == L"shift") mods |= M_SHIFT;
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return mods ? mods : M_WIN;
}

// "win+alt+z" -> RegisterHotKey modifiers and key. False for "none" or junk.
bool ParseHotkey(const std::wstring& v, UINT& mods, UINT& vk)
{
    std::wstring l = Lower(v);
    mods = 0;
    vk = 0;
    if (l.empty() || l == L"none") return false;
    size_t start = 0;
    while (true)
    {
        size_t end = l.find(L'+', start);
        std::wstring t = l.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (t == L"win") mods |= MOD_WIN;
        else if (t == L"ctrl" || t == L"control") mods |= MOD_CONTROL;
        else if (t == L"alt") mods |= MOD_ALT;
        else if (t == L"shift") mods |= MOD_SHIFT;
        else if (t.size() == 1 && iswalnum(t[0])) vk = (UINT)towupper(t[0]);
        else if (t.size() >= 2 && t[0] == L'f' && _wtoi(t.c_str() + 1) >= 1 && _wtoi(t.c_str() + 1) <= 24) vk = VK_F1 + _wtoi(t.c_str() + 1) - 1;
        else if (t == L"space") vk = VK_SPACE;
        else if (t == L"minus" || t == L"-") vk = VK_OEM_MINUS;
        else if (t == L"plus" || t == L"equals" || t == L"=") vk = VK_OEM_PLUS;
        else if (t == L"0") vk = '0';
        else return false;
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return vk != 0 && mods != 0;
}

std::wstring DefaultSettingsPath()
{
    PWSTR appdata = nullptr;
    std::wstring p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)))
    {
        p = std::wstring(appdata) + L"\\DeskLoupe";
        CreateDirectoryW(p.c_str(), nullptr);
        p += L"\\settings.ini";
    }
    CoTaskMemFree(appdata);
    return p;
}

const char kTemplate[] =
    "; DeskLoupe settings. The tray menu changes most of these; edit the rest here\r\n"
    "; and restart DeskLoupe. Command-line options override this file.\r\n"
    ";\r\n"
    "; modifier       win | ctrl+alt | win+ctrl | win+shift | alt+shift | ctrl+shift\r\n"
    "; hotkey         toggles the zoom on and off, e.g. win+alt+z, ctrl+alt+f9, or none\r\n"
    "; pan            proportional | edge | center (edge/center need magnify_cursor=1)\r\n"
    "; filter         smooth | pixels;  pixels_above: switch to pixels from this zoom (0 = never)\r\n"
    "; sharpness      0 (Catmull-Rom) .. 1 (crisper edges)\r\n"
    "; color          none | invert | grayscale\r\n"
    "; capture        auto | duplication | wgc\r\n"
    "; cursor_predict draw the magnified cursor this many frames ahead (0 = off)\r\n"
    "\r\n[deskloupe]\r\n";

bool WriteTemplate(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    WriteFile(f, kTemplate, (DWORD)strlen(kTemplate), &w, nullptr);
    CloseHandle(f);
    return true;
}

std::wstring IniGet(const wchar_t* key, const std::wstring& def)
{
    wchar_t buf[256];
    GetPrivateProfileStringW(L"deskloupe", key, def.c_str(), buf, 256, g_settingsPath.c_str());
    return buf;
}
double IniNum(const wchar_t* key, double def)
{
    std::wstring v = IniGet(key, L"");
    return v.empty() ? def : _wtof(v.c_str());
}
bool IniBool(const wchar_t* key, bool def)
{
    std::wstring v = Lower(IniGet(key, L""));
    if (v.empty()) return def;
    return v == L"1" || v == L"true" || v == L"yes" || v == L"on";
}

void LoadSettings(Settings& s)
{
    dl_config& c = s.cfg;
    s.mods = ParseMods(IniGet(L"modifier", L"win"));
    s.hotkey = IniGet(L"hotkey", s.hotkey);
    s.step = std::max(1.01, IniNum(L"step", s.step));
    s.toggleZoom = std::max(1.1, IniNum(L"toggle_zoom", s.toggleZoom));
    c.max_zoom = IniNum(L"max_zoom", c.max_zoom);
    c.zoom_response = IniNum(L"zoom_response", c.zoom_response);
    c.pan_response = IniNum(L"pan_response", c.pan_response);
    c.edge_margin = IniNum(L"edge_margin", c.edge_margin);
    std::wstring pan = Lower(IniGet(L"pan", L"proportional"));
    c.pan_mode = pan == L"edge" ? DL_PAN_EDGE : pan == L"center" ? DL_PAN_CENTER : DL_PAN_PROPORTIONAL;
    c.follow_pointer = IniBool(L"follow_pointer", c.follow_pointer != 0);
    c.follow_focus = IniBool(L"follow_focus", c.follow_focus != 0);
    c.focus_response = IniNum(L"focus_response", c.focus_response);
    c.magnify_cursor = IniBool(L"magnify_cursor", c.magnify_cursor != 0);
    c.cursor_max_scale = IniNum(L"cursor_max_scale", c.cursor_max_scale);
    c.cursor_predict = IniNum(L"cursor_predict", c.cursor_predict);
    c.filter = Lower(IniGet(L"filter", L"smooth")) == L"pixels" ? DL_FILTER_PIXELS : DL_FILTER_SMOOTH;
    c.pixels_above = IniNum(L"pixels_above", c.pixels_above);
    c.sharpness = IniNum(L"sharpness", c.sharpness);
    c.linear_light = IniBool(L"linear_light", c.linear_light != 0);
    std::wstring col = Lower(IniGet(L"color", L"none"));
    c.color = col == L"invert" ? DL_COLOR_INVERT : col == L"grayscale" ? DL_COLOR_GRAYSCALE : DL_COLOR_NONE;
    c.allow_hdr = IniBool(L"hdr", c.allow_hdr != 0);
    std::wstring cap = Lower(IniGet(L"capture", L"auto"));
    c.capture = cap == L"duplication" ? DL_CAPTURE_DUPLICATION : cap == L"wgc" ? DL_CAPTURE_WGC : DL_CAPTURE_AUTO;
    c.presenter = IniBool(L"presenter", c.presenter != 0);
}

void IniPut(const wchar_t* key, const std::wstring& v) { WritePrivateProfileStringW(L"deskloupe", key, v.c_str(), g_settingsPath.c_str()); }
std::wstring Num(double v)
{
    wchar_t b[32];
    swprintf(b, 32, L"%g", v);
    return b;
}

void SaveSettings(const Settings& s)
{
    if (g_settingsPath.empty()) return;
    const dl_config& c = s.cfg;
    IniPut(L"modifier", ModName(s.mods));
    IniPut(L"hotkey", s.hotkey);
    IniPut(L"step", Num(s.step));
    IniPut(L"toggle_zoom", Num(s.toggleZoom));
    IniPut(L"max_zoom", Num(c.max_zoom));
    IniPut(L"zoom_response", Num(c.zoom_response));
    IniPut(L"pan_response", Num(c.pan_response));
    IniPut(L"edge_margin", Num(c.edge_margin));
    IniPut(L"pan", c.pan_mode == DL_PAN_EDGE ? L"edge" : c.pan_mode == DL_PAN_CENTER ? L"center" : L"proportional");
    IniPut(L"follow_pointer", Num(c.follow_pointer));
    IniPut(L"follow_focus", Num(c.follow_focus));
    IniPut(L"focus_response", Num(c.focus_response));
    IniPut(L"magnify_cursor", Num(c.magnify_cursor));
    IniPut(L"cursor_max_scale", Num(c.cursor_max_scale));
    IniPut(L"cursor_predict", Num(c.cursor_predict));
    IniPut(L"filter", c.filter == DL_FILTER_PIXELS ? L"pixels" : L"smooth");
    IniPut(L"pixels_above", Num(c.pixels_above));
    IniPut(L"sharpness", Num(c.sharpness));
    IniPut(L"linear_light", Num(c.linear_light));
    IniPut(L"color", c.color == DL_COLOR_INVERT ? L"invert" : c.color == DL_COLOR_GRAYSCALE ? L"grayscale" : L"none");
    IniPut(L"hdr", Num(c.allow_hdr));
    IniPut(L"capture", c.capture == DL_CAPTURE_DUPLICATION ? L"duplication" : c.capture == DL_CAPTURE_WGC ? L"wgc" : L"auto");
    IniPut(L"presenter", Num(c.presenter));
}

// ---------------------------------------------------------------- start with Windows

const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

std::wstring ExePath()
{
    wchar_t p[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, p, (DWORD)std::size(p));
    return std::wstring(p, n);
}

bool AutostartOn()
{
    wchar_t v[MAX_PATH * 2];
    DWORD size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"DeskLoupe", RRF_RT_REG_SZ, nullptr, v, &size) != ERROR_SUCCESS) return false;
    return Lower(v).find(Lower(ExePath())) != std::wstring::npos;
}

void SetAutostart(bool on)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on)
    {
        std::wstring cmd = L"\"" + ExePath() + L"\"";
        RegSetValueExW(k, L"DeskLoupe", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    }
    else RegDeleteValueW(k, L"DeskLoupe");
    RegCloseKey(k);
}

// ---------------------------------------------------------------- hooks

// Both hooks run on their own thread and do nothing slow: Windows silently
// drops low-level hooks that miss their deadline.
LRESULT CALLBACK MouseProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && (wp == WM_MOUSEWHEEL) && ModsDown(g_mods))
    {
        auto* m = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
        PostMessageW(g_tray, WM_WHEEL, (WPARAM)(short)HIWORD(m->mouseData), 0);
        return 1; // swallow
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool IsModifierKey(DWORD vk)
{
    switch (vk)
    {
    case VK_LWIN: case VK_RWIN: case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: case VK_CONTROL: case VK_LCONTROL:
    case VK_RCONTROL: case VK_MENU: case VK_LMENU: case VK_RMENU: case VK_CAPITAL: case VK_NUMLOCK: case VK_SCROLL:
        return true;
    }
    return false;
}

// Only notes that a typing key went down, so the focus thread can look for
// the caret. Which key it was is never stored or sent anywhere. Modifier keys
// and shortcuts (keys pressed while Win, or the zoom modifier, is held) are
// not typing and are ignored, so holding the zoom modifier never moves the view.
LRESULT CALLBACK KeyProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN))
    {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        bool typing = k->vkCode != kMaskVk && !(k->flags & LLKHF_INJECTED) && !IsModifierKey(k->vkCode) &&
                      !Down(VK_LWIN) && !Down(VK_RWIN) && !ModsDown(g_mods);
        if (typing) SetEvent(g_focusEvent);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void HookThread(HANDLE ready, bool keys)
{
    g_hookTid = GetCurrentThreadId();
    HHOOK mouse = SetWindowsHookExW(WH_MOUSE_LL, MouseProc, GetModuleHandleW(nullptr), 0);
    LogLine(nullptr, mouse ? "mouse hook installed" : "mouse hook FAILED");
    HHOOK kb = nullptr;
    auto setKeys = [&](bool on) {
        if (on && !kb) kb = SetWindowsHookExW(WH_KEYBOARD_LL, KeyProc, GetModuleHandleW(nullptr), 0);
        if (!on && kb) { UnhookWindowsHookEx(kb); kb = nullptr; }
        Logf("keyboard activity hook %s", kb ? "on (focus following)" : "off");
    };
    setKeys(keys);
    SetEvent(ready);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0)
        if (m.message == WM_HOOK_KEYS) setKeys(m.wParam != 0);
    if (kb) UnhookWindowsHookEx(kb);
    if (mouse) UnhookWindowsHookEx(mouse);
}

// Releasing Win (or Alt) with no other key in between opens Start (or the
// menu bar). Tap an unassigned virtual key while it is held so Windows treats
// it as a chord.
void MaskModifier()
{
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = kMaskVk;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// ---------------------------------------------------------------- focus following

void FocusThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        FocusProbe probe;
        RECT last{};
        while (g_focusRun)
        {
            // Auto-reset event: one wake per burst of typing.
            if (WaitForSingleObject(g_focusEvent, 500) != WAIT_OBJECT_0) continue;
            if (!g_focusRun) break;
            if (!dl_is_active(g_engine)) { last = RECT{}; continue; } // only ever look while zoomed
            Sleep(30);                             // let the application move its caret
            ResetEvent(g_focusEvent);              // keys typed meanwhile are covered by this query
            bool moved = probe.ElementChanged();
            FocusResult r = probe.Query(moved);
            // Only a caret that actually moved takes the view from the pointer.
            // A focused control is only useful if it is small (a button, a field):
            // a whole window or document would just recentre the view.
            bool compact = r.rect.right - r.rect.left <= 900 && r.rect.bottom - r.rect.top <= 400;
            if (r.ok && (compact || strcmp(r.method, "uia-element") != 0) && !EqualRect(&r.rect, &last))
            {
                last = r.rect;
                dl_set_focus_rect(g_engine, r.rect.left, r.rect.top, r.rect.right, r.rect.bottom);
            }
        }
    }
    CoUninitialize();
}

int ProbeFocus(double seconds)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        FocusProbe probe;
        Logf("probing keyboard focus for %.0f s", seconds);
        double end = GetTickCount64() / 1000.0 + seconds;
        while (GetTickCount64() / 1000.0 < end)
        {
            bool moved = probe.ElementChanged();
            ULONGLONG t0 = GetTickCount64();
            FocusResult r = probe.Query(true);
            Logf("focus: %s %ld,%ld %ldx%ld%s (%llu ms)", r.method, r.rect.left, r.rect.top, r.rect.right - r.rect.left,
                 r.rect.bottom - r.rect.top, moved ? ", new control" : "", GetTickCount64() - t0);
            Sleep(500);
        }
    }
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------- tray

void RegisterToggleHotkey()
{
    UnregisterHotKey(g_tray, kHotkeyId);
    UINT mods, vk;
    if (!ParseHotkey(g_s.hotkey, mods, vk)) { Logf("toggle hotkey: none"); return; }
    BOOL ok = RegisterHotKey(g_tray, kHotkeyId, mods | MOD_NOREPEAT, vk);
    Logf("toggle hotkey %ls %s", g_s.hotkey.c_str(), ok ? "registered" : "FAILED (taken by another program?)");
}

void UpdateTip()
{
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g_tray;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    const wchar_t* label = L"Win";
    for (auto& m : kModifiers)
        if (m.mods == g_s.mods) label = m.label;
    swprintf(nid.szTip, std::size(nid.szTip), L"DeskLoupe - hold %ls and scroll to zoom", label);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void Apply()
{
    g_mods = g_s.mods;
    dl_configure(g_engine, &g_s.cfg);
    if (g_hookTid) PostThreadMessageW(g_hookTid, WM_HOOK_KEYS, g_s.cfg.follow_focus ? 1 : 0, 0);
    SaveSettings(g_s);
    UpdateTip();
}

void ShowMenu(HWND h)
{
    dl_config& c = g_s.cfg;
    dl_stats st{};
    st.size = sizeof st;
    dl_get_stats(g_engine, &st);
    auto chk = [](bool b) { return (UINT)(MF_STRING | (b ? MF_CHECKED : 0)); };

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kReset, L"Reset zoom");
    std::wstring toggle = L"Toggle zoom";
    UINT hm, hv;
    if (ParseHotkey(g_s.hotkey, hm, hv)) toggle += L"\t" + g_s.hotkey;
    AppendMenuW(menu, MF_STRING, kToggle, toggle.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, chk(st.presenter_visible != 0), kPresenter, L"Presenter window (for screen sharing)");
    AppendMenuW(menu, chk(c.follow_focus != 0), kFocus, L"Follow keyboard focus");
    AppendMenuW(menu, chk(c.follow_pointer != 0), kFollow, L"Follow pointer across monitors");

    HMENU img = CreatePopupMenu();
    AppendMenuW(img, MF_STRING, kSmooth, L"Smooth");
    AppendMenuW(img, MF_STRING, kPixels, L"Pixels (nearest neighbour)");
    CheckMenuRadioItem(img, kSmooth, kPixels, c.filter == DL_FILTER_PIXELS ? kPixels : kSmooth, MF_BYCOMMAND);
    AppendMenuW(img, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(img, chk(c.sharpness > 0) | (c.filter == DL_FILTER_PIXELS ? MF_GRAYED : 0), kSharpen, L"Sharpen");
    AppendMenuW(img, chk(c.linear_light != 0), kLinear, L"Filter in linear light");
    AppendMenuW(img, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(img, MF_STRING, kColorNone, L"Normal colours");
    AppendMenuW(img, MF_STRING, kColorInvert, L"Invert colours");
    AppendMenuW(img, MF_STRING, kColorGray, L"Grayscale");
    CheckMenuRadioItem(img, kColorNone, kColorGray,
                       c.color == DL_COLOR_INVERT ? kColorInvert : c.color == DL_COLOR_GRAYSCALE ? kColorGray : kColorNone, MF_BYCOMMAND);
    AppendMenuW(img, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(img, chk(c.allow_hdr != 0), kHdr, L"HDR on HDR monitors");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)img, L"Image");

    HMENU cur = CreatePopupMenu();
    AppendMenuW(cur, chk(c.magnify_cursor != 0), kCursor, L"Magnify cursor");
    UINT panFlags = c.magnify_cursor ? 0 : MF_GRAYED;
    AppendMenuW(cur, MF_STRING | panFlags, kPanProp, L"Pan: follow pointer");
    AppendMenuW(cur, MF_STRING | panFlags, kPanEdge, L"Pan: at edges");
    AppendMenuW(cur, MF_STRING | panFlags, kPanCenter, L"Pan: keep centred");
    CheckMenuRadioItem(cur, kPanProp, kPanCenter,
                       c.pan_mode == DL_PAN_EDGE ? kPanEdge : c.pan_mode == DL_PAN_CENTER ? kPanCenter : kPanProp, MF_BYCOMMAND);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)cur, L"Cursor");

    HMENU mod = CreatePopupMenu();
    UINT modSel = kModFirst;
    for (UINT i = 0; i < std::size(kModifiers); ++i)
    {
        AppendMenuW(mod, MF_STRING, kModFirst + i, (std::wstring(kModifiers[i].label) + L" + wheel").c_str());
        if (kModifiers[i].mods == g_s.mods) modSel = kModFirst + i;
    }
    CheckMenuRadioItem(mod, kModFirst, kModFirst + (UINT)std::size(kModifiers) - 1, modSel, MF_BYCOMMAND);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)mod, L"Zoom with");

    HMENU cap = CreatePopupMenu();
    AppendMenuW(cap, MF_STRING, kCapAuto, L"Automatic");
    AppendMenuW(cap, MF_STRING, kCapDup, L"Desktop Duplication");
    AppendMenuW(cap, MF_STRING, kCapWgc, L"Windows.Graphics.Capture");
    CheckMenuRadioItem(cap, kCapAuto, kCapWgc,
                       c.capture == DL_CAPTURE_DUPLICATION ? kCapDup : c.capture == DL_CAPTURE_WGC ? kCapWgc : kCapAuto, MF_BYCOMMAND);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)cap, L"Capture");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_settingsPath.empty() ? MF_GRAYED : 0), kOpenSettings, L"Open settings file");
    AppendMenuW(menu, chk(AutostartOn()), kAutostart, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kExit, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(h);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
    DestroyMenu(menu); // destroys the submenus too

    bool apply = true;
    switch (cmd)
    {
    case 0: apply = false; break;
    case kReset: dl_reset(g_engine); apply = false; break;
    case kToggle: dl_toggle(g_engine, g_s.toggleZoom); apply = false; break;
    case kPresenter: c.presenter = st.presenter_visible ? 0 : 1; break;
    case kFocus: c.follow_focus = !c.follow_focus; break;
    case kFollow: c.follow_pointer = !c.follow_pointer; break;
    case kSmooth: c.filter = DL_FILTER_SMOOTH; break;
    case kPixels: c.filter = DL_FILTER_PIXELS; break;
    case kSharpen: c.sharpness = c.sharpness > 0 ? 0 : 0.5; break;
    case kLinear: c.linear_light = !c.linear_light; break;
    case kColorNone: c.color = DL_COLOR_NONE; break;
    case kColorInvert: c.color = DL_COLOR_INVERT; break;
    case kColorGray: c.color = DL_COLOR_GRAYSCALE; break;
    case kHdr: c.allow_hdr = !c.allow_hdr; break;
    case kCursor: c.magnify_cursor = !c.magnify_cursor; break;
    case kPanProp: c.pan_mode = DL_PAN_PROPORTIONAL; break;
    case kPanEdge: c.pan_mode = DL_PAN_EDGE; break;
    case kPanCenter: c.pan_mode = DL_PAN_CENTER; break;
    case kCapAuto: c.capture = DL_CAPTURE_AUTO; break;
    case kCapDup: c.capture = DL_CAPTURE_DUPLICATION; break;
    case kCapWgc: c.capture = DL_CAPTURE_WGC; break;
    case kOpenSettings:
        SaveSettings(g_s);
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + g_settingsPath + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        apply = false;
        break;
    case kAutostart: SetAutostart(!AutostartOn()); apply = false; break;
    case kExit: PostQuitMessage(0); apply = false; break;
    default:
        if (cmd >= kModFirst && cmd < kModFirst + std::size(kModifiers)) g_s.mods = kModifiers[cmd - kModFirst].mods;
        else apply = false;
    }
    if (apply) Apply();
}

LRESULT CALLBACK TrayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_WHEEL:
        if (!g_masked && (g_s.mods & (M_WIN | M_ALT))) { MaskModifier(); g_masked = true; SetTimer(h, kMaskTimer, 50, nullptr); }
        dl_zoom_by(g_engine, std::pow(g_s.step, (int)(short)wp / 120.0));
        return 0;
    case WM_HOTKEY:
        if (wp == kHotkeyId) dl_toggle(g_engine, g_s.toggleZoom);
        return 0;
    case WM_TIMER:
        if (wp == kMaskTimer && !ModsDown(g_s.mods & (M_WIN | M_ALT))) { g_masked = false; KillTimer(h, kMaskTimer); }
        if (wp == kDemoTimer) PostQuitMessage(0);
        return 0;
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONDBLCLK) dl_reset(g_engine);
        else if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) ShowMenu(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS*)
{
    dl_restore_cursor(); // never leave the system cursor hidden
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(CrashFilter);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args(argv + 1, argv + argc);
    LocalFree(argv);

    // Settings file first, then the command line on top.
    g_settingsPath = DefaultSettingsPath();
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == L"--settings") g_settingsPath = args[i + 1];
    dl_config_init(&g_s.cfg);
    if (!g_settingsPath.empty())
    {
        bool created = WriteTemplate(g_settingsPath); // only if missing
        LoadSettings(g_s);
        if (created) SaveSettings(g_s);              // list every setting with its default
    }

    bool demo = false, haveAt = false;
    std::wstring selftest;
    double probeSeconds = 0;
    POINT at{};
    double testZoom = 4.0;
    for (size_t i = 0; i < args.size(); ++i)
    {
        const std::wstring& a = args[i];
        bool more = i + 1 < args.size();
        auto next = [&] { return args[++i]; };
        dl_config& c = g_s.cfg;
        if (a == L"--demo") demo = true;
        else if (a == L"--settings" && more) ++i;
        else if (a == L"--magnify-cursor") c.magnify_cursor = 1;
        else if (a == L"--presenter") c.presenter = 1;
        else if (a == L"--pixels") c.filter = DL_FILTER_PIXELS;
        else if (a == L"--smooth") c.filter = DL_FILTER_SMOOTH;
        else if (a == L"--linear") c.linear_light = 1;
        else if (a == L"--invert") c.color = DL_COLOR_INVERT;
        else if (a == L"--grayscale") c.color = DL_COLOR_GRAYSCALE;
        else if (a == L"--no-hdr") c.allow_hdr = 0;
        else if (a == L"--no-follow-focus") c.follow_focus = 0;
        else if (a == L"--no-follow-pointer") c.follow_pointer = 0;
        else if (a == L"--log" && more) g_logFile = _wfopen(next().c_str(), L"a");
        else if (a == L"--selftest" && more) selftest = next();
        else if (a == L"--probe-focus" && more) probeSeconds = std::max(1.0, _wtof(next().c_str()));
        else if (a == L"--zoom" && more) testZoom = _wtof(next().c_str());
        else if (a == L"--at" && more) haveAt = swscanf(next().c_str(), L"%ld,%ld", &at.x, &at.y) == 2;
        else if (a == L"--step" && more) g_s.step = std::max(1.01, _wtof(next().c_str()));
        else if (a == L"--modifier" && more) g_s.mods = ParseMods(next());
        else if (a == L"--hotkey" && more) g_s.hotkey = next();
        else if (a == L"--sharpness" && more) c.sharpness = _wtof(next().c_str());
        else if (a == L"--max-zoom" && more) c.max_zoom = _wtof(next().c_str());
        else if (a == L"--zoom-response" && more) c.zoom_response = _wtof(next().c_str());
        else if (a == L"--pan-response" && more) c.pan_response = _wtof(next().c_str());
        else if (a == L"--capture" && more)
        {
            std::wstring v = Lower(next());
            c.capture = v == L"duplication" ? DL_CAPTURE_DUPLICATION : v == L"wgc" ? DL_CAPTURE_WGC : DL_CAPTURE_AUTO;
        }
        else if (a == L"--pan" && more)
        {
            std::wstring v = Lower(next());
            c.pan_mode = v == L"edge" ? DL_PAN_EDGE : v == L"center" ? DL_PAN_CENTER : DL_PAN_PROPORTIONAL;
        }
    }
    g_mods = g_s.mods;
    g_s.cfg.log = g_logFile ? LogLine : nullptr;

    if (!selftest.empty())
    {
        if (!haveAt) GetCursorPos(&at);
        int rc = dl_selftest(selftest.c_str(), at.x, at.y, testZoom, LogLine, nullptr);
        if (g_logFile) fclose(g_logFile);
        return rc;
    }
    if (probeSeconds > 0)
    {
        int rc = ProbeFocus(probeSeconds);
        if (g_logFile) fclose(g_logFile);
        return rc;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, demo ? L"Local\\DeskLoupe-demo" : L"Local\\DeskLoupe");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    Logf("DeskLoupe %s, settings %ls", dl_version(), g_settingsPath.c_str());

    WNDCLASSW wc{};
    wc.lpfnWndProc = TrayProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"DeskLoupeTray";
    RegisterClassW(&wc);
    g_tray = CreateWindowExW(0, wc.lpszClassName, L"DeskLoupe", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    g_engine = dl_create(&g_s.cfg);
    if (!g_engine) return 1;

    g_focusEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread hook, focus;
    if (!demo)
    {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hook = std::thread(HookThread, ready, g_s.cfg.follow_focus != 0);
        WaitForSingleObject(ready, 5000);
        CloseHandle(ready);
        focus = std::thread(FocusThread);
        RegisterToggleHotkey();
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g_tray;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = LoadIconW(inst, L"APPICON");
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"DeskLoupe");
    Shell_NotifyIconW(NIM_ADD, &nid);
    UpdateTip();

    if (demo)
    {
        dl_zoom_to(g_engine, 2.0);
        SetTimer(g_tray, kDemoTimer, 2500, nullptr);
    }

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    UnregisterHotKey(g_tray, kHotkeyId);
    Shell_NotifyIconW(NIM_DELETE, &nid);
    if (hook.joinable())
    {
        PostThreadMessageW(g_hookTid, WM_QUIT, 0, 0);
        hook.join();
    }
    g_focusRun = false;
    SetEvent(g_focusEvent);
    if (focus.joinable()) focus.join();
    dl_destroy(g_engine);
    CloseHandle(g_focusEvent);
    LogLine(nullptr, "exit");
    if (g_logFile) fclose(g_logFile);
    CloseHandle(mutex);
    return 0;
}
