#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "jit-publish.h"
#include "mdec.h"

enum { QUANT = 0x1000, SCALE = 0x1080, RLE = 0x1100, OUTPUT = 0x2f80, BLOCK_BYTES = 16 * 16 * 3 };
enum output_request { OUTPUT_WHOLE, OUTPUT_SPLIT, OUTPUT_OVERSIZED };
static uint32_t ram[512 * 1024];
uint8_t *psx_ram = (uint8_t *)ram;
static unsigned invalidated_end;

void jit_invalidate_ram_range(unsigned start, unsigned bytes)
{
    assert(start == invalidated_end && bytes <= OUTPUT + BLOCK_BYTES - start && bytes);
    invalidated_end += bytes;
}

static void decode(int use_dma, int output_first, enum output_request request, unsigned input_words)
{
    MDEC_Init();
    MDEC_WriteControl(0x80000000);
    MDEC_WriteControl(0x60000000);
    MDEC_WriteCommand(0x40000001); /* Quantization tables, Y and UV. */
    if (use_dma) {
        MDEC_DMA0(QUANT, 0x00010008, 0x01000201);
        MDEC_DMA0(QUANT + 32, 0x00010018, 0x01000201);
    } else {
        for (unsigned i = 0; i < 32; ++i) MDEC_WriteCommand(ram[QUANT / 4 + i]);
    }
    MDEC_WriteCommand(0x60000000); /* Scale table. */
    if (use_dma) {
        MDEC_WriteCommand(ram[SCALE / 4]);
        MDEC_DMA0(SCALE + 4, 0x0001001f, 0x01000201);
    } else {
        for (unsigned i = 0; i < 32; ++i) MDEC_WriteCommand(ram[SCALE / 4 + i]);
    }
    memset(psx_ram + OUTPUT - 8, 0xad, BLOCK_BYTES + 16);
    invalidated_end = OUTPUT;
    MDEC_WriteCommand(0x32000000 | input_words); /* One RGB24 macroblock. */
    uint32_t first_request = request == OUTPUT_SPLIT ? 0x00010020 :
                             request == OUTPUT_OVERSIZED ? 0x00010180 : 0x000100c0;
    if (output_first) MDEC_DMA1(OUTPUT, first_request, 0x01000200);
    MDEC_DMA0(RLE, 0x00010000 | input_words, 0x01000201);
    if (!output_first) MDEC_DMA1(OUTPUT, first_request, 0x01000200);
    if (request == OUTPUT_SPLIT) {
        assert(!(MDEC_ReadStatus() & 0x80000000));
        MDEC_DMA1(OUTPUT + 128, 0x00010020, 0x01000200);
        assert(!(MDEC_ReadStatus() & 0x80000000));
        MDEC_DMA1(OUTPUT + 256, 0x00040020, 0x01000200);
        assert(MDEC_ReadStatus() & 0x80000000);
    }
    assert(!(MDEC_ReadStatus() & 0x20000000)); /* Command busy clears after the last output. */
    assert(invalidated_end == OUTPUT + BLOCK_BYTES);
    for (unsigned i = 0; i < 8; ++i) {
        assert(psx_ram[OUTPUT - 8 + i] == 0xad);
        assert(psx_ram[OUTPUT + BLOCK_BYTES + i] == 0xad);
    }
}

/* Steady status words from SCPH-5501 mdecout/01REG and 02TBL.
 * Mixed DMA/CPU writes must consume the same parameter countdown. */
static void check_status_counts(void)
{
    MDEC_Init();
    MDEC_WriteControl(0x80000000);
    assert(MDEC_ReadStatus() == 0x80040000);
    MDEC_WriteCommand(0x1e001234);
    assert(MDEC_ReadStatus() == 0x87841234);
    MDEC_WriteCommand(0x5e000001);
    assert(MDEC_ReadStatus() == 0xa784001f);
    MDEC_DMA0(QUANT, 0x0001001f, 0x01000201);
    assert(MDEC_ReadStatus() == 0xa7840000);
    MDEC_WriteCommand(0x5678);  /* Last table word. */
    assert((MDEC_ReadStatus() & 0xffff) == 0xffff);
    MDEC_WriteCommand(0x5678);  /* Now a new command. */
    assert(MDEC_ReadStatus() == 0x80045678);
    MDEC_WriteCommand(0x38000020);
    MDEC_DMA0(RLE, 0x00010020, 0x01000201);
    assert((MDEC_ReadStatus() & 0xffff) == 0xffff);
}

