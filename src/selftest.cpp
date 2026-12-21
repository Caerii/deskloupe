// Offscreen self-test: renders into textures and files, never onto the screen,
// and never moves the pointer or sends input.

#include "deskloupe/deskloupe.h"
#include "deskloupe/motion.hpp"
#include "cursor.hpp"
#include "gpu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

struct RT
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    UINT w = 0, h = 0;
    bool fp16 = false;
};

RT MakeRT(Gpu& g, UINT W, UINT H, bool fp16 = false)
{
    RT t;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
    g.dev->CreateTexture2D(&d, nullptr, &t.tex);
    g.dev->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv);
    t.w = W; t.h = H; t.fp16 = fp16;
    return t;
}

Target T(const RT& r, bool hdr = false, float white = 1, Fit fit = { 1, 0, 0 })
{
    return Target{ r.rtv.Get(), r.w, r.h, fit, hdr, white };
}

float Half(uint16_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp((float)m, -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}

uint8_t ToSrgb8(float c)
{
    c = std::clamp(c, 0.f, 1.f);
    float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
    return (uint8_t)std::lround(s * 255);
}

// BGRA8 pixels; an FP16 scRGB image is divided by `white` and sRGB-encoded.
std::vector<uint32_t> ReadBack(Gpu& g, ID3D11Texture2D* src, float white = 1)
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
        {
            const BYTE* row = (const BYTE*)m.pData + (size_t)y * m.RowPitch;
            if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
            {
                const uint16_t* p = (const uint16_t*)row;
                for (UINT x = 0; x < d.Width; ++x)
                {
                    uint8_t r = ToSrgb8(Half(p[x * 4 + 0]) / white), gg = ToSrgb8(Half(p[x * 4 + 1]) / white),
                            b = ToSrgb8(Half(p[x * 4 + 2]) / white);
                    out[(size_t)y * d.Width + x] = 0xFF000000u | (r << 16) | (gg << 8) | b;
                }
            }
            else memcpy(&out[(size_t)y * d.Width], row, d.Width * 4);
        }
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

int Ch(uint32_t p, int ch) { return (p >> (ch * 8)) & 255; }

int MaxChannelDiff(uint32_t a, uint32_t b)
{
    int m = 0;
    for (int ch = 0; ch < 3; ++ch) m = std::max(m, std::abs(Ch(a, ch) - Ch(b, ch)));
    return m;
}

bool WaitRealImage(Gpu& g, Capture& c, double seconds)
{
    if (!EnsureFirstFrame(g, c, std::min(seconds, 1.0))) return false;
    double end = Now() + seconds;
    while (c.seeded && Now() < end)
    {
        bool got = false;
        if (FAILED(PumpCapture(g, c, 50, &got))) break;
        if (got) c.seeded = false;
    }
    return true;
}

} // namespace

