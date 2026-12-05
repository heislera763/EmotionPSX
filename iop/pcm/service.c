#include <irx.h>
#include <intrman.h>
#include <libsd.h>
#include <loadcore.h>
#include <sifrpc.h>
#include <sysclib.h>
#include <thbase.h>
#include <thsemap.h>
#include "pcm-service.h"
#include "output.h"

IRX_ID("emotionpsx_pcm", 1, 0);

enum {
    PCM_START_FRAMES = 4 * PCM_OUTPUT_FRAMES, /* ~42.7 ms initial ring cushion */
    PCM_RAMP_SAMPLES = 32,                    /* 0.67 ms anti-click linear ramp */
    INCOMING_BYTES   = 16 + PCM_SPU_RAM_CHUNK,
};

/* Direct SPU2 Core 0 register pointers (reverb + ATTR). */
#define SPU2_REG16(off)    ((volatile u16 *)(0xBF900000u + (off)))
#define SPU2_CORE0_ATTR    (*SPU2_REG16(0x019Au))
#define SPU2_CORE0_ESA     SPU2_REG16(0x02E0u)
#define SPU2_CORE0_FB_A    SPU2_REG16(0x02E4u)
#define SPU2_CORE0_FB_B    SPU2_REG16(0x02E8u)
#define SPU2_CORE0_IIR_D0  SPU2_REG16(0x02ECu)
#define SPU2_CORE0_IIR_ALP SPU2_REG16(0x0774u)
#define SPU2_CORE0_IN_L    SPU2_REG16(0x0784u)
#define SPU2_CORE0_IN_R    SPU2_REG16(0x0786u)

static SifRpcDataQueue_t queue;
static SifRpcServerData_t server;
static u8 incoming[INCOMING_BYTES] __attribute__((aligned(64)));
static u8 dma0_buf[PCM_SPU_RAM_CHUNK] __attribute__((aligned(64)));
static struct pcm_reply reply __attribute__((aligned(64)));
static short ring[PCM_RING_FRAMES][2];
static struct pcm_half dma_halves[2] __attribute__((aligned(64)));
static unsigned read_at, write_at, phase;
static short prev_frame[2], last_out[2];
static volatile unsigned consumed, produced, blocks, underruns;
static int space, dma0_done, opened, running, muted;
static int reverb_area_valid, dma0_busy;

static int dma0_complete(int core, void *arg)
{
    (void)core;
    (void)arg;
    iSignalSema(dma0_done);
    return 1;
}

static void dma0_wait_idle(void)
{
    if (dma0_busy) {
        WaitSema(dma0_done);
        dma0_busy = 0;
    }
}

static int spu_ram_upload_async(u32 offset, const void *src, u32 size)
{
    if (!size || size > PCM_SPU_RAM_CHUNK ||
        (offset & 63u) || (size & 63u) ||
        offset + size > PCM_SPU_RAM_SIZE)
        return -1;
    dma0_wait_idle();
    memcpy(dma0_buf, src, size);
    if (sceSdVoiceTrans(0, SD_TRANS_WRITE | SD_TRANS_MODE_DMA,
                        dma0_buf, (u32 *)(PCM_SPU_RAM_BASE + offset), size) < 0)
        return -1;
    dma0_busy = 1;
    return (int)size;
}

static inline void write_reverb_offset(volatile u16 *reg, u16 ps1_val)
{
    /* PS1 8-byte units -> SPU2 20-bit halfword offset (val * 4). */
    reg[0] = (u16)(ps1_val >> 14);
    reg[1] = (u16)(ps1_val << 2);
}

static void core0_set_reverb_enable(int enable)
{
    int on = (enable && reverb_area_valid) ? 1 : 0;
    sceSdSetCoreAttr(0 | SD_CORE_EFFECT_ENABLE, (u16)on);
    sceSdSetParam(0 | SD_PARAM_MMIX, on ? 0x0F00u : 0x0C00u);
}

