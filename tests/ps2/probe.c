#include <debug.h>
#include <kernel.h>
#include <malloc.h>
#include <stdio.h>
#include <timer.h>
#include <unistd.h>
#include "fastmem.h"
#include "screen-report.h"
#include "store-window.h"

enum { RAM_VALUE = 0x12345678, SCRATCH_VALUE = 0x10203040, BIOS_VALUE = 0x50403020 };

/* The probe's store stays outside a branch delay slot so EPC can advance by
 * one instruction. The handler only intercepts that single instruction. */
volatile uint32_t tlb_mod_receipt[2];
void *tlb_mod_previous;
extern void tlb_mod_store(volatile uint32_t *address, uint32_t value);
extern void tlb_mod_handler(void);

__asm__(
    ".text\n"
    ".set push\n"
    ".set noreorder\n"
    ".globl tlb_mod_store\n"
    "tlb_mod_store:\n"
    "sw $a1, 0($a0)\n"
    "jr $ra\n"
    "nop\n"
    ".globl tlb_mod_handler\n"
    "tlb_mod_handler:\n"
    "mfc0 $k0, $14\n"
    "lui $k1, %hi(tlb_mod_store)\n"
    "addiu $k1, $k1, %lo(tlb_mod_store)\n"
    "bne $k0, $k1, 1f\n"
    "nop\n"
    "lui $k0, %hi(tlb_mod_receipt)\n"
    "addiu $k0, $k0, %lo(tlb_mod_receipt)\n"
    "mfc0 $k1, $8\n"
    "sw $k1, 0($k0)\n"
    "mfc0 $k1, $13\n"
    "sw $k1, 4($k0)\n"
    "mfc0 $k1, $14\n"
    "addiu $k1, $k1, 4\n"
    "mtc0 $k1, $14\n"
    "sync.p\n"
    "eret\n"
    "nop\n"
    "1:\n"
    "lui $k1, %hi(tlb_mod_previous)\n"
    "lw $k1, %lo(tlb_mod_previous)($k1)\n"
    "jr $k1\n"
    "nop\n"
    ".set pop\n");

enum { PROTECTION_TIMING_STORES = 4096 };

static unsigned time_stores(volatile uint32_t *address)
{
    unsigned start = cpu_ticks();
    for (unsigned i = 0; i < PROTECTION_TIMING_STORES; ++i)
        tlb_mod_store(address, i);
    return cpu_ticks() - start;
}

static unsigned check_write_protection(unsigned *trapped_ticks, unsigned *writable_ticks)
{
    enum { TLB_MODIFIED = 1, CAUSE_CODE = 0x7c };
    tlb_mod_previous = GetExceptionHandler(TLB_MODIFIED);
    if (!tlb_mod_previous) return 0;

    volatile uint32_t *first = (void *)GUEST_WINDOW;
    volatile uint32_t *second = (void *)(GUEST_WINDOW + GUEST_RAM_BYTES / 2);
    const uint32_t canary = first[0];
    unsigned checks = 0;
    SetVTLBRefillHandler(TLB_MODIFIED, tlb_mod_handler);
    if (GetExceptionHandler(TLB_MODIFIED) != (void *)tlb_mod_handler) {
        SetVTLBRefillHandler(TLB_MODIFIED, tlb_mod_previous);
        return 0;
    }
    draw_report("EE1MOD");
    if (fastmem_set_ram_writable(0, 0) == 0) {
        for (unsigned i = 0; i < 4; ++i) {
            volatile uint32_t *alias = first + i * GUEST_RAM_BYTES / sizeof *first;
            tlb_mod_receipt[0] = tlb_mod_receipt[1] = 0;
            tlb_mod_store(alias, ~canary);
            if (tlb_mod_receipt[0] == (uintptr_t)alias &&
                (tlb_mod_receipt[1] & CAUSE_CODE) == (TLB_MODIFIED << 2) &&
                first[0] == canary)
                checks |= 1u << i;
        }
        const uint32_t other = second[0];
        tlb_mod_receipt[0] = 0;
        tlb_mod_store(second, ~other);
        if (!tlb_mod_receipt[0] && second[0] == ~other)
            checks |= 1u << 4;
        second[0] = other;
        if (checks == 31) {
            *trapped_ticks = time_stores(first);
            if (first[0] != canary) checks &= ~1u;
        }
        if (fastmem_set_ram_writable(0, 1) == 0) {
            tlb_mod_receipt[0] = 0;
            tlb_mod_store(first, ~canary);
            if (!tlb_mod_receipt[0] && first[0] == ~canary)
                checks |= 1u << 5;
            if (checks == 63) *writable_ticks = time_stores(first);
            first[0] = canary;
        }
    }
    SetVTLBRefillHandler(TLB_MODIFIED, tlb_mod_previous);
    return checks;
}

