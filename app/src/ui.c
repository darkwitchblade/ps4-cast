#include "ui.h"
#include <string.h>

// PlayStation face-button colours, tuned for a dark UI.
static const GfxColor C_BADGE = { 0x0b, 0x10, 0x22 };
static const GfxColor C_EDGE  = { 0x3a, 0x46, 0x6e };
static const GfxColor C_CROSS = { 0x7d, 0xa6, 0xff };
static const GfxColor C_CIRC  = { 0xff, 0x6b, 0x7c };
static const GfxColor C_SQR   = { 0xe9, 0x8f, 0xe0 };
static const GfxColor C_TRI   = { 0x4c, 0xe3, 0xb4 };
static const GfxColor C_LBL   = { 0xe6, 0xec, 0xff };

static int text_h(int scale) { return 8 * scale; }

// A thick line as two triangles (gfx has no line primitive).
static void thick(Gfx *g, int x0, int y0, int x1, int y1, int t, GfxColor c) {
    int dx = x1 - x0, dy = y1 - y0;
    // perpendicular offset, approximated without sqrt for 45-degree strokes
    int ox = dy > 0 ? t / 2 : -t / 2, oy = dx > 0 ? -t / 2 : t / 2;
    if (dx == 0) { ox = t / 2; oy = 0; } else if (dy == 0) { ox = 0; oy = t / 2; }
    gfx_tri(g, x0 + ox, y0 + oy, x1 + ox, y1 + oy, x1 - ox, y1 - oy, c);
    gfx_tri(g, x0 + ox, y0 + oy, x1 - ox, y1 - oy, x0 - ox, y0 - oy, c);
}

static const char *pill_text(UiButton b) {
    switch (b) {
        case UI_L1: return "L1"; case UI_R1: return "R1"; case UI_L2: return "L2"; case UI_R2: return "R2";
        case UI_L3: return "L3"; case UI_R3: return "R3"; case UI_OPTIONS: return "OPTIONS"; case UI_TOUCHPAD: return "TOUCH PAD";
        default: return NULL;
    }
}

int ui_button_w(UiButton b, int scale) {
    int h = text_h(scale) + 6;
    const char *t = pill_text(b);
    if (t) return gfx_text_w(t, scale > 2 ? scale - 1 : scale) + h * 2 / 3;
    if (b == UI_UPDOWN || b == UI_LEFTRIGHT) return h * 2 + 4;
    return h;
}

static void arrow(Gfx *g, int cx, int cy, int r, int dir, GfxColor c) {   // 0 up 1 down 2 left 3 right
    if (dir == 0) gfx_tri(g, cx, cy - r, cx - r, cy + r / 2, cx + r, cy + r / 2, c);
    if (dir == 1) gfx_tri(g, cx, cy + r, cx - r, cy - r / 2, cx + r, cy - r / 2, c);
    if (dir == 2) gfx_tri(g, cx - r, cy, cx + r / 2, cy - r, cx + r / 2, cy + r, c);
    if (dir == 3) gfx_tri(g, cx + r, cy, cx - r / 2, cy - r, cx - r / 2, cy + r, c);
}

