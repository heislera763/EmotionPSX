#include <stddef.h>
#include "audio_backend.h"
#include "pcm-client.h"
#include "runner-hooks.h"

int Audio_Backend_Init(void)
{
    int result = ps2_pcm_open();
    runner_on_audio_init(result);
    return result;
}

int Audio_Backend_Configure(int sample_rate, int bits, int channels, int volume)
{
    if (sample_rate != 44100 || bits != 16 || channels != 2)
        return -1;
    return ps2_pcm_volume(volume);
}

void Audio_Backend_Play(const int16_t *buffer, int bytes)
{
#ifdef EE_GAME_RUNNER
    runner_audio_play(buffer, bytes);
#else
    ps2_pcm_write(buffer, bytes);
#endif
}

void Audio_Backend_PlayFrame(const struct spu2_core0_delta *delta,
                             const int16_t *buffer, unsigned frames, int pcm_silent)
{
#ifdef EE_GAME_RUNNER
    runner_audio_play_frame(delta, buffer, frames, pcm_silent);
#else
    ps2_pcm_submit_frame(delta, pcm_silent ? NULL : buffer, frames, pcm_silent);
#endif
}

void Audio_Backend_Shutdown(void)
{
    ps2_pcm_close();
}
