// PS4 Cast — homebrew media casting receiver.
//   * brings up the framebuffer + network
//   * shows a lobby screen with the console's cast URL
//   * runs an HTTP control server (phone web UI posts a video URL)
//   * plays the URL fullscreen via ffmpeg demux/audio plus hardware H.264 decode
#include <stdio.h>
#include <string.h>

#include "gfx.h"
#include "ui.h"
#include "aseg.h"
#include "qr.h"

#ifndef BOOT_MINIMAL
#include "netutil.h"
#include "netmon.h"
#include "httpd.h"
#include "player.h"
#include "httpsrc.h"
#include "ssdp.h"
#include "pad_diag.h"
#include "sys_diag.h"
#include "vdec_hw.h"
#include "notify.h"
#include "audio.h"
#include "watchdog.h"
#include "subtitle.h"
#include "epg.h"
#include "wallclock.h"
#include "logo.h"
#include "httpd_channels.h"
#endif

#ifndef BOOT_MINIMAL
#include <orbis/Pad.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#endif

#include <signal.h>
#include <unistd.h>   // _exit
#ifndef SIGILL
#define SIGILL  4
#endif
#ifndef SIGTRAP
#define SIGTRAP 5
#endif
#ifndef SIGABRT
#define SIGABRT 6
#endif
#ifndef SIGFPE
#define SIGFPE  8
#endif
#ifndef SIGBUS
#define SIGBUS  10
#endif
#ifndef SIGSEGV
#define SIGSEGV 11
#endif
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGINT
#define SIGINT 2
#endif
#ifndef SIGQUIT
#define SIGQUIT 3
#endif
#ifndef SIGTERM
#define SIGTERM 15
#endif

// A fatal fault on ANY thread (decode/present/audio/http) should fully CLOSE the
// app, not leave it half-alive and suspended (the rotating-circle hang). We catch
// the fatal signals process-wide and _exit immediately so the system reaps it
// cleanly. BUT _exit hides the fault from the klog/coredump — so first record the
// signal + fault address to /data (read back via GET /crashlog) so we can still
// diagnose WHAT crashed. Runs on an alt-stack so it works even on stack overflow.
#ifndef SA_SIGINFO
#define SA_SIGINFO 0x0040
#endif
#ifndef SA_ONSTACK
#define SA_ONSTACK 0x0001
#endif
extern int sigaltstack(const stack_t *, stack_t *);

// Persist a one-line crash/hang note to /data (read back via GET /crashlog).
// Uses raw syscalls so it's safe from a signal handler.
// APPEND crash/hang notes (bounded) instead of overwriting a single line. A
// single truncated file meant every new fault destroyed the evidence of the
// previous one, so intermittent crashes were impossible to correlate. Keeps the
// file under CRASHLOG_MAX by restarting it when it grows too large, so /data
// can't fill up. Uses raw syscalls: safe from a signal handler.
#define CRASHLOG_PATH "/data/ps4cast_crash.log"
#define CRASHLOG_MAX  4096
static void persist_crash(const char *buf, int n) {
    // O_APPEND=0x0008; drop back to truncate if the file has grown past the cap.
    int trunc = 0;
    int rd = sceKernelOpen(CRASHLOG_PATH, 0 /*O_RDONLY*/, 0);
    if (rd >= 0) {
        char probe[CRASHLOG_MAX + 1];
        int got = (int)sceKernelRead(rd, probe, sizeof(probe));
        sceKernelClose(rd);
        if (got >= CRASHLOG_MAX) trunc = 1;
    }
    int flags = 0x0201 /*WRONLY|CREAT*/ | (trunc ? 0x0400 /*TRUNC*/ : 0x0008 /*APPEND*/);
    int fd = sceKernelOpen(CRASHLOG_PATH, flags, 0666);
    if (fd >= 0) { sceKernelWrite(fd, buf, (size_t)n); sceKernelClose(fd); }
}

static void fatal_signal(int sig, struct __siginfo *info, void *uap) {
    (void)uap;
    char b[160];
    unsigned long a = info ? (unsigned long)info->si_addr : 0;
    int n = snprintf(b, sizeof(b), "CRASH v" APP_VER " sig=%d addr=0x%lx up=%llus\n", sig, a,
                     (unsigned long long)(sceKernelGetProcessTime() / 1000000ULL));
    persist_crash(b, n);
    gfx_emergency_release();   // release display/GPU so the exit is reclaimable, not unkillable
    _exit(0);
}
static void install_fatal_handlers(void) {
    static char altstk[64 * 1024];           // alt-stack so the handler runs on stack overflow
    stack_t ss; memset(&ss, 0, sizeof(ss));
    ss.ss_sp = altstk; ss.ss_size = sizeof(altstk); ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.__sa_handler.__sa_sigaction = fatal_signal;   // toolchain's sa_sigaction macro is broken
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sigs[10] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP,
                     SIGHUP, SIGINT, SIGQUIT, SIGTERM };
    for (int i = 0; i < 10; i++) sigaction(sigs[i], &sa, NULL);
}

// ---- freeze watchdog ------------------------------------------------------
// fatal_signal handles CATCHABLE faults (a thread SIGSEGVs -> whole app exits ->
// reopen). But a DEADLOCK (a worker died holding a mutex the main loop then waits
// on) or a GPU HANG (gfx_present's flip-wait never returns) raises NO signal —
// the app just freezes and the only recovery is a hard console reboot. The main
// loop stamps a heartbeat each frame; this independent thread force-exits if the
// heartbeat goes stale, turning an indefinite freeze into an auto clean-close.
static volatile uint64_t g_heartbeat = 0;
// Set while a known-slow main-thread operation is running (a stop+open run
// synchronously: tearing down the old pipeline + opening/probing the new stream
// — esp. switching off a 1080i software/deinterlace channel). The watchdog grants
// a longer grace then, so a slow-but-progressing channel switch isn't killed as a
// freeze (CE-34878). Normally opens run on the player's opener worker instead.
static volatile int g_wdBusy = 0;
// Names the blocking operation currently in flight (e.g. "dns"), so a HANG line
// says WHERE it blocked instead of only which stage. Set it around unabortable
// syscalls; clear it after. Cheap: a pointer store to a static string literal.
static const char *volatile g_wdNote = "";
// The main (render-loop) thread. watchdog_kick() only counts from here: the
// heartbeat means "the main loop is alive", so letting the read-ahead / audio
// threads refresh it would keep a frozen main loop looking healthy forever.
static OrbisPthread g_mainTh = NULL;
// The player's opener worker (player_ff.c) now runs every stop+open, so the main
// loop never blocks on one and keeps the strict 15s grace. The worker gets its
// OWN progress beat instead: >0 while it executes a request, refreshed by the
// kicks the network/probe code already makes (watchdog_kick routes them here
// when they come from that thread). An open that makes no progress for 35s --
// the same grace a switch had when it blocked the main loop -- fail-closes as
// OPENHANG. Anything bounded (8s DNS, budgeted fetches) is merely waited out
// while the UI stays live and newer requests queue behind it.
static volatile uint64_t g_openBeat = 0;
static OrbisPthread g_openTh = NULL;
static const char *volatile g_wdOpenNote = "";
static void *watchdog_main(void *arg) {
    (void)arg;
    for (;;) {
        sceKernelUsleep(2 * 1000 * 1000);                 // poll every 2s
        uint64_t hb = g_heartbeat;
        if (hb == 0) continue;                            // main loop not running yet
        uint64_t now = sceKernelGetProcessTime();
        // A blocked hardware decode does NOT stall the main loop (the heartbeat
        // keeps ticking), so the stale-heartbeat check below cannot see it. Check
        // it explicitly: sceVideodec2Decode is synchronous and unabortable, so the
        // only safe response to a GPU/driver hang is to fail-close the whole
        // process — never abandon the worker or tear the decoder down in place.
        uint64_t hwStuck = vdec_hw_inflight_us();
        if (hwStuck > 10ULL * 1000 * 1000) {
            gfx_emergency_release();
            char hb2[128];
            int hn = snprintf(hb2, sizeof(hb2),
                              "HWHANG v" APP_VER " sceVideodec2Decode blocked %llums\n",
                              (unsigned long long)(hwStuck / 1000));
            persist_crash(hb2, hn);
            _exit(0);
        }
        // A wedged opener (no progress for 35s) would leave every later cast and
        // Stop queued behind it forever while the lobby looks healthy: close
        // cleanly so the user can relaunch, naming where it blocked.
        uint64_t ob = g_openBeat;
        if (ob && now > ob && (now - ob) > 35ULL * 1000 * 1000) {
            gfx_emergency_release();
            char ob2[128];
            const char *stg = "?"; player_stage(&stg);
            const char *nte = (const char *)g_wdOpenNote;
            int on = snprintf(ob2, sizeof(ob2), "OPENHANG v" APP_VER " stale=%llums stage=%s at=%s\n",
                              (unsigned long long)((now - ob) / 1000), stg ? stg : "?",
                              (nte && *nte) ? nte : "-");
            persist_crash(ob2, on);
            _exit(0);
        }
        uint64_t lim = g_wdBusy ? 35ULL * 1000 * 1000     // mid channel-switch: generous
                                : 15ULL * 1000 * 1000;    // normal: ~15s with zero progress = frozen
        if (now > hb && (now - hb) > lim) {
            // Release the display/GPU FIRST so the exit is reclaimable (not
            // unkillable) — do this before the crash-log write, which could
            // itself stall on a frozen /data mount and gate the recovery.
            gfx_emergency_release();
            char b[128];
            const char *stg = "?"; player_stage(&stg);
            const char *nte = (const char *)g_wdNote;
            int n = snprintf(b, sizeof(b), "HANG v" APP_VER " stale=%llums up=%llus stage=%s at=%s\n",
                             (unsigned long long)((now - hb) / 1000),
                             (unsigned long long)(now / 1000000ULL), stg ? stg : "?",
                             (nte && *nte) ? nte : "-");
            persist_crash(b, n);                          // record the hang for /crashlog
            _exit(0);                                     // force full exit; user just reopens
        }
    }
    return NULL;
}

// Pet the freeze watchdog from a long, legitimately-progressing blocking call on
// the main thread (e.g. the demux probe of a synchronous channel switch),
// so a slow-but-alive stream switch isn't mistaken for a freeze and killed
// (that was the CE-34878 on channel switching). Only kicks once the loop is
// running; safe to call from anywhere.
// Only the MAIN thread's marker is meaningful: the watchdog fires on main-loop
// staleness, so at= must describe where the MAIN thread is blocked. This is a
// single global and aseg/hls/httpsrc all run on worker threads too -- a worker
// setting "dns"/"tls" clobbered main's marker, and its restore wrote back the
// WORKER's saved value. That made at= report a thread other than the stuck one.
// Same rule as watchdog_kick(): calls from workers are ignored -- except the
// opener worker's, which get their own marker for the OPENHANG line.
const char *watchdog_note(const char *w) {
    OrbisPthread self = scePthreadSelf();
    if (g_mainTh && self != g_mainTh) {
        if (!g_openBeat || self != g_openTh) return "";
        const char *po = (const char *)g_wdOpenNote;
        g_wdOpenNote = w ? w : "";
        return po;
    }
    const char *p = (const char *)g_wdNote;
    g_wdNote = w ? w : "";
    return p;
}

void watchdog_kick(void) {
    if (!g_heartbeat) return;
    OrbisPthread self = scePthreadSelf();
    if (g_mainTh && self != g_mainTh) {
        // Worker thread: not our liveness to vouch for. The opener's kicks are
        // its own progress beat (a probe read, a DNS try, a fetch hop).
        if (g_openBeat && self == g_openTh) g_openBeat = sceKernelGetProcessTime();
        return;
    }
    g_heartbeat = sceKernelGetProcessTime();
}

// The opener worker brackets every request with this (player_ff.c). Only that
// thread writes g_openBeat, so a kick can never revive a finished beat.
void watchdog_open_job(int on) {
    if (on) {
        g_openTh = scePthreadSelf();
        g_wdOpenNote = "";
        g_openBeat = sceKernelGetProcessTime();
    } else {
        g_openBeat = 0;
    }
}

