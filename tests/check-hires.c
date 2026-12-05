#include "hires-layout.h"

#include <assert.h>
#include <stdio.h>

static void test_scales_and_bank_bounds(void)
{
    int ow, oh, sx, sy;

    /* Standard 320x240 progressive -> exact 640x480 (2x x 2x). */
    assert(hires_choose_scale(320, 240, 0, 0, &ow, &oh, &sx, &sy) == 1);
    assert(ow == 640 && oh == 480 && sx == 32 && sy == 32);

    /* 256x240 progressive -> exact 640x480 (2.5x x 2x) so 480p CRTC width stays 1280. */
    assert(hires_choose_scale(256, 240, 0, 0, &ow, &oh, &sx, &sy) == 1);
    assert(ow == 640 && oh == 480 && sx == 40 && sy == 32);

    /* 512x240 and 640x240 progressive -> exact 640x480. */
    assert(hires_choose_scale(512, 240, 0, 0, &ow, &oh, &sx, &sy) == 1);
    assert(ow == 640 && oh == 480 && sx == 20 && sy == 32);
    assert(hires_choose_scale(640, 240, 0, 0, &ow, &oh, &sx, &sy) == 1);
    assert(ow == 640 && oh == 480 && sx == 16 && sy == 32);

    /* 320x224 (MGS) -> 640x448. */
    assert(hires_choose_scale(320, 224, 0, 0, &ow, &oh, &sx, &sy) == 1);
    assert(ow == 640 && oh == 448 && sx == 32 && sy == 32);

    /* 368 wide, 480i interlaced (disp_vres=1), and RGB24 FMV must fall back cleanly to 1x. */
    assert(hires_choose_scale(368, 240, 0, 0, &ow, &oh, &sx, &sy) == 0);
    assert(hires_choose_scale(320, 480, 1, 0, &ow, &oh, &sx, &sy) == 0);
    assert(hires_choose_scale(320, 240, 0, 1, &ow, &oh, &sx, &sy) == 0);
    assert(hires_choose_scale(320, 260, 0, 0, &ow, &oh, &sx, &sy) == 0);
}

static void test_double_buffer_and_sub_scissor(void)
{
    struct hires_tracker t;
    hires_tracker_init(&t, 2555904u, 3211264u);

    /* Frame 1: Display (0,0), draw to back buffer (0,240)..(319,479). */
    hires_record_display_origin(&t, 0, 0);
    int rx, ry, is_new;
    assert(hires_resolve_draw_anchor(&t, 0, 240, 319, 479, 0, 0, 320, 240, &rx, &ry) == 1);
    assert(rx == 0 && ry == 240);
    int s0 = hires_find_or_pick_slot(&t, rx, ry, 320, 240, -1, &is_new);
    assert(s0 == 0 && is_new == 1);
    t.slots[s0].psx_x = rx; t.slots[s0].psx_y = ry;
    t.slots[s0].psx_w = 320; t.slots[s0].psx_h = 240;
    t.slots[s0].out_w = 640; t.slots[s0].out_h = 480;
    t.slots[s0].sx_fp4 = 32; t.slots[s0].sy_fp4 = 32;
    t.slots[s0].valid = 1;

    /* Sub-viewport scissor inside back buffer (e.g. MGS Soliton Radar) stays in slot 0! */
    assert(hires_resolve_draw_anchor(&t, 240, 256, 308, 316, 0, 0, 320, 240, &rx, &ry) == 1);
    assert(rx == 0 && ry == 240);
    int sx1, sy1, sx2, sy2;
    hires_compute_scissor(&t.slots[s0], 240, 256, 308, 316, &sx1, &sy1, &sx2, &sy2);
    assert(sx1 == 480 && sy1 == 32 && sx2 == 617 && sy2 == 153);

    /* Offscreen texture render at (512, 0)..(639, 127) must NOT match hi-res -> falls back to 1x! */
    assert(hires_resolve_draw_anchor(&t, 512, 0, 639, 127, 0, 0, 320, 240, &rx, &ry) == 0);

    /* VBlank flips display to (0, 240) -> front_bank = 0. Next frame draws to (0, 0) -> picks slot 1! */
    hires_record_display_origin(&t, 0, 240);
    assert(hires_slot_matches_display(&t.slots[0], 0, 240, 320, 240) == 1);
    assert(hires_resolve_draw_anchor(&t, 0, 8, 319, 231, 0, 240, 320, 240, &rx, &ry) == 1);
    assert(rx == 0 && ry == 0); /* Letterboxed y=8..231 snaps to known origin (0,0)! */
    int s1 = hires_find_or_pick_slot(&t, rx, ry, 320, 240, 0, &is_new);
    assert(s1 == 1 && is_new == 1);

    /* Promote slot selection: preserve a valid back buffer when promoting an uncached front buffer
     * on 30fps double-buffered games (prevents ping-pong slot eviction). */
    struct hires_tracker p;
    hires_tracker_init(&p, 2555904u, 3211264u);
    assert(hires_pick_promote_slot(&p, -1) == 0);
    assert(hires_pick_promote_slot(&p, 0) == 1);
    assert(hires_pick_promote_slot(&p, 1) == 0);
    p.slots[1].valid = 1;
    assert(hires_pick_promote_slot(&p, 0) == 0); /* Keep valid back buffer in slot 1! */
    p.slots[1].valid = 0; p.slots[0].valid = 1;
    assert(hires_pick_promote_slot(&p, 1) == 1); /* Keep valid back buffer in slot 0! */
    p.slots[0].valid = 1; p.slots[1].valid = 1;
    assert(hires_pick_promote_slot(&p, 0) == 1); /* Both valid: pick non-front bank. */
    assert(hires_pick_promote_slot(&p, 1) == 0);
}

static void test_coords_and_intersections(void)
{
    /* Exact 2x coordinate transform */
    assert(hires_coord_fp4(0, 32) == (2048u << 4));
    assert(hires_coord_fp4(320, 32) == ((2048u + 640u) << 4));
    assert(hires_coord_fp4(-1024, 32) == 0u);
    assert(hires_coord_fp4(1023, 32) == ((2048u + 2046u) << 4));

    /* Exact 2.5x coordinate transform for 256-wide games */
    assert(hires_coord_fp4(256, 40) == ((2048u + 640u) << 4));
    /* Extreme offscreen coordinate clamps safely instead of wrapping 16-bit */
    assert(hires_coord_fp4(-1024, 40) == 0u);
    assert(hires_coord_fp4(1023, 40) == 0xFFFFu);

    /* Rect intersection */
    struct hires_rect r;
    assert(hires_rect_intersect(0, 240, 320, 240, 100, 200, 100, 100, &r) == 1);
    assert(r.x == 100 && r.y == 240 && r.w == 100 && r.h == 60);
    assert(hires_rect_intersect(0, 240, 320, 240, 512, 0, 128, 128, &r) == 0);
}

int main(void)
{
    test_scales_and_bank_bounds();
    test_double_buffer_and_sub_scissor();
    test_coords_and_intersections();
    puts("Selective 2x GS hi-res layout, double-buffer routing, and coordinate checks passed.");
    return 0;
}
