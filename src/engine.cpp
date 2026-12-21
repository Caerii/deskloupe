// The DeskLoupe engine: one render thread that owns the captures, the
// click-through overlay (the zoom) and the optional presenter window (a
// capturable mirror for screen sharing).
//
// Per frame: wait for the last present -> apply commands -> start, move or
// end the zoom session -> pump the captures -> sample the pointer as late as
// possible -> draw and present whatever changed. When nothing changes it stops
// presenting and blocks on the capture, which wakes it on the next desktop or
// pointer update.

#include "deskloupe/deskloupe.h"
#include "deskloupe/motion.hpp"
#include "cursor.hpp"
#include "gpu.hpp"

#include <magnification.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "magnification.lib")

using namespace deskloupe;

namespace {

enum class CmdType { ZoomBy, ZoomTo, Reset, Toggle, Focus, Configure };
struct Cmd
{
    CmdType type;
    double value = 0;
    RECT rect{};
    dl_config cfg{};
};

void Sanitize(dl_config& c)
{
    dl_config d;
    dl_config_init(&d);
    auto pos = [](double v, double def) { return v >= 0 ? v : def; };
    if (!(c.max_zoom >= 1)) c.max_zoom = d.max_zoom;
    c.max_zoom = std::min(c.max_zoom, 64.0);
    c.zoom_response = pos(c.zoom_response, d.zoom_response);
    c.pan_response = pos(c.pan_response, d.pan_response);
    c.focus_response = pos(c.focus_response, d.focus_response);
    c.edge_margin = pos(c.edge_margin, d.edge_margin);
    c.cursor_predict = std::clamp(pos(c.cursor_predict, d.cursor_predict), 0.0, 4.0);
    c.pixels_above = pos(c.pixels_above, 0);
    c.sharpness = std::clamp(pos(c.sharpness, 0), 0.0, 1.0);
    if (!(c.cursor_max_scale >= 1)) c.cursor_max_scale = d.cursor_max_scale;
    if (c.pan_mode < DL_PAN_PROPORTIONAL || c.pan_mode > DL_PAN_CENTER) c.pan_mode = DL_PAN_PROPORTIONAL;
    if (c.filter < DL_FILTER_SMOOTH || c.filter > DL_FILTER_PIXELS) c.filter = DL_FILTER_SMOOTH;
    if (c.color < DL_COLOR_NONE || c.color > DL_COLOR_GRAYSCALE) c.color = DL_COLOR_NONE;
    if (c.capture < DL_CAPTURE_AUTO || c.capture > DL_CAPTURE_WGC) c.capture = DL_CAPTURE_AUTO;
    c.size = sizeof(dl_config);
}

std::atomic<bool> g_displayChanged{ false };

LRESULT CALLBACK OverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_DISPLAYCHANGE) g_displayChanged = true;
    return DefWindowProcW(h, msg, wp, lp);
}

HWND CreateOverlay()
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DeskLoupeOverlay";
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                                 WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                             wc.lpszClassName, L"DeskLoupe", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
    // The overlay must never see itself in the capture.
    BOOL ex = SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);
    Log("overlay ready, exclude-from-capture %s", ex ? "ok" : "FAILED");
    return h;
}

// The presenter window lives on its own thread, so dragging or resizing it
// (a modal loop inside DispatchMessage) never stalls the render thread.
const UINT WM_PRESENTER_DESTROY = WM_APP + 5;
struct PresenterHost
{
    std::thread thread;
    std::atomic<HWND> hwnd{ nullptr };
    std::atomic<bool> closed{ false };   // the user closed the window

    void Open(HMONITOR avoid);
    void Close()
    {
        if (HWND h = hwnd.load()) PostMessageW(h, WM_PRESENTER_DESTROY, 0, 0);
        if (thread.joinable()) thread.join();
        hwnd = nullptr;
    }
};

