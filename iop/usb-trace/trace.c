#include <irx.h>
#include <loadcore.h>
#include <sifrpc.h>
#include <thbase.h>
#include <usbd.h>
#include <usbd_macro.h>
#include "usb-trace.h"

IRX_ID("usb_trace", 1, 0);
static int attached = -1, control = -1, out = -1;
static volatile int ready, busy, transfer_status;
static unsigned generation;
static struct trace_packet transfer __attribute__((aligned(64)));
static int control_interface;

static int probe(int id)
{
    const UsbDeviceDescriptor *dev = sceUsbdScanStaticDescriptor(id, NULL, USB_DT_DEVICE);
    return attached < 0 && dev && dev->idVendor == 0x2b04 && dev->idProduct == 0xc00c;
}

static void opened(int status, int count, void *epoch)
{
    (void)count;
    if ((unsigned)epoch == generation) ready = status == 0;
}

static void configured(int status, int count, void *epoch)
{
    (void)count;
    if (!status && (unsigned)epoch == generation)
        sceUsbdControlTransfer(control, 0x21, 0x22, 1, control_interface, 0, NULL, opened, epoch);
}

static int disconnect(int id)
{
    if (id == attached) {
        ++generation;
        transfer_status = -1;
        ready = busy = 0;
        if (out >= 0) sceUsbdClosePipe(out);
        if (control >= 0) sceUsbdClosePipe(control);
        attached = control = out = -1;
    }
    return 0;
}

static int connect(int id)
{
    UsbConfigDescriptor *cfg = sceUsbdScanStaticDescriptor(id, NULL, USB_DT_CONFIG);
    if (!cfg) return 1;
    unsigned char *start = (unsigned char *)cfg, *p = start + cfg->bLength;
    int data = 0;
    UsbEndpointDescriptor *endpoint = NULL;
    control_interface = -1;
    for (; p + 2 <= start + cfg->wTotalLength && p[0] >= 2 && p[0] <= start + cfg->wTotalLength - p; p += p[0]) {
        if (p[1] == USB_DT_INTERFACE && p[0] >= sizeof(UsbInterfaceDescriptor)) {
            UsbInterfaceDescriptor *iface = (void *)p;
            data = iface->bInterfaceClass == 10 && iface->bAlternateSetting == 0;
            if (iface->bInterfaceClass == 2 && iface->bInterfaceSubClass == 2)
                control_interface = iface->bInterfaceNumber;
        } else if (data && p[1] == USB_DT_ENDPOINT && p[0] >= 7) {
            UsbEndpointDescriptor *ep = (void *)p;
            if (!(ep->bEndpointAddress & 0x80) && (ep->bmAttributes & 3) == 2) endpoint = ep;
        }
    }
    if (!endpoint || control_interface < 0) return 1;
    attached = id;
    control = sceUsbdOpenPipe(id, NULL);
    out = sceUsbdOpenPipe(id, endpoint);
    if (control < 0 || out < 0 || sceUsbdSetConfiguration(control, cfg->bConfigurationValue, configured, (void *)generation)) {
        disconnect(id);
        return 1;
    }
    return 0;
}
static sceUsbdLddOps driver = {.name="argon_trace", .probe=probe, .connect=connect, .disconnect=disconnect};

static void completed(int status, int count, void *epoch)
{
    if ((unsigned)epoch != generation) return;
    transfer_status = !status && count == sizeof transfer ? 0 : -1;
    busy = 0;
}

static void *dispatch(int cmd, void *buf, int size)
{
    static int reply;
    reply = -1;
    if (cmd == 0) {
        reply = ready ? 0 : -1;
    } else if (cmd == 1 && ready && !busy && size == sizeof transfer) {
        transfer = *(struct trace_packet *)buf;
        busy = 1;
        if (sceUsbdBulkTransfer(out, &transfer, sizeof transfer, completed, (void *)generation)) busy = 0;
        else {
            /* The EE submits asynchronously. Preserve the transfer buffer even
             * if the USB device stops answering the outstanding request. */
            while (busy) DelayThread(1000);
            reply = transfer_status;
        }
    }
    return &reply;
}

static void serve(void *unused)
{
    (void)unused;
    static SifRpcDataQueue_t queue;
    static SifRpcServerData_t server;
    static struct trace_packet packet __attribute__((aligned(64)));
    sceSifInitRpc(0);
    sceSifSetRpcQueue(&queue, GetThreadId());
    sceSifRegisterRpc(&server, TRACE_RPC, dispatch, &packet, NULL, NULL, &queue);
    sceSifRpcLoop(&queue);
}

int _start(int argc, char **argv)
{
    (void)argc; (void)argv;
    iop_thread_t thread = { .attr = TH_C, .thread = serve, .stacksize = 3072, .priority = 48 };
    int id = CreateThread(&thread);
    if (id < 0) return MODULE_NO_RESIDENT_END;
    if (sceUsbdRegisterLdd(&driver)) { DeleteThread(id); return MODULE_NO_RESIDENT_END; }
    if (StartThread(id, NULL) < 0) {
        sceUsbdUnregisterLdd(&driver);
        DeleteThread(id);
        return MODULE_NO_RESIDENT_END;
    }
    return MODULE_RESIDENT_END;
}
