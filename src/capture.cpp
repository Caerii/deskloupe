// Monitor capture: DXGI Desktop Duplication, or Windows.Graphics.Capture as
// the alternative (works where duplication is refused, e.g. some hybrid-GPU
// laptops). Both deliver GPU textures; HDR monitors come in as FP16 scRGB.

#include "gpu.hpp"

#include <algorithm>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#pragma comment(lib, "windowsapp.lib")

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;

namespace deskloupe {

const char* BackendName(int backend) { return backend == 1 ? "duplication" : backend == 2 ? "wgc" : ""; }

// ---------------------------------------------------------------- outputs

static bool Describe(IDXGIAdapter1* ad, IDXGIOutput* out, OutputInfo& info)
{
    info.adapter = ad;
    if (FAILED(out->QueryInterface(IID_PPV_ARGS(&info.output)))) return false;
    out->GetDesc(&info.desc);
    info.hdr = false;
    ComPtr<IDXGIOutput6> o6;
    DXGI_OUTPUT_DESC1 d1;
    if (SUCCEEDED(out->QueryInterface(IID_PPV_ARGS(&o6))) && SUCCEEDED(o6->GetDesc1(&d1)))
        info.hdr = d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    DXGI_ADAPTER_DESC1 ad1;
    ad->GetDesc1(&ad1);
    info.luid = ad1.AdapterLuid;
    return true;
}

bool FindOutput(HMONITOR mon, OutputInfo& info)
{
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
    for (UINT a = 0;; ++a)
    {
        ComPtr<IDXGIAdapter1> ad;
        if (f->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0;; ++o)
        {
            ComPtr<IDXGIOutput> out;
            if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC d;
            out->GetDesc(&d);
            if (d.Monitor == mon) return Describe(ad.Get(), out.Get(), info);
        }
    }
    return false;
}

std::vector<OutputInfo> AdapterOutputs(LUID luid)
{
    std::vector<OutputInfo> v;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return v;
    for (UINT a = 0;; ++a)
    {
        ComPtr<IDXGIAdapter1> ad;
        if (f->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d;
        ad->GetDesc1(&d);
        if (memcmp(&d.AdapterLuid, &luid, sizeof luid) != 0) continue;
        for (UINT o = 0;; ++o)
        {
            ComPtr<IDXGIOutput> out;
            if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
            OutputInfo info;
            if (Describe(ad.Get(), out.Get(), info)) v.push_back(info);
        }
    }
    return v;
}

// SDR content brightness on an HDR monitor, in scRGB units (1.0 = 80 nits).
static float SdrWhite(const wchar_t* gdiDevice)
{
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 1;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return 1;
    for (UINT32 i = 0; i < np; ++i)
    {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
        sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sn.header.size = sizeof sn;
        sn.header.adapterId = paths[i].sourceInfo.adapterId;
        sn.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS || wcscmp(sn.viewGdiDeviceName, gdiDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
        wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        wl.header.size = sizeof wl;
        wl.header.adapterId = paths[i].targetInfo.adapterId;
        wl.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel > 0) return wl.SDRWhiteLevel / 1000.0f;
    }
    return 1;
}

static double RefreshHz(const wchar_t* gdiDevice)
{
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(gdiDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) return dm.dmDisplayFrequency;
    return 0;
}

// ---------------------------------------------------------------- texture

static bool EnsureTex(Gpu& g, Capture& c, UINT w, UINT h, bool hdr)
{
    if (c.tex && c.tw == w && c.th == h && c.hdr == hdr && !c.seeded) return true;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    c.tex.Reset(); c.srv.Reset(); c.srvLinear.Reset();
    if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &c.tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    g.dev->CreateShaderResourceView(c.tex.Get(), &sv, &c.srv);
    if (hdr) c.srvLinear = c.srv;
    else
    {
        sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        g.dev->CreateShaderResourceView(c.tex.Get(), &sv, &c.srvLinear);
    }
    c.tw = w; c.th = h;
    c.hdr = hdr;
    c.seeded = false;
    Log("capture texture %ux%u %s", w, h, hdr ? "FP16 scRGB" : "BGRA8");
    return true;
}

// ---------------------------------------------------------------- duplication

static HRESULT StartDup(Gpu& g, Capture& c, bool hdr)
{
    c.dup.Reset();
    HRESULT hr;
    ComPtr<IDXGIOutput5> o5;
    if (SUCCEEDED(c.output.As(&o5)))
    {
        // Duplication picks the listed format closest to the desktop's: FP16
        // on an HDR desktop, BGRA8 on an SDR one.
        DXGI_FORMAT hdrFmts[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
        DXGI_FORMAT sdrFmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
        hr = hdr ? o5->DuplicateOutput1(g.dev.Get(), 0, 2, hdrFmts, &c.dup) : o5->DuplicateOutput1(g.dev.Get(), 0, 1, sdrFmts, &c.dup);
    }
    else if (!hdr) hr = c.output->DuplicateOutput(g.dev.Get(), &c.dup);
    else hr = E_NOTIMPL;
    if (FAILED(hr)) return hr;
    DXGI_OUTDUPL_DESC dd;
    c.dup->GetDesc(&dd);
    switch (dd.Rotation)
    {
    case DXGI_MODE_ROTATION_ROTATE90: c.rot = 1; break;
    case DXGI_MODE_ROTATION_ROTATE180: c.rot = 2; break;
    case DXGI_MODE_ROTATION_ROTATE270: c.rot = 3; break;
    default: c.rot = 0; break;
    }
    return S_OK;
}

static HRESULT PumpDup(Gpu& g, Capture& c, UINT timeoutMs, bool* got)
{
    if (!c.dup) return DXGI_ERROR_ACCESS_LOST;
    DXGI_OUTDUPL_FRAME_INFO fi;
    ComPtr<IDXGIResource> res;
    HRESULT hr = c.dup->AcquireNextFrame(timeoutMs, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return S_FALSE;
    if (FAILED(hr)) return hr;
    // LastPresentTime == 0: only the pointer changed, no new desktop image.
    if (fi.LastPresentTime.QuadPart != 0)
    {
        ComPtr<ID3D11Texture2D> t;
        res.As(&t);
        D3D11_TEXTURE2D_DESC td;
        t->GetDesc(&td);
        bool hdr = td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (EnsureTex(g, c, td.Width, td.Height, hdr))
        {
            g.ctx->CopyResource(c.tex.Get(), t.Get());
            c.texRot = c.rot;
            c.haveFrame = true;
            *got = true;
        }
    }
    c.dup->ReleaseFrame();
    return S_OK;
}

// ---------------------------------------------------------------- Windows.Graphics.Capture

struct WgcState
{
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device{ nullptr };
    wgc::GraphicsCaptureItem item{ nullptr };
    wgc::Direct3D11CaptureFramePool pool{ nullptr };
    wgc::GraphicsCaptureSession session{ nullptr };
    winrt::event_token token{};
    HANDLE ev = nullptr;
    winrt::Windows::Graphics::SizeInt32 size{};
    wdx::DirectXPixelFormat fmt = wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;

    ~WgcState()
    {
        try
        {
            if (pool) pool.FrameArrived(token);
            if (session) session.Close();
            if (pool) pool.Close();
        }
        catch (...) {}
        if (ev) CloseHandle(ev);
    }
};

template <typename T>
static auto GetDxgiInterface(winrt::Windows::Foundation::IInspectable const& o)
{
    auto access = o.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    ComPtr<T> r;
    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&r)));
    return r;
}

static HRESULT StartWgc(Gpu& g, Capture& c, bool hdr)
{
    try
    {
        if (!wgc::GraphicsCaptureSession::IsSupported()) return E_NOTIMPL;
        auto s = std::make_shared<WgcState>();
        ComPtr<IDXGIDevice> dx;
        g.dev.As(&dx);
        winrt::com_ptr<::IInspectable> insp;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dx.Get(), insp.put()));
        s->device = insp.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForMonitor(c.mon, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(s->item)));
        s->size = s->item.Size();
        s->fmt = hdr ? wdx::DirectXPixelFormat::R16G16B16A16Float : wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
        s->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(s->device, s->fmt, 2, s->size);
        s->ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE ev = s->ev;
        s->token = s->pool.FrameArrived([ev](auto&&, auto&&) { SetEvent(ev); });
        s->session = s->pool.CreateCaptureSession(s->item);
        try { s->session.IsCursorCaptureEnabled(false); } catch (...) {}
        try { s->session.IsBorderRequired(false); } catch (...) {}  // Windows 11; Windows 10 shows a border
        s->session.StartCapture();
        c.wgc = s;
        c.rot = 0; // WGC delivers the desktop orientation
        return S_OK;
    }
    catch (winrt::hresult_error const& e)
    {
        Log("WGC start failed 0x%08x", (unsigned)e.code());
        return e.code();
    }
}

