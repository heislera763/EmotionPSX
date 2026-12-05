/* PS1 Motion Decoder (MDEC) — SCPH-5501 fixed-point IDCT & YUV->RGB with EE MMI */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ee-profile.h"
#include "emotion.h"
#include "jit-publish.h"
#include "mdec.h"

enum {
    MDEC_EOD          = 0xFE00u,
    MDEC_IN_BUF_HW    = 8192u,
    MDEC_FIFO_THRESH  = 64,
    MDEC0_STP         = 0x02000000u,
    MDEC1_BUSY        = 0x20000000u,
    MDEC1_STP         = 0x00800000u,
    MDEC1_RESET       = 0x80000000u,
    MDEC_OUT_MAX      = 16 * 16 * 3,
};

enum {
    FIFO_IDLE = 0,
    FIFO_QUANT,
    FIFO_SCALE,
    FIFO_DATA,
};

static const unsigned block_byte_size[4] = { 32u, 64u, 768u, 512u };

static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

static struct {
    uint32_t reg0;
    uint32_t reg1;
    const uint16_t *rl;
    const uint16_t *rl_end;
    uint8_t *partial_pos;
    _Alignas(4) uint8_t out_buf[MDEC_OUT_MAX];
    struct { uint32_t adr, bcr, chcr; } deferred_dma1;
    int out_pos, out_end;
    int remaining_words;
    int fifo_mode, fifo_rem;
    int qt_pos, qt_uv, scale_pos;
    uint8_t  qt_stage[128];
    uint16_t scale_stage[64];
} mdec;

static uint8_t quant_tbl[2][64];
static _Alignas(16) int16_t col_scale[64];
static _Alignas(16) int16_t row_scale[64];
static int uniform_dc;

static uint16_t manual_in[MDEC_IN_BUF_HW];
static int manual_in_len;

#ifdef _EE
extern void mdec_idct_axis(const int16_t *column, const int16_t *weights,
                           void *out, int final, unsigned terms);
extern void mdec_rgb24_quadrant(const int *luma, const int *cr,
                                const int *cb, uint8_t *out);
#endif

static inline int wrap17(int sum)
{
    return (int)(((unsigned)sum + 65536u) & 0x1FFFFu) - 65536;
}

static inline int clamp_sample(int sum)
{
    int v = (wrap17(sum) + 128) >> 8;
    return v < -128 ? -128 : v > 127 ? 127 : v;
}

static void idct_8x8(const int16_t *coeff, int *pixels,
                     unsigned col_mask, const uint8_t height[8], int horiz_only)
{
    _Alignas(16) int16_t tmp[64];
#ifdef _EE
    unsigned width = 32u - (unsigned)__builtin_clz(col_mask);
    for (unsigned x = 0; x < width; ++x) {
        if (!(col_mask & (1u << x))) {
            memset(tmp + 8u * x, 0, 8u * sizeof *tmp);
        } else if (height[x] == 1u && uniform_dc) {
            int v = wrap17((coeff[x] * col_scale[0]) >> 7) >> 4;
            for (int y = 0; y < 8; ++y)
                tmp[x * 8u + (unsigned)y] = (int16_t)v;
        } else {
            mdec_idct_axis(coeff + x, col_scale, tmp + 8u * x, 0, height[x]);
        }
    }
    unsigned rows = (horiz_only && uniform_dc) ? 1u : 8u;
    for (unsigned y = 0; y < rows; ++y) {
        if (width == 1u && uniform_dc) {
            int v = clamp_sample((tmp[y] * row_scale[0]) >> 7);
            for (int x = 0; x < 8; ++x)
                pixels[y * 8u + (unsigned)x] = v;
        } else {
            mdec_idct_axis(tmp + y, row_scale, pixels + y * 8u, 1, width);
        }
    }
    if (rows == 1u) {
        for (int y = 1; y < 8; ++y)
            memcpy(pixels + 8 * y, pixels, 8u * sizeof *pixels);
    }
#else
    (void)horiz_only;
    for (int x = 0; x < 8; ++x) {
        for (int y = 0; y < 8; ++y) {
            int sum = (coeff[x] * col_scale[y]) >> 7;
            if (col_mask & (1u << x)) {
                for (int z = 1; z < height[x]; ++z)
                    sum += (coeff[z * 8 + x] * col_scale[z * 8 + y]) >> 7;
            }
            tmp[y * 8 + x] = (int16_t)(wrap17(sum) >> 4);
        }
    }
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            int sum = 0;
            for (int z = 0; z < 8; ++z)
                sum += (tmp[y * 8 + z] * row_scale[z * 8 + x]) >> 7;
            pixels[y * 8 + x] = clamp_sample(sum);
        }
    }