static void core0_apply_reverb_config(const struct spu2_reverb_config *cfg)
{
    dma0_wait_idle();
    /* Disable reverb writes while updating work area base and FIR/APF offsets. */
    sceSdSetCoreAttr(0 | SD_CORE_EFFECT_ENABLE, 0);

    /* 32 PS1 reverb registers (1F801DC0..1DFF) map 1:1 to SPU2 Core 0 DSP. */
    write_reverb_offset(SPU2_CORE0_FB_A, cfg->regs[0]);
    write_reverb_offset(SPU2_CORE0_FB_B, cfg->regs[1]);
    for (int i = 0; i < 8; ++i)
        SPU2_CORE0_IIR_ALP[i] = cfg->regs[2 + i];
    for (int i = 0; i < 20; ++i)
        write_reverb_offset(SPU2_CORE0_IIR_D0 + (i * 2), cfg->regs[10 + i]);
    *SPU2_CORE0_IN_L = cfg->regs[30];
    *SPU2_CORE0_IN_R = cfg->regs[31];

    if (cfg->mbase >= 0x0200u && cfg->mbase < 0xFF00u) {
        u32 esa = PCM_SPU_RAM_BASE + ((u32)cfg->mbase << 3);
        SPU2_CORE0_ESA[0] = (u16)(esa >> 17);
        SPU2_CORE0_ESA[1] = (u16)(esa >> 1);
        reverb_area_valid = 1;
    } else {
        reverb_area_valid = 0;
    }
    core0_set_reverb_enable(cfg->reverb_on != 0);
}

static void core0_silence(void)
{
    sceSdSetCoreAttr(0 | SD_CORE_EFFECT_ENABLE, 0);
    sceSdSetParam(0 | SD_PARAM_MMIX, 0x0C00u);
    sceSdSetParam(0 | SD_PARAM_MVOLL, 0);
    sceSdSetParam(0 | SD_PARAM_MVOLR, 0);
    sceSdSetParam(0 | SD_PARAM_EVOLL, 0);
    sceSdSetParam(0 | SD_PARAM_EVOLR, 0);
    sceSdSetSwitch(0 | SD_SWITCH_KOFF, 0x00FFFFFFu);
}

static void core0_init(void)
{
    reverb_area_valid = 0;
    sceSdSetTransIntrHandler(0, dma0_complete, NULL);
    sceSdSetCoreAttr(0 | SD_CORE_EFFECT_ENABLE, 0);
    sceSdSetCoreAttr(0 | SD_CORE_IRQ_ENABLE, 0);
    sceSdSetSwitch(0 | SD_SWITCH_VMIXL, 0x00FFFFFFu);
    sceSdSetSwitch(0 | SD_SWITCH_VMIXR, 0x00FFFFFFu);
    sceSdSetSwitch(0 | SD_SWITCH_VMIXEL, 0u);
    sceSdSetSwitch(0 | SD_SWITCH_VMIXER, 0u);
    sceSdSetSwitch(0 | SD_SWITCH_PMON, 0u);
    sceSdSetSwitch(0 | SD_SWITCH_NON, 0u);
    sceSdSetAddr(0 | SD_ADDR_EEA, PCM_SPU_RAM_BASE + PCM_SPU_RAM_SIZE - 2u);
    core0_silence();

    /* Zero the entire 512 KiB PS1 SPU RAM window once at init. */
    dma0_busy = 0;
    memset(incoming, 0, PCM_SPU_RAM_CHUNK);
    for (u32 off = 0; off < PCM_SPU_RAM_SIZE; off += PCM_SPU_RAM_CHUNK)
        spu_ram_upload_async(off, incoming, PCM_SPU_RAM_CHUNK);
    dma0_wait_idle();
}

