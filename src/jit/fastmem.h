#ifndef EE_REPLAY_FASTMEM_H
#define EE_REPLAY_FASTMEM_H

#include <stdint.h>

enum {
    GUEST_WINDOW = 0x40000000,
    GUEST_RAM_BYTES = 0x200000,
    GUEST_SCRATCH = 0x1f800000,
    GUEST_BIOS = 0x1fc00000,
    GUEST_BIOS_BYTES = 0x80000
};

int fastmem_install(void *ram, void *scratch, void *bios);
int fastmem_set_ram_writable(unsigned half, int writable);
void fastmem_remove(void);
extern int jit_inline_scratchpad;
void publish_code(void *start, unsigned bytes);

struct code_range {
    void *start;
    unsigned bytes;
};

void publish_code_ranges(const struct code_range *ranges, unsigned count);

#endif
