// PS4 Cast page-resolver companion: run on the Mac, then paste any page link in
// PS4 Cast's phone web UI ("Play a web page") and it plays on the TV.
//
//   node tools/page-resolver/server.mjs            # finds the console itself
//   PS4_IP=192.168.1.117 node tools/page-resolver/server.mjs
//
// POST /resolve {"url": page}  -> ranked candidates (JSON)
// POST /cast    {"url": page}  -> resolve, then send the best stream to the PS4
// It announces itself to the console (POST /companion) every 30s, which is how
// the web UI knows to show the page box. One page is resolved at a time.
import http from "node:http";
import { execFileSync } from "node:child_process";
import { readFileSync, existsSync } from "node:fs";
import { networkInterfaces } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { resolvePage, ps4Url } from "./resolve.mjs";
import { analyseMpd, hlsMaster, hlsMedia } from "./dash2hls.mjs";
import { randomBytes } from "node:crypto";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..", "..");
const PORT = Number(process.env.RESOLVER_PORT || 8766);

function lanIp() {
  for (const list of Object.values(networkInterfaces()))
    for (const a of list || []) if (a.family === "IPv4" && !a.internal && /^(10|192\.168|172\.(1[6-9]|2\d|3[01]))\./.test(a.address)) return a.address;
  return "127.0.0.1";
}
function ps4Ip() {
  if (process.env.PS4_IP) return process.env.PS4_IP;
  try { return execFileSync(join(ROOT, "scripts", "find-ps4.sh"), { encoding: "utf8" }).trim(); } catch { return ""; }
}
function token() {
  if (process.env.PS4CAST_TOKEN) return process.env.PS4CAST_TOKEN;
  const f = join(ROOT, ".ps4cast-token");
  return existsSync(f) ? readFileSync(f, "utf8").trim() : "";
}
async function toPs4(path, body) {
  const ip = ps4Ip(); if (!ip) throw new Error("PS4 Cast not found on the LAN");
  const headers = { "Content-Type": "text/plain" }; const t = token(); if (t) headers["X-PS4Cast-Token"] = t;
  const r = await fetch(`http://${ip}:8080${path}`, { method: "POST", headers, body, signal: AbortSignal.timeout(8000) });
  return r.status;
}

// ---- DASH sessions: the console plays /dash/<id>/master.m3u8 from us; segments
// come straight from the CDN. MPD re-read at most every 2s (live) / 10 min (VOD).
const dash = new Map();          // id -> { mpd, headers, at, text }
function dashSession(mpd, c = {}) {
  const id = randomBytes(6).toString("hex");
  const headers = {}; if (c.referer) headers.Referer = c.referer; if (c.origin) headers.Origin = c.origin;
  if (c.userAgent) headers["User-Agent"] = c.userAgent; if (c.cookie) headers.Cookie = c.cookie;
  dash.set(id, { mpd, headers, at: 0, text: "" });
  if (dash.size > 50) dash.delete(dash.keys().next().value);
  return id;
}
async function dashAnalysis(id) {
  const d = dash.get(id); if (!d) return null;
  const fresh = d.live ? 2000 : 600000;
  if (!d.text || Date.now() - d.at > fresh) {
    const r = await fetch(d.mpd, { headers: d.headers, signal: AbortSignal.timeout(10000) });
    if (!r.ok) throw new Error(`MPD fetch HTTP ${r.status}`);
    d.text = await r.text(); d.at = Date.now();
  }
  const a = analyseMpd(d.text, d.mpd); d.live = a.live; return a;
}
// The console fetches our playlists, then the CDN's segments with these headers.
function bridgeUrl(id, c = {}) {
  return ps4Url({ url: `http://${lanIp()}:${PORT}/dash/${id}/master.m3u8`, referer: c.referer, origin: c.origin, userAgent: c.userAgent });
}

let busy = Promise.resolve();
function serialized(fn) { const run = busy.then(fn, fn); busy = run.catch(() => {}); return run; }

function send(res, code, obj) {
  const buf = Buffer.from(code === 204 ? "" : JSON.stringify(obj));
  res.writeHead(code, { "Content-Type": "application/json", "Content-Length": buf.length, "Connection": "close",
                        "Access-Control-Allow-Origin": "*", "Access-Control-Allow-Headers": "Content-Type",
                        "Access-Control-Allow-Methods": "GET, POST, OPTIONS" });
  res.end(buf);
}
function readJson(req) {
  return new Promise((ok, bad) => { let b = ""; req.on("data", (d) => { b += d; if (b.length > 65536) req.destroy(); });
    req.on("end", () => { try { ok(JSON.parse(b || "{}")); } catch { bad(new Error("bad JSON")); } }); });
}

