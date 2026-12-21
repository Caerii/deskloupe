#include "gpu.hpp"

#include <d3dcompiler.h>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace deskloupe {

// ---------------------------------------------------------------- logging

static thread_local dl_log_fn t_logFn = nullptr;
static thread_local void* t_logUser = nullptr;

LogScope::LogScope(dl_log_fn fn, void* user) : prevFn(t_logFn), prevUser(t_logUser)
{
    t_logFn = fn;
    t_logUser = user;
}
LogScope::~LogScope()
{
    t_logFn = prevFn;
    t_logUser = prevUser;
}

bool LogEnabled() { return t_logFn != nullptr; }

void Log(const char* fmt, ...)
{
    if (!t_logFn) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    t_logFn(t_logUser, buf);
}

double Now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- shaders

static const char* kShader = R"(
cbuffer C : register(b0) { float2 origin; float invZ; float rot; float2 desk; float2 texSize; };
cbuffer Q : register(b1) { float4 rect; float2 vp; float2 qpad; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);

float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// Monitor-local desktop coords -> duplicated texture coords. The duplication
// surface is in the panel's native (unrotated) orientation.
float2 ToTex(float2 d)
{
    if (rot < 0.5) return d;
    if (rot < 1.5) return float2(d.y, desk.x - d.x);
    if (rot < 2.5) return desk - d;
    return float2(desk.y - d.y, d.x);
}

float3 Tap(float2 p) { return tex.SampleLevel(smp, p / texSize, 0).rgb; }

// Catmull-Rom from 9 bilinear taps: crisp when magnified, exact at 1x.
float4 PS(float4 pos : SV_Position) : SV_Target
{
    float2 sp = ToTex(origin + pos.xy * invZ);
    float2 t1 = floor(sp - 0.5) + 0.5;
    float2 f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t12 = t1 + w2 / w12;
    float2 ta = t1 - 1, tb = t1 + 2;
    float3 c =
        Tap(float2(ta.x,  ta.y))  * w0.x  * w0.y  + Tap(float2(t12.x, ta.y))  * w12.x * w0.y  + Tap(float2(tb.x, ta.y))  * w3.x * w0.y +
        Tap(float2(ta.x,  t12.y)) * w0.x  * w12.y + Tap(float2(t12.x, t12.y)) * w12.x * w12.y + Tap(float2(tb.x, t12.y)) * w3.x * w12.y +
        Tap(float2(ta.x,  tb.y))  * w0.x  * w3.y  + Tap(float2(t12.x, tb.y))  * w12.x * w3.y  + Tap(float2(tb.x, tb.y))  * w3.x * w3.y;
    return float4(saturate(c), 1);
}

// Cursor quad (premultiplied BGRA, or a white invert mask).
struct QO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
QO QVS(uint id : SV_VertexID)
{
    float2 uv = float2((float)(id & 1), (float)(id >> 1));
    float2 px = rect.xy + uv * rect.zw;
    QO o;
    o.pos = float4(px.x / vp.x * 2 - 1, 1 - px.y / vp.y * 2, 0, 1);
    o.uv = uv;
    return o;
}
float4 QPS(QO i) : SV_Target { return tex.Sample(smp, i.uv); }
)";

bool Shaders::Compile()
{
    auto one = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> err;
        HRESULT hr = D3DCompile(kShader, strlen(kShader), "deskloupe", nullptr, nullptr, entry, target,
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err);
        if (FAILED(hr)) { Log("shader %s: %s", entry, err ? (const char*)err->GetBufferPointer() : "?"); return false; }
        return true;
    };
    return one("VS", "vs_5_0", vs) && one("PS", "ps_5_0", ps) && one("QVS", "vs_5_0", qvs) && one("QPS", "ps_5_0", qps);
}

struct CB { float ox, oy, invZ, rot, dw, dh, tw, th; };
struct QCB { float x, y, w, h, vw, vh, pad0, pad1; };

// ---------------------------------------------------------------- device

void ResetGpu(Gpu& g)
{
    if (g.ctx) { g.ctx->ClearState(); g.ctx->Flush(); }
    if (g.wait) CloseHandle(g.wait);
    g = Gpu{};
}

bool FindOutput(HMONITOR mon, ComPtr<IDXGIAdapter1>& adOut, ComPtr<IDXGIOutput1>& outOut, DXGI_OUTPUT_DESC& od)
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
            out->GetDesc(&od);
            if (od.Monitor == mon) { adOut = ad; out.As(&outOut); return outOut != nullptr; }
        }
    }
    return false;
}

static D3D11_BUFFER_DESC CbDesc(UINT size)
{
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = size;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return bd;
}

