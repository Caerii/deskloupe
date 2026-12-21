#include "cursor.hpp"

#include "deskloupe/motion.hpp"

#include <algorithm>
#include <cmath>

namespace deskloupe {

static bool ReadBits(HBITMAP b, int w, int h, std::vector<uint32_t>& px)
{
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    px.assign((size_t)w * h, 0);
    HDC dc = GetDC(nullptr);
    int rows = GetDIBits(dc, b, 0, h, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    return rows == h;
}

// color empty = monochrome cursor whose mask holds AND above XOR.
static void Convert(const std::vector<uint32_t>& color, const std::vector<uint32_t>& mask, int w, int h, CursorImage& out)
{
    const size_t n = (size_t)w * h;
    out.w = w;
    out.h = h;
    out.color.assign(n, 0);
    out.invert.assign(n, 0);
    out.hasInvert = false;
    if (!color.empty())
    {
        bool hasAlpha = false, straight = false;
        for (uint32_t p : color)
        {
            uint32_t a = p >> 24;
            if (a) hasAlpha = true;
            uint32_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            if (r > a || g > a || b > a) straight = true;
        }
        for (size_t i = 0; i < n; ++i)
        {
            uint32_t p = color[i];
            bool m = (mask[i] & 0xFFFFFF) != 0;
            if (hasAlpha)
            {
                uint32_t a = p >> 24;
                if (straight)
                {
                    uint32_t r = ((p >> 16) & 255) * a / 255, g = ((p >> 8) & 255) * a / 255, b = (p & 255) * a / 255;
                    p = (a << 24) | (r << 16) | (g << 8) | b;
                }
                out.color[i] = p;
            }
            else if (!m) out.color[i] = p | 0xFF000000u;
            else if (p & 0xFFFFFF) { out.invert[i] = 0xFFFFFFFFu; out.hasInvert = true; } // XOR, shown as invert
        }
    }
    else
    {
        for (size_t i = 0; i < n; ++i)
        {
            bool andBit = (mask[i] & 0xFFFFFF) != 0;
            bool xorBit = (mask[i + n] & 0xFFFFFF) != 0;
            if (!andBit) out.color[i] = xorBit ? 0xFFFFFFFFu : 0xFF000000u;
            else if (xorBit) { out.invert[i] = 0xFFFFFFFFu; out.hasInvert = true; }
        }
    }
}

bool CursorToImage(HCURSOR c, CursorImage& out)
{
    ICONINFO ii{};
    if (!c || !GetIconInfo(c, &ii)) return false;
    BITMAP bm{};
    GetObject(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof bm, &bm);
    int w = bm.bmWidth;
    int h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
    std::vector<uint32_t> mask, color;
    bool ok = w > 0 && h > 0;
    if (ok && ii.hbmColor) ok = ReadBits(ii.hbmColor, w, h, color) && ReadBits(ii.hbmMask, w, h, mask);
    else if (ok) ok = ReadBits(ii.hbmMask, w, h * 2, mask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!ok) return false;
    Convert(color, mask, w, h, out);
    out.hotX = (int)ii.xHotspot;
    out.hotY = (int)ii.yHotspot;
    return true;
}

// GetCursorFrameInfo is exported by user32 on every Windows since XP but not
// declared in the SDK: (cursor, 0, step, &rate in jiffies, &steps) -> frame.
typedef HCURSOR(WINAPI* GetCursorFrameInfoFn)(HCURSOR, DWORD, DWORD, DWORD*, DWORD*);
static GetCursorFrameInfoFn FrameInfoFn()
{
    static GetCursorFrameInfoFn fn = (GetCursorFrameInfoFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetCursorFrameInfo");
    return fn;
}

int CursorAnimation::StepAt(double t) const
{
    if (steps <= 1 || total <= 0) return 0;
    double r = std::fmod(t, total);
    for (int i = 0; i < steps; ++i)
    {
        r -= durations[i];
        if (r < 0) return i;
    }
    return steps - 1;
}

CursorAnimation QueryAnimation(HCURSOR c)
{
    CursorAnimation a;
    auto fn = FrameInfoFn();
    if (!fn || !c) return a;
    DWORD rate = 0, steps = 0;
    if (!fn(c, 0, 0, &rate, &steps) || steps <= 1) return a;
    a.steps = (int)std::min<DWORD>(steps, 256);
    for (int i = 0; i < a.steps; ++i)
    {
        DWORD r = 0, n = 0;
        fn(c, 0, (DWORD)i, &r, &n);
        double d = (r ? r : 6) / 60.0; // jiffies
        a.durations.push_back(d);
        a.total += d;
    }
    return a;
}

bool CursorFrameToImage(HCURSOR c, int step, CursorImage& out)
{
    if (step == 0) return CursorToImage(c, out);
    if (auto fn = FrameInfoFn())
    {
        DWORD r = 0, n = 0;
        HCURSOR f = fn(c, 0, (DWORD)step, &r, &n);
        if (f && f != c && CursorToImage(f, out)) return true;
    }
    // Fallback: let GDI draw the frame, image and mask separately.
    CursorImage base;
    if (!CursorToImage(c, base)) return false;
    int w = base.w, h = base.h;
    HDC sdc = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(sdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    std::vector<uint32_t> color((size_t)w * h), mask((size_t)w * h);
    bool ok = true;
    for (int pass = 0; pass < 2 && ok; ++pass)
    {
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { ok = false; break; }
        HGDIOBJ old = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)w * h * 4);
        ok = DrawIconEx(dc, 0, 0, c, w, h, (UINT)step, nullptr, pass == 0 ? DI_IMAGE : DI_MASK) != 0;
        GdiFlush();
        memcpy(pass == 0 ? color.data() : mask.data(), bits, (size_t)w * h * 4);
        SelectObject(dc, old);
        DeleteObject(bmp);
    }
    DeleteDC(dc);
    ReleaseDC(nullptr, sdc);
    if (!ok) return false;
    Convert(color, mask, w, h, out);
    out.hotX = base.hotX;
    out.hotY = base.hotY;
    return true;
}

HCURSOR CursorAtSize(HCURSOR c, int size)
{
    return (HCURSOR)CopyImage(c, IMAGE_CURSOR, size, size, LR_COPYFROMRESOURCE);
}

static bool Upload(Gpu& g, const CursorImage& img, CursorTex& t)
{
    t.w = img.w;
    t.h = img.h;
    t.hotX = img.hotX;
    t.hotY = img.hotY;
    if (!MakeTexture(g, img.color.data(), img.w, img.h, t.color)) return false;
    t.invert.Reset();
    if (img.hasInvert && !MakeTexture(g, img.invert.data(), img.w, img.h, t.invert)) return false;
    return true;
}

void CursorCache::Clear()
{
    for (auto& s : sources_)
        if (s.owned && s.handle) DestroyCursor(s.handle);
    sources_.clear();
    entries_.clear();
}

CursorCache::Source* CursorCache::GetSource(HCURSOR c, int bucket)
{
    for (auto& s : sources_)
        if (s.src == c && s.bucket == bucket) return &s;
    if (sources_.size() > 64) Clear();
    Source s;
    s.src = c;
    s.bucket = bucket;
    CursorImage base;
    if (!CursorToImage(c, base)) return nullptr;
    s.baseW = base.w;
    s.baseH = base.h;
    s.handle = c;
    if (bucket)
    {
        // A larger copy from the resource, if it really is larger.
        if (HCURSOR big = CursorAtSize(c, bucket))
        {
            CursorImage bi;
            if (CursorToImage(big, bi) && bi.w > base.w) { s.handle = big; s.owned = true; }
            else DestroyCursor(big);
        }
    }
    s.anim = QueryAnimation(s.handle);
    if (s.owned && s.anim.steps <= 1)
    {
        CursorAnimation orig = QueryAnimation(c);
        if (orig.steps > 1)
        {
            // The large copy lost the animation: animate the native size instead.
            DestroyCursor(s.handle);
            s.handle = c;
            s.owned = false;
            s.anim = orig;
        }
    }
    sources_.push_back(std::move(s));
    return &sources_.back();
}

const CursorAnimation* CursorCache::Animation(HCURSOR c)
{
    Source* s = GetSource(c, 0);
    return s ? &s->anim : nullptr;
}

const CursorTex* CursorCache::Get(Gpu& g, HCURSOR c, double scale, double t)
{
    if (!c) return nullptr;
    Source* base = GetSource(c, 0);
    if (!base) return nullptr;
    int bucket = CursorBucket(base->baseW, scale);
    Source* s = bucket ? GetSource(c, bucket) : base;
    if (!s) return nullptr;
    int step = s->anim.StepAt(t);
    for (auto& e : entries_)
        if (e.src == c && e.bucket == bucket && e.step == step) return &e;
    if (entries_.size() > 256) entries_.clear();

    CursorImage img;
    if (!CursorFrameToImage(s->handle, step, img)) return nullptr;
    CursorTex tex;
    tex.src = c;
    tex.bucket = bucket;
    tex.step = step;
    tex.baseW = s->baseW;
    tex.baseH = s->baseH;
    if (!Upload(g, img, tex)) return nullptr;
    entries_.push_back(std::move(tex));
    return &entries_.back();
}

} // namespace deskloupe
