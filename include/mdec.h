/*
 * EmotionPSX — Macroblock Decoder (MDEC) Interface
 */
#ifndef EMOTION_MDEC_H
#define EMOTION_MDEC_H

#include <stdint.h>

void     MDEC_Init(void);
void     MDEC_WriteCommand(uint32_t word);
void     MDEC_WriteControl(uint32_t word);
uint32_t MDEC_ReadData(void);
uint32_t MDEC_ReadStatus(void);
void     MDEC_DMA0(uint32_t madr, uint32_t bcr, uint32_t chcr);
void     MDEC_DMA1(uint32_t madr, uint32_t bcr, uint32_t chcr);
void     MDEC_DMA1_Complete(void);

#endif /* EMOTION_MDEC_H */
