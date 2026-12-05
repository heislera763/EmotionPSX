#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "emotion.h"
#include "joystick.h"
#include "memorycard.h"
#include "psx_sio.h"
#include "scheduler.h"

R3000CPU cpu;
volatile int psx_block_exception;

static int pad_connected[2] = {1, 0};
static struct psx_pad_state pad_states[2] = {
    {0xBEEFu, 0x12u, 0x34u, 0x56u, 0x78u},
    {0xCAFEu, 0x9Au, 0xBCu, 0xDEu, 0xF0u},
};
static uint8_t last_rumble_small[2];
static uint8_t last_rumble_large[2];
static unsigned rumble_calls[2];

void SignalInterrupt(uint32_t irq) { cpu.i_stat |= 1u << irq; }
int Joystick_HasMultitap(int port) { (void)port; return 0; }
int Joystick_IsConnected(int port, int slot) { return (port >= 0 && port < 2 && slot == 0) ? pad_connected[port] : 0; }
void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t out[3])
{
    (void)slot;
    out[0] = 0x41u;
    out[1] = (uint8_t)(pad_states[port].buttons & 0xFFu);
    out[2] = (uint8_t)(pad_states[port].buttons >> 8);
}
void Joystick_GetPSXPadState(int port, int slot, struct psx_pad_state *out)
{
    (void)slot;
    *out = pad_states[port];
}
void Joystick_SetRumble(int port, int slot, uint8_t small_motor, uint8_t large_motor)
{
    (void)slot;
    assert(port == 0 || port == 1);
    last_rumble_small[port] = small_motor;
    last_rumble_large[port] = large_motor;
    ++rumble_calls[port];
}
void Joystick_SilenceRumble(void)
{
    Joystick_SetRumble(0, 0, 0, 0);
    Joystick_SetRumble(1, 0, 0, 0);
}
void MCD_Reset(int slot) { (void)slot; }
uint8_t MCD_Tick(int slot, uint8_t tx) { (void)slot; (void)tx; return 0xFFu; }
int MCD_IsIdle(int slot) { (void)slot; return 1; }

static int xfer(int port, const uint8_t *tx, uint8_t *rx, int len)
{
    const uint32_t data = 0x1F801040u, stat = 0x1F801044u, ctrl = 0x1F80104Au;
    uint16_t sel = (port == 1) ? 0x3003u : 0x1003u;
    SIO_Write(ctrl, 0x0000u, 2);
    SIO_Write(ctrl, sel, 2);
    int acks = 0;
    for (int i = 0; i < len; ++i) {
        SIO_Write(data, tx[i], 1);
        rx[i] = (uint8_t)SIO_Read(data);
        if (sched_active[SCHED_EVENT_SIO_IRQ]) {
            Sched_Tick(global_cycles = sched_deadline[SCHED_EVENT_SIO_IRQ]);
            assert(SIO_Read(stat) & 0x80u);
            ++acks;
            global_cycles += 200;
        } else {
            assert(!(SIO_Read(stat) & 0x80u));
            global_cycles += 1000;
        }
    }
    SIO_Write(ctrl, 0x0000u, 2);
    return acks;
}

