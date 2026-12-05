/*
 * EmotionPSX — PS2 libpad / libmtap Controller Bridge (Digital, DualShock 2 Analog & Rumble)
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
static uint8_t pad_setup_stage[HOST_PAD_PORTS][HOST_PAD_SLOTS]; /* 0=none, 1=mode sent, 2=act aligned */
static uint8_t pad_last_small[HOST_PAD_PORTS][HOST_PAD_SLOTS];
static uint8_t pad_last_large[HOST_PAD_PORTS][HOST_PAD_SLOTS];
static int     pad_initialized;
static int     multitap_present[HOST_PAD_PORTS];

static void drive_dualshock_setup(int port, int slot, int state)
{
    if (state == PAD_STATE_DISCONN || state == PAD_STATE_ERROR) {
        pad_setup_stage[port][slot] = 0u;
        pad_last_small[port][slot] = 0u;
        pad_last_large[port][slot] = 0u;
        return;
    }
    if (state != PAD_STATE_STABLE)
        return;

    uint8_t stage = pad_setup_stage[port][slot];
    if (stage == 0u) {
        /* Switch DualShock 2 to analog mode (unlocked) so stick axes are always live. */
        padSetMainMode(port, slot, PAD_MMODE_DUALSHOCK, PAD_MMODE_UNLOCK);
        pad_setup_stage[port][slot] = 1u;
    } else if (stage == 1u) {
        static char act_align[6] = {0, 1, (char)0xFF, (char)0xFF, (char)0xFF, (char)0xFF};
        padSetActAlign(port, slot, act_align);
        pad_setup_stage[port][slot] = 2u;
    }
}

static void sample_host_pad(int port, int slot, struct psx_pad_state *out)
{
    out->buttons = 0xFFFFu;
    out->rx = 0x80u;
    out->ry = 0x80u;
    out->lx = 0x80u;
    out->ly = 0x80u;

    if (port < 0 || port >= HOST_PAD_PORTS || slot < 0 || slot >= HOST_PAD_SLOTS)
        return;
    if (!pad_open[port][slot])
        return;

    int st = padGetState(port, slot);
    runner_on_pad_state(port, slot, st);
    drive_dualshock_setup(port, slot, st);
    if (st == PAD_STATE_DISCONN || st == PAD_STATE_EXECCMD || st == PAD_STATE_ERROR)
        return;

    struct padButtonStatus raw;
    int ok = padRead(port, slot, &raw);
    runner_on_pad_read(port, slot, (unsigned char)ok, raw.btns);
    if (!ok)
        return;

    out->buttons = (uint16_t)raw.btns;
    /* Only copy analog axes when controller reports DualShock/Analog mode (upper nibble 7). */
    if ((raw.mode >> 4) == 7u) {
        out->rx = raw.rjoy_h;
        out->ry = raw.rjoy_v;
        out->lx = raw.ljoy_h;
        out->ly = raw.ljoy_v;
    }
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

    memset(pad_setup_stage, 0, sizeof pad_setup_stage);
    memset(pad_last_small, 0, sizeof pad_last_small);
    memset(pad_last_large, 0, sizeof pad_last_large);
    pad_initialized = (opened_total > 0);
}

void Joystick_Shutdown(void)
{
    Joystick_SilenceRumble();
    for (int port = 0; port < HOST_PAD_PORTS; ++port) {
        for (int slot = 0; slot < HOST_PAD_SLOTS; ++slot) {
            if (pad_open[port][slot])
                padPortClose(port, slot);
        }
        mtapPortClose(port);
        multitap_present[port] = 0;
    }
    memset(pad_open, 0, sizeof(pad_open));
    memset(pad_setup_stage, 0, sizeof(pad_setup_stage));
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
    if (!pad_open[port][slot])
        return 0;
    /* Keep Port 1 slot 0 always present for scripted/headless bench runs. */
    if (port == 0 && slot == 0)
        return 1;
    int st = padGetState(port, slot);
    return st == PAD_STATE_STABLE || st == PAD_STATE_FINDCTP1;
}

void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t out[3])
{
    struct psx_pad_state st;
    sample_host_pad(port, slot, &st);
    out[0] = 0x41u;
    out[1] = (uint8_t)(st.buttons & 0xFFu);
    out[2] = (uint8_t)(st.buttons >> 8);
    runner_filter_pad_response(port, slot, out);
}

void Joystick_GetPSXPadState(int port, int slot, struct psx_pad_state *out)
{
    sample_host_pad(port, slot, out);
    uint8_t filtered[3];
    filtered[0] = 0x41u;
    filtered[1] = (uint8_t)(out->buttons & 0xFFu);
    filtered[2] = (uint8_t)(out->buttons >> 8);
    runner_filter_pad_response(port, slot, filtered);
    out->buttons = (uint16_t)filtered[1] | ((uint16_t)filtered[2] << 8);
}

void Joystick_SetRumble(int port, int slot, uint8_t small_motor, uint8_t large_motor)
{
    if (port < 0 || port >= HOST_PAD_PORTS || slot < 0 || slot >= HOST_PAD_SLOTS)
        return;
    if (!pad_open[port][slot] || pad_setup_stage[port][slot] < 2u)
        return;
    uint8_t s = small_motor ? 1u : 0u;
    if (s == pad_last_small[port][slot] && large_motor == pad_last_large[port][slot])
        return;
    int st = padGetState(port, slot);
    if (st != PAD_STATE_STABLE)
        return;

    char act[6] = { (char)s, (char)large_motor, 0, 0, 0, 0 };
    if (padSetActDirect(port, slot, act)) {
        pad_last_small[port][slot] = s;
        pad_last_large[port][slot] = large_motor;
    }
}

void Joystick_SilenceRumble(void)
{
    for (int port = 0; port < HOST_PAD_PORTS; ++port) {
        for (int slot = 0; slot < HOST_PAD_SLOTS; ++slot) {
            if (pad_last_small[port][slot] || pad_last_large[port][slot])
                Joystick_SetRumble(port, slot, 0u, 0u);
        }
    }
}
