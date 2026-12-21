// Pure motion and mapping maths for DeskLoupe. No Win32, no GPU: everything
// here is unit-tested (tests/motion_test.cpp) and mirrored by the shader.
// Requires C++17.
#pragma once

#include <algorithm>
#include <cmath>

namespace deskloupe {

// Critically damped spring, stepped with its exact solution, so the motion
// is identical at 60 Hz and 360 Hz and never oscillates. `response` is the
// time (seconds) to close 98% of a step; 0 snaps.
struct Spring
{
    double x = 0, v = 0;

    void Reset(double to) { x = to; v = 0; }

    static double Omega(double response) { return 5.8335 / response; } // (1+wt)e^-wt = 0.02

    void Step(double target, double dt, double response)
    {
        if (response <= 0 || dt <= 0)
        {
            if (response <= 0) { x = target; v = 0; }
            return;
        }
        double w = Omega(response);
        double y = x - target;
        double j = v + w * y;
        double e = std::exp(-w * dt);
        x = target + (y + j * dt) * e;
        v = (v - j * w * dt) * e;
    }

    bool Settled(double target, double eps) const { return std::fabs(x - target) < eps && std::fabs(v) < eps * 10; }
};

// Zoom animated in log space: equal wheel notches feel like equal steps at
// 1.5x and at 12x.
class ZoomAnimator
{
public:
    explicit ZoomAnimator(double maxZoom = 20) { SetMax(maxZoom); }

    void SetMax(double maxZoom)
    {
        maxLog_ = std::log(std::max(1.0, maxZoom));
        target_ = std::clamp(target_, 0.0, maxLog_);
    }
    void ZoomBy(double factor) { if (factor > 0) target_ = std::clamp(target_ + std::log(factor), 0.0, maxLog_); }
    void ZoomTo(double zoom) { target_ = std::clamp(std::log(std::max(1.0, zoom)), 0.0, maxLog_); }
    void Reset() { target_ = 0; }
    void Snap(double zoom) { ZoomTo(zoom); s_.Reset(target_); }

    void Step(double dt, double response)
    {
        s_.Step(target_, dt, response);
        if (s_.x < 0) { s_.x = 0; if (s_.v < 0) s_.v = 0; }
        if (s_.x > maxLog_) { s_.x = maxLog_; if (s_.v > 0) s_.v = 0; }
        if (s_.Settled(target_, 1e-5)) s_.Reset(target_);
    }

    double Zoom() const { return std::exp(s_.x); }
    double Target() const { return std::exp(target_); }
    bool Animating() const { return s_.x != target_ || s_.v != 0; }
    bool Idle() const { return target_ <= 0 && s_.x <= 0 && s_.v == 0; }

private:
    Spring s_;
    double target_ = 0, maxLog_ = 0;
};

enum class PanMode { Proportional = 0, Edge = 1, Center = 2 };

// One axis of the view. Desktop point d is drawn at screen position
// (d - origin) * z, so the view shows [origin, origin + W / z].
//   p      pointer, monitor-local, pixel-centre coords (0.5 .. W - 0.5)
//   oPrev  last origin, zPrev last zoom (Edge mode keeps the pointer's screen
//          position fixed while the zoom changes, so zooming is anchored)
inline double AxisOrigin(PanMode mode, double p, double W, double z, double oPrev, double zPrev, double margin)
{
    double span = W / z;
    double o;
    switch (mode)
    {
    case PanMode::Center:
        o = p - span * 0.5;
        break;
    case PanMode::Edge:
    {
        o = p - (p - oPrev) * zPrev / z;
        double m = std::clamp(margin, 0.0, 0.49) * span;
        if (p < o + m) o = p - m;
        else if (p > o + span - m) o = p - span + m;
        break;
    }
    default:
        o = p * (1.0 - 1.0 / z); // p maps onto itself
        break;
    }
    return std::clamp(o, 0.0, std::max(0.0, W - span));
}

inline double ToScreen(double d, double origin, double z) { return (d - origin) * z; }
inline double ToDesktop(double s, double origin, double z) { return origin + s / z; }

// Monitor-local desktop coords -> coords in the duplicated texture, which is
// in the panel's native (unrotated) orientation. W, H: desktop size of the
// monitor. rot: 0 identity, 1 ROTATE90, 2 ROTATE180, 3 ROTATE270.
// Mirrors ToTex() in the shader.
struct Vec2 { double x, y; };
inline Vec2 DesktopToTexture(Vec2 d, int rot, double W, double H)
{
    switch (rot)
    {
    case 1: return { d.y, W - d.x };
    case 2: return { W - d.x, H - d.y };
    case 3: return { H - d.y, d.x };
    default: return d;
    }
}

inline double WheelFactor(int wheelDelta, double stepPerNotch) { return std::pow(stepPerNotch, wheelDelta / 120.0); }

// Keyboard focus: keep the span [lo, hi] (a caret or focused control, monitor
// local) inside the view with a margin, moving the view as little as
// possible, so typing along a line only pans when the caret nears an edge.
inline double FocusOrigin(double lo, double hi, double W, double z, double oPrev, double margin)
{
    double span = W / z;
    double m = std::clamp(margin, 0.0, 0.45) * span;
    double o = oPrev;
    if (hi - lo > span - 2 * m) o = (lo + hi) * 0.5 - span * 0.5;
    else if (lo < o + m) o = lo - m;
    else if (hi > o + span - m) o = hi - span + m;
    return std::clamp(o, 0.0, std::max(0.0, W - span));
}

// Decides whether the view follows the pointer or the keyboard focus. Focus
// takes over when it moves; the pointer takes back over once it travels more
// than `threshold` pixels from where it was when focus took over.
struct Attention
{
    bool focus = false;
    double ax = 0, ay = 0;