int main(void)
{
    Sched_Init();
    SIO_ResetPads();

    /* 1. Default PSX_PAD_DUALSHOCK starts in Digital mode (0x41, 5 bytes) */
    uint8_t rx[9];
    {
        const uint8_t tx[5] = {0x01, 0x42, 0x00, 0x00, 0x00};
        int acks = xfer(0, tx, rx, 5);
        assert(acks == 4);
        assert(rx[0] == 0xFF && rx[1] == 0x41 && rx[2] == 0x5A);
        assert(rx[3] == 0xEF && rx[4] == 0xBE);
    }

    /* 2. Port 1 unplugged -> no ACK, all 0xFF */
    {
        const uint8_t tx[5] = {0x01, 0x42, 0x00, 0x00, 0x00};
        int acks = xfer(1, tx, rx, 5);
        assert(acks == 0 && rx[0] == 0xFF && rx[1] == 0xFF);
    }

    /* 3. Enter config mode via 0x43 (returns 0x41 normal packet while entering) */
    {
        const uint8_t tx[5] = {0x01, 0x43, 0x00, 0x01, 0x00};
        int acks = xfer(0, tx, rx, 5);
        assert(acks == 4 && rx[1] == 0x41 && rx[2] == 0x5A && rx[3] == 0xEF && rx[4] == 0xBE);
    }

    /* 4. Query model 0x45 -> ID 0xF3, analog_on == 0 */
    {
        const uint8_t tx[9] = {0x01, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        int acks = xfer(0, tx, rx, 9);
        const uint8_t exp[9] = {0xFF, 0xF3, 0x5A, 0x01, 0x02, 0x00, 0x02, 0x01, 0x00};
        assert(acks == 8 && memcmp(rx, exp, 9) == 0);
    }

    /* 5. Enable Analog + lock via 0x44, verify 0x45 reports analog_on == 1 */
    {
        const uint8_t tx[9] = {0x01, 0x44, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00};
        assert(xfer(0, tx, rx, 9) == 8 && rx[1] == 0xF3 && rx[2] == 0x5A);
        const uint8_t q[9] = {0x01, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        assert(xfer(0, q, rx, 9) == 8 && rx[5] == 0x01);
    }

    /* 6. Constant probes 0x46, 0x47, 0x4C with dynamic byte-3 selector */
    {
        const uint8_t t46_0[9] = {0x01, 0x46, 0x00, 0x00, 0, 0, 0, 0, 0};
        const uint8_t e46_0[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x01, 0x02, 0x00, 0x0A};
        assert(xfer(0, t46_0, rx, 9) == 8 && memcmp(rx, e46_0, 9) == 0);

        const uint8_t t46_1[9] = {0x01, 0x46, 0x00, 0x01, 0, 0, 0, 0, 0};
        const uint8_t e46_1[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x01, 0x01, 0x01, 0x14};
        assert(xfer(0, t46_1, rx, 9) == 8 && memcmp(rx, e46_1, 9) == 0);

        const uint8_t t47[9] = {0x01, 0x47, 0x00, 0x00, 0, 0, 0, 0, 0};
        const uint8_t e47[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x02, 0x00, 0x01, 0x00};
        assert(xfer(0, t47, rx, 9) == 8 && memcmp(rx, e47, 9) == 0);

        const uint8_t t4c_0[9] = {0x01, 0x4C, 0x00, 0x00, 0, 0, 0, 0, 0};
        const uint8_t e4c_0[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00};
        assert(xfer(0, t4c_0, rx, 9) == 8 && memcmp(rx, e4c_0, 9) == 0);

        const uint8_t t4c_1[9] = {0x01, 0x4C, 0x00, 0x01, 0, 0, 0, 0, 0};
        const uint8_t e4c_1[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00};
        assert(xfer(0, t4c_1, rx, 9) == 8 && memcmp(rx, e4c_1, 9) == 0);
    }

    /* 7. Map rumble via 0x4D (returns previous mapping, installs new mapping) */
    {
        const uint8_t tx1[9] = {0x01, 0x4D, 0x00, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF};
        const uint8_t exp1[9] = {0xFF, 0xF3, 0x5A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        assert(xfer(0, tx1, rx, 9) == 8 && memcmp(rx, exp1, 9) == 0);

        const uint8_t tx2[9] = {0x01, 0x4D, 0x00, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF};
        const uint8_t exp2[9] = {0xFF, 0xF3, 0x5A, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF};
        assert(xfer(0, tx2, rx, 9) == 8 && memcmp(rx, exp2, 9) == 0);
    }

    /* 8. Exit config mode via 0x43 */
    {
        const uint8_t tx[9] = {0x01, 0x43, 0x00, 0x00, 0, 0, 0, 0, 0};
        assert(xfer(0, tx, rx, 9) == 8 && rx[1] == 0xF3 && rx[2] == 0x5A);
    }

    /* 9. Poll 0x42 in Analog mode (0x73) returns sticks + drives mapped rumble motors */
    {
        unsigned before = rumble_calls[0];
        const uint8_t tx[9] = {0x01, 0x42, 0x00, 0xFF, 0xB4, 0, 0, 0, 0};
        const uint8_t exp[9] = {0xFF, 0x73, 0x5A, 0xEF, 0xBE, 0x12, 0x34, 0x56, 0x78};
        assert(xfer(0, tx, rx, 9) == 8 && memcmp(rx, exp, 9) == 0);
        assert(rumble_calls[0] == before + 1);
        assert(last_rumble_small[0] == 1 && last_rumble_large[0] == 0xB4);
    }

    /* 10. Re-entering config mode silences rumble */
    {
        const uint8_t tx[9] = {0x01, 0x43, 0x00, 0x01, 0, 0, 0, 0, 0};
        assert(xfer(0, tx, rx, 9) == 8 && rx[1] == 0x73);
        assert(last_rumble_small[0] == 0 && last_rumble_large[0] == 0);
    }

    /* 11. Port 1 plugged in operates independently with Analog profile */
    pad_connected[1] = 1;
    SIO_SetPadProfile(1, PSX_PAD_ANALOG);
    {
        const uint8_t tx[9] = {0x01, 0x42, 0x00, 0, 0, 0, 0, 0, 0};
        const uint8_t exp[9] = {0xFF, 0x73, 0x5A, 0xFE, 0xCA, 0x9A, 0xBC, 0xDE, 0xF0};
        assert(xfer(1, tx, rx, 9) == 8 && memcmp(rx, exp, 9) == 0);
    }

    /* 12. Digital profile forces 0x41 and rejects 0x43 without ACK */
    SIO_SetPadProfile(0, PSX_PAD_DIGITAL);
    {
        const uint8_t tx[5] = {0x01, 0x43, 0x00, 0x01, 0x00};
        int acks = xfer(0, tx, rx, 5);
        assert(acks == 1 && rx[1] == 0x41 && rx[2] == 0xFF);
    }

    puts("SCPH-1200 DualShock analog, rumble, config mode, and Port 2 checks passed.");
    return 0;
}