LRESULT CALLBACK PresenterProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    auto* st = reinterpret_cast<PresenterHost*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (msg)
    {
    case WM_CLOSE:
        if (st) st->closed = true;
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_PRESENTER_DESTROY:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = { 320, 200 };
        return 0;
    case WM_DISPLAYCHANGE:
        g_displayChanged = true;
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

BOOL CALLBACK CollectMonitor(HMONITOR m, HDC, LPRECT, LPARAM lp)
{
    reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(m);
    return TRUE;
}

// A normal, capturable window, placed on a monitor other than `avoid` if
// there is one (it must not show the monitor it sits on).
HWND CreatePresenter(PresenterHost* st, HMONITOR avoid)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = PresenterProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, L"APPICON");
    wc.lpszClassName = L"DeskLoupePresenter";
    RegisterClassW(&wc);
    std::vector<HMONITOR> mons;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitor, (LPARAM)&mons);
    HMONITOR on = avoid;
    for (HMONITOR m : mons)
        if (m != avoid) { on = m; break; }
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(on, &mi);
    const RECT& wa = mi.rcWork;
    int ww = std::min<int>(1280, (wa.right - wa.left) * 8 / 10), wh = std::min<int>(800, (wa.bottom - wa.top) * 8 / 10);
    int x = wa.left + ((wa.right - wa.left) - ww) / 2, y = wa.top + ((wa.bottom - wa.top) - wh) / 2;
    HWND h = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"DeskLoupe Presenter - share this window",
                             WS_OVERLAPPEDWINDOW, x, y, ww, wh, nullptr, nullptr, wc.hInstance, nullptr);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)st);
    ShowWindow(h, SW_SHOWNOACTIVATE);
    return h;
}

void PresenterHost::Open(HMONITOR avoid)
{
    closed = false;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread = std::thread([this, avoid, ready] {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        hwnd = CreatePresenter(this, avoid);
        SetEvent(ready);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    });
    WaitForSingleObject(ready, 3000);
    CloseHandle(ready);
}

struct FrameStats
{
    std::vector<double> ft;
    double p50 = 0, p95 = 0, fps = 0;
    int slowLogged = 0;

    void Add(double ms, double zoom, double tWait, double tPump, double tDraw, double tPresent)
    {
        ft.push_back(ms);
        double ref = p50 > 0 ? p50 : 16.7;
        if (ms > std::max(8.0, ref * 2.5) && slowLogged < 12)
        {
            ++slowLogged;
            Log("slow frame %.2f ms: wait %.2f, pump %.2f, draw %.2f, present %.2f", ms, tWait, tPump, tDraw, tPresent);
        }
        if (ft.size() < 240) return;
        std::sort(ft.begin(), ft.end());
        double sum = 0;
        for (double v : ft) sum += v;
        p50 = ft[ft.size() / 2];
        p95 = ft[ft.size() * 95 / 100];
        fps = 1000.0 * ft.size() / sum;
        Log("frames: avg %.1f fps, p50 %.2f ms, p95 %.2f ms, max %.2f ms, zoom %.2f", fps, p50, p95, ft.back(), zoom);
        ft.clear();
        slowLogged = 0;
    }
};

struct Drawn
{
    bool valid = false;
    View v;
    Quad q{};
    const void* tex = nullptr;
    UINT w = 0, h = 0;

    bool Same(const View& v2, const Quad& q2, const void* t2, UINT w2, UINT h2) const
    {
        return valid && v.ox == v2.ox && v.oy == v2.oy && v.z == v2.z && tex == t2 && w == w2 && h == h2 &&
               (!t2 || (q.x == q2.x && q.y == q2.y && q.w == q2.w && q.h == q2.h));
    }
    void Set(const View& v2, const Quad& q2, const void* t2, UINT w2, UINT h2)
    {
        valid = true; v = v2; q = q2; tex = t2; w = w2; h = h2;
    }
};

// Cursor quad with the hotspot pixel centred on its magnified pixel.
Quad CursorQuad(const CursorTex& ct, double px, double py, const View& v, double scale)
{
    double kx = ct.baseW * scale / ct.w, ky = ct.baseH * scale / ct.h;
    return { (float)(ToScreen(px, v.ox, v.z) - (ct.hotX + 0.5) * kx), (float)(ToScreen(py, v.oy, v.z) - (ct.hotY + 0.5) * ky),
             (float)(ct.w * kx), (float)(ct.h * ky) };
}

} // namespace

struct dl_engine
{
    dl_config cfg{};
    std::thread thread;
    std::atomic<bool> running{ true };
    HANDLE wake = nullptr;
    std::mutex qm;
    std::vector<Cmd> queue;
    std::atomic<double> zoom{ 1.0 };
    std::atomic<int> activeFlag{ 0 };
    std::mutex sm;
    dl_stats snap{};

    void Post(const Cmd& c)
    {
        {
            std::lock_guard<std::mutex> l(qm);
            queue.push_back(c);
        }
        SetEvent(wake);
    }
    std::vector<Cmd> Drain()
    {
        std::lock_guard<std::mutex> l(qm);
        std::vector<Cmd> v;
        v.swap(queue);
        return v;
    }
    void Run();
};

