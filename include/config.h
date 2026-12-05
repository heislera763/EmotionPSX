/*
 * EmotionPSX — Runtime Configuration
 */
#ifndef EMOTION_CONFIG_H
#define EMOTION_CONFIG_H

typedef struct {
    int  audio_enabled;
    int  region_pal;
    int  interpreter;
    char mcd1_path[512];
    char mcd2_path[512];
} PSXConfig;

extern PSXConfig psx_config;

#endif /* EMOTION_CONFIG_H */
