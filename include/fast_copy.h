/*
 * EmotionPSX — 16-byte aligned 128/256-byte bulk copy helpers for PS2 EE.
 * Uses R5900 128-bit quadword LQ/SQ with software cache prefetch.
 */
#ifndef EMOTION_FAST_COPY_H
#define EMOTION_FAST_COPY_H

#include <stdint.h>
#include <string.h>

#ifdef _EE

static inline void ee_copy_64(void *dst, const void *src)
{
    __asm__ volatile(
        "lq $12,  0(%[s])\n"
        "lq $13, 16(%[s])\n"
        "lq $14, 32(%[s])\n"
        "lq $15, 48(%[s])\n"
        "sq $12,  0(%[d])\n"
        "sq $13, 16(%[d])\n"
        "sq $14, 32(%[d])\n"
        "sq $15, 48(%[d])\n"
        :
        : [d] "r"(dst), [s] "r"(src)
        : "$12", "$13", "$14", "$15", "memory"
    );
}

static inline void fast_copy_128(void *dst, const void *src, const void *prefetch_src)
{
    __asm__ volatile(
        "pref 0,  0(%[pf])\n"
        "pref 0, 64(%[pf])\n"
        : : [pf] "r"(prefetch_src)
    );
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    ee_copy_64(d, s);
    ee_copy_64(d + 64, s + 64);
}

static inline void fast_copy_256(void *dst, const void *src, const void *prefetch_src)
{
    __asm__ volatile(
        "pref 0,   0(%[pf])\n"
        "pref 0,  64(%[pf])\n"
        "pref 0, 128(%[pf])\n"
        "pref 0, 192(%[pf])\n"
        : : [pf] "r"(prefetch_src)
    );
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    ee_copy_64(d,       s);
    ee_copy_64(d +  64, s +  64);
    ee_copy_64(d + 128, s + 128);
    ee_copy_64(d + 192, s + 192);
}

#else

static inline void fast_copy_128(void *dst, const void *src, const void *prefetch_src)
{
    (void)prefetch_src;
    memcpy(dst, src, 128u);
}

static inline void fast_copy_256(void *dst, const void *src, const void *prefetch_src)
{
    (void)prefetch_src;
    memcpy(dst, src, 256u);
}

#endif /* _EE */

#endif /* EMOTION_FAST_COPY_H */
