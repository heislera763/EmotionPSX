#ifndef EMOTIONPSX_FRAMETIME_HUD_H
#define EMOTIONPSX_FRAMETIME_HUD_H

#include <stdint.h>

/* Each span is a single row of yellow pixels in the unscaled text. */
struct hud_span { uint8_t x, y, width; };
enum { HUD_TEXT_SIZE = 64 };
struct frametime_hud {
    uint32_t intervals[60];
    unsigned next, count, revision, span_count;
    char text[HUD_TEXT_SIZE];
    struct hud_span spans[HUD_TEXT_SIZE * 5 * 2];
};

void frametime_sample(struct frametime_hud *hud, uint32_t interval);
#endif