static void apply_core0_delta(u32 global_mask, u32 koff_mask, u32 kon_mask,
                              u32 pmon_mask, u32 non_mask, u32 eon_mask,
                              u16 mvoll, u16 mvolr, u16 evoll, u16 evolr,
                              u8 noise_clk, u8 reverb_on,
                              const struct spu2_voice_delta *voices, unsigned vcount)
{
    int has_post_lsax = 0;

    for (unsigned i = 0; i < vcount; ++i) {
        const struct spu2_voice_delta *v = &voices[i];
        if (v->voice >= PCM_SPU_NUM_VOICES)
            continue;
        const u16 vc = (u16)(v->voice << 1);
        const u8 m = v->mask;
        if (m & SPU2_V_VOLL)
            sceSdSetParam((u16)(SD_VPARAM_VOLL | vc), v->voll);
        if (m & SPU2_V_VOLR)
            sceSdSetParam((u16)(SD_VPARAM_VOLR | vc), v->volr);
        if (m & SPU2_V_PITCH)
            sceSdSetParam((u16)(SD_VPARAM_PITCH | vc), v->pitch);
        if (m & SPU2_V_ADSR) {
            sceSdSetParam((u16)(SD_VPARAM_ADSR1 | vc), v->adsr1);
            sceSdSetParam((u16)(SD_VPARAM_ADSR2 | vc), v->adsr2);
        }
        if (m & SPU2_V_SSA)
            sceSdSetAddr((u16)(SD_VADDR_SSA | vc), v->ssa);
        if (m & SPU2_V_LSAX_PRE)
            sceSdSetAddr((u16)(SD_VADDR_LSAX | vc), v->lsax);
        if (m & SPU2_V_LSAX_POST)
            has_post_lsax = 1;
    }

    if (global_mask) {
        if (global_mask & SPU2_G_MVOL) {
            sceSdSetParam(0 | SD_PARAM_MVOLL, mvoll);
            sceSdSetParam(0 | SD_PARAM_MVOLR, mvolr);
        }
        if (global_mask & SPU2_G_EVOL) {
            sceSdSetParam(0 | SD_PARAM_EVOLL, evoll);
            sceSdSetParam(0 | SD_PARAM_EVOLR, evolr);
        }
        if (global_mask & SPU2_G_PMON)
            sceSdSetSwitch(0 | SD_SWITCH_PMON, pmon_mask & 0x00FFFFFEu);
        if (global_mask & SPU2_G_NON)
            sceSdSetSwitch(0 | SD_SWITCH_NON, non_mask & 0x00FFFFFFu);
        if (global_mask & SPU2_G_EON) {
            u32 eon = eon_mask & 0x00FFFFFFu;
            sceSdSetSwitch(0 | SD_SWITCH_VMIXEL, eon);
            sceSdSetSwitch(0 | SD_SWITCH_VMIXER, eon);
        }
        if (global_mask & SPU2_G_NOISE) {
            u16 attr = SPU2_CORE0_ATTR;
            SPU2_CORE0_ATTR = (u16)((attr & ~0x3F00u) | (((u16)noise_clk & 0x3Fu) << 8));
        }
        if (global_mask & SPU2_G_REVERB)
            core0_set_reverb_enable(reverb_on != 0);
    }

    u32 kon = kon_mask & 0x00FFFFFFu;
    u32 koff = (koff_mask & ~kon) & 0x00FFFFFFu;
    if (koff)
        sceSdSetSwitch(0 | SD_SWITCH_KOFF, koff);
    if (kon) {
        dma0_wait_idle();
        sceSdSetSwitch(0 | SD_SWITCH_KON, kon);
    }

    if (has_post_lsax) {
        if (kon)
            DelayThread(50);
        for (unsigned i = 0; i < vcount; ++i) {
            const struct spu2_voice_delta *v = &voices[i];
            if (v->voice < PCM_SPU_NUM_VOICES && (v->mask & SPU2_V_LSAX_POST))
                sceSdSetAddr((u16)(SD_VADDR_LSAX | (v->voice << 1)), v->lsax);
        }
    }
}

static void fill(unsigned half)
{
    unsigned frames = pcm_source_frames(phase);
    unsigned avail = produced - consumed;
    if (avail < frames) {
        memset(&dma_halves[half], 0, sizeof dma_halves[half]);
        if (!muted) {
            int ll = last_out[0], lr = last_out[1];
            struct pcm_tile *t = &dma_halves[half].tile[0];
            for (int i = 0; i < PCM_RAMP_SAMPLES; ++i) {
                int gain = PCM_RAMP_SAMPLES - 1 - i;
                t->left[i]  = (short)((ll * gain) >> 5);
                t->right[i] = (short)((lr * gain) >> 5);
            }
            last_out[0] = last_out[1] = 0;
            prev_frame[0] = prev_frame[1] = 0;
            muted = 1;
        }
        ++underruns;
    } else {
        phase = pcm_fill_half(ring[read_at], &dma_halves[half], phase, prev_frame);
        if (muted) {
            struct pcm_tile *t = &dma_halves[half].tile[0];
            for (int i = 0; i < PCM_RAMP_SAMPLES; ++i) {
                t->left[i]  = (short)((t->left[i] * i) >> 5);
                t->right[i] = (short)((t->right[i] * i) >> 5);
            }
            muted = 0;
        }
        struct pcm_tile *tail = &dma_halves[half].tile[1];
        last_out[0] = tail->left[PCM_CHANNEL_SAMPLES - 1];
        last_out[1] = tail->right[PCM_CHANNEL_SAMPLES - 1];
        read_at += frames;
        if (read_at == PCM_RING_FRAMES) read_at = 0;
        consumed += frames;
    }
    ++blocks;
}

