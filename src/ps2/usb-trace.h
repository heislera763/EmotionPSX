#ifndef EMOTIONPSX_USB_TRACE_H
#define EMOTIONPSX_USB_TRACE_H
#include <stdint.h>

enum { TRACE_RPC = 0x45555231, TRACE_MAGIC = 0x31554545, TRACE_FIELDS = 1, TRACE_TEXT = 2, TRACE_TEXT_MORE = 3, TRACE_STATE = 4, TRACE_IRQ = 5, TRACE_CD = 6 };
/* Exactly one full-speed USB packet. Little endian, standard CRC-32 of first 60 bytes. */
struct trace_packet {
    uint32_t magic, run, sequence, field;
    uint16_t type, count;
    union { struct { uint32_t ticks, pc; } samples[5]; char text[40]; uint32_t state[10]; } body;
    uint32_t crc;
};
_Static_assert(sizeof(struct trace_packet) == 64, "trace packet");
int usb_trace_start(void);
void usb_trace_field(unsigned field, unsigned ticks, unsigned pc);
void usb_trace_state(unsigned field, unsigned kind, const uint32_t words[10]);
void CDROM_TraceField(unsigned field);
void usb_trace_text(unsigned field, const char *text);
void usb_trace_report(unsigned field, const char *text);
void usb_trace_finish(unsigned field);
#endif
