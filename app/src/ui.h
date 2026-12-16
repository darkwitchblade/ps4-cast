// ui.h — shared visual components for the TV screens: PlayStation button glyphs,
// "glyph + label" hint chips and hint bars. Pure drawing on top of gfx.h, so
// tools/uipreview.c compiles the SAME code and renders it to PNG on a Mac --
// the previewer can no longer drift from what ships.
#ifndef PS4CAST_UI_H
#define PS4CAST_UI_H
#include "gfx.h"

typedef enum {
    UI_CROSS, UI_CIRCLE, UI_SQUARE, UI_TRIANGLE,
    UI_L1, UI_R1, UI_L2, UI_R2, UI_L3, UI_R3, UI_OPTIONS, UI_TOUCHPAD,
    UI_UP, UI_DOWN, UI_LEFT, UI_RIGHT, UI_UPDOWN, UI_LEFTRIGHT
} UiButton;

typedef struct { UiButton b; const char *label; } UiHint;

// Glyph sized to sit on a line of text at `scale` (cell = 8*scale px). Returns its width.
int ui_button(Gfx *g, UiButton b, int x, int y, int scale);
int ui_button_w(UiButton b, int scale);
// Glyph followed by a label. Returns total width.
int ui_hint(Gfx *g, int x, int y, UiButton b, const char *label, int scale, GfxColor c);
int ui_hint_w(UiButton b, const char *label, int scale);
// A row of hints; align 0 = left at x, 1 = centered on x, 2 = right-aligned at x.
int ui_hints(Gfx *g, int x, int y, const UiHint *h, int n, int scale, GfxColor c, int align);

typedef struct { const char *name; const char *value; int adjustable; } UiMenuRow;
// Right-side settings panel; the focused adjustable row shows < value >.
void ui_menu(Gfx *g, const char *title, const UiMenuRow *rows, int n, int sel);
// Centered error card: title, wrapped message, and button-glyph actions.
void ui_error_card(Gfx *g, const char *title, const char *msg, const UiHint *acts, int nacts);

#endif
