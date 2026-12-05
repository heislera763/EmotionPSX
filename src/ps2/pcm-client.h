#ifndef EMOTIONPSX_PCM_CLIENT_H
#define EMOTIONPSX_PCM_CLIENT_H

#include "pcm-service.h"

int ps2_pcm_open(void);
int ps2_pcm_submit(const int16_t *samples, unsigned frames);
int ps2_pcm_volume(int percent);
int ps2_pcm_write(const int16_t *samples, int bytes);
int ps2_pcm_spu_ram(uint32_t offset, const void *data, uint32_t size);
int ps2_pcm_spu_reverb(const struct spu2_reverb_config *cfg);
int ps2_pcm_spu_sync(const struct spu2_core0_delta *delta);
int ps2_pcm_submit_frame(const struct spu2_core0_delta *delta,
                         const int16_t *samples, unsigned frames, int pcm_silent);
void ps2_pcm_last_stats(struct pcm_reply *reply);
int ps2_pcm_status(struct pcm_reply *reply);
int ps2_pcm_close(void);

#endif
