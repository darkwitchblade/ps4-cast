#!/usr/bin/env python3
"""Device robustness suite for PS4 Cast.

Serves the local fixtures (make_fixtures.sh) from this Mac and drives the console
through the failure modes that actually bit this project: dead channels freezing
tuning, rapid switching, seek accuracy (TS / fMP4 / separate audio), quality
selection, smoothness, pairing, and new crash-log entries.

  tests/device/robustness.py                # full suite
  tests/device/robustness.py seek_ts dead   # only these tests
  tests/device/robustness.py --soak 30      # + 30 minutes of switching/playback
Exit status is the number of failed tests.
"""
import functools, http.server, json, os, re, socket, socketserver, subprocess, sys, threading, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIX = os.path.join(ROOT, "tests", "device", "fixtures")
PORT = 8765

def lan_ip():
    for i in ("en0", "en1"):
        ip = subprocess.run(["ipconfig", "getifaddr", i], capture_output=True, text=True).stdout.strip()
        if ip: return ip
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.connect(("192.168.1.1", 9)); return s.getsockname()[0]

def find_ps4():
    ip = os.environ.get("PS4_IP") or subprocess.run([os.path.join(ROOT, "scripts", "find-ps4.sh")],
                                                    capture_output=True, text=True).stdout.strip()
    if not ip: sys.exit("PS4 Cast not found on the LAN (is the app open?)")
    return ip

class Console:
    def __init__(self, ip):
        self.base = f"http://{ip}:8080"; self.token = ""
    def get(self, p, t=8):
        try:
            with urllib.request.urlopen(self.base + p, timeout=t) as r: return r.read().decode("utf-8", "replace")
        except Exception: return None
    def status(self):
        b = self.get("/status")
        try: return json.loads(b) if b else None
        except ValueError: return None
    def post(self, p, body="", tok=True, t=12):
        h = {"Content-Type": "text/plain"}
        if tok and self.token: h["X-PS4Cast-Token"] = self.token
        try:
            with urllib.request.urlopen(urllib.request.Request(self.base + p, data=body.encode(), method="POST", headers=h), timeout=t) as r:
                return r.status
        except urllib.error.HTTPError as e: return e.code
        except Exception: return None
    def load_token(self):
        t = os.environ.get("PS4CAST_TOKEN", "")
        f = os.path.join(ROOT, ".ps4cast-token")
        if not t and os.path.exists(f): t = open(f).read().strip()
        if not t:
            b = self.get("/token") or ""
            if re.fullmatch(r"[A-Z2-9]{8}", b.strip()): t = b.strip()
        self.token = t
    def frames(self):
        s = self.status(); m = re.search(r"fr=(\d+)", (s or {}).get("diag", ""))
        return int(m.group(1)) if m else -1
    def crashlog_lines(self):
        return [l for l in (self.get("/crashlog") or "").splitlines() if l.strip()]

def serve():
    class H(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a): pass                # quiet: results only
    h = functools.partial(H, directory=FIX)
    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True; allow_reuse_address = True
        def handle_error(self, request, addr):
            # The console hangs up mid-segment on every stop/seek; that is normal.
            if not isinstance(sys.exc_info()[1], (BrokenPipeError, ConnectionResetError)):
                super().handle_error(request, addr)
    srv = S(("0.0.0.0", PORT), h)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv

# ---- helpers ---------------------------------------------------------------
def play(c, url, wait=25):
    """Start url; return (ok, seconds, why). ok = frames advanced 20+ from a baseline."""
    c.post("/stop"); time.sleep(1.5)
    base = c.frames(); t0 = time.time(); st = c.post("/play", url)
    if st != 200: return False, 0.0, f"/play -> HTTP {st}"
    while time.time() - t0 < wait:
        s = c.status()
        if s is None: return False, time.time() - t0, "app unreachable"
        f = c.frames()
        if f > max(base, 0) + 20: return True, time.time() - t0, s.get("status", "")
        if s.get("error_code"): return False, time.time() - t0, f"error: {s.get('error_message')}"
        time.sleep(0.3)
    return False, wait, "no frames"

