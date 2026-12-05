/*
 * EmotionPSX — Public PlayStation GPU Interface
 */
#ifndef EMOTION_GPU_H
#define EMOTION_GPU_H

#include <stdint.h>

#define PSX_VRAM_WIDTH  1024
#define PSX_VRAM_HEIGHT 512
#define PSX_VRAM_FBW    (PSX_VRAM_WIDTH / 64)

/* GPUSTAT display mode field accessors */
#define disp_hres368   ((gpu_stat >> 16) & 1u)
#define disp_hres      ((gpu_stat >> 17) & 3u)
#define disp_vres      ((gpu_stat >> 19) & 1u)
#define disp_pal       ((gpu_stat >> 20) & 1u)
#define disp_interlace ((gpu_stat >> 22) & 1u)

extern uint32_t gpu_stat;
extern volatile int gpu_pending_vblank_flush;
extern int gs_dither_override;
extern int gs_hires_enabled;

void GPU_Init(void);
void GPU_FlushSync(void);
void GPU_VBlank(void);
void gpu_set_dither_override(int force_off);
void gpu_set_hires(int enable);

void GPU_WriteGP0(uint32_t data);
void GPU_WriteGP1(uint32_t data);
uint32_t GPU_Read(void);
uint32_t GPU_ReadStatus(void);
int GPU_DMA2(uint32_t madr, uint32_t bcr, uint32_t chcr);

#endif /* EMOTION_GPU_H */
