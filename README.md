# DeskLoupe

Smooth, per-monitor screen zoom for Windows, in the style of the macOS
"use scroll gesture with modifier keys to zoom" setting. Hold the **Windows
key** and turn the **mouse wheel** to zoom into the monitor under the pointer.
Move the pointer to pan. Clicks and typing go straight through to what you
see.

DeskLoupe is two things:

- **`DeskLoupe.exe`**: a small notification-area app.
- **`deskloupe`**: the C library underneath it, with a C API, a static or DLL
  build and CMake packaging, so other programs (presentation tools,
  screen-recording helpers, accessibility tools) can drive the zoom themselves.

## Why another magnifier

Windows' built-in Magnifier zooms in fixed steps and cannot use a modifier key
of your choice. The public full-screen Magnification API
(`MagSetFullscreenTransform`) scales the whole virtual desktop as one surface,
so on multi-monitor setups it zooms across every display at once. The
Magnifier *control* (a window that magnifies what is beneath it) is CPU-bound:
on a 1440×2560 panel it managed about 8 fps in testing.

DeskLoupe does the work on the GPU instead:

| | |
|---|---|
| Capture | DXGI Desktop Duplication of **one** monitor, kept on the GPU (no CPU copies) |
| Scale | one full-screen pass with an exact floating-point pan/zoom transform and **Catmull-Rom (bicubic)** filtering from 9 bilinear taps; exact at 1×, crisp when magnified |
| Present | flip-model composition swapchain through DirectComposition, frame-latency waitable, max latency 1, on a topmost, click-through window that is excluded from capture (`WDA_EXCLUDEFROMCAPTURE`) so it never magnifies itself |
| Motion | zoom on a **critically damped spring in log space**, stepped with its exact solution: identical motion at 60 Hz and 360 Hz, no overshoot, and equal wheel notches feel equal at 1.5× and at 12× |
| Rotation | portrait and rotated panels handled in the shader (the duplication surface is in the panel's native orientation) |
| Idle | stops presenting when nothing changes and sleeps on the duplication until the desktop or the pointer moves |

The single-file prototype this grew out of, with the same capture, shader and
present path, measured on an RTX 3080 driving a 360 Hz panel: median frame
2.77 ms (the vsync interval), 95th percentile 3.0–3.7 ms. Run with `--log` to
measure your own setup.

## Use

Download `DeskLoupe.exe` from the releases page (or build it, below) and
run it. A loupe icon appears in the notification area.

- **Win + wheel**: zoom in or out on the monitor under the pointer
- **double-click the icon**: back to 1×
- **right-click the icon**: reset, magnified cursor, pan mode, exit

The zoom session stays on the monitor where it started, so moving the pointer
to another monitor does not jump the zoom there.

### Options

```
DeskLoupe.exe [options]
  --magnify-cursor           draw a magnified cursor and hide the system cursor while zoomed
  --pan proportional|edge|center
                             how the view follows the pointer (edge and center need --magnify-cursor)
  --step 1.25                zoom factor per wheel notch
  --max-zoom 20
  --zoom-response 0.22       seconds for a zoom change to settle (0 = instant)
  --pan-response 0.03        seconds for the view to catch up with the pointer (with --magnify-cursor)
  --log <file>               diagnostics: frame times while zoomed, slow-frame breakdowns
  --selftest <dir> [--at x,y] [--zoom z]
                             offscreen correctness check (see below)
  --demo                     zoom the pointer's monitor to 2x for 2.5 s, then exit
```

**Pan modes.** *Proportional* (the default, and the well-tested one) keeps the desktop pixel under the
pointer exactly under the pointer, which is what lets the real system cursor
stay in place and still click the right thing. *Edge* moves the view only when
the pointer nears an edge. *Center* keeps the pointer in the middle. The last
two move content away from the real cursor's position, so they need the
magnified cursor, which DeskLoupe draws where your clicks will land.

**Magnified cursor** (experimental, not yet tried on many machines) is off
by default. It hides the system cursor through the
Magnification API (`MagShowSystemCursor`) while a zoom is on screen and draws
the cursor itself, magnified. It reloads the cursor from its resource at the
size it needs (`CopyImage` with `LR_COPYFROMRESOURCE`) instead of stretching
the 32 px bitmap, so the standard arrow and I-beam stay sharp. DeskLoupe shows the system cursor again when the pointer
leaves the zoomed monitor, when the zoom ends, on exit, and from its crash
handler.

## Library

```c
#include <deskloupe/deskloupe.h>

dl_config cfg;
dl_config_init(&cfg);
cfg.zoom_response = 0.18;
dl_engine* zoom = dl_create(&cfg);

dl_zoom_by(zoom, 1.25);   /* one notch in, on the monitor under the pointer */
dl_zoom_to(zoom, 3.0);    /* animate to 3x */
dl_reset(zoom);           /* animate back to 1x */

dl_destroy(zoom);
```

The engine reads no input: the host decides when to zoom (the app uses a
`WH_MOUSE_LL` hook on its own thread for Win + wheel, plus a no-op key tap so
releasing Win does not open Start). All calls are thread-safe and return at
once; rendering happens on the engine's own thread. See
[`include/deskloupe/deskloupe.h`](include/deskloupe/deskloupe.h).

The motion and mapping maths (spring, log-space zoom, pan modes, rotation
mapping) are header-only and have no Windows dependency:
[`include/deskloupe/motion.hpp`](include/deskloupe/motion.hpp).

With CMake:

```cmake
add_subdirectory(deskloupe)            # or find_package(deskloupe) after install
target_link_libraries(your_app PRIVATE deskloupe::deskloupe)
```

`-DDESKLOUPE_SHARED=ON` builds `deskloupe.dll` instead of a static library.

## Build

Visual Studio 2022 or later with the C++ workload (CMake and Ninja come with
it):

```bat
build.cmd            :: configures, builds and runs the unit tests into build\
```

or by hand from a developer prompt:

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

## Testing

- `tests/motion_test.cpp`: unit tests for the pure maths. The spring has no
  overshoot, settles to 98% in `response` seconds, and gives the same motion
  at 60 Hz and 360 Hz. Zoom is log-scaled and clamped. The pointer pixel stays
  fixed in proportional mode at every zoom. The view never shows pixels from
  off the monitor. Edge mode keeps the pointer inside its margins and is
  anchored while zooming. The rotation mapping is a bijection onto the
  texture. CI runs these.
- `DeskLoupe.exe --selftest <dir> --at x,y --zoom 4`: an offscreen check on a
  real desktop that never draws on screen. It renders the duplicated monitor
  at 1× for each rotation mapping and compares it with a GDI capture of the
  same monitor; only the reported rotation may match. It also checks that the
  GDI fallback path is exact, that the pixel under the pointer is unchanged at
  the requested zoom, and that the magnified cursor is drawn inside its quad.
  It writes `gdi.bmp`, `zoom.bmp` and `zoom-cursor.bmp` into `<dir>`. Those are
  pictures of your desktop, so keep them out of version control. Hosted CI
  runners have no interactive desktop, so this check runs locally.

## Known limits

- **Screen sharing sees the unzoomed desktop.** The overlay is excluded from
  capture so that it never captures itself, and every app that captures the
  screen through Windows (Teams, Zoom, OBS, the Snipping Tool) sees the desktop
  without it. Presenting on a projector or a second
  screen works; sharing a screen over a call does not show the zoom yet (see
  the roadmap).
- The secure desktop (UAC prompts, the lock screen) cannot be duplicated; the
  zoom ends when one appears.
- Without `--magnify-cursor`, the cursor stays its normal size.
- Animated cursors are drawn from their first frame.
- The Start menu and some system flyouts can draw above the overlay.

## Roadmap

These are ranked by how much they would improve real use. Each item says what
it involves.

1. **Zoom visible in screen shares.** Add a "presenter output" mode that also
   renders the zoomed frame into an ordinary window, or a virtual camera, that
   call apps can share. Excluding the overlay from capture stays essential for
   the duplication itself, so the shared copy must be a separate surface.
2. **Follow the pointer across monitors.** Hand the session to the next
   monitor when the pointer crosses, keeping the zoom level. Keeping
   duplication warm on every monitor makes the switch instant; it costs one GPU
   copy per desktop update per monitor.
3. **Lower cursor latency.** The magnified cursor is sampled once per frame
   before drawing. Sampling it as late as possible (just before `Present`) or
   predicting a few milliseconds ahead from pointer velocity would bring it
   closer to the hardware cursor.
4. **HDR and wide colour.** Duplicate in `R16G16B16A16_FLOAT` on HDR displays
   and present on a scRGB swapchain, so zooming does not tone-map HDR content
   down to SDR.
5. **Follow keyboard focus and the text caret** through UI Automation, like
   macOS's "follow keyboard focus", for typing while zoomed.
6. **Configurable trigger.** Ctrl, Alt or Win plus the wheel, a hotkey to
   toggle a preset zoom, and precision-touchpad pinch where the hardware
   exposes it. Add a settings file and a start-with-Windows switch in the tray
   menu.
7. **Image options.** Gamma-correct (linear-light) filtering, an optional
   nearest-neighbour "pixel inspector" mode at high zoom, colour inversion and
   colour filters, and a sharpening pass for text.
8. **Windows.Graphics.Capture backend** as an alternative to Desktop
   Duplication, which would allow zooming a single window.
9. **Animated cursors.** Step through `GetCursorFrameInfo` frames.
10. **Packaging.** Signed release builds, a winget manifest, and bindings for
    C#, Rust and Python over the C API.

## How it was checked

On a three-monitor desktop (a 1440×2560 portrait panel physically rotated
90°, a 2560×1440 and a 2560×1600), the self-test passes on every monitor:

- **Rotation:** the 1× render matches GDI at the reported rotation, with a
  mean absolute difference of 0.000–0.003 out of 255. The wrong mappings
  differ by 18–73.
- **Anchor:** the anchor pixel is unchanged at 4×.
- **Cursor:** the cursor images load at 64 and 128 px in 1–3 ms each.

The motion maths is covered by the unit tests. The live render loop, the
magnified cursor and the edge and center pan modes still need wider use;
please report problems with a `--log` file attached.

## License

MIT. See [LICENSE](LICENSE).
