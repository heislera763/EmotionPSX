/*
 * EmotionPSX — PlayStation 1 SPU
 *
 * On PS2 (PLATFORM_PS2), the 24 PS1 ADPCM voices run natively on SPU2 Core 0
 * hardware (hardware ADPCM decode, hardware ADSR, hardware 4-point Gaussian
 * interpolation, pitch scaled 147/160 for Core 0's 48 kHz clock), while CD-DA
 * and XA audio stream through Core 1 AutoDMA. The EE retains a lightweight
 * cycle-exact metadata tracker for ENVX, ENDX, repeat_addr, SPUSTAT, and IRQ9
 * without decoding ADPCM or mixing voices in software.
 *
 * On host builds (or when audio is disabled), the exact software ADPCM mixer
 * runs so portable host checks (check-spu-clock) verify full mixer behavior.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_backend.h"
#include "cd-xa.h"
#include "config.h"
#include "ee-profile.h"
#include "emotion.h"
#include "jit-publish.h"
#include "scheduler.h"
#include "spu.h"

#ifdef PLATFORM_PS2
#include "pcm-client.h"
extern void Audio_Backend_PlayFrame(const struct spu2_core0_delta *delta,
                                    const int16_t *buffer, unsigned frames, int pcm_silent);
#endif

enum {
    SPU_RAM_SIZE      = 512 * 1024,
    SPU_NUM_VOICES    = 24,
    SPU_SAMPLE_RATE   = 44100,
    SPU_MAX_VOLUME    = 100,
    SAMPLES_PER_FRAME = 735,
    SPU_MIX_BUF_SIZE  = (SAMPLES_PER_FRAME + 15) & ~15,
    CYCLES_PER_SAMPLE = 768,
};

typedef enum {
    ADSR_ATTACK = 0,
    ADSR_DECAY,
    ADSR_SUSTAIN,
    ADSR_RELEASE,
    ADSR_OFF,
} adsr_phase_t;

typedef struct {
    int16_t  vol_l, vol_r;
    uint16_t pitch;
    uint16_t start_addr;
    uint16_t adsr_lo, adsr_hi;
    uint16_t adsr_level;
    uint16_t repeat_addr;
    uint32_t pitch_block_samples;

    int      active;
    uint32_t current_addr;
    uint32_t sample_pos;
    int16_t  prev[2];
    int16_t  decoded[28];
    int      block_decoded;
    uint8_t  block_flags;
    int      ignore_loop;

    int32_t      adsr_vol;
    adsr_phase_t adsr_phase;
    int32_t      adsr_counter;
    int32_t      adsr_ci;
    int32_t      adsr_step;
    int8_t       adsr_exp;
    int8_t       adsr_inc;
    int8_t       adsr_batch_shift;
    int32_t      adsr_sl;
} spu_voice_t;

static uint8_t spu_ram[SPU_RAM_SIZE] __attribute__((aligned(64)));
static spu_voice_t voices[SPU_NUM_VOICES];

/* Global SPU registers */
static int16_t  main_vol_l, main_vol_r;
static uint16_t key_on_lo, key_on_hi;
static uint32_t endx;
static uint16_t spu_cnt, spu_stat;
static uint64_t status_deadline, status_write_until;
static uint16_t status_write_value;
static uint16_t transfer_addr, data_fifo;
static uint32_t transfer_ptr;
static int      pending_voice_stop;
static uint32_t pending_kon;
static uint16_t spu_reg_store[256];

/* IRQ9 address comparator */
static uint32_t spu_irq_addr;
static int      spu_irq_enabled;
static int      spu_irq_fired;

/* Sample clock & mix buffers */
static int16_t mix_buffer[SPU_MIX_BUF_SIZE * 2] __attribute__((aligned(16)));
static int32_t mix_buf_l[SPU_MIX_BUF_SIZE] __attribute__((aligned(16)));
static int32_t mix_buf_r[SPU_MIX_BUF_SIZE] __attribute__((aligned(16)));
static int     spu_initialized;
static int     spu_output_ready;
static int     spu_samples_generated;
static uint64_t spu_sample_cycle;

#ifndef PLATFORM_PS2
static const int16_t adpcm_filter[5][2] = {
    {   0,   0 },
    {  60,   0 },
    { 115, -52 },
    {  98, -55 },
    { 122, -60 },
};
#endif

#ifdef PLATFORM_PS2
extern void ee_spu_mix_and_clamp(const int32_t *ml, const int32_t *mr,
                                 int16_t *out, int num_samples,
                                 int32_t vol_l, int32_t vol_r);

/* Hardware SPU2 Core 0 dirty-state tracker (2048 × 256-byte SPU RAM pages) */
static int      spu_hw_active;
static uint32_t ram_dirty_pages[64];
static int      ram_dirty_any;
static uint8_t  v_dirty[SPU_NUM_VOICES];
static uint32_t g_dirty;
static uint32_t delta_kon, delta_koff;
static uint32_t hw_pmon_mask, hw_non_mask, hw_eon_mask;
static uint16_t hw_evoll, hw_evolr, hw_reverb_mbase;
static int      hw_reverb_cfg_dirty;
static int      frame_has_cd_audio;

static inline uint16_t scale_pitch_48k(uint16_t raw_pitch)
{
    uint32_t capped = raw_pitch < 0x3FFFu ? raw_pitch : 0x3FFFu;
    return (uint16_t)((capped * 147u + 80u) / 160u);
}

static inline void mark_ram_dirty(uint32_t addr, uint32_t bytes)
{
    if (!spu_hw_active || !bytes)
        return;
    uint32_t p0 = addr >> 8;
    uint32_t p1 = (addr + bytes - 1u) >> 8;
    for (uint32_t p = p0; p <= p1; ++p)
        ram_dirty_pages[p >> 5] |= 1u << (p & 31u);
    ram_dirty_any = 1;
}

