/*
 * EmotionPSX — Host Controller Interface (Digital, DualShock Analog & Rumble)
 */
#ifndef EMOTION_JOYSTICK_H
#define EMOTION_JOYSTICK_H

#include <stdint.h>

enum psx_pad_profile {
    PSX_PAD_DUALSHOCK = 0, /* SCPH-1200: starts Digital (0x41), supports 0x43..0x4D Analog/Rumble */
    PSX_PAD_ANALOG    = 1, /* SCPH-1200 with Analog (0x73) pre-enabled at boot */
    PSX_PAD_DIGITAL   = 2, /* Classic SCPH-1080 Digital-only (0x41, ignores config cmds) */
};

struct psx_pad_state {
    uint16_t buttons; /* active-low 16-bit PS1 button word */
    uint8_t  rx, ry;  /* right stick X/Y (0x00..0xFF, center 0x80) */
    uint8_t  lx, ly;  /* left stick X/Y (0x00..0xFF, center 0x80) */
};

void Joystick_Init(void);
void Joystick_Shutdown(void);
int  Joystick_HasMultitap(int port);
int  Joystick_IsConnected(int port, int slot);
void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t out[3]);
void Joystick_GetPSXPadState(int port, int slot, struct psx_pad_state *out);
void Joystick_SetRumble(int port, int slot, uint8_t small_motor, uint8_t large_motor);
void Joystick_SilenceRumble(void);

#endif /* EMOTION_JOYSTICK_H */
