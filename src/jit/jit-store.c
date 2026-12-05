#include <kernel.h>
#include <stdio.h>
#include "jit.h"
#include "jit-publish.h"
#include "store-window.h"
#include "emotion.h"

enum { TLB_MODIFIED = 1 };
int jit_store_window_active;
uint32_t jit_store_window_faults;

void *jit_store_previous;
volatile uint32_t jit_store_fault_pc;
volatile uint32_t jit_store_fault_address;
extern void jit_store_modified(void);

int jit_store_window_open(int with_reads)
{
    if (jit_store_window_active) return -1;
    jit_store_previous = GetExceptionHandler(TLB_MODIFIED);
    if (!jit_store_previous || store_window_open(psx_ram, with_reads ? scratchpad_buf : NULL,
                                                 with_reads ? psx_bios : NULL) < 0) return -1;
    SetVTLBRefillHandler(TLB_MODIFIED, jit_store_modified);
    if (GetExceptionHandler(TLB_MODIFIED) != (void *)jit_store_modified) {
        SetVTLBRefillHandler(TLB_MODIFIED, jit_store_previous);
        store_window_close();
        return -1;
    }
    jit_store_window_faults = 0;
    jit_store_window_active = 1;
    return 0;
}

void jit_store_window_close(void)
{
    if (!jit_store_window_active) return;
    jit_store_window_active = 0;
    SetVTLBRefillHandler(TLB_MODIFIED, jit_store_previous);
    store_window_close();
}

/* Called after ERET so existing code retirement and publication can use the
 * normal interrupt and kernel-mode helpers. Decodes rt directly from the
 * faulting native store instruction and reads its value from the saved frame. */
uint32_t jit_store_finish(const uint32_t *gpr)
{
    const uint32_t pc = jit_store_fault_pc;
    const uint32_t offset = jit_store_fault_address - store_window_base;
    const uint32_t insn = *(const uint32_t *)(uintptr_t)pc;
    const uint32_t value = gpr[(insn >> 16) & 31u];
    void *dst = psx_ram + offset;
    switch (insn >> 26) {
        case 0x28: *(uint8_t *)dst = (uint8_t)value; break;
        case 0x29: *(uint16_t *)dst = (uint16_t)value; break;
        case 0x2b: *(uint32_t *)dst = value; break;
        default:
            printf("Unexpected native instruction in guest store window at %08lx\n", (unsigned long)pc);
            for (;;) SleepThread();
    }
    ++jit_store_window_faults;
    if (jit_ram_code_words[offset >> 2])
        jit_smc_handler(offset & ~3u);
    return pc + 4;
}
