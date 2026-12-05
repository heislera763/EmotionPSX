#include <stdint.h>

typedef union { uint64_t bits; double value; } binary64;
typedef union { uint32_t bits; float value; } binary32;

static unsigned initialized;
__attribute__((constructor)) static void witness_constructor(void)
{
    initialized = 1;
}

/* Volatile inputs exercise the linked N32 routines in the EE executable. */
unsigned ee_check_runtime(void)
{
    static const volatile binary64 one = { .bits = 0x3ff0000000000000ULL };
    static const volatile binary64 three = { .bits = 0x4008000000000000ULL };
    static const volatile binary64 half_ulp = { .bits = 0x3ca0000000000000ULL };
    static const volatile binary64 tiny = { .bits = 1 };
    static const volatile binary64 nan = { .bits = 0x7ff8000000000001ULL };
    static const volatile binary32 fraction = { .bits = 0xbf400000 };
    static const volatile int64_t negative = -9007199254740993LL;
    static const volatile uint64_t large = 0xffffffffffffffffULL;
    static const volatile uint64_t divisor = 0x100000001ULL;
    static const volatile uint64_t bit = 1ULL << 47;
    unsigned errors = 0;

    if (!initialized) errors |= 1u;
    if ((binary64){ .value = one.value / three.value }.bits != 0x3fd5555555555555ULL ||
        (binary64){ .value = three.value * three.value }.bits != 0x4022000000000000ULL)
        errors |= 2u;
    if ((binary64){ .value = one.value + half_ulp.value }.bits != one.bits ||
        (binary64){ .value = tiny.value + tiny.value }.bits != 2 ||
        (binary64){ .value = one.value - three.value }.bits != 0xc000000000000000ULL)
        errors |= 4u;
    if (!(one.value < three.value) || !(three.value >= one.value) ||
        nan.value == nan.value || nan.value < one.value || nan.value >= one.value)
        errors |= 8u;
    if ((binary64){ .value = (double)negative }.bits != 0xc340000000000000ULL ||
        (binary64){ .value = (double)large }.bits != 0x43f0000000000000ULL ||
        (int64_t)(one.value - three.value) != -2 || (uint64_t)three.value != 3)
        errors |= 16u;
    if ((binary64){ .value = fraction.value }.bits != 0xbfe8000000000000ULL ||
        (binary32){ .value = one.value / three.value }.bits != 0x3eaaaaab)
        errors |= 32u;
    if (large / divisor != 0xffffffffu || large % divisor != 0 ||
        divisor * divisor != 0x200000001ULL ||
        __builtin_ctzll(bit) != 47 || __builtin_clzll(bit) != 16)
        errors |= 64u;
    return errors;
}
