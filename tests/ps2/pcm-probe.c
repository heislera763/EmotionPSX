#include <debug.h>
#include <iopcontrol.h>
#include <iopheap.h>
#include <kernel.h>
#include <math.h>
#include <sbv_patches.h>
#include <sifrpc.h>
#include <stdio.h>
#include <unistd.h>
#include "pcm-client.h"
#include "screen-report.h"

int main(void)
{
    init_scr();
    draw_report("EE3START");
    usleep(1000000);
    sceSifInitRpc(0);
    if (!SifIopReset(NULL, 0)) goto fail;
    for (unsigned i = 0; i < 250 && !SifIopSync(); ++i) usleep(20000);
    if (!SifIopSync()) goto fail;
    sceSifInitRpc(0);
    if (SifInitIopHeap() < 0 || sbv_patch_enable_lmb() < 0 || ps2_pcm_open() < 0) goto fail;
    /* Reopen a live stream as a second EE program on the same IOP would. */
    static const int16_t preroll[1024][2];
    struct pcm_reply stats;
    if (ps2_pcm_submit(&preroll[0][0], 1024) != 1024 ||
        ps2_pcm_open() < 0 || ps2_pcm_status(&stats) < 0 ||
        stats.output_blocks || stats.underrun_blocks || stats.queued_frames) goto fail;
    draw_report("EE3AUDIOINIT");
    const unsigned hz[4][2] = {{0, 0}, {441, 735}, {882, 1176}, {0, 0}};
    int16_t samples[300][2];
    unsigned bytes = 0;
    for (unsigned segment = 0; segment < 4; ++segment) {
        for (unsigned i = 0; i < 300; ++i)
            for (unsigned ch = 0; ch < 2; ++ch)
                samples[i][ch] = (int16_t)(10000 * sin(i * hz[segment][ch] * (6.283185307179586 / 44100)));
        for (unsigned block = 0; block < 294; ++block) {
            if (ps2_pcm_submit(&samples[0][0], 300) != 300) goto fail;
            bytes += sizeof samples;
        }
    }
    if (ps2_pcm_status(&stats) < 0 || !stats.output_blocks || stats.underrun_blocks) goto fail;
    usleep(140000);
    if (ps2_pcm_close() < 0) goto fail;
    char msg[64];
    snprintf(msg, sizeof msg, "EE3PCMCLOCK %X", bytes);
    draw_report(msg);
    SleepThread();
    return 0;
fail:
    draw_report("EE3FAIL");
    SleepThread();
    return 1;
}
