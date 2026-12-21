"""Minimal DeskLoupe example. Run with DESKLOUPE_DLL pointing at deskloupe.dll.

This one zooms the real screen, so it asks first.
"""
import time

import deskloupe

print("DeskLoupe", deskloupe.version())

with deskloupe.Engine(max_zoom=10, zoom_response=0.2, log=print) as eng:
    input("Press Enter to zoom in 2x for three seconds...")
    eng.zoom_to(2.0)
    for _ in range(6):
        time.sleep(0.5)
        print("zoom=%.2f active=%s" % (eng.zoom, eng.active))
    eng.reset()
    time.sleep(1.0)
    print(eng.stats())
