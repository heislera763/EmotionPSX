#include "osd.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void verify_bounds(const struct osd_draw_list *dl, unsigned w, unsigned h)
{
    assert(dl->panel.w > 0 && dl->panel.h > 0);
    assert(dl->panel.x + dl->panel.w <= w);
    assert(dl->panel.y + dl->panel.h <= h);
    if (dl->has_select_bar) {
        assert(dl->select_bar.x >= dl->panel.x);
        assert(dl->select_bar.y >= dl->panel.y);
        assert(dl->select_bar.x + dl->select_bar.w <= dl->panel.x + dl->panel.w);
        assert(dl->select_bar.y + dl->select_bar.h <= dl->panel.y + dl->panel.h);
    }
    assert(dl->span_count > 0 && dl->span_count <= OSD_MAX_SPANS);
    unsigned color_seen = 0;
    for (unsigned i = 0; i < dl->span_count; ++i) {
        const struct osd_span *s = &dl->spans[i];
        assert(s->w > 0 && s->h > 0);
        assert(s->x >= dl->panel.x && s->x + s->w <= dl->panel.x + dl->panel.w);
        assert(s->y >= dl->panel.y && s->y + s->h <= dl->panel.y + dl->panel.h);
        assert(s->color < OSD_COLOR_COUNT);
        color_seen |= 1u << s->color;
    }
    assert(color_seen == ((1u << OSD_COLOR_COUNT) - 1u));
}

int main(void)
{
    struct osd_view v;
    struct osd_draw_list dl;

    /* Inactive view emits nothing. */
    memset(&v, 0, sizeof v);
    osd_build_draw_list(&v, 320, 240, &dl);
    assert(dl.panel.w == 0 && dl.span_count == 0);

    /* Active menu across all PS1 scanout resolutions. */
    v.active = 1;
    strcpy(v.title, "EmotionPSX");
    strcpy(v.subtitle, "Castlevania - Symphony of the Night (USA).cue");
    strcpy(v.rows[0], "Resume Game");
    strcpy(v.rows[1], "Swap Disc...");
    strcpy(v.rows[2], "Controller: DualShock");
    strcpy(v.rows[3], "Video Mode: 480p");
    strcpy(v.rows[4], "Resolution: 2x");
    strcpy(v.rows[5], "Aspect: 16:9");
    strcpy(v.rows[6], "Filter: Sharp");
    strcpy(v.rows[7], "Dither: Off");
    strcpy(v.rows[8], "FPS HUD: Off");
    strcpy(v.rows[9], "Save Game Settings");
    strcpy(v.rows[10], "Reset PS1");
    strcpy(v.rows[11], "Switch Game");
    strcpy(v.rows[12], "Exit to OPL");
    v.row_count = 13;
    v.selected = 4;
    strcpy(v.status, "VMC: SLUS_000.67_0.mcr");
    strcpy(v.footer, "X:Select  O:Resume");

    static const unsigned modes[][2] = {
        {256, 224}, {256, 240}, {320, 224}, {320, 240}, {368, 240}, {512, 240}, {512, 480}, {640, 480},
    };
    for (unsigned m = 0; m < sizeof modes / sizeof *modes; ++m) {
        osd_build_draw_list(&v, modes[m][0], modes[m][1], &dl);
        assert(dl.has_select_bar == 1);
        verify_bounds(&dl, modes[m][0], modes[m][1]);
    }

    /* Full ASCII printable + non-ASCII fallback check. */
    strcpy(v.rows[0], "!\"#$%&'()*+,-./0123456789:;<=>?@");
    strcpy(v.rows[1], "ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`");
    strcpy(v.rows[2], "abcdefghijklmnopqrstuvwxyz{|}~\xFF");
    v.row_count = 3;
    v.selected = 0;
    osd_build_draw_list(&v, 640, 480, &dl);
    verify_bounds(&dl, 640, 480);

    puts("OSD layout bounds, truncation, and 5x7 font spans passed.");
    return 0;
}
