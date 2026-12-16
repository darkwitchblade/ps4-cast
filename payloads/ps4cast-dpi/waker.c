// waker.c — see waker.h. Freestanding (no libc): tiny local string helpers only.
//
// Port handover: while PS4 Cast is closed we hold :8080, so phones, the Chrome
// extension, the Mac resolver and find-ps4.sh still reach "PS4 Cast" -- they get
// an "asleep" status and a small page. A cast (POST /play, /avplay, /cast, /chan,
// /queue, /wake) is acknowledged at once, the port is released, the app is
// launched, and the request is replayed to it as soon as it answers. When the
// app is started from its icon instead, it asks us to POST /waker/release and
// retries its bind (httpd.c), so it can never be locked out of its own port.
//
// User: launching a big app from a payload as the ANONYMOUS user makes
// SceShellUI crash (CE-36329-3). The app writes the signed-in user it ran as to
// /data/ps4cast_user.txt; we launch with that, fall back to the foreground user
// the agent saw, and refuse to launch with neither.
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include "waker.h"

void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);

#define WAKE_PORT     8080
#define TITLE_ID      "PCST00001"
#define USER_FILE     "/data/ps4cast_user.txt"
#define HOLDOFF_SEC   90        // after a release/launch, leave the port to the app
#define REPLAY_SEC    45        // how long to wait for the launched app to answer

typedef struct { uint32_t size, user_id, app_opt; uint64_t crash_report; uint32_t check_flag; } LncParam;

static int (*g_notify)(int, const char *);
static int  g_agentUid = -1;
static int  g_fd = -1;
static long g_holdoffUntil = 0;
static int  g_pending = 0;
static long g_pendingUntil = 0;
static char g_reqPath[256];
static char g_reqTok[24];
static char g_reqBody[8192];
static int  g_reqBodyLen = 0;

// ---- tiny helpers ---------------------------------------------------------
static int  wlen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static long wnow(void) { struct timeval tv; return gettimeofday(&tv, NULL) == 0 ? (long)tv.tv_sec : 0; }
static void wsleep(long ms) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
static int  lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static const char *ifind(const char *h, int hl, const char *n) {   // case-insensitive search
    int nl = wlen(n);
    for (int i = 0; i + nl <= hl; i++) {
        int k = 0; while (k < nl && lower(h[i + k]) == lower(n[k])) k++;
        if (k == nl) return h + i;
    }
    return 0;
}
static int  starts(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
static void scat(char *o, int cap, const char *s) { int n = wlen(o); while (*s && n < cap - 1) o[n++] = *s++; o[n] = 0; }
static void sdec(char *o, int cap, long v) {
    char t[24]; int n = 0; int neg = v < 0; unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < 22);
    char r[26]; int k = 0; if (neg) r[k++] = '-'; while (n) r[k++] = t[--n]; r[k] = 0; scat(o, cap, r);
}
static void shex(char *o, int cap, uint32_t v) {
    char r[11] = "0x"; for (int i = 0; i < 8; i++) { int d = (v >> (28 - 4 * i)) & 15; r[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10); }
    r[10] = 0; scat(o, cap, r);
}
static uint16_t be16(int p) { return (uint16_t)(((p >> 8) & 0xff) | ((p & 0xff) << 8)); }
static int write_all(int fd, const char *b, int n) { while (n > 0) { int w = (int)write(fd, b, n); if (w <= 0) return -1; b += w; n -= w; } return 0; }

// ---- user + launch ----------------------------------------------------------
static int valid_uid(int u) { return u > 0 && (uint32_t)u != 0xffffffffU; }
static int saved_uid(void) {
    int fd = open(USER_FILE, O_RDONLY, 0);
    if (fd < 0) return -1;
    char b[24] = { 0 }; int n = (int)read(fd, b, sizeof b - 1); close(fd);
    uint32_t v = 0; int i = (n > 2 && b[0] == '0' && (b[1] == 'x' || b[1] == 'X')) ? 2 : 0;
    for (; i < n; i++) {
        int c = lower(b[i]), d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) break; v = (v << 4) | (uint32_t)d;
    }
    return (int)v;
}

