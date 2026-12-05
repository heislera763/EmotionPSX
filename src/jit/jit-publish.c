#include <stddef.h>
#include "jit-publish.h"
#include "ee-profile.h"
#include "fastmem.h"
#include <kernel.h>

enum { MAX_DIRTY_RANGES = 32 };
static struct code_range dirty[MAX_DIRTY_RANGES];
unsigned jit_dirty_ranges, jit_range_batches, jit_full_batches;
int jit_force_full_publication;

void jit_mark_code(void *start, unsigned bytes)
{
    if (!bytes || jit_flush_pending) return;
    if (jit_dirty_ranges == MAX_DIRTY_RANGES) {
        jit_flush_pending = 1;
        return;
    }
    dirty[jit_dirty_ranges++] = (struct code_range){start, bytes};
}

void jit_publish_pending(void)
{
    enum cost scope = profile_switch(COST_PUBLISH);
    if (jit_flush_pending || jit_force_full_publication) {
        FlushCache(0);
        FlushCache(2);
        jit_flush_pending = 0;
        ++jit_full_batches;
    } else {
        publish_code_ranges(dirty, jit_dirty_ranges);
        ++jit_range_batches;
    }
    jit_dirty_ranges = 0;
    profile_switch(scope);
}