    void OnFocus(double px, double py)
    {
        focus = true;
        ax = px;
        ay = py;
    }
    // Returns true on the frame the pointer takes back over.
    bool Update(double px, double py, double threshold)
    {
        if (focus && std::hypot(px - ax, py - ay) > threshold)
        {
            focus = false;
            return true;
        }
        return false;
    }
};

// Pointer velocity from per-frame samples, for drawing the magnified cursor
// slightly ahead of where it was sampled (it reaches the screen a frame or two
// after the hardware cursor would). Stops predicting as soon as motion stops.
struct PointerPredictor
{
    double x = 0, y = 0, vx = 0, vy = 0;
    double since = 0;   // seconds since the position last changed
    bool primed = false;

    void Reset(double px, double py)
    {
        x = px; y = py; vx = vy = 0; since = 0; primed = true;
    }
    // A mouse reports at its own rate (often 125-1000 Hz), so some frames see
    // no movement while the hand is still moving: velocity is measured across
    // the time since the last change, and only drops to zero after 30 ms still.
    void Update(double px, double py, double dt)
    {
        if (!primed) { Reset(px, py); return; }
        if (dt > 0) since += dt;
        if (px == x && py == y)
        {
            if (since > 0.03) vx = vy = 0;
            return;
        }
        if (since <= 0) { x = px; y = py; return; }
        double ix = (px - x) / since, iy = (py - y) / since;
        vx = 0.5 * vx + 0.5 * ix;
        vy = 0.5 * vy + 0.5 * iy;
        x = px;
        y = py;
        since = 0;
    }
    // Offset to add to the sampled position, `ahead` seconds forward, at most
    // `maxDist` pixels.
    Vec2 Offset(double ahead, double maxDist) const
    {
        double ox = vx * ahead, oy = vy * ahead;
        double d = std::hypot(ox, oy);
        if (d > maxDist && d > 0) { ox *= maxDist / d; oy *= maxDist / d; }
        return { ox, oy };
    }
};

// Keys cubic parameter for a sharpness of 0 (Catmull-Rom, a = -0.5) to 1 (a = -1).
inline double CubicA(double sharpness) { return -0.5 - 0.5 * std::clamp(sharpness, 0.0, 1.0); }

// Keys cubic kernel, the shader's filter weights.
inline double KeysCubic(double x, double a)
{
    x = std::fabs(x);
    if (x <= 1) return ((a + 2) * x - (a + 3)) * x * x + 1;
    if (x < 2) return ((a * x - 5 * a) * x + 8 * a) * x - 4 * a;
    return 0;
}

// Fit a W x H image into an outW x outH target, centred, keeping its aspect.
struct Fit { double scale, offX, offY; }; // target px = offset + image px * scale
inline Fit Letterbox(double W, double H, double outW, double outH)
{
    double s = std::min(outW / W, outH / H);
    return { s, (outW - W * s) * 0.5, (outH - H * s) * 0.5 };
}

// Cursor bitmap size to load for a cursor of native width `base` drawn at
// `scale`: the smallest common resource size covering it, or 0 for "use the
// native image".
inline int CursorBucket(int base, double scale)
{
    static const int kSizes[] = { 48, 64, 96, 128, 192, 256 };
    double need = base * scale;
    if (need <= base * 1.05) return 0;
    for (int s : kSizes)
        if (s >= need) return s > base ? s : 0;
    return 256 > base ? 256 : 0;
}

} // namespace deskloupe