static void spu_hw_flush_ram(void)
{
    if (!spu_hw_active || !ram_dirty_any)
        return;

    enum cost prev = profile_switch(COST_SPU);
    unsigned page = 0;
    while (page < 2048u) {
        uint32_t word = ram_dirty_pages[page >> 5];
        if (!word) {
            page = (page & ~31u) + 32u;
            continue;
        }
        unsigned bit = page & 31u;
        word >>= bit;
        if (!word) {
            page = (page & ~31u) + 32u;
            continue;
        }
        unsigned skip = (unsigned)__builtin_ctz(word);
        page += skip;

        unsigned start = page;
        unsigned max_pages = PCM_SPU_RAM_CHUNK >> 8; /* 64 pages = 16 KiB */
        unsigned count = 0;
        while (page < 2048u && count < max_pages &&
               (ram_dirty_pages[page >> 5] & (1u << (page & 31u)))) {
            ram_dirty_pages[page >> 5] &= ~(1u << (page & 31u));
            ++page;
            ++count;
        }
        ps2_pcm_spu_ram(start << 8, spu_ram + (start << 8), count << 8);
    }
    ram_dirty_any = 0;
    profile_switch(prev);
}

static void spu_hw_flush_reverb(void)
{
    if (!spu_hw_active || !hw_reverb_cfg_dirty)
        return;
    struct spu2_reverb_config cfg;
    cfg.mbase = hw_reverb_mbase;
    cfg.reverb_on = (uint16_t)(((spu_cnt & 0x8080u) == 0x8080u) ? 1u : 0u);
    memcpy(cfg.regs, &spu_reg_store[0xE0], sizeof cfg.regs);
    enum cost prev = profile_switch(COST_AUDIO);
    ps2_pcm_spu_reverb(&cfg);
    profile_switch(prev);
    hw_reverb_cfg_dirty = 0;
    g_dirty &= ~SPU2_G_REVERB;
}

static void build_core0_delta(struct spu2_core0_delta *out)
{
    out->global_mask = g_dirty;
    out->koff_mask   = delta_koff;
    out->kon_mask    = delta_kon;
    out->pmon_mask   = hw_pmon_mask;
    out->non_mask    = hw_non_mask;
    out->eon_mask    = hw_eon_mask;
    if ((spu_cnt & 0xC000u) == 0xC000u) {
        out->mvoll = (uint16_t)main_vol_l;
        out->mvolr = (uint16_t)main_vol_r;
    } else {
        out->mvoll = 0;
        out->mvolr = 0;
    }
    out->evoll     = hw_evoll;
    out->evolr     = hw_evolr;
    out->noise_clk = (uint8_t)((spu_cnt >> 8) & 0x3Fu);
    out->reverb_on = (uint8_t)(((spu_cnt & 0x8080u) == 0x8080u) ? 1u : 0u);
    out->pad       = 0;

    unsigned count = 0;
    for (unsigned i = 0; i < SPU_NUM_VOICES; ++i) {
        uint8_t mask = v_dirty[i];
        if (!mask)
            continue;
        const spu_voice_t *v = &voices[i];
        struct spu2_voice_delta *dst = &out->voices[count++];
        dst->voice = (uint8_t)i;
        dst->mask  = mask;
        dst->voll  = (uint16_t)v->vol_l;
        dst->volr  = (uint16_t)v->vol_r;
        dst->pitch = scale_pitch_48k(v->pitch);
        dst->adsr1 = v->adsr_lo;
        dst->adsr2 = v->adsr_hi;
        dst->ssa   = PCM_SPU_RAM_BASE + ((uint32_t)(v->start_addr & ~1u) << 3);
        dst->lsax  = PCM_SPU_RAM_BASE + ((uint32_t)(v->repeat_addr & ~1u) << 3);
        v_dirty[i] = 0;
    }
    out->voice_count = (uint8_t)count;
    g_dirty = 0;
    delta_koff = 0;
    delta_kon = 0;
}

static void spu_hw_sync_now(void)
{
    if (!spu_hw_active)
        return;
    spu_hw_flush_ram();
    spu_hw_flush_reverb();
    struct spu2_core0_delta delta;
    build_core0_delta(&delta);
    if (delta.voice_count || delta.global_mask || delta.koff_mask || delta.kon_mask) {
        enum cost prev = profile_switch(COST_AUDIO);
        ps2_pcm_spu_sync(&delta);
        profile_switch(prev);
    }
}
#endif

/* ---- ADSR envelope engine ---- */

static void adsr_reload_params(spu_voice_t *v)
{
    const uint16_t lo = v->adsr_lo;
    const uint16_t hi = v->adsr_hi;
    v->adsr_sl = (int32_t)(((lo & 0x0Fu) + 1u) << 11);

    int shift, step_idx, is_exp, is_dec;
    switch (v->adsr_phase) {
    case ADSR_ATTACK:
        shift    = (lo >> 10) & 0x1F;
        step_idx = (lo >> 8) & 0x03;
        is_exp   = (lo >> 15) & 1;
        is_dec   = 0;
        break;
    case ADSR_DECAY:
        shift    = (lo >> 4) & 0x0F;
        step_idx = 0;
        is_exp   = 1;
        is_dec   = 1;
        break;
    case ADSR_SUSTAIN:
        shift    = (hi >> 8) & 0x1F;
        step_idx = (hi >> 6) & 0x03;
        is_exp   = (hi >> 15) & 1;
        is_dec   = (hi >> 14) & 1;
        break;
    case ADSR_RELEASE:
        shift    = hi & 0x1F;
        step_idx = 0;
        is_exp   = (hi >> 5) & 1;
        is_dec   = 1;
        break;
    default:
        v->adsr_ci = 0;
        v->adsr_batch_shift = 0;
        v->adsr_step = 0;
        v->adsr_exp = 0;
        v->adsr_inc = 0;
        return;
    }

    int ci_shift = shift - 11;
    v->adsr_ci = (ci_shift > 0) ? (0x8000 >> ci_shift) : 0x8000;
    int batch_shift = 15 - (ci_shift > 0 ? ci_shift : 0);
    v->adsr_batch_shift = (int8_t)(batch_shift > 0 ? batch_shift : 0);

    int su = 11 - shift;
    int raw_step = is_dec ? (8 - step_idx) : (7 - step_idx);
    int32_t base = (su > 0) ? (raw_step << su) : raw_step;
    v->adsr_step = is_dec ? -base : base;
    v->adsr_exp  = (int8_t)is_exp;
    v->adsr_inc  = (int8_t)(!is_dec);
}

