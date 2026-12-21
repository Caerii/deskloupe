/*
 * DeskLoupe: smooth, per-monitor, GPU screen zoom for Windows.
 *
 * The engine owns one render thread, one click-through overlay window and
 * (optionally) one presenter window. Ask it to zoom and it captures the
 * monitor under the pointer, magnifies it on the GPU, and presents the result
 * every vsync through DirectComposition. In the default pan mode the pixel
 * under the pointer stays under the pointer, so clicks land on what you see.
 *
 * The engine does not read input. The host decides when to zoom (the bundled
 * app uses a modifier + mouse wheel) and calls dl_zoom_by / dl_zoom_to /
 * dl_reset, and may report keyboard focus with dl_set_focus_rect.
 * All functions are thread-safe and return immediately.
 *
 * The host process should be per-monitor-v2 DPI aware; the render thread sets
 * that for itself either way. All coordinates are physical screen pixels.
 *
 * ABI: dl_config and dl_stats start with their own size. Initialise them with
 * dl_config_init / by setting .size. From 0.2 on, new fields are only ever
 * appended, so a host built against an older header keeps working.
 */
#ifndef DESKLOUPE_H
#define DESKLOUPE_H

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(DESKLOUPE_SHARED)
#  if defined(DESKLOUPE_BUILDING)
#    define DL_API __declspec(dllexport)
#  else
#    define DL_API __declspec(dllimport)
#  endif
#else
#  define DL_API
#endif

#define DESKLOUPE_VERSION "0.2.0"

typedef struct dl_engine dl_engine;

typedef enum dl_pan_mode {
    /* The view follows the pointer continuously; the desktop pixel under the
       pointer is drawn under the pointer (macOS "continuously with pointer").
       The only mode that works with the real system cursor. */
    DL_PAN_PROPORTIONAL = 0,
    /* The view moves only when the pointer nears an edge. Needs magnify_cursor. */
    DL_PAN_EDGE = 1,
    /* The pointer stays near the centre of the screen. Needs magnify_cursor. */
    DL_PAN_CENTER = 2
} dl_pan_mode;

typedef enum dl_filter {
    DL_FILTER_SMOOTH = 0,   /* bicubic (Keys cubic; see sharpness) */
    DL_FILTER_PIXELS = 1    /* nearest neighbour: hard pixel edges, for inspecting pixels */
} dl_filter;

typedef enum dl_color_filter {
    DL_COLOR_NONE = 0,
    DL_COLOR_INVERT = 1,
    DL_COLOR_GRAYSCALE = 2
} dl_color_filter;

typedef enum dl_capture_backend {
    DL_CAPTURE_AUTO = 0,    /* Desktop Duplication, falling back to Windows.Graphics.Capture */
    DL_CAPTURE_DUPLICATION = 1,
    DL_CAPTURE_WGC = 2
} dl_capture_backend;

typedef void (*dl_log_fn)(void* user, const char* line);

typedef struct dl_config {
    uint32_t size;            /* sizeof(dl_config); set by dl_config_init */

    /* motion */
    double max_zoom;          /* default 20 */
    double zoom_response;     /* seconds for a zoom change to settle (spring), default 0.22; 0 = instant */
    double pan_response;      /* seconds for the view to catch up with the pointer, default 0.03;
                                 only with magnify_cursor (otherwise panning is exact) */
    double edge_margin;       /* DL_PAN_EDGE: fraction of the view kept between pointer and edge, default 0.12 */
    dl_pan_mode pan_mode;     /* default DL_PAN_PROPORTIONAL */
    int follow_pointer;       /* move the zoom to another monitor when the pointer crosses, default 1 */
    int follow_focus;         /* follow rects from dl_set_focus_rect while typing, default 1 */
    double focus_response;    /* seconds for the view to glide to the focus, default 0.15 */

    /* cursor */
    int magnify_cursor;       /* draw a magnified cursor and hide the system cursor while zoomed
                                 (Magnification API). Default 0. */
    double cursor_max_scale;  /* largest cursor magnification, default 6 */
    double cursor_predict;    /* extrapolate the drawn cursor by this many frames of pointer motion
                                 to hide latency, default 0.5; 0 = off */

    /* image */
    dl_filter filter;         /* default DL_FILTER_SMOOTH */
    double pixels_above;      /* switch to DL_FILTER_PIXELS at or above this zoom; 0 = never (default) */
    double sharpness;         /* 0 = Catmull-Rom (default) .. 1 = sharper cubic (a = -1) */
    int linear_light;         /* filter in linear light (gamma-correct), default 0 */
    dl_color_filter color;    /* default DL_COLOR_NONE */
    int allow_hdr;            /* capture and present HDR monitors in FP16 scRGB, default 1 */

    /* capture and output */
    dl_capture_backend capture; /* default DL_CAPTURE_AUTO */
    int presenter;            /* show the presenter window (see below), default 0 */

    dl_log_fn log;            /* optional diagnostics, called on the render thread */
    void* log_user;
} dl_config;