#endif
}

static int dequant_coeff(unsigned word, unsigned q, unsigned weight, unsigned idx)
{
    int level = (int)((word & 1023u) ^ 512u) - 512;
    if (!q)
        return level * 4;
    int val = level * (int)weight;
    if (idx)
        val = (val * (int)q + (level < 0 ? 0 : 4)) >> 3;
    int half = 2 * val + (val < 0) - (val > 0);
    return half < -2047 ? -2047 : half > 2047 ? 2047 : half;
}

static void fill_dc_block(int *pixels, int dc)
{
    int col = wrap17((dc * col_scale[0]) >> 7) >> 4;
    int val = clamp_sample((col * row_scale[0]) >> 7);
#ifdef _EE
    int *dst = pixels;
    uint64_t quad;
    __asm__ volatile(
        "pextlw %[q], %[v], %[v]\n\t"
        "pcpyld %[q], %[q], %[q]\n\t"
        ".rept 16\n\t"
        "sq %[q], 0(%[d])\n\t"
        "addiu %[d], %[d], 16\n\t"
        ".endr"
        : [q] "=&r"(quad), [d] "+r"(dst) : [v] "r"(val) : "memory");
#else
    for (int i = 0; i < 64; ++i)
        pixels[i] = val;
#endif
}

static int decode_rle_blocks(int *pixels, int count)
{
    const uint16_t *rl = mdec.rl;
    for (int b = 0; b < count; ++b, pixels += 64) {
        while (rl != mdec.rl_end && *rl == MDEC_EOD)
            ++rl;
        if (rl == mdec.rl_end)
            return 0;

        unsigned word = *rl++;
        unsigned q = word >> 10;
        const uint8_t *qt = quant_tbl[count == 6 && b < 2];
        int dc = dequant_coeff(word, q, qt[0], 0u);
        if (rl == mdec.rl_end)
            return 0;

        word = *rl++;
        unsigned k = (word >> 10) + 1u;
        if (k >= 64u && uniform_dc) {
            fill_dc_block(pixels, dc);
            continue;
        }

        _Alignas(16) int16_t coeff[64];
#ifdef _EE
        __asm__ volatile(
            ".irp off,0,16,32,48,64,80,96,112\n\t"
            "sq $zero, \\off(%0)\n\t"
            ".endr" : : "r"(coeff) : "memory");
#else
        memset(coeff, 0, sizeof coeff);
#endif
        unsigned col_mask = 1u, coords = 0u;
        uint8_t height[8] = {1};
        coeff[0] = (int16_t)dc;
        while (k < 64u) {
            unsigned pos = q ? (unsigned)zigzag[k] : k;
            coeff[pos] = (int16_t)dequant_coeff(word, q, qt[k], k);
            col_mask |= 1u << (pos & 7u);
            height[pos & 7u] = (uint8_t)((pos >> 3) + 1u);
            coords |= pos;
            if (k == 63u)
                break;
            if (rl == mdec.rl_end)
                return 0;
            word = *rl++;
            k += (word >> 10) + 1u;
        }
        idct_8x8(coeff, pixels, col_mask, height, coords < 8u);
    }
    mdec.rl = rl;
    return 1;
}

typedef struct { int r, g, b; } chroma_delta_t;

static inline chroma_delta_t chroma_from_crcb(int cr, int cb)
{
    return (chroma_delta_t){ 359 * cr, -88 * cb + ((-183 * cr) & ~31), 454 * cb };
}

static inline int yuv_channel(int y, int delta, unsigned bits)
{
    int wrapped = wrap17(y * 256 + delta);
    unsigned shift = 16u - bits;
    int level = (wrapped + 32768 + (1 << (shift - 1u))) >> shift;
    int hi = (1 << bits) - 1;
    return level < 0 ? 0 : level > hi ? hi : level;
}

static inline uint16_t pack_rgb15(int y, chroma_delta_t c, uint16_t stp_flag)
{
    return (uint16_t)((yuv_channel(y, c.r, 5u) |
                       (yuv_channel(y, c.g, 5u) << 5) |
                       (yuv_channel(y, c.b, 5u) << 10)) ^ stp_flag);
}

