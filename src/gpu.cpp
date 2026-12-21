#include "gpu.hpp"

#include <d3d11_4.h>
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
cbuffer C : register(b0)
{
    float2 origin; float invZ; float rot;
    float2 desk; float2 texSize;
    float2 fitOff; float fitScale; float a;
    float pixels; float encodeOut; float color; float hdr;
    float white; float srcScale; float2 cpad;
};
cbuffer Q : register(b1) { float4 rect; float2 vp; float qhdr; float qwhite; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);

float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// Monitor-local desktop coords -> texture coords (the duplication surface is
// in the panel's native, unrotated orientation).
float2 ToTex(float2 d)
{
    if (rot < 0.5) return d;
    if (rot < 1.5) return float2(d.y, desk.x - d.x);
    if (rot < 2.5) return desk - d;
    return float2(desk.y - d.y, d.x);
}

float3 SrgbToLinear(float3 c)
{
    c = max(c, 0);
    return lerp(pow((c + 0.055) / 1.055, 2.4), c / 12.92, step(c, 0.04045));
}
float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    return lerp(1.055 * pow(c, 1.0 / 2.4) - 0.055, c * 12.92, step(c, 0.0031308));
}

float3 Tap(float2 p) { return tex.SampleLevel(smp, p / texSize, 0).rgb; }

// Keys cubic, a = -0.5 is Catmull-Rom; more negative is sharper.
float2 K1(float2 x) { return ((a + 2) * x - (a + 3)) * x * x + 1; }
float2 K2(float2 x) { return ((a * x - 5 * a) * x + 8 * a) * x - 4 * a; }

float4 PS(float4 pos : SV_Position) : SV_Target
{
    float2 m = (pos.xy - fitOff) / fitScale;           // monitor px
    if (any(m < 0) || any(m > desk)) return float4(0, 0, 0, 1);
    float2 sp = ToTex(origin + m * invZ);
    float3 c;
    if (pixels > 0.5)
    {
        int2 ip = int2(clamp(floor(sp), 0, texSize - 1));
        c = tex.Load(int3(ip, 0)).rgb;
    }
    else
    {
        // 4x4 cubic from 9 bilinear taps (the middle pair of each axis merged).
        float2 t1 = floor(sp - 0.5) + 0.5;
        float2 f = sp - t1;
        float2 w0 = K2(1 + f), w1 = K1(f), w2 = K1(1 - f), w3 = K2(2 - f);
        float2 w12 = w1 + w2;
        float2 t12 = t1 + w2 / w12;
        float2 ta = t1 - 1, tb = t1 + 2;
        c = Tap(float2(ta.x,  ta.y))  * w0.x  * w0.y  + Tap(float2(t12.x, ta.y))  * w12.x * w0.y  + Tap(float2(tb.x, ta.y))  * w3.x * w0.y +
            Tap(float2(ta.x,  t12.y)) * w0.x  * w12.y + Tap(float2(t12.x, t12.y)) * w12.x * w12.y + Tap(float2(tb.x, t12.y)) * w3.x * w12.y +
            Tap(float2(ta.x,  tb.y))  * w0.x  * w3.y  + Tap(float2(t12.x, tb.y))  * w12.x * w3.y  + Tap(float2(tb.x, tb.y))  * w3.x * w3.y;
    }
    c *= srcScale;
    if (hdr > 0.5)
    {
        // scRGB: linear, 1.0 = 80 nits, values above 1 are real highlights.
        c = max(c, 0);
        if (color > 1.5) c = dot(c, float3(0.2126, 0.7152, 0.0722)).xxx;
        else if (color > 0.5) c = max(white - c, 0);
        return float4(c, 1);
    }
    c = encodeOut > 0.5 ? LinearToSrgb(c) : saturate(c);
    if (color > 1.5) c = LinearToSrgb(dot(SrgbToLinear(c), float3(0.2126, 0.7152, 0.0722)).xxx);
    else if (color > 0.5) c = 1 - c;
    return float4(c, 1);
}