int waker_launch(char *status, int cap) {
    status[0] = 0;
    int uid = saved_uid();
    if (!valid_uid(uid)) uid = g_agentUid;
    if (!valid_uid(uid)) {
        scat(status, cap, "ERROR launch no-user (open PS4 Cast once from its icon)\n");
        if (g_notify) g_notify(222, "PS4 Cast: open it once from its icon to enable auto-open");
        return -1;
    }
    // Same call as the launch payload: the SystemService wrapper honours user_id
    // (direct sceLncUtilLaunchApp came up ANONYMOUS on FW 11).
    void *sys = dlopen("/system/common/lib/libSceSystemService.sprx", 0);
    int (*launch)(const char *, const char **, LncParam *) = sys ? dlsym(sys, "sceSystemServiceLaunchApp") : 0;
    void *lnc = dlopen("/system/common/lib/libSceLncUtil.sprx", 0);
    int (*lncInit)(void) = lnc ? dlsym(lnc, "sceLncUtilInitialize") : 0;
    if (lncInit) lncInit();
    if (!launch) { scat(status, cap, "ERROR launch symbol\n"); return -2; }
    LncParam p; memset(&p, 0, sizeof p);
    p.size = sizeof p; p.user_id = (uint32_t)uid;
    int rv = launch(TITLE_ID, 0, &p);
    scat(status, cap, rv == 0 ? "READY launched uid=" : "ERROR launch rv=");
    if (rv == 0) shex(status, cap, (uint32_t)uid); else shex(status, cap, (uint32_t)rv);
    scat(status, cap, "\n");
    return rv == 0 ? 0 : -3;
}

// ---- port ownership -----------------------------------------------------------
static void release_port(long holdoff) {
    if (g_fd >= 0) { close(g_fd); g_fd = -1; }
    g_holdoffUntil = wnow() + holdoff;
}
static void try_bind(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    int on = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_len = sizeof a; a.sin_family = AF_INET; a.sin_port = be16(WAKE_PORT); a.sin_addr.s_addr = 0;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 8) == 0) g_fd = s;   // app is closed
    else close(s);                                                                       // app owns it
}

// ---- HTTP (just enough) ------------------------------------------------------
static void respond(int fd, const char *status, const char *type, const char *body) {
    char h[256] = "HTTP/1.1 "; scat(h, sizeof h, status);
    scat(h, sizeof h, "\r\nContent-Type: "); scat(h, sizeof h, type);
    scat(h, sizeof h, "\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\nContent-Length: ");
    sdec(h, sizeof h, wlen(body)); scat(h, sizeof h, "\r\n\r\n");
    write_all(fd, h, wlen(h)); write_all(fd, body, wlen(body));
}

static const char ASLEEP_PAGE[] =
"<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'><title>PS4 Cast</title>"
"<style>body{font:16px -apple-system,system-ui,sans-serif;background:#0b1022;color:#e6ecff;display:grid;place-items:center;min-height:90vh;margin:0}"
"div{max-width:22rem;text-align:center}button{font:700 17px inherit;padding:.9rem 1.6rem;border:0;border-radius:12px;background:#5b8cff;color:#fff;margin-top:1rem}"
"p{color:#9aa4c8}</style><div><h2>PS4 Cast is closed</h2><p>Open it now, or just cast something - it opens by itself.</p>"
"<button onclick=\"this.textContent='Opening...';fetch('/wake',{method:'POST'}).then(function(){setTimeout(function(){location.reload()},9000)})\">Open PS4 Cast</button></div>";

static int is_cast_path(const char *p) {
    return starts(p, "/play") || starts(p, "/avplay") || starts(p, "/cast") || starts(p, "/chan") ||
           starts(p, "/queue") || starts(p, "/wake");
}

