#ifndef EMOTIONPSX_PCM_RATE_H
#define EMOTIONPSX_PCM_RATE_H

/* The SPU2 AutoDMA consumes 512 stereo frames per block at 48 kHz.
 * At 44.1 kHz the source cursor advances by 147/160 frames per output frame.
 * Keep the fractional phase and previous stereo frame across blocks for
 * click-free linear interpolation with zero lookahead past the ring slice. */
enum { PCM_OUTPUT_FRAMES = 512, PCM_RATE_NUM = 147, PCM_RATE_DEN = 160 };

static inline unsigned pcm_source_frames(unsigned phase)
{
    return (phase + PCM_OUTPUT_FRAMES * PCM_RATE_NUM) / PCM_RATE_DEN;
}

static inline unsigned pcm_render_frames(const short *source, short *left, short *right,
                                         unsigned phase, unsigned frames, short prev[2])
{
    int pl = prev[0];
    int pr = prev[1];
    for (unsigned i = 0; i < frames; ++i) {
        int cl = source[0];
        int cr = source[1];
        /* 26214 / 128 = 204.796875 ≈ 32768 / 160 (max diff*w fits in signed 32-bit). */
        int w = (int)((phase * 26214u) >> 7);
        left[i]  = (short)(pl + (((cl - pl) * w) >> 15));
        right[i] = (short)(pr + (((cr - pr) * w) >> 15));
        phase += PCM_RATE_NUM;
        if (phase >= PCM_RATE_DEN) {
            pl = cl;
            pr = cr;
            source += 2;
            phase -= PCM_RATE_DEN;
        }
    }
    prev[0] = (short)pl;
    prev[1] = (short)pr;
    return phase;
}

static inline unsigned pcm_render_44100(const short *source, short *left, short *right,
                                        unsigned phase, short prev[2])
{
    return pcm_render_frames(source, left, right, phase, PCM_OUTPUT_FRAMES, prev);
}

#endif
