/*
 * EmotionPSX — Guest-Imperceptible In-Game Overlay (OSD) Layout & Font Engine
 *
 * Pure layout/span generator (no PS2SDK dependencies; host unit-testable).
 * Rendered strictly onto GS Context 2 (FRAME_2) or the packed RGB24 staging
 * copy — never touches PS1 VRAM (FRAME_1) or guest state.
 */
#ifndef EMOTION_OSD_H
#define EMOTION_OSD_H

#include <stdint.h>

enum {
    OSD_MAX_ROWS   = 16,
    OSD_LINE_MAX   = 48,
    OSD_MAX_SPANS  = 6144,
    OSD_COLOR_TITLE    = 0,
    OSD_COLOR_ITEM     = 1,
    OSD_COLOR_SELECTED = 2,
    OSD_COLOR_MUTED    = 3,
    OSD_COLOR_COUNT    = 4,
};

struct osd_view {
    int      active;
    uint32_t revision;
    char     title[OSD_LINE_MAX];
    char     subtitle[OSD_LINE_MAX];
    char     rows[OSD_MAX_ROWS][OSD_LINE_MAX];
    int      row_count;
    int      selected;
    char     footer[OSD_LINE_MAX];
    char     status[OSD_LINE_MAX];
};

struct osd_rect {
    uint16_t x, y, w, h;
};

struct osd_span {
    uint16_t x, y, w, h;
    uint8_t  color;
};

struct osd_draw_list {
    struct osd_rect panel;
    struct osd_rect select_bar;
    int             has_select_bar;
    uint16_t        border;
    unsigned        span_count;
    struct osd_span spans[OSD_MAX_SPANS];
};

void osd_build_draw_list(const struct osd_view *view,
                         unsigned fb_width, unsigned fb_height,
                         struct osd_draw_list *out);

#endif /* EMOTION_OSD_H */
