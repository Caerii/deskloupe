// The DeskLoupe engine: one render thread, one overlay window, one zoom
// session at a time, locked to the monitor where the zoom started.
//
// Per frame: wait for the swapchain -> apply commands -> step the zoom
// spring -> take the newest duplicated image -> draw (bicubic desktop, then
// the magnified cursor) -> Present(1). When nothing changes (static desktop,
// still pointer, settled zoom) it stops presenting and blocks on the
// duplication, which wakes it on the next desktop or pointer update.

#include "deskloupe/deskloupe.h"
#include "deskloupe/motion.hpp"
#include "cursor.hpp"
#include "gpu.hpp"

#include <magnification.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#pragma comment(lib, "magnification.lib")

using namespace deskloupe;

namespace {

enum class CmdType { ZoomBy, ZoomTo, Reset, Configure };
struct Cmd
{
    CmdType type;
    double value;
    dl_config cfg;
};

void Sanitize(dl_config& c)
{
    dl_config d;
    dl_config_init(&d);
    if (!(c.max_zoom >= 1)) c.max_zoom = d.max_zoom;
    c.max_zoom = std::min(c.max_zoom, 64.0);
    if (!(c.zoom_response >= 0)) c.zoom_response = d.zoom_response;
    if (!(c.pan_response >= 0)) c.pan_response = d.pan_response;
    if (!(c.edge_margin >= 0)) c.edge_margin = d.edge_margin;
    if (!(c.cursor_max_scale >= 1)) c.cursor_max_scale = d.cursor_max_scale;
    if (c.pan_mode < DL_PAN_PROPORTIONAL || c.pan_mode > DL_PAN_CENTER) c.pan_mode = DL_PAN_PROPORTIONAL;
    c.size = sizeof(dl_config);
}

LRESULT CALLBACK OverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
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
    // The overlay must never see itself in the duplication.
    BOOL ex = SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);
    Log("overlay ready, exclude-from-capture %s", ex ? "ok" : "FAILED");
    return h;
}

struct FrameStats
{
    std::vector<double> ft;
    double p50 = 16.7;
    int slowLogged = 0;

