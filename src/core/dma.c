/* PS1 7-channel DMA controller (0x1F801080..0x1F8010FF) */
#include <stdint.h>
#include <string.h>
#include "emotion.h"
#include "jit-publish.h"
#include "mdec.h"
#include "psx_dma.h"
#include "scheduler.h"
#include "spu.h"

enum {
    SPU_DMA_CYCLES_PER_WORD = 8u,
    DICR_BUS_ERROR          = 0x00008000u,
    DICR_MASTER_ENABLE      = 0x00800000u,
    DICR_CHANNEL_FLAGS      = 0x7F000000u,
    DICR_MASTER_FLAG        = 0x80000000u,
    DICR_WRITE_MASK         = 0x00FF803Fu,
};

typedef struct {
    uint32_t madr;
    uint32_t bcr;
    uint32_t chcr;
} dma_channel_t;

static dma_channel_t channels[7];
static uint32_t dpcr = 0x07654321u;
static uint32_t dicr;
static int      pending_ch = -1;
static uint64_t pending_deadline;

static void dma_refresh_irq(void)
{
    uint32_t prev = dicr;
    dicr &= ~DICR_MASTER_FLAG;
    if ((prev & DICR_BUS_ERROR) ||
        ((prev & DICR_MASTER_ENABLE) && (prev & DICR_CHANNEL_FLAGS))) {
        dicr |= DICR_MASTER_FLAG;
        if (!(prev & DICR_MASTER_FLAG))
            SignalInterrupt(3u);
    }
}

static void dma_finish_channel(int ch)
{
    channels[ch].chcr &= ~0x01000000u;
    uint32_t req = DICR_MASTER_ENABLE | (1u << (16 + ch));
    if ((dicr & req) == req) {
        dicr |= 1u << (24 + ch);
        dma_refresh_irq();
    }
}

static void dma_completion_cb(int ticks_late)
{
    (void)ticks_late;
    int ch = pending_ch;
    pending_ch = -1;
    if (ch >= 0 && ch < 7)
        dma_finish_channel(ch);
}

static inline void dma_poll_pending(void)
{
    if (pending_ch >= 0 && guest_current_cycle() >= pending_deadline) {
        int ch = pending_ch;
        pending_ch = -1;
        Sched_Remove(SCHED_EVENT_DMA);
        dma_finish_channel(ch);
    }
}

int DMA_IsPending(void)
{
    return pending_ch >= 0;
}

static void run_cdrom_dma3(uint32_t madr, uint32_t bcr, uint32_t chcr)
{
    uint32_t sync = (chcr >> 9) & 3u;
    uint64_t words64;
    if (sync == 0u) {
        words64 = bcr & 0xFFFFu;
        if (!words64) words64 = 0x10000u;
    } else {
        uint64_t bs = bcr & 0xFFFFu;
        uint64_t bc = (bcr >> 16) & 0xFFFFu;
        if (!bs) bs = 0x10000u;
        if (!bc) bc = 0x10000u;
        words64 = bs * bc;
    }
    if (words64 > PSX_RAM_SIZE / 4u)
        words64 = PSX_RAM_SIZE / 4u;
    uint32_t words = (uint32_t)words64;
    uint32_t total = words * 4u;
    uint32_t phys = madr & (PSX_RAM_SIZE - 4u);

    if (!(chcr & 2u)) {
        uint32_t first = total;
        if (phys + first > PSX_RAM_SIZE)
            first = PSX_RAM_SIZE - phys;
        uint32_t got1 = CDROM_ReadDataFIFO(psx_ram + phys, first);
        jit_invalidate_ram_range(phys, got1);
        if (got1 == first && first < total) {
            uint32_t rem = total - first;
            uint32_t got2 = CDROM_ReadDataFIFO(psx_ram, rem);
            jit_invalidate_ram_range(0u, got2);
        }
    } else {
        uint32_t cur = phys;
        for (uint32_t w = 0; w < words; ++w) {
            uint8_t word_buf[4];
            if (CDROM_ReadDataFIFO(word_buf, 4u) < 4u)
                break;
            memcpy(psx_ram + cur, word_buf, 4u);
            jit_invalidate_ram_range(cur, 4u);
            cur = (cur - 4u) & (PSX_RAM_SIZE - 4u);
        }
    }
}