// Set(1) only where the MAIN thread itself blocks on a switch now: the
// synchronous fallback when the opener worker could not start, and the
// teardown at exit. The main loop clears it (0) the moment it resumes, so the
// longer grace covers exactly the blocking switch and nothing more. Calls from
// other threads are ignored: refreshing the heartbeat from a worker would keep a
// frozen main loop looking healthy.
void watchdog_set_busy(int on) {
    if (g_mainTh && scePthreadSelf() != g_mainTh) return;
    g_wdBusy = on ? 1 : 0;
    if (on && g_heartbeat) g_heartbeat = sceKernelGetProcessTime();
}

#define FB_W 1920
#define FB_H 1080
#define PORT 8080

// Modern palette (shared with the web UI). Anti-aliased rounded panels, vector
// icons and gradients carry the polish; see tools/uipreview.c for a desktop
// renderer used to design these screens.
static const GfxColor BG_TOP = { 0x12, 0x18, 0x30 };
static const GfxColor BG_BOT = { 0x06, 0x09, 0x13 };
static const GfxColor BG     = { 0x06, 0x09, 0x13 };   // init clears
static const GfxColor SURF   = { 0x18, 0x20, 0x3a };
static const GfxColor SURF2  = { 0x22, 0x2c, 0x4e };
static const GfxColor HAIR   = { 0x8a, 0x99, 0xd8 };
static const GfxColor ACCENT = { 0x5b, 0x8c, 0xff };
static const GfxColor ACC_LT = { 0x9d, 0xb8, 0xff };
static const GfxColor LIVE   = { 0x2e, 0xe6, 0xa6 };
static const GfxColor WARN   = { 0xff, 0xc4, 0x4a };
static const GfxColor TXT    = { 0xf3, 0xf6, 0xff };
static const GfxColor MUT    = { 0x9a, 0xa4, 0xc8 };
static const GfxColor FAINT  = { 0x6b, 0x73, 0x98 };
static const GfxColor INK    = { 0x07, 0x0a, 0x14 };
static const GfxColor PAPER  = { 0xf4, 0xf7, 0xff };
// Kept for the (compiled-out) BOOT_MINIMAL diagnostic path.
static const GfxColor WHITE  = { 0xf3, 0xf6, 0xff };

typedef enum { HOME_CAST = 0, HOME_IPTV = 1 } HomeMode;
typedef enum { PLAYBACK_CAST = 0, PLAYBACK_IPTV = 1 } PlaybackOrigin;

#ifndef BOOT_MINIMAL
#define HOME_MODE_PATH "/data/ps4cast_home_mode"
static HomeMode home_mode_load(void) {
    char c = '0';
    int fd = sceKernelOpen(HOME_MODE_PATH, 0, 0);
    if (fd >= 0) { sceKernelRead(fd, &c, 1); sceKernelClose(fd); }
    return c == '1' ? HOME_IPTV : HOME_CAST;
}
static void home_mode_save(HomeMode mode) {
    char c = mode == HOME_IPTV ? '1' : '0';
    int fd = sceKernelOpen(HOME_MODE_PATH, 0x0201 | 0x0400 /*WRONLY|CREAT|TRUNC*/, 0666);
    if (fd >= 0) { sceKernelWrite(fd, &c, 1); sceKernelClose(fd); }
}
#endif

static void fmt_time(double sec, char *out, int cap) {
    if (sec < 0) sec = 0;
    int s = (int)(sec + 0.5);
    int h = s / 3600;
    int m = (s / 60) % 60;
    s %= 60;
    if (h > 0) snprintf(out, cap, "%d:%02d:%02d", h, m, s);
    else snprintf(out, cap, "%d:%02d", m, s);
}

// last path segment of a URL/path (HUD title), without query/fragment
static void basename_of(const char *url, char *out, int cap) {
    const char *q = url; while (*q && *q != '?' && *q != '#') q++;
    const char *slash = q;
    while (slash > url && slash[-1] != '/') slash--;
    int n = (int)(q - slash);
    if (n <= 0 || n >= cap) { strncpy(out, "Now playing", cap - 1); out[cap - 1] = '\0'; return; }
    memcpy(out, slash, n); out[n] = '\0';
}

// ---- modern UI helpers (mirrored in tools/uipreview.c) -------------------
static void gtext(Gfx *g, int x, int y, const char *s, int sc, GfxColor c, int tr) {
    if (sc >= 4) gfx_text_tr(g, x + 2, y + 2, s, sc, INK, tr);
    gfx_text_tr(g, x, y, s, sc, c, tr);
}
// Always-shadowed text: legible directly over video with no panel behind it
// (a cheap drop shadow instead of a translucent backing blend).
static void stext(Gfx *g, int x, int y, const char *s, int sc, GfxColor c) {
    gfx_text(g, x + 2, y + 2, s, sc, INK);
    gfx_text(g, x, y, s, sc, c);
}
static void ctext(Gfx *g, int cy, const char *s, int sc, GfxColor c, int tr) {
    int w = gfx_text_tr_w(s, sc, tr);
    gtext(g, (g->width - w) / 2, cy, s, sc, c, tr);
}
static void panel(Gfx *g, int x, int y, int w, int h, int r, GfxColor c, int a) {
    gfx_round_a(g, x, y, w, h, r, c, a);
    gfx_rect_a(g, x + r, y, w - 2 * r, 1, HAIR, 36);   // top hairline highlight
}
static void icon_cast(Gfx *g, int cx, int cy, int box) {
    panel(g, cx - box / 2, cy - box / 2, box, box, box / 4, SURF2, 255);
    int s = (int)(box * 0.60f);
    int sw = s, sh = (int)(s * 0.64f);
    int sx = cx - sw / 2, sy = cy - (int)(s * 0.40f);
    int rr = (int)(s * 0.17f); int th = (int)(s * 0.11f); if (th < 2) th = 2;
    gfx_round(g, sx, sy, sw, sh, rr, ACC_LT);
    gfx_round(g, sx + th, sy + th, sw - 2 * th, sh - 2 * th, rr - 1, SURF2);
    int dx = sx, dy = sy + sh + (int)(s * 0.18f);
    gfx_circle(g, dx, dy, (int)(s * 0.08f) + 1, LIVE);
    gfx_arc(g, dx, dy, (int)(s * 0.24f), th, 1, ACCENT);
    gfx_arc(g, dx, dy, (int)(s * 0.42f), th, 1, ACCENT);
}

// The receiver and IPTV browser are presentation modes only. Networking stays
// live in both, so an incoming cast can always interrupt the home screen.
static void draw_home_tabs(Gfx *g, HomeMode mode, int channels) {
    int w = 610, h = 58, x = (g->width - w) / 2, y = 38, half = w / 2;
    panel(g, x, y, w, h, 8, SURF, 245);
    gfx_round(g, x + (mode == HOME_IPTV ? half : 0) + 4, y + 4,
              half - 8, h - 8, 6, ACCENT);
    const char *cast = "L1  Cast receiver";
    char tv[48]; snprintf(tv, sizeof(tv), "Live TV  %d  R1", channels);
    int c1 = x + (half - gfx_text_w(cast, 2)) / 2;
    int c2 = x + half + (half - gfx_text_w(tv, 2)) / 2;
    gfx_text(g, c1, y + 21, cast, 2, mode == HOME_CAST ? INK : MUT);
    gfx_text(g, c2, y + 21, tv, 2, mode == HOME_IPTV ? INK : MUT);
}
static void draw_qr_card(Gfx *g, const char *url, int cx, int top, int module) {
    int quiet = 3;
    int qpix = (QR_SIZE + quiet * 2) * module;
    int pad = 30;
    int card = qpix + pad * 2;
    int x0 = cx - card / 2;
    panel(g, x0, top, card, card, 26, PAPER, 255);
    QrCode qr;
    if (qr_make_url(url, &qr) != 0) return;
    int qx = x0 + pad + quiet * module, qy = top + pad + quiet * module;
    for (int yy = 0; yy < QR_SIZE; yy++)
        for (int xx = 0; xx < QR_SIZE; xx++)
            if (qr.m[yy][xx]) gfx_rect(g, qx + xx * module, qy + yy * module, module, module, INK);
}
// The phone-controls URL, exactly as it must be typed or scanned. ONE formatter
// for every screen that prints it: the Live TV empty state had its own copy
// without ?t=, and typing it got 401 whenever pairing was on.
static void control_url(char *out, int cap, const char *ip) {
    if (httpd_pairing_required() && httpd_token()[0])
        snprintf(out, cap, "http://%s:%d/?t=%s", ip, PORT, httpd_token());
    else
        snprintf(out, cap, "http://%s:%d", ip, PORT);
}

static void draw_lobby(Gfx *g, const char *ip, int net_ok) {
    gfx_vgrad(g, 0, 0, g->width, g->height, BG_TOP, BG_BOT);
    int W = g->width;

#ifdef BOOT_MINIMAL
    draw_home_tabs(g, HOME_CAST, 0);
#else
    draw_home_tabs(g, HOME_CAST, httpd_chan_count());
#endif

    // Compact receiver identity; the QR and ready state remain the primary task.
    int track = 0, ws = 6;
    const char *wm = "PS4 Cast";
    int ww = gfx_text_tr_w(wm, ws, track);
    int box = 82, group = box + 24 + ww, gx = (W - group) / 2, brandCy = 172;
    icon_cast(g, gx + box / 2, brandCy, box);
    gtext(g, gx + box + 26, brandCy - (ws * 8) / 2, wm, ws, TXT, track);
    ctext(g, 242, "Ready to receive", 3, LIVE, 0);

    if (net_ok) {
        char url[80];
        control_url(url, sizeof(url), ip);
        draw_qr_card(g, url, W / 2, 300, 9);
        int below = 300 + ((QR_SIZE + 6) * 9 + 60) + 34;
        ctext(g, below, "Scan to open phone controls", 3, MUT, 0);

        int uw = gfx_text_tr_w(url, 4, 0);
        int pw = uw + 64, ph = 58, px = (W - pw) / 2, py = below + 46;
        panel(g, px, py, pw, ph, 8, SURF2, 235);
        gfx_circle(g, px + 30, py + ph / 2, 6, LIVE);
        gtext(g, px + 52, py + (ph - 32) / 2, url, 4, TXT, 0);
        // The pairing token is only handed to an unauthenticated client (the
        // Chrome extension's auto-pair) while the owner holds this window open
        // from the couch; show it counting down where the hint line sits.
        int pairLeft = httpd_pairing_window_left();
        if (pairLeft > 0) {
            char pw2[80];
            snprintf(pw2, sizeof(pw2), "Pairing open  %ds  -  the Chrome extension can pair now", pairLeft);
            ctext(g, py + ph + 28, pw2, 2, LIVE, 0);
        } else {
            ctext(g, py + ph + 28, "Browser helper, direct link, or DLNA / UPnP", 2, FAINT, 0);
        }
    } else {
        ctext(g, 470, "Waiting for network", 5, TXT, 0);
        ctext(g, 560, "Connect the PS4 to Wi-Fi or LAN. PS4 Cast picks it up by itself.", 3, MUT, 0);
    }

    ctext(g, 1010, net_ok ? "L1 / R1  switch mode      Square  pair extension      Triangle  exit"
                          : "L1 / R1  switch mode        Triangle  exit", 2, MUT, 0);
}

#ifndef BOOT_MINIMAL
typedef struct {
    int handles[8];
    int type[8];
    int index[8];
    int count;
    uint32_t prev[8];
    uint32_t down[8];
    int readRc[8];
    int connected[8];
    int infoRc[8];
    int connType[8];
    int deviceClass[8];
    uint8_t ext[8][16];
    uint8_t prevExt[8][16];
    int extChanged[8];
    int extRc[8];
    int ok;
} PadState;

