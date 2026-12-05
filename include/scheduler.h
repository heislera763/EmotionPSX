/*
 * EmotionPSX — Cycle-Accurate Event Scheduler
 */
#ifndef EMOTION_SCHEDULER_H
#define EMOTION_SCHEDULER_H

#include <stdint.h>
#include "psx_timing.h"

enum {
    SCHED_EVENT_TIMER0         = 0,
    SCHED_EVENT_TIMER1         = 1,
    SCHED_EVENT_TIMER2         = 2,
    SCHED_EVENT_SIO_IRQ        = 3,
    SCHED_EVENT_CDROM          = 4,
    SCHED_EVENT_CDROM_DEFERRED = 5,
    SCHED_EVENT_CDROM_IRQ      = 6,
    SCHED_EVENT_CDROM_PENDING  = 7,
    SCHED_EVENT_HBLANK         = 8,
    SCHED_EVENT_DMA            = 9,
    SCHED_EVENT_COUNT          = 10,
};

typedef void (*sched_callback_t)(int ticks_late);

extern int              sched_active[SCHED_EVENT_COUNT];
extern uint64_t         sched_deadline[SCHED_EVENT_COUNT];
extern sched_callback_t sched_callback[SCHED_EVENT_COUNT];

extern uint64_t          global_cycles;
extern uint32_t          partial_block_cycles;
extern volatile uint32_t chain_cycles_acc;
extern int               sched_unlimited_speed;
extern uint64_t          sched_cached_earliest;
extern int               sched_earliest_id;
extern volatile int      sched_interrupt_chain;
extern uint64_t          hblank_frame_start_cycle;

void Sched_Init(void);

static inline void sched_rescan_earliest(void)
{
    uint64_t best_cycle = UINT64_MAX;
    int best_id = -1;
    for (int id = 0; id < SCHED_EVENT_COUNT; ++id) {
        if (!sched_active[id])
            continue;
        if (best_id < 0 || sched_deadline[id] < best_cycle) {
            best_cycle = sched_deadline[id];
            best_id = id;
        }
    }
    sched_cached_earliest = best_cycle;
    sched_earliest_id = best_id;
}

static inline void Sched_Add(int id, uint64_t deadline, sched_callback_t cb)
{
    int replaced_earliest = (id == sched_earliest_id);
    sched_active[id] = 1;
    sched_deadline[id] = deadline;
    sched_callback[id] = cb;

    /* Ascending event-ID tie-breaking on equal deadlines */
    if (sched_earliest_id < 0 ||
        deadline < sched_cached_earliest ||
        (deadline == sched_cached_earliest && id <= sched_earliest_id)) {
        sched_cached_earliest = deadline;
        sched_earliest_id = id;
    } else if (replaced_earliest) {
        sched_rescan_earliest();
    }
}

static inline void Sched_Remove(int id)
{
    int dropped_earliest = (id == sched_earliest_id);
    sched_active[id] = 0;
    if (dropped_earliest)
        sched_rescan_earliest();
}

static inline void Sched_Tick(uint64_t now)
{
    while (sched_earliest_id >= 0 && sched_cached_earliest <= now) {
        int id = sched_earliest_id;
        int late = (int)(now - sched_cached_earliest);
        sched_callback_t cb = sched_callback[id];
        Sched_Remove(id);
        if (cb)
            cb(late);
    }
}

#endif /* EMOTION_SCHEDULER_H */
