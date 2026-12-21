// Internal: D3D11 device, captures, swapchains, drawing. Not part of the API.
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
#include <memory>
#include <string>
#include <vector>

#include "deskloupe/deskloupe.h"
#include "deskloupe/motion.hpp"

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
};

void ResetGpu(Gpu& g);
bool InitGpu(Gpu& g, IDXGIAdapter1* ad, const Shaders& sh);

// A swapchain bound to a window: a composition swapchain through
// DirectComposition for the overlay, or an ordinary HWND swapchain for the
// presenter. HDR swapchains are FP16 scRGB.
struct Swap
{
    bool composition = false;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain3> sc;
    ComPtr<ID3D11RenderTargetView> rtv;
    HANDLE wait = nullptr;
    UINT w = 0, h = 0;
    bool hdr = false;
};
void ResetSwap(Swap& s);
bool EnsureSwap(Gpu& g, Swap& s, HWND hwnd, UINT W, UINT H, bool hdr, bool composition);

// One monitor's output as DXGI sees it.
struct OutputInfo
{
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    DXGI_OUTPUT_DESC desc{};
    bool hdr = false;          // HDR (PQ / BT.2020) desktop
    LUID luid{};
};
bool FindOutput(HMONITOR mon, OutputInfo& info);
std::vector<OutputInfo> AdapterOutputs(LUID luid);

struct WgcState; // capture.cpp

// A live capture of one monitor.
struct Capture
{
    HMONITOR mon = nullptr;
    RECT rc{};                 // monitor rect, desktop coords (physical px)
    std::wstring device;       // GDI device name
    bool hdr = false;          // texture holds scRGB (linear FP16)
    float white = 1;           // SDR white in scRGB units (SDRWhiteLevel / 1000)
    double refreshHz = 0;
    int backend = 0;           // 1 duplication, 2 WGC
    ComPtr<IDXGIOutput1> output;
    ComPtr<IDXGIOutputDuplication> dup;
    std::shared_ptr<WgcState> wgc;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv, srvLinear; // UNORM and UNORM_SRGB views (same for FP16)
    UINT rot = 0;              // rotation reported by duplication
    UINT texRot = 0;           // rotation of the image currently in tex
    UINT tw = 0, th = 0;
    bool haveFrame = false;
    bool seeded = false;       // tex holds a GDI capture
    double lostAt = 0;         // when the capture failed (0 = running)
    double retryAt = 0;        // next restart attempt
    UINT W() const { return rc.right - rc.left; }
    UINT H() const { return rc.bottom - rc.top; }
};

const char* BackendName(int backend);
bool StartCapture(Gpu& g, Capture& c, const OutputInfo& info, dl_capture_backend pref, bool allowHdr, bool forceHdr = false);
void StopCapture(Capture& c);
// Takes the newest image if there is one; gotImage reports whether tex
// changed. S_FALSE on timeout, a failure code when the capture is lost.
HRESULT PumpCapture(Gpu& g, Capture& c, UINT timeoutMs, bool* gotImage);
// If no image has arrived within `seconds` (a static desktop sends none),
// seed the texture with a GDI capture.
bool EnsureFirstFrame(Gpu& g, Capture& c, double seconds);
bool CaptureGdi(const RECT& rc, std::vector<uint32_t>& bgra);
bool MakeTexture(Gpu& g, const uint32_t* bgra, int w, int h, ComPtr<ID3D11ShaderResourceView>& srv);

struct View { double ox = 0, oy = 0, z = 1; };

struct ImageParams
{
    double a = -0.5;           // Keys cubic parameter
    bool pixels = false;       // nearest neighbour
    bool linear = false;       // filter in linear light
    int color = 0;             // dl_color_filter
};

struct Target
{
    ID3D11RenderTargetView* rtv = nullptr;
    UINT w = 0, h = 0;         // render target size
    Fit fit{ 1, 0, 0 };        // monitor px -> target px
    bool hdr = false;
    float white = 1;
};

struct Quad { float x, y, w, h; }; // monitor px

void DrawDesktop(Gpu& g, const Capture& c, const Target& t, const View& v, const ImageParams& ip, UINT rot);
void DrawCursor(Gpu& g, const Target& t, const Quad& q, ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* invert);

} // namespace deskloupe