struct store_test {
    int wired;
    unsigned checks, refills, refill_ticks, direct_ticks;
};

static unsigned time_pair_walk(volatile uint32_t *base)
{
    unsigned start = cpu_ticks();
    unsigned pair = 0;
    for (unsigned i = 0; i < PROTECTION_TIMING_STORES; ++i) {
        tlb_mod_store(base + pair * (8192 / sizeof *base), i);
        if (++pair == STORE_WINDOW_SLOTS + 1) pair = 0;
    }
    return cpu_ticks() - start;
}

static struct store_test check_store_window(uint32_t *ram)
{
    enum { TLB_MODIFIED = 1, PAGE_WORDS = 4096 / sizeof(uint32_t) };
    struct store_test result = {.wired = store_window_open(ram, NULL, NULL)};
    if (result.wired < 0) return result;
    volatile uint32_t *alias = (void *)STORE_WINDOW_BASE;
    draw_report("EE1REFILL");
    tlb_mod_store(alias, RAM_VALUE);
    tlb_mod_store(alias + PAGE_WORDS, SCRATCH_VALUE);
    if (store_window_refills == 1 && ram[0] == RAM_VALUE && ram[PAGE_WORDS] == SCRATCH_VALUE)
        result.checks |= 1;

    tlb_mod_previous = GetExceptionHandler(TLB_MODIFIED);
    if (tlb_mod_previous) {
        SetVTLBRefillHandler(TLB_MODIFIED, tlb_mod_handler);
        if (GetExceptionHandler(TLB_MODIFIED) == (void *)tlb_mod_handler) {
            draw_report("EE1PAGE");
            store_window_set_writable(0, 0);
            tlb_mod_receipt[0] = 0;
            tlb_mod_store(alias, ~RAM_VALUE);
            tlb_mod_store(alias + PAGE_WORDS, BIOS_VALUE);
            if (tlb_mod_receipt[0] == STORE_WINDOW_BASE && ram[0] == RAM_VALUE &&
                ram[PAGE_WORDS] == BIOS_VALUE && store_window_refills == 1)
                result.checks |= 2;

            for (unsigned i = 1; i <= STORE_WINDOW_SLOTS; ++i)
                tlb_mod_store(alias + i * 2 * PAGE_WORDS, i);
            tlb_mod_receipt[0] = 0;
            tlb_mod_store(alias, ~RAM_VALUE);
            if (tlb_mod_receipt[0] == STORE_WINDOW_BASE && ram[0] == RAM_VALUE &&
                store_window_refills == STORE_WINDOW_SLOTS + 2)
                result.checks |= 4;

            store_window_set_writable(0, 1);
            tlb_mod_receipt[0] = 0;
            tlb_mod_store(alias, ~RAM_VALUE);
            if (!tlb_mod_receipt[0] && ram[0] == ~RAM_VALUE)
                result.checks |= 8;
        }
        SetVTLBRefillHandler(TLB_MODIFIED, tlb_mod_previous);
    }

    const unsigned fault_count = store_window_refills;
    result.refill_ticks = time_pair_walk(alias + 64 * PAGE_WORDS);
    result.refills = store_window_refills - fault_count;
    if (result.refills == PROTECTION_TIMING_STORES &&
        ram[(64 + 2 * ((PROTECTION_TIMING_STORES - 1) % (STORE_WINDOW_SLOTS + 1))) * PAGE_WORDS] ==
        PROTECTION_TIMING_STORES - 1)
        result.checks |= 16;
    result.direct_ticks = time_pair_walk(ram + 64 * PAGE_WORDS);
    store_window_close();
    return result;
}

