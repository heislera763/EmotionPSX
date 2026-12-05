#ifndef EE_CD_TRACE_H
#define EE_CD_TRACE_H

#include <stdint.h>

#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

#ifdef GAME_CD_TRACE_PCS
struct cd_pc_trace {
    uint32_t sector_bit;
    uint32_t hits[6];
};
extern struct cd_pc_trace ee_cd_pc_trace;
#endif

#endif
