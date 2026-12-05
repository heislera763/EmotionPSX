#ifndef PS2_PACKED_RGB_H
#define PS2_PACKED_RGB_H
#include <stdint.h>
#include <string.h>

static inline unsigned packed_source_byte(unsigned byte, unsigned src_pixels, unsigned dst_pixels)
{
    const unsigned index = ((2 * (byte / 3) + 1) * src_pixels) / (2 * dst_pixels);
    return 3 * index + byte % 3;
}

static inline __attribute__((always_inline)) void expand_packed_period(
    uint8_t *out, const uint16_t *source, unsigned src_pixels, unsigned dst_pixels)
{
    const uint8_t *bytes = (const uint8_t *)source;
    /* Each period has fixed indices. Four destination bytes either copy
     * a contiguous source word or straddle the repeat of one RGB triplet. */
#pragma GCC unroll 60
    for (unsigned i = 0; i < dst_pixels * 3; i += 4) {
        const unsigned first = packed_source_byte(i, src_pixels, dst_pixels);
        const unsigned last = packed_source_byte(i + 3, src_pixels, dst_pixels);
        uint32_t word;
        if (last == first + 3) {
#ifdef _EE
            __asm__("lwl %0,%1\n\tlwr %0,%2" : "=&r"(word)
                    : "m"(bytes[first + 3]), "m"(*(const uint8_t (*)[4])(bytes + first)));
#else
            memcpy(&word, bytes + first, 4);
#endif
        } else {
            const unsigned pixel = first - first % 3;
            uint32_t rgb;
            if (pixel & 1)
                rgb = bytes[pixel] | ((uint32_t)source[(pixel + 1) / 2] << 8);
            else
                rgb = source[pixel / 2] | ((uint32_t)bytes[pixel + 2] << 16);
            if (first % 3 == 0) word = rgb | (rgb << 24);
            else if (first % 3 == 1) word = (rgb >> 8) | (rgb << 16);
            else word = (rgb >> 16) | (rgb << 8);
        }
        memcpy(out + i, &word, 4);
    }
}

/* Each period starts on a source halfword and an aligned destination word. */
static inline void expand_packed_row(uint8_t *dest, const uint16_t *source, unsigned width)
{
    if (width == 368) {
        for (unsigned i = 0; i < 8; ++i)
            expand_packed_period(dest + 240 * i, source + 69 * i, 46, 80);
    } else {
        for (unsigned i = 0; i < 32; ++i)
            expand_packed_period(dest + 60 * i, source + 24 * i, 16, 20);
    }
}
#endif
