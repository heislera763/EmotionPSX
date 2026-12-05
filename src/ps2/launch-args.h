/*
 * EmotionPSX — Runtime CLI / OPL APPS Launch Argument Parser, M3U Playlist & Auto-VMC Helper
 */
#ifndef EMOTION_LAUNCH_ARGS_H
#define EMOTION_LAUNCH_ARGS_H

#include <stddef.h>

enum {
    LAUNCH_PATH_MAX   = 512,
    LAUNCH_SERIAL_MAX = 32,
    LAUNCH_MAX_DISCS  = 8,
};

struct launch_args {
    char disc_path[LAUNCH_PATH_MAX];
    char card1_path[LAUNCH_PATH_MAX];
    char card2_path[LAUNCH_PATH_MAX];
    char return_elf[LAUNCH_PATH_MAX];
    int  disc_index;  /* 1-based initial disc index for .m3u playlists (default 1) */
    int  output_480p; /* -1 = build default, 0 = 480i, 1 = 480p */
    int  fps_hud;     /* -1 = build default, 0 = off,  1 = on   */
    int  pad_profile; /* -1 = default DualShock, 0 = DualShock, 1 = Analog, 2 = Digital */
    int  smooth_filter; /* -1 = default Sharp, 0 = Sharp, 1 = Smooth */
    int  dither_off;    /* -1 = default Native, 0 = Native, 1 = Off */
    int  widescreen;    /* -1 = default 4:3, 0 = 4:3, 1 = 16:9 */
    int  hires;         /* -1 = default 1x, 0 = 1x, 1 = 2x */
    int  auto_vmc;    /* 1 = auto-assign <dev>/VMC/<SERIAL>_0.mcr if card1 empty */
};

struct launch_playlist {
    char paths[LAUNCH_MAX_DISCS][LAUNCH_PATH_MAX];
    int  count;
};

void launch_args_init(struct launch_args *args);
void launch_args_parse(struct launch_args *args, int argc, char *const argv[],
                       const char *default_device);
void launch_args_normalize_path(const char *raw, const char *default_device,
                                char *out, size_t out_size);
void launch_args_extract_serial(const char *boot_path, const char *disc_path,
                                char out[LAUNCH_SERIAL_MAX]);
int  launch_args_format_auto_vmc(const char *device, const char *serial,
                                 char out[LAUNCH_PATH_MAX]);

int  launch_args_is_m3u(const char *path);
int  launch_args_parse_m3u_text(const char *m3u_path, const char *text,
                                const char *default_device,
                                struct launch_playlist *out);
int  launch_args_load_m3u(const char *m3u_path, const char *default_device,
                          struct launch_playlist *out);

#endif /* EMOTION_LAUNCH_ARGS_H */
