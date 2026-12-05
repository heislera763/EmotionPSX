#include "cd-xa.h"
#include <string.h>

enum { XA_GROUPS = 18, XA_GROUP_BYTES = 128, XA_UNIT_SAMPLES = 28, XA_FIFO_FRAMES = 16384 };

static struct {
    int history[2][2];
    int previous[2];
    int phase, coding;
    unsigned read, write;
} xa;

static int16_t fifo[XA_FIFO_FRAMES][2];
unsigned xa_sectors_decoded, xa_frames_mixed, cdda_sectors_played;

static int clip16(int value)
{
    if (value > 32767) return 32767;
    if (value < -32768) return -32768;
    return value;
}

void XA_Reset(void)
{
    memset(&xa, 0, sizeof xa);
    xa.coding = -1;
}

static void decode_unit(const uint8_t *group, unsigned unit, int wide, int history[2], int16_t samples[28])
{
    static const int newest[] = {0, 60, 115, 98};
    static const int oldest[] = {0, 0, -52, -55};
    const unsigned param = group[4 + unit];
    const unsigned filter = (param >> 4) & 3;
    unsigned shift = param & 15;
    if (shift > 12) shift = 9;
    for (unsigned i = 0; i < XA_UNIT_SAMPLES; ++i) {
        int encoded = group[16 + i * 4 + (wide ? unit : unit / 2)];
        int expanded;
        if (wide) {
            expanded = (encoded >= 128 ? encoded - 256 : encoded) * 256;
        } else {
            encoded = (encoded >> (4 * (unit & 1))) & 15;
            expanded = (encoded >= 8 ? encoded - 16 : encoded) * 4096;
        }
        int prediction = (history[0] * newest[filter] + history[1] * oldest[filter] + 32) >> 6;
        int value = clip16((expanded >> shift) + prediction);
        samples[i] = value;
        history[1] = history[0];
        history[0] = value;
    }
}

static void resample(int left, int right, int step)
{
    /* Preserve phase across sectors. This uses linear interpolation at the
     * correct 7:6 or 7:3 rate until the hardware filter is modeled. */
    for (; xa.phase < 7; xa.phase += step) {
        if (xa.write - xa.read == XA_FIFO_FRAMES) ++xa.read;
        int16_t *frame = fifo[xa.write++ & (XA_FIFO_FRAMES - 1)];
        frame[0] = xa.previous[0] + (left - xa.previous[0]) * xa.phase / 7;
        frame[1] = xa.previous[1] + (right - xa.previous[1]) * xa.phase / 7;
    }
    xa.phase -= 7;
    xa.previous[0] = left;
    xa.previous[1] = right;
}

void XA_QueueSector(const uint8_t *groups, uint8_t coding)
{
    if (coding & ~0x55) return;
    if (xa.coding != coding) {
        XA_Reset();
        xa.coding = coding;
    }
    const int stereo = coding & 1;
    const int wide = coding & 0x10;
    const int step = coding & 4 ? 3 : 6;
    for (unsigned group = 0; group < XA_GROUPS; ++group, groups += XA_GROUP_BYTES) {
        for (unsigned unit = 0; unit < (wide ? 4u : 8u); unit += stereo + 1) {
            int16_t left[XA_UNIT_SAMPLES], right[XA_UNIT_SAMPLES];
            decode_unit(groups, unit, wide, xa.history[0], left);
            if (stereo) decode_unit(groups, unit + 1, wide, xa.history[1], right);
            for (unsigned i = 0; i < XA_UNIT_SAMPLES; ++i)
                resample(left[i], stereo ? right[i] : left[i], step);
        }
    }
    ++xa_sectors_decoded;
}

void CDDA_QueueSamples(const int16_t *samples, unsigned frames)
{
    for (unsigned i = 0; i < frames; ++i) {
        if (xa.write - xa.read == XA_FIFO_FRAMES) ++xa.read;
        int16_t *frame = fifo[xa.write++ & (XA_FIFO_FRAMES - 1)];
        frame[0] = *samples++;
        frame[1] = *samples++;
    }
    ++cdda_sectors_played;
}

unsigned XA_Mix(int32_t *left, int32_t *right, unsigned frames, int left_gain, int right_gain,
                const uint8_t matrix[4])
{
    unsigned available = xa.write - xa.read;
    if (frames > available) frames = available;
    if (!frames) return 0;
    if (!left_gain && !right_gain) {
        xa.read += frames;
        return frames;
    }
    if (xa.coding >= 0) xa_frames_mixed += frames;

    const int m_ll = matrix[XA_LL], m_lr = matrix[XA_LR];
    const int m_rl = matrix[XA_RL], m_rr = matrix[XA_RR];
    const int unity_stereo = (m_ll == 0x80 && m_rr == 0x80 && m_lr == 0 && m_rl == 0);

    unsigned done = 0;
    while (done < frames) {
        unsigned idx = xa.read & (XA_FIFO_FRAMES - 1);
        unsigned span = XA_FIFO_FRAMES - idx;
        if (span > frames - done) span = frames - done;
        const int16_t (*src)[2] = &fifo[idx];
        int32_t *dst_l = left + done;
        int32_t *dst_r = right + done;
        if (unity_stereo) {
            for (unsigned i = 0; i < span; ++i) {
                dst_l[i] += ((int32_t)src[i][0] * left_gain) >> 15;
                dst_r[i] += ((int32_t)src[i][1] * right_gain) >> 15;
            }
        } else {
            for (unsigned i = 0; i < span; ++i) {
                int s0 = src[i][0], s1 = src[i][1];
                int l = clip16((s0 * m_ll + s1 * m_rl) >> 7);
                int r = clip16((s0 * m_lr + s1 * m_rr) >> 7);
                dst_l[i] += (l * left_gain) >> 15;
                dst_r[i] += (r * right_gain) >> 15;
            }
        }
        xa.read += span;
        done += span;
    }
    return frames;
}
