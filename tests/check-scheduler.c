#include <assert.h>
#include <stdio.h>
#include "scheduler.h"

static unsigned count;

static void timer(int late)
{
    assert(count++ == 0 && late == 30);
    Sched_Remove(SCHED_EVENT_SIO_IRQ);
}

static void unexpected(int late)
{
    (void)late;
    assert(0 && "Cancelled event fired");
}

static void final(int late)
{
    assert(count++ == 3 && late == 0);
}

static void second(int late)
{
    assert(count++ == 2 && late == 20);
}

static void first(int late)
{
    assert(count++ == 1 && late == 20);
    Sched_Add(SCHED_EVENT_HBLANK, 130, final);
}

static void replace(int late)
{
    assert(count++ == 0 && late == 30);
    Sched_Add(SCHED_EVENT_TIMER0, 150, unexpected);
    Sched_Add(SCHED_EVENT_DMA, 110, second);
    Sched_Add(SCHED_EVENT_TIMER1, 110, first);
}

int main(void)
{
    Sched_Init();
    Sched_Add(SCHED_EVENT_SIO_IRQ, 120, unexpected);
    Sched_Add(SCHED_EVENT_DMA, 100, timer);
    Sched_Tick(130);
    assert(count == 1 && sched_earliest_id == -1);

    count = 0;
    Sched_Add(SCHED_EVENT_TIMER0, 120, unexpected);
    Sched_Add(SCHED_EVENT_DMA, 100, replace);
    Sched_Tick(130);
    assert(count == 4 && sched_cached_earliest == 150);

    /* Insert the higher ID last, then force the cached minimum to be rebuilt. */
    count = 1;
    Sched_Add(SCHED_EVENT_TIMER1, 110, first);
    Sched_Add(SCHED_EVENT_DMA, 110, second);
    assert(sched_earliest_id == SCHED_EVENT_TIMER1);
    Sched_Add(SCHED_EVENT_CDROM, 105, unexpected);
    Sched_Remove(SCHED_EVENT_CDROM);
    Sched_Tick(130);
    assert(count == 4 && sched_cached_earliest == 150);
    puts("Overdue callbacks observe deadline order, cancellation, replacement and stable ties.");
    return 0;
}