// HDMI-CEC TV remotes are exposed on the SPECIAL pad port. Reads on that port
// can block, so it is owned exclusively by this worker; the render/HTTP threads
// only consume atomically-published button state.
static volatile uint32_t g_remotePressed;
static volatile uint32_t g_remoteDown;
static volatile int g_remoteStop;
static volatile int g_remoteHandle = -1;
static volatile int g_remoteReadRc = -999;
static volatile int g_remoteConnected;
static volatile int g_remoteIndex;

static int pad_init(PadState *p) {
    memset(p, 0, sizeof(*p));
    for (int i = 0; i < 8; i++) p->handles[i] = -1;

    scePadInit();

    int user = -1;
    OrbisUserServiceInitializeParams param;
    memset(&param, 0, sizeof(param));
    param.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    sceUserServiceInitialize(&param);
    sceUserServiceGetInitialUser(&user);
    if (user < 0) return -1;

    // Keep the render/control loop on standard pads only. Polling SPECIAL ports
    // and scePadReadStateExt here can block, leaving the HTTP server alive but
    // the main loop unable to consume casts.
    for (int type_i = 0; type_i < 1; type_i++) {
        int type = ORBIS_PAD_PORT_TYPE_STANDARD;
        for (int idx = 0; idx < 4 && p->count < 8; idx++) {
            int h = scePadOpen(user, type, idx, NULL);
            if (h >= 0) {
                int slot = p->count++;
                p->handles[slot] = h;
                p->type[slot] = type;
                p->index[slot] = idx;
            }
        }
    }
    p->ok = p->count > 0;
    char diag[240];
    snprintf(diag, sizeof(diag), "pad handles=%d", p->count);
    pad_diag_set(diag);
    return p->ok ? 0 : -2;
}

static uint32_t pad_poll(PadState *p) {
    if (!p->ok) return 0;
    uint32_t pressed = 0;
    for (int i = 0; i < p->count; i++) {
        OrbisPadData d;
        memset(&d, 0, sizeof(d));
        p->readRc[i] = scePadReadState(p->handles[i], &d);
        if (p->readRc[i] != 0)
            continue;
        p->connected[i] = d.connected;
        p->prev[i] = p->down[i];
        p->down[i] = d.buttons;
        OrbisPadInformation info;
        memset(&info, 0, sizeof(info));
        p->infoRc[i] = scePadGetControllerInformation(p->handles[i], &info);
        if (p->infoRc[i] == 0) {
            p->connType[i] = info.connectionType;
            p->deviceClass[i] = info.deviceClass;
        }
        p->extChanged[i] = memcmp(p->prevExt[i], d.ext, sizeof(d.ext)) != 0;
        memcpy(p->prevExt[i], d.ext, sizeof(d.ext));
        memcpy(p->ext[i], d.ext, sizeof(d.ext));
        p->extRc[i] = 0;
        uint32_t pbits = p->down[i] & ~p->prev[i];
        pressed |= pbits;
    }
    char diag[240];
    int n = snprintf(diag, sizeof(diag), "pad n=%d rem(i=%d h=%d r=%d c=%d b=%08x)",
                     p->count, g_remoteIndex, g_remoteHandle, g_remoteReadRc,
                     g_remoteConnected, g_remoteDown);
    for (int i = 0; i < p->count && n < (int)sizeof(diag) - 1; i++) {
        n += snprintf(diag + n, sizeof(diag) - n,
                      " [%d t=%d i=%d h=%d r=%d xr=%d c=%d b=%08x ct=%d dc=%d x=%02x%02x%02x%02x%s]",
                      i, p->type[i], p->index[i], p->handles[i], p->readRc[i],
                      p->extRc[i], p->connected[i], p->down[i], p->connType[i], p->deviceClass[i],
                      p->ext[i][0], p->ext[i][1], p->ext[i][2], p->ext[i][3],
                      p->extChanged[i] ? "*" : "");
    }
    pad_diag_set(diag);
    return pressed;
}

// Buttons currently HELD (pad_poll returns edges only). Used for continuous
// scrubbing: holding a seek button sweeps a preview position instead of firing
// one seek per press.
static uint32_t pad_held(PadState *p) {
    uint32_t m = 0;
    if (!p->ok) return 0;
    for (int i = 0; i < p->count; i++) if (p->readRc[i] == 0) m |= p->down[i];
    return m;
}

static void *remote_thread_main(void *arg) {
    (void)arg;
    int user = -1;
    int h = -1;
    int index = 0;
    uint32_t prev = 0;
    while (!g_remoteStop) {
        if (h < 0) {
            if (user < 0) sceUserServiceGetInitialUser(&user);
            if (user < 0) { sceKernelUsleep(1000 * 1000); continue; }
            g_remoteIndex = index;
            h = scePadOpen(user, ORBIS_PAD_PORT_TYPE_SPECIAL, index, NULL);
            g_remoteHandle = h;
            if (h < 0) {
                index = (index + 1) % 4;
                sceKernelUsleep(1000 * 1000);
                continue;
            }
            prev = 0;
        }

        OrbisPadData d;
        memset(&d, 0, sizeof(d));
        int rc = scePadReadStateExt(h, &d);
        g_remoteReadRc = rc;
        if (g_remoteStop) break;
        if (rc != 0) {
            scePadClose(h);
            h = -1; g_remoteHandle = -1; g_remoteConnected = 0;
            index = (index + 1) % 4;
            __sync_lock_test_and_set(&g_remoteDown, 0);
            sceKernelUsleep(500 * 1000);
            continue;
        }

        g_remoteConnected = d.connected ? 1 : 0;
        uint32_t down = d.connected ? d.buttons : 0;
        uint32_t edges = down & ~prev;
        prev = down;
        __sync_lock_test_and_set(&g_remoteDown, down);
        if (edges) __sync_fetch_and_or(&g_remotePressed, edges);
        sceKernelUsleep(16 * 1000);
    }
    if (h >= 0) scePadClose(h);
    g_remoteHandle = -1;
    return NULL;
}

// Live scrub preview: while a seek button is held the HUD shows this target and
// NO seek is issued; the seek is committed once on release. Repeatedly seeking
// while held would flush + refetch the network buffer on every step.
static int    g_scrubActive = 0;
static double g_scrubTarget = 0;

// ---- shared track cycling (L3/R3 and the Options menu use the same path) ----
static void cycle_subtitles(void) {
    SubTrack st[SUB_MAX_TRACKS];
    int scur = -1, sn = sub_tracks(st, SUB_MAX_TRACKS, &scur);
    if (sn <= 0) { notify("No subtitles for this video (add a file from the web controls)"); return; }
    int k = -1;
    for (int i = 0; i < sn; i++) if (st[i].id == scur) k = i;
    k++;                                   // -1 (off) -> 0 -> ... -> sn (off)
    if (k >= sn) { sub_select(-1); notify("Subtitles off"); }
    else if (sub_select(st[k].id) == 0) notify("Subtitles: %s", st[k].label);
}
static void cycle_audio(void) {
    PlayerAudioTrack at[PLAYER_MAX_AUDIO];
    int acur = -1, an = player_audio_tracks(at, PLAYER_MAX_AUDIO, &acur);
    if (an < 2) { notify("This video has a single audio track"); return; }
    int k = 0;
    for (int i = 0; i < an; i++) if (at[i].id == acur) k = i;
    k = (k + 1) % an;
    if (player_select_audio(at[k].id) == 0) notify("Audio: %s", at[k].label);
}

// ---- Options menu (Options button during playback) ---------------------------
// One place for the settings that otherwise mean memorising L3/R3/touchpad.
// Drawn only while open, so it costs nothing during normal playback.
enum { MI_AUDIO, MI_SUBS, MI_AVSYNC, MI_STATS, MI_HW, MI_COUNT };
static int g_menuOpen = 0, g_menuSel = 0;

static void draw_options_menu(Gfx *g, int statsOn) {
    char va[80], vs[80], vv[24];
    PlayerAudioTrack at[PLAYER_MAX_AUDIO];
    int acur = -1, an = player_audio_tracks(at, PLAYER_MAX_AUDIO, &acur);
    snprintf(va, sizeof(va), "%s", an < 2 ? "Only one" : "Default");
    for (int i = 0; i < an; i++) if (at[i].id == acur) snprintf(va, sizeof(va), "%.32s  %d/%d", at[i].label, i + 1, an);
    SubTrack st[SUB_MAX_TRACKS];
    int scur = -1, sn = sub_tracks(st, SUB_MAX_TRACKS, &scur);
    snprintf(vs, sizeof(vs), "%s", sn <= 0 ? "None" : "Off");
    for (int i = 0; i < sn; i++) if (st[i].id == scur) snprintf(vs, sizeof(vs), "%.36s", st[i].label);
    snprintf(vv, sizeof(vv), "%+d ms", player_get_avsync());
    UiMenuRow rows[MI_COUNT] = {
        [MI_AUDIO]  = { "Audio", va, an >= 2 },
        [MI_SUBS]   = { "Subtitles", vs, sn > 0 },
        [MI_AVSYNC] = { "A/V sync", vv, 1 },
        [MI_STATS]  = { "Stream stats", statsOn ? "On" : "Off", 1 },
        [MI_HW]     = { "Hardware decode", player_hw_enabled() ? "On" : "Off", 1 },
    };
    ui_menu(g, "Options", rows, MI_COUNT, g_menuSel);
}

// Handle a button press while the menu is open. Returns the presses it consumed.
static uint32_t options_menu_input(uint32_t pressed, int *statsOn) {
    if (pressed & ORBIS_PAD_BUTTON_UP)   g_menuSel = (g_menuSel + MI_COUNT - 1) % MI_COUNT;
    if (pressed & ORBIS_PAD_BUTTON_DOWN) g_menuSel = (g_menuSel + 1) % MI_COUNT;
    int dir = (pressed & (ORBIS_PAD_BUTTON_RIGHT | ORBIS_PAD_BUTTON_CROSS)) ? 1 :
              (pressed & ORBIS_PAD_BUTTON_LEFT) ? -1 : 0;
    if (dir) switch (g_menuSel) {
        case MI_AUDIO:  cycle_audio(); break;
        case MI_SUBS:   cycle_subtitles(); break;
        case MI_AVSYNC: player_set_avsync(player_get_avsync() + dir * 50); httpd_settings_changed(); break;
        case MI_STATS:  *statsOn = !*statsOn; break;
        case MI_HW:     player_set_hw(!player_hw_enabled());
                        notify(player_hw_enabled() ? "Hardware decode on (next video)" : "Software decode (next video)"); break;
    }
    if (pressed & (ORBIS_PAD_BUTTON_CIRCLE | ORBIS_PAD_BUTTON_OPTIONS)) g_menuOpen = 0;
    return pressed;                         // everything is the menu's while it is open
}

// ---- playback error card ------------------------------------------------------
// The player has always produced a specific message (expired link, 404, DRM...),
// but the TV only flashed a toast. Keep it on screen with the two useful actions.
static void draw_error_card(Gfx *g) {
    const char *msg = player_error_message();
    if (!msg || !msg[0]) return;
    UiHint acts[] = { { UI_CROSS, "Try again" }, { UI_CIRCLE, "Dismiss" } };
    ui_error_card(g, "Can't play this", msg, acts, 2);
}