static inline void adsr_tick(spu_voice_t *v)
{
    int32_t ci = v->adsr_ci;
    if (__builtin_expect(v->adsr_exp & v->adsr_inc & (v->adsr_vol > 0x6000), 0))
        ci >>= 2;

    v->adsr_counter += ci;
    if (__builtin_expect(v->adsr_counter < 0x8000, 1))
        return;

    v->adsr_counter &= 0x7FFF;

    int32_t vol = v->adsr_vol;
    int32_t step = v->adsr_step;
    if (__builtin_expect(v->adsr_exp & !v->adsr_inc, 0))
        step = (step * vol) >> 15;

    vol += step;

    switch (v->adsr_phase) {
    case ADSR_ATTACK:
        if (vol >= 0x7FFF || vol < 0) {
            vol = 0x7FFF;
            v->adsr_phase = ADSR_DECAY;
            v->adsr_counter = 0;
            adsr_reload_params(v);
        }
        break;
    case ADSR_DECAY:
        if (vol < 0)
            vol = 0;
        if (vol <= v->adsr_sl) {
            v->adsr_phase = ADSR_SUSTAIN;
            v->adsr_counter = 0;
            adsr_reload_params(v);
        }
        break;
    case ADSR_SUSTAIN:
        if (v->adsr_inc) {
            if (vol >= 0x7FFF || vol < 0)
                vol = 0x7FFF;
        } else {
            if (vol < 0)
                vol = 0;
        }
        break;
    case ADSR_RELEASE:
        if (vol <= 0) {
            vol = 0;
            v->adsr_phase = ADSR_OFF;
            v->active = 0;
        }
        break;
    default:
        break;
    }

    v->adsr_vol = vol;
    v->adsr_level = (uint16_t)((uint32_t)vol & 0x7FFFu);
}

/* Signed Q14 fixed volume register -> signed Q15 multiplier. */
static inline int32_t get_effective_volume(int16_t raw)
{
    int32_t level = raw & 0x7FFF;
    if (raw & (int16_t)0x8000)
        return level < 0x4000 ? level * 2 : 0x7FFF;
    if (level >= 0x4000)
        level -= 0x8000;
    return level * 2;
}

static inline int32_t clamp_sample(int32_t sample)
{
    return sample > INT16_MAX ? INT16_MAX : sample < INT16_MIN ? INT16_MIN : sample;
}

static void mix_and_clamp(int32_t *__restrict__ ml, int32_t *__restrict__ mr,
                          int16_t *__restrict__ out, int num_samples,
                          int vol_l, int vol_r)
{
#ifdef PLATFORM_PS2
    if ((((uintptr_t)ml | (uintptr_t)mr | (uintptr_t)out) & 15u) == 0u) {
        ee_spu_mix_and_clamp(ml, mr, out, num_samples, vol_l, vol_r);
        return;
    }
#endif
    for (int i = 0; i < num_samples; ++i) {
        int32_t sl = (clamp_sample(ml[i]) * vol_l) >> 15;
        int32_t sr = (clamp_sample(mr[i]) * vol_r) >> 15;
        out[i * 2]     = (int16_t)clamp_sample(sl);
        out[i * 2 + 1] = (int16_t)clamp_sample(sr);
    }
}

/* ---- ADPCM block metadata & software decode ---- */

static inline void check_voice_irq9(uint32_t addr)
{
    if (spu_irq_enabled && !spu_irq_fired && ((spu_irq_addr - addr) & (SPU_RAM_SIZE - 1u)) < 16u) {
        spu_stat |= 0x0040;
        spu_irq_fired = 1;
        SignalInterrupt(9);
    }
}

static inline void advance_voice_block(spu_voice_t *v, unsigned index)
{
    v->sample_pos -= 28u << 12;
    v->block_decoded = 0;
    if (!(v->block_flags & 1u)) {
        v->current_addr = (v->current_addr + 16u) & (SPU_RAM_SIZE - 1u);
        return;
    }
    endx |= 1u << index;
    v->current_addr = (uint32_t)(v->repeat_addr & ~1u) << 3;
    if (!(v->block_flags & 2u)) {
        v->adsr_vol = 0;
        v->adsr_level = 0;
        v->adsr_phase = ADSR_OFF;
        v->active = 0;
    }
}

#ifndef PLATFORM_PS2
static void decode_adpcm_block(spu_voice_t *v, uint32_t addr)
{
    const uint8_t *block = &spu_ram[addr & (SPU_RAM_SIZE - 1u)];
    const int shift  = block[0] & 0x0F;
    const uint8_t flags = block[1];
    int filter = (block[0] >> 4) & 0x07;
    if (filter > 4)
        filter = 4;

    int16_t *dst = v->decoded;
    const int rshift = 16 + shift;

    if (filter == 0) {
        for (int i = 0; i < 14; ++i) {
            uint32_t byte = block[2 + i];
            dst[i * 2]     = (int16_t)(((int32_t)(byte << 28)) >> rshift);
            dst[i * 2 + 1] = (int16_t)(((int32_t)((byte & 0xF0u) << 24)) >> rshift);
        }
        v->prev[0] = dst[27];
        v->prev[1] = dst[26];
    } else {
        const int32_t f0 = adpcm_filter[filter][0];
        const int32_t f1 = adpcm_filter[filter][1];
        int32_t p1 = v->prev[0];
        int32_t p2 = v->prev[1];
        for (int i = 0; i < 14; ++i) {
            uint32_t byte = block[2 + i];
            int32_t lo = ((int32_t)(byte << 28)) >> rshift;
            int32_t hi = ((int32_t)((byte & 0xF0u) << 24)) >> rshift;

            int32_t s0 = clamp_sample(lo + ((p1 * f0 + p2 * f1 + 32) >> 6));
            dst[i * 2] = (int16_t)s0;
            p2 = p1;
            p1 = s0;

            int32_t s1 = clamp_sample(hi + ((p1 * f0 + p2 * f1 + 32) >> 6));
            dst[i * 2 + 1] = (int16_t)s1;
            p2 = p1;
            p1 = s1;
        }
        v->prev[0] = (int16_t)p1;
        v->prev[1] = (int16_t)p2;
    }

    v->block_decoded = 1;
    v->block_flags = flags;
    if ((flags & 4u) && !v->ignore_loop)
        v->repeat_addr = (uint16_t)(addr >> 3);
}
#else
/* O(blocks) metadata-only advance for SPU2 Core 0 hardware voices:
 * tracks ENVX, ENDX, repeat_addr, and IRQ9 with zero ADPCM decoding or mixing. */
