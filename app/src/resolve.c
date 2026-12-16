#include "resolve.h"
#include "aseg.h"
#include "urlopt.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static char g_dbg[128] = "";
static int  g_offline;      // the last page was a live page with nothing live on it
static int  g_reresolve;    // the last result expires: reopen from the page, not it

// A real page is small; anything bigger is scanned from its head only.
#define RESOLVE_PAGE_CAP       (2 * 1024 * 1024)
#define RESOLVE_PAGE_BUDGET_US (8ULL * 1000 * 1000)
const char *resolve_debug(void) { return g_dbg; }
int resolve_offline(void) { return g_offline; }
int resolve_reresolve(void) { return g_reresolve; }

static void unescape(char *s);

// ---- YouTube live ---------------------------------------------------------
// A live stream's watch page, and a channel's /live page while it is live,
// carry the stream's HLS manifest in the embedded player response as
// "hlsManifestUrl" (the same thing streamlink reads). Asked as a desktop
// browser -- a TV User-Agent gets the TV app shell -- with the consent
// question answered, or visitors in some regions get a consent page instead.
// The manifest URL expires after some hours, so a reconnect re-resolves.
#define DESKTOP_UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"

static int host_is(const char *url, const char *host) {
    const char *p = strstr(url, "://");
    if (!p) return 0;
    p += 3;
    size_t n = strlen(host);
    return strncasecmp(p, host, n) == 0 && (p[n] == '/' || p[n] == ':' || p[n] == '?' || p[n] == '\0');
}

// youtube.com / m.youtube.com / youtu.be/ID -> the www page (0 if not YouTube).
static int youtube_page(const char *url, char *out, int cap) {
    const char *p = strstr(url, "://");
    if (!p) return 0;
    if (host_is(url, "youtu.be")) {
        const char *id = p + 3 + 8;                              // "youtu.be"
        if (*id == '/') id++;
        int n = (int)strcspn(id, "?#&/");
        if (n <= 0) return 0;
        snprintf(out, (size_t)cap, "https://www.youtube.com/watch?v=%.*s", n, id);
        return 1;
    }
    const char *hosts[] = { "www.youtube.com", "youtube.com", "m.youtube.com" };
    for (int i = 0; i < 3; i++) {
        if (!host_is(url, hosts[i])) continue;
        snprintf(out, (size_t)cap, "https://www.youtube.com%s", p + 3 + strlen(hosts[i]));
        return 1;
    }
    return 0;
}

// "hlsManifestUrl":"https:\/\/manifest.googlevideo.com\/...\/index.m3u8"
static int youtube_manifest(const char *body, char *out, int cap) {
    const char *k = strstr(body, "\"hlsManifestUrl\":\"");
    if (!k) return 0;
    k += 18;
    const char *e = strchr(k, '"');
    if (!e || e - k <= 8 || e - k >= 1400) return 0;
    char url[1400];
    memcpy(url, k, (size_t)(e - k));
    url[e - k] = '\0';
    unescape(url);
    if (strncmp(url, "https://", 8) != 0) return 0;
    snprintf(out, (size_t)cap, "%s|User-Agent=%s", url, DESKTOP_UA);
    return 1;
}

// Extensions we can hand straight to the player -- no point fetching the page.
static const char *MEDIA_EXT[] = {
    ".m3u8", ".m3u", ".mpd", ".mp4", ".m4v", ".mkv", ".webm", ".avi", ".mov",
    ".ts", ".mp3", ".aac", ".flac", ".wav", ".ogg", ".m4a", 0
};

static const char *path_end(const char *url) {
    const char *q = strpbrk(url, "?#");
    return q ? q : url + strlen(url);
}

