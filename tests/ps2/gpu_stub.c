/*
 * EmotionPSX — Null GPU Backend for CPU-Only Replay Verification
 */
#include "gpu.h"
#include "emotion.h"

uint32_t gpu_stat = 0x14802000u;
volatile int gpu_pending_vblank_flush = 0;

void GPU_Init(void) {}
void GPU_FlushSync(void) {}
void GPU_VBlank(void) {}
void GPU_WriteGP0(uint32_t word) { (void)word; }
void GPU_WriteGP1(uint32_t word) { (void)word; }
uint32_t GPU_Read(void) { return 0u; }
uint32_t GPU_ReadStatus(void) { return 0x1C000000u; }

int GPU_DMA2(uint32_t madr, uint32_t bcr, uint32_t chcr)
{
    (void)madr;
    (void)bcr;
    (void)chcr;
    return 0;
}
