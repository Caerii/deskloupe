#include "cursor.hpp"

#include "deskloupe/motion.hpp"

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

    out.w = w;
    out.h = h;
    out.hotX = (int)ii.xHotspot;
    out.hotY = (int)ii.yHotspot;
    out.color.assign((size_t)w * h, 0);
    out.invert.assign((size_t)w * h, 0);
    out.hasInvert = false;
    const size_t n = (size_t)w * h;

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
        // Monochrome: AND mask on top, XOR mask below.
        for (size_t i = 0; i < n; ++i)
        {
            bool andBit = (mask[i] & 0xFFFFFF) != 0;
            bool xorBit = (mask[i + n] & 0xFFFFFF) != 0;
            if (!andBit) out.color[i] = xorBit ? 0xFFFFFFFFu : 0xFF000000u;
            else if (xorBit) { out.invert[i] = 0xFFFFFFFFu; out.hasInvert = true; }
        }
    }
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

const CursorTex* CursorCache::Get(Gpu& g, HCURSOR c, double scale)
{
    if (!c) return nullptr;
    const CursorTex* base = nullptr;
    for (auto& e : entries_)
        if (e.src == c && e.bucket == 0) { base = &e; break; }
    if (!base)
    {
        CursorImage img;
        if (!CursorToImage(c, img)) return nullptr;
        if (entries_.size() > 48) entries_.clear();
        CursorTex t;
        t.src = c;
        t.bucket = 0;
        t.baseW = img.w;
        t.baseH = img.h;
        if (!Upload(g, img, t)) return nullptr;
        entries_.push_back(std::move(t));
        base = &entries_.back();
    }
    int bucket = CursorBucket(base->baseW, scale);
    if (bucket == 0) return base;
    for (auto& e : entries_)
        if (e.src == c && e.bucket == bucket) return &e;

    int baseW = base->baseW, baseH = base->baseH;
    CursorTex t;
    t.src = c;
    t.bucket = bucket;
    t.baseW = baseW;
    t.baseH = baseH;
    bool ok = false;
    if (HCURSOR big = CursorAtSize(c, bucket))
    {
        CursorImage img;
        ok = CursorToImage(big, img) && img.w > baseW && Upload(g, img, t);
        DestroyCursor(big);
    }
    if (!ok)
    {
        // No larger version: remember that, so we do not retry every frame.
        for (auto& e : entries_)
            if (e.src == c && e.bucket == 0) { t = e; break; }
        t.bucket = bucket;
    }
    entries_.push_back(std::move(t));
    return &entries_.back();
}

} // namespace deskloupe
