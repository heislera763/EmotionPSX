#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "audio_backend.h"
#include "cd-xa.h"
#include "config.h"
#include "spu.h"
#include "emotion.h"

PSXConfig psx_config;
R3000CPU cpu;
volatile int psx_block_exception;
static uint8_t test_ram[PSX_RAM_SIZE];
uint8_t *psx_ram = test_ram;
static unsigned dma_invalidations, invalidate_start, invalidate_left;

void jit_invalidate_ram_range(unsigned start, unsigned bytes)
{
    assert(start == invalidate_start && bytes > 0 && bytes <= invalidate_left);
    assert(bytes <= PSX_RAM_SIZE - start);
    invalidate_start = (start + bytes) & (PSX_RAM_SIZE - 1);
    invalidate_left -= bytes;
    ++dma_invalidations;
}
static unsigned interrupts;
static unsigned pcm_blocks;
static int test_mix, capture_control;
static int16_t control_pcm[735][2];
static int32_t input_left, input_right;
static int16_t output_left, output_right;

int Audio_Backend_Init(void) { assert(psx_config.audio_enabled); return 0; }
int Audio_Backend_Configure(int hz, int bits, int channels, int volume)
{
    assert(hz == 44100 && bits == 16 && channels == 2 && volume == 100);
    return 0;
}
void Audio_Backend_Play(const int16_t *buffer, int bytes)
{
    assert(bytes == 735 * 2 * sizeof(int16_t));
    if (capture_control) memcpy(control_pcm, buffer, sizeof control_pcm);
    else if (test_mix) {
        for (unsigned i = 0; i < bytes / (2 * sizeof(int16_t)); ++i) {
            assert(buffer[i * 2] == output_left);
            assert(buffer[i * 2 + 1] == output_right);
        }
    }
    ++pcm_blocks;
}
void Audio_Backend_Shutdown(void) { assert(psx_config.audio_enabled); }
void CDROM_MixXA(int32_t *left, int32_t *right, unsigned frames, int left_gain, int right_gain)
{
    assert(frames > 0);
    if (!test_mix) {
        assert(left_gain == 0 && right_gain == 0);
        return;
    }
    assert(left_gain == 0x4000 && right_gain == 0x4000);
    for (unsigned i = 0; i < frames; ++i) {
        left[i] += input_left;
        right[i] += input_right;
    }
}
void SignalInterrupt(uint32_t irq)
{
    assert(irq == 9);
    ++interrupts;
}

static void check_voice_pitch(uint16_t pitch, unsigned block_ticks)
{
    Sched_Init();
    SPU_Init();
    interrupts = 0;
    SPU_WriteReg(2, pitch);
    assert(SPU_ReadReg(2) == pitch);
    SPU_WriteReg(3, 0x0200);
    SPU_WriteReg(0xd2, 0x0202);
    SPU_WriteReg(0xd5, 0x8040);
    SPU_WriteReg(0xc4, 1);

    global_cycles = block_ticks * 768;
    assert(!(SPU_ReadReg(0xd7) & 0x0040));
    global_cycles += 768;
    assert(SPU_ReadReg(0xd7) & 0x0040);
    assert(interrupts == 1);
    SPU_Shutdown();
}

/* A game can poll only LSAX while the voice reaches a loop-start header. */
static void check_repeat_address_poll(void)
{
    Sched_Init();
    SPU_Init();
    SPU_WriteReg(0xd3, 0x200);
    for (unsigned block = 0; block < 2; ++block) {
        SPU_WriteReg(0xd4, block ? 0x0700 : 0);
        for (unsigned word = 0; word < 7; ++word) SPU_WriteReg(0xd4, 0);
    }
    SPU_WriteReg(3, 0x200);
    SPU_WriteReg(7, 0x240);
    SPU_WriteReg(2, 0x1000);
    SPU_WriteReg(0xd5, 0x8000);
    SPU_WriteReg(0xc4, 1);
    assert(SPU_ReadReg(7) == 0x240);
    global_cycles = 8 * 768;
    assert(SPU_ReadReg(7) == 0x240);
    global_cycles = 32 * 768;
    assert(SPU_ReadReg(7) == 0x202);
    SPU_Shutdown();
}

