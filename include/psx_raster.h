#ifndef PSX_RASTER_H
#define PSX_RASTER_H

#include "psx_timing.h"

void Raster_Reset(void);
void Raster_BeginField(PsxRasterClock start, int pal_mode, unsigned lines);
void Raster_SetHorizontalRange(uint64_t cycle, unsigned start, unsigned end);
int Raster_IsRunning(void);
void Raster_SetDotDivider(uint64_t cycle, unsigned divider);
uint64_t Raster_DotCount(uint64_t cycle);
uint64_t Raster_DotDeadline(uint64_t cycle, unsigned ticks);
uint64_t Raster_HBlankCount(uint64_t cycle);
uint64_t Raster_HBlankDeadline(uint64_t cycle, unsigned ticks);

#endif
