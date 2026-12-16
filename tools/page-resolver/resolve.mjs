// Find the video feed behind a web page, the way a browser would.
//
// A page whose player shows a blob: URL is feeding a MediaSource from JavaScript;
// the real manifest/segment URLs only exist once that JS runs. The PS4 has no JS
// engine (and its own scraper is refused by most CDNs' bot checks), so this runs
// headless Chrome -- the copy already installed on the Mac, no downloads -- over
// the DevTools protocol, starts playback, and records which media requests the
// page makes and with which headers. Ranking reuses the Chrome extension's
// detector.js, so the extension and this tool agree on "the best stream".
//
// Limits: DRM (Widevine/FairPlay) cannot be played no matter what is found; pages
// behind a login, captcha or heavy bot checks may never start their player.
//
//   node tools/page-resolver/resolve.mjs <page-url> [--seconds 20] [--json]
import { spawn } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, existsSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { classifyRequest } from "../../chrome-extension/detector.js";

const CHROME = process.env.CHROME_PATH ||
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";

// Click whatever starts the player: real <video> elements first (muted, so
// autoplay policy allows it), then the usual player-framework play buttons.
const PLAY_SCRIPT = `(() => {
  let n = 0;
  for (const v of document.querySelectorAll("video")) { try { v.muted = true; v.play()?.catch(() => {}); n++; } catch {} }
  const sel = [".vjs-big-play-button", ".jw-icon-playback", ".jw-display-icon-container", ".plyr__control--overlaid",
    ".fp-play", ".shaka-play-button", ".mejs__overlay-play", "button[aria-label*='play' i]", "[class*='play-button']",
    "[class*='playButton']", "[id*='play' i][role='button']", ".play", "#play"];
  for (const s of sel) for (const el of document.querySelectorAll(s)) { try { el.click(); n++; } catch {} }
  return n;
})()`;

function sleep(ms) { return new Promise((r) => setTimeout(r, ms)); }

async function launch() {
  const profile = mkdtempSync(join(tmpdir(), "ps4cast-resolver-"));
  const proc = spawn(CHROME, [
    "--headless=new", "--remote-debugging-port=0", `--user-data-dir=${profile}`,
    "--no-first-run", "--no-default-browser-check", "--mute-audio",
    "--autoplay-policy=no-user-gesture-required", "--window-size=1280,800", "about:blank",
  ], { stdio: "ignore" });
  const portFile = join(profile, "DevToolsActivePort");
  for (let i = 0; i < 100 && !existsSync(portFile); i++) await sleep(100);
  if (!existsSync(portFile)) { proc.kill(); throw new Error("Chrome did not start (set CHROME_PATH?)"); }
  const port = readFileSync(portFile, "utf8").split("\n")[0].trim();
  const ver = await (await fetch(`http://127.0.0.1:${port}/json/version`)).json();
  return { proc, profile, wsUrl: ver.webSocketDebuggerUrl, ua: ver["User-Agent"] };
}

function cdp(wsUrl) {
  const ws = new WebSocket(wsUrl);
  let id = 0; const pending = new Map(); const handlers = [];
  ws.onmessage = (ev) => {
    const m = JSON.parse(ev.data);
    if (m.id && pending.has(m.id)) { const { res, rej } = pending.get(m.id); pending.delete(m.id); m.error ? rej(new Error(m.error.message)) : res(m.result); }
    else if (m.method) for (const h of handlers) h(m);
  };
  const ready = new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
  return {
    ready,
    send(method, params = {}, sessionId) {
      const msg = { id: ++id, method, params }; if (sessionId) msg.sessionId = sessionId;
      return new Promise((res, rej) => { pending.set(msg.id, { res, rej }); ws.send(JSON.stringify(msg)); });
    },
    on(h) { handlers.push(h); },
    close() { try { ws.close(); } catch {} },
  };
}

