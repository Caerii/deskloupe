// Internal: turning the current Windows cursor into GPU textures.
#pragma once

#include "gpu.hpp"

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

// The same cursor re-extracted from its resource at size x size (crisp large
// versions of system cursors). NULL if it cannot be reloaded. Caller frees
// with DestroyCursor.
HCURSOR CursorAtSize(HCURSOR c, int size);

struct CursorTex
{
    HCURSOR src = nullptr;
    int bucket = 0;
    int baseW = 0, baseH = 0;      // native size of the cursor on screen at 1x
    int w = 0, h = 0, hotX = 0, hotY = 0;  // this image
    ComPtr<ID3D11ShaderResourceView> color, invert;
};

class CursorCache
{
public:
    // Texture for cursor `c` drawn at `scale`; NULL if the cursor cannot be read.
    const CursorTex* Get(Gpu& g, HCURSOR c, double scale);
    void Clear() { entries_.clear(); }

private:
    std::vector<CursorTex> entries_;
};

} // namespace deskloupe
