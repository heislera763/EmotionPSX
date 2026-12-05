/*
 * EmotionPSX — Platform Audio Output Backend Interface
 */
#ifndef EMOTION_AUDIO_BACKEND_H
#define EMOTION_AUDIO_BACKEND_H

#include <stdint.h>

int  Audio_Backend_Init(void);
int  Audio_Backend_Configure(int sample_rate, int bits, int channels, int volume);
void Audio_Backend_Play(const int16_t *samples, int size_bytes);
void Audio_Backend_Shutdown(void);

#endif /* EMOTION_AUDIO_BACKEND_H */