static HRESULT PumpWgc(Gpu& g, Capture& c, UINT timeoutMs, bool* got)
{
    if (!c.wgc) return DXGI_ERROR_ACCESS_LOST;
    WgcState& s = *c.wgc;
    if (timeoutMs) WaitForSingleObject(s.ev, timeoutMs);
    try
    {
        wgc::Direct3D11CaptureFrame frame{ nullptr };
        while (auto f = s.pool.TryGetNextFrame())   // keep only the newest
        {
            if (frame) frame.Close();                // hand the buffer back to the pool
            frame = f;
        }
        if (!frame) return S_FALSE;
        auto cs = frame.ContentSize();
        if (cs.Width != s.size.Width || cs.Height != s.size.Height)
        {
            s.size = cs;
            s.pool.Recreate(s.device, s.fmt, 2, s.size);
        }
        auto t = GetDxgiInterface<ID3D11Texture2D>(frame.Surface());
        D3D11_TEXTURE2D_DESC td;
        t->GetDesc(&td);
        bool hdr = td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        UINT w = std::min<UINT>(td.Width, c.W()), h = std::min<UINT>(td.Height, c.H());
        if (EnsureTex(g, c, c.W(), c.H(), hdr))
        {
            D3D11_BOX box{ 0, 0, 0, w, h, 1 };
            g.ctx->CopySubresourceRegion(c.tex.Get(), 0, 0, 0, 0, t.Get(), 0, &box);
            c.texRot = 0;
            c.haveFrame = true;
            *got = true;
        }
        frame.Close();
        return S_OK;
    }
    catch (winrt::hresult_error const& e)
    {
        return e.code();
    }
}

