#include <assert.h>
#include <stdio.h>
#include "config.h"
#include "psx_raster.h"
#include "psx_timers.h"
#include "scheduler.h"
#include "emotion.h"

R3000CPU cpu;
volatile int psx_block_exception;
PSXConfig psx_config;
uint32_t gpu_stat;
uint64_t hblank_frame_start_cycle;
static unsigned timer0_irqs, timer1_irqs, timer2_irqs;

enum { TIMER1_COUNT = 0x1f801110, TIMER1_MODE = 0x1f801114, TIMER1_TARGET = 0x1f801118 };

void SignalInterrupt(uint32_t irq)
{
    assert(irq >= 4 && irq <= 6);
    if (irq == 4) ++timer0_irqs;
    else if (irq == 5) ++timer1_irqs;
    else ++timer2_irqs;
}

static void tick(uint64_t cycle)
{
    global_cycles = cycle;
    Sched_Tick(cycle);
}

static void check_dotclock(void)
{
    enum { COUNT = 0x1f801100, MODE = COUNT + 4, TARGET = COUNT + 8 };
    static const unsigned dots[] = {341, 426, 682, 853, 487};
    for (unsigned i = 0; i < 5; ++i) {
        Sched_Init();
        Raster_Reset();
        PsxRasterClock field = {.gpu_numerator = PSX_GPU_NTSC_NUMERATOR};
        Raster_BeginField(field, 0, 263);
        gpu_stat = i == 4 ? 1u << 16 : i << 17;
        Timers_Write(MODE, 0x100);
        tick(PSX_RasterAdvance(&field, 0, 16));
        assert(Timers_Read(COUNT) == 16 * dots[i]);
        tick(PSX_RasterAdvance(&field, 0, 247));
        Raster_BeginField(field, 0, 263);
        assert(Timers_Read(COUNT) == ((263 * dots[i]) & 0xffff));
    }

    Sched_Init();
    Raster_Reset();
    PsxRasterClock field = {.gpu_numerator = PSX_GPU_NTSC_NUMERATOR};
    Raster_BeginField(field, 1, 314);
    gpu_stat = 1u << 17;   /* 320-wide PAL geometry on the NTSC clock */
    Timers_Write(TARGET, 426);
    Timers_Write(MODE, 0x110);
    uint64_t first_line = PSX_RasterAdvance(&field, 1, 1);
    assert(sched_deadline[SCHED_EVENT_TIMER0] == first_line);
    tick(first_line - 1);
    assert(Timers_Read(COUNT) == 425 && !timer0_irqs);
    tick(first_line);
    assert(Timers_Read(COUNT) == 426 && timer0_irqs == 1);

    tick(first_line + 250);
    unsigned before = Timers_Read(COUNT);
    gpu_stat = 3u << 17;   /* width change between two timer reads */
    Timer_RefreshDividerCache();
    assert(Timers_Read(COUNT) == before);
    Timers_Write(COUNT, 1234);
    assert(Timers_Read(COUNT) == 1234);
    tick(first_line + 270);
    unsigned delta = Timers_Read(COUNT) - 1234;
    assert(delta == 7 || delta == 8);
    puts("Free-running Timer 0 counts whole dots per line and preserves width changes and target deadlines.");
}

/* Nonmonotonic lookups occur when the scheduler asks about an edge near a
 * field boundary. Probe both sides of every comparator in shuffled order. */
static void check_edge_lookups(void)
{
    for (unsigned region = 0; region < 2; ++region) {
        for (unsigned pal = 0; pal < 2; ++pal) {
            Raster_Reset();
            PsxRasterClock start = {.cycle = UINT64_C(0x200000123),
                .remainder = 138219,
                .gpu_numerator = region ? PSX_GPU_PAL_NUMERATOR : PSX_GPU_NTSC_NUMERATOR};
            unsigned lines = PSX_RasterFieldLines(pal, 0, 0);
            unsigned half_ticks = pal ? PSX_PAL_LINE_HALF_TICKS : PSX_NTSC_LINE_HALF_TICKS;
            Raster_BeginField(start, pal, lines);
            Raster_SetHorizontalRange(start.cycle, 600, 3160);
            for (unsigned i = 0; i < lines; ++i) {
                unsigned line = (i * 71) % lines;
                uint64_t edge = start.remainder + (uint64_t)3160 * PSX_GPU_DENOMINATOR
                                + (uint64_t)line * half_ticks * (PSX_GPU_DENOMINATOR / 2);
                uint64_t cycle = start.cycle + (edge + start.gpu_numerator - 1) / start.gpu_numerator;
                assert(Raster_HBlankCount(cycle) == line + 1);
                assert(Raster_HBlankCount(cycle - 1) == line);
                assert(Raster_HBlankCount(cycle + 1) == line + 1);
            }
            assert(Raster_HBlankCount(start.cycle + 2000000) == lines);
            assert(Raster_HBlankCount(start.cycle) == 0);
        }
    }
}