http.createServer(async (req, res) => {
  if (req.method === "OPTIONS") return send(res, 204, {});
  if (req.method === "GET" && req.url === "/health") return send(res, 200, { ok: true });
  const dm = req.method === "GET" && /^\/dash\/([0-9a-f]+)\/(master|r\/([^/]+))\.m3u8$/.exec(req.url || "");
  if (dm) {
    try {
      const a = await dashAnalysis(dm[1]);
      if (!a) { res.writeHead(404); return res.end(); }
      const body = dm[2] === "master"
        ? hlsMaster(a, (rid) => `r/${encodeURIComponent(rid)}.m3u8`)
        : hlsMedia(a, decodeURIComponent(dm[3]));
      if (!body) { res.writeHead(404); return res.end(); }
      // Explicit Content-Length, never chunked: the console's HTTP client reads a
      // body by length or to EOF, and a chunked keep-alive reply looked unterminated
      // (FFmpeg on the Mac reported an I/O error at end-of-stream for the same reason).
      const buf = Buffer.from(body);
      res.writeHead(200, { "Content-Type": "application/vnd.apple.mpegurl", "Cache-Control": "no-cache",
                           "Content-Length": buf.length, "Connection": "close" });
      return res.end(buf);
    } catch (e) { res.writeHead(502); return res.end(String(e.message)); }
  }
  if (req.method === "POST" && req.url === "/dash") {        // bridge only, no cast: {url: mpd}
    try {
      const { url } = await readJson(req);
      if (!/^https?:\/\//i.test(url || "")) return send(res, 400, { error: "send an MPD URL" });
      const id = dashSession(url); const a = await dashAnalysis(id);
      return send(res, 200, { master: `http://${lanIp()}:${PORT}/dash/${id}/master.m3u8`, live: a.live, drm: a.drm,
        video: a.video.map((v) => `${v.width}x${v.height}@${v.bandwidth}`), audio: a.audio.length, notes: a.notes });
    } catch (e) { return send(res, 502, { error: e.message }); }
  }
  if (req.method !== "POST" || !["/resolve", "/cast"].includes(req.url)) return send(res, 404, { error: "not found" });
  try {
    const { url, seconds } = await readJson(req);
    if (!/^https?:\/\//i.test(url || "")) return send(res, 400, { error: "send a page URL (http/https)" });
    const t0 = Date.now();
    // A direct DASH link: no page to run, bridge it straight away.
    if (req.url === "/cast" && /\.mpd(\?|#|$)/i.test(url)) {
      const id = dashSession(url);
      const a = await dashAnalysis(id).catch((e) => ({ error: e.message }));
      if (a.error) return send(res, 502, { error: a.error });
      if (!a.video.length) return send(res, 422, { error: a.drm ? "this DASH stream is DRM-protected" : `no playable video in that MPD ${a.notes.join("; ")}` });
      const st = await toPs4("/play", bridgeUrl(id));
      return send(res, st === 200 ? 200 : 502, { took: (Date.now() - t0) / 1000, cast: st, stream: url, kind: "dash" });
    }
    const list = await serialized(() => resolvePage(url, { seconds: Math.min(Number(seconds) || 25, 45) }));
    const playable = list.filter((c) => c.supported);
    const took = (Date.now() - t0) / 1000;
    if (req.url === "/resolve") return send(res, 200, { took, candidates: list.map((c) => ({ ...c, ps4: ps4Url(c) })) });
    // HLS/files play natively; DASH goes through the bridge when nothing native was found.
    const dashC = list.find((c) => c.kind === "dash");
    if (!playable.length && dashC) {
      const id = dashSession(dashC.url, dashC);
      const a = await dashAnalysis(id).catch((e) => ({ error: e.message }));
      if (a.error || !a.video.length)
        return send(res, 422, { took, error: a.error || (a.drm ? "the page's DASH stream is DRM-protected" : `DASH stream not playable: ${a.notes.join("; ")}`) });
      const st = await toPs4("/play", bridgeUrl(id, dashC));
      console.log(`cast ${st} dash->hls ${dashC.url.slice(0, 90)} (from ${url.slice(0, 60)}, ${took.toFixed(1)}s)`);
      return send(res, st === 200 ? 200 : 502, { took, cast: st, stream: dashC.url, kind: "dash" });
    }
    if (!playable.length) return send(res, 422, { took, error: list.length ? "only unsupported streams found" : "no video stream found on that page (DRM, login or bot check?)" });
    const best = playable[0]; const st = await toPs4("/play", ps4Url(best));
    console.log(`cast ${st} ${best.kind} ${best.url.slice(0, 90)} (from ${url.slice(0, 60)}, ${took.toFixed(1)}s)`);
    return send(res, st === 200 ? 200 : 502, { took, cast: st, stream: best.url, kind: best.kind });
  } catch (e) { return send(res, 500, { error: e.message }); }
}).listen(PORT, "0.0.0.0", () => {
  const me = `http://${lanIp()}:${PORT}`;
  console.log(`page resolver on ${me}  (console: ${ps4Ip() || "not found yet"})`);
  const announce = () => toPs4("/companion", me).then((s) => s !== 200 && console.log(`announce -> HTTP ${s}`)).catch(() => {});
  announce(); setInterval(announce, 30000);
});
