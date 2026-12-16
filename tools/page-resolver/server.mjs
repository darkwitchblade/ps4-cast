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

let busy = Promise.resolve();
function serialized(fn) { const run = busy.then(fn, fn); busy = run.catch(() => {}); return run; }

function send(res, code, obj) {
  res.writeHead(code, { "Content-Type": "application/json", "Access-Control-Allow-Origin": "*",
                        "Access-Control-Allow-Headers": "Content-Type", "Access-Control-Allow-Methods": "GET, POST, OPTIONS" });
  res.end(JSON.stringify(obj));
}
function readJson(req) {
  return new Promise((ok, bad) => { let b = ""; req.on("data", (d) => { b += d; if (b.length > 65536) req.destroy(); });
    req.on("end", () => { try { ok(JSON.parse(b || "{}")); } catch { bad(new Error("bad JSON")); } }); });
}

http.createServer(async (req, res) => {
  if (req.method === "OPTIONS") return send(res, 204, {});
  if (req.method === "GET" && req.url === "/health") return send(res, 200, { ok: true });
  if (req.method !== "POST" || !["/resolve", "/cast"].includes(req.url)) return send(res, 404, { error: "not found" });
  try {
    const { url, seconds } = await readJson(req);
    if (!/^https?:\/\//i.test(url || "")) return send(res, 400, { error: "send a page URL (http/https)" });
    const t0 = Date.now();
    const list = await serialized(() => resolvePage(url, { seconds: Math.min(Number(seconds) || 25, 45) }));
    const playable = list.filter((c) => c.supported);
    const took = (Date.now() - t0) / 1000;
    if (req.url === "/resolve") return send(res, 200, { took, candidates: list.map((c) => ({ ...c, ps4: ps4Url(c) })) });
    if (!playable.length) return send(res, 422, { took, error: list.length ? "only DASH/unsupported streams found" : "no video stream found on that page (DRM, login or bot check?)" });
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
