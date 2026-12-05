#include <kernel.h>
#include <sifrpc.h>
#include <string.h>
#include <unistd.h>
#include "pcm-client.h"
#include "sdk-module.h"

extern const unsigned char pcm_libsd[], pcm_libsd_end[], pcm_irx[], pcm_irx_end[];
static SifRpcClientData_t service __attribute__((aligned(64)));
static uint8_t outgoing[16 + PCM_SPU_RAM_CHUNK] __attribute__((aligned(64)));
static struct { struct pcm_reply value; } __attribute__((aligned(64))) reply;

static int call(int command, int bytes)
{
    if (!service.server || sceSifCallRpc(&service, command, 0, outgoing, bytes,
                                         &reply, sizeof reply.value, NULL, NULL) < 0)
        return -1;
    const struct pcm_reply *received = UNCACHED_SEG(&reply);
    return received->result;
}

int ps2_pcm_open(void)
{
    if (ps2_start_module("freesd", pcm_libsd, pcm_libsd_end) < 0 ||
        ps2_start_module("emotionpsx_pcm", pcm_irx, pcm_irx_end) < 0)
        return -1;
    memset(&service, 0, sizeof service);
    for (unsigned i = 0; i < 50 && !service.server; ++i) {
        if (sceSifBindRpc(&service, PCM_RPC_ID, 0) < 0) return -1;
        if (!service.server) usleep(10000);
    }
    return call(PCM_OPEN, 0);
}

int ps2_pcm_submit(const int16_t *samples, unsigned frames)
{
    if (!frames || frames > PCM_MAX_FRAMES) return -1;
    memcpy(outgoing, samples, frames * 4u);
    return call(PCM_SUBMIT, (int)(frames * 4u));
}

int ps2_pcm_spu_ram(uint32_t offset, const void *data, uint32_t size)
{
    if (!size || size > PCM_SPU_RAM_CHUNK ||
        (offset & 63u) || (size & 63u) ||
        offset + size > PCM_SPU_RAM_SIZE)
        return -1;
    struct spu2_ram_header hdr = { offset, size, 0, 0 };
    memcpy(outgoing, &hdr, sizeof hdr);
    memcpy(outgoing + sizeof hdr, data, size);
    return call(PCM_SPU_RAM, (int)(sizeof hdr + size));
}

int ps2_pcm_spu_reverb(const struct spu2_reverb_config *cfg)
{
    if (!cfg) return -1;
    memcpy(outgoing, cfg, sizeof *cfg);
    return call(PCM_SPU_REVERB, (int)sizeof *cfg);
}

int ps2_pcm_spu_sync(const struct spu2_core0_delta *delta)
{
    if (!delta || delta->voice_count > PCM_SPU_NUM_VOICES) return -1;
    unsigned bytes = (unsigned)((const uint8_t *)&delta->voices[delta->voice_count] -
                                (const uint8_t *)delta);
    memcpy(outgoing, delta, bytes);
    return call(PCM_SPU_SYNC, (int)bytes);
}

int ps2_pcm_submit_frame(const struct spu2_core0_delta *delta,
                         const int16_t *samples, unsigned frames, int pcm_silent)
{
    if (frames > PCM_MAX_FRAMES) return -1;
    struct pcm_frame_header hdr;
    hdr.pcm_frames  = (uint16_t)frames;
    hdr.pcm_silent  = (uint16_t)(pcm_silent != 0);
    if (delta) {
        if (delta->voice_count > PCM_SPU_NUM_VOICES) return -1;
        hdr.global_mask = delta->global_mask;
        hdr.koff_mask   = delta->koff_mask;
        hdr.kon_mask    = delta->kon_mask;
        hdr.pmon_mask   = delta->pmon_mask;
        hdr.non_mask    = delta->non_mask;
        hdr.eon_mask    = delta->eon_mask;
        hdr.mvoll       = delta->mvoll;
        hdr.mvolr       = delta->mvolr;
        hdr.evoll       = delta->evoll;
        hdr.evolr       = delta->evolr;
        hdr.voice_count = delta->voice_count;
        hdr.noise_clk   = delta->noise_clk;
        hdr.reverb_on   = delta->reverb_on;
        hdr.pad         = 0;
    } else {
        memset(&hdr.global_mask, 0, sizeof hdr - 4u);
    }

    unsigned pos = (unsigned)sizeof hdr;
    memcpy(outgoing, &hdr, sizeof hdr);
    if (delta && delta->voice_count) {
        unsigned vbytes = (unsigned)delta->voice_count * sizeof(struct spu2_voice_delta);
        memcpy(outgoing + pos, delta->voices, vbytes);
        pos += vbytes;
    }
    if (frames && !pcm_silent) {
        unsigned pbytes = frames * 4u;
        memcpy(outgoing + pos, samples, pbytes);
        pos += pbytes;
    }
    return call(PCM_SUBMIT_FRAME, (int)pos);
}

int ps2_pcm_volume(int percent)
{
    if (percent < 0 || percent > 100) return -1;
    memcpy(outgoing, &percent, sizeof percent);
    return call(PCM_VOLUME, (int)sizeof percent);
}

void ps2_pcm_last_stats(struct pcm_reply *stats)
{
    *stats = *(const volatile struct pcm_reply *)UNCACHED_SEG(&reply);
}

int ps2_pcm_status(struct pcm_reply *stats)
{
    if (call(PCM_STATUS, 0) < 0) return -1;
    *stats = *(const struct pcm_reply *)UNCACHED_SEG(&reply);
    return 0;
}

int ps2_pcm_close(void)
{
    return call(PCM_CLOSE, 0);
}
