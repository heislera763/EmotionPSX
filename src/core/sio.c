/* PS1 SIO0 (joypad / multitap / memory card) and SIO1 serial interfaces */
#include <stdint.h>
#include "emotion.h"
#include "joystick.h"
#include "memorycard.h"
#include "psx_sio.h"
#include "runner-hooks.h"
#include "scheduler.h"

enum {
    SIO_PAD_IRQ_DELAY = 500,
    SIO_MCD_IRQ_DELAY = 1500,
    SIO_ACK_PULSE     = 100,
};

/* Exported globals referenced by JIT inline paths and runner hooks */
uint32_t sio_data            = 0xFFu;
uint32_t sio_stat            = 0x00000005u;
int      sio_tx_pending      = 0;
int      sio_state           = 0;
uint32_t sio_deferred_vblank = 0;
int      sio_response_len    = 0;
int      sio_selected        = 0;
volatile uint64_t sio_irq_delay_cycle = 0;
int      sio_irq_pending     = 0;

static uint16_t sio_mode, sio_ctrl, sio_baud;
static uint8_t  sio_response[20];
static int      sio_port, sio_device;
static uint64_t sio_ack_release_cycle;
static uint16_t serial_mode, serial_ctrl, serial_baud;

static inline void flush_deferred_vblank(void)
{
    if (!sio_deferred_vblank)
        return;
    cpu.i_stat |= 1u;
    cpu.irq_pending = (cpu.i_stat & cpu.i_mask & 0x7FFu) != 0u;
    cpu.irq_pending_fast = cpu.irq_pending & (cpu.cop0[PSX_COP0_SR] & 1u);
    if (cpu.irq_pending) {
        sched_interrupt_chain = 1;
        if (psx_block_exception && (int32_t)cpu.cycles_left > 0) {
            cpu.cycles_left_correction += (int32_t)cpu.cycles_left;
            cpu.cycles_left = 0;
        }
    }
    sio_deferred_vblank = 0;
}

static void sio_irq_cb(int ticks_late)
{
    (void)ticks_late;
    sio_irq_delay_cycle = 0;
    sio_irq_pending = 0;
    if (sio_ctrl & (1u << 12)) {
        sio_stat |= 1u << 9;
        SignalInterrupt(7u);
    }
}

static inline int ack_active(void)
{
    uint64_t now = guest_current_cycle();
    return sio_ack_release_cycle && now < sio_ack_release_cycle &&
           sio_ack_release_cycle - now <= (uint64_t)SIO_ACK_PULSE;
}

static void assert_ack(void)
{
    int32_t delay = (sio_device == 2) ? SIO_MCD_IRQ_DELAY : SIO_PAD_IRQ_DELAY;
    uint64_t deadline = guest_current_cycle() + (uint64_t)delay;
    sio_irq_delay_cycle = deadline;
    sio_ack_release_cycle = deadline + (uint64_t)SIO_ACK_PULSE;
    sio_irq_pending = (sio_device != 2);
    Sched_Add(SCHED_EVENT_SIO_IRQ, deadline, sio_irq_cb);

    int32_t target = delay + 200;
    if ((int32_t)cpu.cycles_left > target) {
        cpu.cycles_left_correction += (int32_t)cpu.cycles_left - target;
        cpu.cycles_left = (uint32_t)target;
    }
}

static void cancel_irq(void)
{
    sio_irq_delay_cycle = 0;
    sio_irq_pending = 0;
    sio_ack_release_cycle = 0;
    Sched_Remove(SCHED_EVENT_SIO_IRQ);
}

static uint32_t sio_read_reg(uint32_t phys)
{
    switch (phys - 0x1F801040u) {
    case 0x00: {
        uint32_t val = sio_data;
        sio_tx_pending = 0;
        sio_data = 0xFFu;
        return val;
    }
    case 0x04: {
        uint32_t st = 0x00000005u;
        if (sio_tx_pending) st |= 0x02u;
        if (ack_active())   st |= 1u << 7;
        st |= sio_stat & (1u << 9);
        return st;
    }
    case 0x08: case 0x09: case 0x0A: case 0x0B:
        return (sio_mode | ((uint32_t)sio_ctrl << 16)) >> ((phys & 3u) * 8u);
    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        return ((uint32_t)sio_baud << 16) >> ((phys & 3u) * 8u);
    case 0x10: return 0xFFu;
    case 0x14: return 0x00000005u;
    case 0x18: return serial_mode & 0xFFu;
    case 0x1A: return serial_ctrl;
    case 0x1E: return serial_baud;
    default:   return 0u;
    }
}

uint32_t SIO_Read(uint32_t phys)
{
    int prev_state = sio_state;
    int is_pad = sio_selected && sio_tx_pending && sio_response_len == 5;
    uint32_t res = sio_read_reg(phys);
    runner_on_sio_read(phys, prev_state, is_pad, res);
    return res;
}

