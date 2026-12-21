// DeskLoupe app: hold the Windows key and turn the mouse wheel to zoom the
// monitor under the pointer. Lives in the notification area.
//
//   --log <file>                 diagnostics (frame times while zoomed)
//   --magnify-cursor             draw a magnified cursor (hides the system cursor while zoomed)
//   --pan proportional|edge|center   how the view follows the pointer (edge/center need --magnify-cursor)
//   --step <f>                   zoom factor per wheel notch (default 1.25)
//   --max-zoom <z>               default 20
//   --zoom-response <s>          seconds for a zoom change to settle (default 0.22)
//   --pan-response <s>           seconds for the view to catch up with the pointer (default 0.03)
//   --demo                       zoom the pointer's monitor to 2x for 2.5 s, then exit
//   --selftest <dir> [--at x,y] [--zoom z]
//                                offscreen check, draws nothing on screen

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include "deskloupe/deskloupe.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

const UINT WM_TRAY = WM_APP + 1;
const UINT WM_WHEEL = WM_APP + 2;
const UINT kDemoTimer = 7, kMaskTimer = 8;
enum Menu : UINT { kReset = 1, kCursor, kPanProp, kPanEdge, kPanCenter, kExit };

FILE* g_logFile;
HWND g_tray;
DWORD g_hookTid;
dl_engine* g_engine;
dl_config g_cfg;
double g_step = 1.25;
bool g_masked;

void LogLine(void*, const char* line)
{
    if (!g_logFile) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_logFile, "%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
    fflush(g_logFile);
}

bool WinDown() { return (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000); }

// Runs on its own thread and does nothing slow: Windows silently drops
// low-level hooks that miss their deadline.
LRESULT CALLBACK MouseProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && wp == WM_MOUSEWHEEL && WinDown())
    {
        auto* m = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
        PostMessageW(g_tray, WM_WHEEL, (WPARAM)(short)HIWORD(m->mouseData), 0);
        return 1; // swallow
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void HookThread(HANDLE ready)
{
    g_hookTid = GetCurrentThreadId();
    HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, MouseProc, GetModuleHandleW(nullptr), 0);
    LogLine(nullptr, hook ? "mouse hook installed" : "mouse hook FAILED");
    SetEvent(ready);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {}
    if (hook) UnhookWindowsHookEx(hook);
}

// Releasing Win with no other key in between opens Start. Tap an unassigned
// virtual key (0xE8) while Win is held so Windows treats it as a chord.
void MaskStart()
{
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = 0xE8;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

void ShowMenu(HWND h)
{
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kReset, L"Reset zoom");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_cfg.magnify_cursor ? MF_CHECKED : 0), kCursor, L"Magnify cursor");
    UINT panFlags = g_cfg.magnify_cursor ? 0 : MF_GRAYED;
    AppendMenuW(menu, MF_STRING | panFlags, kPanProp, L"Pan: follow pointer");
    AppendMenuW(menu, MF_STRING | panFlags, kPanEdge, L"Pan: at edges");
    AppendMenuW(menu, MF_STRING | panFlags, kPanCenter, L"Pan: keep centred");
    UINT sel = g_cfg.pan_mode == DL_PAN_EDGE ? kPanEdge : g_cfg.pan_mode == DL_PAN_CENTER ? kPanCenter : kPanProp;
    CheckMenuRadioItem(menu, kPanProp, kPanCenter, sel, MF_BYCOMMAND);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kExit, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(h);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
    DestroyMenu(menu);
    switch (cmd)
    {
    case kReset: dl_reset(g_engine); break;
    case kCursor: g_cfg.magnify_cursor = !g_cfg.magnify_cursor; dl_configure(g_engine, &g_cfg); break;
    case kPanProp: g_cfg.pan_mode = DL_PAN_PROPORTIONAL; dl_configure(g_engine, &g_cfg); break;
    case kPanEdge: g_cfg.pan_mode = DL_PAN_EDGE; dl_configure(g_engine, &g_cfg); break;
    case kPanCenter: g_cfg.pan_mode = DL_PAN_CENTER; dl_configure(g_engine, &g_cfg); break;
    case kExit: PostQuitMessage(0); break;
    }
}

LRESULT CALLBACK TrayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_WHEEL:
        if (!g_masked) { MaskStart(); g_masked = true; SetTimer(h, kMaskTimer, 50, nullptr); }
        dl_zoom_by(g_engine, std::pow(g_step, (int)(short)wp / 120.0));
        return 0;
    case WM_TIMER:
        if (wp == kMaskTimer && !WinDown()) { g_masked = false; KillTimer(h, kMaskTimer); }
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

    dl_config_init(&g_cfg);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool demo = false, haveAt = false;
    std::wstring selftest;
    POINT at{};
    double testZoom = 4.0;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring a = argv[i];
        bool more = i + 1 < argc;
        if (a == L"--demo") demo = true;
        else if (a == L"--magnify-cursor") g_cfg.magnify_cursor = 1;
        else if (a == L"--log" && more) g_logFile = _wfopen(argv[++i], L"a");
        else if (a == L"--selftest" && more) selftest = argv[++i];
        else if (a == L"--zoom" && more) testZoom = _wtof(argv[++i]);
        else if (a == L"--at" && more) haveAt = swscanf(argv[++i], L"%ld,%ld", &at.x, &at.y) == 2;
        else if (a == L"--step" && more) g_step = std::max(1.01, _wtof(argv[++i]));
        else if (a == L"--max-zoom" && more) g_cfg.max_zoom = _wtof(argv[++i]);
        else if (a == L"--zoom-response" && more) g_cfg.zoom_response = _wtof(argv[++i]);
        else if (a == L"--pan-response" && more) g_cfg.pan_response = _wtof(argv[++i]);
        else if (a == L"--pan" && more)
        {
            std::wstring v = argv[++i];
            g_cfg.pan_mode = v == L"edge" ? DL_PAN_EDGE : v == L"center" ? DL_PAN_CENTER : DL_PAN_PROPORTIONAL;
        }
    }
    LocalFree(argv);
    g_cfg.log = g_logFile ? LogLine : nullptr;

    if (!selftest.empty())
    {
        if (!haveAt) GetCursorPos(&at);
        int rc = dl_selftest(selftest.c_str(), at.x, at.y, testZoom, LogLine, nullptr);
        if (g_logFile) fclose(g_logFile);
        return rc;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, demo ? L"Local\\DeskLoupe-demo" : L"Local\\DeskLoupe");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = TrayProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"DeskLoupeTray";
    RegisterClassW(&wc);
    g_tray = CreateWindowExW(0, wc.lpszClassName, L"DeskLoupe", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    g_engine = dl_create(&g_cfg);
    if (!g_engine) return 1;

    std::thread hook;
    if (!demo)
    {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hook = std::thread(HookThread, ready);
        WaitForSingleObject(ready, 5000);
        CloseHandle(ready);
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g_tray;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = LoadIconW(inst, L"APPICON");
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"DeskLoupe - hold Win and scroll to zoom");
    Shell_NotifyIconW(NIM_ADD, &nid);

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

    Shell_NotifyIconW(NIM_DELETE, &nid);
    if (hook.joinable())
    {
        PostThreadMessageW(g_hookTid, WM_QUIT, 0, 0);
        hook.join();
    }
    dl_destroy(g_engine);
    LogLine(nullptr, "exit");
    if (g_logFile) fclose(g_logFile);
    CloseHandle(mutex);
    return 0;
}