extern "C" int dl_selftest(const wchar_t* dirArg, int x, int y, double zoom, dl_log_fn log, void* user)
{
    LogScope scope(log, user);
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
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
    OutputInfo info;
    if (!FindOutput(mon, info)) { Log("FAIL: no DXGI output for (%d,%d)", x, y); return 2; }
    Shaders sh;
    if (!sh.Compile()) return 3;
    Gpu g;
    if (!InitGpu(g, info.adapter.Get(), sh)) return 3;
    Capture c;
    if (!StartCapture(g, c, info, DL_CAPTURE_DUPLICATION, false)) return 4;
    if (!WaitRealImage(g, c, 1.0)) { Log("FAIL: no frame"); return 5; }
    const UINT W = c.W(), H = c.H();
    Log("monitor %ld,%ld %ux%u, texture %ux%u, rotation code %u, source %s, %s desktop, %.0f Hz", c.rc.left, c.rc.top, W, H,
        c.tw, c.th, c.texRot, c.seeded ? "GDI seed" : "duplication", info.hdr ? "HDR" : "SDR", c.refreshHz);

    std::vector<uint32_t> ref;
    if (!CaptureGdi(c.rc, ref)) { Log("FAIL: GDI capture"); return 6; }
    WriteBmp(dir + L"\\gdi.bmp", ref.data(), W, H);
    RT rt = MakeRT(g, W, H);
    ImageParams plain;
    const View one{ 0, 0, 1 };

    // 1. Rotation: only the reported mapping should reproduce the screen.
    double reported = 1e9;
    for (UINT r = 0; r < 4; ++r)
    {
        bool rotated = (r & 1) != 0;
        if ((rotated ? H : W) != c.tw || (rotated ? W : H) != c.th) continue;
        DrawDesktop(g, c, T(rt), one, plain, r);
        double d = MeanAbsDiff(ReadBack(g, rt.tex.Get()), ref);
        Log("1x vs GDI, rotation mapping %u: mean abs diff %.3f%s", r, d, r == c.texRot ? "  <- reported" : "");
        if (r == c.texRot) reported = d;
    }
    check(reported < 1.0, "1x render matches the screen (reported rotation)");

    // 2. GDI seed path renders the same picture.
    {
        Capture s;
        s.rc = c.rc;
        if (MakeTexture(g, ref.data(), W, H, s.srv))
        {
            s.srvLinear = s.srv;
            s.tw = W; s.th = H; s.texRot = 0;
            DrawDesktop(g, s, T(rt), one, plain, 0);
            double d = MeanAbsDiff(ReadBack(g, rt.tex.Get()), ref);
            Log("GDI seed at 1x: mean abs diff %.3f", d);
            check(d < 0.01, "GDI seed path renders the capture exactly");
        }
    }
    const std::vector<uint32_t> base1x = [&] { DrawDesktop(g, c, T(rt), one, plain, c.texRot); return ReadBack(g, rt.tex.Get()); }();

    // 3. Anchor: the pixel under the pointer is unchanged at any zoom.
    long lx = std::clamp<long>(at.x - c.rc.left, 0, (long)W - 1), ly = std::clamp<long>(at.y - c.rc.top, 0, (long)H - 1);
    const View zv{ AxisOrigin(PanMode::Proportional, lx + 0.5, W, zoom, 0, 1, 0),
                   AxisOrigin(PanMode::Proportional, ly + 0.5, H, zoom, 0, 1, 0), zoom };
    DrawDesktop(g, c, T(rt), zv, plain, c.texRot);
    std::vector<uint32_t> zimg = ReadBack(g, rt.tex.Get());
    WriteBmp(dir + L"\\zoom.bmp", zimg.data(), W, H);
    size_t ai = (size_t)ly * W + lx;
    Log("anchor pixel (%ld,%ld) at %.2fx: zoom=%06x gdi=%06x", lx, ly, zoom, zimg[ai] & 0xFFFFFF, base1x[ai] & 0xFFFFFF);
    check(MaxChannelDiff(zimg[ai], base1x[ai]) <= 2, "anchor pixel unchanged by the zoom");

    // 4. Image options.
    {
        // Nearest neighbour at an integer zoom reproduces exact source pixels.
        ImageParams px = plain;
        px.pixels = true;
        const double zi = std::max(2.0, std::floor(zoom));
        const View pv{ std::floor(lx - lx / zi), std::floor(ly - ly / zi), zi };
        DrawDesktop(g, c, T(rt), pv, px, c.texRot);
        std::vector<uint32_t> pimg = ReadBack(g, rt.tex.Get());
        size_t bad = 0, n = 0;
        for (UINT yy = 0; yy < H; yy += 7)
            for (UINT xx = 0; xx < W; xx += 7)
            {
                long sx = (long)(pv.ox + (xx + 0.5) / zi), sy = (long)(pv.oy + (yy + 0.5) / zi);
                if (sx < 0 || sy < 0 || sx >= (long)W || sy >= (long)H) continue;
                ++n;
                bad += MaxChannelDiff(pimg[(size_t)yy * W + xx], base1x[(size_t)sy * W + sx]) > 0;
            }
        Log("pixel mode %.0fx: %zu of %zu samples differ from their source pixel", zi, bad, n);
        check(bad == 0, "pixel mode shows exact source pixels");

        // Sharpness 0 is the original Catmull-Rom; sharper changes the picture.
        ImageParams sharp = plain;
        sharp.a = CubicA(1.0);
        DrawDesktop(g, c, T(rt), zv, sharp, c.texRot);
        std::vector<uint32_t> simg = ReadBack(g, rt.tex.Get());
        double sd = MeanAbsDiff(simg, zimg);
        Log("sharpness 1 vs 0 at %.2fx: mean abs diff %.3f", zoom, sd);
        check(sd > 0.001 && sd < 10, "sharpening changes edges, not the image");

        // Linear-light filtering is exact at 1x (sRGB round trip).
        ImageParams lin = plain;
        lin.linear = true;
        DrawDesktop(g, c, T(rt), one, lin, c.texRot);
        double ld = MeanAbsDiff(ReadBack(g, rt.tex.Get()), base1x);
        Log("linear light at 1x vs plain: mean abs diff %.3f", ld);
        check(ld < 0.05, "linear-light path round-trips at 1x");

        // Colour filters.
        ImageParams inv = plain;
        inv.color = DL_COLOR_INVERT;
        DrawDesktop(g, c, T(rt), one, inv, c.texRot);
        std::vector<uint32_t> iimg = ReadBack(g, rt.tex.Get());
        size_t ibad = 0;
        for (size_t i = 0; i < iimg.size(); i += 13)
            for (int ch = 0; ch < 3; ++ch) ibad += std::abs(Ch(iimg[i], ch) - (255 - Ch(base1x[i], ch))) > 1;
        check(ibad == 0, "invert filter gives 255 - value");
        ImageParams gray = plain;
        gray.color = DL_COLOR_GRAYSCALE;
        DrawDesktop(g, c, T(rt), one, gray, c.texRot);
        std::vector<uint32_t> gimg = ReadBack(g, rt.tex.Get());
        size_t gbad = 0;
        for (size_t i = 0; i < gimg.size(); i += 13) gbad += Ch(gimg[i], 0) != Ch(gimg[i], 1) || Ch(gimg[i], 1) != Ch(gimg[i], 2);
        check(gbad == 0, "grayscale filter gives equal channels");
        WriteBmp(dir + L"\\filter-invert.bmp", iimg.data(), W, H);
    }

    // 5. HDR path. An SDR image drawn into an FP16 scRGB target at SDR white
    //    W must read back as the same picture (after / W and sRGB encoding).
    {
        RT hr = MakeRT(g, W, H, true);
        const float white = 2.5f; // 200 nits, a typical SDR level on an HDR monitor
        Capture s;
        s.rc = c.rc;
        if (EnsureFirstFrame(g, s, 0)) // no backend: a GDI seed, typeless with UNORM and sRGB views
        {
            DrawDesktop(g, s, T(hr, true, white), one, plain, 0);
            std::vector<uint32_t> himg = ReadBack(g, hr.tex.Get(), white);
            double d = MeanAbsDiff(himg, ref);
            Log("FP16 scRGB path (SDR white %.1f) vs GDI: mean abs diff %.3f", white, d);
            check(d < 0.6, "HDR output path reproduces SDR content at SDR white");
        }
        // A real capture with the HDR format list (FP16 on an HDR desktop). One
        // duplication per output at a time, so free the main one meanwhile.
        StopCapture(c);
        Capture f;
        if (StartCapture(g, f, info, DL_CAPTURE_DUPLICATION, true, true) && WaitRealImage(g, f, 1.0) && f.hdr)
        {
            DrawDesktop(g, f, T(hr, true, f.white), one, plain, f.texRot);
            double d = MeanAbsDiff(ReadBack(g, hr.tex.Get(), f.white), ref);
            Log("FP16 duplication capture -> scRGB target vs GDI: mean abs diff %.3f (white %.2f)", d, f.white);
            check(d < 1.0, "FP16 capture path matches the screen");
        }
        else if (f.backend) Log("note: duplication gave %s images on this SDR desktop; FP16 capture check skipped", f.hdr ? "FP16" : "BGRA8");
        else check(false, "duplication accepts the HDR format list");
        StopCapture(f);
        if (!StartCapture(g, c, info, DL_CAPTURE_DUPLICATION, false) || !WaitRealImage(g, c, 1.0)) { Log("FAIL: capture restart"); return 5; }
    }

    // 6. Windows.Graphics.Capture backend gives the same picture.
    {
        Capture w;
        if (StartCapture(g, w, info, DL_CAPTURE_WGC, false))
        {
            WaitRealImage(g, w, 1.5);
            DrawDesktop(g, w, T(rt), one, plain, w.texRot);
            double d = MeanAbsDiff(ReadBack(g, rt.tex.Get()), ref);
            Log("WGC (%s) at 1x vs GDI: mean abs diff %.3f", w.seeded ? "GDI seed" : "live image", d);
            check(!w.seeded && d < 1.0, "WGC capture matches the screen");
        }
        else check(false, "WGC capture starts");
        StopCapture(w);
    }

    // 7. Presenter letterbox: picture centred, bars black.
    {
        RT pr = MakeRT(g, 1280, 720);
        Fit fit = Letterbox(W, H, 1280, 720);
        DrawDesktop(g, c, T(pr, false, 1, fit), one, plain, c.texRot);
        std::vector<uint32_t> pimg = ReadBack(g, pr.tex.Get());
        bool barsBlack = true;
        if (fit.offX >= 2) barsBlack = (pimg[360 * 1280 + 0] & 0xFFFFFF) == 0 && (pimg[360 * 1280 + 1279] & 0xFFFFFF) == 0;
        if (fit.offY >= 2) barsBlack = barsBlack && (pimg[0 * 1280 + 640] & 0xFFFFFF) == 0 && (pimg[719 * 1280 + 640] & 0xFFFFFF) == 0;
        int cx = (int)(fit.offX + (W / 2 + 0.5) * fit.scale), cy = (int)(fit.offY + (H / 2 + 0.5) * fit.scale);
        int md = MaxChannelDiff(pimg[(size_t)cy * 1280 + cx], base1x[(size_t)(H / 2) * W + W / 2]);
        Log("presenter letterbox 1280x720: scale %.3f, offset %.0f,%.0f, centre diff %d", fit.scale, fit.offX, fit.offY, md);
        check(barsBlack, "presenter bars are black");
        WriteBmp(dir + L"\\presenter.bmp", pimg.data(), 1280, 720);
    }

    // 8. Cursors: static shapes at several sizes, and animated frames.
    CursorCache cc;
    struct { LPCWSTR id; const char* name; } shapes[] = { { IDC_ARROW, "arrow" }, { IDC_IBEAM, "ibeam" }, { IDC_HAND, "hand" } };
    for (auto& s2 : shapes)
    {
        HCURSOR hc = LoadCursorW(nullptr, s2.id);
        for (double s : { 1.0, 2.0, 4.0 })
        {
            double t0 = Now();
            const CursorTex* ct = cc.Get(g, hc, s);
            double ms = (Now() - t0) * 1000;
            if (!ct) { check(false, "cursor image"); continue; }
            Log("cursor %s at %.0fx: native %dx%d, image %dx%d (bucket %d), hotspot %d,%d, invert %s, %.2f ms", s2.name, s,
                ct->baseW, ct->baseH, ct->w, ct->h, ct->bucket, ct->hotX, ct->hotY, ct->invert ? "yes" : "no", ms);
        }
    }
    {
        HCURSOR busy = LoadCursorW(nullptr, IDC_WAIT);
        CursorAnimation an = QueryAnimation(busy);
        Log("busy cursor: %d frame%s, %.2f s loop", an.steps, an.steps == 1 ? "" : "s", an.total);
        if (an.steps > 1)
        {
            CursorImage f0, f1;
            int mid = an.steps / 2;
            bool ok = CursorFrameToImage(busy, 0, f0) && CursorFrameToImage(busy, mid, f1) && f0.w == f1.w && f0.h == f1.h;
            size_t differ = 0;
            if (ok)
                for (size_t i = 0; i < f0.color.size(); ++i) differ += f0.color[i] != f1.color[i];
            Log("busy cursor frames 0 and %d: %zu pixels differ", mid, differ);
            check(ok && differ > 0, "animated cursor frames are distinct");
            const CursorTex* a0 = cc.Get(g, busy, 2.0, 0);
            const void* t0 = a0 ? a0->color.Get() : nullptr;
            const CursorTex* a1 = cc.Get(g, busy, 2.0, an.total * 0.5 + 1e-3);
            check(a0 && a1 && a1->color.Get() != t0, "cursor cache steps through animation frames");
        }
        else Log("note: the busy cursor in this scheme is not animated; animation check skipped");
    }
    {
        HCURSOR hc = LoadCursorW(nullptr, IDC_ARROW);
        double s = std::min(zoom, 6.0);
        const CursorTex* ct = cc.Get(g, hc, s);
        if (ct)
        {
            DrawDesktop(g, c, T(rt), zv, plain, c.texRot);
            double kx = ct->baseW * s / ct->w, ky = ct->baseH * s / ct->h;
            Quad q{ (float)(ToScreen(lx + 0.5, zv.ox, zoom) - (ct->hotX + 0.5) * kx),
                    (float)(ToScreen(ly + 0.5, zv.oy, zoom) - (ct->hotY + 0.5) * ky), (float)(ct->w * kx), (float)(ct->h * ky) };
            DrawCursor(g, T(rt), q, ct->color.Get(), ct->invert.Get());
            std::vector<uint32_t> cimg = ReadBack(g, rt.tex.Get());
            WriteBmp(dir + L"\\zoom-cursor.bmp", cimg.data(), W, H);
            size_t changed = 0;
            for (size_t i = 0; i < cimg.size(); ++i) changed += (cimg[i] & 0xFFFFFF) != (zimg[i] & 0xFFFFFF);
            double expect = q.w * q.h;
            Log("cursor composite: %zu pixels changed, quad %.0fx%.0f at %.1f,%.1f", changed, q.w, q.h, q.x, q.y);
            check(changed > expect * 0.05 && changed < expect, "magnified cursor drawn inside its quad");
        }
    }

    StopCapture(c);
    c = Capture{};
    cc.Clear();
    ResetGpu(g);
    Log("selftest %s (%d failure%s)", failures ? "FAILED" : "passed", failures, failures == 1 ? "" : "s");
    return failures ? 10 : 0;
}