void dl_engine::Run()
{
    LogScope logScope(cfg.log, cfg.log_user);
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    dl_config c = cfg;

    HWND overlay = CreateOverlay();
    PresenterHost ph;
    HWND presenter = nullptr;
    Shaders sh;
    const bool shadersOk = sh.Compile();
    Gpu g;
    std::vector<Capture> caps;
    Swap ov, pr;
    CursorCache cursors;
    HMONITOR sessMon = nullptr, presMon = nullptr;

    auto releaseCaps = [&] {
        for (auto& cp : caps) StopCapture(cp);
        caps.clear();
    };
    auto initGpuFor = [&](HMONITOR mon) -> bool {
        OutputInfo info;
        if (!shadersOk || !FindOutput(mon, info)) return false;
        if (g.dev && memcmp(&info.luid, &g.luid, sizeof(LUID)) == 0) return true;
        releaseCaps();
        ResetSwap(ov);
        ResetSwap(pr);
        cursors.Clear();
        return InitGpu(g, info.adapter.Get(), sh);
    };
    auto capFor = [&](HMONITOR m) -> Capture* {
        for (auto& cp : caps)
            if (cp.mon == m) return &cp;   // running, or lost and being restarted
        return nullptr;
    };
    // A monitor on another GPU needs a new device, which drops every capture:
    // only a new zoom session may do that.
    auto ensureCap = [&](HMONITOR m, bool mayChangeGpu) -> Capture* {
        if (Capture* cp = capFor(m)) return cp;
        OutputInfo info;
        if (!FindOutput(m, info)) return nullptr;
        if (memcmp(&info.luid, &g.luid, sizeof(LUID)) != 0)
        {
            if (!mayChangeGpu || !initGpuFor(m)) return nullptr;
            presMon = nullptr;
        }
        Capture cp;
        if (!StartCapture(g, cp, info, c.capture, c.allow_hdr != 0)) return nullptr;
        caps.push_back(std::move(cp));
        return &caps.back();
    };

    // Warm start: device and shaders ready before the first zoom.
    {
        POINT p;
        GetCursorPos(&p);
        initGpuFor(MonitorFromPoint(p, MONITOR_DEFAULTTOPRIMARY));
    }

    bool magOk = false, cursorHidden = false;
    auto ensureMag = [&] {
        if (c.magnify_cursor && !magOk)
        {
            magOk = MagInitialize() != FALSE;
            Log("magnification api %s", magOk ? "ready" : "FAILED (cursor will not be magnified)");
        }
    };
    auto showCursor = [&](bool show) {
        if (!magOk || cursorHidden == !show) return;
        BOOL r = MagShowSystemCursor(show ? TRUE : FALSE);
        cursorHidden = !show;
        Log("system cursor %s (%s)", show ? "shown" : "hidden", r ? "ok" : "FAILED");
    };
    ensureMag();

    ZoomAnimator anim(c.max_zoom);
    Spring psx, psy;        // smoothed pointer (pixel-centre coords)
    Spring osx, osy;        // smoothed origin, while following focus and on the way back
    Attention att;
    PointerPredictor pred;
    bool transitioning = false, focusPending = false, warmListed = false;
    std::vector<OutputInfo> warmList;    // monitors still to start warm captures for
    RECT focusRect{};
    double ox = 0, oy = 0, zPrev = 1;
    POINT lastLocal{};
    RECT ovRect{};
    bool ovShown = false, presentedOv = false, presentedPr = false, loggedCursor = false;
    int sessionFrames = 0;
    double last = Now(), lastPresent = 0, cursorSince = Now();
    HCURSOR lastCursor = nullptr;
    FrameStats stats;
    Drawn drawnOv, drawnPr;

    auto hideOverlay = [&] {
        if (ovShown) ShowWindow(overlay, SW_HIDE);
        ovShown = false;
        presentedOv = false;
        drawnOv.valid = false;
        showCursor(true);
    };
    auto endSession = [&](const char* why) {
        hideOverlay();
        sessMon = nullptr;
        warmListed = false;
        warmList.clear();
        anim.Snap(1.0);
        zoom.store(1.0);
        activeFlag.store(0);
        Log("session ended: %s", why);
    };

    while (running)
    {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);

        const bool presenterWanted = c.presenter && !ph.closed;
        const bool wantCaps = anim.Target() > 1 || sessMon || presenterWanted;
        double t0 = Now();
        bool waited = false;
        if (presentedOv && ov.wait) { WaitForSingleObjectEx(ov.wait, 100, FALSE); waited = true; }
        else if (presentedPr && pr.wait) { WaitForSingleObjectEx(pr.wait, 100, FALSE); waited = true; }
        else if (!wantCaps) MsgWaitForMultipleObjects(1, &wake, FALSE, INFINITE, QS_ALLINPUT);
        double t1 = Now();

        for (const Cmd& cmd : Drain())
        {
            switch (cmd.type)
            {
            case CmdType::ZoomBy: anim.ZoomBy(cmd.value); break;
            case CmdType::ZoomTo: anim.ZoomTo(cmd.value); break;
            case CmdType::Reset: anim.Reset(); break;
            case CmdType::Toggle:
                if (anim.Target() > 1.0001) anim.Reset();
                else anim.ZoomTo(cmd.value);
                break;
            case CmdType::Focus:
                if (c.follow_focus) { focusRect = cmd.rect; focusPending = true; }
                break;
            case CmdType::Configure:
                c = cmd.cfg;
                anim.SetMax(c.max_zoom);
                ensureMag();
                if (!c.magnify_cursor) showCursor(true);
                if (c.presenter) ph.closed = false;
                if (!c.follow_focus) att.focus = false;
                drawnOv.valid = drawnPr.valid = false;
                Log("configured: cursor %d, pan %d, follow pointer %d, focus %d, filter %d, sharpness %.2f, linear %d, "
                    "color %d, hdr %d, capture %d, presenter %d",
                    c.magnify_cursor, (int)c.pan_mode, c.follow_pointer, c.follow_focus, (int)c.filter, c.sharpness,
                    c.linear_light, (int)c.color, c.allow_hdr, (int)c.capture, c.presenter);
                break;
            }
        }
        if (!running) break;

        double now = Now(), dt = std::min(0.05, now - last);
        last = now;

        // ---- presenter window lifetime
        const bool presenterOn = c.presenter && !ph.closed;
        if (presenterOn && !presenter)
        {
            POINT p;
            GetCursorPos(&p);
            ph.Open(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST));
            presenter = ph.hwnd.load();
            Log("presenter window %s", presenter ? "opened" : "FAILED");
            if (!presenter) { ph.Close(); c.presenter = 0; }
        }
        if (!presenterOn && presenter)
        {
            ResetSwap(pr);
            ph.Close();
            presenter = nullptr;
            presentedPr = false;
            presMon = nullptr;
            drawnPr.valid = false;
            Log("presenter window closed");
        }

        if (anim.Target() <= 1 && !sessMon && !presenterOn)
        {
            if (!caps.empty()) { releaseCaps(); Log("captures released"); }
            presentedOv = presentedPr = false;
            anim.Snap(1.0);
            continue;
        }

        if (g_displayChanged.exchange(false))
        {
            Log("display configuration changed; restarting captures");
            for (auto& cp : caps) cp.lostAt = cp.retryAt = Now();
        }
        if (!g.dev)
        {
            POINT p;
            GetCursorPos(&p);
            if (!initGpuFor(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST))) { anim.Snap(1.0); Sleep(50); continue; }
        }

        CURSORINFO ci{ sizeof ci };
        GetCursorInfo(&ci);
        POINT p = ci.ptScreenPos;
        HMONITOR pmon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);

        // ---- start, move or end the zoom session
        bool sessionStarted = false;
        if (!sessMon && anim.Target() > 1)
        {
            Capture* cp = ensureCap(pmon, true);
            if (!cp || !EnsureFirstFrame(g, *cp, 0.06)) { anim.Snap(1.0); Log("session start failed"); continue; }
            sessMon = pmon;
            sessionStarted = true;
            sessionFrames = 0;
            loggedCursor = false;
            activeFlag.store(1);
            Log("session on %ls", cp->device.c_str());
            // Load large cursor images now (1-3 ms each), not mid-animation.
            if (c.magnify_cursor && magOk && ci.hCursor)
                for (double s = 1.5; s <= std::min(c.max_zoom, c.cursor_max_scale) * 1.5; s *= 1.5) cursors.Get(g, ci.hCursor, s);
        }
        else if (sessMon && c.follow_pointer && pmon != sessMon)
        {
            Capture* cp = ensureCap(pmon, false);
            if (cp && EnsureFirstFrame(g, *cp, 0.0))
            {
                hideOverlay();
                sessMon = pmon;
                sessionStarted = true;
                Log("session follows the pointer to %ls", cp->device.c_str());
            }
        }
        if (sessionStarted)
        {
            Capture& s = *capFor(sessMon);
            double z0 = anim.Zoom();
            lastLocal = { std::clamp<LONG>(p.x - s.rc.left, 0, (LONG)s.W() - 1), std::clamp<LONG>(p.y - s.rc.top, 0, (LONG)s.H() - 1) };
            psx.Reset(lastLocal.x + 0.5);
            psy.Reset(lastLocal.y + 0.5);
            ox = AxisOrigin(PanMode::Proportional, lastLocal.x + 0.5, s.W(), z0, 0, 1, 0);
            oy = AxisOrigin(PanMode::Proportional, lastLocal.y + 0.5, s.H(), z0, 0, 1, 0);
            zPrev = z0;
            osx.Reset(ox);
            osy.Reset(oy);
            att = Attention{};
            transitioning = false;
            pred.Reset(p.x, p.y);
            // Setup time is not animation time: the first frame shows the
            // desktop at the current zoom (1x for a new session) and eases on.
            last = Now();
            dt = 0;
        }

        anim.Step(dt, c.zoom_response);
        const double z = anim.Zoom();
        if (sessMon && anim.Idle()) endSession("zoom back at 1x");

        // ---- which monitor the presenter mirrors
        if (presenterOn)
        {
            HMONITOR own = MonitorFromWindow(presenter, MONITOR_DEFAULTTONEAREST);
            HMONITOR want = sessMon ? sessMon : pmon;
            // Never mirror the monitor the presenter sits on (it would show
            // itself), unless there is no other.
            if (want == own && GetSystemMetrics(SM_CMONITORS) > 1) want = presMon;
            if (want && want != presMon)
            {
                Capture* cp = ensureCap(want, false);
                if (cp && EnsureFirstFrame(g, *cp, 0.06)) { presMon = want; drawnPr.valid = false; }
            }
        }

        // ---- pump every capture; block briefly on the one we show when idle
        std::vector<bool> got(caps.size(), false);
        HMONITOR primary = sessMon ? sessMon : presMon;
        bool sessionLost = false, blocked = false;
        std::vector<bool> dead(caps.size(), false);
        const double tPump = Now();
        for (size_t i = 0; i < caps.size(); ++i)
        {
            Capture& cp = caps[i];
            if (!cp.lostAt && cp.backend)
            {
                bool gi = false;
                const bool block = !waited && !blocked && cp.mon == primary;
                HRESULT hr = PumpCapture(g, cp, block ? 4 : 0, &gi);
                if (SUCCEEDED(hr)) { got[i] = gi; blocked = blocked || block; continue; }
                // Mode change, UAC / secure desktop, exclusive full screen...
                Log("capture %ls lost 0x%08x, restarting", cp.device.c_str(), (unsigned)hr);
                cp.lostAt = tPump;
                cp.retryAt = tPump + 0.1;
                continue;
            }
            if (!cp.lostAt) cp.lostAt = cp.retryAt = tPump;
            if (tPump >= cp.retryAt)
            {
                const bool hadImage = cp.tex != nullptr;
                const HMONITOR mon = cp.mon;
                StopCapture(cp);
                OutputInfo info;
                if (FindOutput(mon, info) && StartCapture(g, cp, info, c.capture, c.allow_hdr != 0))
                {
                    cp.haveFrame = hadImage;
                    Log("capture %ls back after %.2f s", cp.device.c_str(), tPump - cp.lostAt);
                    cp.lostAt = 0;
                    continue;
                }
                cp.mon = mon;
                cp.retryAt = tPump + 0.5;
            }
            if (tPump - cp.lostAt > 5)
            {
                dead[i] = true;
                if (cp.mon == sessMon) sessionLost = true;
                if (cp.mon == presMon) { presMon = nullptr; drawnPr.valid = false; }
                Log("capture %ls gone", cp.device.c_str());
            }
        }
        for (size_t i = caps.size(); i-- > 0;)
            if (dead[i])
            {
                caps.erase(caps.begin() + i);
                got.erase(got.begin() + i);
            }
        if (sessionLost) endSession("capture gone");
        double t2 = Now();

        // ---- the pointer, sampled as late as possible
        GetCursorInfo(&ci);
        p = ci.ptScreenPos;
        if (ci.hCursor != lastCursor) { lastCursor = ci.hCursor; cursorSince = now; }
        pred.Update(p.x, p.y, dt);
        const bool cursorMode = c.magnify_cursor && magOk;
        const bool cursorVisible = ci.hCursor && ((ci.flags & CURSOR_SHOWING) || cursorHidden);

        ImageParams ip;
        ip.a = CubicA(c.sharpness);
        ip.linear = c.linear_light != 0;
        ip.color = (int)c.color;

        bool drewOv = false, drewPr = false;
        View ovView{ ox, oy, z };
        Capture* s = sessMon ? capFor(sessMon) : nullptr;
        if (s && s->haveFrame)
        {
            const UINT W = s->W(), H = s->H();
            const bool onMonitor = PtInRect(&s->rc, p) != FALSE;
            if (onMonitor) lastLocal = { p.x - s->rc.left, p.y - s->rc.top };

            // Keyboard focus takes the view until the pointer moves again.
            if (focusPending)
            {
                focusPending = false;
                POINT fc{ (focusRect.left + focusRect.right) / 2, (focusRect.top + focusRect.bottom) / 2 };
                if (PtInRect(&s->rc, fc)) att.OnFocus(p.x, p.y);
            }
            if (att.Update(p.x, p.y, 8)) transitioning = true;

            // With the real cursor visible the pointer view must stay exactly
            // anchored, or the cursor would drift off what it points at.
            const double panResponse = cursorMode ? c.pan_response : 0.0;
            const PanMode mode = cursorMode ? (PanMode)c.pan_mode : PanMode::Proportional;
            psx.Step(lastLocal.x + 0.5, dt, panResponse);
            psy.Step(lastLocal.y + 0.5, dt, panResponse);
            double dox, doy;
            if (att.focus)
            {
                dox = FocusOrigin(focusRect.left - s->rc.left, focusRect.right - s->rc.left, W, z, ox, 0.15);
                doy = FocusOrigin(focusRect.top - s->rc.top, focusRect.bottom - s->rc.top, H, z, oy, 0.15);
            }
            else
            {
                dox = AxisOrigin(mode, psx.x, W, z, ox, zPrev, c.edge_margin);
                doy = AxisOrigin(mode, psy.x, H, z, oy, zPrev, c.edge_margin);
            }
            if (att.focus || transitioning)
            {
                osx.Step(dox, dt, c.focus_response);
                osy.Step(doy, dt, c.focus_response);
                ox = std::clamp(osx.x, 0.0, W - W / z);
                oy = std::clamp(osy.x, 0.0, H - H / z);
                if (transitioning && std::fabs(osx.x - dox) < 0.05 && std::fabs(osy.x - doy) < 0.05) transitioning = false;
            }
            else
            {
                ox = dox;
                oy = doy;
                osx.Reset(ox);
                osy.Reset(oy);
            }
            zPrev = z;
            ovView = { ox, oy, z };

            // Magnified cursor, drawn slightly ahead to hide its latency.
            const CursorTex* ct = nullptr;
            Quad q{};
            if (cursorMode && onMonitor && cursorVisible)
            {
                double scale = std::min(z, c.cursor_max_scale);
                ct = cursors.Get(g, ci.hCursor, scale, now - cursorSince);
                if (ct)
                {
                    double frame = s->refreshHz > 0 ? 1.0 / s->refreshHz : (stats.p50 > 0 ? stats.p50 / 1000 : 1.0 / 60);
                    Vec2 off = pred.Offset(c.cursor_predict * frame, 48);
                    q = CursorQuad(*ct, lastLocal.x + 0.5 + off.x, lastLocal.y + 0.5 + off.y, ovView, scale);
                    if (!loggedCursor)
                    {
                        loggedCursor = true;
                        Log("cursor: native %dx%d, image %dx%d (bucket %d), flags 0x%x", ct->baseW, ct->baseH, ct->w, ct->h,
                            ct->bucket, (unsigned)ci.flags);
                    }
                }
            }

            size_t si = (size_t)(s - caps.data());
            bool changed = got[si] || !ovShown || !drawnOv.Same(ovView, q, ct ? ct->color.Get() : nullptr, W, H);
            if (changed && EnsureSwap(g, ov, overlay, W, H, s->hdr, true))
            {
                ip.pixels = c.filter == DL_FILTER_PIXELS || (c.pixels_above >= 1 && z >= c.pixels_above);
                Target t{ ov.rtv.Get(), W, H, { 1, 0, 0 }, s->hdr, s->white };
                DrawDesktop(g, *s, t, ovView, ip, s->texRot);
                if (ct) DrawCursor(g, t, q, ct->color.Get(), ct->invert.Get());
                ov.sc->Present(1, 0);
                drewOv = true;
                drawnOv.Set(ovView, q, ct ? ct->color.Get() : nullptr, W, H);
                if (!ovShown || !EqualRect(&ovRect, &s->rc))
                {
                    SetWindowPos(overlay, HWND_TOPMOST, s->rc.left, s->rc.top, W, H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    ovShown = true;
                    ovRect = s->rc;
                }
                // Hide the real cursor only while our magnified one is on screen.
                showCursor(!(cursorMode && onMonitor && ct));
                zoom.store(z);
                if (sessionFrames < 8) Log("session frame %d: zoom %.4f, dt %.2f ms", sessionFrames, z, dt * 1000);
                ++sessionFrames;
            }
        }
        presentedOv = drewOv;

        // ---- presenter: what the overlay shows (or the monitor at 1x), with the cursor
        Capture* pc = presenterOn && presMon ? capFor(presMon) : nullptr;
        if (pc && pc->haveFrame && IsWindowVisible(presenter) && !IsIconic(presenter))
        {
            RECT cr;
            GetClientRect(presenter, &cr);
            const UINT cw = cr.right, ch = cr.bottom;
            const bool mirrorsZoom = presMon == sessMon && sessMon;
            View pv = mirrorsZoom ? ovView : View{ 0, 0, 1 };
            const CursorTex* ct = nullptr;
            Quad q{};
            if (PtInRect(&pc->rc, p) && cursorVisible)
            {
                double scale = mirrorsZoom ? std::min(z, c.cursor_max_scale) : 1.0;
                ct = cursors.Get(g, ci.hCursor, scale, now - cursorSince);
                if (ct) q = CursorQuad(*ct, p.x - pc->rc.left + 0.5, p.y - pc->rc.top + 0.5, pv, scale);
            }
            size_t pi = (size_t)(pc - caps.data());
            bool changed = got[pi] || !drawnPr.Same(pv, q, ct ? ct->color.Get() : nullptr, cw, ch);
            if (changed && cw && ch && EnsureSwap(g, pr, presenter, cw, ch, pc->hdr, false))
            {
                ip.pixels = c.filter == DL_FILTER_PIXELS || (mirrorsZoom && c.pixels_above >= 1 && z >= c.pixels_above);
                Target t{ pr.rtv.Get(), cw, ch, Letterbox(pc->W(), pc->H(), cw, ch), pc->hdr, pc->white };
                DrawDesktop(g, *pc, t, pv, ip, pc->texRot);
                if (ct) DrawCursor(g, t, q, ct->color.Get(), ct->invert.Get());
                // Never let the mirror hold up the zoom; a skipped frame is redrawn next time.
                HRESULT phr = pr.sc->Present(drewOv ? 0 : 1, drewOv ? DXGI_PRESENT_DO_NOT_WAIT : 0);
                if (SUCCEEDED(phr))
                {
                    drewPr = true;
                    drawnPr.Set(pv, q, ct ? ct->color.Get() : nullptr, cw, ch);
                }
                else drawnPr.valid = false;
            }
        }
        presentedPr = drewPr;
        double t3 = Now();

        if (!drewOv && !drewPr)
        {
            // Idle frames do the slow set-up, one piece per frame, so it never
            // counts as animation time: while zoomed, capture every monitor on
            // this GPU so moving the zoom to another is instant.
            if (sessMon && c.follow_pointer && !warmListed)
            {
                warmListed = true;
                warmList = AdapterOutputs(g.luid);
            }
            else if (!warmList.empty())
            {
                OutputInfo info = warmList.back();
                warmList.pop_back();
                if (!capFor(info.desc.Monitor))
                {
                    Capture cp;
                    if (StartCapture(g, cp, info, c.capture, c.allow_hdr != 0)) caps.push_back(std::move(cp));
                }
            }
            else
                for (auto& cp : caps)
                    if (cp.backend && !cp.lostAt && !cp.haveFrame) { EnsureFirstFrame(g, cp, 0); break; }
            // Nothing blocked this frame (a lost capture, a hidden presenter): don't spin.
            if (!waited && !blocked) Sleep(4);
        }

        if (drewOv)
        {
            if (lastPresent > 0 && sessionFrames > 1)
                stats.Add((t3 - lastPresent) * 1000.0, z, (t1 - t0) * 1000, (t2 - t1) * 1000, (t3 - t2) * 1000, 0);
            lastPresent = t3;
        }
        else lastPresent = 0;

        {
            std::lock_guard<std::mutex> l(sm);
            snap.zoom = z;
            snap.target_zoom = anim.Target();
            snap.active = sessMon != nullptr;
            Capture* sc = sessMon ? capFor(sessMon) : nullptr;
            snap.hdr = sc && sc->hdr;
            RECT r = sc ? sc->rc : RECT{};
            snap.monitor_left = r.left; snap.monitor_top = r.top; snap.monitor_right = r.right; snap.monitor_bottom = r.bottom;
            snap.refresh_hz = sc ? sc->refreshHz : 0;
            snap.fps = stats.fps;
            snap.frame_p50_ms = stats.p50;
            snap.frame_p95_ms = stats.p95;
            snap.backend = sc ? BackendName(sc->backend) : "";
            snap.presenter_visible = presenter && IsWindowVisible(presenter);
        }
    }

    hideOverlay();
    if (magOk) MagUninitialize();
    ResetSwap(pr);
    ph.Close();
    releaseCaps();
    cursors.Clear();
    ResetSwap(ov);
    ResetGpu(g);
    DestroyWindow(overlay);
    Log("render thread stopped");
}

