//! Rust bindings for DeskLoupe: raw `extern "C"` FFI in [`ffi`] and a safe
//! [`Engine`] wrapper. Link against `deskloupe.lib` (set `DESKLOUPE_LIB_DIR`)
//! and ship `deskloupe.dll` next to your executable.

#![allow(non_camel_case_types)]

use std::ffi::{c_char, c_int, c_void, CStr};
use std::fmt;

pub mod ffi {
    use super::*;

    #[repr(C)]
    pub struct dl_engine {
        _private: [u8; 0],
    }

    pub type dl_log_fn = Option<unsafe extern "C" fn(user: *mut c_void, line: *const c_char)>;

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct dl_config {
        pub size: u32,
        pub max_zoom: f64,
        pub zoom_response: f64,
        pub pan_response: f64,
        pub edge_margin: f64,
        pub pan_mode: i32,
        pub follow_pointer: c_int,
        pub follow_focus: c_int,
        pub focus_response: f64,
        pub magnify_cursor: c_int,
        pub cursor_max_scale: f64,
        pub cursor_predict: f64,
        pub filter: i32,
        pub pixels_above: f64,
        pub sharpness: f64,
        pub linear_light: c_int,
        pub color: i32,
        pub allow_hdr: c_int,
        pub capture: i32,
        pub presenter: c_int,
        pub log: dl_log_fn,
        pub log_user: *mut c_void,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct dl_stats {
        pub size: u32,
        pub zoom: f64,
        pub target_zoom: f64,
        pub active: c_int,
        pub hdr: c_int,
        pub monitor_left: i32,
        pub monitor_top: i32,
        pub monitor_right: i32,
        pub monitor_bottom: i32,
        pub refresh_hz: f64,
        pub fps: f64,
        pub frame_p50_ms: f64,
        pub frame_p95_ms: f64,
        pub backend: *const c_char,
        pub presenter_visible: c_int,
    }

    pub const DL_PAN_PROPORTIONAL: i32 = 0;
    pub const DL_PAN_EDGE: i32 = 1;
    pub const DL_PAN_CENTER: i32 = 2;
    pub const DL_FILTER_SMOOTH: i32 = 0;
    pub const DL_FILTER_PIXELS: i32 = 1;
    pub const DL_COLOR_NONE: i32 = 0;
    pub const DL_COLOR_INVERT: i32 = 1;
    pub const DL_COLOR_GRAYSCALE: i32 = 2;
    pub const DL_CAPTURE_AUTO: i32 = 0;
    pub const DL_CAPTURE_DUPLICATION: i32 = 1;
    pub const DL_CAPTURE_WGC: i32 = 2;

    #[link(name = "deskloupe")]
    extern "C" {
        pub fn dl_config_init(cfg: *mut dl_config);
        pub fn dl_create(cfg: *const dl_config) -> *mut dl_engine;
        pub fn dl_destroy(e: *mut dl_engine);
        pub fn dl_zoom_by(e: *mut dl_engine, factor: f64);
        pub fn dl_zoom_to(e: *mut dl_engine, zoom: f64);
        pub fn dl_reset(e: *mut dl_engine);
        pub fn dl_toggle(e: *mut dl_engine, zoom: f64);
        pub fn dl_set_focus_rect(e: *mut dl_engine, left: i32, top: i32, right: i32, bottom: i32);
        pub fn dl_configure(e: *mut dl_engine, cfg: *const dl_config);
        pub fn dl_current_zoom(e: *mut dl_engine) -> f64;
        pub fn dl_is_active(e: *mut dl_engine) -> c_int;
        pub fn dl_get_stats(e: *mut dl_engine, stats: *mut dl_stats) -> c_int;
        pub fn dl_restore_cursor();
        pub fn dl_selftest(
            dir: *const u16,
            x: c_int,
            y: c_int,
            zoom: f64,
            log: dl_log_fn,
            log_user: *mut c_void,
        ) -> c_int;
        pub fn dl_version() -> *const c_char;
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PanMode {
    Proportional = 0,
    Edge = 1,
    Center = 2,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Filter {
    Smooth = 0,
    Pixels = 1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ColorFilter {
    None = 0,
    Invert = 1,
    Grayscale = 2,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CaptureBackend {
    Auto = 0,
    Duplication = 1,
    Wgc = 2,
}

#[derive(Debug)]
pub enum Error {
    CreateFailed,
    StatsFailed,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::CreateFailed => f.write_str("dl_create failed"),
            Error::StatsFailed => f.write_str("dl_get_stats failed"),
        }
    }
}

impl std::error::Error for Error {}

/// Engine configuration. Starts from the engine's own defaults.
#[derive(Clone, Copy)]
pub struct Config(ffi::dl_config);

impl Default for Config {
    fn default() -> Self {
        // SAFETY: dl_config_init fully initialises the struct; zeroed is a valid starting
        // point (null/None pointers, zero numbers).
        unsafe {
            let mut c: ffi::dl_config = std::mem::zeroed();
            c.size = std::mem::size_of::<ffi::dl_config>() as u32;
            ffi::dl_config_init(&mut c);
            Config(c)
        }
    }
}

impl Config {
    pub fn max_zoom(mut self, v: f64) -> Self { self.0.max_zoom = v; self }
    pub fn zoom_response(mut self, v: f64) -> Self { self.0.zoom_response = v; self }
    pub fn pan_response(mut self, v: f64) -> Self { self.0.pan_response = v; self }
    pub fn edge_margin(mut self, v: f64) -> Self { self.0.edge_margin = v; self }
    pub fn pan_mode(mut self, v: PanMode) -> Self { self.0.pan_mode = v as i32; self }
    pub fn follow_pointer(mut self, v: bool) -> Self { self.0.follow_pointer = v as c_int; self }
    pub fn follow_focus(mut self, v: bool) -> Self { self.0.follow_focus = v as c_int; self }
    pub fn focus_response(mut self, v: f64) -> Self { self.0.focus_response = v; self }
    pub fn magnify_cursor(mut self, v: bool) -> Self { self.0.magnify_cursor = v as c_int; self }
    pub fn cursor_max_scale(mut self, v: f64) -> Self { self.0.cursor_max_scale = v; self }
    pub fn cursor_predict(mut self, v: f64) -> Self { self.0.cursor_predict = v; self }
    pub fn filter(mut self, v: Filter) -> Self { self.0.filter = v as i32; self }
    pub fn pixels_above(mut self, v: f64) -> Self { self.0.pixels_above = v; self }
    pub fn sharpness(mut self, v: f64) -> Self { self.0.sharpness = v; self }
    pub fn linear_light(mut self, v: bool) -> Self { self.0.linear_light = v as c_int; self }
    pub fn color(mut self, v: ColorFilter) -> Self { self.0.color = v as i32; self }
    pub fn allow_hdr(mut self, v: bool) -> Self { self.0.allow_hdr = v as c_int; self }
    pub fn capture(mut self, v: CaptureBackend) -> Self { self.0.capture = v as i32; self }
    pub fn presenter(mut self, v: bool) -> Self { self.0.presenter = v as c_int; self }
}

/// Snapshot of engine state.
#[derive(Debug, Clone)]
pub struct Stats {
    pub zoom: f64,
    pub target_zoom: f64,
    pub active: bool,
    pub hdr: bool,
    pub monitor: (i32, i32, i32, i32),
    pub refresh_hz: f64,
    pub fps: f64,
    pub frame_p50_ms: f64,
    pub frame_p95_ms: f64,
    pub backend: String,
    pub presenter_visible: bool,
}

type LogBox = Box<Box<dyn Fn(&str) + Send>>;

unsafe extern "C" fn log_trampoline(user: *mut c_void, line: *const c_char) {
    if user.is_null() || line.is_null() {
        return;
    }
    let f = &*(user as *const Box<dyn Fn(&str) + Send>);
    let s = CStr::from_ptr(line).to_string_lossy();
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&s)));
}

/// The version string of the loaded DLL.
pub fn version() -> String {
    unsafe { CStr::from_ptr(ffi::dl_version()).to_string_lossy().into_owned() }
}

/// Show the system cursor again.
pub fn restore_cursor() {
    unsafe { ffi::dl_restore_cursor() }
}

/// One engine: a render thread plus overlay. Dropping it calls `dl_destroy`.
pub struct Engine {
    handle: *mut ffi::dl_engine,
    _log: Option<LogBox>, // owned so the pointer handed to the DLL stays valid
}

// The C API is documented thread-safe.
unsafe impl Send for Engine {}
unsafe impl Sync for Engine {}

impl Engine {
    pub fn new(config: Config) -> Result<Engine, Error> {
        Self::with_log(config, None::<fn(&str)>)
    }

