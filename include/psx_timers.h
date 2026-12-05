#ifndef TIMERS_H
#define TIMERS_H

#include <stdint.h>

uint32_t Timers_Read(uint32_t addr);
uint32_t Timer1_ReadCounter(void);
int Timer1_WaitWindow(uint64_t now, uint32_t base, uint32_t limit, uint64_t *deadline);
int Timer_PeekCounter(int t, uint64_t now, uint32_t *out_val, uint64_t *out_next_change);
int Timer_PeekHorizon(int t, uint64_t now, uint64_t deadline,
                      uint32_t *out_base_val, uint32_t *out_max_ticks);
uint64_t Timer_TickDeadline(int t, uint64_t now, uint32_t ticks);
uint32_t Timer2_ReadHalf(uint32_t addr);
void Timers_Write(uint32_t addr, uint32_t data);
void Timer_RefreshDividerCache(void);
void Timer_SetHorizontalRange(unsigned start, unsigned end);
void Timer_ScheduleAll(void);


/* Zero-spill EE ASM fast-path cache for dynamic Timer 1 counter (0x1F801110)
 * and Timer 2 mode (0x1F801124) loads inside jit_load_window_check_address. */
#define TIMER_FAST_MARGIN 256u
extern uint64_t jit_chain_origin_cycle;
extern uint64_t timer1_fast_safe_until;
extern uint32_t timer1_fast_val;
extern uint64_t timer2_mode_fast_safe_until;
extern uint32_t timer2_mode_fast_val;

static inline void Timer_FastInvalidateAll(void)
{
    timer1_fast_safe_until = 0;
    timer2_mode_fast_safe_until = 0;
}

#endif
