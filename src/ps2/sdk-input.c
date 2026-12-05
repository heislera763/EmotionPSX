#include <libmtap.h>
#include <libpad.h>
#include "sdk-module.h"
#include "sdk-input.h"
#include "runner-hooks.h"

extern const unsigned char sdk_sio2[], sdk_sio2_end[];
extern const unsigned char sdk_mtap[], sdk_mtap_end[];
extern const unsigned char sdk_pad[], sdk_pad_end[];

int ps2_start_sio2(void)
{
    return ps2_start_module("sio2man", sdk_sio2, sdk_sio2_end);
}

/* The SDK pad client uses this kernel counter to discard stale RPC bindings. */
extern int _iop_reboot_count;

static int ps2_start_pad_impl(void)
{
    static int ready_generation = -1;
    if (ready_generation == _iop_reboot_count)
        return 0;

    if (ps2_start_sio2() < 0) return -1;
    if (ps2_start_module("multitap_manager", sdk_mtap, sdk_mtap_end) < 0) return -2;
    if (ps2_start_module("padman", sdk_pad, sdk_pad_end) < 0) return -3;
    /* mtapInit also returns -1 for an already-bound EE client. */
    if (mtapInit() < 0 && mtapGetConnection(0) < 0) return -4;
    int result = padInit(0);
    /* Zero can mean either an existing RPC binding or a failed port init. */
    if (result == 0)
        result = padPortInit(0);
    if (result != 1)
        return -5;
    ready_generation = _iop_reboot_count;
    return 0;
}

int ps2_start_pad(void)
{
    int result = ps2_start_pad_impl();
    runner_on_pad_start(result);
    return result;
}
