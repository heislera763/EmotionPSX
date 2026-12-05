#include <irx.h>
#include <loadcore.h>
#include <sifrpc.h>
#include <sysclib.h>
#include <thbase.h>
#include <xsio2man.h>
#include "card-rpc.h"

IRX_ID("emotionpsx_card", 1, 0);

/* PS1 card exchanges sent through the shared SIO2MAN memory-card lock.
 * The packet sizes and port settings follow PS2SDK's MCMAN. */
enum { READ_BYTES = 140, WRITE_BYTES = 138 };
static sio2_transfer_data_t transfer;
static uint8_t tx[READ_BYTES], rx[READ_BYTES];
static SifRpcDataQueue_t queue;
static SifRpcServerData_t server;
static struct card_packet packet __attribute__((aligned(64)));
static uint32_t last_end[2], required_gap[2];
static uint32_t read_gap, write_gap;

static uint8_t checksum(const uint8_t *bytes, unsigned count)
{
    uint8_t value = 0;
    while (count--) value ^= *bytes++;
    return value;
}

static int exchange(unsigned port, unsigned frame, unsigned command, uint8_t *data)
{
    const unsigned slot_port = port + 2; /* SIO2 ports 2 and 3 are the card slots. */
    const int write = command == CARD_WRITE;
    const unsigned size = write ? WRITE_BYTES : READ_BYTES;
    memset(&transfer, 0, sizeof transfer);
    memset(tx, 0, sizeof tx);
    memset(rx, 0xff, sizeof rx);
    transfer.port_ctrl1[slot_port] = 0xffc00505;
    transfer.port_ctrl2[slot_port] = 0x000201f4;
    transfer.regdata[0] = slot_port | 0x40 | (size << 8) | (size << 18);
    transfer.in = tx;
    transfer.out = rx;
    transfer.in_size = transfer.out_size = size;
    tx[0] = 0x81;
    tx[1] = write ? 0x57 : 0x52;
    tx[4] = frame >> 8;
    tx[5] = frame;
    if (write) {
        memcpy(tx + 6, data, MCD_SECTOR_SIZE);
        tx[134] = checksum(tx + 4, MCD_SECTOR_SIZE + 2);
    }

    /* Respect the interval for the previous operation on this card without
     * blocking a controller transaction while the card is settling. */
    iop_sys_clock_t now;
    GetSystemTime(&now);
    uint32_t elapsed = now.lo - last_end[port];
    if (elapsed < required_gap[port]) {
        iop_sys_clock_t remaining = { .lo = required_gap[port] - elapsed };
        u32 seconds, usec;
        SysClock2USec(&remaining, &seconds, &usec);
        DelayThread(usec + 1);
    }
    sio2_mc_transfer_init2();
    int done = sio2_transfer(&transfer);
    sio2_transfer_reset();
    GetSystemTime(&now);
    last_end[port] = now.lo;
    required_gap[port] = write ? write_gap : read_gap;

    if (done <= 0 || (transfer.stat6c & 0xf000) != 0x1000 ||
        (rx[1] & ~0x0c) || rx[2] != 0x5a || rx[3] != 0x5d || rx[size - 1] != 0x47)
        return -1;
    if (write)
        return rx[135] == 0x5c && rx[136] == 0x5d ? 0 : -1;
    if (rx[6] != 0x5c || rx[7] != 0x5d || rx[8] != tx[4] || rx[9] != tx[5] ||
        rx[138] != checksum(rx + 8, MCD_SECTOR_SIZE + 2))
        return -1;
    memcpy(data, rx + 10, MCD_SECTOR_SIZE);
    return 0;
}

static void *dispatch(int command, void *data, int size)
{
    struct card_packet *request = data;
    request->status = -1;
    if (size != sizeof *request || request->port >= 2 || request->frame >= MCD_NUM_SECTORS ||
        (command != CARD_READ && command != CARD_WRITE))
        return request;

    /* Verify that the port is answering the PS1 protocol before sending a
     * write command. An inserted PS2 card is never opened for writing. */
    if (command == CARD_WRITE) {
        uint8_t previous[MCD_SECTOR_SIZE];
        if (exchange(request->port, request->frame, CARD_READ, previous))
            return request;
        if (!memcmp(previous, request->bytes, sizeof previous)) {
            request->status = 0;
            return request;
        }
    }
    request->status = exchange(request->port, request->frame, command, request->bytes);
    return request;
}

static void serve(void *unused)
{
    (void)unused;
    iop_sys_clock_t interval;
    USec2SysClock(10000, &interval);
    read_gap = interval.lo;
    USec2SysClock(20000, &interval);
    write_gap = interval.lo;
    sceSifInitRpc(0);
    sceSifSetRpcQueue(&queue, GetThreadId());
    sceSifRegisterRpc(&server, PS1_CARD_RPC, dispatch, &packet, NULL, NULL, &queue);
    sceSifRpcLoop(&queue);
}

int _start(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    iop_thread_t thread = { .attr = TH_C, .thread = serve, .stacksize = 4096, .priority = 40 };
    int id = CreateThread(&thread);
    if (id < 0) return MODULE_NO_RESIDENT_END;
    if (StartThread(id, NULL) < 0) {
        DeleteThread(id);
        return MODULE_NO_RESIDENT_END;
    }
    return MODULE_RESIDENT_END;
}
