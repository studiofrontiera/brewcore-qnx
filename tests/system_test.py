#!/usr/bin/env python3
"""End-to-end system test against a running BrewCore (QNX in QEMU or host sim).

  python3 tests/system_test.py http://localhost:8080 [--quick]

Brews a full cup, then injects faults and checks that the safety chain
reacts: kill -> restart + resume, hang -> outputs off + kill + restart,
welded heater -> latched e-stop, reset."""
import json, sys, time, urllib.parse, urllib.request

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://localhost:8080"
QUICK = "--quick" in sys.argv
fails = []

def get():
    return json.load(urllib.request.urlopen(BASE + "/api/status", timeout=5))

def post(path, **kw):
    data = urllib.parse.urlencode(kw).encode()
    return json.load(urllib.request.urlopen(BASE + path, data=data, timeout=5))

def check(cond, msg):
    print(("PASS " if cond else "FAIL ") + msg, flush=True)
    if not cond:
        fails.append(msg)

def wait(pred, timeout, step=0.2):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = get()
            if pred(s):
                return s
        except Exception:
            pass
        time.sleep(step)
    return None

s = wait(lambda s: s.get("controller") and s.get("safety"), 60)
check(s is not None, "controller and safety reachable")
if not s:
    sys.exit(1)
print("platform:", s["platform"])

# 1. full brew
r = post("/api/start", dose=15, ratio=16, temp=93, grind=700, bloom=2.5, bloom_s=20 if QUICK else 40,
         pours=3, flow=5, pause=6 if QUICK else 12)
check(r["ok"], "brew accepted")
s = wait(lambda s: s["state"] == "pour", 120)
check(s is not None, "reached pour phase")
max_dev = 0
s = None
end = time.time() + 400
while time.time() < end:
    s = get()
    if s["state"] in ("bloom_pour", "pour", "pause", "bloom_wait"):
        max_dev = max(max_dev, abs(s["temp"] - s["setpoint"]))
    if s["state"] == "done":
        break
    time.sleep(0.25)
check(s and s["state"] == "done", "brew finished")
if s and "result" in s:
    print("result:", s["result"])
    check(abs(s["scale"] - 240) < 3, f"poured {s['scale']:.1f} g of 240")
    check(max_dev < 1.0, f"water within 1 C of setpoint while pouring (max dev {max_dev:.2f})")
    check(17 < s["result"]["ey"] < 23, f"extraction plausible ({s['result']['ey']:.1f}%)")
# A missed deadline = timer-to-wakeup latency > 1 ms. In CI the target is a
# single-vCPU QEMU guest under nested KVM on a shared cloud runner, where the
# host can deschedule the whole VM; measured 0.01-0.15% of ticks over 1 ms.
# Allow 0.5%: a real scheduling bug in the controller shows up as far more.
ovr, ticks = s["rt"]["overruns"], s["rt"]["ticks"]
check(ovr <= max(1, ticks // 200), f"missed deadlines within budget ({ovr} of {ticks} ticks)")
print("latency avg/max us:", s["rt"]["avg_us"], s["rt"]["max_us"])

# 2. coach
a = post("/api/feedback", taste="sour", score=2)
check(a["ok"] and a["next"]["grind"] < 700, "coach: sour -> finer grind")
print("coach:", a.get("advice"))

# 3. kill controller mid-brew -> supervisor restarts it, brew resumes from checkpoint
post("/api/start", dose=15, ratio=16, temp=93, grind=700, bloom=2.5, bloom_s=10, pours=3, flow=5, pause=20)
s = wait(lambda s: s["state"] == "pause", 120)
pid0, rst0 = s["pid"], s["restarts"]
post("/api/fault", kind="kill")
s = wait(lambda s: s.get("controller") and s["pid"] != pid0, 10, 0.05)
check(s is not None, "controller restarted after SIGKILL")
check(s and s["restarts"] > rst0 and s["state"] in ("pause", "pour"), "brew resumed from checkpoint")

# 4. hang -> safety forces outputs off, kills, supervisor restarts
s = wait(lambda s: s["state"] == "pour", 60, 0.05)
pid1 = s["pid"]
post("/api/fault", kind="hang")
s = wait(lambda s: s.get("safety") and not s["safety"]["alive"], 2, 0.02)
check(s is not None, "safety detected silent controller")
s = wait(lambda s: s.get("controller") and s["pid"] != pid1, 5, 0.05)
check(s is not None, "hung controller killed and restarted")
post("/api/stop")

# 5. welded heater relay -> over-temperature e-stop
if not QUICK:
    post("/api/fault", kind="overheat")
    s = wait(lambda s: s["safety"]["estop"], 60)
    check(s is not None, "over-temperature latched e-stop")
    # the monitor latches first, then opens the contactor over devctl: allow one round trip
    s = wait(lambda s: s["safety"]["estop"] and s["heater"] == 0, 2, 0.02)
    check(s is not None, "heater power cut")
    s = wait(lambda s: s["temp"] < 97.4, 300, 1)
    r = post("/api/reset")
    check(r["ok"], "e-stop reset after cooling")

print("events:", json.dumps(get()["safety"]["events"], indent=1))
print(f"{'ALL PASSED' if not fails else str(len(fails)) + ' FAILED'}")
sys.exit(1 if fails else 0)
