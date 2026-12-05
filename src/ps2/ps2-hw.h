#ifndef EMOTION_PS2_HW_H
#define EMOTION_PS2_HW_H

#include <stdint.h>
#include <kernel.h>
#include <rom0_info.h>
#include <dma_registers.h>
#include <dma_tags.h>
#include <gs_psm.h>
#include <gs_gp.h>
#include <gs_privileged.h>
#include <gif_tags.h>

enum {
    PS2_DMA_VIF1 = 1,
    PS2_DMA_GIF  = 2,
};

static inline uint32_t ps2_dma_base(int ch)
{
    return ch == PS2_DMA_VIF1 ? 0x10009000u : 0x1000A000u;
}

static inline void ps2_dma_init_gif(void)
{
    volatile uint32_t *ch = (volatile uint32_t *)0x1000A000u;
    ch[0] = 0;   /* CHCR */
    ch[4] = 0;   /* MADR */
    ch[8] = 0;   /* QWC  */
    ch[12] = 0;  /* TADR */
    ch[16] = 0;  /* ASR0 */
    ch[20] = 0;  /* ASR1 */
    ch[32] = 0;  /* SADR */
    *DMA_REG_STAT = DMA_SET_STAT(1u << PS2_DMA_GIF, 0, 0, 0, 0, 0, 0);
    *DMA_REG_PCR |= 1u << PS2_DMA_GIF;
}

static inline void ps2_dma_wait_fast(void)
{
    EE_SYNCL();
    EE_SYNCP();
    __asm__ __volatile__(
        "0:\n\t"
        "bc0t 0f; nop;\n\t"
        "bc0t 0f; nop;\n\t"
        "bc0t 0f; nop;\n\t"
        "bc0f 0b; nop;\n\t"
        "0:\n\t"
    );
}

static inline void ps2_dma_wait(int ch)
{
    volatile uint32_t *chcr = (volatile uint32_t *)ps2_dma_base(ch);
    while (*chcr & 0x00000100u)
        ;
}

static inline void ps2_dma_send_normal(int ch, const void *data, unsigned qwc)
{
    volatile uint32_t *reg = (volatile uint32_t *)ps2_dma_base(ch);
    *DMA_REG_STAT = DMA_SET_STAT(1u << ch, 0, 0, 0, 0, 0, 0);
    SyncDCache((void *)data, (void *)((const uint8_t *)data + (qwc << 4)));
    reg[8] = DMA_SET_QWC(qwc);
    reg[4] = DMA_SET_MADR((uint32_t)(uintptr_t)data, 0);
    reg[0] = DMA_SET_CHCR(1, 0, 0, 0, 1, 1, 0);
}

static inline void ps2_dma_send_normal_uncached(int ch, const void *data, unsigned qwc)
{
    volatile uint32_t *reg = (volatile uint32_t *)ps2_dma_base(ch);
    EE_SYNCL();
    *DMA_REG_STAT = DMA_SET_STAT(1u << ch, 0, 0, 0, 0, 0, 0);
    reg[8] = DMA_SET_QWC(qwc);
    reg[4] = DMA_SET_MADR((uint32_t)(uintptr_t)data & 0x0FFFFFFFu, 0);
    EE_SYNCL();
    reg[0] = DMA_SET_CHCR(1, 0, 0, 0, 1, 1, 0);
}

static inline void ps2_dma_send_chain(int ch, const void *chain, unsigned chain_qwc)
{
    volatile uint32_t *reg = (volatile uint32_t *)ps2_dma_base(ch);
    *DMA_REG_STAT = DMA_SET_STAT(1u << ch, 0, 0, 0, 0, 0, 0);
    SyncDCache((void *)chain, (void *)((const uint8_t *)chain + (chain_qwc << 4)));
    reg[8] = DMA_SET_QWC(0);
    reg[4] = DMA_SET_MADR(0, 0);
    reg[12] = DMA_SET_TADR((uint32_t)(uintptr_t)chain, 0);
    reg[0] = DMA_SET_CHCR(1, 1, 0, 0, 1, 1, 0);
}

static inline void ps2_gs_set_output(int rc1, int rc2, int alpha_select,
                                     int alpha_output, int blend_method, uint8_t alpha)
{
    *GS_REG_PMODE = GS_SET_PMODE(rc1, rc2, alpha_select, alpha_output, blend_method, alpha);
}

static inline void ps2_gs_enable_output(int progressive_480p)
{
    if (progressive_480p)
        ps2_gs_set_output(0, 1, 0, 1, 0, 0x80);
    else
        ps2_gs_set_output(1, 1, 1, 0, 1, 0x70);
}

static inline void ps2_gs_disable_output(void)
{
    ps2_gs_set_output(0, 0, 0, 0, 0, 0);
}

