/* PS1 memory-mapped I/O bus router (0x1F801000..0x1F802FFF) and IRQ control */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "emotion.h"
#include "gpu.h"
#include "mdec.h"
#include "psx_dma.h"
#include "psx_sio.h"
#include "psx_timers.h"
#include "scheduler.h"
#include "spu.h"
#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

#if GAME_GUEST_EXIT
unsigned guest_exit_count, guest_exit_code;
#endif

enum {
    IO_BASE         = 0x1F801000u,
    MEMCTRL_END     = 0x1F801024u,
    SIO_BASE        = 0x1F801040u,
    SIO_END         = 0x1F80105Eu,
    RAM_SIZE_ADDR   = 0x1F801060u,
    I_STAT_ADDR     = 0x1F801070u,
    I_MASK_ADDR     = 0x1F801074u,
    DMA_BASE        = 0x1F801080u,
    SPU_BASE        = 0x1F801C00u,
    IRQ_VALID_MASK  = 0x000007FFu,
    IMASK_VALID     = 0xFFFF07FFu,
    SPU_BUS_IDX     = (0x1F801014u - IO_BASE) / 4u,
    CD_BUS_IDX      = (0x1F801018u - IO_BASE) / 4u,
};

static uint32_t mem_ctrl[9];
static uint32_t ram_size = 0x00000B88u;

static inline void cap_cycles_for_irq(void)
{
    if (psx_block_exception && (int32_t)cpu.cycles_left > 0) {
        cpu.cycles_left_correction += (int32_t)cpu.cycles_left;
        cpu.cycles_left = 0;
    }
}

static inline void refresh_irq_state(void)
{
    cpu.irq_pending = (cpu.i_stat & cpu.i_mask & IRQ_VALID_MASK) != 0u;
    cpu.irq_pending_fast = cpu.irq_pending & (cpu.cop0[PSX_COP0_SR] & 1u);
    if (cpu.irq_pending) {
        sched_interrupt_chain = 1;
        cap_cycles_for_irq();
    }
}

static inline uint32_t finish_io_read(uint32_t value)
{
    if (!psx_config.interpreter)
        cpu.cycles_left -= 1u;
    return value;
}

void ResetMemoryControl(void)
{
    memset(mem_ctrl, 0, sizeof mem_ctrl);
    /* Default 16-bit incrementing SPU bus config for direct-launch guests. */
    mem_ctrl[SPU_BUS_IDX] = 0x200931E1u;
}

void Init_Interrupts(void)
{
}

void SignalInterrupt(uint32_t irq)
{
    if (irq > 10u)
        return;
    cpu.i_stat |= 1u << irq;
    refresh_irq_state();
}

uint32_t ReadTimer1CounterHardware(void)
{
    return finish_io_read(Timer1_ReadCounter());
}

uint16_t ReadTimer2HalfHardware(uint32_t phys)
{
    return (uint16_t)finish_io_read(Timer2_ReadHalf(phys));
}

uint32_t ReadHardwareSized(uint32_t phys, unsigned size)
{
    uint32_t result = 0;
    switch ((phys - IO_BASE) >> 8) {
    case 0x00:
        if (phys == I_STAT_ADDR)
            result = cpu.i_stat;
        else if (phys == I_MASK_ADDR)
            result = cpu.i_mask;
        else if (phys < MEMCTRL_END)
            result = mem_ctrl[(phys - IO_BASE) >> 2];
        else if (phys >= SIO_BASE && phys <= SIO_END)
            result = SIO_Read(phys);
        else if (phys == RAM_SIZE_ADDR)
            result = ram_size;
        else if (phys >= DMA_BASE)
            result = DMA_Read(phys & ~3u) >> ((phys & 3u) * 8u);
        break;

    case 0x01:
        result = Timers_Read(phys);
        break;

    case 0x08:
        if (phys <= 0x1F801803u) {
            uint32_t ctrl = mem_ctrl[CD_BUS_IDX];
            unsigned beat = 1u + ((ctrl >> 12) & 1u);
            unsigned inc  = (ctrl >> 13) & 1u;
            for (unsigned lane = 0; lane < size; lane += beat) {
                uint32_t v = CDROM_Read(phys + lane * inc) & 0xFFu;
                if (beat == 2u && size > 1u)
                    v |= 0xFF00u;
                result |= v << (8u * lane);
            }
        } else if (phys == 0x1F801810u) {
            result = GPU_Read();
        } else if (phys == 0x1F801814u) {
            result = GPU_ReadStatus();
        } else if (phys == 0x1F801820u) {
            result = MDEC_ReadData();
        } else if (phys == 0x1F801824u) {
            result = MDEC_ReadStatus();
        }
        break;

    case 0x0C:
    case 0x0D: {
        uint32_t ctrl = mem_ctrl[SPU_BUS_IDX];
        unsigned reg = (phys - SPU_BASE) >> 1;
        unsigned inc = (ctrl >> 13) & 1u;
        if (ctrl & (1u << 12)) {
            result = SPU_ReadReg(reg);
            if (size == 1u)
                result = (result >> ((phys & 1u) * 8u)) & 0xFFu;
            else if (size == 4u)
                result |= (uint32_t)SPU_ReadReg(reg + inc) << 16;
        } else {
            for (unsigned lane = 0; lane < size; ++lane) {
                unsigned port = ((phys + lane * inc) - SPU_BASE) >> 1;
                result |= (uint32_t)(SPU_ReadReg(port) & 0xFFu) << (8u * lane);
            }
        }
        break;
    }

    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1A: case 0x1B:
    case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        result = 0xFFFFFFFFu;
        break;

    default:
        break;
    }
    return finish_io_read(result);
}