static void check_manual_tail(void)
{
    MDEC_Init();
    MDEC_WriteCommand(0x32000020);
    for (unsigned i = 0; i < 32; ++i)
        MDEC_WriteCommand(ram[RLE / 4 + i]);
    assert(MDEC_ReadStatus() & 0x20000000);
    for (unsigned i = 0; i < BLOCK_BYTES / 4; ++i)
        MDEC_ReadData();
    assert((MDEC_ReadStatus() & 0xa0000000) == 0x80000000);
}

static void check_rgb15_tail(void)
{
    MDEC_Init();
    MDEC_WriteCommand(0x38000020);
    invalidated_end = OUTPUT;
    MDEC_DMA0(RLE, 0x00010020, 0x01000201);
    MDEC_DMA1(OUTPUT, 0x00040020, 0x01000200);
    assert(invalidated_end == OUTPUT + 16 * 16 * 2);
    assert((MDEC_ReadStatus() & 0xa0000000) == 0x80000000);
}

/* Four SCPH-5501 06FMD vectors. Include saturated and wrapped color sums,
 * and a positive odd luma whose transform rounds down. */
static void check_color_words(void)
{
    static const struct {
        int cr, cb, y;
        uint32_t rgb24, rgb15;
    } vectors[] = {
        {-256, -64, 0, 0x0047e700, 0x27a027a0},
        {-256, -256, -128, 0x00ffc800, 0x7f207f20},
        {255, -256, -128, 0xf2ff11f2, 0x7c5e7c5e},
        {0, 0, 127, 0xbfbfbfbf, 0x63186318}
    };
    MDEC_Init();
    MDEC_WriteCommand(0x40000001);
    for (unsigned i = 0; i < 32; ++i) MDEC_WriteCommand(0x04040404);
    MDEC_WriteCommand(0x60000000);
    for (unsigned i = 0; i < 32; ++i)
        MDEC_WriteCommand(i < 4 ? 0x5a825a82 : 0);
    for (unsigned v = 0; v < sizeof vectors / sizeof vectors[0]; ++v) {
        for (unsigned depth = 2; depth <= 3; ++depth) {
            for (unsigned sign = 0; sign <= 1; ++sign) {
                MDEC_WriteCommand(0x20000006 | (depth << 27) | (sign << 26));
                for (unsigned block = 0; block < 6; ++block) {
                    int dc = block == 0 ? vectors[v].cr : block == 1 ? vectors[v].cb : vectors[v].y;
                    MDEC_WriteCommand(0xfe000400u | ((unsigned)dc & 1023));
                    if (block == 0) {
                        assert(MDEC_ReadStatus() & 0x80000000);
                        (void)MDEC_ReadData(); /* A premature read must preserve the input. */
                    }
                }
                uint32_t expected = depth == 2 ? vectors[v].rgb24 : vectors[v].rgb15;
                if (sign) expected ^= depth == 2 ? 0x80808080u : 0x42104210u;
                unsigned words = depth == 2 ? 192 : 128;
                for (unsigned i = 0; i < words; ++i) {
                    uint32_t value = MDEC_ReadData();
                    if (i % (words / 4) == 0) assert(value == expected);
                }
            }
        }
    }
}

int main(void)
{
    uint8_t reference[BLOCK_BYTES];
    memset(psx_ram + QUANT, 8, 128);
    for (unsigned i = 0; i < 4; ++i) ram[SCALE / 4 + i] = 0x5a825a82;
    for (unsigned i = 0; i < 6; ++i) ram[RLE / 4 + i] = i < 2 ? 0xfe000400 : 0xfe000418;
    for (unsigned i = 6; i < 32; ++i) ram[RLE / 4 + i] = 0xfe00fe00;
    decode(0, 0, OUTPUT_WHOLE, 6);
    memcpy(reference, psx_ram + OUTPUT, sizeof reference);
    assert(reference[0] > 128 && reference[0] == reference[1] && reference[0] == reference[2]);
    decode(1, 0, OUTPUT_WHOLE, 6);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 1, OUTPUT_WHOLE, 6);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 0, OUTPUT_SPLIT, 6);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 1, OUTPUT_SPLIT, 6);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 0, OUTPUT_OVERSIZED, 6);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 0, OUTPUT_WHOLE, 32);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 0, OUTPUT_SPLIT, 32);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    decode(1, 1, OUTPUT_OVERSIZED, 32);
    assert(memcmp(reference, psx_ram + OUTPUT, sizeof reference) == 0);
    check_status_counts();
    check_manual_tail();
    check_rgb15_tail();
    check_color_words();
    return 0;
}