static void convert_rgb15(const int *blk, uint16_t *out)
{
    uint16_t stp = (mdec.reg0 & MDEC0_STP) ? 0x8000u : 0u;
    for (int row = 0; row < 16; row += 2) {
        const int *cr = blk + row * 4;
        const int *cb = cr + 64;
        const int *ybase = blk + (row < 8 ? 2 : 4) * 64 + (row & 7) * 8;
        for (int x = 0; x < 16; x += 2) {
            const int *luma = ybase + (x / 8) * 64 + (x & 7);
            chroma_delta_t c = chroma_from_crcb(cr[x / 2], cb[x / 2]);
            uint16_t *dst = out + row * 16 + x;
            dst[0]  = pack_rgb15(luma[0], c, stp);
            dst[1]  = pack_rgb15(luma[1], c, stp);
            dst[16] = pack_rgb15(luma[8], c, stp);
            dst[17] = pack_rgb15(luma[9], c, stp);
        }
    }
}

static void convert_rgb24(const int *blk, uint8_t *out)
{
#ifdef _EE
    for (unsigned q = 0; q < 4u; ++q) {
        unsigned c_off = (q >> 1) * 32u + (q & 1u) * 4u;
        unsigned o_off = (q >> 1) * 8u * 48u + (q & 1u) * 24u;
        mdec_rgb24_quadrant(blk + (q + 2u) * 64u, blk + c_off, blk + c_off + 64u, out + o_off);
    }
#else
    for (int row = 0; row < 16; ++row) {
        const int *cr = blk + (row / 2) * 8;
        const int *cb = cr + 64;
        const int *ybase = blk + (row < 8 ? 2 : 4) * 64 + (row & 7) * 8;
        for (int x = 0; x < 16; x += 2) {
            chroma_delta_t c = chroma_from_crcb(cr[x / 2], cb[x / 2]);
            const int *luma = ybase + (x / 8) * 64 + (x & 7);
            for (int i = 0; i < 2; ++i) {
                *out++ = (uint8_t)yuv_channel(luma[i], c.r, 8u);
                *out++ = (uint8_t)yuv_channel(luma[i], c.g, 8u);
                *out++ = (uint8_t)yuv_channel(luma[i], c.b, 8u);
            }
        }
    }
#endif
}

static void convert_mono8(const int *blk, uint8_t *out, int signed_out)
{
    uint8_t bias = signed_out ? 0u : 128u;
    for (int i = 0; i < 64; ++i)
        out[i] = (uint8_t)((uint8_t)blk[i] ^ bias);
}

static inline unsigned mono_nibble(int s)
{
    int v = (s + 8) >> 4;
    return (unsigned)(v > 7 ? 7 : v) & 15u;
}

static void convert_mono4(const int *blk, uint8_t *out, int signed_out)
{
    uint8_t bias = signed_out ? 0u : 0x88u;
    for (int i = 0; i < 64; i += 2)
        out[i / 2] = (uint8_t)((mono_nibble(blk[i]) | (mono_nibble(blk[i + 1]) << 4)) ^ bias);
}

static int decode_macroblock(uint8_t *out, int depth, int signed_out)
{
    _Alignas(16) int samples[6 * 64];
    if (!decode_rle_blocks(samples, depth < 2 ? 1 : 6))
        return 0;

    if (depth == 0) {
        convert_mono4(samples, out, signed_out);
    } else if (depth == 1) {
        convert_mono8(samples, out, signed_out);
    } else {
        if (depth == 2)
            convert_rgb24(samples, out);
        else
            convert_rgb15(samples, (uint16_t *)out);

        if (signed_out) {
            uint32_t mask = (depth == 2) ? 0x80808080u : 0x42104210u;
            unsigned bytes = block_byte_size[depth];
            for (unsigned i = 0; i < bytes; i += 4u) {
                uint32_t w;
                memcpy(&w, out + i, 4u);
                w ^= mask;
                memcpy(out + i, &w, 4u);
            }
        }
    }
    return 1;
}

