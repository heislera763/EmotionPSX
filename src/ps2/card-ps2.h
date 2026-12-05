#ifndef EMOTIONPSX_CARD_PS2_H
#define EMOTIONPSX_CARD_PS2_H

#include "memorycard.h"

int ps2_card_start(void);
extern unsigned ps2_card_reads[2], ps2_card_writes[2];
extern const struct MCDBackend ps2_card_read_only;
extern const struct MCDBackend ps2_card_writable;

#endif