static void check_decay_to_sustain(uint16_t decay_rate, uint16_t expected)
{
    Sched_Init();
    SPU_Init();
    SPU_WriteReg(4, (decay_rate << 4) | 0xf);
    SPU_WriteReg(5, 0x1fc0); /* Sustain shift 31, step 3 holds the level. */
    SPU_WriteReg(0xd5, 0x8000);
    SPU_WriteReg(0xc4, 1);

    global_cycles = 3 * 768;
    assert(SPU_ReadReg(6) == 0x7fff);
    global_cycles += 768;
    assert(SPU_ReadReg(6) == expected);
    global_cycles += 40000 * 768;
    assert(SPU_ReadReg(6) == expected);
    SPU_Shutdown();
}

static void check_voice_write_time(void)
{
    Sched_Init();
    SPU_Init();
    SPU_WriteReg(0xd5, 0x8000);
    SPU_WriteReg(4, 0x200f);
    SPU_WriteReg(12, 0x200f);
    SPU_WriteReg(0xc4, 3);
    global_cycles = 20 * 768;
    SPU_WriteReg(4, 0x280f);
    assert(SPU_ReadReg(6) == 20 * 0x38 && SPU_ReadReg(14) == 20 * 0x38);
    global_cycles += 2 * 768;
    assert(SPU_ReadReg(6) == 20 * 0x38 + 2 * 0x0e);
    assert(SPU_ReadReg(14) == 22 * 0x38);

    /* Without an intervening read, writes to an active voice also need
     * to commit prior samples before updating the attack rate again. */
    global_cycles += 10 * 768;
    SPU_WriteReg(4, 0x200f);
    assert(SPU_ReadReg(6) == 20 * 0x38 + 12 * 0x0e);
    SPU_Shutdown();
}

static void check_key_precedence(void)
{
    Sched_Init();
    SPU_Init();
    SPU_WriteReg(0xd5, 0x8000);
    for (unsigned bank = 0; bank < 2; ++bank) {
        SPU_WriteReg(0xc4 + bank, 3);
        SPU_WriteReg(0xc6 + bank, 1);
    }
    global_cycles = 768;
    for (unsigned bank = 0; bank < 2; ++bank) {
        unsigned base = bank * 16 * 8;
        assert(SPU_ReadReg(base + 6) == 0x3800);
        assert(SPU_ReadReg(base + 8 + 6) == 0x3800);
        SPU_WriteReg(0xc6 + bank, 1);
    }
    global_cycles += 768;
    for (unsigned bank = 0; bank < 2; ++bank) {
        unsigned base = bank * 16 * 8;
        assert(SPU_ReadReg(base + 6) == 0);
        assert(SPU_ReadReg(base + 8 + 6) == 0x7000);
    }
    SPU_Shutdown();
}

static void check_voice_end(unsigned terminal_flags)
{
    Sched_Init();
    SPU_Init();
    SPU_WriteReg(0xd3, 0x0200);
    for (unsigned block = 0; block < 2; ++block) {
        SPU_WriteReg(0xd4, block == 0 ? 0x0400 : terminal_flags << 8);
        for (unsigned halfword = 0; halfword < 7; ++halfword)
            SPU_WriteReg(0xd4, 0x3333);
    }
    SPU_WriteReg(2, 0x1000);
    SPU_WriteReg(3, 0x0200);
    SPU_WriteReg(4, 0x008f);
    SPU_WriteReg(5, 0x1fc0);
    SPU_WriteReg(0xd5, 0xc000);
    SPU_WriteReg(0xc4, 1);

    global_cycles = 56 * 768;
    assert(SPU_ReadReg(0xce) & 1);
    if (terminal_flags & 2) {
        /* The end flag latches even when the voice loops and stays audible. */
        assert(SPU_ReadReg(6) != 0);
        global_cycles += 56 * 768;
        assert(SPU_ReadReg(6) != 0);
        SPU_Shutdown();
        return;
    }
    assert(SPU_ReadReg(6) == 0);

    SPU_WriteReg(0xc4, 1);
    global_cycles += 55 * 768;
    assert(!(SPU_ReadReg(0xce) & 1));
    assert(SPU_ReadReg(6) != 0);
    global_cycles += 768;
    assert(SPU_ReadReg(0xce) & 1);
    assert(SPU_ReadReg(6) == 0);
    SPU_Shutdown();
}