static void raster_to_quadrants(uint8_t *pixels, unsigned bpp)
{
    uint8_t src_copy[MDEC_OUT_MAX];
    unsigned row_bytes = 8u * bpp;
    memcpy(src_copy, pixels, 256u * bpp);
    for (unsigned q = 0; q < 4u; ++q) {
        const uint8_t *src = src_copy + ((q / 2u) * 16u + (q & 1u)) * row_bytes;
        for (unsigned row = 0; row < 8u; ++row) {
            memcpy(pixels, src + row * 2u * row_bytes, row_bytes);
            pixels += row_bytes;
        }
    }
}

static inline void skip_eod_padding(void)
{
    while (mdec.rl && mdec.rl < mdec.rl_end && *mdec.rl == MDEC_EOD)
        ++mdec.rl;
}

static void decode_manual_block(void)
{
    int depth = (int)((mdec.reg0 >> 27) & 3u);
    int signed_out = (int)((mdec.reg0 >> 26) & 1u);

    skip_eod_padding();
    if (!mdec.rl || mdec.rl >= mdec.rl_end) {
        mdec.out_pos = mdec.out_end = 0;
        if (!mdec.remaining_words)
            mdec.reg1 &= ~MDEC1_BUSY;
        return;
    }

    mdec.out_end = 0;
    if (!decode_macroblock(mdec.out_buf, depth, signed_out))
        return;
    if (depth >= 2)
        raster_to_quadrants(mdec.out_buf, depth == 2 ? 3u : 2u);
    mdec.out_end = (int)block_byte_size[depth];
    skip_eod_padding();
    mdec.out_pos = 0;
}

void MDEC_Init(void)
{
    memset(&mdec, 0, sizeof mdec);
    memset(quant_tbl, 0, sizeof quant_tbl);
    memset(col_scale, 0, sizeof col_scale);
    memset(row_scale, 0, sizeof row_scale);
    uniform_dc = 1;
    manual_in_len = 0;
}

void MDEC_WriteCommand(uint32_t data)
{
    if (mdec.fifo_mode == FIFO_DATA) {
        if (manual_in_len + 2 <= (int)MDEC_IN_BUF_HW) {
            manual_in[manual_in_len++] = (uint16_t)(data & 0xFFFFu);
            manual_in[manual_in_len++] = (uint16_t)(data >> 16);
            mdec.rl_end = manual_in + manual_in_len;
        }
        if (mdec.remaining_words > 0 && --mdec.remaining_words == 0)
            mdec.fifo_mode = FIFO_IDLE;
        return;
    }
    if (mdec.fifo_mode == FIFO_QUANT) {
        if (mdec.qt_pos + 4 <= (int)sizeof mdec.qt_stage) {
            mdec.qt_stage[mdec.qt_pos + 0] = (uint8_t)data;
            mdec.qt_stage[mdec.qt_pos + 1] = (uint8_t)(data >> 8);
            mdec.qt_stage[mdec.qt_pos + 2] = (uint8_t)(data >> 16);
            mdec.qt_stage[mdec.qt_pos + 3] = (uint8_t)(data >> 24);
            mdec.qt_pos += 4;
        }
        if (--mdec.fifo_rem <= 0) {
            memcpy(quant_tbl[0], mdec.qt_stage, 64u);
            if (mdec.qt_uv)
                memcpy(quant_tbl[1], mdec.qt_stage + 64, 64u);
            mdec.fifo_mode = FIFO_IDLE;
        }
        return;
    }
    if (mdec.fifo_mode == FIFO_SCALE) {
        if (mdec.scale_pos + 2 <= 64) {
            mdec.scale_stage[mdec.scale_pos++] = (uint16_t)(data & 0xFFFFu);
            mdec.scale_stage[mdec.scale_pos++] = (uint16_t)(data >> 16);
        }
        if (--mdec.fifo_rem <= 0) {
            uniform_dc = 1;
            for (int i = 0; i < 64; ++i) {
                int v = (int16_t)mdec.scale_stage[i];
                col_scale[i] = (int16_t)(v >> 3);
                row_scale[i] = (int16_t)(v >> 4);
                if (i < 8 && col_scale[i] != col_scale[0])
                    uniform_dc = 0;
            }
            mdec.fifo_mode = FIFO_IDLE;
        }
        return;
    }

    mdec.reg0 = data;
    switch ((data >> 29) & 7u) {
    case 1:
        mdec.reg1 |= MDEC1_BUSY;
        mdec.remaining_words = (int)(data & 0xFFFFu);
        if (!mdec.remaining_words)
            mdec.remaining_words = 0x10000;
        mdec.out_pos = mdec.out_end = 0;
        mdec.partial_pos = NULL;
        manual_in_len = 0;
        mdec.rl = manual_in;
        mdec.rl_end = manual_in;
        mdec.fifo_mode = FIFO_DATA;
        break;
    case 2:
        mdec.fifo_mode = FIFO_QUANT;
        mdec.qt_uv = (int)(data & 1u);
        mdec.fifo_rem = mdec.qt_uv ? 32 : 16;
        mdec.qt_pos = 0;
        break;
    case 3:
        mdec.fifo_mode = FIFO_SCALE;
        mdec.fifo_rem = 32;
        mdec.scale_pos = 0;
        break;
    default:
        break;
    }
}