static inline void ps2_gs_init(int progressive_480p, int fb_width, int fb_height, int fb_psm)
{
    *GS_REG_CSR = 1ULL << 9;
    *GS_REG_CSR = 0;
    GsPutIMR(0x00007700);
    EE_SYNCP();
    __asm__ __volatile__("nop\n\t");

    int dx, dy, dw, dh;
    if (progressive_480p) {
        SetGsCrt(0, 0x50, 1); /* Non-interlaced 480p, FRAME */
        dx = 232; dy = 35; dw = 1440; dh = 480;
    } else {
        char romname[14];
        GetRomName(romname);
        int pal = (romname[4] == 'E');
        SetGsCrt(1, pal ? 0x03 : 0x02, 0); /* Interlaced NTSC/PAL, FIELD */
        dx = pal ? 680 : 652;
        dy = ((pal ? 37 : 26) - 1) * 2;
        dw = 2560;
        dh = (pal ? 256 : 224) * 2;
    }

    int magh = dw / fb_width;
    int magv = dh / fb_height;
    if (magh < 1) magh = 1;
    if (magv < 1) magv = 1;

    *GS_REG_DISPLAY1 = GS_SET_DISPLAY(dx, dy, magh - 1, magv - 1, dw - 1, fb_height - 1);
    *GS_REG_DISPLAY2 = GS_SET_DISPLAY(dx, dy, magh - 1, magv - 1, dw - 1,
                                      progressive_480p ? fb_height - 1 : fb_height - 2);
    *GS_REG_BGCOLOR = GS_SET_BGCOLOR(0, 0, 0);
    if (!progressive_480p) {
        *GS_REG_DISPFB1 = GS_SET_DISPFB(0, fb_width >> 6, fb_psm, 0, 0);
        *GS_REG_DISPFB2 = GS_SET_DISPFB(0, fb_width >> 6, fb_psm, 0, 1);
    }
    ps2_gs_enable_output(progressive_480p);
}

static inline int ps2_gs_add_vsync_handler(int (*cb)(int cause))
{
    DIntr();
    int id = AddIntcHandler(INTC_VBLANK_S, cb, -1);
    EnableIntc(INTC_VBLANK_S);
    EIntr();
    return id;
}

static inline void ps2_gs_remove_vsync_handler(int id)
{
    DIntr();
    DisableIntc(INTC_VBLANK_S);
    RemoveIntcHandler(INTC_VBLANK_S, id);
    EIntr();
}

/* Build a GIF source-chain upload for a 16-bit texture + TEXFLUSH. Returns qword count. */
static inline unsigned ps2_gif_upload_ct16(qword_t *packet, const void *src,
                                           unsigned width, unsigned height,
                                           unsigned dest_words, unsigned dest_width)
{
    enum { GIF_BLOCK_QWORDS = 32767 };
    qword_t *q = packet;
    unsigned qwords = (width * height) >> 3;
    unsigned blocks = qwords / GIF_BLOCK_QWORDS;
    unsigned rem = qwords % GIF_BLOCK_QWORDS;
    const uint8_t *ptr = (const uint8_t *)src;

    DMATAG_CNT(q, 5, 0, 0, 0); q++;
    PACK_GIFTAG(q, GIF_SET_TAG(4, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD); q++;
    PACK_GIFTAG(q, GS_SET_BITBLTBUF(0, 0, 0, dest_words >> 6, dest_width >> 6, GS_PSM_16), GS_REG_BITBLTBUF); q++;
    PACK_GIFTAG(q, GS_SET_TRXPOS(0, 0, 0, 0, 0), GS_REG_TRXPOS); q++;
    PACK_GIFTAG(q, GS_SET_TRXREG(width, height), GS_REG_TRXREG); q++;
    PACK_GIFTAG(q, GS_SET_TRXDIR(0), GS_REG_TRXDIR); q++;

    while (blocks-- > 0) {
        DMATAG_CNT(q, 1, 0, 0, 0); q++;
        PACK_GIFTAG(q, GIF_SET_TAG(GIF_BLOCK_QWORDS, 0, 0, 0, 2, 0), 0); q++;
        DMATAG_REF(q, GIF_BLOCK_QWORDS, (uint32_t)(uintptr_t)ptr, 0, 0, 0); q++;
        ptr += GIF_BLOCK_QWORDS * 16;
    }
    if (rem) {
        DMATAG_CNT(q, 1, 0, 0, 0); q++;
        PACK_GIFTAG(q, GIF_SET_TAG(rem, 0, 0, 0, 2, 0), 0); q++;
        DMATAG_REF(q, rem, (uint32_t)(uintptr_t)ptr, 0, 0, 0); q++;
    }
    DMATAG_END(q, 2, 0, 0, 0); q++;
    PACK_GIFTAG(q, GIF_SET_TAG(1, 1, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD); q++;
    PACK_GIFTAG(q, 1, GS_REG_TEXFLUSH); q++;
    return (unsigned)(q - packet);
}

#endif