static void check_transfer_boundaries(void)
{
    /* Begin a DMA two bytes into the last eight bytes of sound RAM. The
     * main-RAM end arrives after eight bytes, at a different split point. */
    enum { bytes = 32, edge = PSX_RAM_SIZE - 8 };
    for (unsigned i = 0; i < bytes; ++i)
        test_ram[(edge + i) & (PSX_RAM_SIZE - 1)] = i + 1;
    SPU_WriteReg(0xd3, 0xffff);
    SPU_WriteReg(0xd4, 0x1234);
    SPU_DMA4(0x200000 + edge, 0x20004, 1);
    SPU_WriteReg(0xd3, 0xffff);
    invalidate_start = 100;
    invalidate_left = bytes + 4;
    SPU_DMA4(100, 0x10009, 0);
    assert(!invalidate_left && test_ram[100] == 0x34 && test_ram[101] == 0x12);
    for (unsigned i = 0; i < bytes; ++i) assert(test_ram[102 + i] == i + 1);

    SPU_WriteReg(0xd3, 0x6000);
    SPU_DMA4(100, 0x20004, 1);
    SPU_WriteReg(0xd3, 0x6000);
    invalidate_start = edge;
    invalidate_left = bytes;
    SPU_DMA4(edge, 0x20004, 0);
    assert(!invalidate_left);
    for (unsigned i = 0; i < bytes; ++i)
        assert(test_ram[(edge + i) & (PSX_RAM_SIZE - 1)] == test_ram[100 + i]);

    /* A read ending at IRQA and a manual write that advances to it both
     * latch IRQ9. Clearing enable acknowledges the sticky status bit. */
    SPU_WriteReg(0xd2, 0x6200);
    SPU_WriteReg(0xd3, 0x61ff);
    SPU_WriteReg(0xd5, 0x8050);
    for (unsigned i = 0; i < 4; ++i) {
        SPU_WriteReg(0xd4, 0xa000 + i);
        assert(!!(SPU_ReadReg(0xd7) & 0x40) == (i == 3));
    }
    assert(SPU_ReadReg(0xd4) == 0xa003 && SPU_ReadReg(0xd3) == 0x61ff);
    SPU_WriteReg(0xd5, 0x8000);
    SPU_WriteReg(0xd3, 0x61f8);
    SPU_WriteReg(0xd5, 0x8070);
    invalidate_start = 256;
    invalidate_left = 64;
    SPU_DMA4(256, 0x10010, 0);
    assert(!invalidate_left && (SPU_ReadReg(0xd7) & 0x40));
    SPU_WriteReg(0xd5, 0x8000);
    assert(!(SPU_ReadReg(0xd7) & 0x40));

    /* A transfer starting at IRQA still touches it, even if its final
     * cursor is past it. An adjacent eight-byte unit is distinct. */
    SPU_WriteReg(0xd2, 0x6201);
    SPU_WriteReg(0xd3, 0x6200);
    SPU_WriteReg(0xd5, 0x8070);
    invalidate_start = 256;
    invalidate_left = 4;
    SPU_DMA4(256, 0x10001, 0);
    assert(!(SPU_ReadReg(0xd7) & 0x40));
    SPU_WriteReg(0xd3, 0x6201);
    invalidate_start = 256;
    invalidate_left = 4;
    SPU_DMA4(256, 0x10001, 0);
    assert(!invalidate_left && (SPU_ReadReg(0xd7) & 0x40));
}

static void check_transfer_status(void)
{
    Sched_Init();
    SPU_Init();
    global_cycles = 600;
    SPU_WriteReg(0xd5, 0x8020);
    assert(SPU_ReadReg(0xd5) == 0x8020 && SPU_ReadReg(0xd7) == 0);
    /* Inside a chain, 700 discarded clocks are absent from guest time. */
    cpu.initial_cycles_left = 2000;
    cpu.cycles_left_correction = 700;
    cpu.cycles_left = 1133;
    psx_block_exception = 1;
    assert(SPU_ReadReg(0xd7) == 0);
    partial_block_cycles = 1;
    assert(SPU_ReadReg(0xd7) == 0x2a0);
    SPU_WriteReg(0xd5, 0x8030);
    psx_block_exception = 0;
    global_cycles = 1535;
    assert(SPU_ReadReg(0xd7) == 0x2a0);
    global_cycles++;
    assert(SPU_ReadReg(0xd7) == 0xb0);
    global_cycles += 768;
    assert(SPU_ReadReg(0xd7) == 0x1b0);
    SPU_WriteReg(0xd7, 0xffff);
    assert(SPU_ReadReg(0xd7) == 0xffff);
    SPU_WriteReg(0xd5, 0x8010);
    SPU_WriteReg(0xd5, 0x8000);
    global_cycles += 768;
    assert(SPU_ReadReg(0xd7) == 0);
    SPU_WriteReg(0xd5, 0x803f);
    global_cycles += 3 * 768;
    assert(SPU_ReadReg(0xd7) == 0x1bf);
    partial_block_cycles = 0;
    SPU_Shutdown();
}

