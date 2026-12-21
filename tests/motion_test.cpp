// Unit tests for the pure maths in motion.hpp. No GPU, no desktop: runs in CI.
#include "deskloupe/motion.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace deskloupe;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (cond) ++g_pass;                                                         \
        else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)
#define NEAR(a, b, eps) CHECK(std::fabs((a) - (b)) <= (eps))

static void SpringSettlesWithoutOvershoot()
{
    for (double dt : { 1 / 60.0, 1 / 144.0, 1 / 360.0 })
    {
        Spring s;
        s.Reset(0);
        double maxX = 0;
        for (double t = 0; t < 1.0; t += dt)
        {
            s.Step(1.0, dt, 0.2);
            maxX = std::max(maxX, s.x);
        }
        CHECK(maxX <= 1.0 + 1e-12);     // critically damped from rest: no overshoot
        NEAR(s.x, 1.0, 1e-6);
    }
}

static void SpringResponseMeansTwoPercent()
{
    Spring s;
    s.Reset(0);
    for (int i = 0; i < 1000; ++i) s.Step(1.0, 0.2 / 1000, 0.2);
    NEAR(s.x, 0.98, 0.002);
}

static void SpringIsFrameRateIndependent()
{
    // Same motion at 60 Hz and 360 Hz, sampled at shared instants.
    Spring a, b;
    a.Reset(1);
    b.Reset(1);
    for (int frame = 0; frame < 60; ++frame)
    {
        a.Step(5.0, 1 / 60.0, 0.25);
        for (int k = 0; k < 6; ++k) b.Step(5.0, 1 / 360.0, 0.25);
        NEAR(a.x, b.x, 1e-9);
        NEAR(a.v, b.v, 1e-7);
    }
}

static void SpringZeroResponseSnaps()
{
    Spring s;
    s.Reset(3);
    s.Step(7, 0.016, 0);
    CHECK(s.x == 7 && s.v == 0);
}

static void ZoomIsLogarithmicAndClamped()
{
    ZoomAnimator z(20);
    z.ZoomBy(2);
    z.ZoomBy(2);
    NEAR(z.Target(), 4, 1e-12);
    z.ZoomBy(1000);
    NEAR(z.Target(), 20, 1e-9);
    z.ZoomBy(1e-9);
    NEAR(z.Target(), 1, 1e-12);
    // Equal wheel notches take equal time to settle at any zoom level.
    auto settle = [](double from, double factor) {
        ZoomAnimator a(64);
        a.Snap(from);
        a.ZoomBy(factor);
        int frames = 0;
        while (a.Animating() && frames < 10000) { a.Step(1 / 360.0, 0.22); ++frames; }
        return frames;
    };
    CHECK(std::abs(settle(1.5, 1.25) - settle(12, 1.25)) <= 1);
}

static void ZoomNeverDipsBelowOne()
{
    ZoomAnimator z(20);
    z.Snap(4);
    z.Reset();
    double minZ = 4;
    for (int i = 0; i < 2000 && !z.Idle(); ++i)
    {
        z.Step(1 / 360.0, 0.22);
        minZ = std::min(minZ, z.Zoom());
    }
    CHECK(minZ >= 1.0);
    CHECK(z.Idle());
}

static void SessionStartsAtExactlyOneX()
{
    // The engine steps with dt = 0 on the frame that starts a session, so the
    // overlay first appears identical to the desktop and then eases in.
    ZoomAnimator z(20);
    z.ZoomBy(1.25);
    z.Step(0, 0.22);
    CHECK(z.Zoom() == 1.0);
    z.Step(1 / 360.0, 0.22);
    CHECK(z.Zoom() > 1.0 && z.Zoom() < 1.001); // a small first step, not a jump
}

static void ProportionalKeepsPointerPixelFixed()
{
    const double W = 2560;
    for (double z : { 1.0, 1.25, 2.0, 3.7, 20.0 })
        for (double p : { 0.5, 1.5, 700.5, 1279.5, 2559.5 })
        {
            double o = AxisOrigin(PanMode::Proportional, p, W, z, 0, 1, 0);
            NEAR(ToScreen(p, o, z), p, 1e-9);           // drawn under the pointer
            NEAR(ToDesktop(p, o, z), p, 1e-9);          // click lands on it
            CHECK(o >= 0 && o <= W - W / z + 1e-9);     // never shows off-monitor pixels
        }
}

static void ViewNeverLeavesTheMonitor()
{
    const double W = 1440;
    for (PanMode m : { PanMode::Proportional, PanMode::Edge, PanMode::Center })
        for (double z : { 1.0, 2.0, 8.0 })
            for (double p = 0.5; p < W; p += 97)
            {
                double o = AxisOrigin(m, p, W, z, 300, 2.0, 0.12);
                CHECK(o >= 0);
                CHECK(o + W / z <= W + 1e-9);
            }
}

