# DeskLoupe

Smooth, per-monitor screen zoom for Windows, in the style of the macOS
"use scroll gesture with modifier keys to zoom" setting. Hold the **Windows
key** and turn the **mouse wheel** to zoom into the monitor under the pointer.
Move the pointer to pan. Clicks and typing go straight through to what you
see.

DeskLoupe is two things:

- **`DeskLoupe.exe`**: a small notification-area app.
- **`deskloupe`**: the C library underneath it, with a C API, a static or DLL
  build, CMake packaging, and bindings for Python, C# and Rust, so other
  programs (presentation tools, screen-recording helpers, accessibility tools)
  can drive the zoom themselves.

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
| Capture | DXGI Desktop Duplication of **one** monitor, kept on the GPU (no CPU copies); Windows.Graphics.Capture as a fallback or by choice |
| Scale | one full-screen pass with an exact floating-point pan/zoom transform and **Keys cubic** filtering from 9 bilinear taps (Catmull-Rom by default, sharper on request); exact at 1×, crisp when magnified |
| Present | flip-model composition swapchain through DirectComposition, frame-latency waitable, max latency 1, on a topmost, click-through window that is excluded from capture (`WDA_EXCLUDEFROMCAPTURE`) so it never magnifies itself |
| Motion | zoom on a **critically damped spring in log space**, stepped with its exact solution: identical motion at 60 Hz and 360 Hz, no overshoot, and equal wheel notches feel equal at 1.5× and at 12× |
| HDR | HDR monitors are captured in FP16 and shown on an scRGB swapchain, so zooming does not flatten HDR content to SDR |
| Rotation | portrait and rotated panels handled in the shader (the duplication surface is in the panel's native orientation) |
| Idle | stops presenting when nothing changes and sleeps on the capture until the desktop or the pointer moves |

The single-file prototype this grew out of, with the same capture, shader and
present path, measured on an RTX 3080 driving a 360 Hz panel: median frame
2.77 ms (the vsync interval), 95th percentile 3.0–3.7 ms. Run with `--log` to
measure your own setup.

## Use

Download `DeskLoupe-<version>-x64.zip` from the releases page (or build it,
below), unzip it anywhere and run `DeskLoupe.exe`. A loupe icon appears in the
notification area.

- **Win + wheel**: zoom in or out on the monitor under the pointer
- **Win + Alt + Z**: toggle the zoom between 1× and 2×
- **double-click the icon**: back to 1×
- **right-click the icon**: every setting below, plus "Start with Windows"

While zoomed:

- **Moving to another monitor** moves the zoom with you, at the same zoom
  level. Every monitor on the GPU is captured while you are zoomed, so the
  switch is immediate. Turn this off with *Follow pointer across monitors*.
- **Typing** keeps the text caret in view, like macOS's "follow keyboard
  focus": the view pans only when the caret nears an edge, and moving the
  mouse gives control back to the pointer. Tabbing between small controls
  (buttons, fields) follows them too.

### Showing the zoom in a screen share

Screen sharing in Teams, Zoom, Meet or OBS sees the desktop *without* the zoom,
because the overlay has to be excluded from capture (otherwise it would
magnify itself). Turn on **Presenter window** in the tray menu: a normal
window opens on another monitor and mirrors whatever you are zooming,
including the pointer. Share that window in your call. It shows the monitor
under the pointer at 1× when you are not zoomed, and never shows the monitor
it is sitting on (that would be a hall of mirrors), so with two or more
monitors put it on one you are not presenting from.

### Settings

Settings live in `%APPDATA%\DeskLoupe\settings.ini`, written with every key
and its default on first run. The tray menu changes most of them and saves at
once; *Open settings file* opens it in Notepad for the rest (restart
DeskLoupe after editing).

| Key | Default | |
|---|---|---|
| `modifier` | `win` | `win`, `ctrl+alt`, `win+ctrl`, `win+shift`, `alt+shift` or `ctrl+shift`, held with the wheel |
| `hotkey` | `win+alt+z` | toggles the zoom; e.g. `ctrl+alt+f9`, or `none` |
| `toggle_zoom` | `2` | zoom level for the hotkey |
| `step` | `1.25` | zoom factor per wheel notch |
| `max_zoom` | `20` | |
| `zoom_response` | `0.22` | seconds for a zoom change to settle (0 = instant) |
| `follow_pointer` | `1` | move the zoom to the monitor the pointer goes to |
| `follow_focus` | `1` | keep the text caret / focused control in view while typing |
| `focus_response` | `0.15` | seconds for the view to reach the caret |
| `presenter` | `0` | open the presenter window |
| `filter` | `smooth` | `smooth`, or `pixels` (nearest neighbour, for inspecting pixels) |
| `pixels_above` | `0` | switch to `pixels` automatically from this zoom (0 = never) |
| `sharpness` | `0` | 0 (Catmull-Rom) to 1 (crisper edges, slight ringing) |
| `linear_light` | `0` | filter in linear light instead of sRGB (more accurate edges between bright and dark) |
| `color` | `none` | `none`, `invert` or `grayscale` |
| `hdr` | `1` | use FP16 / scRGB on HDR monitors |
| `capture` | `auto` | `auto` (Desktop Duplication, falling back to Windows.Graphics.Capture), `duplication` or `wgc` |
| `magnify_cursor` | `0` | draw a magnified cursor (see below) |
| `pan` | `proportional` | `proportional`, `edge` or `center`; the last two need `magnify_cursor` |
| `pan_response` | `0.03` | seconds for the view to catch up with the pointer (with `magnify_cursor`) |
| `cursor_max_scale` | `6` | the magnified cursor stops growing here |
| `cursor_predict` | `0.5` | draw the magnified cursor this many frames ahead of its last sample |

**Pan modes.** *Proportional* (the default, and the well-tested one) keeps the
desktop pixel under the pointer exactly under the pointer, which is what lets
the real system cursor stay in place and still click the right thing. *Edge*
moves the view only when the pointer nears an edge. *Center* keeps the pointer
in the middle. The last two move content away from the real cursor's position,
so they need the magnified cursor, which DeskLoupe draws where your clicks will
land.

**Magnified cursor** (experimental) is off by default. It hides the system
cursor through the Magnification API (`MagShowSystemCursor`) while a zoom is
on screen and draws the cursor itself, magnified. It reloads the cursor from
its resource at the size it needs (`CopyImage` with `LR_COPYFROMRESOURCE`)
instead of stretching the 32 px bitmap, so the standard arrow and I-beam stay
sharp, and it plays animated cursors (the busy spinner) frame by frame. The
pointer is sampled as late as possible before drawing and drawn slightly
ahead along its velocity, which hides most of the frame of lag a software
cursor has; prediction stops the moment the mouse stops. DeskLoupe shows the
system cursor again when the pointer leaves the zoomed monitor, when the zoom
ends, on exit, and from its crash handler.

**Keyboard focus and privacy.** To know when to look for the caret, DeskLoupe
installs a low-level keyboard hook that notes *that* a typing key went down.
It never records which key, and it ignores modifier keys and shortcuts. It
asks UI Automation (then the Win32 caret) where the caret is only while you
are zoomed. With `follow_focus=0` the keyboard hook is not installed at all.

### Command line

Options override the settings file for one run:

```
DeskLoupe.exe [options]
  --settings <file>          use another settings file
  --modifier <m>  --hotkey <combo>|none  --step <f>  --max-zoom <z>
  --zoom-response <s>  --pan-response <s>  --pan proportional|edge|center
  --magnify-cursor  --presenter  --pixels | --smooth  --sharpness <0..1>
  --linear  --invert  --grayscale  --no-hdr  --capture auto|duplication|wgc
  --no-follow-focus  --no-follow-pointer
  --log <file>               diagnostics: capture setup, frame times while zoomed, slow-frame breakdowns
  --selftest <dir> [--at x,y] [--zoom z]
                             offscreen correctness check (see Testing)
  --probe-focus <seconds>    log where the keyboard focus and caret are, twice a second (needs --log)
  --demo                     zoom the pointer's monitor to 2x for 2.5 s, then exit
```

**Touchpads.** Precision touchpads send two-finger scrolling as wheel input,
so the modifier plus a two-finger scroll zooms smoothly. Windows offers no
system-wide pinch gesture for a background app to receive, so a pinch
gesture is not used.

## Library

```c
#include <deskloupe/deskloupe.h>

dl_config cfg;
dl_config_init(&cfg);
cfg.zoom_response = 0.18;
cfg.presenter = 1;          /* also mirror the zoom into a shareable window */
dl_engine* zoom = dl_create(&cfg);

dl_zoom_by(zoom, 1.25);     /* one notch in, on the monitor under the pointer */
dl_zoom_to(zoom, 3.0);      /* animate to 3x */
dl_set_focus_rect(zoom, x0, y0, x1, y1);   /* keep a caret or control in view */
dl_reset(zoom);             /* animate back to 1x */

dl_stats st = { sizeof st };
dl_get_stats(zoom, &st);    /* zoom, monitor, refresh rate, fps, HDR, backend */

dl_destroy(zoom);
```

The engine reads no input: the host decides when to zoom (the app uses a
`WH_MOUSE_LL` hook on its own thread for the modifier + wheel, plus a no-op key
tap so releasing Win does not open Start) and where the focus is (the app's UI
Automation probe in [`app/focus.cpp`](app/focus.cpp)). All calls are
thread-safe and return at once; rendering happens on the engine's own thread.
`dl_config` and `dl_stats` carry their own size, and new fields are only
appended, so hosts built against an older header keep working. See
[`include/deskloupe/deskloupe.h`](include/deskloupe/deskloupe.h).

The motion and mapping maths (spring, log-space zoom, pan modes, focus
following, pointer prediction, the cubic kernel, rotation mapping,
letterboxing) are header-only and have no Windows dependency:
[`include/deskloupe/motion.hpp`](include/deskloupe/motion.hpp).

With CMake:

```cmake
add_subdirectory(deskloupe)            # or find_package(deskloupe) after install
target_link_libraries(your_app PRIVATE deskloupe::deskloupe)
```

`-DDESKLOUPE_SHARED=ON` builds `deskloupe.dll` instead of a static library.
The release SDK zip has headers, both libraries, the DLL and the bindings.

**Bindings** for Python (ctypes), C# (P/Invoke) and Rust (FFI crate) over the
DLL are in [`bindings/`](bindings/README.md), with examples, and
`bindings/test-bindings.ps1` smoke-tests all three against a fresh build.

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
  at 60 Hz and 360 Hz. Zoom is log-scaled and clamped, and a session starts at
  exactly 1×. The pointer pixel stays fixed in proportional mode at every
  zoom, and the view never shows pixels from off the monitor. Edge mode keeps
  the pointer inside its margins. The rotation mapping is a bijection onto the
  texture. Focus following keeps the caret inside its margins and moves the
  view rarely while typing along a line. The pointer predictor tracks a 125 Hz
  mouse on a 165 Hz display without collapsing between samples, and stops when
  the mouse stops. The cubic kernel is Catmull-Rom at sharpness 0 and its
  weights sum to 1. CI runs these.
- `DeskLoupe.exe --selftest <dir> --at x,y --zoom 4`: an offscreen check on a
  real desktop. It never draws on screen and never moves the pointer. It
  renders the captured monitor and compares the result with a GDI capture of
  the same monitor:
  - at 1× for each rotation mapping (only the reported one may match);
  - through the GDI fallback path;
  - through the FP16 scRGB output path at an SDR white of 200 nits;
  - with an FP16 capture where duplication provides one;
  - through Windows.Graphics.Capture.

  It also checks:
  - the pixel under the pointer is unchanged at the requested zoom;
  - pixel mode shows exact source pixels;
  - sharpening changes edges only;
  - linear-light filtering round-trips;
  - invert and grayscale are exact;
  - the presenter letterbox is centred with black bars;
  - animated cursor frames are distinct and the cursor cache steps through them;
  - the magnified cursor is drawn inside its quad.

  It writes `.bmp` files into `<dir>`. Those are pictures of your desktop, so
  keep them out of version control. Hosted CI runners have no interactive
  desktop, so this check runs locally.

## Known limits

- **HDR is untested on real HDR hardware.** The FP16 capture and scRGB output
  paths pass the self-test on SDR monitors; the HDR monitor path (PQ desktop,
  SDR white level from the display configuration) has not been seen on an
  HDR panel yet. Turn off *HDR on HDR monitors* if colours look wrong.
- **Releases are unsigned** for now, so SmartScreen may warn on first run.
  The release workflow signs when a code-signing certificate is configured.
- The secure desktop (UAC prompts, the lock screen) cannot be captured; the
  zoom freezes while one is up, picks up again when it closes, and ends if
  the capture does not come back within 5 seconds.
- Without the magnified cursor, the cursor stays its normal size.
- The Start menu and some system flyouts can draw above the overlay.
- With `capture=wgc` on Windows 10, Windows draws a yellow border around the
  captured monitor (Windows 11 lets DeskLoupe turn it off).
- Zooming follows the pointer only between monitors on the same GPU.

## Roadmap

Done in 0.2: presenter window, follow pointer across monitors, late cursor
sampling with prediction, HDR, keyboard-focus and caret following,
configurable modifier, toggle hotkey, settings file and start-with-Windows,
image options (sharpness, linear light, pixel mode, invert, grayscale),
Windows.Graphics.Capture, animated cursors, and C#, Rust and Python bindings
with a release workflow and a winget manifest.

Next, ranked by how much they would improve real use:

1. **Magnifying a single window** (Windows.Graphics.Capture can capture one
   window) and a **lens mode**: a magnified rectangle that follows the pointer
   instead of the whole monitor.
2. **A virtual camera** carrying the presenter output, for call apps that
   share a camera more easily than a window.
3. **Hardware cursor plane.** Draw the magnified cursor through a hardware
   cursor (set a large system cursor while zoomed) instead of a software
   quad, removing the last frame of cursor lag.
4. **Code signing** and a submitted winget package.
5. **Zoom across GPUs**, for laptops whose monitors hang off different
   adapters.

## How it was checked

On a three-monitor desktop (a 1440×2560 portrait panel physically rotated
90° at 144 Hz, a 2560×1440 at 360 Hz and a 2560×1600 at 59 Hz, one RTX 3080),
the self-test passes on every monitor:

- **Rotation:** the 1× render matches GDI at the reported rotation, with a
  mean absolute difference of 0.000–0.002 out of 255. The wrong mappings
  differ by 20–43.
- **Pixel mode:** none of about 80,000 sampled pixels differ from their
  source pixel at 4×.
- **HDR output path:** the scRGB render differs from GDI by 0.000–0.003.
- **FP16 capture:** on the monitor where duplication delivered FP16 images,
  the difference was 0.000.
- **WGC:** Windows.Graphics.Capture matches GDI to within 0.010.
- **Animated cursor:** the busy cursor's 18 frames load and differ.

The unit tests (2,521 checks) pass, and the Python, C# and Rust bindings
smoke-test against the DLL. The live render loop, focus following, the
presenter window and the magnified cursor need wider use; please report
problems with a `--log` file attached.

## License

MIT. See [LICENSE](LICENSE).