bool InitGpu(Gpu& g, IDXGIAdapter1* ad, const Shaders& sh)
{
    ResetGpu(g);
    DXGI_ADAPTER_DESC1 d;
    ad->GetDesc1(&d);
    g.luid = d.AdapterLuid;
    D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   fl, 2, D3D11_SDK_VERSION, &g.dev, nullptr, &g.ctx);
    if (FAILED(hr)) { Log("D3D11CreateDevice failed 0x%08x", (unsigned)hr); return false; }

    g.dev->CreateVertexShader(sh.vs->GetBufferPointer(), sh.vs->GetBufferSize(), nullptr, &g.vs);
    g.dev->CreatePixelShader(sh.ps->GetBufferPointer(), sh.ps->GetBufferSize(), nullptr, &g.ps);
    g.dev->CreateVertexShader(sh.qvs->GetBufferPointer(), sh.qvs->GetBufferSize(), nullptr, &g.qvs);
    g.dev->CreatePixelShader(sh.qps->GetBufferPointer(), sh.qps->GetBufferSize(), nullptr, &g.qps);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g.dev->CreateSamplerState(&sd, &g.smp);

    D3D11_BUFFER_DESC bd = CbDesc(sizeof(CB));
    g.dev->CreateBuffer(&bd, nullptr, &g.cb);
    bd = CbDesc(sizeof(QCB));
    g.dev->CreateBuffer(&bd, nullptr, &g.qcb);

    D3D11_BLEND_DESC b{};
    auto& rt = b.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_ONE;               // premultiplied alpha
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g.dev->CreateBlendState(&b, &g.premul);
    rt.SrcBlend = D3D11_BLEND_INV_DEST_COLOR;    // s*(1-d) + d*(1-s): s=1 inverts, s=0 keeps
    rt.DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
    rt.DestBlendAlpha = D3D11_BLEND_ONE;
    g.dev->CreateBlendState(&b, &g.invert);

    Log("gpu ready: %ls", d.Description);
    return true;
}

// ---------------------------------------------------------------- capture

HRESULT StartDup(Gpu& g, Cap& c)
{
    c.dup.Reset();
    c.haveFrame = false;
    HRESULT hr;
    ComPtr<IDXGIOutput5> o5;
    if (SUCCEEDED(c.out.As(&o5)))
    {
        DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
        hr = o5->DuplicateOutput1(g.dev.Get(), 0, 1, fmts, &c.dup);
    }
    else hr = c.out->DuplicateOutput(g.dev.Get(), &c.dup);
    if (FAILED(hr)) { Log("DuplicateOutput failed 0x%08x", (unsigned)hr); return hr; }
    DXGI_OUTDUPL_DESC dd;
    c.dup->GetDesc(&dd);
    switch (dd.Rotation)
    {
    case DXGI_MODE_ROTATION_ROTATE90: c.rot = 1; break;
    case DXGI_MODE_ROTATION_ROTATE180: c.rot = 2; break;
    case DXGI_MODE_ROTATION_ROTATE270: c.rot = 3; break;
    default: c.rot = 0; break;
    }
    Log("duplication: mode %ux%u rotation code %u", dd.ModeDesc.Width, dd.ModeDesc.Height, c.rot);
    return S_OK;
}

HRESULT Pump(Gpu& g, Cap& c, UINT timeoutMs, bool* gotImage)
{
    if (gotImage) *gotImage = false;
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
        if (!c.tex || c.seeded || td.Width != c.tw || td.Height != c.th)
        {
            D3D11_TEXTURE2D_DESC nd{};
            nd.Width = td.Width; nd.Height = td.Height; nd.MipLevels = 1; nd.ArraySize = 1;
            nd.Format = td.Format; nd.SampleDesc.Count = 1;
            nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            c.tex.Reset();
            c.srv.Reset();
            g.dev->CreateTexture2D(&nd, nullptr, &c.tex);
            g.dev->CreateShaderResourceView(c.tex.Get(), nullptr, &c.srv);
            c.tw = td.Width; c.th = td.Height;
            c.seeded = false;
            Log("frame texture %ux%u fmt %d", td.Width, td.Height, (int)td.Format);
        }
        g.ctx->CopyResource(c.tex.Get(), t.Get());
        c.texRot = c.rot;
        c.haveFrame = true;
        if (gotImage) *gotImage = true;
    }
    c.dup->ReleaseFrame();
    return S_OK;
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

bool MakeTexture(Gpu& g, const uint32_t* bgra, int w, int h, ComPtr<ID3D11ShaderResourceView>& srv)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ bgra, (UINT)w * 4, 0 };
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(g.dev->CreateTexture2D(&d, &sd, &t))) return false;
    srv.Reset();
    return SUCCEEDED(g.dev->CreateShaderResourceView(t.Get(), nullptr, &srv));
}

bool WaitFirstFrame(Gpu& g, Cap& c, double seconds)
{
    // Pointer-only frames return at once, so count wall time, not tries.
    double end = Now() + seconds;
    while (!c.haveFrame && Now() < end)
        if (FAILED(Pump(g, c, 10, nullptr))) break;
    if (c.haveFrame) return true;

    // A static desktop sends no image until something changes: seed with GDI.
    std::vector<uint32_t> px;
    if (!CaptureGdi(c.rc, px)) { Log("gdi seed failed"); return false; }
    int W = c.rc.right - c.rc.left, H = c.rc.bottom - c.rc.top;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ px.data(), (UINT)W * 4, 0 };
    c.tex.Reset();
    c.srv.Reset();
    if (FAILED(g.dev->CreateTexture2D(&d, &sd, &c.tex))) return false;
    g.dev->CreateShaderResourceView(c.tex.Get(), nullptr, &c.srv);
    c.tw = W; c.th = H;
    c.texRot = 0; // GDI images are in desktop orientation
    c.seeded = true;
    c.haveFrame = true;
    Log("no duplication image yet; seeded from GDI");
    return true;
}