    void Add(double ms, double zoom, double tWait, double tPump, double tDraw, double tPresent)
    {
        ft.push_back(ms);
        if (ms > std::max(8.0, p50 * 2.5) && slowLogged < 12)
        {
            ++slowLogged;
            Log("slow frame %.2f ms: wait %.2f, pump %.2f, draw %.2f, present %.2f", ms, tWait, tPump, tDraw, tPresent);
        }
        if (ft.size() < 240) return;
        std::sort(ft.begin(), ft.end());
        double sum = 0;
        for (double v : ft) sum += v;
        p50 = ft[ft.size() / 2];
        Log("frames: avg %.1f fps, p50 %.2f ms, p95 %.2f ms, max %.2f ms, zoom %.2f",
            1000.0 * ft.size() / sum, p50, ft[ft.size() * 95 / 100], ft.back(), zoom);
        ft.clear();
        slowLogged = 0;
    }
};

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
    dl_config c = cfg;

    HWND hwnd = CreateOverlay();
    Shaders sh;
    bool shadersOk = sh.Compile();
    Gpu g;
    Cap cap;
    CursorCache cursors;

    // Warm start: device and shaders ready before the first zoom.
    if (shadersOk)
    {
        POINT p;
        GetCursorPos(&p);
        ComPtr<IDXGIAdapter1> ad;
        ComPtr<IDXGIOutput1> out;
        DXGI_OUTPUT_DESC od;
        if (FindOutput(MonitorFromPoint(p, MONITOR_DEFAULTTOPRIMARY), ad, out, od)) InitGpu(g, ad.Get(), sh);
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
    Spring psx, psy;              // smoothed pointer (pixel-centre coords)
    double ox = 0, oy = 0, zPrev = 1;
    POINT lastLocal{};
    bool active = false, shown = false, presentedLast = false, loggedCursor = false;
    int lost = 0, sessionFrames = 0;
    double last = Now(), lastPresent = 0;
    FrameStats stats;
    struct { bool draw = false; Quad q{}; const void* tex = nullptr; } prevCursor;

    auto endSession = [&](const char* why) {
        ShowWindow(hwnd, SW_HIDE);
        showCursor(true);
        cap.dup.Reset();
        cap.haveFrame = false;
        active = false;
        shown = false;
        presentedLast = false;
        anim.Snap(1.0);
        zoom.store(1.0);
        activeFlag.store(0);
        Log("session ended: %s", why);
    };

    while (running)
    {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);

        double t0 = Now();
        if (active && presentedLast && g.wait) WaitForSingleObjectEx(g.wait, 100, FALSE);
        else if (!active) MsgWaitForMultipleObjects(1, &wake, FALSE, INFINITE, QS_ALLINPUT);
        double t1 = Now();

        for (const Cmd& cmd : Drain())
        {
            switch (cmd.type)
            {
            case CmdType::ZoomBy: anim.ZoomBy(cmd.value); break;
            case CmdType::ZoomTo: anim.ZoomTo(cmd.value); break;
            case CmdType::Reset: anim.Reset(); break;
            case CmdType::Configure:
                c = cmd.cfg;
                anim.SetMax(c.max_zoom);
                ensureMag();
                if (!c.magnify_cursor) showCursor(true);
                Log("configured: magnify_cursor %d, pan_mode %d, zoom_response %.3f, pan_response %.3f",
                    c.magnify_cursor, (int)c.pan_mode, c.zoom_response, c.pan_response);
                break;
            }
        }
        if (!running) break;

        double now = Now(), dt = std::min(0.05, now - last);
        last = now;
        if (!active && anim.Target() <= 1.0) { anim.Snap(1.0); continue; }

        CURSORINFO ci{ sizeof ci };
        GetCursorInfo(&ci);
        POINT p = ci.ptScreenPos;

        if (!active)
        {
            HMONITOR mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
            ComPtr<IDXGIAdapter1> ad;
            ComPtr<IDXGIOutput1> out;
            DXGI_OUTPUT_DESC od{};
            bool ok = shadersOk && FindOutput(mon, ad, out, od);
            if (ok)
            {
                DXGI_ADAPTER_DESC1 adesc;
                ad->GetDesc1(&adesc);
                if (!g.dev || memcmp(&adesc.AdapterLuid, &g.luid, sizeof(LUID)) != 0)
                {
                    cap = Cap{};
                    cursors.Clear();
                    ok = InitGpu(g, ad.Get(), sh);
                }
            }
            if (ok)
            {
                cap.out = out;
                cap.rc = od.DesktopCoordinates;
                UINT W = cap.rc.right - cap.rc.left, H = cap.rc.bottom - cap.rc.top;
                ok = SUCCEEDED(StartDup(g, cap)) && EnsureSwap(g, hwnd, W, H);
                if (ok)
                {
                    SetWindowPos(hwnd, HWND_TOPMOST, cap.rc.left, cap.rc.top, W, H, SWP_NOACTIVATE);
                    ok = WaitFirstFrame(g, cap, 0.06);
                }
                Log("session on monitor %ld,%ld %ux%u: %s", cap.rc.left, cap.rc.top, W, H, ok ? "ok" : "FAILED");
            }
            if (!ok) { anim.Snap(1.0); continue; }
            active = true;
            shown = false;
            presentedLast = false;
            lost = 0;
            loggedCursor = false;
            lastPresent = 0;
            lastLocal = { std::clamp<LONG>(p.x - cap.rc.left, 0, cap.rc.right - cap.rc.left - 1),
                          std::clamp<LONG>(p.y - cap.rc.top, 0, cap.rc.bottom - cap.rc.top - 1) };
            psx.Reset(lastLocal.x + 0.5);
            psy.Reset(lastLocal.y + 0.5);
            ox = oy = 0;
            zPrev = 1;
            prevCursor = {};
            activeFlag.store(1);
            // Load the large cursor images now (1-3 ms each) rather than
            // mid-animation, where one would cost a frame at high refresh rates.
            if (c.magnify_cursor && magOk && ci.hCursor)
                for (double s = 1.5; s <= std::min(c.max_zoom, c.cursor_max_scale) * 1.5; s *= 1.5)
                    cursors.Get(g, ci.hCursor, s);
            // Setup time is not animation time: the first frame shows the
            // desktop at exactly 1x, and the zoom eases in from there.
            last = Now();
            dt = 0;
            sessionFrames = 0;
        }

        anim.Step(dt, c.zoom_response);
        double z = anim.Zoom();

        if (anim.Idle()) { endSession("zoom back at 1x"); continue; }

        bool gotImage = false;
        HRESULT hr = Pump(g, cap, presentedLast ? 0 : 4, &gotImage);
        double t2 = Now();
        if (FAILED(hr))
        {
            // Mode change, UAC / secure desktop, exclusive full screen...
            if (++lost == 1) Log("capture lost 0x%08x, retrying", (unsigned)hr);
            if (lost > 120) { endSession("capture gone"); continue; }
            StartDup(g, cap);
            presentedLast = false;
            Sleep(16);
            continue;
        }
        lost = 0;
        if (!cap.haveFrame) continue;

        const UINT W = cap.rc.right - cap.rc.left, H = cap.rc.bottom - cap.rc.top;
        const bool onMonitor = PtInRect(&cap.rc, p) != FALSE;
        if (onMonitor) lastLocal = { p.x - cap.rc.left, p.y - cap.rc.top };

        const bool cursorMode = c.magnify_cursor && magOk;
        // With the real cursor visible the view must stay exactly anchored,
        // or the cursor would drift off the content it points at.
        const double panResponse = cursorMode ? c.pan_response : 0.0;
        const PanMode mode = cursorMode ? (PanMode)c.pan_mode : PanMode::Proportional;
        psx.Step(lastLocal.x + 0.5, dt, panResponse);
        psy.Step(lastLocal.y + 0.5, dt, panResponse);
        double nox = AxisOrigin(mode, psx.x, W, z, ox, zPrev, c.edge_margin);
        double noy = AxisOrigin(mode, psy.x, H, z, oy, zPrev, c.edge_margin);
        bool viewChanged = nox != ox || noy != oy || z != zPrev;
        ox = nox;
        oy = noy;
        zPrev = z;

        // Magnified cursor, hotspot pixel centred on its magnified pixel.
        bool drawCursor = cursorMode && onMonitor && ci.hCursor && ((ci.flags & CURSOR_SHOWING) || cursorHidden);
        const CursorTex* ct = nullptr;
        Quad q{};
        if (drawCursor)
        {
            double s = std::min(z, c.cursor_max_scale);
            ct = cursors.Get(g, ci.hCursor, s);
            if (ct)
            {
                double kx = ct->baseW * s / ct->w, ky = ct->baseH * s / ct->h;
                q.x = (float)(ToScreen(lastLocal.x + 0.5, ox, z) - (ct->hotX + 0.5) * kx);
                q.y = (float)(ToScreen(lastLocal.y + 0.5, oy, z) - (ct->hotY + 0.5) * ky);
                q.w = (float)(ct->w * kx);
                q.h = (float)(ct->h * ky);
                if (!loggedCursor)
                {
                    loggedCursor = true;
                    Log("cursor: native %dx%d, image %dx%d (bucket %d), flags 0x%x", ct->baseW, ct->baseH, ct->w, ct->h,
                        ct->bucket, (unsigned)ci.flags);
                }
            }
        }
        bool cursorChanged = (ct != nullptr) != prevCursor.draw ||
                             (ct && (ct->color.Get() != prevCursor.tex || q.x != prevCursor.q.x || q.y != prevCursor.q.y ||
                                     q.w != prevCursor.q.w));
        prevCursor.draw = ct != nullptr;
        prevCursor.q = q;
        prevCursor.tex = ct ? ct->color.Get() : nullptr;

        if (!(gotImage || viewChanged || cursorChanged || !shown))
        {
            presentedLast = false; // idle: block on the duplication next time round
            continue;
        }

        DrawDesktop(g, cap, g.rtv.Get(), W, H, ox, oy, z, cap.texRot);
        if (ct) DrawCursor(g, g.rtv.Get(), W, H, q, ct->color.Get(), ct->invert.Get());
        double t3 = Now();
        g.sc->Present(1, 0);
        double t4 = Now();

        if (!shown)
        {
            SetWindowPos(hwnd, HWND_TOPMOST, cap.rc.left, cap.rc.top, W, H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            shown = true;
        }
        // Hide the real cursor only while our magnified one is on screen.
        showCursor(!(cursorMode && onMonitor && ct));
        zoom.store(z);

        if (presentedLast && lastPresent > 0)
            stats.Add((t4 - lastPresent) * 1000.0, z, (t1 - t0) * 1000, (t2 - t1) * 1000, (t3 - t2) * 1000, (t4 - t3) * 1000);
        if (sessionFrames < 8) Log("session frame %d: zoom %.4f, dt %.2f ms", sessionFrames, z, dt * 1000);
        ++sessionFrames;
        lastPresent = t4;
        presentedLast = true;
    }

    ShowWindow(hwnd, SW_HIDE);
    showCursor(true);
    if (magOk) MagUninitialize();
    cap = Cap{};
    cursors.Clear();
    ResetGpu(g);
    DestroyWindow(hwnd);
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
    c->magnify_cursor = 0;
    c->cursor_max_scale = 6.0;
}

