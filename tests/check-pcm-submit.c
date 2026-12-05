#include <assert.h>
#include <stdio.h>
#include "pcm-client.h"

static int16_t source[2 * (PCM_MAX_FRAMES + 17)];
static unsigned offset, fail_at;
static int fail;

int ps2_pcm_submit(const int16_t *samples, unsigned frames)
{
    assert(samples == &source[2 * offset]);
    assert(frames == (offset == 0 ? PCM_MAX_FRAMES : 17));
    if (fail && offset == fail_at) return -1;
    offset += frames;
    return frames;
}

int main(void)
{
    assert(ps2_pcm_write(source, 0) == 0);
    assert(ps2_pcm_write(source, -4) == -1);
    assert(ps2_pcm_write(source, 3) == -1);
    assert(ps2_pcm_write(source, sizeof source) == sizeof source);
    assert(offset == PCM_MAX_FRAMES + 17);
    offset = 0;
    fail = 1;
    assert(ps2_pcm_write(source, sizeof source) == -1);
    fail_at = PCM_MAX_FRAMES;
    assert(ps2_pcm_write(source, sizeof source) == 4 * PCM_MAX_FRAMES);
    assert(offset == PCM_MAX_FRAMES);
    puts("Stereo submissions split at the service limit and report the accepted prefix on failure.");
    return 0;
}