static void check_timer2_halfword(void)
{
    enum { COUNT = 0x1f801120, MODE = COUNT + 4, TARGET = COUNT + 8 };
    const uint32_t offsets[] = {0, 1, 7, 8, 512, 2802, 0x90000};
    const uint32_t targets[] = {0, 1, 503, 0xffff};
    const uint64_t start = UINT64_C(0x1fffffff0);
    for (unsigned mode = 0; mode < 0x400; ++mode) {
        for (unsigned j = 0; j < sizeof targets / sizeof *targets; ++j) {
            uint32_t reference[sizeof offsets / sizeof *offsets][4];
            for (unsigned fast = 0; fast < 2; ++fast) {
                uint32_t (*read)(uint32_t) = fast ? Timer2_ReadHalf : Timers_Read;
                Sched_Init();
                global_cycles = start;
                Timers_Write(TARGET, targets[j]);
                Timers_Write(MODE, mode);
                Timers_Write(COUNT, j & 1 ? targets[j] - 1 : 0xfff8);
                timer2_irqs = 0;
                for (unsigned i = 0; i < sizeof offsets / sizeof *offsets; ++i) {
                    global_cycles = start + offsets[i];
                    uint32_t observed[4];
                    observed[0] = read(COUNT);
                    observed[1] = read(MODE);
                    observed[2] = read(MODE);
                    observed[3] = timer2_irqs;
                    for (unsigned k = 0; k < 4; ++k) {
                        if (!fast) reference[i][k] = observed[k];
                        else assert(observed[k] == reference[i][k]);
                    }
                }
            }
        }
    }
    puts("Direct Timer 2 reads preserve count, IRQs, and read-to-clear flags across all modes.");
}

static void check_timer1_wait_bounds(void)
{
    uint64_t end;
    const uint64_t start = 522000;
    Sched_Init();
    Raster_Reset();
    hblank_frame_start_cycle = 0;
    global_cycles = start;
    Timers_Write(TIMER1_TARGET, 12);
    Timers_Write(TIMER1_MODE, 0x0107);
    Timers_Write(TIMER1_COUNT, 9);
    assert(Timer1_WaitWindow(start, 3, 7, &end));
    const uint64_t divider = end - start;
    assert(divider > 2000 && divider < 2300);
    assert(Timer1_WaitWindow(start, 3, 11, &end) && end == start + 3 * divider);
    assert(Timer1_WaitWindow(start, 3, 8, &end) && end == start + 2 * divider);
    assert(!Timer1_WaitWindow(start, 3, 6, &end));
    assert(!Timer1_WaitWindow(start + divider, 3, 11, &end));
    global_cycles = start + 3 * divider;
    assert(Timer1_ReadCounter() == 12);
    assert(Timers_Read(TIMER1_MODE) & (1 << 11));

    Timers_Write(TIMER1_COUNT, 0xfffe);
    assert(Timer1_WaitWindow(global_cycles, 0xfff0, 40, &end));
    assert(end == global_cycles + 2 * divider);
    global_cycles = end;
    assert(Timer1_ReadCounter() == 0);
    assert(Timers_Read(TIMER1_MODE) & (1 << 12));
    assert(Timer1_WaitWindow(global_cycles, 0xfff0, 24, &end));
    assert(end == global_cycles + 8 * divider);

    Timers_Write(TIMER1_MODE, 0x0117);
    assert(!Timer1_WaitWindow(global_cycles, 0, 100, &end));
    puts("Extended VSync wait observes the timer threshold, target, and wrap boundaries.");
}

