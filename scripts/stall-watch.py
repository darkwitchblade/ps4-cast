#!/usr/bin/env python3
"""Record playback freezes on the console while you watch normally.

Polls /status every 0.5s (what the phone UI does anyway). When frames stop
advancing for >= 1s during playback -- not paused, not at end-of-file, not
stopped -- it saves the status diag and the trace tail at that moment, so an
intermittent glitch can be diagnosed from what actually happened.

  scripts/stall-watch.py [minutes] [logfile]
"""
import json, re, sys, time, urllib.request, subprocess, os
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
mins = float(sys.argv[1]) if len(sys.argv) > 1 else 120
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "stalls.log")
ip = os.environ.get("PS4_IP") or subprocess.run([os.path.join(ROOT, "scripts", "find-ps4.sh")], capture_output=True, text=True).stdout.strip()
P = f"http://{ip}:8080"
def get(p):
    with urllib.request.urlopen(P + p, timeout=5) as r: return r.read().decode("utf-8", "replace")
end = time.time() + mins * 60; prev = None; frozen_since = None; n = 0
print(f"watching {ip} for {mins:.0f} min -> {out}", flush=True)
while time.time() < end:
    time.sleep(0.5)
    try: j = json.loads(get("/status"))
    except Exception: prev = None; continue
    d = j.get("diag", ""); m = re.search(r"fr=(\d+)", d)
    if not m or j.get("active") != 1 or j.get("paused") == 1: prev = None; frozen_since = None; continue
    fr = int(m.group(1)); now = time.time()
    at_end = bool(re.search(r"seg=(\d+)/\1\b", d)) and "media" in d   # VOD consumed every segment
    if prev is not None and fr == prev and not at_end:
        frozen_since = frozen_since or now
        if now - frozen_since >= 1.0 and frozen_since != -1:
            n += 1
            with open(out, "a") as f:
                f.write(f"\n==== stall #{n} {time.strftime('%H:%M:%S')} ({now - frozen_since:.1f}s so far) "
                        f"{j.get('status')} cur={j.get('cur')}/{j.get('dur')}\n")
                f.write("\n".join(x.strip() for x in d.split("|")) + "\n--- trace ---\n")
                f.write("\n".join(get("/trace").splitlines()[-40:]) + "\n")
            print(f"stall #{n} at {time.strftime('%H:%M:%S')}: {j.get('status')}", flush=True)
            frozen_since = -1          # one record per freeze
    elif fr != prev:
        frozen_since = None
    prev = fr
print(f"done: {n} stall(s) recorded", flush=True)
