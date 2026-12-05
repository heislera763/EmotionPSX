#ifndef EE_JIT_PUBLISH_H
#define EE_JIT_PUBLISH_H

#include <stdint.h>

extern int jit_flush_pending;
extern int jit_force_full_publication;
extern unsigned jit_dirty_ranges, jit_range_batches, jit_full_batches;
extern uint8_t jit_ram_code_words[];

struct BlockEntry;
void jit_mark_code(void *start, unsigned bytes);
void jit_publish_pending(void);
void jit_reset_poll_state(void);
void jit_retire_block(struct BlockEntry *block);
void jit_note_ram_code(unsigned start, unsigned bytes);
void jit_invalidate_ram_range(unsigned start, unsigned bytes);

enum { JIT_STORE_PARTIAL_WORD = 0 };
void emit_ram_store_guard(unsigned bytes);

static inline void jit_sync_code(void)
{
    if (__builtin_expect(jit_flush_pending || jit_dirty_ranges, 0))
        jit_publish_pending();
}

#endif
