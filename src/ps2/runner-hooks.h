#ifndef EMOTION_RUNNER_HOOKS_H
#define EMOTION_RUNNER_HOOKS_H

#include <stdint.h>

#ifdef EE_GAME_RUNNER
#include "launch-config.h"

int runner_load_bios(void);
void runner_on_exception(uint32_t cause);
void runner_on_vblank(void);
void runner_on_audio_init(int result);
struct spu2_core0_delta;
void runner_audio_play(const int16_t *buffer, int size_bytes);
void runner_audio_play_frame(const struct spu2_core0_delta *delta,
                             const int16_t *buffer, unsigned frames, int pcm_silent);
void runner_on_pad_start(int result);
void runner_on_pad_open(int port, int slot, int result);
void runner_on_pad_state(int port, int slot, int state);
void runner_on_pad_read(int port, int slot, unsigned char read, uint16_t btns);
void runner_filter_pad_response(int port, int slot, uint8_t response[3]);
void runner_on_cdrom_fifo(uint32_t got, uint32_t requested);
int runner_on_iso_sector_begin(void);
void runner_on_iso_sector_end(int prev_phase, uint32_t lba, const uint8_t *buf, int status);
void runner_on_iso_raw_begin(void);
void runner_on_iso_raw_end(uint32_t lba, const uint8_t *buf, int status);

#if GAME_TIMING
void runner_on_gpu_status(uint64_t before_cycles);
void runner_on_gpu_dma_done(uint64_t before_cycles);
#else
static inline void runner_on_gpu_status(uint64_t before_cycles) { (void)before_cycles; }
static inline void runner_on_gpu_dma_done(uint64_t before_cycles) { (void)before_cycles; }
#endif

#ifdef GAME_GUEST_PRESSES
void runner_on_sio_read(uint32_t phys, int prev_state, int is_pad_data, uint32_t value);
#else
static inline void runner_on_sio_read(uint32_t phys, int prev_state, int is_pad_data, uint32_t value)
{ (void)phys; (void)prev_state; (void)is_pad_data; (void)value; }
#endif

#if GAME_HOST
void runner_on_cdrom_write(uint32_t addr, uint32_t value);
#else
static inline void runner_on_cdrom_write(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
#endif

#else
static inline void runner_on_exception(uint32_t cause) { (void)cause; }
static inline void runner_on_vblank(void) {}
static inline void runner_on_gpu_status(uint64_t before_cycles) { (void)before_cycles; }
static inline void runner_on_gpu_dma_done(uint64_t before_cycles) { (void)before_cycles; }
static inline void runner_on_audio_init(int result) { (void)result; }
static inline void runner_on_pad_start(int result) { (void)result; }
static inline void runner_on_pad_open(int port, int slot, int result) { (void)port; (void)slot; (void)result; }
static inline void runner_on_pad_state(int port, int slot, int state) { (void)port; (void)slot; (void)state; }
static inline void runner_on_pad_read(int port, int slot, unsigned char read, uint16_t btns)
{ (void)port; (void)slot; (void)read; (void)btns; }
static inline void runner_filter_pad_response(int port, int slot, uint8_t response[3])
{ (void)port; (void)slot; (void)response; }
static inline void runner_on_sio_read(uint32_t phys, int prev_state, int is_pad_data, uint32_t value)
{ (void)phys; (void)prev_state; (void)is_pad_data; (void)value; }
static inline void runner_on_cdrom_write(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
static inline void runner_on_cdrom_fifo(uint32_t got, uint32_t requested) { (void)got; (void)requested; }
static inline int runner_on_iso_sector_begin(void) { return 0; }
static inline void runner_on_iso_sector_end(int prev_phase, uint32_t lba, const uint8_t *buf, int status)
{ (void)prev_phase; (void)lba; (void)buf; (void)status; }
static inline void runner_on_iso_raw_begin(void) {}
static inline void runner_on_iso_raw_end(uint32_t lba, const uint8_t *buf, int status)
{ (void)lba; (void)buf; (void)status; }
#endif

#endif
