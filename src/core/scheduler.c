/*
 * EmotionPSX — Scheduler Global Storage & Initialization
 */
#include <stdio.h>
#include <string.h>
#include "scheduler.h"

int              sched_active[SCHED_EVENT_COUNT];
uint64_t         sched_deadline[SCHED_EVENT_COUNT];
sched_callback_t sched_callback[SCHED_EVENT_COUNT];

uint64_t     global_cycles;
uint32_t     partial_block_cycles;
int          sched_unlimited_speed;
uint64_t     sched_cached_earliest = UINT64_MAX;
int          sched_earliest_id = -1;
volatile int sched_interrupt_chain;

void Sched_Init(void)
{
    memset(sched_active, 0, sizeof(sched_active));
    memset(sched_deadline, 0, sizeof(sched_deadline));
    memset(sched_callback, 0, sizeof(sched_callback));
    global_cycles = 0;
    partial_block_cycles = 0;
    sched_cached_earliest = UINT64_MAX;
    sched_earliest_id = -1;
    sched_interrupt_chain = 0;
    printf("[SCHED] Initialized %d event channels\n", SCHED_EVENT_COUNT);
}
