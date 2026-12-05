#include "usb-trace.h"
#include <kernel.h>
#include <loadfile.h>
#include <sifrpc.h>
#include <stdio.h>
#include <string.h>
#include <timer.h>
#include <unistd.h>

extern const unsigned char bench_usbd[], bench_usbd_end[], bench_trace[], bench_trace_end[];
static SifRpcClientData_t client __attribute__((aligned(64)));
enum { QUEUE_PACKETS = 32 };
static struct trace_packet queue[QUEUE_PACKETS] __attribute__((aligned(64)));
static struct { int status; } __attribute__((aligned(64))) reply;
static struct trace_packet partial;
static unsigned head, tail, sequence, run, dropped, unconfirmed, retries;
static int active, pending;

static int load(const unsigned char *begin, const unsigned char *end)
{
    int result = -1;
    return SifExecModuleBuffer((void *)begin, end - begin, 0, NULL, &result) >= 0 && result == 0;
}

int usb_trace_start(void)
{
    if (!load(bench_usbd, bench_usbd_end) || !load(bench_trace, bench_trace_end)) return 0;
    for (int i = 0; i < 50 && !client.server; ++i) {
        if (sceSifBindRpc(&client, TRACE_RPC, 0) < 0) return 0;
        if (!client.server) usleep(10000);
    }
    if (!client.server) return 0;
    /* Enumeration runs on the IOP. This bounded startup wait precedes gameplay. */
    for (int i = 0; i < 100; ++i) {
        int rc = sceSifCallRpc(&client, 0, 0, NULL, 0, &reply, sizeof(reply.status), NULL, NULL);
        if (rc >= 0 && ((volatile int *)UNCACHED_SEG(&reply))[0] == 0) {
            run = cpu_ticks();
            active = 1;
            usb_trace_text(0, "EmotionPSX USB trace started");
            return 1;
        }
        usleep(20000);
    }
    return 0;
}

static void pump(void)
{
    if (!active) return;
    if (pending) {
        if (sceSifCheckStatRpc(&client)) return;
        if (!*(volatile int *)UNCACHED_SEG(&reply)) {
            ++tail;
            retries = 0;
        } else if (++retries >= 3) {
            ++unconfirmed;
            ++tail;
            retries = 0;
        }
        pending = 0;
    }
    if (head != tail) {
        struct trace_packet *p = &queue[tail % QUEUE_PACKETS];
        if (sceSifCallRpc(&client, 1, SIF_RPC_M_NOWAIT, p, sizeof *p, &reply, sizeof(reply.status), NULL, NULL) >= 0)
            pending = 1;
        else { ++dropped; ++tail; }
    }
}

static void submit(struct trace_packet *p)
{
    p->sequence = sequence++;
    if (head - tail == QUEUE_PACKETS) { ++dropped; return; }
    p->magic = TRACE_MAGIC;
    p->run = run;
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < sizeof(*p) - sizeof(p->crc); ++i) {
        crc ^= ((const unsigned char *)p)[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    p->crc = ~crc;
    queue[head++ % QUEUE_PACKETS] = *p;
    pump();
}

void usb_trace_state(unsigned field, unsigned kind, const uint32_t words[10])
{
    if (!active) return;
    struct trace_packet p = {.type = kind, .count = 10, .field = field};
    memcpy(p.body.state, words, sizeof p.body.state);
    submit(&p);
}

void usb_trace_text(unsigned field, const char *text)
{
    if (!active) return;
    while (*text) {
        struct trace_packet p = {.type = TRACE_TEXT, .field = field};
        p.count = strnlen(text, sizeof p.body.text);
        if (text[p.count]) p.type = TRACE_TEXT_MORE;
        memcpy(p.body.text, text, p.count);
        submit(&p);
        text += p.count;
    }
}

void usb_trace_field(unsigned field, unsigned ticks, unsigned pc)
{
    if (!active) return;
    pump();
    if (!partial.count) { partial.field = field; partial.type = TRACE_FIELDS; }
    partial.body.samples[partial.count].ticks = ticks;
    partial.body.samples[partial.count++].pc = pc;
    if (partial.count == 5) { submit(&partial); partial = (struct trace_packet){0}; }
}

/* Terminal reports may span several packets. All measured windows are closed. */
static void drain(void)
{
    for (unsigned i = 0; i < 250 && head != tail; ++i) { pump(); usleep(1000); }
}

void usb_trace_report(unsigned field, const char *text)
{
    if (!active) return;
    if (partial.count) { submit(&partial); partial = (struct trace_packet){0}; }
    drain();
    usb_trace_text(field, text);
    drain();
}

void usb_trace_finish(unsigned field)
{
    if (!active) return;
    if (partial.count) { submit(&partial); partial = (struct trace_packet){0}; }
    char line[96];
    snprintf(line, sizeof line, "end fields=%u dropped=%u unconfirmed=%u", field, dropped, unconfirmed);
    usb_trace_text(field, line);
    drain();
}
