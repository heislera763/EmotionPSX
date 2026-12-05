/*
 * EmotionPSX — Per-Game Persistent Configuration (<dev>/CFG/EMOTIONPSX/<SERIAL>.cfg)
 *
 * Pure portable C (host unit-tested via tests/check-game-cfg.c and linked into
 * the PS2 EE runner). Stored under <dev>/CFG/EMOTIONPSX/ so it never collides
 * with EmotionOPL's <dev>/CFG/<SERIAL>.cfg metadata files.
 */
#ifndef EMOTION_GAME_CFG_H
#define EMOTION_GAME_CFG_H

#include <stddef.h>
#include "launch-args.h"

struct game_cfg {
    int output_480p;   /* -1 unset, 0 = 480i, 1 = 480p */
    int smooth_filter; /* -1 unset, 0 = sharp, 1 = smooth */
    int dither_off;    /* -1 unset, 0 = native, 1 = off */
    int widescreen;    /* -1 unset, 0 = 4:3, 1 = 16:9 */
    int hires;         /* -1 unset, 0 = 1x, 1 = 2x */
    int pad_profile;   /* -1 unset, 0 = dualshock, 1 = analog, 2 = digital */
    int fps_hud;       /* -1 unset, 0 = off, 1 = on */
};

void game_cfg_init(struct game_cfg *cfg);
int  game_cfg_format_path(const char *device, const char *serial,
                          char out[LAUNCH_PATH_MAX]);
int  game_cfg_parse_text(struct game_cfg *cfg, const char *text);
int  game_cfg_format_text(const struct game_cfg *cfg, char *out, size_t out_size);
int  game_cfg_load_file(struct game_cfg *cfg, const char *path);
int  game_cfg_save_file(const struct game_cfg *cfg, const char *path);

#endif /* EMOTION_GAME_CFG_H */
