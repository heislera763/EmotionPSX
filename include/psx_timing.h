/*
 * EmotionPSX — PS1 Hardware Clock & Raster Timing Constants
 */
#ifndef EMOTION_PSX_TIMING_H
#define EMOTION_PSX_TIMING_H

#include <stdint.h>

#define PSX_CPU_FREQ 33868800u

enum {
    PSX_GPU_NTSC_NUMERATOR   = 715909,
    PSX_GPU_PAL_NUMERATOR    = 709379,
    PSX_GPU_DENOMINATOR      = 451584,
    PSX_NTSC_LINE_HALF_TICKS = 6825,
    PSX_PAL_LINE_HALF_TICKS  = 6810,
};

typedef struct {
    uint64_t cycle;
    uint32_t remainder;
    uint32_t gpu_numerator;
} PsxRasterClock;

static inline unsigned PSX_RasterFieldLines(int pal, int interlaced, int odd_field)
{
    unsigned total = pal ? 314u : 263u;
    return total - (interlaced ? (unsigned)(pal + odd_field) : 0u);
}

static inline uint64_t PSX_RasterAdvance(PsxRasterClock *clk, int pal, unsigned lines)
{
    unsigned half_line = pal ? PSX_PAL_LINE_HALF_TICKS : PSX_NTSC_LINE_HALF_TICKS;
    uint64_t num = (uint64_t)lines * half_line * (PSX_GPU_DENOMINATOR / 2u) + clk->remainder;
    uint64_t whole = num / clk->gpu_numerator;
    clk->cycle += whole;
    clk->remainder = (uint32_t)(num - whole * clk->gpu_numerator);
    return clk->cycle + (clk->remainder != 0u);
}

#define CYCLES_PER_HBLANK_NTSC     2173u
#define CYCLES_PER_HBLANK_PAL      2168u
#define CYCLES_PER_HBLANK          CYCLES_PER_HBLANK_NTSC
#define CYCLES_PER_SCANLINE        CYCLES_PER_HBLANK
#define SCANLINES_PER_FRAME        263u
#define SCANLINES_PER_FRAME_PAL    314u
#define VBLANK_START_SCANLINE_NTSC 240u
#define VBLANK_START_SCANLINE_PAL  288u
#define CYCLES_PER_FRAME_NTSC      (SCANLINES_PER_FRAME * CYCLES_PER_HBLANK_NTSC)
#define CYCLES_PER_FRAME_PAL       (SCANLINES_PER_FRAME_PAL * CYCLES_PER_HBLANK_PAL)

/* Dotclock ratios: CPU/dot = video_div * 7 / 11 */
#define DOTCLOCK_DIV_256 7u
#define DOTCLOCK_DIV_320 5u
#define DOTCLOCK_DIV_368 4u
#define DOTCLOCK_DIV_512 3u
#define DOTCLOCK_DIV_640 3u
#define DOTCLOCK_NUM_256 70u
#define DOTCLOCK_NUM_320 56u
#define DOTCLOCK_NUM_368 49u
#define DOTCLOCK_NUM_512 35u
#define DOTCLOCK_NUM_640 28u

#define CDROM_READ_CYCLES_1X (PSX_CPU_FREQ / 75u)
#define CDROM_READ_CYCLES_2X (PSX_CPU_FREQ / 150u)

#endif /* EMOTION_PSX_TIMING_H */
