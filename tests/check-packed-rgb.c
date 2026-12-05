#include "packed-rgb.h"
#include <stdio.h>

/* Pattern every byte independently to catch channel swaps and cross-pixel
 * reads. Include both halfword alignments within each word and every quadword. */
int main(void)
{
    _Alignas(16) uint16_t source[8 + 512 * 3 / 2];
    _Alignas(16) uint8_t output[4 + 640 * 3 + 4];
    uint32_t state = 1;
    uint8_t *bytes = (uint8_t *)source;
    for (unsigned i = 0; i < sizeof source; ++i) {
        state = state * 1664525 + 1013904223;
        bytes[i] = state >> 24;
    }
    for (unsigned width = 368; width <= 512; width += 144) {
        for (unsigned start = 0; start < 8; ++start) {
            memset(output, 0x9b, sizeof output);
            expand_packed_row(output + 4, source + start, width);
            for (unsigned i = 0; i < sizeof output; ++i) {
                uint8_t expected = 0x9b;
                if (i >= 4 && i < 4 + 640 * 3) {
                    unsigned pixel = (i - 4) / 3;
                    unsigned src = (width * pixel + width / 2) / 640;
                    expected = bytes[start * 2 + 3 * src + (i - 4) % 3];
                }
                if (output[i] != expected) {
                    printf("Packed %u at offset %u byte %u: %02x expected %02x\n",
                           width, start, i, output[i], expected);
                    return 1;
                }
            }
        }
    }
    puts("Packed RGB rows matched every destination byte at all eight halfword alignments.");
    return 0;
}