// ---------------------------------------------------------------- C API

extern "C" {

void dl_config_init(dl_config* c)
{
    if (!c) return;
    *c = dl_config{};
    c->size = sizeof(dl_config);
    c->max_zoom = 20.0;
    c->zoom_response = 0.22;
    c->pan_response = 0.03;
    c->edge_margin = 0.12;
    c->pan_mode = DL_PAN_PROPORTIONAL;
    c->follow_pointer = 1;
    c->follow_focus = 1;
    c->focus_response = 0.15;
    c->magnify_cursor = 0;
    c->cursor_max_scale = 6.0;
    c->cursor_predict = 0.5;
    c->filter = DL_FILTER_SMOOTH;
    c->pixels_above = 0;
    c->sharpness = 0;
    c->linear_light = 0;
    c->color = DL_COLOR_NONE;
    c->allow_hdr = 1;
    c->capture = DL_CAPTURE_AUTO;
    c->presenter = 0;
}

static bool CopyConfig(const dl_config* in, dl_config& out)
{
    dl_config_init(&out);
    if (!in || in->size < sizeof(uint32_t)) return false;
    // Older hosts pass a shorter struct (new fields keep their defaults);
    // newer ones a longer one (fields this build does not know are ignored).
    memcpy(&out, in, std::min<size_t>(in->size, sizeof(dl_config)));
    Sanitize(out);
    return true;
}

dl_engine* dl_create(const dl_config* cfg)
{
    auto* e = new dl_engine;
    if (!CopyConfig(cfg, e->cfg)) { dl_config_init(&e->cfg); Sanitize(e->cfg); }
    e->snap.size = sizeof(dl_stats);
    e->snap.backend = "";
    e->snap.zoom = e->snap.target_zoom = 1;
    e->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!e->wake) { delete e; return nullptr; }
    e->thread = std::thread([e] { e->Run(); });
    return e;
}