static void EdgeModeKeepsPointerInsideMargins()
{
    const double W = 2560, z = 4, span = W / z, margin = 0.12;
    double o = 0, zPrev = z;
    // Sweep the pointer right then left; the view follows only at the edges.
    std::vector<double> path;
    for (double p = 0.5; p < W; p += 3) path.push_back(p);
    for (double p = W - 0.5; p > 0; p -= 5) path.push_back(p);
    for (double p : path)
    {
        double n = AxisOrigin(PanMode::Edge, p, W, z, o, zPrev, margin);
        double s = ToScreen(p, n, z);
        bool atMonitorEdge = n <= 0 || n >= W - span - 1e-9;
        CHECK(atMonitorEdge || (s >= margin * W - 1e-6 && s <= W - margin * W + 1e-6));
        o = n;
        zPrev = z;
    }
}

static void EdgeModeHoldsStillAwayFromEdges()
{
    double o = AxisOrigin(PanMode::Edge, 1000.5, 2560, 4, 900, 4, 0.12);
    NEAR(o, 900, 1e-9);
}

static void EdgeModeZoomIsAnchoredAtPointer()
{
    // Changing zoom with a still pointer keeps the pointer's screen position.
    const double W = 2560, p = 1000.5;
    double o = 900, z0 = 4;
    double s0 = ToScreen(p, o, z0);
    double o1 = AxisOrigin(PanMode::Edge, p, W, 5, o, z0, 0.12);
    NEAR(ToScreen(p, o1, 5), s0, 1e-9);
}

static void CenterModeCentresPointer()
{
    double o = AxisOrigin(PanMode::Center, 1280.5, 2560, 4, 0, 1, 0);
    NEAR(ToScreen(1280.5, o, 4), 1280, 1e-9);
}

static void RotationMappingIsABijectionOntoTheTexture()
{
    const double W = 1440, H = 2560;
    for (int rot = 0; rot < 4; ++rot)
    {
        double tw = (rot & 1) ? H : W, th = (rot & 1) ? W : H;
        Vec2 corners[] = { { 0, 0 }, { W, 0 }, { 0, H }, { W, H } };
        double minx = 1e9, maxx = -1e9, miny = 1e9, maxy = -1e9;
        for (Vec2 c : corners)
        {
            Vec2 t = DesktopToTexture(c, rot, W, H);
            minx = std::min(minx, t.x); maxx = std::max(maxx, t.x);
            miny = std::min(miny, t.y); maxy = std::max(maxy, t.y);
        }
        NEAR(minx, 0, 1e-9); NEAR(maxx, tw, 1e-9);
        NEAR(miny, 0, 1e-9); NEAR(maxy, th, 1e-9);
    }
    // ROTATE90 on a portrait panel: desktop top-left lands at texture (0, W).
    Vec2 t = DesktopToTexture({ 0, 0 }, 1, W, H);
    NEAR(t.x, 0, 1e-9);
    NEAR(t.y, W, 1e-9);
}

static void WheelNotchesCompose()
{
    NEAR(WheelFactor(120, 1.25) * WheelFactor(120, 1.25), WheelFactor(240, 1.25), 1e-12);
    NEAR(WheelFactor(-120, 1.25) * WheelFactor(120, 1.25), 1.0, 1e-12);
    NEAR(WheelFactor(30, 1.25), std::pow(1.25, 0.25), 1e-12); // high-resolution wheels
}

static void CursorBuckets()
{
    CHECK(CursorBucket(32, 1.0) == 0);
    CHECK(CursorBucket(32, 1.5) == 48);
    CHECK(CursorBucket(32, 4.0) == 128);
    CHECK(CursorBucket(48, 4.0) == 192);
    CHECK(CursorBucket(48, 10.0) == 256);
    CHECK(CursorBucket(256, 2.0) == 0);
}

int main()
{
    SpringSettlesWithoutOvershoot();
    SpringResponseMeansTwoPercent();
    SpringIsFrameRateIndependent();
    SpringZeroResponseSnaps();
    ZoomIsLogarithmicAndClamped();
    ZoomNeverDipsBelowOne();
    SessionStartsAtExactlyOneX();
    ProportionalKeepsPointerPixelFixed();
    ViewNeverLeavesTheMonitor();
    EdgeModeKeepsPointerInsideMargins();
    EdgeModeHoldsStillAwayFromEdges();
    EdgeModeZoomIsAnchoredAtPointer();
    CenterModeCentresPointer();
    RotationMappingIsABijectionOntoTheTexture();
    WheelNotchesCompose();
    CursorBuckets();
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
