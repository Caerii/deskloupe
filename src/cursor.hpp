// Internal: turning the current Windows cursor into GPU textures.
#pragma once

#include "gpu.hpp"

#include <deque>

namespace deskloupe {

// A cursor as two premultiplied BGRA images: `color` is alpha-blended,
// `invert` is white where the cursor inverts the screen (monochrome I-beam,
// XOR pixels).
struct CursorImage
{
    int w = 0, h = 0, hotX = 0, hotY = 0;
    std::vector<uint32_t> color, invert;
    bool hasInvert = false;
};

bool CursorToImage(HCURSOR c, CursorImage& out);
// Frame `step` of an animated cursor (step 0 of a static one).
bool CursorFrameToImage(HCURSOR c, int step, CursorImage& out);

// Animation of a cursor: frame count and per-frame durations (seconds).
struct CursorAnimation
{
    int steps = 1;
    std::vector<double> durations;
    double total = 0;
    int StepAt(double t) const;
};
CursorAnimation QueryAnimation(HCURSOR c);

// The same cursor re-extracted from its resource at size x size (crisp large
// versions of system cursors). NULL if it cannot be reloaded. Caller frees
// with DestroyCursor.
HCURSOR CursorAtSize(HCURSOR c, int size);

struct CursorTex
{
    HCURSOR src = nullptr;
    int bucket = 0, step = 0;
    int baseW = 0, baseH = 0;      // native size of the cursor on screen at 1x
    int w = 0, h = 0, hotX = 0, hotY = 0;  // this image
    ComPtr<ID3D11ShaderResourceView> color, invert;
};

class CursorCache
{
public:
    ~CursorCache() { Clear(); }
    // Texture for cursor `c` drawn at `scale`, `t` seconds after it appeared
    // (animated cursors); NULL if the cursor cannot be read.
    const CursorTex* Get(Gpu& g, HCURSOR c, double scale, double t = 0);
    const CursorAnimation* Animation(HCURSOR c);
    void Clear();

private:
    struct Source
    {
        HCURSOR src = nullptr;
        int bucket = 0;
        HCURSOR handle = nullptr;  // cursor to read frames from (src, or an owned large copy)
        bool owned = false;
        CursorAnimation anim;
        int baseW = 0, baseH = 0;
    };
    Source* GetSource(HCURSOR c, int bucket);
    std::deque<Source> sources_;    // deque: returned pointers stay valid as it grows
    std::deque<CursorTex> entries_;
};

} // namespace deskloupe
