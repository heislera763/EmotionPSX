/*
 * EmotionPSX — Disc Image & CUE Sheet Reader Interface
 */
#ifndef EMOTION_ISO_IMAGE_H
#define EMOTION_ISO_IMAGE_H

#include <stdint.h>

enum {
    ISO_SECTOR_SIZE    = 2048,
    RAW_SECTOR_SIZE    = 2352,
    RAW_MODE1_OFFSET   = 16,
    RAW_DATA_OFFSET    = 24,
    CDDA_SECTOR_FRAMES = RAW_SECTOR_SIZE / 4,
};

struct ISOPosition {
    uint32_t track_start;
    uint8_t  track;
    uint8_t  index;
    uint8_t  audio;
};

int      ISO_HasDiscExtension(const char *path);
int      ISO_Open(const char *path);
int      ISO_OpenCue(const char *cue_path);
int      ISO_ReadSector(uint32_t lba, uint8_t *dst);
int      ISO_ReadRawData(uint32_t lba, uint8_t *dst);
int      ISO_ReadAudio(uint32_t lba, int16_t pcm[CDDA_SECTOR_FRAMES * 2]);
unsigned ISO_GetTrackCount(void);
int      ISO_GetTrackStart(unsigned track, uint32_t *lba);
int      ISO_GetPosition(uint32_t lba, struct ISOPosition *pos);
int      ISO_IsLoaded(void);
uint32_t ISO_GetSectorCount(void);
void     ISO_Close(void);

#endif /* EMOTION_ISO_IMAGE_H */
