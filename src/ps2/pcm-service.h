#ifndef EMOTIONPSX_PCM_SERVICE_H
#define EMOTIONPSX_PCM_SERVICE_H

#include <stdint.h>

enum {
    PCM_RPC_ID         = 0x4550434d,
    PCM_MAX_FRAMES     = 2048,
    PCM_SPU_RAM_BASE   = 0x080000u, /* 512 KiB aligned, clear of SPU2 Core 0/1 AutoDMA */
    PCM_SPU_RAM_SIZE   = 0x080000u, /* 512 KiB PS1 SPU RAM */
    PCM_SPU_RAM_CHUNK  = 16384u,    /* 16 KiB max per DMA0 upload RPC */
    PCM_SPU_NUM_VOICES = 24,
};

enum pcm_command {
    PCM_OPEN = 1,
    PCM_SUBMIT,
    PCM_STATUS,
    PCM_CLOSE,
    PCM_VOLUME,
    PCM_SPU_RAM,
    PCM_SPU_SYNC,
    PCM_SUBMIT_FRAME,
    PCM_SPU_REVERB,
};

/* Per-voice Core 0 dirty mask */
enum {
    SPU2_V_VOLL      = 1u << 0,
    SPU2_V_VOLR      = 1u << 1,
    SPU2_V_PITCH     = 1u << 2,
    SPU2_V_ADSR      = 1u << 3,
    SPU2_V_SSA       = 1u << 4,
    SPU2_V_LSAX_PRE  = 1u << 5,
    SPU2_V_LSAX_POST = 1u << 6,
};

/* Global Core 0 dirty mask */
enum {
    SPU2_G_MVOL   = 1u << 0,
    SPU2_G_PMON   = 1u << 1,
    SPU2_G_NON    = 1u << 2,
    SPU2_G_NOISE  = 1u << 3,
    SPU2_G_EON    = 1u << 4,
    SPU2_G_EVOL   = 1u << 5,
    SPU2_G_REVERB = 1u << 6,
};

struct spu2_voice_delta {
    uint8_t  voice;   /* 0..23 */
    uint8_t  mask;    /* SPU2_V_* */
    uint16_t voll;
    uint16_t volr;
    uint16_t pitch;   /* 48 kHz Core 0 pitch (PS1 pitch * 147 / 160) */
    uint16_t adsr1;
    uint16_t adsr2;
    uint32_t ssa;     /* SPU2 byte address */
    uint32_t lsax;    /* SPU2 byte address */
};

struct spu2_core0_delta {
    uint32_t global_mask;
    uint32_t koff_mask;
    uint32_t kon_mask;
    uint32_t pmon_mask;
    uint32_t non_mask;
    uint32_t eon_mask;
    uint16_t mvoll;
    uint16_t mvolr;
    uint16_t evoll;
    uint16_t evolr;
    uint8_t  voice_count;
    uint8_t  noise_clk;
    uint8_t  reverb_on;
    uint8_t  pad;
    struct spu2_voice_delta voices[PCM_SPU_NUM_VOICES];
};

/* Rare RPC: PS1 reverb work-area base (mBASE) + 32 PS1 reverb registers (1F801DC0..1DFF). */
struct spu2_reverb_config {
    uint16_t mbase;
    uint16_t reverb_on;
    uint16_t regs[32];
};

/* 16-byte header keeps payload data 16-byte aligned for SPU2 DMA0. */
struct spu2_ram_header {
    uint32_t offset;
    uint32_t size;
    uint32_t pad0;
    uint32_t pad1;
};

/* Combined per-frame packet: header + voice_count voice deltas + optional PCM samples. */
struct pcm_frame_header {
    uint16_t pcm_frames;
    uint16_t pcm_silent;
    uint32_t global_mask;
    uint32_t koff_mask;
    uint32_t kon_mask;
    uint32_t pmon_mask;
    uint32_t non_mask;
    uint32_t eon_mask;
    uint16_t mvoll;
    uint16_t mvolr;
    uint16_t evoll;
    uint16_t evolr;
    uint8_t  voice_count;
    uint8_t  noise_clk;
    uint8_t  reverb_on;
    uint8_t  pad;
};

struct pcm_reply {
    int32_t result;
    uint32_t output_blocks, underrun_blocks, queued_frames;
};

#endif