def seek_check(c, targets, tol):
    out = []
    for tgt in targets:
        f0 = c.frames(); c.post("/seek", str(tgt)); t0 = time.time(); landed = None
        while time.time() - t0 < 20:
            s = c.status() or {}; f = c.frames()
            if f < f0: f0 = f                       # counter reset by a reopen
            if f > f0 + 15 and abs(float(s.get("cur") or 0) - tgt) <= tol:
                landed = (time.time() - t0, float(s.get("cur") or 0)); break
            time.sleep(0.25)
        out.append((tgt, landed))
    bad = [t for t, l in out if l is None]
    det = ", ".join(f"{t}s->{'MISS' if l is None else f'{l[1]:.0f}s in {l[0]:.1f}s'}" for t, l in out)
    return not bad, det

# ---- tests -----------------------------------------------------------------
def t_sanity(c, U):
    ok, s, why = play(c, U("ts/index.m3u8")); return ok, f"TS VOD opened in {s:.1f}s ({why})"

def t_seek_ts(c, U):
    ok, _, why = play(c, U("ts/index.m3u8"))
    return seek_check(c, (60, 100, 15), 7) if ok else (False, why)

def t_seek_fmp4(c, U):
    ok, _, why = play(c, U("fmp4/master.m3u8"))
    return seek_check(c, (60, 100, 15), 7) if ok else (False, why)

def t_quality_fmp4(c, U):
    ok, _, why = play(c, U("fmp4/master.m3u8"))
    if not ok: return False, why
    time.sleep(8); s = c.status() or {}
    m = re.search(r"(\d+)x(\d+)", s.get("status", ""))
    h = int(m.group(2)) if m else 0
    return h >= 1000, f"playing at height {h} (want the 1080p variant)"

def t_seek_sepaudio(c, U):
    ok, _, why = play(c, U("sep/master.m3u8"))
    if not ok: return False, why
    ok2, det = seek_check(c, (60, 20), 7)
    time.sleep(3); s = c.status() or {}
    fill = re.search(r"fill=(\d+)ms", s.get("diag", "")); fill = int(fill.group(1)) if fill else 0
    return ok2 and fill > 0, f"{det}; audio fill {fill}ms after seek"

def t_dead(c, U):
    t0 = time.time(); ok, s, why = play(c, U("dead/index.m3u8"), wait=45)
    gave_up = time.time() - t0
    ok2, s2, why2 = play(c, U("ts/index.m3u8"))
    honest = "not found" in why or "404" in why
    return (not ok) and gave_up < 40 and ok2 and honest, \
        f"dead channel gave up after {gave_up:.0f}s ({why}); next tune {'OK' if ok2 else 'FAILED'} in {s2:.1f}s"

def t_burst(c, U):
    urls = [U("ts/index.m3u8"), U("fmp4/master.m3u8"), U("dead/index.m3u8"), U("sep/master.m3u8")]
    for i in range(24): c.post("/play", urls[i % 4]); time.sleep(1.2)
    alive = c.status() is not None
    res = [play(c, u)[0] for u in (urls[0], urls[1], urls[3])]
    return alive and all(res), f"after 24 zaps: alive={alive}, recovery {sum(res)}/3"

def t_smooth(c, U):
    ok, _, why = play(c, U("ts/index.m3u8"))
    if not ok: return False, why
    time.sleep(3); w = []; prev = None
    for _ in range(40):
        f = c.frames(); t = time.time()
        if prev and t > prev[1]: w.append((f - prev[0]) / (t - prev[1]))
        prev = (f, t); time.sleep(0.5)
    w = w[1:]; mean = sum(w) / len(w); low = [x for x in w if x < 15]
    return mean > 22 and not low, f"mean {mean:.1f} fps (source 25), windows <15fps: {len(low)}"

def t_pairing(c, U):
    if c.post("/pairing", "1") != 200: return False, "could not enable pairing (have a token?)"
    no = c.post("/play", U("ts/index.m3u8"), tok=False); yes = c.post("/play", U("ts/index.m3u8"))
    back = c.post("/pairing", "0")
    return no == 401 and yes == 200 and back == 200, f"pairing on: no-token {no}, token {yes}; restored off: {back}"

# ---- via the Mac page resolver (started by main) ------------------------------
COMP = {"url": ""}
def comp_cast(url):
    req = urllib.request.Request(COMP["url"] + "/cast", data=json.dumps({"url": url}).encode(),
                                 method="POST", headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=60) as r: return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e: return e.code, json.loads(e.read() or b"{}")
    except Exception as e: return None, {"error": str(e)}

