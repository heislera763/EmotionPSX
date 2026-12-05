/*
 * EmotionPSX — PS1 Serial Memory Card Interface
 */
#ifndef EMOTION_MEMORYCARD_H
#define EMOTION_MEMORYCARD_H

#include <stdint.h>

enum {
    MCD_SECTOR_SIZE = 128,
    MCD_NUM_SECTORS = 1024,
    MCD_SIZE        = MCD_NUM_SECTORS * MCD_SECTOR_SIZE,
};

struct MCDBackend {
    int (*read)(unsigned slot, unsigned frame, uint8_t *buf);
    int (*write)(unsigned slot, unsigned frame, const uint8_t *buf);
};

void    MCD_SetBackend(unsigned slot, const struct MCDBackend *backend);
void    MCD_Init(void);
void    MCD_Reset(int slot);
uint8_t MCD_Tick(int slot, uint8_t tx);
int     MCD_IsIdle(int slot);
int     MCD_IsLoaded(int slot);
int     MCD_GetPhase(int slot);
int     MCD_InReadDataPhase(int slot);

#if GAME_USB_TRACE
void    MCD_GetFileWrites(unsigned slot, unsigned *count, unsigned *last_sector);
#endif

#endif /* EMOTION_MEMORYCARD_H */