    pub fn with_log<F>(config: Config, log: Option<F>) -> Result<Engine, Error>
    where
        F: Fn(&str) + Send + 'static,
    {
        let mut cfg = config.0;
        let boxed: Option<LogBox> = log.map(|f| Box::new(Box::new(f) as Box<dyn Fn(&str) + Send>));
        if let Some(b) = &boxed {
            cfg.log = Some(log_trampoline);
            cfg.log_user = &**b as *const Box<dyn Fn(&str) + Send> as *mut c_void;
        }
        let handle = unsafe { ffi::dl_create(&cfg) };
        if handle.is_null() {
            return Err(Error::CreateFailed);
        }
        Ok(Engine { handle, _log: boxed })
    }

    pub fn zoom_by(&self, factor: f64) { unsafe { ffi::dl_zoom_by(self.handle, factor) } }
    pub fn zoom_to(&self, zoom: f64) { unsafe { ffi::dl_zoom_to(self.handle, zoom) } }
    pub fn reset(&self) { unsafe { ffi::dl_reset(self.handle) } }
    pub fn toggle(&self, zoom: f64) { unsafe { ffi::dl_toggle(self.handle, zoom) } }
    pub fn set_focus_rect(&self, left: i32, top: i32, right: i32, bottom: i32) {
        unsafe { ffi::dl_set_focus_rect(self.handle, left, top, right, bottom) }
    }
    /// Replace the configuration. The log sink set at creation stays.
    pub fn configure(&self, config: Config) {
        unsafe { ffi::dl_configure(self.handle, &config.0) }
    }
    pub fn zoom(&self) -> f64 { unsafe { ffi::dl_current_zoom(self.handle) } }
    pub fn is_active(&self) -> bool { unsafe { ffi::dl_is_active(self.handle) != 0 } }

    pub fn stats(&self) -> Result<Stats, Error> {
        unsafe {
            let mut s: ffi::dl_stats = std::mem::zeroed();
            s.size = std::mem::size_of::<ffi::dl_stats>() as u32;
            if ffi::dl_get_stats(self.handle, &mut s) != 0 {
                return Err(Error::StatsFailed);
            }
            Ok(Stats {
                zoom: s.zoom,
                target_zoom: s.target_zoom,
                active: s.active != 0,
                hdr: s.hdr != 0,
                monitor: (s.monitor_left, s.monitor_top, s.monitor_right, s.monitor_bottom),
                refresh_hz: s.refresh_hz,
                fps: s.fps,
                frame_p50_ms: s.frame_p50_ms,
                frame_p95_ms: s.frame_p95_ms,
                backend: if s.backend.is_null() {
                    String::new()
                } else {
                    CStr::from_ptr(s.backend).to_string_lossy().into_owned()
                },
                presenter_visible: s.presenter_visible != 0,
            })
        }
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        unsafe { ffi::dl_destroy(self.handle) }
    }
}