static void draw_hud(Gfx *g, PlaybackOrigin origin) {
    double cur = 0, dur = 0;
    player_progress(&cur, &dur);
    if (g_scrubActive) cur = g_scrubTarget;   // preview the position being scrubbed to
    int paused = player_is_paused();

    // Netflix-style: no panel/scrim blend — just shadowed text and a thin
    // scrubber laid directly over the video, so it's nearly free to draw.
    int W = g->width;
    int barX = 80, barW = W - 160, barH = 6, barY = g->height - 78;

    // title + status (bottom-left, above the scrubber). Bigger + brighter than
    // before so the status/time read cleanly from the couch.
    char title[160];
    if (origin == PLAYBACK_IPTV && httpd_chan_current() >= 0)
        httpd_chan_get(httpd_chan_current(), title, sizeof(title), NULL, 0);
    else
        basename_of(httpd_last_push(), title, sizeof(title));
    stext(g, barX, barY - 92, title, 4, TXT);
    const char *state = paused ? "Paused" : (origin == PLAYBACK_IPTV ? "Live TV" : "Playing");
    gfx_circle(g, barX + 6, barY - 32, 6, paused ? WARN : LIVE);
    stext(g, barX + 24, barY - 44, state, 3, paused ? WARN : TXT);
    {   // Quality badge: shows adaptive streaming at work, and HW vs software decode.
        int vw = 0, vh = 0, vhw = 0;
        if (player_video_info(&vw, &vh, &vhw)) {
            char q[48];
            const char *tier = vh >= 2000 ? "4K" : vh >= 1000 ? "1080p" : vh >= 700 ? "720p" : vh >= 470 ? "480p" : NULL;
            if (tier) snprintf(q, sizeof(q), "%s  %s", tier, vhw ? "HW" : "SW");
            else snprintf(q, sizeof(q), "%dp  %s", vh, vhw ? "HW" : "SW");
            stext(g, barX + 24 + gfx_text_w(state, 3) + 32, barY - 44, q, 3, MUT);
        }
    }

    // Right column above the scrubber, bottom-up: the controls row, then the
    // subtitle and audio choices when the video has them. Button glyphs instead
    // of "L3"/"R3" text, at scale 3 so they read from the couch.
    int hintY = barY - 48, rightX = barX + barW;
    {
        UiHint ctl[5]; int nc = 0;
        ctl[nc++] = (UiHint){ UI_CROSS, paused ? "Play" : "Pause" };
        ctl[nc++] = (UiHint){ UI_CIRCLE, "Stop" };
        if (origin == PLAYBACK_IPTV) {
            ctl[nc++] = (UiHint){ UI_UPDOWN, "Channel" };
            ctl[nc++] = (UiHint){ UI_SQUARE, "Favourite" };
        } else {
            ctl[nc++] = (UiHint){ UI_R1, "Seek" };
            ctl[nc++] = (UiHint){ UI_SQUARE, "Restart" };
        }
        ctl[nc++] = (UiHint){ UI_OPTIONS, "More" };
        ui_hints(g, rightX, hintY, ctl, nc, 3, MUT, 2);
        hintY -= 48;
    }
    SubTrack stt[SUB_MAX_TRACKS];
    int scur = -1, sn = sub_tracks(stt, SUB_MAX_TRACKS, &scur);
    if (sn > 0) {
        const char *lab = "Off";
        for (int i = 0; i < sn; i++) if (stt[i].id == scur) lab = stt[i].label;
        char sl[96]; snprintf(sl, sizeof(sl), "Subtitles: %.60s", lab);
        ui_hint(g, rightX - ui_hint_w(UI_L3, sl, 3), hintY, UI_L3, sl, 3, MUT);
        hintY -= 48;
    }
    PlayerAudioTrack at[PLAYER_MAX_AUDIO];
    int acur = -1, an = player_audio_tracks(at, PLAYER_MAX_AUDIO, &acur);
    if (an >= 2) {
        int k = -1;
        for (int i = 0; i < an; i++) if (at[i].id == acur) k = i;
        char aud[110];
        if (k >= 0) snprintf(aud, sizeof(aud), "Audio: %.56s  %d/%d", at[k].label, k + 1, an);
        else snprintf(aud, sizeof(aud), "Audio: %d tracks", an);
        ui_hint(g, rightX - ui_hint_w(UI_R3, aud, 3), hintY, UI_R3, aud, 3, MUT);
    }

    if (dur > 0) {
        // seekable VOD: scrubber + times
        gfx_round(g, barX, barY, barW, barH, barH / 2, SURF2);
        float p = (float)(cur / dur); if (p < 0) p = 0; if (p > 1) p = 1;
        int fw = (int)(barW * p);
        if (fw > barH) gfx_round(g, barX, barY, fw, barH, barH / 2, ACCENT);
        gfx_circle(g, barX + fw, barY + barH / 2, 9, TXT);
        gfx_circle(g, barX + fw, barY + barH / 2, 4, ACCENT);
        char curS[24], durS[24];
        fmt_time(cur, curS, sizeof(curS));
        fmt_time(dur, durS, sizeof(durS));
        stext(g, barX, barY + 18, curS, 3, TXT);
        stext(g, barX + barW - gfx_text_w(durS, 3), barY + 18, durS, 3, MUT);
    } else if (!player_opening()) {   // mid-open dur is 0 for VOD too: no false LIVE tag
        // live stream: a thin static accent line + LIVE tag
        gfx_round(g, barX, barY, barW, barH, barH / 2, SURF2);
        gfx_round(g, barX, barY, barW, barH, barH / 2, ACCENT);
        stext(g, barX, barY + 18, "LIVE", 3, LIVE);
    }
}

static int chan_filtered_pos(int absolute) {
    int n = httpd_chan_filter_count();
    for (int i = 0; i < n; i++) if (httpd_chan_filter_abs(i) == absolute) return i;
    return -1;
}

static int chan_rail_for_abs(int absolute) {
    char grp[48]; httpd_chan_group(absolute, grp, sizeof(grp));
    if (!grp[0]) return 0;
    int n = httpd_chan_rail_count();
    for (int i = 2; i < n; i++) {
        char name[80]; httpd_chan_rail_name(i, name, sizeof(name));
        if (strcmp(name, grp) == 0) return i;
    }
    return 0;
}

// ---- Live TV home: one full-width bouquet/channel browser ----------------
// Cast reception remains active while this screen is open. Keeping the two
// products visually separate makes the current input semantics obvious.
// ---- programme guide (epg.c) on the TV -------------------------------------
// Cut s to fit maxW pixels at scale sc, ending in ".." when shortened.
static void clip_text(char *s, int cap, int maxW, int sc) {
    int len = (int)strlen(s), w = gfx_text_w(s, sc);
    if (w <= maxW) return;
    if (len > cap - 3) { len = cap - 3; while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80) len--; s[len] = '\0'; }
    int dots = gfx_text_w("..", sc);
    while (len > 0 && w > maxW - dots) {
        int cut = (int)((long)len * (maxW - dots) / (w > 0 ? w : 1));
        if (cut >= len) cut = len - 1;
        if (cut < 0) cut = 0;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;   // UTF-8 boundary
        len = cut;
        s[len] = '\0';
        w = gfx_text_w(s, sc);
    }
    while (len > 0 && s[len - 1] == ' ') s[--len] = '\0';
    s[len] = '.'; s[len + 1] = '.'; s[len + 2] = '\0';          // len <= cap - 3
}

// Now/next for channel `chan`; returns epg_now_next()'s bits.
static int chan_epg(int chan, EpgProgramme *on, EpgProgramme *nx) {
    int64_t now = wallclock_utc();
    return now ? epg_now_next(chan, now, on, nx) : 0;
}

static int prog_pct(const EpgProgramme *p) {
    int64_t now = wallclock_utc(), len = p->stop - p->start;
    if (len <= 0 || now <= p->start) return 0;
    if (now >= p->stop) return 100;
    return (int)((now - p->start) * 100 / len);
}

// "20:00-21:00  Title" (range = 1) or "21:00  Title".
static void prog_line(const EpgProgramme *p, int range, char *out, int cap) {
    char a[8], b[8];
    wallclock_hhmm(p->start, a, sizeof(a));
    wallclock_hhmm(p->stop, b, sizeof(b));
    if (range) snprintf(out, (size_t)cap, "%s-%s  %s", a, b, p->title);
    else snprintf(out, (size_t)cap, "%s  %s", a, p->title);
}

static void draw_prog_bar(Gfx *g, int x, int y, int w, int pct, GfxColor fill) {
    gfx_round(g, x, y, w, 6, 3, SURF2);
    int f = w * pct / 100;
    if (f > 6) gfx_round(g, x, y, f, 6, 3, fill);
}

static void draw_channel_home(Gfx *g, int sel, int railSel, int inChannels,
                              const char *ip, int net_ok) {
    gfx_vgrad(g, 0, 0, g->width, g->height, BG_TOP, BG_BOT);
    int W = g->width, H = g->height;
    draw_home_tabs(g, HOME_IPTV, httpd_chan_count());

    int lx = 150, lw = W - 300, ly = 200, rowH = 58;
    char rail[80]; httpd_chan_rail_name(railSel, rail, sizeof(rail));
    gfx_round(g, lx, 136, 6, 34, 3, ACCENT);
    gtext(g, lx + 20, 132, inChannels ? rail : "Bouquets", 5, TXT, 0);
    char sub[80];
    int n = inChannels ? httpd_chan_filter_count() : httpd_chan_rail_count();
    snprintf(sub, sizeof(sub), inChannels ? "%d channels" : "%d groups", n);
    gfx_text(g, lx + lw - gfx_text_w(sub, 2), 150, sub, 2, FAINT);
    gfx_rect_a(g, lx, 184, lw, 1, HAIR, 30);

    char ftMsg[160];
    int ftBusy = 0;
    httpd_freetv_status(ftMsg, sizeof(ftMsg), &ftBusy);
    if (httpd_chan_count() <= 0) {
        icon_cast(g, W / 2, 360, 90);
        ctext(g, 444, "No IPTV playlist loaded", 5, TXT, 0);
        ctext(g, 514, "Open the web controls and add an M3U playlist", 3, MUT, 0);
        if (net_ok) {
            char url[80]; control_url(url, sizeof(url), ip);
            ctext(g, 572, url, 3, ACC_LT, 0);
        }
        ctext(g, 660, ftBusy ? "Loading free channels..." :
                      "or press Square for free channels: Tunisia, documentaries and cartoons",
              3, ftBusy ? ACC_LT : TXT, 0);
        ctext(g, 706, "Arabic, English and French, from the iptv-org directory", 2, MUT, 0);
        if (!ftBusy && ftMsg[0]) ctext(g, 750, ftMsg, 2, WARN, 0);
        ctext(g, H - 52, "Square  free channels     L1 / R1  switch mode     Triangle  exit", 2, MUT, 0);
        return;
    }

    // With a guide, the highlighted channel gets an info strip under the list
    // (reserved while any guide is loaded, so the list never jumps).
    static EpgProgramme selOn, selNx;
    int selAbs = inChannels ? httpd_chan_filter_abs(sel) : -1;
    int guideUp = inChannels && epg_loaded();
    int selEpg = guideUp && selAbs >= 0 ? chan_epg(selAbs, &selOn, &selNx) : 0;
    int infoH = guideUp ? 150 : 0;
    int logos = inChannels && httpd_chan_has_logos();
    int rows = (H - ly - 112 - infoH) / rowH;
    int start = sel - rows / 2;
    if (start > n - rows) start = n - rows;
    if (start < 0) start = 0;
    int cur = httpd_chan_current();
    for (int r = 0; r < rows && start + r < n; r++) {
        int i = start + r, y = ly + r * rowH, on = (i == sel);
        if (on) gfx_round_a(g, lx, y, lw, rowH - 6, 8, ACCENT, 235);
        if (!inChannels) {
            char nm[80]; httpd_chan_rail_name(i, nm, sizeof(nm));
            gfx_text(g, lx + 24, y + (rowH - 6) / 2 - 12, nm, 3, on ? INK : TXT);
            gfx_text(g, lx + lw - 40, y + (rowH - 6) / 2 - 8, ">", 2, on ? INK : FAINT);
        } else {
            int abs = httpd_chan_filter_abs(i);
            if (abs < 0) continue;
            char nm[96]; httpd_chan_get(abs, nm, sizeof(nm), NULL, 0);
            static EpgProgramme rOn;
            int rEpg = chan_epg(abs, &rOn, NULL) & 1;
            // [number] [logo] name, then (with a guide) what is on now.
            int nameX = lx + 118;
            if (logos) { logo_draw(g, abs, lx + 104, y + 6, 76, rowH - 18); nameX = lx + 200; }
            int avail = lx + lw - 170 - nameX;
            int nameW = rEpg ? avail * 2 / 5 : avail;
            clip_text(nm, (int)sizeof(nm), nameW, 3);
            char num[12]; snprintf(num, sizeof(num), "%d", abs + 1);
            gfx_text(g, lx + 24, y + (rowH - 6) / 2 - 8, num, 2, on ? INK : FAINT);
            gfx_text(g, nameX, y + (rowH - 6) / 2 - 12, nm, 3, on ? INK : TXT);
            if (rEpg) {
                char pl[200];
                prog_line(&rOn, 0, pl, sizeof(pl));
                int px = nameX + nameW + 36;
                clip_text(pl, (int)sizeof(pl), lx + lw - 170 - px, 2);
                gfx_text(g, px, y + (rowH - 6) / 2 - 8, pl, 2, on ? INK : MUT);
            }
            if (httpd_chan_is_fav(abs)) gfx_text(g, lx + lw - 142, y + 17, "FAV", 2, on ? INK : WARN);
            if (abs == cur) {
                gfx_circle(g, lx + lw - 50, y + (rowH - 6) / 2, 6, on ? INK : LIVE);
                gfx_text(g, lx + lw - 36, y + 18, "LIVE", 1, on ? INK : LIVE);
            }
        }
    }
    if (n == 0) ctext(g, ly + 70, "No channels in this bouquet", 3, MUT, 0);

    if (guideUp && n > 0) {
        int iy = H - 112 - infoH + 14, ix = lx + 24, iw = lw - 48;
        gfx_rect_a(g, lx, iy - 10, lw, 1, HAIR, 30);
        char l[400];
        if (!selEpg) {
            gfx_text(g, ix, iy + 4, "No guide for this channel", 3, MUT);
        } else if (selEpg & 1) {
            prog_line(&selOn, 1, l, sizeof(l));
            clip_text(l, (int)sizeof(l), iw - 220, 3);
            gfx_text(g, ix, iy + 4, l, 3, TXT);
            draw_prog_bar(g, ix + iw - 200, iy + 16, 200, prog_pct(&selOn), ACCENT);
            if (selOn.desc[0] || selOn.sub[0]) {
                snprintf(l, sizeof(l), "%s%s%s", selOn.sub, selOn.sub[0] && selOn.desc[0] ? " - " : "", selOn.desc);
                clip_text(l, (int)sizeof(l), iw, 2);
                gfx_text(g, ix, iy + 48, l, 2, MUT);
            }
        } else {
            gfx_text(g, ix, iy + 4, "Nothing on air now", 3, MUT);
        }
        if (selEpg & 2) {
            char nl[300];
            prog_line(&selNx, 0, nl, sizeof(nl));
            snprintf(l, sizeof(l), "Next  %s", nl);
            clip_text(l, (int)sizeof(l), iw, 2);
            gfx_text(g, ix, iy + 84, l, 2, FAINT);
        }
    }

    if (!inChannels && (ftBusy || ftMsg[0]))
        ctext(g, H - 88, ftBusy ? "Loading free channels..." : ftMsg, 2, ftBusy ? ACC_LT : MUT, 0);
    ctext(g, H - 56, inChannels
        ? "Up/Down channel   Cross watch   Square favourite   Circle bouquets   L2/R2 bouquet"
        : "Up/Down bouquet   Cross open   Square add free channels   L1/R1 switch mode", 2, MUT, 0);
}