static void check_voice_output_control(void)
{
    Sched_Init();
    SPU_Init();
    test_mix = capture_control = 1;
    SPU_WriteReg(0xd8, 0x4000);
    SPU_WriteReg(0xd9, 0x4000);
    input_left = 1024;
    input_right = 2048;
    SPU_WriteReg(0xc0, 0x2000);
    SPU_WriteReg(0xc1, 0x2000);
    SPU_WriteReg(0xd3, 0x4000);
    SPU_WriteReg(0xd4, 0x0702);
    for (unsigned i = 0; i < 7; ++i) SPU_WriteReg(0xd4, 0x4444);
    SPU_WriteReg(0, 0x3000);
    SPU_WriteReg(2, 0x1000);
    SPU_WriteReg(3, 0x4000);
    SPU_WriteReg(4, 0x000f);
    SPU_WriteReg(5, 0x1fc0);
    SPU_WriteReg(0xd5, 0xc001);
    SPU_WriteReg(0xc4, 1);
    global_cycles = 735 * 768;
    SPU_CatchUp();
    int tone = control_pcm[734][0];
    assert(tone > 512 && SPU_ReadReg(6));

    /* Change mute twice within the same PCM submission. CD stays audible
     * on both channels. The voice has a fixed left gain and no right gain. */
    global_cycles += 200 * 768;
    SPU_WriteReg(0xd5, 0x8001);
    global_cycles += 300 * 768;
    assert(SPU_ReadReg(6));
    SPU_WriteReg(0xd5, 0xc001);
    global_cycles += 235 * 768;
    SPU_CatchUp();
    for (unsigned i = 0; i < 735; ++i) {
        assert(control_pcm[i][0] == (i >= 200 && i < 500 ? 512 : tone));
        assert(control_pcm[i][1] == 1024);
    }
    SPU_WriteReg(0xd5, 0x4001);
    SPU_WriteReg(0xc4, 1);
    global_cycles += 735 * 768;
    SPU_CatchUp();
    assert(!SPU_ReadReg(6) && SPU_ReadReg(0xc4) == 1);
    SPU_WriteReg(0xd5, 0xc001);
    global_cycles += 735 * 768;
    SPU_CatchUp();
    assert(!SPU_ReadReg(6));
    for (unsigned i = 0; i < 735; ++i)
        assert(control_pcm[i][0] == 512 && control_pcm[i][1] == 1024);
    SPU_Shutdown();
    capture_control = test_mix = 0;
}

