#ifndef EE_PROFILE_H
#define EE_PROFILE_H

#include <stdint.h>

enum cost {
    COST_MDEC, COST_GPU_DMA, COST_VBLANK, COST_SCANOUT, COST_HDD, COST_AUDIO,
    COST_EXEC, COST_COMPILE, COST_PUBLISH, COST_SCHED, COST_SPU, COST_COUNT,
};

#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

#if defined(EE_GAME_RUNNER) && GAME_CHAIN_PROFILE
struct chain_profile {
    uint32_t chains, expired, irq, aborted, short_budget;
    uint32_t hblank, timers, cdrom, other;
    uint64_t charged_cycles, early_cycles;
};
extern struct chain_profile ee_chains;
extern int ee_profile_active;
#endif

#if defined(EE_GAME_RUNNER) && GAME_PROFILE_AFTER
enum cost profile_switch(enum cost next);
#else
static inline enum cost profile_switch(enum cost next)
{
    (void)next;
    return COST_COUNT;
}
#endif

#endif