static void build_pad_response(void)
{
    if (Joystick_HasMultitap(sio_port)) {
        sio_response[0] = 0xFFu;
        sio_response[1] = 0x80u;
        sio_response[2] = 0x5Au;
        for (int slot = 0; slot < 4; ++slot) {
            int base = 3 + slot * 4;
            if (Joystick_IsConnected(sio_port, slot)) {
                uint8_t pad[3];
                Joystick_GetPSXDigitalResponse(sio_port, slot, pad);
                sio_response[base + 0] = pad[0];
                sio_response[base + 1] = 0x5Au;
                sio_response[base + 2] = pad[1];
                sio_response[base + 3] = pad[2];
            } else {
                sio_response[base + 0] = 0xFFu;
                sio_response[base + 1] = 0xFFu;
                sio_response[base + 2] = 0xFFu;
                sio_response[base + 3] = 0xFFu;
            }
        }
        sio_response_len = 19;
    } else {
        uint8_t pad[3];
        Joystick_GetPSXDigitalResponse(sio_port, 0, pad);
        sio_response[0] = 0xFFu;
        sio_response[1] = pad[0];
        sio_response[2] = 0x5Au;
        sio_response[3] = pad[1];
        sio_response[4] = pad[2];
        sio_response_len = 5;
    }
}

static void sio_write_reg(uint32_t phys, uint32_t data)
{
    switch (phys - 0x1F801040u) {
    case 0x00: {
        uint8_t tx = (uint8_t)(data & 0xFFu);
        if (!sio_selected) {
            sio_data = 0xFFu;
            sio_tx_pending = 1;
            return;
        }
        if (sio_state == 0) {
            if (tx == 0x01u) {
                sio_device = 1;
                build_pad_response();
                sio_data = sio_response[0];
                sio_state = 1;
                sio_tx_pending = 1;
                assert_ack();
            } else if (tx == 0x81u) {
                sio_device = 2;
                MCD_Reset(sio_port);
                sio_data = MCD_Tick(sio_port, tx);
                sio_state = 1;
                sio_tx_pending = 1;
                if (!MCD_IsIdle(sio_port))
                    assert_ack();
            } else {
                sio_data = 0xFFu;
                sio_tx_pending = 1;
            }
        } else if (sio_device == 2) {
            sio_data = MCD_Tick(sio_port, tx);
            sio_tx_pending = 1;
            ++sio_state;
            if (!MCD_IsIdle(sio_port)) {
                assert_ack();
            } else if ((int32_t)cpu.cycles_left > 200) {
                cpu.cycles_left_correction += (int32_t)cpu.cycles_left - 200;
                cpu.cycles_left = 200u;
            }
        } else if (sio_state < sio_response_len) {
            sio_data = sio_response[sio_state];
            sio_tx_pending = 1;
            if (sio_state == 1 && sio_data == 0x41u && tx != 0x42u)
                sio_response_len = 2;
            if (sio_state < sio_response_len - 1)
                assert_ack();
            ++sio_state;
        } else {
            sio_data = 0xFFu;
            sio_tx_pending = 1;
        }
        return;
    }

    case 0x08:
        sio_mode = (uint16_t)(data & 0x013Fu);
        return;

    case 0x0A: {
        sio_ctrl = (uint16_t)(data & 0x3F2Fu);
        if (data & 0x40u) {
            sio_ctrl = 0;
            sio_stat = 0x05u;
            sio_mode = 0;
            sio_baud = 0;
            sio_tx_pending = 0;
            flush_deferred_vblank();
            sio_state = 0;
            sio_response_len = 0;
            sio_selected = 0;
            sio_port = 0;
            sio_device = 0;
            sio_data = 0xFFu;
            cancel_irq();
            return;
        }
        if ((data & 0x10u) && !ack_active())
            sio_stat &= ~(1u << 9);

        int old_port = sio_port;
        sio_port = (int)((data >> 13) & 1u);
        if (data & 0x02u) {
            if (!sio_selected || sio_port != old_port) {
                if (sio_selected && sio_device == 2 && sio_port != old_port)
                    MCD_Reset(old_port);
                flush_deferred_vblank();
                sio_state = 0;
                sio_device = 0;
                cancel_irq();
            }
            sio_selected = 1;
        } else {
            if (sio_selected && sio_device == 2)
                MCD_Reset(sio_port);
            sio_selected = 0;
            flush_deferred_vblank();
            sio_state = 0;
            sio_device = 0;
            cancel_irq();
        }
        return;
    }

    case 0x0E: sio_baud = (uint16_t)data; return;
    case 0x18: serial_mode = (uint16_t)(data & 0xFFu); return;
    case 0x1A:
        serial_ctrl = (uint16_t)data;
        if (data & 0x40u) {
            serial_ctrl = 0;
            serial_mode = 0;
            serial_baud = 0;
        }
        return;
    case 0x1E: serial_baud = (uint16_t)data; return;
    default: return;
    }
}

void SIO_Write(uint32_t phys, uint32_t data, int size)
{
    if (phys >= 0x1F801048u && phys < 0x1F801050u) {
        if (size == 1)
            data = (data & 0xFFu) << ((phys & 1u) * 8u);
        sio_write_reg(phys & ~1u, (uint16_t)data);
        if (size == 4)
            sio_write_reg(phys + 2u, data >> 16);
    } else {
        sio_write_reg(phys, data);
    }
}