void dl_destroy(dl_engine* e)
{
    if (!e) return;
    e->running = false;
    SetEvent(e->wake);
    if (e->thread.joinable()) e->thread.join();
    CloseHandle(e->wake);
    delete e;
}

static Cmd MakeCmd(CmdType t, double v = 0)
{
    Cmd c;
    c.type = t;
    c.value = v;
    return c;
}

void dl_zoom_by(dl_engine* e, double factor) { if (e) e->Post(MakeCmd(CmdType::ZoomBy, factor)); }
void dl_zoom_to(dl_engine* e, double zoom) { if (e) e->Post(MakeCmd(CmdType::ZoomTo, zoom)); }
void dl_reset(dl_engine* e) { if (e) e->Post(MakeCmd(CmdType::Reset)); }
void dl_toggle(dl_engine* e, double zoom) { if (e) e->Post(MakeCmd(CmdType::Toggle, zoom > 1 ? zoom : 2.0)); }

void dl_set_focus_rect(dl_engine* e, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    if (!e || right < left || bottom < top) return;
    Cmd c = MakeCmd(CmdType::Focus);
    c.rect = { left, top, right, bottom };
    e->Post(c);
}

void dl_configure(dl_engine* e, const dl_config* cfg)
{
    if (!e) return;
    Cmd c = MakeCmd(CmdType::Configure);
    if (!CopyConfig(cfg, c.cfg)) return;
    c.cfg.log = e->cfg.log; // the log sink is fixed for the thread's lifetime
    c.cfg.log_user = e->cfg.log_user;
    e->Post(c);
}

double dl_current_zoom(dl_engine* e) { return e ? e->zoom.load() : 1.0; }
int dl_is_active(dl_engine* e) { return e ? e->activeFlag.load() : 0; }

int dl_get_stats(dl_engine* e, dl_stats* out)
{
    if (!e || !out || out->size < sizeof(uint32_t)) return -1;
    uint32_t size = std::min<uint32_t>(out->size, sizeof(dl_stats));
    std::lock_guard<std::mutex> l(e->sm);
    memcpy(out, &e->snap, size);
    out->size = size;
    return 0;
}

void dl_restore_cursor(void) { MagShowSystemCursor(TRUE); }

const char* dl_version(void) { return DESKLOUPE_VERSION; }

} // extern "C"