// ---------------------------------------------------------------- common

bool StartCapture(Gpu& g, Capture& c, const OutputInfo& info, dl_capture_backend pref, bool allowHdr, bool forceHdr)
{
    static thread_local bool apartment = [] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); return true; }();
    (void)apartment;
    c.mon = info.desc.Monitor;
    c.rc = info.desc.DesktopCoordinates;
    c.device = info.desc.DeviceName;
    c.output = info.output;
    c.refreshHz = RefreshHz(c.device.c_str());
    bool hdr = forceHdr || (allowHdr && info.hdr);
    c.white = info.hdr ? SdrWhite(c.device.c_str()) : 1.0f;
    c.haveFrame = false;
    c.lostAt = 0;
    HRESULT hr = E_FAIL;
    if (pref != DL_CAPTURE_WGC)
    {
        hr = StartDup(g, c, hdr);
        if (SUCCEEDED(hr)) c.backend = 1;
        else Log("duplication refused 0x%08x%s", (unsigned)hr, pref == DL_CAPTURE_AUTO ? ", trying WGC" : "");
    }
    if (FAILED(hr) && pref != DL_CAPTURE_DUPLICATION)
    {
        hr = StartWgc(g, c, hdr);
        if (SUCCEEDED(hr)) c.backend = 2;
    }
    if (FAILED(hr)) return false;
    Log("capture %ls (%ld,%ld %ux%u, %.0f Hz) via %s, %s desktop%s", c.device.c_str(), c.rc.left, c.rc.top, c.W(), c.H(),
        c.refreshHz, BackendName(c.backend), info.hdr ? "HDR" : "SDR", hdr ? ", FP16 requested" : "");
    if (info.hdr) Log("SDR white %.2f (scRGB units)", c.white);
    return true;
}

void StopCapture(Capture& c)
{
    c.dup.Reset();
    c.wgc.reset();
    c.haveFrame = false;
    c.backend = 0;
}

HRESULT PumpCapture(Gpu& g, Capture& c, UINT timeoutMs, bool* gotImage)
{
    bool got = false;
    HRESULT hr = c.backend == 2 ? PumpWgc(g, c, timeoutMs, &got) : PumpDup(g, c, timeoutMs, &got);
    if (gotImage) *gotImage = got;
    return hr;
}

bool CaptureGdi(const RECT& rc, std::vector<uint32_t>& px)
{
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp)
    {
        HGDIOBJ old = SelectObject(mdc, bmp);
        ok = BitBlt(mdc, 0, 0, W, H, sdc, rc.left, rc.top, SRCCOPY | CAPTUREBLT) != 0;
        GdiFlush();
        if (ok) px.assign((const uint32_t*)bits, (const uint32_t*)bits + (size_t)W * H);
        SelectObject(mdc, old);
        DeleteObject(bmp);
    }
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    return ok;
}

bool EnsureFirstFrame(Gpu& g, Capture& c, double seconds)
{
    // Pointer-only updates return at once, so count wall time, not tries.
    double end = Now() + seconds;
    while (!c.haveFrame && Now() < end)
        if (FAILED(PumpCapture(g, c, 10, nullptr))) break;
    if (c.haveFrame) return true;

    // A static desktop sends no image until something changes: seed with GDI.
    std::vector<uint32_t> px;
    if (!CaptureGdi(c.rc, px)) { Log("gdi seed failed"); return false; }
    const UINT W = c.W(), H = c.H();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ px.data(), W * 4, 0 };
    c.tex.Reset(); c.srv.Reset(); c.srvLinear.Reset();
    if (FAILED(g.dev->CreateTexture2D(&d, &sd, &c.tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    g.dev->CreateShaderResourceView(c.tex.Get(), &sv, &c.srv);
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    g.dev->CreateShaderResourceView(c.tex.Get(), &sv, &c.srvLinear);
    c.tw = W; c.th = H;
    c.texRot = 0;   // GDI images are in desktop orientation
    c.hdr = false;  // an SDR image even on an HDR monitor
    c.seeded = true;
    c.haveFrame = true;
    Log("no capture image yet; seeded from GDI");
    return true;
}

} // namespace deskloupe
