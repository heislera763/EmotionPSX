/*
 * EmotionPSX — PS1 SPU Interface
 */
#ifndef EMOTION_SPU_H
#define EMOTION_SPU_H

#include <stdint.h>

void     SPU_Init(void);
void     SPU_Shutdown(void);
void     SPU_SetHostMute(int muted);
uint16_t SPU_ReadReg(uint32_t offset);
void     SPU_WriteReg(uint32_t offset, uint16_t val);
void     SPU_DMA4(uint32_t madr, uint32_t bcr, uint32_t chcr);
void     SPU_GenerateSamples(void);
void     SPU_GenerateChunk(int num_samples);
void     SPU_FlushAudio(void);
void     SPU_CatchUp(void);
void     SPU_CatchUpTo(uint64_t target_cycle);
void     SPU_FrameStart(void);
int      SPU_IsInitialized(void);

#endif /* EMOTION_SPU_H */