def via_companion(c, page_url, wait=45):
    if not COMP["url"]: return False, 0.0, "page resolver not running (node missing?)"
    c.post("/stop"); time.sleep(1.5); base = c.frames(); t0 = time.time()
    st, j = comp_cast(page_url)
    if st != 200: return False, time.time() - t0, f"resolver -> {st} {j.get('error', '')}"
    while time.time() - t0 < wait:
        if c.frames() > max(base, 0) + 20: return True, time.time() - t0, f"{j.get('kind')} found in {j.get('took', 0):.0f}s"
        s = c.status() or {}
        if s.get("error_code"): return False, time.time() - t0, f"console: {s.get('error_message')}"
        time.sleep(0.4)
    return False, wait, "resolver cast, but no frames on the TV"

def t_dash_num(c, U):
    ok, s, why = via_companion(c, U("dash/num/manifest.mpd"))
    if not ok: return False, why
    ok2, det = seek_check(c, (40, 10), 5)
    return ok2, f"DASH $Number$ playing in {s:.1f}s ({why}); {det}"

def t_dash_timeline(c, U):
    ok, s, why = via_companion(c, U("dash/tl/manifest.mpd"))
    return ok, f"DASH SegmentTimeline playing in {s:.1f}s ({why})"

def t_page_blob(c, U):
    ok, s, why = via_companion(c, U("blob-page.html"))
    return ok, f"blob: player page -> TV in {s:.1f}s ({why})"

TESTS = [("sanity", t_sanity), ("seek_ts", t_seek_ts), ("seek_fmp4", t_seek_fmp4),
         ("quality_fmp4", t_quality_fmp4), ("seek_sepaudio", t_seek_sepaudio), ("dead", t_dead),
         ("burst", t_burst), ("smooth", t_smooth), ("pairing", t_pairing),
         ("dash_num", t_dash_num), ("dash_timeline", t_dash_timeline), ("page_blob", t_page_blob)]

def main():
    args = sys.argv[1:]; soak = 0
    if "--soak" in args: i = args.index("--soak"); soak = int(args[i + 1]); del args[i:i + 2]
    if not os.path.exists(os.path.join(FIX, ".done")):
        subprocess.run([os.path.join(ROOT, "tests", "device", "make_fixtures.sh")], check=True)
    ip = find_ps4(); me = lan_ip(); srv = serve()
    # A unique query per run: the app resumes VOD at the last watched position
    # (keyed by URL), so a re-played fixture would start partway in and hit its
    # end mid-test -- which once looked exactly like a playback stall.
    run_id = int(time.time())
    U = lambda p: f"http://{me}:{PORT}/{p}" + ("" if p.endswith(".html") else f"?run={run_id}")
    c = Console(ip); c.load_token()
    comp = None
    try:   # the Mac page resolver, for the DASH and page tests
        env = dict(os.environ, PS4_IP=ip, **({"PS4CAST_TOKEN": c.token} if c.token else {}))
        comp = subprocess.Popen(["node", os.path.join(ROOT, "tools", "page-resolver", "server.mjs")], env=env,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(20):
            try: urllib.request.urlopen(f"http://127.0.0.1:8766/health", timeout=1); COMP["url"] = f"http://{me}:8766"; break
            except Exception: time.sleep(0.25)
    except FileNotFoundError: pass
    s = c.status() or {}
    print(f"PS4 Cast v{s.get('ver')} at {ip}, fixtures at http://{me}:{PORT}/, pairing={s.get('pair')}\n")
    crash0 = len(c.crashlog_lines()); fails = 0
    for name, fn in TESTS:
        if args and name not in args: continue
        t0 = time.time()
        try: ok, det = fn(c, U)
        except Exception as e: ok, det = False, f"exception: {e}"
        fails += not ok
        print(f"{'PASS' if ok else 'FAIL'}  {name:14} {det}  [{time.time()-t0:.0f}s]", flush=True)
    end = time.time() + soak * 60; rounds = 0
    while soak and time.time() < end:
        ok1, _ = t_burst(c, U); ok2, _ = t_smooth(c, U); rounds += 1
        if not (ok1 and ok2): fails += 1; print(f"FAIL  soak round {rounds}"); break
    if soak: print(f"{'PASS' if rounds and time.time() >= end else 'FAIL'}  soak           {rounds} rounds over {soak} min")
    new = c.crashlog_lines()[crash0:]
    fails += bool(new)
    print(f"{'FAIL' if new else 'PASS'}  crashlog       {'new: ' + ' | '.join(new) if new else 'no new HANG/OPENHANG/crash entries'}")
    c.post("/stop"); srv.shutdown()
    if comp: comp.terminate()
    print(f"\n{fails} failed"); sys.exit(fails)

if __name__ == "__main__": main()