int ui_button(Gfx *g, UiButton b, int x, int y, int scale) {
    int h = text_h(scale) + 6, r = h / 2;
    int cx = x + r, cy = y + r - 3;               // glyph centre, aligned to the text line
    const char *t = pill_text(b);
    if (t) {                                       // shoulder/stick/OPTIONS: labelled pill
        int ts = scale > 2 ? scale - 1 : scale, w = ui_button_w(b, scale);
        gfx_round(g, x, y - 3, w, h, h / 2, C_EDGE);
        gfx_round(g, x + 2, y - 1, w - 4, h - 4, (h - 4) / 2, C_BADGE);
        gfx_text(g, x + (w - gfx_text_w(t, ts)) / 2, y - 3 + (h - 8 * ts) / 2, t, ts, C_LBL);
        return w;
    }
    if (b >= UI_UP) {                              // d-pad: rounded square(s) with arrows
        int n = (b == UI_UPDOWN || b == UI_LEFTRIGHT) ? 2 : 1;
        for (int i = 0; i < n; i++) {
            int bx = x + i * (h + 4);
            gfx_round(g, bx, y - 3, h, h, h / 4, C_EDGE);
            gfx_round(g, bx + 2, y - 1, h - 4, h - 4, h / 4 - 1, C_BADGE);
            int dir = b == UI_UP ? 0 : b == UI_DOWN ? 1 : b == UI_LEFT ? 2 : b == UI_RIGHT ? 3 :
                      b == UI_UPDOWN ? i : 2 + i;
            arrow(g, bx + h / 2, cy, h / 4, dir, C_LBL);
        }
        return ui_button_w(b, scale);
    }
    // face buttons: dark disc with a coloured symbol, like the controller
    gfx_circle(g, cx, cy, r, C_EDGE);
    gfx_circle(g, cx, cy, r - 2, C_BADGE);
    int s = r * 11 / 20, t2 = h / 9 > 2 ? h / 9 : 2;
    switch (b) {
        case UI_CROSS:
            thick(g, cx - s, cy - s, cx + s, cy + s, t2 + 1, C_CROSS);
            thick(g, cx - s, cy + s, cx + s, cy - s, t2 + 1, C_CROSS);
            break;
        case UI_CIRCLE:
            gfx_circle(g, cx, cy, s + 1, C_CIRC);
            gfx_circle(g, cx, cy, s + 1 - t2, C_BADGE);
            break;
        case UI_SQUARE:
            gfx_rect(g, cx - s, cy - s, 2 * s, 2 * s, C_SQR);
            gfx_rect(g, cx - s + t2, cy - s + t2, 2 * s - 2 * t2, 2 * s - 2 * t2, C_BADGE);
            break;
        case UI_TRIANGLE: {
            int ty = cy - s - 1, by = cy + s * 3 / 4;
            gfx_tri(g, cx, ty, cx - s - 1, by, cx + s + 1, by, C_TRI);
            gfx_tri(g, cx, ty + t2 * 2, cx - s - 1 + t2 * 2, by - t2, cx + s + 1 - t2 * 2, by - t2, C_BADGE);
            break;
        }
        default: break;
    }
    return h;
}

int ui_hint_w(UiButton b, const char *label, int scale) {
    return ui_button_w(b, scale) + (label && label[0] ? 12 + gfx_text_w(label, scale) : 0);
}

int ui_hint(Gfx *g, int x, int y, UiButton b, const char *label, int scale, GfxColor c) {
    int w = ui_button(g, b, x, y, scale);
    if (label && label[0]) {
        // Drop shadow first: these labels sit directly on video, and a bright
        // scene otherwise washes them out (same trick as the HUD's stext).
        gfx_text(g, x + w + 14, y + 2, label, scale, (GfxColor){ 0x04, 0x06, 0x0c });
        gfx_text(g, x + w + 12, y, label, scale, c);
        w += 12 + gfx_text_w(label, scale);
    }
    return w;
}

int ui_hints(Gfx *g, int x, int y, const UiHint *h, int n, int scale, GfxColor c, int align) {
    const int gap = 8 * scale + 8;
    int total = 0;
    for (int i = 0; i < n; i++) total += ui_hint_w(h[i].b, h[i].label, scale) + (i ? gap : 0);
    int px = align == 1 ? x - total / 2 : align == 2 ? x - total : x;
    for (int i = 0; i < n; i++) { if (i) px += gap; px += ui_hint(g, px, y, h[i].b, h[i].label, scale, c); }
    return total;
}

// ---- composed views (data in, pixels out; no app state) -----------------------
static const GfxColor V_SURF  = { 0x18, 0x20, 0x3a };
static const GfxColor V_SURF2 = { 0x22, 0x2c, 0x4e };
static const GfxColor V_ACC   = { 0x5b, 0x8c, 0xff };
static const GfxColor V_ACCLT = { 0x9d, 0xb8, 0xff };
static const GfxColor V_TXT   = { 0xf3, 0xf6, 0xff };
static const GfxColor V_MUT   = { 0x9a, 0xa4, 0xc8 };
static const GfxColor V_WARN  = { 0xff, 0xc4, 0x4a };

