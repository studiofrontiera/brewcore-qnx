#!/usr/bin/env python3
"""Record a demo of the BrewCore dashboard running on QNX (used for the
hackathon video). Drives the real UI with Playwright and saves a WebM plus
screenshots into the output folder.

  python3 tests/record_demo.py http://localhost:8080 build/ci/demo
"""
import json, sys, time, urllib.request, pathlib
from playwright.sync_api import sync_playwright

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://localhost:8080"
OUT = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else "build/ci/demo"); OUT.mkdir(parents=True, exist_ok=True)
marks = []          # (seconds since start, label) for the video editor
t0 = time.time()

def status():
    return json.load(urllib.request.urlopen(BASE + "/api/status", timeout=5))

def mark(label):
    marks.append((round(time.time() - t0, 2), label)); print(marks[-1], flush=True)

def wait(pred, timeout):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = status()
            if pred(s): return s
        except Exception: pass
        time.sleep(0.2)
    return None

with sync_playwright() as p:
    b = p.chromium.launch()
    ctx = b.new_context(viewport={"width": 1440, "height": 960}, device_scale_factor=1,
                        record_video_dir=str(OUT), record_video_size={"width": 1440, "height": 960})
    pg = ctx.new_page(); pg.goto(BASE); pg.wait_for_timeout(2500)
    shot = lambda n: pg.screenshot(path=str(OUT / f"{n}.png"))
    mark("dashboard"); shot("01_idle")
    pg.click("#start"); mark("start brew")
    wait(lambda s: s["state"] in ("bloom_pour", "bloom_wait"), 120); mark("bloom"); shot("02_bloom")
    wait(lambda s: s["state"] == "pour", 120); mark("pour"); pg.wait_for_timeout(3000); shot("03_pour")
    wait(lambda s: s["state"] == "pause", 60)
    pg.click("[data-f=kill]"); mark("kill controller")
    wait(lambda s: s.get("controller") and s["restarts"] >= 1, 10); pg.wait_for_timeout(2500); mark("resumed"); shot("04_after_kill")
    wait(lambda s: s["state"] == "pour", 60)
    pg.click("[data-f=hang]"); mark("hang controller")
    pg.wait_for_timeout(4000); mark("hang handled"); shot("05_after_hang")
    s = wait(lambda s: s["state"] == "done", 300); mark("cup done"); pg.wait_for_timeout(2500); shot("06_done")
    pg.click("[data-t=sour]"); pg.click("[data-s='2']"); pg.click("#send"); mark("coach"); pg.wait_for_timeout(3000); shot("07_coach")
    pg.click("[data-f=overheat]"); mark("weld heater relay")
    wait(lambda s: s["safety"]["estop"], 90); mark("e-stop"); pg.wait_for_timeout(3000); shot("08_estop")
    pg.wait_for_timeout(2000)
    ctx.close(); b.close()

vids = sorted(OUT.glob("*.webm"))
if vids: vids[-1].rename(OUT / "dashboard.webm")
(OUT / "marks.json").write_text(json.dumps(marks, indent=1))
print("demo recorded:", [x.name for x in OUT.iterdir()])