uint32_t MDEC_ReadData(void)
{
    if (mdec.out_pos >= mdec.out_end) {
        if (mdec.rl && mdec.rl < mdec.rl_end)
            decode_manual_block();
        else
            return 0u;
    }
    if (mdec.out_pos >= mdec.out_end)
        return 0u;

    uint32_t word;
    memcpy(&word, mdec.out_buf + mdec.out_pos, 4u);
    mdec.out_pos += 4;
    if (mdec.out_pos >= mdec.out_end && (!mdec.rl || mdec.rl >= mdec.rl_end))
        mdec.reg1 &= ~MDEC1_BUSY;
    return word;
}

void MDEC_WriteControl(uint32_t data)
{
    if (data & MDEC1_RESET) {
        mdec.reg0 = mdec.reg1 = 0u;
        mdec.rl = mdec.rl_end = NULL;
        mdec.deferred_dma1.adr = 0u;
        mdec.partial_pos = NULL;
        mdec.out_pos = mdec.out_end = 0;
        mdec.remaining_words = 0;
        mdec.fifo_mode = FIFO_IDLE;
        manual_in_len = 0;
    }
}

uint32_t MDEC_ReadStatus(void)
{
    if (mdec.fifo_mode == FIFO_DATA && mdec.out_pos >= mdec.out_end &&
        mdec.rl && mdec.rl < mdec.rl_end) {
        int avail = (int)(mdec.rl_end - mdec.rl);
        if (avail >= MDEC_FIFO_THRESH || mdec.remaining_words <= 0)
            decode_manual_block();
    }

    uint32_t st = mdec.reg1 & ~0xFFFFu;
    int has_out = mdec.partial_pos || (mdec.out_pos < mdec.out_end) ||
                  (mdec.fifo_mode != FIFO_DATA && mdec.rl && mdec.rl < mdec.rl_end);
    st = has_out ? (st & ~0x80000000u) : (st | 0x80000000u);
    st = (mdec.out_pos < mdec.out_end) ? (st | 0x40000000u) : (st & ~0x40000000u);
    st = (st & MDEC1_BUSY) ? (st | 0x18000000u) : (st & ~0x18000000u);

    uint32_t depth = (mdec.reg0 >> 27) & 3u;
    uint32_t sign  = (mdec.reg0 >> 26) & 1u;
    uint32_t stp   = (mdec.reg0 >> 25) & 1u;
    st = (st & ~0x07800000u) | (depth << 25) | (sign << 24) | (stp << 23);

    if (!(st & MDEC1_BUSY) || (mdec.fifo_mode == FIFO_DATA && manual_in_len == 0))
        st |= 4u << 16;

    unsigned cmd = mdec.reg0 >> 29;
    if (cmd == 2u || cmd == 3u) {
        st |= (uint32_t)(mdec.fifo_rem - 1) & 0xFFFFu;
        if (mdec.fifo_rem > 0)
            st |= MDEC1_BUSY;
    } else if (cmd == 1u) {
        st |= (uint32_t)(mdec.remaining_words - 1) & 0xFFFFu;
    } else {
        st |= mdec.reg0 & 0xFFFFu;
    }
    return st;
}

