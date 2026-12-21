// Offscreen self-test: renders into textures and files, never onto the screen.

#include "deskloupe/deskloupe.h"
#include "deskloupe/motion.hpp"
#include "cursor.hpp"
#include "gpu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

using namespace deskloupe;

namespace {

bool WriteBmp(const std::wstring& path, const uint32_t* bgra, UINT W, UINT H)
{
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof ih;
    ih.biWidth = (LONG)W;
    ih.biHeight = -(LONG)H;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + W * H * 4;
    fwrite(&fh, sizeof fh, 1, f);
    fwrite(&ih, sizeof ih, 1, f);
    fwrite(bgra, 4, (size_t)W * H, f);
    fclose(f);
    return true;
}

struct Target
{
    ComPtr<ID3D11Texture2D> rt;
    ComPtr<ID3D11RenderTargetView> rtv;
};

Target MakeTarget(Gpu& g, UINT W, UINT H)
{
    Target t;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
    g.dev->CreateTexture2D(&d, nullptr, &t.rt);
    g.dev->CreateRenderTargetView(t.rt.Get(), nullptr, &t.rtv);
    return t;
}

std::vector<uint32_t> ReadBack(Gpu& g, ID3D11Texture2D* src)
{
    D3D11_TEXTURE2D_DESC d;
    src->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st;
    g.dev->CreateTexture2D(&d, nullptr, &st);
    g.ctx->CopyResource(st.Get(), src);
    std::vector<uint32_t> out((size_t)d.Width * d.Height);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
    {
        for (UINT y = 0; y < d.Height; ++y)
            memcpy(&out[(size_t)y * d.Width], (BYTE*)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
        g.ctx->Unmap(st.Get(), 0);
    }
    return out;
}

double MeanAbsDiff(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b)
{
    double d = 0;
    for (size_t i = 0; i < a.size(); ++i)
        for (int ch = 0; ch < 3; ++ch) d += std::abs((int)((a[i] >> (ch * 8)) & 255) - (int)((b[i] >> (ch * 8)) & 255));
    return d / (a.size() * 3.0);
}

int MaxChannelDiff(uint32_t a, uint32_t b)
{
    int m = 0;
    for (int ch = 0; ch < 3; ++ch) m = std::max(m, std::abs((int)((a >> (ch * 8)) & 255) - (int)((b >> (ch * 8)) & 255)));
    return m;
}

} // namespace

extern "C" int dl_selftest(const wchar_t* dirArg, int x, int y, double zoom, dl_log_fn log, void* user)
{
    LogScope scope(log, user);
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::wstring dir = dirArg ? dirArg : L".";
    CreateDirectoryW(dir.c_str(), nullptr);
    if (!(zoom > 1)) zoom = 3;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        Log("%s: %s", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failures;
    };

    POINT at{ x, y };
    HMONITOR mon = MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIAdapter1> ad;
    ComPtr<IDXGIOutput1> out;
    DXGI_OUTPUT_DESC od;
    if (!FindOutput(mon, ad, out, od)) { Log("FAIL: no DXGI output for (%d,%d)", x, y); return 2; }
    Shaders sh;
    if (!sh.Compile()) return 3;
    Gpu g;
    if (!InitGpu(g, ad.Get(), sh)) return 3;
    Cap c;
    c.out = out;
    c.rc = od.DesktopCoordinates;
    if (FAILED(StartDup(g, c))) return 4;
    if (!WaitFirstFrame(g, c, 1.0)) { Log("FAIL: no frame"); return 5; }
    if (c.seeded)
    {
        // Static desktop: try a little longer for a real duplication image.
        double end = Now() + 1.0;
        while (c.seeded && Now() < end) Pump(g, c, 50, nullptr);
    }
    const UINT W = c.rc.right - c.rc.left, H = c.rc.bottom - c.rc.top;
    Log("monitor %ld,%ld %ux%u, texture %ux%u, rotation code %u, source %s", c.rc.left, c.rc.top, W, H, c.tw, c.th,
        c.texRot, c.seeded ? "GDI seed" : "duplication");

    std::vector<uint32_t> ref;
    if (!CaptureGdi(c.rc, ref)) { Log("FAIL: GDI capture"); return 6; }
    WriteBmp(dir + L"\\gdi.bmp", ref.data(), W, H);
    Target t = MakeTarget(g, W, H);

    // 1. Rotation: only the reported mapping should reproduce the screen.
    double reported = 1e9;
    for (UINT r = 0; r < 4; ++r)
    {
        bool rotated = (r & 1) != 0;
        if ((rotated ? H : W) != c.tw || (rotated ? W : H) != c.th) continue;
        DrawDesktop(g, c, t.rtv.Get(), W, H, 0, 0, 1.0, r);
        double d = MeanAbsDiff(ReadBack(g, t.rt.Get()), ref);
        Log("1x vs GDI, rotation mapping %u: mean abs diff %.3f%s", r, d, r == c.texRot ? "  <- reported" : "");
        if (r == c.texRot) reported = d;
    }
    check(reported < 1.0, "1x render matches the screen (reported rotation)");

    // 2. GDI seed path renders the same picture.
    {
        Cap s = c;
        s.tex.Reset();
        s.srv.Reset();
        if (MakeTexture(g, ref.data(), W, H, s.srv))
        {
            s.tw = W; s.th = H; s.texRot = 0;
            DrawDesktop(g, s, t.rtv.Get(), W, H, 0, 0, 1.0, 0);
            double d = MeanAbsDiff(ReadBack(g, t.rt.Get()), ref);
            Log("GDI seed at 1x: mean abs diff %.3f", d);
            check(d < 0.01, "GDI seed path renders the capture exactly");
        }
    }

    // 3. Anchor: the pixel under the pointer is unchanged at any zoom.
    long lx = std::clamp<long>(at.x - c.rc.left, 0, (long)W - 1), ly = std::clamp<long>(at.y - c.rc.top, 0, (long)H - 1);
    double ox = AxisOrigin(PanMode::Proportional, lx + 0.5, W, zoom, 0, 1, 0);
    double oy = AxisOrigin(PanMode::Proportional, ly + 0.5, H, zoom, 0, 1, 0);
    DrawDesktop(g, c, t.rtv.Get(), W, H, ox, oy, zoom, c.texRot);
    std::vector<uint32_t> zimg = ReadBack(g, t.rt.Get());
    WriteBmp(dir + L"\\zoom.bmp", zimg.data(), W, H);
    size_t ai = (size_t)ly * W + lx;
    int ad1 = MaxChannelDiff(zimg[ai], ref[ai]);
    Log("anchor pixel (%ld,%ld) at %.2fx: zoom=%06x gdi=%06x", lx, ly, zoom, zimg[ai] & 0xFFFFFF, ref[ai] & 0xFFFFFF);
    check(ad1 <= 2, "anchor pixel unchanged by the zoom");

    // 4. Magnified cursor, from the standard arrow and I-beam.
    CursorCache cc;
    struct { LPCWSTR id; const char* name; } shapes[] = { { IDC_ARROW, "arrow" }, { IDC_IBEAM, "ibeam" }, { IDC_HAND, "hand" } };
    for (auto& sh2 : shapes)
    {
        HCURSOR hc = LoadCursorW(nullptr, sh2.id);
        for (double s : { 1.0, 2.0, 4.0 })
        {
            double t0 = Now();
            const CursorTex* ct = cc.Get(g, hc, s);
            double ms = (Now() - t0) * 1000;
            if (!ct) { check(false, "cursor image"); continue; }
            Log("cursor %s at %.0fx: native %dx%d, image %dx%d (bucket %d), hotspot %d,%d, invert %s, %.2f ms",
                sh2.name, s, ct->baseW, ct->baseH, ct->w, ct->h, ct->bucket, ct->hotX, ct->hotY, ct->invert ? "yes" : "no", ms);
        }
    }
    {
        HCURSOR hc = LoadCursorW(nullptr, IDC_ARROW);
        double s = std::min(zoom, 6.0);
        const CursorTex* ct = cc.Get(g, hc, s);
        if (ct)
        {
            DrawDesktop(g, c, t.rtv.Get(), W, H, ox, oy, zoom, c.texRot);
            double kx = ct->baseW * s / ct->w, ky = ct->baseH * s / ct->h;
            Quad q{ (float)(ToScreen(lx + 0.5, ox, zoom) - (ct->hotX + 0.5) * kx),
                    (float)(ToScreen(ly + 0.5, oy, zoom) - (ct->hotY + 0.5) * ky), (float)(ct->w * kx), (float)(ct->h * ky) };
            DrawCursor(g, t.rtv.Get(), W, H, q, ct->color.Get(), ct->invert.Get());
            std::vector<uint32_t> cimg = ReadBack(g, t.rt.Get());
            WriteBmp(dir + L"\\zoom-cursor.bmp", cimg.data(), W, H);
            size_t changed = 0;
            for (size_t i = 0; i < cimg.size(); ++i) changed += (cimg[i] & 0xFFFFFF) != (zimg[i] & 0xFFFFFF);
            double expect = q.w * q.h;
            Log("cursor composite: %zu pixels changed, quad %.0fx%.0f at %.1f,%.1f", changed, q.w, q.h, q.x, q.y);
            check(changed > expect * 0.05 && changed < expect, "magnified cursor drawn inside its quad");
        }
    }

    c = Cap{};
    cc.Clear();
    ResetGpu(g);
    Log("selftest %s (%d failure%s)", failures ? "FAILED" : "passed", failures, failures == 1 ? "" : "s");
    return failures ? 10 : 0;
}