// ---------------------------------------------------------------- drawing

void DrawDesktop(Gpu& g, Cap& c, ID3D11RenderTargetView* rtv, UINT W, UINT H, double ox, double oy, double z, UINT rot)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.ctx->Map(g.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        CB cb{ (float)ox, (float)oy, (float)(1.0 / z), (float)rot, (float)W, (float)H, (float)c.tw, (float)c.th };
        memcpy(m.pData, &cb, sizeof cb);
        g.ctx->Unmap(g.cb.Get(), 0);
    }
    D3D11_VIEWPORT vp{ 0, 0, (float)W, (float)H, 0, 1 };
    g.ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g.ctx->RSSetViewports(1, &vp);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->VSSetShader(g.vs.Get(), nullptr, 0);
    g.ctx->PSSetShader(g.ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = c.srv.Get();
    g.ctx->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* s = g.smp.Get();
    g.ctx->PSSetSamplers(0, 1, &s);
    ID3D11Buffer* b = g.cb.Get();
    g.ctx->PSSetConstantBuffers(0, 1, &b);
    g.ctx->Draw(3, 0);
}

void DrawCursor(Gpu& g, ID3D11RenderTargetView* rtv, UINT W, UINT H, const Quad& q,
                ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* invert)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.ctx->Map(g.qcb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        QCB cb{ q.x, q.y, q.w, q.h, (float)W, (float)H, 0, 0 };
        memcpy(m.pData, &cb, sizeof cb);
        g.ctx->Unmap(g.qcb.Get(), 0);
    }
    D3D11_VIEWPORT vp{ 0, 0, (float)W, (float)H, 0, 1 };
    g.ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g.ctx->RSSetViewports(1, &vp);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g.ctx->VSSetShader(g.qvs.Get(), nullptr, 0);
    g.ctx->PSSetShader(g.qps.Get(), nullptr, 0);
    ID3D11Buffer* b = g.qcb.Get();
    g.ctx->VSSetConstantBuffers(1, 1, &b);
    ID3D11SamplerState* s = g.smp.Get();
    g.ctx->PSSetSamplers(0, 1, &s);
    if (color)
    {
        g.ctx->OMSetBlendState(g.premul.Get(), nullptr, 0xffffffff);
        g.ctx->PSSetShaderResources(0, 1, &color);
        g.ctx->Draw(4, 0);
    }
    if (invert)
    {
        g.ctx->OMSetBlendState(g.invert.Get(), nullptr, 0xffffffff);
        g.ctx->PSSetShaderResources(0, 1, &invert);
        g.ctx->Draw(4, 0);
    }
    g.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
}

bool EnsureSwap(Gpu& g, HWND hwnd, UINT W, UINT H)
{
    if (g.sc && g.scW == W && g.scH == H) return true;
    HRESULT hr;
    g.rtv.Reset();
    if (g.sc)
    {
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g.ctx->Flush();
        hr = g.sc->ResizeBuffers(2, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        if (FAILED(hr)) { Log("ResizeBuffers failed 0x%08x", (unsigned)hr); return false; }
    }
    else
    {
        ComPtr<IDXGIDevice> dx;
        g.dev.As(&dx);
        ComPtr<IDXGIAdapter> ad;
        dx->GetAdapter(&ad);
        ComPtr<IDXGIFactory2> f;
        ad->GetParent(IID_PPV_ARGS(&f));
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = W; d.Height = H;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ComPtr<IDXGISwapChain1> sc1;
        hr = f->CreateSwapChainForComposition(g.dev.Get(), &d, nullptr, &sc1);
        if (FAILED(hr)) { Log("CreateSwapChainForComposition failed 0x%08x", (unsigned)hr); return false; }
        sc1.As(&g.sc);
        g.sc->SetMaximumFrameLatency(1);
        g.wait = g.sc->GetFrameLatencyWaitableObject();
        hr = DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(&g.dcomp));
        if (FAILED(hr)) { Log("DCompositionCreateDevice failed 0x%08x", (unsigned)hr); return false; }
        hr = g.dcomp->CreateTargetForHwnd(hwnd, TRUE, &g.target);
        if (FAILED(hr)) { Log("CreateTargetForHwnd failed 0x%08x", (unsigned)hr); return false; }
        g.dcomp->CreateVisual(&g.visual);
        g.visual->SetContent(g.sc.Get());
        g.target->SetRoot(g.visual.Get());
        g.dcomp->Commit();
    }
    ComPtr<ID3D11Texture2D> bb;
    g.sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    g.dev->CreateRenderTargetView(bb.Get(), nullptr, &g.rtv);
    g.scW = W;
    g.scH = H;
    return true;
}

} // namespace deskloupe