// The playback guide reuses the same filtered selection as the Live TV home.
// Browsing never tunes automatically; Cross is the single commit action.
static void draw_channel_guide(Gfx *g, int sel, int railSel) {
    int n = httpd_chan_filter_count();
    if (n <= 0) {
        int W = 800, H = 190, x = 56, y = (g->height - H) / 2;
        panel(g, x, y, W, H, 12, INK, 232);
        gtext(g, x + 34, y + 28, "Channel guide", 4, TXT, 0);
        gfx_text(g, x + 34, y + 92, "No channels in this bouquet", 3, MUT);
        gfx_text(g, x + 34, y + 146, "Left/Right bouquet   Circle close", 2, MUT);
        return;
    }
    int cur = httpd_chan_current();
    if (sel < 0) sel = 0;
    if (sel >= n) sel = n - 1;

    int K = 9, rowH = 70, headH = 76, footH = 56;
    int logos = httpd_chan_has_logos();
    int shown = n < K ? n : K;
    int W = 800, H = headH + shown * rowH + footH;
    int x = 56, y = (g->height - H) / 2;
    panel(g, x, y, W, H, 12, INK, 232);

    gfx_round(g, x + 28, y + 26, 6, 28, 3, ACCENT);
    gtext(g, x + 46, y + 22, "Channel guide", 4, TXT, 0);
    char cnt[24]; snprintf(cnt, sizeof(cnt), "%d", n);
    char rail[80]; httpd_chan_rail_name(railSel, rail, sizeof(rail));
    gfx_text(g, x + W - 28 - gfx_text_w(cnt, 2), y + 30, cnt, 2, FAINT);
    gfx_text(g, x + W - 60 - gfx_text_w(cnt, 2) - gfx_text_w(rail, 2), y + 30, rail, 2, ACC_LT);
    gfx_rect_a(g, x + 24, y + headH - 12, W - 48, 1, HAIR, 30);

    int start = sel - K / 2;
    if (start > n - K) start = n - K;
    if (start < 0) start = 0;

    for (int r = 0; r < K && start + r < n; r++) {
        int pos = start + r, idx = httpd_chan_filter_abs(pos), rowY = y + headH + r * rowH;
        if (idx < 0) continue;
        int rx = x + 18, rw = W - 36;
        int seld = (pos == sel);
        gfx_round_a(g, rx, rowY + 6, rw, rowH - 12, 8, seld ? ACCENT : SURF, seld ? 240 : 130);

        char name[96];
        httpd_chan_get(idx, name, sizeof(name), NULL, 0);
        int nameX = rx + 104;
        if (logos) { logo_draw(g, idx, rx + 92, rowY + 15, 64, rowH - 30); nameX = rx + 170; }
        clip_text(name, (int)sizeof(name), rx + rw - 110 - nameX, 3);

        char num[12]; snprintf(num, sizeof(num), "%d", idx + 1);
        GfxColor numc = seld ? INK : FAINT, nc = seld ? INK : TXT;
        static EpgProgramme gOn;
        int gEpg = chan_epg(idx, &gOn, NULL) & 1;
        gfx_text(g, rx + 26, rowY + rowH / 2 - 4, num, 2, numc);
        gfx_text(g, nameX, rowY + rowH / 2 - (gEpg ? 22 : 12), name, 3, nc);
        if (gEpg) {                                   // what is on, under the name
            char pl[200];
            prog_line(&gOn, 0, pl, sizeof(pl));
            clip_text(pl, (int)sizeof(pl), rx + rw - 110 - nameX, 2);
            gfx_text(g, nameX, rowY + rowH / 2 + 8, pl, 2, seld ? INK : MUT);
        }
        if (idx == cur) {
            int dx = rx + rw - 72;
            gfx_circle(g, dx, rowY + rowH / 2, 6, seld ? INK : LIVE);
            gfx_text(g, dx + 14, rowY + rowH / 2 - 8, "LIVE", 1, seld ? INK : LIVE);
        }
    }
    gfx_text(g, x + 28, y + H - 36,
             "Up/Down select   Left/Right bouquet   Cross watch   Circle close", 2, MUT);
}

static void draw_channel_banner(Gfx *g) {
    int cur = httpd_chan_current();
    if (cur < 0) return;
    char name[96], grp[48];
    if (!httpd_chan_get(cur, name, sizeof(name), NULL, 0)) return;
    httpd_chan_group(cur, grp, sizeof(grp));
    static EpgProgramme on, nx;
    int e = chan_epg(cur, &on, &nx);
    char logoUrl[8];
    int hasLogo = httpd_chan_meta(cur, NULL, 0, logoUrl, sizeof(logoUrl)) && logoUrl[0];
    int tx = hasLogo ? 48 + 136 : 48;                // the name starts after the logo box
    int x = 64, y = 64, w = (e ? 900 : 680) + (hasLogo ? 136 : 0), h = e ? 196 : 108;
    panel(g, x, y, w, h, 8, INK, 226);
    gfx_round(g, x + 24, y + 22, 6, h - 44, 3, ACCENT);
    if (hasLogo) logo_draw(g, cur, x + 48, y + 20, 120, 68);
    clip_text(name, (int)sizeof(name), w - tx - 152, 4);
    gfx_text(g, x + tx, y + 22, name, 4, TXT);
    gfx_text(g, x + tx, y + 72, grp[0] ? grp : "Live TV", 2, MUT);
    gfx_circle(g, x + w - 70, y + 50, 7, LIVE);
    gfx_text(g, x + w - 52, y + 42, "LIVE", 1, LIVE);
    if (e) {                                         // now + progress, then next
        char l[400];
        if (e & 1) {
            prog_line(&on, 1, l, sizeof(l));
            clip_text(l, (int)sizeof(l), w - 96 - 180, 3);
            gfx_text(g, x + 48, y + 108, l, 3, TXT);
            draw_prog_bar(g, x + w - 204, y + 120, 160, prog_pct(&on), ACCENT);
        }
        if (e & 2) {
            char nl[300];
            prog_line(&nx, 0, nl, sizeof(nl));
            snprintf(l, sizeof(l), "Next  %s", nl);
            clip_text(l, (int)sizeof(l), w - 96, 2);
            gfx_text(g, x + 48, y + (e & 1 ? 150 : 112), l, 2, MUT);
        }
    }
}

// Top-right stream telemetry, toggled by the touchpad. Plain shadowed text with
// NO panel/blend behind it — the cheapest possible overlay, can't affect decode.
static void draw_stats_overlay(Gfx *g, double netBps, int fps) {
    PlayerStats s; player_stats(&s);
    // GoldHEN-style corner counter: white text, top-right, no panel — but with a
    // subtle drop-shadow (stext draws a dark copy underneath) so it stays readable
    // over bright/white scenes. Tight line spacing. Right-aligned to one margin.
    int rh = 22, ry = 28, rx = g->width - 34;
    char b[128];
    #define STAT(...) do { snprintf(b, sizeof(b), __VA_ARGS__); \
        stext(g, rx - gfx_text_w(b, 2), ry, b, 2, WHITE); ry += rh; } while (0)
    STAT("%s %s", s.hw ? "HW" : "SW", s.codec);
    STAT("%dx%d  %d fps", s.w, s.h, fps);
    if (s.aheadSec > 0.1) STAT("buffer %d%%  +%.1fs", s.bufPct, s.aheadSec);
    else                  STAT("buffer %d%%", s.bufPct);
    if (netBps >= 1e6)      STAT("%.1f MB/s", netBps / 1e6);
    else if (netBps >= 1e3) STAT("%.0f KB/s", netBps / 1e3);
    else                    STAT("%.0f B/s", netBps);
    STAT("%s%s", s.hls ? (s.segDemux ? "HLS seg" : "HLS") : "HTTP", s.lan ? " LAN" : "");
    STAT("drops %ld", s.drops);
    #undef STAT
}
#endif

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    install_fatal_handlers();   // crash on any thread -> clean full close, not a suspended hang

    Gfx g;
    if (gfx_init(&g, FB_W, FB_H) != 0) {
        // Without a framebuffer we cannot show anything; bail.
        for (;;) {}
    }

    // Initialize every rotating scanout buffer before any partial overlay can
    // touch it. Leaving the third triple-buffer surface undefined can flash old
    // direct-memory contents during startup or the first playback transition.
    int bootFrameID = 0;
    for (int i = 0; i < GFX_BUFFER_COUNT; i++) {
        gfx_clear(&g, BG);
        gfx_present(&g, bootFrameID++);
    }

    // Start the freeze watchdog (auto-recovers a frozen app instead of a reboot).
    g_heartbeat = sceKernelGetProcessTime();
    OrbisPthread wd;
    g_mainTh = scePthreadSelf();
    aseg_init();      // before httpd/playback: the fetch lock must exist before any thread can race to create it
    scePthreadCreate(&wd, NULL, watchdog_main, NULL, "ps4cast_wd");