static int advance(int core, void *arg)
{
    (void)arg;
    unsigned active = sceSdBlockTransStatus(core, 0) >> 24;
    fill(1 - (active & 1));
    iSignalSema(space);
    return 1;
}

static void stop_output(void)
{
    dma0_wait_idle();
    core0_silence();
    sceSdSetTransIntrHandler(0, NULL, NULL);
    if (running) sceSdBlockTrans(1, SD_TRANS_STOP, NULL, 0);
    sceSdSetTransIntrHandler(1, NULL, NULL);
    running = opened = 0;
}

static int submit_pcm(const short *samples, unsigned frames, int silent)
{
    while (PCM_RING_FRAMES - (produced - consumed) < frames)
        if (WaitSema(space) < 0) return -1;
    unsigned first = PCM_RING_FRAMES - write_at;
    if (first > frames) first = frames;
    if (silent) {
        memset(ring[write_at], 0, first * sizeof ring[0]);
        if (first < frames)
            memset(ring, 0, (frames - first) * sizeof ring[0]);
    } else {
        memcpy(ring[write_at], samples, first * sizeof ring[0]);
        if (first < frames)
            memcpy(ring, samples + 2 * first, (frames - first) * sizeof ring[0]);
    }
    write_at = (write_at + frames) % PCM_RING_FRAMES;
    __asm__ volatile ("" ::: "memory");
    produced += frames;
    if (!running && produced >= PCM_START_FRAMES) {
        fill(0);
        fill(1);
        if (sceSdBlockTrans(1, SD_TRANS_WRITE | SD_TRANS_LOOP,
                            (u8 *)dma_halves, sizeof dma_halves) < 0) {
            stop_output();
            return -1;
        }
        running = 1;
    }
    return (int)frames;
}