void waker_on_readable(void) {
    if (g_fd < 0) return;
    int fd = accept(g_fd, NULL, NULL);
    if (fd < 0) return;
    struct timeval tmo = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof tmo);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof tmo);
    static char req[12288];
    int n = 0, hdrEnd = -1;
    while (n < (int)sizeof req - 1) {
        int r = (int)read(fd, req + n, sizeof req - 1 - n);
        if (r <= 0) break;
        n += r; req[n] = 0;
        const char *e = ifind(req, n, "\r\n\r\n");
        if (e) {
            hdrEnd = (int)(e - req) + 4;
            const char *cl = ifind(req, hdrEnd, "\ncontent-length:");
            long want = 0;
            if (cl) { cl += 16; while (*cl == ' ') cl++; while (*cl >= '0' && *cl <= '9') want = want * 10 + (*cl++ - '0'); }
            if (n - hdrEnd >= want || want > (long)sizeof g_reqBody) break;
        }
    }
    if (hdrEnd < 0) { close(fd); return; }
    int post = starts(req, "POST ");
    const char *p = req + (post ? 5 : starts(req, "GET ") ? 4 : 0);
    char path[256]; int k = 0;
    while (p[k] && p[k] != ' ' && k < (int)sizeof path - 1) { path[k] = p[k]; k++; }
    path[k] = 0;

    if (!post && (starts(path, "/status"))) {
        respond(fd, "200 OK", "application/json",
                "{\"ver\":\"asleep\",\"status\":\"PS4 Cast is closed - casting opens it\",\"active\":0,\"paused\":0,"
                "\"waker\":1,\"diag\":\"\",\"chan_n\":0}");
    } else if (!post && (path[0] == '/' && (path[1] == 0 || path[1] == '?' || starts(path, "/index")))) {
        respond(fd, "200 OK", "text/html; charset=utf-8", ASLEEP_PAGE);
    } else if (post && starts(path, "/waker/release")) {
        respond(fd, "200 OK", "text/plain", "released");
        close(fd); release_port(HOLDOFF_SEC); return;
    } else if (post && is_cast_path(path)) {
        // Keep the request for the app, answer now, then open the app.
        int bl = n - hdrEnd; if (bl > (int)sizeof g_reqBody) bl = sizeof g_reqBody;
        memcpy(g_reqBody, req + hdrEnd, bl); g_reqBodyLen = bl;
        int pl = wlen(path); if (pl > (int)sizeof g_reqPath - 1) pl = sizeof g_reqPath - 1;
        memcpy(g_reqPath, path, pl); g_reqPath[pl] = 0;
        g_reqTok[0] = 0;
        const char *t = ifind(req, hdrEnd, "\nx-ps4cast-token:");
        if (t) { t += 17; while (*t == ' ') t++; int j = 0; while (t[j] > ' ' && j < (int)sizeof g_reqTok - 1) { g_reqTok[j] = t[j]; j++; } g_reqTok[j] = 0; }
        char st[128];
        int wakeOnly = starts(path, "/wake");
        respond(fd, "200 OK", "application/json", "{\"ok\":true,\"waking\":true}");
        close(fd);
        release_port(HOLDOFF_SEC);
        if (g_notify) g_notify(222, "Opening PS4 Cast...");
        if (waker_launch(st, sizeof st) == 0 && !wakeOnly) { g_pending = 1; g_pendingUntil = wnow() + REPLAY_SEC; }
        return;
    } else {
        respond(fd, "503 Service Unavailable", "text/plain", "PS4 Cast is closed - cast a video to open it");
    }
    close(fd);
}

// Replay the kept request to the launched app once its httpd answers.
static void replay(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    struct timeval tmo = { 3, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof tmo);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof tmo);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_len = sizeof a; a.sin_family = AF_INET; a.sin_port = be16(WAKE_PORT);
    a.sin_addr.s_addr = 0x0100007f;                                 // 127.0.0.1
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); return; }   // not up yet
    char h[512] = "POST "; scat(h, sizeof h, g_reqPath);
    scat(h, sizeof h, " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nConnection: close\r\n");
    if (g_reqTok[0]) { scat(h, sizeof h, "X-PS4Cast-Token: "); scat(h, sizeof h, g_reqTok); scat(h, sizeof h, "\r\n"); }
    scat(h, sizeof h, "Content-Length: "); sdec(h, sizeof h, g_reqBodyLen); scat(h, sizeof h, "\r\n\r\n");
    if (write_all(s, h, wlen(h)) == 0 && write_all(s, g_reqBody, g_reqBodyLen) == 0) {
        char r[64]; int got = (int)read(s, r, sizeof r - 1);
        if (got > 12 && r[9] == '2') g_pending = 0;                  // delivered (HTTP 2xx)
    }
    close(s);
}

void waker_setup(int (*notify)(int, const char *), int agentUid) {
    g_notify = notify; g_agentUid = agentUid;
    g_holdoffUntil = 0; g_fd = -1; g_pending = 0;
    try_bind();
}
int waker_fd(void) { return g_fd; }

void waker_tick(void) {
    long now = wnow();
    if (g_pending) {
        if (now > g_pendingUntil) g_pending = 0;      // app never answered; give up quietly
        else { wsleep(300); replay(); }
        return;
    }
    if (g_fd < 0 && now >= g_holdoffUntil) try_bind();   // free => the app is closed: hold it
}
