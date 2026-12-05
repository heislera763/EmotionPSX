#ifndef EE_CD_XA_H
#define EE_CD_XA_H

#include <stdint.h>

enum { XA_LL, XA_LR, XA_RL, XA_RR };

extern unsigned xa_sectors_decoded, xa_frames_mixed, cdda_sectors_played;
extern unsigned cdda_frames_mixed, cdda_frames_short;

void XA_Reset(void);
void XA_QueueSector(const uint8_t *groups, uint8_t coding);
void CDDA_QueueSamples(const int16_t *samples, unsigned frames);
unsigned XA_Mix(int32_t *left, int32_t *right, unsigned frames, int left_gain, int right_gain,
                const uint8_t matrix[4]);
void CDROM_MixXA(int32_t *left, int32_t *right, unsigned frames, int left_gain, int right_gain);

#endif
