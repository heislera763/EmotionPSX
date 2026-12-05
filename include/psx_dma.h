/*
 * EmotionPSX — PS1 DMA Controller Interface
 */
#ifndef EMOTION_PSX_DMA_H
#define EMOTION_PSX_DMA_H

#include <stdint.h>

uint32_t DMA_Read(uint32_t addr);
void     DMA_Write(uint32_t addr, uint32_t val);
int      DMA_IsPending(void);

#endif /* EMOTION_PSX_DMA_H */
