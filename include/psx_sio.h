/*
 * EmotionPSX — PS1 Serial I/O (SIO0) Interface
 */
#ifndef EMOTION_PSX_SIO_H
#define EMOTION_PSX_SIO_H

#include <stdint.h>

uint32_t SIO_Read(uint32_t phys);
void     SIO_Write(uint32_t phys, uint32_t val, int width);

extern uint32_t          sio_data;
extern uint32_t          sio_stat;
extern int               sio_tx_pending;
extern int               sio_state;
extern int               sio_response_len;
extern int               sio_selected;
extern int               sio_irq_pending;
extern int               sio_ack_latch;
extern volatile uint64_t sio_irq_delay_cycle;

#include "joystick.h"
void SIO_SetPadProfile(int port, enum psx_pad_profile profile);
enum psx_pad_profile SIO_GetPadProfile(int port);
void SIO_ResetPads(void);

#endif /* EMOTION_PSX_SIO_H */
