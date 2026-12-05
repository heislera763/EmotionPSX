#ifndef EE_STORE_WINDOW_H
#define EE_STORE_WINDOW_H

/* A validated guest RAM address is ORed into the window base. Set both
 * mirror-select bits so all four 2 MiB aliases share the same EE mapping. */
#define STORE_WINDOW_BASE 0x42600000
#define READ_STORE_WINDOW_BASE 0x68600000
#define LOAD_WINDOW_BASE 0x40000000
#define JIT_LOAD_OFFSET_BITS 22
#define STORE_WINDOW_SLOTS 8

#ifndef __ASSEMBLER__
#include <stdint.h>

int store_window_open(void *ram, void *scratch, void *bios);
void store_window_set_writable(unsigned page, int writable);
void store_window_reset(void);
void store_window_close(void);
extern volatile uint32_t store_window_refills;

int jit_store_window_open(int with_reads);
void jit_store_window_close(void);
extern int jit_store_window_active;
extern int jit_load_window_active, jit_load_window_bios_mapped;
extern volatile uint32_t jit_load_window_faults;
extern uint16_t *jit_load_window_fixups;
extern uint32_t store_window_base, store_window_slot_mask;
void jit_load_window_reset(const void *code);
extern uint32_t jit_store_window_faults;
#endif
#endif
