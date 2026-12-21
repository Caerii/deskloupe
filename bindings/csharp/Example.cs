// Minimal DeskLoupe example. Zooms the real screen, so it asks first.
using System;
using System.Threading;
using DeskLoupe;

static class Example
{
    static void Main()
    {
        Console.WriteLine("DeskLoupe " + Engine.Version);
        DlConfig cfg = Engine.DefaultConfig();
        cfg.max_zoom = 10;
        cfg.zoom_response = 0.2;
        cfg.pan_mode = (int)PanMode.Proportional;

        using (Engine eng = new Engine(cfg, Console.WriteLine))
        {
            Console.WriteLine("Press Enter to zoom in 2x for three seconds...");
            Console.ReadLine();
            eng.ZoomTo(2.0);
            for (int i = 0; i < 6; i++)
            {
                Thread.Sleep(500);
                Console.WriteLine("zoom={0:F2} active={1}", eng.Zoom, eng.Active);
            }
            eng.Reset();
            Thread.Sleep(1000);
            Console.WriteLine(eng.GetStats());
        }
    }
}
