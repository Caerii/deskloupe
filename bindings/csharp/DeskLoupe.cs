// DeskLoupe C# binding: P/Invoke over deskloupe.dll (C API, cdecl).
// Compiles with the .NET Framework csc as well as modern SDKs (no LibraryImport).
// Place deskloupe.dll next to your executable or on PATH.
using System;
using System.Runtime.InteropServices;

namespace DeskLoupe
{
    public enum PanMode { Proportional = 0, Edge = 1, Center = 2 }
    public enum Filter { Smooth = 0, Pixels = 1 }
    public enum ColorFilter { None = 0, Invert = 1, Grayscale = 2 }
    public enum CaptureBackend { Auto = 0, Duplication = 1, Wgc = 2 }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    public delegate void LogCallback(IntPtr user, IntPtr line);

    [StructLayout(LayoutKind.Sequential)]
    public struct DlConfig
    {
        public uint size;
        public double max_zoom;
        public double zoom_response;
        public double pan_response;
        public double edge_margin;
        public int pan_mode;
        public int follow_pointer;
        public int follow_focus;
        public double focus_response;
        public int magnify_cursor;
        public double cursor_max_scale;
        public double cursor_predict;
        public int filter;
        public double pixels_above;
        public double sharpness;
        public int linear_light;
        public int color;
        public int allow_hdr;
        public int capture;
        public int presenter;
        public IntPtr log;       // dl_log_fn
        public IntPtr log_user;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct DlStats
    {
        public uint size;
        public double zoom;
        public double target_zoom;
        public int active;
        public int hdr;
        public int monitor_left, monitor_top, monitor_right, monitor_bottom;
        public double refresh_hz;
        public double fps, frame_p50_ms, frame_p95_ms;
        public IntPtr backend;   // const char*
        public int presenter_visible;
    }

    public sealed class Stats
    {
        public double Zoom, TargetZoom, RefreshHz, Fps, FrameP50Ms, FrameP95Ms;
        public bool Active, Hdr, PresenterVisible;
        public int MonitorLeft, MonitorTop, MonitorRight, MonitorBottom;
        public string Backend;

        public override string ToString()
        {
            return string.Format("zoom={0:F3} target={1:F3} active={2} hdr={3} {4}Hz fps={5:F1} p50={6:F2}ms p95={7:F2}ms backend={8}",
                Zoom, TargetZoom, Active, Hdr, RefreshHz, Fps, FrameP50Ms, FrameP95Ms, Backend);
        }
    }

    internal static class Native
    {
        const string Dll = "deskloupe.dll";

        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_config_init(ref DlConfig cfg);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr dl_create(ref DlConfig cfg);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_destroy(IntPtr e);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_zoom_by(IntPtr e, double factor);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_zoom_to(IntPtr e, double zoom);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_reset(IntPtr e);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_toggle(IntPtr e, double zoom);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_set_focus_rect(IntPtr e, int l, int t, int r, int b);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_configure(IntPtr e, ref DlConfig cfg);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern double dl_current_zoom(IntPtr e);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern int dl_is_active(IntPtr e);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern int dl_get_stats(IntPtr e, ref DlStats s);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern void dl_restore_cursor();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr dl_version();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dl_selftest([MarshalAs(UnmanagedType.LPWStr)] string dir, int x, int y, double zoom, IntPtr log, IntPtr logUser);
    }

    /// <summary>One DeskLoupe engine (render thread plus overlay). Dispose to stop it.</summary>
    public sealed class Engine : IDisposable
    {
        IntPtr handle;
        DlConfig cfg;
        LogCallback logCb;   // kept alive: the native side calls it from the render thread

        public static string Version
        {
            get { return Marshal.PtrToStringAnsi(Native.dl_version()); }
        }

        public static void RestoreCursor() { Native.dl_restore_cursor(); }

        /// <summary>Default configuration as filled in by dl_config_init.</summary>
        public static DlConfig DefaultConfig()
        {
            DlConfig c = new DlConfig();
            c.size = (uint)Marshal.SizeOf(typeof(DlConfig));
            Native.dl_config_init(ref c);
            return c;
        }

        public Engine() : this(DefaultConfig(), null) { }

        public Engine(DlConfig config, Action<string> log)
        {
            cfg = config;
            if (log != null)
            {
                logCb = delegate(IntPtr user, IntPtr line)
                {
                    try { log(Marshal.PtrToStringAnsi(line)); } catch { }
                };
                cfg.log = Marshal.GetFunctionPointerForDelegate(logCb);
            }
            handle = Native.dl_create(ref cfg);
            if (handle == IntPtr.Zero) throw new InvalidOperationException("dl_create failed");
        }

        IntPtr H
        {
            get
            {
                if (handle == IntPtr.Zero) throw new ObjectDisposedException("Engine");
                return handle;
            }
        }

        public void ZoomBy(double factor) { Native.dl_zoom_by(H, factor); }
        public void ZoomTo(double zoom) { Native.dl_zoom_to(H, zoom); }
        public void Reset() { Native.dl_reset(H); }
        public void Toggle(double zoom) { Native.dl_toggle(H, zoom); }
        public void SetFocusRect(int left, int top, int right, int bottom) { Native.dl_set_focus_rect(H, left, top, right, bottom); }

        /// <summary>Replace the configuration (the log sink set at creation stays).</summary>
        public void Configure(DlConfig config)
        {
            config.log = cfg.log; config.log_user = cfg.log_user;
            cfg = config;
            Native.dl_configure(H, ref cfg);
        }

        public double Zoom { get { return Native.dl_current_zoom(H); } }
        public bool Active { get { return Native.dl_is_active(H) != 0; } }

        public Stats GetStats()
        {
            DlStats s = new DlStats();
            s.size = (uint)Marshal.SizeOf(typeof(DlStats));
            if (Native.dl_get_stats(H, ref s) != 0) throw new InvalidOperationException("dl_get_stats failed");
            Stats r = new Stats();
            r.Zoom = s.zoom; r.TargetZoom = s.target_zoom; r.Active = s.active != 0; r.Hdr = s.hdr != 0;
            r.MonitorLeft = s.monitor_left; r.MonitorTop = s.monitor_top;
            r.MonitorRight = s.monitor_right; r.MonitorBottom = s.monitor_bottom;
            r.RefreshHz = s.refresh_hz; r.Fps = s.fps; r.FrameP50Ms = s.frame_p50_ms; r.FrameP95Ms = s.frame_p95_ms;
            r.Backend = s.backend == IntPtr.Zero ? "" : Marshal.PtrToStringAnsi(s.backend);
            r.PresenterVisible = s.presenter_visible != 0;
            return r;
        }

        public void Dispose()
        {
            if (handle != IntPtr.Zero)
            {
                Native.dl_destroy(handle);
                handle = IntPtr.Zero;
            }
            GC.KeepAlive(logCb);
            GC.SuppressFinalize(this);
        }

        ~Engine() { if (handle != IntPtr.Zero) Native.dl_destroy(handle); }
    }
}
