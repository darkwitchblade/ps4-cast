// uisheet.c — render the shared UI components (app/src/ui.c) to a PNG-able PPM.
#define GFX_HOST_PREVIEW 1
#include "../app/src/font_atlas.c"
#include "../app/src/gfx.c"
#include "../app/src/ui.c"
#include <stdio.h>
#include <stdlib.h>
static void ppm(const char *p, Gfx *g) {
    FILE *f = fopen(p, "wb"); fprintf(f, "P6\n%d %d\n255\n", g->width, g->height);
    uint32_t *px = (uint32_t *)g->frameBuffers[0];
    for (int i = 0; i < g->width * g->height; i++) { unsigned char c[3] = { (px[i] >> 16) & 255, (px[i] >> 8) & 255, px[i] & 255 }; fwrite(c, 1, 3, f); }
    fclose(f);
}
int main(int argc, char **argv) {
    Gfx g; memset(&g, 0, sizeof g); g.width = 1920; g.height = 1080; g.depth = 4;
    g.frameBuffers[0] = malloc((size_t)g.width * g.height * 4);
    gfx_vgrad(&g, 0, 0, g.width, g.height, (GfxColor){0x12,0x18,0x30}, (GfxColor){0x06,0x09,0x13});
    GfxColor txt = {0xf3,0xf6,0xff};
    for (int s = 2; s <= 5; s++) {
        int y = 60 + (s - 2) * 120;
        UiHint h[] = {{UI_CROSS,"Select"},{UI_CIRCLE,"Back"},{UI_SQUARE,"Favourite"},{UI_TRIANGLE,"Guide"},{UI_OPTIONS,"Options"},{UI_L1,""},{UI_R1,"Seek"},{UI_UPDOWN,"Channel"}};
        char lab[16]; snprintf(lab, sizeof lab, "scale %d", s); gfx_text(&g, 40, y, lab, 3, (GfxColor){0x9a,0xa4,0xc8});
        ui_hints(&g, 260, y, h, 8, s, txt, 0);
    }
    ppm(argc > 1 ? argv[1] : "/tmp/ui_sheet.ppm", &g);
    // Options menu over a faux frame
    gfx_vgrad(&g, 0, 0, g.width, g.height, (GfxColor){0x2a,0x16,0x3a}, (GfxColor){0x0a,0x12,0x2a});
    gfx_circle_a(&g, 640, 420, 300, (GfxColor){0x50,0x38,0x80}, 110);
    UiMenuRow rows[] = {{"Audio","English  1/2",1},{"Subtitles","Off",1},{"A/V sync","+50 ms",1},{"Stream stats","Off",1},{"Hardware decode","On",1}};
    ui_menu(&g, "Options", rows, 5, 0);
    if (argc > 2) ppm(argv[2], &g);
    // error card
    gfx_vgrad(&g, 0, 0, g.width, g.height, (GfxColor){0x12,0x18,0x30}, (GfxColor){0x06,0x09,0x13});
    UiHint acts[] = {{UI_CROSS,"Try again"},{UI_CIRCLE,"Dismiss"}};
    ui_error_card(&g, "Can't play this", "The server refused this stream (HTTP 403). The link has probably expired, or the site only allows it from its own page - send it again from the browser.", acts, 2);
    if (argc > 3) ppm(argv[3], &g);
    // HUD mock with the same geometry as main.c draw_hud
    gfx_vgrad(&g, 0, 0, g.width, g.height, (GfxColor){0x24,0x30,0x40}, (GfxColor){0x10,0x14,0x1c});
    int barX = 80, barW = g.width - 160, barY = g.height - 78;
    GfxColor mut = {0x9a,0xa4,0xc8}, acc = {0x5b,0x8c,0xff}, live = {0x2e,0xe6,0xa6};
    gfx_text(&g, barX, barY - 92, "Sintel (2010) - 1080p", 4, txt);
    gfx_circle(&g, barX + 6, barY - 32, 6, live);
    gfx_text(&g, barX + 24, barY - 44, "Playing", 3, txt);
    gfx_text(&g, barX + 24 + gfx_text_w("Playing", 3) + 32, barY - 44, "1080p  HW", 3, mut);
    UiHint ctl[] = {{UI_CROSS,"Pause"},{UI_CIRCLE,"Stop"},{UI_R1,"Seek"},{UI_SQUARE,"Restart"},{UI_OPTIONS,"More"}};
    int hy = barY - 48;
    ui_hints(&g, barX + barW, hy, ctl, 5, 3, mut, 2); hy -= 48;
    ui_hint(&g, barX + barW - ui_hint_w(UI_L3, "Subtitles: English", 3), hy, UI_L3, "Subtitles: English", 3, mut); hy -= 48;
    ui_hint(&g, barX + barW - ui_hint_w(UI_R3, "Audio: Francais  2/2", 3), hy, UI_R3, "Audio: Francais  2/2", 3, mut);
    gfx_round(&g, barX, barY, barW, 6, 3, (GfxColor){0x3a,0x46,0x6e});
    gfx_round(&g, barX, barY, barW * 38 / 100, 6, 3, acc);
    gfx_circle(&g, barX + barW * 38 / 100, barY + 3, 11, txt);
    gfx_text(&g, barX, barY + 22, "34:12", 3, mut);
    gfx_text(&g, barX + barW - gfx_text_w("1:29:47", 3), barY + 22, "1:29:47", 3, mut);
    if (argc > 4) ppm(argv[4], &g);
    return 0;
}