static void advance_voice_hw_only(spu_voice_t *v, unsigned index, int num_samples)
{
    const uint32_t v_pitch = v->pitch < 0x3FFFu ? v->pitch : 0x3FFFu;
    int s = 0;

    while (s < num_samples && v->active) {
        if (__builtin_expect(!v->block_decoded, 0)) {
            check_voice_irq9(v->current_addr);
            uint8_t flags = spu_ram[(v->current_addr + 1u) & (SPU_RAM_SIZE - 1u)];
            v->block_flags = flags;
            if ((flags & 4u) && !v->ignore_loop)
                v->repeat_addr = (uint16_t)(v->current_addr >> 3);
            v->block_decoded = 1;
        }

        int32_t adsr_inc = v->adsr_ci;
        int shift = v->adsr_batch_shift;
        if (__builtin_expect(v->adsr_exp & v->adsr_inc & (v->adsr_vol > 0x6000), 0)) {
            adsr_inc >>= 2;
            shift = shift > 2 ? shift - 2 : 0;
        }
        const int steady = (v->adsr_phase == ADSR_SUSTAIN) &&
                           ((v->adsr_inc && v->adsr_vol == 0x7FFF) ||
                            (!v->adsr_inc && v->adsr_vol == 0));

        int batch = num_samples - s;
        if (!steady && adsr_inc > 0) {
            int32_t rem = 0x7FFF - v->adsr_counter;
            int adsr_avail = (rem >= 0) ? (rem >> shift) : 0;
            if (adsr_avail < batch)
                batch = adsr_avail;
        }
        if (v_pitch > 0) {
            int block_avail;
            if (__builtin_expect(v->sample_pos < v_pitch, 1)) {
                uint32_t n = v->pitch_block_samples;
                block_avail = (v->sample_pos + (n - 1u) * v_pitch >= (28u << 12))
                    ? (int)(n - 1u) : (int)n;
            } else {
                uint32_t pos_rem = (28u << 12) - v->sample_pos;
                block_avail = (v_pitch == 0x1000u)
                    ? (int)((pos_rem + 4095u) >> 12)
                    : (int)((pos_rem + v_pitch - 1u) / v_pitch);
            }
            if (block_avail < batch)
                batch = block_avail;
        }

        if (batch > 0) {
            v->sample_pos += v_pitch * (uint32_t)batch;
            v->adsr_counter += adsr_inc * batch;
            if (steady)
                v->adsr_counter &= 0x7FFF;
            s += batch;
            if (__builtin_expect((v->sample_pos >> 12) >= 28u, 0))
                advance_voice_block(v, index);
            if (s >= num_samples || !v->active)
                break;
        }

        if (__builtin_expect(!v->block_decoded, 0)) {
            check_voice_irq9(v->current_addr);
            uint8_t flags = spu_ram[(v->current_addr + 1u) & (SPU_RAM_SIZE - 1u)];
            v->block_flags = flags;
            if ((flags & 4u) && !v->ignore_loop)
                v->repeat_addr = (uint16_t)(v->current_addr >> 3);
            v->block_decoded = 1;
        }

        adsr_tick(v);
        if (v->adsr_phase == ADSR_OFF) {
            v->active = 0;
            break;
        }
        v->sample_pos += v_pitch;
        ++s;
        if (__builtin_expect((v->sample_pos >> 12) >= 28u, 0))
            advance_voice_block(v, index);
    }
}
#endif

/* ---- Key On / Key Off / Voice Control ---- */

static void process_key_on(uint32_t kon)
{
    while (kon) {
        unsigned i = (unsigned)__builtin_ctz(kon);
        kon &= kon - 1u;
        if (i >= SPU_NUM_VOICES)
            break;
        spu_voice_t *v = &voices[i];
        v->active        = 1;
        v->current_addr  = (uint32_t)(v->start_addr & ~1u) << 3;
        v->sample_pos    = 0;
        v->prev[0]       = 0;
        v->prev[1]       = 0;
        v->block_decoded = 0;
        v->ignore_loop   = 0;
        v->adsr_vol      = 0;
        v->adsr_phase    = ADSR_ATTACK;
        v->adsr_counter  = 0;
        v->adsr_level    = 0;
        adsr_reload_params(v);
        endx &= ~(1u << i);
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            delta_kon  |= 1u << i;
            delta_koff &= ~(1u << i);
            v_dirty[i] &= (uint8_t)~SPU2_V_LSAX_POST;
        }
#endif
    }
}

static void apply_voice_control(void)
{
    if (pending_voice_stop) {
        for (unsigned i = 0; i < SPU_NUM_VOICES; ++i) {
            spu_voice_t *v = &voices[i];
            if (!v->active)
                continue;
            v->active = 0;
            v->adsr_phase = ADSR_OFF;
            v->adsr_vol = v->adsr_level = 0;
        }
        pending_voice_stop = 0;
    }
    if (pending_kon) {
        process_key_on(pending_kon);
        pending_kon = 0;
    }
}

static void process_key_off(uint32_t koff)
{
#ifdef PLATFORM_PS2
    /* If a voice was keyed on earlier in this same frame and is now keyed off,
     * flush the earlier KON first so short percussive notes play and release. */
    if (spu_hw_active && (koff & delta_kon))
        spu_hw_sync_now();
#endif
    while (koff) {
        unsigned i = (unsigned)__builtin_ctz(koff);
        koff &= koff - 1u;
        if (i >= SPU_NUM_VOICES)
            break;
        spu_voice_t *v = &voices[i];
        if (v->active) {
            v->adsr_phase = ADSR_RELEASE;
            v->adsr_counter = 0;
            adsr_reload_params(v);
        }
#ifdef PLATFORM_PS2
        if (spu_hw_active)
            delta_koff |= 1u << i;
#endif
    }
}

/* ---- Transfer status & IRQ9 helpers ---- */

