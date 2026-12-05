#ifndef EMOTIONPSX_PCM_OUTPUT_H
#define EMOTIONPSX_PCM_OUTPUT_H

#include "pcm-rate.h"

enum { PCM_CHANNEL_SAMPLES = 256, PCM_RING_FRAMES = 4704 };
struct pcm_tile { short left[PCM_CHANNEL_SAMPLES], right[PCM_CHANNEL_SAMPLES]; };
struct pcm_half { struct pcm_tile tile[2]; };

/* Ten DMA halves consume exactly 4704 input frames. Starting at phase
 * zero, each half therefore reads one contiguous run in this ring. */
static inline unsigned pcm_fill_half(const short *source, struct pcm_half *half,
                                     unsigned phase, short prev[2])
{
    for (unsigned tile = 0; tile < 2; ++tile) {
        struct pcm_tile *out = &half->tile[tile];
        unsigned consumed = (phase + PCM_CHANNEL_SAMPLES * PCM_RATE_NUM) / PCM_RATE_DEN;
        phase = pcm_render_frames(source, out->left, out->right, phase, PCM_CHANNEL_SAMPLES, prev);
        source += consumed * 2;
    }
    return phase;
}
#endif