// Cursor quad: premultiplied sRGB BGRA, or a white invert mask.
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
float4 QPS(QO i) : SV_Target
{
    float4 c = tex.Sample(smp, i.uv);
    if (qhdr > 0.5 && c.a > 0) c.rgb = SrgbToLinear(c.rgb / c.a) * qwhite * c.a;
    return c;
}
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

struct CB
{
    float ox, oy, invZ, rot;
    float dw, dh, tw, th;
    float fitX, fitY, fitScale, a;
    float pixels, encodeOut, color, hdr;
    float white, srcScale, pad0, pad1;
};
struct QCB { float x, y, w, h, vw, vh, hdr, white; };

// ---------------------------------------------------------------- device

void ResetGpu(Gpu& g)
{
    if (g.ctx) { g.ctx->ClearState(); g.ctx->Flush(); }
    g = Gpu{};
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
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(g.ctx.As(&mt))) mt->SetMultithreadProtected(TRUE); // WGC touches the device from its own threads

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

// ---------------------------------------------------------------- swapchains

void ResetSwap(Swap& s)
{
    if (s.wait) CloseHandle(s.wait);
    s = Swap{};
}

bool EnsureSwap(Gpu& g, Swap& s, HWND hwnd, UINT W, UINT H, bool hdr, bool composition)
{
    if (W == 0 || H == 0) return false;
    if (s.sc && s.w == W && s.h == H && s.hdr == hdr) return true;
    const DXGI_FORMAT fmt = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    HRESULT hr;
    s.rtv.Reset();
    if (s.sc)
    {
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g.ctx->Flush();
        hr = s.sc->ResizeBuffers(2, W, H, fmt, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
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
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ComPtr<IDXGISwapChain1> sc1;
        if (composition)
        {
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = f->CreateSwapChainForComposition(g.dev.Get(), &d, nullptr, &sc1);
        }
        else
        {
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            d.Scaling = DXGI_SCALING_NONE;
            hr = f->CreateSwapChainForHwnd(g.dev.Get(), hwnd, &d, nullptr, nullptr, &sc1);
            if (SUCCEEDED(hr)) f->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        if (FAILED(hr)) { Log("create swapchain failed 0x%08x", (unsigned)hr); return false; }
        sc1.As(&s.sc);
        s.sc->SetMaximumFrameLatency(1);
        s.wait = s.sc->GetFrameLatencyWaitableObject();
        s.composition = composition;
        if (composition)
        {
            hr = DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(&s.dcomp));
            if (FAILED(hr)) { Log("DCompositionCreateDevice failed 0x%08x", (unsigned)hr); return false; }
            hr = s.dcomp->CreateTargetForHwnd(hwnd, TRUE, &s.target);
            if (FAILED(hr)) { Log("CreateTargetForHwnd failed 0x%08x", (unsigned)hr); return false; }
            s.dcomp->CreateVisual(&s.visual);
            s.visual->SetContent(s.sc.Get());
            s.target->SetRoot(s.visual.Get());
            s.dcomp->Commit();
        }
    }
    hr = s.sc->SetColorSpace1(hdr ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    if (FAILED(hr)) Log("SetColorSpace1 failed 0x%08x", (unsigned)hr);
    ComPtr<ID3D11Texture2D> bb;
    s.sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    g.dev->CreateRenderTargetView(bb.Get(), nullptr, &s.rtv);
    s.w = W;
    s.h = H;
    s.hdr = hdr;
    return true;
}

// ---------------------------------------------------------------- textures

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

// ---------------------------------------------------------------- drawing

void DrawDesktop(Gpu& g, const Capture& c, const Target& t, const View& v, const ImageParams& ip, UINT rot)
{
    const bool sampleLinear = t.hdr || ip.linear;
    ID3D11ShaderResourceView* srv = sampleLinear && c.srvLinear ? c.srvLinear.Get() : c.srv.Get();
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.ctx->Map(g.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        CB cb{};
        cb.ox = (float)v.ox; cb.oy = (float)v.oy; cb.invZ = (float)(1.0 / v.z); cb.rot = (float)rot;
        cb.dw = (float)c.W(); cb.dh = (float)c.H(); cb.tw = (float)c.tw; cb.th = (float)c.th;
        cb.fitX = (float)t.fit.offX; cb.fitY = (float)t.fit.offY; cb.fitScale = (float)t.fit.scale; cb.a = (float)ip.a;
        cb.pixels = ip.pixels ? 1.f : 0.f;
        cb.encodeOut = (!t.hdr && ip.linear) ? 1.f : 0.f;
        cb.color = (float)ip.color;
        cb.hdr = t.hdr ? 1.f : 0.f;
        cb.white = t.white;
        // An SDR image (a GDI seed) shown in an HDR session sits at SDR white.
        cb.srcScale = (t.hdr && !c.hdr) ? t.white : 1.f;
        memcpy(m.pData, &cb, sizeof cb);
        g.ctx->Unmap(g.cb.Get(), 0);
    }
    D3D11_VIEWPORT vp{ 0, 0, (float)t.w, (float)t.h, 0, 1 };
    g.ctx->OMSetRenderTargets(1, &t.rtv, nullptr);
    g.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g.ctx->RSSetViewports(1, &vp);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->VSSetShader(g.vs.Get(), nullptr, 0);
    g.ctx->PSSetShader(g.ps.Get(), nullptr, 0);
    g.ctx->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* s = g.smp.Get();
    g.ctx->PSSetSamplers(0, 1, &s);
    ID3D11Buffer* b = g.cb.Get();
    g.ctx->PSSetConstantBuffers(0, 1, &b);
    g.ctx->Draw(3, 0);
}

static void SetQuad(Gpu& g, const Target& t, const Quad& q, bool hdrColor)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.ctx->Map(g.qcb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        const Fit& f = t.fit;
        QCB cb{ (float)(f.offX + q.x * f.scale), (float)(f.offY + q.y * f.scale), (float)(q.w * f.scale), (float)(q.h * f.scale),
                (float)t.w, (float)t.h, hdrColor ? 1.f : 0.f, t.white };
        memcpy(m.pData, &cb, sizeof cb);
        g.ctx->Unmap(g.qcb.Get(), 0);
    }
}

void DrawCursor(Gpu& g, const Target& t, const Quad& q, ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* invert)
{
    D3D11_VIEWPORT vp{ 0, 0, (float)t.w, (float)t.h, 0, 1 };
    g.ctx->OMSetRenderTargets(1, &t.rtv, nullptr);
    g.ctx->RSSetViewports(1, &vp);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g.ctx->VSSetShader(g.qvs.Get(), nullptr, 0);
    g.ctx->PSSetShader(g.qps.Get(), nullptr, 0);
    ID3D11Buffer* b = g.qcb.Get();
    g.ctx->VSSetConstantBuffers(1, 1, &b);
    g.ctx->PSSetConstantBuffers(1, 1, &b);
    ID3D11SamplerState* s = g.smp.Get();
    g.ctx->PSSetSamplers(0, 1, &s);
    if (color)
    {
        SetQuad(g, t, q, t.hdr);
        g.ctx->OMSetBlendState(g.premul.Get(), nullptr, 0xffffffff);
        g.ctx->PSSetShaderResources(0, 1, &color);
        g.ctx->Draw(4, 0);
    }
    if (invert)
    {
        SetQuad(g, t, q, false);
        g.ctx->OMSetBlendState(g.invert.Get(), nullptr, 0xffffffff);
        g.ctx->PSSetShaderResources(0, 1, &invert);
        g.ctx->Draw(4, 0);
    }
    g.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
}

} // namespace deskloupe