static void advance_sound_transfer(uint32_t bytes, int check_end)
{
    if (spu_irq_enabled && !spu_irq_fired) {
        uint32_t distance = (spu_irq_addr - transfer_ptr) & (SPU_RAM_SIZE - 1u);
        if (distance < bytes || (check_end && distance == bytes)) {
            spu_stat |= 0x0040;
            spu_irq_fired = 1;
            SignalInterrupt(9);
        }
    }
    transfer_ptr = (transfer_ptr + bytes) & (SPU_RAM_SIZE - 1u);
}

static uint64_t next_sound_tick(uint64_t now)
{
    return now + (CYCLES_PER_SAMPLE - now % CYCLES_PER_SAMPLE);
}

static void update_transfer_status(uint64_t now)
{
    if (!status_deadline || now < status_deadline)
        return;

    unsigned mode = spu_cnt & 0x30u;
    unsigned requests = 0;
    if (mode == 0x20u)
        requests = 0x280u;
    if (mode == 0x30u) {
        requests = 0x180u;
        if ((spu_stat & 0x30u) != mode && now - status_deadline < CYCLES_PER_SAMPLE) {
            requests = spu_stat & 0x80u;
            status_deadline += CYCLES_PER_SAMPLE;
        }
    }
    if (status_deadline <= now)
        status_deadline = 0;
    spu_stat = (uint16_t)((spu_stat & 0x40u) | (spu_cnt & 0x3Fu) | requests);
}

/* ---- Init / Shutdown ---- */

void SPU_Init(void)
{
    memset(spu_ram, 0, sizeof spu_ram);
    memset(voices, 0, sizeof voices);
    memset(spu_reg_store, 0, sizeof spu_reg_store);
    main_vol_l = main_vol_r = 0;
    key_on_lo = key_on_hi = 0;
    pending_kon = 0;
    pending_voice_stop = 0;
    endx = 0;
    spu_cnt = spu_stat = 0;
    status_deadline = status_write_until = 0;
    status_write_value = 0;
    transfer_addr = data_fifo = 0;
    transfer_ptr = 0;
    spu_irq_addr = 0;
    spu_irq_enabled = spu_irq_fired = 0;

    const int was_open = spu_output_ready;
    spu_initialized = 1;
    spu_samples_generated = 0;
    spu_sample_cycle = 0;

#ifdef PLATFORM_PS2
    spu_hw_active = 0;
    memset(ram_dirty_pages, 0, sizeof ram_dirty_pages);
    ram_dirty_any = 0;
    memset(v_dirty, 0, sizeof v_dirty);
    g_dirty = 0;
    delta_kon = delta_koff = 0;
    hw_pmon_mask = hw_non_mask = hw_eon_mask = 0;
    hw_evoll = hw_evolr = hw_reverb_mbase = 0;
    hw_reverb_cfg_dirty = 0;
    frame_has_cd_audio = 0;
#endif

    if (!psx_config.audio_enabled) {
        spu_output_ready = 0;
        return;
    }

    if (was_open) {
        spu_output_ready = 1;
#ifdef PLATFORM_PS2
        spu_hw_active = 1;
        g_dirty = SPU2_G_MVOL | SPU2_G_PMON | SPU2_G_NON | SPU2_G_REVERB;
        hw_reverb_cfg_dirty = 1;
        delta_koff = 0x00FFFFFFu;
        ps2_pcm_volume(SPU_MAX_VOLUME);
#endif
        return;
    }

    int audio_ret = Audio_Backend_Init();
    if (audio_ret < 0) {
        printf("[SPU] Audio_Backend_Init failed: %d\n", audio_ret);
        return;
    }

    int ret = Audio_Backend_Configure(SPU_SAMPLE_RATE, 16, 2, SPU_MAX_VOLUME);
    if (ret != 0) {
        printf("[SPU] Audio_Backend_Configure failed: %d\n", ret);
        Audio_Backend_Shutdown();
        return;
    }

    spu_output_ready = 1;
#ifdef PLATFORM_PS2
    spu_hw_active = 1;
    g_dirty = SPU2_G_MVOL | SPU2_G_PMON | SPU2_G_NON;
    delta_koff = 0x00FFFFFFu;
    printf("[SPU] Initialized: SPU2 Core 0 HW voices + Core 1 CD/XA (%d Hz)\n", SPU_SAMPLE_RATE);
#else
    printf("[SPU] Initialized: %d Hz, 16-bit, stereo\n", SPU_SAMPLE_RATE);
#endif
}

int SPU_IsInitialized(void)
{
    return spu_initialized;
}

void SPU_Shutdown(void)
{
    if (spu_output_ready)
        Audio_Backend_Shutdown();
    spu_output_ready = 0;
    spu_initialized = 0;
#ifdef PLATFORM_PS2
    spu_hw_active = 0;
#endif
}

void SPU_SetHostMute(int muted)
{
#ifdef PLATFORM_PS2
    if (!spu_hw_active)
        return;
    struct spu2_core0_delta d;
    memset(&d, 0, sizeof d);
    d.global_mask = SPU2_G_MVOL;
    if (muted) {
        d.mvoll = 0;
        d.mvolr = 0;
        ps2_pcm_spu_sync(&d);
        ps2_pcm_volume(0);
    } else {
        uint16_t on = ((spu_cnt & 0xC000u) == 0xC000u) ? 1u : 0u;
        d.mvoll = on ? (uint16_t)(spu_reg_store[0xC0] & 0x7FFFu) : 0u;
        d.mvolr = on ? (uint16_t)(spu_reg_store[0xC1] & 0x7FFFu) : 0u;
        ps2_pcm_volume(SPU_MAX_VOLUME);
        ps2_pcm_spu_sync(&d);
        g_dirty |= SPU2_G_MVOL;
    }
#else
    (void)muted;
#endif
}

/* ---- Register I/O ---- */