static void dma0_run(uint32_t adr, uint32_t bcr, uint32_t chcr)
{
    uint32_t bs = bcr & 0xFFFFu;
    uint32_t bc = (bcr >> 16) & 0xFFFFu;
    if (!bs) bs = 1u;
    if (!bc) bc = 1u;
    uint32_t words = bs * bc;

    if (chcr != 0x01000201u)
        return;

    mdec.reg1 |= MDEC1_STP;
    adr &= 0x1FFFFCu;
    if (adr + words * 4u > PSX_RAM_SIZE)
        return;

    const void *mem = psx_ram + adr;
    switch ((mdec.reg0 >> 29) & 7u) {
    case 1: {
        mdec.reg1 |= MDEC1_BUSY;
        unsigned take = words < (unsigned)mdec.remaining_words
                            ? words : (unsigned)mdec.remaining_words;
        mdec.remaining_words -= (int)take;
        mdec.rl = (const uint16_t *)mem;
        mdec.rl_end = mdec.rl + words * 2u;
        mdec.fifo_mode = FIFO_IDLE;
        mdec.out_pos = mdec.out_end = 0;
        skip_eod_padding();
        if (mdec.rl >= mdec.rl_end) {
            mdec.reg1 &= ~MDEC1_BUSY;
            break;
        }
        if (mdec.deferred_dma1.adr) {
            uint32_t da = mdec.deferred_dma1.adr;
            uint32_t db = mdec.deferred_dma1.bcr;
            uint32_t dc = mdec.deferred_dma1.chcr;
            mdec.deferred_dma1.adr = 0u;
            MDEC_DMA1(da, db, dc);
        }
        break;
    }
    case 2:
    case 3: {
        const uint32_t *src = (const uint32_t *)mem;
        for (uint32_t i = 0; i < words && mdec.fifo_rem > 0; ++i)
            MDEC_WriteCommand(src[i]);
        break;
    }
    default:
        break;
    }
}

void MDEC_DMA0(uint32_t adr, uint32_t bcr, uint32_t chcr)
{
    enum cost prev = profile_switch(COST_MDEC);
    dma0_run(adr, bcr, chcr);
    profile_switch(prev);
}

static void dma1_run(uint32_t adr, uint32_t bcr, uint32_t chcr)
{
    uint32_t bs = bcr & 0xFFFFu;
    uint32_t bc = (bcr >> 16) & 0xFFFFu;
    if (!bs) bs = 1u;
    if (!bc) bc = 1u;
    uint32_t words = bs * bc;

    if (chcr != 0x01000200u)
        return;

    if (!mdec.partial_pos &&
        (!(mdec.reg1 & MDEC1_BUSY) || !mdec.rl || mdec.rl >= mdec.rl_end)) {
        mdec.deferred_dma1.adr  = adr;
        mdec.deferred_dma1.bcr  = bcr;
        mdec.deferred_dma1.chcr = chcr;
        return;
    }

    adr &= 0x1FFFFCu;
    uint32_t rem = words * 4u;
    if (adr + rem > PSX_RAM_SIZE)
        return;

    uint8_t *dst = psx_ram + adr;
    int depth = (int)((mdec.reg0 >> 27) & 3u);
    int signed_out = (int)((mdec.reg0 >> 26) & 1u);
    unsigned blk_bytes = block_byte_size[depth];

    if (mdec.partial_pos) {
        unsigned avail = (unsigned)((mdec.out_buf + blk_bytes) - mdec.partial_pos);
        unsigned take = avail < rem ? avail : rem;
        memcpy(dst, mdec.partial_pos, take);
        dst += take;
        rem -= take;
        mdec.partial_pos += take;
        if (mdec.partial_pos == mdec.out_buf + blk_bytes)
            mdec.partial_pos = NULL;
    }

    while (rem >= blk_bytes && mdec.rl < mdec.rl_end) {
        if (!decode_macroblock(dst, depth, signed_out))
            break;
        dst += blk_bytes;
        rem -= blk_bytes;
        skip_eod_padding();
    }

    if (rem > 0u && rem < blk_bytes && mdec.rl < mdec.rl_end &&
        decode_macroblock(mdec.out_buf, depth, signed_out)) {
        memcpy(dst, mdec.out_buf, rem);
        mdec.partial_pos = mdec.out_buf + rem;
        dst += rem;
        skip_eod_padding();
    }

    if (dst != psx_ram + adr)
        jit_invalidate_ram_range(adr, (unsigned)(dst - (psx_ram + adr)));

    if (!mdec.partial_pos && (!mdec.rl || mdec.rl >= mdec.rl_end))
        mdec.reg1 &= ~MDEC1_BUSY;
}

void MDEC_DMA1(uint32_t adr, uint32_t bcr, uint32_t chcr)
{
    enum cost prev = profile_switch(COST_MDEC);
    dma1_run(adr, bcr, chcr);
    profile_switch(prev);
}

void MDEC_DMA1_Complete(void)
{
}
