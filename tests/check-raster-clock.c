#include <assert.h>
#include <stdio.h>
#include "psx_timing.h"

static void check_fields(int pal_clock, int pal_mode, int interlace,
                         unsigned first_lines, unsigned second_lines,
                         unsigned first_cycles, unsigned second_cycles, uint64_t total_cycles)
{
    enum { BATCH_LINES = 32, FIELDS = 60000 };
    const unsigned long_lines = PSX_RasterFieldLines(pal_mode, interlace, 0);
    const unsigned short_lines = PSX_RasterFieldLines(pal_mode, interlace, 1);
    assert(long_lines == first_lines && short_lines == second_lines);
    PsxRasterClock clock = {
        .gpu_numerator = pal_clock ? PSX_GPU_PAL_NUMERATOR : PSX_GPU_NTSC_NUMERATOR,
    };
    uint64_t deadline = 0, previous_field = 0;

    for (unsigned field = 0; field < FIELDS; ++field) {
        unsigned lines = field % 2 ? short_lines : long_lines;
        while (lines > BATCH_LINES) {
            uint64_t next = PSX_RasterAdvance(&clock, pal_mode, BATCH_LINES);
            assert(next > deadline);
            deadline = next;
            lines -= BATCH_LINES;
        }
        deadline = PSX_RasterAdvance(&clock, pal_mode, lines);
        if (field == 0) assert(deadline == first_cycles);
        if (field == 1) assert(deadline - previous_field == second_cycles);
        previous_field = deadline;
    }
    assert(deadline == total_cycles);
}

int main(void)
{
    /* Field line counts and first two deadlines agree with gpudisp's
     * SCPH-5501 IRQ0 measurements within its polling error. The exact
     * long-run totals use the nominal oscillators and the half-tick line. */
    check_fields(0, 0, 0, 263, 263, 566121, 566121, UINT64_C(33967249626));
    check_fields(0, 0, 1, 263, 262, 566121, 563969, UINT64_C(33902673106));
    check_fields(0, 1, 0, 314, 314, 674416, 674415, UINT64_C(40464924896));
    check_fields(0, 1, 1, 313, 312, 672268, 670120, UINT64_C(40271621114));
    check_fields(1, 1, 0, 314, 314, 680624, 680624, UINT64_C(40837414016));
    check_fields(1, 1, 1, 313, 312, 678456, 676289, UINT64_C(40642330828));
    check_fields(1, 0, 0, 263, 263, 571333, 571332, UINT64_C(34279926122));

    PsxRasterClock switched = {.gpu_numerator = PSX_GPU_NTSC_NUMERATOR};
    assert(PSX_RasterAdvance(&switched, 0, 263) == 566121);
    assert(PSX_RasterAdvance(&switched, 1, 312) == 1236241);
    puts("Raster clock matched field lengths, interlace alternation and fractional carry.");
}