void SPU_WriteReg(uint32_t offset, uint16_t value)
{
    if (offset < 0xC0u) {
        unsigned voice = offset >> 3;
        unsigned reg   = offset & 7u;
        if (voice < SPU_NUM_VOICES) {
            spu_voice_t *v = &voices[voice];
#ifdef PLATFORM_PS2
            /* Volume writes don't affect guest-visible ENVX/ENDX/IRQ9 in HW mode. */
            if ((!spu_hw_active || reg >= 2u) &&
                (v->active || (pending_kon & (1u << voice))))
                SPU_CatchUp();
#else
            if (v->active || (pending_kon & (1u << voice)))
                SPU_CatchUp();
#endif
            switch (reg) {
            case 0:
                v->vol_l = (int16_t)value;
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_VOLL;
#endif
                break;
            case 1:
                v->vol_r = (int16_t)value;
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_VOLR;
#endif
                break;
            case 2:
                v->pitch = value;
                {
                    uint32_t vp = value < 0x3FFFu ? value : 0x3FFFu;
                    v->pitch_block_samples = vp ? (((28u << 12) + vp - 1u) / vp) : 0u;
                }
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_PITCH;
#endif
                break;
            case 3:
                v->start_addr = value;
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_SSA;
#endif
                break;
            case 4:
                v->adsr_lo = value;
                if (v->active)
                    adsr_reload_params(v);
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_ADSR;
#endif
                break;
            case 5:
                v->adsr_hi = value;
                if (v->active)
                    adsr_reload_params(v);
#ifdef PLATFORM_PS2
                if (spu_hw_active) v_dirty[voice] |= SPU2_V_ADSR;
#endif
                break;
            case 6:
                v->adsr_level = value;
                break;
            case 7:
                v->repeat_addr = value;
                v->ignore_loop = 1;
#ifdef PLATFORM_PS2
                if (spu_hw_active) {
                    if (delta_kon & (1u << voice)) {
                        v_dirty[voice] = (uint8_t)((v_dirty[voice] & ~SPU2_V_LSAX_PRE) |
                                                   SPU2_V_LSAX_POST);
                    } else {
                        v_dirty[voice] |= SPU2_V_LSAX_PRE;
                    }
                }
#endif
                break;
            }
        }
        return;
    }

    switch (offset) {
    case 0xC0:
        main_vol_l = (int16_t)value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) g_dirty |= SPU2_G_MVOL;
#endif
        break;
    case 0xC1:
        main_vol_r = (int16_t)value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) g_dirty |= SPU2_G_MVOL;
#endif
        break;
    case 0xC2:
        spu_reg_store[0xC2] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            hw_evoll = value;
            g_dirty |= SPU2_G_EVOL;
        }
#endif
        break;
    case 0xC3:
        spu_reg_store[0xC3] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            hw_evolr = value;
            g_dirty |= SPU2_G_EVOL;
        }
#endif
        break;

    case 0xC4:
        key_on_lo = value;
        if (value && (spu_cnt & 0x8000u)) {
            SPU_CatchUp();
            pending_kon |= (uint32_t)value & 0xFFFFu;
        }
        break;
    case 0xC5:
        key_on_hi = value;
        if (value && (spu_cnt & 0x8000u)) {
            SPU_CatchUp();
            pending_kon |= ((uint32_t)value & 0xFFu) << 16;
        }
        break;

    case 0xC6:
    case 0xC7:
        if (value) {
            SPU_CatchUp();
            uint32_t voices_off = (offset == 0xC6u) ? value : (((uint32_t)value & 0xFFu) << 16);
            process_key_off(voices_off & ~pending_kon);
        }
        break;

    case 0xC8:
    case 0xC9:
        spu_reg_store[offset] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            hw_pmon_mask = ((uint32_t)spu_reg_store[0xC8] |
                            ((uint32_t)(spu_reg_store[0xC9] & 0xFFu) << 16)) & 0x00FFFFFEu;
            g_dirty |= SPU2_G_PMON;
        }
#endif
        break;

    case 0xCA:
    case 0xCB:
        spu_reg_store[offset] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            hw_non_mask = (uint32_t)spu_reg_store[0xCA] |
                          ((uint32_t)(spu_reg_store[0xCB] & 0xFFu) << 16);
            g_dirty |= SPU2_G_NON;
        }
#endif
        break;

    case 0xCC:
    case 0xCD:
        spu_reg_store[offset] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            hw_eon_mask = (uint32_t)spu_reg_store[0xCC] |
                          ((uint32_t)(spu_reg_store[0xCD] & 0xFFu) << 16);
            g_dirty |= SPU2_G_EON;
        }
#endif
        break;

    case 0xD1:
        spu_reg_store[0xD1] = value;
#ifdef PLATFORM_PS2
        if (spu_hw_active && value != hw_reverb_mbase) {
            hw_reverb_mbase = value;
            hw_reverb_cfg_dirty = 1;
        }
#endif
        break;

    case 0xCE:
    case 0xCF:
        SPU_CatchUp();
        endx = 0;
        break;

    case 0xD2:
        SPU_CatchUp();
        spu_reg_store[0xD2] = value;
        spu_irq_addr = (uint32_t)value << 3;
        break;

    case 0xD3:
        transfer_addr = value;
        transfer_ptr = (uint32_t)value << 3;
        break;

    case 0xD4:
        data_fifo = value;
        spu_ram[transfer_ptr]     = (uint8_t)value;
        spu_ram[transfer_ptr + 1] = (uint8_t)(value >> 8);
#ifdef PLATFORM_PS2
        mark_ram_dirty(transfer_ptr, 2u);
#endif
        advance_sound_transfer(2u, 1);
        break;

    case 0xD5: {
        SPU_CatchUp();
        uint16_t prev_cnt = spu_cnt;
        if ((value ^ prev_cnt) & 0x3Fu) {
            uint64_t now = guest_current_cycle();
            update_transfer_status(now);
            status_deadline = next_sound_tick(now);
        }
        if ((prev_cnt & 0x8000u) && !(value & 0x8000u)) {
            pending_kon = 0;
            pending_voice_stop = 1;
#ifdef PLATFORM_PS2
            if (spu_hw_active) {
                delta_kon = 0;
                delta_koff = 0x00FFFFFFu;
                g_dirty |= SPU2_G_MVOL;
            }
#endif
        }
        spu_cnt = value;
        spu_irq_enabled = (value >> 6) & 1;
        if (!spu_irq_enabled) {
            spu_stat &= ~0x0040u;
            spu_irq_fired = 0;
        }
#ifdef PLATFORM_PS2
        if (spu_hw_active) {
            if ((prev_cnt ^ value) & 0xC000u)
                g_dirty |= SPU2_G_MVOL;
            if ((prev_cnt ^ value) & 0x3F00u)
                g_dirty |= SPU2_G_NOISE;
            if ((prev_cnt ^ value) & 0x8080u)
                g_dirty |= SPU2_G_REVERB;
        }
#endif
        break;
    }

    case 0xD7:
        status_write_until = next_sound_tick(guest_current_cycle());
        status_write_value = value;
        break;

    case 0xD8:
    case 0xD9:
        if (spu_output_ready)
            SPU_CatchUp();
        spu_reg_store[offset] = value;
        break;

    default:
        if (offset < 256u) {
            spu_reg_store[offset] = value;
#ifdef PLATFORM_PS2
            if (spu_hw_active && offset >= 0xE0u)
                hw_reverb_cfg_dirty = 1;
#endif
        }
        break;
    }
}