static void run_otc_dma6(uint32_t madr, uint32_t bcr)
{
    uint32_t addr = madr & 0xFFFFFCu;
    uint32_t rem = bcr & 0xFFFFu;
    if (!rem)
        rem = 0x10000u;

    while (rem && addr < 4u * PSX_RAM_SIZE) {
        uint32_t phys = addr & (PSX_RAM_SIZE - 1u);
        uint32_t count = (phys >> 2) + 1u;
        if (count > rem)
            count = rem;
        uint32_t first = phys + 4u - count * 4u;
        uint32_t *ram32 = (uint32_t *)psx_ram;
        for (uint32_t i = 0; i < count; ++i) {
            addr = (addr - 4u) & 0xFFFFFFu;
            ram32[(phys >> 2) - i] = --rem ? addr : 0xFFFFFFu;
        }
        jit_invalidate_ram_range(first, count * 4u);
    }
}

uint32_t DMA_Read(uint32_t addr)
{
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys >= 0x1F801080u && phys < 0x1F8010F0u) {
        int ch  = (int)((phys - 0x1F801080u) >> 4);
        int reg = (int)(((phys - 0x1F801080u) & 0xFu) >> 2);
        switch (reg) {
        case 0: return channels[ch].madr;
        case 1: return channels[ch].bcr;
        case 2:
        case 3:
            if (ch == 6)
                return (channels[ch].chcr & 0x51000000u) | 0x00000002u;
            if (ch == pending_ch)
                dma_poll_pending();
            return channels[ch].chcr;
        }
    }
    if (phys == 0x1F8010F0u) return dpcr;
    if (phys == 0x1F8010F4u) return dicr;
    return 0;
}

void DMA_Write(uint32_t addr, uint32_t data)
{
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys >= 0x1F801080u && phys < 0x1F8010F0u) {
        int ch  = (int)((phys - 0x1F801080u) >> 4);
        int reg = (int)(((phys - 0x1F801080u) & 0xFu) >> 2);
        switch (reg) {
        case 0:
            channels[ch].madr = data & 0x00FFFFFFu;
            return;
        case 1:
            channels[ch].bcr = data;
            return;
        case 2:
        case 3:
            channels[ch].chcr = (ch == 6) ? ((data & 0x51000000u) | 0x00000002u) : data;
            if (!(data & 0x01000000u))
                return;
            if (!((dpcr >> (ch * 4 + 3)) & 1u))
                return;
            if (ch == 6 && ((channels[ch].chcr >> 9) & 3u) == 0u &&
                !(channels[ch].chcr & 0x10000000u)) {
                channels[ch].chcr &= ~0x01000000u;
                return;
            }

            int stalled = 0;
            switch (ch) {
            case 0: MDEC_DMA0(channels[ch].madr, channels[ch].bcr, channels[ch].chcr); break;
            case 1: MDEC_DMA1(channels[ch].madr, channels[ch].bcr, channels[ch].chcr); break;
            case 2: stalled = GPU_DMA2(channels[ch].madr, channels[ch].bcr, channels[ch].chcr); break;
            case 3: run_cdrom_dma3(channels[ch].madr, channels[ch].bcr, channels[ch].chcr); break;
            case 4: SPU_DMA4(channels[ch].madr, channels[ch].bcr, channels[ch].chcr); break;
            case 6: run_otc_dma6(channels[ch].madr, channels[ch].bcr); break;
            default: break;
            }

            if (ch == 4) {
                uint32_t bs = channels[ch].bcr & 0xFFFFu;
                uint32_t bc = (channels[ch].bcr >> 16) & 0xFFFFu;
                if (!bs) bs = 1u;
                if (!bc) bc = 1u;
                uint64_t delay = (uint64_t)bs * bc * SPU_DMA_CYCLES_PER_WORD;
                if (delay < 32u)
                    delay = 32u;

                pending_ch = ch;
                pending_deadline = guest_current_cycle() + delay;

                uint64_t budget = (uint64_t)partial_block_cycles + delay;
                if (psx_block_exception && (int32_t)cpu.cycles_left > 0 &&
                    (uint64_t)cpu.cycles_left > budget) {
                    cpu.cycles_left_correction += (int32_t)(cpu.cycles_left - (uint32_t)budget);
                    cpu.cycles_left = (uint32_t)budget;
                }
                Sched_Add(SCHED_EVENT_DMA, pending_deadline, dma_completion_cb);
            } else if (!stalled) {
                channels[ch].chcr &= ~0x10000000u;
                dma_finish_channel(ch);
            }
            return;
        }
    }
    if (phys == 0x1F8010F0u) {
        dpcr = data;
    } else if (phys == 0x1F8010F4u) {
        uint32_t kept = DICR_MASTER_FLAG | (DICR_CHANNEL_FLAGS & ~data);
        dicr = (dicr & kept) | (data & DICR_WRITE_MASK);
        dma_refresh_irq();
    }
}