int resolve_is_page(const char *url) {
    if (!url || strncmp(url, "http", 4) != 0) return 0;
    // A cast that declares its kind (Type=file / Type=hls) is media on the
    // sender's word: never download it as a page. player_ff.c calls this right
    // after urlopt_apply(requested) -- before resolve_page's own urlopt_apply
    // resets it -- so urlopt_kind() is still the request's.
    const char *kind = urlopt_kind();
    if (strcasecmp(kind, "file") == 0 || strcasecmp(kind, "hls") == 0) return 0;
    const char *end = path_end(url);
    for (int i = 0; MEDIA_EXT[i]; i++) {
        size_t l = strlen(MEDIA_EXT[i]);
        if ((size_t)(end - url) >= l && strncasecmp(end - l, MEDIA_EXT[i], l) == 0) return 0;
    }
    return 1;   // no media extension -> treat as a page worth scraping
}

// Content types the player opens directly. A URL answering with one is not a
// page, whatever its path looks like: DLNA servers, Xtream-style IPTV links
// (/live/user/pass/123, an endless MPEG-TS stream) and signed CDN URLs all
// lack a media extension. Compared case-insensitively, parameters ignored.
static int is_media_type(const char *ct) {
    static const char *prefix[] = { "video/", "audio/", 0 };   // incl. video/mp2t, audio/(x-)mpegurl
    static const char *exact[] = { "application/vnd.apple.mpegurl", "application/x-mpegurl",
                                   "application/dash+xml", "application/octet-stream",
                                   "binary/octet-stream", 0 };
    if (!ct) return 0;
    while (*ct == ' ' || *ct == '\t') ct++;
    size_t n = strcspn(ct, "; \t");
    for (int i = 0; prefix[i]; i++) {
        size_t l = strlen(prefix[i]);
        if (n > l && strncasecmp(ct, prefix[i], l) == 0) return 1;
    }
    for (int i = 0; exact[i]; i++)
        if (n == strlen(exact[i]) && strncasecmp(ct, exact[i], n) == 0) return 1;
    return 0;
}

// Copy url origin ("https://host") into out.
static int origin_of(const char *url, char *out, int cap) {
    const char *p = strstr(url, "://");
    if (!p) return 0;
    const char *slash = strchr(p + 3, '/');
    int n = slash ? (int)(slash - url) : (int)strlen(url);
    if (n >= cap) return 0;
    memcpy(out, url, (size_t)n); out[n] = '\0';
    return 1;
}

// JSON and HTML both escape slashes; undo the common forms in place.
static void unescape(char *s) {
    char *w = s;
    for (char *r = s; *r; r++) {
        if (r[0] == '\\' && r[1] == '/') { *w++ = '/'; r++; }
        else if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 4; }
        else if (strncmp(r, "\\u0026", 6) == 0) { *w++ = '&'; r += 5; }
        else *w++ = *r;
    }
    *w = '\0';
}

// Obvious non-content hits: ad tech, analytics, thumbnails, tracking pixels.
static int is_junk(const char *u) {
    static const char *bad[] = { "doubleclick", "googlesyndication", "google-analytics",
                                 "/ads/", "adserver", "imasdk", "moatads", "scorecardresearch", 0 };
    for (int i = 0; bad[i]; i++) if (strstr(u, bad[i])) return 1;
    return 0;
}

// Higher is better. Master/index playlists beat a single rendition, and a URL
// that carries a signed token is usually THE one the player was given.
static int score_of(const char *u) {
    int s = 0;
    if (strstr(u, ".m3u8")) s += 10;
    if (strstr(u, ".mpd"))  s += 6;       // parsed but the app cannot play DASH yet
    if (strstr(u, "master") || strstr(u, "index") || strstr(u, "playlist")) s += 5;
    if (strstr(u, "token") || strstr(u, "expires") || strstr(u, "hdnts")) s += 4;
    if (strncmp(u, "https://", 8) == 0) s += 1;
    if (strstr(u, "chunklist") || strstr(u, "media_")) s -= 2;   // a rendition, not the master
    return s;
}

