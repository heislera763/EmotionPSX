/*
 * EmotionPSX — Selective 2x Internal 3D GS Resolution Layout & Slot Tracker
 *
 * Pure portable geometry and double-buffer slot routing logic (unit-tested on
 * host via tests/check-hires.c and used by the PS2 GS renderer & scanout).
 *
 * Reuses the exact two 640 KiB GS CT16S scanout banks reserved around
 * GS_BANK_SPLIT so PS1 1024x512 VRAM (FBP 0), all 32 4BPP texture slots,
 * and all 12 8BPP texture slots stay 100% intact.
 */
#ifndef EMOTION_HIRES_LAYOUT_H
#define EMOTION_HIRES_LAYOUT_H

#include <stdint.h>
#include <string.h>

enum {
    HIRES_SLOTS = 2,
    HIRES_BANK_BYTES = 640 * 1024, /* GS_PACKED_BYTES / 2 */
};

struct hires_rect {
    int x, y, w, h;
};

struct hires_slot {
    unsigned base;       /* GS local byte address (640 KiB bank) */
    unsigned stride;     /* GS buffer pixel width (multiple of 64, e.g. 640) */
    int      psx_x, psx_y;
    int      psx_w, psx_h;
    int      out_w, out_h;
    int      sx_fp4;     /* GS 12.4 subpixels per PS1 pixel in X (16=1x, 20=1.25x, 32=2x, 40=2.5x) */
    int      sy_fp4;     /* GS 12.4 subpixels per PS1 pixel in Y (32=2x) */
    int      valid;      /* 1 if this bank holds active hi-res content for psx rect */
    int      dirty_1x;   /* 1 if hi-res draws haven't been synced back to 1x PS1 VRAM */
};

struct hires_disp_origin {
    int x, y;
    int valid;
};

struct hires_tracker {
    struct hires_slot        slots[HIRES_SLOTS];
    struct hires_disp_origin known_disp[2];
    int                      known_next;
    int                      active_slot; /* -1 when drawing to 1x PS1 VRAM (FBP 0) */
};

static inline void hires_tracker_init(struct hires_tracker *t, unsigned bank0_base, unsigned bank1_base)
{
    memset(t, 0, sizeof *t);
    t->slots[0].base = bank0_base;
    t->slots[1].base = bank1_base;
    t->active_slot = -1;
}

static inline void hires_tracker_invalidate_all(struct hires_tracker *t)
{
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        t->slots[i].valid = 0;
        t->slots[i].dirty_1x = 0;
    }
    t->active_slot = -1;
}

static inline void hires_record_display_origin(struct hires_tracker *t, int x, int y)
{
    for (int i = 0; i < 2; ++i) {
        if (t->known_disp[i].valid && t->known_disp[i].x == x && t->known_disp[i].y == y)
            return;
    }
    t->known_disp[t->known_next].x = x;
    t->known_disp[t->known_next].y = y;
    t->known_disp[t->known_next].valid = 1;
    t->known_next ^= 1;
}

/* Choose 12.4 GS subpixel scale factors so active progressive modes render at
 * crisp 640 x (2*H) fitting strictly inside one 640 KiB CT16S bank.
 * Returns 1 if eligible for hi-res, 0 to fall back to native 1x. */
static inline int hires_choose_scale(int disp_w, int disp_h, int interlaced, int rgb24,
                                     int *out_w, int *out_h, int *sx_fp4, int *sy_fp4)
{
    if (rgb24 || interlaced || disp_h < 120 || disp_h > 256)
        return 0;
    int sxf;
    switch (disp_w) {
    case 256: sxf = 40; break; /* 256 * 2.5 = 640 exact */
    case 320: sxf = 32; break; /* 320 * 2.0 = 640 exact */
    case 512: sxf = 20; break; /* 512 * 1.25 = 640 exact */
    case 640: sxf = 16; break; /* 640 * 1.0 = 640 exact */
    default:  return 0;        /* 368 falls back cleanly to 1x buffered scaler */
    }
    int syf = 32; /* 2.0x vertical -> up to 512 lines */
    int ow = (disp_w * sxf) >> 4;
    int oh = (disp_h * syf) >> 4;
    unsigned stride = ((unsigned)ow + 63u) & ~63u;
    unsigned rows64 = ((unsigned)oh + 63u) & ~63u;
    if (stride * rows64 * 2u > HIRES_BANK_BYTES)
        return 0;
    *out_w = ow;
    *out_h = oh;
    *sx_fp4 = sxf;
    *sy_fp4 = syf;
    return 1;
}

static inline int hires_rect_contains(int rx, int ry, int rw, int rh,
                                      int x1, int y1, int x2, int y2)
{
    return x1 <= x2 && y1 <= y2 &&
           x1 >= rx && y1 >= ry &&
           x2 < rx + rw && y2 < ry + rh;
}

static inline int hires_rect_intersect(int ax, int ay, int aw, int ah,
                                       int bx, int by, int bw, int bh,
                                       struct hires_rect *out)
{
    int x0 = (ax > bx) ? ax : bx;
    int y0 = (ay > by) ? ay : by;
    int x1 = (ax + aw < bx + bw) ? (ax + aw) : (bx + bw);
    int y1 = (ay + ah < by + bh) ? (ay + ah) : (by + bh);
    if (x0 >= x1 || y0 >= y1)
        return 0;
    if (out) {
        out->x = x0;
        out->y = y0;
        out->w = x1 - x0;
        out->h = y1 - y0;
    }
    return 1;
}

