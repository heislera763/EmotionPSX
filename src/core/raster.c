#include "psx_raster.h"

static PsxRasterClock field_start;
static uint32_t line_subticks, edge_subticks;
static unsigned field_lines, range_start, range_end, edges_at_range_write;
static uint64_t accumulated_edges;
/* Offset of the most recently queried HBlank interval, relative to the
 * first edge of the field. Counts remain a function of the guest cycle. */
static uint64_t hblank_interval_start;
static unsigned hblank_interval_count;
static unsigned dot_divider, dots_per_line, dots_at_width_write;
static uint64_t accumulated_dots;

/* Timer 0 sees whole dot pulses on each scanline. At 320-wide PAL the
 * hardware rounds up to 426. Other widths discard the fractional dot. */
static void update_dots_per_line(void)
{
    unsigned line_ticks = line_subticks / PSX_GPU_DENOMINATOR;
    dots_per_line = line_ticks / dot_divider;
    if (line_ticks == PSX_PAL_LINE_HALF_TICKS / 2 && dot_divider == 8)
        ++dots_per_line;
}

static unsigned dots_this_field(uint64_t cycle)
{
    if (!field_lines || cycle <= field_start.cycle)
        return 0;
    uint64_t elapsed = (cycle - field_start.cycle) * field_start.gpu_numerator;
    elapsed -= field_start.remainder;
    if (elapsed >= (uint64_t)field_lines * line_subticks)
        return field_lines * dots_per_line;
    unsigned line = elapsed / line_subticks;
    uint32_t within = elapsed - (uint64_t)line * line_subticks;
    return line * dots_per_line + within / (PSX_GPU_DENOMINATOR * dot_divider);
}

uint64_t Raster_DotCount(uint64_t cycle)
{
    return accumulated_dots + dots_this_field(cycle) - dots_at_width_write;
}

void Raster_SetDotDivider(uint64_t cycle, unsigned divider)
{
    if (divider == dot_divider) return;
    accumulated_dots = Raster_DotCount(cycle);
    dot_divider = divider;
    update_dots_per_line();
    dots_at_width_write = dots_this_field(cycle);
}

uint64_t Raster_DotDeadline(uint64_t cycle, unsigned ticks)
{
    unsigned seen = dots_this_field(cycle);
    if (!ticks || ticks > field_lines * dots_per_line - seen)
        return UINT64_MAX;
    unsigned target = seen + ticks - 1;
    unsigned line = target / dots_per_line;
    unsigned dot = target - line * dots_per_line + 1;
    uint32_t within = dot * dot_divider * PSX_GPU_DENOMINATOR;
    if (within > line_subticks) within = line_subticks;
    uint64_t num = field_start.remainder + (uint64_t)line * line_subticks +
                   within + field_start.gpu_numerator - 1;
    if (__builtin_expect(num <= 0xffffffffu, 1))
        return field_start.cycle + (uint32_t)num / field_start.gpu_numerator;
    return field_start.cycle + num / field_start.gpu_numerator;
}

static void update_edge(void)
{
    hblank_interval_start = 0;
    hblank_interval_count = 1;
    const uint32_t end = range_end * PSX_GPU_DENOMINATOR;
    edge_subticks = range_start != range_end && end < line_subticks ? end : line_subticks;
}

void Raster_Reset(void)
{
    field_lines = 0;
    dot_divider = 10;
    accumulated_dots = dots_at_width_write = 0;
    accumulated_edges = edges_at_range_write = 0;
    range_start = 0x200;
    range_end = 0xc00;
}

int Raster_IsRunning(void)
{
    return field_lines != 0;
}

static unsigned edges_this_field(uint64_t cycle)
{
    if (!field_lines || edge_subticks == line_subticks || cycle < field_start.cycle)
        return 0;

    const uint64_t since_start = (cycle - field_start.cycle) * field_start.gpu_numerator;
    const uint64_t first_edge = field_start.remainder + edge_subticks;
    if (since_start < first_edge)
        return 0;
    const uint64_t offset = since_start - first_edge;
    const uint64_t delta = offset - hblank_interval_start;
    if (delta >= line_subticks) {
        if (delta - line_subticks < line_subticks && hblank_interval_count < field_lines) {
            hblank_interval_start += line_subticks;
            ++hblank_interval_count;
        } else {
            uint64_t line = offset / line_subticks;
            if (line >= field_lines) return field_lines;
            hblank_interval_start = line * line_subticks;
            hblank_interval_count = (unsigned)line + 1;
        }
    }
    return hblank_interval_count;
}

uint64_t Raster_HBlankCount(uint64_t cycle)
{
    return accumulated_edges + edges_this_field(cycle) - edges_at_range_write;
}

void Raster_BeginField(PsxRasterClock start, int pal_mode, unsigned lines)
{
    accumulated_edges = Raster_HBlankCount(start.cycle + (start.remainder != 0));
    accumulated_dots = Raster_DotCount(start.cycle + (start.remainder != 0));
    dots_at_width_write = 0;
    edges_at_range_write = 0;
    field_start = start;
    field_lines = lines;
    const unsigned half_ticks = pal_mode ? PSX_PAL_LINE_HALF_TICKS : PSX_NTSC_LINE_HALF_TICKS;
    line_subticks = half_ticks * (PSX_GPU_DENOMINATOR / 2);
    update_edge();
    update_dots_per_line();
}

void Raster_SetHorizontalRange(uint64_t cycle, unsigned start, unsigned end)
{
    accumulated_edges = Raster_HBlankCount(cycle);
    range_start = start;
    range_end = end;
    update_edge();
    edges_at_range_write = edges_this_field(cycle);
}

uint64_t Raster_HBlankDeadline(uint64_t cycle, unsigned ticks)
{
    const unsigned seen = edges_this_field(cycle);
    if (edge_subticks == line_subticks || ticks > field_lines - seen)
        return UINT64_MAX;
    const uint64_t num = field_start.remainder +
                         (uint64_t)(seen + ticks - 1) * line_subticks +
                         edge_subticks + field_start.gpu_numerator - 1;
    if (__builtin_expect(num <= 0xffffffffu, 1))
        return field_start.cycle + (uint32_t)num / field_start.gpu_numerator;
    return field_start.cycle + num / field_start.gpu_numerator;
}