static uint32_t code[16] __attribute__((aligned(64))) = {
    0x24840004, /* addiu a0, a0, 4 — form the guest effective address first */
    0x3c081fff, /* lui t0, 0x1fff */
    0x3508ffff, /* ori t0, t0, 0xffff */
    0x00882024, /* and a0, a0, t0 */
    0x3c084000, /* lui t0, 0x4000 */
    0x00882025, /* or a0, a0, t0 */
    0x8c820000, /* lw v0, 0(a0) */
    0x03e00008, /* jr ra */
    0x24420001, /* addiu v0, v0, 1 */
};

static int check_mapping(unsigned *ticks)
{
    uint32_t (*volatile guest_read)(uint32_t) = (void *)code;
    volatile uint32_t *ram = (void *)GUEST_WINDOW;
    int flags = 1;
    for (unsigned i = 0; i < 4; ++i) {
        volatile uint32_t *mirror = ram + i * GUEST_RAM_BYTES / 4;
        mirror[0x100000 / 4] = RAM_VALUE + i;
        if (ram[0x100000 / 4] != RAM_VALUE + i) return flags;
    }
    flags |= 2;
    draw_report("EE1RAM");
    publish_code(code, sizeof code);
    draw_report("EE1JIT");
    if (guest_read(0x9ffffffcu) != RAM_VALUE + 1 || guest_read(0xa01ffffcu) != RAM_VALUE + 1 ||
        guest_read(0x1f7ffffcu) != SCRATCH_VALUE + 1 || guest_read(0xbfbffffcu) != BIOS_VALUE + 1)
        return flags;
    flags |= 4;
    draw_report("EE1ALIAS");
    code[8] = 0x24420002;
    publish_code(code + 8, sizeof code[8]);
    if (guest_read(0x805ffffcu) != RAM_VALUE + 2) return flags;
    flags |= 8;
    unsigned begin = cpu_ticks();
    unsigned sum = 0;
    for (unsigned i = 0; i < 65536; ++i)
        sum += guest_read(0x801ffffcu);
    *ticks = cpu_ticks() - begin;
    if (sum == 65536u * (RAM_VALUE + 2u)) flags |= 16;
    return flags;
}

int main(void)
{
    init_scr();
    draw_report("EE1START");
    usleep(1000000);
    uint32_t *ram = memalign(0x100000, GUEST_RAM_BYTES);
    uint32_t *scratch = memalign(0x1000, 0x1000);
    uint32_t *bios = memalign(0x40000, GUEST_BIOS_BYTES);
    unsigned ticks = 0;
    unsigned protection = 0;
    unsigned trapped_ticks = 0, writable_ticks = 0;
    int flags = 0;
    int index = -1;
    struct store_test window = {.wired = -1};
    if (ram && scratch && bios) {
        ram[0] = RAM_VALUE;
        scratch[0] = SCRATCH_VALUE;
        bios[0] = BIOS_VALUE;
        draw_report("EE1ALLOC");
        index = fastmem_install(ram, scratch, bios);
        if (index >= 0) {
            draw_report("EE1WIRED");
            flags = check_mapping(&ticks);
            draw_report("EE1MAPPED");
            if (flags == 31)
                protection = check_write_protection(&trapped_ticks, &writable_ticks);
            fastmem_remove();
            if (protection == 63)
                window = check_store_window(ram);
        }
    }
    char receipt[128];
    snprintf(receipt, sizeof receipt, "EE1RESULT %d %u %u %u %u %u %u %d %u %u %u %u",
             index, flags, ticks, protection, PROTECTION_TIMING_STORES, trapped_ticks, writable_ticks,
             window.wired, window.checks, window.refills, window.refill_ticks, window.direct_ticks);
    draw_report(receipt);
    puts(receipt);
    SleepThread();
    return 0;
}
