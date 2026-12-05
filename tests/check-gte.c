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
    return failed != 0;
}
