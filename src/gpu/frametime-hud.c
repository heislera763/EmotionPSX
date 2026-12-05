#include "frametime-hud.h"
#include <stdio.h>
#include <string.h>

/* Four columns by five rows. Only set bits enter the display copy. */
static const char alphabet[] = "0123456789.AVGMINXSFP";
static const uint8_t glyphs[][5] = {
    {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7},
    {5,5,7,1,1}, {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2},
    {7,5,7,5,7}, {7,5,7,1,7}, {0,0,0,0,2}, {2,5,7,5,5},
    {5,5,5,5,2}, {7,4,5,5,7}, {9,15,15,9,9}, {7,2,2,2,7},
    {9,13,11,9,9}, {5,5,2,5,5}, {7,4,7,1,7}, {7,4,6,4,4}, {7,5,7,4,4},
};

static void make_spans(struct frametime_hud *hud)
{
    hud->span_count = 0;
    unsigned left = 0;
    for (const char *s = hud->text; *s; ++s) {
        const char *glyph = strchr(alphabet, *s);
        if (!glyph) { left += 2; continue; }
        const unsigned width = (*s == 'M' || *s == 'N') ? 4 : 3;
        for (unsigned y = 0; y < 5; ++y) {
            const unsigned bits = glyphs[glyph - alphabet][y];
            unsigned x = 0;
            while (x < width) {
                if (!(bits & (1u << (width - 1 - x)))) { ++x; continue; }
                const unsigned start = x++;
                while (x < width && (bits & (1u << (width - 1 - x)))) ++x;
                hud->spans[hud->span_count++] = (struct hud_span){left + start, y, x - start};
            }
        }
        left += width + 1;
    }
}

/* cpu_ticks runs at 294.912 MHz. Divide elapsed wall time into the field
 * count before rounding so a long field has its full weight in the average. */
static unsigned tenths_fps(uint64_t ticks, unsigned fields)
{
    return (2949120000ULL * fields + ticks / 2) / ticks;
}

void frametime_sample(struct frametime_hud *hud, uint32_t interval)
{
    if (!interval) return;
    hud->intervals[hud->next] = interval;
    hud->next = (hud->next + 1) % 60;
    if (hud->count < 60) ++hud->count;
    if (hud->count != 1 && hud->next % 15 != 0) return;

    uint32_t min = UINT32_MAX, max = 0;
    uint64_t sum = 0;
    for (unsigned i = 0; i < hud->count; ++i) {
        const uint32_t t = hud->intervals[i];
        if (t < min) min = t;
        if (t > max) max = t;
        sum += t;
    }
    const unsigned a = tenths_fps(sum, hud->count);
    const unsigned b = tenths_fps(max, 1), c = tenths_fps(min, 1);
    char text[sizeof hud->text];
    snprintf(text, sizeof text, "FPS %u.%u  MIN %u.%u  MAX %u.%u",
             a/10, a%10, b/10, b%10, c/10, c%10);
    if (strcmp(text, hud->text) == 0) return;
    strcpy(hud->text, text);
    make_spans(hud);
    ++hud->revision;
}