export async function resolvePage(pageUrl, { seconds = 20 } = {}) {
  if (!/^https?:\/\//i.test(pageUrl)) throw new Error("expected an http(s) page URL");
  const { proc, profile, wsUrl, ua } = await launch();
  const c = cdp(wsUrl); await c.ready;
  const realUa = ua.replace(/HeadlessChrome/g, "Chrome");   // the Headless token is an instant bot flag
  const reqs = new Map();          // requestId -> { url, headers, type }
  const found = new Map();         // url -> candidate
  const sessions = new Set();
  let lastNewAt = 0;

  async function prepare(sessionId) {
    sessions.add(sessionId);
    await Promise.allSettled([
      c.send("Network.enable", {}, sessionId),
      c.send("Page.enable", {}, sessionId),
      c.send("Runtime.enable", {}, sessionId),
      c.send("Network.setUserAgentOverride", { userAgent: realUa }, sessionId),
      // Player iframes are usually cross-origin: attach to them too.
      c.send("Target.setAutoAttach", { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }, sessionId),
    ]);
  }

  c.on(async (m) => {
    const sid = m.sessionId;
    if (m.method === "Target.attachedToTarget") prepare(m.params.sessionId).catch(() => {});
    else if (m.method === "Network.requestWillBeSent") {
      const r = m.params.request;
      reqs.set(m.params.requestId, { url: r.url, headers: { ...(reqs.get(m.params.requestId)?.headers || {}), ...r.headers }, type: m.params.type });
    } else if (m.method === "Network.requestWillBeSentExtraInfo") {
      // Carries the headers actually sent on the wire, including Cookie.
      const prev = reqs.get(m.params.requestId) || {};
      reqs.set(m.params.requestId, { ...prev, headers: { ...(prev.headers || {}), ...m.params.headers } });
    } else if (m.method === "Network.responseReceived") {
      const r = reqs.get(m.params.requestId) || { url: m.params.response.url, headers: {} };
      const responseHeaders = Object.entries(m.params.response.headers || {}).map(([name, value]) => ({ name, value }));
      const cand = classifyRequest({ url: m.params.response.url, type: (m.params.type || "").toLowerCase(), responseHeaders });
      if (!cand || m.params.response.status >= 400) return;
      const h = Object.fromEntries(Object.entries(r.headers || {}).map(([k, v]) => [k.toLowerCase(), v]));
      if (!found.has(cand.url)) lastNewAt = Date.now();
      if (!found.has(cand.url)) found.set(cand.url, { ...cand, status: m.params.response.status,
        order: found.size,          // a player fetches the master before its variants
        referer: h.referer || pageUrl, origin: h.origin || "", cookie: h.cookie || "", userAgent: realUa, sid });
    }
    void sid;
  });

  let target;
  try {
    target = await c.send("Target.createTarget", { url: "about:blank" });
    const { sessionId } = await c.send("Target.attachToTarget", { targetId: target.targetId, flatten: true });
    await prepare(sessionId);
    await c.send("Page.navigate", { url: pageUrl }, sessionId);
    const deadline = Date.now() + seconds * 1000;
    let strongAt = 0;
    while (Date.now() < deadline) {
      await sleep(1500);
      for (const s of sessions) c.send("Runtime.evaluate", { expression: PLAY_SCRIPT, returnByValue: true }, s).catch(() => {});
      const best = rank([...found.values()])[0];
      if (best && best.kind === "hls" && best.adaptive && !strongAt) strongAt = Date.now();
      if (strongAt && Date.now() - strongAt > 2500) break;     // a master playlist and a moment for alternatives
      // Any playable stream, and nothing new for 3s: the player has settled.
      if (best && best.supported && lastNewAt && Date.now() - lastNewAt > 3000) break;
    }
  } finally {
    c.close(); proc.kill("SIGKILL");
    await sleep(200); try { rmSync(profile, { recursive: true, force: true }); } catch {}
  }
  return rank([...found.values()]);
}

export function rank(list) {
  return list.map((x) => ({ ...x, rank: x.score + (x.supported ? 0 : -200) }))
             .sort((a, b) => b.rank - a.rank || (a.order ?? 0) - (b.order ?? 0));
}

// "url|Referer=..&User-Agent=..&Cookie=.." -- the IPTV-style form PS4 Cast reads.
// Values are percent-encoded: a Referer with its own '&' must not split options.
export function ps4Url(c) {
  const opts = [["Referer", c.referer], ["Origin", c.origin], ["User-Agent", c.userAgent], ["Cookie", c.cookie]]
    .filter(([, v]) => v).map(([k, v]) => `${k}=${encodeURIComponent(v)}`);
  return opts.length ? `${c.url}|${opts.join("&")}` : c.url;
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const args = process.argv.slice(2);
  const page = args.find((a) => /^https?:/i.test(a));
  const si = args.indexOf("--seconds");
  if (!page) { console.error("usage: node tools/page-resolver/resolve.mjs <page-url> [--seconds 20] [--json]"); process.exit(2); }
  const t0 = Date.now();
  const out = await resolvePage(page, { seconds: si >= 0 ? Number(args[si + 1]) : 20 });
  if (args.includes("--json")) { console.log(JSON.stringify(out.map((c) => ({ ...c, ps4: ps4Url(c) })), null, 2)); process.exit(out.length ? 0 : 1); }
  console.log(`${out.length} candidate(s) in ${((Date.now() - t0) / 1000).toFixed(1)}s`);
  for (const c of out.slice(0, 6)) console.log(`  ${String(c.rank).padStart(4)}  ${c.kind.padEnd(4)} ${c.supported ? "" : "(unsupported) "}${c.url.slice(0, 110)}`);
  if (out[0]) console.log(`\nbest, ready for PS4 Cast:\n${ps4Url(out[0])}`);
  process.exit(out.length ? 0 : 1);
}
