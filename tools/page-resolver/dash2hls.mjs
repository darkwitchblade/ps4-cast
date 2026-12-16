// DASH (MPD) -> HLS bridge, so PS4 Cast can play DASH without a DASH demuxer.
//
// The console already plays fMP4 HLS with a separate audio rendition, which is
// exactly what DASH is underneath: an init segment plus media segments per
// Representation. So we parse the MPD and emit an HLS master (video variants +
// EXT-X-MEDIA audio) and media playlists whose EXT-X-MAP/segment URLs point
// straight at the original CDN -- media never flows through the Mac, only the
// small playlists do.
//
// Supported: static and dynamic MPDs; SegmentTemplate with $Number$ or a
// SegmentTimeline (with r= repeats, r=-1), $RepresentationID$/$Bandwidth$/$Time$
// and printf widths (%05d); SegmentList; BaseURL at every level. First Period
// only. Not supported (reported): ContentProtection (DRM), SegmentBase/sidx.

// ---- minimal XML (MPDs are well-formed; no DTDs) ----------------------------
export function parseXml(text) {
  const root = { name: "#root", attrs: {}, children: [], text: "" };
  const stack = [root];
  const re = /<!--[\s\S]*?-->|<\?[\s\S]*?\?>|<!\[CDATA\[([\s\S]*?)\]\]>|<\/([\w:.-]+)\s*>|<([\w:.-]+)((?:\s+[\w:.-]+\s*=\s*(?:"[^"]*"|'[^']*'))*)\s*(\/?)>|([^<]+)/g;
  let m;
  while ((m = re.exec(text))) {
    const top = stack[stack.length - 1];
    if (m[1] !== undefined) top.text += m[1];
    else if (m[2]) { if (stack.length > 1) stack.pop(); }
    else if (m[3]) {
      const attrs = {};
      for (const a of m[4].matchAll(/([\w:.-]+)\s*=\s*(?:"([^"]*)"|'([^']*)')/g))
        attrs[a[1].replace(/^.*:/, "")] = decode(a[2] ?? a[3]);
      const el = { name: m[3].replace(/^.*:/, ""), attrs, children: [], text: "" };
      top.children.push(el);
      if (!m[5]) stack.push(el);
    } else if (m[6]) top.text += decode(m[6]);
  }
  return root;
}
function decode(s) { return s.replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&quot;/g, '"').replace(/&apos;/g, "'").replace(/&amp;/g, "&"); }
const kids = (el, n) => (el?.children || []).filter((c) => c.name === n);
const kid = (el, n) => kids(el, n)[0];

// PT1H2M3.5S / P1DT2H -> seconds
export function isoDuration(s) {
  const m = /^P(?:(\d+(?:\.\d+)?)D)?(?:T(?:(\d+(?:\.\d+)?)H)?(?:(\d+(?:\.\d+)?)M)?(?:(\d+(?:\.\d+)?)S)?)?$/.exec(s || "");
  if (!m) return 0;
  return (+m[1] || 0) * 86400 + (+m[2] || 0) * 3600 + (+m[3] || 0) * 60 + (+m[4] || 0);
}

function joinUrl(base, ref) { try { return new URL(ref, base).href; } catch { return ref; } }
function baseFor(base, el) { const b = kid(el, "BaseURL"); return b && b.text.trim() ? joinUrl(base, b.text.trim()) : base; }

function fillTemplate(t, v) {
  return t.replace(/\$(RepresentationID|Number|Bandwidth|Time)(?:%0(\d+)d)?\$/g, (_, k, w) => {
    const val = String(v[k]); return w ? val.padStart(Number(w), "0") : val;
  }).replace(/\$\$/g, "$");
}

// Merge SegmentTemplate attrs/timeline from AdaptationSet and Representation.
function templateFor(as, rep) {
  const a = kid(as, "SegmentTemplate"), r = kid(rep, "SegmentTemplate");
  if (!a && !r) return null;
  return { attrs: { ...(a?.attrs || {}), ...(r?.attrs || {}) }, timeline: kid(r, "SegmentTimeline") || kid(a, "SegmentTimeline") };
}

// -> [{url, dur}] and init url for one Representation
function segmentsFor(mpd, period, as, rep, base, periodDur, now) {
  const v = { RepresentationID: rep.attrs.id, Bandwidth: rep.attrs.bandwidth || 0 };
  const st = templateFor(as, rep);
  if (st) {
    const a = st.attrs, ts = Number(a.timescale || 1), start = Number(a.startNumber ?? 1);
    const init = a.initialization ? joinUrl(base, fillTemplate(a.initialization, v)) : "";
    const segs = [];
    if (st.timeline) {
      let t = 0, n = start;
      const S = kids(st.timeline, "S");
      S.forEach((s, i) => {
        if (s.attrs.t !== undefined) t = Number(s.attrs.t);
        const d = Number(s.attrs.d); let r = Number(s.attrs.r || 0);
        if (r < 0) {                                    // repeat until the next S / end of period
          const next = S[i + 1]?.attrs.t;
          const end = next !== undefined ? Number(next) : (periodDur ? periodDur * ts : t + d);
          r = Math.max(0, Math.ceil((end - t) / d) - 1);
        }
        for (let k = 0; k <= r; k++) { segs.push({ url: joinUrl(base, fillTemplate(a.media, { ...v, Number: n, Time: t })), dur: d / ts }); t += d; n++; }
      });
    } else {
      const d = Number(a.duration) / ts;
      let first = start, count;
      if (mpd.attrs.type === "dynamic") {               // live: the window currently available
        const ast = Date.parse(mpd.attrs.availabilityStartTime || 0) / 1000;
        const depth = isoDuration(mpd.attrs.timeShiftBufferDepth) || 30;
        const lastIdx = Math.floor((now - ast) / d) - 1;
        const firstIdx = Math.max(0, lastIdx - Math.floor(depth / d) + 1);
        first = start + firstIdx; count = Math.max(0, lastIdx - firstIdx + 1);
      } else count = Math.ceil((periodDur || isoDuration(mpd.attrs.mediaPresentationDuration)) / d);
      for (let i = 0; i < count; i++) segs.push({ url: joinUrl(base, fillTemplate(a.media, { ...v, Number: first + i, Time: Math.round((first + i - start) * d * ts) })), dur: d });
    }
    return { init, segs, firstNumber: start };
  }
  const sl = kid(rep, "SegmentList") || kid(as, "SegmentList");
  if (sl) {
    const ts = Number(sl.attrs.timescale || 1), d = Number(sl.attrs.duration || 0) / ts;
    const ini = kid(sl, "Initialization");
    return { init: ini?.attrs.sourceURL ? joinUrl(base, ini.attrs.sourceURL) : "",
             segs: kids(sl, "SegmentURL").map((s) => ({ url: joinUrl(base, s.attrs.media), dur: d })), firstNumber: 0 };
  }
  return { unsupported: kid(rep, "SegmentBase") || kid(as, "SegmentBase") ? "SegmentBase (sidx) not supported yet" : "no segment information" };
}

// Parse an MPD into the shape the HLS writers need.
export function analyseMpd(text, mpdUrl, now = Date.now() / 1000) {
  const root = parseXml(text), mpd = kid(root, "MPD");
  if (!mpd) throw new Error("not a DASH manifest");
  const period = kid(mpd, "Period");
  if (!period) throw new Error("MPD has no Period");
  const periodDur = isoDuration(period.attrs.duration) || isoDuration(mpd.attrs.mediaPresentationDuration);
  const live = mpd.attrs.type === "dynamic";
  const b0 = baseFor(baseFor(mpdUrl, mpd), period);
  const out = { live, video: [], audio: [], drm: false, notes: [] };
  for (const as of kids(period, "AdaptationSet")) {
    if (kids(as, "ContentProtection").length) { out.drm = true; continue; }
    const asBase = baseFor(b0, as);
    for (const rep of kids(as, "Representation")) {
      if (kids(rep, "ContentProtection").length) { out.drm = true; continue; }
      const mime = rep.attrs.mimeType || as.attrs.mimeType || "";
      const type = as.attrs.contentType || mime.split("/")[0];
      if (type !== "video" && type !== "audio") continue;
      const s = segmentsFor(mpd, period, as, rep, baseFor(asBase, rep), periodDur, now);
      if (s.unsupported) { out.notes.push(`${rep.attrs.id}: ${s.unsupported}`); continue; }
      const entry = { id: rep.attrs.id, bandwidth: Number(rep.attrs.bandwidth || 0), codecs: rep.attrs.codecs || as.attrs.codecs || "",
                      width: Number(rep.attrs.width || as.attrs.width || 0), height: Number(rep.attrs.height || as.attrs.height || 0),
                      lang: as.attrs.lang || "", ...s };
      (type === "video" ? out.video : out.audio).push(entry);
    }
  }
  out.video.sort((a, b) => a.bandwidth - b.bandwidth);
  return out;
}

export function hlsMaster(a, repUrl) {
  const lines = ["#EXTM3U", "#EXT-X-VERSION:7", "#EXT-X-INDEPENDENT-SEGMENTS"];
  const aud = a.audio[0];
  a.audio.forEach((r, i) => lines.push(`#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="${r.lang || "audio"}-${r.id}"${r.lang ? `,LANGUAGE="${r.lang}"` : ""},DEFAULT=${i ? "NO" : "YES"},AUTOSELECT=YES,URI="${repUrl(r.id)}"`));
  for (const v of a.video) {
    const codecs = [v.codecs, aud?.codecs].filter(Boolean).join(",");
    lines.push(`#EXT-X-STREAM-INF:BANDWIDTH=${v.bandwidth + (aud?.bandwidth || 0)}${v.width ? `,RESOLUTION=${v.width}x${v.height}` : ""}${codecs ? `,CODECS="${codecs}"` : ""}${aud ? ',AUDIO="aud"' : ""}`);
    lines.push(repUrl(v.id));
  }
  return lines.join("\n") + "\n";
}

export function hlsMedia(a, id) {
  const r = [...a.video, ...a.audio].find((x) => x.id === id);
  if (!r) return null;
  const target = Math.ceil(Math.max(1, ...r.segs.map((s) => s.dur)));
  const lines = ["#EXTM3U", "#EXT-X-VERSION:7", `#EXT-X-TARGETDURATION:${target}`, `#EXT-X-MEDIA-SEQUENCE:${r.firstNumber || 0}`];
  if (!a.live) lines.push("#EXT-X-PLAYLIST-TYPE:VOD");
  if (r.init) lines.push(`#EXT-X-MAP:URI="${r.init}"`);
  for (const s of r.segs) { lines.push(`#EXTINF:${s.dur.toFixed(3)},`); lines.push(s.url); }
  if (!a.live) lines.push("#EXT-X-ENDLIST");
  return lines.join("\n") + "\n";
}