#ifdef BOOT_MINIMAL
    int frameID = bootFrameID;
    for (;;) {
        draw_lobby(&g, "0.0.0.0", 0);
        text_centered(&g, 735, "Minimal build: graphics only, no network, no player.", 3, MUTED);
        gfx_present(&g, frameID++);
    }
#else
    player_init();    // before httpd: the pipeline guard + aseg cancel check must exist before any caller thread
    // Settings, token, channels etc. load whether or not the network is up;
    // the main loop reads them every frame.
    httpd_init();
    // Network: bring up the web server and SSDP discovery (DLNA renderer)
    // now if there is an address, else as soon as one appears, and follow
    // address changes (netmon.c). The first poll is synchronous, so a normal
    // boot starts both before the first frame as it always did.
    netmon_start(PORT);
    epg_start();      // programme guide: waits for a network and a guide link itself
    logo_init();      // channel logos: fetched and decoded on their own thread
    char ip[32] = "";
    unsigned ipGen = ~0u;
    int net_ok = 0;

    char url[2048];
    int frameID = bootFrameID;
    int everDrew = 0;
    int running = 1;
    uint64_t hudUntil = 0;
    uint64_t channelBannerUntil = 0;  // compact feedback after trigger zapping
    int statsOn = 0;                  // touchpad-toggled stream stats overlay
    double netBps = 0;                // sampled download throughput (bytes/sec, smoothed)
    uint64_t rxT0 = 0, rxB0 = 0;      // throughput sampling anchor
    int fpsCount = 0, fpsVal = 0; uint64_t fpsT0 = 0;
    unsigned fpsSeenGen = player_present_generation();
    char lastUrl[1024] = "";          // resume: track the currently playing URL
    int resumePending = 0;            // resume: seek to saved position once dur known
    uint64_t resumeDeadline = 0, lastResumeSave = 0;
    int liveSource = 0;               // current source has no finite duration (live)
    int reconnecting = 0, reconnects = 0;   // auto-reconnect a dropped live stream
    uint64_t reconnectAt = 0, healthySince = 0;
    // What a reconnect replays: the dropped stream's own spec, options intact.
    // Not lastUrl -- httpd_last_push() is the bare media URL for /cast, so a
    // Referer/UA-gated CDN answered every retry with 403.
    char reconnectSpec[2048] = "";
    const int MAX_RECONNECT = 30;     // ~give up after this many attempts
    uint64_t noUserSince = 0;         // first time we saw NO valid signed-in user (debounce)
    uint64_t scrubStart = 0, scrubStep = 0;   // continuous-scrub timing
    int homeSel = 0, railSel = 0, inChannels = 0;  // home browser: bouquet level -> channel level
    int guideOpen = 0;
    HomeMode homeMode = home_mode_load();
    PlaybackOrigin playbackOrigin = PLAYBACK_CAST;
    PadState pad;
    pad_init(&pad);
    OrbisPthread remoteThread;
    int remoteThreadUp =
        (scePthreadCreate(&remoteThread, NULL, remote_thread_main, NULL,
                          "ps4cast_remote") == 0);
    sys_diag_update();                // prime the user/system snapshot before the loop reads it

    while (running) {
        g_heartbeat = sceKernelGetProcessTime();   // pet the freeze watchdog each frame
        logo_tick();      // adopt/evict logos now, while no drawing references them
        if (netmon_generation() != ipGen) {        // late Wi-Fi, a new DHCP lease, link lost
            ipGen = netmon_generation();
            netmon_ip(ip, sizeof(ip));
            net_ok = ip[0] != '\0';
            if (!net_ok) snprintf(ip, sizeof(ip), "0.0.0.0");
        }
        g_wdBusy = 0;                               // loop is alive again -> back to the strict 15s grace
        uint64_t now = sceKernelGetProcessTime();
        uint32_t pressed = pad_poll(&pad);
        pressed |= __sync_lock_test_and_set(&g_remotePressed, 0);
        uint32_t held = pad_held(&pad) | g_remoteDown;

        // A valid PS4 user must be signed in. With an ANONYMOUS foreground user
        // (userId=0xffffffff -> sys_fg_user() <= 0) the system's VideoPlayingChecker
        // crashes SceShellUI (the compositor) -> CE-36329-3 -> our display is
        // orphaned while we keep running blind. So gate all video activity on it.
        // sys_fg_user() is refreshed ~1 Hz by sys_diag_update() below.
        int userOk = (sys_fg_user() > 0);
        {   // Tell the resident waker which signed-in user to open us as. Written
            // only for a real user and only when it changes (never ANONYMOUS).
            static int savedUser = 0;
            int fu = sys_fg_user();
            if (fu > 0 && (uint32_t)fu != 0xffffffffU && fu != savedUser) {
                int fd = sceKernelOpen("/data/ps4cast_user.txt", 0x0201 | 0x0400, 0644);
                if (fd >= 0) {
                    char b[16]; int n = snprintf(b, sizeof(b), "0x%08x\n", (unsigned)fu);
                    sceKernelWrite(fd, b, (size_t)n); sceKernelClose(fd); savedUser = fu;
                }
            }
        }
        if (userOk) noUserSince = 0;
        else if (noUserSince == 0) noUserSince = now;

        int nch = httpd_chan_count();
        // Touchpad toggles the lightweight stream-stats overlay.
        if (pressed & ORBIS_PAD_BUTTON_TOUCH_PAD) statsOn = !statsOn;

        // Options menu owns the pad while open; Options opens it during playback
        // (it used to be a second pause button -- X still pauses).
        if (!player_started()) g_menuOpen = 0;
        if (g_menuOpen) { options_menu_input(pressed, &statsOn); pressed = 0; }
        else if (player_started() && (pressed & ORBIS_PAD_BUTTON_OPTIONS)) {
            g_menuOpen = 1; g_menuSel = 0; pressed &= ~ORBIS_PAD_BUTTON_OPTIONS;
        }
        // Playback error card: X retries the same source, O dismisses.
        if (!player_started() && player_error_message()[0] && pressed) {
            if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                const char *again = httpd_last_push();
                player_clear_error();
                if (again && again[0]) player_play_async(again);
                pressed = 0;
            } else if (pressed & ORBIS_PAD_BUTTON_CIRCLE) {
                player_clear_error(); pressed = 0;
            }
        }

        // Sample download throughput (~2.5 Hz) and presented-frame rate (1 Hz).
        // Short 400ms window so the on-screen speed updates in near-real-time;
        // EMA smooths the burstiness of HLS segment fetches without lagging a
        // whole second behind like the old 1s window did.
        {
            uint64_t rx = player_rx_total();
            if (rxT0 == 0) { rxT0 = now; rxB0 = rx; }
            else if (now - rxT0 >= 400000ULL) {               // 400ms window: live-feel updates
                double dt = (double)(now - rxT0) / 1e6;
                double db = (rx >= rxB0) ? (double)(rx - rxB0) : 0;   // 0 across a new stream
                double inst = db / dt;                               // bytes/sec this window
                netBps = netBps > 0 ? (netBps * 0.6 + inst * 0.4) : inst;   // responsive smoothing
                rxT0 = now; rxB0 = rx;
            }
            if (fpsT0 == 0) fpsT0 = now;
            else if (now - fpsT0 >= 1000000ULL) {
                fpsVal = fpsCount; fpsCount = 0; fpsT0 = now;
                sys_set_fps(fpsVal); // expose presented fps via /status (it2 measurement)
                sys_diag_update();   // sample system/user state ~1 Hz (SceShellUI-crash probe)
            }
        }

        // ---- resume: remember VOD position; seek back to it on replay --------
        if (player_opening()) {
            // Frozen while a play/stop is in flight -- the span the loop used to
            // spend blocked inside player_play. The new stream has no timeline
            // yet: its 10s resume window would expire on a slow open, and a
            // checkpoint would pair the OLD key with the new stream's position.
        } else if (!player_started()) {
            lastUrl[0] = '\0';
        } else {
            const char *lp = httpd_last_push();
            if (lp && lp[0] && strcmp(lp, lastUrl) != 0) {         // new content started
                strncpy(lastUrl, lp, sizeof(lastUrl) - 1); lastUrl[sizeof(lastUrl) - 1] = '\0';
                resumePending = 1; resumeDeadline = now + 10000000ULL;
            }
            if (resumePending) {
                double rc2 = 0, rd = 0; player_progress(&rc2, &rd);
                if (rd > 30) {                                    // seekable VOD with known length
                    int rp = httpd_resume_get(lastUrl);
                    if (rp > 5 && rp < (int)rd - 15) { player_seek((double)rp); notify("Resumed at %d:%02d", rp / 60, rp % 60); }
                    resumePending = 0;
                } else if (now > resumeDeadline) {
                    resumePending = 0;                            // live / no duration -> nothing to resume
                }
            } else if (now - lastResumeSave > 10000000ULL) {      // checkpoint every 10s
                double sc = 0, sd = 0; player_progress(&sc, &sd);
                if (sd > 0) httpd_resume_save(lastUrl, (int)sc, (int)sd);
                lastResumeSave = now;
            }
        }

        // ---- settled opens --------------------------------------------------
        // player_play_async() returns before the open does; its result lands
        // here once. Polled BEFORE anything this frame can queue a newer request
        // (only the newest play reports). A failed cast/zap drops the held frame
        // (as `rc != 0 -> everDrew = 0` did); mid-reconnect the dropped stream's
        // frame stays under the banner and the result only paces the next retry.
        {
            int orc = 0;
            if (player_poll_open(&orc)) {
                if (reconnecting) {
                    uint64_t s = reconnects < 4 ? (uint64_t)reconnects : 4;   // 1,2,3,4,4.. *2s
                    // A reopen that worked still needs its startup gate (<=5s)
                    // to show a frame before it is judged dead and retried.
                    reconnectAt = now + s * 2000000ULL + (orc == 0 ? 8000000ULL : 0);
                } else if (orc != 0) {
                    everDrew = 0;
                } else if (playbackOrigin == PLAYBACK_IPTV) {
                    // Overlays wait while an open holds the old picture (see
                    // `frozen` below), so show the zap banner once it lands:
                    // a slow switch still names the channel it tuned.
                    channelBannerUntil = now + 3500000ULL;
                } else {
                    hudUntil = now + 5000000ULL;
                }
            }
        }

        // ---- idle mode switch + Live TV home browser --------------------------
        if (!player_started() && pressed) {
            if ((pressed & ORBIS_PAD_BUTTON_L1) && homeMode != HOME_CAST) {
                homeMode = HOME_CAST; home_mode_save(homeMode);
            }
            if ((pressed & ORBIS_PAD_BUTTON_R1) && homeMode != HOME_IPTV) {
                homeMode = HOME_IPTV; home_mode_save(homeMode);
            }
            // Square on the Cast home opens the 2-minute pairing window: the only
            // time GET /token answers without the token, so pairing the Chrome
            // extension needs someone at the TV. (Live TV uses Square for
            // favourites, hence Cast mode only.)
            if ((pressed & ORBIS_PAD_BUTTON_SQUARE) && homeMode == HOME_CAST && net_ok) {
                httpd_pairing_window_open(120);
                notify("Pairing open for 2 minutes - pair the Chrome extension now");
            }

            // Square on the Live TV home (empty, or on the bouquet list) adds
            // the free channels: Tunisia plus Arabic/English/French
            // documentaries and cartoons from the iptv-org directory.
            if (homeMode == HOME_IPTV && (pressed & ORBIS_PAD_BUTTON_SQUARE) && (nch == 0 || !inChannels)) {
                int rc = net_ok ? httpd_freetv_start("") : -1;
                notify(rc == 0 ? "Loading free channels..." : rc == 1 ? "A channel list is already loading"
                                                                       : "No network: can't load free channels");
            }
            if (homeMode == HOME_IPTV && nch > 0) {
                if (!inChannels) {
                    int rn = httpd_chan_rail_count();
                    if (pressed & ORBIS_PAD_BUTTON_UP)   railSel = (railSel - 1 + rn) % rn;
                    if (pressed & ORBIS_PAD_BUTTON_DOWN) railSel = (railSel + 1) % rn;
                    if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                        httpd_chan_rail_select(railSel);
                        inChannels = 1; homeSel = 0;
                    }
                } else {
                    int shown = httpd_chan_filter_count();
                    if (shown > 0) {
                        if (pressed & ORBIS_PAD_BUTTON_UP)   homeSel = (homeSel - 1 + shown) % shown;
                        if (pressed & ORBIS_PAD_BUTTON_DOWN) homeSel = (homeSel + 1) % shown;
                    }
                    if (pressed & ORBIS_PAD_BUTTON_CIRCLE) inChannels = 0;
                    if (pressed & ORBIS_PAD_BUTTON_SQUARE) {
                        int abs = httpd_chan_filter_abs(homeSel);
                        if (abs >= 0) {
                            httpd_chan_toggle_fav(abs);
                            notify(httpd_chan_is_fav(abs) ? "Added to favourites" : "Removed from favourites");
                        }
                    }
                    if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                        int abs = httpd_chan_filter_abs(homeSel);
                        char curl[1024];
                        if (abs >= 0 && httpd_chan_get(abs, NULL, 0, curl, sizeof(curl))) {
                            httpd_chan_set_current(abs);
                            playbackOrigin = PLAYBACK_IPTV;
                            guideOpen = 0;
                            player_play_async(curl);
                            everDrew = 0; reconnecting = 0; reconnects = 0;
                            hudUntil = now + 5000000ULL;
                        }
                    }
                }
                // Triggers step bouquets while browsing, without changing modes.
                if (pressed & (ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R2)) {
                    int rn = httpd_chan_rail_count();
                    railSel = (railSel + ((pressed & ORBIS_PAD_BUTTON_R2) ? 1 : rn - 1)) % rn;
                    httpd_chan_rail_select(railSel);
                    homeSel = 0;
                }
            }
        }

        // ---- IPTV playback: one guide state + distinct quick-zap controls ------
        int tuneAbs = -1;
        if (player_started() && playbackOrigin == PLAYBACK_IPTV && nch > 0) {
            if (!guideOpen && (pressed & ORBIS_PAD_BUTTON_DOWN)) {
                guideOpen = 1;
                {
                    int p = chan_filtered_pos(httpd_chan_current());
                    if (p < 0) {
                        railSel = 0; httpd_chan_rail_select(railSel);
                        p = chan_filtered_pos(httpd_chan_current());
                    }
                    homeSel = p >= 0 ? p : 0;
                }
                pressed &= ~ORBIS_PAD_BUTTON_DOWN;
                hudUntil = 0;
            }

            if (guideOpen) {
                int shown = httpd_chan_filter_count();
                if (shown > 0) {
                    if (pressed & ORBIS_PAD_BUTTON_UP) homeSel = (homeSel - 1 + shown) % shown;
                    if (pressed & ORBIS_PAD_BUTTON_DOWN) homeSel = (homeSel + 1) % shown;
                    if (pressed & ORBIS_PAD_BUTTON_L1) homeSel = (homeSel - 8 + shown * 8) % shown;
                    if (pressed & ORBIS_PAD_BUTTON_R1) homeSel = (homeSel + 8) % shown;
                }
                if (pressed & (ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT)) {
                    int rn = httpd_chan_rail_count();
                    railSel = (railSel + ((pressed & ORBIS_PAD_BUTTON_RIGHT) ? 1 : rn - 1)) % rn;
                    httpd_chan_rail_select(railSel);
                    homeSel = 0;
                }
                if (pressed & ORBIS_PAD_BUTTON_SQUARE) {
                    int abs = httpd_chan_filter_abs(homeSel);
                    if (abs >= 0) {
                        httpd_chan_toggle_fav(abs);
                        notify(httpd_chan_is_fav(abs) ? "Added to favourites" : "Removed from favourites");
                    }
                }
                if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                    tuneAbs = httpd_chan_filter_abs(homeSel);
                    guideOpen = 0;
                }
                if (pressed & ORBIS_PAD_BUTTON_CIRCLE) guideOpen = 0;
                pressed &= ~(ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN |
                             ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT |
                             ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1 |
                             ORBIS_PAD_BUTTON_SQUARE | ORBIS_PAD_BUTTON_CROSS |
                             ORBIS_PAD_BUTTON_CIRCLE);
            } else {
                // Up is a non-destructive information peek. Down opened the guide.
                if (pressed & ORBIS_PAD_BUTTON_UP) {
                    channelBannerUntil = now + 3500000ULL;
                    pressed &= ~ORBIS_PAD_BUTTON_UP;
                }
                // L1/R1: previous/next channel within the current bouquet.
                if (pressed & (ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1)) {
                    int shown = httpd_chan_filter_count();
                    int pos = chan_filtered_pos(httpd_chan_current());
                    if (shown <= 0 || pos < 0) {
                        railSel = 0; httpd_chan_rail_select(railSel);
                        shown = httpd_chan_filter_count(); pos = chan_filtered_pos(httpd_chan_current());
                    }
                    if (shown > 0) {
                        if (pos < 0) pos = 0;
                        homeSel = (pos + ((pressed & ORBIS_PAD_BUTTON_R1) ? 1 : shown - 1)) % shown;
                        tuneAbs = httpd_chan_filter_abs(homeSel);
                    }
                    pressed &= ~(ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1);
                }
                // L2/R2: previous/next non-empty bouquet. It tunes one channel and
                // shows only the compact banner, never the full guide.
                if (pressed & (ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R2)) {
                    int rn = httpd_chan_rail_count();
                    int dir = (pressed & ORBIS_PAD_BUTTON_R2) ? 1 : -1;
                    for (int tries = 0; tries < rn; tries++) {
                        railSel = (railSel + (dir > 0 ? 1 : rn - 1)) % rn;
                        httpd_chan_rail_select(railSel);
                        if (httpd_chan_filter_count() > 0) {
                            homeSel = 0; tuneAbs = httpd_chan_filter_abs(0); break;
                        }
                    }
                    pressed &= ~(ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R2);
                }
            }

            if (tuneAbs >= 0) {
                if (tuneAbs != httpd_chan_current()) {
                    char curl[1024];
                    if (httpd_chan_get(tuneAbs, NULL, 0, curl, sizeof(curl))) {
                        int wasPlaying = player_started() && everDrew;
                        httpd_chan_set_current(tuneAbs);
                        // Zapping on while this opens just supersedes it: only
                        // the last channel of a burst is ever opened.
                        player_play_async(curl);
                        if (!wasPlaying) everDrew = 0;   // a failed open: see "settled opens"
                        reconnecting = 0; reconnects = 0;
                    }
                }
                channelBannerUntil = now + 3500000ULL;
                hudUntil = 0;
            }
        }

        // In casting mode Down only reveals/hides the lightweight HUD. A loaded
        // IPTV playlist can never steal the cast transport controls.
        if (player_started() && playbackOrigin == PLAYBACK_CAST &&
            (pressed & ORBIS_PAD_BUTTON_DOWN)) {
            hudUntil = now < hudUntil ? 0 : now + 5000000ULL;
            pressed &= ~ORBIS_PAD_BUTTON_DOWN;
        }

        // ---- casting-mode continuous scrub -----------------------------------
        // Holding a seek button sweeps a preview target (accelerating for L1/R1,
        // fine for Left/Right) and commits ONE seek on release.
        if (player_started() && playbackOrigin == PLAYBACK_CAST) {
            double sc = 0, sd = 0; player_progress(&sc, &sd);
            const uint32_t SEEKB = ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1 |
                                   ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT;
            uint32_t hs = held & SEEKB;
            if (hs && sd > 0) {
                if (!g_scrubActive) { g_scrubActive = 1; g_scrubTarget = sc; scrubStart = now; scrubStep = 0; }
                if (now - scrubStep >= 90000ULL) {          // ~11 steps/sec
                    double heldSec = (double)(now - scrubStart) / 1e6;
                    double step;
                    if (hs & (ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1))
                        step = 15.0 + heldSec * 60.0;       // coarse, accelerates the longer you hold
                    else
                        step = 1.0;                          // fine (Left/Right)
                    if (hs & (ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_LEFT)) step = -step;
                    g_scrubTarget += step;
                    if (g_scrubTarget < 0) g_scrubTarget = 0;
                    if (g_scrubTarget > sd) g_scrubTarget = sd;
                    scrubStep = now;
                }
                hudUntil = now + 2000000ULL;                 // keep the scrubber on screen
            } else if (g_scrubActive) {
                g_scrubActive = 0;
                player_seek(g_scrubTarget);                  // commit exactly one seek
                hudUntil = now + 3000000ULL;
            }
        } else if (g_scrubActive) {
            g_scrubActive = 0;
        }

        if (player_started() && pressed) {
            hudUntil = sceKernelGetProcessTime() + 5000000ULL;
            if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                player_pause(!player_is_paused());
                hudUntil = sceKernelGetProcessTime() + 9000000ULL;
            }
            if (pressed & ORBIS_PAD_BUTTON_SQUARE) {
                if (playbackOrigin == PLAYBACK_IPTV && httpd_chan_current() >= 0) {
                    int c = httpd_chan_current(); httpd_chan_toggle_fav(c);
                    notify(httpd_chan_is_fav(c) ? "Added to favourites" : "Removed from favourites");
                } else {
                    player_seek(0); notify("Restarted from the beginning");
                }
            }
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE) {
                player_stop();
                guideOpen = 0;
                everDrew = 0; reconnecting = 0; reconnects = 0;
            }
            if (pressed & ORBIS_PAD_BUTTON_L3) cycle_subtitles();
            if (pressed & ORBIS_PAD_BUTTON_R3) cycle_audio();
        }

        // In-app EXIT: TRIANGLE closes PS4 Cast back to the home menu via the
        // clean LoadExec("exit") teardown below — works whether idle or playing,
        // and never raises the system crash dialog. (Deliberate face button so it
        // isn't hit by accident while seeking/pausing.)
        if (pressed & ORBIS_PAD_BUTTON_TRIANGLE) {
            player_stop();
            running = 0;
            break;
        }

        if (httpd_take_quit_request()) {
            player_stop();
            running = 0;
            break;
        }
        if (httpd_take_stop_request()) {
            player_stop();
            guideOpen = 0;
            everDrew = 0; reconnecting = 0; reconnects = 0;
        }
        if (httpd_take_play_request(url, sizeof(url))) {
            playbackOrigin = PLAYBACK_CAST;
            homeMode = HOME_CAST;
            guideOpen = 0;
            httpd_chan_set_current(-1);
            if (!userOk) {
                notify("Sign in a PS4 user to cast");   // playing under ANONYMOUS crashes SceShellUI
            } else {
                int wasPlaying = player_started() && everDrew;
                player_set_startup_headstart(1);
                player_play_async(url);   // returns at once; the open runs on the opener worker
                if (!wasPlaying) everDrew = 0; // hold old frame across the switch (a failed open: "settled opens")
                reconnecting = 0; reconnects = 0;
                hudUntil = sceKernelGetProcessTime() + 6000000ULL;
            }
        }
        int playerRequestKind = httpd_take_player_request(url, sizeof(url));
        if (playerRequestKind) {
            playbackOrigin = playerRequestKind == 2 ? PLAYBACK_IPTV : PLAYBACK_CAST;
            homeMode = playbackOrigin == PLAYBACK_IPTV ? HOME_IPTV : HOME_CAST;
            guideOpen = 0;
            if (playbackOrigin == PLAYBACK_IPTV) {
                railSel = chan_rail_for_abs(httpd_chan_current());
                httpd_chan_rail_select(railSel);
                homeSel = chan_filtered_pos(httpd_chan_current());
                if (homeSel < 0) homeSel = 0;
                inChannels = 1;
            } else {
                httpd_chan_set_current(-1);
            }
            if (!userOk) {
                notify("Sign in a PS4 user to cast");
            } else {
                int wasPlaying = player_started() && everDrew;
                player_set_startup_headstart(1);
                player_play_async(url);
                if (!wasPlaying) everDrew = 0; // hold old frame across the switch
                reconnecting = 0; reconnects = 0;
                hudUntil = sceKernelGetProcessTime() + 6000000ULL;
            }
        }

        // Fail-closed: if we're trying to show video with NO valid signed-in user
        // for a sustained window, the compositor (SceShellUI) has almost certainly
        // crashed on our ANONYMOUS user and our display is orphaned — we'd be
        // "playing" blind (the false positive). Close cleanly to the home menu via
        // the LoadExec teardown below instead of zombie-ing in the background. The
        // 8s debounce clears the brief ANONYMOUS window during the launch user-switch.
        if (player_started() && !userOk && noUserSince && (now - noUserSince > 8000000ULL)) {
            player_stop();
            running = 0;
            break;
        }

        // Autoplay / EOF cleanup: once the decoder reports inactive, either
        // advance to the queued item or fully tear down the finished playback.
        // Playback went inactive (EOF / dropped stream). Advance the queue, or —
        // for a LIVE source that dropped — begin auto-reconnect instead of dying.
        // (player_is_active() stays 1 while a play is opening, so this never
        // mistakes an open in flight for a finished stream.)
        if (!reconnecting && player_started() && !player_is_active()) {
            healthySince = 0;
            if (httpd_take_next(url, sizeof(url))) {
                // A queued item is a CAST like any other: same origin / guide /
                // tuned-channel reset and the same signed-in-user gate as /cast.
                // Advancing out of an IPTV channel used to keep its origin, so the
                // next queued video got the channel guide and zap controls.
                playbackOrigin = PLAYBACK_CAST;
                homeMode = HOME_CAST;
                guideOpen = 0;
                httpd_chan_set_current(-1);
                everDrew = 0; reconnecting = 0; reconnects = 0;
                if (!userOk) {
                    notify("Sign in a PS4 user to cast");   // playing under ANONYMOUS crashes SceShellUI
                    player_stop();
                } else {
                    player_play_async(url);
                    hudUntil = sceKernelGetProcessTime() + 6000000ULL;
                }
            } else if (liveSource && player_current_spec()[0]) {
                snprintf(reconnectSpec, sizeof(reconnectSpec), "%s", player_current_spec());
                reconnecting = 1; reconnects = 0; reconnectAt = now + 800000ULL;
            } else {
                player_stop();
                everDrew = 0;
            }
        }
        // Reconnect driver: retry the same live spec with capped exponential backoff
        // until frames resume (clears `reconnecting`) or we exhaust the budget.
        // One attempt in flight at a time: the next is armed only when this one
        // settles (player_poll_open above), so the backoff timer can never cut a
        // slow reopen short and restart it from scratch.
        if (reconnecting && !player_opening() && now >= reconnectAt) {
            if (reconnects >= MAX_RECONNECT) {
                reconnecting = 0; player_stop(); everDrew = 0;
                notify("Stream lost - tap a channel to retry");
            } else {
                reconnects++;
                player_play_async(reconnectSpec);
                reconnectAt = now + 60000000ULL;   // re-armed when this attempt settles
            }
        }

        // Keep the system's inactivity timer at bay EVERY frame, even when idle.
        // Previously PowerTick ran only while playing, so an idle app stopped
        // telling the system it was alive -> after the no-input timeout the
        // system screensavered/suspended it and the homebrew died (the recurring
        // "idle-death"). Ticking unconditionally keeps the lobby alive too.
        sceSystemServicePowerTick();

        // An open running off-thread over a picture already on screen. Nothing
        // repaints the video meanwhile, so an overlay would land on whichever
        // scanout surface is next -- each holding an OLDER frame -- making the
        // held picture cycle through the last 2-3 frames and translucent panels
        // darken pass after pass. Draw nothing: gfx then keeps the on-screen
        // surface up, exactly the still frame the blocking open used to show.
        int frozen = player_opening() && everDrew;
        int drewVideo = 0;                // this frame repainted the video picture

        if (player_started()) {
            // Only poke the system "video playing" notifier with a VALID user —
            // ticking it under an ANONYMOUS user is what drives SceShellUI's
            // VideoPlayingChecker into its Invalid-User-Id crash.
            if (userOk) sceSystemServiceTickVideoPlayback();
            int drew = player_render(&g);   // always pump frames while started
            drewVideo = drew;
            if (drew) {
                // Subtitles go on the picture itself (a frame that draws
                // nothing keeps the old one), under every overlay below.
                // Lifted above the HUD while it is up (title + scrubber).
                sub_draw(&g, (player_is_paused() || now < hudUntil || g_scrubActive) ? 190 : 0);
                everDrew = 1;
                unsigned shown = player_present_generation();
                if (shown != fpsSeenGen) { fpsCount++; fpsSeenGen = shown; }
                if (reconnecting) reconnecting = 0;          // recovered
                if (healthySince == 0) healthySince = now;
                else if (now - healthySince > 8000000ULL) reconnects = 0;  // stable -> reset budget
                liveSource = player_is_live();   // only true live streams auto-reconnect
            } else if (!everDrew) {
                gfx_vgrad(&g, 0, 0, g.width, g.height, BG_TOP, BG_BOT);
                int pw = 720, ph = 264, px = (g.width - pw) / 2, py = (g.height - ph) / 2;
                panel(&g, px, py, pw, ph, 24, SURF, 235);
                icon_cast(&g, g.width / 2, py + 84, 96);
                ctext(&g, py + 156, "Connecting...", 4, TXT, 0);
                char st[200];
                snprintf(st, sizeof(st), "%s", player_status());
                ctext(&g, py + 212, st, 2, MUT, 0);
                // The open runs off-thread now, so this loop keeps presenting:
                // a cycling dot shows the receiver is alive (Circle still stops).
                int phase = (int)((now / 300000ULL) % 3);
                for (int d = 0; d < 3; d++)
                    gfx_circle(&g, g.width / 2 + (d - 1) * 26, py + 244, 5, d == phase ? ACCENT : SURF2);
            }
            // if !drew && everDrew: keep the previous frame (no black flicker)

            // Mid-playback stall: overlay a buffering panel on the held frame so
            // it's clear what's happening, with a live buffer gauge + controls.
            if (everDrew && player_buffering()) {
                int pw = 560, ph = 188, px = (g.width - pw) / 2, py = (g.height - ph) / 2;
                panel(&g, px, py, pw, ph, 22, INK, 225);
                char b[80];
                snprintf(b, sizeof(b), "Buffering  %d%%", player_buffer_pct());
                ctext(&g, py + 38, b, 4, TXT, 0);
                int gx = px + 50, gy = py + 106, gw = pw - 100, gh = 10;
                gfx_round(&g, gx, gy, gw, gh, gh / 2, SURF2);
                int fillw = gw * player_buffer_pct() / 100; if (fillw < 0) fillw = 0; if (fillw > gw) fillw = gw;
                if (fillw > gh) gfx_round(&g, gx, gy, fillw, gh, gh / 2, ACCENT);
                ctext(&g, py + 140,
                      playbackOrigin == PLAYBACK_IPTV ? "Circle  stop      Down  channel guide"
                                                      : "Circle  stop      Left  seek back",
                      2, MUT, 0);
                hudUntil = sceKernelGetProcessTime() + 2000000ULL;  // keep HUD visible too
            }

            // The guide replaces the HUD while browsing, so only one control
            // surface is ever visible over playback.
            if (!guideOpen && !frozen &&
                (!everDrew || player_is_paused() || sceKernelGetProcessTime() < hudUntil)) {
                draw_hud(&g, playbackOrigin);
                player_request_bar_clear();   // HUD scrubber/times sit on the bottom bar
            }
        } else if (!reconnecting) {
            if (homeMode == HOME_IPTV)
                draw_channel_home(&g, inChannels ? homeSel : railSel, railSel, inChannels, ip, net_ok);
            else
                draw_lobby(&g, ip, net_ok);
            everDrew = 0;
        }
        // (while reconnecting with no live player, the last frame is kept on screen)

        if (guideOpen && player_started() && playbackOrigin == PLAYBACK_IPTV) {
            draw_channel_guide(&g, homeSel, railSel);
            player_request_bar_clear();
        } else if (player_started() && playbackOrigin == PLAYBACK_IPTV && !frozen &&
                   sceKernelGetProcessTime() < channelBannerUntil) {
            draw_channel_banner(&g);
            player_request_bar_clear();
        }

        // Auto-reconnect banner for a dropped live stream.
        if (reconnecting) {
            int pw = 580, ph = 160, px = (g.width - pw) / 2, py = (g.height - ph) / 2;
            // Over a picture repainted this frame (the EOF hold before the first
            // attempt) the translucent banner is fine. Without one -- between
            // attempts, or while one opens -- a banner lands on whichever scanout
            // surface comes next, each holding an older frame: the picture
            // cycled through the last 2-3 frames and the panel darkened pass
            // after pass. Give that state a solid backdrop of its own instead.
            if (!drewVideo) gfx_vgrad(&g, 0, 0, g.width, g.height, BG_TOP, BG_BOT);
            panel(&g, px, py, pw, ph, 22, INK, 225);
            char b[80]; snprintf(b, sizeof(b), "Reconnecting...  (%d)", reconnects);
            ctext(&g, py + 44, b, 4, TXT, 0);
            ctext(&g, py + 100, "live stream dropped - retrying", 2, MUT, 0);
            hudUntil = now + 1500000ULL;
        }

        // No PS4 user signed in: casting is disabled (it would crash SceShellUI),
        // so make the reason explicit on the lobby. Debounced past the brief
        // launch user-switch; only while idle (a playing session that loses its
        // user is handled by the fail-closed exit above).
        if (!userOk && noUserSince && (now - noUserSince > 1500000ULL) && !player_started()) {
            int pw = 780, ph = 200, px = (g.width - pw) / 2, py = (g.height - ph) / 2;
            panel(&g, px, py, pw, ph, 22, INK, 235);
            ctext(&g, py + 58, "Sign in a PS4 user", 4, TXT, 0);
            ctext(&g, py + 120, "Casting stays off until a user is signed in", 2, MUT, 0);
        }

        // Lightweight stream stats (touchpad), top-right, only while playing.
        if (statsOn && player_started() && !frozen) {
            draw_stats_overlay(&g, netBps, fpsVal);
            player_request_bar_clear();   // stats top rows sit on the top bar
        }
        if (g_menuOpen && player_started()) {
            draw_options_menu(&g, statsOn);
            player_request_bar_clear();   // the panel can overlap a letterbox bar
        }
        if (!player_started() && player_error_message()[0]) draw_error_card(&g);

        gfx_present(&g, frameID++);
    }
    g_remoteStop = 1;
    if (g_remoteHandle >= 0) scePadClose(g_remoteHandle);
    // Do not join here: ReadStateExt is a platform HID call that may remain
    // blocked after close. LoadExec tears down the process immediately below;
    // waiting for this optional input worker would make clean exit less robust.
    (void)remoteThreadUp;
    // The in-loop player_stop() calls only QUEUED a stop. Tear down for real
    // here, after cancelling any open and joining the opener worker. A worker
    // wedged in an unabortable call is left alone (it may be inside the audio
    // path too); LoadExec reaps the whole process either way.
    if (player_shutdown() == 0) audio_shutdown();
    // Tell DLNA control points the renderer is leaving (ssdp:byebye) instead of
    // leaving a dead entry in their device lists until max-age expires.
    ssdp_shutdown();   // no-op if SSDP never started
    // Clean close: returning from main / _exit can be read by the system as an
    // abnormal termination and pop the "application closed" crash dialog. LoadExec
    // ("exit") is the recognized normal app-exit path → returns to the home menu
    // with no dialog. Fall back to _exit only if it somehow returns.
    sceSystemServiceLoadExec("exit", NULL);
    _exit(0);
#endif
    return 0;
}
