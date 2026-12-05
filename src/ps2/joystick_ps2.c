/*
 * EmotionPSX — PS2 libpad / libmtap Controller Bridge
 */
#include <stdio.h>
#include <string.h>
#include <libpad.h>
#include <libmtap.h>
#include "joystick.h"
#include "sdk-input.h"
#include "runner-hooks.h"

enum {
    HOST_PAD_PORTS = 2,
    HOST_PAD_SLOTS = 4,
};

static uint8_t pad_dma_buf[HOST_PAD_PORTS][HOST_PAD_SLOTS][256] __attribute__((aligned(64)));
static uint8_t pad_open[HOST_PAD_PORTS][HOST_PAD_SLOTS];
static int     pad_initialized;
static int     multitap_present[HOST_PAD_PORTS];

static uint16_t sample_pad_buttons_active_low(int port, int slot)
{
    if (port < 0 || port >= HOST_PAD_PORTS || slot < 0 || slot >= HOST_PAD_SLOTS)
        return 0xFFFFu;
    if (!pad_open[port][slot])
        return 0xFFFFu;

    int st = padGetState(port, slot);
    runner_on_pad_state(port, slot, st);
    if (st == PAD_STATE_DISCONN || st == PAD_STATE_EXECCMD || st == PAD_STATE_ERROR)
        return 0xFFFFu;

    struct padButtonStatus raw;
    int ok = padRead(port, slot, &raw);
    runner_on_pad_read(port, slot, (unsigned char)ok, raw.btns);
    return ok ? (uint16_t)raw.btns : 0xFFFFu;
}

void Joystick_Init(void)
{
    if (pad_initialized)
        return;
    if (ps2_start_pad() < 0) {
        printf("[PAD] Failed to start PS2 pad driver\n");
        return;
    }

    for (int port = 0; port < HOST_PAD_PORTS; ++port)
        mtapPortOpen(port);

    int opened_total = 0;
    for (int slot = 0; slot < HOST_PAD_SLOTS; ++slot) {
        for (int port = 0; port < HOST_PAD_PORTS; ++port) {
            int rc = padPortOpen(port, slot, pad_dma_buf[port][slot]);
            runner_on_pad_open(port, slot, rc);
            if (rc > 0) {
                pad_open[port][slot] = 1u;
                ++opened_total;
            }
        }
    }

    /* Query multitap attachment once to keep per-poll SIO free of IOP RPCs. */
    for (int port = 0; port < HOST_PAD_PORTS; ++port)
        multitap_present[port] = (mtapGetConnection(port) == 1) ? 1 : 0;

    pad_initialized = (opened_total > 0);
}

void Joystick_Shutdown(void)
{
    for (int port = 0; port < HOST_PAD_PORTS; ++port) {
        for (int slot = 0; slot < HOST_PAD_SLOTS; ++slot) {
            if (pad_open[port][slot])
                padPortClose(port, slot);
        }
        mtapPortClose(port);
        multitap_present[port] = 0;
    }
    memset(pad_open, 0, sizeof(pad_open));
    memset(pad_dma_buf, 0, sizeof(pad_dma_buf));
    pad_initialized = 0;
}

int Joystick_HasMultitap(int port)
{
    if (port < 0 || port >= HOST_PAD_PORTS)
        return 0;
    return multitap_present[port];
}

int Joystick_IsConnected(int port, int slot)
{
    if (port < 0 || port >= HOST_PAD_PORTS || slot < 0 || slot >= HOST_PAD_SLOTS)
        return 0;
    return pad_open[port][slot] != 0;
}

void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t out[3])
{
    /* PS2 libpad button word shares the PS1 digital controller active-low layout. */
    uint16_t btns = sample_pad_buttons_active_low(port, slot);
    out[0] = 0x41u;
    out[1] = (uint8_t)(btns & 0xFFu);
    out[2] = (uint8_t)(btns >> 8);
    runner_filter_pad_response(port, slot, out);
}
