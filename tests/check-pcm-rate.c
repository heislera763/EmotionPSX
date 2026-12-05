#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "output.h"
#include "pcm-rate.h"

int main(void)
{
    enum { BLOCKS = 1000, RING_FRAMES = 4704 };
    short source[RING_FRAMES * 2], left[PCM_OUTPUT_FRAMES], right[PCM_OUTPUT_FRAMES];
    for (int i = 0; i < RING_FRAMES; ++i) {
        source[2 * i] = (short)(i * 4);
        source[2 * i + 1] = (short)(-i * 4 - 4);
    }
    struct pcm_half half;
    _Static_assert(sizeof half == 2048, "AutoDMA half must contain two stereo tiles");
    unsigned phase = 0, consumed = 0;
    short prev_dma[2] = {0, 0}, prev_ref[2] = {0, 0};
    for (unsigned block = 0; block < BLOCKS; ++block) {
        unsigned pos = consumed % RING_FRAMES;
        unsigned needed = pcm_source_frames(phase);
        assert(pos + needed <= RING_FRAMES);
        unsigned dma_phase = pcm_fill_half(source + pos * 2, &half, phase, prev_dma);
        phase = pcm_render_44100(source + pos * 2, left, right, phase, prev_ref);
        assert(phase == dma_phase);
        assert(prev_dma[0] == prev_ref[0] && prev_dma[1] == prev_ref[1]);
        /* Verify tile layout matches reference output and stays smooth on linear ramp. */
        for (unsigned i = 0; i < PCM_OUTPUT_FRAMES; ++i) {
            const struct pcm_tile *t = &half.tile[i / PCM_CHANNEL_SAMPLES];
            assert(t->left[i % PCM_CHANNEL_SAMPLES] == left[i]);
            assert(t->right[i % PCM_CHANNEL_SAMPLES] == right[i]);
            /* Across interior ramp frames, linear output advances smoothly by ~3.675/frame. */
            if (block == 0 && i >= 2) {
                int dl = left[i] - left[i - 1];
                int dr = right[i] - right[i - 1];
                assert(dl >= 3 && dl <= 5);
                assert(dr <= -3 && dr >= -5);
            }
        }
        consumed += needed;
        assert(consumed == (block + 1ull) * PCM_OUTPUT_FRAMES * 44100 / 48000);
    }
    assert(phase == 0 && consumed == 470400);
    puts("512000 linearly-interpolated stereo frames matched the continuous 44.1 kHz source clock.");
    return 0;
}