void WriteHardware(uint32_t phys, uint32_t data, int size)
{
    switch ((phys - IO_BASE) >> 8) {
    case 0x00:
        if (phys < MEMCTRL_END) {
            mem_ctrl[(phys - IO_BASE) >> 2] = data;
        } else if (phys >= SIO_BASE && phys <= SIO_END) {
            SIO_Write(phys, data, size);
        } else if (phys == RAM_SIZE_ADDR) {
            ram_size = data;
        } else if (phys == I_STAT_ADDR) {
            cpu.i_stat &= data;
            refresh_irq_state();
        } else if (phys == I_MASK_ADDR) {
            cpu.i_mask = data & IMASK_VALID;
            refresh_irq_state();
        } else if (phys >= DMA_BASE) {
            uint32_t reg = phys & ~3u;
            if (size < 4) {
                unsigned shift = (phys & 3u) * 8u;
                uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
                uint32_t kept = DMA_Read(reg) & ~mask;
                if (reg == 0x1F8010F4u)
                    kept &= 0x00FFFFFFu;
                data = kept | ((data << shift) & mask);
            }
            DMA_Write(reg, data);
        }
        return;

    case 0x01:
        Timers_Write(phys, data);
        return;

    case 0x08:
        if (phys <= 0x1F801803u) {
            uint32_t ctrl = mem_ctrl[CD_BUS_IDX];
            int beat = 1 + (int)((ctrl >> 12) & 1u);
            unsigned inc = (ctrl >> 13) & 1u;
            for (int lane = 0; lane < size; lane += beat)
                CDROM_Write(phys + (unsigned)lane * inc, (uint8_t)(data >> (8 * lane)));
        } else if (phys == 0x1F801810u) {
            GPU_WriteGP0(data);
        } else if (phys == 0x1F801814u) {
            GPU_WriteGP1(data);
        } else if (phys == 0x1F801820u) {
            MDEC_WriteCommand(data);
        } else if (phys == 0x1F801824u) {
            MDEC_WriteControl(data);
        }
        return;

    case 0x0C:
    case 0x0D: {
        uint32_t ctrl = mem_ctrl[SPU_BUS_IDX];
        unsigned reg = (phys - SPU_BASE) >> 1;
        unsigned inc = (ctrl >> 13) & 1u;
        if (ctrl & (1u << 12)) {
            if (!(phys & 1u))
                SPU_WriteReg(reg, (uint16_t)data);
            if (size == 4)
                SPU_WriteReg(reg + inc, (uint16_t)(data >> 16));
        } else {
            for (int lane = 0; lane < size; ++lane) {
                unsigned port = ((phys + (unsigned)lane * inc) - SPU_BASE) >> 1;
                SPU_WriteReg(port, (uint16_t)(0xFF00u | ((data >> (8 * lane)) & 0xFFu)));
            }
        }
        return;
    }

    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1A: case 0x1B:
    case 0x1C: case 0x1D: case 0x1E: case 0x1F:
#if GAME_GUEST_EXIT
        if (phys == 0x1F802082u && size == 2) {
            if (!guest_exit_count)
                guest_exit_code = (uint16_t)data;
            ++guest_exit_count;
        }
#endif
        if (phys == 0x1F802002u)
            putchar((int)(data & 0xFFu));
        return;

    default:
        return;
    }
}
