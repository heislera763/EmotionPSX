#ifndef BENCH_SCREEN_REPORT_H
#define BENCH_SCREEN_REPORT_H
#include <debug.h>
#include "report-config.h"

#if BENCH_QR
#include <qrcodegen.h>
#include <stdint.h>

/* Return measured values over the same composite capture as the stage receipts. */
static void draw_report(const char *message)
{
    enum { VERSION = 5 };
    uint8_t work[qrcodegen_BUFFER_LEN_FOR_VERSION(VERSION)];
    uint8_t qr[sizeof work];
    int encoded = qrcodegen_encodeText(message, work, qr, qrcodegen_Ecc_LOW, VERSION, VERSION,
                                       qrcodegen_Mask_AUTO, true);
    int size = encoded ? qrcodegen_getSize(qr) : 17 + 4 * VERSION;
    for (int y = -4; y < size + 4; ++y)
        for (int x = -4; x < size + 4; ++x)
            scr_putchar(270 + x * 8, 45 + y * 4, encoded && !qrcodegen_getModule(qr, x, y) ? 0xffffff : 0, 219);
}
#else
static void draw_report(const char *message)
{
    scr_printf("%s\n", message);
}
#endif
#endif
