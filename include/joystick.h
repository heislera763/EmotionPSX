/*
 * EmotionPSX — Host Controller Interface
 */
#ifndef EMOTION_JOYSTICK_H
#define EMOTION_JOYSTICK_H

#include <stdint.h>

void Joystick_Init(void);
void Joystick_Shutdown(void);
int  Joystick_HasMultitap(int port);
int  Joystick_IsConnected(int port, int slot);
void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t out[3]);

#endif /* EMOTION_JOYSTICK_H */