// Walk back from a hit to the start of the URL/quoted string containing it.
static const char *token_start(const char *body, const char *hit) {
    const char *p = hit;
    while (p > body) {
        char c = p[-1];
        if (c == '"' || c == '\'' || c == '(' || c == ' ' || c == '\t' ||
            c == '\n' || c == '\r' || c == '=' || c == ',' || c == '>') break;
        p--;
    }
    return p;
}

static int extract_best(const char *body, const char *pageUrl, char *out, int cap) {
    char origin[256];
    if (!origin_of(pageUrl, origin, sizeof(origin))) return 0;

    char best[1400] = ""; int bestScore = -1;
    const char *needles[] = { ".m3u8", ".mpd", 0 };

    for (int n = 0; needles[n]; n++) {
        const char *p = body;
        while ((p = strstr(p, needles[n])) != NULL) {
            const char *s = token_start(body, p);
            const char *e = p + strlen(needles[n]);
            while (*e && !strchr("\"'()<> \t\r\n,\\", *e)) e++;   // include ?query
            int len = (int)(e - s);
            p = e;
            if (len <= 0 || len >= (int)sizeof(best)) continue;

            char cand[1400];
            memcpy(cand, s, (size_t)len); cand[len] = '\0';
            unescape(cand);

            char abs[1400];
            int an;
            if (strncmp(cand, "http", 4) == 0)      an = snprintf(abs, sizeof(abs), "%s", cand);
            else if (cand[0] == '/' && cand[1] == '/') an = snprintf(abs, sizeof(abs), "https:%s", cand);
            else if (cand[0] == '/')                an = snprintf(abs, sizeof(abs), "%s%s", origin, cand);
            else continue;    // relative-to-directory: too ambiguous to guess safely
            if (an < 0 || an >= (int)sizeof(abs)) continue;   // a clipped URL would request the wrong thing

            if (is_junk(abs)) continue;
            int sc = score_of(abs);
            if (sc > bestScore) { bestScore = sc; snprintf(best, sizeof(best), "%s", abs); }
        }
    }

    if (bestScore < 0) return 0;
    // Attach the page as Referer/Origin: this is what the CDN checks, and it is
    // the single most common reason a correct manifest URL still returns 403.
    snprintf(out, (size_t)cap, "%s|Referer=%s&User-Agent=%s", best, pageUrl,
             "Mozilla/5.0 (SMART-TV; Linux) AppleWebKit/537.36");
    return 1;
}