static inline int hires_slot_matches_display(const struct hires_slot *s,
                                             int disp_x, int disp_y, int disp_w, int disp_h)
{
    return s->valid &&
           s->psx_x == disp_x && s->psx_y == disp_y &&
           s->psx_w == disp_w && s->psx_h == disp_h;
}

/* Determine target PS1 framebuffer anchor (rx, ry) for current GP0(E3/E4) draw clip.
 * Returns 1 if draw clip targets a display framebuffer (writing rx, ry), 0 if offscreen/1x. */
static inline int hires_resolve_draw_anchor(const struct hires_tracker *t,
                                            int clip_x1, int clip_y1, int clip_x2, int clip_y2,
                                            int disp_x, int disp_y, int disp_w, int disp_h,
                                            int *out_rx, int *out_ry)
{
    if (clip_x1 > clip_x2 || clip_y1 > clip_y2 || clip_y2 >= 512 || clip_x2 >= 1024)
        return 0;

    /* 1. Contained in an already-valid hi-res slot of matching dimensions (handles sub-viewports like radar/HUD). */
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        const struct hires_slot *s = &t->slots[i];
        if (s->valid && s->psx_w == disp_w && s->psx_h == disp_h &&
            hires_rect_contains(s->psx_x, s->psx_y, s->psx_w, s->psx_h,
                                clip_x1, clip_y1, clip_x2, clip_y2)) {
            *out_rx = s->psx_x;
            *out_ry = s->psx_y;
            return 1;
        }
    }

    /* 2. Contained in a known GP1(05) display origin (handles letterboxed draw clips cleanly). */
    for (int i = 0; i < 2; ++i) {
        if (t->known_disp[i].valid &&
            t->known_disp[i].x + disp_w <= 1024 && t->known_disp[i].y + disp_h <= 512 &&
            hires_rect_contains(t->known_disp[i].x, t->known_disp[i].y, disp_w, disp_h,
                                clip_x1, clip_y1, clip_x2, clip_y2)) {
            *out_rx = t->known_disp[i].x;
            *out_ry = t->known_disp[i].y;
            return 1;
        }
    }
    if (disp_x + disp_w <= 1024 && disp_y + disp_h <= 512 &&
        hires_rect_contains(disp_x, disp_y, disp_w, disp_h,
                            clip_x1, clip_y1, clip_x2, clip_y2)) {
        *out_rx = disp_x;
        *out_ry = disp_y;
        return 1;
    }

    /* 3. First draw to back buffer before GP1(05) has flipped to it: require full-frame clip size. */
    int cw = clip_x2 - clip_x1 + 1;
    int ch = clip_y2 - clip_y1 + 1;
    if (cw >= disp_w - 32 && cw <= disp_w &&
        ch >= disp_h - 48 && ch <= disp_h &&
        clip_x1 + disp_w <= 1024 && clip_y1 + disp_h <= 512) {
        *out_rx = clip_x1;
        *out_ry = clip_y1;
        return 1;
    }
    return 0;
}

static inline int hires_find_or_pick_slot(const struct hires_tracker *t,
                                          int rx, int ry, int disp_w, int disp_h,
                                          int front_bank, int *out_is_new)
{
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        if (hires_slot_matches_display(&t->slots[i], rx, ry, disp_w, disp_h)) {
            *out_is_new = 0;
            return i;
        }
    }
    *out_is_new = 1;
    if (front_bank == 0)
        return 1;
    if (front_bank == 1)
        return 0;
    return !t->slots[0].valid ? 0 : (!t->slots[1].valid ? 1 : 0);
}

/* Choose a bank for promoting an uncached eligible display buffer on scanout:
 * prefer an invalid non-front bank, then any invalid bank (preserving a valid
 * back buffer on 30fps double-buffered games), then the non-front bank. */
static inline int hires_pick_promote_slot(const struct hires_tracker *t, int front_bank)
{
    int other = (front_bank == 0) ? 1 : 0;
    if (!t->slots[other].valid)
        return other;
    if (front_bank >= 0 && front_bank < HIRES_SLOTS && !t->slots[front_bank].valid)
        return front_bank;
    return other;
}

static inline uint32_t hires_coord_fp4(int32_t psx_coord, int32_t scale_fp4)
{
    int32_t g = psx_coord * scale_fp4 + (2048 << 4);
    if (g < 0) return 0u;
    if (g > 0xFFFF) return 0xFFFFu;
    return (uint32_t)g;
}

static inline void hires_compute_scissor(const struct hires_slot *s,
                                         int clip_x1, int clip_y1, int clip_x2, int clip_y2,
                                         int *sx1, int *sy1, int *sx2, int *sy2)
{
    if (clip_x1 > clip_x2 || clip_y1 > clip_y2) {
        *sx1 = 1; *sx2 = 0; *sy1 = 1; *sy2 = 0;
        return;
    }
    int x1 = ((clip_x1 - s->psx_x) * s->sx_fp4) >> 4;
    int x2 = (((clip_x2 - s->psx_x + 1) * s->sx_fp4) >> 4) - 1;
    int y1 = ((clip_y1 - s->psx_y) * s->sy_fp4) >> 4;
    int y2 = (((clip_y2 - s->psx_y + 1) * s->sy_fp4) >> 4) - 1;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= s->out_w) x2 = s->out_w - 1;
    if (y2 >= s->out_h) y2 = s->out_h - 1;
    *sx1 = x1; *sy1 = y1; *sx2 = x2; *sy2 = y2;
}

#endif /* EMOTION_HIRES_LAYOUT_H */
