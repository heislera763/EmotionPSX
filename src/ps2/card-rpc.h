#ifndef EMOTIONPSX_CARD_RPC_H
#define EMOTIONPSX_CARD_RPC_H

#include <stdint.h>
#include "memorycard.h"

enum { PS1_CARD_RPC = 0x45534d43 };
enum card_command { CARD_READ, CARD_WRITE };
struct card_packet {
    int32_t status;
    uint32_t port;
    uint32_t frame;
    uint8_t bytes[MCD_SECTOR_SIZE];
};

#endif