// A broadcaster's own live page that embeds its YouTube player:
// youtube(-nocookie).com/embed/live_stream?channel=UC.. or /embed/<id>.
// The watch/live page to resolve instead, or 0.
static int youtube_embed(const char *body, char *out, int cap) {
    static const char *hosts[] = { "youtube.com/embed/", "youtube-nocookie.com/embed/", NULL };
    for (int h = 0; hosts[h]; h++) {
        for (const char *p = strstr(body, hosts[h]); p; p = strstr(p + 1, hosts[h])) {
            const char *v = p + strlen(hosts[h]);
            if (!strncmp(v, "live_stream?channel=", 20)) {
                v += 20;
                int n = (int)strspn(v, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
                if (n >= 20 && n <= 30) {
                    snprintf(out, (size_t)cap, "https://www.youtube.com/channel/%.*s/live", n, v);
                    return 1;
                }
                continue;
            }
            int n = (int)strspn(v, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
            if (n == 11) {
                snprintf(out, (size_t)cap, "https://www.youtube.com/watch?v=%.*s", n, v);
                return 1;
            }
        }
    }
    return 0;
}

int resolve_page(const char *pageUrl, char *out, int cap) {
    g_dbg[0] = '\0';
    g_offline = g_reresolve = 0;
    if (!pageUrl || !out || cap <= 0) return 0;

    // Ask as a browser would; many sites serve a stub (or 403) to unknown agents.
    char withHdrs[1600], ytPage[1400];
    int yt = youtube_page(pageUrl, ytPage, sizeof(ytPage));
    if (yt)
        snprintf(withHdrs, sizeof(withHdrs), "%s|User-Agent=%s&Cookie=SOCS=CAI", ytPage, DESKTOP_UA);
    else {
        // A player frame sent by the phone helper arrives as
        // "frameUrl|Referer=<parent page>": embeds usually only serve the page
        // that embeds them, so keep that Referer for the frame fetch instead of
        // replacing it with the frame's own URL.
        char ref[1024] = "";
        const char *h = urlopt_headers();
        const char *r = h ? strstr(h, "Referer: ") : NULL;
        if (r) { r += 9; int n = (int)strcspn(r, "\r\n"); if (n > 0 && n < (int)sizeof(ref)) { memcpy(ref, r, (size_t)n); ref[n] = 0; } }
        snprintf(withHdrs, sizeof(withHdrs),
                 "%s|User-Agent=%s&Referer=%s",
                 pageUrl, "Mozilla/5.0 (SMART-TV; Linux) AppleWebKit/537.36", ref[0] ? ref : pageUrl);
    }
    char clean[1400];
    urlopt_apply(withHdrs, clean, sizeof(clean));

    // Probe, don't download. This used to read the whole body (up to 16 MB, on
    // the 25s segment budget) before playback could even start, and a URL with
    // no media extension is often not a page at all (see is_media_type): stop
    // at the headers when the server says media, and bound a real page.
    AsegOpts o;
    memset(&o, 0, sizeof(o));
    o.maxBytes = RESOLVE_PAGE_CAP;
    o.budgetUs = RESOLVE_PAGE_BUDGET_US;
    o.stopAfterHeaders = is_media_type;
    // The opener tears the old stream down before resolving, and that teardown
    // leaves PLAYLIST's sticky abort up; clear it or the probe fails at once
    // (rc=-9). PLAYLIST only: the other channels are not ours to touch here.
    // A resume cannot erase an abort that superseded THIS open: it re-raises
    // it (aseg_set_cancel_check), so a newer zap still cuts the probe short.
    aseg_resume_ch(ASEG_CH_PLAYLIST);
    uint8_t *body = NULL; int len = 0;
    int rc = aseg_fetch_opts(ASEG_CH_PLAYLIST, clean, &body, &len, &o);
    if (rc == ASEG_STOPPED) {
        // Not a page: the caller plays the original URL unchanged.
        snprintf(g_dbg, sizeof(g_dbg), "resolve: not a page (%.64s)", o.contentType);
        return 0;
    }
    if (rc != 0 || !body || len <= 0) {
        snprintf(g_dbg, sizeof(g_dbg), "resolve: fetch failed rc=%d", rc);
        if (body) free(body);
        return 0;
    }
    char *text = malloc((size_t)len + 1);
    if (!text) { free(body); snprintf(g_dbg, sizeof(g_dbg), "resolve: oom"); return 0; }
    memcpy(text, body, (size_t)len); text[len] = '\0';
    free(body);

    if (yt) {
        int ok = youtube_manifest(text, out, cap);
        free(text);
        if (!ok) {
            g_offline = 1;
            snprintf(g_dbg, sizeof(g_dbg), "resolve: YouTube page has no live stream (%dKB)", len / 1024);
            return 0;
        }
        g_reresolve = 1;
        snprintf(g_dbg, sizeof(g_dbg), "resolve: YouTube live from %dKB page", len / 1024);
        return 1;
    }
    int got = extract_best(text, pageUrl, out, cap);
    char embed[256];
    if (!got && youtube_embed(text, embed, sizeof(embed))) {
        // One hop only: the embed's own page is YouTube, which never embeds on.
        free(text);
        return resolve_page(embed, out, cap);
    }
    free(text);
    if (!got) {
        // Almost always means the URL is built in JS at runtime.
        snprintf(g_dbg, sizeof(g_dbg), "resolve: no manifest in %dKB page", len / 1024);
        return 0;
    }
    snprintf(g_dbg, sizeof(g_dbg), "resolve: ok from %dKB page", len / 1024);
    return 1;
}