int main(void)
{
    check_transfer_status();
    check_repeat_address_poll();
    check_key_precedence();
    check_voice_write_time();
    Sched_Init();
    SPU_Init();
    test_ram[0] = 0x5a;
    SPU_WriteReg(0xd3, 0x100);
    SPU_DMA4(0, 0x10001, 1);
    assert(dma_invalidations == 0);
    SPU_WriteReg(0xd3, 0x100);
    invalidate_start = 8;
    invalidate_left = 4;
    SPU_DMA4(8, 0x10001, 0);
    assert(test_ram[8] == 0x5a && dma_invalidations == 1);
    SPU_WriteReg(2, 0x1000);   // Voice 0 at one ADPCM sample per SPU tick.
    SPU_WriteReg(3, 0x0200);
    SPU_WriteReg(0xd2, 0x0202); // The next 16-byte block in sound RAM.
    SPU_WriteReg(0xd5, 0x8040);
    SPU_WriteReg(0xc4, 1);

    global_cycles = 9 * 768 + 100;
    SPU_GenerateSamples(); // Flush mid-block without generating ahead.
    assert(interrupts == 0);
    /* An active chain has run 767 cycles and lost 1024 cycles of budget
     * to a deadline adjustment. The next MMIO access crosses a sample. */
    global_cycles = 28 * 768;
    cpu.initial_cycles_left = 4096;
    cpu.cycles_left_correction = 1024;
    cpu.cycles_left = 4096 - 1024 - 767;
    psx_block_exception = 1;
    SPU_CatchUp();
    assert(interrupts == 0);
    partial_block_cycles = 1;
    assert(SPU_ReadReg(0xd7) & 0x0040);
    assert(interrupts == 1);
    SPU_CatchUp();
    assert(interrupts == 1);
    psx_block_exception = 0;
    partial_block_cycles = 0;
    global_cycles = 29 * 768;
    SPU_WriteReg(0xd5, 0x8000);
    assert(!(SPU_ReadReg(0xd7) & 0x0040));
    SPU_Shutdown();
    puts("Muted SPU voice advanced and raised IRQ9 on the next ADPCM block.");

    Sched_Init();
    SPU_Init();
    check_transfer_boundaries();
    SPU_Shutdown();
    puts("Sound transfers wrap independently in both RAMs and IRQ9 sees the final read cursor.");

    check_voice_pitch(0x1000, 28);
    check_voice_pitch(0x3fff, 8);
    check_voice_pitch(0x4000, 8);
    check_voice_pitch(0x4001, 8);
    check_voice_pitch(0xffff, 8);
    puts("SPU playback is capped at pitch 0x3fff with unchanged register readback.");

    check_decay_to_sustain(0, 0x3fff);
    check_decay_to_sustain(8, 0x7fbf);
    puts("SPU sustain preserves the last decay step at a stationary rate.");

    check_voice_end(1);
    check_voice_end(3);
    puts("One-shot SPU voices clear ENVX at the last sample and can be reused.");

    psx_config.audio_enabled = 1;
    Sched_Init();
    SPU_Init();
    assert(SPU_IsInitialized());
    global_cycles = 734 * 768;
    SPU_GenerateSamples();
    assert(pcm_blocks == 0);
    global_cycles += 768;
    SPU_GenerateSamples();
    assert(pcm_blocks == 1);
    global_cycles = 1470 * 768;
    SPU_GenerateSamples();
    assert(pcm_blocks == 2);
    puts("SPU submits full PCM blocks at sample deadlines regardless of VBlank calls.");

    SPU_WriteReg(0xc0, 0x2000); // +0.5 master gain.
    SPU_WriteReg(0xc1, 0x6000); // -0.5 master gain.
    SPU_WriteReg(0xd8, 0x4000);
    SPU_WriteReg(0xd9, 0x4000);
    SPU_WriteReg(0xd5, 0xc001);
    test_mix = 1;
    input_left = 160000;
    input_right = -160000;
    output_left = 16383;
    output_right = 16384;
    global_cycles += 735 * 768;
    SPU_GenerateSamples();
    assert(pcm_blocks == 3);
    input_left = -12000;
    input_right = 12000;
    output_left = output_right = -6000;
    global_cycles += 735 * 768;
    SPU_GenerateSamples();
    assert(pcm_blocks == 4);
    SPU_Shutdown();
    puts("SPU clamps the summed mix before signed master gain.");
    check_voice_output_control();

    /* Half-block IRQ9: IRQA has 8-byte granularity while voice fetches 16-byte
     * ADPCM blocks, so IRQA at +0 or +8 inside the fetched block must fire IRQ9,
     * while +16 (next block) waits until the second block fetch. */
    for (unsigned half = 0; half < 2; ++half) {
        Sched_Init();
        SPU_Init();
        interrupts = 0;
        SPU_WriteReg(2, 0x1000);
        SPU_WriteReg(3, 0x0200);
        SPU_WriteReg(0xd2, (uint16_t)(0x0200 + half)); /* +0 or +8 bytes */
        SPU_WriteReg(0xd5, 0x8040);
        SPU_WriteReg(0xc4, 1);
        global_cycles = 768;
        assert(SPU_ReadReg(0xd7) & 0x0040);
        assert(interrupts == 1);
        SPU_Shutdown();
    }
    puts("SPU voice IRQ9 matches both 8-byte halves of a 16-byte ADPCM block.");
    return 0;
}