dl_engine* dl_create(const dl_config* cfg)
{
    auto* e = new dl_engine;
    if (cfg && cfg->size == sizeof(dl_config)) e->cfg = *cfg;
    else dl_config_init(&e->cfg);
    Sanitize(e->cfg);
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

void dl_zoom_by(dl_engine* e, double factor) { if (e) e->Post({ CmdType::ZoomBy, factor, {} }); }
void dl_zoom_to(dl_engine* e, double zoom) { if (e) e->Post({ CmdType::ZoomTo, zoom, {} }); }
void dl_reset(dl_engine* e) { if (e) e->Post({ CmdType::Reset, 0, {} }); }

void dl_configure(dl_engine* e, const dl_config* cfg)
{
    if (!e || !cfg || cfg->size != sizeof(dl_config)) return;
    Cmd c{ CmdType::Configure, 0, *cfg };
    Sanitize(c.cfg);
    c.cfg.log = e->cfg.log; // the log sink is fixed for the thread's lifetime
    c.cfg.log_user = e->cfg.log_user;
    e->Post(c);
}

double dl_current_zoom(dl_engine* e) { return e ? e->zoom.load() : 1.0; }
int dl_is_active(dl_engine* e) { return e ? e->activeFlag.load() : 0; }

void dl_restore_cursor(void) { MagShowSystemCursor(TRUE); }

const char* dl_version(void) { return DESKLOUPE_VERSION; }

} // extern "C"
