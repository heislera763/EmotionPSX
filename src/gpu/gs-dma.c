/*
 * EmotionPSX — PS1 GPU DMA Channel 2 (Sync 0 / 1 / 2 Linked-List)
 */
#include "gs.h"
#include "ee-profile.h"
#include "runner-hooks.h"
#include "jit-publish.h"
#include "scheduler.h"
#include "psx_timers.h"

enum {
    DMA_CYCLES_PER_WORD   = 1,
    DMA_CYCLES_PER_PACKET = 1,
    MAX_LINKED_PACKETS    = 20000,
};

static inline void charge_dma_cycles(uint64_t cost)
{
    global_cycles += cost;
    if (jit_chain_origin_cycle)
        jit_chain_origin_cycle += cost;
    Timer_FastInvalidateAll();
    while (global_cycles >= sched_cached_earliest)
        Sched_Tick(global_cycles);
}

static __attribute__((noinline)) int gpu_dma2_impl(uint32_t madr, uint32_t bcr, uint32_t chcr)
{
    if (!(chcr & 0x01000000u))
        return 0;

    uint32_t addr = madr & 0x1FFFFCu;
    uint32_t sync_mode = (chcr >> 9) & 3u;
    uint32_t direction = chcr & 1u;

    if (fast_gif_ptr != (gif_qword_t *)&gif_packet_buf[current_buffer][0] ||
        gs_batch_is_active())
        Flush_GIF();

    /* Sync 0 (Continuous) & Sync 1 (Block) */
    if (sync_mode == 0u || sync_mode == 1u) {
        uint32_t bs = bcr & 0xFFFFu;
        uint32_t ba = (bcr >> 16) & 0xFFFFu;
        uint32_t total_words;
        if (sync_mode == 0u) {
            total_words = bs ? bs : 0x10000u;
        } else {
            if (!bs) bs = 0x10000u;
            if (!ba) ba = 0x10000u;
            total_words = bs * ba;
        }

        uint32_t rem = total_words;
        if (direction == 1u) {
            /* CPU -> GPU */
            while (rem) {
                uint32_t count = (PSX_RAM_SIZE - addr) / sizeof(uint32_t);
                if (count > rem) count = rem;
                gs_process_dma_block((uint32_t *)(psx_ram + addr), count);
                rem -= count;
                addr = 0;
            }
        } else {
            /* GPU -> CPU (VRAM Read) */
            while (rem) {
                uint32_t count = (PSX_RAM_SIZE - addr) / sizeof(uint32_t);
                if (count > rem) count = rem;
                uint32_t *dst = (uint32_t *)(psx_ram + addr);
                for (uint32_t i = 0; i < count; ++i)
                    dst[i] = GPU_Read();
                jit_invalidate_ram_range(addr, count * sizeof(uint32_t));
                rem -= count;
                addr = 0;
            }
        }
        charge_dma_cycles((uint64_t)total_words * DMA_CYCLES_PER_WORD);
        return 0;
    }

    /* Sync 2 (Linked-List Display List) */
    if (sync_mode == 2u) {
        int packets = 0;
        int chain_completed = 0;
        uint32_t total_words = 0;
        const uint32_t start_addr = addr;

        while (packets < MAX_LINKED_PACKETS) {
            const uint32_t pkt_addr = addr;
            const uint32_t header = *(const uint32_t *)(psx_ram + addr);
            const uint32_t count = header >> 24;
            const uint32_t next = header & 0xFFFFFFu;
            total_words += count + 1u;

            if (next != 0xFFFFFFu && !(next & 3u))
                __builtin_prefetch(psx_ram + (next & 0x1FFFFCu), 0, 3);

            if (count > 256u)
                break;

            addr = (addr + 4u) & 0x1FFFFCu;

            if (__builtin_expect(polyline_active || gpu_cmd_remaining || gpu_transfer_words, 0)) {
                Prim_FlushBatch();
                for (uint32_t i = 0; i < count; ++i) {
                    GPU_WriteGP0(*(const uint32_t *)(psx_ram + addr));
                    addr = (addr + 4u) & 0x1FFFFCu;
                }
            } else {
                for (uint32_t i = 0; i < count;) {
                    uint32_t *cmd_ptr = (uint32_t *)(psx_ram + addr);
                    uint32_t cmd_word = cmd_ptr[0];
                    uint32_t cmd_byte = cmd_word >> 24;
                    uint8_t cmd_size = gpu_cmd_size[cmd_byte];

                    if (__builtin_expect((cmd_byte >= 0x20u && cmd_byte <= 0x7Fu) ||
                                         cmd_byte == 0x02u, 1)) {
                        if (__builtin_expect(cmd_size == 0, 0)) {
                            /* Variable-length polyline */
                            Prim_FlushBatch();
                            while (i < count) {
                                GPU_WriteGP0(*(const uint32_t *)(psx_ram + addr));
                                ++i;
                                addr = (addr + 4u) & 0x1FFFFCu;
                                if (!gpu_cmd_remaining && !gpu_transfer_words && !polyline_active)
                                    break;
                            }
                            continue;
                        }
                        if (__builtin_expect(cmd_size > count - i ||
                                             cmd_size > (PSX_RAM_SIZE - addr) / 4u, 0)) {
                            Prim_FlushBatch();
                            uint32_t avail = count - i;
                            uint32_t words = (cmd_size < avail) ? cmd_size : avail;
                            for (uint32_t j = 0; j < words; ++j) {
                                GPU_WriteGP0(*(const uint32_t *)(psx_ram + addr));
                                addr = (addr + 4u) & 0x1FFFFCu;
                            }
                            i += words;
                            continue;
                        }
                        gs_draw_packet(cmd_ptr, 1);
                        i += cmd_size;
                        addr = (addr + (uint32_t)cmd_size * 4u) & 0x1FFFFCu;
                        continue;
                    }

                    if (cmd_byte == 0x00u) {
                        ++i;
                        addr = (addr + 4u) & 0x1FFFFCu;
                        continue;
                    }

                    if (cmd_size == 0) {
                        Prim_FlushBatch();
                        uint32_t contig = (PSX_RAM_SIZE - addr) / 4u;
                        if (cmd_byte == 0xA0u && count - i >= 3u && contig >= 3u) {
                            uint32_t dims = cmd_ptr[2];
                            uint32_t img_words = gpu_upload_words(dims);
                            if (img_words <= count - i - 3u && img_words <= contig - 3u) {
                                gs_vram_upload_fast(cmd_ptr[1], dims, cmd_ptr + 3, img_words);
                                uint32_t skip = 3u + img_words;
                                i += skip;
                                addr = (addr + skip * 4u) & 0x1FFFFCu;
                                continue;
                            }
                        }
                        while (i < count) {
                            GPU_WriteGP0(*(const uint32_t *)(psx_ram + addr));
                            ++i;
                            addr = (addr + 4u) & 0x1FFFFCu;
                            if (!gpu_cmd_remaining && !gpu_transfer_words && !polyline_active)
                                break;
                        }
                        continue;
                    }

                    if ((cmd_byte & 0xE0u) == 0x80u) {
                        Prim_FlushBatch();
                        uint32_t avail = count - i;
                        uint32_t words = (avail < 4u) ? avail : 4u;
                        for (uint32_t j = 0; j < words; ++j) {
                            GPU_WriteGP0(*(const uint32_t *)(psx_ram + addr));
                            addr = (addr + 4u) & 0x1FFFFCu;
                        }
                        i += words;
                        continue;
                    }

                    /* Environment commands (E1..E6, 01, 1F): GPU_WriteGP0 flushes
                     * batch only when an actual GS register state changes. */
                    GPU_WriteGP0(cmd_word);
                    ++i;
                    addr = (addr + 4u) & 0x1FFFFCu;
                }
            }

            ++packets;
            if (next == 0xFFFFFFu) {
                chain_completed = 1;
                break;
            }
            if (next & 3u)
                break;

            addr = next & 0x1FFFFCu;
            if (addr == pkt_addr || addr == start_addr)
                break;
        }

        Prim_FlushBatch();
        if (fast_gif_ptr != (gif_qword_t *)&gif_packet_buf[current_buffer][0])
            Flush_GIF();

        charge_dma_cycles((uint64_t)total_words * DMA_CYCLES_PER_WORD +
                          (uint64_t)packets * DMA_CYCLES_PER_PACKET);
        return chain_completed ? 0 : 1;
    }

    return 0;
}

int GPU_DMA2(uint32_t madr, uint32_t bcr, uint32_t chcr)
{
    const uint64_t before = global_cycles;
    enum cost scope = profile_switch(COST_GPU_DMA);
    int stalled = gpu_dma2_impl(madr, bcr, chcr);
    profile_switch(scope);
    runner_on_gpu_dma_done(before);
    return stalled;
}
