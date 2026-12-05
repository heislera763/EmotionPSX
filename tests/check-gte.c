#include <inttypes.h>
#include <stdio.h>
#include "config.h"
#include "emotion.h"
#include "test_all_data.h"

PSXConfig psx_config;

int main(void)
{
    unsigned failed = 0;
    for (unsigned test = 0; test < TEST_COUNT; ++test) {
        const struct test_t *vector = &tests[test];
        R3000CPU cpu = {0};
        for (int reg = 0; reg < 32; ++reg) {
            GTE_WriteData(&cpu, reg, vector->input[reg]);
            GTE_WriteCtrl(&cpu, reg, vector->input[reg + 32]);
        }
        if (vector->opcode != UINT32_MAX)
            GTE_Execute(vector->opcode, &cpu);
        for (int reg = 0; reg < 64; ++reg) {
            uint32_t actual = reg < 32 ? GTE_ReadData(&cpu, reg) : GTE_ReadCtrl(&cpu, reg - 32);
            if (actual != vector->output[reg]) {
                if (failed < 5)
                    fprintf(stderr, "%s opcode %08" PRIx32 " r%d got %08" PRIx32 " expected %08" PRIx32 "\n",
                            vector->name, vector->opcode, reg, actual, vector->output[reg]);
                ++failed;
                break;
            }
        }
    }
    printf("Integer GTE matched %u/%u PS1 reference vectors across all 64 registers\n",
           TEST_COUNT - failed, TEST_COUNT);
    if (failed)
        return 1;

    /* Verify opt-in 16:9 widescreen horizontal 3/4 projection scaling preserves SY, SZ, OFX center, and NCLIP sign. */
    R3000CPU cpu43 = {0}, cpu169 = {0};
    /* Identity rotation, TRZ=512, H=256, OFX=160<<16, OFY=120<<16 */
    uint32_t ctrl_init[32] = {0};
    ctrl_init[0]  = 0x00001000u; /* RT11=4096, RT12=0 */
    ctrl_init[2]  = 0x00001000u; /* RT22=4096, RT23=0 */
    ctrl_init[4]  = 0x00001000u; /* RT33=4096 */
    ctrl_init[7]  = 512u;        /* TRZ=512 */
    ctrl_init[24] = 160u << 16;  /* OFX=160.0 */
    ctrl_init[25] = 120u << 16;  /* OFY=120.0 */
    ctrl_init[26] = 256u;        /* H=256 */
    for (int r = 0; r < 32; ++r) {
        GTE_WriteCtrl(&cpu43, r, ctrl_init[r]);
        GTE_WriteCtrl(&cpu169, r, ctrl_init[r]);
    }
    /* V0=(+200, -100, 0), V1=(-200, +100, 0), V2=(0, +100, 0) */
    uint32_t v0 = (uint16_t)(int16_t)200 | ((uint32_t)(uint16_t)(int16_t)(-100) << 16);
    uint32_t v1 = (uint16_t)(int16_t)(-200) | ((uint32_t)(uint16_t)(int16_t)100 << 16);
    uint32_t v2 = (uint16_t)(int16_t)0 | ((uint32_t)(uint16_t)(int16_t)100 << 16);
    GTE_WriteData(&cpu43, 0, v0); GTE_WriteData(&cpu43, 2, v1); GTE_WriteData(&cpu43, 4, v2);
    GTE_WriteData(&cpu169, 0, v0); GTE_WriteData(&cpu169, 2, v1); GTE_WriteData(&cpu169, 4, v2);

    const uint32_t op_rtpt = 0x4A280030u; /* RTPT sf=1 lm=0 */
    const uint32_t op_nclip = 0x4A000006u; /* NCLIP */
    GTE_SetWidescreen(0);
    GTE_Execute(op_rtpt, &cpu43);
    GTE_SetWidescreen(1);
    GTE_Execute(op_rtpt, &cpu169);
    GTE_SetWidescreen(0);

    int16_t sx0_43  = (int16_t)(GTE_ReadData(&cpu43, 12) & 0xFFFFu);
    int16_t sy0_43  = (int16_t)(GTE_ReadData(&cpu43, 12) >> 16);
    int16_t sx0_169 = (int16_t)(GTE_ReadData(&cpu169, 12) & 0xFFFFu);
    int16_t sy0_169 = (int16_t)(GTE_ReadData(&cpu169, 12) >> 16);

    int16_t sx1_43  = (int16_t)(GTE_ReadData(&cpu43, 13) & 0xFFFFu);
    int16_t sy1_43  = (int16_t)(GTE_ReadData(&cpu43, 13) >> 16);
    int16_t sx1_169 = (int16_t)(GTE_ReadData(&cpu169, 13) & 0xFFFFu);
    int16_t sy1_169 = (int16_t)(GTE_ReadData(&cpu169, 13) >> 16);

    int16_t sx2_43  = (int16_t)(GTE_ReadData(&cpu43, 14) & 0xFFFFu);
    int16_t sx2_169 = (int16_t)(GTE_ReadData(&cpu169, 14) & 0xFFFFu);

    /* At H/TRZ = 0.5: 4:3 SX0=160+100=260, 16:9 SX0=160+75=235; SX1=160-100=60 vs 160-75=85; SX2=160 unchanged. */
    if (sx0_43 != 260 || sx0_169 != 235 || sx1_43 != 60 || sx1_169 != 85 ||
        sx2_43 != 160 || sx2_169 != 160 || sy0_43 != sy0_169 || sy1_43 != sy1_169 ||
        GTE_ReadData(&cpu43, 17) != GTE_ReadData(&cpu169, 17) ||
        GTE_ReadData(&cpu43, 18) != GTE_ReadData(&cpu169, 18) ||
        GTE_ReadData(&cpu43, 19) != GTE_ReadData(&cpu169, 19)) {
        fprintf(stderr, "Widescreen GTE mismatch: 4:3=(%d,%d,%d) 16:9=(%d,%d,%d)\n",
                sx0_43, sx1_43, sx2_43, sx0_169, sx1_169, sx2_169);
        return 1;
    }

    GTE_Execute(op_nclip, &cpu43);
    GTE_Execute(op_nclip, &cpu169);
    int32_t nc43 = (int32_t)GTE_ReadData(&cpu43, 24);
    int32_t nc169 = (int32_t)GTE_ReadData(&cpu169, 24);
    if ((nc43 > 0) != (nc169 > 0) || (nc43 < 0) != (nc169 < 0) || nc169 * 4 != nc43 * 3) {
        fprintf(stderr, "Widescreen NCLIP mismatch: 4:3=%d 16:9=%d\n", nc43, nc169);
        return 1;
    }
    puts("Opt-in 16:9 GTE widescreen projection checks passed.");
    return 0;
}