void ui_menu(Gfx *g, const char *title, const UiMenuRow *rows, int n, int sel) {
    const int S = 4, rowH = 76, w = 760;
    int h = 132 + n * rowH + 92;
    int x = g->width - w - 64, y = (g->height - h) / 2;
    gfx_round_a(g, x, y, w, h, 26, V_SURF, 240);
    gfx_text(g, x + 44, y + 40, title, 5, V_TXT);
    for (int i = 0; i < n; i++) {
        int ry = y + 128 + i * rowH;
        int on = i == sel;
        if (on) {
            gfx_round_a(g, x + 20, ry - 14, w - 40, rowH - 8, 16, V_SURF2, 255);
            gfx_round(g, x + 20, ry - 14, 8, rowH - 8, 4, V_ACC);
        }
        gfx_text(g, x + 52, ry + 4, rows[i].name, S, on ? V_TXT : V_MUT);
        const char *v = rows[i].value ? rows[i].value : "";
        int vw = gfx_text_w(v, S);
        if (on && rows[i].adjustable) {          // < value > on the focused, changeable row
            int ax = x + w - 70 - vw;
            gfx_text(g, ax, ry + 4, v, S, V_ACCLT);
            gfx_tri(g, ax - 22, ry + 4 + 16, ax - 10, ry + 4 + 6, ax - 10, ry + 4 + 26, V_ACCLT);
            gfx_tri(g, x + w - 34, ry + 4 + 16, x + w - 46, ry + 4 + 6, x + w - 46, ry + 4 + 26, V_ACCLT);
        } else {
            gfx_text(g, x + w - 44 - vw, ry + 4, v, S, on ? V_ACCLT : V_MUT);
        }
    }
    UiHint f[] = { { UI_UPDOWN, "Choose" }, { UI_LEFTRIGHT, "Change" }, { UI_CIRCLE, "Close" } };
    ui_hints(g, x + w / 2, y + h - 66, f, 3, 3, V_MUT, 1);
}

void ui_error_card(Gfx *g, const char *title, const char *msg, const UiHint *acts, int nacts) {
    const int w = 1240;
    // wrap the message first so the card fits it
    char lines[4][160]; int nl = 0;
    const char *p = msg ? msg : "";
    while (*p && nl < 4) {
        int len = (int)strlen(p), fit = len;
        while (fit > 0 && gfx_text_w(p, 4) > 0) {           // shrink until the line fits
            char tmp[160]; int k = fit < 159 ? fit : 159; memcpy(tmp, p, k); tmp[k] = 0;
            if (gfx_text_w(tmp, 4) <= w - 160) break;
            int cut = k - 1; while (cut > 0 && p[cut] != ' ') cut--;
            fit = cut > 0 ? cut : k - 1;
        }
        if (fit > 159) fit = 159;
        memcpy(lines[nl], p, fit); lines[nl][fit] = 0; nl++;
        p += fit; while (*p == ' ') p++;
    }
    int h = 150 + nl * 48 + 110, x = (g->width - w) / 2, y = (g->height - h) / 2;
    gfx_round_a(g, x, y, w, h, 28, V_SURF, 244);
    gfx_round(g, x, y + 24, 10, h - 48, 5, V_WARN);
    gfx_circle(g, x + 84, y + 74, 28, V_WARN);
    gfx_text(g, x + 84 - gfx_text_w("!", 5) / 2, y + 74 - 20, "!", 5, (GfxColor){ 0x18, 0x14, 0x06 });
    gfx_text(g, x + 136, y + 52, title, 5, V_TXT);
    for (int i = 0; i < nl; i++) gfx_text(g, x + 80, y + 140 + i * 48, lines[i], 4, V_MUT);
    ui_hints(g, x + 80, y + h - 76, acts, nacts, 4, V_TXT, 0);
}
