#include "pcm-client.h"

int ps2_pcm_write(const int16_t *samples, int bytes)
{
    if (bytes < 0 || bytes % 4) return -1;
    int sent = 0;
    while (sent < bytes) {
        unsigned frames = (bytes - sent) / 4;
        if (frames > PCM_MAX_FRAMES) frames = PCM_MAX_FRAMES;
        if (ps2_pcm_submit(samples + sent / 2, frames) != (int)frames)
            return sent ? sent : -1;
        sent += frames * 4;
    }
    return sent;
}
