#ifndef EE_REPLAY_SCANOUT_H
#define EE_REPLAY_SCANOUT_H

#include <stdint.h>

#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

#ifndef GAME_OUTPUT_480P
#define GAME_OUTPUT_480P 0
#endif
#ifndef GAME_FPS_HUD
#define GAME_FPS_HUD 0
#endif
#ifndef GAME_OSD
#define GAME_OSD 0
#endif

enum { GS_LOCAL_BYTES = 4 * 1024 * 1024 };
int scanout_finish_copy(void);
void scanout_set_geometry(uint64_t display);
/* CT16 scanout needs at most 640 KiB per bank, packed 640x512 RGB24
 * needs 960 KiB. Grow both banks away from their common page boundary. */
enum { GS_PACKED_BYTES = 1280 * 1024, GS_LARGE_BANK = 960 * 1024,
       GS_BANK_SPLIT = GS_LOCAL_BYTES - GS_LARGE_BANK };
extern unsigned buffered_scanouts, large_buffered_scanouts, scanout_fallbacks, scanout_finish_timeouts;
enum { PSX_DISPLAY_RGB24 = 1 << 21 };

#if GAME_OSD
#include "osd.h"
extern int scanout_progressive;
extern int scanout_hud_enabled;
extern int scanout_filter;
#define SCANOUT_IS_480P()       (scanout_progressive)
#define SCANOUT_HUD_ON()        (scanout_hud_enabled)
#define SCANOUT_FILTER_SMOOTH() (scanout_filter)
void scanout_set_progressive(int enable_480p);
void scanout_set_hud_enabled(int enable);
void scanout_set_filter(int smooth);
void scanout_set_osd(const struct osd_view *view);
void scanout_present_osd_frame(void);
#else
#define SCANOUT_IS_480P() (GAME_OUTPUT_480P)
#define SCANOUT_HUD_ON()        (GAME_FPS_HUD)
#define SCANOUT_FILTER_SMOOTH() (0)
#endif

#if GAME_OUTPUT_480P || GAME_OSD
/* Use the same active width for the GS sprite and packed RGB upload. */
static inline unsigned progressive_scanout_width(unsigned width, int rows)
{
    if (SCANOUT_FILTER_SMOOTH() && rows > 0 && rows <= 512 && width < 640)
        return 640;
    if ((width == 368 || width == 512) && rows > 0 && rows <= 512)
        return 640;
    return width;
}
#endif

void mirror_packed_vram_rect(int x, int y, int width, int height, unsigned color, int band_y);
void scanout_sample_frametime(uint32_t interval);
void present_packed_scanout(void);
int scanout_sync_start(void);
void scanout_sync_stop(void);
int scanout_front_bank(void);
void scanout_set_hires_geometry(unsigned width, unsigned height);
void Tex_Cache_ReserveScanout(unsigned bytes);
extern unsigned packed_scanouts;

#endif