uint16_t SPU_ReadReg(uint32_t offset)
{
    if (offset < 0xC0u) {
        unsigned voice = offset >> 3;
        unsigned reg   = offset & 7u;
        if (voice < SPU_NUM_VOICES) {
            spu_voice_t *v = &voices[voice];
            switch (reg) {
            case 0: return (uint16_t)v->vol_l;
            case 1: return (uint16_t)v->vol_r;
            case 2: return v->pitch;
            case 3: return v->start_addr;
            case 4: return v->adsr_lo;
            case 5: return v->adsr_hi;
            case 6:
                SPU_CatchUp();
                return v->adsr_level;
            case 7:
                SPU_CatchUp();
                return v->repeat_addr;
            }
        }
        return 0;
    }

    switch (offset) {
    case 0xC0: return (uint16_t)main_vol_l;
    case 0xC1: return (uint16_t)main_vol_r;
    case 0xC4: return key_on_lo;
    case 0xC5: return key_on_hi;
    case 0xCE:
        SPU_CatchUp();
        return (uint16_t)(endx & 0xFFFFu);
    case 0xCF:
        SPU_CatchUp();
        return (uint16_t)((endx >> 16) & 0xFFFFu);
    case 0xD3: return transfer_addr;
    case 0xD4: return data_fifo;
    case 0xD5: return spu_cnt;
    case 0xD7:
        SPU_CatchUp();
        if (status_deadline || status_write_until) {
            uint64_t now = guest_current_cycle();
            update_transfer_status(now);
            if (now < status_write_until)
                return status_write_value;
            status_write_until = 0;
        }
        return spu_stat;
    default:
        return (offset < 256u) ? spu_reg_store[offset] : 0;
    }
}

/* ---- DMA Channel 4: PSX Main RAM <-> SPU RAM ---- */

void SPU_DMA4(uint32_t madr, uint32_t bcr, uint32_t chcr)
{
    SPU_CatchUp();

    uint32_t block_size  = bcr & 0xFFFFu;
    uint32_t block_count = (bcr >> 16) & 0xFFFFu;
    if (!block_count) block_count = 1;
    if (!block_size)  block_size = 1;

    uint64_t remaining = (uint64_t)block_size * block_count * sizeof(uint32_t);
    uint32_t ram_addr  = madr & (PSX_RAM_SIZE - 4u);
    const int to_spu   = (chcr & 1u) != 0;

    while (remaining) {
        uint32_t bytes = PSX_RAM_SIZE - ram_addr;
        if (bytes > SPU_RAM_SIZE - transfer_ptr)
            bytes = SPU_RAM_SIZE - transfer_ptr;
        if (bytes > remaining)
            bytes = (uint32_t)remaining;
        if (to_spu) {
            memcpy(spu_ram + transfer_ptr, psx_ram + ram_addr, bytes);
#ifdef PLATFORM_PS2
            mark_ram_dirty(transfer_ptr, bytes);
#endif
        } else {
            memcpy(psx_ram + ram_addr, spu_ram + transfer_ptr, bytes);
            jit_invalidate_ram_range(ram_addr, bytes);
        }
        advance_sound_transfer(bytes, !to_spu);
        ram_addr = (ram_addr + bytes) & (PSX_RAM_SIZE - 1u);
        remaining -= bytes;
    }
}

/* ---- Sample Generation & Flushing ---- */

