#include <loadfile.h>
#include <kernel.h>
#include "sdk-input.h"
#include <sifrpc.h>
#include <string.h>
#include <timer.h>
#include <unistd.h>
#include "card-ps2.h"
#include "card-rpc.h"

extern const unsigned char ps1_card_irx[], ps1_card_irx_end[];
static SifRpcClientData_t client __attribute__((aligned(64)));
/* Reserve the last partial cache line as well as aligning the DMA start. */
struct card_dma_buffer {
    struct card_packet packet;
} __attribute__((aligned(64)));
static struct card_dma_buffer request, reply;
static int timed_out;
unsigned ps2_card_reads[2], ps2_card_writes[2];

int ps2_card_start(void)
{
    int status = -1;
    if (client.server) return timed_out ? -1 : 0;
    if (ps2_start_sio2() < 0 ||
        SifExecModuleBuffer((void *)ps1_card_irx, ps1_card_irx_end - ps1_card_irx, 0, NULL, &status) < 0 ||
        status != 0) return -1;
    for (unsigned i = 0; i < 50 && !client.server; ++i) {
        if (sceSifBindRpc(&client, PS1_CARD_RPC, 0) < 0) return -1;
        if (!client.server) usleep(10000);
    }
    return client.server ? 0 : -1;
}

static int card_call(unsigned slot, unsigned frame, enum card_command command)
{
    if (!client.server || timed_out || slot >= 2 || frame >= MCD_NUM_SECTORS) return -1;
    request.packet.port = slot;
    request.packet.frame = frame;
    if (sceSifCallRpc(&client, command, SIF_RPC_M_NOWAIT, &request.packet, sizeof request.packet,
                      &reply.packet, sizeof reply.packet, NULL, NULL) < 0)
        return -1;
    const unsigned start = cpu_ticks();
    while (sceSifCheckStatRpc(&client)) {
        if (cpu_ticks() - start >= 58982400u) {
            /* Do not reuse either RPC buffer if a late response may arrive. */
            timed_out = 1;
            return -1;
        }
        usleep(500);
    }
    const struct card_packet *result = UNCACHED_SEG(&reply.packet);
    if (result->status != 0 || result->port != slot || result->frame != frame) return -1;
    if (command == CARD_READ) ++ps2_card_reads[slot];
    else ++ps2_card_writes[slot];
    return 0;
}

static int read_frame(unsigned slot, unsigned frame, uint8_t *data)
{
    if (card_call(slot, frame, CARD_READ)) return -1;
    const struct card_packet *result = UNCACHED_SEG(&reply.packet);
    memcpy(data, result->bytes, MCD_SECTOR_SIZE);
    return 0;
}

static int write_frame(unsigned slot, unsigned frame, const uint8_t *data)
{
    if (timed_out) return -1;
    memcpy(request.packet.bytes, data, MCD_SECTOR_SIZE);
    return card_call(slot, frame, CARD_WRITE);
}

const struct MCDBackend ps2_card_read_only = { .read = read_frame };
const struct MCDBackend ps2_card_writable = { .read = read_frame, .write = write_frame };
