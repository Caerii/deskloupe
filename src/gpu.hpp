// Internal: D3D11 device, desktop duplication, drawing. Not part of the API.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>

#include "deskloupe/deskloupe.h"

namespace deskloupe {

using Microsoft::WRL::ComPtr;

// Logging goes to the callback installed on the current thread.
void Log(const char* fmt, ...);
bool LogEnabled();
struct LogScope
{
    LogScope(dl_log_fn fn, void* user);
    ~LogScope();
    dl_log_fn prevFn;
    void* prevUser;
};

double Now(); // seconds, steady clock

struct Shaders
{
    ComPtr<ID3DBlob> vs, ps, qvs, qps;
    bool Compile();
};

struct Gpu
{
    LUID luid{};
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs, qvs;
    ComPtr<ID3D11PixelShader> ps, qps;
    ComPtr<ID3D11SamplerState> smp;
    ComPtr<ID3D11Buffer> cb, qcb;
    ComPtr<ID3D11BlendState> premul, invert;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain2> sc;
    ComPtr<ID3D11RenderTargetView> rtv;
    HANDLE wait = nullptr;
    UINT scW = 0, scH = 0;
};

struct Cap
{
    RECT rc{};                      // monitor rect, desktop coords (physical px)
    ComPtr<IDXGIOutput1> out;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> tex;    // latest desktop frame
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT rot = 0;                   // rotation reported by duplication
    UINT texRot = 0;                // rotation of the image currently in tex
    UINT tw = 0, th = 0;
    bool haveFrame = false;
    bool seeded = false;            // tex holds a GDI capture, not a duplication frame
};

struct Quad { float x, y, w, h; };

void ResetGpu(Gpu& g);
bool FindOutput(HMONITOR mon, ComPtr<IDXGIAdapter1>& ad, ComPtr<IDXGIOutput1>& out, DXGI_OUTPUT_DESC& od);
bool InitGpu(Gpu& g, IDXGIAdapter1* ad, const Shaders& sh);
HRESULT StartDup(Gpu& g, Cap& c);
// Takes the newest desktop image if there is one. gotImage reports whether
// the texture changed. Returns S_FALSE on timeout.
HRESULT Pump(Gpu& g, Cap& c, UINT timeoutMs, bool* gotImage);
// Waits up to `seconds` of wall time for the first image; if the desktop is
// static and none arrives, seeds the texture with a GDI capture.
bool WaitFirstFrame(Gpu& g, Cap& c, double seconds);
bool CaptureGdi(const RECT& rc, std::vector<uint32_t>& bgra);
bool MakeTexture(Gpu& g, const uint32_t* bgra, int w, int h, ComPtr<ID3D11ShaderResourceView>& srv);
bool EnsureSwap(Gpu& g, HWND hwnd, UINT W, UINT H);
void DrawDesktop(Gpu& g, Cap& c, ID3D11RenderTargetView* rtv, UINT W, UINT H, double ox, double oy, double z, UINT rot);
void DrawCursor(Gpu& g, ID3D11RenderTargetView* rtv, UINT W, UINT H, const Quad& q,
                ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* invert);

} // namespace deskloupe