static void *dispatch(int command, void *data, int size)
{
    int result = -1;
    if (command == PCM_OPEN && size == 0) {
        if (opened) stop_output();
        if (sceSdInit(0) >= 0) {
            produced = consumed = blocks = underruns = 0;
            read_at = write_at = phase = 0;
            prev_frame[0] = prev_frame[1] = 0;
            last_out[0] = last_out[1] = 0;
            muted = 1;
            core0_init();
            sceSdSetParam(1 | SD_PARAM_MMIX, 0x00CCu);
            sceSdSetParam(1 | SD_PARAM_AVOLL, 0x7FFF);
            sceSdSetParam(1 | SD_PARAM_AVOLR, 0x7FFF);
            sceSdSetParam(1 | SD_PARAM_MVOLL, 0x3FFF);
            sceSdSetParam(1 | SD_PARAM_MVOLR, 0x3FFF);
            sceSdSetParam(1 | SD_PARAM_BVOLL, 0x7FFE);
            sceSdSetParam(1 | SD_PARAM_BVOLR, 0x7FFE);
            sceSdSetTransIntrHandler(1, advance, NULL);
            opened = 1;
            result = 0;
        }
    } else if (opened && command == PCM_SUBMIT && size > 0 &&
               (unsigned)size <= PCM_MAX_FRAMES * 4u && !(size & 3)) {
        result = submit_pcm((const short *)data, (unsigned)size / 4u, 0);
    } else if (opened && command == PCM_SPU_RAM &&
               size >= (int)sizeof(struct spu2_ram_header)) {
        const struct spu2_ram_header *hdr = (const struct spu2_ram_header *)data;
        if ((unsigned)size == sizeof(*hdr) + hdr->size)
            result = spu_ram_upload_async(hdr->offset, (u8 *)data + sizeof(*hdr), hdr->size);
    } else if (opened && command == PCM_SPU_REVERB &&
               size == (int)sizeof(struct spu2_reverb_config)) {
        core0_apply_reverb_config((const struct spu2_reverb_config *)data);
        result = 0;
    } else if (opened && command == PCM_SPU_SYNC &&
               size >= (int)(sizeof(struct spu2_core0_delta) -
                             sizeof(struct spu2_voice_delta) * PCM_SPU_NUM_VOICES)) {
        const struct spu2_core0_delta *d = (const struct spu2_core0_delta *)data;
        if (d->voice_count <= PCM_SPU_NUM_VOICES) {
            apply_core0_delta(d->global_mask, d->koff_mask, d->kon_mask,
                              d->pmon_mask, d->non_mask, d->eon_mask,
                              d->mvoll, d->mvolr, d->evoll, d->evolr,
                              d->noise_clk, d->reverb_on, d->voices, d->voice_count);
            result = 0;
        }
    } else if (opened && command == PCM_SUBMIT_FRAME &&
               size >= (int)sizeof(struct pcm_frame_header)) {
        const struct pcm_frame_header *h = (const struct pcm_frame_header *)data;
        const unsigned vbytes = (unsigned)h->voice_count * sizeof(struct spu2_voice_delta);
        const unsigned pbytes = h->pcm_silent ? 0u : (unsigned)h->pcm_frames * 4u;
        if (h->voice_count <= PCM_SPU_NUM_VOICES &&
            h->pcm_frames <= PCM_MAX_FRAMES &&
            (unsigned)size == sizeof(*h) + vbytes + pbytes) {
            const struct spu2_voice_delta *voices =
                (const struct spu2_voice_delta *)((const u8 *)data + sizeof(*h));
            if (h->voice_count || h->global_mask || h->koff_mask || h->kon_mask) {
                apply_core0_delta(h->global_mask, h->koff_mask, h->kon_mask,
                                  h->pmon_mask, h->non_mask, h->eon_mask,
                                  h->mvoll, h->mvolr, h->evoll, h->evolr,
                                  h->noise_clk, h->reverb_on, voices, h->voice_count);
            }
            if (h->pcm_frames > 0) {
                const short *pcm = (const short *)((const u8 *)data + sizeof(*h) + vbytes);
                result = submit_pcm(pcm, h->pcm_frames, h->pcm_silent != 0);
            } else {
                result = 0;
            }
        }
    } else if (opened && command == PCM_VOLUME && size == sizeof(int)) {
        int percent;
        memcpy(&percent, data, sizeof percent);
        if (percent >= 0 && percent <= 100) {
            unsigned bgain = (unsigned)percent * 0x7FFEu / 100u;
            unsigned again = (unsigned)percent * 0x7FFFu / 100u;
            sceSdSetParam(1 | SD_PARAM_BVOLL, (u16)bgain);
            sceSdSetParam(1 | SD_PARAM_BVOLR, (u16)bgain);
            sceSdSetParam(1 | SD_PARAM_AVOLL, (u16)again);
            sceSdSetParam(1 | SD_PARAM_AVOLR, (u16)again);
            result = 0;
        }
    } else if (opened && command == PCM_STATUS && size == 0) {
        result = 0;
    } else if (opened && command == PCM_CLOSE && size == 0) {
        stop_output();
        result = 0;
    }
    int state;
    CpuSuspendIntr(&state);
    reply = (struct pcm_reply){ result, blocks, underruns, produced - consumed };
    CpuResumeIntr(state);
    return &reply;
}

static void serve(void *arg)
{
    (void)arg;
    sceSifInitRpc(0);
    sceSifSetRpcQueue(&queue, GetThreadId());
    sceSifRegisterRpc(&server, PCM_RPC_ID, dispatch, incoming, NULL, NULL, &queue);
    sceSifRpcLoop(&queue);
}

int _start(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    iop_sema_t sem = { .initial = 0, .max = 1 };
    space = CreateSema(&sem);
    if (space < 0) return MODULE_NO_RESIDENT_END;
    dma0_done = CreateSema(&sem);
    if (dma0_done < 0) {
        DeleteSema(space);
        return MODULE_NO_RESIDENT_END;
    }
    iop_thread_t thread = { .attr = TH_C, .thread = serve, .stacksize = 4096, .priority = 40 };
    int id = CreateThread(&thread);
    if (id >= 0 && StartThread(id, NULL) >= 0) return MODULE_RESIDENT_END;
    if (id >= 0) DeleteThread(id);
    DeleteSema(dma0_done);
    DeleteSema(space);
    return MODULE_NO_RESIDENT_END;
}
