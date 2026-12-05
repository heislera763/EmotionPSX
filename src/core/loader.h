/*
 * EmotionPSX — PS-X Executable Loader Interface
 */
#ifndef EMOTION_LOADER_H
#define EMOTION_LOADER_H

#include "emotion.h"

typedef struct {
    char     id[8];
    uint32_t text_off;
    uint32_t data_off;
    uint32_t pc0;
    uint32_t gp0;
    uint32_t t_addr;
    uint32_t t_size;
    uint32_t d_addr;
    uint32_t d_size;
    uint32_t b_addr;
    uint32_t b_size;
    uint32_t s_addr;
    uint32_t s_size;
    uint32_t sp0;
    uint32_t fp0;
    uint32_t gp_off;
    uint32_t s_off;
    char     ascii_id[64];
} PSEXE_Header;

int Load_PSX_EXE(const char *path, R3000CPU *cpu);
int Load_PSX_EXE_FromISO(R3000CPU *cpu);

#endif /* EMOTION_LOADER_H */
