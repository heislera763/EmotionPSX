#ifndef EE_COUNTER_WAIT_H
#define EE_COUNTER_WAIT_H

#include <stdint.h>

enum { EE_PURE_IDLE_PATTERN = 4, EE_PURE_IDLE_CONFIRMED = 5 };
extern uint32_t ee_pure_idle_last_cost;
extern unsigned ee_pure_idle_batches;
extern uint64_t ee_pure_idle_cycles;
int ee_pure_idle_candidate(uint32_t pc, const uint32_t *code, uint32_t count);
int ee_batch_pure_idle_cycle(uint64_t deadline, uint64_t *chain_cap);

#endif