static void check_timer1_word(void)
{
    const unsigned modes[] = {0, 0x100, 0x110, 0x118, 0x150, 0x300, 0x101, 0x107, 0x147, 0x11f};
    const uint64_t clocks[] = {0, 7, 1200, 1600, 1900, 2140, 3000, 11000, 34000,
                               530000, 530010, 532200, UINT64_C(0x100082003)};
    const PsxRasterClock start = {.cycle = UINT64_C(0x2fffffff0),
        .remainder = 138219, .gpu_numerator = PSX_GPU_NTSC_NUMERATOR};
    for (unsigned m = 0; m < sizeof modes / sizeof *modes; ++m) {
        unsigned reference[sizeof clocks / sizeof *clocks][3];
        for (unsigned fast = 0; fast < 2; ++fast) {
            Sched_Init();
            Raster_Reset();
            Raster_BeginField(start, 0, 263);
            global_cycles = start.cycle;
            hblank_frame_start_cycle = start.cycle;
            Timers_Write(TIMER1_TARGET, 5);
            Timers_Write(TIMER1_MODE, modes[m]);
            Timers_Write(TIMER1_COUNT, 0xfffe);
            timer1_irqs = 0;
            for (unsigned i = 0; i < sizeof clocks / sizeof *clocks; ++i) {
                global_cycles = start.cycle + clocks[i];
                if (i == 6) Timer_SetHorizontalRange(640, 2600);
                unsigned observed[3];
                observed[0] = fast ? Timer1_ReadCounter() : Timers_Read(TIMER1_COUNT);
                observed[1] = Timers_Read(TIMER1_MODE);
                observed[2] = timer1_irqs;
                for (unsigned k = 0; k < 3; ++k) {
                    if (!fast) reference[i][k] = observed[k];
                    else assert(observed[k] == reference[i][k]);
                }
            }
        }
    }
    puts("Direct Timer 1 counter reads preserve HBlank edges, flags, and IRQs across display range changes.");
}

int main(void)
{
    check_timer2_halfword();
    global_cycles = 0;
    Sched_Init();
    Timers_Write(0x1f801124, 0);
    cpu.initial_cycles_left = 4000;
    cpu.cycles_left = 3000;
    cpu.cycles_left_correction = 900;
    partial_block_cycles = 7;
    psx_block_exception = 1;
    assert(Timers_Read(0x1f801120) == 107);
    psx_block_exception = 0;
    partial_block_cycles = 0;
    global_cycles = 110;
    assert(Timers_Read(0x1f801120) == 110);
    cpu.initial_cycles_left = cpu.cycles_left = cpu.cycles_left_correction = 0;
    /* SCPH-5501 gpudisp, 320-wide, GP1(06h) range 600..3160. */
    Sched_Init();
    Raster_Reset();
    PsxRasterClock field = {.gpu_numerator = PSX_GPU_NTSC_NUMERATOR};
    Raster_BeginField(field, 0, 263);
    Timer_SetHorizontalRange(600, 3160);
    Timers_Write(TIMER1_TARGET, 3);
    Timers_Write(TIMER1_MODE, 0x110);
    assert(sched_deadline[SCHED_EVENT_TIMER1] == 6299);

    tick(1993);
    assert(Timers_Read(TIMER1_COUNT) == 0);
    tick(1994);
    assert(Timers_Read(TIMER1_COUNT) == 1);
    tick(6298);
    assert(Timers_Read(TIMER1_COUNT) == 2 && !timer1_irqs);
    tick(6299);
    assert(Timers_Read(TIMER1_COUNT) == 3 && timer1_irqs == 1);
    tick(34282);
    assert(Timers_Read(TIMER1_COUNT) == 16);
    tick(565962);
    assert(Timers_Read(TIMER1_COUNT) == 263);

    Timers_Write(TIMER1_TARGET, 1);
    Timers_Write(TIMER1_MODE, 0x110);
    assert(!sched_active[SCHED_EVENT_TIMER1]);
    tick(PSX_RasterAdvance(&field, 0, 263));
    Raster_BeginField(field, 0, 262);
    Timer_ScheduleAll();
    const uint64_t next = sched_deadline[SCHED_EVENT_TIMER1];
    assert(next > global_cycles && next < global_cycles + 2153);
    tick(next - 1);
    assert(Timers_Read(TIMER1_COUNT) == 0 && timer1_irqs == 1);
    tick(next);
    assert(Timers_Read(TIMER1_COUNT) == 1 && timer1_irqs == 2);

    Timer_SetHorizontalRange(608, 608);
    tick(PSX_RasterAdvance(&field, 0, 262));
    Raster_BeginField(field, 0, 263);
    assert(Timers_Read(TIMER1_COUNT) == 1);
    Timer_SetHorizontalRange(3000, 1000);
    const uint64_t first_reversed = Raster_HBlankDeadline(global_cycles, 1);
    tick(first_reversed - 1);
    assert(Timers_Read(TIMER1_COUNT) == 1);
    tick(first_reversed);
    assert(Timers_Read(TIMER1_COUNT) == 2);
    Timers_Write(TIMER1_COUNT, 0xfffe);
    Timer_SetHorizontalRange(0, 4095);
    tick(PSX_RasterAdvance(&field, 0, 263));
    Raster_BeginField(field, 0, 262);
    assert(Timers_Read(TIMER1_COUNT) == 0xfffe);
    check_dotclock();
    check_edge_lookups();
    check_timer1_word();
    check_timer1_wait_bounds();
    puts("Timer 1 counts raster edges, schedules the target IRQ, and preserves counts through range changes.");
}