/*
 * The presenter window is an ordinary window that mirrors what DeskLoupe
 * shows (zoomed or not, with the cursor) for the monitor you are working on.
 * Screen-sharing apps cannot see the zoom overlay, which must be excluded
 * from capture so it never captures itself; share the presenter window
 * instead. Keep it on a monitor you are not presenting: while the pointer is
 * on the presenter's own monitor, it keeps showing the last other monitor.
 */

typedef struct dl_stats {
    uint32_t size;            /* set to sizeof(dl_stats) before calling dl_get_stats */
    double zoom;              /* current animated zoom */
    double target_zoom;
    int active;               /* a zoom session is on screen */
    int hdr;                  /* the session monitor is captured in HDR */
    int32_t monitor_left, monitor_top, monitor_right, monitor_bottom; /* session monitor */
    double refresh_hz;        /* session monitor refresh rate, 0 if unknown */
    double fps, frame_p50_ms, frame_p95_ms; /* over the last 240 presented frames */
    const char* backend;      /* "duplication", "wgc" or "" */
    int presenter_visible;    /* the presenter window is open (the user may close it) */
} dl_stats;

/* Fill in defaults. Always call this first, then change fields. */
DL_API void dl_config_init(dl_config* cfg);

/* Start the render thread. Returns NULL on failure. cfg may be NULL. */
DL_API dl_engine* dl_create(const dl_config* cfg);

/* Stop zooming, restore the cursor, free everything. */
DL_API void dl_destroy(dl_engine* e);

/* Multiply the target zoom by factor (e.g. pow(1.25, wheelDelta / 120.0)).
   Zooming from 1x starts a session on the monitor under the pointer. */
DL_API void dl_zoom_by(dl_engine* e, double factor);

/* Set the target zoom (1 = off). */
DL_API void dl_zoom_to(dl_engine* e, double zoom);

/* Animate back to 1x. */
DL_API void dl_reset(dl_engine* e);

/* Toggle between 1x and `zoom` (or back to 1x if zoomed). */
DL_API void dl_toggle(dl_engine* e, double zoom);

/* Report the keyboard focus or text caret (screen rect). With follow_focus,
   the view glides to keep it visible until the pointer moves again. */
DL_API void dl_set_focus_rect(dl_engine* e, int32_t left, int32_t top, int32_t right, int32_t bottom);

/* Replace the configuration (takes effect on the next frame). The log sink
   set at dl_create stays. */
DL_API void dl_configure(dl_engine* e, const dl_config* cfg);

/* Current animated zoom (1 when idle) and whether a session is running. */
DL_API double dl_current_zoom(dl_engine* e);
DL_API int dl_is_active(dl_engine* e);

/* Snapshot of engine state. stats->size must be set. Returns 0 on success. */
DL_API int dl_get_stats(dl_engine* e, dl_stats* stats);

/* Show the system cursor again. Safe to call from a crash handler. */
DL_API void dl_restore_cursor(void);

/* Offscreen self-test; draws nothing on screen (the WGC check may show the
   system capture border briefly on Windows 10). Captures the monitor that
   contains (x, y) and checks: 1x render vs a GDI capture for every rotation
   mapping, the GDI seed path, the anchor pixel at the given zoom, the
   magnified and animated cursors, the HDR (FP16) pipeline, the image
   filters, and the WGC backend. Writes BMPs into dir (pictures of your
   desktop: keep them out of version control). Returns 0 when every check
   passes. */
DL_API int dl_selftest(const wchar_t* dir, int x, int y, double zoom, dl_log_fn log, void* log_user);

DL_API const char* dl_version(void);

#ifdef __cplusplus
}
#endif

#endif /* DESKLOUPE_H */