void SPU_GenerateChunk(int num_samples)
{
    if (!spu_initialized || num_samples <= 0)
        return;

    int offset = spu_samples_generated;
    if (offset + num_samples > SAMPLES_PER_FRAME)
        num_samples = SAMPLES_PER_FRAME - offset;
    if (num_samples <= 0)
        return;

    enum cost previous = profile_switch(COST_SPU);

    if (spu_output_ready) {
        memset(&mix_buf_l[offset], 0, (size_t)num_samples * sizeof(int32_t));
        memset(&mix_buf_r[offset], 0, (size_t)num_samples * sizeof(int32_t));
        int cd_left  = (spu_cnt & 1u) ? (int16_t)spu_reg_store[0xD8] : 0;
        int cd_right = (spu_cnt & 1u) ? (int16_t)spu_reg_store[0xD9] : 0;
#ifdef PLATFORM_PS2
        unsigned before_cd = xa_frames_mixed + cdda_frames_mixed;
        CDROM_MixXA(mix_buf_l + offset, mix_buf_r + offset, (unsigned)num_samples,
                    cd_left, cd_right);
        if ((cd_left || cd_right) && (xa_frames_mixed + cdda_frames_mixed != before_cd))
            frame_has_cd_audio = 1;
#else
        CDROM_MixXA(mix_buf_l + offset, mix_buf_r + offset, (unsigned)num_samples,
                    cd_left, cd_right);
#endif
    }

#ifdef PLATFORM_PS2
    for (unsigned i = 0; i < SPU_NUM_VOICES; ++i) {
        if (voices[i].active)
            advance_voice_hw_only(&voices[i], i, num_samples);
    }
#else
    for (unsigned i = 0; i < SPU_NUM_VOICES; ++i) {
        spu_voice_t *v = &voices[i];
        if (!v->active)
            continue;

        const int32_t v_vol_l = get_effective_volume(v->vol_l);
        const int32_t v_vol_r = get_effective_volume(v->vol_r);
        const uint32_t v_pitch = v->pitch < 0x3FFFu ? v->pitch : 0x3FFFu;
        const int mix_voice = spu_output_ready && (spu_cnt & 0x4000u) && (v_vol_l || v_vol_r);

        int32_t last_adsr_vol = v->adsr_vol;
        int32_t comb_vol_l = (v_vol_l * last_adsr_vol) >> 15;
        int32_t comb_vol_r = (v_vol_r * last_adsr_vol) >> 15;

        int s = 0;
        while (s < num_samples && v->active) {
            if (!v->block_decoded) {
                check_voice_irq9(v->current_addr);
                decode_adpcm_block(v, v->current_addr);
                if (!v->active)
                    break;
            }

            int32_t adsr_inc = v->adsr_ci;
            int shift = v->adsr_batch_shift;
            if (v->adsr_exp & v->adsr_inc & (v->adsr_vol > 0x6000)) {
                adsr_inc >>= 2;
                shift = shift > 2 ? shift - 2 : 0;
            }
            const int steady = (v->adsr_phase == ADSR_SUSTAIN) &&
                               ((v->adsr_inc && v->adsr_vol == 0x7FFF) ||
                                (!v->adsr_inc && v->adsr_vol == 0));

            int batch = num_samples - s;
            if (!steady && adsr_inc > 0) {
                int32_t rem = 0x7FFF - v->adsr_counter;
                int adsr_avail = (rem >= 0) ? (rem >> shift) : 0;
                if (adsr_avail < batch)
                    batch = adsr_avail;
            }
            if (v_pitch > 0) {
                uint32_t pos_rem = (28u << 12) - v->sample_pos;
                int block_avail = (int)((pos_rem + v_pitch - 1u) / v_pitch);
                if (block_avail < batch)
                    batch = block_avail;
            }

            if (mix_voice && batch > 0) {
                const int16_t *dec = v->decoded;
                uint32_t spos = v->sample_pos;
                int32_t *ml = &mix_buf_l[offset + s];
                int32_t *mr = &mix_buf_r[offset + s];
                for (int b = 0; b < batch; ++b) {
                    int32_t pcm = dec[spos >> 12];
                    spos += v_pitch;
                    ml[b] += (pcm * comb_vol_l) >> 15;
                    mr[b] += (pcm * comb_vol_r) >> 15;
                }
                v->sample_pos = spos;
            } else {
                v->sample_pos += v_pitch * (uint32_t)batch;
            }
            s += batch;
            v->adsr_counter += adsr_inc * batch;
            if (steady)
                v->adsr_counter &= 0x7FFF;

            if ((v->sample_pos >> 12) >= 28u)
                advance_voice_block(v, i);
            if (s >= num_samples || !v->active)
                break;

            if (!v->block_decoded) {
                check_voice_irq9(v->current_addr);
                decode_adpcm_block(v, v->current_addr);
                if (!v->active)
                    break;
            }

            adsr_tick(v);
            if (v->adsr_phase == ADSR_OFF) {
                v->active = 0;
                break;
            }
            if (v->adsr_vol != last_adsr_vol) {
                last_adsr_vol = v->adsr_vol;
                comb_vol_l = (v_vol_l * last_adsr_vol) >> 15;
                comb_vol_r = (v_vol_r * last_adsr_vol) >> 15;
            }
            if (mix_voice) {
                int32_t pcm = v->decoded[v->sample_pos >> 12];
                mix_buf_l[offset + s] += (pcm * comb_vol_l) >> 15;
                mix_buf_r[offset + s] += (pcm * comb_vol_r) >> 15;
            }
            v->sample_pos += v_pitch;
            ++s;
            if ((v->sample_pos >> 12) >= 28u)
                advance_voice_block(v, i);
        }
    }
#endif

    spu_samples_generated += num_samples;
    profile_switch(previous);
}

void SPU_FlushAudio(void)
{
    if (!spu_initialized)
        return;

    int total = spu_samples_generated;
    if (total <= 0 || !spu_output_ready) {
        spu_samples_generated = 0;
        return;
    }

#ifdef PLATFORM_PS2
    if (spu_hw_active) {
        spu_hw_flush_ram();
        struct spu2_core0_delta delta;
        build_core0_delta(&delta);
        int silent = !frame_has_cd_audio;
        if (!silent) {
            int32_t eff_vol_l = get_effective_volume(main_vol_l);
            int32_t eff_vol_r = get_effective_volume(main_vol_r);
            enum cost prev = profile_switch(COST_SPU);
            mix_and_clamp(mix_buf_l, mix_buf_r, mix_buffer, total, eff_vol_l, eff_vol_r);
            profile_switch(prev);
        }
        Audio_Backend_PlayFrame(&delta, silent ? NULL : mix_buffer, (unsigned)total, silent);
        frame_has_cd_audio = 0;
        spu_samples_generated = 0;
        return;
    }
#endif

    int32_t eff_vol_l = get_effective_volume(main_vol_l);
    int32_t eff_vol_r = get_effective_volume(main_vol_r);
    enum cost prev = profile_switch(COST_SPU);
    mix_and_clamp(mix_buf_l, mix_buf_r, mix_buffer, total, eff_vol_l, eff_vol_r);
    profile_switch(prev);

    Audio_Backend_Play(mix_buffer, total * 2 * (int)sizeof(int16_t));
    spu_samples_generated = 0;
}

void SPU_CatchUpTo(uint64_t target_cycle)
{
    if (!spu_initialized || target_cycle <= spu_sample_cycle)
        return;

    uint64_t pending = (target_cycle - spu_sample_cycle) / CYCLES_PER_SAMPLE;
    while (pending) {
        int room = SAMPLES_PER_FRAME - spu_samples_generated;
        int samples = (pending < (uint64_t)room) ? (int)pending : room;
        apply_voice_control();
        SPU_GenerateChunk(samples);
        spu_sample_cycle += (uint64_t)samples * CYCLES_PER_SAMPLE;
        pending -= (uint64_t)samples;
        if (spu_samples_generated == SAMPLES_PER_FRAME)
            SPU_FlushAudio();
    }
}

void SPU_CatchUp(void)
{
    uint64_t now = guest_current_cycle();
    /* Do not consume CD-XA/CD-DA samples past an overdue sector arrival
     * that is waiting for block exit to be dispatched by the scheduler. */
    if (sched_active[SCHED_EVENT_CDROM] && sched_deadline[SCHED_EVENT_CDROM] < now)
        now = sched_deadline[SCHED_EVENT_CDROM];
    SPU_CatchUpTo(now);
}

void SPU_GenerateSamples(void)
{
    SPU_CatchUp();
}
