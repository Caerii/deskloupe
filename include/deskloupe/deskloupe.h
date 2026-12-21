/*
 * DeskLoupe: smooth, per-monitor, GPU screen zoom for Windows.
 *
 * The engine owns one render thread and one click-through overlay window.
 * Ask it to zoom and it captures the monitor under the pointer with DXGI
 * Desktop Duplication, magnifies it on the GPU with bicubic filtering, and
 * presents the result every vsync through DirectComposition. The pixel under
 * the pointer stays under the pointer, so clicks land on what you see.
 *
 * The engine does not read input. The host decides when to zoom (the bundled
 * app uses Win + mouse wheel) and calls dl_zoom_by / dl_zoom_to / dl_reset.
 * All functions are thread-safe and return immediately.
 *
 * The host process should be per-monitor-v2 DPI aware; the render thread
 * sets that for itself either way.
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

#define DESKLOUPE_VERSION "0.1.0"

typedef struct dl_engine dl_engine;

typedef enum dl_pan_mode {
    /* The view follows the pointer continuously; the desktop pixel under
       the pointer is drawn under the pointer (macOS "continuously with
       pointer"). The only mode that works with the real system cursor. */
    DL_PAN_PROPORTIONAL = 0,
    /* The view moves only when the pointer nears an edge of the view.
       Needs magnify_cursor. */
    DL_PAN_EDGE = 1,
    /* The pointer stays near the centre of the screen. Needs magnify_cursor. */
    DL_PAN_CENTER = 2
} dl_pan_mode;

typedef void (*dl_log_fn)(void* user, const char* line);

typedef struct dl_config {
    uint32_t size;          /* sizeof(dl_config); set by dl_config_init */
    double max_zoom;        /* default 20 */
    double zoom_response;   /* seconds for a zoom change to settle (spring), default 0.22; 0 = instant */
    double pan_response;    /* seconds for the view to catch up with the pointer, default 0.03;
                               only used with magnify_cursor (otherwise panning is exact) */
    double edge_margin;     /* DL_PAN_EDGE: fraction of the view kept between pointer and edge, default 0.12 */
    dl_pan_mode pan_mode;   /* default DL_PAN_PROPORTIONAL */
    int magnify_cursor;     /* draw a magnified cursor and hide the system cursor while zoomed
                               (Magnification API). Default 0. */
    double cursor_max_scale;/* largest cursor magnification, default 6 */
    dl_log_fn log;          /* optional diagnostics, called on the render thread */
    void* log_user;
} dl_config;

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

/* Replace the configuration (takes effect on the next frame). */
DL_API void dl_configure(dl_engine* e, const dl_config* cfg);

/* Current animated zoom (1 when idle) and whether a session is running. */
DL_API double dl_current_zoom(dl_engine* e);
DL_API int dl_is_active(dl_engine* e);

/* Show the system cursor again. Safe to call from a crash handler. */
DL_API void dl_restore_cursor(void);

/* Offscreen self-test; draws nothing on screen. Captures the monitor that
   contains (x, y), checks the 1x render against a GDI capture for every
   rotation mapping, checks the anchor pixel at the given zoom, renders the
   magnified cursor, and writes BMPs into dir (pictures of your desktop: keep
   them out of version control). Returns 0 when every check passes. */
DL_API int dl_selftest(const wchar_t* dir, int x, int y, double zoom, dl_log_fn log, void* log_user);

DL_API const char* dl_version(void);

#ifdef __cplusplus
}
#endif

#endif /* DESKLOUPE_H */
